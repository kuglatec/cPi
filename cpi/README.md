# cpi — the pi coding agent in C

A native C11 rewrite of [pi](../pi). It reads and writes the same files as pi, so the two can be swapped and can share state:
- `~/.pi/agent/{settings,auth,models,keybindings,mcp,trust,models-store}.json`
- `.pi/` project config, `AGENTS.md`/`CLAUDE.md`, `SYSTEM.md`/`APPEND_SYSTEM.md`
- skills, prompt templates, themes
- session JSONL v3 (pi can continue cpi sessions and the reverse)

Measured on this machine (best of 3, mock LLM server, full prompt round trip with one tool call):

| | pi 1.6.0 | cpi |
|---|---|---|
| `--version` | 315 ms, 115 MB | 5.5 ms, 14 MB |
| `--list-models` | 860 ms, 230 MB | 18 ms, 14 MB |
| `-p` round trip, no extensions | 533 ms, 138 MB | 18 ms, 14 MB |
| `-p` round trip, 4 pi packages + `mcp.json` | 1610 ms, 261 MB | 1751 ms, 257 MB (Node bridge) |
| install size | 166 MB + Node | 2.3 MB binary (+ pi install for the bridge) |

TypeScript extensions run in a Node subprocess, so with extensions configured the bridge dominates memory and the `-p` round trip. The interactive TUI does not wait for it: the bridge loads in the background, and the TUI appears in about 60 ms instead of about 5 s. A prompt or extension command sent before the extensions finish loading waits for them. Without extensions, or with `CPI_NO_BRIDGE=1`, no Node process starts.

## Build

Dependencies: libcurl, yyjson, utf8proc, md4c, pcre2, openssl (libcrypto).

```sh
make            # builds ./cpi
make test       # unit tests + oracle diff against pi (if installed)
make catalog    # refresh the embedded model catalog from pi.dev
make install    # ~/.local/bin/cpi and ~/.local/share/cpi/bridge/host.mjs
```

## What works

- **Modes**:
  - interactive TUI (inline mode)
  - `-p` print
  - `--mode json`
  - `--mode rpc` (the pi RPC command set, except `export_html`)
- **Providers**:
  - `anthropic-messages`, including OAuth subscription mode, cache control, adaptive and budget thinking
  - `openai-completions` with pi's compat detection (NVIDIA, Z.AI, OpenRouter, DeepSeek, …)
  - `openai-responses`
  - any custom provider in `models.json`
- **Tools**: read, bash, edit (exact and fuzzy matching, same as pi), write, grep (`rg`), find (`fd`), ls.
- **Sessions**: tree/branch/fork/clone, `-c`/`-r`/`--session`/`--fork`/`--no-session`, v1→v3 migration.
- **Agent behavior**:
  - system prompt identical to pi's, built from context files, skills and prompt templates
  - `/skill:name` and `/template args`
  - steering and follow-up queues, auto-retry with pi's error classifier
  - threshold and overflow compaction
  - trust prompts and `trust.json`
- **Extensions** go through a Node subprocess bridge (`bridge/host.mjs`). It uses the installed pi's own resource loader and `ExtensionRunner`, so pi packages, `-e` paths and `builtin:mcp` all load.
  - Supported: tools, commands, `input`/`before_agent_start`/`tool_call`/`tool_result`/`context` hooks, lifecycle events, `sendMessage`/`sendUserMessage`/`appendEntry`, and the UI calls notify/select/confirm/input/setStatus/setWidget.
  - The bridge only starts when extensions, packages or `mcp.json` are configured; otherwise no Node process runs. Set `CPI_NO_BRIDGE=1` to disable it.
- **Login**: `cpi auth login anthropic` (copy-code OAuth), `cpi auth set-key <provider> <key>`, or `/login` in the TUI.

## Verification

`test/run.sh` runs cpi and pi against a mock LLM server (`test/mock.py`) and checks:
- Request bodies and auth/beta headers are identical to pi's, byte for byte, for Anthropic and OpenAI-compatible APIs across a tool-call round trip. This covers the system prompt, tool schemas, `cache_control` placement and thinking parameters.
- The `--mode json` event stream is identical to pi's, with ids and timestamps normalized.
- The request for an explicit `-e` extension (tool, prompt section, guideline) is identical to pi's.
- Each tool continues the other's sessions, and pi replays a compaction written by cpi. `test/tui_drive.py` drives the TUI in a pty (needs `pyte`).

## Not done yet

- Fullscreen TUI mode (alt screen, mouse, scrollbar, search). cpi always runs inline (`tuiMode: "regular"`).
- MCP natively in C. MCP currently runs through the bridge (`builtin:mcp`), so it needs Node.
- codemode and tool-search builtins. They need nested tool execution across the bridge.
- Extension APIs that return TUI components (`ctx.ui.custom`, custom header/footer/editor, tool and message renderers) are no-ops with a warning. Extension-registered providers are not supported.
- Parallel tool execution: tools run sequentially, and results come back in the same order as pi.
- Image resizing for `read`. The `system` theme does no terminal-palette probing (it uses `COLORFGBG`, else dark). LaTeX and mermaid rendering, `/export` HTML, `/share`, `pi update`, telemetry, cache warming.
- Providers other than Anthropic and the OpenAI APIs: Google, Bedrock, Copilot, Mistral-native and others.
- Newer Anthropic catalog features are not implemented and not tested against the real API (no key here): mid-conversation effort (`supportsMidConvoEffort`), native tool changes, `strict` tools, `fallbacks`, message threads. cpi sends adaptive thinking with a single `output_config.effort`, so later system-prompt changes are folded into the leading prompt.
- `--models` and `enabledModels` (model cycling scope) are ignored. Ctrl+P cycles every authenticated model.
- RPC: `export_html` is missing. Extension UI requests are forwarded as notifications only; RPC clients cannot answer extension dialogs.
- Project-settings resource paths resolve from the agent dir instead of `.pi/`, and project resource lists replace the user's lists instead of combining with them.
- OAuth refresh for providers other than Anthropic. Their stored tokens are used until they expire; refresh them with pi.
