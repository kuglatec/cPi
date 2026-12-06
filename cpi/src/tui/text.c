// Display width, ANSI-aware wrapping, markdown rendering (md4c).
#include <md4c.h>
#include <stdarg.h>
#include <stdlib.h>
#include <string.h>
#include <utf8proc.h>

#include "tui.h"

void lines_push(lines_t *l, char *s) {
	if (l->n == l->cap) l->v = xrealloc(l->v, sizeof(char *) * (l->cap = l->cap ? l->cap * 2 : 32));
	l->v[l->n++] = s;
}
void lines_pushf(lines_t *l, const char *fmt, ...) {
	va_list ap;
	va_start(ap, fmt);
	char *s = NULL;
	if (vasprintf(&s, fmt, ap) < 0) die("oom");
	va_end(ap);
	lines_push(l, s);
}
void lines_free(lines_t *l) {
	for (size_t i = 0; i < l->n; i++) free(l->v[i]);
	free(l->v);
	memset(l, 0, sizeof *l);
}

// length of an escape sequence at p (0 if none)
static size_t esc_len(const char *p) {
	if (p[0] != '\x1b') return 0;
	if (p[1] == '[') {
		size_t i = 2;
		while (p[i] && !(p[i] >= 0x40 && p[i] <= 0x7e)) i++;
		return p[i] ? i + 1 : i;
	}
	if (p[1] == ']') { // OSC ... BEL or ST
		size_t i = 2;
		while (p[i] && p[i] != '\a' && !(p[i] == '\x1b' && p[i + 1] == '\\')) i++;
		return p[i] == '\a' ? i + 1 : p[i] ? i + 2 : i;
	}
	return p[1] ? 2 : 1;
}

static int cp_width(utf8proc_int32_t c) {
	if (c < 32 || c == 0x7f) return 0;
	int w = utf8proc_charwidth(c);
	return w < 0 ? 0 : w;
}

int text_width(const char *s) {
	int w = 0;
	while (*s) {
		size_t e = esc_len(s);
		if (e) {
			s += e;
			continue;
		}
		utf8proc_int32_t c;
		utf8proc_ssize_t n = utf8proc_iterate((const utf8proc_uint8_t *)s, -1, &c);
		if (n <= 0) {
			s++;
			w++;
			continue;
		}
		if (c == '\t') w += 4;
		else w += cp_width(c);
		s += n;
	}
	return w;
}

char *pad_to(const char *s, int width) {
	int w = text_width(s);
	sb_t b = {0};
	sb_puts(&b, s);
	for (; w < width; w++) sb_putc(&b, ' ');
	return sb_take(&b);
}

char *truncate_to(const char *s, int width) {
	sb_t b = {0};
	int w = 0;
	while (*s) {
		size_t e = esc_len(s);
		if (e) {
			sb_putn(&b, s, e);
			s += e;
			continue;
		}
		utf8proc_int32_t c;
		utf8proc_ssize_t n = utf8proc_iterate((const utf8proc_uint8_t *)s, -1, &c);
		if (n <= 0) n = 1, c = '?';
		int cw = c == '\t' ? 4 : cp_width(c);
		if (w + cw > width) {
			if (width > 0 && w + 1 <= width) {
				// leave room for ellipsis already accounted by caller
			}
			break;
		}
		if (c == '\t') sb_puts(&b, "    ");
		else sb_putn(&b, s, (size_t)n);
		w += cw;
		s += n;
	}
	sb_puts(&b, RST);
	return sb_take(&b);
}

// Wrap keeping SGR state: track the active SGR sequences since the last reset.
void wrap_ansi(lines_t *out, const char *line, int width, const char *prefix) {
	if (width < 4) width = 4;
	int pw = prefix ? text_width(prefix) : 0;
	int avail = width - pw;
	if (avail < 4) avail = 4;
	sb_t cur = {0}, state = {0};
	int w = 0;
	size_t last_space = (size_t)-1; // byte index in cur after a space
	int width_at_space = 0;
	const char *s = line;
	while (1) {
		if (!*s) break;
		size_t e = esc_len(s);
		if (e) {
			sb_putn(&cur, s, e);
			if (s[1] == '[' && s[e - 1] == 'm') {
				if (e == 4 && s[2] == '0') sb_free(&state);
				else if (e == 3) sb_free(&state);
				else sb_putn(&state, s, e);
			}
			s += e;
			continue;
		}
		utf8proc_int32_t c;
		utf8proc_ssize_t n = utf8proc_iterate((const utf8proc_uint8_t *)s, -1, &c);
		if (n <= 0) n = 1, c = '?';
		int cw = c == '\t' ? 4 : cp_width(c);
		if (w + cw > avail) {
			// break: at last space if reasonable, else hard
			char *carry = NULL;
			if (last_space != (size_t)-1 && last_space > 0 && width_at_space > avail / 3) {
				carry = xstrdup(cur.s + last_space);
				cur.len = last_space;
				cur.s[cur.len] = 0;
				// trim trailing spaces
				while (cur.len && cur.s[cur.len - 1] == ' ') cur.s[--cur.len] = 0;
			}
			lines_pushf(out, "%s%s" RST, prefix ? prefix : "", cur.s ? cur.s : "");
			sb_free(&cur);
			if (state.s) sb_puts(&cur, state.s);
			w = 0;
			if (carry) {
				const char *cp = carry;
				while (*cp == ' ') cp++;
				sb_puts(&cur, cp);
				w = text_width(cp);
				free(carry);
			}
			last_space = (size_t)-1;
			if (c == ' ') {
				s += n;
				continue;
			}
		}
		if (c == '\t') sb_puts(&cur, "    ");
		else sb_putn(&cur, s, (size_t)n);
		w += cw;
		if (c == ' ') {
			last_space = cur.len;
			width_at_space = w;
		}
		s += n;
	}
	lines_pushf(out, "%s%s" RST, prefix ? prefix : "", cur.s ? cur.s : "");
	sb_free(&cur);
	sb_free(&state);
}

// ---------------------------------------------------------------- markdown

typedef struct {
	lines_t *out;
	int width;
	sb_t para;     // current inline text with SGR
	sb_t prefix;   // quote / list prefix for the current block
	int list_depth;
	int ol_index[16];
	bool ordered[16];
	bool in_code;
	char *code_lang;
	sb_t code;
	int heading;
	bool pending_item; // first line of a list item uses the bullet
	char bullet[32];
	int quote;
	bool in_table;
	sb_t row;
	int cells;
	bool first_block;
} mdst;

static void blank_line(mdst *m) {
	if (m->out->n && m->out->v[m->out->n - 1][0] && strcmp(m->out->v[m->out->n - 1], RST)) lines_push(m->out, xstrdup(""));
}

static char *cur_prefix(mdst *m, bool first) {
	sb_t b = {0};
	for (int i = 0; i < m->quote; i++) sb_printf(&b, "%s│ " RST, fg(R_mdQuoteBorder));
	for (int i = 0; i < m->list_depth - 1; i++) sb_puts(&b, "  ");
	if (m->list_depth) {
		if (first) sb_puts(&b, m->bullet);
		else for (int i = text_width(m->bullet); i > 0; i--) sb_putc(&b, ' ');
	}
	return sb_take(&b);
}

static void flush_para(mdst *m) {
	if (!m->para.len) return;
	char *first = cur_prefix(m, m->pending_item), *rest = cur_prefix(m, false);
	lines_t tmp = {0};
	wrap_ansi(&tmp, m->para.s, m->width - text_width(first), NULL);
	for (size_t i = 0; i < tmp.n; i++) {
		lines_pushf(m->out, "%s%s", i == 0 ? first : rest, tmp.v[i]);
		free(tmp.v[i]);
	}
	free(tmp.v);
	free(first);
	free(rest);
	m->pending_item = false;
	sb_free(&m->para);
}

static int enter_block(MD_BLOCKTYPE t, void *detail, void *ud) {
	mdst *m = ud;
	switch (t) {
	case MD_BLOCK_P:
		if (!m->list_depth && !m->first_block) blank_line(m);
		break;
	case MD_BLOCK_H:
		if (!m->first_block) blank_line(m);
		m->heading = (int)((MD_BLOCK_H_DETAIL *)detail)->level;
		sb_printf(&m->para, "%s%s", fg(R_mdHeading), BOLD);
		if (m->heading <= 2) {
		} else {
			for (int i = 0; i < m->heading; i++) sb_putc(&m->para, '#');
			sb_putc(&m->para, ' ');
		}
		break;
	case MD_BLOCK_QUOTE:
		flush_para(m);
		if (!m->first_block) blank_line(m);
		m->quote++;
		break;
	case MD_BLOCK_UL:
	case MD_BLOCK_OL:
		flush_para(m);
		if (!m->list_depth && !m->first_block) blank_line(m);
		if (m->list_depth < 15) {
			m->list_depth++;
			m->ordered[m->list_depth] = t == MD_BLOCK_OL;
			m->ol_index[m->list_depth] = t == MD_BLOCK_OL ? (int)((MD_BLOCK_OL_DETAIL *)detail)->start : 0;
		}
		break;
	case MD_BLOCK_LI: {
		flush_para(m);
		MD_BLOCK_LI_DETAIL *li = detail;
		if (li->is_task) snprintf(m->bullet, sizeof m->bullet, "%s%s " RST, fg(R_mdListBullet), (li->task_mark == 'x' || li->task_mark == 'X') ? "[x]" : "[ ]");
		else if (m->ordered[m->list_depth]) snprintf(m->bullet, sizeof m->bullet, "%s%d. " RST, fg(R_mdListBullet), m->ol_index[m->list_depth]++);
		else snprintf(m->bullet, sizeof m->bullet, "%s- " RST, fg(R_mdListBullet));
		m->pending_item = true;
		break;
	}
	case MD_BLOCK_CODE: {
		flush_para(m);
		if (!m->first_block) blank_line(m);
		m->in_code = true;
		MD_BLOCK_CODE_DETAIL *cd = detail;
		free(m->code_lang);
		m->code_lang = cd->lang.size ? xstrndup(cd->lang.text, cd->lang.size) : NULL;
		break;
	}
	case MD_BLOCK_HR:
		flush_para(m);
		if (!m->first_block) blank_line(m);
		{
			sb_t b = {0};
			sb_puts(&b, fg(R_mdHr));
			for (int i = 0; i < m->width && i < 80; i++) sb_puts(&b, "─");
			sb_puts(&b, RST);
			lines_push(m->out, sb_take(&b));
		}
		break;
	case MD_BLOCK_TABLE:
		flush_para(m);
		if (!m->first_block) blank_line(m);
		m->in_table = true;
		break;
	case MD_BLOCK_TR:
		sb_free(&m->row);
		m->cells = 0;
		break;
	case MD_BLOCK_TH:
	case MD_BLOCK_TD:
		if (m->cells++) sb_printf(&m->row, " %s│" RST " ", fg(R_mdCodeBlockBorder));
		if (t == MD_BLOCK_TH) sb_puts(&m->row, BOLD);
		break;
	default: break;
	}
	m->first_block = false;
	return 0;
}

static int leave_block(MD_BLOCKTYPE t, void *detail, void *ud) {
	(void)detail;
	mdst *m = ud;
	switch (t) {
	case MD_BLOCK_P: flush_para(m); break;
	case MD_BLOCK_H:
		sb_puts(&m->para, RST);
		flush_para(m);
		m->heading = 0;
		break;
	case MD_BLOCK_QUOTE:
		flush_para(m);
		m->quote--;
		break;
	case MD_BLOCK_UL:
	case MD_BLOCK_OL:
		flush_para(m);
		if (m->list_depth) m->list_depth--;
		break;
	case MD_BLOCK_LI: flush_para(m); break;
	case MD_BLOCK_CODE: {
		m->in_code = false;
		char *qp = cur_prefix(m, false);
		lines_pushf(m->out, "%s%s```%s" RST, qp, fg(R_mdCodeBlockBorder), m->code_lang ? m->code_lang : "");
		char *code = m->code.s ? m->code.s : xstrdup("");
		size_t cl = strlen(code);
		if (cl && code[cl - 1] == '\n') code[cl - 1] = 0;
		char *p = code, *save = NULL;
		(void)save;
		while (p) {
			char *nl = strchr(p, '\n');
			if (nl) *nl = 0;
			char *styled = xasprintf("%s%s%s", fg(R_mdCodeBlock), p, RST);
			char *pre = xasprintf("%s  ", qp);
			lines_t tmp = {0};
			wrap_ansi(&tmp, styled, m->width, pre);
			for (size_t i = 0; i < tmp.n; i++) lines_push(m->out, tmp.v[i]);
			free(tmp.v);
			free(styled);
			free(pre);
			p = nl ? nl + 1 : NULL;
		}
		lines_pushf(m->out, "%s%s```" RST, qp, fg(R_mdCodeBlockBorder));
		free(qp);
		if (m->code.s) sb_free(&m->code);
		else free(code);
		break;
	}
	case MD_BLOCK_TH:
	case MD_BLOCK_TD:
		sb_puts(&m->row, RST);
		break;
	case MD_BLOCK_TR: {
		char *qp = cur_prefix(m, false);
		lines_t tmp = {0};
		wrap_ansi(&tmp, m->row.s ? m->row.s : "", m->width, qp);
		for (size_t i = 0; i < tmp.n; i++) lines_push(m->out, tmp.v[i]);
		free(tmp.v);
		free(qp);
		sb_free(&m->row);
		break;
	}
	case MD_BLOCK_TABLE: m->in_table = false; break;
	default: break;
	}
	return 0;
}

static sb_t *target(mdst *m) { return m->in_table ? &m->row : &m->para; }

static const char *base_style(mdst *m) { return m->heading ? fg(R_mdHeading) : ""; }

static int enter_span(MD_SPANTYPE t, void *detail, void *ud) {
	mdst *m = ud;
	sb_t *b = target(m);
	switch (t) {
	case MD_SPAN_EM: sb_puts(b, ITAL); break;
	case MD_SPAN_STRONG: sb_puts(b, BOLD); break;
	case MD_SPAN_DEL: sb_puts(b, STRIKE); break;
	case MD_SPAN_CODE: sb_puts(b, fg(R_mdCode)); break;
	case MD_SPAN_A: sb_printf(b, "%s%s", fg(R_mdLink), UNDL); break;
	default: break;
	}
	(void)detail;
	return 0;
}
static int leave_span(MD_SPANTYPE t, void *detail, void *ud) {
	mdst *m = ud;
	sb_t *b = target(m);
	if (t == MD_SPAN_A) {
		MD_SPAN_A_DETAIL *a = detail;
		sb_puts(b, RST);
		sb_puts(b, base_style(m));
		if (a->href.size && !(a->href.size > 7 && !strncmp(a->href.text, "mailto:", 7))) {
			sb_printf(b, " %s(", fg(R_mdLinkUrl));
			sb_putn(b, a->href.text, a->href.size);
			sb_printf(b, ")" RST "%s", base_style(m));
		}
		return 0;
	}
	if (t == MD_SPAN_EM || t == MD_SPAN_STRONG || t == MD_SPAN_DEL || t == MD_SPAN_CODE) {
		sb_puts(b, RST);
		sb_puts(b, base_style(m));
		if (m->heading) sb_puts(b, BOLD);
	}
	return 0;
}
static int text_cb(MD_TEXTTYPE t, const MD_CHAR *txt, MD_SIZE size, void *ud) {
	mdst *m = ud;
	if (m->in_code) {
		sb_putn(&m->code, txt, size);
		return 0;
	}
	sb_t *b = target(m);
	switch (t) {
	case MD_TEXT_BR:
	case MD_TEXT_SOFTBR:
		if (t == MD_TEXT_BR && !m->in_table) {
			flush_para(m);
			sb_puts(&m->para, base_style(m));
		} else sb_putc(b, ' ');
		break;
	case MD_TEXT_ENTITY:
		if (size == 5 && !memcmp(txt, "&amp;", 5)) sb_putc(b, '&');
		else if (size == 4 && !memcmp(txt, "&lt;", 4)) sb_putc(b, '<');
		else if (size == 4 && !memcmp(txt, "&gt;", 4)) sb_putc(b, '>');
		else if (size == 6 && !memcmp(txt, "&quot;", 6)) sb_putc(b, '"');
		else if (size == 6 && !memcmp(txt, "&nbsp;", 6)) sb_putc(b, ' ');
		else sb_putn(b, txt, size);
		break;
	case MD_TEXT_NULLCHAR: break;
	default: sb_putn(b, txt, size);
	}
	return 0;
}

void render_markdown(lines_t *out, const char *md, int width) {
	mdst m = {.out = out, .width = width, .first_block = true};
	MD_PARSER p = {0};
	p.flags = MD_FLAG_TABLES | MD_FLAG_STRIKETHROUGH | MD_FLAG_TASKLISTS | MD_FLAG_PERMISSIVEAUTOLINKS | MD_FLAG_NOHTML;
	p.enter_block = enter_block;
	p.leave_block = leave_block;
	p.enter_span = enter_span;
	p.leave_span = leave_span;
	p.text = text_cb;
	md_parse(md, (MD_SIZE)strlen(md), &p, &m);
	flush_para(&m);
	// unterminated code block while streaming
	if (m.in_code && m.code.len) {
		lines_pushf(out, "%s```%s" RST, fg(R_mdCodeBlockBorder), m.code_lang ? m.code_lang : "");
		char *p2 = m.code.s;
		while (p2 && *p2) {
			char *nl = strchr(p2, '\n');
			if (nl) *nl = 0;
			lines_pushf(out, "  %s%s" RST, fg(R_mdCodeBlock), p2);
			p2 = nl ? nl + 1 : NULL;
		}
	}
	sb_free(&m.code);
	sb_free(&m.row);
	free(m.code_lang);
}
