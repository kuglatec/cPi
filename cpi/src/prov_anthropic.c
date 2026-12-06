// anthropic-messages API (api.anthropic.com, OpenRouter anthropic/*, compatible gateways)
#include <ctype.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>

#include "config.h"
#include "llm.h"

static const char *CC_TOOLS[] = {"Read", "Write", "Edit", "Bash", "Grep", "Glob", "AskUserQuestion", "EnterPlanMode",
                                 "ExitPlanMode", "KillShell", "NotebookEdit", "Skill", "Task", "TaskOutput", "TodoWrite",
                                 "WebFetch", "WebSearch", NULL};

static const char *to_cc(const char *name) {
	for (int i = 0; CC_TOOLS[i]; i++)
		if (!strcasecmp(CC_TOOLS[i], name)) return CC_TOOLS[i];
	return name;
}

static const char *from_cc(const char *name, yyjson_mut_val *tools) {
	size_t i, n;
	yyjson_mut_val *t;
	yyjson_mut_arr_foreach(tools, i, n, t) if (!strcasecmp(mstr(t, "name"), name)) return mstr(t, "name");
	return name;
}

static bool blank(const char *s) {
	if (!s) return true;
	for (; *s; s++)
		if (!isspace((unsigned char)*s)) return false;
	return true;
}

static char *norm_tool_id(const char *id) {
	char *r = xstrndup(id, strlen(id) > 64 ? 64 : strlen(id));
	for (char *p = r; *p; p++)
		if (!isalnum((unsigned char)*p) && *p != '_' && *p != '-') *p = '_';
	return r;
}

static yyjson_mut_val *image_block(yyjson_mut_doc *d, yyjson_mut_val *img) {
	yyjson_mut_val *b = yyjson_mut_obj(d), *src = yyjson_mut_obj(d);
	mset_str(d, b, "type", "image");
	mset_str(d, src, "type", "base64");
	mset_str(d, src, "media_type", mstr(img, "mimeType"));
	mset_str(d, src, "data", mstr(img, "data"));
	mset_val(d, b, "source", src);
	return b;
}

static yyjson_mut_val *tool_result_content(yyjson_mut_doc *d, yyjson_mut_val *content) {
	bool has_img = false, has_text = false;
	size_t i, n;
	yyjson_mut_val *x;
	yyjson_mut_arr_foreach(content, i, n, x) {
		if (!strcmp(mstr(x, "type"), "image")) has_img = true;
		else has_text = true;
	}
	if (!has_img) {
		sb_t b = {0};
		bool first = true;
		yyjson_mut_arr_foreach(content, i, n, x) {
			if (!first) sb_putc(&b, '\n');
			first = false;
			sb_puts(&b, mstr(x, "text") ? mstr(x, "text") : "");
		}
		char *s = sb_take(&b);
		yyjson_mut_val *v = yyjson_mut_strcpy(d, s);
		free(s);
		return v;
	}
	yyjson_mut_val *arr = yyjson_mut_arr(d);
	if (!has_text) yyjson_mut_arr_append(arr, mtext_block(d, "(see attached image)"));
	yyjson_mut_arr_foreach(content, i, n, x) {
		if (!strcmp(mstr(x, "type"), "image")) yyjson_mut_arr_append(arr, image_block(d, x));
		else yyjson_mut_arr_append(arr, mtext_block(d, mstr(x, "text")));
	}
	return arr;
}

static yyjson_mut_val *convert_messages(yyjson_mut_doc *d, llm_ctx_t *ctx, bool oauth, yyjson_mut_val *cache) {
	yyjson_mut_val *params = yyjson_mut_arr(d);
	for (size_t i = 0; i < ctx->nmsgs; i++) {
		yyjson_mut_val *msg = ctx->msgs[i];
		const char *role = mstr(msg, "role");
		yyjson_mut_val *content = mobj(msg, "content");
		if (!strcmp(role, "user")) {
			if (yyjson_mut_is_str(content)) {
				if (blank(yyjson_mut_get_str(content))) continue;
				yyjson_mut_val *m = yyjson_mut_obj(d);
				mset_str(d, m, "role", "user");
				mset_str(d, m, "content", yyjson_mut_get_str(content));
				yyjson_mut_arr_append(params, m);
			} else {
				yyjson_mut_val *blocks = yyjson_mut_arr(d), *x;
				size_t j, n;
				yyjson_mut_arr_foreach(content, j, n, x) {
					if (!strcmp(mstr(x, "type"), "text")) {
						if (!blank(mstr(x, "text"))) yyjson_mut_arr_append(blocks, mtext_block(d, mstr(x, "text")));
					} else yyjson_mut_arr_append(blocks, image_block(d, x));
				}
				if (!yyjson_mut_arr_size(blocks)) continue;
				yyjson_mut_val *m = yyjson_mut_obj(d);
				mset_str(d, m, "role", "user");
				mset_val(d, m, "content", blocks);
				yyjson_mut_arr_append(params, m);
			}
		} else if (!strcmp(role, "assistant")) {
			yyjson_mut_val *blocks = yyjson_mut_arr(d), *x;
			size_t j, n;
			yyjson_mut_arr_foreach(content, j, n, x) {
				const char *t = mstr(x, "type");
				if (!strcmp(t, "text")) {
					if (!blank(mstr(x, "text"))) yyjson_mut_arr_append(blocks, mtext_block(d, mstr(x, "text")));
				} else if (!strcmp(t, "thinking")) {
					const char *sig = mstr(x, "thinkingSignature");
					if (yyjson_mut_get_bool(mobj(x, "redacted"))) {
						yyjson_mut_val *b = yyjson_mut_obj(d);
						mset_str(d, b, "type", "redacted_thinking");
						mset_str(d, b, "data", sig);
						yyjson_mut_arr_append(blocks, b);
						continue;
					}
					bool has_sig = !blank(sig);
					if (blank(mstr(x, "thinking")) && !has_sig) continue;
					if (!has_sig) {
						yyjson_mut_arr_append(blocks, mtext_block(d, mstr(x, "thinking")));
					} else {
						yyjson_mut_val *b = yyjson_mut_obj(d);
						mset_str(d, b, "type", "thinking");
						mset_str(d, b, "thinking", mstr(x, "thinking"));
						mset_str(d, b, "signature", sig);
						yyjson_mut_arr_append(blocks, b);
					}
				} else if (!strcmp(t, "toolCall")) {
					yyjson_mut_val *b = yyjson_mut_obj(d);
					mset_str(d, b, "type", "tool_use");
					char *id = norm_tool_id(mstr(x, "id"));
					mset_str(d, b, "id", id);
					free(id);
					mset_str(d, b, "name", oauth ? to_cc(mstr(x, "name")) : mstr(x, "name"));
					yyjson_mut_val *args = mobj(x, "arguments");
					mset_val(d, b, "input", args ? yyjson_mut_val_mut_copy(d, args) : yyjson_mut_obj(d));
					yyjson_mut_arr_append(blocks, b);
				}
			}
			if (!yyjson_mut_arr_size(blocks)) continue;
			yyjson_mut_val *m = yyjson_mut_obj(d);
			mset_str(d, m, "role", "assistant");
			mset_val(d, m, "content", blocks);
			yyjson_mut_arr_append(params, m);
		} else if (!strcmp(role, "toolResult")) {
			yyjson_mut_val *blocks = yyjson_mut_arr(d);
			size_t j = i;
			for (; j < ctx->nmsgs && !strcmp(mstr(ctx->msgs[j], "role"), "toolResult"); j++) {
				yyjson_mut_val *tm = ctx->msgs[j];
				yyjson_mut_val *b = yyjson_mut_obj(d);
				mset_str(d, b, "type", "tool_result");
				char *id = norm_tool_id(mstr(tm, "toolCallId"));
				mset_str(d, b, "tool_use_id", id);
				free(id);
				mset_val(d, b, "content", tool_result_content(d, mobj(tm, "content")));
				mset_bool(d, b, "is_error", yyjson_mut_get_bool(mobj(tm, "isError")));
				yyjson_mut_arr_append(blocks, b);
			}
			i = j - 1;
			yyjson_mut_val *m = yyjson_mut_obj(d);
			mset_str(d, m, "role", "user");
			mset_val(d, m, "content", blocks);
			yyjson_mut_arr_append(params, m);
		}
	}
	// cache breakpoint on the last user message block
	size_t np = yyjson_mut_arr_size(params);
	if (cache && np) {
		yyjson_mut_val *last = yyjson_mut_arr_get(params, np - 1);
		if (!strcmp(mstr(last, "role"), "user")) {
			yyjson_mut_val *c = mobj(last, "content");
			if (yyjson_mut_is_str(c)) {
				yyjson_mut_val *arr = yyjson_mut_arr(d), *b = mtext_block(d, yyjson_mut_get_str(c));
				mset_val(d, b, "cache_control", yyjson_mut_val_mut_copy(d, cache));
				yyjson_mut_arr_append(arr, b);
				mset_val(d, last, "content", arr);
			} else if (yyjson_mut_arr_size(c)) {
				yyjson_mut_val *b = yyjson_mut_arr_get(c, yyjson_mut_arr_size(c) - 1);
				mset_val(d, b, "cache_control", yyjson_mut_val_mut_copy(d, cache));
			}
		}
	}
	return params;
}

static yyjson_mut_val *convert_tools(yyjson_mut_doc *d, const model_t *m, yyjson_mut_val *tools, bool oauth,
                                     yyjson_mut_val *cache) {
	yyjson_mut_val *arr = yyjson_mut_arr(d), *t;
	size_t i, n;
	bool eager = compat_bool(m, "supportsEagerToolInputStreaming", true);
	yyjson_mut_arr_foreach(tools, i, n, t) {
		yyjson_mut_val *o = yyjson_mut_obj(d);
		mset_str(d, o, "name", oauth ? to_cc(mstr(t, "name")) : mstr(t, "name"));
		mset_str(d, o, "description", mstr(t, "description"));
		if (eager) mset_bool(d, o, "eager_input_streaming", true);
		yyjson_mut_val *params = mobj(t, "parameters");
		yyjson_mut_val *schema = yyjson_mut_obj(d);
		mset_str(d, schema, "type", "object");
		yyjson_mut_val *props = mobj(params, "properties"), *req = mobj(params, "required");
		mset_val(d, schema, "properties", props ? yyjson_mut_val_mut_copy(d, props) : yyjson_mut_obj(d));
		mset_val(d, schema, "required", req ? yyjson_mut_val_mut_copy(d, req) : yyjson_mut_arr(d));
		yyjson_mut_val *ap = mobj(params, "additionalProperties"), *defs = mobj(params, "$defs");
		if (ap) mset_val(d, schema, "additionalProperties", yyjson_mut_val_mut_copy(d, ap));
		if (defs) mset_val(d, schema, "$defs", yyjson_mut_val_mut_copy(d, defs));
		mset_val(d, o, "input_schema", schema);
		if (cache && i == n - 1 && compat_bool(m, "supportsCacheControlOnTools", true))
			mset_val(d, o, "cache_control", yyjson_mut_val_mut_copy(d, cache));
		yyjson_mut_arr_append(arr, o);
	}
	return arr;
}

static const char *effort_for(const model_t *m, const char *level) {
	const char *v;
	if (tlm_get(m, level, &v) && v) return v;
	if (!strcmp(level, "minimal") || !strcmp(level, "low")) return "low";
	if (!strcmp(level, "medium")) return "medium";
	return "high";
}

static int budget_for(const char *level) {
	const char *keys[] = {"minimal", "low", "medium", "high"};
	int defs[] = {1024, 2048, 8192, 16384};
	const char *l = (!strcmp(level, "xhigh") || !strcmp(level, "max")) ? "high" : level;
	for (int i = 0; i < 4; i++)
		if (!strcmp(l, keys[i])) {
			char *k = xasprintf("thinkingBudgets.%s", keys[i]);
			int v = (int)setting_num(k, defs[i]);
			free(k);
			return v;
		}
	return 8192;
}

// ---------------------------------------------------------------- SSE handling

typedef struct {
	asm_t *a;
	llm_ctx_t *ctx;
	bool oauth;
	int map[256]; // anthropic block index -> content index
	char *stop;
	char *error;
	double in, out, cr, cw;
	bool done;
} st_t;

static bool on_event(void *ud, const char *event, const char *data) {
	st_t *s = ud;
	(void)event;
	yyjson_doc *d = yyjson_read(data, strlen(data), 0);
	if (!d) return true;
	yyjson_val *e = yyjson_doc_get_root(d);
	const char *type = jstr(e, "type");
	if (!type) goto out;
	if (!strcmp(type, "message_start")) {
		yyjson_val *msg = yyjson_obj_get(e, "message");
		yyjson_val *u = yyjson_obj_get(msg, "usage");
		s->in = jnum(u, "input_tokens", 0);
		s->out = jnum(u, "output_tokens", 0);
		s->cr = jnum(u, "cache_read_input_tokens", 0);
		s->cw = jnum(u, "cache_creation_input_tokens", 0);
		if (jstr(msg, "id")) mset_str(DOC, s->a->msg, "responseId", jstr(msg, "id"));
		asm_usage(s->a, s->in, s->out, s->cr, s->cw);
	} else if (!strcmp(type, "content_block_start")) {
		int idx = (int)jnum(e, "index", 0);
		yyjson_val *cb = yyjson_obj_get(e, "content_block");
		const char *bt = jstr(cb, "type");
		int ci = -1;
		if (!strcmp(bt, "text")) ci = asm_text_start(s->a);
		else if (!strcmp(bt, "thinking")) ci = asm_thinking_start(s->a);
		else if (!strcmp(bt, "redacted_thinking")) {
			ci = asm_thinking_start(s->a);
			asm_set_signature(s->a, ci, "thinkingSignature", jstr(cb, "data"), false);
			mset_bool(DOC, yyjson_mut_arr_get(s->a->content, (size_t)ci), "redacted", true);
		} else if (!strcmp(bt, "tool_use")) {
			const char *name = jstr(cb, "name");
			ci = asm_toolcall_start(s->a, jstr(cb, "id"), s->oauth ? from_cc(name, s->ctx->tools) : name);
		}
		if (idx >= 0 && idx < 256) s->map[idx] = ci;
	} else if (!strcmp(type, "content_block_delta")) {
		int idx = (int)jnum(e, "index", 0);
		int ci = idx >= 0 && idx < 256 ? s->map[idx] : -1;
		yyjson_val *dl = yyjson_obj_get(e, "delta");
		const char *dt = jstr(dl, "type");
		if (ci < 0 || !dt) goto out;
		if (!strcmp(dt, "text_delta")) asm_delta(s->a, ci, jstr(dl, "text"));
		else if (!strcmp(dt, "thinking_delta")) asm_delta(s->a, ci, jstr(dl, "thinking"));
		else if (!strcmp(dt, "input_json_delta")) asm_delta(s->a, ci, jstr(dl, "partial_json"));
		else if (!strcmp(dt, "signature_delta")) asm_set_signature(s->a, ci, "thinkingSignature", jstr(dl, "signature"), true);
	} else if (!strcmp(type, "content_block_stop")) {
		int idx = (int)jnum(e, "index", 0);
		int ci = idx >= 0 && idx < 256 ? s->map[idx] : -1;
		if (ci >= 0) asm_end(s->a, ci);
	} else if (!strcmp(type, "message_delta")) {
		yyjson_val *dl = yyjson_obj_get(e, "delta");
		const char *sr = jstr(dl, "stop_reason");
		if (sr) {
			free(s->stop);
			s->stop = xstrdup(sr);
			mset_str(DOC, s->a->msg, "rawStopReason", sr);
		}
		yyjson_val *u = yyjson_obj_get(e, "usage");
		if (yyjson_is_num(yyjson_obj_get(u, "input_tokens"))) s->in = jnum(u, "input_tokens", 0);
		if (yyjson_is_num(yyjson_obj_get(u, "output_tokens"))) s->out = jnum(u, "output_tokens", 0);
		if (yyjson_is_num(yyjson_obj_get(u, "cache_read_input_tokens"))) s->cr = jnum(u, "cache_read_input_tokens", 0);
		if (yyjson_is_num(yyjson_obj_get(u, "cache_creation_input_tokens"))) s->cw = jnum(u, "cache_creation_input_tokens", 0);
		asm_usage(s->a, s->in, s->out, s->cr, s->cw);
	} else if (!strcmp(type, "message_stop")) {
		s->done = true;
	} else if (!strcmp(type, "error")) {
		yyjson_val *err = yyjson_obj_get(e, "error");
		char *js = ijson(err ? err : e);
		free(s->error);
		s->error = js;
	}
out:
	yyjson_doc_free(d);
	return true;
}

static bool abort_cb(void *ud) {
	st_t *s = ud;
	return s->a->o->should_abort && s->a->o->should_abort(s->a->o->ud);
}

yyjson_mut_val *anthropic_stream(asm_t *a, llm_ctx_t *ctx, const char *api_key) {
	const model_t *m = a->m;
	const char *auth_token = getenv("ANTHROPIC_AUTH_TOKEN");
	bool oauth = api_key && strstr(api_key, "sk-ant-oat");
	if (!api_key && !(auth_token && !strcmp(m->provider, "anthropic")))
		return asm_finish(a, "error", "No API key found for provider. Use /login or set an API key environment variable.");

	yyjson_mut_doc *d = yyjson_mut_doc_new(NULL);
	yyjson_mut_val *body = yyjson_mut_obj(d);
	yyjson_mut_doc_set_root(d, body);

	const char *retention = getenv("PI_CACHE_RETENTION");
	yyjson_mut_val *cache = yyjson_mut_obj(d);
	mset_str(d, cache, "type", "ephemeral");
	if (retention && !strcmp(retention, "long") && compat_bool(m, "supportsLongCacheRetention", true))
		mset_str(d, cache, "ttl", "1h");

	const char *level = a->o->thinking ? a->o->thinking : "off";
	bool thinking = m->reasoning && strcmp(level, "off");
	bool adaptive = compat_bool(m, "forceAdaptiveThinking", false);
	int max_tokens = clamp_max_tokens(m, ctx, (int)m->max_tokens);
	int budget = 0;
	if (thinking && !adaptive) {
		budget = budget_for(level);
		if (max_tokens <= budget) budget = max_tokens - 1024 > 0 ? (budget < max_tokens - 1024 ? budget : max_tokens - 1024) : 0;
		budget = budget < max_tokens - 1024 ? budget : (max_tokens - 1024 > 0 ? max_tokens - 1024 : 0);
	}

	mset_str(d, body, "model", m->id);
	mset_val(d, body, "messages", convert_messages(d, ctx, oauth, cache));
	mset_int(d, body, "max_tokens", max_tokens);
	mset_bool(d, body, "stream", true);

	yyjson_mut_val *sys = yyjson_mut_arr(d);
	if (oauth) {
		yyjson_mut_val *b = mtext_block(d, "You are Claude Code, Anthropic's official CLI for Claude.");
		mset_val(d, b, "cache_control", yyjson_mut_val_mut_copy(d, cache));
		yyjson_mut_arr_append(sys, b);
	}
	if (ctx->system && *ctx->system) {
		yyjson_mut_val *b = mtext_block(d, ctx->system);
		mset_val(d, b, "cache_control", yyjson_mut_val_mut_copy(d, cache));
		yyjson_mut_arr_append(sys, b);
	}
	if (yyjson_mut_arr_size(sys)) mset_val(d, body, "system", sys);

	size_t ntools = ctx->tools ? yyjson_mut_arr_size(ctx->tools) : 0;
	if (ntools) mset_val(d, body, "tools", convert_tools(d, m, ctx->tools, oauth, cache));

	const char *off;
	bool off_unsupported = tlm_get(m, "off", &off) && !off;
	if (m->reasoning && !thinking && !off_unsupported) {
		yyjson_mut_val *t = yyjson_mut_obj(d);
		mset_str(d, t, "type", "disabled");
		mset_val(d, body, "thinking", t);
	} else if (thinking) {
		yyjson_mut_val *t = yyjson_mut_obj(d);
		if (adaptive) {
			mset_str(d, t, "type", "adaptive");
			mset_str(d, t, "display", "summarized");
			yyjson_mut_val *oc = yyjson_mut_obj(d);
			mset_str(d, oc, "effort", effort_for(m, level));
			mset_val(d, body, "thinking", t);
			mset_val(d, body, "output_config", oc);
		} else {
			mset_str(d, t, "type", "enabled");
			mset_int(d, t, "budget_tokens", budget ? budget : 1024);
			mset_str(d, t, "display", "summarized");
			mset_val(d, body, "thinking", t);
		}
	}

	// betas
	sb_t betas = {0};
	const char *configured = m->headers ? mstr(m->headers, "anthropic-beta") : NULL;
	if (configured) sb_puts(&betas, configured);
	else {
		if (oauth) sb_puts(&betas, "claude-code-20250219,oauth-2025-04-20");
		if (ntools && !compat_bool(m, "supportsEagerToolInputStreaming", true))
			sb_printf(&betas, "%sfine-grained-tool-streaming-2025-05-14", betas.len ? "," : "");
		if (thinking && !adaptive) sb_printf(&betas, "%sinterleaved-thinking-2025-05-14", betas.len ? "," : "");
	}

	char *json = mjson(body);
	yyjson_mut_doc_free(d);

	size_t cap = 16, nh = 0;
	hdr_t *h = xmalloc(sizeof(hdr_t) * cap);
	h[nh++] = (hdr_t){"content-type", "application/json"};
	h[nh++] = (hdr_t){"accept", "application/json"};
	h[nh++] = (hdr_t){"anthropic-version", "2023-06-01"};
	h[nh++] = (hdr_t){"anthropic-dangerous-direct-browser-access", "true"};
	char *bearer = NULL;
	if (oauth) {
		bearer = xasprintf("Bearer %s", api_key);
		h[nh++] = (hdr_t){"authorization", bearer};
		h[nh++] = (hdr_t){"user-agent", "claude-cli/2.1.322"};
		h[nh++] = (hdr_t){"x-app", "cli"};
	} else if (!api_key && auth_token) {
		bearer = xasprintf("Bearer %s", auth_token);
		h[nh++] = (hdr_t){"authorization", bearer};
	} else if (m->auth_header) {
		bearer = xasprintf("Bearer %s", api_key);
		h[nh++] = (hdr_t){"authorization", bearer};
	} else {
		h[nh++] = (hdr_t){"x-api-key", api_key};
	}
	if (betas.len) h[nh++] = (hdr_t){"anthropic-beta", betas.s};
	bool openrouter = !strcmp(m->provider, "openrouter") || strstr(m->base_url, "openrouter.ai");
	if (openrouter && a->o->session_id && compat_bool(m, "sendSessionAffinityHeaders", true))
		h[nh++] = (hdr_t){"x-session-id", a->o->session_id};
	add_model_headers(m, &h, &nh, &cap);
	// drop the anthropic-beta from model headers (already merged above)
	for (size_t i = 0; i < nh; i++)
		if (!strcasecmp(h[i].name, "anthropic-beta") && h[i].value != betas.s) h[i].name = NULL;

	char *url = xasprintf("%s/v1/messages?beta=true", m->base_url);
	if (str_ends(m->base_url, "/")) {
		free(url);
		url = xasprintf("%sv1/messages?beta=true", m->base_url);
	}

	st_t s = {.a = a, .ctx = ctx, .oauth = oauth};
	for (int i = 0; i < 256; i++) s.map[i] = -1;
	sse_opts_t so = {.on_event = on_event, .ud = &s, .should_abort = abort_cb,
	                 .idle_timeout_ms = (long)setting_num("httpIdleTimeoutMs", 300000)};
	char *errbody = NULL, *terr = NULL;
	bool aborted = false;
	long status = http_sse(url, h, nh, json, &so, &errbody, &terr, &aborted);
	free(url);
	free(json);
	free(bearer);
	free(h);
	sb_free(&betas);

	yyjson_mut_val *r;
	if (aborted) r = asm_finish(a, "aborted", "Request was aborted");
	else if (terr) r = asm_finish(a, "error", terr);
	else if (status < 200 || status >= 300) {
		char *e = error_from_body(status, errbody);
		r = asm_finish(a, "error", e);
		free(e);
	} else if (s.error) {
		r = asm_finish(a, "error", s.error);
	} else {
		const char *sr = s.stop ? s.stop : "end_turn";
		const char *mapped = "stop";
		const char *err = NULL;
		if (!strcmp(sr, "max_tokens")) mapped = "length";
		else if (!strcmp(sr, "tool_use")) mapped = "toolUse";
		else if (!strcmp(sr, "refusal")) mapped = "error", err = "The model refused to complete the request";
		else if (!strcmp(sr, "sensitive")) mapped = "error", err = "Provider stopped with: sensitive";
		r = asm_finish(a, mapped, err);
	}
	free(errbody);
	free(terr);
	free(s.stop);
	free(s.error);
	return r;
}
