// Theme loading (pi theme JSON: vars + colors; hex, okhsl(), oklch(), 0-255, var refs) -> truecolor SGR.
#include <math.h>
#include <stdlib.h>
#include <string.h>

#include "../config.h"
#include "tui.h"

typedef double vec3[3];
static const double LAB_TO_LMS[3][3] = {{1, 0.3963377773761749, 0.2158037573099136},
                                        {1, -0.1055613458156586, -0.0638541728258133},
                                        {1, -0.0894841775298119, -1.2914855480194092}};
static const double LMS_TO_SRGB[3][3] = {{4.0767416360759583, -3.3077115392580629, 0.2309699031821043},
                                         {-1.2684379732850315, 2.6097573492876882, -0.341319376002657},
                                         {-0.0041960761386756, -0.7034186179359362, 1.7076146940746117}};
static const double SAT_FIT[3][2][5] = {{{-1.8817031, -0.80936501}, {1.19086277, 1.76576728, 0.59662641, 0.75515197, 0.56771245}},
                                        {{1.8144408, -1.19445267}, {0.73956515, -0.45954404, 0.08285427, 0.12541073, -0.14503204}},
                                        {{0.13110758, 1.81333971}, {1.35733652, -0.00915799, -1.1513021, -0.50559606, 0.00692167}}};

static void mul(const double m[3][3], const vec3 v, vec3 o) {
	for (int i = 0; i < 3; i++) o[i] = m[i][0] * v[0] + m[i][1] * v[1] + m[i][2] * v[2];
}
static void lab_to_linear(const vec3 lab, vec3 out) {
	vec3 lms;
	mul(LAB_TO_LMS, lab, lms);
	for (int i = 0; i < 3; i++) lms[i] = lms[i] * lms[i] * lms[i];
	mul(LMS_TO_SRGB, lms, out);
}
static double max_saturation(double a, double b) {
	int ch = 2;
	for (int i = 0; i < 2; i++)
		if (SAT_FIT[i][0][0] * a + SAT_FIT[i][0][1] * b > 1) {
			ch = i;
			break;
		}
	const double *k = SAT_FIT[ch][1];
	double s = k[0] + k[1] * a + k[2] * b + k[3] * a * a + k[4] * a * b;
	double sl[3], f = 0, f1 = 0, f2 = 0;
	for (int i = 0; i < 3; i++) sl[i] = LAB_TO_LMS[i][1] * a + LAB_TO_LMS[i][2] * b;
	for (int i = 0; i < 3; i++) {
		double base = 1 + s * sl[i], w = LMS_TO_SRGB[ch][i];
		f += w * base * base * base;
		f1 += w * 3 * sl[i] * base * base;
		f2 += w * 6 * sl[i] * sl[i] * base;
	}
	return s - (f * f1) / (f1 * f1 - 0.5 * f * f2);
}
static void cusp(double a, double b, double *L, double *C) {
	double s = max_saturation(a, b);
	vec3 lab = {1, s * a, s * b}, rgb;
	lab_to_linear(lab, rgb);
	double mx = fmax(rgb[0], fmax(rgb[1], rgb[2]));
	*L = cbrt(1 / mx);
	*C = *L * s;
}
static double max_chroma(double a, double b, double L, double cl, double cc) {
	if (L <= cl) return cc * L / cl;
	double t = cc * (L - 1) / (cl - 1), sl[3], lms[3], cubes[3], first[3], second[3];
	for (int i = 0; i < 3; i++) {
		sl[i] = LAB_TO_LMS[i][1] * a + LAB_TO_LMS[i][2] * b;
		lms[i] = L + t * sl[i];
		cubes[i] = lms[i] * lms[i] * lms[i];
		first[i] = 3 * sl[i] * lms[i] * lms[i];
		second[i] = 6 * sl[i] * sl[i] * lms[i];
	}
	double best = 1e300;
	for (int r = 0; r < 3; r++) {
		const double *row = LMS_TO_SRGB[r];
		double f = row[0] * cubes[0] + row[1] * cubes[1] + row[2] * cubes[2] - 1;
		double f1 = row[0] * first[0] + row[1] * first[1] + row[2] * first[2];
		double f2 = row[0] * second[0] + row[1] * second[1] + row[2] * second[2];
		double u = f1 / (f1 * f1 - 0.5 * f * f2);
		double step = u >= 0 ? -f * u : 1e300;
		if (step < best) best = step;
	}
	return t + best;
}
static void chroma_stops(double L, double a, double b, double *c0, double *cmid, double *cmax) {
	double cl, cc;
	cusp(a, b, &cl, &cc);
	*cmax = max_chroma(a, b, L, cl, cc);
	double k = *cmax / fmin(L * (cc / cl), (1 - L) * (cc / (1 - cl)));
	double midS = 0.11516993 + 1 / (7.4477897 + 4.1590124 * b +
	                                a * (-2.19557347 + 1.75198401 * b + a * (-2.13704948 - 10.02301043 * b + a * (-4.24894561 + 5.38770819 * b + 4.69891013 * a))));
	double midT = 0.11239642 + 1 / (1.6132032 - 0.68124379 * b +
	                                a * (0.40370612 + 0.90148123 * b + a * (-0.27087943 + 0.6122399 * b + a * (0.00299215 - 0.45399568 * b - 0.14661872 * a))));
	*cmid = 0.9 * k * sqrt(sqrt(1 / (1 / pow(L * midS, 4) + 1 / pow((1 - L) * midT, 4))));
	*c0 = sqrt(1 / (1 / pow(L * 0.4, 2) + 1 / pow((1 - L) * 0.8, 2)));
}
static int to8(double v) {
	double s = v > 0.0031308 ? 1.055 * pow(v, 1 / 2.4) - 0.055 : 12.92 * v;
	return (int)lround(fmin(1, fmax(0, s)) * 255);
}
static void lab_to_rgb(const vec3 lab, int *r, int *g, int *b) {
	vec3 lin;
	lab_to_linear(lab, lin);
	*r = to8(lin[0]), *g = to8(lin[1]), *b = to8(lin[2]);
}
static void okhsl_to_rgb(double h, double s, double l, int *r, int *g, int *b) {
	const double K1 = 0.206, K2 = 0.03, K3 = (1 + K1) / (1 + K2);
	double L = (l * l + K1 * l) / (K3 * (l + K2));
	vec3 lab = {L, 0, 0};
	if (L > 0 && L < 1 && s > 0) {
		double ang = 2 * M_PI * fmod(fmod(h, 360) + 360, 360) / 360, a = cos(ang), bb = sin(ang), c0, cm, cx, C;
		chroma_stops(L, a, bb, &c0, &cm, &cx);
		if (s < 0.8) {
			double t = 1.25 * s, k1 = 0.8 * c0;
			C = t * k1 / (1 - (1 - k1 / cm) * t);
		} else {
			double t = 5 * (s - 0.8), k1 = 0.2 * cm * cm * 1.25 * 1.25 / c0;
			C = cm + t * k1 / (1 - (1 - k1 / (cx - cm)) * t);
		}
		lab[1] = C * a;
		lab[2] = C * bb;
	}
	lab_to_rgb(lab, r, g, b);
}

theme_t TH;

static const char *ansi16[16] = {"000000", "800000", "008000", "808000", "000080", "800080", "008080", "c0c0c0",
                                 "808080", "ff0000", "00ff00", "ffff00", "0000ff", "ff00ff", "00ffff", "ffffff"};

// parse color value into "r;g;b" (or "" for default). returns false if unknown
static bool parse_color(const char *v, yyjson_val *vars, char out[16], int depth) {
	if (!v) return false;
	if (!*v) {
		out[0] = 0;
		return true;
	}
	int r, g, b;
	double h, s, l;
	if (v[0] == '#' && strlen(v) == 7 && sscanf(v + 1, "%2x%2x%2x", &r, &g, &b) == 3) goto ok;
	if (sscanf(v, "okhsl(%lf %lf%% %lf%%)", &h, &s, &l) == 3) {
		okhsl_to_rgb(h, s / 100, l / 100, &r, &g, &b);
		goto ok;
	}
	double L, C;
	if (sscanf(v, "oklch(%lf%% %lf %lf)", &L, &C, &h) == 3 || sscanf(v, "oklch(%lf %lf %lf)", &L, &C, &h) == 3) {
		if (strchr(v, '%')) L /= 100;
		vec3 lab = {L, C * cos(h * M_PI / 180), C * sin(h * M_PI / 180)};
		lab_to_rgb(lab, &r, &g, &b);
		goto ok;
	}
	char *end;
	long idx = strtol(v, &end, 10);
	if (!*end && idx >= 0 && idx < 256) {
		if (idx < 16) sscanf(ansi16[idx], "%2x%2x%2x", &r, &g, &b);
		else if (idx < 232) {
			int i = (int)idx - 16, lv[6] = {0, 95, 135, 175, 215, 255};
			r = lv[i / 36], g = lv[(i / 6) % 6], b = lv[i % 6];
		} else r = g = b = 8 + 10 * ((int)idx - 232);
		goto ok;
	}
	if (vars && depth < 4) return parse_color(jstr(vars, v), vars, out, depth + 1);
	return false;
ok:
	snprintf(out, 16, "%d;%d;%d", r, g, b);
	return true;
}

static const char *ROLE_NAMES[] = {
#define X(n) #n,
    THEME_ROLES
#undef X
};

static bool load_theme_file(const char *path) {
	size_t n;
	char *s = read_file(path, &n);
	if (!s) return false;
	yyjson_doc *d = yyjson_read(s, n, YYJSON_READ_ALLOW_COMMENTS | YYJSON_READ_ALLOW_TRAILING_COMMAS);
	free(s);
	if (!d) return false;
	yyjson_val *root = yyjson_doc_get_root(d), *vars = yyjson_obj_get(root, "vars"), *colors = yyjson_obj_get(root, "colors");
	for (int i = 0; i < ROLE_COUNT; i++) {
		char c[16];
		if (parse_color(jstr(colors, ROLE_NAMES[i]), vars, c, 0)) memcpy(TH.rgb[i], c, 16);
	}
	const char *app = jstr(root, "appearance");
	TH.light = app && !strcmp(app, "light");
	yyjson_doc_free(d);
	return true;
}

void theme_load(const char *name) {
	memset(&TH, 0, sizeof TH);
	if (!name || !strcmp(name, "system")) {
		// ponytail: no OSC palette probing; COLORFGBG light background -> light theme
		const char *fgbg = getenv("COLORFGBG");
		const char *bg = fgbg ? strrchr(fgbg, ';') : NULL;
		name = bg && (atoi(bg + 1) == 7 || atoi(bg + 1) == 15) ? "light" : "dark";
	}
	char *builtin = xasprintf("%s/src/modes/interactive/theme/%s.json", G.package_dir, name);
	char *builtin2 = xasprintf("%s/dist/modes/interactive/theme/%s.json", G.package_dir, name);
	char *user = xasprintf("%s/themes/%s.json", G.agent_dir, name);
	char *proj = xasprintf("%s/.pi/themes/%s.json", G.cwd, name);
	bool ok = (G.trusted && load_theme_file(proj)) || load_theme_file(user) || load_theme_file(builtin) || load_theme_file(builtin2);
	if (!ok) {
		// built-in fallback so cpi works without a pi install
		static const char *fb[][2] = {{"accent", "190;140;255"}, {"border", "120;130;230"}, {"borderMuted", "110;115;130"},
		                              {"success", "110;220;160"}, {"error", "255;130;110"}, {"warning", "230;210;90"},
		                              {"muted", "160;165;175"}, {"dim", "125;130;140"}, {"text", "220;222;226"},
		                              {"thinkingText", "150;155;165"}, {"userMessageBg", "35;45;80"}, {"toolPendingBg", "50;52;58"},
		                              {"toolSuccessBg", "30;65;50"}, {"toolErrorBg", "75;40;35"}, {"toolOutput", "160;165;175"},
		                              {"mdHeading", "230;210;90"}, {"mdCode", "190;140;255"}, {"mdCodeBlock", "110;220;160"},
		                              {"mdLink", "130;150;240"}, {"mdListBullet", "190;140;255"}, {"selectedBg", "35;45;80"},
		                              {"toolDiffAdded", "110;220;160"}, {"toolDiffRemoved", "255;130;110"}, {NULL, NULL}};
		for (int i = 0; fb[i][0]; i++)
			for (int r = 0; r < ROLE_COUNT; r++)
				if (!strcmp(ROLE_NAMES[r], fb[i][0])) snprintf(TH.rgb[r], 16, "%s", fb[i][1]);
	}
	free(builtin);
	free(builtin2);
	free(user);
	free(proj);
}

const char *fg(role_t r) {
	static char buf[8][32];
	static int k;
	k = (k + 1) % 8;
	if (!TH.rgb[r][0]) return "\x1b[39m";
	snprintf(buf[k], 32, "\x1b[38;2;%sm", TH.rgb[r]);
	return buf[k];
}
const char *bg(role_t r) {
	static char buf[8][32];
	static int k;
	k = (k + 1) % 8;
	if (!TH.rgb[r][0]) return "\x1b[49m";
	snprintf(buf[k], 32, "\x1b[48;2;%sm", TH.rgb[r]);
	return buf[k];
}
