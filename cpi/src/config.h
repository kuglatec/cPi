#pragma once
#include "util.h"

extern const char *CPI_VERSION;

typedef struct {
	char *agent_dir;   // ~/.pi/agent or $PI_CODING_AGENT_DIR
	char *cwd;         // resolved working directory
	char *package_dir; // pi package dir (docs/README/examples)
	bool trusted;      // project trust resolved
	yyjson_mut_doc *settings_doc;
	yyjson_mut_val *settings; // merged settings
} config_t;

extern config_t G;

void config_init(const char *cwd);
// Resolve project trust; approve: 1 = --approve, 0 = --no-approve, -1 = unset. interactive: may ask.
void config_resolve_trust(int approve, bool (*ask)(const char *cwd));
void config_load_settings(void);

yyjson_mut_val *setting(const char *dotted);
const char *setting_str(const char *dotted, const char *def);
bool setting_bool(const char *dotted, bool def);
double setting_num(const char *dotted, double def);
// write a value into the global (agent dir) settings.json (locked read-modify-write)
void settings_set_global_str(const char *key, const char *value);

bool has_trust_requiring_project_resources(const char *cwd);
int trust_get(const char *cwd); // 1 trusted, 0 untrusted, -1 unknown
void trust_set(const char *path, bool trusted);

// proper-lockfile compatible lock on <path>.lock
bool file_lock(const char *path);
bool file_lock_ex(const char *path, int stale_ms, int wait_ms, int retry_ms);
void file_unlock(const char *path);

// $VAR / ${VAR} / !command / $$ / $! semantics from resolve-config-value.ts
char *resolve_config_value(const char *config);
// run shell command, capture trimmed stdout; NULL on failure
char *run_capture(const char *cmd, int timeout_sec);

char *shell_path(void);
