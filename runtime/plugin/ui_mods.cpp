// Declarative plugin UI extension ("ui", version 1; mtf_ui.h) rendered on mtf-recomp's Dear ImGui overlay.
//
// Thread safety: every MtfUiApi entry locks g_mx and copies all caller strings before returning. Plugin build/activate/
// answer/close callbacks are always invoked with g_mx unlocked.
#include <algorithm>
#include <atomic>
#include <cmath>
#include <cstdarg>
#include <cstddef>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <deque>
#include <map>
#include <mutex>
#include <string>
#include <utility>
#include <vector>

#include "imgui.h"
#include "imgui_internal.h"

extern "C" {
#include "mod_settings.h"
#include "mod_text.h"
#include "mtf_ui.h"
#include "platform/platform.h"
#include "plugin.h"
#include "ui_ext.h"
#include "ui_text.h"
void rt_log(const char *fmt, ...) __attribute__((format(printf, 1, 2)));
const char *fs_save_profile_current(void);
extern const char rt_port_version[];
}

namespace {

enum {
    MAX_OWNERS = 32,
    MAX_PAGES_PER_MOD = 32,
    MAX_NAV_PER_MOD = 48,
    MAX_TABS_PER_MOD = 4,
    MAX_HOME_PER_MOD = 8,
    MAX_TOASTS_PER_MOD = 4,
    MAX_WELCOME_PER_MOD = 2,
    MAX_ASKS_PER_MOD = 2,
    MAX_DOCS_PER_MOD = 4,
    MAX_DOC_BYTES = 256 * 1024,
    MAX_DESCS_PER_BUILD = 512,
    MAX_TEXTURES_PER_MOD = 128,
    ID_MAX = 64,
};

struct IconData {
    uint32_t kind = MTF_UI_ICON_NONE;
    uint32_t texture = 0;
    std::string name;
};

struct PageReg {
    std::string id, title, title_key, subtitle, subtitle_key, start_entry;
    uint32_t layout = MTF_UI_LAYOUT_CONTENT;
    uint32_t flags = 0;
    uint32_t present = MTF_UI_PRESENT_PAGE;
    IconData icon;
    MtfUiBuildFn build = nullptr;
    void *user = nullptr;
    uint64_t seq = 0;
};

struct NavReg {
    std::string page, id, label, label_key;
    uint32_t flags = 0;
    int32_t badge = 0, order = 0;
    IconData icon;
    MtfUiBuildFn build = nullptr;
    void *user = nullptr;
    uint64_t seq = 0;
};

struct TabReg {
    std::string id, title, title_key, page;
    uint32_t where = MTF_UI_TAB_OVERLAY;
    uint32_t flags = 0;
    int32_t badge = 0, order = 0;
    IconData icon;
    MtfUiBuildFn build = nullptr;
    void *user = nullptr;
    uint64_t seq = 0;
};

struct HomeReg {
    std::string id, title, title_key, subtitle, subtitle_key, page;
    uint32_t kind = 0, flags = 0, tone = 0, button = 0;
    int32_t badge = 0, order = 0;
    IconData icon;
    void (*activate)(void *) = nullptr;
    void *user = nullptr;
    uint64_t seq = 0;
};

struct ToastReg {
    int owner = -1;
    std::string id, title, text, page;
    uint32_t tone = MTF_UI_TONE_NORMAL;
    IconData icon;
    double start_s = 0.0, duration_s = 5.0;
    void (*activate)(void *) = nullptr;
    void (*dismissed)(void *) = nullptr;
    void *user = nullptr;
    uint64_t seq = 0;
};

struct WelcomeReg {
    std::string id, page;
    uint32_t flags = 0;
    int32_t order = 0;
    uint64_t seq = 0;
};

struct AskReg {
    int owner = -1;
    std::string id, title, text;
    uint32_t style = MTF_UI_BUTTON_NORMAL;
    uint32_t flags = 0;
    std::vector<std::string> answers;
    void (*answer)(void *, const char *, int32_t) = nullptr;
    void *user = nullptr;
    uint64_t seq = 0;
};

struct TexReg {
    bool used = false;
    int width = 0, height = 0;
    std::vector<uint8_t> rgba;
};

struct Owner {
    MtfUiApi api{};
    int slot = -1;
    bool used = false;
    bool live = false;
    bool faulted = false;
    std::string mod_name, mod_dir, file;
    ModText text{};
    void (*on_fault_cb)(void *) = nullptr;
    void *on_fault_user = nullptr;
    void (*on_close_cb)(void *) = nullptr;
    void *on_close_user = nullptr;
    std::map<std::string, PageReg> pages;
    std::map<std::string, NavReg> navs;   // key: page + "/" + id
    std::map<std::string, TabReg> tabs;
    std::map<std::string, HomeReg> homes;
    std::map<std::string, WelcomeReg> welcomes;
    std::map<std::string, std::string> docs;
    std::vector<TexReg> textures;
};

// ---- declarative descriptors emitted during a single build()
enum DescKind {
    D_SECTION, D_HEADING, D_TEXT, D_BUSY, D_SPACER, D_IMAGE,
    D_TOGGLE, D_CHOICE, D_RANGE, D_TEXT_ROW, D_ACTION,
    D_BUTTON, D_CARD, D_LIST_BEGIN, D_LIST_ITEM, D_LIST_END,
    D_CANVAS, D_PROGRESS, D_ASK, D_DOCUMENT, D_COLUMN, D_COLUMNS_END,
};

struct Desc {
    DescKind kind = D_TEXT;
    std::string id, label, desc, text, subtitle, detail, hint, rule_text;
    uint32_t tone = MTF_UI_TONE_NORMAL;
    uint32_t style = MTF_UI_BUTTON_NORMAL;
    uint32_t flags = 0;
    bool disabled = false;
    float f0 = 0.0f, f1 = 0.0f;
    double d_val = 0.0, d_lo = 0.0, d_hi = 1.0, d_step = 1.0;
    int i_val = 0;
    int32_t badge = 0;
    int32_t min_chars = 0, max_chars = 0;
    int text_cap = 0;
    IconData icon;
    std::vector<std::string> items;   // choice names / list actions / ask answers
    MtfUiDrawFn canvas_draw = nullptr;
    void *canvas_user = nullptr;
};

// Pending player interactions returned on the next build() of a surface.
struct PendingInput {
    std::string activated_id;
    std::string toggle_id;
    int toggle_val = 0;
    std::string choice_id;
    int choice_val = 0;
    std::string range_id;
    double range_val = 0.0;
    std::string text_id;
    std::string text_val;
    std::string list_id;
    int list_res = 0;          // 1 = item, 2+i = action i
    std::string ask_id;
    int ask_res = 0;           // 1+i = answer i, -1 = cancel
};

struct Surface {
    int owner = -1;
    std::string page_id;       // "" if direct tab build
    std::string tab_id;        // non-empty if root of an overlay tab
    std::string selected_nav;  // for SIDEBAR_CONTENT
    uint32_t present = MTF_UI_PRESENT_PAGE;
    bool first_build = true;
    PendingInput pending;
    std::vector<Desc> descs;
};

// Active on-screen keyboard / text-entry modal state.
struct OskState {
    bool open = false;
    Surface *target = nullptr;
    std::string id, label, rule;
    uint32_t flags = 0;
    int32_t min_chars = 0, max_chars = 0;
    int cap = 256;
    char buf[256]{};
    bool shift = false;
    bool symbols = false;
    bool focus_input = false;
};

std::mutex g_mx;
Owner g_owners[MAX_OWNERS];
std::string g_profile_dir;
uint64_t g_seq = 1;
std::deque<ToastReg> g_toasts;
std::deque<AskReg> g_asks;
void (*g_core_opener)(const char *) = nullptr;
std::atomic<uint64_t> g_dirty{0};

// UI-thread navigation state (present thread only).
std::vector<Surface> g_mods_stack;                   // sub-pages opened under Mods tab
std::map<std::string, std::vector<Surface>> g_tab_stacks;   // key: owner:tab_id
std::unique_ptr<Surface> g_drawer;
std::unique_ptr<Surface> g_popup;
bool g_popup_standalone = false;
bool g_inline_ask_open = false;
OskState g_osk;

struct OpenReq {
    int owner = -1;
    std::string page_id;
    std::string entry_id;
    bool as_popup = false;
    bool close_req = false;
};
std::deque<OpenReq> g_open_reqs;

double now_s() { return (double)plat_now_ns() / 1e9; }

bool id_valid(const char *s) {
    if (!s || !*s) return false;
    size_t n = 0;
    for (; s[n]; n++) {
        char c = s[n];
        if (n >= ID_MAX - 1) return false;
        if (!((c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || (c >= '0' && c <= '9') ||
              c == '.' || c == '_' || c == '-' || c == ':' || c == '/'))
            return false;
    }
    return true;
}

template <typename T>
bool take_struct(T *dst, const T *src, size_t min_bytes) {
    if (!src) return false;
    uint32_t sz = 0;
    memcpy(&sz, src, sizeof sz);
    if (sz < min_bytes) return false;
    memset(dst, 0, sizeof *dst);
    memcpy(dst, src, sz < sizeof *dst ? sz : sizeof *dst);
    return true;
}

std::string safe_str(const char *s, size_t max_len) {
    if (!s) return {};
    size_t n = 0;
    while (n < max_len && s[n]) n++;
    return std::string(s, n);
}

IconData copy_icon(const MtfUiIcon &ic) {
    IconData out;
    out.kind = ic.kind;
    out.texture = (ic.kind == MTF_UI_ICON_TEXTURE || ic.kind == MTF_UI_ICON_AVATAR) ? ic.texture : 0;
    if ((ic.kind == MTF_UI_ICON_NAMED || ic.kind == MTF_UI_ICON_AVATAR) && ic.name)
        out.name = safe_str(ic.name, 127);
    return out;
}

Owner *owner_from_ctx(void *ctx) {
    uintptr_t p = (uintptr_t)ctx, base = (uintptr_t)g_owners;
    if (p < base || p >= base + sizeof g_owners || (p - base) % sizeof(Owner) != 0) return nullptr;
    Owner *o = (Owner *)ctx;
    return (o->used && o->live && !o->faulted) ? o : nullptr;
}

const char *resolve_owner_text(Owner *o, const std::string &key, const std::string &fallback) {
    if (o && !key.empty()) {
        const char *t = mod_text_get(&o->text, menu_lang(), key.c_str());
        if (t && *t) return t;
    }
    return fallback.c_str();
}

ImVec4 tone_color(uint32_t tone) {
    switch (tone) {
    case MTF_UI_TONE_DIM:   return ImVec4(0.62f, 0.64f, 0.58f, 1.0f);
    case MTF_UI_TONE_INFO:  return ImVec4(0.45f, 0.80f, 0.98f, 1.0f);
    case MTF_UI_TONE_OK:    return ImVec4(0.35f, 0.88f, 0.48f, 1.0f);
    case MTF_UI_TONE_WARN:  return ImVec4(0.95f, 0.78f, 0.25f, 1.0f);
    case MTF_UI_TONE_ERROR: return ImVec4(0.95f, 0.40f, 0.35f, 1.0f);
    default:                return ImVec4(0.96f, 0.94f, 0.88f, 1.0f);
    }
}

void draw_spinner(float radius, float scale) {
    ImVec2 pos = ImGui::GetCursorScreenPos();
    ImVec2 center(pos.x + radius, pos.y + ImGui::GetFrameHeight() * 0.5f);
    ImGui::Dummy(ImVec2(radius * 2.0f + 4.0f * scale, ImGui::GetFrameHeight()));
    ImDrawList *dl = ImGui::GetWindowDrawList();
    float a0 = (float)fmod(now_s() * 5.0, 6.2831853);
    dl->PathArcTo(center, radius, a0, a0 + 4.2f, 20);
    dl->PathStroke(IM_COL32(238, 194, 84, 255), 0, fmaxf(2.0f, radius * 0.28f));
}

void draw_avatar_disc(const IconData &ic, float sz) {
    if (ic.kind != MTF_UI_ICON_AVATAR) return;
    static const ImU32 palette[8] = {
        IM_COL32(46, 125, 91, 255),  IM_COL32(47, 111, 168, 255),
        IM_COL32(138, 79, 176, 255), IM_COL32(176, 88, 79, 255),
        IM_COL32(168, 129, 47, 255), IM_COL32(63, 143, 138, 255),
        IM_COL32(107, 122, 46, 255), IM_COL32(154, 63, 110, 255),
    };
    uint32_t h = 2166136261u;
    for (unsigned char ch : ic.name) h = (h ^ ch) * 16777619u;
    ImVec2 p = ImGui::GetCursorScreenPos();
    ImVec2 c(p.x + sz * 0.5f, p.y + sz * 0.5f);
    ImGui::Dummy(ImVec2(sz, sz));
    ImDrawList *dl = ImGui::GetWindowDrawList();
    dl->AddCircleFilled(c, sz * 0.5f, ic.name.empty() ? IM_COL32(90, 96, 90, 255) : palette[h % 8]);
    if (!ic.name.empty()) {
        size_t len = 1;
        while (len < ic.name.size() && ((unsigned char)ic.name[len] & 0xC0) == 0x80) len++;
        std::string ch = ic.name.substr(0, len);
        ImVec2 ts = ImGui::CalcTextSize(ch.c_str());
        dl->AddText(ImVec2(c.x - ts.x * 0.5f, c.y - ts.y * 0.5f), IM_COL32(255, 255, 255, 255), ch.c_str());
    }
}

// ---- MtfUiApi callbacks
void api_log(void *ctx, const char *fmt, ...) {
    Owner *o = owner_from_ctx(ctx);
    char line[1024];
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(line, sizeof line, fmt, ap);
    va_end(ap);
    rt_log("[mod] [%s] %s", o ? o->mod_name.c_str() : "ui", line);
}

int api_setting_get(void *ctx, const char *key, char *out, size_t cap) {
    Owner *o = owner_from_ctx(ctx);
    if (!o) return 0;
    std::string prof;
    {
        std::lock_guard<std::mutex> lk(g_mx);
        prof = g_profile_dir;
    }
    return mod_settings_get(prof.c_str(), o->mod_name.c_str(), key, out, cap);
}

int api_setting_set(void *ctx, const char *key, const char *value) {
    Owner *o = owner_from_ctx(ctx);
    if (!o) return 0;
    std::string prof;
    {
        std::lock_guard<std::mutex> lk(g_mx);
        prof = g_profile_dir;
    }
    return mod_settings_set(prof.c_str(), o->mod_name.c_str(), key, value);
}

const char *api_i18n(void *ctx, const char *key) {
    (void)ctx;
    if (!key) return nullptr;
    if (!strcmp(key, "ok")) return "OK";
    if (!strcmp(key, "cancel")) return menu_text(UI_MENU_RESET_NO);
    if (!strcmp(key, "back")) return "Back";
    if (!strcmp(key, "close")) return "Close";
    if (!strcmp(key, "continue")) return menu_text(UI_MENU_CONTINUE);
    if (!strcmp(key, "quit")) return menu_text(UI_MENU_QUIT);
    if (!strcmp(key, "on")) return menu_text(UI_MENU_ON);
    if (!strcmp(key, "off")) return menu_text(UI_MENU_OFF);
    if (!strcmp(key, "mods")) return menu_text(UI_MENU_TAB_MODS);
    if (!strcmp(key, "settings")) return menu_text(UI_MENU_TITLE);
    return nullptr;
}

int api_page(void *ctx, const MtfUiPage *src) {
    Owner *o = owner_from_ctx(ctx);
    MtfUiPage p;
    if (!o || !take_struct(&p, src, offsetof(MtfUiPage, user) + sizeof p.user)) return 0;
    if (!id_valid(p.id) || !strncmp(p.id, "core:", 5)) return 0;
    if (p.layout != MTF_UI_LAYOUT_CONTENT && p.layout != MTF_UI_LAYOUT_SIDEBAR_CONTENT) return 0;
    if (p.present > MTF_UI_PRESENT_POPUP) return 0;
    std::lock_guard<std::mutex> lk(g_mx);
    if (!o->pages.count(p.id) && o->pages.size() >= MAX_PAGES_PER_MOD) return 0;
    PageReg r;
    r.id = p.id;
    r.title = safe_str(p.title, 127);
    r.title_key = p.title_key && id_valid(p.title_key) ? p.title_key : "";
    r.subtitle = safe_str(p.subtitle, 255);
    r.subtitle_key = p.subtitle_key && id_valid(p.subtitle_key) ? p.subtitle_key : "";
    r.start_entry = p.start_entry && id_valid(p.start_entry) ? p.start_entry : "";
    r.layout = p.layout;
    r.flags = p.flags;
    r.present = p.present;
    r.icon = copy_icon(p.icon);
    r.build = p.build;
    r.user = p.user;
    r.seq = g_seq++;
    o->pages[r.id] = std::move(r);
    g_dirty.fetch_add(1, std::memory_order_relaxed);
    return 1;
}

int api_nav_item(void *ctx, const MtfUiNavItem *src) {
    Owner *o = owner_from_ctx(ctx);
    MtfUiNavItem n;
    if (!o || !take_struct(&n, src, offsetof(MtfUiNavItem, user) + sizeof n.user)) return 0;
    if (!id_valid(n.page) || !id_valid(n.id)) return 0;
    std::lock_guard<std::mutex> lk(g_mx);
    if (!o->pages.count(n.page)) return 0;
    std::string k = std::string(n.page) + "/" + n.id;
    if (!o->navs.count(k) && o->navs.size() >= MAX_NAV_PER_MOD) return 0;
    NavReg r;
    r.page = n.page;
    r.id = n.id;
    r.label = safe_str(n.label, 127);
    r.label_key = n.label_key && id_valid(n.label_key) ? n.label_key : "";
    r.flags = n.flags;
    r.badge = n.badge;
    r.order = n.order;
    r.icon = copy_icon(n.icon);
    r.build = n.build;
    r.user = n.user;
    r.seq = g_seq++;
    o->navs[k] = std::move(r);
    g_dirty.fetch_add(1, std::memory_order_relaxed);
    return 1;
}

int api_tab(void *ctx, const MtfUiTab *src) {
    Owner *o = owner_from_ctx(ctx);
    MtfUiTab t;
    if (!o || !take_struct(&t, src, offsetof(MtfUiTab, user) + sizeof t.user)) return 0;
    if (!id_valid(t.id) || (!t.title && !t.title_key)) return 0;
    std::lock_guard<std::mutex> lk(g_mx);
    if (!o->tabs.count(t.id) && o->tabs.size() >= MAX_TABS_PER_MOD) return 0;
    TabReg r;
    r.id = t.id;
    r.where = t.where ? t.where : MTF_UI_TAB_OVERLAY;
    r.title = safe_str(t.title, 127);
    r.title_key = t.title_key && id_valid(t.title_key) ? t.title_key : "";
    r.page = t.page && id_valid(t.page) ? t.page : "";
    r.flags = t.flags;
    r.badge = t.badge;
    r.order = t.order;
    r.icon = copy_icon(t.icon);
    r.build = t.build;
    r.user = t.user;
    r.seq = g_seq++;
    o->tabs[r.id] = std::move(r);
    g_dirty.fetch_add(1, std::memory_order_relaxed);
    return 1;
}

int api_home_item(void *ctx, const MtfUiHomeItem *src) {
    Owner *o = owner_from_ctx(ctx);
    MtfUiHomeItem h;
    if (!o || !take_struct(&h, src, offsetof(MtfUiHomeItem, user) + sizeof h.user)) return 0;
    if (!id_valid(h.id)) return 0;
    std::lock_guard<std::mutex> lk(g_mx);
    if (!o->homes.count(h.id) && o->homes.size() >= MAX_HOME_PER_MOD) return 0;
    HomeReg r;
    r.id = h.id;
    r.kind = h.kind;
    r.title = safe_str(h.title, 127);
    r.title_key = h.title_key && id_valid(h.title_key) ? h.title_key : "";
    r.subtitle = safe_str(h.subtitle, 255);
    r.subtitle_key = h.subtitle_key && id_valid(h.subtitle_key) ? h.subtitle_key : "";
    r.page = h.page && id_valid(h.page) ? h.page : "";
    r.flags = h.flags;
    r.tone = h.tone;
    r.badge = h.badge;
    r.order = h.order;
    r.button = h.button;
    r.icon = copy_icon(h.icon);
    r.activate = h.activate;
    r.user = h.user;
    r.seq = g_seq++;
    o->homes[r.id] = std::move(r);
    return 1;
}

int api_toast(void *ctx, const MtfUiToast *src) {
    Owner *o = owner_from_ctx(ctx);
    MtfUiToast t;
    if (!o || !take_struct(&t, src, offsetof(MtfUiToast, user) + sizeof t.user)) return 0;
    if (t.id && !id_valid(t.id)) return 0;
    ToastReg r;
    r.owner = o->slot;
    r.id = t.id ? t.id : "";
    r.title = safe_str(t.title, 127);
    r.text = safe_str(t.text, 255);
    r.page = t.page && id_valid(t.page) ? t.page : "";
    r.tone = t.tone;
    r.icon = copy_icon(t.icon);
    r.start_s = now_s();
    r.duration_s = t.seconds > 0.0f ? (double)t.seconds : 5.0;
    r.activate = t.activate;
    r.dismissed = t.dismissed;
    r.user = t.user;
    std::lock_guard<std::mutex> lk(g_mx);
    r.seq = g_seq++;
    if (!r.id.empty()) {
        for (auto &ex : g_toasts) {
            if (ex.owner == r.owner && ex.id == r.id) {
                ex = std::move(r);
                g_dirty.fetch_add(1, std::memory_order_relaxed);
                return 1;
            }
        }
    }
    int count = 0;
    for (const auto &ex : g_toasts)
        if (ex.owner == r.owner) count++;
    if (count >= MAX_TOASTS_PER_MOD) {
        for (auto it = g_toasts.begin(); it != g_toasts.end(); ++it) {
            if (it->owner == r.owner) {
                g_toasts.erase(it);
                break;
            }
        }
    }
    g_toasts.push_back(std::move(r));
    g_dirty.fetch_add(1, std::memory_order_relaxed);
    return 1;
}

int api_remove(void *ctx, uint32_t kind, const char *id) {
    Owner *o = owner_from_ctx(ctx);
    if (!o || !id || !*id) return 0;
    int removed = 0;
    std::lock_guard<std::mutex> lk(g_mx);
    if (kind == MTF_UI_ANY || kind == MTF_UI_PAGE) {
        if (o->pages.erase(id)) {
            removed++;
            std::string pref = std::string(id) + "/";
            for (auto it = o->navs.begin(); it != o->navs.end();)
                if (it->first.rfind(pref, 0) == 0) it = o->navs.erase(it), removed++;
                else ++it;
        }
    }
    if (kind == MTF_UI_ANY || kind == MTF_UI_NAV_ITEM) removed += (int)o->navs.erase(id);
    if (kind == MTF_UI_ANY || kind == MTF_UI_TAB) removed += (int)o->tabs.erase(id);
    if (kind == MTF_UI_ANY || kind == MTF_UI_HOME_ITEM) removed += (int)o->homes.erase(id);
    if (kind == MTF_UI_ANY || kind == MTF_UI_WELCOME) removed += (int)o->welcomes.erase(id);
    if (kind == MTF_UI_ANY || kind == MTF_UI_DOCUMENT) removed += (int)o->docs.erase(id);
    if (kind == MTF_UI_ANY || kind == MTF_UI_TOAST) {
        for (auto it = g_toasts.begin(); it != g_toasts.end();)
            if (it->owner == o->slot && it->id == id) it = g_toasts.erase(it), removed++;
            else ++it;
    }
    if (kind == MTF_UI_ANY || kind == MTF_UI_ASK) {
        for (auto it = g_asks.begin(); it != g_asks.end();)
            if (it->owner == o->slot && it->id == id) it = g_asks.erase(it), removed++;
            else ++it;
    }
    if (removed) g_dirty.fetch_add(1, std::memory_order_relaxed);
    return removed;
}

void api_invalidate(void *ctx) {
    (void)ctx;
    g_dirty.fetch_add(1, std::memory_order_relaxed);
}

int api_open(void *ctx, const char *page_id) {
    Owner *o = owner_from_ctx(ctx);
    if (!o) return 0;
    std::lock_guard<std::mutex> lk(g_mx);
    OpenReq req;
    req.owner = o->slot;
    if (!page_id) {
        req.close_req = true;
    } else {
        req.page_id = safe_str(page_id, 127);
    }
    g_open_reqs.push_back(std::move(req));
    g_dirty.fetch_add(1, std::memory_order_relaxed);
    return 1;
}

int api_popup(void *ctx, const char *page_id) {
    Owner *o = owner_from_ctx(ctx);
    if (!o) return 0;
    std::lock_guard<std::mutex> lk(g_mx);
    if (page_id && !o->pages.count(page_id)) return 0;
    OpenReq req;
    req.owner = o->slot;
    req.as_popup = true;
    if (!page_id) req.close_req = true;
    else req.page_id = page_id;
    g_open_reqs.push_back(std::move(req));
    g_dirty.fetch_add(1, std::memory_order_relaxed);
    return 1;
}

int api_open_entry(void *ctx, const char *page_id, const char *entry_id) {
    Owner *o = owner_from_ctx(ctx);
    if (!o || !page_id || !entry_id) return 0;
    std::lock_guard<std::mutex> lk(g_mx);
    auto pit = o->pages.find(page_id);
    if (pit == o->pages.end() || pit->second.layout != MTF_UI_LAYOUT_SIDEBAR_CONTENT) return 0;
    std::string nk = std::string(page_id) + "/" + entry_id;
    auto nit = o->navs.find(nk);
    if (nit == o->navs.end() || (nit->second.flags & MTF_UI_HIDDEN)) return 0;
    OpenReq req;
    req.owner = o->slot;
    req.page_id = page_id;
    req.entry_id = entry_id;
    g_open_reqs.push_back(std::move(req));
    g_dirty.fetch_add(1, std::memory_order_relaxed);
    return 1;
}

uint32_t api_texture_create(void *ctx, int width, int height, const uint8_t *rgba, int row_bytes, int flags) {
    (void)flags;
    Owner *o = owner_from_ctx(ctx);
    if (!o || !rgba || width < 1 || height < 1 || width > 4096 || height > 4096 || row_bytes < width * 4) return 0;
    std::lock_guard<std::mutex> lk(g_mx);
    uint32_t handle = 0;
    for (size_t i = 0; i < o->textures.size(); i++) {
        if (!o->textures[i].used) { handle = (uint32_t)(i + 1); break; }
    }
    if (!handle) {
        if (o->textures.size() >= MAX_TEXTURES_PER_MOD) return 0;
        o->textures.push_back({});
        handle = (uint32_t)o->textures.size();
    }
    TexReg &t = o->textures[handle - 1];
    t.used = true;
    t.width = width;
    t.height = height;
    t.rgba.resize((size_t)width * (size_t)height * 4u);
    for (int y = 0; y < height; y++)
        memcpy(t.rgba.data() + (size_t)y * (size_t)width * 4u, rgba + (size_t)y * (size_t)row_bytes, (size_t)width * 4u);
    return handle;
}

int api_texture_update(void *ctx, uint32_t texture, const uint8_t *rgba, int row_bytes) {
    Owner *o = owner_from_ctx(ctx);
    if (!o || !rgba || !texture) return 0;
    std::lock_guard<std::mutex> lk(g_mx);
    if (texture > o->textures.size() || !o->textures[texture - 1].used) return 0;
    TexReg &t = o->textures[texture - 1];
    if (row_bytes < t.width * 4) return 0;
    for (int y = 0; y < t.height; y++)
        memcpy(t.rgba.data() + (size_t)y * (size_t)t.width * 4u, rgba + (size_t)y * (size_t)row_bytes, (size_t)t.width * 4u);
    return 1;
}

void api_texture_destroy(void *ctx, uint32_t texture) {
    Owner *o = owner_from_ctx(ctx);
    if (!o || !texture) return;
    std::lock_guard<std::mutex> lk(g_mx);
    if (texture <= o->textures.size()) {
        o->textures[texture - 1].used = false;
        o->textures[texture - 1].rgba.clear();
    }
}

void api_on_fault(void *ctx, void (*cb)(void *), void *user) {
    Owner *o = owner_from_ctx(ctx);
    if (!o) return;
    std::lock_guard<std::mutex> lk(g_mx);
    o->on_fault_cb = cb;
    o->on_fault_user = user;
}

void api_on_close(void *ctx, void (*cb)(void *), void *user) {
    Owner *o = owner_from_ctx(ctx);
    if (!o) return;
    std::lock_guard<std::mutex> lk(g_mx);
    o->on_close_cb = cb;
    o->on_close_user = user;
}

int api_data_dir(void *ctx, char *out, size_t cap) {
    Owner *o = owner_from_ctx(ctx);
    if (!out || !cap) return 0;
    out[0] = 0;
    if (!o) return 0;
    std::string prof;
    {
        std::lock_guard<std::mutex> lk(g_mx);
        prof = g_profile_dir;
    }
    if (prof.empty()) return 0;
    std::string dir = prof + "/mod-data/" + o->mod_name;
    for (char &ch : dir)
        if (ch == '\\') ch = '/';
    while (dir.size() > 1 && dir.back() == '/') dir.pop_back();
    if (dir.size() + 1 > cap) return 0;
    plat_file_mkdir_p(dir.c_str());
    memcpy(out, dir.c_str(), dir.size() + 1);
    return 1;
}

int api_open_url(void *ctx, const char *url) {
    (void)ctx;
    if (!url || (strncmp(url, "http://", 7) && strncmp(url, "https://", 8))) return 0;
    if (plat_open_url(url)) return 1;
    char msg[320];
    snprintf(msg, sizeof msg, "Open in browser: %s", url);
    plugins_post_notice(msg, 10);
    return 0;
}

int api_clipboard_set(void *ctx, const char *utf8) {
    (void)ctx;
    if (!utf8) return 0;
    std::string s = safe_str(utf8, 4095);
    return menu_clipboard_set(s.c_str());
}

int api_ask(void *ctx, const MtfUiAsk *src) {
    Owner *o = owner_from_ctx(ctx);
    MtfUiAsk a;
    if (!o || !take_struct(&a, src, offsetof(MtfUiAsk, user) + sizeof a.user)) return 0;
    if (!id_valid(a.id) || !a.answers || a.n_answers < 1 || a.n_answers > 4) return 0;
    AskReg r;
    r.owner = o->slot;
    r.id = a.id;
    r.title = safe_str(a.title, 127);
    r.text = safe_str(a.text, 1023);
    r.style = a.style;
    r.flags = a.flags;
    r.answer = a.answer;
    r.user = a.user;
    for (uint32_t i = 0; i < a.n_answers; i++) r.answers.push_back(safe_str(a.answers[i], 63));
    std::lock_guard<std::mutex> lk(g_mx);
    r.seq = g_seq++;
    for (auto &ex : g_asks) {
        if (ex.owner == r.owner && ex.id == r.id) {
            ex = std::move(r);
            g_dirty.fetch_add(1, std::memory_order_relaxed);
            return 1;
        }
    }
    int count = 0;
    for (const auto &ex : g_asks)
        if (ex.owner == r.owner) count++;
    if (count >= MAX_ASKS_PER_MOD) return 0;
    g_asks.push_back(std::move(r));
    g_dirty.fetch_add(1, std::memory_order_relaxed);
    return 1;
}

int api_welcome(void *ctx, const MtfUiWelcome *src) {
    Owner *o = owner_from_ctx(ctx);
    MtfUiWelcome w;
    if (!o || !take_struct(&w, src, offsetof(MtfUiWelcome, order) + sizeof w.order)) return 0;
    if (!id_valid(w.id) || !id_valid(w.page)) return 0;
    std::lock_guard<std::mutex> lk(g_mx);
    if (!o->welcomes.count(w.id) && o->welcomes.size() >= MAX_WELCOME_PER_MOD) return 0;
    WelcomeReg r;
    r.id = w.id;
    r.page = w.page;
    r.flags = w.flags;
    r.order = w.order;
    r.seq = g_seq++;
    o->welcomes[r.id] = std::move(r);
    return 1;
}

int api_document_set(void *ctx, const char *id, const char *utf8, size_t len) {
    Owner *o = owner_from_ctx(ctx);
    if (!o || !id_valid(id)) return 0;
    std::lock_guard<std::mutex> lk(g_mx);
    if (!utf8) {
        o->docs.erase(id);
        return 1;
    }
    if (!o->docs.count(id) && o->docs.size() >= MAX_DOCS_PER_MOD) return 0;
    if (len > MAX_DOC_BYTES) len = MAX_DOC_BYTES;
    o->docs[id].assign(utf8, len);
    return 1;
}

const char *api_text(void *ctx, const char *key, const char *fallback) {
    Owner *o = owner_from_ctx(ctx);
    if (!o || !key) return fallback;
    const char *t = mod_text_get(&o->text, menu_lang(), key);
    return t ? t : fallback;
}

size_t api_format(void *ctx, const char *key, const char *fallback, const char *const *names,
                  const char *const *values, int n, char *out, size_t cap) {
    const char *tmpl = api_text(ctx, key, fallback);
    return mod_text_format_str(tmpl, names, values, n, out, cap);
}

// ---- MtfUiBuilder implementation (records descriptors during build() and delivers previous frame's inputs)
struct BuildState {
    MtfUiBuilder b{};   // first field so (BuildState *)b works
    Owner *owner = nullptr;
    Surface *surf = nullptr;
    bool disabled = false;
    bool in_list = false;
    int col_count = 0;
    std::vector<std::string> fmt_pool;
};

Desc *push_desc(BuildState *bs, DescKind k) {
    if (!bs || !bs->surf || bs->surf->descs.size() >= MAX_DESCS_PER_BUILD) return nullptr;
    bs->surf->descs.push_back({});
    Desc &d = bs->surf->descs.back();
    d.kind = k;
    d.disabled = bs->disabled;
    return &d;
}

void b_section(const MtfUiBuilder *b, const char *title) {
    BuildState *bs = (BuildState *)b;
    if (Desc *d = push_desc(bs, D_SECTION)) d->label = safe_str(title, 255);
}

void b_heading(const MtfUiBuilder *b, const char *text) {
    BuildState *bs = (BuildState *)b;
    if (Desc *d = push_desc(bs, D_HEADING)) d->label = safe_str(text, 255);
}

void b_text(const MtfUiBuilder *b, uint32_t tone, const char *text) {
    BuildState *bs = (BuildState *)b;
    if (Desc *d = push_desc(bs, D_TEXT)) {
        d->tone = tone;
        d->text = safe_str(text, 1023);
    }
}

void b_busy(const MtfUiBuilder *b, const char *text) {
    BuildState *bs = (BuildState *)b;
    if (Desc *d = push_desc(bs, D_BUSY)) d->text = safe_str(text, 255);
}

void b_spacer(const MtfUiBuilder *b, float height) {
    BuildState *bs = (BuildState *)b;
    if (Desc *d = push_desc(bs, D_SPACER)) d->f0 = height > 0.0f ? height : 8.0f;
}

void b_image(const MtfUiBuilder *b, uint32_t texture, float width, float height) {
    BuildState *bs = (BuildState *)b;
    if (Desc *d = push_desc(bs, D_IMAGE)) {
        d->icon.kind = MTF_UI_ICON_TEXTURE;
        d->icon.texture = texture;
        d->f0 = width;
        d->f1 = height;
    }
}

void b_disabled(const MtfUiBuilder *b, int on) {
    ((BuildState *)b)->disabled = (on != 0);
}

int b_row_toggle(const MtfUiBuilder *b, const char *id, const char *label, const char *desc, int *on) {
    BuildState *bs = (BuildState *)b;
    if (!id || !on) return 0;
    int changed = 0;
    if (bs->surf->pending.toggle_id == id) {
        *on = bs->surf->pending.toggle_val ? 1 : 0;
        changed = 1;
    }
    if (Desc *d = push_desc(bs, D_TOGGLE)) {
        d->id = safe_str(id, 63);
        d->label = safe_str(label, 127);
        d->desc = safe_str(desc, 511);
        d->i_val = *on ? 1 : 0;
    }
    return changed;
}

int b_row_choice(const MtfUiBuilder *b, const char *id, const char *label, const char *desc,
                 const char *const *names, int n, int *current) {
    BuildState *bs = (BuildState *)b;
    if (!id || !names || n < 1 || n > 64 || !current) return 0;
    int changed = 0;
    if (bs->surf->pending.choice_id == id) {
        int nv = bs->surf->pending.choice_val;
        if (nv >= 0 && nv < n) {
            *current = nv;
            changed = 1;
        }
    }
    if (Desc *d = push_desc(bs, D_CHOICE)) {
        d->id = safe_str(id, 63);
        d->label = safe_str(label, 127);
        d->desc = safe_str(desc, 511);
        d->i_val = *current;
        for (int i = 0; i < n; i++) d->items.push_back(safe_str(names[i], 127));
    }
    return changed;
}

int b_row_range(const MtfUiBuilder *b, const char *id, const char *label, const char *desc, double lo,
                double hi, double step, const char *fmt, double *value) {
    BuildState *bs = (BuildState *)b;
    if (!id || !value) return 0;
    int changed = 0;
    if (bs->surf->pending.range_id == id) {
        double nv = bs->surf->pending.range_val;
        if (nv < lo) nv = lo;
        if (nv > hi) nv = hi;
        *value = nv;
        changed = 1;
    }
    if (Desc *d = push_desc(bs, D_RANGE)) {
        d->id = safe_str(id, 63);
        d->label = safe_str(label, 127);
        d->desc = safe_str(desc, 511);
        d->hint = safe_str(fmt ? fmt : "%g", 63);
        d->d_lo = lo;
        d->d_hi = hi;
        d->d_step = step > 0.0 ? step : 1.0;
        d->d_val = *value;
    }
    return changed;
}

int b_row_text2(const MtfUiBuilder *b, const char *id, const char *label, const char *hint, char *buf,
                int cap, const MtfUiTextRule *rule_src) {
    BuildState *bs = (BuildState *)b;
    if (!id || !buf || cap < 2) return 0;
    if (cap > 256) cap = 256;
    MtfUiTextRule rule{};
    if (rule_src) take_struct(&rule, rule_src, offsetof(MtfUiTextRule, flags) + sizeof rule.flags);
    int changed = 0;
    if (bs->surf->pending.text_id == id) {
        snprintf(buf, (size_t)cap, "%s", bs->surf->pending.text_val.c_str());
        changed = 1;
    }
    if (Desc *d = push_desc(bs, D_TEXT_ROW)) {
        d->id = safe_str(id, 63);
        d->label = safe_str(label, 127);
        d->hint = safe_str(hint, 127);
        d->text = safe_str(buf, (size_t)(cap - 1));
        d->text_cap = cap;
        d->flags = rule.flags;
        d->min_chars = rule.min_chars;
        d->max_chars = rule.max_chars;
        d->rule_text = safe_str(rule.rule, 255);
    }
    return changed;
}

int b_row_text(const MtfUiBuilder *b, const char *id, const char *label, const char *hint, char *buf,
               int cap, uint32_t flags) {
    MtfUiTextRule r{};
    r.size = sizeof r;
    r.flags = flags;
    return b_row_text2(b, id, label, hint, buf, cap, &r);
}

int b_row_action(const MtfUiBuilder *b, const char *id, const char *label, const char *value, const char *desc) {
    BuildState *bs = (BuildState *)b;
    if (!id) return 0;
    if (Desc *d = push_desc(bs, D_ACTION)) {
        d->id = safe_str(id, 63);
        d->label = safe_str(label, 127);
        d->detail = safe_str(value, 255);
        d->desc = safe_str(desc, 511);
    }
    return bs->surf->pending.activated_id == id ? 1 : 0;
}

int b_button(const MtfUiBuilder *b, const char *id, const char *label, uint32_t style) {
    BuildState *bs = (BuildState *)b;
    if (!id) return 0;
    if (Desc *d = push_desc(bs, D_BUTTON)) {
        d->id = safe_str(id, 63);
        d->label = safe_str(label, 127);
        d->style = style;
    }
    return bs->surf->pending.activated_id == id ? 1 : 0;
}

int b_card(const MtfUiBuilder *b, const char *id, const char *title, const char *text,
           const MtfUiIcon *icon, uint32_t tone) {
    BuildState *bs = (BuildState *)b;
    if (!id) return 0;
    if (Desc *d = push_desc(bs, D_CARD)) {
        d->id = safe_str(id, 63);
        d->label = safe_str(title, 127);
        d->text = safe_str(text, 511);
        d->tone = tone;
        if (icon) d->icon = copy_icon(*icon);
    }
    return bs->surf->pending.activated_id == id ? 1 : 0;
}

void b_list_begin(const MtfUiBuilder *b, const char *id, const char *empty_text) {
    BuildState *bs = (BuildState *)b;
    if (bs->in_list) return;
    bs->in_list = true;
    if (Desc *d = push_desc(bs, D_LIST_BEGIN)) {
        d->id = safe_str(id, 63);
        d->text = safe_str(empty_text, 255);
    }
}

int b_list_item2(const MtfUiBuilder *b, const MtfUiListItem *src) {
    BuildState *bs = (BuildState *)b;
    MtfUiListItem it;
    if (!bs->in_list || !take_struct(&it, src, offsetof(MtfUiListItem, n_actions) + sizeof it.n_actions) || !it.id)
        return 0;
    if (Desc *d = push_desc(bs, D_LIST_ITEM)) {
        d->id = safe_str(it.id, 63);
        d->label = safe_str(it.title, 127);
        d->subtitle = safe_str(it.subtitle, 255);
        d->detail = safe_str(it.detail, 127);
        d->flags = it.flags;
        d->badge = it.badge;
        d->tone = it.tone;
        d->icon = copy_icon(it.icon);
        int na = it.n_actions < 0 ? 0 : it.n_actions > 4 ? 4 : it.n_actions;
        for (int i = 0; i < na && it.actions; i++) d->items.push_back(safe_str(it.actions[i], 63));
    }
    return bs->surf->pending.list_id == it.id ? bs->surf->pending.list_res : 0;
}

int b_list_item(const MtfUiBuilder *b, const char *id, const char *title, const char *detail,
                const MtfUiIcon *icon, int32_t badge, const char *const *actions, int n_actions) {
    MtfUiListItem it{};
    it.size = sizeof it;
    it.id = id;
    it.title = title;
    it.detail = detail;
    if (icon) it.icon = *icon;
    it.badge = badge;
    it.actions = actions;
    it.n_actions = n_actions;
    return b_list_item2(b, &it);
}

void b_list_end(const MtfUiBuilder *b) {
    BuildState *bs = (BuildState *)b;
    if (!bs->in_list) return;
    bs->in_list = false;
    push_desc(bs, D_LIST_END);
}

void b_canvas(const MtfUiBuilder *b, const char *id, float width, float height, MtfUiDrawFn draw, void *user) {
    BuildState *bs = (BuildState *)b;
    if (Desc *d = push_desc(bs, D_CANVAS)) {
        d->id = safe_str(id, 63);
        d->f0 = width;
        d->f1 = height;
        d->canvas_draw = draw;
        d->canvas_user = user;
    }
}

int b_was_activated(const MtfUiBuilder *b, const char *id) {
    BuildState *bs = (BuildState *)b;
    return id && bs->surf->pending.activated_id == id ? 1 : 0;
}

void b_progress(const MtfUiBuilder *b, const char *label, float fraction, const char *text, uint32_t tone) {
    BuildState *bs = (BuildState *)b;
    if (Desc *d = push_desc(bs, D_PROGRESS)) {
        d->label = safe_str(label, 127);
        d->f0 = fraction;
        d->text = text ? safe_str(text, 127) : "";
        d->i_val = text != nullptr ? 1 : 0;   // 0 = auto percent
        d->tone = tone;
    }
}

int b_ask(const MtfUiBuilder *b, const char *id, const char *title, const char *text,
          const char *const *answers, int n, uint32_t style) {
    BuildState *bs = (BuildState *)b;
    if (!id || !answers || n < 1 || n > 4) return 0;
    if (Desc *d = push_desc(bs, D_ASK)) {
        d->id = safe_str(id, 63);
        d->label = safe_str(title, 127);
        d->text = safe_str(text, 1023);
        d->style = style;
        for (int i = 0; i < n; i++) d->items.push_back(safe_str(answers[i], 63));
    }
    return bs->surf->pending.ask_id == id ? bs->surf->pending.ask_res : 0;
}

void b_document(const MtfUiBuilder *b, const char *doc_id) {
    BuildState *bs = (BuildState *)b;
    if (Desc *d = push_desc(bs, D_DOCUMENT)) d->id = safe_str(doc_id, 63);
}

const char *b_tr(const MtfUiBuilder *b, const char *key, const char *fallback) {
    BuildState *bs = (BuildState *)b;
    return api_text(bs->owner, key, fallback);
}

const char *b_trf(const MtfUiBuilder *b, const char *key, const char *fallback, const char *const *names,
                  const char *const *values, int n) {
    BuildState *bs = (BuildState *)b;
    char tmp[1024];
    api_format(bs->owner, key, fallback, names, values, n, tmp, sizeof tmp);
    bs->fmt_pool.emplace_back(tmp);
    return bs->fmt_pool.back().c_str();
}

void b_column(const MtfUiBuilder *b, const MtfUiColumn *c_src) {
    BuildState *bs = (BuildState *)b;
    if (bs->in_list) b_list_end(b);
    if (bs->col_count >= 4) return;
    bs->col_count++;
    MtfUiColumn col{};
    if (c_src) take_struct(&col, c_src, offsetof(MtfUiColumn, weight) + sizeof col.weight);
    if (Desc *d = push_desc(bs, D_COLUMN)) {
        d->f0 = col.weight > 0.0f ? col.weight : 1.0f;
        d->f1 = col.inset;
        d->style = col.align;
        d->flags = col.flags;
    }
}

void b_columns_end(const MtfUiBuilder *b) {
    BuildState *bs = (BuildState *)b;
    if (!bs->col_count) return;
    bs->col_count = 0;
    push_desc(bs, D_COLUMNS_END);
}

MtfUiBuilder make_builder(Owner *o, Surface *s, float scale) {
    MtfUiBuilder b{};
    b.size = sizeof(MtfUiBuilder);
    b.host = MTF_UI_HOST_GAME;
    b.scale = scale;
    b.opened = s->first_build ? 1 : 0;
    b.language = menu_lang();
    b.profile_name = fs_save_profile_current();
    b.section = b_section;
    b.text = b_text;
    b.busy = b_busy;
    b.spacer = b_spacer;
    b.image = b_image;
    b.disabled = b_disabled;
    b.row_toggle = b_row_toggle;
    b.row_choice = b_row_choice;
    b.row_range = b_row_range;
    b.row_text = b_row_text;
    b.row_action = b_row_action;
    b.button = b_button;
    b.card = b_card;
    b.list_begin = b_list_begin;
    b.list_item = b_list_item;
    b.list_end = b_list_end;
    b.canvas = b_canvas;
    b.was_activated = b_was_activated;
    b.list_item2 = b_list_item2;
    b.row_text2 = b_row_text2;
    b.progress = b_progress;
    b.ask = b_ask;
    b.document = b_document;
    b.tr = b_tr;
    b.trf = b_trf;
    b.column = b_column;
    b.columns_end = b_columns_end;
    b.heading = b_heading;
    (void)o;
    return b;
}

// ---- OSK character filtering & modal rendering
bool char_allowed_for_flags(char c, uint32_t flags) {
    if (flags & MTF_INPUT_DIGITS) return c >= '0' && c <= '9';
    if (flags & MTF_INPUT_CODE) return (c >= '0' && c <= '9') || (c >= 'A' && c <= 'Z') || (c >= 'a' && c <= 'z');
    if (flags & MTF_INPUT_NAME)
        return (c >= '0' && c <= '9') || (c >= 'A' && c <= 'Z') || (c >= 'a' && c <= 'z') || c == '_' || c == '-';
    return (unsigned char)c >= 0x20;
}

void osk_sanitize(OskState &o) {
    int lim = o.cap - 1;
    if (o.max_chars > 0 && o.max_chars < lim) lim = o.max_chars;
    int w = 0;
    for (int r = 0; o.buf[r] && w < lim; r++) {
        char c = o.buf[r];
        if (!char_allowed_for_flags(c, o.flags)) continue;
        if ((o.flags & MTF_INPUT_CODE) && c >= 'a' && c <= 'z') c = (char)(c - 'a' + 'A');
        o.buf[w++] = c;
    }
    o.buf[w] = 0;
}

void osk_append(OskState &o, const char *s) {
    size_t cur = strlen(o.buf);
    int lim = o.cap - 1;
    if (o.max_chars > 0 && o.max_chars < lim) lim = o.max_chars;
    for (; *s && (int)cur < lim; s++) {
        char c = *s;
        if (!char_allowed_for_flags(c, o.flags)) continue;
        if ((o.flags & MTF_INPUT_CODE) && c >= 'a' && c <= 'z') c = (char)(c - 'a' + 'A');
        o.buf[cur++] = c;
    }
    o.buf[cur] = 0;
}

void osk_backspace(OskState &o) {
    size_t n = strlen(o.buf);
    if (!n) return;
    while (n > 0 && (((unsigned char)o.buf[n - 1]) & 0xC0) == 0x80) n--;
    if (n > 0) n--;
    o.buf[n] = 0;
}

void osk_open_for(Surface *surf, const Desc &d) {
    g_osk = {};
    g_osk.open = true;
    g_osk.target = surf;
    g_osk.id = d.id;
    g_osk.label = d.label;
    g_osk.rule = d.rule_text;
    g_osk.flags = d.flags;
    g_osk.min_chars = d.min_chars;
    g_osk.max_chars = d.max_chars;
    g_osk.cap = d.text_cap > 1 && d.text_cap <= 256 ? d.text_cap : 256;
    snprintf(g_osk.buf, (size_t)g_osk.cap, "%s", d.text.c_str());
    g_osk.focus_input = true;
}

void draw_osk_modal(uint32_t w, uint32_t h, float scale, int *modal_out) {
    if (!g_osk.open) return;
    if (modal_out) *modal_out = 1;
    if (!ImGui::IsPopupOpen("##mtf_osk")) ImGui::OpenPopup("##mtf_osk");
    ImGui::SetNextWindowPos(ImVec2((float)w * 0.5f, (float)h * 0.5f), ImGuiCond_Always, ImVec2(0.5f, 0.5f));
    float mw = fminf((float)w * 0.80f, 820.0f * scale);
    ImGui::SetNextWindowSize(ImVec2(mw, 0.0f), ImGuiCond_Always);
    ImGui::PushStyleColor(ImGuiCol_PopupBg, ImVec4(0.07f, 0.11f, 0.09f, 0.98f));
    if (!ImGui::BeginPopupModal("##mtf_osk", nullptr,
                                ImGuiWindowFlags_NoDecoration | ImGuiWindowFlags_NoMove |
                                ImGuiWindowFlags_NoSavedSettings | ImGuiWindowFlags_AlwaysAutoResize)) {
        ImGui::PopStyleColor();
        return;
    }

    ImGui::TextColored(ImVec4(0.93f, 0.76f, 0.33f, 1.0f), "%s",
                       g_osk.label.empty() ? "Enter text" : g_osk.label.c_str());
    if (!g_osk.rule.empty()) {
        ImGui::SameLine();
        ImGui::TextDisabled("  %s", g_osk.rule.c_str());
    }
    ImGui::Spacing();

    ImGuiInputTextFlags iflags = ImGuiInputTextFlags_EnterReturnsTrue;
    if (g_osk.flags & MTF_INPUT_PASSWORD) iflags |= ImGuiInputTextFlags_Password;
    if (g_osk.flags & MTF_INPUT_DIGITS) iflags |= ImGuiInputTextFlags_CharsDecimal;
    if (g_osk.focus_input || ImGui::IsWindowAppearing()) {
        ImGui::SetKeyboardFocusHere();
        g_osk.focus_input = false;
    }
    ImGui::SetNextItemWidth(-FLT_MIN);
    bool enter = ImGui::InputText("##osk_in", g_osk.buf, (size_t)g_osk.cap, iflags);
    osk_sanitize(g_osk);

    int cur_len = (int)strlen(g_osk.buf);
    bool ok_ready = (g_osk.min_chars <= 0 || cur_len >= g_osk.min_chars);
    if (g_osk.max_chars > 0) ImGui::TextDisabled("%d / %d", cur_len, g_osk.max_chars);

    ImGui::Spacing();
    // On-screen keyboard keys tailored to flags (for gamepad / mouse use alongside PC typing).
    static const char *const kDigits[4][3] = {{"1","2","3"}, {"4","5","6"}, {"7","8","9"}, {"0", nullptr, nullptr}};
    static const char *const kLower[4][10] = {
        {"1","2","3","4","5","6","7","8","9","0"},
        {"q","w","e","r","t","y","u","i","o","p"},
        {"a","s","d","f","g","h","j","k","l","-"},
        {"z","x","c","v","b","n","m","_",".",":"},
    };
    static const char *const kUpper[4][10] = {
        {"1","2","3","4","5","6","7","8","9","0"},
        {"Q","W","E","R","T","Y","U","I","O","P"},
        {"A","S","D","F","G","H","J","K","L","-"},
        {"Z","X","C","V","B","N","M","_",".",":"},
    };
    static const char *const kSyms[3][10] = {
        {"/","?","&","=","+","@","#","%","!","~"},
        {"(",")","[","]","{","}","<",">","*","$"},
        {",",";","'","\"","\\","|","^","`"," ", nullptr},
    };
    float kh = ImGui::GetFrameHeight() * 1.15f;
    if (g_osk.flags & MTF_INPUT_DIGITS) {
        float kw = 64.0f * scale;
        for (int r = 0; r < 4; r++) {
            for (int c = 0; c < 3 && kDigits[r][c]; c++) {
                if (c > 0) ImGui::SameLine();
                if (ImGui::Button(kDigits[r][c], ImVec2(kw, kh))) osk_append(g_osk, kDigits[r][c]);
            }
        }
    } else if (g_osk.symbols && !(g_osk.flags & (MTF_INPUT_NAME | MTF_INPUT_CODE))) {
        float kw = (mw - 80.0f * scale) / 10.0f;
        for (int r = 0; r < 3; r++) {
            for (int c = 0; c < 10 && kSyms[r][c]; c++) {
                if (c > 0) ImGui::SameLine(0, 4.0f * scale);
                const char *k = kSyms[r][c];
                if (ImGui::Button(strcmp(k, " ") ? k : "Space", ImVec2(kw, kh))) osk_append(g_osk, k);
            }
        }
    } else {
        const auto &grid = (g_osk.shift || (g_osk.flags & MTF_INPUT_CODE)) ? kUpper : kLower;
        float kw = (mw - 80.0f * scale) / 10.0f;
        for (int r = 0; r < 4; r++) {
            for (int c = 0; c < 10; c++) {
                const char *k = grid[r][c];
                if (!char_allowed_for_flags(k[0], g_osk.flags)) continue;
                if (c > 0) ImGui::SameLine(0, 4.0f * scale);
                if (ImGui::Button(k, ImVec2(kw, kh))) osk_append(g_osk, k);
            }
        }
    }

    ImGui::Spacing();
    if (!(g_osk.flags & (MTF_INPUT_DIGITS | MTF_INPUT_CODE))) {
        if (ImGui::Button(g_osk.shift ? "Shift [ON]" : "Shift")) g_osk.shift = !g_osk.shift;
        ImGui::SameLine();
    }
    if (!(g_osk.flags & (MTF_INPUT_DIGITS | MTF_INPUT_NAME | MTF_INPUT_CODE))) {
        if (ImGui::Button(g_osk.symbols ? "ABC" : "Symbols")) g_osk.symbols = !g_osk.symbols;
        ImGui::SameLine();
    }
    if (ImGui::Button("Backspace")) osk_backspace(g_osk);
    ImGui::SameLine();
    if (ImGui::Button("Clear")) g_osk.buf[0] = 0;
    ImGui::SameLine();
    if (ImGui::Button("Cancel")) {
        g_osk.open = false;
    }
    ImGui::SameLine();
    ImGui::BeginDisabled(!ok_ready);
    bool confirm = ImGui::Button("OK") || (enter && ok_ready);
    ImGui::EndDisabled();
    if (confirm && g_osk.target) {
        g_osk.target->pending.text_id = g_osk.id;
        g_osk.target->pending.text_val = g_osk.buf;
        g_osk.open = false;
    }
    if (ImGui::IsKeyPressed(ImGuiKey_Escape, false) || ImGui::IsKeyPressed(ImGuiKey_GamepadFaceRight, false)) {
        g_osk.open = false;
    }
    if (!g_osk.open) ImGui::CloseCurrentPopup();

    ImGui::EndPopup();
    ImGui::PopStyleColor();
}

// ---- Markdown document renderer (# headings, - / * bullets, **bold** stripped, [text](url) -> text (url))
std::string clean_md_inline(const std::string &in) {
    std::string out;
    out.reserve(in.size());
    for (size_t i = 0; i < in.size();) {
        if (i + 1 < in.size() && in[i] == '*' && in[i + 1] == '*') {
            i += 2;
            continue;
        }
        if (in[i] == '[') {
            size_t rb = in.find("](", i + 1);
            size_t rp = rb != std::string::npos ? in.find(')', rb + 2) : std::string::npos;
            if (rb != std::string::npos && rp != std::string::npos) {
                out.append(in, i + 1, rb - (i + 1));
                out.append(" (");
                out.append(in, rb + 2, rp - (rb + 2));
                out.push_back(')');
                i = rp + 1;
                continue;
            }
        }
        out.push_back(in[i++]);
    }
    return out;
}

void draw_document_md(const std::string &doc, float scale) {
    size_t pos = 0;
    std::string para;
    auto flush_para = [&]() {
        if (!para.empty()) {
            std::string c = clean_md_inline(para);
            ImGui::TextWrapped("%s", c.c_str());
            ImGui::Spacing();
            para.clear();
        }
    };
    while (pos <= doc.size()) {
        size_t nl = doc.find('\n', pos);
        std::string line = nl == std::string::npos ? doc.substr(pos) : doc.substr(pos, nl - pos);
        if (!line.empty() && line.back() == '\r') line.pop_back();
        if (line.empty()) {
            flush_para();
        } else if (line[0] == '#') {
            flush_para();
            size_t h = 0;
            while (h < line.size() && line[h] == '#') h++;
            while (h < line.size() && line[h] == ' ') h++;
            std::string c = clean_md_inline(line.substr(h));
            ImGui::TextColored(ImVec4(0.93f, 0.76f, 0.33f, 1.0f), "%s", c.c_str());
            ImGui::Separator();
        } else if ((line.size() >= 2 && (line[0] == '-' || line[0] == '*') && line[1] == ' ')) {
            flush_para();
            std::string c = clean_md_inline(line.substr(2));
            ImGui::Indent(14.0f * scale);
            ImGui::Bullet();
            ImGui::SameLine();
            ImGui::TextWrapped("%s", c.c_str());
            ImGui::Unindent(14.0f * scale);
        } else {
            if (!para.empty()) para.push_back(' ');
            para += line;
        }
        if (nl == std::string::npos) break;
        pos = nl + 1;
    }
    flush_para();
}

// ---- Surface rebuild and ImGui descriptor rendering
void rebuild_surface(Surface &s, float scale) {
    MtfUiBuildFn fn1 = nullptr, fn2 = nullptr;
    void *u1 = nullptr, *u2 = nullptr;
    Owner *owner = nullptr;
    {
        std::lock_guard<std::mutex> lk(g_mx);
        if (s.owner < 0 || s.owner >= MAX_OWNERS || !g_owners[s.owner].live || g_owners[s.owner].faulted) {
            s.descs.clear();
            return;
        }
        owner = &g_owners[s.owner];
        if (!s.page_id.empty()) {
            auto pit = owner->pages.find(s.page_id);
            if (pit != owner->pages.end()) {
                fn1 = pit->second.build;
                u1 = pit->second.user;
                if (pit->second.layout == MTF_UI_LAYOUT_SIDEBAR_CONTENT) {
                    // Pick selected nav item (honouring start_entry on first open, else first visible in order).
                    std::vector<NavReg> navs;
                    for (const auto &[k, nr] : owner->navs)
                        if (nr.page == s.page_id && !(nr.flags & MTF_UI_HIDDEN)) navs.push_back(nr);
                    std::stable_sort(navs.begin(), navs.end(), [](const NavReg &a, const NavReg &b) {
                        return a.order != b.order ? a.order < b.order : a.seq < b.seq;
                    });
                    bool found = false;
                    for (const auto &nr : navs) {
                        if (nr.id == s.selected_nav) {
                            fn2 = nr.build;
                            u2 = nr.user;
                            found = true;
                            break;
                        }
                    }
                    if (!found && !navs.empty()) {
                        if (!pit->second.start_entry.empty()) {
                            for (const auto &nr : navs) {
                                if (nr.id == pit->second.start_entry) {
                                    s.selected_nav = nr.id;
                                    fn2 = nr.build;
                                    u2 = nr.user;
                                    found = true;
                                    break;
                                }
                            }
                        }
                        if (!found) {
                            s.selected_nav = navs[0].id;
                            fn2 = navs[0].build;
                            u2 = navs[0].user;
                        }
                    }
                }
            }
        } else if (!s.tab_id.empty()) {
            auto tit = owner->tabs.find(s.tab_id);
            if (tit != owner->tabs.end()) {
                fn1 = tit->second.build;
                u1 = tit->second.user;
            }
        }
    }

    s.descs.clear();
    BuildState bs;
    bs.b = make_builder(owner, &s, scale);
    bs.owner = owner;
    bs.surf = &s;
    if (fn1) fn1(&bs.b, u1);
    if (fn2) fn2(&bs.b, u2);
    s.pending = {};
    s.first_build = false;
}

void draw_desc_range(Surface &s, int from, int to, float scale, const Desc **inline_ask, std::string &hovered_desc) {
    bool in_list = false;
    int list_items_seen = 0;
    std::string list_empty;

    for (int i = from; i < to; i++) {
        const Desc &d = s.descs[i];
        ImGui::PushID(i);
        if (d.disabled) ImGui::BeginDisabled();

        switch (d.kind) {
        case D_SECTION:
            ImGui::Spacing();
            ImGui::TextColored(ImVec4(0.93f, 0.76f, 0.33f, 1.0f), "%s", d.label.c_str());
            ImGui::Separator();
            break;

        case D_HEADING:
            ImGui::SetWindowFontScale(1.18f);
            ImGui::TextWrapped("%s", d.label.c_str());
            ImGui::SetWindowFontScale(1.0f);
            ImGui::Spacing();
            break;

        case D_TEXT:
            ImGui::PushStyleColor(ImGuiCol_Text, tone_color(d.tone));
            ImGui::TextWrapped("%s", d.text.c_str());
            ImGui::PopStyleColor();
            break;

        case D_BUSY:
            draw_spinner(10.0f * scale, scale);
            ImGui::SameLine();
            ImGui::AlignTextToFramePadding();
            ImGui::TextUnformatted(d.text.c_str());
            break;

        case D_SPACER:
            ImGui::Dummy(ImVec2(0.0f, d.f0 * scale * (720.0f / 1080.0f)));
            break;

        case D_IMAGE:
        case D_CANVAS: {
            float w = d.f0 > 0.0f ? d.f0 * scale * (720.0f / 1080.0f) : ImGui::GetContentRegionAvail().x;
            float h = d.f1 > 0.0f ? d.f1 * scale * (720.0f / 1080.0f) : 80.0f * scale;
            ImGui::Dummy(ImVec2(w, h));
            break;
        }

        case D_TOGGLE: {
            bool on = d.i_val != 0;
            float row_x = ImGui::GetCursorPosX();
            float avail_w = ImGui::GetContentRegionAvail().x;
            float btn_w = fminf(120.0f * scale, fmaxf(84.0f * scale, avail_w * 0.25f));
            float gap = 12.0f * scale;
            float label_w = fmaxf(80.0f * scale, avail_w - btn_w - gap);
            ImGui::BeginGroup();
            ImGui::AlignTextToFramePadding();
            ImGui::PushTextWrapPos(row_x + label_w);
            ImGui::TextUnformatted(d.label.c_str());
            ImGui::PopTextWrapPos();
            ImGui::EndGroup();
            if ((ImGui::IsItemHovered() || ImGui::IsItemFocused()) && !d.desc.empty()) hovered_desc = d.desc;
            ImGui::SameLine();
            ImGui::SetCursorPosX(row_x + avail_w - btn_w);
            if (on) {
                ImGui::PushStyleColor(ImGuiCol_Button, ImVec4(0.18f, 0.46f, 0.30f, 1.0f));
                ImGui::PushStyleColor(ImGuiCol_ButtonHovered, ImVec4(0.24f, 0.58f, 0.38f, 1.0f));
            }
            if (ImGui::Button(on ? menu_text(UI_MENU_ON) : menu_text(UI_MENU_OFF), ImVec2(btn_w, 0))) {
                s.pending.toggle_id = d.id;
                s.pending.toggle_val = on ? 0 : 1;
            }
            if (on) ImGui::PopStyleColor(2);
            if ((ImGui::IsItemHovered() || ImGui::IsItemFocused()) && !d.desc.empty()) hovered_desc = d.desc;
            break;
        }

        case D_CHOICE: {
            float row_x = ImGui::GetCursorPosX();
            float avail_w = ImGui::GetContentRegionAvail().x;
            const char *cur = (d.i_val >= 0 && d.i_val < (int)d.items.size()) ? d.items[d.i_val].c_str() : "-";
            float aw = ImGui::CalcTextSize("<").x + ImGui::GetStyle().FramePadding.x * 2.0f;
            float bw = fminf(220.0f * scale, fmaxf(120.0f * scale, avail_w * 0.38f));
            float ctrl_w = bw + aw * 2.0f + 8.0f * scale;
            float label_w = fmaxf(80.0f * scale, avail_w - ctrl_w - 12.0f * scale);
            ImGui::BeginGroup();
            ImGui::AlignTextToFramePadding();
            ImGui::PushTextWrapPos(row_x + label_w);
            ImGui::TextUnformatted(d.label.c_str());
            ImGui::PopTextWrapPos();
            ImGui::EndGroup();
            if ((ImGui::IsItemHovered() || ImGui::IsItemFocused()) && !d.desc.empty()) hovered_desc = d.desc;
            ImGui::SameLine();
            ImGui::SetCursorPosX(row_x + avail_w - ctrl_w);
            if (ImGui::Button("<")) {
                s.pending.choice_id = d.id;
                s.pending.choice_val = (d.i_val - 1 + (int)d.items.size()) % (int)d.items.size();
            }
            ImGui::SameLine(0, 4.0f * scale);
            if (ImGui::Button(cur, ImVec2(bw, 0))) {
                s.pending.choice_id = d.id;
                s.pending.choice_val = (d.i_val + 1) % (int)d.items.size();
            }
            if ((ImGui::IsItemHovered() || ImGui::IsItemFocused()) && !d.desc.empty()) hovered_desc = d.desc;
            ImGui::SameLine(0, 4.0f * scale);
            if (ImGui::Button(">")) {
                s.pending.choice_id = d.id;
                s.pending.choice_val = (d.i_val + 1) % (int)d.items.size();
            }
            break;
        }

        case D_RANGE: {
            float row_x = ImGui::GetCursorPosX();
            float avail_w = ImGui::GetContentRegionAvail().x;
            float ctrl_w = fminf(230.0f * scale, fmaxf(130.0f * scale, avail_w * 0.40f));
            float label_w = fmaxf(80.0f * scale, avail_w - ctrl_w - 12.0f * scale);
            ImGui::BeginGroup();
            ImGui::AlignTextToFramePadding();
            ImGui::PushTextWrapPos(row_x + label_w);
            ImGui::TextUnformatted(d.label.c_str());
            ImGui::PopTextWrapPos();
            ImGui::EndGroup();
            if ((ImGui::IsItemHovered() || ImGui::IsItemFocused()) && !d.desc.empty()) hovered_desc = d.desc;
            float v = (float)d.d_val;
            char val_str[64];
            snprintf(val_str, sizeof val_str, d.hint.c_str(), d.d_val);
            ImGui::SameLine();
            ImGui::SetCursorPosX(row_x + avail_w - ctrl_w);
            ImGui::SetNextItemWidth(ctrl_w);
            if (ImGui::SliderFloat("##rng", &v, (float)d.d_lo, (float)d.d_hi, val_str)) {
                double snapped = d.d_lo + round(((double)v - d.d_lo) / d.d_step) * d.d_step;
                s.pending.range_id = d.id;
                s.pending.range_val = snapped;
            }
            if ((ImGui::IsItemHovered() || ImGui::IsItemFocused()) && !d.desc.empty()) hovered_desc = d.desc;
            break;
        }

        case D_TEXT_ROW: {
            float row_x = ImGui::GetCursorPosX();
            float avail_w = ImGui::GetContentRegionAvail().x;
            std::string shown;
            if (d.text.empty()) {
                shown = d.hint.empty() ? "(empty)" : d.hint;
            } else if (d.flags & MTF_INPUT_PASSWORD) {
                shown.assign(d.text.size(), '*');
            } else {
                shown = d.text;
            }
            float bw = fminf(fmaxf(220.0f * scale, avail_w * 0.48f), fmaxf(140.0f * scale, avail_w - 140.0f * scale));
            float label_w = fmaxf(80.0f * scale, avail_w - bw - 12.0f * scale);
            ImGui::BeginGroup();
            ImGui::AlignTextToFramePadding();
            ImGui::PushTextWrapPos(row_x + label_w);
            ImGui::TextUnformatted(d.label.c_str());
            ImGui::PopTextWrapPos();
            ImGui::EndGroup();
            if ((ImGui::IsItemHovered() || ImGui::IsItemFocused()) && !d.desc.empty()) hovered_desc = d.desc;
            ImGui::SameLine();
            ImGui::SetCursorPosX(row_x + avail_w - bw);
            if (d.text.empty()) ImGui::PushStyleColor(ImGuiCol_Text, ImVec4(0.62f, 0.64f, 0.58f, 1.0f));
            if (ImGui::Button(shown.c_str(), ImVec2(bw, 0))) osk_open_for(&s, d);
            if (d.text.empty()) ImGui::PopStyleColor();
            break;
        }

        case D_ACTION: {
            float avail = ImGui::GetContentRegionAvail().x;
            std::string lbl = d.detail.empty() ? d.label : (d.label + "   —   " + d.detail);
            if (ImGui::Button(lbl.c_str(), ImVec2(avail, 0))) s.pending.activated_id = d.id;
            if ((ImGui::IsItemHovered() || ImGui::IsItemFocused()) && !d.desc.empty()) hovered_desc = d.desc;
            break;
        }

        case D_BUTTON: {
            int pops = 0;
            if (d.style == MTF_UI_BUTTON_PRIMARY) {
                ImGui::PushStyleColor(ImGuiCol_Button, ImVec4(0.18f, 0.46f, 0.30f, 1.0f));
                ImGui::PushStyleColor(ImGuiCol_ButtonHovered, ImVec4(0.24f, 0.58f, 0.38f, 1.0f));
                pops = 2;
            } else if (d.style == MTF_UI_BUTTON_DANGER) {
                ImGui::PushStyleColor(ImGuiCol_Button, ImVec4(0.55f, 0.16f, 0.16f, 1.0f));
                ImGui::PushStyleColor(ImGuiCol_ButtonHovered, ImVec4(0.70f, 0.22f, 0.22f, 1.0f));
                pops = 2;
            }
            if (ImGui::Button(d.label.c_str())) s.pending.activated_id = d.id;
            if (pops) ImGui::PopStyleColor(pops);
            break;
        }

        case D_CARD: {
            ImVec4 border = tone_color(d.tone);
            ImGui::PushStyleColor(ImGuiCol_ChildBg, ImVec4(0.10f, 0.16f, 0.13f, 0.90f));
            ImGui::PushStyleColor(ImGuiCol_Border, border);
            ImGui::PushStyleVar(ImGuiStyleVar_ChildBorderSize, 1.5f);
            ImGui::BeginChild("##card", ImVec2(0, 0), ImGuiChildFlags_Borders | ImGuiChildFlags_AutoResizeY);
            if (d.icon.kind == MTF_UI_ICON_AVATAR) {
                draw_avatar_disc(d.icon, 32.0f * scale);
                ImGui::SameLine();
            }
            ImGui::BeginGroup();
            ImGui::TextColored(border, "%s", d.label.c_str());
            if (!d.text.empty()) ImGui::TextWrapped("%s", d.text.c_str());
            ImGui::EndGroup();
            if (ImGui::IsWindowHovered() && ImGui::IsMouseClicked(ImGuiMouseButton_Left))
                s.pending.activated_id = d.id;
            ImGui::EndChild();
            ImGui::PopStyleVar();
            ImGui::PopStyleColor(2);
            break;
        }

        case D_LIST_BEGIN:
            in_list = true;
            list_items_seen = 0;
            list_empty = d.text;
            break;

        case D_LIST_ITEM: {
            list_items_seen++;
            bool item_dis = (d.flags & MTF_UI_DISABLED) != 0;
            if (item_dis) ImGui::BeginDisabled();
            ImGui::PushStyleColor(ImGuiCol_ChildBg, ImVec4(0.09f, 0.14f, 0.11f, 0.70f));
            ImGui::BeginChild("##li", ImVec2(0, 0), ImGuiChildFlags_Borders | ImGuiChildFlags_AutoResizeY);
            if (d.flags & MTF_UI_BUSY) {
                draw_spinner(10.0f * scale, scale);
                ImGui::SameLine();
            } else if (d.icon.kind == MTF_UI_ICON_AVATAR) {
                draw_avatar_disc(d.icon, 30.0f * scale);
                ImGui::SameLine();
            }
            ImGui::BeginGroup();
            if (ImGui::Selectable(d.label.c_str(), false, ImGuiSelectableFlags_AllowOverlap, ImVec2(0, 0))) {
                s.pending.list_id = d.id;
                s.pending.list_res = 1;
            }
            if (d.badge > 0) {
                ImGui::SameLine();
                ImGui::TextColored(ImVec4(0.93f, 0.76f, 0.33f, 1.0f), "(%d)", d.badge);
            } else if (d.badge == MTF_UI_BADGE_DOT) {
                ImGui::SameLine();
                ImGui::TextColored(ImVec4(0.93f, 0.76f, 0.33f, 1.0f), "*");
            }
            if (!d.detail.empty()) {
                ImGui::SameLine();
                ImGui::TextColored(tone_color(d.tone), "  %s", d.detail.c_str());
            }
            if (!d.subtitle.empty()) ImGui::TextDisabled("%s", d.subtitle.c_str());
            if (!d.items.empty()) {
                for (size_t ai = 0; ai < d.items.size(); ai++) {
                    if (ai > 0) ImGui::SameLine();
                    ImGui::PushID((int)ai);
                    if (ImGui::SmallButton(d.items[ai].c_str())) {
                        s.pending.list_id = d.id;
                        s.pending.list_res = 2 + (int)ai;
                    }
                    ImGui::PopID();
                }
            }
            ImGui::EndGroup();
            ImGui::EndChild();
            ImGui::PopStyleColor();
            if (item_dis) ImGui::EndDisabled();
            break;
        }

        case D_LIST_END:
            if (in_list && list_items_seen == 0 && !list_empty.empty())
                ImGui::TextDisabled("%s", list_empty.c_str());
            in_list = false;
            break;

        case D_PROGRESS: {
            ImGui::AlignTextToFramePadding();
            ImGui::TextUnformatted(d.label.c_str());
            ImGui::SameLine();
            if (d.f0 < 0.0f || std::isnan(d.f0)) {
                draw_spinner(9.0f * scale, scale);
                if (!d.text.empty()) {
                    ImGui::SameLine();
                    ImGui::TextUnformatted(d.text.c_str());
                }
            } else {
                float frac = d.f0 > 1.0f ? 1.0f : d.f0;
                char pct[64];
                const char *ov = d.i_val ? (d.text.empty() ? "" : d.text.c_str())
                                         : (snprintf(pct, sizeof pct, "%.0f %%", frac * 100.0f), pct);
                ImGui::PushStyleColor(ImGuiCol_PlotHistogram, tone_color(d.tone));
                ImGui::ProgressBar(frac, ImVec2(-FLT_MIN, 0.0f), ov);
                ImGui::PopStyleColor();
            }
            break;
        }

        case D_ASK:
            if (inline_ask && !*inline_ask) *inline_ask = &d;
            break;

        case D_DOCUMENT: {
            std::string doc;
            {
                std::lock_guard<std::mutex> lk(g_mx);
                if (s.owner >= 0 && s.owner < MAX_OWNERS) {
                    auto it = g_owners[s.owner].docs.find(d.id);
                    if (it != g_owners[s.owner].docs.end()) doc = it->second;
                }
            }
            if (!doc.empty()) {
                float avail_h = ImGui::GetContentRegionAvail().y;
                float doc_h = fmaxf(180.0f * scale, fminf(avail_h - 130.0f * scale, 360.0f * scale));
                ImGui::BeginChild("##doc_view", ImVec2(0.0f, doc_h), ImGuiChildFlags_Borders);
                draw_document_md(doc, scale);
                ImGui::EndChild();
            }
            break;
        }

        case D_COLUMN:
        case D_COLUMNS_END:
            break;
        }

        if (d.disabled) ImGui::EndDisabled();
        ImGui::PopID();
    }
}

void draw_surface_content(Surface &s, float scale, bool allow_sidebar) {
    rebuild_surface(s, scale);

    bool is_sidebar = false;
    std::vector<NavReg> navs;
    Owner *owner = nullptr;
    if (allow_sidebar && !s.page_id.empty() && s.owner >= 0 && s.owner < MAX_OWNERS) {
        std::lock_guard<std::mutex> lk(g_mx);
        owner = &g_owners[s.owner];
        auto pit = owner->pages.find(s.page_id);
        if (pit != owner->pages.end() && pit->second.layout == MTF_UI_LAYOUT_SIDEBAR_CONTENT) {
            is_sidebar = true;
            for (const auto &[k, nr] : owner->navs)
                if (nr.page == s.page_id && !(nr.flags & MTF_UI_HIDDEN)) navs.push_back(nr);
            std::stable_sort(navs.begin(), navs.end(), [](const NavReg &a, const NavReg &b) {
                return a.order != b.order ? a.order < b.order : a.seq < b.seq;
            });
        }
    }

    auto draw_body = [&]() {
        const Desc *inline_ask = nullptr;
        std::string hovered_desc;
        float avail_w = ImGui::GetContentRegionAvail().x;
        bool side_by_side = avail_w >= 720.0f * scale;
        int n = (int)s.descs.size();
        for (int i = 0; i < n;) {
            if (s.descs[i].kind != D_COLUMN) {
                int j = i + 1;
                while (j < n && s.descs[j].kind != D_COLUMN) j++;
                draw_desc_range(s, i, j, scale, &inline_ask, hovered_desc);
                i = j;
                continue;
            }
            std::vector<int> starts;
            int j = i;
            for (; j < n && s.descs[j].kind != D_COLUMNS_END; j++)
                if (s.descs[j].kind == D_COLUMN) starts.push_back(j);
            int end_grp = j;
            if (side_by_side && starts.size() > 1 &&
                ImGui::BeginTable("##cols", (int)starts.size(), ImGuiTableFlags_SizingStretchProp)) {
                for (size_t c = 0; c < starts.size(); c++) {
                    char cid[16];
                    snprintf(cid, sizeof cid, "##c%zu", c);
                    ImGui::TableSetupColumn(cid, ImGuiTableColumnFlags_WidthStretch, s.descs[starts[c]].f0);
                }
                ImGui::TableNextRow();
                for (size_t c = 0; c < starts.size(); c++) {
                    ImGui::TableNextColumn();
                    int a = starts[c] + 1;
                    int b = (c + 1 < starts.size()) ? starts[c + 1] : end_grp;
                    draw_desc_range(s, a, b, scale, &inline_ask, hovered_desc);
                }
                ImGui::EndTable();
            } else {
                for (size_t c = 0; c < starts.size(); c++) {
                    int a = starts[c] + 1;
                    int b = (c + 1 < starts.size()) ? starts[c + 1] : end_grp;
                    draw_desc_range(s, a, b, scale, &inline_ask, hovered_desc);
                }
            }
            i = (end_grp < n) ? end_grp + 1 : n;
        }

        if (!hovered_desc.empty()) {
            ImGui::Spacing();
            ImGui::Separator();
            ImGui::TextDisabled("%s", hovered_desc.c_str());
        }

        if (inline_ask) {
            ImGui::OpenPopup("##inline_ask");
            ImGui::SetNextWindowPos(ImGui::GetMainViewport()->GetCenter(), ImGuiCond_Always, ImVec2(0.5f, 0.5f));
            if (ImGui::BeginPopupModal("##inline_ask", nullptr, ImGuiWindowFlags_NoDecoration | ImGuiWindowFlags_AlwaysAutoResize)) {
                g_inline_ask_open = true;
                ImGui::PushTextWrapPos(520.0f * scale);
                ImGui::TextColored(ImVec4(0.93f, 0.76f, 0.33f, 1.0f), "%s", inline_ask->label.c_str());
                ImGui::Spacing();
                ImGui::TextWrapped("%s", inline_ask->text.c_str());
                ImGui::PopTextWrapPos();
                ImGui::Spacing();
                for (size_t ai = 0; ai < inline_ask->items.size(); ai++) {
                    if (ai > 0) ImGui::SameLine();
                    if (ImGui::Button(inline_ask->items[ai].c_str())) {
                        s.pending.ask_id = inline_ask->id;
                        s.pending.ask_res = 1 + (int)ai;
                        ImGui::CloseCurrentPopup();
                    }
                }
                ImGui::SameLine();
                if (ImGui::Button(menu_text(UI_MENU_RESET_NO)) ||
                    ImGui::IsKeyPressed(ImGuiKey_Escape, false) ||
                    ImGui::IsKeyPressed(ImGuiKey_GamepadFaceRight, false)) {
                    s.pending.ask_id = inline_ask->id;
                    s.pending.ask_res = -1;
                    ImGui::CloseCurrentPopup();
                }
                ImGui::EndPopup();
            }
        }
    };

    if (is_sidebar && !navs.empty()) {
        float side_w = fminf(240.0f * scale, ImGui::GetContentRegionAvail().x * 0.28f);
        ImGui::BeginChild("##nav_side", ImVec2(side_w, 0), ImGuiChildFlags_Borders);
        for (const auto &nr : navs) {
            bool sel = (nr.id == s.selected_nav);
            const char *lbl = resolve_owner_text(owner, nr.label_key, nr.label);
            char full[192];
            if (nr.badge > 0) snprintf(full, sizeof full, "%s (%d)###nav_%s", lbl, nr.badge, nr.id.c_str());
            else if (nr.badge == MTF_UI_BADGE_DOT) snprintf(full, sizeof full, "%s *###nav_%s", lbl, nr.id.c_str());
            else snprintf(full, sizeof full, "%s###nav_%s", lbl, nr.id.c_str());
            bool dis = (nr.flags & MTF_UI_DISABLED) != 0;
            if (dis) ImGui::BeginDisabled();
            if (ImGui::Selectable(full, sel) && !sel) {
                s.selected_nav = nr.id;
                s.first_build = true;
            }
            if (dis) ImGui::EndDisabled();
        }
        ImGui::EndChild();
        ImGui::SameLine();
        ImGui::BeginChild("##nav_body", ImVec2(0, 0), false);
        draw_body();
        ImGui::EndChild();
    } else {
        draw_body();
    }
}

void process_open_requests(bool menu_open) {
    std::deque<OpenReq> reqs;
    {
        std::lock_guard<std::mutex> lk(g_mx);
        reqs.swap(g_open_reqs);
    }
    for (const auto &req : reqs) {
        if (req.close_req) {
            if (req.as_popup) {
                g_popup.reset();
                g_popup_standalone = false;
            } else if (g_drawer) {
                g_drawer.reset();
            } else if (!g_mods_stack.empty()) {
                g_mods_stack.pop_back();
            }
            continue;
        }
        if (req.page_id.rfind("core:", 0) == 0) {
            g_drawer.reset();
            g_popup.reset();
            g_popup_standalone = false;
            if (g_core_opener) g_core_opener(req.page_id.c_str());
            continue;
        }
        uint32_t present = MTF_UI_PRESENT_PAGE;
        bool exists = false;
        {
            std::lock_guard<std::mutex> lk(g_mx);
            if (req.owner >= 0 && req.owner < MAX_OWNERS) {
                auto pit = g_owners[req.owner].pages.find(req.page_id);
                if (pit != g_owners[req.owner].pages.end()) {
                    exists = true;
                    present = pit->second.present;
                }
            }
        }
        if (!exists) continue;
        Surface s;
        s.owner = req.owner;
        s.page_id = req.page_id;
        s.selected_nav = req.entry_id;
        s.present = req.as_popup ? MTF_UI_PRESENT_POPUP : present;
        if (req.as_popup || present == MTF_UI_PRESENT_POPUP) {
            g_popup = std::make_unique<Surface>(std::move(s));
            g_popup_standalone = !menu_open;
        } else if (present == MTF_UI_PRESENT_DRAWER) {
            g_drawer = std::make_unique<Surface>(std::move(s));
        } else {
            g_drawer.reset();
            g_popup.reset();
            g_popup_standalone = false;
            if (!g_mods_stack.empty() && g_mods_stack.back().owner == s.owner &&
                g_mods_stack.back().page_id == s.page_id) {
                g_mods_stack.back().selected_nav = s.selected_nav;
                g_mods_stack.back().first_build = true;
            } else {
                g_mods_stack.push_back(std::move(s));
            }
            if (g_core_opener) g_core_opener("core:mods");
        }
    }
}

// ---- PluginUiHooks implementation
void hook_game_start(const char *profile_dir) {
    std::lock_guard<std::mutex> lk(g_mx);
    g_profile_dir = profile_dir ? profile_dir : "";
}

void init_owner_locked(Owner &o, int slot, const char *mod_name, const char *mod_dir, const char *file) {
    o.slot = slot;
    o.used = true;
    o.live = true;
    o.faulted = false;
    o.mod_name = mod_name ? mod_name : "";
    o.mod_dir = mod_dir ? mod_dir : "";
    o.file = file ? file : "";
    mod_text_open(&o.text, o.mod_name.c_str(), o.mod_dir.c_str());

    MtfUiApi &a = o.api;
    memset(&a, 0, sizeof a);
    a.size = sizeof(MtfUiApi);
    a.version = MTF_UI_VERSION;
    a.host = MTF_UI_HOST_GAME;
    a.ctx = &o;
    a.port_version = rt_port_version;
    a.mod_dir = o.mod_dir.c_str();
    a.mod_name = o.mod_name.c_str();
    a.language = menu_lang();
    a.profile_name = fs_save_profile_current();
    a.log = api_log;
    a.setting_get = api_setting_get;
    a.setting_set = api_setting_set;
    a.i18n = api_i18n;
    a.page = api_page;
    a.nav_item = api_nav_item;
    a.tab = api_tab;
    a.home_item = api_home_item;
    a.toast = api_toast;
    a.remove = api_remove;
    a.invalidate = api_invalidate;
    a.open = api_open;
    a.texture_create = api_texture_create;
    a.texture_update = api_texture_update;
    a.texture_destroy = api_texture_destroy;
    a.on_fault = api_on_fault;
    a.on_close = api_on_close;
    a.data_dir = api_data_dir;
    a.open_url = api_open_url;
    a.clipboard_set = api_clipboard_set;
    a.ask = api_ask;
    a.welcome = api_welcome;
    a.document_set = api_document_set;
    a.text = api_text;
    a.format = api_format;
    a.popup = api_popup;
    a.open_entry = api_open_entry;
}

const void *hook_get_api(int slot, const char *mod_name, const char *mod_dir, const char *file,
                         const char *ext_name, uint32_t version) {
    if (!ext_name || strcmp(ext_name, MTF_UI_EXT_NAME) != 0 || version != MTF_UI_VERSION) return nullptr;
    if (slot < 0 || slot >= MAX_OWNERS) return nullptr;
    std::lock_guard<std::mutex> lk(g_mx);
    Owner &o = g_owners[slot];
    if (!o.used) init_owner_locked(o, slot, mod_name, mod_dir, file);
    return o.live && !o.faulted ? &o.api : nullptr;
}

void hook_game_init(int slot, void *lib, const char *mod_name, const char *mod_dir, const char *file) {
    if (!lib || slot < 0 || slot >= MAX_OWNERS) return;
    MtfUiInit ui_init = (MtfUiInit)plat_lib_sym(lib, "mtf_ui_init");
    if (!ui_init) return;
    const MtfUiApi *api = (const MtfUiApi *)hook_get_api(slot, mod_name, mod_dir, file, MTF_UI_EXT_NAME, MTF_UI_VERSION);
    if (!api) return;
    const char *msg = nullptr;
    int r = ui_init(api, MTF_UI_VERSION, &msg);
    if (r) {
        rt_log("plugin: %s: mtf_ui_init declined (code %d): %s", mod_name, r, msg ? msg : "declined");
        std::lock_guard<std::mutex> lk(g_mx);
        Owner &o = g_owners[slot];
        o.live = false;
        o.pages.clear();
        o.navs.clear();
        o.tabs.clear();
        o.homes.clear();
        o.welcomes.clear();
        o.docs.clear();
    }
}

void hook_drop(int slot) {
    if (slot < 0 || slot >= MAX_OWNERS) return;
    std::lock_guard<std::mutex> lk(g_mx);
    Owner &o = g_owners[slot];
    o.live = false;
    o.used = false;
    o.pages.clear();
    o.navs.clear();
    o.tabs.clear();
    o.homes.clear();
    o.welcomes.clear();
    o.docs.clear();
    o.textures.clear();
    mod_text_close(&o.text);
}

void hook_host_end(void) {
    std::vector<std::pair<void (*)(void *), void *>> cbs;
    {
        std::lock_guard<std::mutex> lk(g_mx);
        for (int i = 0; i < MAX_OWNERS; i++) {
            Owner &o = g_owners[i];
            if (o.used && o.live && o.on_close_cb) {
                cbs.push_back({o.on_close_cb, o.on_close_user});
                o.on_close_cb = nullptr;
                o.on_close_user = nullptr;
            }
            o.live = false;
            mod_text_close(&o.text);
        }
        g_toasts.clear();
        g_asks.clear();
    }
    for (auto &[cb, u] : cbs) cb(u);
}

struct SortedTab {
    int owner;
    TabReg reg;
};

std::vector<SortedTab> sorted_tabs() {
    std::vector<SortedTab> out;
    std::lock_guard<std::mutex> lk(g_mx);
    for (int i = 0; i < MAX_OWNERS; i++) {
        Owner &o = g_owners[i];
        if (!o.used || !o.live || o.faulted) continue;
        for (const auto &[id, tr] : o.tabs) {
            if (tr.flags & MTF_UI_HIDDEN) continue;
            out.push_back({i, tr});
        }
    }
    std::stable_sort(out.begin(), out.end(), [](const SortedTab &a, const SortedTab &b) {
        return a.reg.order != b.reg.order ? a.reg.order < b.reg.order : a.reg.seq < b.reg.seq;
    });
    return out;
}

__attribute__((constructor)) void register_ui_hooks_auto() {
    static const PluginUiHooks hooks = {
        .game_start = hook_game_start,
        .get_api = hook_get_api,
        .game_init = hook_game_init,
        .drop = hook_drop,
        .host_end = hook_host_end,
    };
    plugins_set_ui_hooks(&hooks);
}

}  // namespace

extern "C" {

void ui_mods_set_core_opener(void (*fn)(const char *core_page)) { g_core_opener = fn; }

int ui_mods_osk_open(void) { return g_osk.open ? 1 : 0; }

int ui_mods_takes_input(void) {
    if (g_popup && g_popup_standalone) return 1;
    std::lock_guard<std::mutex> lk(g_mx);
    if (!g_asks.empty() && (g_asks.front().flags & MTF_UI_ASK_SHOW_NOW)) return 1;
    for (const auto &r : g_open_reqs)
        if (r.as_popup && !r.close_req) return 1;
    return 0;
}

int ui_mods_overlay_active(void) {
    if (plugins_active_notice(nullptr, 0, nullptr, nullptr)) return 1;
    if (g_popup || g_drawer || g_osk.open) return 1;
    std::lock_guard<std::mutex> lk(g_mx);
    if (!g_toasts.empty() || !g_open_reqs.empty()) return 1;
    if (!g_asks.empty() && (g_asks.front().flags & MTF_UI_ASK_SHOW_NOW)) return 1;
    return 0;
}

int ui_mods_extra_tab_count(void) { return (int)sorted_tabs().size(); }

const char *ui_mods_extra_tab_label(int idx, char *buf, size_t cap) {
    auto tabs = sorted_tabs();
    if (idx < 0 || idx >= (int)tabs.size() || !buf || !cap) return "";
    const auto &st = tabs[(size_t)idx];
    const char *title = resolve_owner_text(&g_owners[st.owner], st.reg.title_key, st.reg.title);
    if (st.reg.badge > 0)
        snprintf(buf, cap, "  %s (%d)  ###plugtab_%d_%s", title, st.reg.badge, st.owner, st.reg.id.c_str());
    else if (st.reg.badge == MTF_UI_BADGE_DOT)
        snprintf(buf, cap, "  %s *  ###plugtab_%d_%s", title, st.owner, st.reg.id.c_str());
    else
        snprintf(buf, cap, "  %s  ###plugtab_%d_%s", title, st.owner, st.reg.id.c_str());
    return buf;
}

void ui_mods_draw_extra_tab(int idx, float scale) {
    auto tabs = sorted_tabs();
    if (idx < 0 || idx >= (int)tabs.size()) return;
    const auto &st = tabs[(size_t)idx];
    std::string key = std::to_string(st.owner) + ":" + st.reg.id;
    auto &stack = g_tab_stacks[key];
    if (stack.empty()) {
        Surface root;
        root.owner = st.owner;
        root.page_id = st.reg.page;
        root.tab_id = st.reg.id;
        stack.push_back(std::move(root));
    }
    ImGui::BeginChild("##plug_tab_body", ImVec2(0, -(ImGui::GetFrameHeight() + ImGui::GetStyle().ItemSpacing.y * 2)), false);
    if (stack.size() > 1) {
        if (ImGui::Button("< Back")) stack.pop_back();
        ImGui::SameLine();
        std::string title;
        {
            std::lock_guard<std::mutex> lk(g_mx);
            auto &o = g_owners[stack.back().owner];
            auto pit = o.pages.find(stack.back().page_id);
            if (pit != o.pages.end()) title = resolve_owner_text(&o, pit->second.title_key, pit->second.title);
        }
        ImGui::TextColored(ImVec4(0.93f, 0.76f, 0.33f, 1.0f), "%s", title.c_str());
        ImGui::Separator();
    }
    if (!stack.empty()) draw_surface_content(stack.back(), scale, true);
    ImGui::EndChild();
}

void ui_mods_draw_tab_mods(float scale) {
    ImGui::BeginChild("##mods_tab_body", ImVec2(0, -(ImGui::GetFrameHeight() + ImGui::GetStyle().ItemSpacing.y * 2)), false);
    if (!g_mods_stack.empty()) {
        if (ImGui::Button("< Back")) {
            g_mods_stack.pop_back();
        } else {
            Surface &top = g_mods_stack.back();
            std::string title;
            {
                std::lock_guard<std::mutex> lk(g_mx);
                if (top.owner >= 0 && top.owner < MAX_OWNERS) {
                    auto &o = g_owners[top.owner];
                    auto pit = o.pages.find(top.page_id);
                    if (pit != o.pages.end()) title = resolve_owner_text(&o, pit->second.title_key, pit->second.title);
                }
            }
            if (!title.empty()) {
                ImGui::SameLine();
                ImGui::TextColored(ImVec4(0.93f, 0.76f, 0.33f, 1.0f), "%s", title.c_str());
            }
            ImGui::Separator();
            draw_surface_content(top, scale, true);
        }
        ImGui::EndChild();
        return;
    }

    int count = plugins_record_count();
    if (count == 0) {
        ImGui::TextDisabled("No native mods are enabled.");
        ImGui::Spacing();
        ImGui::TextWrapped("Place mods in <game>/mods/<mod>/plugin/ and enable them in mtf.ini (MODS = <mod>), "
                           "MTF_MODS, or --mod <mod>.");
        ImGui::EndChild();
        return;
    }

    for (int i = 0; i < count; i++) {
        PluginRecord rec{};
        if (!plugins_record_get(i, &rec)) continue;
        ImGui::PushID(i);
        int opt_owner = -1;
        {
            std::lock_guard<std::mutex> lk(g_mx);
            for (int k = 0; k < MAX_OWNERS; k++) {
                if (g_owners[k].used && g_owners[k].live && !g_owners[k].faulted &&
                    g_owners[k].mod_name == rec.mod_name && g_owners[k].pages.count("options")) {
                    opt_owner = k;
                    break;
                }
            }
        }
        ImGui::PushStyleColor(ImGuiCol_ChildBg, ImVec4(0.09f, 0.14f, 0.11f, 0.75f));
        ImGui::BeginChild("##modrow", ImVec2(0, 0), ImGuiChildFlags_Borders | ImGuiChildFlags_AutoResizeY);
        float row_x = ImGui::GetCursorPosX();
        float avail_w = ImGui::GetContentRegionAvail().x;
        ImGui::TextColored(ImVec4(0.93f, 0.76f, 0.33f, 1.0f), "%s", rec.mod_name);
        ImGui::SameLine();
        if (rec.active) ImGui::TextColored(ImVec4(0.35f, 0.88f, 0.48f, 1.0f), "[Loaded]");
        else ImGui::TextColored(ImVec4(0.95f, 0.40f, 0.35f, 1.0f), "[Not loaded]");
        if (opt_owner >= 0) {
            float btn_w = 120.0f * scale;
            ImGui::SameLine();
            ImGui::SetCursorPosX(row_x + avail_w - btn_w);
            if (ImGui::Button("Options", ImVec2(btn_w, 0))) {
                Surface s;
                s.owner = opt_owner;
                s.page_id = "options";
                g_mods_stack.push_back(std::move(s));
            }
        }
        ImGui::TextDisabled("%s (%s)", rec.mod_dir, rec.file);
        if (!rec.active && rec.reason && *rec.reason)
            ImGui::TextColored(ImVec4(0.95f, 0.45f, 0.35f, 1.0f), "%s", rec.reason);
        ImGui::EndChild();
        ImGui::PopStyleColor();
        ImGui::PopID();
    }
    ImGui::EndChild();
}

void ui_mods_draw_overlays(uint32_t w, uint32_t h, float scale, int menu_open, int *modal_out) {
    if (g_inline_ask_open && modal_out) *modal_out = 1;
    g_inline_ask_open = false;
    process_open_requests(menu_open != 0);

    // 1. Generic plugin notice banner (top center, smooth fade)
    char notice[512];
    double elapsed = 0.0, total = 0.0;
    if (plugins_active_notice(notice, sizeof notice, &elapsed, &total)) {
        float k = 1.0f;
        if (elapsed < 0.25) k = (float)(elapsed / 0.25);
        else if (elapsed > total - 0.35) k = fmaxf(0.0f, (float)((total - elapsed) / 0.35));
        float y = (16.0f + (1.0f - k) * -32.0f) * scale;
        ImGui::SetNextWindowPos(ImVec2((float)w * 0.5f, y), ImGuiCond_Always, ImVec2(0.5f, 0.0f));
        ImGui::SetNextWindowBgAlpha(0.90f * k);
        ImGui::PushStyleVar(ImGuiStyleVar_Alpha, k);
        ImGui::PushStyleColor(ImGuiCol_Border, ImVec4(0.93f, 0.76f, 0.33f, 0.90f * k));
        ImGui::Begin("##plugin_notice", nullptr, ImGuiWindowFlags_NoDecoration | ImGuiWindowFlags_AlwaysAutoResize |
                                                 ImGuiWindowFlags_NoInputs | ImGuiWindowFlags_NoNav |
                                                 ImGuiWindowFlags_NoFocusOnAppearing | ImGuiWindowFlags_NoSavedSettings);
        ImGui::BringWindowToDisplayFront(ImGui::GetCurrentWindow());
        ImGui::TextColored(ImVec4(0.96f, 0.94f, 0.88f, 1.0f), "%s", notice);
        ImGui::End();
        ImGui::PopStyleColor();
        ImGui::PopStyleVar();
    }

    // 2. Plugin toasts (top-right stack)
    std::vector<ToastReg> active_toasts;
    std::vector<std::pair<void (*)(void *), void *>> dismissed_cbs;
    double tnow = now_s();
    {
        std::lock_guard<std::mutex> lk(g_mx);
        for (auto it = g_toasts.begin(); it != g_toasts.end();) {
            if (tnow - it->start_s >= it->duration_s) {
                if (it->dismissed) dismissed_cbs.push_back({it->dismissed, it->user});
                it = g_toasts.erase(it);
            } else {
                active_toasts.push_back(*it);
                ++it;
            }
        }
    }
    for (auto &[cb, u] : dismissed_cbs) cb(u);

    float ty = 72.0f * scale;
    for (size_t ti = 0; ti < active_toasts.size(); ti++) {
        const auto &tr = active_toasts[ti];
        char wid[48];
        snprintf(wid, sizeof wid, "##plug_toast_%zu", ti);
        ImGui::SetNextWindowPos(ImVec2((float)w - 16.0f * scale, ty), ImGuiCond_Always, ImVec2(1.0f, 0.0f));
        ImGui::SetNextWindowBgAlpha(0.92f);
        ImGui::PushStyleColor(ImGuiCol_Border, tone_color(tr.tone));
        ImGuiWindowFlags wf = ImGuiWindowFlags_NoDecoration | ImGuiWindowFlags_AlwaysAutoResize |
                              ImGuiWindowFlags_NoNav | ImGuiWindowFlags_NoFocusOnAppearing |
                              ImGuiWindowFlags_NoSavedSettings;
        if (!menu_open) wf |= ImGuiWindowFlags_NoInputs;
        ImGui::Begin(wid, nullptr, wf);
        ImGui::BringWindowToDisplayFront(ImGui::GetCurrentWindow());
        if (!tr.title.empty()) ImGui::TextColored(tone_color(tr.tone), "%s", tr.title.c_str());
        if (!tr.text.empty()) {
            ImGui::PushTextWrapPos(360.0f * scale);
            ImGui::TextWrapped("%s", tr.text.c_str());
            ImGui::PopTextWrapPos();
        }
        bool clicked = menu_open && (tr.activate || !tr.page.empty()) &&
                       ImGui::IsWindowHovered() && ImGui::IsMouseClicked(ImGuiMouseButton_Left);
        ty += ImGui::GetWindowHeight() + 8.0f * scale;
        ImGui::End();
        ImGui::PopStyleColor();
        if (clicked) {
            {
                std::lock_guard<std::mutex> lk(g_mx);
                for (auto it = g_toasts.begin(); it != g_toasts.end(); ++it)
                    if (it->seq == tr.seq) { g_toasts.erase(it); break; }
            }
            if (!tr.page.empty() && tr.owner >= 0 && tr.owner < MAX_OWNERS)
                api_open(&g_owners[tr.owner], tr.page.c_str());
            if (tr.activate) tr.activate(tr.user);
        }
    }

    // 3. Drawer panel (right side, while menu is open)
    if (menu_open && g_drawer) {
        if (modal_out) *modal_out = 1;
        float dw = fminf((float)w * 0.45f, 520.0f * scale);
        ImGui::SetNextWindowPos(ImVec2((float)w - dw, 0.0f), ImGuiCond_Always);
        ImGui::SetNextWindowSize(ImVec2(dw, (float)h), ImGuiCond_Always);
        ImGui::Begin("##plug_drawer", nullptr, ImGuiWindowFlags_NoDecoration | ImGuiWindowFlags_NoMove | ImGuiWindowFlags_NoSavedSettings);
        ImGui::BringWindowToDisplayFront(ImGui::GetCurrentWindow());
        if (ImGui::Button("Close") || ImGui::IsKeyPressed(ImGuiKey_Escape, false) ||
            ImGui::IsKeyPressed(ImGuiKey_GamepadFaceRight, false)) {
            g_drawer.reset();
        } else {
            ImGui::Separator();
            draw_surface_content(*g_drawer, scale, false);
        }
        ImGui::End();
    }

    // 4. Popup modal card (works both over the menu and standalone over gameplay)
    if (g_popup) {
        if (modal_out) *modal_out = 1;
        float pw = fminf((float)w * 0.72f, 760.0f * scale);
        float ph = fminf((float)h * 0.78f, 680.0f * scale);
        ImGui::SetNextWindowPos(ImVec2((float)w * 0.5f, (float)h * 0.5f), ImGuiCond_Always, ImVec2(0.5f, 0.5f));
        ImGui::SetNextWindowSize(ImVec2(pw, ph), ImGuiCond_Always);
        ImGui::Begin("##plug_popup", nullptr, ImGuiWindowFlags_NoDecoration | ImGuiWindowFlags_NoMove | ImGuiWindowFlags_NoSavedSettings);
        ImGui::BringWindowToDisplayFront(ImGui::GetCurrentWindow());
        if (ImGui::Button("Close") || (!g_osk.open && (ImGui::IsKeyPressed(ImGuiKey_Escape, false) ||
                                                       ImGui::IsKeyPressed(ImGuiKey_GamepadFaceRight, false)))) {
            g_popup.reset();
            g_popup_standalone = false;
        } else {
            ImGui::Separator();
            draw_surface_content(*g_popup, scale, false);
        }
        ImGui::End();
    }

    // 5. Queued MtfUiApi.ask modal
    AskReg cur_ask{};
    bool have_ask = false;
    {
        std::lock_guard<std::mutex> lk(g_mx);
        if (!g_asks.empty() && (menu_open || (g_asks.front().flags & MTF_UI_ASK_SHOW_NOW))) {
            cur_ask = g_asks.front();
            have_ask = true;
        }
    }
    if (have_ask) {
        if (modal_out) *modal_out = 1;
        if (!ImGui::IsPopupOpen("##plug_api_ask")) ImGui::OpenPopup("##plug_api_ask");
        ImGui::SetNextWindowPos(ImVec2((float)w * 0.5f, (float)h * 0.5f), ImGuiCond_Always, ImVec2(0.5f, 0.5f));
        if (ImGui::BeginPopupModal("##plug_api_ask", nullptr, ImGuiWindowFlags_NoDecoration | ImGuiWindowFlags_NoMove |
                                                             ImGuiWindowFlags_AlwaysAutoResize | ImGuiWindowFlags_NoSavedSettings)) {
            ImGui::PushTextWrapPos(520.0f * scale);
            ImGui::TextColored(ImVec4(0.93f, 0.76f, 0.33f, 1.0f), "%s", cur_ask.title.c_str());
            ImGui::Spacing();
            ImGui::TextWrapped("%s", cur_ask.text.c_str());
            ImGui::PopTextWrapPos();
            ImGui::Spacing();
            int ans = -2;
            for (size_t ai = 0; ai < cur_ask.answers.size(); ai++) {
                if (ai > 0) ImGui::SameLine();
                if (ImGui::Button(cur_ask.answers[ai].c_str())) ans = (int)ai;
            }
            ImGui::SameLine();
            if (ImGui::Button(menu_text(UI_MENU_RESET_NO)) ||
                ImGui::IsKeyPressed(ImGuiKey_Escape, false) ||
                ImGui::IsKeyPressed(ImGuiKey_GamepadFaceRight, false))
                ans = -1;
            if (ans >= -1) ImGui::CloseCurrentPopup();
            ImGui::EndPopup();
            if (ans >= -1) {
                {
                    std::lock_guard<std::mutex> lk(g_mx);
                    if (!g_asks.empty() && g_asks.front().seq == cur_ask.seq) g_asks.pop_front();
                }
                if (cur_ask.answer) cur_ask.answer(cur_ask.user, cur_ask.id.c_str(), ans);
            }
        }
    }

    // 6. On-Screen Keyboard modal (highest z-order)
    draw_osk_modal(w, h, scale, modal_out);
}

void ui_mods_on_menu_close(void) {
    g_osk.open = false;
    g_drawer.reset();
    if (!g_popup_standalone) g_popup.reset();
}

}  // extern "C"
