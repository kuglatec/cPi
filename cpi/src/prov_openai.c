// openai-completions (Chat Completions + compat flags) and openai-responses.
#include <ctype.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>

#include "config.h"
#include "llm.h"

typedef struct {
	bool store, developer_role, reasoning_effort, usage_in_streaming, finish_reason, max_tokens_field_is_max_tokens;
	bool tool_result_name, assistant_after_tool_result, non_null_assistant, thinking_as_text, reasoning_content_on_assistant;
	bool zai_tool_stream, strict_mode, anthropic_cache, session_affinity, long_cache;
	const char *thinking_format, *affinity_format;
	yyjson_mut_val *openrouter_routing;
} compat_t;

static bool has(const char *hay, const char *needle) { return hay && strstr(hay, needle); }

static compat_t get_compat(const model_t *m) {
	const char *p = m->provider, *u = m->base_url;
	bool zai = !strcmp(p, "zai") || !strcmp(p, "zai-coding-cn") || has(u, "api.z.ai") || has(u, "open.bigmodel.cn");
	bool together = !strcmp(p, "together") || has(u, "api.together.ai") || has(u, "api.together.xyz");
	bool moonshot = !strcmp(p, "moonshotai") || !strcmp(p, "moonshotai-cn") || has(u, "api.moonshot.");
	bool openrouter = !strcmp(p, "openrouter") || has(u, "openrouter.ai");
	bool cfw = !strcmp(p, "cloudflare-workers-ai") || has(u, "api.cloudflare.com");
	bool cfg = !strcmp(p, "cloudflare-ai-gateway") || has(u, "gateway.ai.cloudflare.com");
	bool nvidia = !strcmp(p, "nvidia") || has(u, "integrate.api.nvidia.com");
	bool antling = !strcmp(p, "ant-ling") || has(u, "api.ant-ling.com");
	bool cerebras = !strcmp(p, "cerebras") || has(u, "cerebras.ai");
	char *lu = xstrdup(u);
	for (char *c = lu; *c; c++) *c = (char)tolower((unsigned char)*c);
	bool deepseek = !strcmp(p, "deepseek") || has(lu, "deepseek.com");
	free(lu);
	bool grok = !strcmp(p, "xai") || has(u, "api.x.ai");
	bool nonstd = nvidia || cerebras || grok || together || has(u, "chutes.ai") || deepseek || zai || moonshot ||
	              !strcmp(p, "opencode") || has(u, "opencode.ai") || cfw || cfg || antling;
	bool use_max = has(u, "chutes.ai") || deepseek || moonshot || cfg || together || nvidia || antling || zai;
	bool openai = !strcmp(p, "openai") || has(u, "api.openai.com");
	compat_t c = {
	    .store = !nonstd,
	    .developer_role = openai,
	    .reasoning_effort = !grok && !zai && !moonshot && !together && !cfg && !nvidia && !antling,
	    .usage_in_streaming = true,
	    .finish_reason = true,
	    .max_tokens_field_is_max_tokens = use_max,
	    .reasoning_content_on_assistant = deepseek,
	    .thinking_format = deepseek ? "deepseek" : zai ? "zai" : together ? "together" : antling ? "ant-ling" : openrouter ? "openrouter" : "openai",
	    .anthropic_cache = !strcmp(p, "openrouter") && str_starts(m->id, "anthropic/"),
	    .session_affinity = openrouter,
	    .affinity_format = openrouter ? "openrouter" : "openai",
	    .long_cache = !(together || cfw || cfg || nvidia || antling),
	};
	// explicit model compat overrides
	c.store = compat_bool(m, "supportsStore", c.store);
	c.developer_role = compat_bool(m, "supportsDeveloperRole", c.developer_role);
	c.reasoning_effort = compat_bool(m, "supportsReasoningEffort", c.reasoning_effort);
	c.usage_in_streaming = compat_bool(m, "supportsUsageInStreaming", c.usage_in_streaming);
	c.finish_reason = compat_bool(m, "supportsFinishReason", c.finish_reason);
	const char *mtf = compat_str(m, "maxTokensField", NULL);
	if (mtf) c.max_tokens_field_is_max_tokens = !strcmp(mtf, "max_tokens");
	c.tool_result_name = compat_bool(m, "requiresToolResultName", false);
	c.assistant_after_tool_result = compat_bool(m, "requiresAssistantAfterToolResult", false);
	c.non_null_assistant = compat_bool(m, "requiresNonNullAssistantContent", false);
	c.thinking_as_text = compat_bool(m, "requiresThinkingAsText", false);
	c.reasoning_content_on_assistant = compat_bool(m, "requiresReasoningContentOnAssistantMessages", c.reasoning_content_on_assistant);
	c.thinking_format = compat_str(m, "thinkingFormat", c.thinking_format);
	c.zai_tool_stream = compat_bool(m, "zaiToolStream", false);
	c.strict_mode = compat_bool(m, "supportsStrictMode", false);
	const char *ccf = compat_str(m, "cacheControlFormat", NULL);
	if (ccf) c.anthropic_cache = !strcmp(ccf, "anthropic");
	c.session_affinity = compat_bool(m, "sendSessionAffinityHeaders", c.session_affinity);
	c.affinity_format = compat_str(m, "sessionAffinityFormat", c.affinity_format);
	c.long_cache = compat_bool(m, "supportsLongCacheRetention", c.long_cache);
	c.openrouter_routing = compat_get(m, "openRouterRouting");
	return c;
}

static bool blank(const char *s) {
	if (!s) return true;
	for (; *s; s++)
		if (!isspace((unsigned char)*s)) return false;
	return true;
}

static char *norm_id(const model_t *m, const char *id) {
	const char *bar = strchr(id, '|');
	if (bar) {
		sb_t b = {0};
		for (const char *p = id; p < bar; p++) sb_putc(&b, isalnum((unsigned char)*p) || *p == '_' || *p == '-' ? *p : '_');
		if (bar[1]) {
			sb_putc(&b, '_');
			for (const char *p = bar + 1; *p; p++) sb_putc(&b, isalnum((unsigned char)*p) || *p == '_' || *p == '-' ? *p : '_');
		}
		if (b.len > 40) b.s[40] = 0;
		return sb_take(&b);
	}
	if (!strcmp(m->provider, "openai") && strlen(id) > 40) return xstrndup(id, 40);
	return xstrdup(id);
}

static char *data_url(yyjson_mut_val *img) { return xasprintf("data:%s;base64,%s", mstr(img, "mimeType"), mstr(img, "data")); }

static yyjson_mut_val *convert_tools(yyjson_mut_doc *d, yyjson_mut_val *tools, compat_t *c) {
	yyjson_mut_val *arr = yyjson_mut_arr(d), *t;
	size_t i, n;
	yyjson_mut_arr_foreach(tools, i, n, t) {
		yyjson_mut_val *o = yyjson_mut_obj(d), *f = yyjson_mut_obj(d);
		mset_str(d, o, "type", "function");
		mset_str(d, f, "name", mstr(t, "name"));
		mset_str(d, f, "description", mstr(t, "description"));
		mset_val(d, f, "parameters", yyjson_mut_val_mut_copy(d, mobj(t, "parameters")));
		if (c->strict_mode) mset_bool(d, f, "strict", false);
		mset_val(d, o, "function", f);
		yyjson_mut_arr_append(arr, o);
	}
	return arr;
}

static yyjson_mut_val *convert_messages(yyjson_mut_doc *d, const model_t *m, llm_ctx_t *ctx, compat_t *c) {
	yyjson_mut_val *params = yyjson_mut_arr(d);
	const char *instr_role = m->reasoning && c->developer_role ? "developer" : "system";
	if (ctx->system && *ctx->system) {
		yyjson_mut_val *s = yyjson_mut_obj(d);
		mset_str(d, s, "role", instr_role);
		mset_str(d, s, "content", ctx->system);
		yyjson_mut_arr_append(params, s);
	}
	const char *last_role = NULL;
	for (size_t i = 0; i < ctx->nmsgs; i++) {
		yyjson_mut_val *msg = ctx->msgs[i], *content = mobj(msg, "content"), *x;
		const char *role = mstr(msg, "role");
		size_t j, n;
		if (c->assistant_after_tool_result && last_role && !strcmp(last_role, "toolResult") && !strcmp(role, "user")) {
			yyjson_mut_val *a = yyjson_mut_obj(d);
			mset_str(d, a, "role", "assistant");
			mset_str(d, a, "content", "I have processed the tool results.");
			yyjson_mut_arr_append(params, a);
		}
		if (!strcmp(role, "user")) {
			yyjson_mut_val *u = yyjson_mut_obj(d);
			mset_str(d, u, "role", "user");
			if (yyjson_mut_is_str(content)) mset_str(d, u, "content", yyjson_mut_get_str(content));
			else {
				yyjson_mut_val *parts = yyjson_mut_arr(d);
				yyjson_mut_arr_foreach(content, j, n, x) {
					if (!strcmp(mstr(x, "type"), "text")) {
						if (mstr(x, "text") && *mstr(x, "text")) yyjson_mut_arr_append(parts, mtext_block(d, mstr(x, "text")));
					} else {
						yyjson_mut_val *p = yyjson_mut_obj(d), *iu = yyjson_mut_obj(d);
						mset_str(d, p, "type", "image_url");
						char *url = data_url(x);
						mset_str(d, iu, "url", url);
						free(url);
						mset_val(d, p, "image_url", iu);
						yyjson_mut_arr_append(parts, p);
					}
				}
				if (!yyjson_mut_arr_size(parts)) continue;
				mset_val(d, u, "content", parts);
			}
			yyjson_mut_arr_append(params, u);
		} else if (!strcmp(role, "assistant")) {
			yyjson_mut_val *a = yyjson_mut_obj(d);
			mset_str(d, a, "role", "assistant");
			if (c->assistant_after_tool_result || c->non_null_assistant) mset_str(d, a, "content", "");
			else mset_val(d, a, "content", yyjson_mut_null(d));
			sb_t text = {0}, think = {0};
			const char *sig = NULL;
			yyjson_mut_val *tool_calls = yyjson_mut_arr(d), *reasoning_details = NULL;
			int nthink = 0;
			yyjson_mut_arr_foreach(content, j, n, x) {
				const char *t = mstr(x, "type");
				if (!strcmp(t, "text") && !blank(mstr(x, "text"))) sb_puts(&text, mstr(x, "text"));
				else if (!strcmp(t, "thinking")) {
					const char *ts = mstr(x, "thinkingSignature");
					if (ts && ts[0] == '[' && !reasoning_details) {
						yyjson_doc *rd = yyjson_read(ts, strlen(ts), 0);
						if (rd && yyjson_is_arr(yyjson_doc_get_root(rd))) reasoning_details = yyjson_val_mut_copy(d, yyjson_doc_get_root(rd));
						if (rd) yyjson_doc_free(rd);
					}
					if (!blank(mstr(x, "thinking"))) {
						if (nthink++) sb_puts(&think, c->thinking_as_text ? "\n\n" : "\n");
						sb_puts(&think, mstr(x, "thinking"));
						if (!sig) sig = ts;
					}
				} else if (!strcmp(t, "toolCall")) {
					yyjson_mut_val *tc = yyjson_mut_obj(d), *f = yyjson_mut_obj(d);
					char *id = norm_id(m, mstr(x, "id"));
					mset_str(d, tc, "id", id);
					free(id);
					mset_str(d, tc, "type", "function");
					mset_str(d, f, "name", mstr(x, "name"));
					char *args = mjson(mobj(x, "arguments"));
					mset_str(d, f, "arguments", args);
					free(args);
					mset_val(d, tc, "function", f);
					yyjson_mut_arr_append(tool_calls, tc);
				}
			}
			if (nthink) {
				if (c->thinking_as_text) {
					yyjson_mut_val *parts = yyjson_mut_arr(d);
					yyjson_mut_arr_append(parts, mtext_block(d, think.s));
					if (text.len) yyjson_mut_arr_append(parts, mtext_block(d, text.s));
					mset_val(d, a, "content", parts);
				} else {
					if (text.len) mset_str(d, a, "content", text.s);
					if (!reasoning_details && sig &&
					    (!strcmp(sig, "reasoning") || !strcmp(sig, "reasoning_content") || !strcmp(sig, "reasoning_text")))
						mset_str(d, a, sig, think.s);
				}
			} else if (text.len) mset_str(d, a, "content", text.s);
			if (yyjson_mut_arr_size(tool_calls)) mset_val(d, a, "tool_calls", tool_calls);
			if (reasoning_details) mset_val(d, a, "reasoning_details", reasoning_details);
			if (c->reasoning_content_on_assistant && m->reasoning && !mobj(a, "reasoning_content")) mset_str(d, a, "reasoning_content", "");
			yyjson_mut_val *ac = mobj(a, "content");
			bool has_content = (yyjson_mut_is_str(ac) && *yyjson_mut_get_str(ac)) || (yyjson_mut_is_arr(ac) && yyjson_mut_arr_size(ac));
			sb_free(&text);
			sb_free(&think);
			if (!has_content && !yyjson_mut_arr_size(tool_calls)) continue;
			yyjson_mut_arr_append(params, a);
		} else if (!strcmp(role, "toolResult")) {
			yyjson_mut_val *images = yyjson_mut_arr(d);
			size_t k = i;
			for (; k < ctx->nmsgs && !strcmp(mstr(ctx->msgs[k], "role"), "toolResult"); k++) {
				yyjson_mut_val *tm = ctx->msgs[k], *tc = mobj(tm, "content");
				sb_t t = {0};
				bool first = true, has_img = false;
				yyjson_mut_arr_foreach(tc, j, n, x) {
					if (!strcmp(mstr(x, "type"), "text")) {
						if (!first) sb_putc(&t, '\n');
						first = false;
						sb_puts(&t, mstr(x, "text") ? mstr(x, "text") : "");
					} else has_img = true;
				}
				const char *txt = !blank(t.s) ? t.s : has_img ? "(see attached image)" : "(no tool output)";
				yyjson_mut_val *r = yyjson_mut_obj(d);
				mset_str(d, r, "role", "tool");
				mset_str(d, r, "content", txt);
				char *id = norm_id(m, mstr(tm, "toolCallId"));
				mset_str(d, r, "tool_call_id", id);
				free(id);
				if (c->tool_result_name && mstr(tm, "toolName")) mset_str(d, r, "name", mstr(tm, "toolName"));
				yyjson_mut_arr_append(params, r);
				sb_free(&t);
				if (has_img && m->image_input) {
					yyjson_mut_arr_foreach(tc, j, n, x) {
						if (strcmp(mstr(x, "type"), "image")) continue;
						yyjson_mut_val *p = yyjson_mut_obj(d), *iu = yyjson_mut_obj(d);
						mset_str(d, p, "type", "image_url");
						char *url = data_url(x);
						mset_str(d, iu, "url", url);
						free(url);
						mset_val(d, p, "image_url", iu);
						yyjson_mut_arr_append(images, p);
					}
				}
			}
			i = k - 1;
			if (yyjson_mut_arr_size(images)) {
				if (c->assistant_after_tool_result) {
					yyjson_mut_val *a = yyjson_mut_obj(d);
					mset_str(d, a, "role", "assistant");
					mset_str(d, a, "content", "I have processed the tool results.");
					yyjson_mut_arr_append(params, a);
				}
				yyjson_mut_val *u = yyjson_mut_obj(d), *parts = yyjson_mut_arr(d);
				mset_str(d, u, "role", "user");
				yyjson_mut_arr_append(parts, mtext_block(d, "Attached image(s) from tool result:"));
				yyjson_mut_val *im;
				yyjson_mut_arr_foreach(images, j, n, im) yyjson_mut_arr_append(parts, yyjson_mut_val_mut_copy(d, im));
				mset_val(d, u, "content", parts);
				yyjson_mut_arr_append(params, u);
				last_role = "user";
			} else last_role = "toolResult";
			continue;
		}
		last_role = role;
	}
	return params;
}

// anthropic-style cache_control for OpenRouter anthropic/* models
static void add_cache_to_text(yyjson_mut_doc *d, yyjson_mut_val *msg, yyjson_mut_val *cache) {
	yyjson_mut_val *c = mobj(msg, "content");
	if (yyjson_mut_is_str(c)) {
		yyjson_mut_val *arr = yyjson_mut_arr(d), *b = mtext_block(d, yyjson_mut_get_str(c));
		mset_val(d, b, "cache_control", yyjson_mut_val_mut_copy(d, cache));
		yyjson_mut_arr_append(arr, b);
		mset_val(d, msg, "content", arr);
	} else if (yyjson_mut_is_arr(c)) {
		for (size_t i = yyjson_mut_arr_size(c); i > 0; i--) {
			yyjson_mut_val *b = yyjson_mut_arr_get(c, i - 1);
			if (mstr(b, "type") && !strcmp(mstr(b, "type"), "text")) {
				mset_val(d, b, "cache_control", yyjson_mut_val_mut_copy(d, cache));
				return;
			}
		}
	}
}

static void apply_anthropic_cache(yyjson_mut_doc *d, yyjson_mut_val *messages, yyjson_mut_val *tools, yyjson_mut_val *cache) {
	size_t n = yyjson_mut_arr_size(messages);
	for (size_t i = 0; i < n; i++) {
		yyjson_mut_val *m = yyjson_mut_arr_get(messages, i);
		const char *r = mstr(m, "role");
		if (!strcmp(r, "system") || !strcmp(r, "developer")) {
			add_cache_to_text(d, m, cache);
			break;
		}
	}
	for (size_t i = n; i > 0; i--) {
		yyjson_mut_val *m = yyjson_mut_arr_get(messages, i - 1);
		const char *r = mstr(m, "role");
		if (!strcmp(r, "user") || !strcmp(r, "assistant") || !strcmp(r, "tool")) {
			if (yyjson_mut_is_str(mobj(m, "content")) || yyjson_mut_is_arr(mobj(m, "content"))) {
				add_cache_to_text(d, m, cache);
				break;
			}
		}
	}
	if (tools && yyjson_mut_arr_size(tools)) {
		yyjson_mut_val *t = yyjson_mut_arr_get(tools, yyjson_mut_arr_size(tools) - 1);
		mset_val(d, t, "cache_control", yyjson_mut_val_mut_copy(d, cache));
	}
}

// ---------------------------------------------------------------- completions stream

typedef struct {
	asm_t *a;
	const model_t *m;
	int text, think;
	int tc_by_index[64];
	char *tc_ids[64];
	int ntc;
	bool finish;
	char *stop, *error;
	yyjson_mut_doc *rd_doc;
	yyjson_mut_val *reasoning_details;
	bool or_cost;
	double or_total;
} cst_t;

static void parse_usage(cst_t *s, yyjson_val *u) {
	double prompt = jnum(u, "prompt_tokens", 0);
	yyjson_val *ptd = yyjson_obj_get(u, "prompt_tokens_details");
	double cr = yyjson_is_num(yyjson_obj_get(ptd, "cached_tokens")) ? jnum(ptd, "cached_tokens", 0)
	            : yyjson_is_num(yyjson_obj_get(u, "prompt_cache_hit_tokens")) ? jnum(u, "prompt_cache_hit_tokens", 0)
	                                                                          : jnum(u, "cached_tokens", 0);
	double cw = jnum(ptd, "cache_write_tokens", 0);
	double in = prompt - cr - cw;
	if (in < 0) in = 0;
	double out = jnum(u, "completion_tokens", 0);
	asm_usage(s->a, in, out, cr, cw);
	yyjson_val *ctd = yyjson_obj_get(u, "completion_tokens_details");
	double reasoning = jnum(ctd, "reasoning_tokens", 0);
	if (!reasoning) reasoning = jnum(u, "reasoning_tokens", 0);
	mset_real(DOC, s->a->usage, "reasoning", reasoning);
	// OpenRouter reports billed cost
	yyjson_val *cost = yyjson_obj_get(u, "cost");
	if (yyjson_is_num(cost) && (!strcmp(s->m->provider, "openrouter") || strstr(s->m->base_url, "openrouter.ai"))) {
		yyjson_mut_val *c = mobj(s->a->usage, "cost");
		mset_real(DOC, c, "total", yyjson_get_num(cost));
		mset_bool(DOC, c, "totalFromProvider", true);
	}
}

static bool c_event(void *ud, const char *event, const char *data) {
	cst_t *s = ud;
	(void)event;
	if (!strcmp(data, "[DONE]")) return false;
	yyjson_doc *d = yyjson_read(data, strlen(data), 0);
	if (!d) return true;
	yyjson_val *ch = yyjson_doc_get_root(d);
	yyjson_val *err = yyjson_obj_get(ch, "error");
	if (err) {
		const char *msg = jstr(err, "message");
		free(s->error);
		s->error = msg ? xstrdup(msg) : ijson(err);
		yyjson_val *raw = jpath(err, "metadata.raw");
		if (yyjson_is_str(raw) && !strstr(s->error, yyjson_get_str(raw))) {
			char *e2 = xasprintf("%s\n%s", s->error, yyjson_get_str(raw));
			free(s->error);
			s->error = e2;
		}
	}
	if (jstr(ch, "id") && !mstr(s->a->msg, "responseId")) mset_str(DOC, s->a->msg, "responseId", jstr(ch, "id"));
	if (jstr(ch, "model") && *jstr(ch, "model") && strcmp(jstr(ch, "model"), s->m->id) && !mstr(s->a->msg, "responseModel"))
		mset_str(DOC, s->a->msg, "responseModel", jstr(ch, "model"));
	yyjson_val *u = yyjson_obj_get(ch, "usage");
	if (yyjson_is_obj(u)) parse_usage(s, u);
	yyjson_val *choices = yyjson_obj_get(ch, "choices");
	yyjson_val *c = yyjson_is_arr(choices) ? yyjson_arr_get(choices, 0) : NULL;
	if (!c) goto out;
	if (!yyjson_is_obj(u) && yyjson_is_obj(yyjson_obj_get(c, "usage"))) parse_usage(s, yyjson_obj_get(c, "usage"));
	const char *fr = jstr(c, "finish_reason");
	if (fr) {
		free(s->stop);
		s->stop = xstrdup(fr);
		s->finish = true;
		mset_str(DOC, s->a->msg, "rawStopReason", fr);
	}
	yyjson_val *dl = yyjson_obj_get(c, "delta");
	if (!dl) goto out;
	static const char *rf[] = {"reasoning_content", "reasoning", "reasoning_text", NULL};
	for (int i = 0; rf[i]; i++) {
		const char *v = jstr(dl, rf[i]);
		if (v && *v) {
			if (s->think < 0) {
				s->think = asm_thinking_start(s->a);
				asm_set_signature(s->a, s->think, "thinkingSignature", rf[i], false);
			}
			asm_delta(s->a, s->think, v);
			break;
		}
	}
	yyjson_val *rds = yyjson_obj_get(dl, "reasoning_details");
	if (yyjson_is_arr(rds)) {
		size_t i, n;
		yyjson_val *x;
		yyjson_arr_foreach(rds, i, n, x) {
			if (!yyjson_is_obj(x) || !jstr(x, "type")) continue;
			if (s->think < 0) s->think = asm_thinking_start(s->a);
			if (!s->rd_doc) {
				s->rd_doc = yyjson_mut_doc_new(NULL);
				s->reasoning_details = yyjson_mut_arr(s->rd_doc);
			}
			// merge consecutive text details with the same index/type, like appendOpenAIReasoningDetail
			size_t rn = yyjson_mut_arr_size(s->reasoning_details);
			yyjson_mut_val *last = rn ? yyjson_mut_arr_get(s->reasoning_details, rn - 1) : NULL;
			if (last && !strcmp(mstr(last, "type"), jstr(x, "type")) && jstr(x, "text") && mstr(last, "text") &&
			    yyjson_mut_get_num(mobj(last, "index")) == jnum(x, "index", 0)) {
				char *t = xasprintf("%s%s", mstr(last, "text"), jstr(x, "text"));
				mset_str(s->rd_doc, last, "text", t);
				free(t);
			} else yyjson_mut_arr_append(s->reasoning_details, yyjson_val_mut_copy(s->rd_doc, x));
		}
	}
	const char *content = jstr(dl, "content");
	if (content && *content) {
		if (s->text < 0) s->text = asm_text_start(s->a);
		asm_delta(s->a, s->text, content);
	}
	yyjson_val *tcs = yyjson_obj_get(dl, "tool_calls");
	if (yyjson_is_arr(tcs)) {
		size_t i, n;
		yyjson_val *tc;
		yyjson_arr_foreach(tcs, i, n, tc) {
			int idx = yyjson_is_num(yyjson_obj_get(tc, "index")) ? (int)jnum(tc, "index", 0) : -1;
			const char *id = jstr(tc, "id");
			yyjson_val *f = yyjson_obj_get(tc, "function");
			int ci = -1;
			if (idx >= 0 && idx < 64) ci = s->tc_by_index[idx];
			if (ci < 0 && id)
				for (int k = 0; k < s->ntc; k++)
					if (s->tc_ids[k] && !strcmp(s->tc_ids[k], id)) ci = k + 1000;
			if (ci >= 1000) ci = -1; // id-only lookups are rare; treat as new
			if (ci < 0) {
				ci = asm_toolcall_start(s->a, id ? id : "", jstr(f, "name") ? jstr(f, "name") : "");
				if (idx >= 0 && idx < 64) s->tc_by_index[idx] = ci;
				if (s->ntc < 64) s->tc_ids[s->ntc++] = id ? xstrdup(id) : NULL;
			} else {
				yyjson_mut_val *b = yyjson_mut_arr_get(s->a->content, (size_t)ci);
				if (id && !*mstr(b, "id")) mset_str(DOC, b, "id", id);
				if (jstr(f, "name") && !*mstr(b, "name")) mset_str(DOC, b, "name", jstr(f, "name"));
			}
			const char *args = jstr(f, "arguments");
			if (args && *args) asm_delta(s->a, ci, args);
		}
	}
out:
	yyjson_doc_free(d);
	return true;
}

static bool c_abort(void *ud) {
	cst_t *s = ud;
	return s->a->o->should_abort && s->a->o->should_abort(s->a->o->ud);
}

static const char *effort(const model_t *m, const char *level) {
	const char *v;
	if (tlm_get(m, level, &v)) return v; // may be NULL (unsupported)
	return level;
}

yyjson_mut_val *openai_completions_stream(asm_t *a, llm_ctx_t *ctx, const char *api_key) {
	const model_t *m = a->m;
	compat_t c = get_compat(m);
	yyjson_mut_doc *d = yyjson_mut_doc_new(NULL);
	yyjson_mut_val *body = yyjson_mut_obj(d);
	yyjson_mut_doc_set_root(d, body);
	const char *retention_env = getenv("PI_CACHE_RETENTION");
	bool long_ret = retention_env && !strcmp(retention_env, "long");

	const char *level = clamp_thinking_level(m, a->o->thinking ? a->o->thinking : "off");
	const char *re = strcmp(level, "off") ? level : NULL; // reasoningEffort

	yyjson_mut_val *messages = convert_messages(d, m, ctx, &c);
	mset_str(d, body, "model", m->id);
	mset_val(d, body, "messages", messages);
	mset_bool(d, body, "stream", true);
	bool cache_key = strstr(m->base_url, "api.openai.com") || (long_ret && c.long_cache);
	const char *ck_mode = compat_str(m, "promptCacheKeyMode", "auto");
	if (!strcmp(ck_mode, "enabled")) cache_key = true;
	if (!strcmp(ck_mode, "disabled")) cache_key = false;
	if (cache_key && a->o->session_id) {
		char *k = xstrndup(a->o->session_id, 64);
		mset_str(d, body, "prompt_cache_key", k);
		free(k);
	}
	if (long_ret && c.long_cache) mset_str(d, body, "prompt_cache_retention", "24h");
	if (c.usage_in_streaming) {
		yyjson_mut_val *so = yyjson_mut_obj(d);
		mset_bool(d, so, "include_usage", true);
		mset_val(d, body, "stream_options", so);
	}
	if (c.store) mset_bool(d, body, "store", false);
	int max_tokens = clamp_max_tokens(m, ctx, (int)m->max_tokens);
	mset_int(d, body, c.max_tokens_field_is_max_tokens ? "max_tokens" : "max_completion_tokens", max_tokens);
	yyjson_mut_val *tools = NULL;
	if (ctx->tools && yyjson_mut_arr_size(ctx->tools)) {
		tools = convert_tools(d, ctx->tools, &c);
		mset_val(d, body, "tools", tools);
		if (c.zai_tool_stream) mset_bool(d, body, "tool_stream", true);
	}
	if (c.anthropic_cache) {
		yyjson_mut_val *cache = yyjson_mut_obj(d);
		mset_str(d, cache, "type", "ephemeral");
		if (long_ret && c.long_cache) mset_str(d, cache, "ttl", "1h");
		apply_anthropic_cache(d, messages, tools, cache);
	}
	const char *tf = c.thinking_format;
	const char *off = NULL;
	bool off_present = tlm_get(m, "off", &off);
	bool off_null = off_present && !off;
	if (m->reasoning) {
		if (!strcmp(tf, "zai")) {
			yyjson_mut_val *t = yyjson_mut_obj(d);
			if (re) {
				mset_str(d, t, "type", "enabled");
				mset_bool(d, t, "clear_thinking", false);
			} else mset_str(d, t, "type", "disabled");
			mset_val(d, body, "thinking", t);
			if (re && c.reasoning_effort && effort(m, re)) mset_str(d, body, "reasoning_effort", effort(m, re));
		} else if (!strcmp(tf, "qwen")) {
			mset_bool(d, body, "enable_thinking", re != NULL);
			if (re && c.reasoning_effort && effort(m, re)) mset_str(d, body, "reasoning_effort", effort(m, re));
		} else if (!strcmp(tf, "qwen-chat-template")) {
			yyjson_mut_val *k = yyjson_mut_obj(d);
			mset_bool(d, k, "enable_thinking", re != NULL);
			mset_bool(d, k, "preserve_thinking", true);
			mset_val(d, body, "chat_template_kwargs", k);
		} else if (!strcmp(tf, "deepseek")) {
			yyjson_mut_val *t = yyjson_mut_obj(d);
			if (re) {
				mset_str(d, t, "type", "enabled");
				mset_val(d, body, "thinking", t);
			} else if (!off_null) {
				mset_str(d, t, "type", "disabled");
				mset_val(d, body, "thinking", t);
			}
			if (re && c.reasoning_effort && effort(m, re)) mset_str(d, body, "reasoning_effort", effort(m, re));
		} else if (!strcmp(tf, "openrouter")) {
			yyjson_mut_val *r = yyjson_mut_obj(d);
			if (re) {
				const char *e = effort(m, re);
				mset_str(d, r, "effort", e ? e : re);
				mset_val(d, body, "reasoning", r);
			} else if (!off_null) {
				mset_str(d, r, "effort", off ? off : "none");
				mset_val(d, body, "reasoning", r);
			}
		} else if (!strcmp(tf, "together")) {
			yyjson_mut_val *r = yyjson_mut_obj(d);
			mset_bool(d, r, "enabled", re != NULL);
			mset_val(d, body, "reasoning", r);
			if (re && c.reasoning_effort && effort(m, re)) mset_str(d, body, "reasoning_effort", effort(m, re));
		} else if (!strcmp(tf, "ant-ling")) {
			const char *e = re ? effort(m, re) : NULL;
			const char *v;
			if (re && tlm_get(m, re, &v) && e) {
				yyjson_mut_val *r = yyjson_mut_obj(d);
				mset_str(d, r, "effort", e);
				mset_val(d, body, "reasoning", r);
			}
		} else if (!strcmp(tf, "string-thinking")) {
			if (re) mset_str(d, body, "thinking", effort(m, re) ? effort(m, re) : re);
			else if (!off_null) mset_str(d, body, "thinking", off ? off : "none");
		} else if (re && c.reasoning_effort) {
			const char *e = effort(m, re);
			if (e) mset_str(d, body, "reasoning_effort", e);
		} else if (!re && c.reasoning_effort && off) {
			mset_str(d, body, "reasoning_effort", off);
		}
	}
	if (c.openrouter_routing && yyjson_mut_is_obj(c.openrouter_routing) && yyjson_mut_obj_size(c.openrouter_routing))
		mset_val(d, body, "provider", yyjson_mut_val_mut_copy(d, c.openrouter_routing));
	// samplingParams
	yyjson_mut_val *sp = mobj(m->raw, "samplingParams"), *spl = mobj(mobj(m->raw, "samplingParamsByThinkingLevel"), level);
	for (int pass = 0; pass < 2; pass++) {
		yyjson_mut_val *src = pass ? spl : sp, *k, *v;
		size_t i, n;
		yyjson_mut_obj_foreach(src, i, n, k, v) mset_val(d, body, yyjson_mut_get_str(k), yyjson_mut_val_mut_copy(d, v));
	}
	char *json = mjson(body);
	yyjson_mut_doc_free(d);

	size_t cap = 16, nh = 0;
	hdr_t *h = xmalloc(sizeof(hdr_t) * cap);
	h[nh++] = (hdr_t){"content-type", "application/json"};
	h[nh++] = (hdr_t){"accept", "application/json"};
	char *bearer = api_key ? xasprintf("Bearer %s", api_key) : NULL;
	if (bearer) h[nh++] = (hdr_t){"authorization", bearer};
	if (c.session_affinity && a->o->session_id) {
		if (!strcmp(c.affinity_format, "openrouter")) h[nh++] = (hdr_t){"x-session-id", a->o->session_id};
		else {
			if (!strcmp(c.affinity_format, "openai")) h[nh++] = (hdr_t){"session_id", a->o->session_id};
			h[nh++] = (hdr_t){"x-client-request-id", a->o->session_id};
			h[nh++] = (hdr_t){"x-session-affinity", a->o->session_id};
		}
	}
	add_model_headers(m, &h, &nh, &cap);
	char *url = xasprintf("%s%schat/completions", m->base_url, str_ends(m->base_url, "/") ? "" : "/");

	cst_t s = {.a = a, .m = m, .text = -1, .think = -1};
	for (int i = 0; i < 64; i++) s.tc_by_index[i] = -1;
	sse_opts_t so = {.on_event = c_event, .ud = &s, .should_abort = c_abort,
	                 .idle_timeout_ms = (long)setting_num("httpIdleTimeoutMs", 300000)};
	char *errbody = NULL, *terr = NULL;
	bool aborted = false;
	long status = http_sse(url, h, nh, json, &so, &errbody, &terr, &aborted);
	free(url);
	free(json);
	free(bearer);
	free(h);
	if (s.think >= 0 && s.reasoning_details) {
		char *js = mjson(s.reasoning_details);
		asm_set_signature(a, s.think, "thinkingSignature", js, false);
		free(js);
	}
	if (s.rd_doc) yyjson_mut_doc_free(s.rd_doc);
	for (int i = 0; i < s.ntc; i++) free(s.tc_ids[i]);

	yyjson_mut_val *r;
	if (aborted) r = asm_finish(a, "aborted", "Request was aborted");
	else if (terr) r = asm_finish(a, "error", terr);
	else if (status < 200 || status >= 300) {
		char *e = NULL;
		yyjson_doc *ed = errbody ? yyjson_read(errbody, strlen(errbody), 0) : NULL;
		const char *em = ed ? jstr(yyjson_obj_get(yyjson_doc_get_root(ed), "error"), "message") : NULL;
		e = em ? xasprintf("%ld %s", status, em) : error_from_body(status, errbody);
		if (ed) yyjson_doc_free(ed);
		r = asm_finish(a, "error", e);
		free(e);
	} else if (s.error) r = asm_finish(a, "error", s.error);
	else {
		const char *stop = "stop", *err = NULL;
		char *errbuf = NULL;
		if (!s.finish) {
			if (!c.finish_reason) {
				bool tc = false;
				size_t i, n;
				yyjson_mut_val *b;
				yyjson_mut_arr_foreach(a->content, i, n, b) if (!strcmp(mstr(b, "type"), "toolCall")) tc = true;
				stop = tc ? "toolUse" : "stop";
			} else stop = "error", err = "Stream ended without finish_reason";
		} else if (!strcmp(s.stop, "stop") || !strcmp(s.stop, "end")) stop = "stop";
		else if (!strcmp(s.stop, "length")) stop = "length";
		else if (!strcmp(s.stop, "tool_calls") || !strcmp(s.stop, "function_call")) stop = "toolUse";
		else {
			stop = "error";
			errbuf = xasprintf("Provider finish_reason: %s", s.stop);
			err = errbuf;
		}
		r = asm_finish(a, stop, err);
		free(errbuf);
	}
	free(errbody);
	free(terr);
	free(s.stop);
	free(s.error);
	return r;
}

// ---------------------------------------------------------------- responses API

typedef struct {
	asm_t *a;
	int item_block[256]; // output_index -> content index
	char *status, *error;
	bool incomplete_length;
} rst_t;

static bool r_event(void *ud, const char *event, const char *data) {
	rst_t *s = ud;
	(void)event;
	yyjson_doc *d = yyjson_read(data, strlen(data), 0);
	if (!d) return true;
	yyjson_val *e = yyjson_doc_get_root(d);
	const char *type = jstr(e, "type");
	int oi = (int)jnum(e, "output_index", 0);
	if (oi < 0 || oi >= 256) oi = 255;
	if (!type) goto out;
	if (!strcmp(type, "response.output_item.added")) {
		yyjson_val *item = yyjson_obj_get(e, "item");
		const char *it = jstr(item, "type");
		if (it && !strcmp(it, "reasoning")) s->item_block[oi] = asm_thinking_start(s->a);
		else if (it && !strcmp(it, "message")) s->item_block[oi] = asm_text_start(s->a);
		else if (it && !strcmp(it, "function_call")) {
			char *id = xasprintf("%s|%s", jstr(item, "call_id") ? jstr(item, "call_id") : "", jstr(item, "id") ? jstr(item, "id") : "");
			s->item_block[oi] = asm_toolcall_start(s->a, id, jstr(item, "name"));
			free(id);
		}
	} else if (!strcmp(type, "response.reasoning_summary_text.delta") || !strcmp(type, "response.output_text.delta") ||
	           !strcmp(type, "response.function_call_arguments.delta")) {
		if (s->item_block[oi] >= 0) asm_delta(s->a, s->item_block[oi], jstr(e, "delta"));
	} else if (!strcmp(type, "response.reasoning_summary_part.done")) {
		if (s->item_block[oi] >= 0) asm_delta(s->a, s->item_block[oi], "\n\n");
	} else if (!strcmp(type, "response.output_item.done")) {
		yyjson_val *item = yyjson_obj_get(e, "item");
		int ci = s->item_block[oi];
		if (ci >= 0) {
			if (jstr(item, "type") && !strcmp(jstr(item, "type"), "reasoning")) {
				char *js = ijson(item);
				asm_set_signature(s->a, ci, "thinkingSignature", js, false);
				free(js);
			} else if (jstr(item, "type") && !strcmp(jstr(item, "type"), "message")) {
				yyjson_val *ct = yyjson_obj_get(item, "content");
				yyjson_val *first = yyjson_arr_get(ct, 0);
				if (jstr(first, "type") && !strcmp(jstr(first, "type"), "refusal")) asm_delta(s->a, ci, jstr(first, "refusal"));
				char *sig = xasprintf("{\"v\":1,\"id\":\"%s\"}", jstr(item, "id") ? jstr(item, "id") : "");
				asm_set_signature(s->a, ci, "textSignature", sig, false);
				free(sig);
			}
			asm_end(s->a, ci);
		}
	} else if (!strcmp(type, "response.completed") || !strcmp(type, "response.incomplete") || !strcmp(type, "response.failed")) {
		yyjson_val *resp = yyjson_obj_get(e, "response");
		yyjson_val *u = yyjson_obj_get(resp, "usage");
		if (u) {
			double cached = jnum(yyjson_obj_get(u, "input_tokens_details"), "cached_tokens", 0);
			asm_usage(s->a, jnum(u, "input_tokens", 0) - cached, jnum(u, "output_tokens", 0), cached, 0);
		}
		if (jstr(resp, "id")) mset_str(DOC, s->a->msg, "responseId", jstr(resp, "id"));
		free(s->status);
		s->status = xstrdup(jstr(resp, "status") ? jstr(resp, "status") : "completed");
		if (!strcmp(type, "response.incomplete")) s->incomplete_length = true;
		yyjson_val *err = yyjson_obj_get(resp, "error");
		if (yyjson_is_obj(err)) {
			free(s->error);
			s->error = xstrdup(jstr(err, "message") ? jstr(err, "message") : "Response failed");
		}
	} else if (!strcmp(type, "error")) {
		free(s->error);
		s->error = xstrdup(jstr(e, "message") ? jstr(e, "message") : data);
	}
out:
	yyjson_doc_free(d);
	return true;
}

static bool r_abort(void *ud) {
	rst_t *s = ud;
	return s->a->o->should_abort && s->a->o->should_abort(s->a->o->ud);
}

yyjson_mut_val *openai_responses_stream(asm_t *a, llm_ctx_t *ctx, const char *api_key) {
	const model_t *m = a->m;
	yyjson_mut_doc *d = yyjson_mut_doc_new(NULL);
	yyjson_mut_val *body = yyjson_mut_obj(d), *input = yyjson_mut_arr(d);
	yyjson_mut_doc_set_root(d, body);
	if (ctx->system && *ctx->system) {
		yyjson_mut_val *s = yyjson_mut_obj(d);
		mset_str(d, s, "role", m->reasoning ? "developer" : "system");
		mset_str(d, s, "content", ctx->system);
		yyjson_mut_arr_append(input, s);
	}
	for (size_t i = 0; i < ctx->nmsgs; i++) {
		yyjson_mut_val *msg = ctx->msgs[i], *content = mobj(msg, "content"), *x;
		const char *role = mstr(msg, "role");
		size_t j, n;
		if (!strcmp(role, "user")) {
			yyjson_mut_val *u = yyjson_mut_obj(d), *parts = yyjson_mut_arr(d);
			mset_str(d, u, "role", "user");
			if (yyjson_mut_is_str(content)) {
				yyjson_mut_val *p = yyjson_mut_obj(d);
				mset_str(d, p, "type", "input_text");
				mset_str(d, p, "text", yyjson_mut_get_str(content));
				yyjson_mut_arr_append(parts, p);
			} else
				yyjson_mut_arr_foreach(content, j, n, x) {
					yyjson_mut_val *p = yyjson_mut_obj(d);
					if (!strcmp(mstr(x, "type"), "text")) {
						mset_str(d, p, "type", "input_text");
						mset_str(d, p, "text", mstr(x, "text"));
					} else {
						mset_str(d, p, "type", "input_image");
						mset_str(d, p, "detail", "auto");
						char *url = data_url(x);
						mset_str(d, p, "image_url", url);
						free(url);
					}
					yyjson_mut_arr_append(parts, p);
				}
			mset_val(d, u, "content", parts);
			yyjson_mut_arr_append(input, u);
		} else if (!strcmp(role, "assistant")) {
			yyjson_mut_arr_foreach(content, j, n, x) {
				const char *t = mstr(x, "type");
				if (!strcmp(t, "thinking")) {
					const char *sig = mstr(x, "thinkingSignature");
					yyjson_doc *rd = sig ? yyjson_read(sig, strlen(sig), 0) : NULL;
					if (rd && yyjson_is_obj(yyjson_doc_get_root(rd))) yyjson_mut_arr_append(input, yyjson_val_mut_copy(d, yyjson_doc_get_root(rd)));
					if (rd) yyjson_doc_free(rd);
				} else if (!strcmp(t, "text")) {
					if (blank(mstr(x, "text"))) continue;
					yyjson_mut_val *o = yyjson_mut_obj(d), *parts = yyjson_mut_arr(d), *p = yyjson_mut_obj(d);
					mset_str(d, o, "type", "message");
					mset_str(d, o, "role", "assistant");
					mset_str(d, p, "type", "output_text");
					mset_str(d, p, "text", mstr(x, "text"));
					mset_val(d, p, "annotations", yyjson_mut_arr(d));
					yyjson_mut_arr_append(parts, p);
					mset_val(d, o, "content", parts);
					mset_str(d, o, "status", "completed");
					yyjson_mut_arr_append(input, o);
				} else if (!strcmp(t, "toolCall")) {
					const char *id = mstr(x, "id");
					const char *bar = strchr(id, '|');
					yyjson_mut_val *o = yyjson_mut_obj(d);
					mset_str(d, o, "type", "function_call");
					char *call_id = bar ? xstrndup(id, (size_t)(bar - id)) : xstrdup(id);
					mset_str(d, o, "call_id", call_id);
					free(call_id);
					if (bar && bar[1] && str_starts(bar + 1, "fc")) mset_str(d, o, "id", bar + 1);
					mset_str(d, o, "name", mstr(x, "name"));
					char *args = mjson(mobj(x, "arguments"));
					mset_str(d, o, "arguments", args);
					free(args);
					yyjson_mut_arr_append(input, o);
				}
			}
		} else if (!strcmp(role, "toolResult")) {
			yyjson_mut_val *o = yyjson_mut_obj(d);
			mset_str(d, o, "type", "function_call_output");
			const char *id = mstr(msg, "toolCallId");
			const char *bar = strchr(id, '|');
			char *call_id = bar ? xstrndup(id, (size_t)(bar - id)) : xstrdup(id);
			mset_str(d, o, "call_id", call_id);
			free(call_id);
			char *t = msg_text(msg);
			mset_str(d, o, "output", *t ? t : "(no tool output)");
			free(t);
			yyjson_mut_arr_append(input, o);
		}
	}
	mset_str(d, body, "model", m->id);
	mset_val(d, body, "input", input);
	mset_bool(d, body, "stream", true);
	mset_bool(d, body, "store", false);
	if (a->o->session_id) mset_str(d, body, "prompt_cache_key", a->o->session_id);
	mset_int(d, body, "max_output_tokens", clamp_max_tokens(m, ctx, (int)m->max_tokens));
	if (ctx->tools && yyjson_mut_arr_size(ctx->tools)) {
		yyjson_mut_val *tools = yyjson_mut_arr(d), *t;
		size_t i, n;
		yyjson_mut_arr_foreach(ctx->tools, i, n, t) {
			yyjson_mut_val *o = yyjson_mut_obj(d);
			mset_str(d, o, "type", "function");
			mset_str(d, o, "name", mstr(t, "name"));
			mset_str(d, o, "description", mstr(t, "description"));
			mset_val(d, o, "parameters", yyjson_mut_val_mut_copy(d, mobj(t, "parameters")));
			mset_bool(d, o, "strict", false);
			yyjson_mut_arr_append(tools, o);
		}
		mset_val(d, body, "tools", tools);
	}
	const char *level = clamp_thinking_level(m, a->o->thinking ? a->o->thinking : "off");
	if (m->reasoning) {
		if (strcmp(level, "off")) {
			yyjson_mut_val *r = yyjson_mut_obj(d), *inc = yyjson_mut_arr(d);
			const char *e = effort(m, level);
			mset_str(d, r, "effort", e ? e : level);
			mset_str(d, r, "summary", "auto");
			mset_val(d, body, "reasoning", r);
			yyjson_mut_arr_add_str(d, inc, "reasoning.encrypted_content");
			mset_val(d, body, "include", inc);
		} else {
			const char *off;
			if (tlm_get(m, "off", &off) && off) {
				yyjson_mut_val *r = yyjson_mut_obj(d);
				mset_str(d, r, "effort", off);
				mset_val(d, body, "reasoning", r);
			}
		}
	}
	char *json = mjson(body);
	yyjson_mut_doc_free(d);
	size_t cap = 8, nh = 0;
	hdr_t *h = xmalloc(sizeof(hdr_t) * cap);
	h[nh++] = (hdr_t){"content-type", "application/json"};
	h[nh++] = (hdr_t){"accept", "application/json"};
	char *bearer = api_key ? xasprintf("Bearer %s", api_key) : NULL;
	if (bearer) h[nh++] = (hdr_t){"authorization", bearer};
	add_model_headers(m, &h, &nh, &cap);
	char *url = xasprintf("%s%sresponses", m->base_url, str_ends(m->base_url, "/") ? "" : "/");
	rst_t s = {.a = a};
	for (int i = 0; i < 256; i++) s.item_block[i] = -1;
	sse_opts_t so = {.on_event = r_event, .ud = &s, .should_abort = r_abort,
	                 .idle_timeout_ms = (long)setting_num("httpIdleTimeoutMs", 300000)};
	char *errbody = NULL, *terr = NULL;
	bool aborted = false;
	long status = http_sse(url, h, nh, json, &so, &errbody, &terr, &aborted);
	free(url);
	free(json);
	free(bearer);
	free(h);
	yyjson_mut_val *r;
	if (aborted) r = asm_finish(a, "aborted", "Request was aborted");
	else if (terr) r = asm_finish(a, "error", terr);
	else if (status < 200 || status >= 300) {
		char *e = error_from_body(status, errbody);
		r = asm_finish(a, "error", e);
		free(e);
	} else if (s.error) r = asm_finish(a, "error", s.error);
	else {
		bool tc = false;
		size_t i, n;
		yyjson_mut_val *b;
		yyjson_mut_arr_foreach(a->content, i, n, b) if (!strcmp(mstr(b, "type"), "toolCall")) tc = true;
		r = asm_finish(a, s.incomplete_length ? "length" : tc ? "toolUse" : "stop", NULL);
	}
	free(errbody);
	free(terr);
	free(s.status);
	free(s.error);
	return r;
}
