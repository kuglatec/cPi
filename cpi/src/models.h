#pragma once
#include "util.h"

typedef struct {
	const char *id, *name, *api, *provider, *base_url;
	bool reasoning, image_input;
	double context_window, max_tokens;
	double cost_input, cost_output, cost_cache_read, cost_cache_write; // USD per million
	yyjson_mut_val *thinking_level_map; // may be NULL
	yyjson_mut_val *compat;             // may be NULL
	yyjson_mut_val *headers;            // may be NULL
	yyjson_mut_val *raw;                // full model object
	bool auth_header;                   // models.json authHeader
} model_t;

typedef struct {
	model_t *v;
	size_t n;
} model_list_t;

extern model_list_t MODELS;

void models_load(void);
model_t *model_find(const char *provider, const char *id);
// resolve --model style reference (provider/id, fuzzy, :thinking). thinking_out set if suffix given.
model_t *model_resolve(const char *text, const char *provider_constraint, char **thinking_out, char **err);
// startup default model given settings; thinking level out
model_t *model_initial(char **thinking_out);
bool provider_has_auth(const char *provider);

// API key for a model's provider (CLI override > auth.json > env > models.json apiKey). Owned.
char *api_key_for(const model_t *m);
void set_cli_api_key(const char *key);
const char *const *env_vars_for_provider(const char *provider);

// compat lookup: model compat value, NULL if unset
yyjson_mut_val *compat_get(const model_t *m, const char *key);
bool compat_bool(const model_t *m, const char *key, bool def);
const char *compat_str(const model_t *m, const char *key, const char *def);
// thinking level map entry: returns 1 if key present (value may be NULL meaning null), 0 if absent
int tlm_get(const model_t *m, const char *level, const char **value);
// valid thinking levels for model
bool model_supports_level(const model_t *m, const char *level);
const char *clamp_thinking_level(const model_t *m, const char *level);
void usage_cost(const model_t *m, yyjson_mut_doc *d, yyjson_mut_val *usage);

bool is_valid_thinking_level(const char *s);
extern const char *THINKING_LEVELS[]; // off minimal low medium high xhigh max, NULL-terminated
