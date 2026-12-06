// Agent loop: turns, tools, queues, retry, compaction. Mirrors packages/agent + agent-session.ts.
#define PCRE2_CODE_UNIT_WIDTH 8
#include "agent.h"

#include <math.h>
#include <pcre2.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

#include "bridge.h"
#include "config.h"
#include "prompt.h"
#include "session.h"
#include "tools.h"

agent_t A;

yyjson_mut_val *ev_new(const char *type) {
	yyjson_mut_val *e = yyjson_mut_obj(DOC);
	mset_str(DOC, e, "type", type);
	return e;
}
static void emit(yyjson_mut_val *e) {
	if (A.emit) A.emit(e);
	const char *t = mstr(e, "type");
	if (strcmp(t, "message_update") && bridge_has_event(t)) bridge_emit(t, e);
}
bool agent_should_abort(void *ud) {
	(void)ud;
	if (A.idle) A.idle();
	return A.abort_flag != 0;
}

void agent_init(model_t *m, const char *thinking) {
	A.model = m;
	A.thinking = xstrdup(m ? clamp_thinking_level(m, thinking) : thinking);
	A.steer_mode = xstrdup(setting_str("steeringMode", "one-at-a-time"));
	A.follow_mode = xstrdup(setting_str("followUpMode", "one-at-a-time"));
	A.auto_compact = setting_bool("compaction.enabled", true);
	A.auto_retry = setting_bool("retry.enabled", true);
}

void agent_set_model(model_t *m) {
	A.model = m;
	session_append_model_change(m->provider, m->id);
	const char *t = clamp_thinking_level(m, A.thinking);
	if (strcmp(t, A.thinking)) agent_set_thinking(t);
}

void agent_set_thinking(const char *level) {
	free(A.thinking);
	A.thinking = xstrdup(A.model ? clamp_thinking_level(A.model, level) : level);
	session_append_thinking_change(A.thinking);
	yyjson_mut_val *e = ev_new("thinking_level_changed");
	mset_str(DOC, e, "level", A.thinking);
	emit(e);
}

void agent_queue(strq_t *q, const char *text) {
	q->v = xrealloc(q->v, sizeof(char *) * (q->n + 1));
	q->v[q->n++] = xstrdup(text);
	yyjson_mut_val *e = ev_new("queue_update"), *s = yyjson_mut_arr(DOC), *f = yyjson_mut_arr(DOC);
	for (size_t i = 0; i < A.steer.n; i++) yyjson_mut_arr_add_strcpy(DOC, s, A.steer.v[i]);
	for (size_t i = 0; i < A.follow.n; i++) yyjson_mut_arr_add_strcpy(DOC, f, A.follow.v[i]);
	mset_val(DOC, e, "steering", s);
	mset_val(DOC, e, "followUp", f);
	emit(e);
}

// pop per mode; returns joined list of texts (owned array)
static char **dequeue(strq_t *q, const char *mode, size_t *n) {
	*n = 0;
	if (!q->n) return NULL;
	size_t take = !strcmp(mode, "all") ? q->n : 1;
	char **out = xmalloc(sizeof(char *) * take);
	for (size_t i = 0; i < take; i++) out[i] = q->v[i];
	memmove(q->v, q->v + take, sizeof(char *) * (q->n - take));
	q->n -= take;
	*n = take;
	return out;
}

// ---------------------------------------------------------------- system message

static yyjson_mut_val *tool_decl(const tool_def_t *t) {
	yyjson_mut_val *o = yyjson_mut_obj(DOC);
	mset_str(DOC, o, "name", t->name);
	mset_str(DOC, o, "description", t->description);
	yyjson_doc *d = yyjson_read(t->schema, strlen(t->schema), 0);
	mset_val(DOC, o, "parameters", yyjson_val_mut_copy(DOC, yyjson_doc_get_root(d)));
	yyjson_doc_free(d);
	if (!strcmp(t->name, "read") || !strcmp(t->name, "bash") || !strcmp(t->name, "edit") || !strcmp(t->name, "write")) {
		yyjson_mut_val *cs = yyjson_mut_obj(DOC);
		mset_str(DOC, cs, "type", "json_schema");
		mset_str(DOC, cs, "strict", "prefer");
		mset_val(DOC, o, "constrainedSampling", cs);
	}
	return o;
}

static yyjson_mut_val *decl_for(const char *name) {
	const tool_def_t *t = tool_find(name);
	if (t) return tool_decl(t);
	const ext_tool_t *et = ext_tool_find(name);
	if (!et) return NULL;
	yyjson_mut_val *o = yyjson_mut_obj(DOC);
	mset_str(DOC, o, "name", et->name);
	mset_str(DOC, o, "description", et->description);
	mset_val(DOC, o, "parameters", yyjson_mut_val_mut_copy(DOC, et->parameters));
	return o;
}

static bool json_eq(yyjson_mut_val *a, yyjson_mut_val *b) {
	char *x = mjson(a), *y = mjson(b);
	bool eq = !strcmp(x, y);
	free(x);
	free(y);
	return eq;
}

// Append a system message when the prompt sections or tool loadout changed (or none exists yet).
static yyjson_mut_val *ensure_system_message(void) {
	yyjson_mut_val *want = build_system_sections((const char **)A.tools, A.ntools);
	yyjson_mut_val *have = session_current_sections();
	yyjson_mut_val *have_tools = session_current_tools();
	yyjson_mut_val *patch = yyjson_mut_obj(DOC), *k, *v;
	size_t i, n;
	yyjson_mut_obj_foreach(want, i, n, k, v) {
		yyjson_mut_val *h = have ? mobj(have, yyjson_mut_get_str(k)) : NULL;
		if (!h || strcmp(yyjson_mut_get_str(h) ? yyjson_mut_get_str(h) : "", yyjson_mut_get_str(v)))
			mset_val(DOC, patch, yyjson_mut_get_str(k), yyjson_mut_val_mut_copy(DOC, v));
	}
	if (have)
		yyjson_mut_obj_foreach(have, i, n, k, v) if (!mobj(want, yyjson_mut_get_str(k))) mset_val(DOC, patch, yyjson_mut_get_str(k), yyjson_mut_null(DOC));
	yyjson_mut_val *added = yyjson_mut_arr(DOC), *removed = yyjson_mut_arr(DOC);
	for (size_t t = 0; t < A.ntools; t++) {
		yyjson_mut_val *decl = decl_for(A.tools[t]), *prev = NULL, *x;
		if (!decl) continue;
		size_t a, b;
		yyjson_mut_arr_foreach(have_tools, a, b, x) if (!strcmp(mstr(x, "name"), A.tools[t])) prev = x;
		if (!prev || !json_eq(prev, decl)) yyjson_mut_arr_append(added, decl);
	}
	yyjson_mut_val *x;
	yyjson_mut_arr_foreach(have_tools, i, n, x) {
		bool keep = false;
		for (size_t t = 0; t < A.ntools; t++)
			if (!strcmp(A.tools[t], mstr(x, "name"))) {
				yyjson_mut_val *decl = decl_for(A.tools[t]);
				keep = decl && json_eq(decl, x);
			}
		if (!keep) {
			yyjson_mut_val *r = yyjson_mut_obj(DOC);
			mset_str(DOC, r, "name", mstr(x, "name"));
			yyjson_mut_arr_append(removed, r);
		}
	}
	if (!yyjson_mut_obj_size(patch) && !yyjson_mut_arr_size(added) && !yyjson_mut_arr_size(removed)) return NULL;
	yyjson_mut_val *m = yyjson_mut_obj(DOC);
	mset_str(DOC, m, "role", "system");
	mset_str(DOC, m, "content", "");
	if (yyjson_mut_obj_size(patch)) mset_val(DOC, m, "sections", patch);
	if (yyjson_mut_arr_size(added)) mset_val(DOC, m, "toolsAdded", added);
	if (yyjson_mut_arr_size(removed)) mset_val(DOC, m, "toolsRemoved", removed);
	mset_int(DOC, m, "timestamp", now_ms());
	return m;
}

// ---------------------------------------------------------------- context

static void build_ctx(llm_ctx_t *c, char **sys_out) {
	yyjson_mut_val *secs = session_current_sections();
	*sys_out = secs ? render_system_prompt(secs) : xstrdup("");
	c->system = *sys_out;
	c->msgs = session_llm_messages(&c->nmsgs);
	c->tools = session_current_tools();
	if (bridge_has_event("context")) {
		yyjson_mut_doc *d = yyjson_mut_doc_new(NULL);
		yyjson_mut_val *p = yyjson_mut_obj(d), *arr = yyjson_mut_arr(d);
		for (size_t i = 0; i < c->nmsgs; i++) yyjson_mut_arr_append(arr, yyjson_mut_val_mut_copy(d, c->msgs[i]));
		mset_val(d, p, "messages", arr);
		yyjson_val *r = bridge_request("context", d, p, NULL);
		if (yyjson_is_arr(r)) {
			free(c->msgs);
			c->nmsgs = 0;
			c->msgs = xmalloc(sizeof(yyjson_mut_val *) * (yyjson_arr_size(r) + 1));
			size_t i, n;
			yyjson_val *x;
			yyjson_arr_foreach(r, i, n, x) c->msgs[c->nmsgs++] = yyjson_val_mut_copy(DOC, x);
		}
		yyjson_mut_doc_free(d);
	}
}

static void on_update(void *ud, yyjson_mut_val *partial, yyjson_mut_val *event) {
	(void)ud;
	yyjson_mut_val *e = ev_new("message_update");
	mset_val(DOC, e, "usage", yyjson_mut_val_mut_copy(DOC, mobj(partial, "usage")));
	mset_val(DOC, e, "assistantMessageEvent", event);
	emit(e);
}

static void emit_message(const char *type, yyjson_mut_val *msg) {
	yyjson_mut_val *e = ev_new(type);
	mset_val(DOC, e, "message", yyjson_mut_val_mut_copy(DOC, msg));
	emit(e);
}

static void run_add(yyjson_mut_val *msg) {
	if (A.run_messages) yyjson_mut_arr_append(A.run_messages, yyjson_mut_val_mut_copy(DOC, msg));
}

// ---------------------------------------------------------------- retry classification

static bool re_match(const char *pattern, const char *text) {
	int errc;
	PCRE2_SIZE erro;
	pcre2_code *re = pcre2_compile((PCRE2_SPTR)pattern, PCRE2_ZERO_TERMINATED, PCRE2_CASELESS | PCRE2_UTF, &errc, &erro, NULL);
	if (!re) return false;
	pcre2_match_data *md = pcre2_match_data_create_from_pattern(re, NULL);
	int rc = pcre2_match(re, (PCRE2_SPTR)text, strlen(text), 0, 0, md, NULL);
	pcre2_match_data_free(md);
	pcre2_code_free(re);
	return rc >= 0;
}

static const char *NON_RETRYABLE =
    "GoUsageLimitError|FreeUsageLimitError|Monthly usage limit reached|available balance|insufficient_quota|out of budget|quota "
    "exceeded|billing|subscription_sharing_usage_limit_exceeded|subscription_sharing_workplace_individual_usage_limit_exceeded|"
    "\"code\"\\s*:\\s*\"?1308(?![0-9])";
static const char *RETRYABLE =
    "overloaded|server_busy|servers are currently busy|currently experiencing high demand|model is at capacity|admission "
    "ceiling|rate.?limit|too many requests|(?<![a-z0-9])(?:429|500|502|503|504|520|524|525)(?![a-z0-9])|service.?(?:is.?)?(?:"
    "temporarily.?)?unavailable|provider.?(?:is.?)?temporarily.?unavailable|server.?error|internal.?error|provider.?returned.?(?:"
    "an.?)?error|\"type\"\\s*:\\s*\"api_error\"|exceeded request buffer limit while retrying upstream|unable to forward "
    "upstream|upstream.?request.?failed|upstream_stream_read_error|stream was interrupted|http/?2 stream "
    "failed|network.?error|connection.?error|connection.?refused|connection.?lost|connection.?closed|other side closed|fetch "
    "failed|request to \\S+ failed, reason:|getaddrinfo|(?<![a-z0-9_])(?:ECONNRESET|ECONNABORTED|ECONNREFUSED|ETIMEDOUT|EPIPE)(?!["
    "a-z0-9_])|connection reset by peer|ENOTFOUND|EAI_AGAIN|upstream.?connect|reset before headers|socket hang up|socket "
    "connection was closed|timed? out|timeout|terminated|websocket.?closed|websocket.?error|ended without|stream ended before "
    "message_stop|returned an empty response|stopped before completing the response|stream disconnected before "
    "completion|Couldn't resolve host|Failure when receiving data|SSL connect error|Send failure";
static const char *OVERFLOW =
    "prompt (?:is )?too long|prompt exceeds max length|request_too_large|input is too long for requested model|exceeds the "
    "context window|exceeds (?:the )?(?:model'?s )?maximum context length|context window exceeded|input token count.*exceeds the "
    "maximum|maximum prompt length is \\d+|reduce the length of the messages|maximum context length is \\d+ tokens|exceeds (?:the "
    ")?maximum allowed input length|is longer than the model'?s context length|exceeds the limit of \\d+|exceeds the available "
    "context size|greater than the context length|context window exceeds limit|exceeded model token limit|too large for model "
    "with \\d+ maximum context length|model_context_window_exceeded|context[_ ]length[_ ]exceeded|too many tokens|token limit "
    "exceeded|^413(?:\\s|:|$)";

static bool is_retryable(yyjson_mut_val *msg) {
	const char *sr = mstr(msg, "stopReason"), *em = mstr(msg, "errorMessage");
	if (!sr || strcmp(sr, "error") || !em) return false;
	if (re_match(NON_RETRYABLE, em)) return false;
	return re_match(RETRYABLE, em);
}
static bool is_overflow(yyjson_mut_val *msg) {
	const char *sr = mstr(msg, "stopReason"), *em = mstr(msg, "errorMessage");
	return sr && !strcmp(sr, "error") && em && re_match(OVERFLOW, em);
}

static void sleep_ms(double ms) {
	double end = mono_ms() + ms;
	while (mono_ms() < end && !A.abort_flag) {
		struct timespec ts = {0, 20 * 1000000};
		nanosleep(&ts, NULL);
		if (A.idle) A.idle();
	}
}

// ---------------------------------------------------------------- tools

static yyjson_mut_val *cur_tool_call; // tool call being executed (for update events)

static void tool_progress(void *ud, const char *partial) {
	if (A.tool_update && partial) A.tool_update((const char *)ud, partial);
	if (!cur_tool_call) return;
	yyjson_mut_val *e = ev_new("tool_execution_update"), *pr = yyjson_mut_obj(DOC), *c = yyjson_mut_arr(DOC);
	mset_str(DOC, e, "toolCallId", mstr(cur_tool_call, "id"));
	mset_str(DOC, e, "toolName", mstr(cur_tool_call, "name"));
	yyjson_mut_val *args = mobj(cur_tool_call, "arguments");
	mset_val(DOC, e, "args", args ? yyjson_mut_val_mut_copy(DOC, args) : yyjson_mut_obj(DOC));
	if (partial) yyjson_mut_arr_append(c, mtext_block(DOC, partial));
	mset_val(DOC, pr, "content", c);
	if (partial) mset_val(DOC, pr, "details", yyjson_mut_obj(DOC));
	mset_val(DOC, e, "partialResult", pr);
	emit(e);
}

static yyjson_mut_val *run_tool(yyjson_mut_val *call) {
	const char *id = mstr(call, "id"), *name = mstr(call, "name");
	yyjson_mut_val *args = mobj(call, "arguments");
	yyjson_mut_val *e = ev_new("tool_execution_start");
	mset_str(DOC, e, "toolCallId", id);
	mset_str(DOC, e, "toolName", name);
	mset_val(DOC, e, "args", args ? yyjson_mut_val_mut_copy(DOC, args) : yyjson_mut_obj(DOC));
	emit(e);
	tool_out_t out = {0};
	double t0 = mono_ms();
	bool ran = false;
	const tool_def_t *t = NULL;
	bool active = false;
	for (size_t i = 0; i < A.ntools; i++)
		if (!strcmp(A.tools[i], name)) active = true;
	if (active) t = tool_find(name);
	const ext_tool_t *et = active && !t ? ext_tool_find(name) : NULL;
	char *blocked = NULL;
	if (bridge_has_event("tool_call") && !A.abort_flag) {
		yyjson_mut_doc *d = yyjson_mut_doc_new(NULL);
		yyjson_mut_val *p = yyjson_mut_obj(d), *ev = yyjson_mut_obj(d);
		mset_str(d, ev, "type", "tool_call");
		mset_str(d, ev, "toolCallId", id);
		mset_str(d, ev, "toolName", name);
		mset_val(d, ev, "input", args ? yyjson_mut_val_mut_copy(d, args) : yyjson_mut_obj(d));
		mset_val(d, p, "event", ev);
		yyjson_val *r = bridge_request("tool_call", d, p, NULL);
		yyjson_val *res = yyjson_obj_get(r, "result"), *input = yyjson_obj_get(r, "input");
		if (yyjson_is_obj(input)) {
			args = yyjson_val_mut_copy(DOC, input);
			mset_val(DOC, call, "arguments", yyjson_mut_val_mut_copy(DOC, args));
		}
		if (jbool(res, "block", false)) blocked = xstrdup(jstr(res, "reason") ? jstr(res, "reason") : "Tool call was blocked by an extension");
		yyjson_mut_doc_free(d);
	}
	if (blocked) out = (tool_out_t){.text = blocked, .is_error = true};
	else if (A.abort_flag) out = (tool_out_t){.text = xstrdup("Operation aborted"), .is_error = true};
	else if (mstr(call, "argumentsError")) out = (tool_out_t){.text = xasprintf("Tool \"%s\" arguments are not valid JSON", name), .is_error = true};
	else if (et) {
		yyjson_mut_doc *d = yyjson_mut_doc_new(NULL);
		yyjson_mut_val *p = yyjson_mut_obj(d);
		mset_str(d, p, "toolCallId", id);
		mset_str(d, p, "name", name);
		mset_val(d, p, "args", args ? yyjson_mut_val_mut_copy(d, args) : yyjson_mut_obj(d));
		char *err = NULL;
		yyjson_val *r = bridge_request("tool_execute", d, p, &err);
		if (!r) out = (tool_out_t){.text = err ? err : xstrdup("extension tool failed"), .is_error = true};
		else {
			yyjson_val *content = yyjson_obj_get(r, "content"), *x;
			sb_t b = {0};
			size_t i, n;
			out.extra = yyjson_mut_arr(DOC);
			yyjson_arr_foreach(content, i, n, x) {
				const char *ty = jstr(x, "type");
				if (ty && !strcmp(ty, "text")) sb_printf(&b, "%s%s", b.len ? "\n" : "", jstr(x, "text") ? jstr(x, "text") : "");
				else yyjson_mut_arr_append(out.extra, yyjson_val_mut_copy(DOC, x));
			}
			out.text = b.s ? sb_take(&b) : xstrdup("");
			out.is_error = jbool(r, "isError", false);
			yyjson_val *det = yyjson_obj_get(r, "details");
			if (det && !yyjson_is_null(det)) out.details = yyjson_val_mut_copy(DOC, det);
		}
		ran = true;
		yyjson_mut_doc_free(d);
	} else if (!t) out = (tool_out_t){.text = xasprintf("Tool %s not found", name), .is_error = true};
	else {
		tool_ctx_t tc = {.cwd = G.cwd, .should_abort = agent_should_abort, .on_update = tool_progress, .ud = (void *)id,
		                 .session_id = SES.id, .session_file = SES.file, .provider = A.model->provider, .model = A.model->id,
		                 .thinking = A.thinking};
		cur_tool_call = call;
		out = t->exec(args ? args : yyjson_mut_obj(DOC), &tc);
		cur_tool_call = NULL;
		ran = true;
	}
	double dur = mono_ms() - t0;
	yyjson_mut_val *content = yyjson_mut_arr(DOC);
	yyjson_mut_arr_append(content, mtext_block(DOC, out.text ? out.text : ""));
	if (out.extra) {
		yyjson_mut_val *x;
		size_t i, n;
		yyjson_mut_arr_foreach(out.extra, i, n, x) yyjson_mut_arr_append(content, yyjson_mut_val_mut_copy(DOC, x));
	}
	free(out.text);
	if (bridge_has_event("tool_result")) {
		yyjson_mut_doc *d = yyjson_mut_doc_new(NULL);
		yyjson_mut_val *p = yyjson_mut_obj(d), *ev = yyjson_mut_obj(d);
		mset_str(d, ev, "type", "tool_result");
		mset_str(d, ev, "toolCallId", id);
		mset_str(d, ev, "toolName", name);
		mset_val(d, ev, "input", args ? yyjson_mut_val_mut_copy(d, args) : yyjson_mut_obj(d));
		mset_val(d, ev, "content", yyjson_mut_val_mut_copy(d, content));
		if (out.details) mset_val(d, ev, "details", yyjson_mut_val_mut_copy(d, out.details));
		mset_bool(d, ev, "isError", out.is_error);
		mset_val(d, p, "event", ev);
		yyjson_val *r = bridge_request("tool_result", d, p, NULL);
		if (yyjson_is_obj(r)) {
			if (yyjson_is_arr(yyjson_obj_get(r, "content"))) content = yyjson_val_mut_copy(DOC, yyjson_obj_get(r, "content"));
			if (yyjson_obj_get(r, "details")) out.details = yyjson_val_mut_copy(DOC, yyjson_obj_get(r, "details"));
			if (yyjson_is_bool(yyjson_obj_get(r, "isError"))) out.is_error = jbool(r, "isError", false);
		}
		yyjson_mut_doc_free(d);
	}
	yyjson_mut_val *res = yyjson_mut_obj(DOC);
	mset_val(DOC, res, "content", content);
	if (out.details) mset_val(DOC, res, "details", out.details);
	if (out.structured) mset_val(DOC, res, "structuredContent", out.structured);
	e = ev_new("tool_execution_end");
	mset_str(DOC, e, "toolCallId", id);
	mset_str(DOC, e, "toolName", name);
	mset_val(DOC, e, "result", yyjson_mut_val_mut_copy(DOC, res));
	mset_bool(DOC, e, "isError", out.is_error);
	if (ran) mset_int(DOC, e, "durationMs", (int64_t)dur);
	emit(e);
	yyjson_mut_val *msg = yyjson_mut_obj(DOC);
	mset_str(DOC, msg, "role", "toolResult");
	mset_str(DOC, msg, "toolCallId", id);
	mset_str(DOC, msg, "toolName", name);
	mset_val(DOC, msg, "content", yyjson_mut_val_mut_copy(DOC, content));
	if (out.details) mset_val(DOC, msg, "details", yyjson_mut_val_mut_copy(DOC, out.details));
	mset_bool(DOC, msg, "isError", out.is_error);
	if (ran) mset_int(DOC, msg, "durationMs", (int64_t)dur);
	mset_int(DOC, msg, "timestamp", now_ms());
	return msg;
}

// ---------------------------------------------------------------- user messages

static yyjson_mut_val *make_user(const char *text, yyjson_mut_val *images) {
	yyjson_mut_val *m = yyjson_mut_obj(DOC), *c = yyjson_mut_arr(DOC);
	mset_str(DOC, m, "role", "user");
	yyjson_mut_arr_append(c, mtext_block(DOC, text));
	if (images) {
		yyjson_mut_val *x;
		size_t i, n;
		yyjson_mut_arr_foreach(images, i, n, x) yyjson_mut_arr_append(c, yyjson_mut_val_mut_copy(DOC, x));
	}
	mset_val(DOC, m, "content", c);
	mset_int(DOC, m, "timestamp", now_ms());
	return m;
}

static void push_user(yyjson_mut_val *m) {
	emit_message("message_start", m);
	emit_message("message_end", m);
	session_append_message(m);
	run_add(m);
}

// ---------------------------------------------------------------- compaction

static double reserve_tokens(void) {
	char *k = xasprintf("compaction.modelOverrides.%s/%s.reserveTokens", A.model->provider, A.model->id);
	yyjson_mut_val *v = NULL;
	// modelOverrides keys contain '/', so look up manually
	yyjson_mut_val *mo = setting("compaction.modelOverrides");
	char *key = xasprintf("%s/%s", A.model->provider, A.model->id);
	if (mo) v = mobj(mobj(mo, key), "reserveTokens");
	free(key);
	free(k);
	return yyjson_mut_is_num(v) ? yyjson_mut_get_num(v) : setting_num("compaction.reserveTokens", 16384);
}
static double keep_recent_tokens(void) {
	yyjson_mut_val *mo = setting("compaction.modelOverrides"), *v = NULL;
	char *key = xasprintf("%s/%s", A.model->provider, A.model->id);
	if (mo) v = mobj(mobj(mo, key), "keepRecentTokens");
	free(key);
	return yyjson_mut_is_num(v) ? yyjson_mut_get_num(v) : setting_num("compaction.keepRecentTokens", 20000);
}

static char *serialize_conversation(yyjson_mut_val **msgs, size_t n) {
	sb_t b = {0};
	for (size_t i = 0; i < n; i++) {
		const char *role = mstr(msgs[i], "role");
		yyjson_mut_val *c = mobj(msgs[i], "content"), *x;
		size_t a, cnt;
		char *text = msg_text(msgs[i]);
		if (!strcmp(role, "user")) {
			if (*text) sb_printf(&b, "%s[User]: %s", b.len ? "\n\n" : "", text);
		} else if (!strcmp(role, "assistant")) {
			bool has_text = false;
			sb_t calls = {0};
			yyjson_mut_arr_foreach(c, a, cnt, x) {
				const char *t = mstr(x, "type");
				if (!strcmp(t, "text")) has_text = true;
				else if (!strcmp(t, "toolCall")) {
					if (calls.len) sb_puts(&calls, "; ");
					sb_printf(&calls, "%s(", mstr(x, "name"));
					yyjson_mut_val *k, *v;
					size_t p, q;
					bool first = true;
					yyjson_mut_obj_foreach(mobj(x, "arguments"), p, q, k, v) {
						char *js = mjson(v);
						sb_printf(&calls, "%s%s=%s", first ? "" : ", ", yyjson_mut_get_str(k), js);
						free(js);
						first = false;
					}
					sb_putc(&calls, ')');
				}
			}
			if (has_text) sb_printf(&b, "%s[Assistant]: %s", b.len ? "\n\n" : "", text);
			if (calls.len) sb_printf(&b, "%s[Assistant tool calls]: %s", b.len ? "\n\n" : "", calls.s);
			sb_free(&calls);
		} else if (!strcmp(role, "toolResult") && *text) {
			size_t tl = strlen(text);
			if (tl > 2000) sb_printf(&b, "%s[Tool result]: %.2000s\n\n[... %zu more characters truncated]", b.len ? "\n\n" : "", text, tl - 2000);
			else sb_printf(&b, "%s[Tool result]: %s", b.len ? "\n\n" : "", text);
		}
		free(text);
	}
	return sb_take(&b);
}

static const char *SUMMARIZATION_SYSTEM_PROMPT =
    "You are a context summarization assistant. Your task is to read a conversation between a user and an AI assistant, then "
    "produce a structured summary following the exact format specified.\n\nDo NOT continue the conversation. Do NOT respond to "
    "any questions in the conversation. ONLY output the structured summary.";
static const char *SUMMARIZATION_PROMPT =
    "The messages above are a conversation to summarize. Create a structured context checkpoint summary that another LLM will "
    "use to continue the work.\n\nUse this EXACT format:\n\n## Goal\n[What is the user trying to accomplish? Can be multiple "
    "items if the session covers different tasks.]\n\n## Constraints & Preferences\n- [Any constraints, preferences, or "
    "requirements mentioned by user]\n- [Or \"(none)\" if none were mentioned]\n\n## Progress\n### Done\n- [x] [Completed "
    "tasks/changes]\n\n### In Progress\n- [ ] [Current work]\n\n### Blocked\n- [Issues preventing progress, if any]\n\n## Key "
    "Decisions\n- **[Decision]**: [Brief rationale]\n\n## Next Steps\n1. [Ordered list of what should happen next]\n\n## "
    "Critical Context\n- [Any data, examples, or references needed to continue]\n- [Or \"(none)\" if not applicable]\n\nKeep "
    "each section concise. Preserve exact file paths, function names, and error messages.";
static const char *UPDATE_SUMMARIZATION_PROMPT =
    "The messages above are NEW conversation messages to incorporate into the existing summary provided in <previous-summary> "
    "tags.\n\nUpdate the existing structured summary with new information. RULES:\n- PRESERVE all existing information from the "
    "previous summary\n- ADD new progress, decisions, and context from the new messages\n- UPDATE the Progress section: move items "
    "from \"In Progress\" to \"Done\" when completed\n- UPDATE \"Next Steps\" based on what was accomplished\n- PRESERVE exact file "
    "paths, function names, and error messages\n- If something is no longer relevant, you may remove it\n\nUse this EXACT "
    "format:\n\n## Goal\n[Preserve existing goals, add new ones if the task expanded]\n\n## Constraints & Preferences\n- "
    "[Preserve existing, add new ones discovered]\n\n## Progress\n### Done\n- [x] [Include previously done items AND newly "
    "completed items]\n\n### In Progress\n- [ ] [Current work - update based on progress]\n\n### Blocked\n- [Current blockers - "
    "remove if resolved]\n\n## Key Decisions\n- **[Decision]**: [Brief rationale] (preserve all previous, add new)\n\n## Next "
    "Steps\n1. [Update based on current state]\n\n## Critical Context\n- [Preserve important context, add new if needed]\n\nKeep "
    "each section concise. Preserve exact file paths, function names, and error messages.";

char *agent_compact(const char *custom, const char *reason) {
	yyjson_mut_val *e = ev_new("compaction_start");
	mset_str(DOC, e, "reason", reason);
	emit(e);
	size_t pn;
	entry_t **p = session_path(&pn);
	// start after the previous compaction
	size_t start = 0;
	const char *prev_summary = NULL;
	for (size_t i = 0; i < pn; i++)
		if (!strcmp(mstr(p[i]->v, "type"), "compaction")) {
			prev_summary = mstr(p[i]->v, "summary");
			const char *fk = mstr(p[i]->v, "firstKeptEntryId");
			start = i + 1;
			for (size_t j = 0; j < i; j++)
				if (fk && !strcmp(p[j]->id, fk)) start = j;
		}
	// findCutPoint: walk back accumulating tokens until keepRecentTokens, then cut at the next valid
	// cut point (user/assistant/bashExecution/custom message, never a tool result) at or after it.
	// ponytail: a mid-turn cut summarizes the turn prefix in the main summary (pi writes a separate
	// turn-prefix summary); add TURN_PREFIX_SUMMARIZATION if summaries lose detail.
	double keep = keep_recent_tokens(), acc = 0;
	size_t cut = start;
	for (size_t i = pn; i > start; i--) {
		yyjson_mut_val *m = mobj(p[i - 1]->v, "message");
		if (!m) continue;
		acc += estimate_message_tokens(m);
		if (acc >= keep) {
			for (size_t j = i - 1; j < pn; j++) {
				yyjson_mut_val *mm = mobj(p[j]->v, "message");
				const char *r = mm ? mstr(mm, "role") : NULL;
				if (r && (!strcmp(r, "user") || !strcmp(r, "assistant") || !strcmp(r, "bashExecution") || !strcmp(r, "custom"))) {
					cut = j;
					break;
				}
			}
			break;
		}
	}
	if (cut <= start) {
		free(p);
		yyjson_mut_val *ee = ev_new("compaction_end");
		mset_str(DOC, ee, "reason", reason);
		mset_str(DOC, ee, "errorMessage", "Nothing to compact");
		emit(ee);
		return xstrdup("Nothing to compact");
	}
	// messages to summarize: [start, cut)
	yyjson_mut_val **msgs = xmalloc(sizeof(yyjson_mut_val *) * (cut - start + 1));
	size_t nm = 0;
	for (size_t i = start; i < cut; i++) {
		yyjson_mut_val *m = mobj(p[i]->v, "message");
		const char *r = m ? mstr(m, "role") : NULL;
		if (r && (!strcmp(r, "user") || !strcmp(r, "assistant") || !strcmp(r, "toolResult"))) msgs[nm++] = m;
	}
	char *conv = serialize_conversation(msgs, nm);
	free(msgs);
	sb_t prompt = {0};
	sb_printf(&prompt, "<conversation>\n%s\n</conversation>\n\n", conv);
	if (prev_summary) sb_printf(&prompt, "<previous-summary>\n%s\n</previous-summary>\n\n", prev_summary);
	sb_puts(&prompt, prev_summary ? UPDATE_SUMMARIZATION_PROMPT : SUMMARIZATION_PROMPT);
	if (custom && *custom) sb_printf(&prompt, "\n\nAdditional focus: %s", custom);
	free(conv);
	yyjson_mut_val *um = make_user(prompt.s, NULL);
	sb_free(&prompt);
	llm_ctx_t c = {.system = SUMMARIZATION_SYSTEM_PROMPT, .msgs = &um, .nmsgs = 1, .tools = NULL};
	stream_opts_t so = {.thinking = A.thinking, .session_id = SES.id, .should_abort = agent_should_abort};
	yyjson_mut_val *r = llm_stream(A.model, &c, &so);
	const char *sr = mstr(r, "stopReason");
	char *err = NULL;
	if (!strcmp(sr, "error")) err = xasprintf("Summarization failed: %s", mstr(r, "errorMessage") ? mstr(r, "errorMessage") : "Unknown error");
	else if (!strcmp(sr, "length")) err = xstrdup("Summarization failed: generation hit the token cap and the summary is incomplete");
	else if (!strcmp(sr, "aborted")) err = xstrdup("Compaction aborted");
	else {
		yyjson_mut_val *x;
		size_t i, n;
		yyjson_mut_arr_foreach(mobj(r, "content"), i, n, x) if (!strcmp(mstr(x, "type"), "toolCall") && !err) err = xstrdup("Summarization failed: Summarization attempted to call a tool");
	}
	if (err) {
		free(p);
		yyjson_mut_val *ee = ev_new("compaction_end");
		mset_str(DOC, ee, "reason", reason);
		mset_str(DOC, ee, "errorMessage", err);
		emit(ee);
		return err;
	}
	char *summary = msg_text(r);
	size_t ln;
	yyjson_mut_val **ctx = session_llm_messages(&ln);
	double before = estimate_context_tokens(ctx, ln);
	free(ctx);
	yyjson_mut_val *ce = yyjson_mut_obj(DOC);
	mset_str(DOC, ce, "type", "compaction");
	mset_str(DOC, ce, "summary", summary);
	mset_str(DOC, ce, "firstKeptEntryId", p[cut]->id);
	mset_int(DOC, ce, "tokensBefore", (int64_t)before);
	mset_val(DOC, ce, "usage", yyjson_mut_val_mut_copy(DOC, mobj(r, "usage")));
	// snapshot the current system message so the compacted context still carries prompt + tools
	yyjson_mut_val *secs = session_current_sections(), *tools = session_current_tools();
	if (secs) {
		yyjson_mut_val *sm = yyjson_mut_obj(DOC);
		mset_str(DOC, sm, "role", "system");
		mset_str(DOC, sm, "content", "");
		mset_val(DOC, sm, "sections", yyjson_mut_val_mut_copy(DOC, secs));
		if (yyjson_mut_arr_size(tools)) mset_val(DOC, sm, "toolsAdded", yyjson_mut_val_mut_copy(DOC, tools));
		mset_int(DOC, sm, "timestamp", now_ms());
		mset_val(DOC, ce, "systemMessage", sm);
	}
	session_append(ce);
	free(p);
	yyjson_mut_val *ee = ev_new("compaction_end"), *res = yyjson_mut_obj(DOC);
	mset_str(DOC, ee, "reason", reason);
	mset_str(DOC, res, "summary", summary);
	mset_str(DOC, res, "firstKeptEntryId", mstr(ce, "firstKeptEntryId"));
	mset_int(DOC, res, "tokensBefore", (int64_t)before);
	mset_val(DOC, ee, "result", res);
	emit(ee);
	free(summary);
	return NULL;
}

static bool needs_compaction(void) {
	if (!A.auto_compact || A.model->context_window <= 0) return false;
	size_t n;
	yyjson_mut_val **m = session_llm_messages(&n);
	double tokens = estimate_context_tokens(m, n);
	free(m);
	return tokens > A.model->context_window - reserve_tokens();
}

// ---------------------------------------------------------------- the loop

static bool has_tool_calls(yyjson_mut_val *msg) {
	yyjson_mut_val *x;
	size_t i, n;
	yyjson_mut_arr_foreach(mobj(msg, "content"), i, n, x) if (!strcmp(mstr(x, "type"), "toolCall")) return true;
	return false;
}

// one low-level run; returns final assistant message
static yyjson_mut_val *run_loop(yyjson_mut_val *first_user, bool *will_retry) {
	*will_retry = false;
	A.run_messages = yyjson_mut_arr(DOC);
	emit(ev_new("agent_start"));
	emit(ev_new("turn_start"));
	yyjson_mut_val *sys = first_user ? ensure_system_message() : NULL;
	if (sys) {
		emit_message("message_start", sys);
		emit_message("message_end", sys);
		session_append_message(sys);
		run_add(sys);
	}
	if (first_user) push_user(first_user);
	yyjson_mut_val *last = NULL;
	bool first_turn = true;
	for (;;) {
		if (!first_turn) emit(ev_new("turn_start"));
		first_turn = false;
		llm_ctx_t c;
		char *sys;
		build_ctx(&c, &sys);
		stream_opts_t so = {.thinking = A.thinking, .session_id = SES.id, .on_update = on_update, .should_abort = agent_should_abort};
		// message_start with an empty partial
		yyjson_mut_val *start = yyjson_mut_obj(DOC);
		mset_str(DOC, start, "role", "assistant");
		mset_val(DOC, start, "content", yyjson_mut_arr(DOC));
		mset_str(DOC, start, "api", A.model->api);
		mset_str(DOC, start, "provider", A.model->provider);
		mset_str(DOC, start, "model", A.model->id);
		mset_str(DOC, start, "stopReason", "pending");
		mset_int(DOC, start, "timestamp", now_ms());
		emit_message("message_start", start);
		yyjson_mut_val *msg = llm_stream(A.model, &c, &so);
		free(c.msgs);
		free(sys);
		mset_str(DOC, msg, "thinkingLevel", A.thinking);
		emit_message("message_end", msg);
		session_append_message(msg);
		run_add(msg);
		last = msg;
		const char *sr = mstr(msg, "stopReason");
		yyjson_mut_val *results = yyjson_mut_arr(DOC);
		if (!strcmp(sr, "error") || !strcmp(sr, "aborted")) {
			yyjson_mut_val *te = ev_new("turn_end");
			mset_val(DOC, te, "message", yyjson_mut_val_mut_copy(DOC, msg));
			mset_val(DOC, te, "toolResults", results);
			emit(te);
			*will_retry = !A.abort_flag && ((A.auto_retry && is_retryable(msg) && A.retry_attempt < (int)setting_num("retry.maxRetries", 3)) ||
			                                (A.auto_compact && is_overflow(msg)));
			break;
		}
		bool tools = has_tool_calls(msg);
		if (tools) {
			yyjson_mut_val *x;
			size_t i, n;
			// ponytail: sequential execution (pi runs tool calls in parallel); results order is the same
			yyjson_mut_arr_foreach(mobj(msg, "content"), i, n, x) {
				if (strcmp(mstr(x, "type"), "toolCall")) continue;
				yyjson_mut_val *tr;
				if (!strcmp(sr, "length")) {
					// arguments may be cut off
					tr = yyjson_mut_obj(DOC);
					yyjson_mut_val *cc = yyjson_mut_arr(DOC);
					yyjson_mut_arr_append(cc, mtext_block(DOC, "Tool call was not executed: the response hit the output token limit, so its arguments may be incomplete."));
					mset_str(DOC, tr, "role", "toolResult");
					mset_str(DOC, tr, "toolCallId", mstr(x, "id"));
					mset_str(DOC, tr, "toolName", mstr(x, "name"));
					mset_val(DOC, tr, "content", cc);
					mset_bool(DOC, tr, "isError", true);
					mset_int(DOC, tr, "timestamp", now_ms());
				} else tr = run_tool(x);
				emit_message("message_start", tr);
				emit_message("message_end", tr);
				session_append_message(tr);
				run_add(tr);
				yyjson_mut_arr_append(results, yyjson_mut_val_mut_copy(DOC, tr));
			}
		}
		yyjson_mut_val *te = ev_new("turn_end");
		mset_val(DOC, te, "message", yyjson_mut_val_mut_copy(DOC, msg));
		mset_val(DOC, te, "toolResults", results);
		emit(te);
		if (A.abort_flag) break;
		size_t ns;
		char **st = dequeue(&A.steer, A.steer_mode, &ns);
		for (size_t i = 0; i < ns; i++) {
			char *ex = expand_input(st[i]);
			push_user(make_user(ex, NULL));
			free(ex);
			free(st[i]);
		}
		free(st);
		if (tools && strcmp(sr, "length")) continue;
		if (ns) continue;
		size_t nf;
		char **fu = dequeue(&A.follow, A.follow_mode, &nf);
		for (size_t i = 0; i < nf; i++) {
			char *ex = expand_input(fu[i]);
			push_user(make_user(ex, NULL));
			free(ex);
			free(fu[i]);
		}
		free(fu);
		if (nf) continue;
		break;
	}
	yyjson_mut_val *ae = ev_new("agent_end");
	mset_val(DOC, ae, "messages", A.run_messages);
	mset_bool(DOC, ae, "willRetry", *will_retry);
	emit(ae);
	A.run_messages = NULL;
	return last;
}

bool agent_prompt(const char *text, yyjson_mut_val *images) {
	A.running = true;
	A.abort_flag = 0;
	A.retry_attempt = 0;
	char *transformed = NULL;
	if (bridge_has_event("input")) {
		yyjson_mut_doc *d = yyjson_mut_doc_new(NULL);
		yyjson_mut_val *p = yyjson_mut_obj(d);
		mset_str(d, p, "text", text);
		if (images) mset_val(d, p, "images", yyjson_mut_val_mut_copy(d, images));
		yyjson_val *r = bridge_request("input", d, p, NULL);
		const char *action = jstr(r, "action");
		if (action && !strcmp(action, "handled")) {
			yyjson_mut_doc_free(d);
			A.running = false;
			return true;
		}
		if (action && !strcmp(action, "transform") && jstr(r, "text")) transformed = xstrdup(jstr(r, "text"));
		yyjson_mut_doc_free(d);
	}
	char *expanded = expand_input(transformed ? transformed : text);
	free(transformed);
	yyjson_mut_val *extra_msgs = NULL;
	if (bridge_has_event("before_agent_start")) {
		bridge_sync_state();
		yyjson_mut_doc *d = yyjson_mut_doc_new(NULL);
		yyjson_mut_val *p = yyjson_mut_obj(d), *trig = yyjson_mut_obj(d), *opt = yyjson_mut_obj(d), *tools = yyjson_mut_arr(d);
		mset_str(d, trig, "messageType", "user");
		mset_str(d, trig, "prompt", expanded);
		for (size_t i = 0; i < A.ntools; i++) yyjson_mut_arr_add_strcpy(d, tools, A.tools[i]);
		mset_val(d, opt, "selectedTools", tools);
		mset_str(d, opt, "cwd", G.cwd);
		mset_val(d, opt, "sections", yyjson_mut_obj(d));
		mset_val(d, opt, "promptGuidelines", yyjson_mut_arr(d));
		mset_val(d, p, "trigger", trig);
		mset_val(d, p, "options", opt);
		yyjson_val *r = bridge_request("before_agent_start", d, p, NULL);
		yyjson_val *so = yyjson_obj_get(r, "systemPromptOptions");
		if (so) {
			yyjson_val *secs = yyjson_obj_get(so, "sections"), *g = yyjson_obj_get(so, "promptGuidelines"), *x;
			PROMPT_EXTRA_SECTIONS = yyjson_is_obj(secs) ? yyjson_val_mut_copy(DOC, secs) : NULL;
			PROMPT_NEXTRA_RULES = 0;
			size_t i, n;
			yyjson_arr_foreach(g, i, n, x) {
				PROMPT_EXTRA_RULES = xrealloc(PROMPT_EXTRA_RULES, sizeof(char *) * (PROMPT_NEXTRA_RULES + 1));
				PROMPT_EXTRA_RULES[PROMPT_NEXTRA_RULES++] = xstrdup(yyjson_get_str(x) ? yyjson_get_str(x) : "");
			}
		}
		yyjson_val *ms = yyjson_obj_get(r, "messages");
		if (yyjson_arr_size(ms)) extra_msgs = yyjson_val_mut_copy(DOC, ms);
		yyjson_mut_doc_free(d);
	}
	if (needs_compaction()) {
		char *e = agent_compact(NULL, "threshold");
		free(e);
	}
	yyjson_mut_val *user = *expanded || images ? make_user(expanded, images) : NULL;
	free(expanded);
	if (extra_msgs) {
		// before_agent_start messages enter the context as custom messages after the prompt
		if (user) {
			yyjson_mut_val *sm = ensure_system_message();
			if (sm) session_append_message(sm);
			push_user(user);
			user = NULL;
		}
		yyjson_mut_val *x;
		size_t i, n;
		yyjson_mut_arr_foreach(extra_msgs, i, n, x) {
			yyjson_mut_val *e = yyjson_mut_obj(DOC);
			mset_str(DOC, e, "type", "custom_message");
			mset_str(DOC, e, "customType", mstr(x, "customType") ? mstr(x, "customType") : "extension");
			yyjson_mut_val *c = mobj(x, "content");
			if (yyjson_mut_is_str(c)) {
				yyjson_mut_val *arr = yyjson_mut_arr(DOC);
				yyjson_mut_arr_append(arr, mtext_block(DOC, yyjson_mut_get_str(c)));
				c = arr;
			} else c = c ? yyjson_mut_val_mut_copy(DOC, c) : yyjson_mut_arr(DOC);
			mset_val(DOC, e, "content", c);
			mset_bool(DOC, e, "display", yyjson_mut_get_bool(mobj(x, "display")));
			session_append(e);
		}
	}
	bool overflow_retried = false;
	yyjson_mut_val *last = NULL;
	for (;;) {
		bool will_retry;
		last = run_loop(user, &will_retry);
		user = NULL;
		if (!will_retry || !last) break;
		if (is_overflow(last) && !overflow_retried) {
			overflow_retried = true;
			// drop the failed message from context by branching back, compact, retry
			entry_t *le = session_get(SES.leaf);
			if (le) session_branch(le->parent);
			char *e = agent_compact(NULL, "overflow");
			if (e) {
				free(e);
				break;
			}
			continue;
		}
		if (!is_retryable(last)) break;
		A.retry_attempt++;
		double base = setting_num("retry.baseDelayMs", 2000), maxd = setting_num("retry.maxAgentDelayMs", 60000);
		double delay = fmin(base * pow(2, A.retry_attempt - 1), maxd);
		yyjson_mut_val *rs = ev_new("auto_retry_start");
		mset_int(DOC, rs, "attempt", A.retry_attempt);
		mset_int(DOC, rs, "maxAttempts", (int64_t)setting_num("retry.maxRetries", 3));
		mset_int(DOC, rs, "delayMs", (int64_t)delay);
		mset_str(DOC, rs, "errorMessage", mstr(last, "errorMessage"));
		emit(rs);
		// failed attempt stays in the file but leaves the context
		entry_t *le = session_get(SES.leaf);
		if (le) session_branch(le->parent);
		sleep_ms(delay);
		yyjson_mut_val *re = ev_new("auto_retry_end");
		mset_bool(DOC, re, "success", !A.abort_flag);
		mset_int(DOC, re, "attempt", A.retry_attempt);
		emit(re);
		if (A.abort_flag) break;
	}
	bool aborted = A.abort_flag != 0;
	if (!aborted && last && strcmp(mstr(last, "stopReason"), "error") && needs_compaction()) {
		char *e = agent_compact(NULL, "threshold");
		free(e);
	}
	yyjson_mut_val *s = ev_new("agent_settled");
	mset_bool(DOC, s, "aborted", aborted);
	emit(s);
	A.running = false;
	const char *sr = last ? mstr(last, "stopReason") : "error";
	return strcmp(sr, "error") && strcmp(sr, "aborted");
}

char *last_assistant_text(void) {
	size_t n;
	entry_t **p = session_path(&n);
	char *r = NULL;
	for (size_t i = n; i > 0 && !r; i--) {
		yyjson_mut_val *m = mobj(p[i - 1]->v, "message");
		if (m && mstr(m, "role") && !strcmp(mstr(m, "role"), "assistant")) r = msg_text(m);
	}
	free(p);
	return r;
}

char *format_shell_output(const char *output, const char *empty, bool *truncated_out, char **full_path_out);

void agent_user_bash(const char *cmd, bool exclude) {
	sb_t out = {0};
	char *err = NULL;
	tool_ctx_t tc = {.cwd = G.cwd, .should_abort = agent_should_abort, .session_id = SES.id, .session_file = SES.file,
	                 .provider = A.model ? A.model->provider : NULL, .model = A.model ? A.model->id : NULL, .thinking = A.thinking};
	A.abort_flag = 0;
	int code = run_shell(cmd, G.cwd, 0, &tc, &out, &err);
	bool truncated = false;
	char *full = NULL;
	char *text = format_shell_output(out.s ? out.s : "", "", &truncated, &full);
	yyjson_mut_val *m = yyjson_mut_obj(DOC);
	mset_str(DOC, m, "role", "bashExecution");
	mset_str(DOC, m, "command", cmd);
	mset_str(DOC, m, "output", err ? err : text);
	if (code >= 0) mset_int(DOC, m, "exitCode", code);
	else mset_val(DOC, m, "exitCode", yyjson_mut_null(DOC));
	mset_bool(DOC, m, "cancelled", code == -1);
	mset_bool(DOC, m, "truncated", truncated);
	if (full) mset_str(DOC, m, "fullOutputPath", full);
	if (exclude) mset_bool(DOC, m, "excludeFromContext", true);
	mset_int(DOC, m, "timestamp", now_ms());
	session_append_message(m);
	emit_message("message_end", m);
	free(text);
	free(full);
	free(err);
	sb_free(&out);
}

void agent_session_stats(yyjson_mut_doc *d, yyjson_mut_val *out) {
	double in = 0, o = 0, cr = 0, cw = 0, cost = 0;
	size_t user = 0, asst = 0, tcalls = 0, tres = 0;
	for (size_t i = 0; i < SES.n; i++) {
		yyjson_mut_val *m = mobj(SES.e[i].v, "message");
		const char *r = m ? mstr(m, "role") : NULL;
		if (!r) continue;
		if (!strcmp(r, "user")) user++;
		else if (!strcmp(r, "toolResult")) tres++;
		else if (!strcmp(r, "assistant")) {
			asst++;
			yyjson_mut_val *u = mobj(m, "usage");
			in += yyjson_mut_get_num(mobj(u, "input"));
			o += yyjson_mut_get_num(mobj(u, "output"));
			cr += yyjson_mut_get_num(mobj(u, "cacheRead"));
			cw += yyjson_mut_get_num(mobj(u, "cacheWrite"));
			cost += yyjson_mut_get_num(mobj(mobj(u, "cost"), "total"));
			yyjson_mut_val *x;
			size_t a, b;
			yyjson_mut_arr_foreach(mobj(m, "content"), a, b, x) tcalls += !strcmp(mstr(x, "type"), "toolCall");
		}
	}
	mset_str(d, out, "sessionFile", SES.file);
	mset_str(d, out, "sessionId", SES.id);
	mset_int(d, out, "userMessages", (int64_t)user);
	mset_int(d, out, "assistantMessages", (int64_t)asst);
	mset_int(d, out, "toolCalls", (int64_t)tcalls);
	mset_int(d, out, "toolResults", (int64_t)tres);
	mset_int(d, out, "totalMessages", (int64_t)(user + asst + tres));
	yyjson_mut_val *t = yyjson_mut_obj(d);
	mset_real(d, t, "input", in);
	mset_real(d, t, "output", o);
	mset_real(d, t, "cacheRead", cr);
	mset_real(d, t, "cacheWrite", cw);
	mset_real(d, t, "total", in + o + cr + cw);
	mset_val(d, out, "tokens", t);
	mset_real(d, out, "cost", cost);
	if (A.model) {
		size_t n;
		yyjson_mut_val **msgs = session_llm_messages(&n);
		double ctx = estimate_context_tokens(msgs, n);
		free(msgs);
		yyjson_mut_val *cu = yyjson_mut_obj(d);
		mset_real(d, cu, "tokens", ctx);
		mset_real(d, cu, "contextWindow", A.model->context_window);
		mset_real(d, cu, "percent", A.model->context_window ? 100 * ctx / A.model->context_window : 0);
		mset_val(d, out, "contextUsage", cu);
	}
}
