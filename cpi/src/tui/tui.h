#pragma once
#include "../util.h"

#define THEME_ROLES                                                                                                   \
	X(accent) X(border) X(borderAccent) X(borderMuted) X(success) X(error) X(warning) X(muted) X(dim) X(text)         \
	X(thinkingText) X(selectedBg) X(userMessageBg) X(userMessageText) X(customMessageBg) X(customMessageText)       \
	X(customMessageLabel) X(toolPendingBg) X(toolSuccessBg) X(toolErrorBg) X(toolTitle) X(toolOutput) X(mdHeading)   \
	X(mdLink) X(mdLinkUrl) X(mdCode) X(mdCodeBlock) X(mdCodeBlockBorder) X(mdQuote) X(mdQuoteBorder) X(mdHr)        \
	X(mdListBullet) X(toolDiffAdded) X(toolDiffRemoved) X(toolDiffContext) X(thinkingOff) X(thinkingMinimal)        \
	X(thinkingLow) X(thinkingMedium) X(thinkingHigh) X(thinkingXhigh) X(thinkingMax) X(bashMode)

typedef enum {
#define X(n) R_##n,
	THEME_ROLES
#undef X
	    ROLE_COUNT
} role_t;

typedef struct {
	char rgb[ROLE_COUNT][16];
	bool light;
} theme_t;
extern theme_t TH;
void theme_load(const char *name);
const char *fg(role_t r);
const char *bg(role_t r);
#define RST "\x1b[0m"
#define BOLD "\x1b[1m"
#define ITAL "\x1b[3m"
#define UNDL "\x1b[4m"
#define STRIKE "\x1b[9m"

// lines: growable array of owned strings
typedef struct {
	char **v;
	size_t n, cap;
} lines_t;
void lines_push(lines_t *l, char *owned);
void lines_pushf(lines_t *l, const char *fmt, ...) __attribute__((format(printf, 2, 3)));
void lines_free(lines_t *l);

int text_width(const char *s); // display width, ANSI-aware
// wrap one logical line (may contain SGR escapes) to width; re-applies active styles on continuation lines
void wrap_ansi(lines_t *out, const char *line, int width, const char *prefix);
char *pad_to(const char *s, int width); // append spaces to width
char *truncate_to(const char *s, int width);

// markdown -> styled lines
void render_markdown(lines_t *out, const char *md, int width);
