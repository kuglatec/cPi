#pragma once
#include "util.h"

typedef struct {
	yyjson_mut_val *v;
	const char *id, *parent; // point into v
} entry_t;

typedef struct {
	char *id, *file, *dir, *cwd;
	yyjson_mut_val *header;
	entry_t *e;
	size_t n, cap;
	const char *leaf;
	bool persist, flushed;
} session_t;

extern session_t SES;

char *session_dir_for_cwd(const char *override_dir);
void session_new(const char *dir, const char *id_opt, const char *parent_session, bool persist);
bool session_open(const char *path, char **err);
char *session_most_recent(const char *dir);
entry_t *session_get(const char *id);
// Append an entry object (type set by caller); assigns id/parentId/timestamp, moves leaf, persists.
const char *session_append(yyjson_mut_val *entry);
const char *session_append_message(yyjson_mut_val *msg);
void session_append_model_change(const char *provider, const char *model);
void session_append_thinking_change(const char *level);
void session_set_name(const char *name);
const char *session_name(void);
void session_branch(const char *id); // move leaf (NULL = before first entry)

// path root..leaf
entry_t **session_path(size_t *n);
// LLM-ready messages for the active branch (convertToLlm applied); system messages excluded.
yyjson_mut_val **session_llm_messages(size_t *n);
// replayed system state on the active branch
yyjson_mut_val *session_current_sections(void); // obj or NULL
yyjson_mut_val *session_current_tools(void);    // arr (possibly empty)
// last model/thinking on the path
void session_context_settings(const char **provider, const char **model, const char **thinking);
// fork current leaf path into a new session file
bool session_fork_to_new(const char *leaf_id);
// list sessions: returns paths (newest first)
char **session_list(const char *dir, size_t *n);
