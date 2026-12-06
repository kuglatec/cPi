#pragma once
#include "util.h"

typedef struct {
	char *name, *description, *snippet;
	yyjson_mut_val *parameters;
	char **guidelines;
	size_t nguidelines;
	bool hidden, default_inactive;
	int mcp;        // native MCP: server index + 1 (0 = bridge tool)
	char *mcp_tool; // MCP tool name as the server offers it
} ext_tool_t;

typedef struct {
	char *name, *description;
} ext_cmd_t;

extern ext_tool_t *EXT_TOOLS;
extern size_t NEXT_TOOLS;
extern ext_cmd_t *EXT_CMDS;
extern size_t NEXT_CMDS;

// UI hooks a mode installs so extension dialogs/notifications reach the user
typedef struct {
	void (*notify)(const char *msg, const char *type);
	int (*select)(const char *title, const char **options, size_t n); // -1 = cancelled
	char *(*input)(const char *title, const char *placeholder);       // NULL = cancelled
	void (*status)(const char *key, const char *text);                // text NULL clears
	void (*set_editor)(const char *text);
} bridge_ui_t;
extern bridge_ui_t BRIDGE_UI;

bool bridge_wanted(const char **ext_paths, size_t n, bool no_extensions);
// Launches the bridge and returns without waiting; init finishes in bridge_poll or the first bridge call,
// which then registers tools/commands and runs ready() (may be NULL).
bool bridge_start(const char **ext_paths, size_t n, bool no_extensions, const char *mode, void (*ready)(void));
bool bridge_active(void);
bool bridge_starting(void);    // launched, init not finished
void bridge_wait_ready(void);  // block until init finishes (no-op when not starting)
bool bridge_has_event(const char *type);
// synchronous request; returns data value (valid until next request) or NULL; *err set on failure
yyjson_val *bridge_request(const char *type, yyjson_mut_doc *d, yyjson_mut_val *payload, char **err);
void bridge_emit(const char *type, yyjson_mut_val *event_in_doc); // fire event if handled (event from DOC)
void bridge_poll(void);                                            // handle async notifications
void bridge_sync_state(void);
void bridge_stop(void);
const ext_tool_t *ext_tool_find(const char *name);
// pending user message requested by an extension (owned by bridge; take with bridge_take_pending)
char *bridge_take_pending(void);
