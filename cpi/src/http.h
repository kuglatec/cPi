#pragma once
#include "util.h"

typedef struct {
	long status;
	char *body;
	char *headers; // raw response headers
} http_resp_t;

typedef struct {
	const char *name, *value;
} hdr_t;

// Blocking request. method "GET"/"POST". body may be NULL. Returns false on transport error (err set).
bool http_request(const char *method, const char *url, const hdr_t *headers, size_t nh, const char *body,
                  long timeout_ms, http_resp_t *out, char **err);
void http_resp_free(http_resp_t *r);

// SSE stream. on_event(event, data) called per event; return false to stop.
typedef bool (*sse_cb)(void *ud, const char *event, const char *data);
typedef struct {
	sse_cb on_event;
	void *ud;
	// called regularly while waiting; return true to abort
	bool (*should_abort)(void *ud);
	long idle_timeout_ms; // 0 = none
} sse_opts_t;
// Returns HTTP status (0 on transport failure). On non-2xx, *err_body holds the body.
long http_sse(const char *url, const hdr_t *headers, size_t nh, const char *body, sse_opts_t *o, char **err_body,
              char **transport_err, bool *aborted);

// Optional hook: extra fd to watch while waiting on network (e.g. tty); invoked when readable.
extern int g_http_watch_fd;
extern void (*g_http_watch_cb)(void);

// curl_global_init; call on the main thread before any thread uses curl
void http_global_init(void);
