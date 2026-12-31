#!/usr/bin/env python3
"""Return-address stores at indirect calls and `sc` (and their kill switch).

Every linking branch sets LR = CIA+4 on the hardware. The lifter always did
that for `bl` but not for the indirect forms -- bctrl, b<cond>ctrl/bcctrl,
blrl, b<cond>lrl -- so a callee entered through a vtable or a function
pointer saved a STALE LR in its prologue, and no guest stack walk (a
diagnostic, a save-state resume) could get back through it. `sc` now records
its return site in ctx->sc_ra (LR is untouched, as on hardware).
--legacy-indirect-lr / PPU_LIFT_LEGACY_INDIRECT_LR=1 restores the old
emission byte for byte, including the header without sc_ra.

Checks: the emission of each form in both modes; that `sc` is still
classified as a terminator for fall-through purposes exactly as before; the
header field and its layout twin in runtime/ppu/ppu_context.h; and a real
parallel (--jobs 2) CLI lift of a raw image, so the flags are known to reach
the worker processes, from the command line and from the environment.

Run: py -3 tools/test_ppu_indirect_lr.py
"""
import json
import os
import re
import subprocess
import sys
import tempfile

TOOLS = os.path.dirname(os.path.abspath(__file__))
ROOT = os.path.dirname(TOOLS)
sys.path.insert(0, TOOLS)

import ppu_disasm                                      # noqa: E402
from ppu_disasm import Instruction                     # noqa: E402
from ppu_lifter import (PPULifter, LiftedFunction,     # noqa: E402
                        HEADER_PREAMBLE, _HEADER_PREAMBLE_LEGACY,
                        _last_line_is_terminator)

FAILS = []


def check(cond, msg):
    if not cond:
        FAILS.append(msg)
        print("FAIL:", msg)


def emit(mnemonic, operands="", addr=0x1000, legacy=False):
    lifter = PPULifter(prefix="")
    lifter.legacy_indirect_lr = legacy
    func = LiftedFunction(name="f", start_addr=0x1000, end_addr=0x2000)
    return lifter._translate_op(Instruction(addr, 0, mnemonic, operands), func)


def test_emission():
    # bctrl: LR = return address, then the dispatch.
    check(emit("bctrl", addr=0x1230) ==
          "ctx->lr = 0x00001234; ps3_indirect_call(ctx); DRAIN_TRAMPOLINE(ctx);",
          "bctrl: " + emit("bctrl", addr=0x1230))
    check(emit("bctrl", legacy=True) == "ps3_indirect_call(ctx); DRAIN_TRAMPOLINE(ctx);",
          "bctrl legacy: " + emit("bctrl", legacy=True))

    # blrl: the target is the OLD LR -- copied to CTR before LR is overwritten.
    blrl = emit("blrl", addr=0x1230)
    check(blrl == "ctx->ctr = (uint32_t)ctx->lr; ctx->lr = 0x00001234; "
                  "ps3_indirect_call(ctx); DRAIN_TRAMPOLINE(ctx);", "blrl: " + blrl)
    check(emit("blrl", legacy=True) ==
          "ctx->ctr = (uint32_t)ctx->lr; ps3_indirect_call(ctx); DRAIN_TRAMPOLINE(ctx);",
          "blrl legacy")

    # b<cond>ctrl: LK=1 writes LR whether or not the branch is taken.
    bc = emit("beqctrl", "cr7", addr=0x1230)
    check(bc.startswith("ctx->lr = 0x00001234; if (") and bc.endswith(
          "{ ps3_indirect_call(ctx); DRAIN_TRAMPOLINE(ctx); }"), "beqctrl: " + bc)
    check("((ctx->cr >> 0) & 2)" in bc, "beqctrl cr7 condition: " + bc)
    check(emit("beqctrl", "cr7", legacy=True) ==
          "if (((ctx->cr >> 0) & 2)) { ps3_indirect_call(ctx); DRAIN_TRAMPOLINE(ctx); }",
          "beqctrl legacy")
    # ... and the no-link conditional tail jump is untouched in both modes.
    for lg in (False, True):
        t = emit("beqctr", "cr7", legacy=lg)
        check(t == "if (((ctx->cr >> 0) & 2)) { ps3_indirect_call(ctx); "
                   "DRAIN_TRAMPOLINE(ctx); return; }", f"beqctr (legacy={lg}): {t}")
        check(emit("bctr", legacy=lg) == "ps3_indirect_call(ctx); return;", "bctr")

    # b<cond>lrl: old LR captured, LR written unconditionally, call if taken.
    bl = emit("bnelrl", "cr7", addr=0x1230)
    check(bl == "{ uint64_t _lrt = ctx->lr; ctx->lr = 0x00001234; "
                "if ((!((ctx->cr >> 0) & 2))) { ctx->ctr = (uint32_t)_lrt; "
                "ps3_indirect_call(ctx); DRAIN_TRAMPOLINE(ctx); } }", "bnelrl: " + bl)
    check(emit("bnelrl", "cr7", legacy=True) ==
          "if ((!((ctx->cr >> 0) & 2))) { ctx->ctr = (uint32_t)ctx->lr; "
          "ps3_indirect_call(ctx); DRAIN_TRAMPOLINE(ctx); }", "bnelrl legacy")
    bd = emit("bdnzlrl", addr=0x1230)
    check("((ctx->ctr = (uint32_t)(ctx->ctr - 1)) != 0)" in bd and "_lrt" in bd, "bdnzlrl: " + bd)

    # sc: return site in sc_ra, LR untouched.
    sc = emit("sc", addr=0x1230)
    check(sc == "ctx->sc_ra = 0x00001234; lv2_syscall(ctx);", "sc: " + sc)
    check("ctx->lr" not in sc, "sc must not write LR")
    check(emit("sc", legacy=True) == "lv2_syscall(ctx);", "sc legacy")

    # bl and blr unchanged.
    check(emit("bl", "0x1800", addr=0x1230) ==
          "ctx->lr = 0x00001234; func_00001800(ctx); DRAIN_TRAMPOLINE(ctx);", "bl")
    check(emit("blr") == "return;", "blr")

    # Real encodings decode to the mnemonics used above.
    for w, mn in ((0x4E800421, "bctrl"), (0x4E800021, "blrl"), (0x44000002, "sc"),
                  (0x4D9E0421, "beqctrl"), (0x4C9E0021, "bnelrl")):
        check(ppu_disasm.decode(w, 0x1000).mnemonic == mn, f"decode {w:#x} -> {mn}")


def test_terminators():
    # The fall-through classification must not move: `sc` ending a range was a
    # terminator before the sc_ra store and still is; the call forms never were.
    for lg in (False, True):
        check(_last_line_is_terminator(["    " + emit("sc", legacy=lg)]),
              f"sc terminator (legacy={lg})")
        for mn, ops in (("bctrl", ""), ("blrl", ""), ("beqctrl", "cr7"), ("bnelrl", "cr7")):
            check(not _last_line_is_terminator(["    " + emit(mn, ops, legacy=lg)]),
                  f"{mn} must not be a terminator (legacy={lg})")


def test_header():
    check("uint32_t sc_ra;" in HEADER_PREAMBLE, "HEADER_PREAMBLE lacks sc_ra")
    check("#define PPU_CONTEXT_HAS_SC_RA 1" in HEADER_PREAMBLE, "HEADER_PREAMBLE lacks the macro")
    check("sc_ra" not in _HEADER_PREAMBLE_LEGACY, "legacy header must not have sc_ra")
    # sc_ra is the LAST field, right after `int reserve_valid` (so it sits in
    # the old tail padding and sizeof is unchanged), and the only addition.
    new_s = HEADER_PREAMBLE[HEADER_PREAMBLE.index("typedef struct ppu_context"):]
    new_s = new_s[:new_s.index("} ppu_context;")]
    check(new_s.rstrip().endswith(
        "int      reserve_valid; /* lwarx/stwcx. reservation flag    */\n"
        "    uint32_t sc_ra;         /* return address of the last `sc` (lifter-written) */"),
        "sc_ra must be a uint32_t right after reserve_valid, last")
    check(HEADER_PREAMBLE.replace(
        "    uint32_t sc_ra;         /* return address of the last `sc` (lifter-written) */\n", ""
    ).replace("#define PPU_CONTEXT_HAS_SC_RA 1\n", "") == _HEADER_PREAMBLE_LEGACY,
        "new header = legacy header + sc_ra + macro, nothing else")
    for lg in (False, True):
        lifter = PPULifter(prefix="libsre_")
        lifter.legacy_indirect_lr = lg
        h = lifter.emit_header()
        check(("sc_ra" in h) != lg, f"emit_header legacy={lg}")
        check("libsre_function_table" in h, "prefix still applied")
    # The runtime twin has the same field, last, under the same macro.
    ctxh = open(os.path.join(ROOT, "runtime", "ppu", "ppu_context.h")).read()
    body = ctxh[ctxh.index("typedef struct ppu_context"):ctxh.index("} ppu_context;")]
    fields = re.findall(r"^\s+(?:__declspec\(align\(16\)\) )?\w+\s+(\w+)(?:\[\d+\])?", body, re.M)
    check(fields[-2:] == ["reserve_valid", "sc_ra"],
          f"runtime ppu_context.h last fields: {fields[-3:]}")
    check(re.search(r"^\s+uint32_t\s+sc_ra;", body, re.M) is not None,
          "runtime ppu_context.h: sc_ra must be uint32_t (old tail padding)")
    check("#define PPU_CONTEXT_HAS_SC_RA 1" in ctxh, "runtime ppu_context.h lacks the macro")
    check("offsetof(ppu_context, sc_ra)" in ctxh and "_Static_assert(" in ctxh,
          "runtime ppu_context.h must static-assert the sc_ra placement / sizeof")


# --- a real CLI lift of a raw image, parallel ------------------------------

BASE = 0x10000


def w_std(rs, ra, d, u=0): return (62 << 26) | (rs << 21) | (ra << 16) | (d & 0xFFFC) | u
def w_ld(rt, ra, d):       return (58 << 26) | (rt << 21) | (ra << 16) | (d & 0xFFFC)
def w_addi(rt, ra, s):     return (14 << 26) | (rt << 21) | (ra << 16) | (s & 0xFFFF)
def w_bl(frm, to):         return (18 << 26) | ((to - frm) & 0x3FFFFFC) | 1


MFLR_R0, MTLR_R0, MTCTR_R3, BCTRL, SC, BLR, NOP = (
    0x7C0802A6, 0x7C0803A6, 0x7C6903A6, 0x4E800421, 0x44000002, 0x4E800020, 0x60000000)


def image():
    """func A @0x10000: frame, saves r31, bctrl, sc, bl B, epilogue.
       func B @0x10100: blr."""
    a = [MFLR_R0, w_std(31, 1, -8), w_std(0, 1, 16), w_std(1, 1, -0x80, 1),
         MTCTR_R3, BCTRL,                 # +0x14: bctrl -> RA 0x10018
         SC,                              # +0x18: sc    -> RA 0x1001C
         0, 0,                            # +0x1C: bl B (patched below), nop
         w_addi(1, 1, 0x80), w_ld(0, 1, 16), MTLR_R0, w_ld(31, 1, -8), BLR]
    a[7] = w_bl(BASE + 0x1C, BASE + 0x100)
    a[8] = NOP
    words = a + [NOP] * ((0x100 - 4 * len(a)) // 4) + [BLR]
    return b"".join(w.to_bytes(4, "big") for w in words)


def lift(tmp, extra, env_add=None):
    out = os.path.join(tmp, "out_" + str(abs(hash((tuple(extra), str(env_add))))))
    env = dict(os.environ)
    env.pop("PPU_LIFT_LEGACY_INDIRECT_LR", None)
    env.pop("PPU_LIFT_SLOTCHECK", None)
    env.update(env_add or {})
    r = subprocess.run([sys.executable, os.path.join(TOOLS, "ppu_lifter.py"),
                        os.path.join(tmp, "img.bin"), "--raw", "--base", hex(BASE),
                        "--functions", os.path.join(tmp, "funcs.json"),
                        "--jobs", "2", "-o", out] + extra,
                       capture_output=True, text=True, env=env, timeout=300)
    check(r.returncode == 0, f"lift {extra} {env_add}: rc={r.returncode}\n{r.stderr[-2000:]}")
    src = "".join(open(os.path.join(out, f)).read()
                  for f in sorted(os.listdir(out)) if f.endswith(".cpp"))
    hdr = open(os.path.join(out, "ppu_recomp.h")).read()
    return src, hdr, r.stdout


def test_cli():
    with tempfile.TemporaryDirectory() as tmp:
        open(os.path.join(tmp, "img.bin"), "wb").write(image())
        json.dump([{"start": hex(BASE), "end": hex(BASE + 0x100)},
                   {"start": hex(BASE + 0x100), "end": hex(BASE + 0x104)}],
                  open(os.path.join(tmp, "funcs.json"), "w"))
        src, hdr, so = lift(tmp, [])
        check("ctx->lr = 0x00010018; ps3_indirect_call(ctx); DRAIN_TRAMPOLINE(ctx);" in src,
              "worker lift: bctrl store missing")
        check("ctx->sc_ra = 0x0001001C; lv2_syscall(ctx);" in src, "worker lift: sc_ra missing")
        check("ctx->lr = 0x00010020; func_00010100(ctx);" in src, "worker lift: bl")
        check("sc_ra" in hdr, "header lacks sc_ra")
        check("return-address stores: 1 indirect calls (ctx->lr), 1 sc (ctx->sc_ra)" in so,
              "lift summary line: " + so[-400:])
        check("ppu_slotcheck" not in src, "slotcheck must be off by default")
        for extra, env_add in (([ "--legacy-indirect-lr"], None),
                               ([], {"PPU_LIFT_LEGACY_INDIRECT_LR": "1"})):
            lsrc, lhdr, _ = lift(tmp, extra, env_add)
            check("ctx->lr = 0x00010018" not in lsrc and "sc_ra" not in lsrc,
                  f"legacy lift {extra or env_add} still stores")
            check("    ps3_indirect_call(ctx); DRAIN_TRAMPOLINE(ctx);" in lsrc
                  and "    lv2_syscall(ctx);" in lsrc, "legacy emission")
            check("sc_ra" not in lhdr, "legacy header has sc_ra")
            check(lsrc == src.replace("ctx->lr = 0x00010018; ", "")
                             .replace("ctx->sc_ra = 0x0001001C; ", ""),
                  "legacy differs from the default lift by more than the two stores")
        ssrc, _, so = lift(tmp, [], {"PPU_LIFT_SLOTCHECK": "cs"})
        check("ppu_slotcheck(ctx, _scd, _sc_v, 0x00010018u, -0x80);" in ssrc,
              "PPU_LIFT_SLOTCHECK=cs reaches the workers")
        check("slotcheck(cs): 1 functions, 3 call sites" in so, "slotcheck stats: " + so[-400:])


def main():
    test_emission()
    test_terminators()
    test_header()
    test_cli()
    if FAILS:
        print(f"{len(FAILS)} FAILED")
        return 1
    print("ok: indirect calls store LR, sc stores sc_ra, legacy is the old emission, "
          "flags reach the workers")
    return 0


if __name__ == "__main__":
    sys.exit(main())
