// Standalone headless host harness for testing mtf-recomp's native plugin ABI + ImGui UI extension
// without needing a Nintendo game dump or mtf-game.dll.
// Driven by tools/plugin/test_plugin_abi.py.
#include <cstdarg>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <string>
#include <vector>

#ifdef _WIN32
#include <windows.h>
#endif

#include "imgui.h"

extern "C" {
#include "cfg.h"
#include "dispatch.h"
#include "host.h"
#include "platform/platform.h"
#include "plugin/plugin.h"
#include "plugin/ui_ext.h"
#include "ui_text.h"
uint64_t hostfn_register_observer(const char *name, GuestFn fn, uint64_t original);
}

#define SYM_TICK "_ZN2nn2os13GetSystemTickEv"

// ---- Log capture (prints to stderr and buffers for assertions)
static std::string g_log_buf;

extern "C" {
unsigned rt_trace = 0;

void rt_log_raw(const char *p, size_t n) {
    fwrite(p, 1, n, stderr);
    g_log_buf.append(p, n);
}

void rt_vlogf(const char *fmt, va_list ap) {
    char buf[2048];
    int n = vsnprintf(buf, sizeof buf, fmt, ap);
    if (n > 0) rt_log_raw(buf, n < (int)sizeof buf ? (size_t)n : sizeof buf - 1);
}

void rt_logf(const char *fmt, ...) {
    va_list ap;
    va_start(ap, fmt);
    rt_vlogf(fmt, ap);
    va_end(ap);
}

void rt_log(const char *fmt, ...) {
    char buf[2048];
    int n = snprintf(buf, sizeof buf, "[test] ");
    va_list ap;
    va_start(ap, fmt);
    int k = vsnprintf(buf + n, sizeof buf - (size_t)n - 1, fmt, ap);
    va_end(ap);
    n = k < 0 ? n : n + k < (int)sizeof buf - 1 ? n + k : (int)sizeof buf - 2;
    buf[n++] = '\n';
    rt_log_raw(buf, (size_t)n);
}

// ---- Runtime identity & config stubs
static RtConfig g_cfg;
const RtConfig *rt_config(void) { return &g_cfg; }
const char rt_port_version[] = "0.1.0-test";
int rt_game_version = 111;
static const RtFileHash g_hashes[] = {{"main", "0123456789abcdef0123456789abcdef0123456789abcdef0123456789abcdef"}};
const RtFileHash *rt_exefs_sha256 = g_hashes;
int rt_exefs_sha256_count = 1;

const char *rt_log_file(void) { return ""; }
const char *fs_save_profile_current(void) { return "TestProfile"; }
int gfx_vsync_hz(void) { return 60; }

static int g_menu_open = 0;
int menu_is_open(void) { return g_menu_open; }
void menu_toggle(void) { g_menu_open = !g_menu_open; }
static int g_quit_requested = 0;
void gfx_window_request_close(void) { g_quit_requested++; }
int menu_clipboard_set(const char *utf8) { return utf8 ? 1 : 0; }

// ---- Kernel / memory stubs (< 2^39 pool with free-list reuse)
static Cpu *g_cur_cpu = nullptr;
int kern_host_track = 0;
static int g_core_away_hits = 0;
static int g_core_back_hits = 0;
static int g_fiber_hits = 0;
static int g_thaw_hits = 0;
static int g_touch_hits = 0;

Cpu *kern_cpu(void) { return g_cur_cpu; }
int kern_core_away(void) { g_core_away_hits++; return 1; }
void kern_core_back(int *away) { if (away && *away) { g_core_back_hits++; *away = 0; } }
int kern_fiber_to_thread(Cpu *c) { if (!c) return 0; g_fiber_hits++; return 1; }
uint64_t kern_now_ns(void) { return plat_now_ns(); }
void kern_host_left(void *thread) { (void)thread; }
void kern_checkpoint(void) {}
void kern_free_cores_note(void) {}
uint64_t frame_step_ticks(void) { return 12345; }
void rt_fpcr_sync(Cpu *c) { (void)c; }

static uint8_t *g_kpool = nullptr;
static size_t g_kpool_used = 0;
static const size_t g_kpool_cap = 1u << 20;
struct FreeBlock { void *ptr; uint64_t size; };
static std::vector<FreeBlock> g_kfree;

static void init_kpool(void) {
#ifdef _WIN32
    // Place pool below 2^39 just like real memory.c (RT_KERNEL_BASE = 0x7010000000).
    for (uint64_t base = 0x7010000000ull; base < 0x7f00000000ull; base += 0x10000000ull) {
        void *p = VirtualAlloc((void *)(uintptr_t)base, g_kpool_cap, MEM_RESERVE | MEM_COMMIT, PAGE_READWRITE);
        if (p && (uint64_t)(uintptr_t)p + g_kpool_cap < (1ull << 39)) {
            g_kpool = (uint8_t *)p;
            return;
        }
        if (p) VirtualFree(p, 0, MEM_RELEASE);
    }
#endif
    g_kpool = (uint8_t *)plat_mem_alloc(g_kpool_cap);
}

void *mem_kernel_alloc(uint64_t size, uint64_t align) {
    if (!g_kpool) init_kpool();
    for (size_t i = 0; i < g_kfree.size(); i++) {
        if (g_kfree[i].size == size) {
            void *p = g_kfree[i].ptr;
            g_kfree.erase(g_kfree.begin() + (ptrdiff_t)i);
            memset(p, 0, (size_t)size);
            return p;
        }
    }
    if (align < 16) align = 16;
    size_t off = (g_kpool_used + (size_t)align - 1) & ~((size_t)align - 1);
    if (off + (size_t)size > g_kpool_cap) return nullptr;
    void *p = g_kpool + off;
    g_kpool_used = off + (size_t)size;
    memset(p, 0, (size_t)size);
    return p;
}

void mem_kernel_free(void *p, uint64_t size) {
    if (!p || !size) return;
    g_kfree.push_back({p, size});
}

void mem_thaw(uint64_t a, uint64_t n) { (void)a; (void)n; g_thaw_hits++; }
void mem_touch(uint64_t a, uint64_t n) { (void)a; (void)n; g_touch_hits++; }

// ---- Synthetic lifted modules ("main" and runtime-loaded "nro")
static const uint64_t MAIN_BASE = 0x7000100000ull;
static const uint64_t MAIN_SIZE = 0x0000010000ull;
static const uint64_t MAIN_TICK_ADDR = 0x7000100100ull;
static const uint64_t MAIN_HELPER_ADDR = 0x7000100200ull;

static const uint64_t NRO_BASE = 0x7000200000ull;
static const uint64_t NRO_SIZE = 0x0000010000ull;
static const uint64_t NRO_FN_ADDR = 0x7000201000ull;

static int g_lifted_tick_hits = 0;
static int g_lifted_nro_hits = 0;
static int g_stock_tick_hits = 0;

static void lifted_main_tick(Cpu *c) {
    g_lifted_tick_hits++;
    c->x[0] = 0x11223344ull;
}

static void lifted_main_helper(Cpu *c) {
    c->x[0] = c->x[0] + 7ull;
}

static void lifted_nro_probe_fn(Cpu *c) {
    g_lifted_nro_hits++;
    c->x[0] = 0x55667788ull;
}

static void stock_tick_fn(Cpu *c) {
    g_stock_tick_hits++;
    c->x[0] = 0x00001234ull;
}

HOST_OVERRIDE(SYM_TICK, stock_tick_fn);

static const uint64_t main_addrs[] = {MAIN_TICK_ADDR, MAIN_HELPER_ADDR};
static const GuestFn main_fns[] = {lifted_main_tick, lifted_main_helper};
static const uint64_t nro_addrs[] = {NRO_FN_ADDR};
static const GuestFn nro_fns[] = {lifted_nro_probe_fn};

int rt_linked_modules(RtModule *out, int cap) {
    if (cap < 2) return 0;
    out[0] = RtModule{"main", MAIN_BASE, MAIN_SIZE, main_addrs, main_fns, 2};
    out[1] = RtModule{"nro", NRO_BASE, NRO_SIZE, nro_addrs, nro_fns, 1};
    return 2;
}

// ---- Mock loader state (simulating ldr_load for "main" and ldr_load_image for "nro")
static RtLoaded g_loaded[2];
static int g_nloaded = 0;

struct SymExp { const char *mod; const char *name; uint64_t addr; };
static SymExp g_exports[4];
static int g_nexports = 0;

int ldr_count(void) { return g_nloaded; }
const RtLoaded *ldr_module(int i) { return (i >= 0 && i < g_nloaded) ? &g_loaded[i] : nullptr; }

uint64_t ldr_symbol(const char *name) {
    if (!name) return 0;
    for (int i = 0; i < g_nexports; i++)
        if (!strcmp(g_exports[i].name, name)) return g_exports[i].addr;
    return 0;
}

int ldr_each_export(const char *module, void (*cb)(const char *mod, const char *name, uint64_t addr, void *user),
                    void *user) {
    if (!cb) return 0;
    int n = 0;
    for (int i = 0; i < g_nexports; i++) {
        if (module && strcmp(g_exports[i].mod, module)) continue;
        cb(g_exports[i].mod, g_exports[i].name, g_exports[i].addr, user);
        n++;
    }
    return n;
}

const char *ldr_describe(uint64_t a, char *buf, int n) {
    snprintf(buf, (size_t)n, "%#llx", (unsigned long long)a);
    return buf;
}

} // extern "C"

static int g_failures = 0;
#define CHECK(cond, ...) do {                                                   \
    if (!(cond)) {                                                              \
        g_failures++;                                                           \
        fprintf(stderr, "  FAIL [%s:%d]: ", __FILE__, __LINE__);                \
        fprintf(stderr, __VA_ARGS__);                                           \
        fputc('\n', stderr);                                                    \
    }                                                                           \
} while (0)

int main(int argc, char **argv) {
    if (argc < 2) {
        fprintf(stderr, "usage: %s <profile_dir>\n", argv[0]);
        return 2;
    }
    g_cfg.profile = argv[1];

    // Add duplicate CLI mod ("probe" is also in MTF_MODS=refuse,probe) to verify deduplication.
    plugins_add_cli_mod("probe");

    // 1. Load plugins (before guest modules load, matching boot.c).
    plugins_load();

    // Verify refuse rolled back cleanly and probe loaded once.
    CHECK(hostfn_override_added("_ZN_probe_refused_rollback_test") == nullptr,
          "declined plugin symbol override was not rolled back");
    CHECK(hostfn_override_added(SYM_TICK) != nullptr,
          "probe plugin symbol override not registered");
    CHECK(plugins_record_count() == 2, "expected 2 plugin records (refuse + probe), got %d", plugins_record_count());
    if (plugins_record_count() == 2) {
        PluginRecord r0{}, r1{};
        CHECK(plugins_record_get(0, &r0) && r0.active == 0 && strstr(r0.reason, "declined on purpose"),
              "record 0 should be declined refuse plugin");
        CHECK(plugins_record_get(1, &r1) && r1.active == 1 && !strcmp(r1.mod_name, "probe"),
              "record 1 should be active probe plugin");
    }

    // 2. Simulate ldr_load for "main" (resolving SYM_TICK through plugin override).
    g_loaded[0] = RtLoaded{"main", MAIN_BASE, MAIN_SIZE, 0x8000, 0x8000, 0, 0, 0, 0};
    g_nloaded = 1;
    g_exports[0] = SymExp{"main", SYM_TICK, MAIN_TICK_ADDR};
    g_nexports = 1;

    GuestFn sym_ovr = hostfn_override_added(SYM_TICK);
    uint64_t sym_slot = sym_ovr ? hostfn_register_observer(SYM_TICK, sym_ovr, MAIN_TICK_ADDR) : 0;
    CHECK(sym_slot != 0, "failed to register synthetic slot for plugin symbol override");

    // 3. Fire on_game_loaded, then seal dispatch table, then plugins_started.
    plugins_game_loaded();
    hostfn_seal();
    plugins_started();

    Cpu cpu{};
    cpu.excl_addr = ~0ull;
    g_cur_cpu = &cpu;

    // 4. Call through symbol override (should call probe -> stock_tick_fn -> 0x5eed000100001234).
    uint64_t r_sym = rt_call(&cpu, sym_slot, 0);
    CHECK(r_sym == 0x5eed000100001234ull, "symbol override returned %#llx, expected 0x5eed000100001234",
          (unsigned long long)r_sym);
    CHECK(g_stock_tick_hits == 1, "stock_tick_fn hits=%d, expected 1", g_stock_tick_hits);

    // 5. Call through pre-seal address override on main (should call probe across DLL -> call_original -> 0x5eed000211223344).
    uint64_t r_addr = rt_call(&cpu, MAIN_TICK_ADDR, 0);
    CHECK(r_addr == 0x5eed000211223344ull, "address override returned %#llx, expected 0x5eed000211223344",
          (unsigned long long)r_addr);
    CHECK(g_lifted_tick_hits == 1, "lifted_main_tick hits=%d, expected 1", g_lifted_tick_hits);

    // 6. Unhooked function still executes fast path cleanly.
    uint64_t r_help = rt_call(&cpu, MAIN_HELPER_ADDR, 1, 100ull);
    CHECK(r_help == 107ull, "unhooked main helper returned %#llx, expected 107", (unsigned long long)r_help);

    // 7. Dynamic runtime NRO ("nro"): unhooked before on_module_loaded, hooked post-seal after!
    uint64_t r_nro_before = rt_call(&cpu, NRO_FN_ADDR, 0);
    CHECK(r_nro_before == 0x55667788ull, "unhooked nro fn returned %#llx, expected 0x55667788",
          (unsigned long long)r_nro_before);

    g_loaded[1] = RtLoaded{"nro", NRO_BASE, NRO_SIZE, 0x8000, 0x8000, 0, 0, 0, 0};
    g_nloaded = 2;
    g_exports[1] = SymExp{"nro", "nro_probe_fn", NRO_FN_ADDR};
    g_nexports = 2;
    plugins_module_loaded("nro", NRO_BASE, NRO_SIZE);

    uint64_t r_nro_after = rt_call(&cpu, NRO_FN_ADDR, 0);
    CHECK(r_nro_after == 0x5eed000355667788ull,
          "post-seal nro override returned %#llx, expected 0x5eed000355667788", (unsigned long long)r_nro_after);
    CHECK(g_lifted_nro_hits == 2, "lifted_nro_probe_fn hits=%d, expected 2", g_lifted_nro_hits);

    // 8. on_guest_frame: exercises game_clock, current_cpu, vreg_get/set, guest_alloc/free, mem_thaw, core_away/back, fiber_to_thread.
    plugins_guest_frame(&cpu, 1);
    CHECK(g_thaw_hits >= 1, "mem_thaw was not invoked");
    CHECK(g_touch_hits >= 1, "mem_touch was not invoked");
    CHECK(g_core_away_hits >= 1 && g_core_back_hits >= 1, "core_away/core_back not paired");
    CHECK(g_fiber_hits >= 1, "fiber_to_thread was not invoked");

    // 9. Input filter + session lock + notice.
    uint64_t btns = 0;
    int32_t sticks[4] = {0, 0, 0, 0};
    plugins_input_filter(0, &btns, sticks);
    CHECK((btns & (1ull << 3)) != 0, "input_filter did not set MTF_PAD_Y");
    CHECK(!plugins_session_locked(), "session_lock should be unlocked after probe toggled 1->0");

    char notice[256] = "";
    CHECK(plugins_active_notice(notice, sizeof notice, nullptr, nullptr), "plugin notice not active");
    CHECK(!strcmp(notice, "probe plugin loaded"), "unexpected notice: \"%s\"", notice);

    // 10. Real headless Dear ImGui frame driving extension("ui", 1) + Mods tab + extra tab + overlays.
    CHECK(ui_mods_extra_tab_count() == 1, "expected 1 extra plugin tab, got %d", ui_mods_extra_tab_count());
    char tab_lbl[128] = "";
    ui_mods_extra_tab_label(0, tab_lbl, sizeof tab_lbl);
    CHECK(strstr(tab_lbl, "Probe Tab") != nullptr, "expected localized tab label \"Probe Tab\", got \"%s\"", tab_lbl);
    CHECK(ui_mods_overlay_active() == 1, "expected ui_mods_overlay_active() == 1 with notice/toast");

    ImGui::CreateContext();
    ImGuiIO &io = ImGui::GetIO();
    io.IniFilename = nullptr;
    io.DisplaySize = ImVec2(1280.0f, 720.0f);
    io.DeltaTime = 1.0f / 60.0f;
    unsigned char *pixels = nullptr;
    int tex_w = 0, tex_h = 0;
    io.Fonts->GetTexDataAsRGBA32(&pixels, &tex_w, &tex_h);
    CHECK(pixels != nullptr && tex_w > 0 && tex_h > 0, "ImGui font atlas failed to build");

    int total_vtx = 0;
    for (int f = 0; f < 2; f++) {
        ImGui::NewFrame();
        ImGui::SetNextWindowPos(ImVec2(40, 40));
        ImGui::SetNextWindowSize(ImVec2(900, 600));
        if (ImGui::Begin("TestModsTab")) {
            ui_mods_draw_tab_mods(1.0f);
        }
        ImGui::End();

        ImGui::SetNextWindowPos(ImVec2(80, 80));
        ImGui::SetNextWindowSize(ImVec2(900, 600));
        if (ImGui::Begin("TestPluginTab")) {
            ui_mods_draw_extra_tab(0, 1.0f);
        }
        ImGui::End();

        int modal = 0;
        ui_mods_draw_overlays(1280, 720, 1.0f, 1, &modal);
        ImGui::Render();
        ImDrawData *dd = ImGui::GetDrawData();
        if (dd) total_vtx += dd->TotalVtxCount;
    }
    CHECK(total_vtx > 0, "headless ImGui render produced 0 vertices");
    ImGui::DestroyContext();

    // 11. Shutdown lifecycle (invokes on_close and on_exit).
    plugins_exit();

    // 12. Verify probe's own internal assertions from its log output.
    CHECK(g_log_buf.find("override_addr=1 bad_refused=0") != std::string::npos,
          "on_game_loaded did not confirm override_addr=1 bad_refused=0");
    CHECK(g_log_buf.find("post_seal_override=1") != std::string::npos,
          "on_module_loaded did not confirm post_seal_override=1");
    CHECK(g_log_buf.find("fmt=\"Localized hello 7!\"") != std::string::npos,
          "i18n/en.json formatting did not produce \"Localized hello 7!\"");
    CHECK(g_log_buf.find("ui_closed=1 frame_ok=1") != std::string::npos,
          "on_exit did not confirm ui_closed=1 frame_ok=1");
    CHECK(g_log_buf.find("sym=1 addr=1 nro=1 frames=1 pads=1") != std::string::npos,
          "on_exit call counts mismatch");

    // 13. Verify persisted settings and mod-data directory on disk.
    std::string ini_path = std::string(argv[1]) + "/mod-settings/probe.ini";
    FILE *fp = fopen(ini_path.c_str(), "rb");
    CHECK(fp != nullptr, "expected settings file %s to exist", ini_path.c_str());
    if (fp) {
        char buf[256] = "";
        size_t n = fread(buf, 1, sizeof buf - 1, fp);
        buf[n] = 0;
        fclose(fp);
        CHECK(strstr(buf, "runs = 1") != nullptr || strstr(buf, "runs=1") != nullptr,
              "expected runs=1 in %s, got: %s", ini_path.c_str(), buf);
    }
    std::string data_dir = std::string(argv[1]) + "/mod-data/probe";
    CHECK(plat_dir_exists(data_dir.c_str()), "expected data_dir %s to exist", data_dir.c_str());

    printf("\ntest_plugin_abi: %s (%d failures, %d ImGui vertices rendered)\n",
           g_failures ? "FAILED" : "PASSED", g_failures, total_vtx);
    return g_failures != 0;
}
