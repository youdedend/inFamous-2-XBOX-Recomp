#!/usr/bin/env python3
"""Prepare the inFAMOUS 2 Xbox UWP build mode (dryrun or full-lift).

Modes:
  - dryrun (default): public guest-free AppContainer shell.
  - full: downloads private EBOOT.elf + libsre.prx (never logging secret URLs),
    validates ELF/PRX magic, stages game/ + analysis/inputs.json, installs
    ps3recomp/requirements.txt, and runs the full lift pipeline with
    PS3RECOMP=ps3recomp.
"""
from __future__ import annotations

import argparse
import json
import os
import subprocess
import sys
import urllib.request
from pathlib import Path

ELF_MAGIC = b"\x7fELF"
FULL_COMMIT_PREFIX = "ci-private-full-build:"
EBOOT_100_SIZE = 10_159_776
EBOOT_104_SIZE = 10_605_256


def resolve_mode(
    requested: str,
    commit_message: str = "",
    has_eboot_url: bool = False,
    has_libsre_url: bool = False,
    has_gh_token: bool = False,
) -> str:
    """Resolve effective build mode ('dryrun' or 'full')."""
    req = (requested or "auto").strip().lower()
    if req == "dryrun":
        return "dryrun"
    if req == "full":
        return "full"
    if req != "auto":
        raise ValueError(f"Unsupported recomp_mode: {requested!r}")

    first_line = (commit_message or "").splitlines()[0].strip() if commit_message else ""
    if first_line.startswith(FULL_COMMIT_PREFIX):
        if (has_eboot_url and has_libsre_url) or has_gh_token:
            return "full"
    return "dryrun"


def resolve_source(
    requested: str,
    has_eboot_url: bool = False,
    has_libsre_url: bool = False,
) -> str:
    """Auto-select 'url' whenever both RECOMP_EBOOT_URL and RECOMP_LIBSRE_URL are set."""
    if has_eboot_url and has_libsre_url:
        return "url"
    req = (requested or "private-release").strip().lower()
    if req not in ("url", "private-release"):
        raise ValueError(f"Unsupported recomp_source: {requested!r}")
    return req


def eboot_stage_relpath(size: int) -> Path:
    """Return the canonical relative staging path for 1.00 disc vs 1.04 update EBOOT."""
    if size == EBOOT_104_SIZE:
        return Path("game/hdd0/game/BCUS98125/USRDIR/EBOOT.elf")
    return Path("game/disc/PS3_GAME/USRDIR/EBOOT.elf")


def validate_ps3_elf_magic(data: bytes, label: str = "ELF") -> None:
    """Validate that bytes begin with a 64-bit big-endian PS3 ELF/PRX header."""
    if len(data) < 64:
        raise ValueError(f"{label}: file too small ({len(data)} bytes)")
    if data[:4] != ELF_MAGIC:
        raise ValueError(f"{label}: invalid ELF magic {data[:4]!r}")
    if data[4] != 2 or data[5] != 2:
        raise ValueError(
            f"{label}: expected 64-bit big-endian ELF (class=2, data=2), "
            f"got class={data[4]}, data={data[5]}"
        )


def validate_elf_file(path: Path, label: str) -> None:
    with path.open("rb") as f:
        header = f.read(64)
    validate_ps3_elf_magic(header, label=label)


def _download_url(url: str, dest: Path, label: str) -> None:
    """Download from a secret URL without ever logging the URL."""
    dest.parent.mkdir(parents=True, exist_ok=True)
    req = urllib.request.Request(url, headers={"User-Agent": "if2-xbox-ci"})
    with urllib.request.urlopen(req, timeout=300) as resp, dest.open("wb") as out:
        while True:
            chunk = resp.read(1024 * 1024)
            if not chunk:
                break
            out.write(chunk)
    print(f"[prepare] downloaded {label} ({dest.stat().st_size} bytes)")


def _download_private_release(tag: str, dest_dir: Path, repo: str | None) -> tuple[Path, Path]:
    dest_dir.mkdir(parents=True, exist_ok=True)
    cmd = ["gh", "release", "download", tag, "--dir", str(dest_dir), "--clobber"]
    if repo:
        cmd.extend(["--repo", repo])
    subprocess.run(cmd, check=True)
    eboot = dest_dir / "EBOOT.elf"
    libsre = dest_dir / "libsre.prx"
    if not eboot.is_file():
        raise FileNotFoundError(f"Release {tag} did not contain EBOOT.elf")
    if not libsre.is_file():
        raise FileNotFoundError(f"Release {tag} did not contain libsre.prx")
    return eboot, libsre


def stage_inputs(root: Path, eboot_src: Path, libsre_src: Path) -> tuple[Path, Path, Path]:
    eboot_size = eboot_src.stat().st_size
    eboot_dst = root / eboot_stage_relpath(eboot_size)
    libsre_dst = root / "game" / "firmware" / "libsre.prx"
    inputs_json = root / "analysis" / "inputs.json"

    eboot_dst.parent.mkdir(parents=True, exist_ok=True)
    libsre_dst.parent.mkdir(parents=True, exist_ok=True)
    inputs_json.parent.mkdir(parents=True, exist_ok=True)

    if eboot_src.resolve() != eboot_dst.resolve():
        eboot_dst.write_bytes(eboot_src.read_bytes())
    if libsre_src.resolve() != libsre_dst.resolve():
        libsre_dst.write_bytes(libsre_src.read_bytes())

    validate_elf_file(eboot_dst, "EBOOT.elf")
    validate_elf_file(libsre_dst, "libsre.prx")

    payload = {
        "eboot": str(eboot_dst.relative_to(root)).replace("\\", "/"),
        "libsre": str(libsre_dst.relative_to(root)).replace("\\", "/"),
        "title_id": "BCUS98125",
        "edition": "North America",
    }
    inputs_json.write_text(json.dumps(payload, indent=2) + "\n", encoding="utf-8")
    return eboot_dst, libsre_dst, inputs_json


def install_lift_requirements(root: Path) -> None:
    req = root / "ps3recomp" / "requirements.txt"
    if req.is_file():
        print("[prepare] installing Python lift dependencies from ps3recomp/requirements.txt")
        subprocess.run(
            [sys.executable, "-m", "pip", "install", "--quiet", "-r", str(req)],
            cwd=str(root),
            check=True,
        )


def _find_bash() -> str:
    if os.name == "nt":
        for candidate in (
            r"C:\Program Files\Git\bin\bash.exe",
            r"C:\Program Files\Git\usr\bin\bash.exe",
        ):
            if os.path.isfile(candidate):
                return candidate
    return "bash"


def run_lift_pipeline(root: Path, libsre_path: Path) -> None:
    env = dict(os.environ)
    env["PS3RECOMP"] = "ps3recomp"
    bash = _find_bash()
    libsre_rel = str(libsre_path.relative_to(root)).replace("\\", "/")
    steps = [
        [bash, "tools/analyze.sh"],
        [bash, "tools/relift.sh"],
        [bash, "tools/lift_libsre.sh", libsre_rel],
        [sys.executable, "tools/extract_policy_modules.py"],
        [bash, "tools/lift_jobs.sh"],
    ]
    for cmd in steps:
        print(f"[prepare] running: {' '.join(cmd)}")
        subprocess.run(cmd, cwd=str(root), env=env, check=True)


def main(argv: list[str] | None = None) -> int:
    ap = argparse.ArgumentParser(description=__doc__.splitlines()[0])
    ap.add_argument("--root", default=".", help="Repository root")
    ap.add_argument("--mode", default=os.environ.get("RECOMP_MODE", "auto"),
                    choices=["auto", "dryrun", "full"])
    ap.add_argument("--source", default=os.environ.get("RECOMP_SOURCE", "private-release"),
                    choices=["url", "private-release"])
    ap.add_argument("--release-tag", default=os.environ.get("RECOMP_RELEASE_TAG", "private-eboot"))
    ap.add_argument("--repo", default=os.environ.get("GITHUB_REPOSITORY", ""))
    ap.add_argument("--commit-message", default=os.environ.get("COMMIT_MESSAGE", ""))
    ap.add_argument("--github-env", default=os.environ.get("GITHUB_ENV", ""))
    ap.add_argument("--skip-lift", action="store_true", help="Only resolve/stage, do not run lift")
    args = ap.parse_args(argv)

    root = Path(args.root).resolve()
    eboot_url = os.environ.get("RECOMP_EBOOT_URL", "").strip()
    libsre_url = os.environ.get("RECOMP_LIBSRE_URL", "").strip()
    gh_token = os.environ.get("GH_TOKEN", "").strip()

    mode = resolve_mode(
        args.mode,
        commit_message=args.commit_message,
        has_eboot_url=bool(eboot_url),
        has_libsre_url=bool(libsre_url),
        has_gh_token=bool(gh_token),
    )
    print(f"[prepare] resolved build mode: {mode}")

    if args.github_env:
        with Path(args.github_env).open("a", encoding="utf-8") as f:
            f.write(f"EFFECTIVE_RECOMP_MODE={mode}\n")

    if mode == "dryrun":
        return 0

    effective_source = resolve_source(
        args.source,
        has_eboot_url=bool(eboot_url),
        has_libsre_url=bool(libsre_url),
    )
    print(f"[prepare] resolved input source: {effective_source}")

    dl_dir = root / "build-recomp-inputs"
    if effective_source == "url":
        if not eboot_url or not libsre_url:
            raise RuntimeError("Full mode with source=url requires RECOMP_EBOOT_URL and RECOMP_LIBSRE_URL")
        eboot_src = dl_dir / "EBOOT.elf"
        libsre_src = dl_dir / "libsre.prx"
        _download_url(eboot_url, eboot_src, "EBOOT.elf")
        _download_url(libsre_url, libsre_src, "libsre.prx")
    else:
        if not gh_token:
            raise RuntimeError("Full mode with source=private-release requires GH_TOKEN")
        eboot_src, libsre_src = _download_private_release(args.release_tag, dl_dir, args.repo or None)

    _, libsre_dst, _ = stage_inputs(root, eboot_src, libsre_src)
    if not args.skip_lift:
        install_lift_requirements(root)
        run_lift_pipeline(root, libsre_dst)
    return 0


if __name__ == "__main__":
    sys.exit(main())
