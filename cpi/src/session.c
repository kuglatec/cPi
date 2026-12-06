#include "session.h"

#include <dirent.h>
#include <fcntl.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <time.h>
#include <unistd.h>

#include "config.h"
#include "llm.h"

session_t SES;

char *session_dir_for_cwd(const char *override_dir) {
	const char *env = getenv("PI_CODING_AGENT_SESSION_DIR");
	const char *set = setting_str("sessionDir", NULL);
	const char *d = override_dir ? override_dir : env && *env ? env : set;
	if (d) return path_resolve(d, G.cwd);
	sb_t b = {0};
	const char *c = G.cwd[0] == '/' ? G.cwd + 1 : G.cwd;
	sb_puts(&b, "--");
	for (; *c; c++) sb_putc(&b, (*c == '/' || *c == '\\' || *c == ':') ? '-' : *c);
	sb_puts(&b, "--");
	char *safe = sb_take(&b);
	char *r = xasprintf("%s/sessions/%s", G.agent_dir, safe);
	free(safe);
	return r;
}

static void push_entry(yyjson_mut_val *v) {
	if (SES.n == SES.cap) SES.e = xrealloc(SES.e, sizeof(entry_t) * (SES.cap = SES.cap ? SES.cap * 2 : 64));
	SES.e[SES.n++] = (entry_t){v, mstr(v, "id"), mstr(v, "parentId")};
}

entry_t *session_get(const char *id) {
	if (!id) return NULL;
	for (size_t i = SES.n; i > 0; i--)
		if (SES.e[i - 1].id && !strcmp(SES.e[i - 1].id, id)) return &SES.e[i - 1];
	return NULL;
}

static char *new_entry_id(void) {
	for (int i = 0; i < 100; i++) {
		char *u = uuid_v4();
		u[8] = 0;
		if (!session_get(u)) return u;
		free(u);
	}
	return uuid_v4();
}

void session_new(const char *dir, const char *id_opt, const char *parent_session, bool persist) {
	memset(&SES, 0, sizeof SES);
	SES.id = id_opt ? xstrdup(id_opt) : uuid_v7();
	SES.cwd = xstrdup(G.cwd);
	SES.persist = persist;
	SES.dir = dir ? xstrdup(dir) : NULL;
	int64_t now = now_ms();
	char *ts = iso_time(now);
	if (persist && dir) {
		mkdir_p(dir);
		char *fts = xstrdup(ts);
		for (char *p = fts; *p; p++)
			if (*p == ':' || *p == '.') *p = '-';
		SES.file = xasprintf("%s/%s_%s.jsonl", dir, fts, SES.id);
		free(fts);
	}
	SES.header = yyjson_mut_obj(DOC);
	mset_str(DOC, SES.header, "type", "session");
	mset_int(DOC, SES.header, "version", 3);
	mset_str(DOC, SES.header, "id", SES.id);
	mset_str(DOC, SES.header, "timestamp", ts);
	mset_str(DOC, SES.header, "cwd", G.cwd);
	if (parent_session) mset_str(DOC, SES.header, "parentSession", parent_session);
	free(ts);
}

static void migrate(void) {
	int version = (int)yyjson_mut_get_num(mobj(SES.header, "version"));
	if (version < 2) {
		// v1: linear entries without ids
		const char *prev = NULL;
		for (size_t i = 0; i < SES.n; i++) {
			yyjson_mut_val *v = SES.e[i].v;
			if (!mstr(v, "id")) {
				char *id = new_entry_id();
				mset_str(DOC, v, "id", id);
				free(id);
			}
			mset_str(DOC, v, "parentId", prev);
			prev = mstr(v, "id");
			yyjson_mut_val *fk = mobj(v, "firstKeptEntryIndex");
			if (yyjson_mut_is_num(fk)) {
				size_t idx = (size_t)yyjson_mut_get_num(fk);
				if (idx < SES.n && mstr(SES.e[idx].v, "id")) mset_str(DOC, v, "firstKeptEntryId", mstr(SES.e[idx].v, "id"));
				yyjson_mut_obj_remove_str(v, "firstKeptEntryIndex");
			}
			SES.e[i].id = mstr(v, "id");
			SES.e[i].parent = mstr(v, "parentId");
		}
	}
	if (version < 3) {
		for (size_t i = 0; i < SES.n; i++) {
			yyjson_mut_val *m = mobj(SES.e[i].v, "message");
			if (m && mstr(m, "role") && !strcmp(mstr(m, "role"), "hookMessage")) mset_str(DOC, m, "role", "custom");
		}
	}
	if (version < 3) {
		mset_int(DOC, SES.header, "version", 3);
		// rewrite file with migrated entries
		if (SES.file) {
			sb_t b = {0};
			char *h = mjson(SES.header);
			sb_printf(&b, "%s\n", h);
			free(h);
			for (size_t i = 0; i < SES.n; i++) {
				char *j = mjson(SES.e[i].v);
				sb_printf(&b, "%s\n", j);
				free(j);
			}
			write_file_atomic(SES.file, b.s, b.len, 0644);
			sb_free(&b);
		}
	}
}

bool session_open(const char *path, char **err) {
	size_t n;
	char *s = read_file(path, &n);
	if (!s) {
		*err = xasprintf("Session file not found: %s", path);
		return false;
	}
	memset(&SES, 0, sizeof SES);
	char *line = s;
	while (line && *line) {
		char *nl = strchr(line, '\n');
		if (nl) *nl = 0;
		if (*line) {
			yyjson_doc *d = yyjson_read(line, strlen(line), YYJSON_READ_ALLOW_INVALID_UNICODE);
			if (d) {
				yyjson_mut_val *v = yyjson_val_mut_copy(DOC, yyjson_doc_get_root(d));
				yyjson_doc_free(d);
				if (!SES.header) {
					if (!mstr(v, "type") || strcmp(mstr(v, "type"), "session") || !mstr(v, "id")) {
						free(s);
						*err = xasprintf("Not a session file: %s", path);
						return false;
					}
					SES.header = v;
				} else push_entry(v);
			}
		}
		line = nl ? nl + 1 : NULL;
	}
	free(s);
	if (!SES.header) {
		*err = xasprintf("Empty session file: %s", path);
		return false;
	}
	SES.id = xstrdup(mstr(SES.header, "id"));
	SES.cwd = xstrdup(mstr(SES.header, "cwd") ? mstr(SES.header, "cwd") : G.cwd);
	SES.file = path_resolve(path, G.cwd);
	SES.dir = path_dirname(SES.file);
	SES.persist = true;
	SES.flushed = true;
	migrate();
	SES.leaf = SES.n ? SES.e[SES.n - 1].id : NULL;
	// a trailing "leaf" pointer is the last entry; pi also moves leaf by branching, persisted via new entries
	return true;
}

char **session_list(const char *dir, size_t *n) {
	*n = 0;
	DIR *d = opendir(dir);
	if (!d) return NULL;
	size_t cap = 32;
	char **v = xmalloc(sizeof(char *) * cap);
	time_t *mt = xmalloc(sizeof(time_t) * cap);
	struct dirent *e;
	while ((e = readdir(d))) {
		if (!str_ends(e->d_name, ".jsonl")) continue;
		char *p = path_join(dir, e->d_name);
		struct stat st;
		if (stat(p, &st) != 0) {
			free(p);
			continue;
		}
		if (*n == cap) {
			cap *= 2;
			v = xrealloc(v, sizeof(char *) * cap);
			mt = xrealloc(mt, sizeof(time_t) * cap);
		}
		v[*n] = p;
		mt[(*n)++] = st.st_mtime;
	}
	closedir(d);
	for (size_t i = 1; i < *n; i++)
		for (size_t j = i; j > 0 && mt[j - 1] < mt[j]; j--) {
			time_t t = mt[j];
			mt[j] = mt[j - 1];
			mt[j - 1] = t;
			char *x = v[j];
			v[j] = v[j - 1];
			v[j - 1] = x;
		}
	free(mt);
	return v;
}

char *session_most_recent(const char *dir) {
	size_t n;
	char **v = session_list(dir, &n);
	char *r = n ? xstrdup(v[0]) : NULL;
	for (size_t i = 0; i < n; i++) free(v[i]);
	free(v);
	return r;
}

static bool has_conversation(void) {
	for (size_t i = 0; i < SES.n; i++) {
		yyjson_mut_val *m = mobj(SES.e[i].v, "message");
		const char *r = m ? mstr(m, "role") : NULL;
		if (r && (!strcmp(r, "user") || !strcmp(r, "assistant"))) return true;
	}
	return false;
}

static void write_line(int fd, yyjson_mut_val *v) {
	char *j = mjson(v);
	size_t n = strlen(j);
	char *l = xmalloc(n + 2);
	memcpy(l, j, n);
	l[n] = '\n';
	ssize_t w = write(fd, l, n + 1);
	(void)w;
	free(l);
	free(j);
}

static void persist(yyjson_mut_val *entry) {
	if (!SES.persist || !SES.file) return;
	if (!SES.flushed) {
		if (!has_conversation()) return;
		mkdir_p(SES.dir);
		int fd = open(SES.file, O_WRONLY | O_CREAT | O_EXCL, 0644);
		if (fd < 0) return;
		write_line(fd, SES.header);
		for (size_t i = 0; i < SES.n; i++) write_line(fd, SES.e[i].v);
		close(fd);
		SES.flushed = true;
	} else {
		int fd = open(SES.file, O_WRONLY | O_APPEND);
		if (fd < 0) return;
		write_line(fd, entry);
		close(fd);
	}
}

const char *session_append(yyjson_mut_val *entry) {
	char *id = new_entry_id();
	char *ts = iso_time(now_ms());
	// put base fields first for readable files, like pi: type, id, parentId, timestamp, ...
	yyjson_mut_val *o = yyjson_mut_obj(DOC);
	mset_str(DOC, o, "type", mstr(entry, "type"));
	mset_str(DOC, o, "id", id);
	mset_str(DOC, o, "parentId", SES.leaf);
	mset_str(DOC, o, "timestamp", ts);
	size_t i, n;
	yyjson_mut_val *k, *v;
	// collect first: re-linking values while iterating would corrupt the source object's list
	size_t cnt = yyjson_mut_obj_size(entry), m = 0;
	yyjson_mut_val **keys = xmalloc(sizeof(yyjson_mut_val *) * (cnt + 1)), **vals = xmalloc(sizeof(yyjson_mut_val *) * (cnt + 1));
	yyjson_mut_obj_foreach(entry, i, n, k, v) {
		if (strcmp(yyjson_mut_get_str(k), "type")) keys[m] = k, vals[m++] = v;
	}
	for (size_t j = 0; j < m; j++) yyjson_mut_obj_add(o, yyjson_mut_strcpy(DOC, yyjson_mut_get_str(keys[j])), vals[j]);
	free(keys);
	free(vals);
	free(id);
	free(ts);
	push_entry(o);
	SES.leaf = mstr(o, "id");
	persist(o);
	return SES.leaf;
}

const char *session_append_message(yyjson_mut_val *msg) {
	yyjson_mut_val *e = yyjson_mut_obj(DOC);
	mset_str(DOC, e, "type", "message");
	mset_val(DOC, e, "message", msg);
	return session_append(e);
}

void session_append_model_change(const char *provider, const char *model) {
	yyjson_mut_val *e = yyjson_mut_obj(DOC);
	mset_str(DOC, e, "type", "model_change");
	mset_str(DOC, e, "provider", provider);
	mset_str(DOC, e, "modelId", model);
	session_append(e);
}

void session_append_thinking_change(const char *level) {
	yyjson_mut_val *e = yyjson_mut_obj(DOC);
	mset_str(DOC, e, "type", "thinking_level_change");
	mset_str(DOC, e, "thinkingLevel", level);
	session_append(e);
}

void session_set_name(const char *name) {
	yyjson_mut_val *e = yyjson_mut_obj(DOC);
	mset_str(DOC, e, "type", "session_info");
	mset_str(DOC, e, "name", name);
	session_append(e);
}

const char *session_name(void) {
	const char *name = NULL;
	for (size_t i = 0; i < SES.n; i++) {
		const char *t = mstr(SES.e[i].v, "type");
		if (t && !strcmp(t, "session_info")) name = mstr(SES.e[i].v, "name");
	}
	return name;
}

void session_branch(const char *id) { SES.leaf = id; }

entry_t **session_path(size_t *n) {
	size_t cnt = 0;
	for (entry_t *e = session_get(SES.leaf); e; e = session_get(e->parent)) cnt++;
	entry_t **v = xmalloc(sizeof(entry_t *) * (cnt + 1));
	size_t i = cnt;
	for (entry_t *e = session_get(SES.leaf); e; e = session_get(e->parent)) v[--i] = e;
	*n = cnt;
	return v;
}

static const char *etype(entry_t *e) { return mstr(e->v, "type") ? mstr(e->v, "type") : ""; }
static const char *mrole(entry_t *e) {
	yyjson_mut_val *m = mobj(e->v, "message");
	return m && mstr(m, "role") ? mstr(m, "role") : "";
}

void session_context_settings(const char **provider, const char **model, const char **thinking) {
	size_t n;
	entry_t **p = session_path(&n);
	*provider = *model = NULL;
	*thinking = NULL;
	for (size_t i = 0; i < n; i++) {
		const char *t = etype(p[i]);
		if (!strcmp(t, "thinking_level_change")) *thinking = mstr(p[i]->v, "thinkingLevel");
		else if (!strcmp(t, "model_change")) {
			*provider = mstr(p[i]->v, "provider");
			*model = mstr(p[i]->v, "modelId");
		} else if (!strcmp(t, "message") && !strcmp(mrole(p[i]), "assistant")) {
			yyjson_mut_val *m = mobj(p[i]->v, "message");
			*provider = mstr(m, "provider");
			*model = mstr(m, "model");
		}
	}
	free(p);
}

// context entries: compaction-aware selection (buildContextEntries)
static entry_t **context_entries(size_t *n) {
	size_t pn;
	entry_t **p = session_path(&pn);
	long comp = -1;
	for (size_t i = 0; i < pn; i++)
		if (!strcmp(etype(p[i]), "compaction")) comp = (long)i;
	if (comp < 0) {
		*n = pn;
		return p;
	}
	entry_t **v = xmalloc(sizeof(entry_t *) * (pn + 1));
	size_t k = 0;
	v[k++] = p[comp];
	const char *first_kept = mstr(p[comp]->v, "firstKeptEntryId");
	bool found = false;
	for (long i = 0; i < comp; i++) {
		if (first_kept && p[i]->id && !strcmp(p[i]->id, first_kept)) found = true;
		if (found && !(!strcmp(etype(p[i]), "message") && !strcmp(mrole(p[i]), "system"))) v[k++] = p[i];
	}
	for (size_t i = (size_t)comp + 1; i < pn; i++) v[k++] = p[i];
	free(p);
	*n = k;
	return v;
}

static yyjson_mut_val *user_text_msg(const char *text, yyjson_mut_val *ts) {
	yyjson_mut_val *m = yyjson_mut_obj(DOC), *c = yyjson_mut_arr(DOC);
	mset_str(DOC, m, "role", "user");
	yyjson_mut_arr_append(c, mtext_block(DOC, text));
	mset_val(DOC, m, "content", c);
	mset_val(DOC, m, "timestamp", ts ? yyjson_mut_val_mut_copy(DOC, ts) : yyjson_mut_sint(DOC, 0));
	return m;
}

static yyjson_mut_val *iso_ts(const char *iso) {
	// parse ISO timestamp to ms
	if (!iso) return yyjson_mut_sint(DOC, 0);
	struct tm tm = {0};
	int ms = 0;
	sscanf(iso, "%d-%d-%dT%d:%d:%d.%dZ", &tm.tm_year, &tm.tm_mon, &tm.tm_mday, &tm.tm_hour, &tm.tm_min, &tm.tm_sec, &ms);
	tm.tm_year -= 1900;
	tm.tm_mon -= 1;
	return yyjson_mut_sint(DOC, (int64_t)timegm(&tm) * 1000 + ms);
}

char *bash_execution_text(yyjson_mut_val *m);
char *bash_execution_text(yyjson_mut_val *m) {
	sb_t b = {0};
	sb_printf(&b, "Ran `%s`\n", mstr(m, "command") ? mstr(m, "command") : "");
	const char *out = mstr(m, "output");
	if (out && *out) sb_printf(&b, "```\n%s\n```", out);
	else sb_puts(&b, "(no output)");
	yyjson_mut_val *ec = mobj(m, "exitCode");
	if (yyjson_mut_get_bool(mobj(m, "cancelled"))) sb_puts(&b, "\n\n(command cancelled)");
	else if (yyjson_mut_is_num(ec) && yyjson_mut_get_num(ec) != 0) sb_printf(&b, "\n\nCommand exited with code %d", (int)yyjson_mut_get_num(ec));
	if (yyjson_mut_get_bool(mobj(m, "truncated")) && mstr(m, "fullOutputPath")) sb_printf(&b, "\n\n[Output truncated. Full output: %s]", mstr(m, "fullOutputPath"));
	return sb_take(&b);
}

yyjson_mut_val **session_llm_messages(size_t *n) {
	size_t cn;
	entry_t **ce = context_entries(&cn);
	yyjson_mut_val **out = xmalloc(sizeof(yyjson_mut_val *) * (cn + 1));
	size_t k = 0;
	// context_edit entries apply to their targets
	for (size_t i = 0; i < cn; i++) {
		entry_t *e = ce[i];
		const char *t = etype(e);
		yyjson_mut_val *edit = NULL;
		for (size_t j = 0; j < cn; j++)
			if (!strcmp(etype(ce[j]), "context_edit") && e->id && mstr(ce[j]->v, "targetId") && !strcmp(mstr(ce[j]->v, "targetId"), e->id))
				edit = ce[j]->v;
		yyjson_mut_val *msg = NULL;
		if (!strcmp(t, "message")) {
			yyjson_mut_val *m = mobj(e->v, "message");
			const char *role = mstr(m, "role");
			if (!role || !strcmp(role, "system")) continue;
			if (!strcmp(role, "bashExecution")) {
				if (yyjson_mut_get_bool(mobj(m, "excludeFromContext"))) continue;
				char *txt = bash_execution_text(m);
				msg = user_text_msg(txt, mobj(m, "timestamp"));
				free(txt);
			} else if (!strcmp(role, "custom")) {
				yyjson_mut_val *c = mobj(m, "content");
				msg = yyjson_mut_obj(DOC);
				mset_str(DOC, msg, "role", "user");
				if (yyjson_mut_is_str(c)) {
					yyjson_mut_val *arr = yyjson_mut_arr(DOC);
					yyjson_mut_arr_append(arr, mtext_block(DOC, yyjson_mut_get_str(c)));
					mset_val(DOC, msg, "content", arr);
				} else mset_val(DOC, msg, "content", yyjson_mut_val_mut_copy(DOC, c));
				mset_val(DOC, msg, "timestamp", mobj(m, "timestamp") ? yyjson_mut_val_mut_copy(DOC, mobj(m, "timestamp")) : yyjson_mut_sint(DOC, 0));
			} else if (!strcmp(role, "branchSummary") || !strcmp(role, "compactionSummary")) {
				char *txt = !strcmp(role, "branchSummary")
				                ? xasprintf("The following is a summary of a branch that this conversation came back from:\n\n<summary>\n%s</summary>", mstr(m, "summary"))
				                : xasprintf("The conversation history before this point was compacted into the following summary:\n\n<summary>\n%s\n</summary>", mstr(m, "summary"));
				msg = user_text_msg(txt, mobj(m, "timestamp"));
				free(txt);
			} else msg = m;
		} else if (!strcmp(t, "custom_message")) {
			yyjson_mut_val *c = mobj(e->v, "content");
			msg = yyjson_mut_obj(DOC);
			mset_str(DOC, msg, "role", "user");
			if (yyjson_mut_is_str(c)) {
				yyjson_mut_val *arr = yyjson_mut_arr(DOC);
				yyjson_mut_arr_append(arr, mtext_block(DOC, yyjson_mut_get_str(c)));
				mset_val(DOC, msg, "content", arr);
			} else mset_val(DOC, msg, "content", c ? yyjson_mut_val_mut_copy(DOC, c) : yyjson_mut_arr(DOC));
			mset_val(DOC, msg, "timestamp", iso_ts(mstr(e->v, "timestamp")));
		} else if (!strcmp(t, "branch_summary") && mstr(e->v, "summary")) {
			char *txt = xasprintf("The following is a summary of a branch that this conversation came back from:\n\n<summary>\n%s</summary>", mstr(e->v, "summary"));
			msg = user_text_msg(txt, iso_ts(mstr(e->v, "timestamp")));
			free(txt);
		} else if (!strcmp(t, "compaction")) {
			if (i > 0) continue;
			char *txt = xasprintf("The conversation history before this point was compacted into the following summary:\n\n<summary>\n%s\n</summary>", mstr(e->v, "summary"));
			msg = user_text_msg(txt, iso_ts(mstr(e->v, "timestamp")));
			free(txt);
		}
		if (!msg) continue;
		if (edit) {
			yyjson_mut_val *rep = mobj(edit, "replacement");
			if (!rep || yyjson_mut_is_null(rep)) continue;
			yyjson_mut_val *copy = yyjson_mut_val_mut_copy(DOC, msg);
			yyjson_mut_val *rc = mobj(rep, "content");
			const char *role = mstr(copy, "role");
			if ((!strcmp(role, "assistant") || !strcmp(role, "toolResult")) && yyjson_mut_is_str(rc)) {
				yyjson_mut_val *arr = yyjson_mut_arr(DOC);
				yyjson_mut_arr_append(arr, mtext_block(DOC, yyjson_mut_get_str(rc)));
				mset_val(DOC, copy, "content", arr);
			} else if (rc) mset_val(DOC, copy, "content", yyjson_mut_val_mut_copy(DOC, rc));
			msg = copy;
		}
		out[k++] = msg;
	}
	free(ce);
	*n = k;
	return out;
}

// replay system messages (compaction-aware like the context) into sections + tools
static void replay_system(yyjson_mut_val **sections_out, yyjson_mut_val **tools_out) {
	size_t cn;
	entry_t **ce = context_entries(&cn);
	yyjson_mut_val *secs = NULL, *tools = yyjson_mut_arr(DOC);
	for (size_t i = 0; i < cn; i++) {
		yyjson_mut_val *m = NULL;
		if (!strcmp(etype(ce[i]), "message") && !strcmp(mrole(ce[i]), "system")) m = mobj(ce[i]->v, "message");
		else if (!strcmp(etype(ce[i]), "compaction")) m = mobj(ce[i]->v, "systemMessage");
		if (!m) continue;
		yyjson_mut_val *s = mobj(m, "sections"), *k, *v;
		size_t a, b;
		if (s) {
			if (!secs) secs = yyjson_mut_obj(DOC);
			yyjson_mut_obj_foreach(s, a, b, k, v) {
				if (yyjson_mut_is_null(v)) yyjson_mut_obj_remove_str(secs, yyjson_mut_get_str(k));
				else mset_val(DOC, secs, yyjson_mut_get_str(k), yyjson_mut_val_mut_copy(DOC, v));
			}
		}
		yyjson_mut_val *rem = mobj(m, "toolsRemoved"), *add = mobj(m, "toolsAdded"), *t;
		yyjson_mut_arr_foreach(rem, a, b, t) {
			for (size_t j = 0; j < yyjson_mut_arr_size(tools); j++)
				if (!strcmp(mstr(yyjson_mut_arr_get(tools, j), "name"), mstr(t, "name"))) {
					yyjson_mut_arr_remove(tools, j);
					break;
				}
		}
		yyjson_mut_arr_foreach(add, a, b, t) {
			bool replaced = false;
			for (size_t j = 0; j < yyjson_mut_arr_size(tools); j++)
				if (!strcmp(mstr(yyjson_mut_arr_get(tools, j), "name"), mstr(t, "name"))) {
					yyjson_mut_arr_replace(tools, j, yyjson_mut_val_mut_copy(DOC, t));
					replaced = true;
					break;
				}
			if (!replaced) yyjson_mut_arr_append(tools, yyjson_mut_val_mut_copy(DOC, t));
		}
	}
	free(ce);
	*sections_out = secs;
	*tools_out = tools;
}

yyjson_mut_val *session_current_sections(void) {
	yyjson_mut_val *s, *t;
	replay_system(&s, &t);
	return s;
}
yyjson_mut_val *session_current_tools(void) {
	yyjson_mut_val *s, *t;
	replay_system(&s, &t);
	return t;
}

bool session_fork_to_new(const char *leaf_id) {
	size_t n;
	const char *saved = SES.leaf;
	SES.leaf = leaf_id;
	entry_t **p = session_path(&n);
	SES.leaf = saved;
	char *parent = SES.file ? xstrdup(SES.file) : NULL;
	char *dir = SES.dir ? xstrdup(SES.dir) : session_dir_for_cwd(NULL);
	yyjson_mut_val **vals = xmalloc(sizeof(yyjson_mut_val *) * (n + 1));
	for (size_t i = 0; i < n; i++) vals[i] = p[i]->v;
	free(p);
	session_new(dir, NULL, parent, true);
	for (size_t i = 0; i < n; i++) push_entry(vals[i]);
	SES.leaf = n ? SES.e[n - 1].id : NULL;
	free(vals);
	free(dir);
	free(parent);
	if (has_conversation()) persist(NULL);
	return true;
}
