// LLM message model shared by providers, agent loop and sessions.
// All long-lived JSON values live in DOC (never freed; process lifetime).
#pragma once
#include "http.h"
#include "models.h"
#include "util.h"

extern yyjson_mut_doc *DOC;

typedef struct {
	const char *system;     // collapsed system prompt text
	yyjson_mut_val **msgs;  // user / assistant / toolResult messages
	size_t nmsgs;
	yyjson_mut_val *tools;  // array of {name, description, parameters}
} llm_ctx_t;

typedef void (*update_cb)(void *ud, yyjson_mut_val *partial, yyjson_mut_val *event);

typedef struct {
	const char *thinking; // off..max
	const char *session_id;
	update_cb on_update;
	bool (*should_abort)(void *ud);
	void *ud;
} stream_opts_t;

// Stream one assistant response. Always returns an assistant message (stopReason error/aborted on failure).
yyjson_mut_val *llm_stream(const model_t *m, llm_ctx_t *ctx, stream_opts_t *o);

// ---- assistant message builder (used by providers)
typedef struct {
	const model_t *m;
	stream_opts_t *o;
	yyjson_mut_val *msg, *content, *usage;
	sb_t *bufs;        // per-block text/json, committed to DOC on asm_end (avoids O(n^2) copies)
	bool *open;
	size_t nbufs;
	double started;
} asm_t;

void asm_init(asm_t *a, const model_t *m, stream_opts_t *o);
void asm_emit(asm_t *a, const char *type, int index, const char *delta);
int asm_text_start(asm_t *a);
int asm_thinking_start(asm_t *a);
int asm_toolcall_start(asm_t *a, const char *id, const char *name);
void asm_delta(asm_t *a, int index, const char *delta); // appends to block `index`
void asm_end(asm_t *a, int index);                      // finish block (parses tool args)
void asm_set_signature(asm_t *a, int index, const char *key, const char *sig, bool append);
void asm_usage(asm_t *a, double in, double out, double cr, double cw);
yyjson_mut_val *asm_finish(asm_t *a, const char *stop_reason, const char *error);

const char *content_text_join(yyjson_mut_val *content, const char *sep); // owned? no: returns DOC string
char *msg_text(yyjson_mut_val *msg); // concatenated text blocks, owned
double estimate_message_tokens(yyjson_mut_val *msg);
double estimate_context_tokens(yyjson_mut_val **msgs, size_t n);
double usage_context_tokens(yyjson_mut_val *usage);

// providers
yyjson_mut_val *anthropic_stream(asm_t *a, llm_ctx_t *ctx, const char *api_key);
yyjson_mut_val *openai_completions_stream(asm_t *a, llm_ctx_t *ctx, const char *api_key);
yyjson_mut_val *openai_responses_stream(asm_t *a, llm_ctx_t *ctx, const char *api_key);

// shared provider helpers
int clamp_max_tokens(const model_t *m, llm_ctx_t *ctx, int max_tokens);
char *error_from_body(long status, const char *body);
void add_model_headers(const model_t *m, hdr_t **h, size_t *nh, size_t *cap);
