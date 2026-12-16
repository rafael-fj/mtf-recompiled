// Minimal example native plugin for mtf-recomp (mtf_plugin.h + mtf_ui.h).
// Build (Windows): zig cc -target x86_64-windows-gnu -std=c11 -O2 -Wall -Wextra -shared -Iruntime/plugin -o example.dll tools/plugin/example_plugin.c
// Build (Linux):   zig cc -target x86_64-linux-gnu.2.31 -std=c11 -O2 -Wall -Wextra -shared -fPIC -Iruntime/plugin -o libexample.so tools/plugin/example_plugin.c
// Install into <game>/mods/example/plugin/ and enable via mtf.ini `MODS = example` or `--mod example`.
#include "mtf_ui.h"

#include <string.h>

static const MtfPluginApi *g_api;
static const MtfUiApi *g_ui;
static int g_enabled = 1;

static void on_game_loaded(void *user) {
    (void)user;
    g_api->log("game %s loaded: main at %#llx, sdk at %#llx",
               g_api->game_version,
               (unsigned long long)g_api->module_base("main"),
               (unsigned long long)g_api->module_base("sdk"));
}

static void on_module_loaded(const char *name, uint64_t base, uint64_t size, void *user) {
    (void)user;
    g_api->log("dynamic module %s mapped at %#llx (%#llx bytes)",
               name, (unsigned long long)base, (unsigned long long)size);
}

static void build_options(const MtfUiBuilder *b, void *user) {
    (void)user;
    b->section(b, "Example Plugin");
    if (b->row_toggle(b, "enabled", "Enable example feature", "Stored in mod-settings/example.ini.", &g_enabled)) {
        g_api->setting_set("enabled", g_enabled ? "1" : "0");
    }
}

static void on_exit_cb(void *user) {
    (void)user;
    g_api->log("example plugin shutting down");
}

MTF_PLUGIN_EXPORT int mtf_plugin_init(const MtfPluginApi *api, uint32_t api_version, const char **message) {
    if (api_version < 1 || api->size < sizeof(MtfPluginApi)) {
        if (message) *message = "example plugin requires plugin API 1";
        return 1;
    }
    if (strcmp(api->game_version, "1.1.1") != 0) {
        if (message) *message = "example plugin supports game version 1.1.1 only";
        return 1;
    }
    g_api = api;

    char val[16] = "";
    if (api->setting_get("enabled", val, sizeof val)) g_enabled = strcmp(val, "0") != 0;

    api->on_game_loaded(on_game_loaded, NULL);
    api->on_module_loaded(on_module_loaded, NULL);
    api->on_exit(on_exit_cb, NULL);

    g_ui = mtf_ui_get(api);
    if (g_ui) {
        MtfUiPage pg = {
            .size = sizeof pg,
            .layout = MTF_UI_LAYOUT_CONTENT,
            .id = "options",
            .title = "Example",
            .build = build_options,
        };
        g_ui->page(g_ui->ctx, &pg);
    }

    api->notice("Example plugin loaded", 3);
    return 0;
}
