#!/usr/bin/env python3
"""Host-side Round 1 contract checks; no Windows SDK or game files required."""
from __future__ import annotations

import hashlib
import re
import struct
import sys
import xml.etree.ElementTree as ET
from pathlib import Path

ROOT = Path(__file__).resolve().parents[1]
failures: list[str] = []


def check(condition: bool, message: str) -> None:
    if not condition:
        failures.append(message)


def code_only(text: str) -> str:
    # Keep API scans focused on executable code, not explanatory comments.
    text = re.sub(r"/\*.*?\*/", "", text, flags=re.S)
    return re.sub(r"//[^\n]*", "", text)


def png_size(path: Path) -> tuple[int, int] | None:
    """Read a PNG IHDR without requiring Pillow in the host CI image."""
    data = path.read_bytes()
    if len(data) < 24 or data[:8] != b"\x89PNG\r\n\x1a\n" or data[12:16] != b"IHDR":
        return None
    return struct.unpack(">II", data[16:24])


def main() -> int:
    manifest_path = ROOT / "xbox/Package.appxmanifest"
    manifest = ET.parse(manifest_path).getroot()
    ns = {
        "f": "http://schemas.microsoft.com/appx/manifest/foundation/windows10",
        "uap": "http://schemas.microsoft.com/appx/manifest/uap/windows10",
    }
    identity = manifest.find("f:Identity", ns)
    check(identity is not None, "manifest identity")
    if identity is not None:
        check(identity.attrib.get("Name") == "InFamous2Xbox.InFamous2Xbox", "new IF2 identity")
        check(identity.attrib.get("ProcessorArchitecture") == "x64", "x64 manifest")
    app = manifest.find("f:Applications/f:Application", ns)
    check(app is not None, "application declaration")
    if app is not None:
        check(app.attrib.get("Executable") == "InFamous2Recomp.exe", "manifest executable name")
        check("FullTrust" not in app.attrib.get("EntryPoint", ""), "not a full-trust package")
    visual = manifest.find("f:Applications/f:Application/uap:VisualElements", ns)
    check(visual is not None, "visual elements")
    if visual is not None:
        refs = [v for k, v in visual.attrib.items() if k.endswith("Logo") or k == "Image"]
        for tile in visual.findall(".//*[@Wide310x150Logo]") + visual.findall(".//*[@Square310x310Logo]"):
            refs.extend(v for k, v in tile.attrib.items() if k.endswith("Logo"))
        splash = visual.find("uap:SplashScreen", ns)
        if splash is not None:
            refs.append(splash.attrib["Image"])
        properties_logo = manifest.find("f:Properties/f:Logo", ns)
        if properties_logo is not None and properties_logo.text:
            refs.append(properties_logo.text)
        expected_sizes = {
            "StoreLogo.png": (50, 50), "TileLogo.png": (150, 150),
            "SmallLogo.png": (44, 44), "Square71x71Logo.png": (71, 71),
            "WideLogo.png": (310, 150), "LargeTileLogo.png": (310, 310),
            "SplashScreen.png": (1920, 1080),
        }
        for ref in refs:
            asset = ROOT / "xbox" / ref.replace("\\", "/")
            check(asset.is_file(), f"missing manifest asset {ref}")
            if not asset.is_file() or asset.suffix.lower() != ".png":
                continue
            check(png_size(asset) == expected_sizes.get(asset.name), f"wrong manifest asset dimensions {ref}")
            scale = asset.with_name(asset.stem + ".scale-200.png")
            check(scale.is_file(), f"missing scale-200 asset {scale.name}")
            if scale.is_file():
                base_size = png_size(asset)
                check(png_size(scale) == (base_size[0] * 2, base_size[1] * 2) if base_size else False,
                      f"wrong scale-200 dimensions {scale.name}")
    capabilities = [e.attrib.get("Name") for e in manifest.findall("f:Capabilities/*", ns)]
    check("broadFileSystemAccess" in capabilities, "removable game access capability")
    check("removableStorage" in capabilities, "removable storage capability")

    # Verify every row in the provenance table against the exact bytes.
    provenance = ROOT / "xbox/Assets/ASSET_PROVENANCE.md"
    check(provenance.is_file(), "asset provenance")
    if provenance.is_file():
        rows = re.findall(r"^\| `([^`]+)` \| (\d+) \| `([0-9a-f]{64})` \|", provenance.read_text(), re.M)
        check(len(rows) >= 20, "provenance hash table populated")
        for rel, size, expected in rows:
            path = ROOT / "xbox/Assets" / rel
            check(path.is_file(), f"provenance file missing {rel}")
            if path.is_file():
                data = path.read_bytes()
                check(len(data) == int(size), f"asset size changed {rel}")
                check(hashlib.sha256(data).hexdigest() == expected, f"asset hash changed {rel}")

    # No firmware/game payloads or signing material are allowed in the tree.
    payload_extensions = {".prx", ".sprx", ".elf", ".bin", ".iso", ".pfx", ".key", ".cer", ".dll", ".exe", ".appx", ".msix"}
    skipped = {".git", "build", "build-uwp", "generated", "game", "external", ".cache"}
    for path in ROOT.rglob("*"):
        if not path.is_file() or any(part in skipped for part in path.relative_to(ROOT).parts):
            continue
        if path.suffix.lower() in payload_extensions:
            failures.append(f"payload/signing file present: {path.relative_to(ROOT)}")
    check(not (ROOT / "ps3recomp/fw_spu").exists(), "firmware-derived fw_spu tree removed")

    shell_files = [
        ROOT / "xbox/XboxShell.cpp", ROOT / "xbox/if2_graphics.cpp",
        ROOT / "xbox/if2_platform.h", ROOT / "xbox/dryrun_guest.cpp",
    ]
    forbidden = [
        "MoveFileExW", "ReplaceFileW", "CreateFileW(", "GetModuleFileNameW",
        "LoadLibrary", "rsx_", "ds_boot", "DemonSouls", "Boletaria", "des.ini",
    ]
    for path in shell_files:
        check(path.is_file(), f"shell source missing {path.name}")
        if not path.is_file():
            continue
        code = code_only(path.read_text(encoding="utf-8"))
        for token in forbidden:
            check(token not in code, f"forbidden {token} in {path.name}")
    cmake = "\n".join(line for line in (ROOT / "xbox/CMakeLists.txt").read_text().splitlines()
                      if not line.lstrip().startswith("#"))
    # The separately built compile-only archives may name game sources.  The
    # guest-free restriction applies to the public executable, not to those
    # archives (which are never linked into InFamous2Recomp).
    executable = re.search(r"add_executable\(InFamous2Recomp\b(.*?)\)", cmake, re.S)
    check(executable is not None, "public UWP executable source block")
    public_cmake = executable.group(1) if executable else ""
    check("ps3recomp_runtime" not in public_cmake and "generated/ppu" not in public_cmake,
          "UWP target has no guest runtime or lift")
    check("IF2_UWP_DRYRUN=1" in (ROOT / "xbox/dryrun_guest.cpp").read_text() or
          "IF2_UWP_DRYRUN" in (ROOT / "xbox/dryrun_guest.cpp").read_text(),
          "explicit dry-run environment guard")

    package_script = (ROOT / "scripts/xbox_package.ps1").read_text(encoding="utf-8")
    check("Copy-Item $manifest (Join-Path $stage 'AppxManifest.xml')" in package_script,
          "packaging stages AppxManifest.xml")
    check("if (-not $RuntimeDllDir)" in package_script,
          "packaging requires Store CRT runtime DLLs")
    check("OneCore" in (ROOT / "xbox/CMakeLists.txt").read_text(encoding="utf-8"),
          "gaming-device API import library")

    # The generated palette must not drift from its source of truth.
    theme = (ROOT / "xbox/ui/ui_theme.h").read_text()
    theme_c = (ROOT / "xbox/ui/ui_theme_c.h").read_text()
    for name in ("bg", "surface", "textPrimary", "textMuted", "accent", "accentSoft",
                 "surfaceElevated", "focusRing", "danger", "success", "border"):
        match = re.search(rf"Rgba8\s+{name}\s*\{{\s*0x([0-9A-Fa-f]{{2}}),\s*0x([0-9A-Fa-f]{{2}}),\s*0x([0-9A-Fa-f]{{2}})", theme)
        check(match is not None, f"theme token {name}")
        if match:
            color = "#" + "".join(x.upper() for x in match.groups())
            check(color in theme_c, f"generated theme drift for {name}")

    if failures:
        for failure in failures:
            print("FAIL:", failure, file=sys.stderr)
        return 1
    print("Round 1 host audit passed")
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
