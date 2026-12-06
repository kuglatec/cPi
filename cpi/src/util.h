// Small shared helpers: growable strings, files, ids, time, JSON shortcuts.
#pragma once
#define _GNU_SOURCE
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <stdio.h>
#include <yyjson.h>

typedef struct {
	char *s;
	size_t len, cap;
} sb_t;

void sb_putn(sb_t *b, const char *s, size_t n);
void sb_puts(sb_t *b, const char *s);
void sb_putc(sb_t *b, char c);
void sb_printf(sb_t *b, const char *fmt, ...) __attribute__((format(printf, 2, 3)));
char *sb_take(sb_t *b); // returns owned NUL-terminated string, resets b
void sb_free(sb_t *b);

void *xmalloc(size_t n);
void *xcalloc(size_t n, size_t m);
void *xrealloc(void *p, size_t n);
char *xstrdup(const char *s);
char *xstrndup(const char *s, size_t n);
char *xasprintf(const char *fmt, ...) __attribute__((format(printf, 1, 2)));
void die(const char *fmt, ...) __attribute__((format(printf, 1, 2), noreturn));

char *read_file(const char *path, size_t *len); // NULL if missing
bool write_file_atomic(const char *path, const char *data, size_t len, int mode);
bool mkdir_p(const char *path);
bool file_exists(const char *path);
bool is_dir(const char *path);
char *path_join(const char *a, const char *b);
char *path_dirname(const char *p);
const char *path_basename(const char *p);
char *path_resolve(const char *p, const char *cwd); // absolute, normalized, ~ expanded
char *expand_tilde(const char *p);
bool str_starts(const char *s, const char *prefix);
bool str_ends(const char *s, const char *suffix);
char *str_trim(const char *s); // owned copy
char *str_replace_all(const char *s, const char *from, const char *to);

int64_t now_ms(void);
double mono_ms(void);
char *iso_time(int64_t ms); // 2024-12-03T14:00:00.000Z
char *uuid_v4(void);
char *uuid_v7(void);
void random_bytes(void *buf, size_t n);

// JSON helpers (immutable)
const char *jstr(yyjson_val *o, const char *key);
bool jbool(yyjson_val *o, const char *key, bool def);
double jnum(yyjson_val *o, const char *key, double def);
yyjson_val *jpath(yyjson_val *o, const char *dotted);
// mutable
const char *mstr(yyjson_mut_val *o, const char *key);
yyjson_mut_val *mobj(yyjson_mut_val *o, const char *key);
char *mjson(yyjson_mut_val *v); // compact serialization, owned
char *ijson(yyjson_val *v);
void mset_str(yyjson_mut_doc *d, yyjson_mut_val *o, const char *key, const char *val); // copies
void mset_int(yyjson_mut_doc *d, yyjson_mut_val *o, const char *key, int64_t v);
void mset_real(yyjson_mut_doc *d, yyjson_mut_val *o, const char *key, double v);
void mset_bool(yyjson_mut_doc *d, yyjson_mut_val *o, const char *key, bool v);
void mset_val(yyjson_mut_doc *d, yyjson_mut_val *o, const char *key, yyjson_mut_val *v);
yyjson_mut_val *mtext_block(yyjson_mut_doc *d, const char *text);
