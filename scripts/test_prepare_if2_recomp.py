#!/usr/bin/env python3
"""Host unit tests for scripts/prepare_if2_recomp.py."""
from __future__ import annotations

import json
import sys
import tempfile
from pathlib import Path

ROOT = Path(__file__).resolve().parent.parent
sys.path.insert(0, str(ROOT / "scripts"))

import prepare_if2_recomp as prep  # noqa: E402


def _check(cond: bool, msg: str) -> None:
    ok = bool(cond)
    if not ok:
        raise AssertionError(f"FAIL: {msg}")


def test_mode_resolution() -> None:
    _check(prep.resolve_mode("auto", "normal commit") == "dryrun", "auto normal -> dryrun")
    _check(prep.resolve_mode("dryrun", "ci-private-full-build: test", True, True, True) == "dryrun",
           "explicit dryrun overrides commit prefix")
    _check(prep.resolve_mode("full", "normal commit") == "full", "explicit full -> full")
    _check(prep.resolve_mode("auto", "ci-private-full-build: test", False, False, False) == "dryrun",
           "auto full prefix without secrets -> dryrun")
    _check(prep.resolve_mode("auto", "ci-private-full-build: test", True, True, False) == "full",
           "auto full prefix with URL secrets -> full")
    _check(prep.resolve_mode("auto", "ci-private-full-build: test", False, False, True) == "full",
           "auto full prefix with GH_TOKEN -> full")


def test_source_resolution() -> None:
    _check(prep.resolve_source("private-release", True, True) == "url",
           "both URL secrets present -> auto-select url")
    _check(prep.resolve_source("private-release", True, False) == "private-release",
           "only one URL secret -> keep requested source")
    _check(prep.resolve_source("url", False, False) == "url",
           "explicit url -> url")


def test_elf_magic_validation() -> None:
    valid = b"\x7fELF\x02\x02" + b"\x00" * 58
    prep.validate_ps3_elf_magic(valid, "valid")

    for bad, desc in (
        (b"\x7fELF", "too short"),
        (b"SCE\x00" + b"\x00" * 60, "encrypted SELF"),
        (b"\x7fELF\x02\x01" + b"\x00" * 58, "little-endian ELF"),
    ):
        failed = False
        try:
            prep.validate_ps3_elf_magic(bad, desc)
        except ValueError:
            failed = True
        _check(failed, f"expected ValueError for {desc}")


def test_stage_paths() -> None:
    _check(prep.eboot_stage_relpath(prep.EBOOT_100_SIZE) == Path("game/disc/PS3_GAME/USRDIR/EBOOT.elf"),
           "1.00 disc EBOOT staging path")
    _check(prep.eboot_stage_relpath(prep.EBOOT_104_SIZE) == Path("game/hdd0/game/BCUS98125/USRDIR/EBOOT.elf"),
           "1.04 update EBOOT staging path")


def test_stage_inputs() -> None:
    valid = b"\x7fELF\x02\x02" + b"\x00" * 58
    with tempfile.TemporaryDirectory() as td:
        tmp = Path(td)
        eboot_src = tmp / "src_eboot.elf"
        libsre_src = tmp / "src_libsre.prx"
        eboot_src.write_bytes(valid)
        libsre_src.write_bytes(valid)

        eboot_dst, libsre_dst, inputs_json = prep.stage_inputs(tmp, eboot_src, libsre_src)
        _check(eboot_dst == tmp / "game/disc/PS3_GAME/USRDIR/EBOOT.elf", "eboot path")
        _check(libsre_dst == tmp / "game/firmware/libsre.prx", "libsre path")
        _check(eboot_dst.is_file() and libsre_dst.is_file(), "staged files exist")
        data = json.loads(inputs_json.read_text(encoding="utf-8"))
        _check(data["eboot"] == "game/disc/PS3_GAME/USRDIR/EBOOT.elf", "inputs.json eboot")
        _check(data["libsre"] == "game/firmware/libsre.prx", "inputs.json libsre")
        _check(data["title_id"] == "BCUS98125", "inputs.json title_id")
        _check(data["edition"] == "North America", "inputs.json edition")


def main() -> int:
    test_mode_resolution()
    test_source_resolution()
    test_elf_magic_validation()
    test_stage_paths()
    test_stage_inputs()
    print("prepare_if2_recomp host tests passed")
    return 0


if __name__ == "__main__":
    sys.exit(main())
