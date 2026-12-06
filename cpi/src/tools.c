// Built-in tools: read, bash, edit, write, grep, find, ls (behavior mirrors pi's core/tools/*.ts)
#include "tools.h"

#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <poll.h>
#include <signal.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <sys/stat.h>
#include <sys/wait.h>
#include <unistd.h>

#include "config.h"
#include "llm.h"

#define MAX_LINES 2000
#define MAX_BYTES (50 * 1024)
#define GREP_MAX_LINE 500

// ---------------------------------------------------------------- truncation

char *format_size(size_t b) {
	if (b < 1024) return xasprintf("%zuB", b);
	if (b < 1024 * 1024) return xasprintf("%.1fKB", b / 1024.0);
	return xasprintf("%.1fMB", b / (1024.0 * 1024.0));
}

typedef struct {
	const char **p;
	size_t *len;
	size_t n;
} lines_t;

static lines_t split_lines(const char *s) {
	lines_t l = {0};
	size_t total = strlen(s);
	if (!total) return l;
	size_t cap = 64;
	l.p = xmalloc(sizeof(char *) * cap);
	l.len = xmalloc(sizeof(size_t) * cap);
	const char *start = s;
	for (const char *c = s;; c++) {
		if (*c == '\n' || *c == 0) {
			if (*c == 0 && c == start && l.n) break; // trailing newline: drop final empty
			if (l.n == cap) {
				cap *= 2;
				l.p = xrealloc(l.p, sizeof(char *) * cap);
				l.len = xrealloc(l.len, sizeof(size_t) * cap);
			}
			l.p[l.n] = start;
			l.len[l.n++] = (size_t)(c - start);
			if (*c == 0) break;
			start = c + 1;
		}
	}
	return l;
}

static bool line_blank(const char *p, size_t n) {
	for (size_t i = 0; i < n; i++)
		if (p[i] != ' ' && p[i] != '\t' && p[i] != '\r' && p[i] != '\n') return false;
	return true;
}

trunc_t truncate_head(const char *s, size_t max_lines, size_t max_bytes) {
	trunc_t r = {0};
	r.total_bytes = strlen(s);
	lines_t l = split_lines(s);
	r.total_lines = l.n;
	if (l.n <= max_lines && r.total_bytes <= max_bytes) {
		r.content = xstrdup(s);
		r.output_lines = l.n;
		r.output_bytes = r.total_bytes;
		goto done;
	}
	r.truncated = true;
	if (l.n && l.len[0] > max_bytes) {
		r.content = xstrdup("");
		r.by = "bytes";
		r.first_line_exceeds = true;
		goto done;
	}
	sb_t b = {0};
	size_t bytes = 0, i;
	r.by = "lines";
	for (i = 0; i < l.n && i < max_lines; i++) {
		size_t lb = l.len[i] + (i > 0);
		if (bytes + lb > max_bytes) {
			r.by = "bytes";
			break;
		}
		if (i) sb_putc(&b, '\n');
		sb_putn(&b, l.p[i], l.len[i]);
		bytes += lb;
	}
	r.output_lines = i;
	if (i >= max_lines && bytes <= max_bytes) r.by = "lines";
	r.content = sb_take(&b);
	r.output_bytes = strlen(r.content);
done:
	free(l.p);
	free(l.len);
	return r;
}

trunc_t truncate_tail(const char *s, size_t max_lines, size_t max_bytes) {
	trunc_t r = {0};
	r.total_bytes = strlen(s);
	lines_t l = split_lines(s);
	r.total_lines = l.n;
	if (l.n <= max_lines && r.total_bytes <= max_bytes) {
		r.content = xstrdup(s);
		r.output_lines = l.n;
		r.output_bytes = r.total_bytes;
		free(l.p);
		free(l.len);
		return r;
	}
	r.truncated = true;
	r.by = "lines";
	// collect from the end
	size_t *keep_start = xmalloc(sizeof(size_t) * (l.n + 1));
	size_t nk = 0, bytes = 0;
	char *partial = NULL;
	bool all_blank = true;
	for (size_t ii = l.n; ii > 0 && nk < max_lines; ii--) {
		size_t i = ii - 1;
		size_t lb = l.len[i] + (nk > 0);
		if (bytes + lb > max_bytes) {
			r.by = "bytes";
			long remaining = (long)max_bytes - (long)bytes - (nk > 0 ? 1 : 0);
			if (nk == 0 || (!line_blank(l.p[i], l.len[i]) && all_blank && remaining > 0)) {
				size_t start = l.len[i] > (size_t)remaining ? l.len[i] - (size_t)remaining : 0;
				while (start < l.len[i] && ((unsigned char)l.p[i][start] & 0xC0) == 0x80) start++;
				partial = xstrndup(l.p[i] + start, l.len[i] - start);
				r.last_line_partial = true;
			}
			break;
		}
		if (!line_blank(l.p[i], l.len[i])) all_blank = false;
		keep_start[nk++] = i;
		bytes += lb;
	}
	sb_t b = {0};
	bool first = true;
	if (partial) {
		sb_puts(&b, partial);
		first = false;
		free(partial);
	}
	for (size_t k = nk; k > 0; k--) {
		if (!first) sb_putc(&b, '\n');
		first = false;
		size_t i = keep_start[k - 1];
		sb_putn(&b, l.p[i], l.len[i]);
	}
	r.output_lines = nk + (r.last_line_partial ? 1 : 0);
	if (r.output_lines >= max_lines && bytes <= max_bytes) r.by = "lines";
	r.content = sb_take(&b);
	r.output_bytes = strlen(r.content);
	free(keep_start);
	free(l.p);
	free(l.len);
	return r;
}

// ---------------------------------------------------------------- paths

static void strip_unicode_spaces(sb_t *b, const char *p) {
	// pi normalizes unicode spaces (NBSP etc.) to ASCII spaces in tool paths
	for (const unsigned char *s = (const unsigned char *)p; *s;) {
		if (s[0] == 0xC2 && s[1] == 0xA0) {
			sb_putc(b, ' ');
			s += 2;
		} else if (s[0] == 0xE2 && s[1] == 0x80 && (s[2] >= 0x80 && s[2] <= 0x8A)) {
			sb_putc(b, ' ');
			s += 3;
		} else if (s[0] == 0xE2 && s[1] == 0x80 && s[2] == 0xAF) {
			sb_putc(b, ' ');
			s += 3;
		} else sb_putc(b, (char)*s++);
	}
}

char *resolve_path_for_tool(const char *p, const char *cwd) {
	if (p[0] == '@') p++; // strip @ prefix
	sb_t b = {0};
	strip_unicode_spaces(&b, p);
	char *clean = sb_take(&b);
	char *r = path_resolve(clean, cwd);
	free(clean);
	return r;
}

static char *resolve_read_path(const char *p, const char *cwd) {
	char *r = resolve_path_for_tool(p, cwd);
	if (file_exists(r)) return r;
	// macOS screenshot names: " AM." -> " AM."
	char *v = str_replace_all(r, " AM.", "\xE2\x80\xAF" "AM.");
	char *v2 = str_replace_all(v, " PM.", "\xE2\x80\xAF" "PM.");
	free(v);
	if (file_exists(v2)) {
		free(r);
		return v2;
	}
	free(v2);
	char *c = str_replace_all(r, "'", "\xE2\x80\x99");
	if (file_exists(c)) {
		free(r);
		return c;
	}
	free(c);
	return r;
}

// ---------------------------------------------------------------- result helpers

static tool_out_t ok(char *text) { return (tool_out_t){.text = text}; }
static tool_out_t fail(char *text) { return (tool_out_t){.text = text, .is_error = true}; }
static const char *arg_str(yyjson_mut_val *a, const char *k) { return mstr(a, k); }
static bool arg_num(yyjson_mut_val *a, const char *k, double *out) {
	yyjson_mut_val *v = mobj(a, k);
	if (yyjson_mut_is_num(v)) {
		*out = yyjson_mut_get_num(v);
		return true;
	}
	if (yyjson_mut_is_str(v)) { // models sometimes send numbers as strings
		char *end;
		double d = strtod(yyjson_mut_get_str(v), &end);
		if (end != yyjson_mut_get_str(v) && !*end) {
			*out = d;
			return true;
		}
	}
	return false;
}
static bool arg_bool(yyjson_mut_val *a, const char *k) {
	yyjson_mut_val *v = mobj(a, k);
	if (yyjson_mut_is_bool(v)) return yyjson_mut_get_bool(v);
	if (yyjson_mut_is_str(v)) return !strcmp(yyjson_mut_get_str(v), "true");
	return false;
}

char *base64_encode(const unsigned char *in, size_t n) {
	static const char *t = "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789+/";
	char *out = xmalloc(((n + 2) / 3) * 4 + 1), *o = out;
	for (size_t i = 0; i < n; i += 3) {
		uint32_t v = (uint32_t)in[i] << 16 | (i + 1 < n ? (uint32_t)in[i + 1] << 8 : 0) | (i + 2 < n ? in[i + 2] : 0);
		*o++ = t[(v >> 18) & 63];
		*o++ = t[(v >> 12) & 63];
		*o++ = i + 1 < n ? t[(v >> 6) & 63] : '=';
		*o++ = i + 2 < n ? t[v & 63] : '=';
	}
	*o = 0;
	return out;
}

static const char *image_mime(const unsigned char *b, size_t n) {
	if (n >= 3 && b[0] == 0xFF && b[1] == 0xD8 && b[2] == 0xFF) return "image/jpeg";
	if (n >= 8 && !memcmp(b, "\x89PNG\r\n\x1a\n", 8)) return "image/png";
	if (n >= 6 && (!memcmp(b, "GIF87a", 6) || !memcmp(b, "GIF89a", 6))) return "image/gif";
	if (n >= 12 && !memcmp(b, "RIFF", 4) && !memcmp(b + 8, "WEBP", 4)) return "image/webp";
	if (n >= 2 && b[0] == 'B' && b[1] == 'M') return "image/bmp";
	return NULL;
}

// ---------------------------------------------------------------- read

static tool_out_t t_read(yyjson_mut_val *args, tool_ctx_t *ctx) {
	const char *path = arg_str(args, "path");
	if (!path) return fail(xstrdup("Validation failed for tool \"read\": path: must be string"));
	double off_d = 0, lim_d = 0;
	bool has_off = arg_num(args, "offset", &off_d), has_lim = arg_num(args, "limit", &lim_d);
	char *abs = resolve_read_path(path, ctx->cwd);
	if (access(abs, R_OK) != 0) {
		char *e = xasprintf("ENOENT: no such file or directory, access '%s'", abs);
		if (errno == EACCES) {
			free(e);
			e = xasprintf("EACCES: permission denied, access '%s'", abs);
		}
		free(abs);
		return fail(e);
	}
	if (is_dir(abs)) {
		char *e = xasprintf("EISDIR: illegal operation on a directory, read");
		free(abs);
		return fail(e);
	}
	size_t n;
	char *data = read_file(abs, &n);
	if (!data) {
		char *e = xasprintf("Could not read file: %s", abs);
		free(abs);
		return fail(e);
	}
	const char *mime = image_mime((unsigned char *)data, n);
	if (mime && strcmp(mime, "image/bmp")) {
		// ponytail: no resize/convert (pi resizes to 2000x2000); bmp falls through as text
		tool_out_t r = ok(xasprintf("Read image file [%s]", mime));
		char *b64 = base64_encode((unsigned char *)data, n);
		yyjson_mut_val *arr = yyjson_mut_arr(DOC), *img = yyjson_mut_obj(DOC);
		mset_str(DOC, img, "type", "image");
		mset_str(DOC, img, "data", b64);
		mset_str(DOC, img, "mimeType", mime);
		yyjson_mut_arr_append(arr, img);
		r.extra = arr;
		r.structured = yyjson_mut_obj(DOC);
		mset_str(DOC, r.structured, "type", "image");
		mset_str(DOC, r.structured, "data", b64);
		mset_str(DOC, r.structured, "mimeType", mime);
		mset_str(DOC, r.structured, "note", r.text);
		free(b64);
		free(data);
		free(abs);
		return r;
	}
	free(abs);
	// split into lines (like text.split("\n"))
	size_t total = 1;
	for (size_t i = 0; i < n; i++)
		if (data[i] == '\n') total++;
	size_t start = has_off && off_d > 0 ? (size_t)(off_d - 1) : 0;
	if (start >= total) {
		free(data);
		char *offs = has_off ? xasprintf("%g", off_d) : xstrdup("undefined");
		char *e = xasprintf("Offset %s is beyond end of file (%zu lines total)", offs, total);
		free(offs);
		return fail(e);
	}
	// locate selected slice
	const char *p = data;
	for (size_t line = 0; line < start; line++) p = strchr(p, '\n') + 1;
	size_t end_line = has_lim ? start + (size_t)(lim_d < 0 ? 0 : lim_d) : total;
	if (end_line > total) end_line = total;
	const char *q = p;
	for (size_t line = start; line < end_line && q; line++) {
		const char *nl = strchr(q, '\n');
		if (line + 1 == end_line || !nl) {
			q = nl ? nl : data + n;
			break;
		}
		q = nl + 1;
	}
	if (!q) q = data + n;
	char *sel = xstrndup(p, (size_t)(q - p));
	trunc_t t = truncate_head(sel, MAX_LINES, MAX_BYTES);
	size_t sd = start + 1;
	char *out;
	if (t.first_line_exceeds) {
		const char *nl = strchr(sel, '\n');
		size_t flb = nl ? (size_t)(nl - sel) : strlen(sel);
		char *fs = format_size(flb), *ms = format_size(MAX_BYTES);
		out = xasprintf("[Line %zu is %s, exceeds %s limit. Use bash: sed -n '%zup' %s | head -c %d]", sd, fs, ms, sd, path, MAX_BYTES);
		free(fs);
		free(ms);
	} else if (t.truncated) {
		size_t ed = sd + t.output_lines - 1;
		if (!strcmp(t.by, "lines"))
			out = xasprintf("%s\n\n[Showing lines %zu-%zu of %zu. Use offset=%zu to continue.]", t.content, sd, ed, total, ed + 1);
		else {
			char *ms = format_size(MAX_BYTES);
			out = xasprintf("%s\n\n[Showing lines %zu-%zu of %zu (%s limit). Use offset=%zu to continue.]", t.content, sd, ed, total, ms, ed + 1);
			free(ms);
		}
	} else if (has_lim && end_line < total) {
		out = xasprintf("%s\n\n[%zu more lines in file. Use offset=%zu to continue.]", t.content, total - end_line, end_line + 1);
	} else out = xstrdup(t.content);
	free(t.content);
	free(sel);
	free(data);
	tool_out_t r = ok(out);
	r.structured = yyjson_mut_strcpy(DOC, out);
	return r;
}

// ---------------------------------------------------------------- bash

static void sanitize(sb_t *b) {
	size_t w = 0;
	for (size_t i = 0; i < b->len; i++) {
		unsigned char c = (unsigned char)b->s[i];
		if (c < 0x20 && c != '\t' && c != '\n' && c != '\r') continue;
		// U+FFF9..U+FFFB
		if (c == 0xEF && i + 2 < b->len && (unsigned char)b->s[i + 1] == 0xBF && (unsigned char)b->s[i + 2] >= 0xB9 &&
		    (unsigned char)b->s[i + 2] <= 0xBB) {
			i += 2;
			continue;
		}
		b->s[w++] = (char)c;
	}
	b->len = w;
	if (b->s) b->s[w] = 0;
}

static size_t g_last_update_len;
static size_t *ctx_last_len(tool_ctx_t *ctx) {
	(void)ctx;
	return &g_last_update_len;
}

int run_shell(const char *command, const char *cwd, double timeout_s, tool_ctx_t *ctx, sb_t *out, char **err) {
	if (!is_dir(cwd)) {
		*err = xasprintf("Working directory does not exist: %s\nCannot execute bash commands.", cwd);
		return -3;
	}
	int fds[2];
	if (pipe2(fds, O_CLOEXEC) < 0) {
		*err = xstrdup(strerror(errno));
		return -3;
	}
	char *sh = shell_path();
	const char *prefix = setting_str("shellCommandPrefix", NULL);
	char *full = prefix ? xasprintf("%s\n%s", prefix, command) : xstrdup(command);
	pid_t pid = fork();
	if (pid == 0) {
		setsid();
		int devnull = open("/dev/null", O_RDONLY);
		dup2(devnull, 0);
		dup2(fds[1], 1);
		dup2(fds[1], 2);
		if (chdir(cwd) != 0) _exit(126);
		char *bin = path_join(G.agent_dir, "bin");
		const char *path = getenv("PATH");
		if (!path || !strstr(path, bin)) {
			char *np = path && *path ? xasprintf("%s:%s", bin, path) : xstrdup(bin);
			setenv("PATH", np, 1);
		}
		unsetenv("PI_SESSION_ID");
		unsetenv("PI_SESSION_FILE");
		unsetenv("PI_PROVIDER");
		unsetenv("PI_MODEL");
		unsetenv("PI_REASONING_LEVEL");
		if (ctx->session_id) setenv("PI_SESSION_ID", ctx->session_id, 1);
		if (ctx->session_file) setenv("PI_SESSION_FILE", ctx->session_file, 1);
		if (ctx->provider) setenv("PI_PROVIDER", ctx->provider, 1);
		if (ctx->model) setenv("PI_MODEL", ctx->model, 1);
		if (ctx->thinking) setenv("PI_REASONING_LEVEL", ctx->thinking, 1);
		signal(SIGPIPE, SIG_DFL);
		signal(SIGINT, SIG_DFL);
		execl(sh, sh, "-c", full, (char *)NULL);
		_exit(127);
	}
	free(sh);
	free(full);
	close(fds[1]);
	if (pid < 0) {
		close(fds[0]);
		*err = xstrdup(strerror(errno));
		return -3;
	}
	double start = mono_ms(), last_update = 0;
	int result = 0;
	bool done = false;
	char buf[65536];
	while (!done) {
		struct pollfd pf = {.fd = fds[0], .events = POLLIN};
		int pr = poll(&pf, 1, 50);
		if (pr > 0) {
			ssize_t n = read(fds[0], buf, sizeof buf);
			if (n > 0) sb_putn(out, buf, (size_t)n);
			else done = true; // EOF: shell and every child holding the pipe exited
		}
		if (ctx->should_abort && ctx->should_abort(ctx->ud)) {
			kill(-pid, SIGKILL);
			result = -1;
			break;
		}
		if (timeout_s > 0 && mono_ms() - start > timeout_s * 1000) {
			kill(-pid, SIGKILL);
			result = -2;
			break;
		}
		if (ctx->on_update && out->len != *ctx_last_len(ctx) && mono_ms() - last_update > 100) {
			last_update = mono_ms();
			sanitize(out);
			*ctx_last_len(ctx) = out->len;
			ctx->on_update(ctx->ud, out->s ? out->s : "");
		}
	}
	close(fds[0]);
	int status = 0;
	waitpid(pid, &status, 0);
	sanitize(out);
	if (result < 0) return result;
	if (WIFEXITED(status)) return WEXITSTATUS(status);
	if (WIFSIGNALED(status)) return 128 + WTERMSIG(status);
	return 1;
}

static char *write_temp_output(const char *content) {
	const char *tmp = getenv("TMPDIR");
	unsigned char r[8];
	random_bytes(r, 8);
	char *path = xasprintf("%s/pi-bash-%02x%02x%02x%02x%02x%02x%02x%02x.log", tmp && *tmp ? tmp : "/tmp", r[0], r[1], r[2], r[3], r[4], r[5], r[6], r[7]);
	int fd = open(path, O_WRONLY | O_CREAT | O_EXCL, 0600);
	if (fd >= 0) {
		size_t n = strlen(content), off = 0;
		while (off < n) {
			ssize_t w = write(fd, content + off, n - off);
			if (w <= 0) break;
			off += (size_t)w;
		}
		close(fd);
	}
	return path;
}

// shared by the bash tool and user `!` commands: formats output like pi
char *format_shell_output(const char *output, const char *empty, bool *truncated_out, char **full_path_out);
char *format_shell_output(const char *output, const char *empty, bool *truncated_out, char **full_path_out) {
	trunc_t t = truncate_tail(output, MAX_LINES, MAX_BYTES);
	char *text = xstrdup(*t.content ? t.content : empty);
	if (truncated_out) *truncated_out = t.truncated;
	if (t.truncated) {
		char *path = write_temp_output(output);
		size_t sl = t.total_lines - t.output_lines + 1, el = t.total_lines;
		char *n;
		if (t.last_line_partial) {
			// size of the last line
			const char *last = strrchr(output, '\n');
			size_t total = strlen(output);
			size_t ll = last ? (last == output + total - 1 ? 0 : total - (size_t)(last - output) - 1) : total;
			if (last && last == output + total - 1) {
				const char *prev = last;
				while (prev > output && prev[-1] != '\n') prev--;
				ll = (size_t)(last - prev);
			}
			char *ob = format_size(t.output_bytes), *lb = format_size(ll);
			n = xasprintf("%s\n\n[Showing last %s of line %zu (line is %s). Full output: %s]", text, ob, sl, lb, path);
			free(ob);
			free(lb);
		} else if (!strcmp(t.by, "lines")) n = xasprintf("%s\n\n[Showing lines %zu-%zu of %zu. Full output: %s]", text, sl, el, t.total_lines, path);
		else {
			char *ms = format_size(MAX_BYTES);
			n = xasprintf("%s\n\n[Showing lines %zu-%zu of %zu (%s limit). Full output: %s]", text, sl, el, t.total_lines, ms, path);
			free(ms);
		}
		free(text);
		text = n;
		if (full_path_out) *full_path_out = path;
		else free(path);
	}
	free(t.content);
	return text;
}

static char *append_status(char *text, const char *status) {
	char *r = *text ? xasprintf("%s\n\n%s", text, status) : xstrdup(status);
	free(text);
	return r;
}

static tool_out_t t_bash(yyjson_mut_val *args, tool_ctx_t *ctx) {
	const char *command = arg_str(args, "command");
	if (!command) return fail(xstrdup("Validation failed for tool \"bash\": command: must be string"));
	double timeout = 0;
	if (arg_num(args, "timeout", &timeout) && timeout <= 0)
		return fail(xstrdup("Invalid timeout: must be a finite number of seconds"));
	sb_t out = {0};
	char *err = NULL;
	g_last_update_len = 0;
	if (ctx->on_update) ctx->on_update(ctx->ud, NULL); // pi emits an empty update when the command starts
	double t0 = mono_ms();
	int code = run_shell(command, ctx->cwd, timeout, ctx, &out, &err);
	if (ctx->on_update && out.len && out.len != g_last_update_len) {
		trunc_t tt = truncate_tail(out.s, MAX_LINES, MAX_BYTES);
		ctx->on_update(ctx->ud, tt.content);
		free(tt.content);
	}
	if (code == -3) {
		sb_free(&out);
		return fail(err);
	}
	char *full_path = NULL;
	bool truncated = false;
	char *text = format_shell_output(out.s ? out.s : "", code < 0 ? "" : "(no output)", &truncated, &full_path);
	tool_out_t r;
	if (code == -1) r = fail(append_status(text, "Command aborted"));
	else if (code == -2) {
		char *st = xasprintf("Command timed out after %g seconds", timeout);
		r = fail(append_status(text, st));
		free(st);
	} else if (code != 0) {
		char *st = xasprintf("Command exited with code %d", code);
		r = fail(append_status(text, st));
		free(st);
	} else r = ok(text);
	if (code >= 0) {
		// structuredContent like pi: full output up to 1MB
		r.structured = yyjson_mut_obj(DOC);
		size_t ol = out.len > 1024 * 1024 ? 1024 * 1024 : out.len;
		char *o = xstrndup(out.s ? out.s : "", ol);
		mset_str(DOC, r.structured, "output", o);
		free(o);
		mset_bool(DOC, r.structured, "truncated", out.len > ol);
		if (out.len > ol && full_path) mset_str(DOC, r.structured, "full_output_path", full_path);
		mset_int(DOC, r.structured, "exit_code", code);
		mset_real(DOC, r.structured, "wall_time_seconds", (double)(long long)((mono_ms() - t0) / 100) / 10);
	}
	sb_free(&out);
	if (full_path) {
		r.details = yyjson_mut_obj(DOC);
		mset_str(DOC, r.details, "fullOutputPath", full_path);
		free(full_path);
	}
	return r;
}

// ---------------------------------------------------------------- write / edit

static tool_out_t t_write(yyjson_mut_val *args, tool_ctx_t *ctx) {
	const char *path = arg_str(args, "path"), *content = arg_str(args, "content");
	if (!path) return fail(xstrdup("Validation failed for tool \"write\": path: must be string"));
	if (!content) return fail(xstrdup("Validation failed for tool \"write\": content: must be string"));
	char *abs = resolve_path_for_tool(path, ctx->cwd);
	char *dir = path_dirname(abs);
	mkdir_p(dir);
	free(dir);
	int fd = open(abs, O_WRONLY | O_CREAT | O_TRUNC, 0644);
	if (fd < 0) {
		char *e = xasprintf("%s: %s, open '%s'", errno == EACCES ? "EACCES" : errno == EISDIR ? "EISDIR" : "ENOENT", strerror(errno), abs);
		free(abs);
		return fail(e);
	}
	size_t n = yyjson_mut_get_len(mobj(args, "content")), off = 0;
	while (off < n) {
		ssize_t w = write(fd, content + off, n - off);
		if (w <= 0) break;
		off += (size_t)w;
	}
	close(fd);
	free(abs);
	return ok(xasprintf("Successfully wrote to %s", path));
}

static tool_out_t t_edit(yyjson_mut_val *args, tool_ctx_t *ctx) {
	const char *path = arg_str(args, "path");
	if (!path) return fail(xstrdup("Validation failed for tool \"edit\": path: must be string"));
	// prepareEditArguments: edits as JSON string, single object, or legacy oldText/newText
	yyjson_mut_val *edits = mobj(args, "edits");
	if (yyjson_mut_is_str(edits)) {
		yyjson_doc *d = yyjson_read(yyjson_mut_get_str(edits), yyjson_mut_get_len(edits), 0);
		yyjson_val *r = d ? yyjson_doc_get_root(d) : NULL;
		if (yyjson_is_arr(r)) edits = yyjson_val_mut_copy(DOC, r);
		else if (yyjson_is_obj(r)) {
			edits = yyjson_mut_arr(DOC);
			yyjson_mut_arr_append(edits, yyjson_val_mut_copy(DOC, r));
		}
		if (d) yyjson_doc_free(d);
	} else if (yyjson_mut_is_obj(edits)) {
		yyjson_mut_val *a = yyjson_mut_arr(DOC);
		yyjson_mut_arr_append(a, yyjson_mut_val_mut_copy(DOC, edits));
		edits = a;
	}
	if (mstr(args, "oldText") && mstr(args, "newText")) {
		yyjson_mut_val *a = yyjson_mut_arr(DOC), *x;
		size_t i, n;
		if (yyjson_mut_is_arr(edits)) yyjson_mut_arr_foreach(edits, i, n, x) yyjson_mut_arr_append(a, yyjson_mut_val_mut_copy(DOC, x));
		yyjson_mut_val *e = yyjson_mut_obj(DOC);
		mset_str(DOC, e, "oldText", mstr(args, "oldText"));
		mset_str(DOC, e, "newText", mstr(args, "newText"));
		yyjson_mut_arr_append(a, e);
		edits = a;
	}
	if (!yyjson_mut_is_arr(edits) || !yyjson_mut_arr_size(edits))
		return fail(xstrdup("Edit tool input is invalid. edits must contain at least one replacement."));
	char *abs = resolve_path_for_tool(path, ctx->cwd);
	if (access(abs, R_OK | W_OK) != 0) {
		char *e = xasprintf("Could not edit file: %s. Error code: %s.", path, errno == EACCES ? "EACCES" : "ENOENT");
		free(abs);
		return fail(e);
	}
	size_t n;
	char *raw = read_file(abs, &n);
	char *err = NULL;
	char *result = raw ? apply_edits(raw, edits, path, &err) : NULL;
	free(raw);
	if (!result) {
		free(abs);
		return fail(err ? err : xstrdup("Could not read file"));
	}
	bool wrote = write_file_atomic(abs, result, strlen(result), 0644);
	struct stat st;
	(void)st;
	free(result);
	free(abs);
	if (!wrote) return fail(xasprintf("Could not write file: %s", path));
	return ok(xasprintf("Successfully replaced %zu block(s) in %s.", yyjson_mut_arr_size(edits), path));
}

// ---------------------------------------------------------------- ls

static int ci_cmp(const void *a, const void *b) {
	int r = strcasecmp(*(const char **)a, *(const char **)b);
	return r ? r : strcmp(*(const char **)a, *(const char **)b);
}

static tool_out_t t_ls(yyjson_mut_val *args, tool_ctx_t *ctx) {
	const char *path = arg_str(args, "path");
	double lim = 500;
	arg_num(args, "limit", &lim);
	size_t limit = lim < 1 ? 1 : (size_t)lim;
	char *dir = resolve_path_for_tool(path && *path ? path : ".", ctx->cwd);
	if (!file_exists(dir)) {
		char *e = xasprintf("Path not found: %s", dir);
		free(dir);
		return fail(e);
	}
	if (!is_dir(dir)) {
		char *e = xasprintf("Not a directory: %s", dir);
		free(dir);
		return fail(e);
	}
	DIR *d = opendir(dir);
	if (!d) {
		char *e = xasprintf("Cannot read directory: %s", strerror(errno));
		free(dir);
		return fail(e);
	}
	size_t cap = 64, n = 0;
	char **names = xmalloc(sizeof(char *) * cap);
	struct dirent *de;
	while ((de = readdir(d))) {
		if (!strcmp(de->d_name, ".") || !strcmp(de->d_name, "..")) continue;
		if (n == cap) names = xrealloc(names, sizeof(char *) * (cap *= 2));
		names[n++] = xstrdup(de->d_name);
	}
	closedir(d);
	qsort(names, n, sizeof(char *), ci_cmp);
	sb_t b = {0};
	size_t count = 0;
	bool limit_hit = false;
	for (size_t i = 0; i < n; i++) {
		if (count >= limit) {
			limit_hit = true;
			break;
		}
		char *full = path_join(dir, names[i]);
		struct stat st;
		if (stat(full, &st) == 0) {
			if (count) sb_putc(&b, '\n');
			sb_puts(&b, names[i]);
			if (S_ISDIR(st.st_mode)) sb_putc(&b, '/');
			count++;
		}
		free(full);
	}
	for (size_t i = 0; i < n; i++) free(names[i]);
	free(names);
	free(dir);
	if (!count) {
		sb_free(&b);
		return ok(xstrdup("(empty directory)"));
	}
	trunc_t t = truncate_head(b.s, (size_t)-1, MAX_BYTES);
	sb_free(&b);
	sb_t o = {0};
	sb_puts(&o, t.content);
	char *notices[2] = {0};
	int nn = 0;
	if (limit_hit) notices[nn++] = xasprintf("%zu entries limit reached. Use limit=%zu for more", limit, limit * 2);
	if (t.truncated) {
		char *ms = format_size(MAX_BYTES);
		notices[nn++] = xasprintf("%s limit reached", ms);
		free(ms);
	}
	if (nn) {
		sb_puts(&o, "\n\n[");
		for (int i = 0; i < nn; i++) {
			if (i) sb_puts(&o, ". ");
			sb_puts(&o, notices[i]);
			free(notices[i]);
		}
		sb_putc(&o, ']');
	}
	free(t.content);
	return ok(sb_take(&o));
}

// ---------------------------------------------------------------- grep / find (rg / fd)

static char *find_tool_bin(const char *name) {
	char *local = xasprintf("%s/bin/%s", G.agent_dir, name);
	if (access(local, X_OK) == 0) return local;
	free(local);
	const char *path = getenv("PATH");
	if (!path) return NULL;
	char *p = xstrdup(path), *save = NULL;
	for (char *dir = strtok_r(p, ":", &save); dir; dir = strtok_r(NULL, ":", &save)) {
		char *c = xasprintf("%s/%s", dir, name);
		if (access(c, X_OK) == 0) {
			free(p);
			return c;
		}
		free(c);
	}
	free(p);
	// some distros name fd "fdfind"
	if (!strcmp(name, "fd")) return find_tool_bin("fdfind");
	return NULL;
}

typedef struct {
	pid_t pid;
	int out_fd, err_fd;
} child_t;

static bool spawn_child(char *const argv[], const char *cwd, child_t *c) {
	int o[2], e[2];
	if (pipe2(o, O_CLOEXEC) < 0) return false;
	if (pipe2(e, O_CLOEXEC) < 0) return false;
	pid_t pid = fork();
	if (pid == 0) {
		int devnull = open("/dev/null", O_RDONLY);
		dup2(devnull, 0);
		dup2(o[1], 1);
		dup2(e[1], 2);
		if (cwd && chdir(cwd) != 0) _exit(126);
		execv(argv[0], argv);
		_exit(127);
	}
	close(o[1]);
	close(e[1]);
	c->pid = pid;
	c->out_fd = o[0];
	c->err_fd = e[0];
	return pid > 0;
}

// read child's stdout line by line; cb returns false to stop (kills child). returns exit status.
static int child_lines(child_t *c, bool (*cb)(void *, char *), void *ud, tool_ctx_t *ctx, sb_t *err, bool *aborted, bool *killed) {
	sb_t line = {0};
	char buf[65536];
	bool out_open = true, err_open = true, stop = false;
	while (out_open || err_open) {
		struct pollfd pf[2] = {{.fd = out_open ? c->out_fd : -1, .events = POLLIN}, {.fd = err_open ? c->err_fd : -1, .events = POLLIN}};
		poll(pf, 2, 50);
		if (ctx->should_abort && ctx->should_abort(ctx->ud)) {
			*aborted = true;
			break;
		}
		if (pf[1].revents) {
			ssize_t n = read(c->err_fd, buf, sizeof buf);
			if (n > 0) sb_putn(err, buf, (size_t)n);
			else err_open = false;
		}
		if (pf[0].revents) {
			ssize_t n = read(c->out_fd, buf, sizeof buf);
			if (n <= 0) {
				out_open = false;
				if (line.len && !stop) cb(ud, line.s);
				continue;
			}
			for (ssize_t i = 0; i < n && !stop; i++) {
				if (buf[i] == '\n') {
					if (!cb(ud, line.s ? line.s : (char *)"")) stop = true;
					line.len = 0;
					if (line.s) line.s[0] = 0;
				} else sb_putc(&line, buf[i]);
			}
			if (stop) break;
		}
	}
	sb_free(&line);
	if (*aborted || stop) {
		kill(c->pid, SIGTERM);
		*killed = stop;
	}
	close(c->out_fd);
	close(c->err_fd);
	int status = 0;
	waitpid(c->pid, &status, 0);
	return WIFEXITED(status) ? WEXITSTATUS(status) : -1;
}

typedef struct {
	const char *search_path;
	bool is_dir;
	size_t limit, ctxn;
	sb_t out;
	size_t out_bytes, out_lines, matches;
	bool limit_hit, match_limit_reached, lines_truncated, done;
	char *last_file;
	size_t trailing_end;
} grep_st;

static char *decode_rg(yyjson_val *o) {
	const char *t = jstr(o, "text");
	if (t) return xstrdup(t);
	const char *b = jstr(o, "bytes");
	if (!b) return xstrdup("");
	// base64 decode
	size_t n = strlen(b);
	unsigned char *out = xmalloc(n * 3 / 4 + 4);
	size_t o2 = 0;
	uint32_t v = 0;
	int bits = 0;
	for (size_t i = 0; i < n; i++) {
		const char *tbl = "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789+/";
		const char *p = strchr(tbl, b[i]);
		if (!p || b[i] == '=') continue;
		v = v << 6 | (uint32_t)(p - tbl);
		bits += 6;
		if (bits >= 8) {
			bits -= 8;
			out[o2++] = (unsigned char)(v >> bits);
		}
	}
	out[o2] = 0;
	return (char *)out;
}

static char *grep_rel(grep_st *s, const char *file) {
	if (s->is_dir) {
		char *abs = path_resolve(file, s->search_path);
		size_t sl = strlen(s->search_path);
		if (str_starts(abs, s->search_path) && abs[sl] == '/') {
			char *r = xstrdup(abs + sl + 1);
			free(abs);
			return r;
		}
		free(abs);
	}
	return xstrdup(path_basename(file));
}

static void grep_push(grep_st *s, const char *file, size_t lineno, const char *text, bool match) {
	free(s->last_file);
	s->last_file = xstrdup(file);
	char *rel = grep_rel(s, file);
	char *t = xstrdup(text);
	size_t tl = strlen(t);
	if (tl && t[tl - 1] == '\n') t[--tl] = 0;
	if (tl && t[tl - 1] == '\r') t[--tl] = 0;
	// truncate to 500 UTF-16 units (approx: codepoints)
	size_t cps = 0, cut = tl;
	for (size_t i = 0; i < tl; i++) {
		if (((unsigned char)t[i] & 0xC0) != 0x80) {
			if (cps == GREP_MAX_LINE) {
				cut = i;
				break;
			}
			cps++;
		}
	}
	char *line;
	if (cut < tl) {
		t[cut] = 0;
		s->lines_truncated = true;
		line = match ? xasprintf("%s:%zu: %s... [truncated]", rel, lineno, t) : xasprintf("%s-%zu- %s... [truncated]", rel, lineno, t);
	} else line = match ? xasprintf("%s:%zu: %s", rel, lineno, t) : xasprintf("%s-%zu- %s", rel, lineno, t);
	if (s->out_bytes == 0 || s->out_bytes - 1 <= MAX_BYTES) {
		if (s->out_lines) sb_putc(&s->out, '\n');
		sb_puts(&s->out, line);
	}
	s->out_bytes += strlen(line) + 1;
	s->out_lines++;
	free(line);
	free(t);
	free(rel);
}

static bool grep_line(void *ud, char *line) {
	grep_st *s = ud;
	if (s->done || !*line) return !s->done;
	yyjson_doc *d = yyjson_read(line, strlen(line), 0);
	if (!d) return true;
	yyjson_val *e = yyjson_doc_get_root(d);
	const char *type = jstr(e, "type");
	bool match = type && !strcmp(type, "match");
	bool ok_ = match || (type && !strcmp(type, "context"));
	yyjson_val *data = yyjson_obj_get(e, "data");
	char *file = ok_ ? decode_rg(yyjson_obj_get(data, "path")) : NULL;
	yyjson_val *ln = yyjson_obj_get(data, "line_number");
	if (ok_ && *file && yyjson_is_num(ln)) {
		size_t lineno = (size_t)yyjson_get_num(ln);
		char *text = decode_rg(yyjson_obj_get(data, "lines"));
		if (!s->limit_hit) {
			grep_push(s, file, lineno, text, match);
			if (match && ++s->matches >= s->limit) {
				s->limit_hit = true;
				s->trailing_end = lineno + s->ctxn;
			}
		} else {
			bool in_window = s->last_file && !strcmp(file, s->last_file) && lineno <= s->trailing_end;
			if (in_window) grep_push(s, file, lineno, text, false);
			if (match) s->match_limit_reached = true;
			if (s->match_limit_reached && !(in_window && lineno < s->trailing_end)) s->done = true;
		}
		free(text);
	}
	free(file);
	yyjson_doc_free(d);
	return !s->done;
}

static char *notices_join(char **notices, int n, const char *base) {
	sb_t o = {0};
	sb_puts(&o, base);
	if (n) {
		sb_puts(&o, "\n\n[");
		for (int i = 0; i < n; i++) {
			if (i) sb_puts(&o, ". ");
			sb_puts(&o, notices[i]);
			free(notices[i]);
		}
		sb_putc(&o, ']');
	}
	return sb_take(&o);
}

static tool_out_t t_grep(yyjson_mut_val *args, tool_ctx_t *ctx) {
	const char *pattern = arg_str(args, "pattern");
	if (!pattern) return fail(xstrdup("Validation failed for tool \"grep\": pattern: must be string"));
	char *rg = find_tool_bin("rg");
	if (!rg) return fail(xstrdup("ripgrep (rg) is not available and could not be downloaded"));
	const char *sp = arg_str(args, "path");
	char *search = resolve_path_for_tool(sp && *sp ? sp : ".", ctx->cwd);
	struct stat st;
	if (stat(search, &st) != 0) {
		char *e = xasprintf("Path not found: %s", search);
		free(search);
		free(rg);
		return fail(e);
	}
	double cv = 0, lv = 100;
	arg_num(args, "context", &cv);
	arg_num(args, "limit", &lv);
	grep_st s = {.search_path = search, .is_dir = S_ISDIR(st.st_mode), .limit = lv < 1 ? 1 : (size_t)lv, .ctxn = cv > 0 ? (size_t)cv : 0};
	char *argv[24];
	int a = 0;
	argv[a++] = rg;
	argv[a++] = "--no-config";
	argv[a++] = "--json";
	argv[a++] = "--line-number";
	argv[a++] = "--color=never";
	argv[a++] = "--hidden";
	if (arg_bool(args, "ignoreCase")) argv[a++] = "--ignore-case";
	if (arg_bool(args, "literal")) argv[a++] = "--fixed-strings";
	char *glob = NULL, *ctxs = NULL;
	const char *g = arg_str(args, "glob");
	if (g) {
		bool neg = g[0] == '!';
		const char *gp = g + neg;
		while (str_starts(gp, "./")) gp += 2;
		glob = xasprintf("%s%s", neg ? "!" : "", gp);
		argv[a++] = "--glob";
		argv[a++] = glob;
	}
	if (s.ctxn) {
		ctxs = xasprintf("%zu", s.ctxn);
		argv[a++] = "--context";
		argv[a++] = ctxs;
	}
	argv[a++] = "--";
	argv[a++] = (char *)pattern;
	argv[a++] = s.is_dir ? "." : search;
	argv[a] = NULL;
	child_t c;
	tool_out_t r;
	if (!spawn_child(argv, s.is_dir ? search : NULL, &c)) {
		r = fail(xasprintf("Failed to run ripgrep: %s", strerror(errno)));
		goto out;
	}
	sb_t err = {0};
	bool aborted = false, killed = false;
	int code = child_lines(&c, grep_line, &s, ctx, &err, &aborted, &killed);
	if (aborted) r = fail(xstrdup("Operation aborted"));
	else if (!killed && code != 0 && code != 1) {
		char *t = str_trim(err.s ? err.s : "");
		r = fail(*t ? t : xasprintf("ripgrep exited with code %d", code));
		if (!*t) free(t);
	} else if (!s.matches) r = ok(xstrdup("No matches found"));
	else {
		trunc_t t = truncate_head(s.out.s ? s.out.s : "", (size_t)-1, MAX_BYTES);
		char *notices[3];
		int nn = 0;
		if (s.match_limit_reached) notices[nn++] = xasprintf("%zu matches limit reached. Use limit=%zu for more, or refine pattern", s.limit, s.limit * 2);
		if (t.truncated) {
			char *ms = format_size(MAX_BYTES);
			notices[nn++] = xasprintf("%s limit reached", ms);
			free(ms);
		}
		if (s.lines_truncated) notices[nn++] = xasprintf("Some lines truncated to %d chars. Use read tool to see full lines", GREP_MAX_LINE);
		r = ok(notices_join(notices, nn, t.content));
		free(t.content);
	}
	sb_free(&err);
out:
	sb_free(&s.out);
	free(s.last_file);
	free(glob);
	free(ctxs);
	free(search);
	free(rg);
	return r;
}

typedef struct {
	const char *search;
	size_t limit, count, bytes;
	bool limit_hit;
	sb_t out;
} find_st;

static char *find_rel(const char *line, const char *search) {
	size_t ll = strlen(line);
	bool trailing = ll && line[ll - 1] == '/';
	char *rel;
	if (line[0] == '/') {
		size_t sl = strlen(search);
		if (str_starts(line, search) && line[sl] == '/') rel = xstrdup(line + sl + 1);
		else if (!strcmp(line, search)) rel = xstrdup("");
		else rel = xstrdup(line);
	} else rel = xstrdup(line);
	size_t rl = strlen(rel);
	if (trailing && (!rl || rel[rl - 1] != '/')) {
		char *t = xasprintf("%s/", rel);
		free(rel);
		rel = t;
	} else if (!trailing && rl && rel[rl - 1] == '/') rel[rl - 1] = 0;
	return rel;
}

static bool find_line(void *ud, char *raw) {
	find_st *s = ud;
	char *t = str_trim(raw);
	if (!*t) {
		free(t);
		return true;
	}
	char *rel = find_rel(t, s->search);
	free(t);
	if (s->count == s->limit) {
		s->limit_hit = true;
		free(rel);
		return true;
	}
	s->count++;
	if (s->bytes == 0 || s->bytes - 1 <= MAX_BYTES) {
		if (s->out.len) sb_putc(&s->out, '\n');
		sb_puts(&s->out, rel);
	}
	s->bytes += strlen(rel) + 1;
	free(rel);
	return true;
}

static tool_out_t t_find(yyjson_mut_val *args, tool_ctx_t *ctx) {
	const char *pattern = arg_str(args, "pattern");
	if (!pattern) return fail(xstrdup("Validation failed for tool \"find\": pattern: must be string"));
	const char *sp = arg_str(args, "path");
	char *search = resolve_path_for_tool(sp && *sp ? sp : ".", ctx->cwd);
	double lv = 1000;
	arg_num(args, "limit", &lv);
	find_st s = {.search = search, .limit = lv < 1 ? 1 : (size_t)lv};
	char *fd = find_tool_bin("fd");
	if (!fd) {
		free(search);
		return fail(xstrdup("fd is not available and could not be downloaded"));
	}
	bool in_git = false;
	char *cur = xstrdup(search);
	for (;;) {
		char *g = path_join(cur, ".git");
		bool e = file_exists(g);
		free(g);
		if (e) {
			in_git = true;
			break;
		}
		if (!strcmp(cur, "/")) break;
		char *p = path_dirname(cur);
		free(cur);
		cur = p;
	}
	free(cur);
	const char *pp = pattern;
	while (str_starts(pp, "./")) pp += 2;
	bool is_path = strchr(pp, '/') != NULL;
	bool ignore_case = true;
	for (const char *c = pp; *c; c++)
		if (*c >= 'A' && *c <= 'Z') ignore_case = false;
	char *effective = xstrdup(pp);
	char *maxr = xasprintf("%zu", s.limit + 1);
	char *argv[20];
	int a = 0;
	argv[a++] = fd;
	argv[a++] = "--color=never";
	argv[a++] = "--hidden";
	if (!in_git) argv[a++] = "--no-require-git";
	argv[a++] = "--glob";
	argv[a++] = "--max-results";
	argv[a++] = maxr;
	if (is_path) argv[a++] = "--full-path";
	if (is_path && pp[0] != '/') {
		sb_t b = {0};
		size_t sl = strlen(search);
		while (sl > 1 && search[sl - 1] == '/') sl--;
		for (size_t i = 0; i < sl; i++) {
			if (strchr("\\*?[]{}", search[i])) sb_putc(&b, '\\');
			sb_putc(&b, search[i]);
		}
		sb_printf(&b, "/%s", pp);
		free(effective);
		effective = sb_take(&b);
		if (ignore_case) argv[a++] = "--ignore-case";
	}
	argv[a++] = "--";
	argv[a++] = effective;
	argv[a++] = search;
	argv[a] = NULL;
	child_t c;
	tool_out_t r;
	if (!spawn_child(argv, NULL, &c)) {
		r = fail(xasprintf("Failed to run fd: %s", strerror(errno)));
	} else {
		sb_t err = {0};
		bool aborted = false, killed = false;
		int code = child_lines(&c, find_line, &s, ctx, &err, &aborted, &killed);
		if (aborted) r = fail(xstrdup("Operation aborted"));
		else if (code != 0 && !s.count) {
			char *t = str_trim(err.s ? err.s : "");
			r = fail(*t ? t : xasprintf("fd exited with code %d", code));
			if (!*t) free(t);
		} else if (!s.count) r = ok(xstrdup("No files found matching pattern"));
		else {
			trunc_t t = truncate_head(s.out.s, (size_t)-1, MAX_BYTES);
			char *notices[2];
			int nn = 0;
			if (s.limit_hit) notices[nn++] = xasprintf("%zu results limit reached. Use limit=%zu for more, or refine pattern", s.limit, s.limit * 2);
			if (t.truncated) {
				char *ms = format_size(MAX_BYTES);
				notices[nn++] = xasprintf("%s limit reached", ms);
				free(ms);
			}
			r = ok(notices_join(notices, nn, t.content));
			free(t.content);
		}
		sb_free(&err);
	}
	sb_free(&s.out);
	free(effective);
	free(maxr);
	free(fd);
	free(search);
	return r;
}

// ---------------------------------------------------------------- registry

const tool_def_t BUILTIN_TOOLS[] = {
    {"read",
     "Read the contents of a file. Supports text files and images (jpg, png, gif, webp, bmp). Images are sent as attachments. "
     "For text files, output is truncated to 2000 lines or 50KB (whichever is hit first). Use offset/limit for large files. "
     "When you need the full file, continue with offset until complete.",
     "{\"type\":\"object\",\"required\":[\"path\"],\"properties\":{\"path\":{\"type\":\"string\",\"description\":\"Path to the "
     "file to read (relative or absolute)\"},\"offset\":{\"type\":\"number\",\"description\":\"Line number to start reading from "
     "(1-indexed)\"},\"limit\":{\"type\":\"number\",\"description\":\"Maximum number of lines to read\"}}}",
     "Read file contents",
     {"Use read to examine files instead of cat or sed."},
     t_read},
    {"bash",
     "Execute a bash command in the current working directory. Returns stdout and stderr. Output is truncated to last 2000 lines "
     "or 50KB (whichever is hit first). If truncated, full output is saved to a temp file. Optionally provide a timeout in seconds.",
     "{\"type\":\"object\",\"required\":[\"command\"],\"properties\":{\"command\":{\"type\":\"string\",\"description\":\"Shell "
     "command to execute\"},\"timeout\":{\"type\":\"number\",\"description\":\"Timeout in seconds (optional, no default "
     "timeout)\"}}}",
     "Execute bash commands (ls, grep, find, etc.)",
     {"You can inspect PI_* environment variables for current model and session details."},
     t_bash},
    {"edit",
     "Edit a single file using exact text replacement. Every edits[].oldText must match a unique, non-overlapping region of the "
     "original file. If two changes affect the same block or nearby lines, merge them into one edit instead of emitting "
     "overlapping edits. Do not include large unchanged regions just to connect distant changes.",
     "{\"type\":\"object\",\"required\":[\"path\",\"edits\"],\"properties\":{\"path\":{\"type\":\"string\",\"description\":\"Path "
     "to the file to edit (relative or absolute)\"},\"edits\":{\"type\":\"array\",\"items\":{\"type\":\"object\",\"required\":["
     "\"oldText\",\"newText\"],\"properties\":{\"oldText\":{\"type\":\"string\",\"description\":\"Exact text for one targeted "
     "replacement. It must be unique in the original file and must not overlap with any other edits[].oldText in the same "
     "call.\"},\"newText\":{\"type\":\"string\",\"description\":\"Replacement text for this targeted edit.\"}}},\"description\":"
     "\"One or more targeted replacements. Each edit is matched against the original file, not incrementally. Do not include "
     "overlapping or nested edits. If two changes touch the same block or nearby lines, merge them into one edit instead.\"}}}",
     "Make precise file edits with exact text replacement, including multiple disjoint edits in one call",
     {"Use edit for targeted changes. Batch changes to one file in a single call.",
      "Each edits[].oldText must exactly and uniquely match the original file. Keep matches short and non-overlapping; merge "
      "nearby changes without including large unchanged regions."},
     t_edit},
    {"write",
     "Write content to a file. Creates the file if it doesn't exist, overwrites if it does. Automatically creates parent "
     "directories.",
     "{\"type\":\"object\",\"required\":[\"path\",\"content\"],\"properties\":{\"path\":{\"type\":\"string\",\"description\":"
     "\"Path to the file to write (relative or absolute)\"},\"content\":{\"type\":\"string\",\"description\":\"Content to write to "
     "the file\"}}}",
     "Create or overwrite files",
     {"Use write only for new files or complete rewrites."},
     t_write},
    {"grep",
     "Search file contents for a pattern. Returns matching lines with file paths and line numbers. Respects .gitignore. Output is "
     "truncated to 100 matches or 50KB (whichever is hit first). Long lines are truncated to 500 chars.",
     "{\"type\":\"object\",\"required\":[\"pattern\"],\"properties\":{\"pattern\":{\"type\":\"string\",\"description\":\"Search "
     "pattern (regex or literal string)\"},\"path\":{\"type\":\"string\",\"description\":\"Directory or file to search (default: "
     "current directory)\"},\"glob\":{\"type\":\"string\",\"description\":\"Filter files by glob pattern relative to path, e.g. "
     "'src/**/*.ts'. Without '/', e.g. '*.ts', it matches file names at any depth\"},\"ignoreCase\":{\"type\":\"boolean\","
     "\"description\":\"Case-insensitive search (default: false)\"},\"literal\":{\"type\":\"boolean\",\"description\":\"Treat "
     "pattern as literal string instead of regex (default: false)\"},\"context\":{\"type\":\"number\",\"description\":\"Number of "
     "lines to show before and after each match (default: 0)\"},\"limit\":{\"type\":\"number\",\"description\":\"Maximum number of "
     "matches to return (default: 100)\"}}}",
     "Search file contents for patterns (respects .gitignore)",
     {NULL},
     t_grep},
    {"find",
     "Search for files by glob pattern. Returns matching file paths relative to the search directory. Respects .gitignore. Output "
     "is truncated to 1000 results or 50KB (whichever is hit first).",
     "{\"type\":\"object\",\"required\":[\"pattern\"],\"properties\":{\"pattern\":{\"type\":\"string\",\"description\":\"Glob "
     "pattern relative to the search directory, e.g. 'src/**/*.ts'. Without '/', e.g. '*.ts', it matches file names at any "
     "depth\"},\"path\":{\"type\":\"string\",\"description\":\"Directory to search in (default: current directory)\"},\"limit\":{"
     "\"type\":\"number\",\"description\":\"Maximum number of results (default: 1000)\"}}}",
     "Find files by glob pattern (respects .gitignore)",
     {NULL},
     t_find},
    {"ls",
     "List directory contents. Returns entries sorted alphabetically, with '/' suffix for directories. Includes dotfiles. Output "
     "is truncated to 500 entries or 50KB (whichever is hit first).",
     "{\"type\":\"object\",\"properties\":{\"path\":{\"type\":\"string\",\"description\":\"Directory to list (default: current "
     "directory)\"},\"limit\":{\"type\":\"number\",\"description\":\"Maximum number of entries to return (default: 500)\"}}}",
     "List directory contents",
     {NULL},
     t_ls},
    {NULL, NULL, NULL, NULL, {NULL}, NULL},
};

const tool_def_t *tool_find(const char *name) {
	for (int i = 0; BUILTIN_TOOLS[i].name; i++)
		if (!strcmp(BUILTIN_TOOLS[i].name, name)) return &BUILTIN_TOOLS[i];
	return NULL;
}
