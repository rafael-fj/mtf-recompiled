// Mod translation catalogs (<mod_dir>/i18n/<lang>.json): lazy JSON object loader and {name} formatter.
#ifndef MTF_MOD_TEXT_H
#define MTF_MOD_TEXT_H

#include <stddef.h>
#include <stdint.h>

#include "platform/platform.h"

#ifdef __cplusplus
extern "C" {
#endif

enum {
    MOD_TEXT_KEY_MAX = 64,
    MOD_TEXT_LANG_MAX = 16,
    MOD_TEXT_LANGS = 32,
    MOD_TEXT_KEYS = 8192,
    MOD_TEXT_VALUE_MAX = 4096,
    MOD_TEXT_FILE_MAX = 1 << 20,
    MOD_TEXT_TOTAL_MAX = 4 << 20,
};

typedef struct ModTextCat ModTextCat;

typedef struct ModText {
    PlatMutex lock;
    char mod[64];
    char dir[PLAT_PATH_MAX * 2 + 16];
    size_t bytes;
    struct {
        char lang[MOD_TEXT_LANG_MAX];
        ModTextCat *cat;
    } langs[MOD_TEXT_LANGS];
    int nlangs;
    char chain_lang[MOD_TEXT_LANG_MAX];
    ModTextCat *chain[3];
    int nchain;
} ModText;

void mod_text_open(ModText *t, const char *mod, const char *mod_dir);
void mod_text_close(ModText *t);
const char *mod_text_get(ModText *t, const char *lang, const char *key);
size_t mod_text_format_str(const char *tmpl, const char *const *names, const char *const *values, int n,
                           char *out, size_t cap);

#ifdef __cplusplus
}
#endif

#endif
