// Mod translation catalogs (<mod_dir>/i18n/<lang>.json): flat JSON string object, decoded in place.
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "mod_text.h"

void rt_log(const char *fmt, ...) __attribute__((format(printf, 1, 2)));

typedef struct { uint32_t key, text; } Entry;

struct ModTextCat {
    char *data;
    size_t bytes;
    Entry *entries;
    uint32_t *slots;
    uint32_t n, mask;
};

static void cat_free(ModTextCat *c) {
    if (!c) return;
    free(c->data);
    free(c->entries);
    free(c->slots);
    free(c);
}

static uint32_t hash_of(const char *s) {
    uint32_t h = 2166136261u;
    for (; *s; s++) h = (h ^ (unsigned char)*s) * 16777619u;
    return h;
}

static int key_ok(const char *key, size_t n) {
    if (!n || n >= MOD_TEXT_KEY_MAX) return 0;
    for (size_t i = 0; i < n; i++) {
        char c = key[i];
        if (!((c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || (c >= '0' && c <= '9') ||
              c == '.' || c == '_' || c == '-' || c == ':' || c == '/'))
            return 0;
    }
    return 1;
}

static int utf8_ok(const unsigned char *s, size_t n) {
    for (size_t i = 0; i < n;) {
        unsigned c = s[i];
        size_t len = c < 0x80 ? 1 : (c & 0xe0) == 0xc0 ? 2 : (c & 0xf0) == 0xe0 ? 3 : (c & 0xf8) == 0xf0 ? 4 : 0;
        if (!c || !len || len > n - i) return 0;
        uint32_t u = len == 1 ? c : c & (0xffu >> (len + 1));
        for (size_t k = 1; k < len; k++) {
            if ((s[i + k] & 0xc0) != 0x80) return 0;
            u = (u << 6) | (s[i + k] & 0x3f);
        }
        if ((len == 2 && u < 0x80) || (len == 3 && u < 0x800) || (len == 4 && u < 0x10000) ||
            u > 0x10ffff || (u >= 0xd800 && u < 0xe000))
            return 0;
        i += len;
    }
    return 1;
}

typedef struct {
    unsigned char *p, *end;
    int line;
    const char *err;
} Parse;

static void skip_space(Parse *z) {
    for (; z->p < z->end; z->p++) {
        unsigned char c = *z->p;
        if (c == '\n') z->line++;
        else if (c != ' ' && c != '\t' && c != '\r') break;
    }
}

static int hex4(Parse *z, unsigned *out) {
    unsigned u = 0;
    if (z->end - z->p < 4) return 0;
    for (int i = 0; i < 4; i++) {
        unsigned char c = z->p[i];
        unsigned d = c >= '0' && c <= '9' ? c - '0' : c >= 'a' && c <= 'f' ? c - 'a' + 10 : c >= 'A' && c <= 'F' ? c - 'A' + 10 : 16;
        if (d > 15) return 0;
        u = (u << 4) | d;
    }
    z->p += 4;
    *out = u;
    return 1;
}

static size_t utf8_put(unsigned char *d, unsigned u) {
    if (u < 0x80) return d[0] = (unsigned char)u, 1;
    if (u < 0x800) return d[0] = (unsigned char)(0xc0 | (u >> 6)), d[1] = (unsigned char)(0x80 | (u & 0x3f)), 2;
    if (u < 0x10000)
        return d[0] = (unsigned char)(0xe0 | (u >> 12)), d[1] = (unsigned char)(0x80 | ((u >> 6) & 0x3f)),
               d[2] = (unsigned char)(0x80 | (u & 0x3f)), 3;
    return d[0] = (unsigned char)(0xf0 | (u >> 18)), d[1] = (unsigned char)(0x80 | ((u >> 12) & 0x3f)),
           d[2] = (unsigned char)(0x80 | ((u >> 6) & 0x3f)), d[3] = (unsigned char)(0x80 | (u & 0x3f)), 4;
}

static char *parse_string(Parse *z, size_t *len) {
    if (z->p >= z->end || *z->p != '"') {
        z->err = "expected quoted string";
        return NULL;
    }
    unsigned char *start = ++z->p, *d = start;
    for (;;) {
        if (z->p >= z->end) return z->err = "unterminated string", NULL;
        unsigned c = *z->p++;
        if (c == '"') break;
        if (c < 0x20) return z->err = "control character inside string", NULL;
        if (c != '\\') {
            *d++ = (unsigned char)c;
            continue;
        }
        if (z->p >= z->end) return z->err = "unterminated escape", NULL;
        c = *z->p++;
        if (c == '"' || c == '\\' || c == '/') *d++ = (unsigned char)c;
        else if (c == 'n') *d++ = '\n';
        else if (c == 't') *d++ = '\t';
        else if (c == 'r') *d++ = '\r';
        else if (c == 'b') *d++ = '\b';
        else if (c == 'f') *d++ = '\f';
        else if (c == 'u') {
            unsigned u, lo;
            if (!hex4(z, &u)) return z->err = "invalid \\u escape", NULL;
            if (u >= 0xd800 && u < 0xdc00) {
                unsigned char *back = z->p;
                if (z->end - z->p >= 6 && z->p[0] == '\\' && z->p[1] == 'u' &&
                    (z->p += 2, hex4(z, &lo)) && lo >= 0xdc00 && lo < 0xe000)
                    u = 0x10000 + ((u - 0xd800) << 10) + (lo - 0xdc00);
                else z->p = back, u = 0xfffd;
            } else if (u >= 0xdc00 && u < 0xe000) {
                u = 0xfffd;
            }
            d += utf8_put(d, u);
        } else {
            return z->err = "unknown JSON escape", NULL;
        }
    }
    *d = 0;
    *len = (size_t)(d - start);
    return (char *)start;
}

static uint32_t *slot_of(const ModTextCat *c, const char *key) {
    for (uint32_t at = hash_of(key) & c->mask;; at = (at + 1) & c->mask) {
        uint32_t *s = &c->slots[at];
        if (!*s || !strcmp(c->data + c->entries[*s - 1].key, key)) return s;
    }
}

static const char *parse_catalog(ModTextCat *c, int *line, uint32_t *left_out, uint32_t *past) {
    Parse z = {(unsigned char *)c->data, (unsigned char *)c->data + c->bytes, 1, NULL};
    uint32_t cap = 0;
    if (z.end - z.p >= 3 && z.p[0] == 0xef && z.p[1] == 0xbb && z.p[2] == 0xbf) z.p += 3;
    skip_space(&z);
    if (z.p >= z.end || *z.p != '{') z.err = "expected '{'";
    else z.p++;
    for (int first = 1; !z.err; first = 0) {
        skip_space(&z);
        if (z.p < z.end && *z.p == '}' && first) {
            z.p++;
            break;
        }
        size_t klen = 0, tlen = 0;
        char *key = parse_string(&z, &klen), *text = NULL;
        if (!key) break;
        skip_space(&z);
        if (z.p >= z.end || *z.p != ':') {
            z.err = "expected ':'";
            break;
        }
        z.p++;
        skip_space(&z);
        if (z.p < z.end && *z.p != '"') {
            z.err = "expected string value";
            break;
        }
        if (!(text = parse_string(&z, &tlen))) break;
        if (!tlen) {
            // empty string = untranslated, fall through chain
        } else if (!key_ok(key, klen) || strlen(key) != klen || tlen >= MOD_TEXT_VALUE_MAX ||
                   !utf8_ok((unsigned char *)text, tlen)) {
            ++*left_out;
        } else if (c->n >= MOD_TEXT_KEYS) {
            ++*past;
        } else {
            if (c->n == cap) {
                cap = cap ? cap * 2 : 256;
                Entry *more = realloc(c->entries, cap * sizeof *more);
                if (!more) {
                    z.err = "out of memory";
                    break;
                }
                c->entries = more;
            }
            c->entries[c->n++] = (Entry){(uint32_t)(key - c->data), (uint32_t)(text - c->data)};
        }
        skip_space(&z);
        if (z.p < z.end && *z.p == ',') {
            z.p++;
            continue;
        }
        if (z.p < z.end && *z.p == '}') {
            z.p++;
            break;
        }
        z.err = z.p < z.end ? "expected ',' or '}'" : "unterminated object";
    }
    if (!z.err) {
        skip_space(&z);
        if (z.p < z.end) z.err = "trailing content after '}'";
    }
    *line = z.line;
    if (z.err) return z.err;

    uint32_t size = 16;
    while (size < c->n * 2) size *= 2;
    c->slots = calloc(size, sizeof *c->slots);
    if (!c->slots) return "out of memory";
    c->mask = size - 1;
    for (uint32_t i = 0; i < c->n; i++) *slot_of(c, c->data + c->entries[i].key) = i + 1;
    return NULL;
}

static ModTextCat *load_lang(ModText *t, const char *lang) {
    char path[sizeof t->dir + MOD_TEXT_LANG_MAX + 8];
    snprintf(path, sizeof path, "%s/%s.json", t->dir, lang);
    int64_t size = plat_file_size(path);
    if (size < 0) return NULL;
    if (size > MOD_TEXT_FILE_MAX) {
        rt_log("mod %s: i18n/%s.json exceeds %d KiB: ignored", t->mod, lang, MOD_TEXT_FILE_MAX / 1024);
        return NULL;
    }
    if (t->bytes + (size_t)size > MOD_TEXT_TOTAL_MAX) {
        rt_log("mod %s: i18n/%s.json exceeds %d MiB catalog budget: ignored", t->mod, lang, MOD_TEXT_TOTAL_MAX / (1024 * 1024));
        return NULL;
    }
    uint64_t got = 0;
    uint8_t *data = plat_file_read(path, &got);
    ModTextCat *c = data && got <= MOD_TEXT_FILE_MAX ? calloc(1, sizeof *c) : NULL;
    if (!c) {
        free(data);
        return NULL;
    }
    c->data = (char *)data;
    c->bytes = (size_t)got;
    int line = 1;
    uint32_t left_out = 0, past = 0;
    const char *err = parse_catalog(c, &line, &left_out, &past);
    if (err) {
        rt_log("mod %s: i18n/%s.json line %d: %s: ignored", t->mod, lang, line, err);
        cat_free(c);
        return NULL;
    }
    t->bytes += c->bytes;
    rt_log("mod %s: i18n/%s.json: %u texts%s", t->mod, lang, c->n, left_out || past ? " (some entries skipped)" : "");
    return c;
}

static int lang_ok(const char *lang) {
    size_t n = 0;
    for (; lang[n]; n++) {
        char c = lang[n];
        if (n >= MOD_TEXT_LANG_MAX - 1 ||
            !((c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || (n && ((c >= '0' && c <= '9') || c == '-'))))
            return 0;
    }
    return n >= 2;
}

static ModTextCat *cat_of(ModText *t, const char *lang) {
    for (int i = 0; i < t->nlangs; i++)
        if (!strcmp(t->langs[i].lang, lang)) return t->langs[i].cat;
    if (t->nlangs == MOD_TEXT_LANGS) return NULL;
    int at = t->nlangs++;
    snprintf(t->langs[at].lang, sizeof t->langs[at].lang, "%s", lang);
    return t->langs[at].cat = load_lang(t, lang);
}

static void chain_set(ModText *t, const char *lang) {
    char base[MOD_TEXT_LANG_MAX];
    snprintf(base, sizeof base, "%s", lang);
    char *dash = strchr(base, '-');
    if (dash) *dash = 0;
    const char *const want[3] = {lang, dash && lang_ok(base) ? base : lang, "en"};
    t->nchain = 0;
    for (int i = 0; i < 3; i++) {
        int seen = 0;
        for (int k = 0; k < i; k++) seen |= !strcmp(want[k], want[i]);
        ModTextCat *c = seen ? NULL : cat_of(t, want[i]);
        if (c) t->chain[t->nchain++] = c;
    }
    snprintf(t->chain_lang, sizeof t->chain_lang, "%s", lang);
}

void mod_text_open(ModText *t, const char *mod, const char *mod_dir) {
    plat_mutex_lock(&t->lock);
    for (int i = 0; i < t->nlangs; i++) cat_free(t->langs[i].cat);
    t->nlangs = t->nchain = 0;
    t->bytes = 0;
    t->chain_lang[0] = 0;
    snprintf(t->mod, sizeof t->mod, "%s", mod ? mod : "");
    int n = mod_dir && *mod_dir ? snprintf(t->dir, sizeof t->dir, "%s/i18n", mod_dir) : 0;
    if (n <= 0 || (size_t)n >= sizeof t->dir) t->dir[0] = 0;
    plat_mutex_unlock(&t->lock);
}

void mod_text_close(ModText *t) {
    if (!t) return;
    plat_mutex_lock(&t->lock);
    for (int i = 0; i < t->nlangs; i++) cat_free(t->langs[i].cat);
    t->nlangs = t->nchain = 0;
    t->bytes = 0;
    t->chain_lang[0] = 0;
    t->dir[0] = 0;
    plat_mutex_unlock(&t->lock);
}

const char *mod_text_get(ModText *t, const char *lang, const char *key) {
    char k[MOD_TEXT_KEY_MAX];
    size_t n = 0;
    if (!t || !key) return NULL;
    while (n < sizeof k && key[n]) n++;
    if (!key_ok(key, n)) return NULL;
    memcpy(k, key, n);
    k[n] = 0;
    if (!lang || !lang_ok(lang)) lang = "en";
    const char *text = NULL;
    plat_mutex_lock(&t->lock);
    if (t->dir[0]) {
        if (strcmp(t->chain_lang, lang)) chain_set(t, lang);
        for (int i = 0; i < t->nchain && !text; i++) {
            const ModTextCat *c = t->chain[i];
            uint32_t s = *slot_of(c, k);
            if (s) text = c->data + c->entries[s - 1].text;
        }
    }
    plat_mutex_unlock(&t->lock);
    return text;
}

static size_t cut_utf8(const char *s, size_t max_bytes) {
    size_t n = 0;
    while (s[n]) {
        unsigned char c = (unsigned char)s[n];
        size_t len = c < 0x80 ? 1 : (c & 0xe0) == 0xc0 ? 2 : (c & 0xf0) == 0xe0 ? 3 : 4;
        if (n + len > max_bytes) break;
        n += len;
    }
    return n;
}

size_t mod_text_format_str(const char *tmpl, const char *const *names, const char *const *values, int n,
                           char *out, size_t cap) {
    if (!out || !cap) return 0;
    out[0] = 0;
    if (!tmpl) return 0;
    if (n < 0) n = 0;
    if (n > 16) n = 16;
    size_t pos = 0, lim = cap - 1;
    for (const char *p = tmpl; *p && pos < lim;) {
        if (*p == '{' && names && values && n > 0) {
            const char *close = strchr(p + 1, '}');
            if (close && close > p + 1) {
                size_t klen = (size_t)(close - (p + 1));
                int found = -1;
                for (int i = 0; i < n; i++) {
                    if (names[i] && strlen(names[i]) == klen && !strncmp(names[i], p + 1, klen)) {
                        found = i;
                        break;
                    }
                }
                if (found >= 0) {
                    const char *val = values[found] ? values[found] : "";
                    size_t take = cut_utf8(val, lim - pos);
                    memcpy(out + pos, val, take);
                    pos += take;
                    p = close + 1;
                    continue;
                }
            }
        }
        unsigned char c = (unsigned char)*p;
        size_t clen = c < 0x80 ? 1 : (c & 0xe0) == 0xc0 ? 2 : (c & 0xf0) == 0xe0 ? 3 : 4;
        size_t avail = strlen(p);
        if (clen > avail) clen = 1;
        if (pos + clen > lim) break;
        memcpy(out + pos, p, clen);
        pos += clen;
        p += clen;
    }
    out[pos] = 0;
    return pos;
}
