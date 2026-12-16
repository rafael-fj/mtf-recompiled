#!/usr/bin/env python3
"""End-to-end verification of mtf-recomp's native plugin ABI and ImGui UI extension.

Builds probe_plugin.c (normal + PROBE_REFUSE) and example_plugin.c for both Windows (.dll) and Linux (.so),
links the real runtime plugin/dispatch/hostfn/cfg/ui_mods/ImGui code into a headless test runner, stages a
temporary mods/ + profile/ tree under build/plugin-test/, and runs all ABI assertions without needing a game dump.
"""

from __future__ import annotations

import json
import os
import shutil
import subprocess
import sys
from pathlib import Path

ROOT = Path(__file__).resolve().parents[2]
OUT = ROOT / "build" / "plugin-test"


def run(cmd: list[str], env: dict[str, str] | None = None) -> None:
    print("+", " ".join(cmd), flush=True)
    subprocess.run(cmd, cwd=ROOT, env=env, check=True)


def find_compiler() -> tuple[list[str], list[str], bool]:
    if shutil.which("zig"):
        return ["zig", "cc"], ["zig", "c++"], True
    cc = shutil.which("clang") or shutil.which("gcc")
    cxx = shutil.which("clang++") or shutil.which("g++")
    if cc and cxx:
        return [cc], [cxx], False
    raise RuntimeError("Need zig or clang/gcc in PATH to run plugin ABI tests")


def main() -> int:
    cc, cxx, is_zig = find_compiler()
    if OUT.exists():
        shutil.rmtree(OUT)
    obj_dir = OUT / "obj"
    mods_dir = OUT / "mods"
    profile_dir = OUT / "profile"
    (mods_dir / "probe" / "plugin").mkdir(parents=True)
    (mods_dir / "probe" / "i18n").mkdir(parents=True)
    (mods_dir / "refuse" / "plugin").mkdir(parents=True)
    (mods_dir / "example" / "plugin").mkdir(parents=True)
    obj_dir.mkdir(parents=True)
    profile_dir.mkdir(parents=True)

    # Localized strings for probe plugin i18n check.
    (mods_dir / "probe" / "i18n" / "en.json").write_text(
        json.dumps(
            {
                "probe.title": "Probe Options Localized",
                "probe.tab": "Probe Tab",
                "probe.section": "Localized Section",
                "probe.greeting": "Localized hello {n}!",
            },
            indent=2,
        )
        + "\n",
        encoding="utf-8",
    )

    plugin_inc = f"-I{ROOT / 'runtime' / 'plugin'}"

    # 1. Cross-compile plugins for both Windows (.dll) and Linux (.so) when zig is available, else native.
    targets: list[tuple[str, list[str], str, str]] = []
    if is_zig:
        targets = [
            ("win", ["-target", "x86_64-windows-gnu"], "", ".dll"),
            ("linux", ["-target", "x86_64-linux-gnu.2.31", "-fPIC"], "lib", ".so"),
        ]
    elif sys.platform == "win32":
        targets = [("win", [], "", ".dll")]
    else:
        targets = [("linux", ["-fPIC"], "lib", ".so")]

    for tag, tflags, pref, ext in targets:
        probe_out = (
            mods_dir / "probe" / "plugin" / f"{pref}probe{ext}"
            if (tag == "win") == (sys.platform == "win32")
            else OUT / f"{pref}probe_{tag}{ext}"
        )
        refuse_out = (
            mods_dir / "refuse" / "plugin" / f"{pref}probe_refuse{ext}"
            if (tag == "win") == (sys.platform == "win32")
            else OUT / f"{pref}probe_refuse_{tag}{ext}"
        )
        ex_out = (
            mods_dir / "example" / "plugin" / f"{pref}example{ext}"
            if (tag == "win") == (sys.platform == "win32")
            else OUT / f"{pref}example_{tag}{ext}"
        )
        common_c = [*cc, *tflags, "-std=c11", "-O2", "-Wall", "-Wextra", "-Werror", "-shared", plugin_inc]
        run([*common_c, "-o", str(probe_out), str(ROOT / "tools/plugin/probe_plugin.c")])
        run([*common_c, "-DPROBE_REFUSE=1", "-o", str(refuse_out), str(ROOT / "tools/plugin/probe_plugin.c")])
        run([*common_c, "-o", str(ex_out), str(ROOT / "tools/plugin/example_plugin.c")])

    # 2. Build and run the native host ABI test binary linking the real runtime files + ImGui.
    is_win = sys.platform == "win32"
    host_tflags = (
        ["-target", "x86_64-windows-gnu", "-mcpu=x86_64_v2"]
        if (is_zig and is_win)
        else (["-target", "x86_64-linux-gnu.2.31", "-mcpu=x86_64_v2"] if is_zig else ["-march=x86-64-v2"])
    )
    defs = (
        ["-DWINVER=0x0a00"] if (is_win and is_zig)
        else (["-D_WIN32_WINNT=0x0A00", "-DWINVER=0x0A00"] if is_win else ["-D_GNU_SOURCE"])
    )
    incs = [f"-I{ROOT / 'runtime'}", f"-I{ROOT / 'runtime' / 'third_party' / 'imgui'}"]

    c_sources = [
        "runtime/cfg.c",
        "runtime/dispatch.c",
        "runtime/hostfn.c",
        "runtime/ui_text.c",
        "runtime/plugin/mod_settings.c",
        "runtime/plugin/mod_text.c",
        "runtime/plugin/plugin.c",
        "runtime/platform/common.c",
        "runtime/platform/win32.c" if is_win else "runtime/platform/linux.c",
    ]
    cpp20_sources = [
        "runtime/plugin/ui_mods.cpp",
        "tools/plugin/test_plugin_abi_host.cpp",
    ]
    imgui_sources = [
        "runtime/third_party/imgui/imgui.cpp",
        "runtime/third_party/imgui/imgui_draw.cpp",
        "runtime/third_party/imgui/imgui_tables.cpp",
        "runtime/third_party/imgui/imgui_widgets.cpp",
    ]

    objs: list[str] = []
    for rel in c_sources:
        obj = obj_dir / (rel.replace("/", "_") + ".o")
        run([*cc, *host_tflags, "-std=gnu17", "-O2", "-Wall", "-fno-strict-aliasing", *defs, *incs, "-c", str(ROOT / rel), "-o", str(obj)])
        objs.append(str(obj))

    for rel in cpp20_sources:
        obj = obj_dir / (rel.replace("/", "_") + ".o")
        run([*cxx, *host_tflags, "-std=c++20", "-O2", "-Wall", "-fno-strict-aliasing", *defs, *incs, "-c", str(ROOT / rel), "-o", str(obj)])
        objs.append(str(obj))

    for rel in imgui_sources:
        obj = obj_dir / (rel.replace("/", "_") + ".o")
        run([*cxx, *host_tflags, "-std=c++17", "-O2", "-w", *defs, *incs, "-c", str(ROOT / rel), "-o", str(obj)])
        objs.append(str(obj))

    exe = OUT / ("test_plugin_abi.exe" if is_win else "test_plugin_abi")
    link_libs = (
        ["-lbcrypt", "-lpsapi", "-lpdh", "-lrstrtmgr", "-lshell32", "-lwinmm", "-luser32", "-ladvapi32"]
        if is_win
        else ["-lpthread", "-ldl", "-lm"]
    )
    run([*cxx, *host_tflags, "-o", str(exe), *objs, *link_libs])

    env = os.environ.copy()
    env["MTF_MODS_DIR"] = str(mods_dir)
    env["MTF_MODS"] = "refuse,probe"
    env.pop("MTF_NO_MODS", None)
    run([str(exe), str(profile_dir)], env=env)
    return 0


if __name__ == "__main__":
    sys.exit(main())
