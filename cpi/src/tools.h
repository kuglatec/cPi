#pragma once
#include "util.h"

typedef struct {
	const char *cwd;
	bool (*should_abort)(void *ud);
	void (*on_update)(void *ud, const char *partial_text); // bash streaming output
	void *ud;
	// session env exposed to bash
	const char *session_id, *session_file, *provider, *model, *thinking;
} tool_ctx_t;

typedef struct {
	char *text;            // result text (owned)
	yyjson_mut_val *extra; // optional extra content blocks (images), in DOC
	yyjson_mut_val *details;
	yyjson_mut_val *structured; // structuredContent (bash/read), event only
	bool is_error;
} tool_out_t;

typedef struct {
	const char *name, *description, *schema, *snippet;
	const char *guidelines[4];
	tool_out_t (*exec)(yyjson_mut_val *args, tool_ctx_t *ctx);
} tool_def_t;

extern const tool_def_t BUILTIN_TOOLS[];
const tool_def_t *tool_find(const char *name);

// helpers exported for tests / user ! commands
typedef struct {
	char *content;
	bool truncated;
	const char *by; // "lines" | "bytes" | NULL
	size_t total_lines, total_bytes, output_lines, output_bytes;
	bool last_line_partial, first_line_exceeds;
} trunc_t;
trunc_t truncate_head(const char *s, size_t max_lines, size_t max_bytes);
trunc_t truncate_tail(const char *s, size_t max_lines, size_t max_bytes);
char *format_size(size_t bytes);
// run a shell command, streaming combined output; returns exit code (-1 aborted, -2 timeout)
int run_shell(const char *command, const char *cwd, double timeout_s, tool_ctx_t *ctx, sb_t *out, char **err);
char *apply_edits(const char *content, yyjson_mut_val *edits, const char *path, char **err);
char *resolve_path_for_tool(const char *p, const char *cwd);
char *base64_encode(const unsigned char *in, size_t n);
