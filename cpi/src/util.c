#include "util.h"

#include <errno.h>
#include <fcntl.h>
#include <limits.h>
#include <stdarg.h>
#include <stdlib.h>
#include <string.h>
#include <sys/random.h>
#include <sys/stat.h>
#include <time.h>
#include <unistd.h>

void *xmalloc(size_t n) {
	void *p = malloc(n ? n : 1);
	if (!p) die("out of memory");
	return p;
}
void *xcalloc(size_t n, size_t m) {
	void *p = calloc(n ? n : 1, m ? m : 1);
	if (!p) die("out of memory");
	return p;
}
void *xrealloc(void *p, size_t n) {
	p = realloc(p, n ? n : 1);
	if (!p) die("out of memory");
	return p;
}
char *xstrdup(const char *s) { return s ? xstrndup(s, strlen(s)) : NULL; }
char *xstrndup(const char *s, size_t n) {
	char *p = xmalloc(n + 1);
	memcpy(p, s, n);
	p[n] = 0;
	return p;
}
char *xasprintf(const char *fmt, ...) {
	va_list ap;
	va_start(ap, fmt);
	char *s = NULL;
	if (vasprintf(&s, fmt, ap) < 0) die("out of memory");
	va_end(ap);
	return s;
}
void die(const char *fmt, ...) {
	va_list ap;
	va_start(ap, fmt);
	fputs("cpi: ", stderr);
	vfprintf(stderr, fmt, ap);
	fputc('\n', stderr);
	va_end(ap);
	exit(1);
}

void sb_putn(sb_t *b, const char *s, size_t n) {
	if (b->len + n + 1 > b->cap) {
		b->cap = (b->len + n + 1) * 2;
		b->s = xrealloc(b->s, b->cap);
	}
	memcpy(b->s + b->len, s, n);
	b->len += n;
	b->s[b->len] = 0;
}
void sb_puts(sb_t *b, const char *s) { sb_putn(b, s, strlen(s)); }
void sb_putc(sb_t *b, char c) { sb_putn(b, &c, 1); }
void sb_printf(sb_t *b, const char *fmt, ...) {
	va_list ap;
	va_start(ap, fmt);
	char *s = NULL;
	int n = vasprintf(&s, fmt, ap);
	va_end(ap);
	if (n < 0) die("out of memory");
	sb_putn(b, s, (size_t)n);
	free(s);
}
char *sb_take(sb_t *b) {
	char *s = b->s ? b->s : xstrdup("");
	b->s = NULL;
	b->len = b->cap = 0;
	return s;
}
void sb_free(sb_t *b) {
	free(b->s);
	b->s = NULL;
	b->len = b->cap = 0;
}

char *read_file(const char *path, size_t *len) {
	int fd = open(path, O_RDONLY | O_CLOEXEC);
	if (fd < 0) return NULL;
	sb_t b = {0};
	char buf[65536];
	ssize_t n;
	while ((n = read(fd, buf, sizeof buf)) > 0) sb_putn(&b, buf, (size_t)n);
	close(fd);
	if (n < 0) {
		sb_free(&b);
		return NULL;
	}
	if (len) *len = b.len;
	return sb_take(&b);
}

bool write_file_atomic(const char *path, const char *data, size_t len, int mode) {
	char *dir = path_dirname(path);
	mkdir_p(dir);
	free(dir);
	char *tmp = xasprintf("%s.tmp-%d", path, (int)getpid());
	int fd = open(tmp, O_WRONLY | O_CREAT | O_TRUNC | O_CLOEXEC, mode);
	if (fd < 0) {
		free(tmp);
		return false;
	}
	size_t off = 0;
	while (off < len) {
		ssize_t w = write(fd, data + off, len - off);
		if (w <= 0) {
			close(fd);
			unlink(tmp);
			free(tmp);
			return false;
		}
		off += (size_t)w;
	}
	fchmod(fd, (mode_t)mode);
	close(fd);
	bool ok = rename(tmp, path) == 0;
	if (!ok) unlink(tmp);
	free(tmp);
	return ok;
}

bool mkdir_p(const char *path) {
	char *p = xstrdup(path);
	for (char *s = p + 1; *s; s++) {
		if (*s == '/') {
			*s = 0;
			mkdir(p, 0755);
			*s = '/';
		}
	}
	bool ok = mkdir(p, 0755) == 0 || errno == EEXIST;
	free(p);
	return ok;
}
bool file_exists(const char *path) { return access(path, F_OK) == 0; }
bool is_dir(const char *path) {
	struct stat st;
	return stat(path, &st) == 0 && S_ISDIR(st.st_mode);
}
char *path_join(const char *a, const char *b) {
	if (!a || !*a) return xstrdup(b);
	if (b[0] == '/') return xstrdup(b);
	size_t la = strlen(a);
	return xasprintf("%s%s%s", a, a[la - 1] == '/' ? "" : "/", b);
}
char *path_dirname(const char *p) {
	const char *s = strrchr(p, '/');
	if (!s) return xstrdup(".");
	if (s == p) return xstrdup("/");
	return xstrndup(p, (size_t)(s - p));
}
const char *path_basename(const char *p) {
	const char *s = strrchr(p, '/');
	return s ? s + 1 : p;
}
char *expand_tilde(const char *p) {
	if (p[0] == '~' && (p[1] == '/' || p[1] == 0)) {
		const char *home = getenv("HOME");
		return xasprintf("%s%s", home ? home : "", p + 1);
	}
	return xstrdup(p);
}
// Lexical normalization like node's path.resolve (no symlink resolution).
char *path_resolve(const char *p, const char *cwd) {
	char *e = expand_tilde(p);
	char *full;
	if (e[0] == '/') full = e;
	else {
		char buf[PATH_MAX];
		const char *base = cwd ? cwd : getcwd(buf, sizeof buf);
		full = path_join(base ? base : "/", e);
		free(e);
	}
	// split + rebuild
	size_t n = strlen(full);
	char **parts = xmalloc(sizeof(char *) * (n + 1));
	int np = 0;
	char *save = NULL;
	for (char *tok = strtok_r(full, "/", &save); tok; tok = strtok_r(NULL, "/", &save)) {
		if (!strcmp(tok, ".")) continue;
		if (!strcmp(tok, "..")) {
			if (np) np--;
			continue;
		}
		parts[np++] = tok;
	}
	sb_t b = {0};
	for (int i = 0; i < np; i++) {
		sb_putc(&b, '/');
		sb_puts(&b, parts[i]);
	}
	if (!np) sb_putc(&b, '/');
	free(parts);
	free(full);
	return sb_take(&b);
}
bool str_starts(const char *s, const char *prefix) { return strncmp(s, prefix, strlen(prefix)) == 0; }
bool str_ends(const char *s, const char *suffix) {
	size_t a = strlen(s), b = strlen(suffix);
	return a >= b && memcmp(s + a - b, suffix, b) == 0;
}
char *str_trim(const char *s) {
	while (*s == ' ' || *s == '\t' || *s == '\n' || *s == '\r') s++;
	size_t n = strlen(s);
	while (n && (s[n - 1] == ' ' || s[n - 1] == '\t' || s[n - 1] == '\n' || s[n - 1] == '\r')) n--;
	return xstrndup(s, n);
}
char *str_replace_all(const char *s, const char *from, const char *to) {
	sb_t b = {0};
	size_t fl = strlen(from);
	const char *p;
	while ((p = strstr(s, from))) {
		sb_putn(&b, s, (size_t)(p - s));
		sb_puts(&b, to);
		s = p + fl;
	}
	sb_puts(&b, s);
	return sb_take(&b);
}

int64_t now_ms(void) {
	struct timespec ts;
	clock_gettime(CLOCK_REALTIME, &ts);
	return (int64_t)ts.tv_sec * 1000 + ts.tv_nsec / 1000000;
}
double mono_ms(void) {
	struct timespec ts;
	clock_gettime(CLOCK_MONOTONIC, &ts);
	return ts.tv_sec * 1000.0 + ts.tv_nsec / 1e6;
}
char *iso_time(int64_t ms) {
	time_t t = (time_t)(ms / 1000);
	struct tm tm;
	gmtime_r(&t, &tm);
	return xasprintf("%04d-%02d-%02dT%02d:%02d:%02d.%03dZ", tm.tm_year + 1900, tm.tm_mon + 1, tm.tm_mday, tm.tm_hour,
	                 tm.tm_min, tm.tm_sec, (int)(ms % 1000));
}
void random_bytes(void *buf, size_t n) {
	if (getrandom(buf, n, 0) != (ssize_t)n) die("getrandom failed");
}
static char *fmt_uuid(const uint8_t b[16]) {
	return xasprintf("%02x%02x%02x%02x-%02x%02x-%02x%02x-%02x%02x-%02x%02x%02x%02x%02x%02x", b[0], b[1], b[2], b[3], b[4],
	                 b[5], b[6], b[7], b[8], b[9], b[10], b[11], b[12], b[13], b[14], b[15]);
}
char *uuid_v4(void) {
	uint8_t b[16];
	random_bytes(b, 16);
	b[6] = (b[6] & 0x0f) | 0x40;
	b[8] = (b[8] & 0x3f) | 0x80;
	return fmt_uuid(b);
}
char *uuid_v7(void) {
	uint8_t b[16];
	random_bytes(b, 16);
	uint64_t ms = (uint64_t)now_ms();
	for (int i = 0; i < 6; i++) b[i] = (uint8_t)(ms >> (40 - 8 * i));
	b[6] = (b[6] & 0x0f) | 0x70;
	b[8] = (b[8] & 0x3f) | 0x80;
	return fmt_uuid(b);
}

const char *jstr(yyjson_val *o, const char *key) { return yyjson_get_str(yyjson_obj_get(o, key)); }
bool jbool(yyjson_val *o, const char *key, bool def) {
	yyjson_val *v = yyjson_obj_get(o, key);
	return yyjson_is_bool(v) ? yyjson_get_bool(v) : def;
}
double jnum(yyjson_val *o, const char *key, double def) {
	yyjson_val *v = yyjson_obj_get(o, key);
	return yyjson_is_num(v) ? yyjson_get_num(v) : def;
}
yyjson_val *jpath(yyjson_val *o, const char *dotted) {
	char *p = xstrdup(dotted), *save = NULL;
	for (char *t = strtok_r(p, ".", &save); t && o; t = strtok_r(NULL, ".", &save)) o = yyjson_obj_get(o, t);
	free(p);
	return o;
}
const char *mstr(yyjson_mut_val *o, const char *key) { return yyjson_mut_get_str(yyjson_mut_obj_get(o, key)); }
yyjson_mut_val *mobj(yyjson_mut_val *o, const char *key) { return yyjson_mut_obj_get(o, key); }
char *mjson(yyjson_mut_val *v) {
	char *s = yyjson_mut_val_write(v, YYJSON_WRITE_ALLOW_INVALID_UNICODE, NULL);
	if (!s) return xstrdup("null");
	char *r = xstrdup(s);
	free(s);
	return r;
}
char *ijson(yyjson_val *v) {
	char *s = yyjson_val_write(v, YYJSON_WRITE_ALLOW_INVALID_UNICODE, NULL);
	if (!s) return xstrdup("null");
	char *r = xstrdup(s);
	free(s);
	return r;
}
static void mput(yyjson_mut_doc *d, yyjson_mut_val *o, const char *key, yyjson_mut_val *v) {
	// keep key order stable (JS objects keep insertion order on reassignment)
	if (yyjson_mut_obj_get(o, key)) yyjson_mut_obj_replace(o, yyjson_mut_strcpy(d, key), v);
	else yyjson_mut_obj_add(o, yyjson_mut_strcpy(d, key), v);
}
void mset_str(yyjson_mut_doc *d, yyjson_mut_val *o, const char *key, const char *val) {
	mput(d, o, key, val ? yyjson_mut_strcpy(d, val) : yyjson_mut_null(d));
}
void mset_int(yyjson_mut_doc *d, yyjson_mut_val *o, const char *key, int64_t v) { mput(d, o, key, yyjson_mut_sint(d, v)); }
void mset_real(yyjson_mut_doc *d, yyjson_mut_val *o, const char *key, double v) {
	if (v == (double)(int64_t)v && v < 9e15 && v > -9e15) mput(d, o, key, yyjson_mut_sint(d, (int64_t)v));
	else mput(d, o, key, yyjson_mut_real(d, v));
}
void mset_bool(yyjson_mut_doc *d, yyjson_mut_val *o, const char *key, bool v) { mput(d, o, key, yyjson_mut_bool(d, v)); }
void mset_val(yyjson_mut_doc *d, yyjson_mut_val *o, const char *key, yyjson_mut_val *v) { mput(d, o, key, v); }
yyjson_mut_val *mtext_block(yyjson_mut_doc *d, const char *text) {
	yyjson_mut_val *b = yyjson_mut_obj(d);
	mset_str(d, b, "type", "text");
	mset_str(d, b, "text", text);
	return b;
}
