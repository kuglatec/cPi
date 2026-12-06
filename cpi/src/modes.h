#pragma once
#include "util.h"

int mode_print(bool json, const char *first, yyjson_mut_val *images, char **rest, size_t nrest);
int mode_rpc(void);
int mode_interactive(const char *first, yyjson_mut_val *images, char **rest, size_t nrest);
bool tui_ask_trust(const char *cwd);
bool tui_pick_session(const char *dir);
