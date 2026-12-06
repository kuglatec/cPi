// RPC mode: JSONL commands on stdin, responses + events on stdout (modes/rpc/rpc-types.ts)
#include <errno.h>
#include <fcntl.h>
#include <poll.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

#include "agent.h"
#include "bridge.h"
#include "config.h"
#include "modes.h"
#include "prompt.h"
#include "session.h"

static sb_t inbuf;
static bool eof;
// a prompt received while idle; started from the main loop
static char *pending_prompt;
static yyjson_mut_val *pending_images;

static void out(yyjson_mut_val *v) {
	char *j = mjson(v);
	size_t n = strlen(j);
	j = xrealloc(j, n + 2);
	j[n] = '\n';
	for (size_t off = 0; off < n + 1;) {
		ssize_t w = write(1, j + off, n + 1 - off);
		if (w <= 0) break;
		off += (size_t)w;
	}
	free(j);
}

static yyjson_mut_val *resp(const char *id, const char *cmd, bool ok) {
	yyjson_mut_val *r = yyjson_mut_obj(DOC);
	if (id) mset_str(DOC, r, "id", id);
	mset_str(DOC, r, "type", "response");
	mset_str(DOC, r, "command", cmd);
	mset_bool(DOC, r, "success", ok);
	return r;
}
static void ok_data(const char *id, const char *cmd, yyjson_mut_val *data) {
	yyjson_mut_val *r = resp(id, cmd, true);
	if (data) mset_val(DOC, r, "data", data);
	out(r);
}
static void err(const char *id, const char *cmd, const char *msg) {
	yyjson_mut_val *r = resp(id, cmd, false);
	mset_str(DOC, r, "error", msg);
	out(r);
}

static yyjson_mut_val *model_json(model_t *m) { return m ? yyjson_mut_val_mut_copy(DOC, m->raw) : yyjson_mut_null(DOC); }

static yyjson_mut_val *state_json(void) {
	yyjson_mut_val *s = yyjson_mut_obj(DOC);
	mset_val(DOC, s, "model", model_json(A.model));
	mset_str(DOC, s, "thinkingLevel", A.thinking);
	mset_bool(DOC, s, "isStreaming", A.running);
	mset_bool(DOC, s, "isCompacting", false);
	mset_str(DOC, s, "steeringMode", A.steer_mode);
	mset_str(DOC, s, "followUpMode", A.follow_mode);
	if (SES.file) mset_str(DOC, s, "sessionFile", SES.file);
	mset_str(DOC, s, "sessionId", SES.id);
	if (session_name()) mset_str(DOC, s, "sessionName", session_name());
	mset_bool(DOC, s, "autoCompactionEnabled", A.auto_compact);
	size_t n;
	free(session_llm_messages(&n));
	mset_int(DOC, s, "messageCount", (int64_t)n);
	mset_int(DOC, s, "pendingMessageCount", (int64_t)(A.steer.n + A.follow.n));
	return s;
}

static void handle(const char *line);

// non-blocking drain of stdin; dispatches complete lines
static void pump(int timeout_ms) {
	struct pollfd pf = {.fd = 0, .events = POLLIN};
	if (eof || poll(&pf, 1, timeout_ms) <= 0) return;
	char buf[65536];
	ssize_t n = read(0, buf, sizeof buf);
	if (n <= 0) {
		eof = true;
		return;
	}
	sb_putn(&inbuf, buf, (size_t)n);
	char *nl;
	while (inbuf.s && (nl = memchr(inbuf.s, '\n', inbuf.len))) {
		size_t ll = (size_t)(nl - inbuf.s);
		char *line = xstrndup(inbuf.s, ll);
		if (ll && line[ll - 1] == '\r') line[ll - 1] = 0;
		memmove(inbuf.s, nl + 1, inbuf.len - ll - 1);
		inbuf.len -= ll + 1;
		inbuf.s[inbuf.len] = 0;
		if (*line) handle(line);
		free(line);
	}
}

static void idle(void) {
	pump(0);
	bridge_poll();
}

static void rpc_notify(const char *msg, const char *type) {
	yyjson_mut_val *e = ev_new("extension_ui_request");
	char id[32];
	snprintf(id, sizeof id, "n%lld", (long long)now_ms());
	mset_str(DOC, e, "id", id);
	mset_str(DOC, e, "method", "notify");
	mset_str(DOC, e, "message", msg);
	mset_str(DOC, e, "notifyType", type ? type : "info");
	out(e);
}

static bool cycle_model(void) {
	size_t idx = 0;
	for (size_t i = 0; i < MODELS.n; i++)
		if (&MODELS.v[i] == A.model) idx = i;
	for (size_t k = 1; k <= MODELS.n; k++) {
		model_t *m = &MODELS.v[(idx + k) % MODELS.n];
		if (provider_has_auth(m->provider)) {
			agent_set_model(m);
			return true;
		}
	}
	return false;
}

static void handle(const char *line) {
	yyjson_doc *d = yyjson_read(line, strlen(line), 0);
	yyjson_val *c = d ? yyjson_doc_get_root(d) : NULL;
	if (!yyjson_is_obj(c)) {
		err(NULL, "parse", "Invalid JSON command");
		if (d) yyjson_doc_free(d);
		return;
	}
	const char *id = jstr(c, "id"), *type = jstr(c, "type");
	if (!type) type = "";
	yyjson_val *imgs = yyjson_obj_get(c, "images");
	yyjson_mut_val *images = yyjson_is_arr(imgs) ? yyjson_val_mut_copy(DOC, imgs) : NULL;
	if (!strcmp(type, "prompt")) {
		const char *msg = jstr(c, "message");
		const char *sb = jstr(c, "streamingBehavior");
		yyjson_mut_val *data = yyjson_mut_obj(DOC);
		if (A.running) {
			if (!sb) err(id, type, "Agent is already processing. Specify streamingBehavior ('steer' or 'followUp') to queue the message.");
			else {
				agent_queue(!strcmp(sb, "steer") ? &A.steer : &A.follow, msg ? msg : "");
				mset_str(DOC, data, "disposition", "queued");
				ok_data(id, type, data);
			}
		} else if (msg && msg[0] == '/' && bridge_active()) {
			// extension command?
			const char *sp = strchr(msg, ' ');
			char *name = sp ? xstrndup(msg + 1, (size_t)(sp - msg - 1)) : xstrdup(msg + 1);
			bool found = false;
			for (size_t i = 0; i < NEXT_CMDS; i++) found |= !strcmp(EXT_CMDS[i].name, name);
			if (found) {
				yyjson_mut_doc *dd = yyjson_mut_doc_new(NULL);
				yyjson_mut_val *p = yyjson_mut_obj(dd);
				mset_str(dd, p, "name", name);
				mset_str(dd, p, "args", sp ? sp + 1 : "");
				bridge_request("command", dd, p, NULL);
				yyjson_mut_doc_free(dd);
				mset_str(DOC, data, "disposition", "handled");
			} else {
				free(pending_prompt);
				pending_prompt = xstrdup(msg);
				mset_str(DOC, data, "disposition", "started");
			}
			free(name);
			ok_data(id, type, data);
		} else {
			free(pending_prompt);
			pending_prompt = xstrdup(msg ? msg : "");
			pending_images = images;
			mset_str(DOC, data, "disposition", "started");
			ok_data(id, type, data);
		}
	} else if (!strcmp(type, "steer") || !strcmp(type, "follow_up")) {
		agent_queue(!strcmp(type, "steer") ? &A.steer : &A.follow, jstr(c, "message") ? jstr(c, "message") : "");
		yyjson_mut_val *data = yyjson_mut_obj(DOC);
		mset_str(DOC, data, "disposition", "queued");
		ok_data(id, type, data);
	} else if (!strcmp(type, "abort") || !strcmp(type, "abort_bash") || !strcmp(type, "abort_retry")) {
		A.abort_flag = 1;
		ok_data(id, type, NULL);
	} else if (!strcmp(type, "clear_queue")) {
		yyjson_mut_val *data = yyjson_mut_obj(DOC), *s = yyjson_mut_arr(DOC), *f = yyjson_mut_arr(DOC);
		for (size_t i = 0; i < A.steer.n; i++) yyjson_mut_arr_add_strcpy(DOC, s, A.steer.v[i]), free(A.steer.v[i]);
		for (size_t i = 0; i < A.follow.n; i++) yyjson_mut_arr_add_strcpy(DOC, f, A.follow.v[i]), free(A.follow.v[i]);
		A.steer.n = A.follow.n = 0;
		mset_val(DOC, data, "steering", s);
		mset_val(DOC, data, "followUp", f);
		ok_data(id, type, data);
	} else if (!strcmp(type, "new_session")) {
		if (A.running) err(id, type, "Cannot start a new session while the agent is running");
		else {
			char *dir = SES.dir ? xstrdup(SES.dir) : session_dir_for_cwd(NULL);
			bool persist = SES.persist;
			session_new(dir, NULL, jstr(c, "parentSession"), persist);
			free(dir);
			session_append_model_change(A.model->provider, A.model->id);
			session_append_thinking_change(A.thinking);
			yyjson_mut_val *data = yyjson_mut_obj(DOC);
			mset_bool(DOC, data, "cancelled", false);
			ok_data(id, type, data);
		}
	} else if (!strcmp(type, "get_state")) {
		ok_data(id, type, state_json());
	} else if (!strcmp(type, "set_model")) {
		model_t *m = model_find(jstr(c, "provider") ? jstr(c, "provider") : "", jstr(c, "modelId") ? jstr(c, "modelId") : "");
		if (!m) err(id, type, "Model not found");
		else {
			agent_set_model(m);
			ok_data(id, type, model_json(m));
		}
	} else if (!strcmp(type, "cycle_model")) {
		if (!cycle_model()) ok_data(id, type, yyjson_mut_null(DOC));
		else {
			yyjson_mut_val *data = yyjson_mut_obj(DOC);
			mset_val(DOC, data, "model", model_json(A.model));
			mset_str(DOC, data, "thinkingLevel", A.thinking);
			mset_bool(DOC, data, "isScoped", false);
			ok_data(id, type, data);
		}
	} else if (!strcmp(type, "get_available_models")) {
		yyjson_mut_val *data = yyjson_mut_obj(DOC), *arr = yyjson_mut_arr(DOC);
		for (size_t i = 0; i < MODELS.n; i++)
			if (provider_has_auth(MODELS.v[i].provider)) yyjson_mut_arr_append(arr, model_json(&MODELS.v[i]));
		mset_val(DOC, data, "models", arr);
		ok_data(id, type, data);
	} else if (!strcmp(type, "set_thinking_level")) {
		const char *l = jstr(c, "level");
		if (!l || !is_valid_thinking_level(l)) err(id, type, "Invalid thinking level");
		else {
			agent_set_thinking(l);
			ok_data(id, type, NULL);
		}
	} else if (!strcmp(type, "cycle_thinking_level")) {
		if (!A.model->reasoning) ok_data(id, type, yyjson_mut_null(DOC));
		else {
			int cur = 0;
			for (int i = 0; THINKING_LEVELS[i]; i++)
				if (!strcmp(THINKING_LEVELS[i], A.thinking)) cur = i;
			for (int k = 1; k <= 7; k++) {
				const char *l = THINKING_LEVELS[(cur + k) % 7];
				if (model_supports_level(A.model, l)) {
					agent_set_thinking(l);
					break;
				}
			}
			yyjson_mut_val *data = yyjson_mut_obj(DOC);
			mset_str(DOC, data, "level", A.thinking);
			ok_data(id, type, data);
		}
	} else if (!strcmp(type, "get_available_thinking_levels")) {
		yyjson_mut_val *data = yyjson_mut_obj(DOC), *arr = yyjson_mut_arr(DOC);
		for (int i = 0; THINKING_LEVELS[i]; i++)
			if (model_supports_level(A.model, THINKING_LEVELS[i])) yyjson_mut_arr_add_str(DOC, arr, THINKING_LEVELS[i]);
		mset_val(DOC, data, "levels", arr);
		ok_data(id, type, data);
	} else if (!strcmp(type, "set_steering_mode") || !strcmp(type, "set_follow_up_mode")) {
		const char *m = jstr(c, "mode");
		if (!m || (strcmp(m, "all") && strcmp(m, "one-at-a-time"))) err(id, type, "Invalid mode");
		else {
			char **dst = !strcmp(type, "set_steering_mode") ? &A.steer_mode : &A.follow_mode;
			free(*dst);
			*dst = xstrdup(m);
			ok_data(id, type, NULL);
		}
	} else if (!strcmp(type, "compact")) {
		char *e = agent_compact(jstr(c, "customInstructions"), "manual");
		if (e) {
			err(id, type, e);
			free(e);
		} else {
			entry_t *le = session_get(SES.leaf);
			yyjson_mut_val *data = yyjson_mut_obj(DOC);
			mset_str(DOC, data, "summary", mstr(le->v, "summary"));
			mset_str(DOC, data, "firstKeptEntryId", mstr(le->v, "firstKeptEntryId"));
			mset_val(DOC, data, "tokensBefore", yyjson_mut_val_mut_copy(DOC, mobj(le->v, "tokensBefore")));
			ok_data(id, type, data);
		}
	} else if (!strcmp(type, "set_auto_compaction") || !strcmp(type, "set_auto_retry")) {
		bool en = jbool(c, "enabled", true);
		if (!strcmp(type, "set_auto_compaction")) A.auto_compact = en;
		else A.auto_retry = en;
		ok_data(id, type, NULL);
	} else if (!strcmp(type, "bash")) {
		const char *cmd = jstr(c, "command");
		agent_user_bash(cmd ? cmd : "", jbool(c, "excludeFromContext", false));
		entry_t *le = session_get(SES.leaf);
		yyjson_mut_val *m = mobj(le->v, "message"), *data = yyjson_mut_obj(DOC);
		mset_str(DOC, data, "output", mstr(m, "output"));
		mset_val(DOC, data, "exitCode", yyjson_mut_val_mut_copy(DOC, mobj(m, "exitCode")));
		mset_bool(DOC, data, "cancelled", yyjson_mut_get_bool(mobj(m, "cancelled")));
		mset_bool(DOC, data, "truncated", yyjson_mut_get_bool(mobj(m, "truncated")));
		if (mstr(m, "fullOutputPath")) mset_str(DOC, data, "fullOutputPath", mstr(m, "fullOutputPath"));
		ok_data(id, type, data);
	} else if (!strcmp(type, "get_session_stats")) {
		yyjson_mut_val *data = yyjson_mut_obj(DOC);
		agent_session_stats(DOC, data);
		ok_data(id, type, data);
	} else if (!strcmp(type, "switch_session")) {
		char *e = NULL;
		const char *p = jstr(c, "sessionPath");
		if (A.running) err(id, type, "Cannot switch sessions while the agent is running");
		else if (!p || !session_open(p, &e)) {
			err(id, type, e ? e : "sessionPath required");
			free(e);
		} else {
			yyjson_mut_val *data = yyjson_mut_obj(DOC);
			mset_bool(DOC, data, "cancelled", false);
			ok_data(id, type, data);
		}
	} else if (!strcmp(type, "fork") || !strcmp(type, "clone")) {
		const char *eid = jstr(c, "entryId");
		entry_t *e = !strcmp(type, "clone") ? session_get(SES.leaf) : session_get(eid);
		if (!e) err(id, type, "Entry not found");
		else {
			// fork: branch before the selected user message and return its text
			char *text = NULL;
			const char *leaf = e->id;
			if (!strcmp(type, "fork")) {
				yyjson_mut_val *m = mobj(e->v, "message");
				text = m ? msg_text(m) : xstrdup("");
				leaf = e->parent;
			}
			session_fork_to_new(leaf);
			yyjson_mut_val *data = yyjson_mut_obj(DOC);
			if (text) mset_str(DOC, data, "text", text);
			mset_bool(DOC, data, "cancelled", false);
			free(text);
			ok_data(id, type, data);
		}
	} else if (!strcmp(type, "get_fork_messages")) {
		yyjson_mut_val *data = yyjson_mut_obj(DOC), *arr = yyjson_mut_arr(DOC);
		size_t n;
		entry_t **p = session_path(&n);
		for (size_t i = 0; i < n; i++) {
			yyjson_mut_val *m = mobj(p[i]->v, "message");
			if (!m || !mstr(m, "role") || strcmp(mstr(m, "role"), "user")) continue;
			yyjson_mut_val *o = yyjson_mut_obj(DOC);
			char *t = msg_text(m);
			mset_str(DOC, o, "entryId", p[i]->id);
			mset_str(DOC, o, "text", t);
			free(t);
			yyjson_mut_arr_append(arr, o);
		}
		free(p);
		mset_val(DOC, data, "messages", arr);
		ok_data(id, type, data);
	} else if (!strcmp(type, "get_entries")) {
		const char *since = jstr(c, "since");
		yyjson_mut_val *data = yyjson_mut_obj(DOC), *arr = yyjson_mut_arr(DOC);
		bool on = !since;
		for (size_t i = 0; i < SES.n; i++) {
			if (on) yyjson_mut_arr_append(arr, yyjson_mut_val_mut_copy(DOC, SES.e[i].v));
			if (since && SES.e[i].id && !strcmp(SES.e[i].id, since)) on = true;
		}
		mset_val(DOC, data, "entries", arr);
		ok_data(id, type, data);
	} else if (!strcmp(type, "get_tree")) {
		// pi's SessionTreeNode: {entry, children, label?}; labels resolved from label entries
		yyjson_mut_val *data = yyjson_mut_obj(DOC), *roots = yyjson_mut_arr(DOC);
		yyjson_mut_val **nodes = xmalloc(sizeof(yyjson_mut_val *) * (SES.n + 1));
		for (size_t i = 0; i < SES.n; i++) {
			nodes[i] = yyjson_mut_obj(DOC);
			mset_val(DOC, nodes[i], "entry", yyjson_mut_val_mut_copy(DOC, SES.e[i].v));
			mset_val(DOC, nodes[i], "children", yyjson_mut_arr(DOC));
		}
		for (size_t i = 0; i < SES.n; i++) {
			const char *t = mstr(SES.e[i].v, "type");
			if (t && !strcmp(t, "label"))
				for (size_t j = 0; j < SES.n; j++)
					if (SES.e[j].id && mstr(SES.e[i].v, "targetId") && !strcmp(SES.e[j].id, mstr(SES.e[i].v, "targetId"))) {
						if (mstr(SES.e[i].v, "label")) mset_str(DOC, nodes[j], "label", mstr(SES.e[i].v, "label"));
						else yyjson_mut_obj_remove_str(nodes[j], "label");
						mset_str(DOC, nodes[j], "labelTimestamp", mstr(SES.e[i].v, "timestamp"));
					}
		}
		for (size_t i = 0; i < SES.n; i++) {
			size_t parent = SES.n;
			for (size_t j = 0; SES.e[i].parent && j < SES.n; j++)
				if (SES.e[j].id && !strcmp(SES.e[j].id, SES.e[i].parent)) parent = j;
			yyjson_mut_arr_append(parent < SES.n ? mobj(nodes[parent], "children") : roots, nodes[i]);
		}
		free(nodes);
		mset_val(DOC, data, "tree", roots);
		mset_str(DOC, data, "leafId", SES.leaf);
		ok_data(id, type, data);
	} else if (!strcmp(type, "get_last_assistant_text")) {
		char *t = last_assistant_text();
		yyjson_mut_val *data = yyjson_mut_obj(DOC);
		mset_str(DOC, data, "text", t);
		free(t);
		ok_data(id, type, data);
	} else if (!strcmp(type, "set_session_name")) {
		session_set_name(jstr(c, "name") ? jstr(c, "name") : "");
		ok_data(id, type, NULL);
	} else if (!strcmp(type, "get_messages")) {
		size_t n;
		entry_t **p = session_path(&n);
		yyjson_mut_val *data = yyjson_mut_obj(DOC), *arr = yyjson_mut_arr(DOC);
		for (size_t i = 0; i < n; i++) {
			yyjson_mut_val *m = mobj(p[i]->v, "message");
			if (m && mstr(m, "role") && strcmp(mstr(m, "role"), "system")) yyjson_mut_arr_append(arr, yyjson_mut_val_mut_copy(DOC, m));
		}
		free(p);
		mset_val(DOC, data, "messages", arr);
		ok_data(id, type, data);
	} else if (!strcmp(type, "get_commands")) {
		yyjson_mut_val *data = yyjson_mut_obj(DOC), *arr = yyjson_mut_arr(DOC);
		for (size_t i = 0; i < RES.ntemplates; i++) {
			yyjson_mut_val *o = yyjson_mut_obj(DOC);
			mset_str(DOC, o, "name", RES.templates[i].name);
			mset_str(DOC, o, "description", RES.templates[i].description);
			mset_str(DOC, o, "source", "prompt");
			yyjson_mut_arr_append(arr, o);
		}
		for (size_t i = 0; i < RES.nskills; i++) {
			yyjson_mut_val *o = yyjson_mut_obj(DOC);
			char *nm = xasprintf("skill:%s", RES.skills[i].name);
			mset_str(DOC, o, "name", nm);
			free(nm);
			mset_str(DOC, o, "description", RES.skills[i].description);
			mset_str(DOC, o, "source", "skill");
			yyjson_mut_arr_append(arr, o);
		}
		mset_val(DOC, data, "commands", arr);
		ok_data(id, type, data);
	} else if (!strcmp(type, "export_html")) {
		err(id, type, "export_html is not supported by cpi yet");
	} else if (!strcmp(type, "extension_ui_response")) {
		// no extension UI requests are issued without the bridge
	} else {
		char *m = xasprintf("Unknown command: %s", type);
		err(id, type, m);
		free(m);
	}
	yyjson_doc_free(d);
}

int mode_rpc(void) {
	A.emit = out;
	A.idle = idle;
	BRIDGE_UI.notify = rpc_notify;
	while (!eof || pending_prompt) {
		char *ext = bridge_take_pending();
		if (ext && !pending_prompt) pending_prompt = ext;
		else free(ext);
		if (pending_prompt) {
			char *p = pending_prompt;
			yyjson_mut_val *im = pending_images;
			pending_prompt = NULL;
			pending_images = NULL;
			agent_prompt(p, im);
			free(p);
			continue;
		}
		if (bridge_active()) {
			pump(50);
			bridge_poll();
		} else pump(-1);
	}
	return 0;
}
