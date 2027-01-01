#!/usr/bin/env python3
"""Round 2 host contract checks.

These tests cover the guest-free public target and the portable path/VM
helpers.  They do not claim to validate MSVC, the Windows SDK, FromApp imports,
or execution on an Xbox; those require the Windows gate described in AGENTS.md.
"""
from __future__ import annotations

import os
import re
import subprocess
import sys
import tempfile
from pathlib import Path

ROOT = Path(__file__).resolve().parents[1]
failures: list[str] = []


def check(condition: bool, message: str) -> None:
    if not condition:
        failures.append(message)


def code_only(text: str) -> str:
    text = re.sub(r"/\*.*?\*/", "", text, flags=re.S)
    return re.sub(r"//[^\n]*", "", text)


def audit_contract() -> None:
    cmake = code_only((ROOT / "xbox/CMakeLists.txt").read_text(encoding="utf-8"))
    # Keep comments out of this source-selection check while preserving the
    # executable CMake language (including its quoted add_executable lines).
    cmake = "\n".join(line.split("#", 1)[0] for line in cmake.splitlines())
    for source in ("XboxShell.cpp", "if2_graphics.cpp", "if2_gamepad_bridge.cpp",
                   "pad_uwp.c", "if2_dryrun_audio_stub.c", "if2_uwp_adapters",
                   "dryrun_guest.cpp",
                   "uwp_fs.c", "boot_log.c", "ppu_recomp_stub.c"):
        check(source in cmake, f"public UWP target is missing {source}")
    executable = re.search(r"add_executable\(InFamous2Recomp\b(.*?)\)", cmake, re.S)
    check(executable is not None, "public UWP executable source block")
    public_cmake = executable.group(1) if executable else ""
    for source in ("ps3recomp_runtime", "generated/ppu", "src/main.cpp"):
        check(source not in public_cmake, f"public dry-run target contains {source}")
    # Video/game sources may be compiled into the separate, unlinked archive;
    # they must not be pulled into the public executable's source list.
    check("if2_uwp_video_and_src" in cmake, "separate UWP compile archive is missing")
    check(not re.search(r"target_link_libraries\(InFamous2Recomp[^)]*if2_uwp_video_and_src", cmake, re.S),
          "compile archive must not be linked into the dry-run executable")
    for source in ("cellAudio.c", "cellPad.c", "cellFs.c", "cellGame.c",
                   "cellSaveData.c", "options.c", "ppu_fs.cpp", "sys_fs.c", "ss_ui.c"):
        check(source in cmake, f"UWP adapter target is missing {source}")
    check("xaudio2.lib" in cmake, "UWP adapter target must link xaudio2.lib")

    stub = (ROOT / "xbox/ppu_recomp_stub.c").read_text(encoding="utf-8")
    check(re.search(r"function_table_count\s*=\s*0\s*;", stub) is not None,
          "synthetic PPU table must have an explicit zero count")
    dryrun = (ROOT / "xbox/dryrun_guest.cpp").read_text(encoding="utf-8")
    check("IF2_UWP_DRYRUN" in dryrun, "dry-run compile/environment guard")
    check("function_table_count != 0" in dryrun and "return 5" in dryrun,
          "nonempty PPU table must be rejected")

    # Desktop module loading and desktop path APIs must not be hidden behind
    # the UWP adapter.  FromAppW spellings do not match these expressions.
    forbidden = (
        "GetModuleHandle", "LoadLibrary", "GetProcAddress", "FreeLibrary",
        "MoveFileW(", "ReplaceFileW(", "CreateFileW(", "CreateDirectoryW(",
        "GetFileAttributesExW(", "DeleteFileW(", "RemoveDirectoryW(",
        "FindFirstFileW(", "FindFirstFileA(", "GetModuleFileNameA(",
    )
    for name in ("xbox/uwp_fs.c", "xbox/boot_log.c", "xbox/dryrun_guest.cpp",
                 "xbox/ppu_recomp_stub.c", "xbox/if2_gamepad_bridge.cpp",
                 "xbox/pad_uwp.c", "xbox/if2_dryrun_audio_stub.c"):
        path = ROOT / name
        check(path.is_file(), f"missing Round 2 source {name}")
        if not path.is_file():
            continue
        code = code_only(path.read_text(encoding="utf-8", errors="ignore"))
        for token in forbidden:
            check(token not in code, f"desktop API {token} in {name}")

    # The 64-bit PS3 size contract must not narrow through UCRT off_t.
    for name, symbol in (
        ("ps3recomp/libs/filesystem/cellFs.c", "uwp_truncate"),
        ("ps3recomp/libs/filesystem/cellFs.c", "uwp_ftruncate"),
        ("ps3recomp/runtime/syscalls/sys_fs.c", "uwp_ftruncate"),
        ("ps3recomp/libs/system/cellSaveData.c", "uwp_ftruncate"),
    ):
        text = (ROOT / name).read_text(encoding="utf-8", errors="ignore")
        check(symbol in text, f"{name} does not use the 64-bit {symbol} adapter")

    bridge = (ROOT / "xbox/if2_gamepad_bridge.cpp").read_text(encoding="utf-8")
    poll_body = bridge.split("if2_uwp_poll_gamepads", 1)[1]
    check("Gamepad::Gamepads()" not in poll_body,
          "frame input must use the event-cached gamepad list")
    check("Gamepad::GamepadAdded" in bridge and "Gamepad::GamepadRemoved" in bridge,
          "gamepad hotplug events must maintain the cache")

    shell = (ROOT / "xbox/XboxShell.cpp").read_text(encoding="utf-8")
    for symbol in ("uwp_fs_probe_usb", "PublishVfsRoots", "PS3_VFS_ROOT",
                   "PS3_HDD0_ROOT", "PS3_HDD1_ROOT", "PS3_ISO_PATH"):
        check(symbol in shell, f"shell root publication is missing {symbol}")
    for token in ("GetFullPathNameA(", "GetModuleFileNameA(", "MoveFileExA(",
                  "DeleteFileA(", "CreateDirectoryA(", "GetFileAttributesA("):
        check(token not in code_only(shell), f"desktop path API {token} in XboxShell.cpp")
    check("if2_uwp_shutdown_gamepad_bridge();" in shell,
          "shell teardown must revoke the gamepad cache events")
    check("cellAudio_host_suspend();" in shell and "cellAudio_host_resume();" in shell,
          "PLM audio lifecycle hooks must remain connected")

    vfs = (ROOT / "xbox/uwp_vfs_paths.h").read_text(encoding="utf-8")
    for symbol in ("dev_flash", "dev_usb000", "roots->flash", "roots->usb"):
        check(symbol in vfs, f"UWP VFS does not handle {symbol}")
    shim = (ROOT / "xbox/uwp_include/unistd.h").read_text(encoding="utf-8")
    check("#    define getcwd" in shim, "UWP getcwd route is missing")
    check("#    define access" not in shim and "#    define chdir" not in shim,
          "unused process-wide access/chdir routes must not return")
    savedata = (ROOT / "ps3recomp/libs/system/cellSaveData.c").read_text(encoding="utf-8")
    check("no absolute savedata root" in savedata and "if (!root || !*root)" in savedata,
          "save operations must fail closed without an absolute root")
    uwp_fs = (ROOT / "xbox/uwp_fs.c").read_text(encoding="utf-8")
    uwp_code = code_only(uwp_fs)
    for token in ("CREATE_NEW", "CREATE_ALWAYS", "OPEN_ALWAYS", "TRUNCATE_EXISTING",
                  "ReplaceFileFromAppW", "MoveFileFromAppW"):
        check(token in uwp_code, f"FromApp file operation is missing {token}")
    check("SetCurrentDirectory" not in uwp_code,
          "UWP must not mutate the process-wide current directory")
    check("if2_uwp_host_root_ok" in shell, "shell must reject relative storage roots")

    vm = (ROOT / "ps3recomp/runtime/memory/vm.h").read_text(encoding="utf-8")
    for symbol in ("VM_RSX_LOCAL_BASE", "VM_CB_STACK_BASE", "VM_PPU_TLS_BASE",
                   "VM_HLE_HEAP_BASE", "VM_AUDIO_BASE", "VM_SYS_VM_BASE"):
        check(symbol in vm, f"VM address window missing: {symbol}")
    check("sa->region_end = VM_CB_STACK_BASE" in vm,
          "worker stack allocator must preserve the callback-stack boundary")

    rsx = (ROOT / "ps3recomp/libs/video/rsx_live_draw.c").read_text(encoding="utf-8")
    check("!defined(_WIN32) || defined(PS3RECOMP_UWP)" in rsx,
          "UWP live-draw no-op guard")


def run(command: list[str], env: dict[str, str] | None = None) -> None:
    result = subprocess.run(command, cwd=ROOT, env=env, text=True,
                            capture_output=True, check=False)
    if result.returncode:
        detail = (result.stdout + result.stderr).strip()
        failures.append(f"command failed ({result.returncode}): {' '.join(command)}\n{detail}")


def host_tests() -> None:
    cc = os.environ.get("CC", "cc")
    cxx = os.environ.get("CXX", "c++")
    sanitizers = ["-fsanitize=address,undefined", "-fno-sanitize-recover=undefined"]
    common_c = ["-std=c17", "-D_GNU_SOURCE", "-Wall", "-Wextra", "-Wpedantic",
                "-Werror", "-g", "-O1", *sanitizers,
                "-I", str(ROOT), "-I", str(ROOT / "ps3recomp/include")]
    env = os.environ.copy()
    env["ASAN_OPTIONS"] = "detect_leaks=1"
    env["UBSAN_OPTIONS"] = "halt_on_error=1"

    with tempfile.TemporaryDirectory(prefix="if2-round2-") as temporary:
        out = Path(temporary)

        def build_and_run(name: str, sources: list[str], flags: list[str],
                          defines: list[str] | None = None) -> None:
            executable = out / name
            command = [cc, *common_c, *(defines or []), *flags,
                       *[str(ROOT / source) for source in sources], "-o", str(executable)]
            run(command, env)
            if executable.exists():
                run([str(executable)], env)

        build_and_run("test_uwp_vfs_paths", ["xbox/tests/test_uwp_vfs_paths.c"], [])
        ui_model = out / "test_ui_model"
        run([cxx, "-std=c++17", "-Wall", "-Wextra", "-Werror", "-Wpedantic",
             "-I", str(ROOT / "xbox"), str(ROOT / "xbox/ui/tests/test_ui_model.cpp"),
             "-o", str(ui_model)], env)
        if ui_model.exists():
            run([str(ui_model)], env)
        build_and_run("test_boot_log", ["xbox/tests/test_boot_log.c", "xbox/boot_log.c"], [],
                      ["-DPS3RECOMP_UWP", "-I", str(ROOT / "xbox")])
        build_and_run("test_vm_ranges", ["xbox/tests/test_vm_ranges.c"], [])
        build_and_run("test_pad_uwp", ["xbox/tests/test_pad_uwp.c", "xbox/pad_uwp.c"],
                      ["-Ixbox", "-Ips3recomp/libs/input"], ["-DPS3RECOMP_UWP"])

        gamepad_math = out / "test_gamepad_math"
        run([cxx, "-std=c++17", "-Wall", "-Wextra", "-Wpedantic", "-Werror",
             "-g", "-O1", *sanitizers, "-I", str(ROOT / "xbox"),
             str(ROOT / "xbox/tests/test_gamepad_math.cpp"), "-o", str(gamepad_math)], env)
        if gamepad_math.exists():
            run([str(gamepad_math)], env)

        iso_source = ROOT / "ps3recomp/runtime/ppu/tests/test_ppu_iso.c"
        iso_include = ROOT / "ps3recomp/runtime/ppu"
        iso_c = out / "test_ppu_iso_c"
        run([cc, "-std=c11", "-Wall", "-Wextra", "-Wpedantic", "-Werror",
             "-g", "-O1", *sanitizers, "-I", str(iso_include),
             str(iso_source), "-o", str(iso_c)], env)
        if iso_c.exists():
            run([str(iso_c)], env)
        iso_cpp = out / "test_ppu_iso_cpp"
        run([cxx, "-std=c++17", "-Wall", "-Wextra", "-Wpedantic", "-Werror",
             "-g", "-O1", *sanitizers, "-I", str(iso_include), "-x", "c++",
             str(iso_source), "-o", str(iso_cpp)], env)
        if iso_cpp.exists():
            run([str(iso_cpp)], env)

        iso_fs = out / "test_ppu_fs_iso"
        iso_fs_dir = out / "iso-fs"
        iso_fs_dir.mkdir()
        run([cxx, "-std=c++17", "-D_GNU_SOURCE", "-Wall", "-Wextra", "-Wpedantic",
             "-Werror", "-g", "-O1", *sanitizers,
             "-I", str(ROOT), "-I", str(ROOT / "xbox"),
             "-I", str(ROOT / "ps3recomp/include"),
             "-I", str(ROOT / "ps3recomp/runtime/ppu"),
             "-I", str(ROOT / "ps3recomp/libs/filesystem"),
             str(ROOT / "ps3recomp/runtime/ppu/tests/test_ppu_fs_iso.cpp"),
             "-pthread", "-o", str(iso_fs)], env)
        if iso_fs.exists():
            run([str(iso_fs), str(iso_fs_dir)], env)

        abi = out / "test_ppu_abi"
        run([cxx, "-std=c++17", "-Wall", "-Wextra", "-Werror", "-Wno-class-memaccess",
             "-I", str(ROOT / "xbox"), "-I", str(ROOT / "ps3recomp/runtime/ppu"),
             str(ROOT / "xbox/tests/test_ppu_abi.cpp"), "-o", str(abi)], env)
        if abi.exists():
            run([str(abi)], env)

        for enabled in (False, True):
            name = "test_dryrun_enabled" if enabled else "test_dryrun_disabled"
            executable = out / name
            defines = ["-DIF2_UWP_DRYRUN=1"] if enabled else []
            command = [cxx, "-std=c++17", "-Wall", "-Wextra", "-Werror", *defines,
                       "-I", str(ROOT / "xbox"),
                       str(ROOT / "xbox/tests/test_dryrun_guest.cpp"),
                       str(ROOT / "xbox/dryrun_guest.cpp"),
                       str(ROOT / "xbox/ppu_recomp_stub.c"), "-o", str(executable)]
            run(command, env)
            if executable.exists():
                run([str(executable)], env)

        run([sys.executable, str(ROOT / "xbox/tests/test_xaudio2_backend.py")], env)
        run([sys.executable, str(ROOT / "xbox/tests/test_xaudio2_import.py")], env)


def main() -> int:
    audit_contract()
    if not failures:
        host_tests()
    if failures:
        for failure in failures:
            print("FAIL:", failure, file=sys.stderr)
        return 1
    print("Round 2 host audit passed (Windows SDK/UWP execution not tested)")
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
