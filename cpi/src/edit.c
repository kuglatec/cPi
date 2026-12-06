// Port of edit-diff.ts: exact match first, then fuzzy (NFKC, trailing ws, quotes/dashes/spaces),
// fuzzy replacements widened to whole lines; CRLF and BOM preserved.
#include <stdlib.h>
#include <string.h>
#include <utf8proc.h>

#include "tools.h"

static char *normalize_lf(const char *s) {
	sb_t b = {0};
	for (; *s; s++) {
		if (*s == '\r') {
			sb_putc(&b, '\n');
			if (s[1] == '\n') s++;
		} else sb_putc(&b, *s);
	}
	return sb_take(&b);
}

static bool cp_in(utf8proc_int32_t c, const utf8proc_int32_t *set) {
	for (; *set; set++)
		if (*set == c) return true;
	return false;
}

char *fuzzy_normalize(const char *text);
char *fuzzy_normalize(const char *text) {
	utf8proc_uint8_t *nf = NULL;
	utf8proc_ssize_t n = utf8proc_map((const utf8proc_uint8_t *)text, 0, &nf, UTF8PROC_NULLTERM | UTF8PROC_STABLE | UTF8PROC_COMPOSE | UTF8PROC_COMPAT);
	const char *src = n >= 0 ? (const char *)nf : text;
	static const utf8proc_int32_t squote[] = {0x2018, 0x2019, 0x201A, 0x201B, 0};
	static const utf8proc_int32_t dquote[] = {0x201C, 0x201D, 0x201E, 0x201F, 0};
	static const utf8proc_int32_t dash[] = {0x2010, 0x2011, 0x2012, 0x2013, 0x2014, 0x2015, 0x2212, 0};
	static const utf8proc_int32_t space[] = {0x00A0, 0x2002, 0x2003, 0x2004, 0x2005, 0x2006, 0x2007, 0x2008, 0x2009, 0x200A, 0x202F, 0x205F, 0x3000, 0};
	sb_t b = {0};
	// per line: trimEnd (JS whitespace), then char replacements
	const char *p = src;
	while (1) {
		const char *nl = strchr(p, '\n');
		size_t len = nl ? (size_t)(nl - p) : strlen(p);
		// decode line into code points
		utf8proc_int32_t *cps = malloc(sizeof(utf8proc_int32_t) * (len + 1));
		size_t ncp = 0;
		utf8proc_ssize_t off = 0;
		while ((size_t)off < len) {
			utf8proc_int32_t c;
			utf8proc_ssize_t r = utf8proc_iterate((const utf8proc_uint8_t *)p + off, (utf8proc_ssize_t)len - off, &c);
			if (r <= 0) {
				c = (unsigned char)p[off];
				r = 1;
			}
			cps[ncp++] = c;
			off += r;
		}
		// trimEnd: JS whitespace = spaces, tabs, \v\f\r, NBSP, BOM, Zs category, line separators
		while (ncp) {
			utf8proc_int32_t c = cps[ncp - 1];
			bool ws = c == ' ' || c == '\t' || c == '\v' || c == '\f' || c == '\r' || c == 0xA0 || c == 0xFEFF || c == 0x2028 ||
			          c == 0x2029 || utf8proc_category(c) == UTF8PROC_CATEGORY_ZS;
			if (!ws) break;
			ncp--;
		}
		for (size_t i = 0; i < ncp; i++) {
			utf8proc_int32_t c = cps[i];
			if (cp_in(c, squote)) c = '\'';
			else if (cp_in(c, dquote)) c = '"';
			else if (cp_in(c, dash)) c = '-';
			else if (cp_in(c, space)) c = ' ';
			utf8proc_uint8_t enc[4];
			utf8proc_ssize_t el = utf8proc_encode_char(c, enc);
			sb_putn(&b, (char *)enc, (size_t)el);
		}
		free(cps);
		if (!nl) break;
		sb_putc(&b, '\n');
		p = nl + 1;
	}
	free(nf);
	return sb_take(&b);
}

typedef struct {
	size_t idx, len;
	char *new_text;
	int edit;
} repl_t;

static size_t count_occ(const char *hay, const char *needle) {
	size_t n = 0, nl = strlen(needle);
	if (!nl) return 0;
	for (const char *p = hay; (p = strstr(p, needle)); p += nl) n++;
	return n;
}

static int repl_cmp(const void *a, const void *b) {
	const repl_t *x = a, *y = b;
	return x->idx < y->idx ? -1 : x->idx > y->idx;
}

typedef struct {
	size_t start, end;
} span_t;

static span_t *line_spans(const char *s, size_t *n) {
	size_t cap = 64;
	span_t *v = malloc(sizeof(span_t) * cap);
	*n = 0;
	size_t off = 0, len = strlen(s);
	while (off < len) {
		const char *nl = memchr(s + off, '\n', len - off);
		size_t end = nl ? (size_t)(nl - s) + 1 : len;
		if (*n == cap) v = realloc(v, sizeof(span_t) * (cap *= 2));
		v[(*n)++] = (span_t){off, end};
		off = end;
	}
	return v;
}

static char *apply_repls(const char *content, size_t clen, repl_t *r, size_t nr, size_t offset) {
	sb_t b = {0};
	size_t pos = 0;
	for (size_t i = 0; i < nr; i++) {
		size_t at = r[i].idx - offset;
		sb_putn(&b, content + pos, at - pos);
		sb_puts(&b, r[i].new_text);
		pos = at + r[i].len;
	}
	sb_putn(&b, content + pos, clen - pos);
	return sb_take(&b);
}

// original (CRLF) content: map LF offsets back and use the original line ending in new text
static char *apply_to_original(const char *orig, repl_t *r, size_t nr) {
	// LF offset -> original offset (count CRLFs before)
	size_t olen = strlen(orig);
	size_t *map = malloc(sizeof(size_t) * (olen + 2));
	size_t lf = 0;
	for (size_t i = 0; i <= olen; i++) {
		map[lf++] = i; // a CRLF pair maps to its '\r'
		if (i < olen && orig[i] == '\r' && orig[i + 1] == '\n') i++;
	}
	sb_t b = {0};
	size_t pos = 0;
	for (size_t i = 0; i < nr; i++) {
		size_t start = map[r[i].idx];
		sb_putn(&b, orig + pos, start - pos);
		// line ending at start
		const char *nlp = strchr(orig + start, '\n');
		if (!nlp) {
			nlp = NULL;
			for (size_t k = start; k > 0; k--)
				if (orig[k - 1] == '\n') {
					nlp = orig + k - 1;
					break;
				}
		}
		const char *ending = "\n";
		if (!nlp) ending = strchr(orig, '\r') ? "\r" : "\n";
		else if (nlp > orig && nlp[-1] == '\r') ending = "\r\n";
		if (!strcmp(ending, "\n")) sb_puts(&b, r[i].new_text);
		else {
			char *t = str_replace_all(r[i].new_text, "\n", ending);
			sb_puts(&b, t);
			free(t);
		}
		pos = map[r[i].idx + r[i].len];
	}
	sb_puts(&b, orig + pos);
	free(map);
	return sb_take(&b);
}

char *apply_edits(const char *raw, yyjson_mut_val *edits, const char *path, char **err) {
	const char *bom = "";
	if ((unsigned char)raw[0] == 0xEF && (unsigned char)raw[1] == 0xBB && (unsigned char)raw[2] == 0xBF) {
		bom = "\xEF\xBB\xBF";
		raw += 3;
	}
	char *content = normalize_lf(raw);
	size_t ne = yyjson_mut_arr_size(edits);
	char **olds = calloc(ne, sizeof(char *)), **news = calloc(ne, sizeof(char *));
	repl_t *r = calloc(ne, sizeof(repl_t));
	char *base = NULL, *result = NULL, *final = NULL;
	for (size_t i = 0; i < ne; i++) {
		yyjson_mut_val *e = yyjson_mut_arr_get(edits, i);
		const char *o = mstr(e, "oldText"), *n = mstr(e, "newText");
		olds[i] = normalize_lf(o ? o : "");
		news[i] = normalize_lf(n ? n : "");
		if (!*olds[i]) {
			*err = ne == 1 ? xasprintf("oldText must not be empty in %s.", path) : xasprintf("edits[%zu].oldText must not be empty in %s.", i, path);
			goto out;
		}
	}
	bool fuzzy = false;
	for (size_t i = 0; i < ne; i++)
		if (!strstr(content, olds[i])) fuzzy = true;
	base = fuzzy ? fuzzy_normalize(content) : xstrdup(content);
	for (size_t i = 0; i < ne; i++) {
		const char *hit = strstr(base, olds[i]);
		size_t mlen = strlen(olds[i]);
		char *fo = NULL;
		if (!hit) {
			fo = fuzzy_normalize(olds[i]);
			hit = strstr(base, fo);
			mlen = strlen(fo);
		}
		if (!hit) {
			*err = ne == 1 ? xasprintf("Could not find the exact text in %s. The old text must match exactly including all whitespace and newlines.", path)
			               : xasprintf("Could not find edits[%zu] in %s. The oldText must match exactly including all whitespace and newlines.", i, path);
			free(fo);
			goto out;
		}
		char *fb = fuzzy_normalize(base), *fn = fo ? xstrdup(fo) : fuzzy_normalize(olds[i]);
		size_t occ = count_occ(fb, fn);
		free(fb);
		free(fn);
		free(fo);
		if (occ > 1) {
			*err = ne == 1 ? xasprintf("Found %zu occurrences of the text in %s. The text must be unique. Please provide more context to make it unique.", occ, path)
			               : xasprintf("Found %zu occurrences of edits[%zu] in %s. Each oldText must be unique. Please provide more context to make it unique.", occ, i, path);
			goto out;
		}
		r[i] = (repl_t){(size_t)(hit - base), mlen, news[i], (int)i};
	}
	qsort(r, ne, sizeof(repl_t), repl_cmp);
	for (size_t i = 1; i < ne; i++)
		if (r[i - 1].idx + r[i - 1].len > r[i].idx) {
			*err = xasprintf("edits[%d] and edits[%d] overlap in %s. Merge them into one edit or target disjoint regions.", r[i - 1].edit, r[i].edit, path);
			goto out;
		}
	repl_t *final_r = r;
	size_t nfinal = ne;
	repl_t *widened = NULL;
	if (fuzzy) {
		size_t nol, nbl;
		span_t *ol = line_spans(content, &nol), *bl = line_spans(base, &nbl);
		if (nol != nbl) {
			*err = xstrdup("Cannot preserve unchanged lines because the base content has a different line count.");
			free(ol);
			free(bl);
			goto out;
		}
		widened = calloc(ne, sizeof(repl_t));
		size_t *gs = calloc(ne, sizeof(size_t)), *ge = calloc(ne, sizeof(size_t)), *gf = calloc(ne + 1, sizeof(size_t));
		size_t ng = 0;
		for (size_t i = 0; i < ne; i++) {
			size_t st = r[i].idx, en = r[i].idx + r[i].len, sl, el;
			for (sl = 0; sl < nbl && !(st >= bl[sl].start && st < bl[sl].end); sl++) {}
			for (el = sl; el < nbl && bl[el].end < en; el++) {}
			if (sl >= nbl || el >= nbl) {
				*err = xstrdup("Replacement range is outside the base content.");
				free(ol), free(bl), free(widened), free(gs), free(ge), free(gf);
				goto out;
			}
			el++;
			if (ng && sl < ge[ng - 1]) {
				if (el > ge[ng - 1]) ge[ng - 1] = el;
			} else {
				gs[ng] = sl, ge[ng] = el, gf[ng] = i;
				ng++;
			}
		}
		gf[ng] = ne;
		for (size_t g = 0; g < ng; g++) {
			size_t bs = bl[gs[g]].start, be = bl[ge[g] - 1].end;
			char *seg = xstrndup(base + bs, be - bs);
			char *nt = apply_repls(seg, be - bs, r + gf[g], gf[g + 1] - gf[g], bs);
			free(seg);
			widened[g] = (repl_t){ol[gs[g]].start, ol[ge[g] - 1].end - ol[gs[g]].start, nt, 0};
		}
		free(gs), free(ge), free(gf);
		free(ol);
		free(bl);
		final_r = widened;
		nfinal = ng;
	}
	result = apply_repls(content, strlen(content), final_r, nfinal, 0);
	if (!strcmp(result, content)) {
		*err = ne == 1 ? xasprintf("No changes made to %s. The replacement produced identical content. This might indicate an issue with special characters or the text not existing as expected.", path)
		               : xasprintf("No changes made to %s. The replacements produced identical content.", path);
	} else {
		char *body = strcmp(content, raw) == 0 ? xstrdup(result) : apply_to_original(raw, final_r, nfinal);
		final = xasprintf("%s%s", bom, body);
		free(body);
	}
	if (widened) {
		for (size_t i = 0; i < nfinal; i++) free(widened[i].new_text);
		free(widened);
	}
out:
	for (size_t i = 0; i < ne; i++) {
		free(olds[i]);
		free(news[i]);
	}
	free(olds);
	free(news);
	free(r);
	free(base);
	free(result);
	free(content);
	return final;
}
