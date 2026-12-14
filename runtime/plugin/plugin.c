// Native plugin loader and MtfPluginApi implementation (mtf_plugin.h, docs/PLUGIN-ABI.md).
//
// Discovers shared libraries in <mods>/<mod>/plugin/*.{dll,so} for mods enabled via mtf.ini MODS, MTF_MODS, and
// --mod NAME, calls mtf_plugin_init before static modules load, rolls back and unloads declined plugins cleanly, and
// drives lifecycle hooks (on_game_loaded, on_module_loaded, on_guest_frame, input_filter, session_lock, on_exit).
#include <stdarg.h>
#include <stddef.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "cfg.h"
#include "dispatch.h"
#include "host.h"
#include "mod_settings.h"
#include "mtf_plugin.h"
#include "plugin.h"
#include "platform/platform.h"
#include "ui_text.h"

_Static_assert(offsetof(MtfCpu, x) == offsetof(Cpu, x), "MtfCpu.x");
_Static_assert(offsetof(MtfCpu, sp) == offsetof(Cpu, sp), "MtfCpu.sp");
_Static_assert(offsetof(MtfCpu, pc) == offsetof(Cpu, pc), "MtfCpu.pc");

// External runtime helpers outside host.h (avoids pulling Vulkan/ImGui headers into plugin.c).
int menu_is_open(void);
void menu_toggle(void);
void gfx_window_request_close(void);
const char *rt_log_file(void);
int gfx_vsync_hz(void);

#ifdef _WIN32
#define PLUGIN_EXT ".dll"
#else
#define PLUGIN_EXT ".so"
#endif

enum {
    MAX_PLUGINS = 32,
    MAX_RECORDS = 64,
    MAX_CALLBACKS = 64,
    MAX_CLI_MODS = 32,
    MAX_GUEST_ALLOCS = 4096,
    GUEST_ALLOC_BUDGET = 64u << 20,
};

typedef struct {
    MtfPluginApi api;
    void *lib;
    char mod_dir[PLAT_PATH_MAX * 2];
    char mod_name[64];
    char file[256];
} Plugin;

typedef struct {
    char mod_name[64];
    char mod_dir[PLAT_PATH_MAX * 2];
    char file[256];
    int active;
    char reason[256];
} Record;

static Plugin plugins[MAX_PLUGINS];
static int nplugins;
static Record records[MAX_RECORDS];
static int nrecords;

static char cli_mods[MAX_CLI_MODS][64];
static int ncli_mods;

static int in_init;
static int game_loaded;
static int in_module_loaded;
static int cur_slot = -1;

static struct { void (*cb)(void *); void *user; } loaded_cb[MAX_CALLBACKS];
static int nloaded_cb;

static struct { MtfModuleLoadedFn cb; void *user; } mod_loaded_cb[MAX_CALLBACKS];
static int nmod_loaded_cb;

static struct { void (*cb)(MtfCpu *, uint64_t, void *); void *user; } frame_cb[MAX_CALLBACKS];
static int nframe_cb;

static struct { MtfPadFn fn; void *user; } pad_filters[MAX_PLUGINS];
static int npad_filters;

static struct { void (*cb)(void *); void *user; } exit_cb[MAX_CALLBACKS];
static int nexit_cb;

static volatile int32_t g_session_locked;
static PluginUiHooks g_ui_hooks;

void plugins_set_ui_hooks(const PluginUiHooks *hooks) {
    if (hooks) g_ui_hooks = *hooks;
    else memset(&g_ui_hooks, 0, sizeof g_ui_hooks);
}

void plugins_add_cli_mod(const char *name) {
    if (!name || !*name || ncli_mods >= MAX_CLI_MODS) return;
    snprintf(cli_mods[ncli_mods++], sizeof cli_mods[0], "%s", name);
}

// ---- generic top-center notice state (rendered by ui/menu.cpp)
static PlatMutex notice_lock = PLAT_MUTEX_INIT;
static char g_notice_text[512];
static uint64_t g_notice_start_ns;
static double g_notice_total_s;

void plugins_post_notice(const char *utf8, int seconds) {
    if (!utf8 || !*utf8) return;
    if (seconds <= 0) seconds = 5;
    if (seconds > 30) seconds = 30;
    plat_mutex_lock(&notice_lock);
    snprintf(g_notice_text, sizeof g_notice_text, "%s", utf8);
    g_notice_start_ns = plat_now_ns();
    g_notice_total_s = (double)seconds;
    plat_mutex_unlock(&notice_lock);
    rt_log("notice: %s", utf8);
}

int plugins_active_notice(char *out, size_t cap, double *elapsed_out, double *total_out) {
    plat_mutex_lock(&notice_lock);
    if (!g_notice_text[0]) {
        plat_mutex_unlock(&notice_lock);
        return 0;
    }
    double elapsed = (double)(plat_now_ns() - g_notice_start_ns) / 1e9;
    if (elapsed >= g_notice_total_s) {
        g_notice_text[0] = 0;
        plat_mutex_unlock(&notice_lock);
        return 0;
    }
    if (out && cap) snprintf(out, cap, "%s", g_notice_text);
    if (elapsed_out) *elapsed_out = elapsed;
    if (total_out) *total_out = g_notice_total_s;
    plat_mutex_unlock(&notice_lock);
    return 1;
}

// ---- tracked guest allocations (backed by mem_kernel_alloc / mem_kernel_free)
static PlatMutex galloc_lock = PLAT_MUTEX_INIT;
static struct { uint64_t addr; size_t size; } gallocs[MAX_GUEST_ALLOCS];
static int ngallocs;
static size_t galloc_total;

static uint64_t api_guest_alloc(size_t size) {
    if (!size) return 0;
    size_t sz = (size + 15u) & ~(size_t)15u;
    if (sz < size || sz > GUEST_ALLOC_BUDGET) return 0;
    plat_mutex_lock(&galloc_lock);
    if (ngallocs >= MAX_GUEST_ALLOCS || galloc_total + sz > GUEST_ALLOC_BUDGET) {
        plat_mutex_unlock(&galloc_lock);
        return 0;
    }
    void *p = mem_kernel_alloc((uint64_t)sz, 16);
    if (!p) {
        plat_mutex_unlock(&galloc_lock);
        return 0;
    }
    uint64_t addr = (uint64_t)(uintptr_t)p;
    gallocs[ngallocs].addr = addr;
    gallocs[ngallocs].size = sz;
    ngallocs++;
    galloc_total += sz;
    plat_mutex_unlock(&galloc_lock);
    return addr;
}

static void api_guest_free(uint64_t addr) {
    if (!addr) return;
    plat_mutex_lock(&galloc_lock);
    for (int i = 0; i < ngallocs; i++) {
        if (gallocs[i].addr == addr) {
            size_t sz = gallocs[i].size;
            gallocs[i] = gallocs[--ngallocs];
            galloc_total -= sz;
            plat_mutex_unlock(&galloc_lock);
            mem_kernel_free((void *)(uintptr_t)addr, (uint64_t)sz);
            return;
        }
    }
    plat_mutex_unlock(&galloc_lock);
    rt_log("plugin: guest_free(%#llx): unknown allocation", (unsigned long long)addr);
}

static void api_mem_thaw(uint64_t addr, size_t size) {
    if (!addr || !size) return;
    mem_thaw(addr, (uint64_t)size);
    mem_touch(addr, (uint64_t)size);
}

// ---- per-plugin log, settings, and extension trampolines (no context arg on MtfPluginApi)
static void log_of(int i, const char *fmt, va_list ap) {
    char line[1024];
    vsnprintf(line, sizeof line, fmt, ap);
    rt_log("[mod] [%s] %s", i >= 0 && i < MAX_PLUGINS && plugins[i].mod_name[0] ? plugins[i].mod_name : "plugin", line);
}

static int sget_of(int i, const char *key, char *out, size_t cap) {
    return mod_settings_get(rt_config()->profile, plugins[i].mod_name, key, out, cap);
}

static int sset_of(int i, const char *key, const char *value) {
    return mod_settings_set(rt_config()->profile, plugins[i].mod_name, key, value);
}

static const void *ext_of(int i, const char *name, uint32_t version) {
    if (!g_ui_hooks.get_api || !name) return NULL;
    return g_ui_hooks.get_api(i, plugins[i].mod_name, plugins[i].mod_dir, plugins[i].file, name, version);
}

#define SLOT(i)                                                                                         \
    static void plog##i(const char *fmt, ...) {                                                         \
        va_list ap;                                                                                     \
        va_start(ap, fmt);                                                                              \
        log_of(i, fmt, ap);                                                                             \
        va_end(ap);                                                                                     \
    }                                                                                                   \
    static int sget##i(const char *k, char *o, size_t c) { return sget_of(i, k, o, c); }                \
    static int sset##i(const char *k, const char *v) { return sset_of(i, k, v); }                       \
    static const void *ext##i(const char *n, uint32_t v) { return ext_of(i, n, v); }

SLOT(0)  SLOT(1)  SLOT(2)  SLOT(3)  SLOT(4)  SLOT(5)  SLOT(6)  SLOT(7)
SLOT(8)  SLOT(9)  SLOT(10) SLOT(11) SLOT(12) SLOT(13) SLOT(14) SLOT(15)
SLOT(16) SLOT(17) SLOT(18) SLOT(19) SLOT(20) SLOT(21) SLOT(22) SLOT(23)
SLOT(24) SLOT(25) SLOT(26) SLOT(27) SLOT(28) SLOT(29) SLOT(30) SLOT(31)
#undef SLOT

#define LIST32(P)                                                                                       \
    P##0,  P##1,  P##2,  P##3,  P##4,  P##5,  P##6,  P##7,                                              \
    P##8,  P##9,  P##10, P##11, P##12, P##13, P##14, P##15,                                             \
    P##16, P##17, P##18, P##19, P##20, P##21, P##22, P##23,                                             \
    P##24, P##25, P##26, P##27, P##28, P##29, P##30, P##31

static void (*const log_slot[MAX_PLUGINS])(const char *, ...) = {LIST32(plog)};
static int (*const sget_slot[MAX_PLUGINS])(const char *, char *, size_t) = {LIST32(sget)};
static int (*const sset_slot[MAX_PLUGINS])(const char *, const char *) = {LIST32(sset)};
static const void *(*const ext_slot[MAX_PLUGINS])(const char *, uint32_t) = {LIST32(ext)};
#undef LIST32
_Static_assert(MAX_PLUGINS == 32, "32 per-plugin trampoline slots");

// ---- API entries
static const char *api_cfg_get(const char *name) {
    if (!name || !*name) return NULL;
    if (!strcmp(name, "MTF_LOG_PATH")) return rt_log_file();
    if (!strcmp(name, "MTF_PROFILE_DIR")) return rt_config()->profile;
    return cfg_get(name);
}

static int api_guest_modules(void) { return ldr_count(); }

static uint64_t api_guest_symbol(const char *name) { return ldr_count() && name ? ldr_symbol(name) : 0; }

static uint64_t api_module_base(const char *name) {
    for (int i = 0; name && i < ldr_count(); i++)
        if (!strcmp(ldr_module(i)->name, name)) return ldr_module(i)->base;
    return 0;
}

static int api_override_symbol(const char *name, MtfGuestFn fn) {
    if (!in_init || !name || !*name || !fn) {
        rt_log("plugin: override_symbol(%s) refused: only from mtf_plugin_init with a name and function",
               name ? name : "NULL");
        return 0;
    }
    char *copy = strdup(name);
    if (!copy) rt_fatal("plugin: out of memory");
    hostfn_add_override(copy, (GuestFn)fn);
    return 1;
}

static MtfGuestFn api_stock(const char *name) { return name ? (MtfGuestFn)hostfn_stock(name) : NULL; }

static void api_on_game_loaded(void (*cb)(void *user), void *user) {
    if (!in_init || !cb || nloaded_cb >= MAX_CALLBACKS) {
        rt_log("plugin: on_game_loaded refused: only from mtf_plugin_init (max %d)", MAX_CALLBACKS);
        return;
    }
    loaded_cb[nloaded_cb].cb = cb;
    loaded_cb[nloaded_cb++].user = user;
}

static int api_on_module_loaded(MtfModuleLoadedFn cb, void *user) {
    if ((!in_init && !game_loaded) || !cb || nmod_loaded_cb >= MAX_CALLBACKS) {
        rt_log("plugin: on_module_loaded refused: only from mtf_plugin_init or on_game_loaded (max %d)", MAX_CALLBACKS);
        return 0;
    }
    mod_loaded_cb[nmod_loaded_cb].cb = cb;
    mod_loaded_cb[nmod_loaded_cb++].user = user;
    return 1;
}

static int api_override_address(uint64_t addr, MtfGuestFn fn) {
    if ((!in_init && !game_loaded && !in_module_loaded) || !rt_dispatch_override(addr, (GuestFn)fn)) {
        rt_log("plugin: override_address(%#llx) refused: only from init/on_game_loaded/on_module_loaded at a function start",
               (unsigned long long)addr);
        return 0;
    }
    return 1;
}

static uint64_t api_call(MtfCpu *c, uint64_t fn, int n, ...) {
    uint64_t a[8] = {0};
    if (n < 0 || n > 8) rt_fatal("plugin: call with %d arguments (max 8)", n);
    va_list ap;
    va_start(ap, n);
    for (int i = 0; i < n; i++) a[i] = va_arg(ap, uint64_t);
    va_end(ap);
    return rt_call((Cpu *)c, fn, n, a[0], a[1], a[2], a[3], a[4], a[5], a[6], a[7]);
}

static uint64_t api_call_original(MtfCpu *m) {
    Cpu *c = (Cpu *)m;
    if (c->pc >= RT_HOSTFN_BASE && c->pc < RT_RET_HOST) {
        if (hostfn_has_original(c->pc)) return rt_original(c);
        const char *name = hostfn_name(c->pc);
        GuestFn st = name ? hostfn_stock(name) : NULL;
        if (st) {
            st(c);
            return c->x[0];
        }
        rt_fatal("plugin: call_original at %#llx (%s): no guest or stock original",
                 (unsigned long long)c->pc, name ? name : "?");
    }
    GuestFn f = rt_dispatch_original(c->pc);
    if (!f) rt_fatal("plugin: call_original at %#llx: not inside an override", (unsigned long long)c->pc);
    uint64_t pc = c->pc;
    f(c);
    c->pc = pc;
    return c->x[0];
}

static MtfCpu *api_current_cpu(void) { return (MtfCpu *)kern_cpu(); }

static int api_vreg_get(const MtfCpu *m, int n, void *out16) {
    if (!m || !out16 || n < 0 || n >= 32) return 0;
    const Cpu *c = (const Cpu *)m;
    memcpy(out16, &c->v[n], 16);
    return 1;
}

static int api_vreg_set(MtfCpu *m, int n, const void *in16) {
    if (!m || !in16 || n < 0 || n >= 32) return 0;
    Cpu *c = (Cpu *)m;
    memcpy(&c->v[n], in16, 16);
    return 1;
}

static int api_fiber_to_thread(MtfCpu *c) { return kern_fiber_to_thread((Cpu *)c); }

static void api_menu_open(int open) {
    if ((menu_is_open() != 0) != (open != 0)) menu_toggle();
}

static int api_input_filter(MtfPadFn fn, void *user) {
    if (!in_init || !fn || npad_filters >= MAX_PLUGINS) {
        rt_log("plugin: input_filter refused: only from mtf_plugin_init (max %d)", MAX_PLUGINS);
        return 0;
    }
    pad_filters[npad_filters].fn = fn;
    pad_filters[npad_filters++].user = user;
    return 1;
}

static int api_on_guest_frame(void (*cb)(MtfCpu *c, uint64_t frame, void *user), void *user) {
    if (!in_init || !cb || nframe_cb >= MAX_CALLBACKS) {
        rt_log("plugin: on_guest_frame refused: only from mtf_plugin_init (max %d)", MAX_CALLBACKS);
        return 0;
    }
    frame_cb[nframe_cb].cb = cb;
    frame_cb[nframe_cb++].user = user;
    return 1;
}

static int api_session_lock(int locked) {
    int want = locked ? 1 : 0;
    int prev = (int)plat_xchg32(&g_session_locked, want);
    if (want != prev) {
        rt_log("plugin: session_lock %s", want ? "ON" : "OFF");
        if (want && gfx_vsync_hz() != 60)
            rt_log("plugin: warning: session_lock enabled while MTF_VSYNC_HZ=%d (60 Hz expected)", gfx_vsync_hz());
    }
    return prev;
}

static int api_on_exit(void (*cb)(void *user), void *user) {
    if (!in_init || !cb || nexit_cb >= MAX_CALLBACKS) {
        rt_log("plugin: on_exit refused: only from mtf_plugin_init (max %d)", MAX_CALLBACKS);
        return 0;
    }
    exit_cb[nexit_cb].cb = cb;
    exit_cb[nexit_cb++].user = user;
    return 1;
}

static void api_quit(void) {
    rt_log("plugin: quit requested (MtfPluginApi.quit)");
    gfx_window_request_close();
}

static void api_game_clock(uint64_t *game_ticks, uint64_t *mono_ns) {
    if (game_ticks) *game_ticks = frame_step_ticks();
    if (mono_ns) *mono_ns = kern_now_ns();
}

static int api_is_hooked(uint64_t addr) {
    (void)addr;
    return 0;   // updated if build-time hooks.txt is added
}

static int api_guest_exports(const char *module, MtfExportFn cb, void *user) {
    return cb ? ldr_each_export(module, cb, user) : 0;
}

static int api_function_starts(const char *module, MtfFunctionFn cb, void *user) {
    return cb ? rt_dispatch_each_fn(module, cb, user) : 0;
}

static const MtfPluginApi api_template = {
    .size = sizeof(MtfPluginApi),
    .version = MTF_PLUGIN_API_VERSION,
    .cfg_get = api_cfg_get,
    .guest_modules = api_guest_modules,
    .guest_symbol = api_guest_symbol,
    .module_base = api_module_base,
    .override_symbol = api_override_symbol,
    .stock = api_stock,
    .on_game_loaded = api_on_game_loaded,
    .on_module_loaded = api_on_module_loaded,
    .override_address = api_override_address,
    .call = api_call,
    .call_original = api_call_original,
    .current_cpu = api_current_cpu,
    .core_away = kern_core_away,
    .core_back = kern_core_back,
    .vreg_get = api_vreg_get,
    .vreg_set = api_vreg_set,
    .fiber_to_thread = api_fiber_to_thread,
    .guest_alloc = api_guest_alloc,
    .guest_free = api_guest_free,
    .mem_thaw = api_mem_thaw,
    .notice = plugins_post_notice,
    .menu_open = api_menu_open,
    .input_filter = api_input_filter,
    .on_guest_frame = api_on_guest_frame,
    .session_lock = api_session_lock,
    .on_exit = api_on_exit,
    .quit = api_quit,
    .game_clock = api_game_clock,
    .is_hooked = api_is_hooked,
    .guest_exports = api_guest_exports,
    .function_starts = api_function_starts,
};

// ---- identity helpers
static char g_game_ver[32];
static const char *game_version_str(void) {
    if (!g_game_ver[0]) {
        if (rt_game_version >= 100)
            snprintf(g_game_ver, sizeof g_game_ver, "%d.%d.%d",
                     rt_game_version / 100, (rt_game_version / 10) % 10, rt_game_version % 10);
        else
            snprintf(g_game_ver, sizeof g_game_ver, "1.1.1");
    }
    return g_game_ver;
}

static const char *game_id_str(void) {
    for (int i = 0; i < rt_exefs_sha256_count; i++)
        if (rt_exefs_sha256[i].file && !strcmp(rt_exefs_sha256[i].file, "main") && rt_exefs_sha256[i].sha256)
            return rt_exefs_sha256[i].sha256;
    return "";
}

static int mods_root_dir(char *out, size_t cap) {
    const char *env = cfg_get("MTF_MODS_DIR");
    if (env && *env) {
        int w = snprintf(out, cap, "%s", env);
        return w > 0 && (size_t)w < cap;
    }
    char exe[PLAT_PATH_MAX * 2];
    int len = plat_exe_path(exe, sizeof exe);
    char *cut = len && len < (int)sizeof exe ? plat_last_sep(exe) : NULL;
    if (!cut) return 0;
    *cut = 0;
    for (char *p = exe; *p; p++)
        if (*p == '\\') *p = '/';
    int w = snprintf(out, cap, "%s/mods", exe);
    return w > 0 && (size_t)w < cap;
}

static void record_add(const char *mod_name, const char *mod_dir, const char *file, int active, const char *reason) {
    if (nrecords >= MAX_RECORDS) return;
    Record *r = &records[nrecords++];
    memset(r, 0, sizeof *r);
    snprintf(r->mod_name, sizeof r->mod_name, "%s", mod_name ? mod_name : "");
    snprintf(r->mod_dir, sizeof r->mod_dir, "%s", mod_dir ? mod_dir : "");
    snprintf(r->file, sizeof r->file, "%s", file ? file : "");
    r->active = active;
    snprintf(r->reason, sizeof r->reason, "%s", reason ? reason : "");
}

typedef struct {
    char mod_name[64];
    char mod_dir[PLAT_PATH_MAX * 2];
    int loaded;
    int declined;
} LoadCtx;

static int load_one(const char *name, void *user) {
    LoadCtx *ctx = (LoadCtx *)user;
    if (nplugins >= MAX_PLUGINS) {
        rt_log("plugin: limit of %d plugins reached; skipping %s/plugin/%s", MAX_PLUGINS, ctx->mod_name, name);
        return 0;
    }
    char path[PLAT_PATH_MAX * 2 + 300];
    snprintf(path, sizeof path, "%s/plugin/%s", ctx->mod_dir, name);
    void *lib = plat_lib_open(path);
    if (!lib) {
        rt_log("plugin: %s/plugin/%s: failed to open shared library", ctx->mod_name, name);
        record_add(ctx->mod_name, ctx->mod_dir, name, 0, "failed to load library");
        ctx->declined++;
        return 1;
    }
    MtfPluginInit init = (MtfPluginInit)plat_lib_sym(lib, "mtf_plugin_init");
    if (!init) {
        rt_log("plugin: %s/plugin/%s: no mtf_plugin_init export (ignored)", ctx->mod_name, name);
        plat_lib_close(lib);
        return 1;
    }

    int slot = nplugins;
    Plugin *q = &plugins[slot];
    memset(q, 0, sizeof *q);
    q->lib = lib;
    snprintf(q->mod_name, sizeof q->mod_name, "%s", ctx->mod_name);
    snprintf(q->mod_dir, sizeof q->mod_dir, "%s", ctx->mod_dir);
    snprintf(q->file, sizeof q->file, "%s", name);

    q->api = api_template;
    q->api.port_version = rt_port_version;
    q->api.game_version = game_version_str();
    q->api.game_id = game_id_str();
    q->api.mod_dir = q->mod_dir;
    q->api.mod_name = q->mod_name;
    q->api.language = menu_lang();
    q->api.profile_name = fs_save_profile_current();
    q->api.log = log_slot[slot];
    q->api.setting_get = sget_slot[slot];
    q->api.setting_set = sset_slot[slot];
    q->api.extension = ext_slot[slot];

    // Snapshot hook counts so a declined plugin leaves zero state behind.
    int mark_sym = hostfn_added_mark();
    int mark_adr = rt_dispatch_ovr_mark();
    int mark_ld = nloaded_cb;
    int mark_ml = nmod_loaded_cb;
    int mark_fr = nframe_cb;
    int mark_pf = npad_filters;
    int mark_ex = nexit_cb;

    const char *message = NULL;
    in_init = 1;
    cur_slot = slot;
    int r = init(&q->api, MTF_PLUGIN_API_VERSION, &message);
    in_init = 0;
    cur_slot = -1;

    if (r) {
        hostfn_added_rollback(mark_sym);
        rt_dispatch_ovr_rollback(mark_adr);
        nloaded_cb = mark_ld;
        nmod_loaded_cb = mark_ml;
        nframe_cb = mark_fr;
        npad_filters = mark_pf;
        nexit_cb = mark_ex;
        if (g_ui_hooks.drop) g_ui_hooks.drop(slot);
        const char *why = (message && *message) ? message : "declined to start";
        rt_log("plugin: %s/plugin/%s declined (code %d): %s", q->mod_name, name, r, why);
        char banner[320];
        snprintf(banner, sizeof banner, "Mod %s did not load: %s", q->mod_name, why);
        plugins_post_notice(banner, 10);
        record_add(q->mod_name, q->mod_dir, name, 0, why);
        memset(q, 0, sizeof *q);
        plat_lib_close(lib);
        ctx->declined++;
        return 1;
    }

    nplugins++;
    ctx->loaded++;
    record_add(q->mod_name, q->mod_dir, name, 1, "");
    rt_log("plugin: %s/plugin/%s loaded (API %u)", q->mod_name, name, MTF_PLUGIN_API_VERSION);
    if (g_ui_hooks.game_init) g_ui_hooks.game_init(slot, lib, q->mod_name, q->mod_dir, q->file);
    return 1;
}

static int mod_name_valid(const char *s) {
    if (!s || !*s) return 0;
    if (strchr(s, '/') || strchr(s, '\\') || strstr(s, "..")) return 0;
    return 1;
}

static void collect_mod(const char *name, char list[][64], int *count) {
    if (!mod_name_valid(name) || *count >= MAX_PLUGINS) return;
    for (int i = 0; i < *count; i++) {
        if (!strcmp(list[i], name)) return;
    }
    snprintf(list[(*count)++], 64, "%s", name);
}

static void collect_csv(const char *csv, char list[][64], int *count) {
    if (!csv || !*csv) return;
    for (const char *s = csv; *s;) {
        const char *end = strchr(s, ',');
        const char *next = end ? end + 1 : s + strlen(s);
        if (!end) end = next;
        while (s < end && (*s == ' ' || *s == '\t')) s++;
        while (end > s && (end[-1] == ' ' || end[-1] == '\t')) end--;
        size_t n = (size_t)(end - s);
        if (n > 0 && n < 64) {
            char tok[64];
            memcpy(tok, s, n);
            tok[n] = 0;
            collect_mod(tok, list, count);
        }
        s = next;
    }
}

void plugins_load(void) {
    if (cfg_bool("MTF_NO_MODS")) {
        rt_log("plugin: disabled by MTF_NO_MODS=1");
        return;
    }
    char wanted[MAX_PLUGINS][64];
    int nwanted = 0;
    collect_csv(cfg_get("MTF_MODS"), wanted, &nwanted);
    for (int i = 0; i < ncli_mods; i++) collect_mod(cli_mods[i], wanted, &nwanted);
    if (!nwanted) return;

    char root[PLAT_PATH_MAX * 2];
    if (!mods_root_dir(root, sizeof root)) {
        rt_log("plugin: cannot locate mods/ directory");
        return;
    }
    if (g_ui_hooks.game_start) g_ui_hooks.game_start(rt_config()->profile);

    int total_loaded = 0, total_declined = 0;
    for (int i = 0; i < nwanted; i++) {
        LoadCtx ctx;
        memset(&ctx, 0, sizeof ctx);
        snprintf(ctx.mod_name, sizeof ctx.mod_name, "%s", wanted[i]);
        snprintf(ctx.mod_dir, sizeof ctx.mod_dir, "%s/%s", root, wanted[i]);
        char pdir[PLAT_PATH_MAX * 2 + 16];
        snprintf(pdir, sizeof pdir, "%s/plugin", ctx.mod_dir);
        if (plat_dir_exists(pdir)) {
            plat_file_list(pdir, PLUGIN_EXT, load_one, &ctx);
        } else {
            rt_log("plugin: enabled mod \"%s\" has no %s directory", ctx.mod_name, pdir);
        }
        total_loaded += ctx.loaded;
        total_declined += ctx.declined;
    }
    rt_log("plugin: summary: %d loaded, %d declined (%d enabled mod(s))", total_loaded, total_declined, nwanted);
}

void plugins_game_loaded(void) {
    game_loaded = 1;
    for (int i = 0; i < nloaded_cb; i++) loaded_cb[i].cb(loaded_cb[i].user);
}

void plugins_started(void) { game_loaded = 0; }

void plugins_module_loaded(const char *name, uint64_t base, uint64_t size) {
    if (!nmod_loaded_cb) return;
    in_module_loaded = 1;
    for (int i = 0; i < nmod_loaded_cb; i++) mod_loaded_cb[i].cb(name, base, size, mod_loaded_cb[i].user);
    in_module_loaded = 0;
}

void plugins_guest_frame(Cpu *c, uint64_t frame) {
    int n = nframe_cb;
    if (!n) return;
    for (int i = 0; i < n; i++) frame_cb[i].cb((MtfCpu *)c, frame, frame_cb[i].user);
}

void plugins_input_filter(int player, uint64_t *buttons, int32_t sticks[4]) {
    int n = npad_filters;
    if (!n) return;
    MtfPad p = {
        .size = sizeof p,
        .player = player,
        .buttons = *buttons & 0xffffull,
        .lx = sticks[0],
        .ly = sticks[1],
        .rx = sticks[2],
        .ry = sticks[3],
        .guide = 0,
    };
    for (int i = 0; i < n; i++) pad_filters[i].fn(&p, pad_filters[i].user);
    *buttons = (*buttons & ~0xffffull) | (p.buttons & 0xffffull);
    sticks[0] = p.lx;
    sticks[1] = p.ly;
    sticks[2] = p.rx;
    sticks[3] = p.ry;
}

int plugins_session_locked(void) {
    return __atomic_load_n(&g_session_locked, __ATOMIC_RELAXED) != 0;
}

void plugins_exit(void) {
    static volatile int32_t done;
    if (plat_xchg32(&done, 1)) return;
    if (g_ui_hooks.host_end) g_ui_hooks.host_end();
    if (nexit_cb) rt_log("plugin: running %d exit callback(s)", nexit_cb);
    for (int i = 0; i < nexit_cb; i++) exit_cb[i].cb(exit_cb[i].user);
}

int plugins_record_count(void) { return nrecords; }

int plugins_record_get(int i, PluginRecord *out) {
    if (i < 0 || i >= nrecords || !out) return 0;
    out->mod_name = records[i].mod_name;
    out->mod_dir = records[i].mod_dir;
    out->file = records[i].file;
    out->active = records[i].active;
    out->reason = records[i].reason;
    return 1;
}
