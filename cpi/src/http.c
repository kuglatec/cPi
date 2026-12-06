#include "http.h"

#include <curl/curl.h>
#include <stdlib.h>
#include <string.h>

static void curl_init_once(void);

int g_http_watch_fd = -1;
void (*g_http_watch_cb)(void);

static size_t collect(char *p, size_t s, size_t n, void *ud) {
	sb_putn((sb_t *)ud, p, s * n);
	return s * n;
}

static struct curl_slist *mk_headers(const hdr_t *h, size_t nh) {
	struct curl_slist *l = NULL;
	for (size_t i = 0; i < nh; i++) {
		if (!h[i].name || !h[i].value) continue;
		char *line = xasprintf("%s: %s", h[i].name, h[i].value);
		l = curl_slist_append(l, line);
		free(line);
	}
	return l;
}

static void common(CURL *c, const char *url, struct curl_slist *hl) {
	curl_easy_setopt(c, CURLOPT_URL, url);
	curl_easy_setopt(c, CURLOPT_HTTPHEADER, hl);
	curl_easy_setopt(c, CURLOPT_FOLLOWLOCATION, 1L);
	curl_easy_setopt(c, CURLOPT_NOSIGNAL, 1L);
	curl_easy_setopt(c, CURLOPT_ACCEPT_ENCODING, "");
	curl_easy_setopt(c, CURLOPT_TCP_KEEPALIVE, 1L);
	curl_easy_setopt(c, CURLOPT_CONNECTTIMEOUT_MS, 30000L);
}

void http_global_init(void) { curl_init_once(); }
static void curl_init_once(void) {
	static bool done;
	if (!done) {
		curl_global_init(CURL_GLOBAL_DEFAULT);
		done = true;
	}
}

bool http_request(const char *method, const char *url, const hdr_t *headers, size_t nh, const char *body,
                  long timeout_ms, http_resp_t *out, char **err) {
	curl_init_once();
	CURL *c = curl_easy_init();
	struct curl_slist *hl = mk_headers(headers, nh);
	common(c, url, hl);
	sb_t b = {0}, h = {0};
	curl_easy_setopt(c, CURLOPT_WRITEFUNCTION, collect);
	curl_easy_setopt(c, CURLOPT_WRITEDATA, &b);
	curl_easy_setopt(c, CURLOPT_HEADERFUNCTION, collect);
	curl_easy_setopt(c, CURLOPT_HEADERDATA, &h);
	if (timeout_ms > 0) curl_easy_setopt(c, CURLOPT_TIMEOUT_MS, timeout_ms);
	if (body) curl_easy_setopt(c, CURLOPT_POSTFIELDS, body);
	if (strcmp(method, "GET") && strcmp(method, "POST")) curl_easy_setopt(c, CURLOPT_CUSTOMREQUEST, method);
	CURLcode rc = curl_easy_perform(c);
	memset(out, 0, sizeof *out);
	if (rc != CURLE_OK) {
		if (err) *err = xstrdup(curl_easy_strerror(rc));
		sb_free(&b);
		sb_free(&h);
	} else {
		curl_easy_getinfo(c, CURLINFO_RESPONSE_CODE, &out->status);
		out->body = sb_take(&b);
		out->headers = sb_take(&h);
	}
	curl_slist_free_all(hl);
	curl_easy_cleanup(c);
	return rc == CURLE_OK;
}

void http_resp_free(http_resp_t *r) {
	free(r->body);
	free(r->headers);
	r->body = r->headers = NULL;
}

// ---------------------------------------------------------------- SSE

typedef struct {
	sse_opts_t *o;
	CURL *c;
	sb_t line;   // partial line
	sb_t data;   // accumulated data lines
	char *event; // current event name
	sb_t errbody;
	long status;
	bool stop;
	double last_data;
} sse_state;

static void dispatch(sse_state *st) {
	if (st->data.len || st->event) {
		if (!st->stop && !st->o->on_event(st->o->ud, st->event ? st->event : "message", st->data.s ? st->data.s : ""))
			st->stop = true;
	}
	sb_free(&st->data);
	free(st->event);
	st->event = NULL;
}

static void sse_line(sse_state *st, char *l, size_t n) {
	if (n && l[n - 1] == '\r') l[--n] = 0;
	if (n == 0) {
		dispatch(st);
		return;
	}
	if (l[0] == ':') return;
	char *colon = memchr(l, ':', n);
	const char *field = l, *val = "";
	size_t vlen = 0;
	if (colon) {
		*colon = 0;
		val = colon + 1;
		if (*val == ' ') val++;
		vlen = n - (size_t)(val - l);
	}
	if (!strcmp(field, "data")) {
		if (st->data.len) sb_putc(&st->data, '\n');
		sb_putn(&st->data, val, vlen);
	} else if (!strcmp(field, "event")) {
		free(st->event);
		st->event = xstrndup(val, vlen);
	}
}

static size_t sse_write(char *p, size_t s, size_t n, void *ud) {
	sse_state *st = ud;
	size_t len = s * n;
	st->last_data = mono_ms();
	if (!st->status) curl_easy_getinfo(st->c, CURLINFO_RESPONSE_CODE, &st->status);
	if (st->status < 200 || st->status >= 300) {
		sb_putn(&st->errbody, p, len);
		return len;
	}
	for (size_t i = 0; i < len; i++) {
		if (p[i] == '\n') {
			if (!st->line.s) sb_putn(&st->line, "", 0);
			sse_line(st, st->line.s, st->line.len);
			st->line.len = 0;
			if (st->line.s) st->line.s[0] = 0;
		} else sb_putc(&st->line, p[i]);
	}
	return st->stop ? 0 : len;
}

long http_sse(const char *url, const hdr_t *headers, size_t nh, const char *body, sse_opts_t *o, char **err_body,
              char **transport_err, bool *aborted) {
	curl_init_once();
	*aborted = false;
	CURLM *m = curl_multi_init();
	CURL *c = curl_easy_init();
	struct curl_slist *hl = mk_headers(headers, nh);
	common(c, url, hl);
	sse_state st = {.o = o, .c = c, .last_data = mono_ms()};
	curl_easy_setopt(c, CURLOPT_WRITEFUNCTION, sse_write);
	curl_easy_setopt(c, CURLOPT_WRITEDATA, &st);
	if (body) curl_easy_setopt(c, CURLOPT_POSTFIELDS, body);
	curl_multi_add_handle(m, c);
	int running = 1;
	CURLcode result = CURLE_OK;
	while (running) {
		CURLMcode mc = curl_multi_perform(m, &running);
		if (mc != CURLM_OK) break;
		struct curl_waitfd wfd = {.fd = g_http_watch_fd, .events = CURL_WAIT_POLLIN};
		int numfds = 0;
		if (running) curl_multi_poll(m, g_http_watch_fd >= 0 ? &wfd : NULL, g_http_watch_fd >= 0 ? 1 : 0, 100, &numfds);
		if (g_http_watch_fd >= 0 && (wfd.revents & CURL_WAIT_POLLIN) && g_http_watch_cb) g_http_watch_cb();
		if (o->should_abort && o->should_abort(o->ud)) {
			*aborted = true;
			break;
		}
		if (o->idle_timeout_ms > 0 && mono_ms() - st.last_data > o->idle_timeout_ms) {
			if (transport_err) *transport_err = xasprintf("Request timed out after %ld ms without data", o->idle_timeout_ms);
			result = CURLE_OPERATION_TIMEDOUT;
			break;
		}
		if (st.stop) break;
		CURLMsg *msg;
		int left;
		while ((msg = curl_multi_info_read(m, &left)))
			if (msg->msg == CURLMSG_DONE) result = msg->data.result;
	}
	if (st.line.len) sse_line(&st, st.line.s, st.line.len);
	dispatch(&st);
	long status = st.status;
	if (!status) curl_easy_getinfo(c, CURLINFO_RESPONSE_CODE, &status);
	if (result != CURLE_OK && result != CURLE_WRITE_ERROR && !*aborted && transport_err && !*transport_err)
		*transport_err = xstrdup(curl_easy_strerror(result));
	if (status && (status < 200 || status >= 300)) {
		if (err_body) *err_body = sb_take(&st.errbody);
	}
	sb_free(&st.errbody);
	sb_free(&st.line);
	curl_multi_remove_handle(m, c);
	curl_easy_cleanup(c);
	curl_multi_cleanup(m);
	curl_slist_free_all(hl);
	if (result != CURLE_OK && result != CURLE_WRITE_ERROR && !*aborted) return 0;
	return status;
}
