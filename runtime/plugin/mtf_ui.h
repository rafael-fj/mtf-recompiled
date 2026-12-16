// mtf-recomp plugin extension "ui", version 1: a mod's pages, tabs, toasts, questions, documents, and i18n catalogs,
// drawn by the runtime's in-game Dear ImGui overlay in its own look. A plugin includes this header (which brings in
// mtf_plugin.h) and links against nothing of mtf-recomp.
//
// Shape-compatible with mkw-recomp's mkw_ui.h and SpaceAnimalsRecomp's sar_ui.h (same structs, fields, order, and
// semantics with Mtf/MTF_/mtf_ prefixes) so mods and shared UI components port with minimal renaming.
//
// How a plugin gets the table (MtfUiApi):
//   - mtf_ui_get(api) from mtf_plugin_init or later, calling api->extension("ui", 1);
//   - optional export mtf_ui_init(ui, ui_version, &message), invoked automatically after mtf_plugin_init returns 0.
//
// Declarative: the plugin registers pages, nav items, tabs, toasts, questions, and documents by id. Each page's build
// callback emits descriptors top-to-bottom through MtfUiBuilder; user input comes back on the next build via return
// values and was_activated(id). Every MtfUiApi entry is thread-safe and copies all strings before returning.
#ifndef MTF_UI_H
#define MTF_UI_H

#include "mtf_plugin.h"

#ifdef __cplusplus
extern "C" {
#endif

#define MTF_UI_EXT_NAME "ui"
#define MTF_UI_VERSION 1

// Optional draw-list types for MtfUiCanvas (compatible with Dear ImGui's ImDrawVert/ImDrawIdx/ImDrawCmd layout).
#ifndef MTF_DRAW_LIST_DEFINED
#define MTF_DRAW_LIST_DEFINED
typedef struct MtfDrawVert {
    float x, y;
    float u, v;
    uint32_t col;           // 0xAABBGGRR, straight alpha
} MtfDrawVert;
typedef struct MtfDrawCmd {
    float clip[4];          // x0, y0, x1, y1 in box pixels
    uint32_t texture;       // texture_create handle
    uint32_t vtx_offset;
    uint32_t idx_offset;
    uint32_t idx_count;     // multiple of 3
} MtfDrawCmd;
typedef struct MtfDrawList {
    const MtfDrawVert *vtx;
    const uint16_t *idx;
    const MtfDrawCmd *cmd;
    uint32_t n_vtx, n_idx, n_cmd;
} MtfDrawList;
#endif

// Text input flags for row_text / row_text2 (controls on-screen keyboard layout and allowed characters).
enum {
    MTF_INPUT_PASSWORD = 1,   // masked as dots
    MTF_INPUT_DIGITS = 2,     // 0-9 only
    MTF_INPUT_NAME = 4,       // A-Z a-z 0-9 _ -
    MTF_INPUT_CODE = 8,       // A-Z 0-9 (lowercase auto-uppercased)
};

// 1 when the runtime's table (const MtfUiApi * or const MtfUiBuilder *) reaches entry.
#define MTF_UI_HAS(table, type, entry) ((table)->size >= offsetof(type, entry) + sizeof((table)->entry))

enum { MTF_UI_HOST_LAUNCHER = 1, MTF_UI_HOST_GAME = 2 };

enum {   // registration kinds for MtfUiApi.remove
    MTF_UI_ANY,
    MTF_UI_PAGE,
    MTF_UI_NAV_ITEM,    // id "page/entry"
    MTF_UI_TAB,
    MTF_UI_HOME_ITEM,
    MTF_UI_TOAST,
    MTF_UI_WELCOME,
    MTF_UI_ASK,
    MTF_UI_DOCUMENT,
};

enum { MTF_UI_TONE_NORMAL, MTF_UI_TONE_DIM, MTF_UI_TONE_INFO, MTF_UI_TONE_OK, MTF_UI_TONE_WARN, MTF_UI_TONE_ERROR };

enum {
    MTF_UI_DISABLED = 1,
    MTF_UI_BUSY = 2,
    MTF_UI_HIDDEN = 4,
};

enum { MTF_UI_ICON_NONE, MTF_UI_ICON_NAMED, MTF_UI_ICON_TEXTURE, MTF_UI_ICON_AVATAR };
typedef struct MtfUiIcon {
    uint32_t kind;        // MTF_UI_ICON_*
    uint32_t texture;     // TEXTURE or AVATAR handle
    const char *name;     // NAMED: icon name; AVATAR: person name (coloured disc + first letter)
} MtfUiIcon;

enum { MTF_UI_BADGE_NONE = 0, MTF_UI_BADGE_DOT = -1 };

struct MtfUiBuilder;
typedef void (*MtfUiBuildFn)(const struct MtfUiBuilder *b, void *user);

enum {
    MTF_UI_LAYOUT_CONTENT = 1,
    MTF_UI_LAYOUT_SIDEBAR_CONTENT = 2,
};

enum { MTF_UI_PRESENT_PAGE = 0, MTF_UI_PRESENT_DRAWER = 1, MTF_UI_PRESENT_POPUP = 2 };

typedef struct MtfUiPage {
    uint32_t size, layout;      // MTF_UI_LAYOUT_*
    const char *id, *title;
    MtfUiBuildFn build;
    void *user;
    uint32_t flags, pad;        // MTF_UI_*
    const char *title_key;      // i18n key in <mod>/i18n/<lang>.json (falls back to title)
    uint32_t present;           // MTF_UI_PRESENT_*
    uint32_t pad2;
    MtfUiIcon icon;
    const char *subtitle, *subtitle_key;
    const char *start_entry;    // SIDEBAR_CONTENT: initial nav item id
} MtfUiPage;

typedef struct MtfUiNavItem {
    uint32_t size, flags;       // MTF_UI_*
    const char *page;           // parent page id
    const char *id, *label;
    MtfUiIcon icon;
    int32_t badge, order;
    MtfUiBuildFn build;
    void *user;
    const char *label_key;
} MtfUiNavItem;

enum { MTF_UI_TAB_OVERLAY = 1 };
typedef struct MtfUiTab {
    uint32_t size, where;       // MTF_UI_TAB_OVERLAY (0 means the same)
    const char *id, *title;
    MtfUiIcon icon;
    int32_t badge, order;
    uint32_t flags, pad;
    const char *page;           // page id, or NULL to use build directly
    MtfUiBuildFn build;
    void *user;
    const char *title_key;
} MtfUiTab;

enum { MTF_UI_HOME_DOCK = 1, MTF_UI_HOME_CARD = 2, MTF_UI_HOME_SIDEBAR = 3, MTF_UI_HOME_SHORTCUT = 4 };
enum { MTF_UI_BUTTON_NONE = 0, MTF_UI_BUTTON_Y = 1, MTF_UI_BUTTON_X = 2, MTF_UI_BUTTON_A = 3, MTF_UI_BUTTON_B = 4 };

typedef struct MtfUiHomeItem {
    uint32_t size, kind;        // MTF_UI_HOME_*
    const char *id, *title, *subtitle;
    MtfUiIcon icon;
    int32_t badge, order;
    uint32_t flags, tone;       // MTF_UI_*; MTF_UI_TONE_*
    const char *page;
    void (*activate)(void *user);
    void *user;
    const char *title_key, *subtitle_key;
    uint32_t button;            // SHORTCUT: MTF_UI_BUTTON_*
} MtfUiHomeItem;

typedef struct MtfUiToast {
    uint32_t size, tone;        // MTF_UI_TONE_*
    const char *id, *title, *text;
    MtfUiIcon icon;
    float seconds;              // 0: runtime default (5 s)
    uint32_t pad;
    const char *page;
    void (*activate)(void *user);
    void *user;
    uint32_t hold_button;       // MTF_UI_BUTTON_*
    float hold_seconds;
    uint32_t dismiss_button;    // MTF_UI_BUTTON_*
    uint32_t reserved;
    void (*dismissed)(void *user);
} MtfUiToast;

enum { MTF_UI_WELCOME_REQUIRED = 1, MTF_UI_WELCOME_DONE = 2 };
typedef struct MtfUiWelcome {
    uint32_t size, flags;
    const char *id;
    const char *page;
    int32_t order;
    uint32_t pad;
} MtfUiWelcome;

enum { MTF_UI_ASK_SHOW_NOW = 1 };
typedef struct MtfUiAsk {
    uint32_t size, style;       // MTF_UI_BUTTON_* style of the first answer
    const char *id, *title, *text;
    const char *const *answers;
    uint32_t n_answers, pad;
    void (*answer)(void *user, const char *id, int32_t answer);
    void *user;
    uint32_t flags;             // MTF_UI_ASK_*
    uint32_t pad2;
} MtfUiAsk;

typedef struct MtfUiCanvas {
    uint32_t size;
    float width, height;
    float scale;
    float dt;
    void (*triangles)(const struct MtfUiCanvas *c, const MtfDrawList *lists, int n);
} MtfUiCanvas;
typedef void (*MtfUiDrawFn)(const MtfUiCanvas *c, void *user);

enum { MTF_UI_BUTTON_NORMAL, MTF_UI_BUTTON_PRIMARY, MTF_UI_BUTTON_DANGER };

typedef struct MtfUiTextRule {
    uint32_t size, flags;       // MTF_INPUT_*
    int32_t min_chars;
    int32_t max_chars;          // 0: up to buf cap - 1
    const char *rule;           // shown in the text-entry / OSK modal
} MtfUiTextRule;

typedef struct MtfUiListItem {
    uint32_t size, flags;       // MTF_UI_DISABLED, MTF_UI_BUSY
    const char *id, *title;
    const char *detail;
    const char *subtitle;
    MtfUiIcon icon;
    int32_t badge;
    uint32_t tone;              // MTF_UI_TONE_*
    const char *const *actions;
    int32_t n_actions;
    uint32_t pad;
} MtfUiListItem;

enum { MTF_UI_ALIGN_START = 0, MTF_UI_ALIGN_CENTER = 1 };
enum { MTF_UI_COLUMN_DARK = 1 };
typedef struct MtfUiColumn {
    uint32_t size;
    float weight;               // 0 means 1
    uint32_t align;             // MTF_UI_ALIGN_*
    float inset;
    MtfUiDrawFn background;
    void *user;
    uint32_t flags;             // MTF_UI_COLUMN_*
} MtfUiColumn;

typedef struct MtfUiBuilder {
    uint32_t size;
    uint32_t host;              // MTF_UI_HOST_*
    float scale;                // 1.0 at 1080 lines
    int32_t opened;             // 1 on first build after page/tab/nav entry opened
    const char *language;
    const char *profile_name;

    // -- text and layout
    void (*section)(const struct MtfUiBuilder *b, const char *title);
    void (*text)(const struct MtfUiBuilder *b, uint32_t tone, const char *text);
    void (*busy)(const struct MtfUiBuilder *b, const char *text);
    void (*spacer)(const struct MtfUiBuilder *b, float height);
    void (*image)(const struct MtfUiBuilder *b, uint32_t texture, float width, float height);
    void (*disabled)(const struct MtfUiBuilder *b, int on);

    // -- rows
    int (*row_toggle)(const struct MtfUiBuilder *b, const char *id, const char *label, const char *desc, int *on);
    int (*row_choice)(const struct MtfUiBuilder *b, const char *id, const char *label, const char *desc,
                      const char *const *names, int n, int *current);
    int (*row_range)(const struct MtfUiBuilder *b, const char *id, const char *label, const char *desc, double lo,
                     double hi, double step, const char *fmt, double *value);
    int (*row_text)(const struct MtfUiBuilder *b, const char *id, const char *label, const char *hint, char *buf,
                    int cap, uint32_t flags);
    int (*row_action)(const struct MtfUiBuilder *b, const char *id, const char *label, const char *value,
                      const char *desc);

    // -- widgets
    int (*button)(const struct MtfUiBuilder *b, const char *id, const char *label, uint32_t style);
    int (*card)(const struct MtfUiBuilder *b, const char *id, const char *title, const char *text,
                const MtfUiIcon *icon, uint32_t tone);
    void (*list_begin)(const struct MtfUiBuilder *b, const char *id, const char *empty_text);
    int (*list_item)(const struct MtfUiBuilder *b, const char *id, const char *title, const char *detail,
                     const MtfUiIcon *icon, int32_t badge, const char *const *actions, int n_actions);
    void (*list_end)(const struct MtfUiBuilder *b);
    void (*canvas)(const struct MtfUiBuilder *b, const char *id, float width, float height, MtfUiDrawFn draw,
                   void *user);
    int (*was_activated)(const struct MtfUiBuilder *b, const char *id);

    // -- extended widgets (always present in MTF UI v1)
    int (*list_item2)(const struct MtfUiBuilder *b, const MtfUiListItem *item);
    int (*row_text2)(const struct MtfUiBuilder *b, const char *id, const char *label, const char *hint, char *buf,
                     int cap, const MtfUiTextRule *rule);
    void (*progress)(const struct MtfUiBuilder *b, const char *label, float fraction, const char *text, uint32_t tone);
    int (*ask)(const struct MtfUiBuilder *b, const char *id, const char *title, const char *text,
               const char *const *answers, int n, uint32_t style);
    void (*document)(const struct MtfUiBuilder *b, const char *doc_id);
    const char *(*tr)(const struct MtfUiBuilder *b, const char *key, const char *fallback);
    const char *(*trf)(const struct MtfUiBuilder *b, const char *key, const char *fallback, const char *const *names,
                       const char *const *values, int n);
    void (*column)(const struct MtfUiBuilder *b, const MtfUiColumn *c);
    void (*columns_end)(const struct MtfUiBuilder *b);
    void (*heading)(const struct MtfUiBuilder *b, const char *text);
} MtfUiBuilder;

typedef struct MtfUiApi {
    uint32_t size;
    uint32_t version;           // MTF_UI_VERSION
    uint32_t host;              // MTF_UI_HOST_*
    uint32_t pad;
    void *ctx;
    const char *port_version, *mod_dir, *mod_name;
    const char *language, *profile_name;

    void (*log)(void *ctx, const char *fmt, ...);
    int (*setting_get)(void *ctx, const char *key, char *out, size_t cap);
    int (*setting_set)(void *ctx, const char *key, const char *value);
    const char *(*i18n)(void *ctx, const char *key);

    int (*page)(void *ctx, const MtfUiPage *page);
    int (*nav_item)(void *ctx, const MtfUiNavItem *item);
    int (*tab)(void *ctx, const MtfUiTab *tab);
    int (*home_item)(void *ctx, const MtfUiHomeItem *item);
    int (*toast)(void *ctx, const MtfUiToast *toast);
    int (*remove)(void *ctx, uint32_t kind, const char *id);
    void (*invalidate)(void *ctx);
    int (*open)(void *ctx, const char *page_id);

    uint32_t (*texture_create)(void *ctx, int width, int height, const uint8_t *rgba, int row_bytes, int flags);
    int (*texture_update)(void *ctx, uint32_t texture, const uint8_t *rgba, int row_bytes);
    void (*texture_destroy)(void *ctx, uint32_t texture);

    void (*on_fault)(void *ctx, void (*cb)(void *user), void *user);
    void (*on_close)(void *ctx, void (*cb)(void *user), void *user);

    int (*data_dir)(void *ctx, char *out, size_t cap);
    int (*open_url)(void *ctx, const char *url);
    int (*clipboard_set)(void *ctx, const char *utf8);
    int (*ask)(void *ctx, const MtfUiAsk *ask);
    int (*welcome)(void *ctx, const MtfUiWelcome *welcome);
    int (*document_set)(void *ctx, const char *id, const char *utf8, size_t len);
    const char *(*text)(void *ctx, const char *key, const char *fallback);
    size_t (*format)(void *ctx, const char *key, const char *fallback, const char *const *names,
                     const char *const *values, int n, char *out, size_t cap);
    int (*popup)(void *ctx, const char *page_id);
    int (*open_entry)(void *ctx, const char *page_id, const char *entry_id);
} MtfUiApi;

typedef int (*MtfUiInit)(const MtfUiApi *ui, uint32_t ui_version, const char **message);

static inline const MtfUiApi *mtf_ui_get(const MtfPluginApi *api) {
    if (!api || !MTF_PLUGIN_HAS(api, extension) || !api->extension) return NULL;
    return (const MtfUiApi *)api->extension(MTF_UI_EXT_NAME, MTF_UI_VERSION);
}

#ifdef __cplusplus
}
#endif

#endif
