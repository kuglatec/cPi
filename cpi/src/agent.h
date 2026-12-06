#pragma once
#include "llm.h"
#include "models.h"

typedef struct {
	char **v;
	size_t n;
} strq_t;

typedef struct {
	model_t *model;
	char *thinking;
	char **tools; // enabled tool names
	size_t ntools;
	strq_t steer, follow;
	char *steer_mode, *follow_mode; // "one-at-a-time" | "all"
	volatile int abort_flag;
	bool running;
	bool auto_compact, auto_retry;
	int retry_attempt;
	// event sink; event lives in DOC
	void (*emit)(yyjson_mut_val *ev);
	// optional: called while waiting (stream/tools) so a TUI can read input
	void (*idle)(void);
	// tool progress
	void (*tool_update)(const char *call_id, const char *partial);
	yyjson_mut_val *run_messages; // messages produced by current run
} agent_t;

extern agent_t A;

void agent_init(model_t *m, const char *thinking);
void agent_set_model(model_t *m);
void agent_set_thinking(const char *level);
// Run a prompt until settled. images: arr of image blocks or NULL. Returns false if aborted/error.
bool agent_prompt(const char *text, yyjson_mut_val *images);
void agent_queue(strq_t *q, const char *text);
// compaction: manual (custom instructions may be NULL). Returns error string or NULL.
char *agent_compact(const char *custom, const char *reason);
yyjson_mut_val *ev_new(const char *type);
bool agent_should_abort(void *ud);
char *last_assistant_text(void);
// user `!cmd` execution recorded as a bashExecution message
void agent_user_bash(const char *cmd, bool exclude);
void agent_session_stats(yyjson_mut_doc *d, yyjson_mut_val *out);
