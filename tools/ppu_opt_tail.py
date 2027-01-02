#!/usr/bin/env python3
"""Idempotent post-lift pass: rewrite PPU trampoline tail calls to direct sibling calls.

Replaces:
  { g_trampoline_fn = (void(*)(void*))<NAME>; return; }
with:
  { return <NAME>(ctx); }

In each TU where zero `g_trampoline_fn =` assignments remain, appends:
  #undef DRAIN_TRAMPOLINE
  #define DRAIN_TRAMPOLINE(ctx) do { } while (0)
right after the DRAIN_TRAMPOLINE definition.
"""
import glob
import os
import re
import sys
from pathlib import Path

TAIL_RE = re.compile(
    r"\{\s*g_trampoline_fn\s*=\s*\(\s*void\s*\(\*\)\s*\(\s*void\s*\*\s*\)\s*\)\s*([A-Za-z_][A-Za-z0-9_]*)\s*;\s*return\s*;\s*\}"
)
DRAIN_DEF_RE = re.compile(r"(#define\s+DRAIN_TRAMPOLINE\([^\n]*\n(?:[^\n]*\\\n)*[^\n]*\n)")


def transform_text(src: str) -> tuple[str, int, bool]:
    out, n_tails = TAIL_RE.subn(r"{ return \1(ctx); }", src)
    emptied_drain = False
    m = DRAIN_DEF_RE.search(out)
    rest = (out[: m.start()] + out[m.end() :]) if m else out
    if "g_trampoline_fn =" not in rest and "#undef DRAIN_TRAMPOLINE" not in out:
        if m:
            inject = (
                m.group(1)
                + "#undef DRAIN_TRAMPOLINE\n"
                + "#define DRAIN_TRAMPOLINE(ctx) do { } while (0)\n"
            )
            out = out[: m.start()] + inject + out[m.end() :]
            emptied_drain = True
    return out, n_tails, emptied_drain


def main(argv: list[str]) -> int:
    if os.environ.get("PPU_OPT_TAIL", "1") == "0":
        print("[ppu_opt_tail] disabled (PPU_OPT_TAIL=0)")
        return 0
    files: list[str] = []
    for arg in argv[1:]:
        matched = sorted(glob.glob(arg))
        files.extend(matched if matched else [arg])
    total_tails = 0
    total_drains = 0
    for f in files:
        p = Path(f)
        if not p.is_file():
            continue
        src = p.read_text(encoding="utf-8", errors="replace")
        out, n_tails, emptied = transform_text(src)
        if out != src:
            p.write_text(out, encoding="utf-8")
        total_tails += n_tails
        if emptied:
            total_drains += 1
    print(f"[ppu_opt_tail] {len(files)} files: {total_tails} tail calls rewritten, {total_drains} TUs emptied DRAIN_TRAMPOLINE")
    return 0


if __name__ == "__main__":
    raise SystemExit(main(sys.argv))
