// Interactive mode (inline/"regular" TUI): committed transcript in scrollback, live region at the bottom
// (streaming message, running tools, editor, footer). Key ids and keybindings.json match pi.
#include <ctype.h>
#include <fcntl.h>
#include <poll.h>
#include <signal.h>
#include <stdarg.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <sys/ioctl.h>
#include <sys/stat.h>
#include <sys/wait.h>
#include <termios.h>
#include <time.h>
#include <unistd.h>
#include <utf8proc.h>

#include "../agent.h"
#include "../auth.h"
#include "../bridge.h"
#include "../config.h"
#include "../http.h"
#include "../modes.h"
#include "../prompt.h"
#include "../session.h"
#include "../tools.h"
#include "tui.h"

// ---------------------------------------------------------------- terminal

static struct termios orig_tio;
static bool raw_on;
static volatile sig_atomic_t resized = 1;
static int W = 80, H = 24;

static void term_write(const char *s, size_t n) {
	while (n) {
		ssize_t w = write(1, s, n);
		if (w <= 0) return;
		s += w;
		n -= (size_t)w;
	}
}
static void out(const char *s) { term_write(s, strlen(s)); }

static void raw_enable(void) {
	if (raw_on) return;
	tcgetattr(0, &orig_tio);
	struct termios t = orig_tio;
	t.c_lflag &= ~(tcflag_t)(ECHO | ICANON | ISIG | IEXTEN);
	t.c_iflag &= ~(tcflag_t)(IXON | ICRNL | INLCR | BRKINT | ISTRIP);
	t.c_cc[VMIN] = 0;
	t.c_cc[VTIME] = 0;
	tcsetattr(0, TCSANOW, &t);
	out("\x1b[?2004h\x1b[>1u"); // bracketed paste, kitty keyboard (disambiguate)
	raw_on = true;
}
static void raw_disable(void) {
	if (!raw_on) return;
	out("\x1b[<u\x1b[?2004l\x1b[?25h");
	tcsetattr(0, TCSANOW, &orig_tio);
	raw_on = false;
}
static void on_winch(int s) {
	(void)s;
	resized = 1;
}
static void update_size(void) {
	struct winsize ws;
	if (ioctl(1, TIOCGWINSZ, &ws) == 0 && ws.ws_col) {
		W = ws.ws_col;
		H = ws.ws_row;
	}
	resized = 0;
}

// ---------------------------------------------------------------- keys

typedef struct {
	char id[40];   // pi key id: "ctrl+c", "shift+enter", "a", ...
	char text[64]; // printable text (utf-8) or paste content pointer marker
	char *paste;   // bracketed paste content (owned)
} key_t_;

static sb_t inq; // pending input bytes

static void read_input(int timeout_ms) {
	struct pollfd pf = {.fd = 0, .events = POLLIN};
	if (poll(&pf, 1, timeout_ms) <= 0) return;
	char buf[4096];
	ssize_t n = read(0, buf, sizeof buf);
	if (n > 0) sb_putn(&inq, buf, (size_t)n);
}

static void consume(size_t n) {
	memmove(inq.s, inq.s + n, inq.len - n);
	inq.len -= n;
	inq.s[inq.len] = 0;
}

static void mods_prefix(char *dst, size_t cap, int mods, const char *base) {
	// kitty modifier encoding: 1 + (shift 1, alt 2, ctrl 4, super 8)
	int m = mods > 0 ? mods - 1 : 0;
	snprintf(dst, cap, "%s%s%s%s", (m & 4) ? "ctrl+" : "", (m & 2) ? "alt+" : "", (m & 1) ? "shift+" : "", base);
}

static const char *cp_name(int cp, char *buf) {
	switch (cp) {
	case 13: return "enter";
	case 9: return "tab";
	case 27: return "escape";
	case 127: return "backspace";
	case 8: return "backspace";
	case 32: return "space";
	}
	if (cp > 32 && cp < 127) {
		buf[0] = (char)tolower(cp);
		buf[1] = 0;
		return buf;
	}
	return NULL;
}

// parse one key from inq; returns false if incomplete
static bool next_key(key_t_ *k) {
	memset(k, 0, sizeof *k);
	if (!inq.len) return false;
	unsigned char *s = (unsigned char *)inq.s;
	size_t n = inq.len;
	if (s[0] == 0x1b) {
		if (n == 1) {
			// lone ESC: wait briefly for a sequence
			read_input(25);
			s = (unsigned char *)inq.s;
			n = inq.len;
			if (n == 1) {
				strcpy(k->id, "escape");
				consume(1);
				return true;
			}
		}
		if (n >= 6 && !memcmp(s, "\x1b[200~", 6)) {
			char *end;
			while (!(end = strstr(inq.s, "\x1b[201~"))) {
				size_t before = inq.len;
				read_input(200);
				if (inq.len == before) break;
			}
			end = strstr(inq.s, "\x1b[201~");
			size_t plen = end ? (size_t)(end - inq.s) - 6 : inq.len - 6;
			k->paste = xstrndup(inq.s + 6, plen);
			strcpy(k->id, "paste");
			consume(end ? plen + 12 : inq.len);
			return true;
		}
		if (s[1] == '[' || s[1] == 'O') {
			size_t i = 2;
			while (i < n && !(s[i] >= 0x40 && s[i] <= 0x7e)) i++;
			if (i >= n) {
				read_input(25);
				if (inq.len == n) {
					consume(n);
					return false;
				}
				return next_key(k);
			}
			char final = (char)s[i];
			char params[32] = {0};
			size_t pl = i - 2 < 31 ? i - 2 : 31;
			memcpy(params, s + 2, pl);
			int a = 0, b = 1;
			sscanf(params, "%d;%d", &a, &b);
			const char *base = NULL;
			char tmp[8];
			if (final == 'u') {
				base = cp_name(a, tmp);
				if (!base && a > 0) {
					// printable with modifiers
					if (b <= 2 && a >= 32) {
						char enc[8] = {0};
						int c = a;
						if (c < 0x80) enc[0] = (char)c;
						else if (c < 0x800) enc[0] = (char)(0xC0 | (c >> 6)), enc[1] = (char)(0x80 | (c & 0x3F));
						else if (c < 0x10000) enc[0] = (char)(0xE0 | (c >> 12)), enc[1] = (char)(0x80 | ((c >> 6) & 0x3F)), enc[2] = (char)(0x80 | (c & 0x3F));
						else enc[0] = (char)(0xF0 | (c >> 18)), enc[1] = (char)(0x80 | ((c >> 12) & 0x3F)), enc[2] = (char)(0x80 | ((c >> 6) & 0x3F)), enc[3] = (char)(0x80 | (c & 0x3F));
						strcpy(k->text, enc);
						strcpy(k->id, enc);
						consume(i + 1);
						return true;
					}
					base = "?";
				}
				if (base && strlen(base) == 1 && b == 2) { // shift+letter -> uppercase text
					k->text[0] = (char)toupper(base[0]);
					strcpy(k->id, k->text);
					consume(i + 1);
					return true;
				}
			} else if (final == '~') {
				switch (a) {
				case 1: case 7: base = "home"; break;
				case 4: case 8: base = "end"; break;
				case 2: base = "insert"; break;
				case 3: base = "delete"; break;
				case 5: base = "pageUp"; break;
				case 6: base = "pageDown"; break;
				case 27: { // xterm modifyOtherKeys: CSI 27;mods;code~
					int m2 = 1, code = 0;
					sscanf(params, "27;%d;%d", &m2, &code);
					base = cp_name(code, tmp);
					b = m2;
					break;
				}
				}
			} else {
				switch (final) {
				case 'A': base = "up"; break;
				case 'B': base = "down"; break;
				case 'C': base = "right"; break;
				case 'D': base = "left"; break;
				case 'H': base = "home"; break;
				case 'F': base = "end"; break;
				case 'Z': base = "tab"; b = 2; break;
				}
				if (!strchr(params, ';')) b = (final == 'Z') ? 2 : 1;
			}
			if (base) mods_prefix(k->id, sizeof k->id, b, base);
			consume(i + 1);
			return base != NULL;
		}
		// alt+key
		if (s[1] == '\r') strcpy(k->id, "alt+enter");
		else if (s[1] == 127) strcpy(k->id, "alt+backspace");
		else if (s[1] >= 32 && s[1] < 127) snprintf(k->id, sizeof k->id, "alt+%c", s[1]);
		else strcpy(k->id, "escape");
		consume(k->id[0] == 'e' ? 1 : 2);
		return true;
	}
	if (s[0] < 32 || s[0] == 127) {
		switch (s[0]) {
		case '\r': strcpy(k->id, "enter"); break;
		case '\n': strcpy(k->id, "ctrl+j"); break;
		case '\t': strcpy(k->id, "tab"); break;
		case 127: case 8: strcpy(k->id, "backspace"); break;
		case 0: strcpy(k->id, "ctrl+space"); break;
		case 0x1f: strcpy(k->id, "ctrl+-"); break;
		case 0x1d: strcpy(k->id, "ctrl+]"); break;
		default: snprintf(k->id, sizeof k->id, "ctrl+%c", s[0] + 'a' - 1);
		}
		consume(1);
		return true;
	}
	// utf-8 text run (one codepoint)
	size_t cl = s[0] < 0x80 ? 1 : s[0] < 0xE0 ? 2 : s[0] < 0xF0 ? 3 : 4;
	if (cl > n) {
		read_input(25);
		if (inq.len < cl) {
			consume(inq.len);
			return false;
		}
	}
	memcpy(k->text, inq.s, cl);
	k->text[cl] = 0;
	strcpy(k->id, k->text);
	consume(cl);
	return true;
}

// ---------------------------------------------------------------- keybindings

typedef struct {
	const char *action;
	const char *keys[4];
} binding_t;

static binding_t BINDINGS[] = {
    {"app.interrupt", {"escape"}},
    {"app.clear", {"ctrl+c"}},
    {"app.exit", {"ctrl+d"}},
    {"app.suspend", {"ctrl+z"}},
    {"app.thinking.cycle", {"shift+tab"}},
    {"app.model.cycleForward", {"ctrl+p"}},
    {"app.model.cycleBackward", {"ctrl+shift+p"}},
    {"app.model.select", {"ctrl+l"}},
    {"app.tools.expand", {"ctrl+o"}},
    {"app.thinking.toggle", {"ctrl+t"}},
    {"app.editor.external", {"ctrl+g"}},
    {"app.message.copy", {"ctrl+x"}},
    {"app.message.followUp", {"alt+enter"}},
    {"app.message.dequeue", {"alt+up"}},
    {"app.session.new", {NULL}},
    {"app.session.tree", {NULL}},
    {"app.session.fork", {NULL}},
    {"app.session.resume", {NULL}},
    {"tui.editor.cursorUp", {"up"}},
    {"tui.editor.cursorDown", {"down"}},
    {"tui.editor.cursorLeft", {"left", "ctrl+b"}},
    {"tui.editor.cursorRight", {"right", "ctrl+f"}},
    {"tui.editor.cursorWordLeft", {"alt+left", "ctrl+left", "alt+b"}},
    {"tui.editor.cursorWordRight", {"alt+right", "ctrl+right", "alt+f"}},
    {"tui.editor.cursorLineStart", {"home", "ctrl+a"}},
    {"tui.editor.cursorLineEnd", {"end", "ctrl+e"}},
    {"tui.editor.deleteCharBackward", {"backspace"}},
    {"tui.editor.deleteCharForward", {"delete", "ctrl+d"}},
    {"tui.editor.deleteWordBackward", {"ctrl+w", "alt+backspace"}},
    {"tui.editor.deleteWordForward", {"alt+d", "alt+delete"}},
    {"tui.editor.deleteToLineStart", {"ctrl+u"}},
    {"tui.editor.deleteToLineEnd", {"ctrl+k"}},
    {"tui.editor.yank", {"ctrl+y"}},
    {"tui.editor.undo", {"ctrl+-"}},
    {"tui.input.newLine", {"shift+enter", "ctrl+j"}},
    {"tui.input.submit", {"enter"}},
    {"tui.input.tab", {"tab"}},
    {"tui.select.up", {"up"}},
    {"tui.select.down", {"down"}},
    {"tui.select.confirm", {"enter"}},
    {"tui.select.cancel", {"escape", "ctrl+c"}},
    {NULL, {NULL}},
};

// normalize "shift+ctrl+p" -> "ctrl+shift+p"; lowercase
static void norm_key(const char *in, char *out, size_t cap) {
	bool c = strcasestr(in, "ctrl+") != NULL, a = strcasestr(in, "alt+") != NULL, s = strcasestr(in, "shift+") != NULL;
	const char *base = strrchr(in, '+');
	base = base && base[1] ? base + 1 : in;
	if (!strcmp(in, "+")) base = "+";
	char lb[32];
	snprintf(lb, sizeof lb, "%s", base);
	if (strlen(lb) > 1)
		for (char *p = lb; *p; p++) *p = (char)tolower((unsigned char)*p);
	if (!strcasecmp(lb, "pageup")) strcpy(lb, "pageUp");
	if (!strcasecmp(lb, "pagedown")) strcpy(lb, "pageDown");
	if (!strcmp(lb, "esc")) strcpy(lb, "escape");
	if (!strcmp(lb, "return")) strcpy(lb, "enter");
	snprintf(out, cap, "%s%s%s%s", c ? "ctrl+" : "", a ? "alt+" : "", s ? "shift+" : "", lb);
}

static void load_keybindings(void) {
	char *p = path_join(G.agent_dir, "keybindings.json");
	char *s = read_file(p, NULL);
	free(p);
	if (!s) return;
	yyjson_doc *d = yyjson_read(s, strlen(s), YYJSON_READ_ALLOW_COMMENTS | YYJSON_READ_ALLOW_TRAILING_COMMAS);
	free(s);
	if (!d) return;
	yyjson_val *root = yyjson_doc_get_root(d), *k, *v;
	size_t i, n;
	yyjson_obj_foreach(root, i, n, k, v) {
		for (binding_t *b = BINDINGS; b->action; b++) {
			if (strcmp(b->action, yyjson_get_str(k))) continue;
			memset(b->keys, 0, sizeof b->keys);
			if (yyjson_is_str(v)) b->keys[0] = xstrdup(yyjson_get_str(v));
			else if (yyjson_is_arr(v)) {
				size_t j, m;
				yyjson_val *x;
				yyjson_arr_foreach(v, j, m, x) if (j < 4 && yyjson_is_str(x)) b->keys[j] = xstrdup(yyjson_get_str(x));
			}
		}
	}
	// keep d alive? strings were copied
	yyjson_doc_free(d);
}

static bool is(const key_t_ *k, const char *action) {
	for (binding_t *b = BINDINGS; b->action; b++) {
		if (strcmp(b->action, action)) continue;
		for (int i = 0; i < 4 && b->keys[i]; i++) {
			char nk[48];
			norm_key(b->keys[i], nk, sizeof nk);
			if (!strcmp(nk, k->id)) return true;
		}
		return false;
	}
	return false;
}

static const char *key_for(const char *action) {
	for (binding_t *b = BINDINGS; b->action; b++)
		if (!strcmp(b->action, action)) return b->keys[0] ? b->keys[0] : "";
	return "";
}

// ---------------------------------------------------------------- editor

typedef struct {
	sb_t buf;
	size_t cur; // byte offset
	char **hist;
	size_t nhist;
	long hidx; // -1 = editing new
	char *kill;
	char *undo;
	size_t undo_cur;
} editor_t;

static editor_t E;

static void ed_snapshot(void) {
	free(E.undo);
	E.undo = xstrdup(E.buf.s ? E.buf.s : "");
	E.undo_cur = E.cur;
}
static const char *ed_text(void) { return E.buf.s ? E.buf.s : ""; }
static void ed_set(const char *t) {
	sb_free(&E.buf);
	sb_puts(&E.buf, t);
	E.cur = E.buf.len;
}
static void ed_insert(const char *t) {
	sb_t b = {0};
	sb_putn(&b, ed_text(), E.cur);
	sb_puts(&b, t);
	sb_puts(&b, ed_text() + E.cur);
	E.cur += strlen(t);
	sb_free(&E.buf);
	E.buf = b;
}
static void ed_delete(size_t from, size_t to) { // [from, to)
	if (to <= from) return;
	memmove(E.buf.s + from, E.buf.s + to, E.buf.len - to + 1);
	E.buf.len -= to - from;
	if (E.cur > to) E.cur -= to - from;
	else if (E.cur > from) E.cur = from;
}
static size_t prev_cp(size_t i) {
	if (!i) return 0;
	i--;
	while (i && ((unsigned char)E.buf.s[i] & 0xC0) == 0x80) i--;
	return i;
}
static size_t next_cp(size_t i) {
	if (i >= E.buf.len) return E.buf.len;
	i++;
	while (i < E.buf.len && ((unsigned char)E.buf.s[i] & 0xC0) == 0x80) i++;
	return i;
}
static bool word_ch(char c) { return isalnum((unsigned char)c) || c == '_' || (unsigned char)c >= 0x80; }
static size_t word_left(size_t i) {
	while (i && !word_ch(E.buf.s[i - 1])) i--;
	while (i && word_ch(E.buf.s[i - 1])) i--;
	return i;
}
static size_t word_right(size_t i) {
	while (i < E.buf.len && !word_ch(E.buf.s[i])) i++;
	while (i < E.buf.len && word_ch(E.buf.s[i])) i++;
	return i;
}
static size_t line_start(size_t i) {
	while (i && E.buf.s[i - 1] != '\n') i--;
	return i;
}
static size_t line_end(size_t i) {
	while (i < E.buf.len && E.buf.s[i] != '\n') i++;
	return i;
}
static void hist_add(const char *t) {
	if (!*t) return;
	if (E.nhist && !strcmp(E.hist[E.nhist - 1], t)) return;
	E.hist = xrealloc(E.hist, sizeof(char *) * (E.nhist + 1));
	E.hist[E.nhist++] = xstrdup(t);
}

// ---------------------------------------------------------------- live state

typedef struct {
	char *id, *name;
	yyjson_mut_val *args;
	sb_t partial;
	bool done, error;
	char *result;
} tool_view_t;

static struct {
	bool streaming;
	sb_t text, thinking;
	bool has_thinking;
	tool_view_t tools[32];
	int ntools;
	size_t committed; // lines of the streaming message already printed to scrollback
	char *status;     // transient status line (retry, compaction, notices)
	bool expanded;    // ctrl+o
	bool hide_thinking;
	int live_lines;   // lines currently drawn in the live region
	int cursor_row;   // row of cursor within live region
	double last_draw;
	double ctrl_c_at;
	// autocomplete
	char **ac;
	char **ac_desc;
	int nac, ac_sel;
	bool ac_open;
	const char *working;
	double started;
	char *ext_status[8][2]; // key, text from extensions (setStatus / setWidget)
} L;

static char *home_short(const char *p) {
	const char *home = getenv("HOME");
	if (home && str_starts(p, home)) return xasprintf("~%s", p + strlen(home));
	return xstrdup(p);
}

static char *fmt_tokens(double n) {
	if (n < 1000) return xasprintf("%.0f", n);
	if (n < 10000) return xasprintf("%.1fk", n / 1000);
	if (n < 1000000) return xasprintf("%.0fk", n / 1000);
	return xasprintf("%.1fM", n / 1e6);
}

static void footer(lines_t *o) {
	char *cwd = home_short(G.cwd);
	char *branch = NULL;
	char *head = path_join(G.cwd, ".git/HEAD");
	char *h = read_file(head, NULL);
	free(head);
	if (h && str_starts(h, "ref: refs/heads/")) {
		branch = str_trim(h + 16);
	}
	free(h);
	const char *name = session_name();
	sb_t l1 = {0};
	sb_printf(&l1, "%s%s", fg(R_dim), cwd);
	if (branch) sb_printf(&l1, " (%s)", branch);
	if (name) sb_printf(&l1, " • %s", name);
	sb_puts(&l1, RST);
	lines_push(o, truncate_to(l1.s, W));
	sb_free(&l1);
	free(cwd);
	free(branch);
	// usage totals
	double in = 0, outt = 0, cr = 0, cw = 0, cost = 0, ctx = 0;
	for (size_t i = 0; i < SES.n; i++) {
		yyjson_mut_val *m = mobj(SES.e[i].v, "message");
		if (!m || !mstr(m, "role") || strcmp(mstr(m, "role"), "assistant")) continue;
		yyjson_mut_val *u = mobj(m, "usage");
		in += yyjson_mut_get_num(mobj(u, "input"));
		outt += yyjson_mut_get_num(mobj(u, "output"));
		cr += yyjson_mut_get_num(mobj(u, "cacheRead"));
		cw += yyjson_mut_get_num(mobj(u, "cacheWrite"));
		cost += yyjson_mut_get_num(mobj(mobj(u, "cost"), "total"));
	}
	size_t n;
	yyjson_mut_val **msgs = session_llm_messages(&n);
	ctx = estimate_context_tokens(msgs, n);
	free(msgs);
	char *a = fmt_tokens(in), *b = fmt_tokens(outt), *c = fmt_tokens(cr), *d = fmt_tokens(cw), *cwin = fmt_tokens(A.model->context_window);
	sb_t left = {0};
	sb_printf(&left, "↑%s ↓%s", a, b);
	if (cr) sb_printf(&left, " R%s", c);
	if (cw) sb_printf(&left, " W%s", d);
	sb_printf(&left, " $%.3f %.1f%%/%s", cost, A.model->context_window ? 100 * ctx / A.model->context_window : 0, cwin);
	free(a), free(b), free(c), free(d), free(cwin);
	static const role_t tl[] = {R_thinkingOff, R_thinkingMinimal, R_thinkingLow, R_thinkingMedium, R_thinkingHigh, R_thinkingXhigh, R_thinkingMax};
	int ti = 0;
	for (int i = 0; THINKING_LEVELS[i]; i++)
		if (!strcmp(THINKING_LEVELS[i], A.thinking)) ti = i;
	char *right = A.model->reasoning ? xasprintf("%s/%s %s• %s" RST, A.model->provider, A.model->id, fg(tl[ti]), A.thinking)
	                                 : xasprintf("%s/%s", A.model->provider, A.model->id);
	int gap = W - text_width(left.s) - text_width(right);
	sb_t l2 = {0};
	sb_printf(&l2, "%s%s", fg(R_dim), left.s);
	for (int i = 0; i < (gap > 1 ? gap : 1); i++) sb_putc(&l2, ' ');
	sb_printf(&l2, "%s%s" RST, fg(R_dim), right);
	lines_push(o, truncate_to(l2.s, W));
	sb_free(&l2);
	sb_free(&left);
	free(right);
}

// editor box lines; sets *crow/*ccol to cursor position relative to first returned line
static void editor_lines(lines_t *o, int *crow, int *ccol) {
	const char *t = ed_text();
	bool bash = t[0] == '!';
	role_t border = bash ? R_bashMode : A.running ? R_borderMuted : R_border;
	sb_t top = {0};
	sb_puts(&top, fg(border));
	for (int i = 0; i < W; i++) sb_puts(&top, "─");
	sb_puts(&top, RST);
	lines_push(o, sb_take(&top));
	int inner = W - 1;
	if (inner < 10) inner = 10;
	// wrap logical lines by display width; track cursor
	*crow = 1;
	*ccol = 0;
	int row = 1;
	size_t pos = 0, len = strlen(t);
	bool cursor_placed = false;
	do {
		size_t le = pos;
		while (le < len && t[le] != '\n') le++;
		// split this logical line into chunks of inner width
		size_t cs = pos;
		do {
			int w = 0;
			size_t ce = cs;
			while (ce < le) {
				utf8proc_int32_t c;
				utf8proc_ssize_t k = utf8proc_iterate((const utf8proc_uint8_t *)t + ce, (utf8proc_ssize_t)(le - ce), &c);
				if (k <= 0) k = 1, c = '?';
				int cw = utf8proc_charwidth(c);
				if (cw < 0) cw = 0;
				if (w + cw > inner) break;
				w += cw;
				ce += (size_t)k;
			}
			char *chunk = xstrndup(t + cs, ce - cs);
			lines_pushf(o, " %s", chunk);
			if (!cursor_placed && E.cur >= cs && (E.cur < ce || (E.cur == ce && (ce == le)))) {
				char *pre = xstrndup(t + cs, E.cur - cs);
				*crow = row;
				*ccol = 1 + text_width(pre);
				free(pre);
				cursor_placed = true;
			}
			free(chunk);
			row++;
			cs = ce;
		} while (cs < le);
		pos = le + 1;
	} while (pos <= len);
	sb_t bot = {0};
	sb_puts(&bot, fg(border));
	for (int i = 0; i < W; i++) sb_puts(&bot, "─");
	sb_puts(&bot, RST);
	lines_push(o, sb_take(&bot));
}

// ---------------------------------------------------------------- rendering of messages

static void box_lines(lines_t *o, lines_t *content, role_t bgc) {
	// full-width background block with 1 col padding, blank line above
	lines_push(o, xstrdup(""));
	for (size_t i = 0; i < content->n; i++) {
		char *padded = pad_to(content->v[i], W - 2);
		lines_pushf(o, "%s %s%s " RST, bg(bgc), padded, bg(bgc));
		free(padded);
	}
}

static void render_user(lines_t *o, const char *text) {
	lines_t c = {0};
	char *styled = xasprintf("%s", text);
	const char *p = styled;
	while (p) {
		const char *nl = strchr(p, '\n');
		char *line = nl ? xstrndup(p, (size_t)(nl - p)) : xstrdup(p);
		char *s2 = xasprintf("%s%s", fg(R_userMessageText), line);
		// re-apply bg after resets inside wrap
		lines_t w = {0};
		wrap_ansi(&w, s2, W - 2, NULL);
		for (size_t i = 0; i < w.n; i++) {
			char *fixed = str_replace_all(w.v[i], RST, "");
			lines_push(&c, fixed);
			free(w.v[i]);
		}
		free(w.v);
		free(s2);
		free(line);
		p = nl ? nl + 1 : NULL;
	}
	free(styled);
	box_lines(o, &c, R_userMessageBg);
	lines_free(&c);
}

static void render_assistant_body(lines_t *o, const char *thinking, const char *text) {
	if (thinking && *thinking) {
		lines_push(o, xstrdup(""));
		if (L.hide_thinking) lines_pushf(o, " %s%sThinking..." RST, fg(R_thinkingText), ITAL);
		else {
			char *t = str_trim(thinking);
			const char *p = t;
			while (p) {
				const char *nl = strchr(p, '\n');
				char *line = nl ? xstrndup(p, (size_t)(nl - p)) : xstrdup(p);
				char *s = xasprintf("%s%s%s", fg(R_thinkingText), ITAL, line);
				wrap_ansi(o, s, W - 1, " ");
				free(s);
				free(line);
				p = nl ? nl + 1 : NULL;
			}
			free(t);
		}
	}
	if (text && *text) {
		lines_push(o, xstrdup(""));
		lines_t md = {0};
		render_markdown(&md, text, W - 2);
		for (size_t i = 0; i < md.n; i++) lines_pushf(o, " %s", md.v[i]);
		lines_free(&md);
	}
}

static void output_preview(lines_t *c, const char *text, int max_lines, bool from_end) {
	if (!text || !*text) return;
	lines_t raw = {0};
	const char *p = text;
	while (p) {
		const char *nl = strchr(p, '\n');
		char *line = nl ? xstrndup(p, (size_t)(nl - p)) : xstrdup(p);
		char *s = xasprintf("%s%s", fg(R_toolOutput), line);
		wrap_ansi(&raw, s, W - 2, NULL);
		free(s);
		free(line);
		p = nl ? nl + 1 : NULL;
	}
	while (raw.n && text_width(raw.v[raw.n - 1]) == 0) free(raw.v[--raw.n]);
	size_t n = raw.n, start = 0, end = n;
	bool cut = !L.expanded && (int)n > max_lines;
	if (cut) {
		if (from_end) start = n - (size_t)max_lines;
		else end = (size_t)max_lines;
	}
	if (cut && from_end) lines_pushf(c, "%s... (%zu earlier lines, %s to expand)" RST, fg(R_dim), start, key_for("app.tools.expand"));
	for (size_t i = start; i < end; i++) lines_push(c, xstrdup(raw.v[i]));
	if (cut && !from_end) lines_pushf(c, "%s... (%zu more lines, %s to expand)" RST, fg(R_dim), n - end, key_for("app.tools.expand"));
	lines_free(&raw);
}

static void render_tool(lines_t *o, const char *name, yyjson_mut_val *args, const char *result, bool done, bool error) {
	lines_t c = {0};
	const char *path = mstr(args, "path");
	char *title;
	if (!strcmp(name, "bash")) title = xasprintf("%s%s$ %s" RST, fg(R_toolTitle), BOLD, mstr(args, "command") ? mstr(args, "command") : "");
	else if (path) {
		yyjson_mut_val *off = mobj(args, "offset"), *lim = mobj(args, "limit");
		char range[64] = "";
		if (off || lim) {
			double a = yyjson_mut_is_num(off) ? yyjson_mut_get_num(off) : 1;
			if (yyjson_mut_is_num(lim)) snprintf(range, sizeof range, ":%g-%g", a, a + yyjson_mut_get_num(lim) - 1);
			else snprintf(range, sizeof range, ":%g", a);
		}
		char *hp = home_short(path);
		title = xasprintf("%s%s%s" RST " %s%s%s" RST, fg(R_toolTitle), BOLD, name, fg(R_accent), hp, range);
		free(hp);
	} else {
		char *js = mjson(args);
		title = xasprintf("%s%s%s" RST " %s%s" RST, fg(R_toolTitle), BOLD, name, fg(R_muted), js);
		free(js);
	}
	char *tt = truncate_to(title, W - 2);
	lines_push(&c, tt);
	free(title);
	if (!strcmp(name, "edit") && !error) {
		yyjson_mut_val *edits = mobj(args, "edits"), *e;
		size_t i, n;
		yyjson_mut_arr_foreach(edits, i, n, e) {
			for (int pass = 0; pass < 2; pass++) {
				const char *t = mstr(e, pass ? "newText" : "oldText");
				if (!t) continue;
				const char *p = t;
				int shown = 0;
				while (p && (L.expanded || shown < 12)) {
					const char *nl = strchr(p, '\n');
					char *line = nl ? xstrndup(p, (size_t)(nl - p)) : xstrdup(p);
					char *s = xasprintf("%s%c %s" RST, fg(pass ? R_toolDiffAdded : R_toolDiffRemoved), pass ? '+' : '-', line);
					lines_push(&c, truncate_to(s, W - 2));
					free(s);
					free(line);
					shown++;
					p = nl ? nl + 1 : NULL;
				}
			}
		}
		if (result) lines_pushf(&c, "%s%s" RST, fg(R_dim), result);
	} else if (!strcmp(name, "write") && !error) {
		output_preview(&c, mstr(args, "content"), 10, false);
	} else if (!strcmp(name, "read") && !error) {
		if (L.expanded) output_preview(&c, result, 1 << 30, false);
	} else {
		output_preview(&c, result, !strcmp(name, "bash") ? 6 : 10, !strcmp(name, "bash"));
	}
	box_lines(o, &c, !done ? R_toolPendingBg : error ? R_toolErrorBg : R_toolSuccessBg);
	lines_free(&c);
}

static void commit_lines(lines_t *l);

static void render_entry_message(lines_t *o, yyjson_mut_val *m, yyjson_mut_val *results) {
	const char *role = mstr(m, "role");
	if (!role) return;
	if (!strcmp(role, "user")) {
		char *t = msg_text(m);
		render_user(o, t);
		free(t);
	} else if (!strcmp(role, "assistant")) {
		sb_t th = {0}, tx = {0};
		yyjson_mut_val *x;
		size_t i, n;
		yyjson_mut_arr_foreach(mobj(m, "content"), i, n, x) {
			const char *t = mstr(x, "type");
			if (!strcmp(t, "thinking") && mstr(x, "thinking")) sb_puts(&th, mstr(x, "thinking"));
			if (!strcmp(t, "text") && mstr(x, "text")) sb_puts(&tx, mstr(x, "text"));
		}
		render_assistant_body(o, th.s, tx.s);
		sb_free(&th);
		sb_free(&tx);
		const char *sr = mstr(m, "stopReason");
		if (sr && !strcmp(sr, "error")) {
			lines_push(o, xstrdup(""));
			char *e = xasprintf(" %sError: %s" RST, fg(R_error), mstr(m, "errorMessage") ? mstr(m, "errorMessage") : "unknown");
			wrap_ansi(o, e, W, NULL);
			free(e);
		} else if (sr && !strcmp(sr, "aborted")) {
			lines_push(o, xstrdup(""));
			lines_pushf(o, " %sOperation aborted" RST, fg(R_error));
		}
		// tool calls with their results (session replay)
		if (results) {
			yyjson_mut_arr_foreach(mobj(m, "content"), i, n, x) {
				if (strcmp(mstr(x, "type"), "toolCall")) continue;
				yyjson_mut_val *r = NULL, *y;
				size_t a, b;
				yyjson_mut_arr_foreach(results, a, b, y) if (mstr(y, "toolCallId") && !strcmp(mstr(y, "toolCallId"), mstr(x, "id"))) r = y;
				char *rt = r ? msg_text(r) : NULL;
				render_tool(o, mstr(x, "name"), mobj(x, "arguments"), rt, true, r && yyjson_mut_get_bool(mobj(r, "isError")));
				free(rt);
			}
		}
	} else if (!strcmp(role, "bashExecution")) {
		lines_t c = {0};
		lines_pushf(&c, "%s%s$ %s" RST, fg(R_bashMode), BOLD, mstr(m, "command"));
		output_preview(&c, mstr(m, "output"), 10, true);
		box_lines(o, &c, R_toolPendingBg);
		lines_free(&c);
	}
}

// ---------------------------------------------------------------- live region drawing

static lines_t streaming_lines(void) {
	lines_t o = {0};
	if (L.streaming) render_assistant_body(&o, L.has_thinking ? (L.thinking.s ? L.thinking.s : "") : NULL, L.text.s);
	for (int i = 0; i < L.ntools; i++)
		if (!L.tools[i].done) render_tool(&o, L.tools[i].name, L.tools[i].args, L.tools[i].partial.s, false, false);
	return o;
}

static void draw(void) {
	if (resized) update_size();
	lines_t live = {0};
	// streaming content; overflow above the screen is committed permanently
	lines_t s = streaming_lines();
	int reserve = 8;
	if ((int)s.n - (int)L.committed > H - reserve && L.streaming) {
		size_t upto = s.n - (size_t)(H - reserve);
		lines_t c = {0};
		for (size_t i = L.committed; i < upto; i++) lines_push(&c, xstrdup(s.v[i]));
		commit_lines(&c);
		lines_free(&c);
		L.committed = upto;
	}
	for (size_t i = L.streaming ? L.committed : 0; i < s.n; i++) lines_push(&live, xstrdup(s.v[i]));
	lines_free(&s);
	if (A.running || L.status) {
		lines_push(&live, xstrdup(""));
		static const char *spin[] = {"⠋", "⠙", "⠹", "⠸", "⠼", "⠴", "⠦", "⠧", "⠇", "⠏"};
		int f = (int)(mono_ms() / 80) % 10;
		if (L.status) lines_pushf(&live, " %s%s" RST, fg(R_warning), L.status);
		if (A.running) lines_pushf(&live, " %s%s %s... (%s to interrupt)" RST, fg(R_accent), spin[f], L.working ? L.working : "Working", key_for("app.interrupt"));
	}
	for (int i = 0; i < 8; i++)
		if (L.ext_status[i][0] && L.ext_status[i][1]) {
			const char *p = L.ext_status[i][1];
			while (p) {
				const char *nl = strchr(p, '\n');
				char *line = nl ? xstrndup(p, (size_t)(nl - p)) : xstrdup(p);
				lines_pushf(&live, " %s%s" RST, fg(R_muted), line);
				free(line);
				p = nl ? nl + 1 : NULL;
			}
		}
	for (size_t i = 0; i < A.steer.n; i++) lines_pushf(&live, " %sSteering: %s" RST, fg(R_dim), A.steer.v[i]);
	for (size_t i = 0; i < A.follow.n; i++) lines_pushf(&live, " %sFollow-up: %s" RST, fg(R_dim), A.follow.v[i]);
	int crow, ccol;
	int editor_top = (int)live.n;
	editor_lines(&live, &crow, &ccol);
	if (L.ac_open && L.nac) {
		int start = L.ac_sel >= 5 ? L.ac_sel - 4 : 0;
		for (int i = start; i < L.nac && i < start + 5; i++) {
			char *line = xasprintf("%s %s%-24s %s%s" RST, i == L.ac_sel ? bg(R_selectedBg) : "", i == L.ac_sel ? fg(R_accent) : fg(R_text), L.ac[i],
			                       fg(R_dim), L.ac_desc[i] ? L.ac_desc[i] : "");
			lines_push(&live, truncate_to(line, W));
			free(line);
		}
	}
	footer(&live);
	// cap to screen
	while ((int)live.n > H - 1 && editor_top > 0) {
		free(live.v[0]);
		memmove(live.v, live.v + 1, sizeof(char *) * (live.n - 1));
		live.n--;
		editor_top--;
	}
	sb_t b = {0};
	sb_puts(&b, "\x1b[?2026h\x1b[?25l");
	if (L.cursor_row > 0) sb_printf(&b, "\x1b[%dA", L.cursor_row);
	sb_puts(&b, "\r\x1b[J");
	for (size_t i = 0; i < live.n; i++) {
		char *t = truncate_to(live.v[i], W);
		sb_puts(&b, t);
		free(t);
		if (i + 1 < live.n) sb_puts(&b, "\r\n");
	}
	int cur_line = editor_top + crow;
	int up = (int)live.n - 1 - cur_line;
	if (up > 0) sb_printf(&b, "\x1b[%dA", up);
	sb_printf(&b, "\r\x1b[%dC", ccol > 0 ? ccol : 0);
	if (ccol == 0) sb_puts(&b, "\r");
	sb_puts(&b, "\x1b[?25h\x1b[?2026l");
	term_write(b.s, b.len);
	sb_free(&b);
	L.cursor_row = cur_line;
	L.live_lines = (int)live.n;
	lines_free(&live);
	L.last_draw = mono_ms();
}

// erase live region, print lines permanently, redraw happens on next draw()
static void commit_lines(lines_t *l) {
	sb_t b = {0};
	if (L.cursor_row > 0) sb_printf(&b, "\x1b[%dA", L.cursor_row);
	sb_puts(&b, "\r\x1b[J");
	for (size_t i = 0; i < l->n; i++) {
		char *t = truncate_to(l->v[i], W);
		sb_puts(&b, t);
		sb_puts(&b, "\r\n");
		free(t);
	}
	term_write(b.s, b.len);
	sb_free(&b);
	L.cursor_row = 0;
	L.live_lines = 0;
}

static void notice(role_t color, const char *fmt, ...) {
	va_list ap;
	va_start(ap, fmt);
	char *s = NULL;
	if (vasprintf(&s, fmt, ap) < 0) die("oom");
	va_end(ap);
	lines_t l = {0};
	lines_push(&l, xstrdup(""));
	char *styled = xasprintf(" %s%s" RST, fg(color), s);
	wrap_ansi(&l, styled, W, NULL);
	free(styled);
	free(s);
	commit_lines(&l);
	lines_free(&l);
}

// ---------------------------------------------------------------- agent events

static void reset_stream(void) {
	L.streaming = false;
	sb_free(&L.text);
	sb_free(&L.thinking);
	L.has_thinking = false;
	L.committed = 0;
}

static tool_view_t *find_tool(const char *id) {
	for (int i = 0; i < L.ntools; i++)
		if (!strcmp(L.tools[i].id, id)) return &L.tools[i];
	return NULL;
}

static void on_event(yyjson_mut_val *e) {
	const char *t = mstr(e, "type");
	if (!strcmp(t, "message_start")) {
		yyjson_mut_val *m = mobj(e, "message");
		const char *role = mstr(m, "role");
		if (!strcmp(role, "user")) {
			lines_t l = {0};
			render_entry_message(&l, m, NULL);
			commit_lines(&l);
			lines_free(&l);
		} else if (!strcmp(role, "assistant")) {
			reset_stream();
			L.streaming = true;
			L.working = "Working";
		}
	} else if (!strcmp(t, "message_update")) {
		yyjson_mut_val *ae = mobj(e, "assistantMessageEvent");
		const char *at = mstr(ae, "type");
		if (!strcmp(at, "text_delta")) sb_puts(&L.text, mstr(ae, "delta"));
		else if (!strcmp(at, "thinking_delta")) {
			L.has_thinking = true;
			sb_puts(&L.thinking, mstr(ae, "delta"));
			L.working = "Thinking";
		} else if (!strcmp(at, "text_start") && L.text.len) sb_puts(&L.text, "\n\n");
		if (mono_ms() - L.last_draw > 33) draw();
	} else if (!strcmp(t, "message_end")) {
		yyjson_mut_val *m = mobj(e, "message");
		const char *role = mstr(m, "role");
		if (!strcmp(role, "assistant")) {
			lines_t l = {0};
			render_entry_message(&l, m, NULL);
			lines_t c = {0};
			for (size_t i = L.committed; i < l.n; i++) lines_push(&c, xstrdup(l.v[i]));
			commit_lines(&c);
			lines_free(&c);
			lines_free(&l);
			reset_stream();
			L.ntools = 0;
			// pending tool boxes for each call
			yyjson_mut_val *x;
			size_t i, n;
			yyjson_mut_arr_foreach(mobj(m, "content"), i, n, x) {
				if (strcmp(mstr(x, "type"), "toolCall") || L.ntools >= 32) continue;
				tool_view_t *tv = &L.tools[L.ntools++];
				memset(tv, 0, sizeof *tv);
				tv->id = xstrdup(mstr(x, "id"));
				tv->name = xstrdup(mstr(x, "name"));
				tv->args = yyjson_mut_val_mut_copy(DOC, mobj(x, "arguments"));
			}
		} else if (!strcmp(role, "bashExecution")) {
			lines_t l = {0};
			render_entry_message(&l, m, NULL);
			commit_lines(&l);
			lines_free(&l);
		}
		draw();
	} else if (!strcmp(t, "tool_execution_start")) {
		L.working = "Running tools";
		draw();
	} else if (!strcmp(t, "tool_execution_end")) {
		tool_view_t *tv = find_tool(mstr(e, "toolCallId"));
		if (tv) {
			tv->done = true;
			tv->error = yyjson_mut_get_bool(mobj(e, "isError"));
			yyjson_mut_val *r = mobj(e, "result");
			char *txt = msg_text(r);
			lines_t l = {0};
			render_tool(&l, tv->name, tv->args, txt, true, tv->error);
			commit_lines(&l);
			lines_free(&l);
			free(txt);
		}
		draw();
	} else if (!strcmp(t, "auto_retry_start")) {
		free(L.status);
		L.status = xasprintf("Retrying (%d/%d) in %.0fs: %s", (int)yyjson_mut_get_num(mobj(e, "attempt")), (int)yyjson_mut_get_num(mobj(e, "maxAttempts")),
		                     yyjson_mut_get_num(mobj(e, "delayMs")) / 1000, mstr(e, "errorMessage") ? mstr(e, "errorMessage") : "");
		draw();
	} else if (!strcmp(t, "auto_retry_end") || !strcmp(t, "agent_settled")) {
		free(L.status);
		L.status = NULL;
	} else if (!strcmp(t, "compaction_start")) {
		free(L.status);
		L.status = xstrdup("Compacting context...");
		draw();
	} else if (!strcmp(t, "compaction_end")) {
		free(L.status);
		L.status = NULL;
		if (mstr(e, "errorMessage")) notice(R_error, "Compaction failed: %s", mstr(e, "errorMessage"));
		else notice(R_muted, "Context compacted (%s)", mstr(e, "reason"));
	}
}

static void on_tool_update(const char *id, const char *partial) {
	tool_view_t *tv = find_tool(id);
	if (!tv) return;
	sb_free(&tv->partial);
	sb_puts(&tv->partial, partial);
	if (mono_ms() - L.last_draw > 50) draw();
}

// ---------------------------------------------------------------- autocomplete

static const struct {
	const char *name, *desc;
} COMMANDS[] = {{"settings", "Show settings"},
                {"model", "Select model"},
                {"scoped-models", "Model cycling scope (use --models)"},
                {"thinking", "Set thinking level"},
                {"export", "Export session (not supported in cpi)"},
                {"share", "Share session (not supported in cpi)"},
                {"copy", "Copy last assistant message"},
                {"name", "Set session name"},
                {"session", "Show session info and stats"},
                {"hotkeys", "Show keyboard shortcuts"},
                {"fork", "Fork from a previous user message"},
                {"clone", "Clone the current session"},
                {"tree", "Navigate the session tree"},
                {"trust", "Trust this project"},
                {"login", "Log in to a provider"},
                {"logout", "Log out of a provider"},
                {"new", "Start a new session"},
                {"compact", "Compact the context"},
                {"resume", "Resume a session"},
                {"reload", "Reload settings, skills, prompts, context files"},
                {"quit", "Quit"},
                {NULL, NULL}};

static void ac_clear(void) {
	for (int i = 0; i < L.nac; i++) free(L.ac[i]), free(L.ac_desc[i]);
	free(L.ac);
	free(L.ac_desc);
	L.ac = NULL;
	L.ac_desc = NULL;
	L.nac = 0;
	L.ac_sel = 0;
	L.ac_open = false;
}
static void ac_add(const char *s, const char *d) {
	L.ac = xrealloc(L.ac, sizeof(char *) * (size_t)(L.nac + 1));
	L.ac_desc = xrealloc(L.ac_desc, sizeof(char *) * (size_t)(L.nac + 1));
	L.ac[L.nac] = xstrdup(s);
	L.ac_desc[L.nac++] = d ? xstrdup(d) : NULL;
}

static void ac_update(void) {
	ac_clear();
	const char *t = ed_text();
	if (t[0] != '/' || strchr(t, ' ') || strchr(t, '\n')) return;
	const char *q = t + 1;
	for (size_t i = 0; i < NEXT_CMDS; i++)
		if (str_starts(EXT_CMDS[i].name, q)) {
			char *n = xasprintf("/%s", EXT_CMDS[i].name);
			ac_add(n, EXT_CMDS[i].description);
			free(n);
		}
	for (int i = 0; COMMANDS[i].name; i++)
		if (str_starts(COMMANDS[i].name, q)) {
			char *n = xasprintf("/%s", COMMANDS[i].name);
			ac_add(n, COMMANDS[i].desc);
			free(n);
		}
	for (size_t i = 0; i < RES.ntemplates; i++)
		if (str_starts(RES.templates[i].name, q)) {
			char *n = xasprintf("/%s", RES.templates[i].name);
			ac_add(n, RES.templates[i].description);
			free(n);
		}
	for (size_t i = 0; i < RES.nskills; i++) {
		char *n = xasprintf("skill:%s", RES.skills[i].name);
		if (str_starts(n, q)) {
			char *m = xasprintf("/%s", n);
			ac_add(m, RES.skills[i].description);
			free(m);
		}
		free(n);
	}
	L.ac_open = L.nac > 0;
}

// @path / path completion on tab
static void complete_path(void) {
	size_t ws = E.cur;
	while (ws && !isspace((unsigned char)E.buf.s[ws - 1])) ws--;
	char *word = xstrndup(E.buf.s + ws, E.cur - ws);
	bool at = word[0] == '@';
	const char *w = at ? word + 1 : word;
	char *dir_part = strrchr(w, '/') ? xstrndup(w, (size_t)(strrchr(w, '/') - w + 1)) : xstrdup("");
	const char *base = strrchr(w, '/') ? strrchr(w, '/') + 1 : w;
	char *dir = path_resolve(*dir_part ? dir_part : ".", G.cwd);
	char *cmd = xasprintf("ls -1Ap '%s' 2>/dev/null", dir);
	char *ls = run_capture(cmd, 2);
	free(cmd);
	char *match = NULL;
	int count = 0;
	if (ls) {
		char *save = NULL;
		for (char *e = strtok_r(ls, "\n", &save); e; e = strtok_r(NULL, "\n", &save))
			if (str_starts(e, base) && (base[0] == '.' || e[0] != '.')) {
				if (!match) match = xstrdup(e);
				else {
					size_t k = 0;
					while (match[k] && match[k] == e[k]) k++;
					match[k] = 0;
				}
				count++;
			}
	}
	if (match && strlen(match) > strlen(base)) {
		ed_snapshot();
		ed_insert(match + strlen(base));
	}
	free(match);
	free(ls);
	free(dir);
	free(dir_part);
	free(word);
	(void)count;
}

// ---------------------------------------------------------------- selector (modal)

typedef struct {
	char *label, *detail;
} item_t;

// returns selected index or -1. blocking (only used while idle)
static int select_list(const char *title, item_t *items, int n, int initial) {
	sb_t filter = {0};
	int sel = initial >= 0 ? initial : 0;
	int *vis = xmalloc(sizeof(int) * (size_t)(n + 1));
	int result = -1;
	for (;;) {
		int nv = 0;
		for (int i = 0; i < n; i++)
			if (!filter.len || strcasestr(items[i].label, filter.s) || (items[i].detail && strcasestr(items[i].detail, filter.s))) vis[nv++] = i;
		if (sel >= nv) sel = nv ? nv - 1 : 0;
		lines_t l = {0};
		lines_pushf(&l, "%s%s%s" RST "  %s%s" RST, fg(R_accent), BOLD, title, fg(R_dim), filter.len ? filter.s : "type to filter");
		int maxv = H - 6 > 3 ? (H - 6 < 15 ? H - 6 : 15) : 3;
		int start = sel >= maxv ? sel - maxv + 1 : 0;
		for (int k = start; k < nv && k < start + maxv; k++) {
			item_t *it = &items[vis[k]];
			char *line = xasprintf("%s%s %s %s%s%s" RST, k == sel ? bg(R_selectedBg) : "", k == sel ? fg(R_accent) : fg(R_text), k == sel ? "›" : " ",
			                       it->label, it->detail ? "  " : "", it->detail ? it->detail : "");
			if (it->detail) {
				free(line);
				line = xasprintf("%s%s %s %s  %s%s" RST, k == sel ? bg(R_selectedBg) : "", k == sel ? fg(R_accent) : fg(R_text), k == sel ? "›" : " ",
				                 it->label, fg(R_dim), it->detail);
			}
			lines_push(&l, truncate_to(line, W));
			free(line);
		}
		if (!nv) lines_pushf(&l, "  %sno matches" RST, fg(R_dim));
		lines_pushf(&l, "%s↑↓ navigate • enter select • esc cancel" RST, fg(R_dim));
		// draw modal in live area
		sb_t b = {0};
		sb_puts(&b, "\x1b[?2026h\x1b[?25l");
		if (L.cursor_row > 0) sb_printf(&b, "\x1b[%dA", L.cursor_row);
		sb_puts(&b, "\r\x1b[J");
		for (size_t i = 0; i < l.n; i++) {
			sb_puts(&b, l.v[i]);
			if (i + 1 < l.n) sb_puts(&b, "\r\n");
		}
		sb_puts(&b, "\x1b[?2026l");
		term_write(b.s, b.len);
		sb_free(&b);
		L.cursor_row = (int)l.n - 1;
		lines_free(&l);
		key_t_ k;
		while (!next_key(&k)) read_input(100);
		if (is(&k, "tui.select.cancel")) break;
		if (is(&k, "tui.select.confirm")) {
			if (nv) result = vis[sel];
			break;
		}
		if (is(&k, "tui.select.up")) sel = sel > 0 ? sel - 1 : (nv ? nv - 1 : 0);
		else if (is(&k, "tui.select.down")) sel = nv ? (sel + 1) % nv : 0;
		else if (!strcmp(k.id, "pageUp")) sel = sel > maxv ? sel - maxv : 0;
		else if (!strcmp(k.id, "pageDown")) sel = sel + maxv < nv ? sel + maxv : (nv ? nv - 1 : 0);
		else if (!strcmp(k.id, "backspace") && filter.len) {
			filter.s[--filter.len] = 0;
			sel = 0;
		} else if (k.text[0] && (unsigned char)k.text[0] >= 32) {
			sb_puts(&filter, k.text);
			sel = 0;
		}
		free(k.paste);
	}
	free(vis);
	sb_free(&filter);
	return result;
}

static char *prompt_line(const char *title, const char *initial) {
	sb_t v = {0};
	if (initial) sb_puts(&v, initial);
	for (;;) {
		sb_t b = {0};
		sb_puts(&b, "\x1b[?2026h");
		if (L.cursor_row > 0) sb_printf(&b, "\x1b[%dA", L.cursor_row);
		sb_printf(&b, "\r\x1b[J%s%s" RST "\r\n> %s", fg(R_accent), title, v.s ? v.s : "");
		sb_puts(&b, "\x1b[?2026l");
		term_write(b.s, b.len);
		sb_free(&b);
		L.cursor_row = 1;
		key_t_ k;
		while (!next_key(&k)) read_input(100);
		if (!strcmp(k.id, "escape") || !strcmp(k.id, "ctrl+c")) {
			sb_free(&v);
			return NULL;
		}
		if (!strcmp(k.id, "enter")) break;
		if (!strcmp(k.id, "backspace") && v.len) {
			do v.len--;
			while (v.len && ((unsigned char)v.s[v.len] & 0xC0) == 0x80);
			v.s[v.len] = 0;
		} else if (k.paste) sb_puts(&v, k.paste);
		else if (k.text[0]) sb_puts(&v, k.text);
		free(k.paste);
	}
	return sb_take(&v);
}

// ---------------------------------------------------------------- commands

static void replay_session(void) {
	size_t n;
	entry_t **p = session_path(&n);
	lines_t l = {0};
	for (size_t i = 0; i < n; i++) {
		yyjson_mut_val *m = mobj(p[i]->v, "message");
		if (!m) {
			if (!strcmp(mstr(p[i]->v, "type"), "compaction")) {
				lines_push(&l, xstrdup(""));
				lines_pushf(&l, " %s[compacted: %s tokens summarized]" RST, fg(R_muted), "earlier");
			}
			continue;
		}
		const char *role = mstr(m, "role");
		if (!role || !strcmp(role, "system") || !strcmp(role, "toolResult")) continue;
		yyjson_mut_val *results = NULL;
		if (!strcmp(role, "assistant")) {
			results = yyjson_mut_arr(DOC);
			for (size_t j = i + 1; j < n; j++) {
				yyjson_mut_val *r = mobj(p[j]->v, "message");
				if (!r) continue;
				if (strcmp(mstr(r, "role") ? mstr(r, "role") : "", "toolResult")) break;
				yyjson_mut_arr_append(results, yyjson_mut_val_mut_copy(DOC, r));
			}
		}
		render_entry_message(&l, m, results);
	}
	free(p);
	commit_lines(&l);
	lines_free(&l);
}

/* The cpi logo: pi's mark with a mint "c" in front, one "██" per square pixel (14 cells x 4 lines).
 * Brand colors are fixed across themes, like pi's. */
static const char *const LOGO[] = {"...CCC.", "MM.B.C.", "M..BB.Y", "MM.B..Y"};

static const char *logo_color(char c) {
	switch (c) {
	case 'M': return "\x1b[38;2;126;198;153m";
	case 'C': return "\x1b[38;2;228;138;122m";
	case 'B': return "\x1b[38;2;79;142;179m";
	case 'Y': return "\x1b[38;2;234;182;93m";
	default: return NULL;
	}
}

static void header(void) {
	lines_t l = {0};
	for (int r = 0; r < 4; r++) {
		sb_t b = {0};
		sb_puts(&b, "  ");
		for (const char *c = LOGO[r]; *c; c++) {
			const char *col = logo_color(*c);
			sb_puts(&b, col ? col : "");
			sb_puts(&b, col ? "██" RST : "  ");
		}
		if (r == 1) sb_printf(&b, "   %s%scpi" RST " %sv%s" RST, fg(R_accent), BOLD, fg(R_dim), CPI_VERSION);
		if (r == 2) sb_printf(&b, "   %sthe pi coding agent, in C" RST, fg(R_muted));
		lines_push(&l, sb_take(&b));
	}
	lines_push(&l, xstrdup(""));
	lines_pushf(&l, "%s%s interrupt • %s clear • %s exit • / commands • ! bash • %s more lines • %s model" RST, fg(R_dim), key_for("app.interrupt"),
	            key_for("app.clear"), key_for("app.exit"), key_for("tui.input.newLine"), key_for("app.model.select"));
	yyjson_mut_val *q = setting("quietStartup");
	bool quiet = yyjson_mut_is_true(q) || (yyjson_mut_is_str(q));
	if (!quiet) {
		for (size_t i = 0; i < RES.nctx; i++) {
			char *hp = home_short(RES.ctx[i].path);
			lines_pushf(&l, "%s[context] %s" RST, fg(R_dim), hp);
			free(hp);
		}
		if (RES.nskills) {
			sb_t b = {0};
			for (size_t i = 0; i < RES.nskills; i++) sb_printf(&b, "%s%s", i ? ", " : "", RES.skills[i].name);
			lines_pushf(&l, "%s[skills] %s" RST, fg(R_dim), b.s);
			sb_free(&b);
		}
		if (RES.ntemplates) {
			sb_t b = {0};
			for (size_t i = 0; i < RES.ntemplates; i++) sb_printf(&b, "%s/%s", i ? ", " : "", RES.templates[i].name);
			lines_pushf(&l, "%s[prompts] %s" RST, fg(R_dim), b.s);
			sb_free(&b);
		}
		yyjson_mut_val *pk = setting("packages");
		if (yyjson_mut_arr_size(pk)) lines_pushf(&l, "%s[extensions] %zu package(s) configured; run them with pi (cpi extension bridge pending)" RST, fg(R_warning), yyjson_mut_arr_size(pk));
	}
	commit_lines(&l);
	lines_free(&l);
}

static void osc52_copy(const char *text) {
	char *b64 = base64_encode((const unsigned char *)text, strlen(text));
	char *seq = xasprintf("\x1b]52;c;%s\a", b64);
	out(seq);
	free(seq);
	free(b64);
}

static void select_model(void) {
	int n = 0, cur = 0;
	item_t *items = xmalloc(sizeof(item_t) * (MODELS.n + 1));
	int *map = xmalloc(sizeof(int) * (MODELS.n + 1));
	for (size_t i = 0; i < MODELS.n; i++) {
		if (!provider_has_auth(MODELS.v[i].provider)) continue;
		if (&MODELS.v[i] == A.model) cur = n;
		items[n].label = xasprintf("%s/%s", MODELS.v[i].provider, MODELS.v[i].id);
		items[n].detail = xstrdup(MODELS.v[i].name);
		map[n++] = (int)i;
	}
	int r = select_list("Select model", items, n, cur);
	if (r >= 0) {
		agent_set_model(&MODELS.v[map[r]]);
		settings_set_global_str("defaultProvider", A.model->provider);
		settings_set_global_str("defaultModel", A.model->id);
	}
	for (int i = 0; i < n; i++) free(items[i].label), free(items[i].detail);
	free(items);
	free(map);
}

static void cycle_model(int dir) {
	size_t n = MODELS.n, idx = 0;
	if (!n) return;
	for (size_t i = 0; i < n; i++)
		if (&MODELS.v[i] == A.model) idx = i;
	for (size_t k = 1; k <= n; k++) {
		size_t j = dir > 0 ? (idx + k) % n : (idx + n - k) % n;
		if (provider_has_auth(MODELS.v[j].provider)) {
			agent_set_model(&MODELS.v[j]);
			return;
		}
	}
}

static void cycle_thinking(void) {
	if (!A.model->reasoning) return;
	int cur = 0;
	for (int i = 0; THINKING_LEVELS[i]; i++)
		if (!strcmp(THINKING_LEVELS[i], A.thinking)) cur = i;
	for (int k = 1; k <= 7; k++) {
		const char *l = THINKING_LEVELS[(cur + k) % 7];
		if (model_supports_level(A.model, l)) {
			agent_set_thinking(l);
			return;
		}
	}
}

static char *first_user_text(const char *file) {
	FILE *f = fopen(file, "r");
	if (!f) return NULL;
	char *line = NULL, *result = NULL;
	size_t cap = 0;
	while (!result && getline(&line, &cap, f) > 0) {
		if (!strstr(line, "\"role\":\"user\"")) continue;
		yyjson_doc *d = yyjson_read(line, strlen(line), 0);
		yyjson_val *m = yyjson_obj_get(yyjson_doc_get_root(d), "message");
		yyjson_val *c = yyjson_obj_get(m, "content");
		if (yyjson_is_str(c)) result = xstrdup(yyjson_get_str(c));
		else if (yyjson_is_arr(c)) result = xstrdup(jstr(yyjson_arr_get(c, 0), "text") ? jstr(yyjson_arr_get(c, 0), "text") : "");
		yyjson_doc_free(d);
	}
	free(line);
	fclose(f);
	if (result)
		for (char *p = result; *p; p++)
			if (*p == '\n') *p = ' ';
	return result;
}

bool tui_pick_session(const char *dir) {
	size_t n;
	char **v = session_list(dir, &n);
	if (!n) return false;
	bool was_raw = raw_on;
	if (!was_raw) {
		theme_load(setting_str("theme", "system"));
		update_size();
		raw_enable();
	}
	item_t *items = xmalloc(sizeof(item_t) * n);
	for (size_t i = 0; i < n; i++) {
		char *t = first_user_text(v[i]);
		items[i].label = t ? truncate_to(t, W - 30) : xstrdup("(empty)");
		struct stat st;
		stat(v[i], &st);
		char tb[32];
		strftime(tb, sizeof tb, "%Y-%m-%d %H:%M", localtime(&st.st_mtime));
		items[i].detail = xstrdup(tb);
		free(t);
	}
	int r = select_list("Resume session", items, (int)n, 0);
	bool ok = false;
	char *err = NULL;
	if (r >= 0) ok = session_open(v[r], &err);
	for (size_t i = 0; i < n; i++) free(items[i].label), free(items[i].detail), free(v[i]);
	free(items);
	free(v);
	free(err);
	if (!was_raw) {
		out("\r\x1b[J");
		L.cursor_row = 0;
		raw_disable();
	}
	return ok;
}

bool tui_ask_trust(const char *cwd) {
	// before raw mode: simple line prompt
	fprintf(stderr, "\nThis project has local pi config (.pi/ or .agents/skills) in %s.\nTrust it? [y]es / [n]o / [s]ession only: ", cwd);
	char buf[16];
	if (!fgets(buf, sizeof buf, stdin)) return false;
	if (buf[0] == 'y' || buf[0] == 'Y') {
		trust_set(cwd, true);
		return true;
	}
	if (buf[0] == 's' || buf[0] == 'S') return true;
	trust_set(cwd, false);
	return false;
}

static void show_hotkeys(void) {
	lines_t l = {0};
	lines_push(&l, xstrdup(""));
	for (binding_t *b = BINDINGS; b->action; b++) {
		if (!b->keys[0]) continue;
		sb_t k = {0};
		for (int i = 0; i < 4 && b->keys[i]; i++) sb_printf(&k, "%s%s", i ? ", " : "", b->keys[i]);
		lines_pushf(&l, " %s%-28s" RST " %s", fg(R_accent), k.s, b->action);
		sb_free(&k);
	}
	commit_lines(&l);
	lines_free(&l);
}

static void new_session(void) {
	char *dir = SES.dir ? xstrdup(SES.dir) : session_dir_for_cwd(NULL);
	bool persist = SES.persist;
	session_new(dir, NULL, NULL, persist);
	free(dir);
	session_append_model_change(A.model->provider, A.model->id);
	session_append_thinking_change(A.thinking);
	notice(R_muted, "Started a new session");
}

static void fork_or_tree(bool tree) {
	size_t n;
	entry_t **p = session_path(&n);
	item_t *items = xmalloc(sizeof(item_t) * (n + 1));
	entry_t **map = xmalloc(sizeof(entry_t *) * (n + 1));
	int k = 0;
	for (size_t i = 0; i < n; i++) {
		yyjson_mut_val *m = mobj(p[i]->v, "message");
		if (!m || !mstr(m, "role") || strcmp(mstr(m, "role"), "user")) continue;
		char *t = msg_text(m);
		for (char *c = t; *c; c++)
			if (*c == '\n') *c = ' ';
		items[k].label = truncate_to(t, W - 6);
		items[k].detail = NULL;
		map[k++] = p[i];
		free(t);
	}
	int r = select_list(tree ? "Go back to message (branch)" : "Fork from message", items, k, k - 1);
	if (r >= 0) {
		yyjson_mut_val *m = mobj(map[r]->v, "message");
		char *t = msg_text(m);
		if (tree) session_branch(map[r]->parent);
		else session_fork_to_new(map[r]->parent);
		ed_set(t);
		free(t);
		notice(R_muted, tree ? "Branched; edit and resend the message" : "Forked into a new session");
	}
	for (int i = 0; i < k; i++) free(items[i].label);
	free(items);
	free(map);
	free(p);
}

static char *tui_prompt_cb(const char *message, const char *url) {
	notice(R_accent, "%s", url);
	return prompt_line(message, NULL);
}

static void do_login(void) {
	item_t items[] = {{xstrdup("anthropic"), xstrdup("Claude subscription (OAuth)")}, {xstrdup("anthropic (API key)"), NULL},
	                  {xstrdup("openai"), NULL}, {xstrdup("openrouter"), NULL}, {xstrdup("nvidia"), NULL},
	                  {xstrdup("zai"), NULL}, {xstrdup("deepseek"), NULL}};
	int n = (int)(sizeof items / sizeof items[0]);
	int r = select_list("Log in", items, n, 0);
	if (r == 0) {
		char *err = NULL;
		if (auth_login_anthropic(tui_prompt_cb, &err)) notice(R_success, "Logged in to anthropic");
		else notice(R_error, "Login failed: %s", err ? err : "");
		free(err);
	} else if (r > 0) {
		const char *prov = r == 1 ? "anthropic" : items[r].label;
		char *t = xasprintf("API key for %s:", prov);
		char *key = prompt_line(t, NULL);
		free(t);
		if (key && *key) {
			if (auth_set_api_key(prov, key)) notice(R_success, "Saved API key for %s", prov);
			else notice(R_error, "Could not save the key: auth.json is locked or does not parse");
		}
		free(key);
	}
	for (int i = 0; i < n; i++) free(items[i].label), free(items[i].detail);
}

static void session_info(void) {
	yyjson_mut_doc *d = yyjson_mut_doc_new(NULL);
	yyjson_mut_val *o = yyjson_mut_obj(d);
	agent_session_stats(d, o);
	yyjson_mut_val *t = mobj(o, "tokens");
	notice(R_text, "Session %s\nFile: %s\nMessages: %d user, %d assistant, %d tool calls\nTokens: %.0f in, %.0f out, %.0f cache read, %.0f cache write\nCost: $%.4f",
	       SES.id, SES.file ? SES.file : "(not saved)", (int)yyjson_mut_get_num(mobj(o, "userMessages")),
	       (int)yyjson_mut_get_num(mobj(o, "assistantMessages")), (int)yyjson_mut_get_num(mobj(o, "toolCalls")), yyjson_mut_get_num(mobj(t, "input")),
	       yyjson_mut_get_num(mobj(t, "output")), yyjson_mut_get_num(mobj(t, "cacheRead")), yyjson_mut_get_num(mobj(t, "cacheWrite")),
	       yyjson_mut_get_num(mobj(o, "cost")));
	yyjson_mut_doc_free(d);
}

static bool quit_requested;

// returns true if handled as a command
static bool run_command(const char *text) {
	const char *sp = strchr(text, ' ');
	char *cmd = sp ? xstrndup(text + 1, (size_t)(sp - text - 1)) : xstrdup(text + 1);
	const char *arg = sp ? sp + 1 : "";
	bool handled = true;
	if (!strcmp(cmd, "quit") || !strcmp(cmd, "exit")) quit_requested = true;
	else if (!strcmp(cmd, "model")) {
		if (*arg) {
			char *th = NULL, *err = NULL;
			model_t *m = model_resolve(arg, NULL, &th, &err);
			if (m) {
				agent_set_model(m);
				if (th) agent_set_thinking(th);
			} else notice(R_error, "%s", err);
			free(th);
			free(err);
		} else select_model();
	} else if (!strcmp(cmd, "thinking")) {
		if (*arg && is_valid_thinking_level(arg)) agent_set_thinking(arg);
		else {
			item_t items[7];
			int n = 0, cur = 0;
			const char *lv[7];
			for (int i = 0; THINKING_LEVELS[i]; i++)
				if (model_supports_level(A.model, THINKING_LEVELS[i])) {
					if (!strcmp(THINKING_LEVELS[i], A.thinking)) cur = n;
					lv[n] = THINKING_LEVELS[i];
					items[n].label = (char *)THINKING_LEVELS[i];
					items[n++].detail = NULL;
				}
			int r = select_list("Thinking level", items, n, cur);
			if (r >= 0) agent_set_thinking(lv[r]);
		}
	} else if (!strcmp(cmd, "new")) new_session();
	else if (!strcmp(cmd, "resume")) {
		char *dir = SES.dir ? xstrdup(SES.dir) : session_dir_for_cwd(NULL);
		if (tui_pick_session(dir)) {
			commit_lines(&(lines_t){0});
			replay_session();
		}
		free(dir);
	} else if (!strcmp(cmd, "compact")) {
		A.running = true;
		char *e = agent_compact(*arg ? arg : NULL, "manual");
		A.running = false;
		free(e);
	} else if (!strcmp(cmd, "name")) {
		if (*arg) session_set_name(arg);
		else notice(R_muted, "Usage: /name <session name>");
	} else if (!strcmp(cmd, "session")) session_info();
	else if (!strcmp(cmd, "copy")) {
		char *t = last_assistant_text();
		if (t) {
			osc52_copy(t);
			notice(R_muted, "Copied last assistant message to clipboard");
		}
		free(t);
	} else if (!strcmp(cmd, "hotkeys")) show_hotkeys();
	else if (!strcmp(cmd, "fork")) fork_or_tree(false);
	else if (!strcmp(cmd, "tree")) fork_or_tree(true);
	else if (!strcmp(cmd, "clone")) {
		session_fork_to_new(SES.leaf);
		notice(R_muted, "Cloned into a new session");
	} else if (!strcmp(cmd, "login")) do_login();
	else if (!strcmp(cmd, "logout")) {
		if (*arg) {
			auth_remove(arg);
			notice(R_muted, "Logged out of %s", arg);
		} else notice(R_muted, "Usage: /logout <provider>");
	} else if (!strcmp(cmd, "trust")) {
		trust_set(G.cwd, true);
		G.trusted = true;
		notice(R_muted, "Trusted %s; /reload to load project resources", G.cwd);
	} else if (!strcmp(cmd, "reload")) {
		config_load_settings();
		res_opts_t ro = {0};
		resources_load(&ro);
		load_keybindings();
		theme_load(setting_str("theme", "system"));
		notice(R_muted, "Reloaded settings, keybindings, skills, prompts and context files");
	} else if (!strcmp(cmd, "settings")) {
		char *p = path_join(G.agent_dir, "settings.json");
		char *s = mjson(G.settings);
		notice(R_muted, "Settings (%s):\n%s", p, s);
		free(s);
		free(p);
	} else if (!strcmp(cmd, "export") || !strcmp(cmd, "share") || !strcmp(cmd, "import") || !strcmp(cmd, "bug") || !strcmp(cmd, "changelog") ||
	           !strcmp(cmd, "scoped-models")) {
		notice(R_warning, "/%s is not available in cpi yet", cmd);
	} else {
		handled = false;
		bridge_wait_ready(); // extension commands register when the background bridge init finishes
		for (size_t i = 0; i < NEXT_CMDS; i++)
			if (!strcmp(EXT_CMDS[i].name, cmd)) {
				yyjson_mut_doc *d = yyjson_mut_doc_new(NULL);
				yyjson_mut_val *p = yyjson_mut_obj(d);
				mset_str(d, p, "name", cmd);
				mset_str(d, p, "args", arg);
				char *err = NULL;
				bridge_sync_state();
				if (!bridge_request("command", d, p, &err)) notice(R_error, "/%s failed: %s", cmd, err ? err : "");
				free(err);
				yyjson_mut_doc_free(d);
				handled = true;
				break;
			}
	}
	free(cmd);
	return handled;
}

static void ui_notify(const char *msg, const char *type) {
	role_t r = type && !strcmp(type, "error") ? R_error : type && !strcmp(type, "warning") ? R_warning : R_muted;
	notice(r, "%s", msg ? msg : "");
	draw();
}
static int ui_select(const char *title, const char **opts, size_t n) {
	item_t *items = xmalloc(sizeof(item_t) * (n + 1));
	for (size_t i = 0; i < n; i++) items[i] = (item_t){(char *)opts[i], NULL};
	int r = select_list(title ? title : "Select", items, (int)n, 0);
	free(items);
	return r;
}
static char *ui_input(const char *title, const char *placeholder) { return prompt_line(title ? title : "Input", placeholder); }
static void ui_status(const char *key, const char *text) {
	int slot = -1;
	for (int i = 0; i < 8; i++)
		if (L.ext_status[i][0] && !strcmp(L.ext_status[i][0], key)) slot = i;
	if (slot < 0)
		for (int i = 0; i < 8 && slot < 0; i++)
			if (!L.ext_status[i][0]) slot = i;
	if (slot < 0) return;
	free(L.ext_status[slot][1]);
	if (!text || !*text) {
		free(L.ext_status[slot][0]);
		L.ext_status[slot][0] = L.ext_status[slot][1] = NULL;
	} else {
		if (!L.ext_status[slot][0]) L.ext_status[slot][0] = xstrdup(key);
		L.ext_status[slot][1] = xstrdup(text);
	}
}
static void ui_set_editor(const char *text) {
	if (text) ed_set(text);
}

// ---------------------------------------------------------------- input handling

static void external_editor(void) {
	const char *ed = setting_str("externalEditor", NULL);
	if (!ed) ed = getenv("VISUAL");
	if (!ed) ed = getenv("EDITOR");
	if (!ed) ed = "vi";
	char tmpl[] = "/tmp/cpi-edit-XXXXXX.md";
	int fd = mkstemps(tmpl, 3);
	if (fd < 0) return;
	ssize_t w = write(fd, ed_text(), E.buf.len);
	(void)w;
	close(fd);
	raw_disable();
	out("\r\x1b[J");
	char *cmd = xasprintf("%s '%s'", ed, tmpl);
	int rc = system(cmd);
	(void)rc;
	free(cmd);
	raw_enable();
	L.cursor_row = 0;
	char *t = read_file(tmpl, NULL);
	unlink(tmpl);
	if (t) {
		size_t n = strlen(t);
		while (n && t[n - 1] == '\n') t[--n] = 0;
		ed_snapshot();
		ed_set(t);
		free(t);
	}
}

static char *pending_submit; // set by key handling; consumed by main loop
static bool pending_follow;

// returns true if the key was consumed
static void handle_key(key_t_ *k) {
	if (k->paste) {
		ed_snapshot();
		char *p = str_replace_all(k->paste, "\r\n", "\n");
		char *q = str_replace_all(p, "\r", "\n");
		ed_insert(q);
		free(p);
		free(q);
		free(k->paste);
		k->paste = NULL;
		ac_update();
		return;
	}
	if (L.ac_open) {
		if (is(k, "tui.select.up")) {
			L.ac_sel = L.ac_sel ? L.ac_sel - 1 : L.nac - 1;
			return;
		}
		if (is(k, "tui.select.down")) {
			L.ac_sel = (L.ac_sel + 1) % L.nac;
			return;
		}
		if (is(k, "tui.input.tab") || (is(k, "tui.input.submit") && strcmp(L.ac[L.ac_sel], ed_text()))) {
			char *c = xasprintf("%s ", L.ac[L.ac_sel]);
			ed_set(c);
			free(c);
			ac_clear();
			return;
		}
		if (!strcmp(k->id, "escape")) {
			ac_clear();
			return;
		}
	}
	if (is(k, "app.interrupt")) {
		if (A.running) {
			A.abort_flag = 1;
			// queued messages go back to the editor like pi
			for (size_t i = 0; i < A.steer.n; i++) {
				if (E.buf.len) ed_insert("\n");
				ed_insert(A.steer.v[i]);
				free(A.steer.v[i]);
			}
			for (size_t i = 0; i < A.follow.n; i++) {
				if (E.buf.len) ed_insert("\n");
				ed_insert(A.follow.v[i]);
				free(A.follow.v[i]);
			}
			A.steer.n = A.follow.n = 0;
		}
		return;
	}
	if (is(k, "app.clear")) {
		double now = mono_ms();
		if (!E.buf.len && now - L.ctrl_c_at < 1000) quit_requested = true;
		L.ctrl_c_at = now;
		ed_snapshot();
		ed_set("");
		ac_clear();
		return;
	}
	if (is(k, "app.exit") && !E.buf.len) {
		quit_requested = true;
		return;
	}
	if (is(k, "app.suspend")) {
		raw_disable();
		out("\r\x1b[J");
		kill(0, SIGTSTP);
		raw_enable();
		L.cursor_row = 0;
		return;
	}
	if (is(k, "app.thinking.cycle")) {
		cycle_thinking();
		return;
	}
	if (is(k, "app.model.cycleForward")) {
		cycle_model(1);
		return;
	}
	if (is(k, "app.model.cycleBackward")) {
		cycle_model(-1);
		return;
	}
	if (is(k, "app.model.select") && !A.running) {
		select_model();
		return;
	}
	if (is(k, "app.tools.expand")) {
		L.expanded = !L.expanded;
		return;
	}
	if (is(k, "app.thinking.toggle")) {
		L.hide_thinking = !L.hide_thinking;
		return;
	}
	if (is(k, "app.editor.external") && !A.running) {
		external_editor();
		return;
	}
	if (is(k, "app.message.copy")) {
		char *t = last_assistant_text();
		if (t) osc52_copy(t);
		free(t);
		return;
	}
	if (is(k, "app.message.dequeue")) {
		strq_t *q = A.follow.n ? &A.follow : &A.steer;
		if (q->n) {
			ed_set(q->v[q->n - 1]);
			free(q->v[--q->n]);
		}
		return;
	}
	if (is(k, "app.message.followUp")) {
		if (E.buf.len) {
			pending_submit = xstrdup(ed_text());
			pending_follow = true;
			hist_add(ed_text());
			ed_set("");
		}
		return;
	}
	if (is(k, "tui.input.newLine")) {
		ed_snapshot();
		ed_insert("\n");
		return;
	}
	if (is(k, "tui.input.submit")) {
		if (!E.buf.len) return;
		// trailing backslash = newline (pi behavior)
		if (E.cur == E.buf.len && E.buf.s[E.buf.len - 1] == '\\') {
			E.buf.s[--E.buf.len] = 0;
			E.cur--;
			ed_insert("\n");
			return;
		}
		pending_submit = xstrdup(ed_text());
		pending_follow = false;
		hist_add(ed_text());
		E.hidx = -1;
		ed_set("");
		ac_clear();
		return;
	}
	if (is(k, "tui.input.tab")) {
		complete_path();
		return;
	}
	if (is(k, "tui.editor.undo")) {
		if (E.undo) {
			char *u = xstrdup(E.undo);
			size_t uc = E.undo_cur;
			ed_snapshot();
			ed_set(u);
			E.cur = uc <= E.buf.len ? uc : E.buf.len;
			free(u);
		}
		return;
	}
	bool changed = false;
	if (is(k, "tui.editor.cursorLeft")) E.cur = prev_cp(E.cur);
	else if (is(k, "tui.editor.cursorRight")) E.cur = next_cp(E.cur);
	else if (is(k, "tui.editor.cursorWordLeft")) E.cur = word_left(E.cur);
	else if (is(k, "tui.editor.cursorWordRight")) E.cur = word_right(E.cur);
	else if (is(k, "tui.editor.cursorLineStart")) E.cur = line_start(E.cur);
	else if (is(k, "tui.editor.cursorLineEnd")) E.cur = line_end(E.cur);
	else if (is(k, "tui.editor.cursorUp")) {
		size_t ls = line_start(E.cur);
		if (ls == 0) { // history
			if (E.nhist && (E.hidx == -1 || E.hidx > 0)) {
				E.hidx = E.hidx == -1 ? (long)E.nhist - 1 : E.hidx - 1;
				ed_set(E.hist[E.hidx]);
			}
		} else {
			size_t col = E.cur - ls, pls = line_start(ls - 1), ple = ls - 1;
			E.cur = pls + col < ple ? pls + col : ple;
		}
	} else if (is(k, "tui.editor.cursorDown")) {
		size_t le = line_end(E.cur);
		if (le == E.buf.len) {
			if (E.hidx >= 0) {
				E.hidx++;
				if ((size_t)E.hidx >= E.nhist) {
					E.hidx = -1;
					ed_set("");
				} else ed_set(E.hist[E.hidx]);
			}
		} else {
			size_t col = E.cur - line_start(E.cur), nls = le + 1, nle = line_end(nls);
			E.cur = nls + col < nle ? nls + col : nle;
		}
	} else if (is(k, "tui.editor.deleteCharBackward")) {
		ed_snapshot();
		ed_delete(prev_cp(E.cur), E.cur);
		changed = true;
	} else if (is(k, "tui.editor.deleteCharForward")) {
		ed_snapshot();
		ed_delete(E.cur, next_cp(E.cur));
		changed = true;
	} else if (is(k, "tui.editor.deleteWordBackward")) {
		ed_snapshot();
		size_t w = word_left(E.cur);
		free(E.kill);
		E.kill = xstrndup(E.buf.s + w, E.cur - w);
		ed_delete(w, E.cur);
		changed = true;
	} else if (is(k, "tui.editor.deleteWordForward")) {
		ed_snapshot();
		size_t w = word_right(E.cur);
		free(E.kill);
		E.kill = xstrndup(E.buf.s + E.cur, w - E.cur);
		ed_delete(E.cur, w);
		changed = true;
	} else if (is(k, "tui.editor.deleteToLineStart")) {
		ed_snapshot();
		size_t s = line_start(E.cur);
		free(E.kill);
		E.kill = xstrndup(E.buf.s + s, E.cur - s);
		ed_delete(s, E.cur);
		changed = true;
	} else if (is(k, "tui.editor.deleteToLineEnd")) {
		ed_snapshot();
		size_t e = line_end(E.cur);
		if (e == E.cur && e < E.buf.len) e++;
		free(E.kill);
		E.kill = xstrndup(E.buf.s + E.cur, e - E.cur);
		ed_delete(E.cur, e);
		changed = true;
	} else if (is(k, "tui.editor.yank")) {
		if (E.kill) {
			ed_snapshot();
			ed_insert(E.kill);
			changed = true;
		}
	} else if (k->text[0] && (unsigned char)k->text[0] >= 32) {
		if (k->text[0] == ' ' || E.buf.len == 0) ed_snapshot();
		ed_insert(k->text);
		changed = true;
	} else if (!strcmp(k->id, "space")) {
		ed_insert(" ");
		changed = true;
	}
	if (changed) ac_update();
}

static void process_input(void) {
	key_t_ k;
	while (next_key(&k)) {
		handle_key(&k);
		free(k.paste);
		if (pending_submit && A.running) {
			// while running: enter = steer, alt+enter = follow-up
			agent_queue(pending_follow ? &A.follow : &A.steer, pending_submit);
			free(pending_submit);
			pending_submit = NULL;
		}
	}
}

// called during agent runs (stream/tools)
static void tui_idle(void) {
	bridge_poll();
	read_input(0);
	if (inq.len) {
		process_input();
		draw();
	} else if (resized || mono_ms() - L.last_draw > 100) draw();
}

static void http_watch(void) { tui_idle(); }

static void submit(char *text) {
	if (text[0] == '/' && run_command(text)) return;
	if (text[0] == '!') {
		bool exclude = text[1] == '!';
		const char *cmd = text + (exclude ? 2 : 1);
		A.running = true;
		L.working = "Running";
		draw();
		agent_user_bash(cmd, exclude);
		A.running = false;
		return;
	}
	L.started = mono_ms();
	agent_prompt(text, NULL);
	// queued follow-ups after settling
	while (!quit_requested && (A.follow.n || A.steer.n)) {
		strq_t *q = A.steer.n ? &A.steer : &A.follow;
		char *t = q->v[0];
		memmove(q->v, q->v + 1, sizeof(char *) * (q->n - 1));
		q->n--;
		agent_prompt(t, NULL);
		free(t);
	}
}

static void restore_at_exit(void) { raw_disable(); }

int mode_interactive(const char *first, yyjson_mut_val *images, char **rest, size_t nrest) {
	theme_load(setting_str("theme", "system"));
	load_keybindings();
	L.hide_thinking = setting_bool("hideThinkingBlock", false);
	E.hidx = -1;
	// history from this session's user messages
	for (size_t i = 0; i < SES.n; i++) {
		yyjson_mut_val *m = mobj(SES.e[i].v, "message");
		if (m && mstr(m, "role") && !strcmp(mstr(m, "role"), "user")) {
			char *t = msg_text(m);
			hist_add(t);
			free(t);
		}
	}
	update_size();
	signal(SIGWINCH, on_winch);
	signal(SIGINT, SIG_IGN);
	atexit(restore_at_exit);
	raw_enable();
	A.emit = on_event;
	A.idle = tui_idle;
	BRIDGE_UI = (bridge_ui_t){ui_notify, ui_select, ui_input, ui_status, ui_set_editor};
	A.tool_update = on_tool_update;
	g_http_watch_fd = 0;
	g_http_watch_cb = http_watch;
	out("\x1b[2J\x1b[H"); // start on a clean screen
	header();
	if (SES.n) replay_session();
	if (first) {
		char *t = xstrdup(first);
		hist_add(t);
		L.started = mono_ms();
		agent_prompt(t, images);
		free(t);
	}
	for (size_t i = 0; i < nrest && !quit_requested; i++) agent_prompt(rest[i], NULL);
	draw();
	while (!quit_requested) {
		read_input(resized ? 0 : bridge_active() ? 100 : 500);
		bridge_poll();
		char *ext = bridge_take_pending();
		if (ext) {
			submit(ext);
			free(ext);
		}
		process_input();
		if (pending_submit) {
			char *t = pending_submit;
			pending_submit = NULL;
			submit(t);
			free(t);
		}
		if (!quit_requested) draw();
	}
	// leave the screen tidy: drop the live region
	if (L.cursor_row > 0) {
		char *s = xasprintf("\x1b[%dA", L.cursor_row);
		out(s);
		free(s);
	}
	out("\r\x1b[J");
	raw_disable();
	if (SES.file && SES.flushed) printf("Resume this session with: cpi --session %s\n", SES.id);
	return 0;
}
