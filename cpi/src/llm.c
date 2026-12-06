#include "llm.h"

#include <math.h>
#include <stdlib.h>
#include <string.h>

#include "config.h"

yyjson_mut_doc *DOC;

// ---------------------------------------------------------------- builder

void asm_init(asm_t *a, const model_t *m, stream_opts_t *o) {
	memset(a, 0, sizeof *a);
	a->m = m;
	a->o = o;
	a->started = mono_ms();
	a->msg = yyjson_mut_obj(DOC);
	mset_str(DOC, a->msg, "role", "assistant");
	a->content = yyjson_mut_arr(DOC);
	mset_val(DOC, a->msg, "content", a->content);
	mset_str(DOC, a->msg, "api", m->api);
	mset_str(DOC, a->msg, "provider", m->provider);
	mset_str(DOC, a->msg, "model", m->id);
	a->usage = yyjson_mut_obj(DOC);
	mset_val(DOC, a->msg, "usage", a->usage);
	asm_usage(a, 0, 0, 0, 0);
	mset_str(DOC, a->msg, "stopReason", "pending");
	mset_int(DOC, a->msg, "timestamp", now_ms());
}

void asm_emit(asm_t *a, const char *type, int index, const char *delta) {
	if (!a->o->on_update) return;
	yyjson_mut_val *e = yyjson_mut_obj(DOC);
	mset_str(DOC, e, "type", type);
	if (index >= 0) mset_int(DOC, e, "contentIndex", index);
	if (delta) mset_str(DOC, e, "delta", delta);
	yyjson_mut_val *blk = index >= 0 ? yyjson_mut_arr_get(a->content, (size_t)index) : NULL;
	if (!strcmp(type, "toolcall_start") && blk) {
		mset_str(DOC, e, "id", mstr(blk, "id"));
		mset_str(DOC, e, "toolName", mstr(blk, "name"));
	} else if ((!strcmp(type, "text_end")) && blk) mset_str(DOC, e, "content", mstr(blk, "text"));
	else if (!strcmp(type, "thinking_end") && blk) mset_str(DOC, e, "content", mstr(blk, "thinking"));
	else if (!strcmp(type, "toolcall_end") && blk) mset_val(DOC, e, "toolCall", yyjson_mut_val_mut_copy(DOC, blk));
	a->o->on_update(a->o->ud, a->msg, e);
}

static int add_block(asm_t *a, yyjson_mut_val *b) {
	yyjson_mut_arr_append(a->content, b);
	size_t i = yyjson_mut_arr_size(a->content) - 1;
	a->bufs = xrealloc(a->bufs, sizeof(sb_t) * (i + 1));
	a->open = xrealloc(a->open, sizeof(bool) * (i + 1));
	for (size_t j = a->nbufs; j <= i; j++) a->bufs[j] = (sb_t){0}, a->open[j] = false;
	a->nbufs = i + 1;
	a->open[i] = true;
	return (int)i;
}

static const char *block_key(yyjson_mut_val *b) {
	const char *type = mstr(b, "type");
	return !strcmp(type, "text") ? "text" : !strcmp(type, "thinking") ? "thinking" : "__json";
}

// write buffered text into the block
static void commit(asm_t *a, int index) {
	yyjson_mut_val *b = yyjson_mut_arr_get(a->content, (size_t)index);
	if (!b || !a->open[index]) return;
	mset_str(DOC, b, block_key(b), a->bufs[index].s ? a->bufs[index].s : "");
}

int asm_text_start(asm_t *a) {
	yyjson_mut_val *b = yyjson_mut_obj(DOC);
	mset_str(DOC, b, "type", "text");
	mset_str(DOC, b, "text", "");
	int i = add_block(a, b);
	asm_emit(a, "text_start", i, NULL);
	return i;
}
int asm_thinking_start(asm_t *a) {
	yyjson_mut_val *b = yyjson_mut_obj(DOC);
	mset_str(DOC, b, "type", "thinking");
	mset_str(DOC, b, "thinking", "");
	int i = add_block(a, b);
	asm_emit(a, "thinking_start", i, NULL);
	return i;
}
int asm_toolcall_start(asm_t *a, const char *id, const char *name) {
	yyjson_mut_val *b = yyjson_mut_obj(DOC);
	mset_str(DOC, b, "type", "toolCall");
	mset_str(DOC, b, "id", id ? id : "");
	mset_str(DOC, b, "name", name ? name : "");
	mset_val(DOC, b, "arguments", yyjson_mut_obj(DOC));
	mset_str(DOC, b, "__json", "");
	int i = add_block(a, b);
	asm_emit(a, "toolcall_start", i, NULL);
	return i;
}

void asm_delta(asm_t *a, int index, const char *delta) {
	yyjson_mut_val *b = yyjson_mut_arr_get(a->content, (size_t)index);
	if (!b || !delta || !*delta || !a->open[index]) return;
	const char *type = mstr(b, "type");
	sb_puts(&a->bufs[index], delta);
	asm_emit(a, !strcmp(type, "text") ? "text_delta" : !strcmp(type, "thinking") ? "thinking_delta" : "toolcall_delta", index, delta);
}

void asm_end(asm_t *a, int index) {
	yyjson_mut_val *b = yyjson_mut_arr_get(a->content, (size_t)index);
	if (!b || !a->open[index]) return;
	commit(a, index);
	a->open[index] = false;
	sb_free(&a->bufs[index]);
	const char *type = mstr(b, "type");
	if (!strcmp(type, "toolCall")) {
		const char *js = mstr(b, "__json");
		if (js && *js) {
			yyjson_doc *d = yyjson_read(js, strlen(js), 0);
			yyjson_val *root = d ? yyjson_doc_get_root(d) : NULL;
			if (yyjson_is_obj(root)) mset_val(DOC, b, "arguments", yyjson_val_mut_copy(DOC, root));
			else mset_str(DOC, b, "argumentsError", "Invalid JSON in tool call arguments");
			if (d) yyjson_doc_free(d);
		}
		yyjson_mut_obj_remove_str(b, "__json");
		asm_emit(a, "toolcall_end", index, NULL);
	} else asm_emit(a, !strcmp(type, "text") ? "text_end" : "thinking_end", index, NULL);
}

void asm_set_signature(asm_t *a, int index, const char *key, const char *sig, bool append) {
	yyjson_mut_val *b = yyjson_mut_arr_get(a->content, (size_t)index);
	if (!b || !sig) return;
	if (append) {
		const char *cur = mstr(b, key);
		char *n = xasprintf("%s%s", cur ? cur : "", sig);
		mset_str(DOC, b, key, n);
		free(n);
	} else mset_str(DOC, b, key, sig);
}

void asm_usage(asm_t *a, double in, double out, double cr, double cw) {
	yyjson_mut_obj_clear(a->usage);
	mset_real(DOC, a->usage, "input", in);
	mset_real(DOC, a->usage, "output", out);
	mset_real(DOC, a->usage, "cacheRead", cr);
	mset_real(DOC, a->usage, "cacheWrite", cw);
	mset_real(DOC, a->usage, "totalTokens", in + out + cr + cw);
	usage_cost(a->m, DOC, a->usage);
}

yyjson_mut_val *asm_finish(asm_t *a, const char *stop_reason, const char *error) {
	// blocks the provider never closed: commit text, parse tool args
	for (size_t i = 0; i < a->nbufs; i++)
		if (a->open[i]) {
			yyjson_mut_val *b = yyjson_mut_arr_get(a->content, i);
			if (!strcmp(stop_reason, "stop") || !strcmp(stop_reason, "toolUse") || !strcmp(stop_reason, "length")) asm_end(a, (int)i);
			else {
				commit(a, (int)i);
				a->open[i] = false;
				if (mobj(b, "__json")) yyjson_mut_obj_remove_str(b, "__json");
			}
		}
	for (size_t i = 0; i < a->nbufs; i++) sb_free(&a->bufs[i]);
	free(a->bufs);
	free(a->open);
	a->bufs = NULL;
	a->open = NULL;
	a->nbufs = 0;
	mset_str(DOC, a->msg, "stopReason", stop_reason);
	if (error) mset_str(DOC, a->msg, "errorMessage", error);
	mset_int(DOC, a->msg, "durationMs", (int64_t)(mono_ms() - a->started));
	return a->msg;
}

// ---------------------------------------------------------------- transform (transform-messages.ts)

static bool blank_str(const char *s) {
	if (!s) return true;
	for (; *s; s++)
		if (*s != ' ' && *s != '\t' && *s != '\n' && *s != '\r') return false;
	return true;
}

static yyjson_mut_val *downgrade_images(yyjson_mut_doc *d, yyjson_mut_val *content, const char *placeholder) {
	yyjson_mut_val *out = yyjson_mut_arr(d), *x;
	size_t i, n;
	bool prev = false;
	yyjson_mut_arr_foreach(content, i, n, x) {
		if (!strcmp(mstr(x, "type"), "image")) {
			if (!prev) yyjson_mut_arr_append(out, mtext_block(d, placeholder));
			prev = true;
			continue;
		}
		yyjson_mut_arr_append(out, yyjson_mut_val_mut_copy(d, x));
		prev = mstr(x, "text") && !strcmp(mstr(x, "text"), placeholder);
	}
	return out;
}

static yyjson_mut_val **transform_messages(const model_t *m, llm_ctx_t *ctx, yyjson_mut_doc *d, size_t *nout) {
	yyjson_mut_val **out = xmalloc(sizeof(yyjson_mut_val *) * (ctx->nmsgs * 2 + 1));
	size_t n = 0;
	yyjson_mut_val **pending = NULL;
	size_t npending = 0;
	char **seen = NULL;
	size_t nseen = 0;
#define CLOSE_PENDING()                                                                                 \
	do {                                                                                                \
		for (size_t _p = 0; _p < npending; _p++) {                                                      \
			const char *id = mstr(pending[_p], "id");                                                   \
			bool found = false;                                                                         \
			for (size_t _s = 0; _s < nseen; _s++)                                                       \
				if (!strcmp(seen[_s], id)) found = true;                                                \
			if (!found) {                                                                               \
				yyjson_mut_val *tr = yyjson_mut_obj(d), *c = yyjson_mut_arr(d);                         \
				mset_str(d, tr, "role", "toolResult");                                                  \
				mset_str(d, tr, "toolCallId", id);                                                      \
				mset_str(d, tr, "toolName", mstr(pending[_p], "name"));                                 \
				yyjson_mut_arr_append(c, mtext_block(d, "No result provided"));                         \
				mset_val(d, tr, "content", c);                                                          \
				mset_bool(d, tr, "isError", true);                                                      \
				mset_int(d, tr, "timestamp", now_ms());                                                 \
				out = xrealloc(out, sizeof(yyjson_mut_val *) * (n + ctx->nmsgs + 2));                   \
				out[n++] = tr;                                                                          \
			}                                                                                           \
		}                                                                                               \
		free(pending);                                                                                  \
		pending = NULL;                                                                                 \
		npending = 0;                                                                                   \
		free(seen);                                                                                     \
		seen = NULL;                                                                                    \
		nseen = 0;                                                                                      \
	} while (0)
	for (size_t i = 0; i < ctx->nmsgs; i++) {
		yyjson_mut_val *src = ctx->msgs[i];
		const char *role = mstr(src, "role");
		if (!role) continue;
		yyjson_mut_val *msg = yyjson_mut_val_mut_copy(d, src);
		yyjson_mut_val *content = mobj(msg, "content");
		if (!content || yyjson_mut_is_null(content)) mset_val(d, msg, "content", content = yyjson_mut_arr(d));
		if (!m->image_input && yyjson_mut_is_arr(content)) {
			if (!strcmp(role, "user"))
				mset_val(d, msg, "content", downgrade_images(d, content, "(image omitted: model does not support images)"));
			else if (!strcmp(role, "toolResult"))
				mset_val(d, msg, "content", downgrade_images(d, content, "(tool image omitted: model does not support images)"));
		}
		if (!strcmp(role, "assistant")) {
			CLOSE_PENDING();
			const char *sr = mstr(msg, "stopReason");
			if (sr && (!strcmp(sr, "error") || !strcmp(sr, "aborted"))) continue;
			bool same = mstr(msg, "provider") && mstr(msg, "api") && mstr(msg, "model") &&
			            !strcmp(mstr(msg, "provider"), m->provider) && !strcmp(mstr(msg, "api"), m->api) &&
			            !strcmp(mstr(msg, "model"), m->id);
			yyjson_mut_val *nc = yyjson_mut_arr(d), *b;
			size_t j, cnt;
			yyjson_mut_arr_foreach(content, j, cnt, b) {
				const char *t = mstr(b, "type");
				if (!t) continue;
				if (!strcmp(t, "thinking")) {
					if (!same) continue;
					if (!yyjson_mut_get_bool(mobj(b, "redacted")) && !mstr(b, "thinkingSignature") && blank_str(mstr(b, "thinking"))) continue;
				} else if (!strcmp(t, "text") && !same) {
					yyjson_mut_obj_remove_str(b, "textSignature");
				} else if (!strcmp(t, "toolCall")) {
					if (!same) yyjson_mut_obj_remove_str(b, "thoughtSignature");
					npending++;
					pending = xrealloc(pending, sizeof(yyjson_mut_val *) * npending);
					pending[npending - 1] = b;
				}
				yyjson_mut_arr_append(nc, yyjson_mut_val_mut_copy(d, b));
			}
			mset_val(d, msg, "content", nc);
			out[n++] = msg;
		} else if (!strcmp(role, "toolResult")) {
			seen = xrealloc(seen, sizeof(char *) * (nseen + 1));
			seen[nseen++] = (char *)mstr(msg, "toolCallId");
			out[n++] = msg;
		} else if (!strcmp(role, "user")) {
			CLOSE_PENDING();
			out[n++] = msg;
		}
	}
	CLOSE_PENDING();
#undef CLOSE_PENDING
	*nout = n;
	return out;
}

// ---------------------------------------------------------------- dispatch

yyjson_mut_val *llm_stream(const model_t *m, llm_ctx_t *ctx, stream_opts_t *o) {
	asm_t a;
	asm_init(&a, m, o);
	char *key = api_key_for(m);
	yyjson_mut_doc *tmp = yyjson_mut_doc_new(NULL);
	llm_ctx_t tc = *ctx;
	tc.msgs = transform_messages(m, ctx, tmp, &tc.nmsgs);
	yyjson_mut_val *r;
	if (!strcmp(m->api, "anthropic-messages")) r = anthropic_stream(&a, &tc, key);
	else if (!strcmp(m->api, "openai-completions")) r = openai_completions_stream(&a, &tc, key);
	else if (!strcmp(m->api, "openai-responses")) r = openai_responses_stream(&a, &tc, key);
	else {
		char *e = xasprintf("API \"%s\" is not supported by cpi", m->api);
		r = asm_finish(&a, "error", e);
		free(e);
	}
	free(key);
	free(tc.msgs);
	yyjson_mut_doc_free(tmp);
	return r;
}

// ---------------------------------------------------------------- helpers

char *msg_text(yyjson_mut_val *msg) {
	yyjson_mut_val *c = mobj(msg, "content");
	if (yyjson_mut_is_str(c)) return xstrdup(yyjson_mut_get_str(c));
	sb_t b = {0};
	size_t i, n;
	yyjson_mut_val *x;
	yyjson_mut_arr_foreach(c, i, n, x) {
		const char *t = mstr(x, "type");
		if (t && !strcmp(t, "text") && mstr(x, "text")) sb_puts(&b, mstr(x, "text"));
	}
	return sb_take(&b);
}

// JS string length = UTF-16 code units; approximate from UTF-8 bytes
static double u16len(const char *s) {
	if (!s) return 0;
	double n = 0;
	for (const unsigned char *p = (const unsigned char *)s; *p; p++) {
		if ((*p & 0xC0) != 0x80) n += (*p >= 0xF0) ? 2 : 1;
	}
	return n;
}

static double content_chars(yyjson_mut_val *c) {
	if (yyjson_mut_is_str(c)) return u16len(yyjson_mut_get_str(c));
	double chars = 0;
	size_t i, n;
	yyjson_mut_val *x;
	yyjson_mut_arr_foreach(c, i, n, x) {
		const char *t = mstr(x, "type");
		chars += (t && !strcmp(t, "text")) ? u16len(mstr(x, "text")) : 4800;
	}
	return chars;
}

double estimate_message_tokens(yyjson_mut_val *msg) {
	const char *role = mstr(msg, "role");
	yyjson_mut_val *c = mobj(msg, "content");
	if (!role) return 0;
	if (!strcmp(role, "user") || !strcmp(role, "toolResult")) return ceil(content_chars(c) / 3.5);
	if (!strcmp(role, "assistant")) {
		double chars = 0;
		size_t i, n;
		yyjson_mut_val *x;
		yyjson_mut_arr_foreach(c, i, n, x) {
			const char *t = mstr(x, "type");
			if (!t) continue;
			if (!strcmp(t, "text")) chars += u16len(mstr(x, "text"));
			else if (!strcmp(t, "thinking")) chars += u16len(mstr(x, "thinking"));
			else {
				char *js = mjson(mobj(x, "arguments"));
				chars += u16len(mstr(x, "name")) + u16len(js);
				free(js);
			}
		}
		return ceil(chars / 3.5);
	}
	return ceil(content_chars(c) / 3.5);
}

double usage_context_tokens(yyjson_mut_val *u) {
	double t = yyjson_mut_get_num(mobj(u, "totalTokens"));
	if (t > 0) return t;
	return yyjson_mut_get_num(mobj(u, "input")) + yyjson_mut_get_num(mobj(u, "output")) +
	       yyjson_mut_get_num(mobj(u, "cacheRead")) + yyjson_mut_get_num(mobj(u, "cacheWrite"));
}

double estimate_context_tokens(yyjson_mut_val **msgs, size_t n) {
	double latest_prefix = -INFINITY;
	long usage_idx = -1;
	for (size_t i = 0; i < n; i++) {
		const char *role = mstr(msgs[i], "role");
		double ts = yyjson_mut_get_num(mobj(msgs[i], "timestamp"));
		if (role && !strcmp(role, "assistant")) {
			const char *sr = mstr(msgs[i], "stopReason");
			if (ts >= latest_prefix && sr && strcmp(sr, "aborted") && strcmp(sr, "error") &&
			    usage_context_tokens(mobj(msgs[i], "usage")) > 0)
				usage_idx = (long)i;
		}
		if (ts > latest_prefix) latest_prefix = ts;
	}
	double tokens = 0;
	size_t start = 0;
	if (usage_idx >= 0) {
		tokens = usage_context_tokens(mobj(msgs[usage_idx], "usage"));
		start = (size_t)usage_idx + 1;
	}
	for (size_t i = start; i < n; i++) tokens += estimate_message_tokens(msgs[i]);
	return tokens;
}

int clamp_max_tokens(const model_t *m, llm_ctx_t *ctx, int max_tokens) {
	if (m->context_window <= 0) return max_tokens < 1 ? 1 : max_tokens;
	double input = estimate_context_tokens(ctx->msgs, ctx->nmsgs);
	double margin = fmax(4096, ceil(input * 0.15));
	double room = m->context_window - input - margin;
	if (room < 32768) room = fmin(32768, m->context_window - input - 4096);
	double r = fmin(max_tokens, fmax(1, room));
	return (int)r;
}

char *error_from_body(long status, const char *body) {
	if (!body || !*body) return xasprintf("%ld status code (no body)", status);
	return xasprintf("%ld %s", status, body);
}

void add_model_headers(const model_t *m, hdr_t **h, size_t *nh, size_t *cap) {
	if (!m->headers) return;
	size_t i, n;
	yyjson_mut_val *k, *v;
	yyjson_mut_obj_foreach(m->headers, i, n, k, v) {
		if (!yyjson_mut_is_str(v)) continue;
		if (*nh == *cap) *h = xrealloc(*h, sizeof(hdr_t) * (*cap *= 2));
		char *val = resolve_config_value(yyjson_mut_get_str(v));
		(*h)[(*nh)++] = (hdr_t){yyjson_mut_get_str(k), val ? val : ""};
	}
}
