// cpi: the pi coding agent in C. CLI entry, startup, print/json modes.
#include <ctype.h>
#include <signal.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <unistd.h>

#include "agent.h"
#include "auth.h"
#include "bridge.h"
#include "config.h"
#include "modes.h"
#include "prompt.h"
#include "session.h"
#include "tools.h"


static void usage(void) {
	printf("cpi - AI coding assistant with read, bash, edit, write tools (C port of pi)\n\n"
	       "Usage:\n  cpi [options] [--] [@files...] [messages...]\n\n"
	       "Commands:\n"
	       "  cpi auth login anthropic       Log in with a Claude subscription (copy-code flow)\n"
	       "  cpi auth logout <provider>     Remove saved credentials\n"
	       "  cpi auth set-key <provider> <key>  Save an API key to auth.json\n\n"
	       "Options:\n"
	       "  --provider <name>              Provider to search for --model\n"
	       "  --model <pattern>              Model pattern or ID (\"provider/id\", optional \":<thinking>\")\n"
	       "  --api-key <key>                API key (defaults to env vars)\n"
	       "  --system-prompt <text>         System prompt (default: coding assistant prompt)\n"
	       "  --append-system-prompt <text>  Append text or file contents to the system prompt\n"
	       "  --mode <mode>                  Output mode: text (default), json, or rpc\n"
	       "  --print, -p                    Non-interactive mode: process prompt and exit\n"
	       "  --continue, -c                 Continue the most recent session for the current directory\n"
	       "  --resume, -r                   Pick a session to resume\n"
	       "  --session <path|id>            Open a session by file path or full/partial ID\n"
	       "  --session-id <id>              Use/create the current directory's session with this ID\n"
	       "  --fork <path|id>               Fork a session into the current directory\n"
	       "  --session-dir <dir>            Directory for session storage and lookup\n"
	       "  --no-session                   Don't save session (ephemeral)\n"
	       "  --name, -n <name>              Set session display name\n"
	       "  --models <patterns>            Comma-separated model patterns for Ctrl+P cycling\n"
	       "  --no-tools, -nt                Disable all tools\n"
	       "  --no-builtin-tools, -nbt       Disable built-in tools\n"
	       "  --tools, -t <tools>            Comma-separated tool allowlist (+name/-name modify defaults)\n"
	       "  --exclude-tools, -xt <tools>   Comma-separated tool denylist\n"
	       "  --thinking <level>             off, minimal, low, medium, high, xhigh, max\n"
	       "  --extension, -e <path>         Load an extension (via the Node bridge)\n"
	       "  --no-extensions, -ne           Disable extension discovery\n"
	       "  --skill <path>                 Load a skill file or directory\n"
	       "  --no-skills, -ns               Disable skills\n"
	       "  --prompt-template <path>       Load a prompt template file or directory\n"
	       "  --no-prompt-templates, -np     Disable prompt templates\n"
	       "  --no-context-files, -nc        Disable AGENTS.md and CLAUDE.md loading\n"
	       "  --list-models [search]         List available models\n"
	       "  --approve, -a / --no-approve, -na  Trust / ignore project-local files for this run\n"
	       "  --help, -h / --version, -v\n");
}

static bool tool_pattern_match(const char *pat, const char *name) {
	if (!strcmp(pat, "*")) return true;
	size_t pl = strlen(pat);
	if (pl && pat[pl - 1] == '*') return !strncmp(pat, name, pl - 1);
	return !strcmp(pat, name);
}

// resolve enabled tools from settings.defaultTools and CLI --tools/--exclude-tools
static void resolve_tools(const char *cli_tools, const char *exclude, bool no_tools) {
	const char *defaults[] = {"read", "bash", "edit", "write"};
	char *sel[16];
	size_t n = 0;
	for (int i = 0; i < 4; i++) sel[n++] = xstrdup(defaults[i]);
	// apply a list (plain names replace; +/- modify)
	void (*apply)(char **, size_t *, const char *) = NULL;
	(void)apply;
	yyjson_mut_val *dt = setting("defaultTools");
	char *lists[2] = {NULL, NULL};
	if (yyjson_mut_is_arr(dt)) {
		sb_t b = {0};
		size_t i, m;
		yyjson_mut_val *v;
		yyjson_mut_arr_foreach(dt, i, m, v) sb_printf(&b, "%s%s", b.len ? "," : "", yyjson_mut_get_str(v));
		lists[0] = b.s ? sb_take(&b) : xstrdup("");
		if (!yyjson_mut_arr_size(dt)) {
			for (size_t k = 0; k < n; k++) free(sel[k]);
			n = 0;
		}
	}
	if (cli_tools) lists[1] = xstrdup(cli_tools);
	for (int L = 0; L < 2; L++) {
		if (!lists[L] || !*lists[L]) {
			free(lists[L]);
			continue;
		}
		bool plain = false;
		char *copy = xstrdup(lists[L]), *save = NULL;
		for (char *t = strtok_r(copy, ",", &save); t; t = strtok_r(NULL, ",", &save))
			if (t[0] != '+' && t[0] != '-') plain = true;
		free(copy);
		if (plain) {
			for (size_t k = 0; k < n; k++) free(sel[k]);
			n = 0;
		}
		copy = xstrdup(lists[L]);
		for (char *t = strtok_r(copy, ",", &save); t; t = strtok_r(NULL, ",", &save)) {
			char *name = str_trim(t);
			if (name[0] == '-') {
				for (size_t k = 0; k < n; k++)
					if (tool_pattern_match(name + 1, sel[k])) {
						free(sel[k]);
						sel[k--] = sel[--n];
					}
			} else {
				const char *nm = name[0] == '+' ? name + 1 : name;
				for (int b = 0; BUILTIN_TOOLS[b].name; b++)
					if (tool_pattern_match(nm, BUILTIN_TOOLS[b].name)) {
						bool have = false;
						for (size_t k = 0; k < n; k++) have |= !strcmp(sel[k], BUILTIN_TOOLS[b].name);
						if (!have && n < 16) sel[n++] = xstrdup(BUILTIN_TOOLS[b].name);
					}
			}
			free(name);
		}
		free(copy);
		free(lists[L]);
	}
	if (exclude) {
		char *copy = xstrdup(exclude), *save = NULL;
		for (char *t = strtok_r(copy, ",", &save); t; t = strtok_r(NULL, ",", &save))
			for (size_t k = 0; k < n; k++)
				if (tool_pattern_match(t, sel[k])) {
					free(sel[k]);
					sel[k--] = sel[--n];
				}
		free(copy);
	}
	if (no_tools) {
		for (size_t k = 0; k < n; k++) free(sel[k]);
		n = 0;
	}
	// keep built-in order (read, bash, edit, write, grep, find, ls) like pi's registry
	A.tools = xmalloc(sizeof(char *) * 16);
	A.ntools = 0;
	for (int b = 0; BUILTIN_TOOLS[b].name; b++)
		for (size_t k = 0; k < n; k++)
			if (!strcmp(sel[k], BUILTIN_TOOLS[b].name)) A.tools[A.ntools++] = xstrdup(sel[k]);
	for (size_t k = 0; k < n; k++) free(sel[k]);
}

static void list_models(const char *search) {
	printf("%-16s %-48s %8s %8s %s\n", "provider", "model", "context", "max-out", "thinking");
	for (size_t i = 0; i < MODELS.n; i++) {
		model_t *m = &MODELS.v[i];
		if (!provider_has_auth(m->provider)) continue;
		if (search && !strcasestr(m->id, search) && !strcasestr(m->provider, search) && !strcasestr(m->name, search)) continue;
		printf("%-16s %-48s %7.0fK %7.0fK %s\n", m->provider, m->id, m->context_window / 1000, m->max_tokens / 1000, m->reasoning ? "yes" : "no");
	}
}

static char *find_session_by_id(const char *dir, const char *id) {
	if (file_exists(id)) return path_resolve(id, G.cwd);
	size_t n;
	char **v = session_list(dir, &n);
	char *r = NULL;
	for (size_t i = 0; i < n && !r; i++)
		if (strstr(path_basename(v[i]), id)) r = xstrdup(v[i]);
	for (size_t i = 0; i < n; i++) free(v[i]);
	free(v);
	if (!r) {
		// search all session dirs
		char *root = path_join(G.agent_dir, "sessions");
		char *cmd = xasprintf("find '%s' -name '*%s*.jsonl' 2>/dev/null | head -1", root, id);
		r = run_capture(cmd, 5);
		free(cmd);
		free(root);
	}
	return r;
}

static char *prompt_stdin(const char *message, const char *url) {
	fprintf(stderr, "\n%s\n\n%s\n\n> ", url, message);
	char buf[4096];
	if (!fgets(buf, sizeof buf, stdin)) return NULL;
	return str_trim(buf);
}

static int auth_command(int argc, char **argv) {
	if (argc < 3) {
		fprintf(stderr, "Usage: cpi auth login anthropic | logout <provider> | set-key <provider> <key>\n");
		return 1;
	}
	config_init(NULL);
	if (!strcmp(argv[2], "login")) {
		if (argc < 4 || strcmp(argv[3], "anthropic")) {
			fprintf(stderr, "cpi supports OAuth login for anthropic; for other providers use `cpi auth set-key <provider> <key>`\n");
			return 1;
		}
		char *err = NULL;
		if (!auth_login_anthropic(prompt_stdin, &err)) {
			fprintf(stderr, "Login failed: %s\n", err);
			return 1;
		}
		printf("Logged in to anthropic.\n");
		return 0;
	}
	if (!strcmp(argv[2], "logout") && argc >= 4) {
		if (!auth_remove(argv[3])) return 1;
		printf("Logged out of %s.\n", argv[3]);
		return 0;
	}
	if (!strcmp(argv[2], "set-key") && argc >= 5) {
		if (!auth_set_api_key(argv[3], argv[4])) return 1;
		printf("Saved API key for %s.\n", argv[3]);
		return 0;
	}
	fprintf(stderr, "Unknown auth command\n");
	return 1;
}

static void bridge_shutdown_at_exit(void) {
	if (!bridge_active()) return;
	if (bridge_starting()) { // never got session_start, nothing to shut down cleanly
		bridge_stop();
		return;
	}
	yyjson_mut_doc *d = yyjson_mut_doc_new(NULL);
	bridge_request("shutdown", d, NULL, NULL);
	yyjson_mut_doc_free(d);
	bridge_stop();
}

static void on_sigint(int s) {
	(void)s;
	if (A.abort_flag) _exit(130);
	A.abort_flag = 1;
}

// bridge init finished (in the background for the TUI): activate extension tools and start the session
static const char *g_tools_cli, *g_exclude;
static bool g_no_tools, g_opened;
static void on_bridge_ready(void) {
	// extension tools join the active set like pi (registered tools activate unless hidden/defaultActive=false)
	for (size_t i = 0; i < NEXT_TOOLS && !g_no_tools; i++) {
		if (EXT_TOOLS[i].hidden || EXT_TOOLS[i].default_inactive) continue;
		if (g_tools_cli && !strchr(g_tools_cli, '+') && !strstr(g_tools_cli, EXT_TOOLS[i].name)) continue;
		if (g_exclude && strstr(g_exclude, EXT_TOOLS[i].name)) continue;
		A.tools = xrealloc(A.tools, sizeof(char *) * (A.ntools + 1));
		A.tools[A.ntools++] = xstrdup(EXT_TOOLS[i].name);
	}
	bridge_sync_state();
	yyjson_mut_val *ev = ev_new("session_start");
	mset_str(DOC, ev, "reason", g_opened ? "resume" : "startup");
	bridge_emit("session_start", ev);
}

int main(int argc, char **argv) {
	signal(SIGPIPE, SIG_IGN);
	if (argc > 1 && !strcmp(argv[1], "auth")) return auth_command(argc, argv);
	const char *provider = NULL, *model_pat = NULL, *api_key = NULL, *mode = "text", *thinking_cli = NULL;
	const char *session_arg = NULL, *session_id = NULL, *fork_arg = NULL, *session_dir = NULL, *name = NULL;
	const char *tools_cli = NULL, *exclude = NULL, *models_scope = NULL;
	bool print = false, cont = false, resume = false, no_session = false, no_tools = false, list = false, no_ext = false;
	const char *ext_paths[32];
	size_t next_paths = 0;
	const char *list_search = NULL;
	int approve = -1;
	res_opts_t ro = {0};
	const char *skills[32], *templates[32];
	char **messages = xmalloc(sizeof(char *) * (size_t)argc), **files = xmalloc(sizeof(char *) * (size_t)argc);
	size_t nmsg = 0, nfiles = 0;
	bool end_opts = false;
#define NEXT() (i + 1 < argc ? argv[++i] : (die("missing value for %s", a), (char *)NULL))
	for (int i = 1; i < argc; i++) {
		const char *a = argv[i];
		if (end_opts || a[0] != '-' || !strcmp(a, "-")) {
			if (a[0] == '@' && !end_opts) files[nfiles++] = (char *)a + 1;
			else messages[nmsg++] = (char *)a;
			continue;
		}
		if (!strcmp(a, "--")) end_opts = true;
		else if (!strcmp(a, "-h") || !strcmp(a, "--help")) {
			usage();
			return 0;
		} else if (!strcmp(a, "-v") || !strcmp(a, "--version")) {
			printf("%s\n", CPI_VERSION);
			return 0;
		} else if (!strcmp(a, "--provider")) provider = NEXT();
		else if (!strcmp(a, "--model")) model_pat = NEXT();
		else if (!strcmp(a, "--api-key")) api_key = NEXT();
		else if (!strcmp(a, "--system-prompt")) ro.system_prompt = NEXT();
		else if (!strcmp(a, "--append-system-prompt")) ro.append_system_prompt = NEXT();
		else if (!strcmp(a, "--mode")) mode = NEXT();
		else if (!strcmp(a, "-p") || !strcmp(a, "--print")) print = true;
		else if (!strcmp(a, "-c") || !strcmp(a, "--continue")) cont = true;
		else if (!strcmp(a, "-r") || !strcmp(a, "--resume")) resume = true;
		else if (!strcmp(a, "--session")) session_arg = NEXT();
		else if (!strcmp(a, "--session-id")) session_id = NEXT();
		else if (!strcmp(a, "--fork")) fork_arg = NEXT();
		else if (!strcmp(a, "--session-dir")) session_dir = NEXT();
		else if (!strcmp(a, "--no-session")) no_session = true;
		else if (!strcmp(a, "-n") || !strcmp(a, "--name")) name = NEXT();
		else if (!strcmp(a, "--models")) models_scope = NEXT();
		else if (!strcmp(a, "-nt") || !strcmp(a, "--no-tools") || !strcmp(a, "-nbt") || !strcmp(a, "--no-builtin-tools")) no_tools = true;
		else if (!strcmp(a, "-t") || !strcmp(a, "--tools")) tools_cli = NEXT();
		else if (!strcmp(a, "-xt") || !strcmp(a, "--exclude-tools")) exclude = NEXT();
		else if (!strcmp(a, "--thinking")) thinking_cli = NEXT();
		else if ((!strcmp(a, "-e") || !strcmp(a, "--extension")) && next_paths < 32) ext_paths[next_paths++] = NEXT();
		else if (!strcmp(a, "-ne") || !strcmp(a, "--no-extensions")) no_ext = true;
		else if (!strcmp(a, "--no-mcp") || !strcmp(a, "--no-themes") ||
		         !strcmp(a, "--verbose") || !strcmp(a, "--offline")) {
		} else if (!strcmp(a, "--skill") && ro.nextra_skills < 32) skills[ro.nextra_skills++] = NEXT();
		else if (!strcmp(a, "-ns") || !strcmp(a, "--no-skills")) ro.no_skills = true;
		else if (!strcmp(a, "--prompt-template") && ro.nextra_templates < 32) templates[ro.nextra_templates++] = NEXT();
		else if (!strcmp(a, "-np") || !strcmp(a, "--no-prompt-templates")) ro.no_templates = true;
		else if (!strcmp(a, "-nc") || !strcmp(a, "--no-context-files")) ro.no_context_files = true;
		else if (!strcmp(a, "--theme") || !strcmp(a, "--use-theme") || !strcmp(a, "--tui-mode") || !strcmp(a, "--export")) (void)NEXT();
		else if (!strcmp(a, "--list-models")) {
			list = true;
			if (i + 1 < argc && argv[i + 1][0] != '-') list_search = argv[++i];
		} else if (!strcmp(a, "-a") || !strcmp(a, "--approve")) approve = 1;
		else if (!strcmp(a, "-na") || !strcmp(a, "--no-approve")) approve = 0;
		else fprintf(stderr, "Warning: unknown option %s\n", a);
	}
	ro.extra_skills = skills;
	ro.extra_templates = templates;
	(void)models_scope;

	DOC = yyjson_mut_doc_new(NULL);
	config_init(NULL);
	bool interactive = !print && strcmp(mode, "json") && strcmp(mode, "rpc") && isatty(0) && isatty(1);
	config_resolve_trust(approve, interactive ? tui_ask_trust : NULL);
	models_load();
	set_cli_api_key(api_key);
	if (list) {
		list_models(list_search);
		return 0;
	}
	resources_load(&ro);

	// session
	char *sdir = session_dir_for_cwd(session_dir);
	char *err = NULL;
	bool opened = false;
	if (session_arg) {
		char *p = find_session_by_id(sdir, session_arg);
		if (!p || !session_open(p, &err)) die("%s", err ? err : "session not found");
		opened = true;
		free(p);
	} else if (fork_arg) {
		char *p = find_session_by_id(sdir, fork_arg);
		if (!p || !session_open(p, &err)) die("%s", err ? err : "session not found");
		session_fork_to_new(SES.leaf);
		free(SES.dir);
		SES.dir = xstrdup(sdir);
		opened = true;
		free(p);
	} else if (cont || resume) {
		char *p = session_most_recent(sdir);
		if (p && session_open(p, &err)) opened = true;
		free(p);
		if (resume && interactive) opened = tui_pick_session(sdir) || opened;
	} else if (session_id) {
		size_t n;
		char **v = session_list(sdir, &n);
		for (size_t i = 0; i < n && !opened; i++)
			if (str_ends(v[i], session_id) || strstr(v[i], session_id)) opened = session_open(v[i], &err);
		for (size_t i = 0; i < n; i++) free(v[i]);
		free(v);
	}
	if (!opened) session_new(sdir, session_id, NULL, !no_session);
	if (no_session) SES.persist = false;

	// model
	char *thinking = NULL;
	model_t *model = NULL;
	if (model_pat) {
		char *suffix = NULL, *merr = NULL;
		model = model_resolve(model_pat, provider, &suffix, &merr);
		if (!model) die("%s", merr);
		thinking = suffix;
	} else if (opened) {
		const char *sp, *sm, *st;
		session_context_settings(&sp, &sm, &st);
		if (sp && sm) model = model_find(sp, sm);
		if (st) thinking = xstrdup(st);
	}
	char *def_thinking = NULL;
	if (!model) model = model_initial(&def_thinking);
	if (!thinking) thinking = def_thinking ? def_thinking : xstrdup(setting_str("defaultThinkingLevel", "medium"));
	if (thinking_cli) {
		free(thinking);
		thinking = xstrdup(thinking_cli);
	}
	if (!model) die("No models available. Set an API key (e.g. ANTHROPIC_API_KEY, OPENROUTER_API_KEY) or run `cpi auth login anthropic`.");
	agent_init(model, thinking);
	resolve_tools(tools_cli, exclude, no_tools);
	g_tools_cli = tools_cli, g_exclude = exclude, g_no_tools = no_tools, g_opened = opened;
	bool tui = interactive && !print;
	if (getenv("CPI_NO_BRIDGE") == NULL && bridge_wanted(ext_paths, next_paths, no_ext) &&
	    bridge_start(ext_paths, next_paths, no_ext, !strcmp(mode, "rpc") ? "rpc" : tui ? "interactive" : "print", on_bridge_ready) && !tui)
		bridge_wait_ready(); // print/json/rpc: nothing to show meanwhile, keep startup order identical to pi
	// record model/thinking at session start like pi
	const char *sp = NULL, *sm = NULL, *st = NULL;
	session_context_settings(&sp, &sm, &st);
	if (!sp || strcmp(sp, model->provider) || !sm || strcmp(sm, model->id)) session_append_model_change(model->provider, model->id);
	if (!st || strcmp(st, A.thinking)) session_append_thinking_change(A.thinking);
	if (name) session_set_name(name);

	// initial message: stdin + @files + first message
	sb_t init = {0};
	yyjson_mut_val *images = NULL;
	if (!isatty(0) && strcmp(mode, "rpc")) {
		char buf[65536];
		ssize_t r;
		while ((r = read(0, buf, sizeof buf)) > 0) sb_putn(&init, buf, (size_t)r);
		if (init.len) print = true;
	}
	for (size_t i = 0; i < nfiles; i++) {
		char *abs = path_resolve(files[i], G.cwd);
		size_t n;
		char *content = read_file(abs, &n);
		if (!content) die("File not found: %s", abs);
		const unsigned char *u = (unsigned char *)content;
		const char *mime = n >= 8 && !memcmp(u, "\x89PNG", 4) ? "image/png" : n >= 3 && u[0] == 0xFF && u[1] == 0xD8 ? "image/jpeg"
		                   : n >= 6 && !memcmp(u, "GIF8", 4) ? "image/gif" : n >= 12 && !memcmp(u + 8, "WEBP", 4) ? "image/webp" : NULL;
		if (mime) {
			if (!images) images = yyjson_mut_arr(DOC);
			yyjson_mut_val *img = yyjson_mut_obj(DOC);
			char *b64 = base64_encode(u, n);
			mset_str(DOC, img, "type", "image");
			mset_str(DOC, img, "data", b64);
			mset_str(DOC, img, "mimeType", mime);
			free(b64);
			yyjson_mut_arr_append(images, img);
			sb_printf(&init, "<file name=\"%s\"></file>\n", abs);
		} else if (!n) sb_printf(&init, "<file name=\"%s\"></file>\n", abs);
		else sb_printf(&init, "<file name=\"%s\">\n%s\n</file>\n", abs, content);
		free(content);
		free(abs);
	}
	size_t first_msg = 0;
	if (nmsg) {
		sb_puts(&init, messages[0]);
		first_msg = 1;
	}

	atexit(bridge_shutdown_at_exit);
	if (!strcmp(mode, "rpc")) return mode_rpc();
	signal(SIGINT, on_sigint);
	if (!interactive || print || !strcmp(mode, "json")) {
		if (!init.len && nmsg <= first_msg) die("No prompt given. Usage: cpi -p \"your prompt\"");
		bool json = !strcmp(mode, "json");
		return mode_print(json, init.s, images, messages + first_msg, nmsg - first_msg);
	}
	return mode_interactive(init.len ? init.s : NULL, images, messages + first_msg, nmsg - first_msg);
}
