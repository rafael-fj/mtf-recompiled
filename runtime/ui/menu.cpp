// The in-game menu (menu.h): Dear ImGui drawn over the presented picture, opened with Minus+Plus on the controller
// (input.c input_poll), F1 or Esc (menu_win.cpp). Tabs Screen, Game, Sound, Controls, Menu and Advanced hold option rows
// (ui/option_rows.cpp: the rows on the left, the selected row's description on the right) over the cfg settings the
// runtime reads (cfg.c's settings table says what each accepts and whether it applies at once). A change goes to cfg_set
// at once and to mtf.ini a moment later; a setting read at start says so, and the menu then offers a restart. A setting
// the environment sets (MTF_<KEY>) wins over the menu: its row is shown greyed out. The text comes from the menu
// catalog (ui_text.c) in the menu language (MTF_MENU_LANG, else the system's: English or Brazilian Portuguese).
//
// Navigation: D-pad or left stick move, left / right change a value, A steps it, B or Esc closes, L / R (Q / E) switch
// tabs; the mouse works too. The game keeps running and gets a released controller while the menu is open.
//
// The ImGui context, its Vulkan back end, the font upload, the event queue, the gamepad mapping and the look (colours,
// rounding, the tab bar, the window over a dimmed game) are adapted code; the tabs and rows are this port's. Contains
// adapted code under the MIT licence: authors and licence texts in THIRD_PARTY_NOTICES.md.
#include <atomic>
#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "imgui.h"
#include "imgui_internal.h"   // the popup stack, closed when the menu closes
#include "backends/imgui_impl_vulkan.h"
#include "ui/binds_page.h"
#include "ui/option_rows.h"
#include "../cheats.h"
#include "../achievements.h"
#include "stream_host.h"
#ifdef _WIN32
#include <windows.h>
#include <shellapi.h>
#endif
#include <SDL3/SDL_clipboard.h>

extern "C" {
#include "cfg.h"
#include "update_check.h"
int gfx_window_refresh_hz(void);
int vk_dlaa_supported(void);
#include "input.h"
#include "platform/platform.h"
#include "plugin/ui_ext.h"
#include "ui/menu.h"
#include "ui_text.h"
#include "perfmon.h"
void rt_log(const char *fmt, ...) __attribute__((format(printf, 1, 2)));
double frame_step_limit_hz(void);                     // nvn_api_obj.c: the frame rate the pacing holds; 0 unknown
void vk_queue_lock(void);
void vk_queue_unlock(void);
void res_sizes(unsigned out[2], unsigned scene[2]);   // vk_dlaa.c: the game's output and 3D scene sizes
const char *rt_log_file(void);                        // main.c: the log of this run, "" when there is none
const char *fs_save_profile_current(void);
int fs_save_profile_list(char names[][64], int *tainted, int max_n);
int fs_save_profile_is_tainted(const char *name);
void fs_save_profile_mark_tainted(void);
int fs_save_profile_create(const char *name, int clone_current);
int fs_save_profile_delete(const char *name);
extern const char rt_port_version[];
}

// Roboto Medium (Apache-2.0, ui/fonts/LICENSE-Roboto.txt): Latin-1 covers the menu in English and Portuguese.
#if defined(__clang__) && __clang_major__ >= 19
#pragma clang diagnostic push
#pragma clang diagnostic ignored "-Wc23-extensions"   // #embed in C++
static const unsigned char roboto_ttf[] = {
#embed "fonts/Roboto-Medium.ttf"
};
extern "C" const unsigned char *menu_roboto_ttf(void) { return roboto_ttf; }
extern "C" int menu_roboto_ttf_size(void) { return (int)sizeof roboto_ttf; }
#pragma clang diagnostic pop
#else
__asm__(
    ".section .rodata\n"
    ".globl menu_roboto_ttf_data\n"
    ".globl menu_roboto_ttf_end\n"
    ".balign 16\n"
    "menu_roboto_ttf_data:\n"
    ".incbin \"fonts/Roboto-Medium.ttf\"\n"
    "menu_roboto_ttf_end:\n"
    ".previous\n"
);
extern "C" const unsigned char menu_roboto_ttf_data[];
extern "C" const unsigned char menu_roboto_ttf_end[];
extern "C" const unsigned char *menu_roboto_ttf(void) { return menu_roboto_ttf_data; }
extern "C" int menu_roboto_ttf_size(void) { return (int)(menu_roboto_ttf_end - menu_roboto_ttf_data); }
#endif

// ---- open state, any thread
static std::atomic<int> g_open;     // the menu is open
static std::atomic<int> g_reset;    // opened or closed since the last laid-out frame: drop stale input
static std::atomic<int> g_failed;   // set-up failed for good (the menu stays closed)
static PlatMutex open_lock = PLAT_MUTEX_INIT;

static void set_open(int open) {
    plat_mutex_lock(&open_lock);
    if (g_open.load() != open) {
        g_open.store(open);
        g_reset.store(1);
        rt_log("menu: %s", open ? "open" : "closed");
    }
    plat_mutex_unlock(&open_lock);
}

extern "C" int menu_clipboard_set(const char *utf8) {
    return utf8 ? (SDL_SetClipboardText(utf8) ? 1 : 0) : 0;
}

extern "C" int menu_is_open(void) { return g_open.load(std::memory_order_relaxed) || ui_mods_takes_input(); }
extern "C" void menu_toggle(void) {
    if (!g_failed.load()) set_open(!g_open.load());
}

// ---- events from the window adapter, queued while the menu is open; the present path hands them to ImGui
enum { EV_KEY, EV_CHAR, EV_POS, EV_BUTTON, EV_WHEEL, EV_FOCUS, EV_MAX = 256 };
struct Ev { int type, a, b; float x, y; };
static PlatMutex ev_lock = PLAT_MUTEX_INIT;
static Ev ev_q[EV_MAX];
static int ev_n;

static void push(Ev e) {
    if (!menu_is_open()) return;
    plat_mutex_lock(&ev_lock);
    if (e.type == EV_POS && ev_n && ev_q[ev_n - 1].type == EV_POS) ev_q[ev_n - 1] = e;   // only the newest position
    else if (ev_n < EV_MAX) ev_q[ev_n++] = e;
    plat_mutex_unlock(&ev_lock);
}

extern "C" void menu_event_key(int key, int down) { push({EV_KEY, key, down, 0, 0}); }
extern "C" void menu_event_char(unsigned int c) { push({EV_CHAR, (int)c, 0, 0, 0}); }
extern "C" void menu_event_mouse_pos(float x, float y) { push({EV_POS, 0, 0, x, y}); }
extern "C" void menu_event_mouse_button(int button, int down) { push({EV_BUTTON, button, down, 0, 0}); }
extern "C" void menu_event_wheel(float dx, float dy) { push({EV_WHEEL, 0, 0, dx, dy}); }
extern "C" void menu_event_focus(int focused) { push({EV_FOCUS, focused, 0, 0, 0}); }

static void drain_events(ImGuiIO &io) {
    Ev q[EV_MAX];
    plat_mutex_lock(&ev_lock);
    int n = ev_n;
    for (int i = 0; i < n; i++) q[i] = ev_q[i];
    ev_n = 0;
    plat_mutex_unlock(&ev_lock);
    for (int i = 0; i < n; i++) {
        const Ev &e = q[i];
        switch (e.type) {
        case EV_KEY: io.AddKeyEvent((ImGuiKey)e.a, e.b != 0); break;
        case EV_CHAR: io.AddInputCharacter((unsigned int)e.a); break;
        case EV_POS: io.AddMousePosEvent(e.x, e.y); break;
        case EV_BUTTON: io.AddMouseButtonEvent(e.a, e.b != 0); break;
        case EV_WHEEL: io.AddMouseWheelEvent(e.x, e.y); break;
        case EV_FOCUS: io.AddFocusEvent(e.a != 0); break;
        }
    }
}

// ---- gamepad navigation: the Switch buttons to ImGui's gamepad keys (Nintendo layout: A east activates, B south
// cancels, as input.c maps the pad's labels)
static const struct { int bit; ImGuiKey key; } pad_keys[] = {
    {B_A, ImGuiKey_GamepadFaceDown}, {B_B, ImGuiKey_GamepadFaceRight}, {B_X, ImGuiKey_GamepadFaceUp},
    {B_Y, ImGuiKey_GamepadFaceLeft}, {B_L, ImGuiKey_GamepadL1}, {B_R, ImGuiKey_GamepadR1},
    {B_ZL, ImGuiKey_GamepadL2}, {B_ZR, ImGuiKey_GamepadR2}, {B_LEFT, ImGuiKey_GamepadDpadLeft},
    {B_UP, ImGuiKey_GamepadDpadUp}, {B_RIGHT, ImGuiKey_GamepadDpadRight}, {B_DOWN, ImGuiKey_GamepadDpadDown},
};
static uint64_t pad_prev;   // buttons at the last frame; a button held when the menu opened counts once released
static int stick_dir = -1;  // the D-pad button the left stick holds, -1 none

// The left stick moves the cursor as the D-pad does: past half way it holds the D-pad direction of its larger axis,
// kept until that axis falls under 0.35; ImGui repeats a held one.
static int stick_to_dpad(int32_t lx, int32_t ly) {
    float x = lx / 32767.0f, y = ly / 32767.0f;   // y up
    float along = stick_dir == B_LEFT ? -x : stick_dir == B_RIGHT ? x : stick_dir == B_UP ? y : stick_dir == B_DOWN ? -y : 0;
    if (stick_dir >= 0 && along > 0.35f) return stick_dir;
    if (fmaxf(fabsf(x), fabsf(y)) < 0.5f) return -1;
    return fabsf(x) > fabsf(y) ? (x < 0 ? B_LEFT : B_RIGHT) : (y > 0 ? B_UP : B_DOWN);
}

static void pad_events(ImGuiIO &io, int reset) {
    uint64_t b;
    int32_t lx, ly;
    int have = (io.WantTextInput || ui_mods_osk_open())
             ? input_pad_read_physical(&b, &lx, &ly)
             : input_pad_read(&b, &lx, &ly);
    if (have) io.BackendFlags |= ImGuiBackendFlags_HasGamepad;
    else io.BackendFlags &= ~ImGuiBackendFlags_HasGamepad;
    stick_dir = stick_to_dpad(lx, ly);
    if (stick_dir >= 0) b |= 1ull << stick_dir;
    if (reset) {
        pad_prev = b;
        return;
    }
    for (const auto &k : pad_keys) {
        uint64_t m = 1ull << k.bit;
        if ((b ^ pad_prev) & m) io.AddKeyEvent(k.key, (b & m) != 0);
    }
    pad_prev = b;
}

// ---- ImGui and its Vulkan back end (present path)
static int g_ctx_ok, g_vk_ok;
static VkFormat g_vk_fmt;
static float g_font_scale, g_style_scale;   // the scale of the uploaded font atlas (0: none) and of the style
static ImGuiStyle g_base_style;              // the menu's style at 1080 lines
static uint64_t g_last_ns;
static int g_srgb = -1;                      // the target stores sRGB: -1 unknown
static uint64_t g_cost_ns, g_cost_frames;    // CPU time of layout and recording while open, logged per 600 frames

// ImGui's colours are sRGB values. gfx_present.c gives the menu a UNORM view of an sRGB swapchain, where they blend as
// they are; only a driver without that view leaves an sRGB target, which encodes what the shader writes: the style's
// colours then go in linearised (the panels came out pale otherwise). Alpha stays as it is.
static float lin(float c) { return c <= 0.04045f ? c / 12.92f : powf((c + 0.055f) / 1.055f, 2.4f); }
static int is_srgb(VkFormat f) {
    return f == VK_FORMAT_B8G8R8A8_SRGB || f == VK_FORMAT_R8G8B8A8_SRGB || f == VK_FORMAT_A8B8G8R8_SRGB_PACK32;
}

// Sizes are tuned for 1080 lines and follow the window's height, with a floor of 720 lines at the window's DPI.
static float menu_scale(uint32_t h) {
    float least = 720.0f * (float)gfx_window_dpi() / 96.0f;
    return ((float)h >= least ? (float)h : least) / 1080.0f;
}

// Dark green panels with gold accents.
static void style_init(ImGuiStyle &s) {
    ImGui::StyleColorsDark(&s);
    s.WindowRounding = 14; s.FrameRounding = 8; s.GrabRounding = 8; s.TabRounding = 8; s.ChildRounding = 10;
    s.PopupRounding = 10;
    s.WindowPadding = ImVec2(28, 22); s.FramePadding = ImVec2(14, 8); s.ItemSpacing = ImVec2(14, 12);
    s.WindowBorderSize = 0; s.PopupBorderSize = 0; s.ScrollbarSize = 18;
    ImVec4 *c = s.Colors;
    ImVec4 gold(0.93f, 0.76f, 0.33f, 1), green(0.15f, 0.36f, 0.25f, 1);
    c[ImGuiCol_WindowBg] = ImVec4(0.06f, 0.09f, 0.08f, 0.94f);
    c[ImGuiCol_PopupBg] = ImVec4(0.07f, 0.11f, 0.09f, 0.98f);
    c[ImGuiCol_ModalWindowDimBg] = ImVec4(0, 0, 0, 0.45f);
    c[ImGuiCol_ChildBg] = ImVec4(0, 0, 0, 0);
    c[ImGuiCol_Text] = ImVec4(0.96f, 0.94f, 0.88f, 1);
    c[ImGuiCol_TextDisabled] = ImVec4(0.62f, 0.64f, 0.58f, 1);
    c[ImGuiCol_Button] = ImVec4(0.14f, 0.22f, 0.18f, 1);
    c[ImGuiCol_ButtonHovered] = green;
    c[ImGuiCol_ButtonActive] = ImVec4(0.21f, 0.50f, 0.34f, 1);
    c[ImGuiCol_Tab] = ImVec4(0.12f, 0.18f, 0.15f, 1);
    c[ImGuiCol_TabHovered] = green;
    c[ImGuiCol_TabSelected] = ImVec4(0.21f, 0.44f, 0.31f, 1);
    c[ImGuiCol_TabSelectedOverline] = gold;
    c[ImGuiCol_NavCursor] = gold;
    c[ImGuiCol_Separator] = ImVec4(0.30f, 0.36f, 0.30f, 1);
    c[ImGuiCol_ScrollbarBg] = ImVec4(0, 0, 0, 0.15f);
    c[ImGuiCol_ScrollbarGrab] = ImVec4(0.30f, 0.36f, 0.30f, 1);
}

static void make_context(void) {
    ImGui::CreateContext();
    ImGuiIO &io = ImGui::GetIO();
    io.IniFilename = nullptr;
    io.LogFilename = nullptr;
    io.ConfigFlags |= ImGuiConfigFlags_NavEnableKeyboard | ImGuiConfigFlags_NavEnableGamepad;
    io.BackendPlatformName = "mtf_menu";
    style_init(g_base_style);
    ImGui::GetStyle() = g_base_style;
    g_ctx_ok = 1;
}

static void vk_down(void) {
    if (!g_vk_ok) return;
    ImGui_ImplVulkan_Shutdown();
    g_vk_ok = 0;
    g_font_scale = 0;
}

static int vk_up(const MenuTarget *t) {
    if (g_vk_ok && g_vk_fmt == t->format) return 1;
    if (g_vk_ok) {   // the swapchain changed format: pipelines for the new one
        vk_queue_lock();
        vkQueueWaitIdle(t->queue);
        vk_queue_unlock();
        vk_down();
    }
    ImGui_ImplVulkan_InitInfo ii = {};
    ii.ApiVersion = VK_API_VERSION_1_3;
    ii.Instance = t->instance;
    ii.PhysicalDevice = t->phys;
    ii.Device = t->device;
    ii.QueueFamily = t->queue_family;
    ii.Queue = t->queue;
    ii.DescriptorPoolSize = 16;
    ii.MinImageCount = 2;
    ii.ImageCount = 12;   // vertex buffers rotate per recorded frame: more than gfx_present.c's FRAMES (10) in flight
    ii.MSAASamples = VK_SAMPLE_COUNT_1_BIT;
    ii.UseDynamicRendering = true;
    g_vk_fmt = t->format;
    ii.PipelineRenderingCreateInfo.sType = VK_STRUCTURE_TYPE_PIPELINE_RENDERING_CREATE_INFO;
    ii.PipelineRenderingCreateInfo.colorAttachmentCount = 1;
    ii.PipelineRenderingCreateInfo.pColorAttachmentFormats = &g_vk_fmt;
    if (!ImGui_ImplVulkan_Init(&ii)) return 0;
    g_vk_ok = 1;
    return 1;
}

// Roboto at 26 px per 1080 lines, Latin-1 (English, Portuguese, the multiplication sign) and the dashes and quotes; made
// again when the window height changes.
static const ImWchar kRanges[] = {0x0020, 0x00FF, 0x2010, 0x2027, 0};

static int fonts_up(float scale) {
    ImFontAtlas *fa = ImGui::GetIO().Fonts;
    fa->Clear();
    ImFontConfig fc;
    fc.FontDataOwnedByAtlas = false;
    fa->AddFontFromMemoryTTF((void *)menu_roboto_ttf(), menu_roboto_ttf_size(), 26.0f * scale, &fc, kRanges);
    vk_queue_lock();   // the upload submits on the queue and waits for it
    int ok = ImGui_ImplVulkan_CreateFontsTexture();
    vk_queue_unlock();
    fa->ClearInputData();
    fa->ClearTexData();
    rt_log("menu: font atlas at %.1f px", 26.0f * scale);
    g_font_scale = ok ? scale : 0;
    return ok;
}

extern "C" void menu_vk_release(void) {
    if (g_ctx_ok) vk_down();
}

// ---- test hooks
// MTF_MENU_TEST=<frame>[:<frames per page>]: at that presented frame the menu opens on its first tab; each tab stays
// <frames per page> frames (default 30) and its last frame's swapchain image goes to MTF_MENU_TEST_DIR (default: the
// working directory) as menu-test-<frame>-<page>.png; after the last tab the menu closes.
// MTF_MENU_TEST_SET=<frame>:<key>=<value>[,<key>=<value>...][;<frame>:...]: cfg_set of each key (MTF_ prefix optional)
// at that presented frame, menu open or not. mtf.ini is written only by the pseudo-key SAVE=1.
enum { TAB_SCREEN, TAB_GRAPHICS, TAB_GAME, TAB_SOUND, TAB_CONTROLS, TAB_MULTIPLAYER, TAB_MODS, TAB_CHEATS, TAB_MENU, TAB_ADVANCED, TAB_COUNT };
enum { TEST_PAGE_FRAMES = 30, TEST_SETS = 16 };
struct TestSet { uint64_t frame; char key[64], value[64]; };
static struct {
    int parsed;
    uint64_t at, per_page, opened;
    int page;
    TestSet sets[TEST_SETS];
    int n_sets, next_set;
} g_test = {0, 0, 0, 0, -1, {}, 0, 0};

static void test_parse(void) {
    g_test.parsed = 1;
    if (const char *e = cfg_get("MTF_MENU_TEST")) {
        long long at = atoll(e), per = 0;
        if (const char *c = strchr(e, ':')) per = atoll(c + 1);
        g_test.at = at > 0 ? (uint64_t)at : 0;
        g_test.per_page = per > 0 ? (uint64_t)per : TEST_PAGE_FRAMES;
    }
    const char *s = cfg_get("MTF_MENU_TEST_SET");
    while (s && *s) {   // groups "<frame>:<key>=<value>,..." separated by ';'
        char *end;
        unsigned long long f = strtoull(s, &end, 10);
        if (*end != ':') break;
        s = end + 1;
        while (*s && *s != ';' && g_test.n_sets < TEST_SETS) {
            size_t n = strcspn(s, ",;");
            const char *eq = (const char *)memchr(s, '=', n);
            if (eq) {
                TestSet &t = g_test.sets[g_test.n_sets++];
                t.frame = f;
                int kn = (int)(eq - s), vn = (int)(s + n - eq - 1);
                snprintf(t.key, sizeof t.key, "%s%.*s", strncmp(s, "MTF_", 4) ? "MTF_" : "", kn, s);
                snprintf(t.value, sizeof t.value, "%.*s", vn, eq + 1);
            }
            s += n;
            if (*s == ',') s++;
        }
        while (*s && *s != ';') s++;
        if (*s == ';') s++;
    }
    if (g_test.at || g_test.n_sets)
        rt_log("menu: test hook: open at frame %llu, %llu frames per page, %d settings changes",
               (unsigned long long)g_test.at, (unsigned long long)g_test.per_page, g_test.n_sets);
}

static void test_apply_sets(uint64_t frame) {
    for (; g_test.next_set < g_test.n_sets && g_test.sets[g_test.next_set].frame <= frame; g_test.next_set++) {
        const TestSet &t = g_test.sets[g_test.next_set];
        rt_log("menu: test hook: frame %llu: %s=%s", (unsigned long long)frame, t.key, t.value);
        if (!strcmp(t.key, "MTF_SAVE")) rt_log("menu: test hook: cfg_save %s", cfg_save() ? "wrote" : "failed");
        else cfg_set(t.key, t.value);
    }
}

// ---- the lists the Screen and Game tabs build
enum { MAX_GPUS = 8 };
static char g_gpu_names[MAX_GPUS][VK_MAX_PHYSICAL_DEVICE_NAME_SIZE];
static int g_gpu_n = -1;   // -1: not listed yet

// The Vulkan devices in vkEnumeratePhysicalDevices order, which MTF_GPU_INDEX counts in (vk_device.c pick_device).
static void list_gpus(VkInstance inst) {
    if (g_gpu_n >= 0) return;
    VkPhysicalDevice pd[MAX_GPUS];
    uint32_t n = MAX_GPUS;
    if (vkEnumeratePhysicalDevices(inst, &n, pd) < 0) n = 0;   // VK_INCOMPLETE keeps the first MAX_GPUS
    for (uint32_t i = 0; i < n; i++) {
        VkPhysicalDeviceProperties p;
        vkGetPhysicalDeviceProperties(pd[i], &p);
        snprintf(g_gpu_names[i], sizeof g_gpu_names[i], "%s", p.deviceName);
    }
    g_gpu_n = (int)n;
}

// Window sizes: the common 16:9 sizes, up to the monitor the window is on (a window cannot be larger than its screen; the
// game resolution, row_output_res, may be), its own size when no 16:9 size matches it, and the current size where its
// area puts it. A saved size above the monitor reads as the largest one, which is what the window gets anyway.
static const int kSizes[][2] = {{1280, 720}, {1366, 768}, {1600, 900}, {1920, 1080}, {2560, 1440}, {3200, 1800},
                                {3840, 2160}};
enum { MAX_SIZES = sizeof kSizes / sizeof *kSizes + 2 };

static void row_window_size(void) {
    int sz[MAX_SIZES][2], n = 0, mw = 0, mh = 0, cw = 0, ch = 0;
    int have = gfx_window_monitor_size(&mw, &mh);
    int cur_ok = sscanf(cfg_value("MTF_WINDOW_SIZE"), "%dx%d", &cw, &ch) == 2;
    bool over = cur_ok && have && (cw > mw || ch > mh), listed = false, native = false;
    for (size_t i = 0; i < sizeof kSizes / sizeof *kSizes; i++) {
        int w = kSizes[i][0], h = kSizes[i][1];
        if (have && (w > mw || h > mh)) continue;
        listed |= cur_ok && w == cw && h == ch;
        native |= w == mw && h == mh;
        sz[n][0] = w, sz[n][1] = h, n++;
    }
    if (have && !native) sz[n][0] = mw, sz[n][1] = mh, listed |= cur_ok && mw == cw && mh == ch, n++;
    if (cur_ok && !listed && !over) {
        int at = n;
        while (at > 0 && (long)sz[at - 1][0] * sz[at - 1][1] > (long)cw * ch) at--;
        memmove(sz[at + 1], sz[at], sizeof sz[0] * (n - at));
        sz[at][0] = cw, sz[at][1] = ch, n++;
    }
    char vals[MAX_SIZES][24], shown[MAX_SIZES][32];
    const char *pv[MAX_SIZES], *pn[MAX_SIZES];
    for (int i = 0; i < n; i++) {
        snprintf(vals[i], sizeof vals[i], "%dx%d", sz[i][0], sz[i][1]);
        snprintf(shown[i], sizeof shown[i], "%d × %d", sz[i][0], sz[i][1]);   // U+00D7, the multiplication sign
        pv[i] = vals[i];
        pn[i] = shown[i];
    }
    opt_choice_list("MTF_WINDOW_SIZE", UI_MENU_WINDOW_SIZE, pv, pn, n, UI_MENU_WINDOW_SIZE_DESC, over ? n - 1 : -1);
}

static void row_gpu(void) {
    const char *vals[MAX_GPUS + 1], *names[MAX_GPUS + 1];
    char idx[MAX_GPUS][4];
    vals[0] = "";
    names[0] = menu_text(UI_MENU_GPU_AUTO);
    for (int i = 0; i < g_gpu_n; i++) {
        snprintf(idx[i], sizeof idx[i], "%d", i);
        vals[i + 1] = idx[i];
        names[i + 1] = g_gpu_names[i];
    }
    opt_choice_list("MTF_GPU_INDEX", UI_MENU_GPU, vals, names, g_gpu_n + 1, UI_MENU_GPU_DESC);
}

// The game's output (ov_resolution.c): the four sizes the console's display modes have, or the display's.
static void row_output_res(void) {
    static const char *const vals[] = {"auto", "720", "1080", "1440", "2160", "2880", "4320"};
    const char *names[] = {menu_text(UI_MENU_OUTPUT_RES_AUTO), "1280 \xc3\x97 720", "1920 \xc3\x97 1080",
                           "2560 \xc3\x97 1440", "3840 \xc3\x97 2160 (4K)", "5120 \xc3\x97 2880 (5K)",
                           "7680 \xc3\x97 4320 (8K)"};
    opt_choice_list("MTF_OUTPUT_RES", UI_MENU_OUTPUT_RES, vals, names, 7, UI_MENU_OUTPUT_RES_DESC);
}

static void row_render_scale(void) {
    static const char *const vals[] = {"game", "50", "67", "75", "100", "125", "150", "200"};
    const char *names[] = {menu_text(UI_MENU_RENDER_SCALE_GAME), "50 %", "67 %", "75 %", "100 %",
                           "125 %", "150 %", "200 %"};
    bool hdr = gfx_present_hdr() != 0 || cfg_bool("MTF_HDR");
    if (hdr && strcmp(cfg_value("MTF_RENDER_SCALE"), "100")) cfg_set("MTF_RENDER_SCALE", "100");
    if (hdr) opt_disable_next(UI_MENU_COLOR_HDR_NOTE);
    if (opt_choice_list("MTF_RENDER_SCALE", UI_MENU_RENDER_SCALE, vals, names, 8, UI_MENU_RENDER_SCALE_DESC))
        cfg_set("MTF_GRAPHICS_PRESET", "custom");
}

static void row_graphics_preset(void) {
    static const struct {
        const char *name, *rscale, *up, *dlaa, *aniso, *tess, *fxaa, *shadow;
    } presets[] = {
        {"low",      "75",  "fsr", "0", "game", "0", "0", "1"},
        {"balanced", "100", "fsr", "0", "4",    "1", "1", "1"},
        {"high",     "100", "fsr", "0", "8",    "1", "1", "2"},
        {"ultra",    "100", "fsr", "0", "16",   "1", "1", "2"},
    };
    static const UiTextId names[] = {
        UI_MENU_GPRESET_LOW, UI_MENU_GPRESET_BALANCED, UI_MENU_GPRESET_HIGH,
        UI_MENU_GPRESET_ULTRA, UI_MENU_GPRESET_CUSTOM,
    };
    if (opt_choice("MTF_GRAPHICS_PRESET", UI_MENU_GRAPHICS_PRESET, names, 5, UI_MENU_GRAPHICS_PRESET_DESC)) {
        const char *p = cfg_value("MTF_GRAPHICS_PRESET");
        for (const auto &e : presets) {
            if (!strcmp(p, e.name)) {
                bool hdr = gfx_present_hdr() != 0 || cfg_bool("MTF_HDR");
                bool ultra_dlaa = !strcmp(p, "ultra") && vk_dlaa_supported();
                cfg_set("MTF_RENDER_SCALE", hdr ? "100" : e.rscale);
                cfg_set("MTF_UPSCALER", hdr ? "bilinear" : e.up);
                cfg_set("MTF_DLAA", ultra_dlaa ? "1" : e.dlaa);
                if (ultra_dlaa) cfg_set("MTF_DLSS", "dlaa");
                cfg_set("MTF_ANISO", e.aniso);
                cfg_set("MTF_TESS", e.tess);
                cfg_set("MTF_FXAA", ultra_dlaa ? "0" : e.fxaa);
                cfg_set("MTF_SMAA", ultra_dlaa ? "off" : (!strcmp(p, "ultra") ? "high" : !strcmp(p, "high") ? "medium" : "off"));
                cfg_set("MTF_SHADOW_SCALE", e.shadow);
                opt_save_soon();
                opt_note_restart();
                break;
            }
        }
    }
}

// The game language (ov_system.c): the languages the game ships, by their own names.
static void row_game_lang(void) {
    static const char *const vals[] = {"en-US", "en-GB", "ja", "fr", "fr-CA", "de", "it", "es", "es-419", "pt-BR", "nl",
                                       "ko", "zh-Hans", "zh-Hant", "auto"};
    static const UiTextId ids[] = {UI_MENU_LANGNAME_EN, UI_MENU_LANGNAME_EN_GB, UI_MENU_LANGNAME_JA,
                                   UI_MENU_LANGNAME_FR, UI_MENU_LANGNAME_FR_CA, UI_MENU_LANGNAME_DE,
                                   UI_MENU_LANGNAME_IT, UI_MENU_LANGNAME_ES, UI_MENU_LANGNAME_ES_419,
                                   UI_MENU_LANGNAME_PT_BR, UI_MENU_LANGNAME_NL, UI_MENU_LANGNAME_KO,
                                   UI_MENU_LANGNAME_ZH_HANS, UI_MENU_LANGNAME_ZH_HANT, UI_MENU_GAME_LANG_AUTO};
    enum { N = sizeof vals / sizeof *vals };
    const char *names[N];
    for (int i = 0; i < N; i++) names[i] = menu_text(ids[i]);
    opt_choice_list("MTF_LANG", UI_MENU_GAME_LANG, vals, names, N, UI_MENU_GAME_LANG_DESC);
}

// ---- the tabs
// Colour adjustment (vk_color.c): a profile writes the four values; moving one of them makes the profile Custom.
static void rows_color(void) {
    static const struct { const char *name, *b, *c, *s, *g; } presets[] = {
        {"default", "0", "100", "100", "1"}, {"vivid", "0", "115", "135", "0.95"}, {"clarity", "2", "110", "115", "1"}};
    static const UiTextId names[] = {UI_MENU_COLOR_DEFAULT, UI_MENU_COLOR_VIVID, UI_MENU_COLOR_CLARITY,
                                     UI_MENU_COLOR_CUSTOM};
    opt_group(UI_MENU_COLOR);
    // the adjustment runs on SDR pictures only (gfx_present.c): on HDR output its rows would do nothing
    const bool hdr = gfx_present_hdr() != 0;
    if (hdr) opt_disable_next(UI_MENU_COLOR_HDR_NOTE);
    if (opt_choice("MTF_COLOR_PRESET", UI_MENU_COLOR_PRESET, names, 4, UI_MENU_COLOR_PRESET_DESC)) {
        const char *p = cfg_value("MTF_COLOR_PRESET");
        for (const auto &e : presets)
            if (!strcmp(p, e.name)) {
                cfg_set("MTF_COLOR_BRIGHTNESS", e.b), cfg_set("MTF_COLOR_CONTRAST", e.c);
                cfg_set("MTF_COLOR_SATURATION", e.s), cfg_set("MTF_COLOR_GAMMA", e.g);
                opt_save_soon();
            }
    }
    if (hdr) opt_disable_next(UI_MENU_COLOR_HDR_NOTE);
    bool moved = opt_slider("MTF_COLOR_BRIGHTNESS", UI_MENU_COLOR_BRIGHTNESS, -30, 30, UI_MENU_COLOR_BRIGHTNESS_DESC, 1,
                            "%+.0f %%");
    if (hdr) opt_disable_next(UI_MENU_COLOR_HDR_NOTE);
    moved |= opt_slider("MTF_COLOR_CONTRAST", UI_MENU_COLOR_CONTRAST, 70, 150, UI_MENU_COLOR_CONTRAST_DESC, 5, "%.0f %%");
    if (hdr) opt_disable_next(UI_MENU_COLOR_HDR_NOTE);
    moved |= opt_slider("MTF_COLOR_SATURATION", UI_MENU_COLOR_SATURATION, 50, 200, UI_MENU_COLOR_SATURATION_DESC, 5,
                        "%.0f %%");
    if (hdr) opt_disable_next(UI_MENU_COLOR_HDR_NOTE);
    moved |= opt_slider("MTF_COLOR_GAMMA", UI_MENU_COLOR_GAMMA, 0.8f, 1.2f, UI_MENU_COLOR_GAMMA_DESC, 0.02f, "%.2f");
    if (moved && strcmp(cfg_value("MTF_COLOR_PRESET"), "custom")) {
        cfg_set("MTF_COLOR_PRESET", "custom");
        opt_save_soon();
    }
}

static void tab_screen(float scale) {
    opt_begin("##screen", scale);
    static const UiTextId win_modes[] = {UI_MENU_WINDOW_MODE_WINDOWED, UI_MENU_WINDOW_MODE_BORDERLESS,
                                         UI_MENU_WINDOW_MODE_FULLSCREEN};
    if (opt_choice("MTF_WINDOW_MODE", UI_MENU_WINDOW_MODE, win_modes, 3, UI_MENU_WINDOW_MODE_DESC))
        cfg_set("MTF_FULLSCREEN", strcmp(cfg_value("MTF_WINDOW_MODE"), "windowed") ? "1" : "0");
    row_window_size();
    row_output_res();
    row_gpu();
    static const UiTextId present[] = {UI_MENU_PRESENT_MAILBOX, UI_MENU_PRESENT_VSYNC, UI_MENU_PRESENT_IMMEDIATE};
    opt_choice("MTF_VK_PRESENT", UI_MENU_PRESENT, present, 3, UI_MENU_PRESENT_DESC);
    int mon_hz = gfx_window_refresh_hz();
    char mon_label[48];
    if (mon_hz > 0) snprintf(mon_label, sizeof mon_label, "%s (%d Hz)", menu_text(UI_MENU_FPS_DISPLAY), mon_hz);
    else snprintf(mon_label, sizeof mon_label, "%s", menu_text(UI_MENU_FPS_DISPLAY));

    opt_toggle("MTF_DYNAMIC_FPS", UI_MENU_DYNAMIC_FPS, UI_MENU_DYNAMIC_FPS_DESC);

    const char *fg_cur = cfg_value("MTF_FRAMEGEN");
    bool fg_on = strcmp(fg_cur, "off") != 0;
    static char fg_last[16] = "monitor";
    if (fg_on) snprintf(fg_last, sizeof fg_last, "%s", !strcmp(fg_cur, "auto") ? "monitor" : fg_cur);
    if (opt_toggle_text("##fg_enable", menu_text(UI_MENU_FRAMEGEN), menu_text(UI_MENU_FRAMEGEN_DESC), fg_on)) {
        cfg_set("MTF_FRAMEGEN", fg_on ? "off" : fg_last);
        opt_save_soon();
    }
    static const char *const fg_vals[] = {"120", "monitor", "unlimited"};
    const char *fg_names[] = {"120 FPS", mon_label, menu_text(UI_MENU_FPS_UNLIMITED)};
    if (!fg_on) opt_disable_next(UI_MENU_FRAMEGEN_FIRST);
    opt_choice_list("MTF_FRAMEGEN", UI_MENU_FRAMEGEN_TARGET, fg_vals, fg_names, 3, UI_MENU_FRAMEGEN_DESC,
                    fg_on ? (!strcmp(fg_cur, "auto") ? 1 : -1) : 1);
    static const char *const background[] = {"0", "10", "15", "20", "30"};
    const char *background_names[] = {menu_text(UI_MENU_OFF), "10", "15", "20", "30"};
    opt_choice_list("MTF_BACKGROUND_FPS", UI_MENU_BACKGROUND_FPS, background, background_names, 5,
                    UI_MENU_BACKGROUND_FPS_DESC);
    static const UiTextId perf[] = {UI_MENU_PERF_OFF, UI_MENU_PERF_FPS, UI_MENU_PERF_FULL};
    opt_choice("MTF_PERF_OVERLAY", UI_MENU_PERF_OVERLAY, perf, 3, UI_MENU_PERF_OVERLAY_DESC);

    opt_group(UI_MENU_ULTRAWIDE);
    static const UiTextId aspect[] = {UI_MENU_ASPECT_FIT, UI_MENU_ASPECT_STRETCH};
    opt_choice("MTF_ASPECT", UI_MENU_ASPECT, aspect, 2, UI_MENU_ASPECT_DESC);
    static const char *const uw_vals[] = {"off", "21:9", "32:9"};
    const char *uw_names[] = {menu_text(UI_MENU_OFF), "21:9", "32:9"};
    opt_choice_list("MTF_ULTRAWIDE", UI_MENU_ULTRAWIDE, uw_vals, uw_names, 3, UI_MENU_ULTRAWIDE_DESC);
    static const UiTextId hud_pos[] = {UI_MENU_HUD_POSITION_EDGES, UI_MENU_HUD_POSITION_CENTERED};
    opt_choice("MTF_HUD_POSITION", UI_MENU_HUD_POSITION, hud_pos, 2, UI_MENU_HUD_POSITION_DESC);
    opt_slider("MTF_FOV", UI_MENU_FOV, 70, 140, UI_MENU_FOV_DESC, 5, "%.0f %%");
    opt_end();
}

static void tab_graphics(float scale) {
    opt_begin("##graphics", scale);
    row_graphics_preset();
    row_render_scale();
    opt_group(UI_MENU_GRAPHICS);
    bool hdr = gfx_present_hdr() != 0 || cfg_bool("MTF_HDR");
    if (hdr && strcmp(cfg_value("MTF_UPSCALER"), "bilinear")) cfg_set("MTF_UPSCALER", "bilinear");
    static const UiTextId up[] = {UI_MENU_UPSCALER_FSR, UI_MENU_UPSCALER_BILINEAR};
    if (hdr) opt_disable_next(UI_MENU_COLOR_HDR_NOTE);
    bool gfx_custom = opt_choice("MTF_UPSCALER", UI_MENU_UPSCALER, up, 2, UI_MENU_UPSCALER_DESC);
    if (hdr) opt_disable_next(UI_MENU_COLOR_HDR_NOTE);
    opt_slider("MTF_SHARPNESS", UI_MENU_SHARPNESS, 0, 100, UI_MENU_SHARPNESS_DESC, 5, "%.0f %%");
    bool dlaa_ok = vk_dlaa_supported();
    if (!dlaa_ok && cfg_bool("MTF_DLAA")) cfg_set("MTF_DLAA", "0");
    ImGui::BeginDisabled(!dlaa_ok);
    gfx_custom |= opt_toggle("MTF_DLAA", UI_MENU_DLAA, UI_MENU_DLAA_DESC);
    static const UiTextId dlss[] = {UI_MENU_DLSS_DLAA, UI_MENU_DLSS_QUALITY, UI_MENU_DLSS_BALANCED,
                                    UI_MENU_DLSS_PERFORMANCE, UI_MENU_DLSS_ULTRA};
    opt_choice("MTF_DLSS", UI_MENU_DLSS, dlss, 5, UI_MENU_DLSS_DESC);
    static const UiTextId preset[] = {UI_MENU_DLSS_PRESET_DEFAULT, UI_MENU_DLSS_PRESET_K, UI_MENU_DLSS_PRESET_J};
    opt_choice("MTF_DLSS_PRESET", UI_MENU_DLSS_PRESET, preset, 3, UI_MENU_DLSS_PRESET_DESC);
    ImGui::EndDisabled();
    static const char *const aniso[] = {"game", "2", "4", "8", "16"};
    const char *aniso_names[] = {menu_text(UI_MENU_ANISO_GAME), "2x", "4x", "8x", "16x"};
    gfx_custom |= opt_choice_list("MTF_ANISO", UI_MENU_ANISO, aniso, aniso_names, 5, UI_MENU_ANISO_DESC);
    static const char *const shadow[] = {"1", "2", "3", "4"};
    static const char *const shadow_names[] = {"1x", "2x", "3x", "4x"};
    gfx_custom |= opt_choice_list("MTF_SHADOW_SCALE", UI_MENU_SHADOW_SCALE, shadow, shadow_names, 4, UI_MENU_SHADOW_SCALE_DESC);
    gfx_custom |= opt_toggle("MTF_TESS", UI_MENU_TESS, UI_MENU_TESS_DESC);
    gfx_custom |= opt_toggle("MTF_FXAA", UI_MENU_FXAA, UI_MENU_FXAA_DESC);
    static const UiTextId smaa[] = {UI_MENU_OFF, UI_MENU_SMAA_LOW, UI_MENU_SMAA_MEDIUM, UI_MENU_SMAA_HIGH};
    gfx_custom |= opt_choice("MTF_SMAA", UI_MENU_SMAA, smaa, 4, UI_MENU_SMAA_DESC);
    if (gfx_custom && strcmp(cfg_value("MTF_GRAPHICS_PRESET"), "custom")) {
        cfg_set("MTF_GRAPHICS_PRESET", "custom");
        opt_save_soon();
    }
    opt_group(UI_MENU_HDR_GROUP);
    opt_toggle("MTF_HDR", UI_MENU_HDR, UI_MENU_HDR_DESC);
    opt_slider("MTF_HDR_PEAK_NITS", UI_MENU_HDR_PEAK, 400, 10000, UI_MENU_HDR_PEAK_DESC, 50, "%.0f");
    opt_slider("MTF_HDR_PAPER_WHITE", UI_MENU_HDR_GAME, 80, 500, UI_MENU_HDR_GAME_DESC, 5, "%.0f");
    opt_slider("MTF_HDR_UI_NITS", UI_MENU_HDR_UI, 80, 500, UI_MENU_HDR_UI_DESC, 5, "%.0f");
    rows_color();
    opt_end();
}

static void tab_game(float scale) {
    if (ImGui::BeginTabBar("##game_sub", ImGuiTabBarFlags_NoTabListScrollingButtons)) {
        char settings[64], saves[64];
        snprintf(settings, sizeof settings, "  %s  ###game_cfg", menu_text(UI_MENU_GAME_SETTINGS));
        snprintf(saves, sizeof saves, "  %s  ###game_saves", menu_text(UI_MENU_GAME_SAVES));
        if (ImGui::BeginTabItem(settings)) {
            opt_begin("##game", scale);
            opt_toggle("MTF_FRAME_QUEUE", UI_MENU_FRAME_QUEUE, UI_MENU_FRAME_QUEUE_DESC);
            row_game_lang();
            static const UiTextId mode[] = {UI_MENU_MODE_DOCKED, UI_MENU_MODE_HANDHELD};
            opt_choice("MTF_OPERATION_MODE", UI_MENU_OPERATION_MODE, mode, 2, UI_MENU_OPERATION_MODE_DESC);
            opt_toggle("MTF_ASSUME_FOCUS", UI_MENU_ASSUME_FOCUS, UI_MENU_ASSUME_FOCUS_DESC);
            opt_end();
            ImGui::EndTabItem();
        }
        if (ImGui::BeginTabItem(saves)) {
            opt_begin("##game_saves", scale);
            ImGui::TextWrapped("%s", menu_text(UI_MENU_SAVE_DESC));
            ImGui::Spacing();
            bool casual = achievements_is_casual() != 0;
            ImGui::TextColored(casual ? ImVec4(0.95f, 0.55f, 0.35f, 1) : ImVec4(0.45f, 0.88f, 0.55f, 1),
                               "%s", menu_text(casual ? UI_MENU_ACH_STATUS_CASUAL : UI_MENU_ACH_STATUS_RANKED));
            ImGui::Spacing();
            ImGui::Separator();
            ImGui::Spacing();

            char names[16][64];
            int tainted[16] = {0};
            int count = fs_save_profile_list(names, tainted, 16);
            const char *running = fs_save_profile_current();
            const char *selected = cfg_value("MTF_SAVE_PROFILE");
            for (int i = 0; i < count; i++) {
                ImGui::PushID(i);
                bool is_running = strcmp(names[i], running) == 0;
                bool is_sel = strcmp(names[i], selected) == 0;
                ImGui::AlignTextToFramePadding();
                ImGui::Text("%s", names[i]);
                ImGui::SameLine(0, 10 * scale);
                if (is_running) {
                    ImGui::TextColored(ImVec4(0.45f, 0.88f, 0.55f, 1), "[%s]", menu_text(UI_MENU_SAVE_ACTIVE));
                    ImGui::SameLine(0, 8 * scale);
                } else if (is_sel) {
                    ImGui::TextColored(ImVec4(0.93f, 0.76f, 0.33f, 1), "[%s]", menu_text(UI_MENU_SAVE_SELECTED));
                    ImGui::SameLine(0, 8 * scale);
                }
                ImGui::TextColored(tainted[i] ? ImVec4(0.95f, 0.55f, 0.35f, 1) : ImVec4(0.65f, 0.85f, 0.95f, 1),
                                   "(%s)", menu_text(tainted[i] ? UI_MENU_SAVE_TAINTED : UI_MENU_SAVE_CLEAN));
                if (!is_sel) {
                    ImGui::SameLine(0, 12 * scale);
                    if (ImGui::Button(menu_text(UI_MENU_SAVE_SELECT))) {
                        cfg_set("MTF_SAVE_PROFILE", names[i]);
                        opt_save_soon();
                        opt_note_restart();
                    }
                }
                if (strcmp(names[i], "default") != 0 && !is_running && !is_sel) {
                    ImGui::SameLine(0, 8 * scale);
                    if (ImGui::Button(menu_text(UI_MENU_SAVE_DELETE_BTN)))
                        fs_save_profile_delete(names[i]);
                }
                ImGui::PopID();
            }

            ImGui::Spacing();
            ImGui::Separator();
            ImGui::Spacing();
            static char new_name[48] = "multiplayer";
            ImGui::SetNextItemWidth(220 * scale);
            ImGui::InputText(menu_text(UI_MENU_SAVE_NAME_LABEL), new_name, sizeof new_name);
            ImGui::Spacing();
            if (ImGui::Button(menu_text(UI_MENU_SAVE_NEW_BTN), ImVec2(170 * scale, 0)) && new_name[0]) {
                if (fs_save_profile_create(new_name, 0)) {
                    cfg_set("MTF_SAVE_PROFILE", new_name);
                    opt_save_soon();
                    opt_note_restart();
                }
            }
            ImGui::SameLine(0, 10 * scale);
            if (ImGui::Button(menu_text(UI_MENU_SAVE_CLONE_BTN), ImVec2(170 * scale, 0)) && new_name[0]) {
                if (fs_save_profile_create(new_name, 1)) {
                    cfg_set("MTF_SAVE_PROFILE", new_name);
                    opt_save_soon();
                    opt_note_restart();
                }
            }
            opt_end();
            ImGui::EndTabItem();
        }
        ImGui::EndTabBar();
    }
}

static void tab_sound(float scale) {
    opt_begin("##sound", scale);
    {
        bool from_env = cfg_from_env("MTF_VOLUME") != 0;
        int vol = (int)lround(cfg_double("MTF_VOLUME"));
        if (vol < 0) vol = 0;
        if (vol > 100) vol = 100;
        int prev_vol = vol;

        ImGui::AlignTextToFramePadding();
        ImGui::TextUnformatted(menu_text(UI_MENU_VOLUME));
        if (from_env) {
            ImGui::SameLine();
            ImGui::TextDisabled("(%s)", menu_text(UI_MENU_SET_BY_ENV));
            ImGui::BeginDisabled();
        }
        float avail_w = ImGui::GetContentRegionAvail().x;
        float num_w = 72 * scale;
        float pct_w = ImGui::CalcTextSize("%").x + 8 * scale;
        float slider_w = avail_w - num_w - pct_w - 10 * scale;
        if (slider_w < 120 * scale) slider_w = 120 * scale;

        ImGui::PushStyleVar(ImGuiStyleVar_FrameRounding, 6 * scale);
        ImGui::SetNextItemWidth(slider_w);
        bool changed = ImGui::SliderInt("##vol_bar", &vol, 0, 100, "");
        ImGui::SameLine(0, 8 * scale);
        ImGui::SetNextItemWidth(num_w);
        if (ImGui::InputInt("##vol_num", &vol, 0, 0, ImGuiInputTextFlags_CharsDecimal)) changed = true;
        ImGui::SameLine(0, 6 * scale);
        ImGui::AlignTextToFramePadding();
        ImGui::TextUnformatted("%");
        ImGui::PopStyleVar();

        if (from_env) ImGui::EndDisabled();

        if (changed && !from_env) {
            if (vol < 0) vol = 0;
            if (vol > 100) vol = 100;
            if (vol != prev_vol) {
                char buf[16];
                snprintf(buf, sizeof buf, "%d", vol);
                cfg_set("MTF_VOLUME", buf);
                opt_save_soon();
            }
        }
        ImGui::Spacing();
    }
    static const UiTextId channels[] = {UI_MENU_CHANNELS_AUTO, UI_MENU_CHANNELS_STEREO, UI_MENU_CHANNELS_51};
    opt_choice("MTF_AUDIO_CHANNELS", UI_MENU_AUDIO_CHANNELS, channels, 3, UI_MENU_AUDIO_CHANNELS_DESC);
    opt_end();
}

// A confirmation is open (restart, reset): B and Esc close it, not the menu; L / R stay on the page.
static bool g_modal;

static void row_mp_player(int player, const char *key, UiTextId label, const InputPadList &pads) {
    const char *vals[2 + INPUT_MAX_PADS + 1];
    const char *names[2 + INPUT_MAX_PADS + 1];
    char pad_vals[INPUT_MAX_PADS][16];
    char pad_labels[INPUT_MAX_PADS][128];
    int n = 0;
    if (player == 0) {
        vals[n] = "auto";
        names[n++] = menu_text(UI_MENU_MP_AUTO);
    } else {
        vals[n] = "none";
        names[n++] = menu_text(UI_MENU_MP_NONE);
    }
    vals[n] = "keyboard";
    names[n++] = menu_text(UI_MENU_MP_KEYBOARD);
    for (int i = 0; i < INPUT_MAX_PADS; i++) {
        if (!pads.connected[i]) continue;
        snprintf(pad_vals[i], sizeof pad_vals[i], "pad:%d", i);
        snprintf(pad_labels[i], sizeof pad_labels[i], "%d: %s", i + 1, pads.names[i]);
        vals[n] = pad_vals[i];
        names[n++] = pad_labels[i];
    }
    opt_choice_list(key, label, vals, names, n, UI_MENU_MP_PLAYER_DESC, -1);
}

static void tab_controls(float scale) {
    InputPadList pads;
    input_list_pads(&pads);
    if (ImGui::BeginTabBar("##controls_players", ImGuiTabBarFlags_NoTabListScrollingButtons)) {
        char general[64];
        snprintf(general, sizeof general, "  %s  ###ctrl_general", menu_text(UI_MENU_GENERAL));
        if (ImGui::BeginTabItem(general)) {
            opt_begin("##controls_general", scale);
            opt_group(UI_MENU_TAB_MULTIPLAYER);
            static const UiTextId mp_modes[] = {UI_MENU_MP_INPUT_AUTO, UI_MENU_MP_INPUT_MANUAL};
            if (opt_choice("MTF_MULTIPLAYER_INPUT", UI_MENU_MP_INPUT, mp_modes, 2, UI_MENU_MP_INPUT_DESC))
                rt_log("input: multiplayer input %s (F1 -> Controls)",
                       cfg_bool("MTF_MULTIPLAYER_INPUT") ? "manual" : "auto");
            if (cfg_bool("MTF_MULTIPLAYER_INPUT")) {
                row_mp_player(0, "MTF_P1_INPUT", UI_MENU_MP_P1, pads);
                row_mp_player(1, "MTF_P2_INPUT", UI_MENU_MP_P2, pads);
                row_mp_player(2, "MTF_P3_INPUT", UI_MENU_MP_P3, pads);
                row_mp_player(3, "MTF_P4_INPUT", UI_MENU_MP_P4, pads);
            }
            opt_group(UI_MENU_CONTROLLER);
            static const UiTextId layout[] = {UI_MENU_PAD_LAYOUT_AUTO, UI_MENU_PAD_LAYOUT_POSITIONAL};
            opt_choice("MTF_PAD_LAYOUT", UI_MENU_PAD_LAYOUT, layout, 2, UI_MENU_PAD_LAYOUT_DESC);
            static const UiTextId icons[] = {UI_MENU_BUTTON_ICONS_AUTO, UI_MENU_BUTTON_ICONS_NINTENDO,
                                             UI_MENU_BUTTON_ICONS_XBOX, UI_MENU_BUTTON_ICONS_PS,
                                             UI_MENU_BUTTON_ICONS_KB};
            opt_choice("MTF_BUTTON_ICONS", UI_MENU_BUTTON_ICONS, icons, 5, UI_MENU_BUTTON_ICONS_DESC);
            opt_toggle("MTF_MOTION", UI_MENU_MOTION, UI_MENU_MOTION_DESC);
            opt_slider("MTF_RUMBLE_STRENGTH", UI_MENU_RUMBLE_STRENGTH, 0, 300,
                       UI_MENU_RUMBLE_STRENGTH_DESC, 10, "%.0f %%");
            opt_slider("MTF_RUMBLE_CURVE", UI_MENU_RUMBLE_CURVE, 0.2f, 1.5f,
                       UI_MENU_RUMBLE_CURVE_DESC, 0.05f, "%.2f");
            opt_group(UI_MENU_GROUP_STICKS);
            opt_slider("MTF_STICK_DEADZONE", UI_MENU_STICK_DEADZONE, 0, 50,
                       UI_MENU_STICK_DEADZONE_DESC, 1, "%.0f %%");
            opt_end();
            ImGui::EndTabItem();
        }
        static const UiTextId p_labels[4] = {UI_MENU_MP_P1, UI_MENU_MP_P2, UI_MENU_MP_P3, UI_MENU_MP_P4};
        static const char *const p_keys[4] = {"MTF_P1_INPUT", "MTF_P2_INPUT", "MTF_P3_INPUT", "MTF_P4_INPUT"};
        for (int p = 0; p < INPUT_MAX_PLAYERS; p++) {
            if (p > 0 && !input_player_connected(p)) continue;
            char ptab[64];
            snprintf(ptab, sizeof ptab, "  %s  ###ctrl_p%d", menu_text(p_labels[p]), p + 1);
            if (ImGui::BeginTabItem(ptab)) {
                bool use_pad = true;
                if (cfg_bool("MTF_MULTIPLAYER_INPUT")) {
                    const char *src = cfg_get(p_keys[p]);
                    if (src && !strcmp(src, "keyboard")) use_pad = false;
                    else if ((!src || !*src || !strcmp(src, "auto")) && p == 0) use_pad = pads.connected[0] != 0;
                } else if (p == 0) {
                    use_pad = pads.connected[0] != 0;
                }
                char page_id[32];
                snprintf(page_id, sizeof page_id, "##controls_p%d_%s", p + 1, use_pad ? "pad" : "kb");
                opt_begin(page_id, scale);
                binds_rows_player(scale, use_pad, p);
                opt_end();
                ImGui::EndTabItem();
            }
        }
        ImGui::EndTabBar();
    }
    binds_after_page();
}

static void tab_multiplayer(float scale) {
    StreamHostInfo info;
    stream_host_info(&info);
    static bool warn_open = false;
    static bool reveal_link = false;
    static uint64_t copied_until_ns = 0;

    ImGui::BeginChild("##mp_stream", ImVec2(0, -opt_bottom()), false);
    ImGui::TextColored(ImVec4(0.93f, 0.76f, 0.33f, 1), "Browser Streaming (Cloudflare / Local Host)");
    ImGui::TextWrapped("Hosts the game on this PC as Player 1 and streams video/audio to a browser link. "
                       "Remote players open the link in Chrome/Edge and automatically control Player 2-4.");
    ImGui::Spacing();

    float arrow_w = ImGui::GetFrameHeight();
    float label_start_x = ImGui::GetCursorPosX();
    float sel_label_w = label_start_x + fmaxf(ImGui::CalcTextSize("Stream Quality:").x,
                                              ImGui::CalcTextSize("Stream Codec:").x) + 18 * scale;
    static const char *q_vals[3] = {"performance", "balanced", "quality"};
    static const char *q_names[3] = {"Performance (540p, 2.2 Mbps)", "Balanced (720p, 4.5 Mbps)", "Quality (720p, 7.5 Mbps)"};
    static const char *c_vals[4] = {"auto", "av1", "h264", "vp8"};
    static const char *c_names[4] = {"Auto (Recommended)", "AV1 (GPU)", "H.264 (GPU)", "VP8 (CPU)"};
    float sel_box_w = 0;
    for (int i = 0; i < 3; i++) sel_box_w = fmaxf(sel_box_w, ImGui::CalcTextSize(q_names[i]).x);
    for (int i = 0; i < 4; i++) sel_box_w = fmaxf(sel_box_w, ImGui::CalcTextSize(c_names[i]).x);
    sel_box_w += 28 * scale;

    auto stream_selector = [&](const char *id, const char *label, const char *cfg_key,
                               const char *const *vals, const char *const *names,
                               const bool *avail, int count) {
        const char *cur = cfg_value(cfg_key);
        int idx = 0;
        for (int i = 0; i < count; i++) {
            if (!strcmp(cur, vals[i])) { idx = i; break; }
        }
        auto step_idx = [&](int dir) {
            for (int k = 1; k <= count; k++) {
                int ni = (idx + dir * k + count * 4) % count;
                if (!avail || avail[ni]) {
                    cfg_set(cfg_key, vals[ni]);
                    opt_save_tick(1);
                    break;
                }
            }
        };

        ImGui::PushID(id);
        ImGui::AlignTextToFramePadding();
        ImGui::TextUnformatted(label);
        ImGui::SameLine(sel_label_w);
        if (ImGui::Button("<", ImVec2(arrow_w, 0))) step_idx(-1);
        ImGui::SameLine(0, 4 * scale);
        char popup_id[64];
        snprintf(popup_id, sizeof popup_id, "##popup_%s", id);
        if (ImGui::Button(names[idx], ImVec2(sel_box_w, 0))) ImGui::OpenPopup(popup_id);
        if (ImGui::IsItemFocused()) {
            if (ImGui::IsKeyPressed(ImGuiKey_LeftArrow, false) || ImGui::IsKeyPressed(ImGuiKey_GamepadDpadLeft, false))
                step_idx(-1);
            if (ImGui::IsKeyPressed(ImGuiKey_RightArrow, false) || ImGui::IsKeyPressed(ImGuiKey_GamepadDpadRight, false))
                step_idx(1);
        }
        ImGui::SameLine(0, 4 * scale);
        if (ImGui::Button(">", ImVec2(arrow_w, 0))) step_idx(1);

        if (ImGui::BeginPopup(popup_id)) {
            for (int i = 0; i < count; i++) {
                bool ok = !avail || avail[i];
                if (!ok) ImGui::BeginDisabled();
                if (ImGui::Selectable(names[i], i == idx) && ok) {
                    cfg_set(cfg_key, vals[i]);
                    opt_save_tick(1);
                }
                if (!ok) ImGui::EndDisabled();
            }
            ImGui::EndPopup();
        }
        ImGui::PopID();
    };

    stream_selector("stream_quality", "Stream Quality:", "MTF_STREAM_QUALITY", q_vals, q_names, nullptr, 3);

    {
        int hw_mask = 0, active_c = 0;
        stream_host_codec_info(&hw_mask, &active_c);
        bool c_avail[4] = {true, (hw_mask & (1 << 2)) != 0, (hw_mask & (1 << 1)) != 0, true};
        stream_selector("stream_codec", "Stream Codec:", "MTF_STREAM_CODEC", c_vals, c_names, c_avail, 4);

        const char *act_name = active_c == 2 ? "AV1 (GPU)" : active_c == 1 ? "H.264 (GPU)" : "VP8 (CPU)";
        ImGui::AlignTextToFramePadding();
        ImGui::TextDisabled("Detected GPU encoders: AV1=%s, H.264=%s | Active: %s",
                            (hw_mask & (1 << 2)) ? "Yes" : "No",
                            (hw_mask & (1 << 1)) ? "Yes" : "No",
                            act_name);
        ImGui::SameLine(0, 14 * scale);

        // Vector Cloudflare cloud logo + status checkmark (or Install button)
        float h = ImGui::GetFrameHeight();
        float icon_w = 28 * scale;
        float check_w = info.cf_installed ? 18 * scale : 0;
        ImVec2 p = ImGui::GetCursorScreenPos();
        ImGui::Dummy(ImVec2(icon_w + check_w, h));
        if (ImGui::IsItemHovered())
            ImGui::SetTooltip("%s", info.cf_installed ? "cloudflared.exe installed" : "cloudflared.exe not installed");
        ImDrawList *dl = ImGui::GetWindowDrawList();
        ImU32 cf_col = info.cf_installed ? IM_COL32(243, 128, 32, 255) : IM_COL32(140, 140, 140, 200);
        float cy = p.y + h * 0.56f;
        float cx = p.x + 13 * scale;
        dl->AddCircleFilled(ImVec2(cx - 5 * scale, cy + 1 * scale), 4.5f * scale, cf_col);
        dl->AddCircleFilled(ImVec2(cx + 1 * scale, cy - 3 * scale), 6.0f * scale, cf_col);
        dl->AddCircleFilled(ImVec2(cx + 7 * scale, cy + 1.5f * scale), 4.0f * scale, cf_col);
        dl->AddRectFilled(ImVec2(cx - 5 * scale, cy + 1 * scale), ImVec2(cx + 7 * scale, cy + 5.5f * scale), cf_col);
        if (info.cf_installed) {
            ImU32 chk = IM_COL32(85, 220, 115, 255);
            float sx = p.x + icon_w + 2 * scale, sy = p.y + h * 0.52f;
            dl->AddLine(ImVec2(sx, sy), ImVec2(sx + 4 * scale, sy + 4 * scale), chk, 2.2f * scale);
            dl->AddLine(ImVec2(sx + 4 * scale, sy + 4 * scale), ImVec2(sx + 11 * scale, sy - 5 * scale), chk, 2.2f * scale);
        } else {
            ImGui::SameLine(0, 8 * scale);
            if (info.cf_installing) {
                ImGui::BeginDisabled();
                ImGui::Button("Installing cloudflared...");
                ImGui::EndDisabled();
            } else {
                if (ImGui::Button("Install Cloudflare")) stream_host_install_cloudflared();
            }
        }
        if (info.cf_install_msg[0]) ImGui::TextDisabled("%s", info.cf_install_msg);
        ImGui::Spacing();
    }

    if (info.state == STREAM_STATE_OFF) {
        reveal_link = false;
        const char *cf_lbl = "Cloudflare (WebSocket)";
        const char *rtc_lbl = "WebRTC (Low Latency UDP)";
        const char *loc_lbl = "Local Host";
        float pad_x = 28 * scale;
        float w_cf  = ImGui::CalcTextSize(cf_lbl).x + pad_x;
        float w_rtc = ImGui::CalcTextSize(rtc_lbl).x + pad_x;
        float w_loc = ImGui::CalcTextSize(loc_lbl).x + pad_x;

        if (!info.cf_installed) ImGui::BeginDisabled();
        if (ImGui::Button(cf_lbl, ImVec2(w_cf, 0))) stream_host_start_mode(STREAM_MODE_CLOUDFLARE);
        if (!info.cf_installed) ImGui::EndDisabled();

        ImGui::SameLine(0, 10 * scale);
        if (ImGui::Button(rtc_lbl, ImVec2(w_rtc, 0))) {
            if (info.cf_installed) {
                stream_host_start_mode(STREAM_MODE_WEBRTC);
            } else {
                warn_open = true;
                ImGui::OpenPopup("Privacy Warning##no_cf_warn");
            }
        }

        ImGui::SameLine(0, 10 * scale);
        if (ImGui::Button(loc_lbl, ImVec2(w_loc, 0))) {
            warn_open = true;
            ImGui::OpenPopup("Privacy Warning##no_cf_warn");
        }
    } else {
        if (ImGui::Button("Stop Streaming Server", ImVec2(240 * scale, 0))) {
            stream_host_stop();
            reveal_link = false;
        }
    }

    if (ImGui::BeginPopupModal("Privacy Warning##no_cf_warn", &warn_open, ImGuiWindowFlags_AlwaysAutoResize)) {
        g_modal = true;
        ImGui::PushTextWrapPos(480 * scale);
        ImGui::TextColored(ImVec4(0.95f, 0.45f, 0.35f, 1), "Warning: Local Host Mode");
        ImGui::Spacing();
        ImGui::TextWrapped("If you share your stream in Local Host mode (without Cloudflare), "
                           "your public IP address will be exposed to the connected players.\n\n"
                           "Use Cloudflare (WebSocket) or WebRTC to hide your IP behind a trycloudflare.com tunnel, "
                           "or click OK to start in Local Host mode anyway.");
        ImGui::PopTextWrapPos();
        ImGui::Spacing();
        if (ImGui::Button("OK", ImVec2(140 * scale, 0))) {
            stream_host_start_mode(0);
            warn_open = false;
            ImGui::CloseCurrentPopup();
        }
        ImGui::SameLine();
        if (ImGui::Button("Cancel", ImVec2(140 * scale, 0)) ||
            ImGui::IsKeyPressed(ImGuiKey_Escape, false) || ImGui::IsKeyPressed(ImGuiKey_GamepadFaceRight, false)) {
            warn_open = false;
            ImGui::CloseCurrentPopup();
        }
        ImGui::EndPopup();
    }

    ImGui::Spacing();
    ImGui::Separator();
    ImGui::Spacing();
    const char *st = info.state == STREAM_STATE_OFF        ? "Offline"
                   : info.state == STREAM_STATE_STARTING   ? (info.mode == STREAM_MODE_WEBRTC ? "Starting WebRTC + Cloudflare..." : "Starting Cloudflare tunnel...")
                   : info.state == STREAM_STATE_LIVE       ? (info.mode == STREAM_MODE_WEBRTC ? "Online (WebRTC UDP)" : "Online (Cloudflare WS)")
                   : info.state == STREAM_STATE_LOCAL_ONLY ? (info.mode == STREAM_MODE_WEBRTC ? "Online (WebRTC Local)" : "Online (Local Host)")
                                                           : "Error";
    ImGui::Text("Status: %s", st);
    if (info.state != STREAM_STATE_OFF) {
        ImGui::Text("Detail: %s", info.status_msg);
        ImGui::Text("Browser Players Connected: %d   |   Frames sent: %llu   |   Data sent: %.2f MiB",
                    info.clients, (unsigned long long)info.frames_sent, (double)info.bytes_sent / (1024.0 * 1024.0));
        ImGui::Spacing();
        // In Cloudflare mode, never show the local/IP link on screen; only show the active mode's link.
        const char *active_url = info.use_cf ? info.public_url : info.local_url;
        if (active_url && active_url[0]) {
            ImGui::Text("%s (click field to %s):",
                        info.use_cf ? "Cloudflare Link" : "Local Host Link",
                        reveal_link ? "hide" : "reveal");
            char shown[256];
            if (reveal_link) {
                snprintf(shown, sizeof(shown), "%s", active_url);
            } else {
                snprintf(shown, sizeof(shown), "%s", "**************************************** (hidden — click to reveal)");
            }
            ImGui::SetNextItemWidth(-180 * scale);
            ImGui::InputText("##stream_url", shown, sizeof(shown), ImGuiInputTextFlags_ReadOnly);
            if (ImGui::IsItemClicked()) reveal_link = !reveal_link;
            ImGui::SameLine();
            uint64_t now = plat_now_ns();
            const char *copy_lbl = now < copied_until_ns ? "Copied!" : "Copy Link";
            if (ImGui::Button(copy_lbl, ImVec2(160 * scale, 0))) {
                if (stream_copy_clipboard(active_url)) copied_until_ns = now + 2000000000ull;
            }
        } else if (info.use_cf) {
            ImGui::TextDisabled("Waiting for trycloudflare.com tunnel URL...");
        }
    }
    ImGui::EndChild();
}

static void tab_cheats(float scale) {
    static const char *pending_key = nullptr;
    bool tainted = fs_save_profile_is_tainted(NULL) != 0;

    ImGui::TextWrapped("%s", menu_text(UI_MENU_CHEATS_NOTE));
    if (tainted) {
        ImGui::Spacing();
        ImGui::TextColored(ImVec4(0.95f, 0.55f, 0.35f, 1), "%s", menu_text(UI_MENU_CHEATS_TAINTED_BANNER));
    }
    ImGui::Spacing();
    if (ImGui::Button(menu_text(UI_MENU_CHEATS_UNLOCK_ALL_BTN), ImVec2(200 * scale, 0))) {
        if (!tainted) {
            pending_key = "__ALL__";
            ImGui::OpenPopup("##cheat_warn");
        } else {
            cheats_set_all(1);
            opt_save_soon();
        }
    }
    ImGui::SameLine(0, 12 * scale);
    if (ImGui::Button(menu_text(UI_MENU_CHEATS_DISABLE_ALL_BTN), ImVec2(170 * scale, 0))) {
        cheats_set_all(0);
        opt_save_soon();
    }
    ImGui::Spacing();
    ImGui::Separator();
    ImGui::Spacing();

    opt_begin("##cheats", scale);
    static const struct { const char *key; UiTextId lbl, desc; } kCheats[] = {
        {"MTF_CHEAT_UNLOCK_CHARS", UI_MENU_CHEAT_CHARS, UI_MENU_CHEAT_CHARS_DESC},
        {"MTF_CHEAT_UNLOCK_COSTUMES", UI_MENU_CHEAT_COSTUMES, UI_MENU_CHEAT_COSTUMES_DESC},
        {"MTF_CHEAT_UNLOCK_RACKETS", UI_MENU_CHEAT_RACKETS, UI_MENU_CHEAT_RACKETS_DESC},
        {"MTF_CHEAT_UNLOCK_COURTS", UI_MENU_CHEAT_COURTS, UI_MENU_CHEAT_COURTS_DESC},
        {"MTF_CHEAT_UNLOCK_MODES", UI_MENU_CHEAT_MODES, UI_MENU_CHEAT_MODES_DESC},
    };
    for (const auto &c : kCheats) {
        if (opt_toggle(c.key, c.lbl, c.desc) && cfg_bool(c.key) && !tainted) {
            cfg_set(c.key, "0");
            pending_key = c.key;
            ImGui::OpenPopup("##cheat_warn");
        }
    }
    opt_end();

    ImGui::SetNextWindowSize(ImVec2(520 * scale, 0), ImGuiCond_Always);
    if (ImGui::BeginPopupModal("##cheat_warn", nullptr, ImGuiWindowFlags_NoTitleBar | ImGuiWindowFlags_AlwaysAutoResize | ImGuiWindowFlags_NoMove)) {
        g_modal = true;
        ImGui::TextColored(ImVec4(0.95f, 0.55f, 0.35f, 1), "%s", menu_text(UI_MENU_CHEATS_WARN_TITLE));
        ImGui::Spacing();
        ImGui::TextWrapped("%s", menu_text(UI_MENU_CHEATS_WARN_BODY));
        ImGui::Spacing();
        if (ImGui::Button(menu_text(UI_MENU_CHEATS_WARN_CONFIRM), ImVec2(200 * scale, 0))) {
            fs_save_profile_mark_tainted();
            achievements_notify_casual("Cheats enabled");
            if (pending_key && !strcmp(pending_key, "__ALL__")) cheats_set_all(1);
            else if (pending_key) cfg_set(pending_key, "1");
            opt_save_soon();
            pending_key = nullptr;
            ImGui::CloseCurrentPopup();
        }
        ImGui::SameLine(0, 12 * scale);
        if (ImGui::Button(menu_text(UI_MENU_CHEATS_WARN_CANCEL), ImVec2(140 * scale, 0))) {
            pending_key = nullptr;
            ImGui::CloseCurrentPopup();
        }
        ImGui::EndPopup();
    }
}

static void tab_menu(float scale) {
    opt_begin("##menu", scale);
    static const UiTextId langs[] = {UI_MENU_MENU_LANG_AUTO, UI_MENU_LANGNAME_EN, UI_MENU_LANGNAME_PT_BR};
    opt_choice("MTF_MENU_LANG", UI_MENU_MENU_LANG, langs, 3, UI_MENU_MENU_LANG_DESC);
    opt_end();
}

// ---- Advanced: the testing and troubleshooting keys, the bug report helpers and the reset of every setting

// A free-text key shown as Off (unset) / On (value set): On writes on_value, any set value reads as On.
static void row_set_or_not(const char *key, UiTextId label, UiTextId desc, const char *on_value) {
    const char *vals[] = {"", on_value}, *names[] = {menu_text(UI_MENU_OFF), menu_text(UI_MENU_ON)};
    opt_choice_list(key, label, vals, names, 2, desc, *cfg_value(key) ? 1 : 0);
}

static bool validation_layer_present(void) {
    static int have = -1;
    if (have < 0) {
        uint32_t n = 0;
        vkEnumerateInstanceLayerProperties(&n, nullptr);
        VkLayerProperties *l = (VkLayerProperties *)calloc(n ? n : 1, sizeof *l);
        if (l && vkEnumerateInstanceLayerProperties(&n, l) >= 0)
            for (uint32_t i = 0; i < n && have <= 0; i++) have = !strcmp(l[i].layerName, "VK_LAYER_KHRONOS_validation");
        free(l);
        if (have < 0) have = 0;
    }
    return have != 0;
}

// Every setting the menu shows back to its default (the environment's keys stay), written to mtf.ini.
static void reset_all(void) {
    const char *keys[128];
    int n = 0;
    bool restart = false;
    for (const CfgMeta *m; n < 128 && (m = cfg_meta_at(n)); n++) {
        keys[n] = m->key;
        char name[80];
        snprintf(name, sizeof name, "MTF_%s", m->key);
        const char *v = cfg_get(name);
        restart |= !m->live && v && *v && !cfg_from_env(name);
    }
    int done = cfg_reset(keys, n);
    if (restart) opt_note_restart();
    opt_save_soon();
    rt_log("menu: reset %d settings to their defaults", done);
}

// A button's result shown in its value for a few seconds: 1 done (done_text), -1 failed.
struct ActionNote { uint64_t until; int result; };

static const char *action_value(const ActionNote &a, UiTextId done_text) {
    if (!a.result || plat_now_ns() > a.until) return "";
    return menu_text(a.result > 0 ? done_text : UI_MENU_ACTION_FAILED);
}

static void action_done(ActionNote &a, bool ok) { a = {plat_now_ns() + 3000000000ull, ok ? 1 : -1}; }

// The folder of this run's log, opened in the file manager.
static bool open_log_folder(void) {
    char dir[1024];
    snprintf(dir, sizeof dir, "%s", rt_log_file());
    char *cut = strrchr(dir, '/'), *bs = strrchr(dir, '\\');
    if (bs > cut) cut = bs;
    if (!cut) return false;
    *cut = 0;
#ifdef _WIN32
    wchar_t w[1024];
    if (!MultiByteToWideChar(CP_UTF8, 0, dir, -1, w, 1024)) return false;
    return (INT_PTR)ShellExecuteW(NULL, L"open", w, NULL, NULL, SW_SHOWNORMAL) > 32;
#else
    return false;
#endif
}

// What a bug report needs first: the port and game versions, the GPU, and every setting that has a value.
static bool copy_system_info(void) {
    static char text[8192];
    int n = snprintf(text, sizeof text, "MTF Recomp %s, game 1.1.1\n", rt_port_version);
    for (int i = 0; i < g_gpu_n && n < (int)sizeof text; i++)
        n += snprintf(text + n, sizeof text - n, "GPU %d: %s\n", i, g_gpu_names[i]);
    unsigned out[2], scene[2];
    res_sizes(out, scene);
    if (n < (int)sizeof text && out[0])
        n += snprintf(text + n, sizeof text - n, "output %ux%u, scene %ux%u\n", out[0], out[1], scene[0], scene[1]);
    for (int i = 0; n < (int)sizeof text; i++) {
        const CfgMeta *m = cfg_meta_at(i);
        if (!m) break;
        char key[80];
        snprintf(key, sizeof key, "MTF_%s", m->key);
        const char *v = cfg_get(key);
        if (v && *v) n += snprintf(text + n, sizeof text - n, "%s = %s%s\n", m->key, v, cfg_from_env(key) ? " (env)" : "");
    }
    return SDL_SetClipboardText(text);
}

static void tab_advanced(float scale) {
    static ActionNote copy_note, log_note;
    opt_begin("##advanced", scale);
    opt_text(UI_MENU_ADV_WARNING, true);

    opt_group(UI_MENU_GROUP_SCHED);
    static const UiTextId preempt[] = {UI_MENU_PREEMPT_OFF, UI_MENU_PREEMPT_ON, UI_MENU_PREEMPT_INHERIT};   // 0|1|2
    opt_choice("MTF_ASYNC_PREEMPT", UI_MENU_ASYNC_PREEMPT, preempt, 3, UI_MENU_ASYNC_PREEMPT_DESC);
    opt_toggle("MTF_REPLAY_ASYNC", UI_MENU_REPLAY_ASYNC, UI_MENU_REPLAY_ASYNC_DESC);
    {
        const char *rt_vals[] = {"", "0", "2", "4", "6", "8"};
        const char *rt_names[] = {menu_text(UI_MENU_AUTO), menu_text(UI_MENU_OFF), "2", "4", "6", "8"};
        opt_choice_list("MTF_REPLAY_THREADS", UI_MENU_REPLAY_THREADS, rt_vals, rt_names, 6, UI_MENU_REPLAY_THREADS_DESC);
    }
    opt_toggle("MTF_TIMER_1MS", UI_MENU_TIMER_1MS, UI_MENU_TIMER_1MS_DESC);

    opt_group(UI_MENU_GROUP_SHADERS);
    static const UiTextId skip[] = {UI_MENU_PIPE_SKIP_STRICT, UI_MENU_PIPE_SKIP_ANY, UI_MENU_PIPE_SKIP_FULLSCREEN};
    opt_choice("MTF_PIPE_SKIP", UI_MENU_PIPE_SKIP, skip, 3, UI_MENU_PIPE_SKIP_DESC);
    opt_toggle("MTF_PIPE_PREBUILD", UI_MENU_PIPE_PREBUILD, UI_MENU_PIPE_PREBUILD_DESC);
    opt_toggle("MTF_GPL", UI_MENU_GPL, UI_MENU_GPL_DESC);

    opt_group(UI_MENU_GROUP_TEXMEM);
    static const UiTextId astc[] = {UI_MENU_ASTC_AUTO, UI_MENU_ASTC_GPU, UI_MENU_ASTC_NATIVE, UI_MENU_ASTC_CPU};
    opt_choice("MTF_ASTC", UI_MENU_ASTC, astc, 4, UI_MENU_ASTC_DESC);
    static const UiTextId mem[] = {UI_MENU_MEMORY_AUTO, UI_MENU_MEMORY_IMPORT, UI_MENU_MEMORY_MIRROR,
                                   UI_MENU_MEMORY_VERIFY};
    opt_choice("MTF_MEMORY", UI_MENU_MEMORY, mem, 4, UI_MENU_MEMORY_DESC);
    opt_toggle("MTF_VRAM_HEADROOM", UI_MENU_VRAM_HEADROOM, UI_MENU_VRAM_HEADROOM_DESC);
    opt_toggle("MTF_HEAP_LAZY", UI_MENU_HEAP_LAZY, UI_MENU_HEAP_LAZY_DESC);
    static const UiTextId sparse[] = {UI_MENU_AUTO, UI_MENU_OFF, UI_MENU_ON};
    opt_choice("MTF_SPARSE_MIRROR_COPY", UI_MENU_SPARSE_MIRROR, sparse, 3, UI_MENU_SPARSE_MIRROR_DESC);
    opt_toggle("MTF_TEX_ALIAS", UI_MENU_TEX_ALIAS, UI_MENU_TEX_ALIAS_DESC);
    opt_slider("MTF_TEX_VRAM_PRESSURE", UI_MENU_TEX_VRAM_PRESSURE, 0, 100, UI_MENU_TEX_VRAM_PRESSURE_DESC, 1, "%.0f%%");
    static const UiTextId astc_bc[] = {UI_MENU_AUTO, UI_MENU_OFF, UI_MENU_ON};   // unset, 0, 1
    opt_choice("MTF_ASTC_BC", UI_MENU_ASTC_BC, astc_bc, 3, UI_MENU_ASTC_BC_DESC);

    opt_group(UI_MENU_GROUP_FIXES);
    opt_toggle("MTF_FIX_C0", UI_MENU_FIX_C0, UI_MENU_FIX_C0_DESC);
    opt_toggle("MTF_FIX_ZERO", UI_MENU_FIX_ZERO, UI_MENU_FIX_ZERO_DESC);
    opt_toggle("MTF_BIND_SKIP", UI_MENU_BIND_SKIP, UI_MENU_BIND_SKIP_DESC);
    opt_toggle("MTF_SHADER_MEMO", UI_MENU_SHADER_MEMO, UI_MENU_SHADER_MEMO_DESC);
    opt_toggle("MTF_PIPE_MEMO", UI_MENU_PIPE_MEMO, UI_MENU_PIPE_MEMO_DESC);
    opt_toggle("MTF_TEX_MEMO", UI_MENU_TEX_MEMO, UI_MENU_TEX_MEMO_DESC);
    opt_toggle("MTF_DESC_TEMPLATE", UI_MENU_DESC_TEMPLATE, UI_MENU_DESC_TEMPLATE_DESC);
    opt_toggle("MTF_PUSH_SKIP", UI_MENU_PUSH_SKIP, UI_MENU_PUSH_SKIP_DESC);
    opt_slider("MTF_SPLIT_DRAWS", UI_MENU_SPLIT_DRAWS, 0, 1000, UI_MENU_SPLIT_DRAWS_DESC, 8, "%.0f");

    opt_group(UI_MENU_GROUP_VULKAN);
    if (!validation_layer_present() && !cfg_bool("MTF_VK_VALIDATION")) opt_disable_next(UI_MENU_VK_VALIDATION_MISSING);
    opt_toggle("MTF_VK_VALIDATION", UI_MENU_VK_VALIDATION, UI_MENU_VK_VALIDATION_DESC);
    static const UiTextId dyn[] = {UI_MENU_AUTO, UI_MENU_OFF, UI_MENU_ON};   // unset, 0, 1
    opt_choice("MTF_VK_DYN_VERTEX", UI_MENU_VK_DYN_VERTEX, dyn, 3, UI_MENU_VK_DYN_VERTEX_DESC);
    opt_choice("MTF_VK_DYN_A2C", UI_MENU_VK_DYN_A2C, dyn, 3, UI_MENU_VK_DYN_A2C_DESC);
    opt_toggle("MTF_VK_SUBGROUP_PIN", UI_MENU_VK_SUBGROUP_PIN, UI_MENU_VK_SUBGROUP_PIN_DESC);
    static const UiTextId nan_guard[] = {UI_MENU_OFF, UI_MENU_NAN_ZERO, UI_MENU_NAN_MARK};
    opt_choice("MTF_NAN_GUARD", UI_MENU_NAN_GUARD, nan_guard, 3, UI_MENU_NAN_GUARD_DESC);

    opt_group(UI_MENU_GROUP_DIAG);
    row_set_or_not("MTF_TRACE", UI_MENU_TRACE, UI_MENU_TRACE_DESC, "perf");
    if (opt_button("##open_log", UI_MENU_OPEN_LOG, UI_MENU_OPEN_LOG_DESC, action_value(log_note, UI_MENU_OPEN_LOG)))
        if (!open_log_folder()) action_done(log_note, false);   // success shows as the opened folder
    if (opt_button("##copy_info", UI_MENU_COPY_INFO, UI_MENU_COPY_INFO_DESC, action_value(copy_note, UI_MENU_COPY_INFO_DONE)))
        action_done(copy_note, copy_system_info());
    bool ask = opt_button("##reset", UI_MENU_RESET, UI_MENU_RESET_DESC);
    opt_end();
    if (ask) ImGui::OpenPopup("##reset_confirm");   // at the level BeginPopupModal looks it up

    // the confirmation, over the menu; Cancel has the cursor first
    ImGui::SetNextWindowPos(ImGui::GetMainViewport()->GetCenter(), ImGuiCond_Always, ImVec2(0.5f, 0.5f));
    if (ImGui::BeginPopupModal("##reset_confirm", nullptr, ImGuiWindowFlags_NoDecoration | ImGuiWindowFlags_AlwaysAutoResize)) {
        g_modal = true;
        ImGui::TextUnformatted(menu_text(UI_MENU_RESET_CONFIRM));
        ImGui::Spacing();
        const char *yes = menu_text(UI_MENU_RESET_YES), *no = menu_text(UI_MENU_RESET_NO);
        const ImGuiStyle &st = ImGui::GetStyle();
        float bw = fmaxf(ImGui::CalcTextSize(yes).x, ImGui::CalcTextSize(no).x) + st.FramePadding.x * 4;
        bool close = false;
        if (ImGui::Button(no, ImVec2(bw, 0))) close = true;
        if (ImGui::IsWindowAppearing()) ImGui::SetItemDefaultFocus();
        ImGui::SameLine();
        if (ImGui::Button(yes, ImVec2(bw, 0))) {
            reset_all();
            close = true;
        }
        if (ImGui::IsKeyPressed(ImGuiKey_Escape, false) || ImGui::IsKeyPressed(ImGuiKey_GamepadFaceRight, false))
            close = true;
        if (close) {
            ImGui::CloseCurrentPopup();
            opt_focus_key("##reset");   // back on the row it came from
        }
        ImGui::EndPopup();
    }
}

// The confirmation of "Restart now", over the menu; Cancel has the cursor first. Restart writes mtf.ini, then closes
// the game as Quit does and starts it again (gfx_window_request_restart); the game stays when mtf.ini cannot be written.
static void restart_confirm(void) {
    ImGui::SetNextWindowPos(ImGui::GetMainViewport()->GetCenter(), ImGuiCond_Always, ImVec2(0.5f, 0.5f));
    if (!ImGui::BeginPopupModal("##restart_confirm", nullptr, ImGuiWindowFlags_NoDecoration | ImGuiWindowFlags_AlwaysAutoResize))
        return;
    g_modal = true;
    ImGui::TextUnformatted(menu_text(UI_MENU_RESTART_CONFIRM));
    if (!cfg_last_save_ok()) ImGui::TextColored(ImVec4(0.95f, 0.45f, 0.35f, 1), "%s", menu_text(UI_MENU_SAVE_FAILED));
    ImGui::Spacing();
    const char *yes = menu_text(UI_MENU_RESTART_YES), *no = menu_text(UI_MENU_RESET_NO);
    const ImGuiStyle &st = ImGui::GetStyle();
    float bw = fmaxf(ImGui::CalcTextSize(yes).x, ImGui::CalcTextSize(no).x) + st.FramePadding.x * 4;
    bool close = ImGui::Button(no, ImVec2(bw, 0));
    if (ImGui::IsWindowAppearing()) ImGui::SetItemDefaultFocus();
    ImGui::SameLine();
    if (ImGui::Button(yes, ImVec2(bw, 0)) && cfg_save()) gfx_window_request_restart();
    if (ImGui::IsKeyPressed(ImGuiKey_Escape, false) || ImGui::IsKeyPressed(ImGuiKey_GamepadFaceRight, false))
        close = true;
    if (close) ImGui::CloseCurrentPopup();
    ImGui::EndPopup();
}

static const UiTextId kTabNames[TAB_COUNT] = {UI_MENU_TAB_SCREEN,   UI_MENU_TAB_GRAPHICS,    UI_MENU_TAB_GAME,
                                              UI_MENU_TAB_SOUND,    UI_MENU_TAB_CONTROLS,    UI_MENU_TAB_MULTIPLAYER,
                                              UI_MENU_TAB_MODS,     UI_MENU_TAB_CHEATS,      UI_MENU_TAB_MENU,
                                              UI_MENU_TAB_ADVANCED};
static int g_tab;               // the tab shown
static int g_tab_request = -1;  // select this tab at the next layout; -1 none
static int g_focus_page = -1;   // the page whose first row takes the cursor at its next layout

static void open_core_page(const char *core_page) {
    if (!core_page) return;
    if (!strcmp(core_page, "core:mods")) g_tab_request = TAB_MODS;
    else if (!strcmp(core_page, "core:settings/graphics")) g_tab_request = TAB_GRAPHICS;
    else if (!strcmp(core_page, "core:settings/game")) g_tab_request = TAB_GAME;
    else if (!strcmp(core_page, "core:settings/sound")) g_tab_request = TAB_SOUND;
    else if (!strcmp(core_page, "core:settings/controls")) g_tab_request = TAB_CONTROLS;
    else if (!strcmp(core_page, "core:settings/advanced")) g_tab_request = TAB_ADVANCED;
    else if (!strncmp(core_page, "core:settings", 13)) g_tab_request = TAB_SCREEN;
    set_open(1);
}

// ---- the window: title, tabs (L / R or Q / E switch), the page, and the bottom row with "Restart now" (after a change
// read at start), "Continue" and "Quit game". B on the gamepad and Esc close it.
static void layout_menu(uint32_t w, uint32_t h, float scale) {
    ImGui::GetBackgroundDrawList()->AddRectFilled(ImVec2(0, 0), ImVec2((float)w, (float)h), IM_COL32(0, 0, 0, 120));
    float ww = fminf(w * 0.88f, 1400 * scale), wh = fminf(h * 0.86f, 820 * scale);
    ImGui::SetNextWindowPos(ImVec2(w * 0.5f, h * 0.5f), ImGuiCond_Always, ImVec2(0.5f, 0.5f));
    ImGui::SetNextWindowSize(ImVec2(ww, wh), ImGuiCond_Always);
    ImGui::Begin("##menu", nullptr, ImGuiWindowFlags_NoDecoration | ImGuiWindowFlags_NoMove | ImGuiWindowFlags_NoSavedSettings);
    ImGui::TextColored(ImVec4(0.93f, 0.76f, 0.33f, 1), "%s", menu_text(UI_MENU_TITLE));
    // the port version and the game update, right-aligned on the title line: what a bug report needs first
    char version[96];
    snprintf(version, sizeof version, menu_text(UI_MENU_VERSION), rt_port_version, "1.1.1");
    ImGui::SameLine(ImGui::GetWindowWidth() - ImGui::GetStyle().WindowPadding.x - ImGui::CalcTextSize(version).x);
    ImGui::TextDisabled("%s", version);

    UpdateInfo upd{};
    if (update_check_status(&upd)) {
        if (upd.state == UPDATE_STATE_DOWNLOADING) {
            float done_mb = (float)upd.bytes_done / (1024.0f * 1024.0f);
            float tot_mb = upd.bytes_total ? (float)upd.bytes_total / (1024.0f * 1024.0f) : 0.0f;
            float frac = upd.bytes_total ? (float)upd.bytes_done / (float)upd.bytes_total : 0.0f;
            char pmsg[96];
            snprintf(pmsg, sizeof pmsg, menu_text(UI_MENU_UPDATE_DOWNLOADING), done_mb, tot_mb);
            ImGui::ProgressBar(frac, ImVec2(280.0f * scale, 0.0f), pmsg);
        } else if (upd.state == UPDATE_STATE_APPLYING) {
            ImGui::TextColored(ImVec4(0.95f, 0.78f, 0.25f, 1.0f), "%s", menu_text(UI_MENU_UPDATE_APPLYING));
        } else if (upd.state == UPDATE_STATE_ERROR) {
            ImGui::TextColored(ImVec4(0.95f, 0.35f, 0.35f, 1.0f), "%s", upd.error[0] ? upd.error : "Update failed.");
            ImGui::SameLine();
            if (ImGui::SmallButton(menu_text(UI_MENU_UPDATE_BROWSER))) update_check_open_url();
        } else {
            char msg[128];
            snprintf(msg, sizeof msg, menu_text(UI_MENU_UPDATE_REMINDER), upd.tag, rt_port_version);
            ImGui::TextColored(ImVec4(0.95f, 0.78f, 0.25f, 1.0f), "%s", msg);
            ImGui::SameLine();
            if (update_check_can_install()) {
                if (ImGui::SmallButton(menu_text(UI_MENU_UPDATE_NOW))) update_check_start_install();
            } else {
                if (ImGui::SmallButton(menu_text(UI_MENU_UPDATE_DOWNLOAD))) update_check_open_url();
            }
        }
    }

    int extra_tabs = ui_mods_extra_tab_count();
    int total_tabs = TAB_COUNT + extra_tabs;
    int step = g_modal || binds_modal() || ImGui::GetIO().WantTextInput                                ? 0
             : ImGui::IsKeyPressed(ImGuiKey_GamepadR1, false) || ImGui::IsKeyPressed(ImGuiKey_E, false) ? 1
             : ImGui::IsKeyPressed(ImGuiKey_GamepadL1, false) || ImGui::IsKeyPressed(ImGuiKey_Q, false) ? -1
                                                                                                        : 0;
    if (step) g_tab_request = (g_tab + step + total_tabs) % total_tabs;
    if (g_tab_request >= 0) g_focus_page = g_tab_request;   // the new page's first row takes the cursor
    bool was_modal = g_modal || binds_modal();
    g_modal = false;

    const ImGuiStyle &st = ImGui::GetStyle();
    float bottom = ImGui::GetFrameHeight() + st.ItemSpacing.y * 2;
    if (ImGui::BeginTabBar("##tabs", ImGuiTabBarFlags_NoTabListScrollingButtons)) {
        for (int k = 0; k < TAB_COUNT; k++) {
            char label[128];
            snprintf(label, sizeof label, "  %s  ###tab%d", menu_text(kTabNames[k]), k);   // the id stays per language
            if (!ImGui::BeginTabItem(label, nullptr, g_tab_request == k ? ImGuiTabItemFlags_SetSelected : 0)) continue;
            g_tab = k;
            if (g_focus_page == k) {
                opt_focus_first();
                g_focus_page = -1;
            }
            ImGui::Spacing();
            opt_reserve_bottom(bottom);
            switch (k) {
            case TAB_SCREEN: tab_screen(scale); break;
            case TAB_GRAPHICS: tab_graphics(scale); break;
            case TAB_GAME: tab_game(scale); break;
            case TAB_SOUND: tab_sound(scale); break;
            case TAB_CONTROLS: tab_controls(scale); break;
            case TAB_MULTIPLAYER: tab_multiplayer(scale); break;
            case TAB_MODS: ui_mods_draw_tab_mods(scale); break;
            case TAB_CHEATS: tab_cheats(scale); break;
            case TAB_MENU: tab_menu(scale); break;
            case TAB_ADVANCED: tab_advanced(scale); break;
            }
            ImGui::EndTabItem();
        }
        for (int e = 0; e < extra_tabs; e++) {
            int k = TAB_COUNT + e;
            char label[192];
            ui_mods_extra_tab_label(e, label, sizeof label);
            if (!ImGui::BeginTabItem(label, nullptr, g_tab_request == k ? ImGuiTabItemFlags_SetSelected : 0)) continue;
            g_tab = k;
            g_focus_page = -1;
            ImGui::Spacing();
            ui_mods_draw_extra_tab(e, scale);
            ImGui::EndTabItem();
        }
        g_tab_request = -1;
        ImGui::EndTabBar();
    }

    // bottom row: the save status on the left, the buttons on the right
    ImGui::Spacing();
    float y = ImGui::GetCursorPosY();
    bool restart = opt_restart_needed();
    if (!cfg_last_save_ok()) {   // stays until a save succeeds; the settings hold for the session
        ImGui::SetCursorPosY(y + st.FramePadding.y);
        ImGui::TextColored(ImVec4(0.95f, 0.45f, 0.35f, 1), "%s", menu_text(UI_MENU_SAVE_FAILED));
    } else if (restart) {
        ImGui::SetCursorPosY(y + st.FramePadding.y);
        ImGui::TextColored(ImVec4(0.93f, 0.76f, 0.33f, 1), "%s", menu_text(UI_MENU_RESTART_PENDING));
    }
    const char *cont = menu_text(UI_MENU_CONTINUE), *quit = menu_text(UI_MENU_QUIT), *now = menu_text(UI_MENU_RESTART);
    float bw = fmaxf(fmaxf(ImGui::CalcTextSize(cont).x, ImGui::CalcTextSize(quit).x), ImGui::CalcTextSize(now).x) +
               st.FramePadding.x * 4;
    int buttons = restart ? 3 : 2;
    ImGui::SetCursorPos(ImVec2(ImGui::GetWindowWidth() - st.WindowPadding.x - bw * buttons - st.ItemSpacing.x * (buttons - 1), y));
    if (restart) {
        if (ImGui::Button(now, ImVec2(bw, 0))) ImGui::OpenPopup("##restart_confirm");
        ImGui::SameLine();
    }
    if (ImGui::Button(cont, ImVec2(bw, 0))) set_open(0);
    ImGui::SameLine();
    if (ImGui::Button(quit, ImVec2(bw, 0))) {
        opt_save_tick(1);
        gfx_window_request_close();
    }
    restart_confirm();
    int mods_modal = 0;
    ui_mods_draw_overlays(w, h, scale, 1, &mods_modal);
    if (mods_modal) g_modal = true;
    if (!was_modal && !g_modal &&
        (ImGui::IsKeyPressed(ImGuiKey_Escape, false) || ImGui::IsKeyPressed(ImGuiKey_GamepadFaceRight, false)))
        set_open(0);
    ImGui::End();
}

static int g_save_pending;   // a changed setting still waits for its write to mtf.ini (opt_save_tick)

// ---- the performance overlay (MTF_PERF_OVERLAY), in the top right corner. "fps": the frame rate over the presents of
// the last half second. "full": a panel of perfmon.c's numbers, in the style of SavageWindRecomp's perf_overlay_draw
// (menu.mm): the machine's load and temperatures, the frame rate and frame times with a graph, the render thread's waits.
// Off, it costs a cfg_version load per present.
static unsigned g_perf_ver = ~0u;
static int g_perf_mode;   // 0 off, 1 fps, 2 full
static uint64_t g_perf_last_ns, g_perf_win_ns;
static int g_perf_frames;
static char g_perf_text[96];

static int perf_mode_of(const char *s) { return !strcmp(s, "full") ? 2 : !strcmp(s, "fps") ? 1 : 0; }

// The device the game renders on, for perfmon's GPU counters (by LUID), NVML (by name) and ADL (by PCI bus, else
// name); once, before full mode.
static void perf_gpu_once(const MenuTarget *t) {
    static bool done;
    if (done) return;
    done = true;
    uint32_t ne = 0;
    vkEnumerateDeviceExtensionProperties(t->phys, NULL, &ne, NULL);
    VkExtensionProperties *ep = (VkExtensionProperties *)calloc(ne ? ne : 1, sizeof *ep);
    bool has_bus = false;
    if (ep && vkEnumerateDeviceExtensionProperties(t->phys, NULL, &ne, ep) >= 0)
        for (uint32_t i = 0; i < ne && !has_bus; i++) has_bus = !strcmp(ep[i].extensionName, VK_EXT_PCI_BUS_INFO_EXTENSION_NAME);
    free(ep);
    VkPhysicalDevicePCIBusInfoPropertiesEXT bus = {VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_PCI_BUS_INFO_PROPERTIES_EXT};
    VkPhysicalDeviceIDProperties id = {VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_ID_PROPERTIES, has_bus ? &bus : nullptr};
    VkPhysicalDeviceProperties2 p2 = {VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_PROPERTIES_2, &id};
    vkGetPhysicalDeviceProperties2(t->phys, &p2);
    VkPhysicalDeviceMemoryProperties mp;
    vkGetPhysicalDeviceMemoryProperties(t->phys, &mp);
    uint64_t vram = 0;
    for (uint32_t h = 0; h < mp.memoryHeapCount; h++)
        if (mp.memoryHeaps[h].flags & VK_MEMORY_HEAP_DEVICE_LOCAL_BIT) vram += mp.memoryHeaps[h].size;
    perfmon_set_gpu(p2.properties.deviceName, id.deviceLUIDValid ? id.deviceLUID : NULL, has_bus ? (int)bus.pciBus : -1,
                    (float)(vram >> 20));
}

static void perf_tick(uint64_t now, const MenuTarget *t) {
    if (cfg_version() != g_perf_ver) {
        g_perf_ver = cfg_version();
        int m = perf_mode_of(cfg_value("MTF_PERF_OVERLAY"));
        if (m != g_perf_mode) {
            g_perf_last_ns = 0, g_perf_text[0] = 0;
            if (m == 2) perf_gpu_once(t);
            perfmon_mode(m);
        }
        g_perf_mode = m;
    }
    if (g_perf_mode != 1) return;
    uint64_t d = now - g_perf_last_ns;
    if (!g_perf_last_ns || d > 2000000000ull) {   // first frame, or a stall the window should not average in
        g_perf_win_ns = 0;
        g_perf_frames = 0;
    } else {
        g_perf_win_ns += d;
        g_perf_frames++;
        if (g_perf_win_ns >= 500000000ull) {
            snprintf(g_perf_text, sizeof g_perf_text, menu_text(UI_PERF_LINE_FPS), g_perf_frames * 1e9 / g_perf_win_ns);
            g_perf_win_ns = 0;
            g_perf_frames = 0;
        }
    }
    g_perf_last_ns = now;
}

// The panel keeps its width while the numbers change: every column is as wide as the widest text it can show, measured
// on samples of 8s (Roboto's digits share one width), and the numbers are right-aligned in it.
struct PerfCol { UiTextId fmt; float sample; };

static float perf_text_w(UiTextId fmt, float v) {
    char b[64];
    snprintf(b, sizeof b, menu_text(fmt), v);
    return ImGui::CalcTextSize(b).x;
}

// A fixed column as wide as the widest of the formats (with their samples) and labels given.
static void perf_column(const char *id, const PerfCol *cols, int n, const UiTextId *labels = nullptr, int nl = 0) {
    float w = ImGui::CalcTextSize(menu_text(UI_MENU_OV_NONE)).x;
    for (int i = 0; i < n; i++) w = fmaxf(w, perf_text_w(cols[i].fmt, cols[i].sample));
    for (int i = 0; i < nl; i++) w = fmaxf(w, ImGui::CalcTextSize(menu_text(labels[i])).x);
    ImGui::TableSetupColumn(id, ImGuiTableColumnFlags_WidthFixed, w);
}

static void perf_right(const char *s, bool dim) {
    float pad = ImGui::GetContentRegionAvail().x - ImGui::CalcTextSize(s).x;
    if (pad > 0) ImGui::SetCursorPosX(ImGui::GetCursorPosX() + pad);
    if (dim) ImGui::TextDisabled("%s", s);
    else ImGui::TextUnformatted(s);
}

// One cell of the full panel's table: fmt (a catalog format, one number) with v, or "-" when the machine gives none.
static void perf_cell(UiTextId fmt, float v) {
    ImGui::TableNextColumn();
    if (v < 0) return perf_right(menu_text(UI_MENU_OV_NONE), true);
    char b[64];
    snprintf(b, sizeof b, menu_text(fmt), v);
    perf_right(b, false);
}

static void perf_label(UiTextId label, const ImVec4 &c) {
    ImGui::TableNextColumn();
    ImGui::TextColored(c, "%s", menu_text(label));
}

static float perf_gb(float mb) { return mb < 0 ? -1 : mb / 1024; }

static const char *present_name(const char *mode) {
    static const struct { const char *mode; UiTextId name; } names[] = {
        {"mailbox", UI_MENU_PRESENT_MAILBOX}, {"fifo", UI_MENU_PRESENT_VSYNC}, {"immediate", UI_MENU_PRESENT_IMMEDIATE},
    };
    for (const auto &n : names)
        if (!strcmp(n.mode, mode)) return menu_text(n.name);
    return nullptr;
}

// The picture lines: the window, the game image the present shows and the 3D scene it holds (ov_resolution.c), how the
// present scales the image to the window (gfx_present.c, the last present), the frame limit and the presentation mode
// in use.
static void perf_picture(const MenuTarget *t, const ImVec4 &c) {
    unsigned out[2], scene[2];
    res_sizes(out, scene);
    if (!scene[0]) scene[0] = out[0], scene[1] = out[1];   // the game's own share: the targets the game asked for
    char v[6][64];
    snprintf(v[0], sizeof v[0], menu_text(UI_MENU_OV_FMT_SIZE), t->width, t->height);
    snprintf(v[1], sizeof v[1], menu_text(UI_MENU_OV_FMT_SIZE), (unsigned)t->image_w, (unsigned)t->image_h);
    snprintf(v[2], sizeof v[2], menu_text(UI_MENU_OV_FMT_SCENE), scene[0], scene[1], out[0] ? scene[0] * 100.0 / out[0] : 0.0);
    if (t->scaler == 2 && (uint64_t)t->width * t->height < (uint64_t)t->image_w * (uint64_t)t->image_h) {
        snprintf(v[3], sizeof v[3], "%s", menu_text(UI_MENU_OV_SCALE_AREA));   // FSR enlarges; vk_fsr_record's area filter shrinks
    } else if (t->scaler == 2) {
        int s = cfg_int("MTF_SHARPNESS");
        snprintf(v[3], sizeof v[3], menu_text(UI_MENU_OV_FMT_FSR), s < 0 ? 0 : s > 100 ? 100 : s);
    } else {
        snprintf(v[3], sizeof v[3], "%s", menu_text(t->scaler ? UI_MENU_OV_SCALE_BILINEAR : UI_MENU_OV_SCALE_NONE));
    }
    double hz = frame_step_limit_hz();
    snprintf(v[4], sizeof v[4], "%s", menu_text(UI_MENU_OV_NONE));
    if (hz > 0) snprintf(v[4], sizeof v[4], menu_text(UI_MENU_OV_FPS), hz);
    const char *pm = present_name(gfx_window_present_mode());
    snprintf(v[5], sizeof v[5], "%s", pm ? pm : menu_text(UI_MENU_OV_NONE));
    static const UiTextId labels[6] = {UI_MENU_OV_WINDOW, UI_MENU_OV_OUTPUT, UI_MENU_OV_SCENE,
                                       UI_MENU_OV_SCALING, UI_MENU_OV_LIMIT, UI_MENU_OV_PRESENT};
    if (!ImGui::BeginTable("##perfp", 2, ImGuiTableFlags_SizingFixedFit)) return;
    float vw = 0;
    for (auto &s : v) vw = fmaxf(vw, ImGui::CalcTextSize(s).x);
    ImGui::TableSetupColumn("##p0", ImGuiTableColumnFlags_WidthStretch);
    ImGui::TableSetupColumn("##p1", ImGuiTableColumnFlags_WidthFixed, vw);
    for (int i = 0; i < 6; i++) {
        perf_label(labels[i], c);
        ImGui::TableNextColumn();
        perf_right(v[i], false);
    }
    ImGui::EndTable();
}

static void perf_full_draw(const MenuTarget *t, float scale) {
    float w = (float)t->width;
    PerfStats s;
    perfmon_snapshot(&s);
    ImGui::SetNextWindowPos(ImVec2(w - 12 * scale, 12 * scale), ImGuiCond_Always, ImVec2(1, 0));
    ImGui::SetNextWindowBgAlpha(0.6f);
    ImGui::Begin("##perf", nullptr, ImGuiWindowFlags_NoDecoration | ImGuiWindowFlags_AlwaysAutoResize |
                                        ImGuiWindowFlags_NoInputs | ImGuiWindowFlags_NoNav |
                                        ImGuiWindowFlags_NoFocusOnAppearing | ImGuiWindowFlags_NoSavedSettings);
    // under the menu while it is open (the settings stay readable), else over everything
    if (g_open.load(std::memory_order_relaxed)) ImGui::BringWindowToDisplayBack(ImGui::GetCurrentWindow());
    else ImGui::BringWindowToDisplayFront(ImGui::GetCurrentWindow());
    ImGui::SetWindowFontScale(0.72f);
    const ImVec4 gpu_c(0.55f, 0.83f, 0.31f, 1), cpu_c(0.18f, 0.59f, 0.80f, 1), ram_c(0.80f, 0.45f, 0.70f, 1),
        fps_c(0.95f, 0.95f, 0.95f, 1), wait_c(0.93f, 0.76f, 0.33f, 1), pic_c(0.62f, 0.70f, 0.95f, 1);
    // the port version and the game update first, so a screenshot in a bug report carries both
    char ver[96];
    snprintf(ver, sizeof ver, menu_text(UI_MENU_VERSION), rt_port_version, "1.1.1");
    ImGui::TextDisabled("%s", ver);
    if (ImGui::BeginTable("##perft", 4, ImGuiTableFlags_SizingFixedFit)) {
        static const UiTextId labels[] = {UI_MENU_OV_GPU, UI_MENU_OV_VRAM, UI_MENU_OV_CPU, UI_MENU_OV_RAM,
                                          UI_MENU_OV_FPS_LABEL, UI_MENU_OV_FRAME_LABEL};
        static const PerfCol c1[] = {{UI_MENU_OV_FMT_PCT, 100}, {UI_MENU_OV_FMT_GB, 888.8f}, {UI_MENU_OV_FMT_FPS, 888},
                                     {UI_MENU_OV_FRAME_MS, 888.8f}};
        static const PerfCol c2[] = {{UI_MENU_OV_FMT_TEMP, 188}, {UI_MENU_OV_FMT_GB_OF, 888.8f}, {UI_MENU_OV_LOW1, 888},
                                     {UI_MENU_OV_MAX_MS, 8888.8f}};
        static const PerfCol c3[] = {{UI_MENU_OV_FMT_POWER, 888}, {UI_MENU_OV_FMT_MHZ, 8888}, {UI_MENU_OV_GAME_PCT, 100},
                                     {UI_MENU_OV_GAME_GB, 888.8f}, {UI_MENU_OV_LOW01, 888}};
        perf_column("##c0", nullptr, 0, labels, 6);
        perf_column("##c1", c1, 4);
        perf_column("##c2", c2, 4);
        perf_column("##c3", c3, 5);
        perf_label(UI_MENU_OV_GPU, gpu_c);
        perf_cell(UI_MENU_OV_FMT_PCT, s.gpu_pct);
        perf_cell(UI_MENU_OV_FMT_TEMP, s.gpu_temp_c);
        perf_cell(UI_MENU_OV_FMT_POWER, s.gpu_power_w);
        perf_label(UI_MENU_OV_VRAM, gpu_c);
        perf_cell(UI_MENU_OV_FMT_GB, perf_gb(s.vram_used_mb));
        perf_cell(UI_MENU_OV_FMT_GB_OF, perf_gb(s.vram_total_mb));
        perf_cell(UI_MENU_OV_FMT_MHZ, s.gpu_clock_mhz);
        perf_label(UI_MENU_OV_CPU, cpu_c);
        perf_cell(UI_MENU_OV_FMT_PCT, s.cpu_total_pct);
        perf_cell(UI_MENU_OV_FMT_TEMP, s.cpu_temp_c);
        perf_cell(UI_MENU_OV_GAME_PCT, s.cpu_game_pct);
        perf_label(UI_MENU_OV_RAM, ram_c);
        perf_cell(UI_MENU_OV_FMT_GB, perf_gb(s.ram_used_mb));
        perf_cell(UI_MENU_OV_FMT_GB_OF, perf_gb(s.ram_total_mb));
        perf_cell(UI_MENU_OV_GAME_GB, perf_gb(s.ram_game_mb));
        ImGui::TableNextRow(ImGuiTableRowFlags_None, 6 * scale);   // a gap between the machine and the frames
        // the frames: the rate over the last second with the lows over the last ten seconds, then the frame times
        perf_label(UI_MENU_OV_FPS_LABEL, fps_c);
        perf_cell(UI_MENU_OV_FMT_FPS, s.fps);
        perf_cell(UI_MENU_OV_LOW1, s.low1_fps);
        perf_cell(UI_MENU_OV_LOW01, s.low01_fps);
        perf_label(UI_MENU_OV_FRAME_LABEL, fps_c);
        perf_cell(UI_MENU_OV_FRAME_MS, s.frame_ms_avg);
        perf_cell(UI_MENU_OV_MAX_MS, s.frame_ms_max);
        ImGui::TableNextColumn();
        ImGui::EndTable();
    }
    float top = s.frame_ms_max > 50 ? s.frame_ms_max : 50;
    // as wide as the panel the tables size; the plot does not count toward that width, so the panel can still shrink
    ImGuiWindow *win = ImGui::GetCurrentWindow();
    float max_x = win->DC.CursorMaxPos.x;
    ImGui::PlotLines("##ft", s.frame_ms, PERF_HISTORY, 0, nullptr, 0, top, ImVec2(-FLT_MIN, 48 * scale));
    win->DC.CursorMaxPos.x = max_x;
    // per frame, averaged over the last half second; the labels' column stretches, so the numbers end at the panel's
    // right edge, and the table still asks for no more than its widest label and number
    if (ImGui::BeginTable("##perfw", 2, ImGuiTableFlags_SizingFixedFit)) {
        static const PerfCol c1[] = {{UI_MENU_OV_FMT_MS, 888.88f}, {UI_MENU_OV_PER_FRAME, 888.8f}};
        ImGui::TableSetupColumn("##w0", ImGuiTableColumnFlags_WidthStretch);
        perf_column("##w1", c1, 2);
        perf_label(UI_MENU_OV_REPLAY, wait_c);
        perf_cell(UI_MENU_OV_FMT_MS, s.replay_ms);
        perf_label(UI_MENU_OV_GPU_TIME, wait_c);
        perf_cell(UI_MENU_OV_FMT_MS, s.gpu_ms);
        perf_label(UI_MENU_OV_PIPE_WAIT, wait_c);
        perf_cell(UI_MENU_OV_FMT_MS, s.pipe_wait_ms);
        perf_label(UI_MENU_OV_SHADER_WAIT, wait_c);
        perf_cell(UI_MENU_OV_FMT_MS, s.xlate_ms);
        perf_label(UI_MENU_OV_TEX_UPLOADS, wait_c);
        perf_cell(UI_MENU_OV_PER_FRAME, s.tex_uploads);
        ImGui::EndTable();
    }
    perf_picture(t, pic_c);
    if (s.gpu_name[0]) ImGui::TextDisabled("%s", s.gpu_name);
    if (s.cpu_name[0]) ImGui::TextDisabled("%s", s.cpu_name);
    ImGui::End();
}

static void perf_draw(const MenuTarget *t, float scale) {
    if (g_perf_mode == 2) return perf_full_draw(t, scale);
    if (!g_perf_mode || !g_perf_text[0]) return;
    // with the menu open: under its window, over the dimming layout_menu drew before
    ImDrawList *dl = g_open.load(std::memory_order_relaxed) ? ImGui::GetBackgroundDrawList() : ImGui::GetForegroundDrawList();
    ImVec2 sz = ImGui::CalcTextSize(g_perf_text);
    float pad = 6 * scale;
    ImVec2 p((float)t->width - 12 * scale - sz.x - pad * 2, 12 * scale);
    dl->AddRectFilled(p, ImVec2(p.x + sz.x + pad * 2, p.y + sz.y + pad * 2), IM_COL32(0, 0, 0, 150), 4 * scale);
    dl->AddText(ImVec2(p.x + pad, p.y + pad), IM_COL32(255, 255, 255, 235), g_perf_text);
}

// ---- the overlay (present path, present lock held)
static uint64_t g_toast_start_ns = 0;
static bool g_toast_done = false;
static bool g_toast_checked = false;

static bool update_toast_active(void) {
    if (g_toast_done) return false;
    UpdateInfo upd{};
    if (!update_check_status(&upd)) return false;
    if (!g_toast_checked) {
        g_toast_checked = true;
        const char *seen = cfg_get("MTF_UPDATE_NOTIFIED_TAG");
        if (seen && !strcmp(seen, upd.tag)) {
            g_toast_done = true;
            return false;
        }
        g_toast_start_ns = plat_now_ns();
        cfg_set("MTF_UPDATE_NOTIFIED_TAG", upd.tag);
        cfg_save();
    }
    return true;
}

static void update_toast_draw(const MenuTarget *t, float scale) {
    if (!update_toast_active()) return;
    UpdateInfo upd{};
    if (!update_check_status(&upd)) return;
    uint64_t now = plat_now_ns();
    double elapsed = (double)(now - g_toast_start_ns) / 1e9;
    const double t_in = 0.35, t_hold = 5.0, t_out = 0.45;
    const double total = t_in + t_hold + t_out;
    if (elapsed >= total) {
        g_toast_done = true;
        return;
    }
    float k = 1.0f;
    if (elapsed < t_in) {
        float u = (float)(elapsed / t_in);
        k = 1.0f - (1.0f - u) * (1.0f - u);
    } else if (elapsed > t_in + t_hold) {
        float u = (float)((elapsed - (t_in + t_hold)) / t_out);
        k = 1.0f - u * u;
    }
    float y = (-56.0f + 70.0f * k) * scale;
    ImGui::SetNextWindowPos(ImVec2((float)t->width * 0.5f, y), ImGuiCond_Always, ImVec2(0.5f, 0.0f));
    ImGui::SetNextWindowBgAlpha(0.88f * k);
    ImGui::PushStyleVar(ImGuiStyleVar_Alpha, k);
    ImGui::PushStyleColor(ImGuiCol_Border, ImVec4(0.93f, 0.76f, 0.33f, 0.9f * k));
    ImGui::Begin("##update_toast", nullptr, ImGuiWindowFlags_NoDecoration | ImGuiWindowFlags_AlwaysAutoResize |
                                                ImGuiWindowFlags_NoInputs | ImGuiWindowFlags_NoNav |
                                                ImGuiWindowFlags_NoFocusOnAppearing | ImGuiWindowFlags_NoSavedSettings);
    ImGui::BringWindowToDisplayFront(ImGui::GetCurrentWindow());
    char msg[160];
    snprintf(msg, sizeof msg, menu_text(UI_MENU_UPDATE_TOAST), upd.tag);
    ImGui::TextColored(ImVec4(0.96f, 0.82f, 0.38f, 1.0f), "%s", msg);
    ImGui::End();
    ImGui::PopStyleColor();
    ImGui::PopStyleVar();
}

static uint64_t g_mp_toast_start_ns = 0;
static int g_mp_toast_player = 0;
static int g_mp_toast_conn = 0;
static bool g_mp_toast_on = false;

static bool mp_toast_active(void) {
    int p = 0, conn = 0;
    while (stream_host_pop_toast(&p, &conn)) {
        g_mp_toast_player = p;
        g_mp_toast_conn = conn;
        g_mp_toast_start_ns = plat_now_ns();
        g_mp_toast_on = true;
    }
    return g_mp_toast_on;
}

static void mp_toast_draw(const MenuTarget *t, float scale) {
    if (!g_mp_toast_on) return;
    uint64_t now = plat_now_ns();
    double elapsed = (double)(now - g_mp_toast_start_ns) / 1e9;
    const double t_in = 0.25, t_hold = 3.0, t_out = 0.35;
    const double total = t_in + t_hold + t_out;
    if (elapsed >= total) {
        g_mp_toast_on = false;
        return;
    }
    float k = 1.0f;
    if (elapsed < t_in) {
        float u = (float)(elapsed / t_in);
        k = 1.0f - (1.0f - u) * (1.0f - u);
    } else if (elapsed > t_in + t_hold) {
        float u = (float)((elapsed - (t_in + t_hold)) / t_out);
        k = 1.0f - u * u;
    }
    float y_off = update_toast_active() ? 48.0f : 0.0f;
    float y = (-50.0f + (64.0f + y_off) * k) * scale;
    ImVec4 col = g_mp_toast_conn ? ImVec4(0.35f, 0.88f, 0.48f, 1.0f) : ImVec4(0.95f, 0.50f, 0.32f, 1.0f);
    ImGui::SetNextWindowPos(ImVec2((float)t->width * 0.5f, y), ImGuiCond_Always, ImVec2(0.5f, 0.0f));
    ImGui::SetNextWindowBgAlpha(0.88f * k);
    ImGui::PushStyleVar(ImGuiStyleVar_Alpha, k);
    ImGui::PushStyleColor(ImGuiCol_Border, ImVec4(col.x, col.y, col.z, 0.9f * k));
    ImGui::Begin("##mp_toast", nullptr, ImGuiWindowFlags_NoDecoration | ImGuiWindowFlags_AlwaysAutoResize |
                                            ImGuiWindowFlags_NoInputs | ImGuiWindowFlags_NoNav |
                                            ImGuiWindowFlags_NoFocusOnAppearing | ImGuiWindowFlags_NoSavedSettings);
    ImGui::BringWindowToDisplayFront(ImGui::GetCurrentWindow());
    char msg[96];
    snprintf(msg, sizeof msg, menu_text(g_mp_toast_conn ? UI_MENU_PLAYER_CONNECTED : UI_MENU_PLAYER_DISCONNECTED),
             g_mp_toast_player);
    ImGui::TextColored(col, "%s", msg);
    ImGui::End();
    ImGui::PopStyleColor();
    ImGui::PopStyleVar();
}

extern "C" int menu_overlay_frame(uint64_t frame, const MenuTarget *t, const char **shot) {
    update_check_start();
    if (shot) *shot = NULL;
    if (!g_test.parsed) test_parse();
    if (g_test.next_set < g_test.n_sets && frame >= g_test.sets[g_test.next_set].frame) test_apply_sets(frame);
    perf_tick(plat_now_ns(), t);
    static bool core_opener_set = false;
    if (!core_opener_set) {
        core_opener_set = true;
        ui_mods_set_core_opener(open_core_page);
    }
    bool mp_toast = mp_toast_active();
    bool mods_overlay = ui_mods_overlay_active() != 0;
    bool mods_input = ui_mods_takes_input() != 0;
    bool open = g_open.load(std::memory_order_relaxed);
    if (!open) {
        if (g_save_pending) g_save_pending = opt_save_tick(1);   // closed: the last change goes to mtf.ini now
        if (g_test.at && !g_test.opened && frame >= g_test.at) {
            g_test.opened = frame;
            g_test.page = 0;
            g_tab_request = 0;
            set_open(1);
            open = true;
        } else if (!g_perf_mode && !update_toast_active() && !mp_toast && !mods_overlay && !mods_input) {
            return 0;
        }
    }
    if (g_failed.load()) {
        set_open(0);
        return 0;
    }
    uint64_t t0 = plat_now_ns();
    if (!g_ctx_ok) make_context();
    float scale = menu_scale(t->height);
    if (!vk_up(t) || (g_font_scale != scale && !fonts_up(scale))) {
        rt_log("menu: Dear ImGui Vulkan back end set-up failed; the menu stays closed");
        g_failed.store(1);
        set_open(0);
        return 0;
    }
    int srgb = is_srgb(t->format);
    if (g_style_scale != scale || g_srgb != srgb) {
        g_srgb = srgb;
        ImGuiStyle &st = ImGui::GetStyle();
        st = g_base_style;
        if (srgb)
            for (ImVec4 &c : st.Colors) c = ImVec4(lin(c.x), lin(c.y), lin(c.z), c.w);
        st.ScaleAllSizes(scale);
        g_style_scale = scale;
    }
    list_gpus(t->instance);
    ImGuiIO &io = ImGui::GetIO();
    int reset = g_reset.exchange(0);
    if (reset) {
        io.ClearInputKeys();
        io.ClearInputMouse();
        g_last_ns = 0;
        g_focus_page = g_tab_request >= 0 ? g_tab_request : g_tab;   // opening: the first row has the cursor
        if (GImGui->OpenPopupStack.Size) ImGui::ClosePopupToLevel(0, false);   // a confirmation left open on closing
        if (!open) ui_mods_on_menu_close();
        g_modal = false;
    }
    io.DisplaySize = ImVec2((float)t->width, (float)t->height);
    double dt = g_last_ns ? (t0 - g_last_ns) / 1e9 : 1 / 60.0;
    io.DeltaTime = (float)(dt < 1e-4 ? 1e-4 : dt > 0.1 ? 0.1 : dt);
    g_last_ns = t0;
    if (!open && !mods_input) {   // the overlay alone: no input reaches ImGui
    } else if (g_test.page < 0) {
        drain_events(io);
        pad_events(io, reset);
    } else {   // the test hook's pages: input must not change settings
        plat_mutex_lock(&ev_lock);
        ev_n = 0;
        plat_mutex_unlock(&ev_lock);
    }
    ImGui_ImplVulkan_NewFrame();
    ImGui::NewFrame();
    if (open) {
        layout_menu(t->width, t->height, scale);
    } else if (mods_overlay || mods_input) {
        if (mods_input)
            ImGui::GetBackgroundDrawList()->AddRectFilled(ImVec2(0, 0), ImVec2((float)t->width, (float)t->height),
                                                          IM_COL32(0, 0, 0, 120));
        ui_mods_draw_overlays(t->width, t->height, scale, 0, nullptr);
    }
    perf_draw(t, scale);
    update_toast_draw(t, scale);
    mp_toast_draw(t, scale);
    ImGui::Render();
    if (open) g_save_pending = opt_save_tick(0);
    g_cost_ns += plat_now_ns() - t0;
    if (shot && g_test.page >= 0 && frame >= g_test.opened + g_test.per_page * (uint64_t)(g_test.page + 1)) {
        static char path[512];   // this frame's image goes to a file; then the next tab, or the menu closes
        const char *dir = cfg_get("MTF_MENU_TEST_DIR");
        snprintf(path, sizeof path, "%s/menu-test-%llu-%d.png", dir ? dir : ".", (unsigned long long)frame, g_test.page);
        *shot = path;
        if (++g_test.page == TAB_COUNT) {
            g_test.page = -1;
            set_open(0);   // the next frame lays out nothing
        } else {
            g_tab_request = g_test.page;
        }
    }
    return ImGui::GetDrawData()->TotalVtxCount > 0;
}

extern "C" void menu_overlay_draw(VkCommandBuffer cb) {
    uint64_t t0 = plat_now_ns();
    ImGui_ImplVulkan_RenderDrawData(ImGui::GetDrawData(), cb);
    g_cost_ns += plat_now_ns() - t0;
    if (++g_cost_frames == 600) {
        rt_log("menu: %.3f ms CPU per open frame (layout and recording, mean of 600)", g_cost_ns / 600 / 1e6);
        g_cost_ns = g_cost_frames = 0;
    }
}
