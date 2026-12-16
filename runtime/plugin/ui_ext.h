// Internal bridge between runtime/plugin/ui_mods.cpp (extension "ui", v1) and runtime/ui/menu.cpp.
#ifndef MTF_UI_EXT_H
#define MTF_UI_EXT_H

#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

// Called by menu.cpp to let plugins open core tabs ("core:mods", "core:settings", "core:settings/<tab>").
void ui_mods_set_core_opener(void (*fn)(const char *core_page));

// Returns 1 if any notice, plugin toast, standalone popup, or SHOW_NOW question needs the overlay active.
int ui_mods_overlay_active(void);

// Returns 1 if a standalone plugin popup or SHOW_NOW question wants input while the F1 menu itself is closed.
int ui_mods_takes_input(void);

// Returns 1 while the plugin on-screen keyboard modal is open (suppresses keyboard-as-gamepad navigation).
int ui_mods_osk_open(void);

// Built-in Mods tab inside the F1 menu.
void ui_mods_draw_tab_mods(float scale);

// Extra plugin-registered overlay tabs (MtfUiApi.tab), sorted by order.
int ui_mods_extra_tab_count(void);
const char *ui_mods_extra_tab_label(int idx, char *buf, size_t cap);
void ui_mods_draw_extra_tab(int idx, float scale);

// Draws notices, toasts, drawers, popups, modal questions, and the on-screen keyboard.
// Sets *modal_out = 1 while a modal/drawer/popup/OSK/sub-page consumes Esc/B so F1 menu does not close under it.
void ui_mods_draw_overlays(uint32_t w, uint32_t h, float scale, int menu_open, int *modal_out);

// Called when the F1 menu resets/closes.
void ui_mods_on_menu_close(void);

// Implemented in menu.cpp (bridges SDL_SetClipboardText without dragging SDL3 headers into plugin/).
int menu_clipboard_set(const char *utf8);

#ifdef __cplusplus
}
#endif

#endif
