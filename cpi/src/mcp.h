#pragma once
// Native MCP client: servers from mcp.json (global + trusted project) over stdio or streamable HTTP,
// tools registered as mcp__<server>__<tool> in the extension tool table. OAuth tokens are shared with
// pi through <agentDir>/mcp-auth.json (used and refreshed; sign-in itself is still done with pi).
#include "bridge.h"
#include "tools.h"

// Load config and start connecting enabled servers in the background. Filters mirror --tools/--exclude-tools.
void mcp_start(const char *tools_cli, const char *exclude, bool no_tools);
// Main thread, cheap: register tools of servers that finished connecting; report problems once.
void mcp_poll(void);
// Before a prompt: the first time, wait up to 10s for startup connections; reconnect signed-in servers.
void mcp_before_prompt(void);
bool mcp_connecting(void);
tool_out_t mcp_call(const ext_tool_t *et, yyjson_mut_val *args, tool_ctx_t *ctx);
// "/mcp [login|logout|reconnect] [server]": returns text to show (owned)
char *mcp_command(const char *args);
void mcp_shutdown(void);
