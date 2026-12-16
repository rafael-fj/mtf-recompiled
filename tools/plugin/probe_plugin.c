// Probe plugin for mtf-recomp's native plugin ABI (mtf_plugin.h + mtf_ui.h).
// Exercises every API entry and extension("ui", 1), logging verifiable results for --probe-plugin and automated tests.
//
// Build (Windows): zig cc -target x86_64-windows-gnu -std=c11 -O2 -Wall -Wextra -Werror -shared -Iruntime/plugin -o probe.dll tools/plugin/probe_plugin.c
// Build (Linux):   zig cc -target x86_64-linux-gnu.2.31 -std=c11 -O2 -Wall -Wextra -Werror -shared -fPIC -Iruntime/plugin -o libprobe.so tools/plugin/probe_plugin.c
// -DPROBE_REFUSE=1 builds a plugin that registers a hook and declines cleanly to verify rollback + unload.
#include "mtf_ui.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#ifndef PROBE_REFUSE
#define PROBE_REFUSE 0
#endif

#define SYM_TICK "_ZN2nn2os13GetSystemTickEv"

static const MtfPluginApi *g_api;
static const MtfUiApi *g_ui;
static MtfGuestFn g_tick_stock;
static uint64_t g_tick_guest;
static uint64_t g_nro_fn;
static volatile long g_sym_calls;
static volatile long g_addr_calls;
static volatile long g_nro_calls;
static volatile long g_frames;
static volatile long g_pads;
static volatile long g_ui_builds;
static volatile int g_ui_closed;
static volatile int g_exited;
static volatile int g_frame_checks_ok;
static int g_opt_toggle = 1;
static int g_opt_choice = 0;
static double g_opt_range = 50.0;
static char g_opt_text[64] = "Player1";

static void tick_sym_hook(MtfCpu *c) {
    ++g_sym_calls;
    if (g_tick_stock) g_tick_stock(c);
    else g_api->call_original(c);
    c->x[0] = (c->x[0] & 0xffffffffull) | 0x5eed000100000000ull;
}

static void tick_addr_hook(MtfCpu *c) {
    ++g_addr_calls;
    uint64_t r = g_api->call_original(c);
    c->x[0] = (r & 0xffffffffull) | 0x5eed000200000000ull;
}

static void nro_addr_hook(MtfCpu *c) {
    ++g_nro_calls;
    uint64_t r = g_api->call_original(c);
    c->x[0] = (r & 0xffffffffull) | 0x5eed000300000000ull;
}

static void count_export(const char *module, const char *name, uint64_t addr, void *user) {
    (void)module;
    (void)name;
    (void)addr;
    ++*(long *)user;
}

static void count_fn(const char *module, uint64_t addr, int hooked, void *user) {
    (void)module;
    (void)addr;
    long *cnt = (long *)user;
    cnt[0]++;
    cnt[1] += hooked;
}

static void on_game_loaded(void *user) {
    (void)user;
    long ne = 0, nf[2] = {0, 0};
    g_api->guest_exports(NULL, count_export, &ne);
    g_api->function_starts("main", count_fn, nf);
    uint64_t main_base = g_api->module_base("main");
    g_tick_guest = g_api->guest_symbol(SYM_TICK);
    int bad_refused = g_api->override_address(main_base ? main_base + 1 : 1, tick_addr_hook);
    int addr_ok = g_tick_guest ? g_api->override_address(g_tick_guest, tick_addr_hook) : 0;
    g_api->log("on_game_loaded: main=%#llx exports=%ld main_fns=%ld(hooked=%ld) tick=%#llx override_addr=%d bad_refused=%d",
               (unsigned long long)main_base, ne, nf[0], nf[1], (unsigned long long)g_tick_guest, addr_ok, bad_refused);
}

static void on_module_loaded(const char *name, uint64_t base, uint64_t size, void *user) {
    (void)user;
    g_api->log("on_module_loaded: %s base=%#llx size=%#llx", name ? name : "?",
               (unsigned long long)base, (unsigned long long)size);
    if (name && !strcmp(name, "nro") && base) {
        g_nro_fn = g_api->guest_symbol("nro_probe_fn");
        if (g_nro_fn) {
            int ok = g_api->override_address(g_nro_fn, nro_addr_hook);
            g_api->log("on_module_loaded: nro_probe_fn=%#llx post_seal_override=%d",
                       (unsigned long long)g_nro_fn, ok);
        }
    }
}

static void on_guest_frame(MtfCpu *c, uint64_t frame, void *user) {
    (void)user;
    long n = ++g_frames;
    if (n == 1) {
        uint64_t ticks = 0, ns = 0;
        g_api->game_clock(&ticks, &ns);
        int cpu_match = (g_api->current_cpu() == c);

        // Vector register round-trip on v31 + out-of-range check on v32.
        uint8_t saved[16], pat[16], got[16];
        for (int i = 0; i < 16; i++) pat[i] = (uint8_t)(0xa0 + i);
        int v_ok = g_api->vreg_get(c, 31, saved) && g_api->vreg_set(c, 31, pat) &&
                   g_api->vreg_get(c, 31, got) && !memcmp(pat, got, 16) &&
                   g_api->vreg_set(c, 31, saved) && !g_api->vreg_get(c, 32, got);

        // Guest allocation (< 2^39, zeroed, mem_thaw, free + reuse).
        uint64_t b1 = g_api->guest_alloc(100);
        int zeroed = 1;
        if (b1) {
            uint8_t *p = (uint8_t *)mtf_guest_ptr(b1);
            for (int i = 0; i < 100; i++) if (p[i] != 0) zeroed = 0;
            g_api->mem_thaw(b1, 100);
            memset(p, 0x5a, 100);
        }
        g_api->guest_free(b1);
        uint64_t b2 = g_api->guest_alloc(100);
        int alloc_ok = (b1 != 0 && b1 < (1ull << 39) && zeroed && b2 == b1);
        g_api->guest_free(b2);

        // Virtual core away/back and fiber_to_thread.
        int away = g_api->core_away();
        g_api->core_back(&away);
        int fiber_ok = g_api->fiber_to_thread(c) && !g_api->fiber_to_thread(NULL);

        g_frame_checks_ok = (cpu_match && v_ok && alloc_ok && fiber_ok) ? 1 : 0;
        g_api->log("on_guest_frame(%llu): ticks=%llu ns=%llu cpu=%d vreg=%d alloc=%d fiber=%d",
                   (unsigned long long)frame, (unsigned long long)ticks, (unsigned long long)ns,
                   cpu_match, v_ok, alloc_ok, fiber_ok);
    }
}

static void on_pad_filter(MtfPad *pad, void *user) {
    (void)user;
    ++g_pads;
    if (pad && pad->player == 0 && pad->size >= sizeof(MtfPad)) {
        pad->buttons |= (1ull << MTF_PAD_Y);
    }
}

static void build_options_page(const MtfUiBuilder *b, void *user) {
    (void)user;
    ++g_ui_builds;
    const char *names[] = {"n"};
    const char *vals[] = {"42"};
    b->heading(b, b->tr(b, "probe.title", "Probe Options"));
    b->section(b, b->tr(b, "probe.section", "General"));
    b->text(b, MTF_UI_TONE_INFO, b->trf(b, "probe.greeting", "Hello {n}", names, vals, 1));
    b->busy(b, "Working...");
    b->spacer(b, 8.0f);
    b->row_toggle(b, "opt_toggle", "Enable feature", "Toggles probe test option.", &g_opt_toggle);
    const char *choices[] = {"Alpha", "Beta", "Gamma"};
    b->row_choice(b, "opt_choice", "Mode", "Selects probe mode.", choices, 3, &g_opt_choice);
    b->row_range(b, "opt_range", "Volume", NULL, 0.0, 100.0, 5.0, "%.0f %%", &g_opt_range);
    MtfUiTextRule tr = {.size = sizeof tr, .flags = MTF_INPUT_NAME, .min_chars = 3, .max_chars = 16, .rule = "3-16 chars"};
    b->row_text2(b, "opt_name", "Name", "Enter name", g_opt_text, (int)sizeof g_opt_text, &tr);
    b->row_action(b, "opt_act", "Status", "Ready", NULL);
    b->button(b, "opt_btn", "Test Action", MTF_UI_BUTTON_PRIMARY);
    MtfUiIcon av = {.kind = MTF_UI_ICON_AVATAR, .texture = 0, .name = "Mario"};
    b->card(b, "opt_card", "Notice Card", "Everything is wired cleanly.", &av, MTF_UI_TONE_OK);
    b->progress(b, "Progress", 0.65f, NULL, MTF_UI_TONE_INFO);
    b->list_begin(b, "opt_list", "Empty list");
    const char *acts[] = {"Join"};
    MtfUiListItem li = {
        .size = sizeof li, .flags = 0, .id = "item1", .title = "Local Room",
        .detail = "2/4", .subtitle = "Ping 1 ms", .icon = av, .badge = 2,
        .tone = MTF_UI_TONE_OK, .actions = acts, .n_actions = 1,
    };
    b->list_item2(b, &li);
    b->list_end(b);
    b->document(b, "readme");
}

static void on_ui_close(void *user) {
    (void)user;
    g_ui_closed = 1;
}

static void on_exit_cb(void *user) {
    (void)user;
    g_exited = 1;
    g_api->log("on_exit: sym=%ld addr=%ld nro=%ld frames=%ld pads=%ld ui_builds=%ld ui_closed=%d frame_ok=%d",
               g_sym_calls, g_addr_calls, g_nro_calls, g_frames, g_pads, g_ui_builds, g_ui_closed, g_frame_checks_ok);
}

MTF_PLUGIN_EXPORT int mtf_plugin_init(const MtfPluginApi *api, uint32_t api_version, const char **message) {
    g_api = api;
    if (PROBE_REFUSE) {
        api->override_symbol("_ZN_probe_refused_rollback_test", tick_sym_hook);
        if (message) *message = "probe declined on purpose";
        return 1;
    }
    if (api_version < 1 || api->size < sizeof(MtfPluginApi)) {
        if (message) *message = "probe requires plugin API 1";
        return 1;
    }

    api->log("init: API %u (%u B) port=%s game=%s id=%.12s mod=%s dir=%s lang=%s prof=%s mods=%d",
             api_version, api->size, api->port_version, api->game_version, api->game_id,
             api->mod_name, api->mod_dir, api->language, api->profile_name, api->guest_modules());

    g_tick_stock = api->stock(SYM_TICK);
    api->override_symbol(SYM_TICK, tick_sym_hook);
    api->on_game_loaded(on_game_loaded, NULL);
    api->on_module_loaded(on_module_loaded, NULL);
    api->on_guest_frame(on_guest_frame, NULL);
    api->input_filter(on_pad_filter, NULL);
    api->on_exit(on_exit_cb, NULL);

    char runs_buf[32] = "0";
    api->setting_get("runs", runs_buf, sizeof runs_buf);
    long runs = strtol(runs_buf, NULL, 10) + 1;
    snprintf(runs_buf, sizeof runs_buf, "%ld", runs);
    api->setting_set("runs", runs_buf);

    int prev_lock = api->session_lock(1);
    int was_locked = api->session_lock(0);
    api->log("init: runs=%ld session_lock=%d->%d cfg_prof=%s",
             runs, prev_lock, was_locked, api->cfg_get("MTF_PROFILE_DIR") ? "ok" : "null");
    api->notice("probe plugin loaded", 4);

    g_ui = mtf_ui_get(api);
    if (g_ui) {
        char ddir[512] = "";
        int dd_ok = g_ui->data_dir(g_ui->ctx, ddir, sizeof ddir);
        static const char doc[] = "# Probe Doc\n\n- Bullet one\n- **Bold** [Link](https://example.test)\n";
        g_ui->document_set(g_ui->ctx, "readme", doc, sizeof doc - 1);
        g_ui->on_close(g_ui->ctx, on_ui_close, NULL);

        MtfUiPage pg = {
            .size = sizeof pg,
            .layout = MTF_UI_LAYOUT_CONTENT,
            .id = "options",
            .title = "Probe",
            .build = build_options_page,
            .title_key = "probe.title",
        };
        g_ui->page(g_ui->ctx, &pg);

        MtfUiTab tab = {
            .size = sizeof tab,
            .where = MTF_UI_TAB_OVERLAY,
            .id = "probe_tab",
            .title = "Probe",
            .badge = 1,
            .order = 10,
            .page = "options",
            .title_key = "probe.tab",
        };
        g_ui->tab(g_ui->ctx, &tab);

        MtfUiToast toast = {
            .size = sizeof toast,
            .tone = MTF_UI_TONE_OK,
            .id = "probe_ready",
            .title = "Probe",
            .text = "Probe UI extension active",
            .seconds = 4.0f,
        };
        g_ui->toast(g_ui->ctx, &toast);

        char fmt_out[128] = "";
        const char *fn[] = {"n"};
        const char *fv[] = {"7"};
        g_ui->format(g_ui->ctx, "probe.greeting", "Hello {n}", fn, fv, 1, fmt_out, sizeof fmt_out);
        api->log("init: ui v%u data_dir=%d (%s) fmt=\"%s\"", g_ui->version, dd_ok, ddir, fmt_out);
    }
    return 0;
}
