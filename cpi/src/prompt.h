#pragma once
#include "util.h"

typedef struct {
	char *name, *description, *path, *base_dir;
	bool disable_model_invocation;
} skill_t;

typedef struct {
	char *name, *description, *argument_hint, *path, *body;
} template_t;

typedef struct {
	char *path, *content;
} ctxfile_t;

typedef struct {
	skill_t *skills;
	size_t nskills;
	template_t *templates;
	size_t ntemplates;
	ctxfile_t *ctx;
	size_t nctx;
	char *system_md, *append_md; // custom SYSTEM.md / APPEND_SYSTEM.md content
} resources_t;

extern resources_t RES;

typedef struct {
	bool no_skills, no_templates, no_context_files;
	const char **extra_skills; // --skill paths
	size_t nextra_skills;
	const char **extra_templates;
	size_t nextra_templates;
	const char *system_prompt, *append_system_prompt; // CLI
} res_opts_t;

void resources_load(res_opts_t *o);

// set by the agent from extension before_agent_start results
extern yyjson_mut_val *PROMPT_EXTRA_SECTIONS; // obj name -> text
extern char **PROMPT_EXTRA_RULES;
extern size_t PROMPT_NEXTRA_RULES;

// Build system prompt sections (ordered object: preamble, tools, rules, docs, addendum, project_context, skills, cwd)
yyjson_mut_val *build_system_sections(const char **tools, size_t ntools);
char *render_system_prompt(yyjson_mut_val *sections);

// frontmatter: returns body (owned); fills a tiny key->value doc
char *parse_frontmatter(const char *text, yyjson_mut_doc *d, yyjson_mut_val **out);

// input expansion: /skill:name, /template. Returns owned text (copy if nothing matched).
char *expand_input(const char *text);
char **parse_command_args(const char *s, size_t *n);
char *substitute_args(const char *content, char **args, size_t n);
