#include "prompt.h"

#include <ctype.h>
#include <dirent.h>
#include <limits.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>

#include "config.h"
#include "llm.h"
#include "tools.h"
#include "bridge.h"

resources_t RES;
yyjson_mut_val *PROMPT_EXTRA_SECTIONS;
char **PROMPT_EXTRA_RULES;
size_t PROMPT_NEXTRA_RULES;

// ---------------------------------------------------------------- frontmatter
// ponytail: minimal YAML (key: value, quoted strings, booleans, block scalars | >). Full YAML if users need it.

static char *unquote(const char *v) {
	size_t n = strlen(v);
	if (n >= 2 && ((v[0] == '"' && v[n - 1] == '"') || (v[0] == '\'' && v[n - 1] == '\''))) return xstrndup(v + 1, n - 2);
	return xstrdup(v);
}

char *parse_frontmatter(const char *text, yyjson_mut_doc *d, yyjson_mut_val **out) {
	*out = yyjson_mut_obj(d);
	if ((unsigned char)text[0] == 0xEF && (unsigned char)text[1] == 0xBB && (unsigned char)text[2] == 0xBF) text += 3;
	char *norm = str_replace_all(text, "\r\n", "\n");
	if (!str_starts(norm, "---")) return norm;
	char *end = strstr(norm + 3, "\n---");
	if (!end) return norm;
	char *fm = xstrndup(norm + 3, (size_t)(end - norm - 3));
	char *body_start = end + 4;
	while (*body_start && *body_start != '\n') body_start++;
	if (*body_start == '\n') body_start++;
	char *body = xstrdup(body_start);
	char *save = NULL;
	char *lines = fm;
	char *key = NULL;
	sb_t block = {0};
	char block_style = 0;
	for (char *line = strtok_r(lines, "\n", &save); line; line = strtok_r(NULL, "\n", &save)) {
		if (block_style && (line[0] == ' ' || line[0] == '\t')) {
			char *t = str_trim(line);
			if (block.len) sb_putc(&block, block_style == '|' ? '\n' : ' ');
			sb_puts(&block, t);
			free(t);
			continue;
		}
		if (block_style && key) {
			mset_str(d, *out, key, block.s ? block.s : "");
			sb_free(&block);
			block_style = 0;
		}
		char *colon = strchr(line, ':');
		if (!colon || line[0] == ' ' || line[0] == '#') continue;
		free(key);
		key = xstrndup(line, (size_t)(colon - line));
		char *v = str_trim(colon + 1);
		if (!strcmp(v, "|") || !strcmp(v, ">") || !strcmp(v, "|-") || !strcmp(v, ">-")) block_style = v[0];
		else if (!strcmp(v, "true") || !strcmp(v, "false")) mset_bool(d, *out, key, !strcmp(v, "true"));
		else if (*v) {
			char *u = unquote(v);
			mset_str(d, *out, key, u);
			free(u);
		}
		free(v);
	}
	if (block_style && key) mset_str(d, *out, key, block.s ? block.s : "");
	sb_free(&block);
	free(key);
	free(fm);
	free(norm);
	return body;
}

// ---------------------------------------------------------------- skills

static bool skill_seen(const char *name, const char *real) {
	for (size_t i = 0; i < RES.nskills; i++) {
		char buf[PATH_MAX];
		if (realpath(RES.skills[i].path, buf) && !strcmp(buf, real)) return true;
		if (!strcmp(RES.skills[i].name, name)) return true;
	}
	return false;
}

static void add_skill_file(const char *path) {
	size_t n;
	char *s = read_file(path, &n);
	if (!s) return;
	yyjson_mut_doc *d = yyjson_mut_doc_new(NULL);
	yyjson_mut_val *fm;
	char *body = parse_frontmatter(s, d, &fm);
	free(body);
	free(s);
	const char *desc = mstr(fm, "description");
	char *dir = path_dirname(path);
	const char *name = mstr(fm, "name");
	char *nm = xstrdup(name ? name : path_basename(dir));
	if (!name && str_ends(path, ".md") && strcmp(path_basename(path), "SKILL.md")) {
		free(nm);
		nm = xstrndup(path_basename(path), strlen(path_basename(path)) - 3);
	}
	char real[PATH_MAX];
	if (!realpath(path, real)) snprintf(real, sizeof real, "%s", path);
	if (desc && *desc && !skill_seen(nm, real)) {
		RES.skills = xrealloc(RES.skills, sizeof(skill_t) * (RES.nskills + 1));
		RES.skills[RES.nskills++] = (skill_t){nm, xstrdup(desc), xstrdup(path), dir,
		                                      yyjson_mut_get_bool(mobj(fm, "disable-model-invocation"))};
	} else {
		free(nm);
		free(dir);
	}
	yyjson_mut_doc_free(d);
}

static int name_cmp(const void *a, const void *b) { return strcmp(*(const char **)a, *(const char **)b); }

static char **list_dir(const char *dir, size_t *n) {
	*n = 0;
	DIR *d = opendir(dir);
	if (!d) return NULL;
	size_t cap = 16;
	char **v = xmalloc(sizeof(char *) * cap);
	struct dirent *e;
	while ((e = readdir(d))) {
		if (!strcmp(e->d_name, ".") || !strcmp(e->d_name, "..")) continue;
		if (*n == cap) v = xrealloc(v, sizeof(char *) * (cap *= 2));
		v[(*n)++] = xstrdup(e->d_name);
	}
	closedir(d);
	qsort(v, *n, sizeof(char *), name_cmp);
	return v;
}

// ponytail: .gitignore rules inside skill dirs are not honored (pi uses the `ignore` package)
static void scan_skills(const char *dir, bool root_files) {
	size_t n;
	char **ents = list_dir(dir, &n);
	if (!ents) return;
	char *sk = path_join(dir, "SKILL.md");
	if (file_exists(sk) && !is_dir(sk)) {
		add_skill_file(sk);
		free(sk);
		goto out;
	}
	free(sk);
	for (size_t i = 0; i < n; i++) {
		if (ents[i][0] == '.' || !strcmp(ents[i], "node_modules")) continue;
		char *p = path_join(dir, ents[i]);
		if (is_dir(p)) scan_skills(p, false);
		else if (root_files && str_ends(ents[i], ".md")) add_skill_file(p);
		free(p);
	}
out:
	for (size_t i = 0; i < n; i++) free(ents[i]);
	free(ents);
}

static void load_skill_path(const char *p) {
	if (is_dir(p)) scan_skills(p, true);
	else if (file_exists(p)) add_skill_file(p);
}

// ---------------------------------------------------------------- templates

static void add_template(const char *path) {
	size_t n;
	char *s = read_file(path, &n);
	if (!s) return;
	yyjson_mut_doc *d = yyjson_mut_doc_new(NULL);
	yyjson_mut_val *fm;
	char *body = parse_frontmatter(s, d, &fm);
	free(s);
	const char *base = path_basename(path);
	char *name = xstrndup(base, strlen(base) - 3);
	for (size_t i = 0; i < RES.ntemplates; i++)
		if (!strcmp(RES.templates[i].name, name)) {
			free(name);
			free(body);
			yyjson_mut_doc_free(d);
			return;
		}
	const char *desc = mstr(fm, "description");
	char *dsc;
	if (desc) dsc = xstrdup(desc);
	else {
		// first non-empty line, cut to 60 chars
		const char *p = body;
		while (*p == '\n' || *p == ' ') p++;
		const char *e = strchr(p, '\n');
		size_t l = e ? (size_t)(e - p) : strlen(p);
		dsc = l > 60 ? xasprintf("%.*s...", 60, p) : xstrndup(p, l);
	}
	RES.templates = xrealloc(RES.templates, sizeof(template_t) * (RES.ntemplates + 1));
	RES.templates[RES.ntemplates++] = (template_t){name, dsc, mstr(fm, "argument-hint") ? xstrdup(mstr(fm, "argument-hint")) : NULL, xstrdup(path), body};
	yyjson_mut_doc_free(d);
}

static void load_template_path(const char *p) {
	if (is_dir(p)) {
		size_t n;
		char **ents = list_dir(p, &n);
		for (size_t i = 0; i < n; i++) {
			char *f = path_join(p, ents[i]);
			if (str_ends(ents[i], ".md") && !is_dir(f)) add_template(f);
			free(f);
			free(ents[i]);
		}
		free(ents);
	} else if (str_ends(p, ".md") && file_exists(p)) add_template(p);
}

// ---------------------------------------------------------------- context files

static ctxfile_t *ctx_from_dir(const char *dir) {
	static const char *cands[] = {"AGENTS.override.md", "AGENTS.md", "AGENTS.MD", "CLAUDE.md", "CLAUDE.MD", NULL};
	for (int i = 0; cands[i]; i++) {
		char *p = path_join(dir, cands[i]);
		struct stat st;
		if (stat(p, &st) == 0 && S_ISREG(st.st_mode)) {
			size_t n;
			char *c = read_file(p, &n);
			if (c) {
				ctxfile_t *f = xmalloc(sizeof *f);
				f->path = p;
				if ((unsigned char)c[0] == 0xEF && (unsigned char)c[1] == 0xBB && (unsigned char)c[2] == 0xBF) {
					f->content = xstrdup(c + 3);
					free(c);
				} else f->content = c;
				return f;
			}
		}
		free(p);
	}
	return NULL;
}

static void add_ctx(ctxfile_t *f) {
	for (size_t i = 0; i < RES.nctx; i++)
		if (!strcmp(RES.ctx[i].path, f->path)) return;
	RES.ctx = xrealloc(RES.ctx, sizeof(ctxfile_t) * (RES.nctx + 1));
	RES.ctx[RES.nctx++] = *f;
}

static void load_context_files(void) {
	ctxfile_t *g = ctx_from_dir(G.agent_dir);
	if (g) add_ctx(g);
	// ancestors, outermost first
	size_t cap = 16, n = 0;
	ctxfile_t **anc = xmalloc(sizeof(ctxfile_t *) * cap);
	char *cur = xstrdup(G.cwd);
	for (;;) {
		ctxfile_t *f = ctx_from_dir(cur);
		if (f) {
			if (n == cap) anc = xrealloc(anc, sizeof(ctxfile_t *) * (cap *= 2));
			anc[n++] = f;
		}
		if (!strcmp(cur, "/")) break;
		char *p = path_dirname(cur);
		free(cur);
		cur = p;
	}
	free(cur);
	// ponytail: git worktree shadowing (worktree copy hides main-repo copy) not implemented
	for (size_t i = n; i > 0; i--) add_ctx(anc[i - 1]);
	free(anc);
}

static void load_resource_list(const char *key, void (*fn)(const char *)) {
	yyjson_mut_val *arr = setting(key), *v;
	size_t i, n;
	yyjson_mut_arr_foreach(arr, i, n, v) {
		const char *s = yyjson_mut_get_str(v);
		if (!s || s[0] == '!' || s[0] == '-') continue;
		if (s[0] == '+') s++;
		char *p = path_resolve(s, G.agent_dir);
		fn(p);
		free(p);
	}
}

void resources_load(res_opts_t *o) {
	memset(&RES, 0, sizeof RES);
	if (!o->no_skills) {
		char *p = path_join(G.agent_dir, "skills");
		scan_skills(p, true);
		free(p);
		if (G.trusted) {
			p = path_join(G.cwd, ".pi/skills");
			scan_skills(p, true);
			free(p);
		}
		char *home = path_join(getenv("HOME") ? getenv("HOME") : "/", ".agents/skills");
		scan_skills(home, true);
		if (G.trusted) {
			char *cur = xstrdup(G.cwd);
			for (;;) {
				char *s = path_join(cur, ".agents/skills");
				if (strcmp(s, home)) scan_skills(s, true);
				free(s);
				char *git = path_join(cur, ".git");
				bool root = file_exists(git);
				free(git);
				if (root || !strcmp(cur, "/")) break;
				char *par = path_dirname(cur);
				free(cur);
				cur = par;
			}
			free(cur);
		}
		free(home);
		load_resource_list("skills", load_skill_path);
	}
	for (size_t i = 0; i < o->nextra_skills; i++) {
		char *p = path_resolve(o->extra_skills[i], G.cwd);
		load_skill_path(p);
		free(p);
	}
	if (!o->no_templates) {
		char *p = path_join(G.agent_dir, "prompts");
		load_template_path(p);
		free(p);
		if (G.trusted) {
			p = path_join(G.cwd, ".pi/prompts");
			load_template_path(p);
			free(p);
		}
		load_resource_list("prompts", load_template_path);
	}
	for (size_t i = 0; i < o->nextra_templates; i++) {
		char *p = path_resolve(o->extra_templates[i], G.cwd);
		load_template_path(p);
		free(p);
	}
	if (!o->no_context_files) load_context_files();
	// SYSTEM.md / APPEND_SYSTEM.md: trusted project file wins over agent dir
	const char *names[2] = {"SYSTEM.md", "APPEND_SYSTEM.md"};
	char **dst[2] = {&RES.system_md, &RES.append_md};
	for (int k = 0; k < 2; k++) {
		char *pp = xasprintf("%s/.pi/%s", G.cwd, names[k]);
		char *gp = path_join(G.agent_dir, names[k]);
		char *c = G.trusted ? read_file(pp, NULL) : NULL;
		if (!c) c = read_file(gp, NULL);
		*dst[k] = c;
		free(pp);
		free(gp);
	}
	if (o->system_prompt) {
		free(RES.system_md);
		RES.system_md = file_exists(o->system_prompt) ? read_file(o->system_prompt, NULL) : xstrdup(o->system_prompt);
	}
	if (o->append_system_prompt) {
		char *a = file_exists(o->append_system_prompt) ? read_file(o->append_system_prompt, NULL) : xstrdup(o->append_system_prompt);
		if (RES.append_md) {
			char *j = xasprintf("%s\n\n%s", RES.append_md, a);
			free(RES.append_md);
			free(a);
			RES.append_md = j;
		} else RES.append_md = a;
	}
}

// ---------------------------------------------------------------- system prompt

static void xml_escape(sb_t *b, const char *s) {
	for (; *s; s++) {
		switch (*s) {
		case '&': sb_puts(b, "&amp;"); break;
		case '<': sb_puts(b, "&lt;"); break;
		case '>': sb_puts(b, "&gt;"); break;
		case '"': sb_puts(b, "&quot;"); break;
		case '\'': sb_puts(b, "&apos;"); break;
		default: sb_putc(b, *s);
		}
	}
}

static bool has_tool(const char **tools, size_t n, const char *name) {
	for (size_t i = 0; i < n; i++)
		if (!strcmp(tools[i], name)) return true;
	return false;
}

typedef struct {
	char **v;
	size_t n;
} strset;
static void add_rule(strset *s, const char *r) {
	char *t = str_trim(r);
	if (!*t) {
		free(t);
		return;
	}
	for (size_t i = 0; i < s->n; i++)
		if (!strcmp(s->v[i], t)) {
			free(t);
			return;
		}
	s->v = xrealloc(s->v, sizeof(char *) * (s->n + 1));
	s->v[s->n++] = t;
}

yyjson_mut_val *build_system_sections(const char **tools, size_t ntools) {
	yyjson_mut_val *secs = yyjson_mut_obj(DOC);
	sb_t b = {0};
	if (RES.system_md && *RES.system_md) {
		mset_str(DOC, secs, "preamble", RES.system_md);
	} else {
		mset_str(DOC, secs, "preamble",
		         "You are a coding assistant running inside pi, a coding agent harness. Help users inspect files, run commands, and modify code.");
		size_t shown = 0;
		for (size_t i = 0; i < ntools; i++) {
			const tool_def_t *t = tool_find(tools[i]);
			const ext_tool_t *et = t ? NULL : ext_tool_find(tools[i]);
			const char *snip = t ? t->snippet : et ? et->snippet : NULL;
			if (!snip) continue;
			if (shown++) sb_putc(&b, '\n');
			sb_printf(&b, "- %s: %s", tools[i], snip);
		}
		if (!shown) sb_puts(&b, "(none)");
		sb_puts(&b, "\n\nAdditional tools may be available.");
		char *tsec = xasprintf("<tools>\n%s\n</tools>", b.s);
		mset_str(DOC, secs, "tools", tsec);
		free(tsec);
		sb_free(&b);
		strset rules = {0};
		bool bash = has_tool(tools, ntools, "bash");
		if (bash && !has_tool(tools, ntools, "grep") && !has_tool(tools, ntools, "find") && !has_tool(tools, ntools, "ls"))
			add_rule(&rules, "Use bash for file operations like ls, rg, find");
		for (size_t i = 0; i < ntools; i++) {
			const tool_def_t *t = tool_find(tools[i]);
			for (int g = 0; t && g < 4 && t->guidelines[g]; g++) add_rule(&rules, t->guidelines[g]);
			const ext_tool_t *et = t ? NULL : ext_tool_find(tools[i]);
			for (size_t g = 0; et && g < et->nguidelines; g++) add_rule(&rules, et->guidelines[g]);
		}
		for (size_t g = 0; g < PROMPT_NEXTRA_RULES; g++) add_rule(&rules, PROMPT_EXTRA_RULES[g]);
		add_rule(&rules, "Be concise in your responses");
		add_rule(&rules, "Show file paths clearly when working with files");
		sb_puts(&b, "<rules>\n");
		for (size_t i = 0; i < rules.n; i++) {
			sb_printf(&b, "%s- %s", i ? "\n" : "", rules.v[i]);
			free(rules.v[i]);
		}
		free(rules.v);
		sb_puts(&b, "\n</rules>");
		mset_str(DOC, secs, "rules", b.s);
		sb_free(&b);
		char *readme = path_join(G.package_dir, "README.md"), *docs = path_join(G.package_dir, "docs"), *ex = path_join(G.package_dir, "examples");
		sb_printf(&b,
		          "<docs>\nPi documentation (read only when the user asks about the harness itself, its SDK, extensions, themes, skills, or TUI):\n"
		          "- Main documentation: %s\n- Additional docs: %s\n- Examples: %s (extensions, custom tools, SDK)\n"
		          "- When reading pi docs or examples, resolve docs/... under Additional docs and examples/... under Examples, not the current working directory\n"
		          "- When asked about: extensions (docs/extensions.md, examples/extensions/), themes (docs/themes.md), skills (docs/skills.md), prompt templates "
		          "(docs/prompt-templates.md), TUI components (docs/tui.md), keybindings (docs/keybindings.md), SDK integrations (docs/sdk.md), custom providers "
		          "(docs/custom-provider.md), adding models (docs/models.md), packages (docs/packages.md), environment variables (docs/environment-variables.md), "
		          "MCP servers (docs/mcp.md), codemode scripts and non-LLM models such as classifiers and image models (docs/codemode.md)\n"
		          "- Before implementing harness changes, read the relevant docs and examples in full, following related cross-references.\n</docs>",
		          readme, docs, ex);
		mset_str(DOC, secs, "docs", b.s);
		sb_free(&b);
		free(readme);
		free(docs);
		free(ex);
	}
	if (RES.append_md && *RES.append_md) {
		char *a = xasprintf("<addendum>\n%s\n</addendum>", RES.append_md);
		mset_str(DOC, secs, "addendum", a);
		free(a);
	}
	if (RES.nctx) {
		sb_puts(&b, "<project_context>\nProject-specific instructions and guidelines:");
		for (size_t i = 0; i < RES.nctx; i++)
			sb_printf(&b, "\n\n<project_instructions path=\"%s\">\n%s\n</project_instructions>", RES.ctx[i].path, RES.ctx[i].content);
		sb_puts(&b, "\n</project_context>");
		mset_str(DOC, secs, "project_context", b.s);
		sb_free(&b);
	}
	const char *reader = has_tool(tools, ntools, "read") ? "read" : has_tool(tools, ntools, "bash") ? "bash" : NULL;
	size_t visible = 0;
	for (size_t i = 0; i < RES.nskills; i++) visible += !RES.skills[i].disable_model_invocation;
	if (reader && visible) {
		sb_puts(&b, "<skills>\nThe following skills provide specialized instructions for specific tasks.\n");
		sb_puts(&b, !strcmp(reader, "read") ? "Use the read tool to load a skill's file when the task matches its description."
		                                    : "Use bash to load a skill's file when the task matches its description.");
		sb_puts(&b, "\nResolve relative paths against the skill's directory (parent of SKILL.md). Use absolute paths in tool calls.\n\n<available_skills>");
		for (size_t i = 0; i < RES.nskills; i++) {
			if (RES.skills[i].disable_model_invocation) continue;
			sb_puts(&b, "\n  <skill>\n    <name>");
			xml_escape(&b, RES.skills[i].name);
			sb_puts(&b, "</name>\n    <description>");
			xml_escape(&b, RES.skills[i].description);
			sb_puts(&b, "</description>\n    <location>");
			xml_escape(&b, RES.skills[i].path);
			sb_puts(&b, "</location>\n  </skill>");
		}
		sb_puts(&b, "\n</available_skills>\n</skills>");
		mset_str(DOC, secs, "skills", b.s);
		sb_free(&b);
	}
	char *c = xasprintf("<cwd>\n%s\n</cwd>", G.cwd);
	mset_str(DOC, secs, "cwd", c);
	free(c);
	if (PROMPT_EXTRA_SECTIONS) {
		size_t i, n;
		yyjson_mut_val *k, *v;
		yyjson_mut_obj_foreach(PROMPT_EXTRA_SECTIONS, i, n, k, v) {
			const char *name = yyjson_mut_get_str(k), *text = yyjson_mut_get_str(v);
			if (!text || !*text || !strcmp(name, "preamble")) continue;
			char *t = xasprintf("<%s>\n%s\n</%s>", name, text, name);
			mset_str(DOC, secs, name, t);
			free(t);
		}
	}
	return secs;
}

char *render_system_prompt(yyjson_mut_val *sections) {
	sb_t b = {0};
	size_t i, n;
	yyjson_mut_val *k, *v;
	yyjson_mut_obj_foreach(sections, i, n, k, v) {
		const char *s = yyjson_mut_get_str(v);
		if (!s || !*s) continue;
		if (b.len) sb_puts(&b, "\n\n");
		sb_puts(&b, s);
	}
	return sb_take(&b);
}

// ---------------------------------------------------------------- input expansion

char **parse_command_args(const char *s, size_t *n) {
	char **v = NULL;
	*n = 0;
	sb_t cur = {0};
	bool has = false;
	char q = 0;
	size_t qstart = 0, len = strlen(s);
	for (size_t i = 0; i < len; i++) {
		char c = s[i];
		if (q) {
			if (c == '\\' && s[i + 1] == q) {
				sb_putc(&cur, q);
				i++;
			} else if (c == q) q = 0;
			else sb_putc(&cur, c);
		} else if ((c == '"' || c == '\'') && !has) {
			q = c;
			qstart = i;
			has = true;
		} else if (isspace((unsigned char)c)) {
			if (has) {
				v = xrealloc(v, sizeof(char *) * (*n + 1));
				v[(*n)++] = sb_take(&cur);
				has = false;
			}
		} else {
			sb_putc(&cur, c);
			has = true;
		}
		if (q && i == len - 1) {
			// unterminated quote: treat the quote char literally and rescan
			q = 0;
			sb_free(&cur);
			sb_putc(&cur, s[qstart]);
			i = qstart;
		}
	}
	if (has) {
		v = xrealloc(v, sizeof(char *) * (*n + 1));
		v[(*n)++] = sb_take(&cur);
	}
	sb_free(&cur);
	return v;
}

static char *join_args(char **a, size_t from, size_t to) {
	sb_t b = {0};
	for (size_t i = from; i < to; i++) {
		if (i > from) sb_putc(&b, ' ');
		sb_puts(&b, a[i]);
	}
	return sb_take(&b);
}

char *substitute_args(const char *c, char **args, size_t n) {
	sb_t b = {0};
	char *all = join_args(args, 0, n);
	while (*c) {
		if (*c != '$') {
			sb_putc(&b, *c++);
			continue;
		}
		const char *p = c + 1;
		if (*p == '{') {
			const char *q = p + 1;
			const char *close = strchr(q, '}');
			if (close) {
				// ${N:-def} ${ARGUMENTS:-def} ${@:-def}
				const char *dash = strstr(q, ":-");
				if (dash && dash < close) {
					char *target = xstrndup(q, (size_t)(dash - q));
					bool valid = !strcmp(target, "@") || !strcmp(target, "ARGUMENTS");
					bool num = *target != 0;
					for (char *t = target; *t; t++)
						if (!isdigit((unsigned char)*t)) num = false;
					if (valid || num) {
						const char *val = valid ? all : ((size_t)atoi(target) >= 1 && (size_t)atoi(target) <= n ? args[atoi(target) - 1] : NULL);
						if (val && *val) sb_puts(&b, val);
						else sb_putn(&b, dash + 2, (size_t)(close - dash - 2));
						free(target);
						c = close + 1;
						continue;
					}
					free(target);
				}
				// ${@:N} ${@:N:L}
				if (q[0] == '@' && q[1] == ':' && isdigit((unsigned char)q[2])) {
					char *endp;
					long start = strtol(q + 2, &endp, 10) - 1;
					long length = -1;
					if (*endp == ':' && isdigit((unsigned char)endp[1])) length = strtol(endp + 1, &endp, 10);
					if (endp == close) {
						if (start < 0) start = 0;
						size_t s0 = (size_t)start > n ? n : (size_t)start;
						size_t e0 = length >= 0 ? (s0 + (size_t)length > n ? n : s0 + (size_t)length) : n;
						char *j = join_args(args, s0, e0);
						sb_puts(&b, j);
						free(j);
						c = close + 1;
						continue;
					}
				}
			}
		} else if (str_starts(p, "ARGUMENTS")) {
			sb_puts(&b, all);
			c = p + 9;
			continue;
		} else if (*p == '@') {
			sb_puts(&b, all);
			c = p + 1;
			continue;
		} else if (isdigit((unsigned char)*p)) {
			char *endp;
			long idx = strtol(p, &endp, 10) - 1;
			if (idx >= 0 && (size_t)idx < n) sb_puts(&b, args[idx]);
			c = endp;
			continue;
		}
		sb_putc(&b, *c++);
	}
	free(all);
	return sb_take(&b);
}

char *expand_input(const char *text) {
	if (str_starts(text, "/skill:")) {
		const char *sp = strchr(text, ' ');
		char *name = sp ? xstrndup(text + 7, (size_t)(sp - text - 7)) : xstrdup(text + 7);
		char *args = sp ? str_trim(sp + 1) : xstrdup("");
		for (size_t i = 0; i < RES.nskills; i++) {
			if (strcmp(RES.skills[i].name, name)) continue;
			char *content = read_file(RES.skills[i].path, NULL);
			if (!content) break;
			yyjson_mut_doc *d = yyjson_mut_doc_new(NULL);
			yyjson_mut_val *fm;
			char *body = parse_frontmatter(content, d, &fm);
			char *tb = str_trim(body);
			char *blk = xasprintf("<skill name=\"%s\" location=\"%s\">\nReferences are relative to %s.\n\n%s\n</skill>", RES.skills[i].name,
			                      RES.skills[i].path, RES.skills[i].base_dir, tb);
			char *out = *args ? xasprintf("%s\n\n%s", blk, args) : xstrdup(blk);
			free(blk);
			free(tb);
			free(body);
			free(content);
			yyjson_mut_doc_free(d);
			free(name);
			free(args);
			return out;
		}
		free(name);
		free(args);
		return xstrdup(text);
	}
	if (text[0] == '/') {
		const char *sp = text + 1;
		while (*sp && !isspace((unsigned char)*sp)) sp++;
		char *name = xstrndup(text + 1, (size_t)(sp - text - 1));
		for (size_t i = 0; i < RES.ntemplates; i++) {
			if (strcmp(RES.templates[i].name, name)) continue;
			size_t n;
			char **args = parse_command_args(*sp ? sp + 1 : "", &n);
			char *out = substitute_args(RES.templates[i].body, args, n);
			for (size_t k = 0; k < n; k++) free(args[k]);
			free(args);
			free(name);
			return out;
		}
		free(name);
	}
	return xstrdup(text);
}
