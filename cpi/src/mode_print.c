// -p text mode and --mode json (JSONL events with slim message_update)
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

#include "agent.h"
#include "bridge.h"
#include "modes.h"
#include "session.h"

static void out_line(yyjson_mut_val *v) {
	char *j = mjson(v);
	size_t n = strlen(j);
	j = xrealloc(j, n + 2);
	j[n] = '\n';
	size_t off = 0;
	while (off < n + 1) {
		ssize_t w = write(1, j + off, n + 1 - off);
		if (w <= 0) break;
		off += (size_t)w;
	}
	free(j);
}

// strip cumulative "partial" (we never add one) and keep wire format
static void json_emit(yyjson_mut_val *ev) { out_line(ev); }

int mode_print(bool json, const char *first, yyjson_mut_val *images, char **rest, size_t nrest) {
	if (json) {
		out_line(SES.header);
		A.emit = json_emit;
	}
	bool ok = true;
	if (first) ok = agent_prompt(first, images);
	for (size_t i = 0; i < nrest && ok && !A.abort_flag; i++) ok = agent_prompt(rest[i], NULL);
	for (char *p; ok && !A.abort_flag && (bridge_poll(), p = bridge_take_pending());) {
		ok = agent_prompt(p, NULL);
		free(p);
	}
	if (json) return ok ? 0 : 1;
	// text mode: final assistant text, exit 1 on error/abort/length
	size_t n;
	entry_t **p = session_path(&n);
	yyjson_mut_val *last = NULL;
	for (size_t i = n; i > 0 && !last; i--) {
		yyjson_mut_val *m = mobj(p[i - 1]->v, "message");
		if (m && mstr(m, "role") && !strcmp(mstr(m, "role"), "assistant")) last = m;
	}
	free(p);
	if (!last) return 1;
	const char *sr = mstr(last, "stopReason");
	if (!strcmp(sr, "error") || !strcmp(sr, "aborted")) {
		fprintf(stderr, "%s\n", mstr(last, "errorMessage") ? mstr(last, "errorMessage") : sr);
		return 1;
	}
	char *t = msg_text(last);
	printf("%s\n", t);
	free(t);
	return strcmp(sr, "length") ? 0 : 1;
}
