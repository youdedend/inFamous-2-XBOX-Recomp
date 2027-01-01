#!/usr/bin/env python3
"""Round 1 Xbox UWP preflight for inFAMOUS 2 Recomp.

The scan is intentionally scoped to xbox/: vendored ps3recomp contains desktop
runtime code and is not part of this guest-free target.  The companion host
 audit checks the complete repository for payload/signing files.
"""
from __future__ import annotations

import argparse
import re
import subprocess
import sys
import xml.etree.ElementTree as ET
from pathlib import Path

SOURCE_EXTS = {".c", ".cc", ".cpp", ".cxx", ".h", ".hh", ".hpp", ".hxx", ".hlsl", ".hlsli"}
SKIP_DIRS = {"build", "build-uwp", "out", "dist", "node_modules", "__pycache__"}
BLOCK_COMMENT = re.compile(r"/\*.*?\*/", re.S)

FORBIDDEN = [
    (re.compile(r"\bPAGE_EXECUTE_READWRITE\b"), "W^X: executable-and-writable pages are not allowed"),
    (re.compile(r"\bGetCachedBlob\s*\("), "Xbox D3D12 device-loss hazard"),
    (re.compile(r"\bCreatePipelineLibrary\s*\("), "Xbox D3D12 device-loss hazard"),
    (re.compile(r"\bUpdateTileMappings\s*\("), "Xbox D3D12 buffer hazard"),
    (re.compile(r"\bCreateReservedResource\s*\("), "Xbox D3D12 buffer hazard"),
    (re.compile(r"\bFolderPicker\b|\bFileOpenPicker\b"), "use the built-in FromAppW browser"),
    (re.compile(r"\bMessageDialog\b"), "use the in-engine UI"),
]
WARN = [
    (re.compile(r"\bDXGI_SWAP_CHAIN_FLAG_ALLOW_TEARING\b|\bDXGI_PRESENT_ALLOW_TEARING\b"),
     "avoid ALLOW_TEARING on the Xbox CoreWindow swap chain"),
]
TOP_ORDER = ["Identity", "Properties", "Dependencies", "Resources", "Applications", "Capabilities"]


def local(tag: str) -> str:
    return tag.rsplit("}", 1)[-1]


def clean(text: str) -> list[str]:
    # Preserve line numbers while removing comments for API scans.
    text = BLOCK_COMMENT.sub(lambda m: "\n" * m.group(0).count("\n"), text)
    return [line.split("//", 1)[0] for line in text.splitlines()]


def audit_sources(root: Path) -> tuple[list[str], list[str]]:
    errors: list[str] = []
    warnings: list[str] = []
    xbox = root / "xbox"
    if not xbox.is_dir():
        return [f"missing {xbox}"], warnings
    for path in xbox.rglob("*"):
        if not path.is_file() or path.suffix.lower() not in SOURCE_EXTS:
            continue
        if any(part in SKIP_DIRS for part in path.relative_to(xbox).parts):
            continue
        raw = path.read_text(encoding="utf-8", errors="ignore").splitlines()
        cleaned = clean("\n".join(raw))
        for number, (before, after) in enumerate(zip(raw, cleaned), 1):
            if "xbox-audit-ignore" in before:
                continue
            rel = path.relative_to(root)
            for pattern, message in FORBIDDEN:
                if pattern.search(after):
                    errors.append(f"{rel}:{number}: {message}")
            for pattern, message in WARN:
                if pattern.search(after):
                    warnings.append(f"{rel}:{number}: {message}")
    return errors, warnings


def audit_manifest(path: Path) -> list[str]:
    if not path.is_file():
        return [f"missing manifest {path}"]
    try:
        root = ET.parse(path).getroot()
    except ET.ParseError as exc:
        return [f"invalid manifest XML: {exc}"]
    errors: list[str] = []
    children = [local(e.tag) for e in root]
    indices = [TOP_ORDER.index(e) for e in children if e in TOP_ORDER]
    if indices != sorted(indices):
        errors.append(f"manifest top-level schema order: {children}")
    families = [e.attrib.get("Name", "") for e in root.iter() if local(e.tag) == "TargetDeviceFamily"]
    if not any(name in {"Windows.Universal", "Windows.Xbox"} for name in families):
        errors.append(f"Xbox target device family missing/invalid: {families}")
    for app in (e for e in root.iter() if local(e.tag) == "Application"):
        if app.attrib.get("EntryPoint") == "Windows.FullTrustApplication":
            errors.append("Desktop Bridge EntryPoint is not valid for Xbox AppContainer")
    capabilities = [e for e in root.iter() if local(e.tag) == "Capability"]
    names = [e.attrib.get("Name") for e in capabilities]
    if "runFullTrust" in names:
        errors.append("runFullTrust is a Desktop Bridge capability")
    if "expandedResources" not in names:
        errors.append("expandedResources is required for the Xbox Game Mode budget")
    if "broadFileSystemAccess" not in names or "removableStorage" not in names:
        errors.append("removable game storage access capabilities are required")
    # Standard/uap capabilities must precede restricted capabilities.
    seen_restricted = False
    for cap in capabilities:
        restricted = "restrictedcapabilities" in cap.tag.lower()
        if restricted:
            seen_restricted = True
        elif seen_restricted:
            errors.append("standard/uap capability appears after a restricted capability")
            break
    return errors


def host_audit(root: Path) -> list[str]:
    script = root / "scripts/test_xbox_round1.py"
    if not script.is_file():
        return [f"missing host audit {script}"]
    result = subprocess.run([sys.executable, str(script)], cwd=root,
                            text=True, capture_output=True, check=False)
    if result.returncode:
        detail = (result.stderr or result.stdout).strip().splitlines()
        return ["host audit failed"] + detail
    return []


def dumpbin_audit(path: Path) -> list[str]:
    if not path.is_file():
        return [f"dumpbin output not found: {path}"]
    text = path.read_text(encoding="utf-8", errors="ignore")
    # dumpbin /dependents writes one dependency per line.  Parse complete
    # lines rather than searching arbitrary text so an empty or truncated
    # report cannot accidentally pass the gate.
    if not re.search(r"image has the following dependencies\s*:", text, re.I):
        return [f"inconclusive dumpbin /dependents output: {path}"]
    dependencies = {
        name.lower() for name in re.findall(
            r"(?im)^\s*([A-Za-z0-9][A-Za-z0-9_.+-]*\.dll)\s*$", text)
    }
    if not dependencies:
        return [f"inconclusive dumpbin /dependents output: {path}"]
    errors = []
    forbidden = {
        "user32.dll", "gdi32.dll", "winmm.dll", "dbghelp.dll", "avrt.dll",
        "xinput1_4.dll", "ntdll.dll", "shell32.dll", "comdlg32.dll", "hid.dll",
        "dinput8.dll", "mmdevapi.dll",
    }
    for name in sorted(dependencies & forbidden):
        errors.append(f"forbidden desktop import: {name}")
    if "vcruntime140_app.dll" not in dependencies:
        errors.append("Store CRT import VCRUNTIME140_APP.dll was not found")
    for name in sorted(dependencies):
        if name in {"vcruntime140.dll", "vcruntime140_1.dll", "kernel32.dll",
                    "msvcp140.dll", "msvcp140_1.dll"}:
            errors.append(f"forbidden desktop CRT import: {name}")
    return errors


def scorecard(root: Path) -> list[str]:
    text = "\n".join(p.read_text(encoding="utf-8", errors="ignore")
                     for p in (root / "xbox").rglob("*") if p.is_file() and p.suffix.lower() in SOURCE_EXTS)
    checks = [
        ("FromAppW log/file access", r"CreateFile2FromAppW|GetFileAttributesExFromAppW"),
        ("C++/WinRT CoreApplication entry", r"winrt::make|CoreApplication::Run"),
        ("UI-only D3D12 presentation", r"CreateSwapChainForCoreWindow|D3D12CreateDevice"),
        ("Atomic FromAppW settings writes", r"WriteFileAtomicUwp|ReplaceFileFromAppW"),
        ("Bounded FromAppW browser", r"FindFirstFileExFromAppW"),
        ("PLM deferral and BackRequested", r"GetDeferral|BackRequested"),
        ("Hardware detection", r"GetGamingDeviceModelInformation"),
        ("Explicit guest-free dry-run guard", r"IF2_UWP_DRYRUN"),
        ("No guest runtime in UWP target", r"if2_dryrun_guest_main"),
        ("High-DPI original assets", r"scale-200"),
    ]
    failures: list[str] = []
    passed = 0
    for label, pattern in checks:
        ok = re.search(pattern, text, re.I) is not None
        if label == "High-DPI original assets":
            ok = any(p.name.endswith(".scale-200.png") for p in (root / "xbox/Assets").rglob("*.png"))
        passed += int(ok)
        if not ok:
            failures.append(label)
        print(f"{'PASS' if ok else 'FAIL'}  {label}")
    print(f"Round 1 scorecard: {passed}/{len(checks)} checks; hardware/UWP compile still required")
    return failures


def main() -> int:
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("root_pos", nargs="?", type=Path)
    parser.add_argument("--root", type=Path)
    parser.add_argument("--manifest", type=Path, default=Path("xbox/Package.appxmanifest"),
                        help="AppX manifest path, relative to --root unless absolute")
    parser.add_argument("--scorecard", action="store_true")
    parser.add_argument("--dumpbin", type=Path, help="optional dumpbin /dependents output")
    args = parser.parse_args()
    root = (args.root or args.root_pos or Path(__file__).resolve().parents[1]).resolve()
    manifest = args.manifest if args.manifest.is_absolute() else root / args.manifest
    errors, warnings = audit_sources(root)
    errors += audit_manifest(manifest)
    errors += host_audit(root)
    if args.dumpbin:
        errors += dumpbin_audit(args.dumpbin)
    for warning in warnings:
        print("WARN:", warning, file=sys.stderr)
    for error in errors:
        print("FAIL:", error, file=sys.stderr)
    if args.scorecard:
        errors += scorecard(root)
    if errors:
        return 1
    print("Round 1 Xbox preflight passed (source scope: xbox/; host payload audit included)")
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
