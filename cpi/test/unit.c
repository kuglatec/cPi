// Unit checks for the logic most likely to drift from pi: edit matching, template args, truncation.
#include <assert.h>
#include <stdlib.h>
#include <string.h>

#include "llm.h"
#include "prompt.h"
#include "tools.h"

static yyjson_mut_val *edits1(const char *o, const char *n) {
	yyjson_mut_val *a = yyjson_mut_arr(DOC), *e = yyjson_mut_obj(DOC);
	mset_str(DOC, e, "oldText", o);
	mset_str(DOC, e, "newText", n);
	yyjson_mut_arr_append(a, e);
	return a;
}

static void check_edit(const char *content, const char *o, const char *n, const char *want) {
	char *err = NULL;
	char *r = apply_edits(content, edits1(o, n), "f.txt", &err);
	if (!want) {
		assert(!r && err);
		free(err);
		return;
	}
	if (!r || strcmp(r, want)) {
		fprintf(stderr, "edit mismatch:\n got: %s\nwant: %s\n err: %s\n", r ? r : "(null)", want, err ? err : "");
		abort();
	}
	free(r);
}

int main(void) {
	DOC = yyjson_mut_doc_new(NULL);
	// exact
	check_edit("a\nb\nc\n", "b", "B", "a\nB\nc\n");
	// not unique
	check_edit("x x", "x", "y", NULL);
	// not found
	check_edit("abc", "zzz", "y", NULL);
	// CRLF preserved
	check_edit("one\r\ntwo\r\nthree\r\n", "two\nthree", "2\n3", "one\r\n2\r\n3\r\n");
	// BOM preserved
	check_edit("\xEF\xBB\xBFhello world", "world", "there", "\xEF\xBB\xBFhello there");
	// fuzzy: smart quotes + trailing whitespace in file; untouched lines keep their bytes
	check_edit("keep  \nsay \xE2\x80\x9Chi\xE2\x80\x9D   \nend\n", "say \"hi\"", "say \"bye\"", "keep  \nsay \"bye\"\nend\n");
	// no change
	check_edit("same", "same", "same", NULL);

	// template args
	size_t n;
	char **a = parse_command_args("one 'two three' \"four\"", &n);
	assert(n == 3 && !strcmp(a[1], "two three") && !strcmp(a[2], "four"));
	char *s = substitute_args("$1|$2|$@|${3:-d}|${4:-d}|${@:2}|${@:1:2}|$ARGUMENTS", a, n);
	assert(!strcmp(s, "one|two three|one two three four|four|d|two three four|one two three|one two three four"));
	free(s);

	// truncation
	trunc_t t = truncate_head("1\n2\n3\n4\n", 2, 1000);
	assert(t.truncated && !strcmp(t.by, "lines") && !strcmp(t.content, "1\n2") && t.total_lines == 4);
	free(t.content);
	t = truncate_tail("1\n2\n3\n4", 2, 1000);
	assert(t.truncated && !strcmp(t.content, "3\n4"));
	free(t.content);
	t = truncate_tail("abcdefghij", 100, 4);
	assert(t.last_line_partial && !strcmp(t.content, "ghij"));
	free(t.content);

	// frontmatter
	yyjson_mut_val *fm;
	char *body = parse_frontmatter("---\nname: x\ndescription: \"A thing\"\nflag: true\n---\nbody\n", DOC, &fm);
	assert(!strcmp(mstr(fm, "description"), "A thing") && yyjson_mut_get_bool(mobj(fm, "flag")) && !strcmp(body, "body\n"));
	free(body);
	puts("ok   unit tests");
	return 0;
}
