#include "models.h"

#include <stdlib.h>
#include <string.h>
#include <strings.h>

#include "auth.h"
#include "config.h"

model_list_t MODELS;
static yyjson_mut_doc *MD; // owns all model JSON
static yyjson_mut_val *g_custom_providers; // models.json providers object
static char *g_cli_api_key;

const char *THINKING_LEVELS[] = {"off", "minimal", "low", "medium", "high", "xhigh", "max", NULL};

bool is_valid_thinking_level(const char *s) {
	for (int i = 0; THINKING_LEVELS[i]; i++)
		if (!strcmp(s, THINKING_LEVELS[i])) return true;
	return false;
}

// embedded catalog (generated: catalog.c)
extern const char *CATALOG_JSON;

static yyjson_mut_val *parse_into(const char *s, size_t n) {
	yyjson_doc *d = yyjson_read(s, n, YYJSON_READ_ALLOW_COMMENTS | YYJSON_READ_ALLOW_TRAILING_COMMAS);
	if (!d) return NULL;
	yyjson_mut_val *v = yyjson_val_mut_copy(MD, yyjson_doc_get_root(d));
	yyjson_doc_free(d);
	return v;
}

// providers: map provider -> mut array of model objects
static yyjson_mut_val *g_catalog;

static yyjson_mut_val *provider_models(const char *provider, bool create) {
	yyjson_mut_val *arr = yyjson_mut_obj_get(g_catalog, provider);
	if (!arr && create) {
		arr = yyjson_mut_arr(MD);
		yyjson_mut_obj_add(g_catalog, yyjson_mut_strcpy(MD, provider), arr);
	}
	return arr;
}

static void upsert_model(yyjson_mut_val *arr, yyjson_mut_val *model) {
	const char *id = mstr(model, "id");
	size_t i, n;
	yyjson_mut_val *v;
	yyjson_mut_arr_foreach(arr, i, n, v) {
		if (id && mstr(v, "id") && !strcmp(mstr(v, "id"), id)) {
			yyjson_mut_arr_replace(arr, i, model);
			return;
		}
	}
	yyjson_mut_arr_append(arr, model);
}

static void merge_obj(yyjson_mut_val *dst, yyjson_mut_val *src) {
	size_t i, n;
	yyjson_mut_val *k, *v;
	yyjson_mut_obj_foreach(src, i, n, k, v) {
		const char *key = yyjson_mut_get_str(k);
		yyjson_mut_val *cur = yyjson_mut_obj_get(dst, key);
		if (yyjson_mut_is_obj(cur) && yyjson_mut_is_obj(v)) merge_obj(cur, v);
		else mset_val(MD, dst, key, yyjson_mut_val_mut_copy(MD, v));
	}
}

static void load_store(void) {
	char *path = path_join(G.agent_dir, "models-store.json");
	size_t n;
	char *s = read_file(path, &n);
	free(path);
	if (!s) return;
	yyjson_mut_val *store = parse_into(s, n);
	free(s);
	if (!yyjson_mut_is_obj(store)) return;
	size_t i, cnt;
	yyjson_mut_val *k, *v;
	yyjson_mut_obj_foreach(store, i, cnt, k, v) {
		yyjson_mut_val *models = mobj(v, "models");
		if (!yyjson_mut_is_arr(models)) continue;
		const char *prov = yyjson_mut_get_str(k);
		yyjson_mut_val *arr = provider_models(prov, true);
		size_t j, m;
		yyjson_mut_val *model;
		yyjson_mut_arr_foreach(models, j, m, model) {
			const char *type = mstr(model, "type");
			if (type && strcmp(type, "chat")) continue;
			upsert_model(arr, yyjson_mut_val_mut_copy(MD, model));
		}
	}
}

static void apply_models_json(void) {
	char *path = path_join(G.agent_dir, "models.json");
	size_t n;
	char *s = read_file(path, &n);
	free(path);
	if (!s) return;
	yyjson_mut_val *root = parse_into(s, n);
	free(s);
	g_custom_providers = root ? mobj(root, "providers") : NULL;
	if (!yyjson_mut_is_obj(g_custom_providers)) {
		g_custom_providers = NULL;
		return;
	}
	size_t i, cnt;
	yyjson_mut_val *k, *pv;
	yyjson_mut_obj_foreach(g_custom_providers, i, cnt, k, pv) {
		const char *prov = yyjson_mut_get_str(k);
		yyjson_mut_val *arr = provider_models(prov, true);
		const char *base = mstr(pv, "baseUrl");
		const char *api = mstr(pv, "api");
		yyjson_mut_val *headers = mobj(pv, "headers"), *compat = mobj(pv, "compat");
		// provider-level fields apply to existing (built-in) models too
		size_t j, m;
		yyjson_mut_val *model;
		yyjson_mut_arr_foreach(arr, j, m, model) {
			if (base) mset_str(MD, model, "baseUrl", base);
			if (api && !mstr(model, "api")) mset_str(MD, model, "api", api);
		}
		yyjson_mut_val *models = mobj(pv, "models");
		yyjson_mut_arr_foreach(models, j, m, model) {
			yyjson_mut_val *c = yyjson_mut_val_mut_copy(MD, model);
			mset_str(MD, c, "provider", prov);
			if (!mstr(c, "api") && api) mset_str(MD, c, "api", api);
			if (!mstr(c, "baseUrl") && base) mset_str(MD, c, "baseUrl", base);
			if (!mstr(c, "name")) mset_str(MD, c, "name", mstr(c, "id"));
			if (!mobj(c, "contextWindow")) mset_int(MD, c, "contextWindow", 128000);
			if (!mobj(c, "maxTokens")) mset_int(MD, c, "maxTokens", 16384);
			if (!mobj(c, "reasoning")) mset_bool(MD, c, "reasoning", false);
			if (!mobj(c, "input")) {
				yyjson_mut_val *in = yyjson_mut_arr(MD);
				yyjson_mut_arr_add_str(MD, in, "text");
				mset_val(MD, c, "input", in);
			}
			if (!mobj(c, "cost")) {
				yyjson_mut_val *cost = yyjson_mut_obj(MD);
				mset_int(MD, cost, "input", 0), mset_int(MD, cost, "output", 0), mset_int(MD, cost, "cacheRead", 0), mset_int(MD, cost, "cacheWrite", 0);
				mset_val(MD, c, "cost", cost);
			}
			upsert_model(arr, c);
		}
		yyjson_mut_arr_foreach(arr, j, m, model) {
			if (headers) {
				yyjson_mut_val *h = mobj(model, "headers");
				yyjson_mut_val *merged = yyjson_mut_val_mut_copy(MD, headers);
				if (h) merge_obj(merged, h);
				mset_val(MD, model, "headers", merged);
			}
			if (compat) {
				yyjson_mut_val *c = mobj(model, "compat");
				yyjson_mut_val *merged = yyjson_mut_val_mut_copy(MD, compat);
				if (c) merge_obj(merged, c);
				mset_val(MD, model, "compat", merged);
			}
			if (yyjson_mut_get_bool(mobj(pv, "authHeader"))) mset_bool(MD, model, "__authHeader", true);
		}
		yyjson_mut_val *ov = mobj(pv, "modelOverrides");
		if (yyjson_mut_is_obj(ov)) {
			size_t a, b;
			yyjson_mut_val *ok, *ovv;
			yyjson_mut_obj_foreach(ov, a, b, ok, ovv) {
				yyjson_mut_arr_foreach(arr, j, m, model) {
					if (mstr(model, "id") && !strcmp(mstr(model, "id"), yyjson_mut_get_str(ok))) merge_obj(model, ovv);
				}
			}
		}
	}
}

static double num(yyjson_mut_val *o, const char *k, double def) {
	yyjson_mut_val *v = mobj(o, k);
	return yyjson_mut_is_num(v) ? yyjson_mut_get_num(v) : def;
}

void models_load(void) {
	MD = yyjson_mut_doc_new(NULL);
	g_catalog = parse_into(CATALOG_JSON, strlen(CATALOG_JSON));
	if (!yyjson_mut_is_obj(g_catalog)) g_catalog = yyjson_mut_obj(MD);
	load_store();
	apply_models_json();
	size_t cap = 64;
	MODELS.v = xmalloc(sizeof(model_t) * cap);
	size_t i, n;
	yyjson_mut_val *k, *arr;
	yyjson_mut_obj_foreach(g_catalog, i, n, k, arr) {
		size_t j, m;
		yyjson_mut_val *mv;
		yyjson_mut_arr_foreach(arr, j, m, mv) {
			if (!mstr(mv, "id") || !mstr(mv, "api") || !mstr(mv, "baseUrl")) continue;
			if (MODELS.n == cap) MODELS.v = xrealloc(MODELS.v, sizeof(model_t) * (cap *= 2));
			model_t *md = &MODELS.v[MODELS.n++];
			memset(md, 0, sizeof *md);
			md->raw = mv;
			md->id = mstr(mv, "id");
			md->name = mstr(mv, "name") ? mstr(mv, "name") : md->id;
			md->api = mstr(mv, "api");
			md->provider = mstr(mv, "provider") ? mstr(mv, "provider") : yyjson_mut_get_str(k);
			md->base_url = mstr(mv, "baseUrl");
			md->reasoning = yyjson_mut_get_bool(mobj(mv, "reasoning"));
			yyjson_mut_val *in = mobj(mv, "input"), *x;
			size_t a, b;
			yyjson_mut_arr_foreach(in, a, b, x) if (yyjson_mut_equals_str(x, "image")) md->image_input = true;
			md->context_window = num(mv, "contextWindow", 128000);
			md->max_tokens = num(mv, "maxTokens", 16384);
			yyjson_mut_val *cost = mobj(mv, "cost");
			md->cost_input = num(cost, "input", 0);
			md->cost_output = num(cost, "output", 0);
			md->cost_cache_read = num(cost, "cacheRead", 0);
			md->cost_cache_write = num(cost, "cacheWrite", 0);
			md->thinking_level_map = mobj(mv, "thinkingLevelMap");
			md->compat = mobj(mv, "compat");
			md->headers = mobj(mv, "headers");
			md->auth_header = yyjson_mut_get_bool(mobj(mv, "__authHeader"));
		}
	}
}

model_t *model_find(const char *provider, const char *id) {
	for (size_t i = 0; i < MODELS.n; i++)
		if (!strcmp(MODELS.v[i].provider, provider) && !strcmp(MODELS.v[i].id, id)) return &MODELS.v[i];
	return NULL;
}

// ---------------------------------------------------------------- auth

void set_cli_api_key(const char *key) { g_cli_api_key = key ? xstrdup(key) : NULL; }

const char *const *env_vars_for_provider(const char *provider) {
	static const char *anthropic[] = {"ANTHROPIC_AUTH_TOKEN", "ANTHROPIC_OAUTH_TOKEN", "ANTHROPIC_API_KEY", NULL};
	static const struct {
		const char *p, *e;
	} map[] = {{"openai", "OPENAI_API_KEY"},       {"nvidia", "NVIDIA_API_KEY"},
	           {"openrouter", "OPENROUTER_API_KEY"}, {"zai", "ZAI_API_KEY"},
	           {"zai-coding-cn", "ZAI_CODING_CN_API_KEY"}, {"deepseek", "DEEPSEEK_API_KEY"},
	           {"groq", "GROQ_API_KEY"},           {"cerebras", "CEREBRAS_API_KEY"},
	           {"xai", "XAI_API_KEY"},             {"mistral", "MISTRAL_API_KEY"},
	           {"fireworks", "FIREWORKS_API_KEY"}, {"together", "TOGETHER_API_KEY"},
	           {"moonshotai", "MOONSHOT_API_KEY"}, {"huggingface", "HF_TOKEN"},
	           {"google", "GEMINI_API_KEY"},       {NULL, NULL}};
	static const char *one[2];
	if (!strcmp(provider, "anthropic")) return anthropic;
	for (int i = 0; map[i].p; i++)
		if (!strcmp(map[i].p, provider)) {
			one[0] = map[i].e;
			one[1] = NULL;
			return one;
		}
	return NULL;
}

static yyjson_mut_val *custom_provider(const char *provider) {
	return g_custom_providers ? mobj(g_custom_providers, provider) : NULL;
}

char *api_key_for(const model_t *m) {
	if (g_cli_api_key) return xstrdup(g_cli_api_key);
	char *stored = auth_get_key(m->provider);
	if (stored) return stored;
	const char *const *envs = env_vars_for_provider(m->provider);
	for (int i = 0; envs && envs[i]; i++) {
		const char *e = getenv(envs[i]);
		if (e && *e) return xstrdup(e);
	}
	yyjson_mut_val *cp = custom_provider(m->provider);
	const char *k = cp ? mstr(cp, "apiKey") : NULL;
	if (k) return resolve_config_value(k);
	return NULL;
}

bool provider_has_auth(const char *provider) {
	if (auth_has(provider)) return true;
	const char *const *envs = env_vars_for_provider(provider);
	for (int i = 0; envs && envs[i]; i++)
		if (getenv(envs[i]) && *getenv(envs[i])) return true;
	yyjson_mut_val *cp = custom_provider(provider);
	if (cp && mstr(cp, "apiKey")) return true;
	// custom provider with no key at all (e.g. local llama.cpp) counts as configured
	if (cp && mstr(cp, "baseUrl") && !env_vars_for_provider(provider)) return true;
	return false;
}

// ---------------------------------------------------------------- compat & thinking

yyjson_mut_val *compat_get(const model_t *m, const char *key) { return m->compat ? mobj(m->compat, key) : NULL; }
bool compat_bool(const model_t *m, const char *key, bool def) {
	yyjson_mut_val *v = compat_get(m, key);
	return yyjson_mut_is_bool(v) ? yyjson_mut_get_bool(v) : def;
}
const char *compat_str(const model_t *m, const char *key, const char *def) {
	const char *s = yyjson_mut_get_str(compat_get(m, key));
	return s ? s : def;
}
int tlm_get(const model_t *m, const char *level, const char **value) {
	*value = NULL;
	if (!m->thinking_level_map) return 0;
	yyjson_mut_val *v = mobj(m->thinking_level_map, level);
	if (!v) return 0;
	*value = yyjson_mut_get_str(v);
	return 1;
}
bool model_supports_level(const model_t *m, const char *level) {
	if (!m->reasoning) return !strcmp(level, "off");
	const char *v;
	int has = tlm_get(m, level, &v);
	if (has) return v != NULL || yyjson_mut_is_str(mobj(m->thinking_level_map, level));
	// unmapped: through high supported; xhigh/max unsupported
	return strcmp(level, "xhigh") && strcmp(level, "max");
}
const char *clamp_thinking_level(const model_t *m, const char *level) {
	if (!m->reasoning) return "off";
	if (model_supports_level(m, level)) return level;
	// walk down to nearest supported level
	int idx = 0;
	for (int i = 0; THINKING_LEVELS[i]; i++)
		if (!strcmp(THINKING_LEVELS[i], level)) idx = i;
	for (int i = idx; i >= 0; i--)
		if (model_supports_level(m, THINKING_LEVELS[i])) return THINKING_LEVELS[i];
	for (int i = idx; THINKING_LEVELS[i]; i++)
		if (model_supports_level(m, THINKING_LEVELS[i])) return THINKING_LEVELS[i];
	return "off";
}

void usage_cost(const model_t *m, yyjson_mut_doc *d, yyjson_mut_val *u) {
	double in = yyjson_mut_get_num(mobj(u, "input")), out = yyjson_mut_get_num(mobj(u, "output"));
	double cr = yyjson_mut_get_num(mobj(u, "cacheRead")), cw = yyjson_mut_get_num(mobj(u, "cacheWrite"));
	yyjson_mut_val *c = yyjson_mut_obj(d);
	double ci = in * m->cost_input / 1e6, co = out * m->cost_output / 1e6, ccr = cr * m->cost_cache_read / 1e6,
	       ccw = cw * m->cost_cache_write / 1e6;
	mset_real(d, c, "input", ci);
	mset_real(d, c, "output", co);
	mset_real(d, c, "cacheRead", ccr);
	mset_real(d, c, "cacheWrite", ccw);
	mset_real(d, c, "total", ci + co + ccr + ccw);
	mset_val(d, u, "cost", c);
}

// ---------------------------------------------------------------- resolution

static bool icontains(const char *hay, const char *needle) {
	if (!hay) return false;
	size_t n = strlen(needle);
	for (const char *p = hay; *p; p++)
		if (!strncasecmp(p, needle, n)) return true;
	return !*needle;
}

static bool is_alias(const char *id) {
	if (str_ends(id, "-latest")) return true;
	size_t n = strlen(id);
	if (n < 9 || id[n - 9] != '-') return true;
	for (size_t i = n - 8; i < n; i++)
		if (id[i] < '0' || id[i] > '9') return true;
	return false;
}

static model_t *best_fuzzy(model_t **c, size_t n) {
	model_t *best = NULL;
	bool any_alias = false;
	for (size_t i = 0; i < n; i++) any_alias |= is_alias(c[i]->id);
	for (size_t i = 0; i < n; i++) {
		if (any_alias && !is_alias(c[i]->id)) continue;
		if (!best || strcmp(c[i]->id, best->id) > 0) best = c[i];
	}
	return best;
}

static model_t *resolve_plain(const char *text, const char *constraint) {
	// exact id or provider/id
	model_t *named = NULL, *raw = NULL;
	for (size_t i = 0; i < MODELS.n; i++) {
		model_t *m = &MODELS.v[i];
		if (constraint && strcasecmp(m->provider, constraint)) continue;
		size_t pl = strlen(m->provider);
		if (!strncasecmp(text, m->provider, pl) && text[pl] == '/' && !strcasecmp(text + pl + 1, m->id)) {
			if (!named || strlen(named->provider) < pl) named = m;
		}
		if (!strcasecmp(m->id, text)) {
			if (!raw || (!provider_has_auth(raw->provider) && provider_has_auth(m->provider))) raw = m;
		}
	}
	if (named) return named;
	if (raw) return raw;
	// fuzzy, within provider prefix if present
	model_t **cand = xmalloc(sizeof(model_t *) * (MODELS.n + 1));
	size_t nc = 0;
	const char *slash = strchr(text, '/');
	for (int pass = 0; pass < 2 && nc == 0; pass++) {
		for (size_t i = 0; i < MODELS.n; i++) {
			model_t *m = &MODELS.v[i];
			if (constraint && strcasecmp(m->provider, constraint)) continue;
			const char *needle = text;
			if (pass == 0 && slash) {
				size_t pl = (size_t)(slash - text);
				if (strlen(m->provider) != pl || strncasecmp(m->provider, text, pl)) continue;
				needle = slash + 1;
			} else if (pass == 0) continue;
			if (icontains(m->id, needle) || icontains(m->name, needle)) cand[nc++] = m;
		}
	}
	// prefer providers with auth
	size_t na = 0;
	for (size_t i = 0; i < nc; i++)
		if (provider_has_auth(cand[i]->provider)) cand[na++] = cand[i];
	model_t *r = best_fuzzy(cand, na ? na : nc);
	free(cand);
	return r;
}

model_t *model_resolve(const char *text, const char *constraint, char **thinking_out, char **err) {
	if (thinking_out) *thinking_out = NULL;
	model_t *m = resolve_plain(text, constraint);
	if (m) return m;
	const char *colon = strrchr(text, ':');
	if (colon && is_valid_thinking_level(colon + 1)) {
		char *base = xstrndup(text, (size_t)(colon - text));
		m = resolve_plain(base, constraint);
		free(base);
		if (m && thinking_out) *thinking_out = xstrdup(colon + 1);
		if (m) return m;
	}
	if (err) *err = xasprintf("Model \"%s\" not found. Use --list-models to see available models.", text);
	return NULL;
}

static const struct {
	const char *p, *id;
} DEFAULTS[] = {{"anthropic", "claude-opus-5-5"},
                {"openai", "gpt-6.2-sol"},
                {"nvidia", "nvidia/nemotron-3.5-super-vl-120b-a12b"},
                {"openrouter", "moonshotai/kimi-k2.7-code"},
                {"zai", "glm-5.3"},
                {"zai-coding-cn", "glm-5.3"},
                {"deepseek", "deepseek-v4-pro"},
                {NULL, NULL}};

model_t *model_initial(char **thinking_out) {
	const char *dp = setting_str("defaultProvider", NULL), *dm = setting_str("defaultModel", NULL);
	const char *dt = setting_str("defaultThinkingLevel", "medium");
	*thinking_out = xstrdup(dt);
	if (dp && dm) {
		model_t *m = model_find(dp, dm);
		if (m && provider_has_auth(m->provider)) {
			char *key = xasprintf("%s/%s", dp, dm);
			yyjson_mut_val *mtl = setting("modelThinkingLevels");
			const char *per = mtl ? mstr(mtl, key) : NULL;
			free(key);
			if (per) {
				free(*thinking_out);
				*thinking_out = xstrdup(per);
			}
			return m;
		}
	}
	free(*thinking_out);
	*thinking_out = xstrdup("medium");
	for (int i = 0; DEFAULTS[i].p; i++) {
		model_t *m = model_find(DEFAULTS[i].p, DEFAULTS[i].id);
		if (m && provider_has_auth(m->provider)) return m;
	}
	for (size_t i = 0; i < MODELS.n; i++)
		if (provider_has_auth(MODELS.v[i].provider)) return &MODELS.v[i];
	return NULL;
}
