// Per-profile mod settings: <profile>/mod-settings/<mod>.ini ("key=value" lines, written atomically).
#ifndef MTF_MOD_SETTINGS_H
#define MTF_MOD_SETTINGS_H

#include <stddef.h>

#ifdef __cplusplus
extern "C" {
#endif

enum { MOD_SETTING_KEY_MAX = 64, MOD_SETTING_VALUE_MAX = 1024 };

int mod_settings_key_ok(const char *key);
int mod_settings_get(const char *profile_dir, const char *mod, const char *key, char *out, size_t cap);
int mod_settings_set(const char *profile_dir, const char *mod, const char *key, const char *value);

#ifdef __cplusplus
}
#endif

#endif
