# MTF Recomp — Status Breakdown

**Last updated:** 2026-11-29 (`v1.0.2`)  
**Target:** *Mario Tennis Fever* (Switch 2 / `Ounce`, Title ID `0400D4201C6EA000`, Update `1.1.1` / `v327680`)

This page explains how each percentage on the main status summary is calculated and what has been verified vs. what remains partial or GPU-specific.

---

## Percentage Methodology

| Area | Current | What the percentage means | Verified & Working | Known Gaps / Pending |
| :--- | :---: | :--- | :--- | :--- |
| **ARM64 Static Lifting (`main` + `sdk` + `nro0`)** | **98%** | Functions lifted cleanly to C, compiled, and linked into `mtf-recomp.exe` | 110,464 lifted functions (`1,589` `main` + `47,907` `sdk` + `60,968` `nro0`); 119,955 Unicorn diff cases passed; 0 unsupported in `main`+`sdk` | 1 remaining `ldst` edge case in `nro0` (non-blocking in tested modes) |
| **Horizon OS HLE & Kernel** | **90%** | OS primitives, FS/RomFS, threading, preemption, and `ro::LoadModule` | Clean boot, save persistence (`profile/`), async preemption, `nro0` runtime unpack, in-memory Cheats | Network/online Nintendo services stubbed locally (no NSO, no `nn::ldn` Link Play); only menu/match flows covered by recorded replays are verified; rarely used modes less tested |
| **Vulkan 1.3 Renderer (NVIDIA)** | **92%** | Frame pacing, shader translation, post-processing, and visual parity | `35,045 / 35,045` shaders translated; Gate F5 **0 validation errors / 0 warnings** on RTX 5070 Ti; HDR10, FSR 1, DLAA/DLSS, Frame Gen, 60 Hz sim | Occasional minor shader/input type warnings logged in `answers.tsv`; validation was verified on recorded menu replay, not every mode; remaining shader-compile stutter on first run |
| **Vulkan 1.3 Renderer (AMD)** | **85%** | Boot, match entry, colors, and effects on AMD GPUs | Boots and enters matches without crashing on AMD (`amdvlk64.dll 24.30.66`); DLAA/DLSS auto-disabled; `GeometryShaderPassthroughNV` & `ViewportMaskNV` (`MultiViewport` when `SHADOW_SCALE >= 2`) lowered to standard Vulkan GS; `MTF_GPL_DRAW_LINK=0` & `MTF_PIPE_PREWARM_BLOCK_MS=3000` | Only one RDNA 2 iGPU (`24.30.66`) verified in-match; discrete RDNA 3/4 testers report GPL/pipeline-compile hitches (AMD LLPC fast-link on the drawing thread); cascade 0 only on `SHADOW_SCALE=1` / Low preset to preserve iGPU FPS; Vulkan validation not yet replayed on AMD for `v1.0.2` |
| **Audio (`audren` REV15) & Video (VP9)** | **93%** | Music, SFX, voice clips, and cutscenes | SDL3 `48000 Hz` 96-voice `audren` REV15 + `libvpx` VP9 `2560x1440` cutscenes | Minor audio crackle possible under heavy shader compilation stutter |
| **UI, Controls & HDR Calibration** | **92%** | In-game `F1` overlay, localization (`en` / `pt-BR`), input remapping, HDR10 | Draggable sliders + `Ctrl+Click` typing; automatic `Render Scale 100%` + `Bilinear` lock when HDR is active; live `Game Brightness` / `Peak Nits` / `UI Brightness`; SDL3 controllers + keyboard remap | First launch / GPU switch pipeline prewarm blocks window opening for several seconds (console progress message added) |
| **Multiplayer & Remote Play** | **80%** | Local `P1`–`P4` + browser streaming | WebRTC UDP DataChannel + automatic WebSocket fallback, Cloudflare Tunnel (`cloudflared.exe`), Local Host, `AV1` (Chromium) / `H.264` (Firefox) + `Opus`, `Performance`/`Balanced`/`Quality` presets, AV1 decoder fallback to H.264/VP8, WS keyframe backpressure, 1.5 s remote-input grace window (`v1.0.2`) | Requires user-hosted `cloudflared.exe` for WAN IP privacy; strict symmetric NATs fall back to WebSocket; **Firefox** supports **H.264** (VP8 fallback) only; the `v1.0.2` fixes were reproduced from one tester's log and not yet confirmed across several networks/browsers; no native online play (`nn::ldn`/NSO) |
| **Packaging, Launcher & Updates** | **85%** | Self-contained Windows installer, RecompLauncher SDK, updater | Self-contained `MTF-Recomp-v*-Windows-x64.zip` (`MTF-Recomp-Setup.exe` + prebuilt `libmtfrt.a` toolchain), RecompLauncher Levels 1–3, in-game GitHub update notifier | In-place update over a running install and `prepare.done` were broken in `v1.0.0`/`v1.0.1` (fixed in `v1.0.2`, awaiting field confirmation); Windows x64 only; Linux/Steam Deck `--prepare` is experimental |

---

## GPU & Platform Compatibility Notes

- **NVIDIA (Ada / Blackwell / Turing+):** Primary verified target. Full visual parity including ball trails, shadow cascades (`VK_NV_viewport_array2`), DLAA/DLSS, Optical-Flow Frame Generation, and HDR10.
- **AMD (RDNA 2 iGPU `24.30.66` tested):** Playable from menu into match with accurate 3D colors (`GeometryShaderPassthroughNV` -> standard Geometry Shader lowering), full A/B/Y ball trails (see `obstacles-and-quirks.md` #30) and zero Vulkan validation errors on boot. Other AMD GPUs are only covered by tester reports (pipeline-compile hitches).
- **Intel:** Untested in `v0.1.6` (portable `GeometryShaderPassthroughNV` lowering and `VK_NV_*` guards apply automatically).
