// Internal runtime hooks for the native plugin loader (runtime/plugin/plugin.c).
#ifndef MTF_PLUGIN_INTERNAL_H
#define MTF_PLUGIN_INTERNAL_H

#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

typedef struct Cpu Cpu;

// Command-line --mod NAME registration (called in main.c before plugins_load).
void plugins_add_cli_mod(const char *name);

// Boot life cycle (called in boot.c and loader.c).
void plugins_load(void);
void plugins_game_loaded(void);
void plugins_started(void);
void plugins_module_loaded(const char *name, uint64_t base, uint64_t size);
void plugins_guest_frame(Cpu *c, uint64_t frame);
void plugins_exit(void);

// Input and session lock hooks (called in input.c and cheats.c).
void plugins_input_filter(int player, uint64_t *buttons, int32_t sticks[4]);
int plugins_session_locked(void);

// Generic top-center notice state (read by ui/menu.cpp). Returns 1 if an active notice is showing.
int plugins_active_notice(char *out, size_t cap, double *elapsed_out, double *total_out);
void plugins_post_notice(const char *utf8, int seconds);

// Loaded / declined plugin listing for the in-game Mods tab.
typedef struct {
    const char *mod_name;
    const char *mod_dir;
    const char *file;
    int active;            // 1 loaded, 0 declined/failed
    const char *reason;    // refusal message when active == 0, else ""
} PluginRecord;

int plugins_record_count(void);
int plugins_record_get(int i, PluginRecord *out);

// Extension provider hook (wired by ui_ext.c for extension("ui", 1)).
typedef struct {
    void (*game_start)(const char *profile_dir);
    const void *(*get_api)(int slot, const char *mod_name, const char *mod_dir, const char *file,
                           const char *ext_name, uint32_t version);
    void (*game_init)(int slot, void *lib, const char *mod_name, const char *mod_dir, const char *file);
    void (*drop)(int slot);
    void (*host_end)(void);
} PluginUiHooks;

void plugins_set_ui_hooks(const PluginUiHooks *hooks);

// Self-test mode (--probe-plugin).
int probe_plugin(void);

#ifdef __cplusplus
}
#endif

#endif
