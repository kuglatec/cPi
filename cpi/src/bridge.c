// Node subprocess bridge for pi TypeScript extensions (see bridge/host.mjs).
#include "bridge.h"

#include <errno.h>
#include <fcntl.h>
#include <poll.h>
#include <signal.h>
#include <stdlib.h>
#include <string.h>
#include <sys/wait.h>
#include <unistd.h>

#include "agent.h"
#include "config.h"
#include "llm.h"
#include "session.h"

ext_tool_t *EXT_TOOLS;
size_t NEXT_TOOLS;
ext_cmd_t *EXT_CMDS;
size_t NEXT_CMDS;
bridge_ui_t BRIDGE_UI;

static pid_t child = -1;
static int to_fd = -1, from_fd = -1;
static sb_t rbuf;
static long next_id = 1;
static yyjson_doc *last_doc; // keeps the last result alive
static char **events;
static size_t nevents;
static char *pending_user;
// init runs in the background: the TUI shows at once; anything that needs the bridge waits for it
static char init_id[32];
static bool starting, reading; // reading: a blocking read loop owns the pipe, so bridge_poll must not steal lines
static void (*on_ready)(void);

static void report(const char *msg, const char *type) {
	if (BRIDGE_UI.notify) BRIDGE_UI.notify(msg, type);
	else fprintf(stderr, "%s\n", msg);
}

bool bridge_active(void) { return child > 0; }

bool bridge_starting(void) { return child > 0 && starting; }

bool bridge_has_event(const char *type) {
	bridge_wait_ready();
	for (size_t i = 0; i < nevents; i++)
		if (!strcmp(events[i], type)) return true;
	return false;
}

const ext_tool_t *ext_tool_find(const char *name) {
	for (size_t i = 0; i < NEXT_TOOLS; i++)
		if (!strcmp(EXT_TOOLS[i].name, name)) return &EXT_TOOLS[i];
	return NULL;
}

char *bridge_take_pending(void) {
	char *p = pending_user;
	pending_user = NULL;
	return p;
}

bool bridge_wanted(const char **ext_paths, size_t n, bool no_extensions) {
	if (n) return true;
	if (no_extensions) return false;
	yyjson_mut_val *pk = setting("packages"), *ex = setting("extensions");
	if (yyjson_mut_arr_size(pk) || yyjson_mut_arr_size(ex)) return true;
	char *p = path_join(G.agent_dir, "extensions");
	bool e = is_dir(p);
	free(p);
	if (e) return true;
	p = path_join(G.agent_dir, "mcp.json");
	e = file_exists(p);
	free(p);
	if (e) return true;
	if (G.trusted) {
		p = path_join(G.cwd, ".pi/extensions");
		e = is_dir(p);
		free(p);
		p = path_join(G.cwd, ".pi/mcp.json");
		e = e || file_exists(p);
		free(p);
	}
	return e;
}

static char *find_host(void) {
	const char *env = getenv("CPI_BRIDGE");
	if (env && file_exists(env)) return xstrdup(env);
	char exe[4096];
	ssize_t n = readlink("/proc/self/exe", exe, sizeof exe - 1);
	if (n > 0) {
		exe[n] = 0;
		char *dir = path_dirname(exe);
		const char *cands[] = {"bridge/host.mjs", "../share/cpi/bridge/host.mjs", NULL};
		for (int i = 0; cands[i]; i++) {
			char *p = path_join(dir, cands[i]);
			if (file_exists(p)) {
				free(dir);
				return p;
			}
			free(p);
		}
		free(dir);
	}
	return NULL;
}

static void write_line(yyjson_mut_val *v) {
	char *j = mjson(v);
	size_t n = strlen(j);
	j = xrealloc(j, n + 2);
	j[n] = '\n';
	for (size_t off = 0; off < n + 1;) {
		ssize_t w = write(to_fd, j + off, n + 1 - off);
		if (w <= 0) break;
		off += (size_t)w;
	}
	free(j);
}

// read one line (blocking up to timeout_ms; -1 = forever). returns owned line or NULL
static char *read_line(int timeout_ms) {
	for (;;) {
		char *nl = rbuf.s ? memchr(rbuf.s, '\n', rbuf.len) : NULL;
		if (nl) {
			size_t ll = (size_t)(nl - rbuf.s);
			char *line = xstrndup(rbuf.s, ll);
			memmove(rbuf.s, nl + 1, rbuf.len - ll - 1);
			rbuf.len -= ll + 1;
			rbuf.s[rbuf.len] = 0;
			return line;
		}
		struct pollfd pf = {.fd = from_fd, .events = POLLIN};
		int pr = poll(&pf, 1, timeout_ms < 0 ? 100 : timeout_ms);
		if (pr <= 0) {
			if (timeout_ms >= 0) return NULL;
			// keep a TUI responsive while waiting on long extension work
			if (A.idle && A.running) A.idle();
			continue;
		}
		char buf[65536];
		ssize_t r = read(from_fd, buf, sizeof buf);
		if (r <= 0) {
			bridge_stop();
			return NULL;
		}
		sb_putn(&rbuf, buf, (size_t)r);
	}
}

static void reply(const char *id, yyjson_mut_doc *d, yyjson_mut_val *data) {
	yyjson_mut_val *r = yyjson_mut_obj(d);
	mset_str(d, r, "id", id);
	mset_str(d, r, "type", "result");
	mset_val(d, r, "data", data ? data : yyjson_mut_null(d));
	write_line(r);
}

static yyjson_mut_val *content_from(yyjson_mut_doc *d, yyjson_val *c) {
	if (yyjson_is_str(c)) {
		yyjson_mut_val *arr = yyjson_mut_arr(d);
		yyjson_mut_arr_append(arr, mtext_block(d, yyjson_get_str(c)));
		return arr;
	}
	return c ? yyjson_val_mut_copy(d, c) : yyjson_mut_arr(d);
}

static void set_active_tools(yyjson_val *names) {
	// keep built-ins that are named, plus extension tools
	char **v = xmalloc(sizeof(char *) * (yyjson_arr_size(names) + 1));
	size_t n = 0, i, m;
	yyjson_val *x;
	yyjson_arr_foreach(names, i, m, x) if (yyjson_is_str(x)) v[n++] = xstrdup(yyjson_get_str(x));
	for (size_t k = 0; k < A.ntools; k++) free(A.tools[k]);
	free(A.tools);
	A.tools = v;
	A.ntools = n;
}

// handle a host-initiated message (call or notify)
static void handle_host(yyjson_val *msg) {
	const char *type = jstr(msg, "type"), *method = jstr(msg, "method"), *id = jstr(msg, "id");
	yyjson_val *p = yyjson_obj_get(msg, "params");
	if (!method) return;
	yyjson_mut_doc *d = yyjson_mut_doc_new(NULL);
	if (!strcmp(method, "ui.notify")) {
		if (BRIDGE_UI.notify) BRIDGE_UI.notify(jstr(p, "message"), jstr(p, "type"));
		else fprintf(stderr, "%s\n", jstr(p, "message") ? jstr(p, "message") : "");
	} else if (!strcmp(method, "ui.setStatus") || !strcmp(method, "ui.setWorkingMessage")) {
		if (BRIDGE_UI.status) BRIDGE_UI.status(jstr(p, "key") ? jstr(p, "key") : "working", jstr(p, "text") ? jstr(p, "text") : jstr(p, "message"));
	} else if (!strcmp(method, "ui.setWidget")) {
		yyjson_val *c = yyjson_obj_get(p, "content");
		sb_t b = {0};
		size_t i, n;
		yyjson_val *x;
		yyjson_arr_foreach(c, i, n, x) sb_printf(&b, "%s%s", b.len ? "\n" : "", yyjson_get_str(x) ? yyjson_get_str(x) : "");
		if (BRIDGE_UI.status) BRIDGE_UI.status(jstr(p, "key") ? jstr(p, "key") : "widget", b.s);
		sb_free(&b);
	} else if (!strcmp(method, "ui.setEditorText") || !strcmp(method, "ui.pasteToEditor")) {
		if (BRIDGE_UI.set_editor) BRIDGE_UI.set_editor(jstr(p, "text"));
	} else if (!strcmp(method, "ui.select")) {
		yyjson_val *opts = yyjson_obj_get(p, "options"), *x;
		size_t n = yyjson_arr_size(opts), i, m;
		const char **o = xmalloc(sizeof(char *) * (n + 1));
		yyjson_arr_foreach(opts, i, m, x) o[i] = yyjson_get_str(x) ? yyjson_get_str(x) : "";
		int r = BRIDGE_UI.select ? BRIDGE_UI.select(jstr(p, "title"), o, n) : -1;
		reply(id, d, r >= 0 ? yyjson_mut_strcpy(d, o[r]) : NULL);
		free(o);
	} else if (!strcmp(method, "ui.confirm")) {
		const char *o[] = {"Yes", "No"};
		char *t = xasprintf("%s%s%s", jstr(p, "title") ? jstr(p, "title") : "", jstr(p, "message") ? ": " : "", jstr(p, "message") ? jstr(p, "message") : "");
		int r = BRIDGE_UI.select ? BRIDGE_UI.select(t, o, 2) : -1;
		free(t);
		reply(id, d, yyjson_mut_bool(d, r == 0));
	} else if (!strcmp(method, "ui.input")) {
		char *r = BRIDGE_UI.input ? BRIDGE_UI.input(jstr(p, "title"), jstr(p, "placeholder")) : NULL;
		reply(id, d, r ? yyjson_mut_strcpy(d, r) : NULL);
		free(r);
	} else if (!strcmp(method, "setModel")) {
		model_t *m = model_find(jstr(p, "provider") ? jstr(p, "provider") : "", jstr(p, "id") ? jstr(p, "id") : "");
		if (m) agent_set_model(m);
		reply(id, d, yyjson_mut_bool(d, m != NULL));
	} else if (!strcmp(method, "sendMessage")) {
		yyjson_val *m = yyjson_obj_get(p, "message"), *o = yyjson_obj_get(p, "options");
		yyjson_mut_val *e = yyjson_mut_obj(DOC);
		mset_str(DOC, e, "type", "custom_message");
		mset_str(DOC, e, "customType", jstr(m, "customType") ? jstr(m, "customType") : "extension");
		mset_val(DOC, e, "content", content_from(DOC, yyjson_obj_get(m, "content")));
		mset_bool(DOC, e, "display", jbool(m, "display", true));
		if (yyjson_obj_get(m, "details")) mset_val(DOC, e, "details", yyjson_val_mut_copy(DOC, yyjson_obj_get(m, "details")));
		session_append(e);
		if (BRIDGE_UI.notify && jbool(m, "display", true)) {
			yyjson_mut_val *c = mobj(e, "content");
			yyjson_mut_val *mm = yyjson_mut_obj(DOC);
			mset_val(DOC, mm, "content", yyjson_mut_val_mut_copy(DOC, c));
			char *t = msg_text(mm);
			if (*t) BRIDGE_UI.notify(t, "message");
			free(t);
		}
		if (jbool(o, "triggerTurn", false)) {
			if (A.running) agent_queue(&A.follow, "");
			else if (!pending_user) pending_user = xstrdup("");
		}
	} else if (!strcmp(method, "sendUserMessage")) {
		yyjson_val *c = yyjson_obj_get(p, "content"), *o = yyjson_obj_get(p, "options");
		char *text;
		if (yyjson_is_str(c)) text = xstrdup(yyjson_get_str(c));
		else {
			sb_t b = {0};
			size_t i, n;
			yyjson_val *x;
			yyjson_arr_foreach(c, i, n, x) if (jstr(x, "text")) sb_puts(&b, jstr(x, "text"));
			text = b.s ? sb_take(&b) : xstrdup("");
		}
		const char *as = jstr(o, "deliverAs");
		if (A.running) agent_queue(as && !strcmp(as, "steer") ? &A.steer : &A.follow, text);
		else {
			free(pending_user);
			pending_user = xstrdup(text);
		}
		free(text);
	} else if (!strcmp(method, "appendEntry")) {
		yyjson_mut_val *e = yyjson_mut_obj(DOC);
		mset_str(DOC, e, "type", "custom");
		mset_str(DOC, e, "customType", jstr(p, "customType"));
		mset_val(DOC, e, "data", yyjson_obj_get(p, "data") ? yyjson_val_mut_copy(DOC, yyjson_obj_get(p, "data")) : yyjson_mut_null(DOC));
		session_append(e);
	} else if (!strcmp(method, "setSessionName")) session_set_name(jstr(p, "name") ? jstr(p, "name") : "");
	else if (!strcmp(method, "setLabel")) {
		yyjson_mut_val *e = yyjson_mut_obj(DOC);
		mset_str(DOC, e, "type", "label");
		mset_str(DOC, e, "targetId", jstr(p, "entryId"));
		mset_str(DOC, e, "label", jstr(p, "label"));
		session_append(e);
	} else if (!strcmp(method, "setActiveTools")) set_active_tools(yyjson_obj_get(p, "names"));
	else if (!strcmp(method, "setThinkingLevel")) {
		if (jstr(p, "level")) agent_set_thinking(jstr(p, "level"));
	} else if (!strcmp(method, "abort")) A.abort_flag = 1;
	else if (!strcmp(method, "compact")) {
		if (!A.running) free(agent_compact(jstr(p, "customInstructions"), "manual"));
	} else if (!strcmp(method, "toolUpdate")) {
		yyjson_val *part = yyjson_obj_get(p, "partial");
		yyjson_mut_val *mm = yyjson_val_mut_copy(DOC, part);
		char *t = msg_text(mm);
		if (A.tool_update) A.tool_update(jstr(p, "toolCallId"), t);
		free(t);
	} else if (!strcmp(method, "shutdown")) {
		// extension asked to quit; modes check this via SIGTERM-like abort
		A.abort_flag = 1;
	}
	(void)type;
	yyjson_mut_doc_free(d);
}

static void dispatch_line(char *line, const char *want_id, yyjson_doc **out) {
	yyjson_doc *d = yyjson_read(line, strlen(line), 0);
	if (!d) return;
	yyjson_val *m = yyjson_doc_get_root(d);
	const char *type = jstr(m, "type");
	if (type && !strcmp(type, "result") && want_id && jstr(m, "id") && !strcmp(jstr(m, "id"), want_id)) {
		*out = d;
		return;
	}
	if (type && (!strcmp(type, "call") || !strcmp(type, "notify"))) handle_host(m);
	yyjson_doc_free(d);
}

yyjson_val *bridge_request(const char *type, yyjson_mut_doc *d, yyjson_mut_val *payload, char **err) {
	bridge_wait_ready();
	if (!bridge_active()) {
		if (err) *err = xstrdup("extension bridge not running");
		return NULL;
	}
	char id[32];
	snprintf(id, sizeof id, "c%ld", next_id++);
	yyjson_mut_val *msg = payload ? payload : yyjson_mut_obj(d);
	mset_str(d, msg, "id", id);
	mset_str(d, msg, "type", type);
	write_line(msg);
	yyjson_doc *res = NULL;
	bool was_reading = reading;
	reading = true;
	while (!res && bridge_active()) {
		char *line = read_line(-1);
		if (!line) break;
		dispatch_line(line, id, &res);
		free(line);
	}
	reading = was_reading;
	if (!res) {
		if (err) *err = xstrdup("extension bridge exited");
		return NULL;
	}
	if (last_doc) yyjson_doc_free(last_doc);
	last_doc = res;
	yyjson_val *root = yyjson_doc_get_root(res);
	if (!jbool(root, "ok", false)) {
		if (err) *err = xstrdup(jstr(root, "error") ? jstr(root, "error") : "extension error");
		return NULL;
	}
	return yyjson_obj_get(root, "data");
}

static void finish_init(yyjson_doc *res);

void bridge_poll(void) {
	if (!bridge_active() || reading) return;
	bool was_starting = starting;
	for (;;) {
		char *line = read_line(0);
		if (!line) break;
		yyjson_doc *res = NULL;
		dispatch_line(line, starting ? init_id : NULL, &res);
		free(line);
		if (res) finish_init(res);
	}
	if (was_starting && !bridge_active()) report("cpi: extension bridge exited during startup (see cpi-bridge.log)", "error");
}

void bridge_wait_ready(void) {
	if (!bridge_starting() || reading) return;
	yyjson_doc *res = NULL;
	reading = true;
	while (!res && bridge_active()) {
		char *line = read_line(-1);
		if (!line) break;
		dispatch_line(line, init_id, &res);
		free(line);
	}
	reading = false;
	if (res) finish_init(res);
	else {
		starting = false;
		report("cpi: extension bridge exited during startup (see cpi-bridge.log)", "error");
	}
}

void bridge_emit(const char *type, yyjson_mut_val *event) {
	if (!bridge_active() || !bridge_has_event(type)) return;
	yyjson_mut_doc *d = yyjson_mut_doc_new(NULL);
	yyjson_mut_val *p = yyjson_mut_obj(d);
	mset_val(d, p, "event", yyjson_mut_val_mut_copy(d, event));
	bridge_request("emit", d, p, NULL);
	yyjson_mut_doc_free(d);
}

void bridge_sync_state(void) {
	if (!bridge_active()) return;
	yyjson_mut_doc *d = yyjson_mut_doc_new(NULL);
	yyjson_mut_val *p = yyjson_mut_obj(d), *s = yyjson_mut_obj(d);
	if (A.model) mset_val(d, s, "model", yyjson_mut_val_mut_copy(d, A.model->raw));
	mset_str(d, s, "thinking", A.thinking);
	mset_bool(d, s, "idle", !A.running);
	yyjson_mut_val *tools = yyjson_mut_arr(d);
	for (size_t i = 0; i < A.ntools; i++) yyjson_mut_arr_add_strcpy(d, tools, A.tools[i]);
	mset_val(d, s, "activeTools", tools);
	if (session_name()) mset_str(d, s, "sessionName", session_name());
	mset_val(d, p, "state", s);
	if (SES.flushed && SES.file) mset_str(d, p, "sessionFile", SES.file);
	bridge_request("state", d, p, NULL);
	yyjson_mut_doc_free(d);
}

bool bridge_start(const char **ext_paths, size_t n, bool no_extensions, const char *mode, void (*ready)(void)) {
	char *host = find_host();
	if (!host) {
		fprintf(stderr, "cpi: extensions configured but bridge/host.mjs not found (set CPI_BRIDGE)\n");
		return false;
	}
	int in[2], outp[2];
	if (pipe2(in, O_CLOEXEC) < 0 || pipe2(outp, O_CLOEXEC) < 0) return false;
	child = fork();
	if (child == 0) {
		dup2(in[0], 0);
		dup2(outp[1], 1);
		// extension logs go to a file so they don't corrupt the TUI
		char *log = path_join(G.agent_dir, "cpi-bridge.log");
		int lf = open(log, O_WRONLY | O_CREAT | O_TRUNC, 0644);
		if (lf >= 0) dup2(lf, 2);
		setenv("PI_CODING_AGENT_DIR", G.agent_dir, 1);
		char *dist = path_join(G.package_dir, "dist/index.js");
		if (file_exists(dist) && !getenv("PI_PACKAGE_DIR")) setenv("PI_PACKAGE_DIR", G.package_dir, 1);
		free(dist);
		execlp("node", "node", "--no-warnings", host, (char *)NULL);
		_exit(127);
	}
	close(in[0]);
	close(outp[1]);
	to_fd = in[1];
	from_fd = outp[0];
	free(host);
	if (child < 0) return false;
	yyjson_mut_doc *d = yyjson_mut_doc_new(NULL);
	yyjson_mut_val *p = yyjson_mut_obj(d), *paths = yyjson_mut_arr(d);
	for (size_t i = 0; i < n; i++) {
		char *r = str_starts(ext_paths[i], "builtin:") ? xstrdup(ext_paths[i]) : path_resolve(ext_paths[i], G.cwd);
		yyjson_mut_arr_add_strcpy(d, paths, r);
		free(r);
	}
	mset_str(d, p, "cwd", G.cwd);
	mset_str(d, p, "agentDir", G.agent_dir);
	if (SES.flushed && SES.file) mset_str(d, p, "sessionFile", SES.file);
	mset_val(d, p, "extensionPaths", paths);
	mset_bool(d, p, "noExtensions", no_extensions);
	mset_bool(d, p, "trusted", G.trusted);
	mset_str(d, p, "mode", mode);
	snprintf(init_id, sizeof init_id, "c%ld", next_id++);
	mset_str(d, p, "id", init_id);
	mset_str(d, p, "type", "init");
	write_line(p);
	yyjson_mut_doc_free(d);
	on_ready = ready;
	starting = true;
	return true;
}

static void finish_init(yyjson_doc *res) {
	starting = false;
	yyjson_val *root = yyjson_doc_get_root(res), *r = yyjson_obj_get(root, "data");
	if (!jbool(root, "ok", false)) {
		char *m = xasprintf("cpi: extension bridge failed: %s", jstr(root, "error") ? jstr(root, "error") : "unknown error");
		report(m, "error");
		free(m);
		yyjson_doc_free(res);
		bridge_stop();
		return;
	}
	yyjson_val *ev = yyjson_obj_get(r, "events"), *x;
	size_t i, m;
	yyjson_arr_foreach(ev, i, m, x) {
		events = xrealloc(events, sizeof(char *) * (nevents + 1));
		events[nevents++] = xstrdup(yyjson_get_str(x));
	}
	yyjson_val *tools = yyjson_obj_get(r, "tools");
	yyjson_arr_foreach(tools, i, m, x) {
		EXT_TOOLS = xrealloc(EXT_TOOLS, sizeof(ext_tool_t) * (NEXT_TOOLS + 1));
		ext_tool_t *t = &EXT_TOOLS[NEXT_TOOLS++];
		memset(t, 0, sizeof *t);
		t->name = xstrdup(jstr(x, "name"));
		t->description = xstrdup(jstr(x, "description") ? jstr(x, "description") : "");
		t->snippet = jstr(x, "promptSnippet") ? xstrdup(jstr(x, "promptSnippet")) : NULL;
		t->parameters = yyjson_val_mut_copy(DOC, yyjson_obj_get(x, "parameters"));
		const char *exp = jstr(x, "exposure");
		t->hidden = exp && !strcmp(exp, "hidden");
		t->default_inactive = yyjson_is_false(yyjson_obj_get(x, "defaultActive"));
		yyjson_val *g = yyjson_obj_get(x, "promptGuidelines"), *gv;
		size_t a, b;
		yyjson_arr_foreach(g, a, b, gv) {
			t->guidelines = xrealloc(t->guidelines, sizeof(char *) * (t->nguidelines + 1));
			t->guidelines[t->nguidelines++] = xstrdup(yyjson_get_str(gv));
		}
	}
	yyjson_val *cmds = yyjson_obj_get(r, "commands");
	yyjson_arr_foreach(cmds, i, m, x) {
		EXT_CMDS = xrealloc(EXT_CMDS, sizeof(ext_cmd_t) * (NEXT_CMDS + 1));
		EXT_CMDS[NEXT_CMDS].name = xstrdup(jstr(x, "name"));
		EXT_CMDS[NEXT_CMDS++].description = jstr(x, "description") ? xstrdup(jstr(x, "description")) : NULL;
	}
	yyjson_val *errs = yyjson_obj_get(r, "errors");
	yyjson_arr_foreach(errs, i, m, x) {
		char *msg = xasprintf("Extension load error: %s", yyjson_get_str(x));
		report(msg, "error");
		free(msg);
	}
	yyjson_doc_free(res);
	if (on_ready) on_ready();
}

void bridge_stop(void) {
	if (child <= 0) return;
	close(to_fd);
	close(from_fd);
	int st;
	if (waitpid(child, &st, WNOHANG) == 0) {
		kill(child, SIGTERM);
		waitpid(child, &st, 0);
	}
	child = -1;
	starting = false;
}
