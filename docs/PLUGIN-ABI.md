# Native Plugin ABI (`mtf_plugin.h` / `mtf_ui.h`)

Status: **API version 1** (`runtime/plugin/mtf_plugin.h`, `runtime/plugin/mtf_ui.h`).

This document specifies the generic native plugin interface of `mtf-recomp`. A plugin is a self-contained shared library (`.dll` on Windows, `.so` on Linux) that includes only `mtf_plugin.h` (and optionally `mtf_ui.h`) and links against nothing of `mtf-recomp`.

The runtime stays generic and offline: it embeds no online service, names no mod, and adds no host network client. Any plugin that wants to hook SDK or game functions does so purely through the generic override, memory, thread, input, and UI entries below.

---

## Mods on disk

```text
<game folder>/mods/<mod>/
    plugin/*.dll | *.so     every library exporting mtf_plugin_init is loaded
    i18n/<lang>.json        optional flat JSON translation catalogs for extension("ui", 1)
    ...                     mod-private assets and data (api->mod_dir)
```

Persistent per-profile files live outside `mods/` so updating or replacing a mod keeps user data:

- `<profile>/mod-settings/<mod>.ini` — key/value settings via `setting_get` / `setting_set` (written atomically).
- `<profile>/mod-data/<mod>/` — arbitrary mod data directory returned by `MtfUiApi.data_dir`.

### Enabling mods

Mod names are enabled additively from three sources (duplicates load once, up to 32 plugin libraries total):

1. `mtf.ini`: `MODS = mod_a, mod_b`
2. Environment: `MTF_MODS=mod_a,mod_b`
3. Command line: `--mod mod_a --mod mod_b` (repeatable)

Additional developer switches:

- `MTF_MODS_DIR=<path>` — load mods from `<path>/<mod>/plugin/` instead of `<exe_dir>/mods/<mod>/plugin/`.
- `MTF_NO_MODS=1` — disable all plugin loading for the run regardless of `mtf.ini` or `--mod`.

When no mod is enabled, the plugin loader returns immediately with zero runtime overhead.

---

## Entry point and life cycle

Every plugin library exports one C function:

```c
MTF_PLUGIN_EXPORT int mtf_plugin_init(const MtfPluginApi *api, uint32_t api_version, const char **message);
```

- Return `0` to stay loaded.
- Return non-zero to decline cleanly (e.g., unsupported `game_version` or `game_id`). The runtime rolls back any registrations made during `mtf_plugin_init`, unloads the library (`FreeLibrary` / `dlclose`), logs `*message` (if set), and displays a notice to the player.
- Optionally export `mtf_ui_init(const MtfUiApi *ui, uint32_t ui_version, const char **message)`; when present, it runs immediately after a successful `mtf_plugin_init`.

Boot sequence:

1. `mem_init()` reserves guest address space and loads `mtf.ini` (or `mtf-<N>.ini` with `--instance N`).
2. `plugins_load()` opens enabled plugin libraries and calls `mtf_plugin_init` (and `mtf_ui_init` if exported).
3. `ldr_load()` loads and relocates the ExeFS modules (`main`, `sdk`), resolving imports against plugin overrides, runtime overrides/observers, and guest definitions.
4. `plugins_game_loaded()` invokes every `on_game_loaded` callback. `module_base("main")`, `guest_symbol`, and `override_address` are valid here.
5. `hostfn_seal()` builds and seals the dispatch table (applying pre-registered address overrides).
6. Guest boot starts (`nn::init::Start` -> `nnMain`).
7. When `nn::ro::LoadModule` unpacks and relocates a dynamic module (such as `"nro"`), `plugins_module_loaded("nro", base, size)` invokes every `on_module_loaded` callback before `DT_INIT` runs. Guest memory for the module is mapped and readable here (for check-word verification), and `override_address` is accepted for lifted function starts inside that module.
8. On every presented frame (`nvnQueuePresentTexture`), `on_guest_frame` callbacks run on the presenting guest thread before the present wait.
9. On orderly shutdown (window close, menu Quit, or guest `ExitProcess`), `on_exit` callbacks and UI `on_close` callbacks run once before `plat_exit`.

---

## Hooks and overrides

- **`override_symbol(name, fn)`** (from `mtf_plugin_init` only): overrides every module's reference to `name` (`main`, `sdk`, and runtime-loaded NROs). If two plugins override the same symbol, the later plugin wins.
- **`stock(name)`**: returns the runtime's own `HOST_OVERRIDE` or `HOST_OBSERVER` for `name` (or `NULL` if none), allowing a plugin to delegate cleanly to stock HLE behavior.
- **`override_address(addr, fn)`** (from `mtf_plugin_init`, `on_game_loaded`, or `on_module_loaded`): redirects indirect calls (virtual calls, function pointers, PLT) targeting lifted guest function start `addr` to `fn` via the 64-bit host dispatch table (working across arbitrary 64-bit DLL load distances). Non-function-start addresses are refused without terminating the process.
- **`call_original(c)`**: inside a symbol override, invokes the underlying guest definition (if any); inside an address override, invokes the original lifted function at `c->pc`.
- **Direct calls:** in a static recompilation, intra-module `BL`/`B` instructions compile to direct C calls and bypass the dispatch table unless built as hook sites. Cross-module calls (`nro` -> `sdk`, `main` -> `sdk`) go through PLT stubs and are always caught by `override_symbol`.

---

## CPU, memory, threads, and fibers

- **`MtfCpu`** is an ABI-stable prefix of `runtime/cpu.h`'s `Cpu` (`x[32]`, `sp` at +256, `pc` at +264), verified by `_Static_assert` at compile time. Vector registers `v0..v31` are accessed via `vreg_get` / `vreg_set`.
- **1:1 guest memory:** guest addresses below `2^39` are host pointers (`mtf_guest_ptr`). Use `guest_alloc` / `guest_free` when allocating buffers passed to guest code or Horizon IPC descriptors (which hold 39-bit addresses). Call `mem_thaw(addr, size)` before writing directly into guest heap memory from a host syscall to wake write-watch frozen pages and commit lazy heap pages.
- **Virtual cores:** `mtf-recomp` schedules guest threads across 6 virtual cores (`NCORE = 6`). Any plugin override that blocks on host I/O, sockets, or sleeps MUST bracket the wait with `int away = api->core_away(); ... api->core_back(&away);`.
- **Fibers:** `fiber_to_thread(c)` suspends the calling guest thread's current `nn::os` fiber and resumes the thread's own base context (`SwitchToFiber(0)`).
- **Plugin threads:** never call `call()` or `call_original()` from a plugin-created host thread; queue guest work to `on_guest_frame` or a frequently called override.

---

## Input, session lock, notices, and UI (`extension("ui", 1)`)

- **`input_filter(fn, user)`** runs on pad polls before the game reads input, allowing a plugin to inspect, modify, or replace controller state for players 1–4.
- **`session_lock(locked)`** disables scripted/replayed input (`MTF_INPUT_FILE`, `MTF_INPUT_REPLAY`, `MTF_INPUT_SCRIPT`) and cheats while held, and logs a warning if `MTF_VSYNC_HZ != 60`.
- **`notice(utf8, seconds)`** displays a non-blocking top-center banner over the game window whether the F1 menu is open or closed.
- **`extension("ui", 1)` (`mtf_ui.h`)** exposes a declarative UI builder rendered inside `mtf-recomp`'s Dear ImGui F1 overlay:
  - Adds a **Mods** tab listing enabled mods and opening each mod's `"options"` page, plus plugin-registered overlay tabs (`MtfUiApi.tab`).
  - Supports `CONTENT` and `SIDEBAR_CONTENT` pages, `PAGE` navigation stack, `DRAWER` side panels, and `POPUP` modals (which can open over the game even when F1 is closed).
  - Supports sections, headings, toned text, spinners, spacers, progress bars, toggles, choices, ranges, action rows, buttons, cards, lists (`list_item` / `list_item2` with avatar discs, badges, subtitles, and actions), inline modal questions (`ask`), Markdown documents, multi-column layout, and text input (`row_text` / `row_text2`) with a built-in ImGui On-Screen Keyboard and PC keyboard entry.
  - Supports interactive toasts (`MtfUiApi.toast`), queued modal questions (`MtfUiApi.ask`, including `MTF_UI_ASK_SHOW_NOW`), clipboard copy, browser URL launch, per-profile `data_dir`, and lazy `<mod>/i18n/<lang>.json` translation catalogs (`lang -> base -> en -> fallback`) with `{name}` formatting.

---

## Forward compatibility

Both `MtfPluginApi` and `MtfUiApi` (and `MtfUiBuilder`, `MtfPad`, and all UI registration structs) start with `uint32_t size`. New entries are only ever appended at the end. Plugins must check `MTF_PLUGIN_HAS(api, field)` / `MTF_UI_HAS(ui, Type, field)` before touching fields added after their minimum required version.
