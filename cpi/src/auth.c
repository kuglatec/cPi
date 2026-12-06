#include "auth.h"

#include <openssl/sha.h>
#include <stdlib.h>
#include <string.h>

#include "config.h"
#include "http.h"

#define ANTHROPIC_CLIENT_ID "9d1c250a-e61b-44d9-88ed-5944d1962f5e"
#define ANTHROPIC_TOKEN_URL "https://platform.claude.com/v1/oauth/token"
#define ANTHROPIC_AUTHORIZE_URL "https://claude.ai/oauth/authorize"
#define ANTHROPIC_COPY_REDIRECT "https://platform.claude.com/oauth/code/callback"
#define ANTHROPIC_SCOPES \
	"org:create_api_key user:profile user:inference user:sessions:claude_code user:mcp_servers user:file_upload"

static char *auth_path(void) { return path_join(G.agent_dir, "auth.json"); }

// bad is set when the file exists but is not a JSON object (callers must not write it back)
static yyjson_mut_doc *auth_read_ex(bool *bad) {
	char *p = auth_path();
	size_t n;
	char *s = read_file(p, &n);
	free(p);
	yyjson_mut_doc *d = yyjson_mut_doc_new(NULL);
	const char *t = s;
	if (s && n >= 3 && (unsigned char)s[0] == 0xEF && (unsigned char)s[1] == 0xBB && (unsigned char)s[2] == 0xBF) t += 3, n -= 3;
	yyjson_doc *in = s ? yyjson_read(t, n, 0) : NULL;
	yyjson_mut_val *root = in ? yyjson_val_mut_copy(d, yyjson_doc_get_root(in)) : NULL;
	if (in) yyjson_doc_free(in);
	if (bad) *bad = s && !yyjson_mut_is_obj(root);
	free(s);
	if (!yyjson_mut_is_obj(root)) root = yyjson_mut_obj(d);
	yyjson_mut_doc_set_root(d, root);
	return d;
}
static yyjson_mut_doc *auth_read(void) { return auth_read_ex(NULL); }

static void auth_write(yyjson_mut_doc *d) {
	char *p = auth_path();
	size_t n;
	char *s = yyjson_mut_write(d, YYJSON_WRITE_PRETTY_TWO_SPACES, &n);
	if (s) write_file_atomic(p, s, n, 0600);
	free(s);
	free(p);
}

// Locked read-modify-write; fn returns true when it changed the doc.
static bool auth_modify(bool (*fn)(yyjson_mut_doc *, void *), void *ud) {
	char *p = auth_path();
	bool locked = file_lock(p), bad = false;
	yyjson_mut_doc *d = auth_read_ex(&bad);
	if (!locked || bad) {
		// never clobber credentials we could not lock or parse
		fprintf(stderr, "cpi: not modifying %s: %s\n", p, locked ? "file does not parse as a JSON object" : "could not acquire lock");
		yyjson_mut_doc_free(d);
		if (locked) file_unlock(p);
		free(p);
		return false;
	}
	if (fn(d, ud)) auth_write(d);
	yyjson_mut_doc_free(d);
	if (locked) file_unlock(p);
	free(p);
	return true;
}

bool auth_has(const char *provider) {
	yyjson_mut_doc *d = auth_read();
	bool has = mobj(yyjson_mut_doc_get_root(d), provider) != NULL;
	yyjson_mut_doc_free(d);
	return has;
}

typedef struct {
	const char *provider;
	char *result;
	char *err;
} refresh_ctx;

static bool do_refresh(yyjson_mut_doc *d, void *ud) {
	refresh_ctx *c = ud;
	yyjson_mut_val *cred = mobj(yyjson_mut_doc_get_root(d), c->provider);
	if (!cred || strcmp(mstr(cred, "type") ? mstr(cred, "type") : "", "oauth")) return false;
	double expires = yyjson_mut_get_num(mobj(cred, "expires"));
	// another process may have refreshed while we waited for the lock
	if ((double)now_ms() + 5 * 60 * 1000 < expires) {
		c->result = xstrdup(mstr(cred, "access"));
		return false;
	}
	if (strcmp(c->provider, "anthropic")) {
		c->err = xasprintf("OAuth refresh for %s is not supported by cpi yet; run /login in pi", c->provider);
		return false;
	}
	yyjson_mut_doc *b = yyjson_mut_doc_new(NULL);
	yyjson_mut_val *o = yyjson_mut_obj(b);
	yyjson_mut_doc_set_root(b, o);
	mset_str(b, o, "grant_type", "refresh_token");
	mset_str(b, o, "client_id", ANTHROPIC_CLIENT_ID);
	mset_str(b, o, "refresh_token", mstr(cred, "refresh"));
	char *body = mjson(o);
	yyjson_mut_doc_free(b);
	hdr_t h[] = {{"Content-Type", "application/json"}, {"Accept", "application/json"}};
	http_resp_t r;
	char *err = NULL;
	bool ok = http_request("POST", ANTHROPIC_TOKEN_URL, h, 2, body, 30000, &r, &err);
	free(body);
	if (!ok || r.status != 200) {
		c->err = xasprintf("OAuth refresh failed for %s: %s", c->provider, ok ? r.body : err);
		free(err);
		if (ok) http_resp_free(&r);
		return false;
	}
	yyjson_doc *td = yyjson_read(r.body, strlen(r.body), 0);
	http_resp_free(&r);
	yyjson_val *t = yyjson_doc_get_root(td);
	const char *access = jstr(t, "access_token"), *refresh = jstr(t, "refresh_token");
	if (!access) {
		yyjson_doc_free(td);
		c->err = xstrdup("OAuth refresh returned no access token");
		return false;
	}
	mset_str(d, cred, "access", access);
	if (refresh) mset_str(d, cred, "refresh", refresh);
	mset_int(d, cred, "expires", now_ms() + (int64_t)jnum(t, "expires_in", 3600) * 1000 - 5 * 60 * 1000);
	c->result = xstrdup(access);
	yyjson_doc_free(td);
	return true;
}

char *auth_get_key(const char *provider) {
	yyjson_mut_doc *d = auth_read();
	yyjson_mut_val *cred = mobj(yyjson_mut_doc_get_root(d), provider);
	char *out = NULL;
	const char *type = cred ? mstr(cred, "type") : NULL;
	if (type && !strcmp(type, "api_key")) {
		yyjson_mut_val *env = mobj(cred, "env");
		size_t i, n;
		yyjson_mut_val *k, *v;
		yyjson_mut_obj_foreach(env, i, n, k, v) if (yyjson_mut_is_str(v)) setenv(yyjson_mut_get_str(k), yyjson_mut_get_str(v), 0);
		const char *key = mstr(cred, "key");
		if (key) out = resolve_config_value(key);
	} else if (type && !strcmp(type, "oauth")) {
		double expires = yyjson_mut_get_num(mobj(cred, "expires"));
		if ((double)now_ms() + 5 * 60 * 1000 < expires) out = xstrdup(mstr(cred, "access"));
		else {
			refresh_ctx c = {.provider = provider};
			auth_modify(do_refresh, &c);
			if (c.err) {
				fprintf(stderr, "%s\n", c.err);
				free(c.err);
			}
			out = c.result;
		}
	}
	yyjson_mut_doc_free(d);
	return out;
}

typedef struct {
	const char *provider;
	yyjson_mut_doc *src;
	yyjson_mut_val *val; // NULL = remove
} set_ctx;

static bool do_set(yyjson_mut_doc *d, void *ud) {
	set_ctx *c = ud;
	yyjson_mut_val *root = yyjson_mut_doc_get_root(d);
	yyjson_mut_obj_remove_str(root, c->provider);
	if (c->val) yyjson_mut_obj_add(root, yyjson_mut_strcpy(d, c->provider), yyjson_mut_val_mut_copy(d, c->val));
	return true;
}

bool auth_set_api_key(const char *provider, const char *key) {
	yyjson_mut_doc *s = yyjson_mut_doc_new(NULL);
	yyjson_mut_val *o = yyjson_mut_obj(s);
	mset_str(s, o, "type", "api_key");
	mset_str(s, o, "key", key);
	set_ctx c = {provider, s, o};
	bool ok = auth_modify(do_set, &c);
	yyjson_mut_doc_free(s);
	return ok;
}

bool auth_remove(const char *provider) {
	set_ctx c = {provider, NULL, NULL};
	return auth_modify(do_set, &c);
}

// ---------------------------------------------------------------- login

static char *b64url(const unsigned char *in, size_t n) {
	static const char *tbl = "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789-_";
	sb_t b = {0};
	for (size_t i = 0; i < n; i += 3) {
		uint32_t v = (uint32_t)in[i] << 16 | (i + 1 < n ? (uint32_t)in[i + 1] << 8 : 0) | (i + 2 < n ? in[i + 2] : 0);
		sb_putc(&b, tbl[(v >> 18) & 63]);
		sb_putc(&b, tbl[(v >> 12) & 63]);
		if (i + 1 < n) sb_putc(&b, tbl[(v >> 6) & 63]);
		if (i + 2 < n) sb_putc(&b, tbl[v & 63]);
	}
	return sb_take(&b);
}

static char *urlenc(const char *s) {
	sb_t b = {0};
	for (; *s; s++) {
		unsigned char c = (unsigned char)*s;
		if ((c >= 'A' && c <= 'Z') || (c >= 'a' && c <= 'z') || (c >= '0' && c <= '9') || c == '-' || c == '_' || c == '.' || c == '~')
			sb_putc(&b, (char)c);
		else if (c == ' ') sb_putc(&b, '+');
		else sb_printf(&b, "%%%02X", c);
	}
	return sb_take(&b);
}

bool auth_login_anthropic(char *(*prompt)(const char *message, const char *url), char **err) {
	unsigned char raw[32], hash[32];
	random_bytes(raw, 32);
	char *verifier = b64url(raw, 32);
	SHA256((unsigned char *)verifier, strlen(verifier), hash);
	char *challenge = b64url(hash, 32);
	char *redirect = urlenc(ANTHROPIC_COPY_REDIRECT), *scope = urlenc(ANTHROPIC_SCOPES);
	char *url = xasprintf("%s?code=true&client_id=%s&response_type=code&redirect_uri=%s&scope=%s&code_challenge=%s"
	                      "&code_challenge_method=S256&state=%s",
	                      ANTHROPIC_AUTHORIZE_URL, ANTHROPIC_CLIENT_ID, redirect, scope, challenge, verifier);
	free(redirect);
	free(scope);
	char *input = prompt("Complete login in your browser, then paste the code Anthropic shows (code#state):", url);
	free(url);
	bool ok = false;
	if (!input || !*input) {
		*err = xstrdup("Login cancelled");
		goto out;
	}
	char *t = str_trim(input);
	char *hash_sep = strchr(t, '#');
	const char *state = verifier;
	if (hash_sep) {
		*hash_sep = 0;
		state = hash_sep + 1;
		if (strcmp(state, verifier)) {
			*err = xstrdup("OAuth state mismatch");
			free(t);
			goto out;
		}
	}
	yyjson_mut_doc *b = yyjson_mut_doc_new(NULL);
	yyjson_mut_val *o = yyjson_mut_obj(b);
	mset_str(b, o, "grant_type", "authorization_code");
	mset_str(b, o, "client_id", ANTHROPIC_CLIENT_ID);
	mset_str(b, o, "code", t);
	mset_str(b, o, "state", state);
	mset_str(b, o, "redirect_uri", ANTHROPIC_COPY_REDIRECT);
	mset_str(b, o, "code_verifier", verifier);
	char *body = mjson(o);
	yyjson_mut_doc_free(b);
	free(t);
	hdr_t h[] = {{"Content-Type", "application/json"}, {"Accept", "application/json"}};
	http_resp_t r;
	char *terr = NULL;
	bool sent = http_request("POST", ANTHROPIC_TOKEN_URL, h, 2, body, 30000, &r, &terr);
	free(body);
	if (!sent || r.status != 200) {
		*err = xasprintf("Token exchange failed: %s", sent ? r.body : terr);
		free(terr);
		if (sent) http_resp_free(&r);
		goto out;
	}
	yyjson_doc *td = yyjson_read(r.body, strlen(r.body), 0);
	http_resp_free(&r);
	yyjson_val *tv = yyjson_doc_get_root(td);
	if (!jstr(tv, "access_token")) {
		*err = xstrdup("Token exchange returned no access token");
		yyjson_doc_free(td);
		goto out;
	}
	yyjson_mut_doc *s = yyjson_mut_doc_new(NULL);
	yyjson_mut_val *cred = yyjson_mut_obj(s);
	mset_str(s, cred, "type", "oauth");
	mset_str(s, cred, "refresh", jstr(tv, "refresh_token"));
	mset_str(s, cred, "access", jstr(tv, "access_token"));
	mset_int(s, cred, "expires", now_ms() + (int64_t)jnum(tv, "expires_in", 3600) * 1000 - 5 * 60 * 1000);
	yyjson_doc_free(td);
	set_ctx c = {"anthropic", s, cred};
	auth_modify(do_set, &c);
	yyjson_mut_doc_free(s);
	ok = true;
out:
	free(input);
	free(verifier);
	free(challenge);
	return ok;
}
