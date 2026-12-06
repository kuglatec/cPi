// Native MCP client, a port of pi's builtin MCP extension (extensions/mcp + packages/mcp).
//
// Servers connect in background threads at startup; a thread only does I/O on its own server (its
// own CURL handles and yyjson docs) and never touches DOC, EXT_TOOLS or settings. The main thread
// joins finished threads in mcp_poll() and registers their tools. After startup every request runs
// on the main thread.
//
// cpi has no codemode or tool_search, so `codemode` and `deferred` tools are declared to the model
// like `direct` ones; `hidden` tools stay unreachable.
#include "mcp.h"

#include <ctype.h>
#include <curl/curl.h>
#include <errno.h>
#include <fcntl.h>
#include <math.h>
#include <openssl/evp.h>
#include <openssl/sha.h>
#include <poll.h>
#include <pthread.h>
#include <signal.h>
#include <stdarg.h>
#include <stdatomic.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <sys/mman.h>
#include <sys/wait.h>
#include <unistd.h>

#include "agent.h"
#include "auth.h"
#include "config.h"
#include "http.h"

extern char **environ;

#define PROTOCOL_VERSION "2025-11-25"
#define DEFAULT_TIMEOUT_S 60
#define STARTUP_WAIT_MS 10000
#define OUTPUT_MAX_BYTES (20 * 1024)
#define REFRESH_SKEW_MS 30000
#define MAX_TOOL_NAME 64
#define MAX_MESSAGE_BYTES (64 * 1024 * 1024)
#define PI_CIMD_BASE "https://pi.dev/oauth"

enum { ST_STARTING, ST_CONNECTING, ST_CONNECTED, ST_DISCONNECTED, ST_NEEDS_AUTH, ST_FAILED, ST_CLOSED };
static const char *ST_NAMES[] = {"starting", "connecting", "connected", "disconnected", "needs-auth", "failed", "closed"};
enum { E_NONE, E_RPC, E_AUTH, E_SESSION, E_HTTP, E_NET, E_CLOSED, E_TIMEOUT, E_ABORT };

typedef struct {
	int kind;
	long status;
	char *msg;
} merr_t;

typedef struct {
	long timeout_ms;
	bool (*should_abort)(void *);
	void *ud;
	void (*on_progress)(void *ud, const char *text);
} ropts_t;

typedef struct {
	char *name, *ns, *source;
	yyjson_mut_val *cfg; // in CFG
	bool enabled, http;
	char *url, **hn, **hv, *cfg_err;
	size_t nh;
	bool oauth;
	char *auth_provider, *provider_token;
	char *client_id, *client_secret, *callback_url, *client_name, *client_reg, *as_metadata_url;
	char *command, **argv, **envp, *cwd;
	long timeout_ms;
	char *description;
	// connection (owned by the connect thread while th_running)
	int state;
	char *error, *instructions;
	yyjson_doc *tools; // root: array of MCP tools
	pthread_t th;
	bool th_running;
	atomic_int done;
	pid_t pid;
	int in_fd, out_fd, err_fd;
	sb_t rbuf;
	char *session_id, *proto, *last_token;
	long next_id;
	// main thread
	char **reg_names, **reg_tools; // pi tool names registered for this server -> MCP tool names
	size_t nreg;
	char *auth_snapshot; // stored tokens when sign-in was needed
} srv_t;

static srv_t *S;
static size_t NS;
static yyjson_mut_doc *CFG;
static char **ERRS;
static size_t NERRS;
static const char *F_TOOLS, *F_EXCLUDE;
static bool F_NO_TOOLS, g_waited, g_reported;
static atomic_bool g_shutdown;

// ---------------------------------------------------------------- small helpers

static void add_err(const char *fmt, ...) {
	va_list ap;
	va_start(ap, fmt);
	char *s = NULL;
	if (vasprintf(&s, fmt, ap) < 0) s = NULL;
	va_end(ap);
	ERRS = xrealloc(ERRS, sizeof(char *) * (NERRS + 1));
	ERRS[NERRS++] = s;
}

static void merr_set(merr_t *e, int kind, long status, char *msg) {
	free(e->msg);
	e->kind = kind;
	e->status = status;
	e->msg = msg;
}

static char *ns_of(const char *name) {
	char *s = xasprintf("mcp__%s", name);
	for (char *p = s + 5; *p; p++)
		if (*p == '-') *p = '_';
	return s;
}

static char *hex(const unsigned char *b, size_t n) {
	char *s = xmalloc(n * 2 + 1);
	for (size_t i = 0; i < n; i++) sprintf(s + i * 2, "%02x", b[i]);
	return s;
}

static char *b64url(const unsigned char *in, size_t n) {
	static const char *A = "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789-_";
	sb_t b = {0};
	for (size_t i = 0; i < n; i += 3) {
		uint32_t v = (uint32_t)in[i] << 16 | (i + 1 < n ? (uint32_t)in[i + 1] << 8 : 0) | (i + 2 < n ? in[i + 2] : 0);
		sb_putc(&b, A[v >> 18 & 63]);
		sb_putc(&b, A[v >> 12 & 63]);
		if (i + 1 < n) sb_putc(&b, A[v >> 6 & 63]);
		if (i + 2 < n) sb_putc(&b, A[v & 63]);
	}
	return sb_take(&b);
}

static char *form_enc(const char *s) {
	sb_t b = {0};
	for (const unsigned char *p = (const unsigned char *)s; *p; p++) {
		if (isalnum(*p) || strchr("*-._", *p)) sb_putc(&b, (char)*p);
		else if (*p == ' ') sb_putc(&b, '+');
		else sb_printf(&b, "%%%02X", *p);
	}
	return b.s ? sb_take(&b) : xstrdup("");
}

static char *b64_decode(const char *in, size_t *outlen) {
	size_t n = strlen(in);
	unsigned char *out = xmalloc(n / 4 * 3 + 4);
	int r = n % 4 ? -1 : EVP_DecodeBlock(out, (const unsigned char *)in, (int)n);
	if (r < 0) {
		free(out);
		return NULL;
	}
	while (n && in[n - 1] == '=') n--, r--;
	out[r] = 0;
	*outlen = (size_t)r;
	return (char *)out;
}

// String(new URL(u)) for the URLs MCP configs use: lowercase scheme and host, "/" path when empty, no fragment.
static char *norm_url(const char *u) {
	char *s = xstrdup(u);
	char *hash = strchr(s, '#');
	if (hash) *hash = 0;
	char *sep = strstr(s, "://");
	if (!sep) return s;
	for (char *p = s; p < sep; p++) *p = (char)tolower((unsigned char)*p);
	char *host = sep + 3, *end = host + strcspn(host, "/?");
	for (char *p = host; p < end; p++) *p = (char)tolower((unsigned char)*p);
	if (*end != '/') {
		char *r = xasprintf("%.*s/%s", (int)(end - s), s, end);
		free(s);
		return r;
	}
	return s;
}

static bool url_host_is_loopback(const char *url) {
	const char *h = strstr(url, "://");
	if (!h) return false;
	h += 3;
	size_t n = *h == '[' ? strcspn(h, "]") + 1 : strcspn(h, ":/?#");
	return (n == 9 && !strncasecmp(h, "localhost", 9)) || (n == 9 && !strncmp(h, "127.0.0.1", 9)) || (n == 5 && !strncmp(h, "[::1]", 5));
}

static bool glob_match(const char *p, const char *s) {
	if (!*p) return !*s;
	if (*p == '*') {
		for (;; s++) {
			if (glob_match(p + 1, s)) return true;
			if (!*s) return false;
		}
	}
	return *s == *p && glob_match(p + 1, s + 1);
}

static const char *first_line_buf(const char *s, char *buf, size_t n) {
	size_t l = strcspn(s ? s : "", "\n");
	if (l >= n) l = n - 1;
	memcpy(buf, s ? s : "", l);
	buf[l] = 0;
	return buf;
}

static char *trimmed(const char *s) {
	if (!s) return NULL;
	char *t = str_trim(s);
	if (!*t) {
		free(t);
		return NULL;
	}
	return t;
}

static const char *exposure_of_tool(srv_t *s, const char *tool) {
	yyjson_mut_val *te = mobj(s->cfg, "toolExposure");
	if (yyjson_mut_is_obj(te)) {
		const char *exact = mstr(te, tool);
		if (exact) return exact;
		yyjson_mut_val *k, *v;
		size_t i, n;
		yyjson_mut_obj_foreach(te, i, n, k, v) {
			const char *pat = yyjson_mut_get_str(k);
			if (strchr(pat, '*') && glob_match(pat, tool) && yyjson_mut_get_str(v)) return yyjson_mut_get_str(v);
		}
	}
	const char *e = mstr(s->cfg, "exposure");
	return e ? e : "codemode";
}

static const char *server_exposure(srv_t *s) {
	const char *e = mstr(s->cfg, "exposure");
	return e ? e : "codemode";
}

static void notify(const char *msg, const char *type) {
	if (BRIDGE_UI.notify) BRIDGE_UI.notify(msg, type);
	else fprintf(stderr, "%s\n", msg);
}

// ---------------------------------------------------------------- config (mcp.json)

static const char *EXPOSURES[] = {"codemode", "deferred", "direct", "hidden", NULL};

static bool is_exposure(yyjson_mut_val *v) {
	const char *s = yyjson_mut_get_str(v);
	for (int i = 0; s && EXPOSURES[i]; i++)
		if (!strcmp(s, EXPOSURES[i])) return true;
	return false;
}

static bool is_str_map(yyjson_mut_val *v) {
	if (!yyjson_mut_is_obj(v)) return false;
	yyjson_mut_val *k, *x;
	size_t i, n;
	yyjson_mut_obj_foreach(v, i, n, k, x) if (!yyjson_mut_is_str(x)) return false;
	return true;
}

static void resolve_alias(yyjson_mut_val *o, const char *key) {
	yyjson_mut_val *v = mobj(o, key);
	if (yyjson_mut_is_str(v) && !strcmp(yyjson_mut_get_str(v), "codemode-deferred")) yyjson_mut_set_str(v, "codemode");
}

// Validates an entry (pi's validateMcpServerConfig); returns an error message or NULL.
static char *validate(const char *name, yyjson_mut_val *v, bool *http) {
	bool ok = *name;
	for (const char *p = name; *p; p++) ok = ok && (isalnum((unsigned char)*p) || *p == '_' || *p == '-');
	if (!ok) return xasprintf("invalid server name \"%s\" (use letters, digits, \"_\" and \"-\")", name);
	if (!yyjson_mut_is_obj(v)) return xasprintf("server \"%s\" must be an object", name);
	resolve_alias(v, "exposure");
	yyjson_mut_val *te = mobj(v, "toolExposure");
	if (yyjson_mut_is_obj(te)) {
		yyjson_mut_val *k, *x;
		size_t i, n;
		yyjson_mut_obj_foreach(te, i, n, k, x) resolve_alias(te, yyjson_mut_get_str(k));
	}
	yyjson_mut_val *en = mobj(v, "enabled"), *ds = mobj(v, "description"), *to = mobj(v, "timeout");
	if (en && !yyjson_mut_is_bool(en)) return xasprintf("server \"%s\": enabled must be a boolean", name);
	if (ds && !yyjson_mut_is_str(ds)) return xasprintf("server \"%s\": description must be a string", name);
	if (to && !(yyjson_mut_is_num(to) && yyjson_mut_get_num(to) > 0))
		return xasprintf("server \"%s\": timeout must be a positive number of seconds", name);
	const char *type = mstr(v, "type"), *url = mstr(v, "url"), *cmd = mstr(v, "command");
	if (type && !strcmp(type, "sse"))
		return xasprintf("server \"%s\": legacy SSE transport is not supported; use the streamable HTTP URL", name);
	if (url && (!type || !strcmp(type, "http") || !strcmp(type, "streamable-http"))) {
		*http = true;
		if (!str_starts(url, "http://") && !str_starts(url, "https://")) return xasprintf("server \"%s\": url must be an http or https URL", name);
		if (mobj(v, "headers") && !is_str_map(mobj(v, "headers"))) return xasprintf("server \"%s\": headers must map names to strings", name);
		yyjson_mut_val *oa = mobj(v, "oauth");
		if (oa && !yyjson_mut_is_obj(oa)) return xasprintf("server \"%s\": oauth must be an object", name);
		yyjson_mut_val *au = mobj(v, "auth");
		if (au) {
			if (!yyjson_mut_is_obj(au) || !mstr(au, "provider") || !*mstr(au, "provider"))
				return xasprintf("server \"%s\": auth.provider must be a provider name", name);
			if (!str_starts(url, "https://") && !url_host_is_loopback(url))
				return xasprintf("server \"%s\": auth requires an https URL, or http on localhost, 127.0.0.1, or [::1]", name);
		}
	} else if (cmd && (!type || !strcmp(type, "stdio"))) {
		*http = false;
		yyjson_mut_val *args = mobj(v, "args"), *x;
		if (args) {
			bool good = yyjson_mut_is_arr(args);
			size_t i, n;
			yyjson_mut_arr_foreach(args, i, n, x) good = good && yyjson_mut_is_str(x);
			if (!good) return xasprintf("server \"%s\": args must be an array of strings", name);
		}
		if (mobj(v, "env") && !is_str_map(mobj(v, "env"))) return xasprintf("server \"%s\": env must map names to strings", name);
		if (mobj(v, "cwd") && !yyjson_mut_is_str(mobj(v, "cwd"))) return xasprintf("server \"%s\": cwd must be a string", name);
	} else return xasprintf("server \"%s\" needs either \"command\" (stdio) or \"url\" (streamable HTTP)", name);
	const char *exps = "\"codemode\", \"deferred\", \"direct\", \"hidden\"";
	if (mobj(v, "exposure") && !is_exposure(mobj(v, "exposure"))) return xasprintf("server \"%s\": exposure must be one of %s", name, exps);
	if (te) {
		if (!yyjson_mut_is_obj(te)) return xasprintf("server \"%s\": toolExposure must map tool names to exposures", name);
		yyjson_mut_val *k, *x;
		size_t i, n;
		yyjson_mut_obj_foreach(te, i, n, k, x) if (!is_exposure(x)) return xasprintf("server \"%s\": toolExposure \"%s\" must be one of %s",
		                                                                         name, yyjson_mut_get_str(k), exps);
	}
	return NULL;
}

typedef struct {
	char *name, *source;
	yyjson_mut_val *cfg;
	bool project;
} entry_t;

static entry_t *ENT;
static size_t NENT;

static entry_t *entry_get(const char *name) {
	for (size_t i = 0; i < NENT; i++)
		if (!strcmp(ENT[i].name, name)) return &ENT[i];
	return NULL;
}

static void read_config(const char *path, bool project) {
	size_t n;
	char *s = read_file(path, &n);
	if (!s) return;
	const char *t = s;
	if (n >= 3 && !memcmp(s, "\xEF\xBB\xBF", 3)) t += 3, n -= 3;
	yyjson_read_err rerr;
	yyjson_doc *doc = yyjson_read_opts((char *)t, n, 0, NULL, &rerr);
	free(s);
	if (!doc) {
		add_err("%s: %s", path, rerr.msg);
		return;
	}
	yyjson_mut_val *root = yyjson_val_mut_copy(CFG, yyjson_doc_get_root(doc));
	yyjson_doc_free(doc);
	yyjson_mut_val *servers = mobj(root, "mcpServers");
	if (!yyjson_mut_is_obj(root) || (servers && !yyjson_mut_is_obj(servers))) {
		add_err("%s: expected an object with an \"mcpServers\" object", path);
		return;
	}
	yyjson_mut_val *k, *v;
	size_t i, m;
	yyjson_mut_obj_foreach(servers, i, m, k, v) {
		const char *name = yyjson_mut_get_str(k);
		bool http = false;
		if (project && yyjson_mut_is_obj(v) && !mobj(v, "command") && !mobj(v, "url") && !mobj(v, "type")) {
			entry_t *base = entry_get(name);
			bool extra = false;
			yyjson_mut_val *ok, *ov;
			size_t a, b;
			yyjson_mut_obj_foreach(v, a, b, ok, ov) {
				const char *key = yyjson_mut_get_str(ok);
				extra |= strcmp(key, "enabled") && strcmp(key, "exposure") && strcmp(key, "toolExposure");
			}
			if (!base) add_err("%s: server \"%s\" needs \"command\" or \"url\", or a global server to override", path, name);
			else if (extra) add_err("%s: server \"%s\": an override can only set enabled, exposure, toolExposure", path, name);
			else {
				yyjson_mut_val *merged = yyjson_mut_val_mut_copy(CFG, base->cfg);
				yyjson_mut_obj_foreach(v, a, b, ok, ov) mset_val(CFG, merged, yyjson_mut_get_str(ok), yyjson_mut_val_mut_copy(CFG, ov));
				char *err = validate(name, merged, &http);
				if (err) add_err("%s: %s", path, err), free(err);
				else base->cfg = merged;
			}
			continue;
		}
		char *err = validate(name, v, &http);
		if (err) {
			add_err("%s: %s", path, err);
			free(err);
			continue;
		}
		char *ns = ns_of(name);
		const char *clash = NULL;
		for (size_t j = 0; j < NENT && !clash; j++) {
			char *o = ns_of(ENT[j].name);
			if (strcmp(ENT[j].name, name) && !strcmp(o, ns)) clash = ENT[j].name;
			free(o);
		}
		free(ns);
		if (clash) {
			add_err("%s: server \"%s\" conflicts with \"%s\"", path, name, clash);
			continue;
		}
		if (project && http && mobj(v, "auth")) {
			add_err("%s: server \"%s\": auth is only allowed in the global mcp.json", path, name);
			continue;
		}
		entry_t *e = entry_get(name);
		if (!e) {
			ENT = xrealloc(ENT, sizeof(entry_t) * (NENT + 1));
			e = &ENT[NENT++];
			e->name = xstrdup(name);
		} else free(e->source);
		e->source = xstrdup(path);
		e->cfg = v;
		e->project = project;
	}
}

static char *resolve_or_err(const char *value, const char *what, char **err) {
	char *r = resolve_config_value(value);
	if (!r && !*err) *err = xasprintf("Could not resolve %s", what);
	return r;
}

// Resolves values (headers, env, secrets) on the main thread: resolve_config_value is not thread-safe.
static void prepare(srv_t *s) {
	yyjson_mut_val *c = s->cfg, *k, *v;
	size_t i, n;
	s->http = mstr(c, "url") != NULL;
	s->enabled = !yyjson_mut_is_false(mobj(c, "enabled"));
	s->timeout_ms = (long)((mobj(c, "timeout") ? yyjson_mut_get_num(mobj(c, "timeout")) : DEFAULT_TIMEOUT_S) * 1000);
	free(s->description);
	s->description = mstr(c, "description") ? xstrdup(mstr(c, "description")) : NULL;
	free(s->cfg_err);
	s->cfg_err = NULL;
	if (s->http) {
		free(s->url);
		s->url = xstrdup(mstr(c, "url"));
		for (size_t j = 0; j < s->nh; j++) free(s->hn[j]), free(s->hv[j]);
		s->nh = 0;
		bool has_auth_header = false;
		yyjson_mut_obj_foreach(mobj(c, "headers"), i, n, k, v) {
			const char *hn = yyjson_mut_get_str(k);
			char *what = xasprintf("MCP server \"%s\" header \"%s\"", s->name, hn);
			char *val = resolve_or_err(yyjson_mut_get_str(v), what, &s->cfg_err);
			free(what);
			has_auth_header |= !strcasecmp(hn, "authorization");
			if (!val) continue;
			s->hn = xrealloc(s->hn, sizeof(char *) * (s->nh + 1));
			s->hv = xrealloc(s->hv, sizeof(char *) * (s->nh + 1));
			s->hn[s->nh] = xstrdup(hn);
			s->hv[s->nh++] = val;
		}
		yyjson_mut_val *au = mobj(c, "auth"), *oa = mobj(c, "oauth");
		s->auth_provider = au && mstr(au, "provider") ? xstrdup(mstr(au, "provider")) : NULL;
		s->oauth = !s->auth_provider && !has_auth_header;
		free(s->provider_token);
		s->provider_token = s->auth_provider ? auth_get_key(s->auth_provider) : NULL;
		if (oa) {
			s->client_id = mstr(oa, "clientId") ? xstrdup(mstr(oa, "clientId")) : NULL;
			if (mstr(oa, "clientSecret")) {
				char *what = xasprintf("MCP server \"%s\" oauth.clientSecret", s->name);
				s->client_secret = resolve_or_err(mstr(oa, "clientSecret"), what, &s->cfg_err);
				free(what);
			}
			s->callback_url = mstr(oa, "callbackUrl") ? xstrdup(mstr(oa, "callbackUrl")) : NULL;
			s->client_name = mstr(oa, "clientName") ? xstrdup(mstr(oa, "clientName")) : NULL;
			s->client_reg = mstr(oa, "clientRegistration") ? xstrdup(mstr(oa, "clientRegistration")) : NULL;
			s->as_metadata_url = mstr(oa, "authServerMetadataUrl") ? xstrdup(mstr(oa, "authServerMetadataUrl")) : NULL;
		}
	} else if (!s->argv) {
		char *cmd = expand_tilde(mstr(c, "command"));
		s->command = cmd;
		size_t na = 1;
		s->argv = xcalloc(yyjson_mut_arr_size(mobj(c, "args")) + 2, sizeof(char *));
		s->argv[0] = xstrdup(cmd);
		yyjson_mut_arr_foreach(mobj(c, "args"), i, n, v) s->argv[na++] = expand_tilde(yyjson_mut_get_str(v));
		// environment: inherited, with the configured values on top
		size_t ne = 0, cap = 0;
		for (char **e = environ; *e; e++) cap++;
		cap += yyjson_mut_obj_size(mobj(c, "env")) + 1;
		s->envp = xcalloc(cap, sizeof(char *));
		yyjson_mut_val *env = mobj(c, "env");
		for (char **e = environ; *e; e++) {
			size_t kl = strcspn(*e, "=");
			char *key = xstrndup(*e, kl);
			bool overridden = mobj(env, key) != NULL;
			free(key);
			if (!overridden) s->envp[ne++] = xstrdup(*e);
		}
		yyjson_mut_obj_foreach(env, i, n, k, v) {
			char *what = xasprintf("MCP server \"%s\" env \"%s\"", s->name, yyjson_mut_get_str(k));
			char *val = resolve_or_err(yyjson_mut_get_str(v), what, &s->cfg_err);
			free(what);
			if (val) s->envp[ne++] = xasprintf("%s=%s", yyjson_mut_get_str(k), val);
			free(val);
		}
		s->cwd = path_resolve(mstr(c, "cwd") ? mstr(c, "cwd") : ".", G.cwd);
	}
}

// ---------------------------------------------------------------- OAuth credentials (mcp-auth.json)

static char *store_path(void) { return path_join(G.agent_dir, "mcp-auth.json"); }

static void store_keys(srv_t *s, char **key, char **legacy) {
	*legacy = norm_url(s->url);
	*key = xasprintf("%s|%s", s->ns, *legacy);
}

static yyjson_mut_doc *store_read(bool *bad) {
	char *p = store_path();
	size_t n;
	char *s = read_file(p, &n);
	free(p);
	yyjson_mut_doc *d = yyjson_mut_doc_new(NULL);
	const char *t = s;
	if (s && n >= 3 && !memcmp(s, "\xEF\xBB\xBF", 3)) t += 3, n -= 3;
	yyjson_doc *in = s && n ? yyjson_read(t, n, 0) : NULL;
	yyjson_mut_val *root = in ? yyjson_val_mut_copy(d, yyjson_doc_get_root(in)) : NULL;
	if (in) yyjson_doc_free(in);
	bool blank = true;
	for (size_t i = 0; s && i < n; i++) blank &= isspace((unsigned char)t[i]) != 0;
	if (bad) *bad = s && !blank && !yyjson_mut_is_obj(root);
	free(s);
	if (!yyjson_mut_is_obj(root)) root = yyjson_mut_obj(d);
	yyjson_mut_doc_set_root(d, root);
	return d;
}

static void store_write(yyjson_mut_doc *d) {
	char *p = store_path();
	size_t n;
	char *s = yyjson_mut_write(d, YYJSON_WRITE_PRETTY_TWO_SPACES, &n);
	if (s) {
		char *t = xasprintf("%s\n", s);
		write_file_atomic(p, t, n + 1, 0600);
		free(t);
	}
	free(s);
	free(p);
}

// The server's state (copy, own doc) or NULL. Takes over state stored under the legacy key, like pi.
static yyjson_mut_doc *state_load(srv_t *s) {
	char *key, *legacy;
	store_keys(s, &key, &legacy);
	yyjson_mut_doc *d = store_read(NULL);
	yyjson_mut_val *root = yyjson_mut_doc_get_root(d), *st = mobj(root, key);
	if (!st && mobj(root, legacy)) {
		char *p = store_path();
		bool bad = false;
		if (file_lock(p)) {
			yyjson_mut_doc *w = store_read(&bad);
			yyjson_mut_val *wr = yyjson_mut_doc_get_root(w), *lv = mobj(wr, legacy);
			if (!bad && lv && !mobj(wr, key)) {
				yyjson_mut_obj_remove_key(wr, legacy);
				yyjson_mut_obj_add(wr, yyjson_mut_strcpy(w, key), lv);
				store_write(w);
			}
			yyjson_mut_doc_free(w);
			file_unlock(p);
		}
		free(p);
		st = mobj(root, legacy);
	}
	yyjson_mut_doc *out = NULL;
	// state stored for another URL is ignored so credentials never leak across servers
	if (yyjson_mut_is_obj(st) && mstr(st, "serverUrl") && !strcmp(mstr(st, "serverUrl"), legacy)) {
		out = yyjson_mut_doc_new(NULL);
		yyjson_mut_doc_set_root(out, yyjson_mut_val_mut_copy(out, st));
	}
	free(key);
	free(legacy);
	return out;
}

static const char *state_token(yyjson_mut_doc *st, const char *field) {
	return st ? mstr(mobj(yyjson_mut_doc_get_root(st), "tokens"), field) : NULL;
}

// Stored tokens as JSON, to notice sign-ins done by another process.
static char *tokens_snapshot(srv_t *s) {
	yyjson_mut_doc *st = state_load(s);
	char *r = st && mobj(yyjson_mut_doc_get_root(st), "tokens") ? mjson(mobj(yyjson_mut_doc_get_root(st), "tokens")) : xstrdup("null");
	if (st) yyjson_mut_doc_free(st);
	return r;
}

// Locked read-modify-write of the server's state; never writes a file that does not parse.
static bool state_save_tokens(srv_t *s, yyjson_val *tokens_resp, const char *old_refresh, const char *old_scope) {
	char *p = store_path();
	if (!file_lock(p)) {
		free(p);
		return false;
	}
	bool bad = false;
	yyjson_mut_doc *d = store_read(&bad);
	if (bad) {
		fprintf(stderr, "cpi: not modifying %s: file does not parse as a JSON object\n", p);
		yyjson_mut_doc_free(d);
		file_unlock(p);
		free(p);
		return false;
	}
	char *key, *legacy;
	store_keys(s, &key, &legacy);
	yyjson_mut_val *root = yyjson_mut_doc_get_root(d), *st = mobj(root, key);
	if (!yyjson_mut_is_obj(st) || !mstr(st, "serverUrl") || strcmp(mstr(st, "serverUrl"), legacy)) {
		st = yyjson_mut_obj(d);
		mset_str(d, st, "serverUrl", legacy);
		mset_val(d, root, key, st);
	}
	// { refresh_token: <old>, ...response } with the old scope when the response has none (RFC 6749 §6)
	yyjson_mut_val *t = yyjson_mut_obj(d);
	mset_str(d, t, "refresh_token", old_refresh);
	static const char *fields[] = {"access_token", "token_type", "expires_in", "scope", "refresh_token", "id_token", NULL};
	for (int i = 0; fields[i]; i++) {
		yyjson_val *v = yyjson_obj_get(tokens_resp, fields[i]);
		if (!v || yyjson_is_null(v) || (yyjson_is_str(v) && !*yyjson_get_str(v))) continue;
		if (!strcmp(fields[i], "expires_in") && yyjson_is_str(v)) mset_real(d, t, "expires_in", atof(yyjson_get_str(v)));
		else mset_val(d, t, fields[i], yyjson_val_mut_copy(d, v));
	}
	if (!mobj(t, "scope") && old_scope) mset_str(d, t, "scope", old_scope);
	mset_val(d, st, "tokens", t);
	yyjson_mut_val *ex = mobj(t, "expires_in");
	if (ex && yyjson_mut_is_num(ex)) mset_int(d, st, "tokensExpireAt", now_ms() + (int64_t)(yyjson_mut_get_num(ex) * 1000));
	else yyjson_mut_obj_remove_key(st, "tokensExpireAt");
	store_write(d);
	yyjson_mut_doc_free(d);
	file_unlock(p);
	free(p);
	free(key);
	free(legacy);
	return true;
}

static bool remove_credentials(srv_t *s) {
	char *p = store_path();
	if (!file_lock(p)) {
		free(p);
		return false;
	}
	bool bad = false, removed = false;
	yyjson_mut_doc *d = store_read(&bad);
	char *key, *legacy;
	store_keys(s, &key, &legacy);
	yyjson_mut_val *root = yyjson_mut_doc_get_root(d);
	const char *k = mobj(root, key) ? key : mobj(root, legacy) ? legacy : NULL;
	if (!bad && k) {
		yyjson_mut_obj_remove_key(root, k);
		store_write(d);
		removed = true;
	}
	yyjson_mut_doc_free(d);
	file_unlock(p);
	free(p);
	free(key);
	free(legacy);
	return removed;
}

// Whether pi's Client ID Metadata Documents may identify the client (pi's offersClientMetadataDocument).
static bool cimd_allowed(srv_t *s) {
	const char *reg = s->client_reg ? s->client_reg : "auto";
	if (!strcmp(reg, "cimd")) return true;
	if (strcmp(reg, "auto") || s->client_id || s->client_name) return false;
	if (!s->callback_url) return true;
	const char *h = strstr(s->callback_url, "://");
	if (!h || str_starts(h + 3, "[::1]")) return false;
	const char *path = strchr(h + 3, '/');
	return path && !strcmp(path, "/callback");
}

static bool arr_has(yyjson_val *a, const char *s) {
	yyjson_val *x;
	size_t i, n;
	yyjson_arr_foreach(a, i, n, x) if (yyjson_is_str(x) && !strcmp(yyjson_get_str(x), s)) return true;
	return false;
}

// Refresh the stored tokens after `stale` expired or was rejected. Returns true when usable tokens are
// stored (refreshed here or by another process). Never deletes credentials.
static bool oauth_refresh(srv_t *s, const char *stale) {
	char *key, *legacy;
	store_keys(s, &key, &legacy);
	unsigned char h[32];
	SHA256((const unsigned char *)key, strlen(key), h);
	char *hx = hex(h, 8), *lockname = xasprintf("mcp-auth-refresh-%s", hx), *lockpath = path_join(G.agent_dir, lockname);
	free(hx);
	free(lockname);
	bool ok = false;
	// pi: refresh lock stale after 20s, waited for up to 25s
	if (!file_lock_ex(lockpath, 20000, 25000, 100)) goto out_nolock;
	yyjson_mut_doc *st = state_load(s);
	const char *cur = state_token(st, "access_token"), *rt = state_token(st, "refresh_token");
	if ((cur || stale) && (!cur || !stale || strcmp(cur, stale))) {
		ok = cur != NULL; // another process refreshed or signed in meanwhile
		goto out;
	}
	if (!rt) goto out;
	yyjson_mut_val *root = yyjson_mut_doc_get_root(st), *disc = mobj(root, "discovery");
	char *meta_json = NULL;
	if (s->as_metadata_url) {
		hdr_t hd[] = {{"Accept", "application/json"}};
		http_resp_t r;
		if (http_request("GET", s->as_metadata_url, hd, 1, NULL, 15000, &r, NULL)) {
			if (r.status >= 200 && r.status < 300) meta_json = xstrdup(r.body);
			http_resp_free(&r);
		}
	} else if (mobj(disc, "authorizationServerMetadata")) meta_json = mjson(mobj(disc, "authorizationServerMetadata"));
	yyjson_doc *md = meta_json ? yyjson_read(meta_json, strlen(meta_json), 0) : NULL;
	free(meta_json);
	yyjson_val *meta = yyjson_doc_get_root(md);
	const char *token_ep = jstr(meta, "token_endpoint");
	if (!token_ep || (!str_starts(token_ep, "https://") && !url_host_is_loopback(token_ep))) {
		if (md) yyjson_doc_free(md);
		goto out;
	}
	// client: configured, stored (dynamic registration), or pi's Client ID Metadata Document
	yyjson_mut_val *ci = mobj(root, "clientInformation");
	char *cid = NULL;
	const char *secret = NULL, *hinted = NULL;
	if (s->client_id) cid = xstrdup(s->client_id), secret = s->client_secret;
	else if (mstr(ci, "client_id")) cid = xstrdup(mstr(ci, "client_id")), secret = mstr(ci, "client_secret"), hinted = mstr(ci, "token_endpoint_auth_method");
	else if (cimd_allowed(s) && yyjson_is_true(yyjson_obj_get(meta, "client_id_metadata_document_supported")) &&
	         arr_has(yyjson_obj_get(meta, "token_endpoint_auth_methods_supported"), "none")) {
		if (yyjson_is_true(yyjson_obj_get(meta, "authorization_response_iss_parameter_supported"))) cid = xstrdup(PI_CIMD_BASE "/client.json");
		else {
			unsigned char d[32];
			SHA256((const unsigned char *)legacy, strlen(legacy), d);
			char *cb = b64url(d, 9);
			cid = xasprintf(PI_CIMD_BASE "/%s/client.json", cb);
			free(cb);
		}
	}
	if (!cid) {
		yyjson_doc_free(md);
		goto out;
	}
	// pi's selectClientAuthMethod
	yyjson_val *sup = yyjson_obj_get(meta, "token_endpoint_auth_methods_supported");
	size_t nsup = yyjson_arr_size(sup);
	const char *method;
	if (hinted && (!strcmp(hinted, "client_secret_basic") || !strcmp(hinted, "client_secret_post") || !strcmp(hinted, "none")) &&
	    (!nsup || arr_has(sup, hinted)))
		method = hinted;
	else if (!nsup) method = secret ? "client_secret_basic" : "none";
	else if (secret && arr_has(sup, "client_secret_basic")) method = "client_secret_basic";
	else if (secret && arr_has(sup, "client_secret_post")) method = "client_secret_post";
	else if (arr_has(sup, "none")) method = "none";
	else method = secret ? "client_secret_post" : "none";
	sb_t body = {0};
	char *e1 = form_enc(rt);
	sb_printf(&body, "grant_type=refresh_token&refresh_token=%s", e1);
	free(e1);
	const char *resource = mstr(mobj(disc, "resourceMetadata"), "resource");
	if (resource) {
		char *e2 = form_enc(resource);
		sb_printf(&body, "&resource=%s", e2);
		free(e2);
	}
	char *basic = NULL;
	if (!strcmp(method, "client_secret_basic") && secret) {
		char *pair = xasprintf("%s:%s", cid, secret);
		unsigned char *b = xmalloc(strlen(pair) * 2 + 4);
		EVP_EncodeBlock(b, (const unsigned char *)pair, (int)strlen(pair));
		basic = xasprintf("Basic %s", b);
		free(b);
		free(pair);
	} else {
		char *e3 = form_enc(cid);
		sb_printf(&body, "&client_id=%s", e3);
		free(e3);
		if (!strcmp(method, "client_secret_post") && secret) {
			char *e4 = form_enc(secret);
			sb_printf(&body, "&client_secret=%s", e4);
			free(e4);
		}
	}
	hdr_t hd[] = {{"Accept", "application/json"}, {"content-type", "application/x-www-form-urlencoded"}, {"Authorization", basic}};
	http_resp_t r;
	char *terr = NULL;
	char *old_scope = state_token(st, "scope") ? xstrdup(state_token(st, "scope")) : NULL;
	if (http_request("POST", token_ep, hd, basic ? 3 : 2, body.s, 15000, &r, &terr)) {
		yyjson_doc *td = r.body ? yyjson_read(r.body, strlen(r.body), 0) : NULL;
		yyjson_val *tv = yyjson_doc_get_root(td);
		if (r.status >= 200 && r.status < 300 && yyjson_is_obj(tv) && !jstr(tv, "error") && jstr(tv, "access_token") &&
		    *jstr(tv, "access_token") && jstr(tv, "token_type"))
			ok = state_save_tokens(s, tv, rt, old_scope);
		if (td) yyjson_doc_free(td);
		http_resp_free(&r);
	}
	free(terr);
	free(old_scope);
	free(basic);
	sb_free(&body);
	free(cid);
	yyjson_doc_free(md);
out:
	if (st) yyjson_mut_doc_free(st);
	file_unlock(lockpath);
out_nolock:
	free(lockpath);
	free(key);
	free(legacy);
	return ok;
}

// Access token for the next request, refreshed first when about to expire.
static char *oauth_token(srv_t *s) {
	yyjson_mut_doc *st = state_load(s);
	if (!st) return NULL;
	yyjson_mut_val *exp = mobj(yyjson_mut_doc_get_root(st), "tokensExpireAt");
	const char *tok = state_token(st, "access_token");
	bool expired = exp && yyjson_mut_is_num(exp) && yyjson_mut_get_num(exp) - REFRESH_SKEW_MS <= (double)now_ms();
	char *r = tok ? xstrdup(tok) : NULL;
	bool refresh = expired && state_token(st, "refresh_token");
	yyjson_mut_doc_free(st);
	if (!refresh) return r;
	// failures fall through: the request goes out with the old token and a 401 decides
	oauth_refresh(s, r);
	free(r);
	st = state_load(s);
	r = state_token(st, "access_token") ? xstrdup(state_token(st, "access_token")) : NULL;
	if (st) yyjson_mut_doc_free(st);
	return r;
}

// ---------------------------------------------------------------- JSON-RPC message handling

static bool id_is(yyjson_val *id, long want) {
	return yyjson_is_int(id) ? yyjson_get_sint(id) == want : yyjson_is_real(id) && yyjson_get_real(id) == (double)want;
}

static void fmt_num(sb_t *b, yyjson_val *v) {
	double d = yyjson_get_num(v);
	if (d == floor(d) && fabs(d) < 1e15) sb_printf(b, "%lld", (long long)d);
	else sb_printf(b, "%g", d);
}

static bool stdio_write(srv_t *s, const char *json);

// Handles one incoming message. Returns true when it is the response to `want` (caller keeps the doc).
static bool handle_msg(srv_t *s, yyjson_val *m, long want, ropts_t *o, double *deadline) {
	yyjson_val *id = yyjson_obj_get(m, "id");
	const char *method = jstr(m, "method");
	if (!method) return id && id_is(id, want) && (yyjson_obj_get(m, "result") || yyjson_obj_get(m, "error"));
	yyjson_val *params = yyjson_obj_get(m, "params");
	if (id) {
		// requests from the server: ping and roots/list (we advertise roots); others are not supported
		if (s->http) return false; // ponytail: server-to-client requests over HTTP are not answered
		yyjson_mut_doc *d = yyjson_mut_doc_new(NULL);
		yyjson_mut_val *r = yyjson_mut_obj(d);
		mset_str(d, r, "jsonrpc", "2.0");
		mset_val(d, r, "id", yyjson_val_mut_copy(d, id));
		if (!strcmp(method, "ping")) mset_val(d, r, "result", yyjson_mut_obj(d));
		else if (!strcmp(method, "roots/list")) {
			yyjson_mut_val *res = yyjson_mut_obj(d), *roots = yyjson_mut_arr(d), *root = yyjson_mut_obj(d);
			char *uri = xasprintf("file://%s", G.cwd);
			mset_str(d, root, "uri", uri);
			mset_str(d, root, "name", path_basename(G.cwd));
			free(uri);
			yyjson_mut_arr_append(roots, root);
			mset_val(d, res, "roots", roots);
			mset_val(d, r, "result", res);
		} else {
			yyjson_mut_val *err = yyjson_mut_obj(d);
			mset_int(d, err, "code", -32601);
			char *msg = xasprintf("Method not found: %s", method);
			mset_str(d, err, "message", msg);
			free(msg);
			mset_val(d, r, "error", err);
		}
		char *j = mjson(r);
		stdio_write(s, j);
		free(j);
		yyjson_mut_doc_free(d);
		return false;
	}
	if (!strcmp(method, "notifications/progress") && id_is(yyjson_obj_get(params, "progressToken"), want) && o && o->on_progress) {
		// progress resets the request timeout
		if (deadline && *deadline) *deadline = mono_ms() + o->timeout_ms;
		sb_t b = {0};
		if (jstr(params, "message")) sb_puts(&b, jstr(params, "message"));
		else {
			sb_puts(&b, "Progress ");
			fmt_num(&b, yyjson_obj_get(params, "progress"));
			if (yyjson_obj_get(params, "total")) sb_putc(&b, '/'), fmt_num(&b, yyjson_obj_get(params, "total"));
		}
		o->on_progress(o->ud, b.s);
		sb_free(&b);
	}
	return false;
}

// ---------------------------------------------------------------- stdio transport

static char *stderr_tail(srv_t *s) {
	if (s->err_fd < 0) return NULL;
	off_t end = lseek(s->err_fd, 0, SEEK_END);
	if (end <= 0) return NULL;
	size_t n = end > 2000 ? 2000 : (size_t)end;
	char *b = xcalloc(n + 1, 1);
	ssize_t r = pread(s->err_fd, b, n, end - (off_t)n);
	if (r <= 0) {
		free(b);
		return NULL;
	}
	b[r] = 0;
	char *t = trimmed(b);
	free(b);
	return t;
}

static bool stdio_write(srv_t *s, const char *json) {
	if (s->in_fd < 0) return false;
	char *line = xasprintf("%s\n", json);
	size_t n = strlen(line), off = 0;
	while (off < n) {
		ssize_t w = write(s->in_fd, line + off, n - off);
		if (w < 0 && errno == EINTR) continue;
		if (w <= 0) break;
		off += (size_t)w;
	}
	free(line);
	return off == n;
}

static void stdio_close(srv_t *s, bool wait) {
	if (s->in_fd >= 0) close(s->in_fd);
	s->in_fd = -1;
	if (s->pid > 0) {
		// close stdin and let the server exit, then SIGTERM the process group, then SIGKILL
		int st;
		double t0 = mono_ms();
		while (wait && waitpid(s->pid, &st, WNOHANG) == 0 && mono_ms() - t0 < 500) usleep(10000);
		kill(-s->pid, SIGTERM);
		while (wait && waitpid(s->pid, &st, WNOHANG) == 0 && mono_ms() - t0 < 2500) usleep(10000);
		kill(-s->pid, SIGKILL);
		waitpid(s->pid, &st, 0);
		s->pid = 0;
	}
	if (s->out_fd >= 0) close(s->out_fd);
	s->out_fd = -1;
	sb_free(&s->rbuf);
}

static bool stdio_start(srv_t *s, merr_t *e) {
	int in[2], out[2], ex[2];
	if (pipe2(in, O_CLOEXEC) || pipe2(out, O_CLOEXEC) || pipe2(ex, O_CLOEXEC)) {
		merr_set(e, E_NET, 0, xasprintf("pipe: %s", strerror(errno)));
		return false;
	}
	if (s->err_fd >= 0) close(s->err_fd);
	s->err_fd = memfd_create("cpi-mcp-stderr", MFD_CLOEXEC);
	pid_t pid = fork();
	if (pid == 0) {
		setsid();
		signal(SIGPIPE, SIG_DFL);
		signal(SIGINT, SIG_DFL);
		dup2(in[0], 0);
		dup2(out[1], 1);
		if (s->err_fd >= 0) dup2(s->err_fd, 2);
		if (chdir(s->cwd)) {
			int er = errno;
			(void)!write(ex[1], &er, sizeof er);
			_exit(127);
		}
		execvpe(s->argv[0], s->argv, s->envp);
		int er = errno;
		(void)!write(ex[1], &er, sizeof er);
		_exit(127);
	}
	close(in[0]);
	close(out[1]);
	close(ex[1]);
	int er = 0;
	ssize_t r = pid > 0 ? read(ex[0], &er, sizeof er) : -1;
	close(ex[0]);
	if (pid < 0 || r == (ssize_t)sizeof er) {
		if (pid > 0) waitpid(pid, NULL, 0);
		close(in[1]);
		close(out[0]);
		const char *name = er ? strerrorname_np(er) : NULL;
		merr_set(e, E_NET, 0, xasprintf("spawn %s %s", s->command, name ? name : strerror(errno)));
		return false;
	}
	s->pid = pid;
	s->in_fd = in[1];
	s->out_fd = out[0];
	fcntl(s->out_fd, F_SETFL, fcntl(s->out_fd, F_GETFL) | O_NONBLOCK);
	return true;
}

static bool abort_check(ropts_t *o, double *deadline, merr_t *e) {
	if (atomic_load(&g_shutdown) || (o && o->should_abort && o->should_abort(o->ud))) {
		merr_set(e, E_ABORT, 0, xstrdup("MCP request aborted"));
		return true;
	}
	if (deadline && *deadline && mono_ms() > *deadline) {
		merr_set(e, E_TIMEOUT, 0, xasprintf("MCP request timed out after %ldms", o ? o->timeout_ms : 0));
		return true;
	}
	return false;
}

// Waits for the response to `want`; returns its doc or NULL (e set).
static yyjson_doc *stdio_wait(srv_t *s, long want, ropts_t *o, double *deadline, merr_t *e) {
	for (;;) {
		char *nl;
		while (s->rbuf.len && (nl = memchr(s->rbuf.s, '\n', s->rbuf.len))) {
			size_t len = (size_t)(nl - s->rbuf.s);
			size_t ll = len && s->rbuf.s[len - 1] == '\r' ? len - 1 : len;
			yyjson_doc *d = ll ? yyjson_read(s->rbuf.s, ll, 0) : NULL;
			memmove(s->rbuf.s, nl + 1, s->rbuf.len - len - 1);
			s->rbuf.len -= len + 1;
			s->rbuf.s[s->rbuf.len] = 0;
			if (!d) continue;
			if (yyjson_is_obj(yyjson_doc_get_root(d)) && handle_msg(s, yyjson_doc_get_root(d), want, o, deadline)) return d;
			yyjson_doc_free(d);
		}
		if (abort_check(o, deadline, e)) return NULL;
		struct pollfd pf = {.fd = s->out_fd, .events = POLLIN};
		if (poll(&pf, 1, 50) <= 0) continue;
		char buf[65536];
		ssize_t r = read(s->out_fd, buf, sizeof buf);
		if (r < 0 && (errno == EAGAIN || errno == EINTR)) continue;
		if (r <= 0) {
			merr_set(e, E_CLOSED, 0, xstrdup("MCP connection closed"));
			return NULL;
		}
		sb_putn(&s->rbuf, buf, (size_t)r);
		if (s->rbuf.len > MAX_MESSAGE_BYTES) {
			merr_set(e, E_CLOSED, 0, xasprintf("MCP message exceeds %d bytes", MAX_MESSAGE_BYTES));
			return NULL;
		}
	}
}

// ---------------------------------------------------------------- streamable HTTP transport

typedef struct {
	srv_t *s;
	CURL *c;
	long status, want;
	char *ctype, *session, *www;
	sb_t body, line, data;
	char *event;
	bool sse_cr, stop;
	ropts_t *o;
	double *deadline;
	yyjson_doc *resp;
} xfer_t;

static size_t on_header(char *p, size_t sz, size_t n, void *ud) {
	xfer_t *x = ud;
	size_t len = sz * n;
	if (len >= 5 && !strncmp(p, "HTTP/", 5)) {
		free(x->ctype), free(x->session), free(x->www);
		x->ctype = x->session = x->www = NULL;
		return len;
	}
	char *colon = memchr(p, ':', len);
	if (!colon) return len;
	size_t kl = (size_t)(colon - p);
	const char *v = colon + 1;
	while (v < p + len && (*v == ' ' || *v == '\t')) v++;
	size_t vl = (size_t)(p + len - v);
	while (vl && (v[vl - 1] == '\r' || v[vl - 1] == '\n' || v[vl - 1] == ' ')) vl--;
	if (kl == 12 && !strncasecmp(p, "content-type", 12)) {
		free(x->ctype);
		x->ctype = xstrndup(v, strcspn(v, ";") < vl ? strcspn(v, ";") : vl);
		for (char *q = x->ctype; *q; q++) *q = (char)tolower((unsigned char)*q);
		char *t = trimmed(x->ctype);
		free(x->ctype);
		x->ctype = t;
	} else if (kl == 14 && !strncasecmp(p, "mcp-session-id", 14)) {
		free(x->session);
		x->session = xstrndup(v, vl);
	} else if (kl == 16 && !strncasecmp(p, "www-authenticate", 16)) {
		free(x->www);
		x->www = xstrndup(v, vl);
	}
	return len;
}

static void sse_dispatch(xfer_t *x) {
	if (x->data.len && (!x->event || !strcmp(x->event, "message"))) {
		yyjson_doc *d = yyjson_read(x->data.s, x->data.len, 0);
		if (d && yyjson_is_obj(yyjson_doc_get_root(d)) && handle_msg(x->s, yyjson_doc_get_root(d), x->want, x->o, x->deadline)) {
			x->resp = d;
			x->stop = true;
		} else if (d) yyjson_doc_free(d);
	}
	sb_free(&x->data);
	free(x->event);
	x->event = NULL;
}

static void sse_line(xfer_t *x, const char *line, size_t n) {
	if (!n) return sse_dispatch(x);
	if (line[0] == ':') return;
	const char *colon = memchr(line, ':', n);
	size_t fl = colon ? (size_t)(colon - line) : n;
	const char *v = colon ? colon + 1 : line + n;
	if (v < line + n && *v == ' ') v++;
	size_t vl = (size_t)(line + n - v);
	if (fl == 4 && !strncmp(line, "data", 4)) {
		if (x->data.s) sb_putc(&x->data, '\n');
		else sb_puts(&x->data, "");
		sb_putn(&x->data, v, vl);
	} else if (fl == 5 && !strncmp(line, "event", 5)) {
		free(x->event);
		x->event = xstrndup(v, vl);
	}
}

static size_t on_body(char *p, size_t sz, size_t n, void *ud) {
	xfer_t *x = ud;
	size_t len = sz * n;
	if (!x->status) curl_easy_getinfo(x->c, CURLINFO_RESPONSE_CODE, &x->status);
	bool ok = x->status >= 200 && x->status < 300;
	if (ok && x->want >= 0 && x->ctype && !strcmp(x->ctype, "text/event-stream")) {
		for (size_t i = 0; i < len && !x->stop; i++) {
			char ch = p[i];
			if (x->sse_cr) {
				x->sse_cr = false;
				if (ch == '\n') continue;
			}
			if (ch == '\r' || ch == '\n') {
				sse_line(x, x->line.s ? x->line.s : "", x->line.len);
				x->line.len = 0;
				if (x->line.s) x->line.s[0] = 0;
				x->sse_cr = ch == '\r';
			} else sb_putc(&x->line, ch);
		}
		return x->stop ? 0 : len;
	}
	if (x->body.len < (ok ? MAX_MESSAGE_BYTES : 8192)) sb_putn(&x->body, p, len);
	return len;
}

static int perform(CURL *c, ropts_t *o, double *deadline, merr_t *e) {
	CURLM *m = curl_multi_init();
	curl_multi_add_handle(m, c);
	int running = 1, kind = E_NONE;
	for (;;) {
		curl_multi_perform(m, &running);
		if (!running) break;
		curl_multi_poll(m, NULL, 0, 50, NULL);
		if (abort_check(o, deadline, e)) {
			kind = e->kind;
			break;
		}
	}
	CURLcode res = CURLE_OK;
	CURLMsg *msg;
	int q;
	while (!kind && (msg = curl_multi_info_read(m, &q)))
		if (msg->msg == CURLMSG_DONE) res = msg->data.result;
	curl_multi_remove_handle(m, c);
	curl_multi_cleanup(m);
	if (!kind && res != CURLE_OK && res != CURLE_WRITE_ERROR) {
		merr_set(e, E_NET, 0, xasprintf("fetch failed: %s", curl_easy_strerror(res)));
		kind = E_NET;
	}
	return kind;
}

static void xfer_free(xfer_t *x) {
	free(x->ctype), free(x->session), free(x->www), free(x->event);
	sb_free(&x->body), sb_free(&x->line), sb_free(&x->data);
}

static struct curl_slist *http_headers(srv_t *s, const char *accept, const char *token) {
	struct curl_slist *l = NULL;
	char *line;
	for (size_t i = 0; i < s->nh; i++) {
		// configured headers, replaced by the transport's own below
		if (!strcasecmp(s->hn[i], "accept") || !strcasecmp(s->hn[i], "content-type") || !strcasecmp(s->hn[i], "mcp-session-id") ||
		    !strcasecmp(s->hn[i], "mcp-protocol-version") || (token && !strcasecmp(s->hn[i], "authorization")))
			continue;
		line = xasprintf("%s: %s", s->hn[i], s->hv[i]);
		l = curl_slist_append(l, line);
		free(line);
	}
	if (accept) {
		line = xasprintf("accept: %s", accept);
		l = curl_slist_append(l, line);
		free(line);
		l = curl_slist_append(l, "content-type: application/json");
	}
	if (s->session_id) {
		line = xasprintf("Mcp-Session-Id: %s", s->session_id);
		l = curl_slist_append(l, line);
		free(line);
	}
	if (s->proto) {
		line = xasprintf("MCP-Protocol-Version: %s", s->proto);
		l = curl_slist_append(l, line);
		free(line);
	}
	if (token) {
		line = xasprintf("Authorization: Bearer %s", token);
		l = curl_slist_append(l, line);
		free(line);
	}
	return curl_slist_append(l, "Expect:");
}

static bool needs_authz(xfer_t *x) {
	return x->status == 401 || (x->status == 403 && x->www && strcasestr(x->www, "insufficient_scope"));
}

// POST one message. For requests (want >= 0) returns the response doc; for notifications returns NULL with e->kind == E_NONE.
static yyjson_doc *http_post(srv_t *s, const char *json, const char *method, long want, ropts_t *o, double *deadline, merr_t *e) {
	xfer_t x;
	for (int attempt = 0;; attempt++) {
		char *token = s->oauth ? oauth_token(s) : s->provider_token ? xstrdup(s->provider_token) : NULL;
		free(s->last_token);
		s->last_token = token ? xstrdup(token) : NULL;
		memset(&x, 0, sizeof x);
		x.s = s, x.want = want, x.o = o, x.deadline = deadline;
		x.c = curl_easy_init();
		struct curl_slist *hl = http_headers(s, "application/json, text/event-stream", token);
		curl_easy_setopt(x.c, CURLOPT_URL, s->url);
		curl_easy_setopt(x.c, CURLOPT_HTTPHEADER, hl);
		curl_easy_setopt(x.c, CURLOPT_POSTFIELDS, json);
		curl_easy_setopt(x.c, CURLOPT_NOSIGNAL, 1L);
		curl_easy_setopt(x.c, CURLOPT_FOLLOWLOCATION, 1L);
		curl_easy_setopt(x.c, CURLOPT_ACCEPT_ENCODING, "");
		curl_easy_setopt(x.c, CURLOPT_CONNECTTIMEOUT_MS, 30000L);
		curl_easy_setopt(x.c, CURLOPT_HEADERFUNCTION, on_header);
		curl_easy_setopt(x.c, CURLOPT_HEADERDATA, &x);
		curl_easy_setopt(x.c, CURLOPT_WRITEFUNCTION, on_body);
		curl_easy_setopt(x.c, CURLOPT_WRITEDATA, &x);
		int k = perform(x.c, o, deadline, e);
		if (!x.status) curl_easy_getinfo(x.c, CURLINFO_RESPONSE_CODE, &x.status);
		curl_slist_free_all(hl);
		curl_easy_cleanup(x.c);
		if (k) {
			free(token);
			if (x.resp) yyjson_doc_free(x.resp);
			xfer_free(&x);
			return NULL;
		}
		if (attempt == 0 && s->oauth && needs_authz(&x)) {
			// a refresh keeps the granted scope, so more scope needs a new sign-in
			bool more_scope = x.www && strcasestr(x.www, "insufficient_scope");
			bool refreshed = !more_scope && oauth_refresh(s, token);
			free(token);
			if (x.resp) yyjson_doc_free(x.resp);
			xfer_free(&x);
			if (refreshed) continue;
			merr_set(e, E_AUTH, 401, xstrdup("MCP server requires authentication"));
			return NULL;
		}
		free(token);
		break;
	}
	yyjson_doc *resp = x.resp;
	x.resp = NULL;
	if (x.status < 200 || x.status >= 300) {
		if (x.status == 401) merr_set(e, s->oauth || s->auth_provider ? E_AUTH : E_HTTP, 401, xstrdup("MCP server requires authentication"));
		else if (x.status == 404 && s->session_id) merr_set(e, E_SESSION, 404, xstrdup("MCP session expired"));
		else {
			char *t = trimmed(x.body.s);
			size_t tl = t ? strlen(t) : 0;
			merr_set(e, E_HTTP, x.status,
			         tl > 500 ? xasprintf("MCP HTTP request failed with status %ld: %.497s...", x.status, t)
			         : tl     ? xasprintf("MCP HTTP request failed with status %ld: %s", x.status, t)
			                  : xasprintf("MCP HTTP request failed with status %ld", x.status));
			free(t);
		}
		if (resp) yyjson_doc_free(resp);
		xfer_free(&x);
		return NULL;
	}
	if (x.session) {
		free(s->session_id);
		s->session_id = xstrdup(x.session);
	}
	if (want < 0) {
		xfer_free(&x);
		return NULL;
	}
	if (!resp) {
		if (x.status == 202 || x.status == 204)
			merr_set(e, E_HTTP, x.status, xasprintf("MCP server accepted request %s without a response", method));
		else if (x.ctype && !strcmp(x.ctype, "application/json")) {
			yyjson_doc *d = x.body.s ? yyjson_read(x.body.s, x.body.len, 0) : NULL;
			yyjson_val *root = yyjson_doc_get_root(d);
			yyjson_val *items[1] = {root}, *it;
			size_t i, n;
			if (yyjson_is_arr(root)) {
				yyjson_arr_foreach(root, i, n, it) if (yyjson_is_obj(it) && handle_msg(s, it, want, o, deadline)) {
					// re-root the matching response in its own doc
					char *j = ijson(it);
					resp = yyjson_read(j, strlen(j), 0);
					free(j);
					break;
				}
				yyjson_doc_free(d);
			} else if (yyjson_is_obj(items[0]) && handle_msg(s, items[0], want, o, deadline)) resp = d;
			else if (d) yyjson_doc_free(d);
			if (!resp) merr_set(e, E_RPC, 0, xstrdup(d ? "MCP server sent no response to the request" : "Invalid JSON in MCP response"));
		} else if (x.ctype && !strcmp(x.ctype, "text/event-stream"))
			merr_set(e, E_RPC, 0, xstrdup("MCP response stream failed: stream ended without a response"));
		else merr_set(e, E_HTTP, x.status, xasprintf("Unsupported MCP response content type: %s", x.ctype ? x.ctype : "missing"));
	}
	xfer_free(&x);
	return resp;
}

static void http_close(srv_t *s) {
	if (s->session_id) {
		// best effort: the session expires on the server anyway
		CURL *c = curl_easy_init();
		struct curl_slist *hl = http_headers(s, NULL, s->last_token);
		sb_t sink = {0};
		curl_easy_setopt(c, CURLOPT_URL, s->url);
		curl_easy_setopt(c, CURLOPT_CUSTOMREQUEST, "DELETE");
		curl_easy_setopt(c, CURLOPT_HTTPHEADER, hl);
		curl_easy_setopt(c, CURLOPT_NOSIGNAL, 1L);
		curl_easy_setopt(c, CURLOPT_TIMEOUT_MS, 1000L);
		curl_easy_setopt(c, CURLOPT_WRITEFUNCTION, on_body);
		xfer_t x = {.s = s, .c = c, .want = -1};
		curl_easy_setopt(c, CURLOPT_WRITEDATA, &x);
		curl_easy_perform(c);
		xfer_free(&x);
		sb_free(&sink);
		curl_slist_free_all(hl);
		curl_easy_cleanup(c);
	}
	free(s->session_id);
	free(s->proto);
	s->session_id = s->proto = NULL;
}

static void transport_close(srv_t *s, bool wait) {
	if (s->http) http_close(s);
	else stdio_close(s, wait);
}

// ---------------------------------------------------------------- requests

static char *encode_msg(yyjson_mut_doc *d, long id, const char *method, yyjson_mut_val *params) {
	yyjson_mut_val *m = yyjson_mut_obj(d);
	mset_str(d, m, "jsonrpc", "2.0");
	if (id >= 0) mset_int(d, m, "id", id);
	mset_str(d, m, "method", method);
	if (params) mset_val(d, m, "params", params);
	return mjson(m);
}

static void send_notification(srv_t *s, const char *method, yyjson_mut_doc *d, yyjson_mut_val *params, merr_t *e) {
	char *j = encode_msg(d, -1, method, params);
	if (s->http) {
		double dl = mono_ms() + s->timeout_ms;
		ropts_t o = {.timeout_ms = s->timeout_ms};
		http_post(s, j, method, -1, &o, &dl, e);
	} else if (!stdio_write(s, j)) merr_set(e, E_CLOSED, 0, xstrdup("MCP connection closed"));
	free(j);
}

// Sends a request and returns the `result` (in *doc, which the caller frees), or NULL with e set.
static yyjson_val *request(srv_t *s, const char *method, yyjson_mut_doc *d, yyjson_mut_val *params, ropts_t *o, yyjson_doc **doc, merr_t *e) {
	*doc = NULL;
	long id = ++s->next_id;
	if (o && o->on_progress) {
		if (!params) params = yyjson_mut_obj(d);
		yyjson_mut_val *meta = mobj(params, "_meta");
		if (!yyjson_mut_is_obj(meta)) {
			meta = yyjson_mut_obj(d);
			mset_val(d, params, "_meta", meta);
		}
		mset_int(d, meta, "progressToken", id);
	}
	char *j = encode_msg(d, id, method, params);
	double deadline = mono_ms() + (o && o->timeout_ms ? o->timeout_ms : s->timeout_ms);
	ropts_t def = {.timeout_ms = s->timeout_ms};
	if (!o) o = &def;
	yyjson_doc *r = NULL;
	if (s->http) r = http_post(s, j, method, id, o, &deadline, e);
	else if (!stdio_write(s, j)) merr_set(e, E_CLOSED, 0, xstrdup("MCP connection closed"));
	else r = stdio_wait(s, id, o, &deadline, e);
	free(j);
	if (!r) {
		if (e->kind == E_TIMEOUT || e->kind == E_ABORT) {
			yyjson_mut_doc *cd = yyjson_mut_doc_new(NULL);
			yyjson_mut_val *p = yyjson_mut_obj(cd);
			mset_int(cd, p, "requestId", id);
			if (e->kind == E_TIMEOUT) mset_str(cd, p, "reason", "Request timed out");
			merr_t ce = {0};
			if (!atomic_load(&g_shutdown)) send_notification(s, "notifications/cancelled", cd, p, &ce);
			free(ce.msg);
			yyjson_mut_doc_free(cd);
		}
		return NULL;
	}
	yyjson_val *root = yyjson_doc_get_root(r), *err = yyjson_obj_get(root, "error");
	if (err) {
		merr_set(e, E_RPC, (long)jnum(err, "code", 0), xstrdup(jstr(err, "message") ? jstr(err, "message") : "MCP error"));
		yyjson_doc_free(r);
		return NULL;
	}
	*doc = r;
	return yyjson_obj_get(root, "result");
}

// ---------------------------------------------------------------- connecting

static void set_error(srv_t *s, char *msg) {
	free(s->error);
	s->error = msg;
}

static bool connect_once(srv_t *s, ropts_t *o, merr_t *e) {
	if (s->cfg_err) {
		merr_set(e, E_NET, 0, xstrdup(s->cfg_err));
		return false;
	}
	s->next_id = 0;
	free(s->session_id), free(s->proto);
	s->session_id = s->proto = NULL;
	if (!s->http && !stdio_start(s, e)) return false;
	yyjson_mut_doc *d = yyjson_mut_doc_new(NULL);
	yyjson_mut_val *p = yyjson_mut_obj(d), *caps = yyjson_mut_obj(d), *ci = yyjson_mut_obj(d);
	mset_str(d, p, "protocolVersion", PROTOCOL_VERSION);
	mset_val(d, caps, "roots", yyjson_mut_obj(d));
	mset_val(d, p, "capabilities", caps);
	mset_str(d, ci, "name", "cpi");
	mset_str(d, ci, "version", CPI_VERSION);
	mset_val(d, p, "clientInfo", ci);
	ropts_t ro = o ? *o : (ropts_t){0};
	ro.on_progress = NULL;
	ro.timeout_ms = s->timeout_ms;
	yyjson_doc *rd;
	yyjson_val *res = request(s, "initialize", d, p, &ro, &rd, e);
	yyjson_mut_doc_free(d);
	bool ok = false;
	yyjson_doc *tools_doc = NULL;
	if (!res) goto fail;
	const char *pv = jstr(res, "protocolVersion");
	yyjson_val *sinfo = yyjson_obj_get(res, "serverInfo"), *scaps = yyjson_obj_get(res, "capabilities");
	if (!pv || !yyjson_is_obj(scaps) || !jstr(sinfo, "name") || !jstr(sinfo, "version")) {
		merr_set(e, E_RPC, 0, xstrdup("Invalid MCP initialize result"));
		goto fail;
	}
	if (strcmp(pv, "2025-11-25") && strcmp(pv, "2025-06-18") && strcmp(pv, "2025-03-26") && strcmp(pv, "2024-11-05")) {
		merr_set(e, E_RPC, 0, xasprintf("MCP server selected unsupported protocol version %s", pv));
		goto fail;
	}
	s->proto = xstrdup(pv);
	free(s->instructions);
	s->instructions = trimmed(jstr(res, "instructions"));
	bool has_tools = yyjson_obj_get(scaps, "tools") != NULL;
	yyjson_doc_free(rd);
	rd = NULL;
	d = yyjson_mut_doc_new(NULL);
	send_notification(s, "notifications/initialized", d, NULL, e);
	yyjson_mut_doc_free(d);
	if (e->kind) goto fail;
	// tools/list, all pages; servers without the tools capability do not answer it
	yyjson_mut_doc *td = yyjson_mut_doc_new(NULL);
	yyjson_mut_val *arr = yyjson_mut_arr(td);
	yyjson_mut_doc_set_root(td, arr);
	char *cursor = NULL;
	for (int page = 0; has_tools && page < 1000; page++) {
		d = yyjson_mut_doc_new(NULL);
		yyjson_mut_val *lp = NULL;
		if (cursor) {
			lp = yyjson_mut_obj(d);
			mset_str(d, lp, "cursor", cursor);
		}
		yyjson_doc *ld;
		yyjson_val *lr = request(s, "tools/list", d, lp, &ro, &ld, e);
		yyjson_mut_doc_free(d);
		if (!lr) break;
		yyjson_val *items = yyjson_obj_get(lr, "tools"), *t;
		size_t i, n;
		bool bad = !yyjson_is_arr(items);
		yyjson_arr_foreach(items, i, n, t) {
			if (!jstr(t, "name") || !yyjson_is_obj(yyjson_obj_get(t, "inputSchema"))) bad = true;
			else yyjson_mut_arr_append(arr, yyjson_val_mut_copy(td, t));
		}
		const char *next = jstr(lr, "nextCursor");
		char *nc = next && *next ? xstrdup(next) : NULL;
		yyjson_doc_free(ld);
		if (bad) {
			free(nc);
			merr_set(e, E_RPC, 0, xstrdup(yyjson_is_arr(items) ? "Invalid entry in MCP tools/list result" : "Invalid MCP tools/list result"));
			break;
		}
		if (cursor && nc && !strcmp(cursor, nc)) {
			merr_set(e, E_RPC, 0, xasprintf("MCP tools/list returned duplicate cursor: %s", nc));
			free(nc);
			break;
		}
		free(cursor);
		cursor = nc;
		if (!cursor) break;
	}
	free(cursor);
	if (e->kind) {
		yyjson_mut_doc_free(td);
		goto fail;
	}
	char *tj = yyjson_mut_write(td, 0, NULL);
	tools_doc = yyjson_read(tj, strlen(tj), 0);
	free(tj);
	yyjson_mut_doc_free(td);
	if (s->tools) yyjson_doc_free(s->tools);
	s->tools = tools_doc;
	ok = true;
fail:
	if (rd) yyjson_doc_free(rd);
	if (!ok) transport_close(s, false);
	return ok;
}

static bool transient(merr_t *e) {
	return e->kind == E_NET || (e->kind == E_HTTP && (e->status == 408 || e->status == 429 || (e->status >= 500 && e->status != 501)));
}

static char *sign_in_message(srv_t *s) {
	if (s->auth_provider) return xasprintf("MCP server \"%s\" requires sign-in. Run /login %s to sign in.", s->name, s->auth_provider);
	return xasprintf("MCP server \"%s\" requires sign-in. Sign in with `pi mcp login %s`, then run /mcp reconnect %s.", s->name, s->name,
	                 s->name);
}

// Connects (with pi's retries for HTTP); sets state and error.
static bool server_connect(srv_t *s, ropts_t *o) {
	static const int delays[] = {250, 1000};
	s->state = ST_CONNECTING;
	merr_t e = {0};
	bool ok = false;
	for (int attempt = 0;; attempt++) {
		merr_set(&e, E_NONE, 0, NULL);
		if (connect_once(s, o, &e)) {
			ok = true;
			break;
		}
		if (!s->http || attempt >= 2 || !transient(&e) || atomic_load(&g_shutdown)) break;
		usleep((useconds_t)delays[attempt] * 1000);
	}
	if (ok) {
		s->state = ST_CONNECTED;
		set_error(s, NULL);
	} else if (e.kind == E_AUTH && (s->oauth || s->auth_provider)) {
		s->state = ST_NEEDS_AUTH;
		set_error(s, NULL);
	} else {
		s->state = atomic_load(&g_shutdown) ? ST_CLOSED : ST_FAILED;
		char *tail = s->http ? NULL : stderr_tail(s);
		set_error(s, tail ? xasprintf("%s\n%s", e.msg ? e.msg : "unknown error", tail) : xstrdup(e.msg ? e.msg : "unknown error"));
		free(tail);
	}
	free(e.msg);
	return ok;
}

static void *connect_thread(void *p) {
	srv_t *s = p;
	server_connect(s, NULL);
	atomic_store(&s->done, 1);
	return NULL;
}

// ---------------------------------------------------------------- tools

static bool tool_allowed(const char *name) {
	if (F_NO_TOOLS) return false;
	if (F_TOOLS && !strchr(F_TOOLS, '+') && !strstr(F_TOOLS, name)) return false;
	if (F_EXCLUDE && strstr(F_EXCLUDE, name)) return false;
	return true;
}

static void deactivate(const char *name) {
	for (size_t i = 0; i < A.ntools; i++)
		if (!strcmp(A.tools[i], name)) {
			free(A.tools[i]);
			memmove(&A.tools[i], &A.tools[i + 1], sizeof(char *) * (A.ntools - i - 1));
			A.ntools--;
			return;
		}
}

static void activate(const char *name) {
	for (size_t i = 0; i < A.ntools; i++)
		if (!strcmp(A.tools[i], name)) return;
	A.tools = xrealloc(A.tools, sizeof(char *) * (A.ntools + 1));
	A.tools[A.ntools++] = xstrdup(name);
}

static ext_tool_t *ext_slot(const char *name) {
	for (size_t i = 0; i < NEXT_TOOLS; i++)
		if (!strcmp(EXT_TOOLS[i].name, name)) return &EXT_TOOLS[i];
	EXT_TOOLS = xrealloc(EXT_TOOLS, sizeof(ext_tool_t) * (NEXT_TOOLS + 1));
	ext_tool_t *t = &EXT_TOOLS[NEXT_TOOLS++];
	memset(t, 0, sizeof *t);
	t->name = xstrdup(name);
	return t;
}

static char *plain_name(const char *server, const char *tool) {
	char *n = xasprintf("mcp__%s__%s", server, tool);
	for (char *p = n; *p; p++)
		if (!isalnum((unsigned char)*p) && *p != '_') *p = '_';
	return n;
}

static bool taken(const char *cand, srv_t *s, const char *tool, char **cur, size_t ncur, char **plain, size_t nplain) {
	for (size_t i = 0; i < NS; i++)
		for (size_t j = 0; j < S[i].nreg; j++)
			if (!strcmp(S[i].reg_names[j], cand) && (&S[i] != s || strcmp(S[i].reg_tools[j], tool))) return true;
	for (size_t i = 0; i < ncur; i++)
		if (!strcmp(cur[i], cand)) return true;
	size_t c = 0;
	for (size_t i = 0; i < nplain; i++) c += !strcmp(plain[i], cand);
	return c > 1;
}

// pi's createMcpToolName: mcp__<server>__<tool>, sanitized, with a hash suffix when too long or taken.
static char *assign_name(srv_t *s, const char *tool, char **cur, size_t ncur, char **plain, size_t nplain) {
	char *name = plain_name(s->name, tool);
	if (strlen(name) <= MAX_TOOL_NAME && !taken(name, s, tool, cur, ncur, plain, nplain)) return name;
	char *in = xasprintf("%s%c%s", s->name, 0, tool);
	size_t inl = strlen(s->name) + 1 + strlen(tool);
	unsigned char h[32];
	SHA256((const unsigned char *)in, inl, h);
	free(in);
	char *hx = hex(h, 4);
	size_t keep = strlen(name) < MAX_TOOL_NAME - 9 ? strlen(name) : MAX_TOOL_NAME - 9;
	char *r = xasprintf("%.*s_%s", (int)keep, name, hx);
	free(hx);
	free(name);
	return r;
}

// Registers a connected server's tools (main thread). Tools the server dropped become hidden.
static void register_tools(srv_t *s) {
	yyjson_val *arr = yyjson_doc_get_root(s->tools), *t;
	size_t i, n, nt = yyjson_arr_size(arr);
	char **plain = xcalloc(nt + 1, sizeof(char *)), **cur = xcalloc(nt + 1, sizeof(char *)), **curt = xcalloc(nt + 1, sizeof(char *));
	size_t ncur = 0;
	yyjson_arr_foreach(arr, i, n, t) plain[i] = plain_name(s->name, jstr(t, "name"));
	yyjson_arr_foreach(arr, i, n, t) {
		const char *tool = jstr(t, "name");
		bool dup = false;
		for (size_t j = 0; j < ncur; j++) dup |= !strcmp(curt[j], tool);
		if (dup) continue;
		char *name = assign_name(s, tool, cur, ncur, plain, nt);
		ext_tool_t *et = ext_slot(name);
		free(et->description);
		char *desc = trimmed(jstr(t, "description"));
		const char *title = jstr(t, "title") ? jstr(t, "title") : jstr(yyjson_obj_get(t, "annotations"), "title");
		et->description = desc ? desc : title && *title ? xstrdup(title) : xasprintf("MCP tool %s from server %s", tool, s->name);
		// normalizeMcpInputSchema: type defaults to object, properties to {}
		yyjson_mut_val *schema = yyjson_val_mut_copy(DOC, yyjson_obj_get(t, "inputSchema"));
		if (!mobj(schema, "type")) mset_str(DOC, schema, "type", "object");
		if (!mobj(schema, "properties")) mset_val(DOC, schema, "properties", yyjson_mut_obj(DOC));
		et->parameters = schema;
		et->hidden = !strcmp(exposure_of_tool(s, tool), "hidden");
		et->mcp = (int)(s - S) + 1;
		free(et->mcp_tool);
		et->mcp_tool = xstrdup(tool);
		if (et->hidden) deactivate(name);
		else if (tool_allowed(name)) activate(name);
		cur[ncur] = name;
		curt[ncur++] = xstrdup(tool);
	}
	// withdrawn tools are unreachable
	for (size_t j = 0; j < s->nreg; j++) {
		bool still = false;
		for (size_t k = 0; k < ncur; k++) still |= !strcmp(cur[k], s->reg_names[j]);
		if (!still) {
			ext_slot(s->reg_names[j])->hidden = true;
			deactivate(s->reg_names[j]);
		}
		free(s->reg_names[j]);
		free(s->reg_tools[j]);
	}
	free(s->reg_names);
	free(s->reg_tools);
	s->reg_names = cur;
	s->reg_tools = curt;
	s->nreg = ncur;
	for (size_t j = 0; j < nt; j++) free(plain[j]);
	free(plain);
}

static void after_connect(srv_t *s) {
	if (s->state == ST_CONNECTED) register_tools(s);
	if (s->state == ST_NEEDS_AUTH && s->oauth) {
		free(s->auth_snapshot);
		s->auth_snapshot = tokens_snapshot(s);
	}
}

// ---------------------------------------------------------------- status

static char *describe_state(srv_t *s, bool with_error) {
	if (!s->enabled) return xstrdup("disabled");
	if (s->th_running) return xstrdup("connecting…");
	switch (s->state) {
	case ST_NEEDS_AUTH: return xstrdup("needs sign-in");
	case ST_FAILED: {
		char buf[512];
		return with_error ? xasprintf("failed: %s", first_line_buf(s->error ? s->error : "unknown error", buf, sizeof buf)) : xstrdup("failed");
	}
	case ST_CONNECTED: {
		size_t nt = yyjson_arr_size(yyjson_doc_get_root(s->tools));
		return xasprintf("connected · %zu tool%s", nt, nt == 1 ? "" : "s");
	}
	case ST_CONNECTING: return xstrdup("connecting…");
	default: return xstrdup(ST_NAMES[s->state]);
	}
}

static void report_problems(void) {
	sb_t b = {0};
	for (size_t i = 0; i < NERRS; i++) sb_printf(&b, "  config: %s\n", ERRS[i]);
	for (size_t i = 0; i < NS; i++) {
		srv_t *s = &S[i];
		if (!s->enabled || (s->state != ST_NEEDS_AUTH && s->state != ST_FAILED)) continue;
		char *d = describe_state(s, true);
		sb_printf(&b, "  %s: %s\n", s->name, d);
		free(d);
	}
	if (b.len) {
		char *m = xasprintf("MCP servers need attention:\n%sRun /mcp to fix.", b.s);
		notify(m, "warning");
		free(m);
	}
	sb_free(&b);
}

static char *format_status(void) {
	if (!NS && !NERRS) {
		char *p = path_join(G.agent_dir, "mcp.json");
		char *r = xasprintf("No MCP servers configured. Add them to %s or .pi/mcp.json.", p);
		free(p);
		return r;
	}
	sb_t b = {0};
	for (size_t i = 0; i < NS; i++) {
		srv_t *s = &S[i];
		const char *exp = server_exposure(s);
		if (b.len) sb_putc(&b, '\n');
		if (!s->th_running && s->enabled && s->state == ST_NEEDS_AUTH) {
			sb_printf(&b, "%s: needs sign-in, run /mcp login %s (%s)", s->name, s->name, exp);
			continue;
		}
		const char *state = !s->enabled ? "disabled"
		                    : s->th_running ? "connecting"
		                    : s->state == ST_DISCONNECTED ? "disconnected, reconnects on next call"
		                                                  : ST_NAMES[s->state];
		sb_printf(&b, "%s: %s", s->name, state);
		if (!s->th_running && s->state == ST_CONNECTED) sb_printf(&b, ", %zu tools", yyjson_arr_size(yyjson_doc_get_root(s->tools)));
		sb_printf(&b, " (%s)", exp);
		if (!s->th_running && s->error && s->state != ST_CONNECTED) {
			char *ind = str_replace_all(s->error, "\n", "\n    ");
			sb_printf(&b, "\n    %s", ind);
			free(ind);
		}
	}
	for (size_t i = 0; i < NERRS; i++) sb_printf(&b, "%sconfig error: %s", b.len ? "\n" : "", ERRS[i]);
	return sb_take(&b);
}

// ---------------------------------------------------------------- lifecycle

static bool builtin_mcp_disabled(void) {
	yyjson_mut_val *ex = setting("extensions"), *x;
	size_t i, n;
	bool off = false;
	yyjson_mut_arr_foreach(ex, i, n, x) {
		const char *s = yyjson_mut_get_str(x);
		if (!s) continue;
		if (!strcmp(s, "-builtin:mcp") || !strcmp(s, "!builtin:mcp")) off = true;
		else if (!strcmp(s, "+builtin:mcp") || !strcmp(s, "builtin:mcp")) off = false;
	}
	return off;
}

void mcp_start(const char *tools_cli, const char *exclude, bool no_tools) {
	if (builtin_mcp_disabled()) return;
	F_TOOLS = tools_cli, F_EXCLUDE = exclude, F_NO_TOOLS = no_tools;
	CFG = yyjson_mut_doc_new(NULL);
	char *gp = path_join(G.agent_dir, "mcp.json");
	read_config(gp, false);
	free(gp);
	if (G.trusted) {
		char *pp = path_join(G.cwd, ".pi/mcp.json");
		read_config(pp, true);
		free(pp);
	}
	if (!NENT && !NERRS) return;
	S = xcalloc(NENT ? NENT : 1, sizeof(srv_t));
	http_global_init(); // curl_global_init must run before threads use curl
	for (size_t i = 0; i < NENT; i++) {
		srv_t *s = &S[NS++];
		s->name = ENT[i].name;
		s->ns = ns_of(s->name);
		s->source = ENT[i].source;
		s->cfg = ENT[i].cfg;
		s->in_fd = s->out_fd = s->err_fd = -1;
		s->state = ST_STARTING;
		prepare(s);
	}
	for (size_t i = 0; i < NS; i++) {
		srv_t *s = &S[i];
		if (!s->enabled) continue;
		if (pthread_create(&s->th, NULL, connect_thread, s) == 0) s->th_running = true;
		else server_connect(s, NULL), after_connect(s);
	}
	if (!mcp_connecting()) {
		g_reported = true;
		report_problems();
	}
}

bool mcp_connecting(void) {
	for (size_t i = 0; i < NS; i++)
		if (S[i].th_running) return true;
	return false;
}

void mcp_poll(void) {
	bool joined = false;
	for (size_t i = 0; i < NS; i++) {
		srv_t *s = &S[i];
		if (!s->th_running || !atomic_load(&s->done)) continue;
		pthread_join(s->th, NULL);
		s->th_running = false;
		joined = true;
		after_connect(s);
	}
	if (joined && !g_reported && !mcp_connecting()) {
		g_reported = true;
		report_problems();
	}
}

// Waits for a startup connection; false when aborted.
static bool join_wait(srv_t *s, bool (*should_abort)(void *), void *ud) {
	while (s->th_running && !atomic_load(&s->done)) {
		if (should_abort && should_abort(ud)) return false;
		usleep(10000);
	}
	mcp_poll();
	return true;
}

void mcp_before_prompt(void) {
	if (!NS) return;
	if (!g_waited) {
		// the first prompt waits for startup connections, so their tools are declared in its first request
		g_waited = true;
		double t0 = mono_ms();
		while (mcp_connecting() && mono_ms() - t0 < STARTUP_WAIT_MS && !agent_should_abort(NULL)) {
			usleep(10000);
			mcp_poll();
		}
		if (mcp_connecting()) notify("MCP servers are still connecting; their tools become available once connected.", "info");
	}
	mcp_poll();
	// pick up sign-ins done outside this process, such as `pi mcp login`
	for (size_t i = 0; i < NS; i++) {
		srv_t *s = &S[i];
		if (s->th_running || !s->enabled || s->state != ST_NEEDS_AUTH || !s->oauth || !s->auth_snapshot) continue;
		char *now = tokens_snapshot(s);
		bool changed = strcmp(now, s->auth_snapshot) != 0;
		free(now);
		if (!changed) continue;
		server_connect(s, NULL);
		after_connect(s);
	}
}

// ---------------------------------------------------------------- calls

static char *save_output(const void *data, size_t n, const char *ext) {
	const char *tmp = getenv("TMPDIR");
	unsigned char r[8];
	random_bytes(r, sizeof r);
	char *hx = hex(r, sizeof r);
	char *path = xasprintf("%s/pi-mcp-%s%s", tmp && *tmp ? tmp : "/tmp", hx, ext);
	free(hx);
	int fd = open(path, O_WRONLY | O_CREAT | O_EXCL, 0600);
	bool ok = fd >= 0 && write(fd, data, n) == (ssize_t)n;
	if (fd >= 0) close(fd);
	if (!ok) {
		free(path);
		return NULL;
	}
	return path;
}

static char *fmt_size(double b) {
	if (b < 1024) return xasprintf("%.0fB", b);
	if (b < 1024 * 1024) return xasprintf("%.1fKB", b / 1024);
	return xasprintf("%.1fMB", b / (1024 * 1024));
}

static bool text_mime(const char *m) {
	if (!m) return false;
	char *t = xstrndup(m, strcspn(m, ";"));
	char *l = str_trim(t);
	for (char *p = l; *p; p++) *p = (char)tolower((unsigned char)*p);
	bool r = str_starts(l, "text/") || !strcmp(l, "application/json") || str_ends(l, "+json") || str_ends(l, "+xml");
	free(t);
	free(l);
	return r;
}

static void push_text(yyjson_mut_val *arr, const char *text) { yyjson_mut_arr_append(arr, mtext_block(DOC, text)); }

static void push_image(yyjson_mut_val *arr, const char *data, const char *mime) {
	yyjson_mut_val *o = yyjson_mut_obj(DOC);
	mset_str(DOC, o, "type", "image");
	mset_str(DOC, o, "data", data ? data : "");
	mset_str(DOC, o, "mimeType", mime ? mime : "");
	yyjson_mut_arr_append(arr, o);
}

// pi's toMcpModelContent + blockToLlmContent
static void block_to_content(yyjson_mut_val *out, yyjson_val *b) {
	const char *type = jstr(b, "type");
	type = type ? type : "";
	if (!strcmp(type, "text")) push_text(out, jstr(b, "text") ? jstr(b, "text") : "");
	else if (!strcmp(type, "image")) push_image(out, jstr(b, "data"), jstr(b, "mimeType"));
	else if (!strcmp(type, "audio")) {
		char *t = xasprintf("[audio %s omitted]", jstr(b, "mimeType") ? jstr(b, "mimeType") : "undefined");
		push_text(out, t);
		free(t);
	} else if (!strcmp(type, "resource_link")) {
		sb_t t = {0};
		const char *title = jstr(b, "title") ? jstr(b, "title") : jstr(b, "name");
		sb_printf(&t, "[Resource %s \"%s\"", jstr(b, "uri") ? jstr(b, "uri") : "", title ? title : "");
		char *size = yyjson_is_num(yyjson_obj_get(b, "size")) ? fmt_size(jnum(b, "size", 0)) : NULL;
		const char *mime = jstr(b, "mimeType");
		if ((mime && *mime) || size)
			sb_printf(&t, " (%s%s%s)", mime && *mime ? mime : "", mime && *mime && size ? ", " : "", size ? size : "");
		free(size);
		if (jstr(b, "description") && *jstr(b, "description")) sb_printf(&t, ": %s", jstr(b, "description"));
		sb_putc(&t, ']');
		push_text(out, t.s);
		sb_free(&t);
	} else if (!strcmp(type, "resource")) {
		yyjson_val *r = yyjson_obj_get(b, "resource");
		const char *mime = jstr(r, "mimeType"), *uri = jstr(r, "uri") ? jstr(r, "uri") : "";
		if (jstr(r, "text")) push_text(out, jstr(r, "text"));
		else if (mime && str_starts(mime, "image/")) push_image(out, jstr(r, "blob"), mime);
		else {
			size_t n = 0;
			char *data = jstr(r, "blob") ? b64_decode(jstr(r, "blob"), &n) : NULL;
			if (data && text_mime(mime)) push_text(out, data);
			else {
				char *sz = fmt_size((double)n);
				char *kind = xasprintf("%s, %s", mime ? mime : "unknown type", sz);
				free(sz);
				const char *path_part = strstr(uri, "://") ? strchr(strstr(uri, "://") + 3, '/') : uri;
				path_part = path_part ? path_part : "";
				size_t pl = strcspn(path_part, "?#");
				const char *dot = NULL;
				for (const char *q = path_part; q < path_part + pl; q++)
					if (*q == '.') dot = q;
				bool good = dot && pl - (size_t)(dot - path_part) >= 2 && pl - (size_t)(dot - path_part) <= 9;
				for (const char *q = dot ? dot + 1 : NULL; good && q < path_part + pl; q++) good = isalnum((unsigned char)*q);
				char *ext = good ? xstrndup(dot, pl - (size_t)(dot - path_part)) : xstrdup(".bin");
				char *path = data ? save_output(data, n, ext) : NULL;
				char *t = path ? xasprintf("[Binary resource %s (%s) saved to %s]", uri, kind, path)
				              : xasprintf("[Binary resource %s (%s) could not be saved: %s]", uri, kind, data ? strerror(errno) : "invalid base64");
				push_text(out, t);
				free(t), free(path), free(ext), free(kind);
			}
			free(data);
		}
	} else {
		char *t = xasprintf("[unsupported MCP content %s]", type);
		push_text(out, t);
		free(t);
	}
}

// pi's limitMcpContent: combined text over 20KB keeps its start and end; the full text goes to a temp file.
static yyjson_mut_val *limit_content(yyjson_mut_val *content, char **full_path) {
	sb_t all = {0};
	yyjson_mut_val *x;
	size_t i, n;
	bool first = true;
	yyjson_mut_arr_foreach(content, i, n, x) {
		if (strcmp(mstr(x, "type"), "text")) continue;
		if (!first) sb_putc(&all, '\n');
		sb_puts(&all, mstr(x, "text"));
		first = false;
	}
	if (all.len <= OUTPUT_MAX_BYTES) {
		sb_free(&all);
		return content;
	}
	const unsigned char *u = (const unsigned char *)all.s;
	size_t len = all.len, head = OUTPUT_MAX_BYTES / 2, tail = len - (OUTPUT_MAX_BYTES - OUTPUT_MAX_BYTES / 2);
	while (head > 0 && (u[head] & 0xC0) == 0x80) head--;
	while (tail < len && (u[tail] & 0xC0) == 0x80) tail++;
	size_t removed = 0, lines = 1;
	for (size_t k = head; k < tail; k++) removed += (u[k] & 0xC0) != 0x80;
	for (size_t k = 0; k < len; k++) lines += u[k] == '\n';
	if (len && u[len - 1] == '\n') lines--;
	*full_path = save_output(all.s, len, ".txt");
	char *where = *full_path ? xasprintf("\n\n[Full output: %s (read it with offset/limit)]", *full_path)
	                         : xasprintf("\n\n[Could not save the full output: %s]", strerror(errno));
	char *text = xasprintf("Warning: truncated output (original token count: %zu)\nTotal output lines: %zu\n\n%.*s…%zu chars truncated…%s%s",
	                       (len + 3) / 4, lines, (int)head, all.s, removed, all.s + tail, where);
	yyjson_mut_val *out = yyjson_mut_arr(DOC);
	push_text(out, text);
	yyjson_mut_arr_foreach(content, i, n, x) if (!strcmp(mstr(x, "type"), "image")) yyjson_mut_arr_append(out, yyjson_mut_val_mut_copy(DOC, x));
	free(text);
	free(where);
	sb_free(&all);
	return out;
}

static tool_out_t convert_result(srv_t *s, const char *tool, yyjson_val *result) {
	tool_out_t out = {0};
	yyjson_val *content = yyjson_obj_get(result, "content"), *b;
	if (!yyjson_is_obj(result) || (content && !yyjson_is_arr(content)))
		return (tool_out_t){.text = xstrdup("Invalid MCP tools/call result"), .is_error = true};
	yyjson_mut_val *conv = yyjson_mut_arr(DOC);
	size_t i, n;
	if (yyjson_arr_size(content)) yyjson_arr_foreach(content, i, n, b) block_to_content(conv, b);
	else if (yyjson_obj_get(result, "structuredContent")) {
		char *j = yyjson_val_write(yyjson_obj_get(result, "structuredContent"), YYJSON_WRITE_PRETTY_TWO_SPACES, NULL);
		push_text(conv, j ? j : "null");
		free(j);
	}
	bool is_error = yyjson_is_true(yyjson_obj_get(result, "isError"));
	if (is_error) {
		bool has_text = false;
		yyjson_mut_val *x;
		yyjson_mut_arr_foreach(conv, i, n, x) has_text |= !strcmp(mstr(x, "type"), "text") && *mstr(x, "text");
		if (!has_text) {
			char *t = xasprintf("MCP tool %s/%s returned an error", s->name, tool);
			push_text(conv, t);
			free(t);
		}
	}
	char *full = NULL;
	out.extra = limit_content(conv, &full);
	out.is_error = is_error;
	out.details = yyjson_mut_obj(DOC);
	mset_str(DOC, out.details, "server", s->name);
	mset_str(DOC, out.details, "tool", tool);
	if (full) mset_str(DOC, out.details, "fullOutputPath", full);
	free(full);
	// codemode-style structured result: the CallToolResult without _meta
	out.structured = yyjson_val_mut_copy(DOC, result);
	yyjson_mut_obj_remove_key(out.structured, "_meta");
	if (!mobj(out.structured, "content")) mset_val(DOC, out.structured, "content", yyjson_mut_arr(DOC));
	return out;
}

static tool_out_t err_out(char *msg) { return (tool_out_t){.text = msg, .is_error = true}; }

static bool offers(srv_t *s, const char *tool) {
	yyjson_val *t;
	size_t i, n;
	yyjson_arr_foreach(yyjson_doc_get_root(s->tools), i, n, t) if (!strcmp(jstr(t, "name"), tool)) return true;
	return false;
}

tool_out_t mcp_call(const ext_tool_t *et, yyjson_mut_val *args, tool_ctx_t *ctx) {
	srv_t *s = &S[et->mcp - 1];
	const char *tool = et->mcp_tool;
	if (!s->enabled) return err_out(xasprintf("MCP server \"%s\" is disabled.", s->name));
	if (!join_wait(s, ctx->should_abort, ctx->ud)) return err_out(xstrdup("MCP request aborted"));
	ropts_t o = {.timeout_ms = s->timeout_ms, .should_abort = ctx->should_abort, .ud = ctx->ud, .on_progress = ctx->on_update};
	for (int attempt = 1;; attempt++) {
		if (s->state != ST_CONNECTED) {
			if (s->auth_provider) {
				free(s->provider_token);
				s->provider_token = auth_get_key(s->auth_provider);
			}
			server_connect(s, &o);
			after_connect(s);
			if (s->state == ST_NEEDS_AUTH) return err_out(sign_in_message(s));
			if (s->state != ST_CONNECTED) return err_out(xasprintf("MCP server \"%s\" failed to connect: %s", s->name, s->error ? s->error : ""));
		}
		if (!strcmp(exposure_of_tool(s, tool), "hidden") || !offers(s, tool))
			return err_out(xasprintf("MCP tool \"%s/%s\" is no longer available.", s->name, tool));
		yyjson_mut_doc *d = yyjson_mut_doc_new(NULL);
		yyjson_mut_val *p = yyjson_mut_obj(d);
		mset_str(d, p, "name", tool);
		mset_val(d, p, "arguments", args ? yyjson_mut_val_mut_copy(d, args) : yyjson_mut_obj(d));
		merr_t e = {0};
		yyjson_doc *rd;
		yyjson_val *res = request(s, "tools/call", d, p, &o, &rd, &e);
		yyjson_mut_doc_free(d);
		if (res) {
			tool_out_t out = convert_result(s, tool, res);
			yyjson_doc_free(rd);
			return out;
		}
		if (e.kind == E_SESSION && attempt == 1) {
			// the server no longer knows the session, so it did not run the call: retry on a new one
			free(e.msg);
			free(s->session_id);
			s->session_id = NULL;
			s->state = ST_DISCONNECTED;
			continue;
		}
		if (e.kind == E_AUTH && (s->oauth || s->auth_provider)) {
			free(e.msg);
			transport_close(s, false);
			s->state = ST_NEEDS_AUTH;
			after_connect(s);
			return err_out(sign_in_message(s));
		}
		if (e.kind == E_CLOSED) {
			transport_close(s, false);
			s->state = ST_DISCONNECTED;
			char *tail = s->http ? NULL : stderr_tail(s);
			set_error(s, tail ? xasprintf("Connection closed\n%s", tail) : xstrdup("Connection closed"));
			free(tail);
		}
		return err_out(e.msg ? e.msg : xstrdup("MCP request failed"));
	}
}

// ---------------------------------------------------------------- /mcp

static srv_t *find_srv(const char *name) {
	for (size_t i = 0; i < NS; i++)
		if (!strcmp(S[i].name, name)) return &S[i];
	return NULL;
}

// Resolves the server a subcommand names, or the only eligible one. Returns NULL with *msg set.
static srv_t *pick(const char *name, bool oauth_only, char **msg) {
	if (name) {
		srv_t *s = find_srv(name);
		if (!s) *msg = xasprintf("No MCP server named \"%s\".", name);
		else if (oauth_only && (!s->enabled || !s->http || !s->oauth))
			*msg = xstrdup("No enabled MCP server uses OAuth. Only HTTP servers without an Authorization header do.");
		else if (!oauth_only && !s->enabled) *msg = xstrdup("No enabled MCP server to reconnect.");
		return *msg ? NULL : s;
	}
	srv_t *only = NULL;
	size_t c = 0;
	for (size_t i = 0; i < NS; i++)
		if (S[i].enabled && (!oauth_only || (S[i].http && S[i].oauth))) only = &S[i], c++;
	if (c == 1) return only;
	*msg = c ? xstrdup("Name the MCP server: /mcp <login|logout|reconnect> <server>")
	         : xstrdup(oauth_only ? "No enabled MCP server uses OAuth. Only HTTP servers without an Authorization header do."
	                              : "No enabled MCP server to reconnect.");
	return NULL;
}

char *mcp_command(const char *args) {
	char *a = str_trim(args ? args : "");
	char *action = strtok(a, " \t"), *name = strtok(NULL, " \t"), *extra = strtok(NULL, " \t");
	char *msg = NULL;
	if (!action) {
		for (size_t i = 0; i < NS; i++)
			if (S[i].th_running) join_wait(&S[i], NULL, NULL);
		msg = format_status();
	} else if (extra || (strcmp(action, "login") && strcmp(action, "logout") && strcmp(action, "reconnect")))
		msg = xstrdup("Usage: /mcp, /mcp login [server], /mcp logout [server], /mcp reconnect [server]");
	else {
		srv_t *s = pick(name, strcmp(action, "reconnect") != 0, &msg);
		if (s) join_wait(s, NULL, NULL);
		if (!s) {
		} else if (!strcmp(action, "login"))
			msg = xasprintf("cpi cannot sign in to MCP servers yet. Run `pi mcp login %s`, then /mcp reconnect %s.", s->name, s->name);
		else if (!strcmp(action, "logout")) {
			bool removed = remove_credentials(s);
			transport_close(s, false);
			s->state = ST_NEEDS_AUTH;
			after_connect(s);
			msg = removed ? xasprintf("Signed out of MCP server \"%s\".", s->name)
			              : xasprintf("No stored credentials for MCP server \"%s\".", s->name);
		} else {
			if (s->state == ST_CONNECTED) transport_close(s, true);
			if (s->auth_provider) {
				free(s->provider_token);
				s->provider_token = auth_get_key(s->auth_provider);
			}
			server_connect(s, NULL);
			after_connect(s);
			char *st = describe_state(s, true);
			msg = s->state == ST_CONNECTED ? xasprintf("Reconnected to MCP server \"%s\" (%s).", s->name, st)
			      : s->state == ST_NEEDS_AUTH ? sign_in_message(s)
			                                  : xasprintf("MCP server \"%s\" failed to connect: %s", s->name, s->error ? s->error : "");
			free(st);
		}
	}
	free(a);
	return msg;
}

void mcp_shutdown(void) {
	if (!NS) return;
	atomic_store(&g_shutdown, true);
	for (size_t i = 0; i < NS; i++)
		if (S[i].th_running) pthread_join(S[i].th, NULL), S[i].th_running = false;
	// close every stdin first, then give the servers one shared grace period
	for (size_t i = 0; i < NS; i++) {
		if (S[i].http) http_close(&S[i]);
		else if (S[i].in_fd >= 0) close(S[i].in_fd), S[i].in_fd = -1;
	}
	for (size_t i = 0; i < NS; i++)
		if (!S[i].http) stdio_close(&S[i], true);
}
