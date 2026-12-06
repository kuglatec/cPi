#include "config.h"

#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <glob.h>
#include <limits.h>
#include <signal.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

config_t G;
const char *CPI_VERSION = "0.1.0";

static char *find_package_dir(void) {
	const char *env = getenv("PI_PACKAGE_DIR");
	if (env && *env) return expand_tilde(env);
	// installed pi release (newest), so docs paths in the system prompt match pi's
	char *pat = xasprintf("%s/install/releases/*/node_modules/@earendil-works/pi-coding-agent", G.agent_dir);
	glob_t g;
	char *found = NULL;
	if (glob(pat, 0, NULL, &g) == 0 && g.gl_pathc > 0) {
		time_t best = 0;
		for (size_t i = 0; i < g.gl_pathc; i++) {
			struct stat st;
			if (stat(g.gl_pathv[i], &st) == 0 && st.st_mtime >= best) {
				best = st.st_mtime;
				free(found);
				found = xstrdup(g.gl_pathv[i]);
			}
		}
		globfree(&g);
	}
	free(pat);
	if (found) return found;
#ifdef CPI_PACKAGE_DIR
	return xstrdup(CPI_PACKAGE_DIR);
#else
	return xstrdup("/usr/share/cpi");
#endif
}

void config_init(const char *cwd) {
	const char *env = getenv("PI_CODING_AGENT_DIR");
	if (env && *env) G.agent_dir = expand_tilde(env);
	else G.agent_dir = path_join(getenv("HOME") ? getenv("HOME") : "/", ".pi/agent");
	G.cwd = path_resolve(cwd ? cwd : ".", NULL);
	G.package_dir = find_package_dir();
}

// ---------------------------------------------------------------- locking

bool file_lock(const char *path) { return file_lock_ex(path, 10000, 5000, 25); }

bool file_lock_ex(const char *path, int stale_ms, int wait_ms, int retry_ms) {
	char *lock = xasprintf("%s.lock", path);
	char *dir = path_dirname(path);
	mkdir_p(dir);
	free(dir);
	bool ok = false;
	for (int attempt = 0; attempt <= wait_ms / retry_ms; attempt++) {
		if (mkdir(lock, 0755) == 0) {
			ok = true;
			break;
		}
		if (errno != EEXIST) break;
		struct stat st;
		// proper-lockfile default stale threshold: 10s
		if (stat(lock, &st) == 0 && (time(NULL) - st.st_mtime) * 1000 > stale_ms) {
			rmdir(lock);
			continue;
		}
		struct timespec ts = {0, (long)retry_ms * 1000000};
		nanosleep(&ts, NULL);
	}
	free(lock);
	return ok;
}
void file_unlock(const char *path) {
	char *lock = xasprintf("%s.lock", path);
	rmdir(lock);
	free(lock);
}

// ---------------------------------------------------------------- settings

static yyjson_mut_val *load_json_obj(yyjson_mut_doc *d, const char *path) {
	size_t n;
	char *s = read_file(path, &n);
	if (!s) return NULL;
	char *p = s;
	if (n >= 3 && (unsigned char)p[0] == 0xEF && (unsigned char)p[1] == 0xBB && (unsigned char)p[2] == 0xBF) p += 3, n -= 3;
	yyjson_read_err err;
	yyjson_doc *doc = yyjson_read_opts(p, n, YYJSON_READ_ALLOW_COMMENTS | YYJSON_READ_ALLOW_TRAILING_COMMAS, NULL, &err);
	free(s);
	if (!doc) {
		fprintf(stderr, "Warning: could not parse %s: %s\n", path, err.msg);
		return NULL;
	}
	yyjson_mut_val *v = yyjson_val_mut_copy(d, yyjson_doc_get_root(doc));
	yyjson_doc_free(doc);
	return yyjson_mut_is_obj(v) ? v : NULL;
}

static bool is_delta_tool_list(yyjson_mut_val *arr) {
	if (!yyjson_mut_is_arr(arr) || yyjson_mut_arr_size(arr) == 0) return false;
	size_t i, n;
	yyjson_mut_val *v;
	yyjson_mut_arr_foreach(arr, i, n, v) {
		const char *s = yyjson_mut_get_str(v);
		if (!s || (s[0] != '+' && s[0] != '-')) return false;
	}
	return true;
}

// deep merge src into dst (objects merge, everything else replaces; defaultTools deltas append)
static void merge_into(yyjson_mut_doc *d, yyjson_mut_val *dst, yyjson_mut_val *src) {
	size_t i, n;
	yyjson_mut_val *k, *v;
	yyjson_mut_obj_foreach(src, i, n, k, v) {
		const char *key = yyjson_mut_get_str(k);
		yyjson_mut_val *cur = yyjson_mut_obj_get(dst, key);
		if (yyjson_mut_is_obj(cur) && yyjson_mut_is_obj(v)) {
			merge_into(d, cur, v);
		} else if (!strcmp(key, "defaultTools") && yyjson_mut_is_arr(cur) && is_delta_tool_list(v)) {
			yyjson_mut_val *x;
			size_t j, m;
			yyjson_mut_arr_foreach(v, j, m, x) yyjson_mut_arr_append(cur, yyjson_mut_val_mut_copy(d, x));
		} else {
			mset_val(d, dst, key, yyjson_mut_val_mut_copy(d, v));
		}
	}
}

void config_load_settings(void) {
	if (G.settings_doc) yyjson_mut_doc_free(G.settings_doc);
	G.settings_doc = yyjson_mut_doc_new(NULL);
	G.settings = yyjson_mut_obj(G.settings_doc);
	yyjson_mut_doc_set_root(G.settings_doc, G.settings);
	char *gp = path_join(G.agent_dir, "settings.json");
	yyjson_mut_val *g = load_json_obj(G.settings_doc, gp);
	free(gp);
	if (g) merge_into(G.settings_doc, G.settings, g);
	if (G.trusted) {
		char *pp = path_join(G.cwd, ".pi/settings.json");
		yyjson_mut_val *p = load_json_obj(G.settings_doc, pp);
		free(pp);
		if (p) {
			// agent-dir-only settings never come from project files
			static const char *global_only[] = {"defaultProjectTrust", "httpProxy", "selfUpdateCommand", "cacheWarming", NULL};
			for (int i = 0; global_only[i]; i++) yyjson_mut_obj_remove_str(p, global_only[i]);
			merge_into(G.settings_doc, G.settings, p);
		}
	}
	const char *proxy = setting_str("httpProxy", NULL);
	if (proxy) {
		setenv("HTTP_PROXY", proxy, 1);
		setenv("HTTPS_PROXY", proxy, 1);
	}
}

yyjson_mut_val *setting(const char *dotted) {
	yyjson_mut_val *o = G.settings;
	char *p = xstrdup(dotted), *save = NULL;
	for (char *t = strtok_r(p, ".", &save); t && o; t = strtok_r(NULL, ".", &save)) o = yyjson_mut_obj_get(o, t);
	free(p);
	return o;
}
const char *setting_str(const char *dotted, const char *def) {
	const char *s = yyjson_mut_get_str(setting(dotted));
	return s ? s : def;
}
bool setting_bool(const char *dotted, bool def) {
	yyjson_mut_val *v = setting(dotted);
	return yyjson_mut_is_bool(v) ? yyjson_mut_get_bool(v) : def;
}
double setting_num(const char *dotted, double def) {
	yyjson_mut_val *v = setting(dotted);
	return yyjson_mut_is_num(v) ? yyjson_mut_get_num(v) : def;
}

void settings_set_global_str(const char *key, const char *value) {
	char *path = path_join(G.agent_dir, "settings.json");
	bool locked = file_lock(path);
	yyjson_mut_doc *d = yyjson_mut_doc_new(NULL);
	yyjson_mut_val *o = load_json_obj(d, path);
	if (!locked || (!o && file_exists(path))) {
		// never clobber a file we could not lock or parse
		fprintf(stderr, "cpi: not saving %s: %s\n", path, locked ? "file does not parse as a JSON object" : "could not acquire lock");
		yyjson_mut_doc_free(d);
		if (locked) file_unlock(path);
		free(path);
		if (G.settings_doc) mset_str(G.settings_doc, G.settings, key, value);
		return;
	}
	if (!o) o = yyjson_mut_obj(d);
	yyjson_mut_doc_set_root(d, o);
	mset_str(d, o, key, value);
	size_t n;
	char *s = yyjson_mut_write(d, YYJSON_WRITE_PRETTY_TWO_SPACES, &n);
	if (s) {
		write_file_atomic(path, s, n, 0644);
		free(s);
	}
	yyjson_mut_doc_free(d);
	if (locked) file_unlock(path);
	free(path);
	if (G.settings_doc) mset_str(G.settings_doc, G.settings, key, value);
}

// ---------------------------------------------------------------- trust

static char *canonical(const char *p) {
	char buf[PATH_MAX];
	char *r = path_resolve(p, G.cwd);
	if (realpath(r, buf)) {
		free(r);
		return xstrdup(buf);
	}
	return r;
}

bool has_trust_requiring_project_resources(const char *cwd) {
	static const char *entries[] = {"settings.json", "mcp.json", "extensions", "skills", "prompts", "themes", "SYSTEM.md", "APPEND_SYSTEM.md", NULL};
	char *dir = canonical(cwd);
	for (int i = 0; entries[i]; i++) {
		char *p = xasprintf("%s/.pi/%s", dir, entries[i]);
		bool e = file_exists(p);
		free(p);
		if (e) {
			free(dir);
			return true;
		}
	}
	char *home = canonical(getenv("HOME") ? getenv("HOME") : "/");
	char *user_skills = path_join(home, ".agents/skills");
	bool found = false;
	char *cur = dir;
	for (;;) {
		char *p = path_join(cur, ".agents/skills");
		if (strcmp(p, user_skills) && file_exists(p)) found = true;
		free(p);
		if (found || !strcmp(cur, "/")) break;
		char *parent = path_dirname(cur);
		free(cur);
		cur = parent;
	}
	free(cur);
	free(home);
	free(user_skills);
	return found;
}

int trust_get(const char *cwd) {
	char *path = path_join(G.agent_dir, "trust.json");
	yyjson_mut_doc *d = yyjson_mut_doc_new(NULL);
	yyjson_mut_val *o = load_json_obj(d, path);
	free(path);
	int result = -1;
	if (o) {
		char *cur = canonical(cwd);
		for (;;) {
			yyjson_mut_val *v = yyjson_mut_obj_get(o, cur);
			if (yyjson_mut_is_bool(v)) {
				result = yyjson_mut_get_bool(v);
				break;
			}
			if (!strcmp(cur, "/")) break;
			char *parent = path_dirname(cur);
			free(cur);
			cur = parent;
		}
		free(cur);
	}
	yyjson_mut_doc_free(d);
	return result;
}

void trust_set(const char *p, bool trusted) {
	char *path = path_join(G.agent_dir, "trust.json");
	bool locked = file_lock(path);
	yyjson_mut_doc *d = yyjson_mut_doc_new(NULL);
	yyjson_mut_val *o = load_json_obj(d, path);
	if (!locked || (!o && file_exists(path))) {
		fprintf(stderr, "cpi: not saving %s: %s\n", path, locked ? "file does not parse as a JSON object" : "could not acquire lock");
		yyjson_mut_doc_free(d);
		if (locked) file_unlock(path);
		free(path);
		return;
	}
	if (!o) o = yyjson_mut_obj(d);
	char *key = canonical(p);
	mset_bool(d, o, key, trusted);
	free(key);
	// keys sorted, like pi
	size_t n = yyjson_mut_obj_size(o), i = 0, cnt;
	const char **keys = xmalloc(sizeof(char *) * (n + 1));
	yyjson_mut_val *k, *v;
	yyjson_mut_obj_foreach(o, i, cnt, k, v) keys[i] = yyjson_mut_get_str(k);
	for (size_t a = 1; a < n; a++)
		for (size_t b = a; b > 0 && strcmp(keys[b - 1], keys[b]) > 0; b--) {
			const char *t = keys[b];
			keys[b] = keys[b - 1];
			keys[b - 1] = t;
		}
	yyjson_mut_val *sorted = yyjson_mut_obj(d);
	for (size_t a = 0; a < n; a++) yyjson_mut_obj_add(sorted, yyjson_mut_strcpy(d, keys[a]), yyjson_mut_val_mut_copy(d, yyjson_mut_obj_get(o, keys[a])));
	free(keys);
	yyjson_mut_doc_set_root(d, sorted);
	size_t len;
	char *s = yyjson_mut_write(d, YYJSON_WRITE_PRETTY_TWO_SPACES, &len);
	if (s) {
		sb_t b = {0};
		sb_putn(&b, s, len);
		sb_putc(&b, '\n');
		write_file_atomic(path, b.s, b.len, 0644);
		sb_free(&b);
		free(s);
	}
	yyjson_mut_doc_free(d);
	if (locked) file_unlock(path);
	free(path);
}

void config_resolve_trust(int approve, bool (*ask)(const char *cwd)) {
	// global settings first: defaultProjectTrust is agent-dir only
	G.trusted = false;
	config_load_settings();
	if (approve >= 0) {
		G.trusted = approve == 1;
	} else if (!has_trust_requiring_project_resources(G.cwd)) {
		int stored = trust_get(G.cwd);
		G.trusted = stored != 0;
	} else {
		int stored = trust_get(G.cwd);
		if (stored >= 0) G.trusted = stored;
		else {
			const char *def = setting_str("defaultProjectTrust", "ask");
			if (!strcmp(def, "always")) G.trusted = true;
			else if (!strcmp(def, "never")) G.trusted = false;
			else G.trusted = ask ? ask(G.cwd) : false;
		}
	}
	config_load_settings();
}

// ---------------------------------------------------------------- config values

char *shell_path(void) {
	const char *custom = setting_str("shellPath", NULL);
	if (custom) return expand_tilde(custom);
	if (access("/bin/bash", X_OK) == 0) return xstrdup("/bin/bash");
	return xstrdup("/bin/sh");
}

char *run_capture(const char *cmd, int timeout_sec) {
	int fds[2];
	if (pipe(fds) < 0) return NULL;
	pid_t pid = fork();
	if (pid < 0) return NULL;
	if (pid == 0) {
		dup2(fds[1], 1);
		int devnull = open("/dev/null", 0);
		dup2(devnull, 0);
		dup2(devnull, 2);
		close(fds[0]);
		close(fds[1]);
		char *sh = shell_path();
		execl(sh, sh, "-c", cmd, (char *)NULL);
		_exit(127);
	}
	close(fds[1]);
	sb_t b = {0};
	char buf[4096];
	ssize_t n;
	alarm(0);
	double deadline = mono_ms() + timeout_sec * 1000.0;
	while ((n = read(fds[0], buf, sizeof buf)) > 0) {
		sb_putn(&b, buf, (size_t)n);
		if (mono_ms() > deadline) break;
	}
	close(fds[0]);
	int status = 0;
	waitpid(pid, &status, 0);
	if (!WIFEXITED(status) || WEXITSTATUS(status) != 0) {
		sb_free(&b);
		return NULL;
	}
	char *t = str_trim(b.s ? b.s : "");
	sb_free(&b);
	if (!*t) {
		free(t);
		return NULL;
	}
	return t;
}

typedef struct cmd_cache {
	char *cmd, *val;
	struct cmd_cache *next;
} cmd_cache;
static cmd_cache *g_cmd_cache;

static bool is_name_start(char c) { return (c >= 'A' && c <= 'Z') || (c >= 'a' && c <= 'z') || c == '_'; }
static bool is_name_char(char c) { return is_name_start(c) || (c >= '0' && c <= '9'); }

char *resolve_config_value(const char *config) {
	if (!config) return NULL;
	if (config[0] == '!') {
		for (cmd_cache *c = g_cmd_cache; c; c = c->next)
			if (!strcmp(c->cmd, config)) return xstrdup(c->val ? c->val : "") ;
		char *v = run_capture(config + 1, 10);
		cmd_cache *c = xcalloc(1, sizeof *c);
		c->cmd = xstrdup(config);
		c->val = v ? xstrdup(v) : NULL;
		c->next = g_cmd_cache;
		g_cmd_cache = c;
		return v;
	}
	sb_t b = {0};
	const char *p = config;
	while (*p) {
		if (*p != '$') {
			sb_putc(&b, *p++);
			continue;
		}
		char nx = p[1];
		if (nx == '$' || nx == '!') {
			sb_putc(&b, nx);
			p += 2;
			continue;
		}
		if (nx == '{') {
			const char *end = strchr(p + 2, '}');
			if (!end) {
				sb_putc(&b, '$');
				p++;
				continue;
			}
			char *name = xstrndup(p + 2, (size_t)(end - p - 2));
			bool valid = is_name_start(name[0]);
			for (char *q = name; *q && valid; q++) valid = is_name_char(*q);
			if (valid) {
				const char *e = getenv(name);
				if (!e || !*e) {
					free(name);
					sb_free(&b);
					return NULL;
				}
				sb_puts(&b, e);
			} else sb_putn(&b, p, (size_t)(end - p + 1));
			free(name);
			p = end + 1;
			continue;
		}
		if (is_name_start(nx)) {
			const char *q = p + 1;
			while (is_name_char(*q)) q++;
			char *name = xstrndup(p + 1, (size_t)(q - p - 1));
			const char *e = getenv(name);
			free(name);
			if (!e || !*e) {
				sb_free(&b);
				return NULL;
			}
			sb_puts(&b, e);
			p = q;
			continue;
		}
		sb_putc(&b, '$');
		p++;
	}
	return sb_take(&b);
}
