#pragma once
#include "util.h"

// auth.json in the agent dir; same format and lock protocol as pi.
char *auth_get_key(const char *provider); // resolved API key or fresh OAuth access token, owned
bool auth_has(const char *provider);
bool auth_set_api_key(const char *provider, const char *key);
bool auth_remove(const char *provider);
// Anthropic copy-code OAuth login. prompt() shows a message + URL and returns user input (owned).
bool auth_login_anthropic(char *(*prompt)(const char *message, const char *url), char **err);
