#!/usr/bin/env python3
"""Callee-save snapshot: a load of a SAVED register from another slot.

lift_function rewrites a callee-save restore `ld rN, off(r1)` to a value
snapshotted at entry (`_cs_N`): a REGISTER snapshot when this body has the
matching save (paired), a MEMORY snapshot of the slot in a pure tail entry
(no `stdu`, slot never written here). Both kinds share the name `_cs_N`, and
the paired kind wins the declaration.

The restore pass runs in program order, so a load of rN from a DIFFERENT slot
that comes BEFORE rN's paired epilogue restore used to be taken for a
tail-entry restore: it became `_cs_N`, and once the paired restore made
`_cs_N` a register snapshot it silently read the CALLER's rN.

inFamous 2 func_004761F4 is exactly this shape: its prologue chunk 0x47618C
(`stdu`, `std r4,0x448(r1)`, the `stvx` saves) is split off at the `mflr`, and
the body does `std r31,0x5E8(r1); ld r31,0x448(r1)` to fetch a collision
primitive. The lift returned the caller's r31 (the physics manager object)
instead, the PPU-fallback narrowphase built contacts on it, and the game hung
in a NULL-body unlink loop after debris broke loose.

Case 2 pins the scope of the fix: an outgoing stack-argument store
(`std r27,0x70(r1)`, never reloaded) is not a paired save, so the tail-entry
restore `ld r27,0x238(r1)` keeps its memory snapshot.
Case 3: a split body that does NOT save r31 itself keeps the memory snapshot
of its spilled-argument reload (the first load of r31), unchanged.
Case 4: case 1 lifted with --slotcheck (when the lifter has it) keeps the
real load too.

Synthetic encodings only (no game code). Run: python tools/test_ppu_cs_restore_order.py
"""
import os
import sys

sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
import ppu_disasm                       # noqa: E402
from ppu_lifter import PPULifter        # noqa: E402

BASE = 0x10000


def w_ld(rt, ra, d):   return (58 << 26) | (rt << 21) | (ra << 16) | (d & 0xFFFC)
def w_std(rs, ra, d):  return (62 << 26) | (rs << 21) | (ra << 16) | (d & 0xFFFC)
def w_lwz(rt, ra, d):  return (32 << 26) | (rt << 21) | (ra << 16) | (d & 0xFFFF)
def w_addi(rt, ra, s): return (14 << 26) | (rt << 21) | (ra << 16) | (s & 0xFFFF)
def w_bl(frm, to):     return (18 << 26) | ((to - frm) & 0x3FFFFFC) | 1
W_MFLR_R0 = 0x7C0802A6
W_MTLR_R0 = 0x7C0803A6
W_BLR = 0x4E800020


def lift(words, slotcheck=None):
    insns = [ppu_disasm.decode(w, BASE + 4 * i) for i, w in enumerate(words)]
    lifter = PPULifter()
    if slotcheck is not None:
        lifter.slotcheck = slotcheck
    func = lifter.lift_function(insns, BASE, BASE + 4 * len(words))
    return "\n".join(func.body_lines)


failed = 0


def check(cond, what, body):
    global failed
    if cond:
        print("PASS: " + what)
    else:
        failed += 1
        print("FAIL: " + what + "\n" + body)


# 1. func_004761F4's shape: body of a split function (its stdu is in the
#    prologue chunk), saves r31, then reloads r31 from the spilled-argument
#    slot 0x448, uses it, and restores r31 from its own save slot.
CASE1 = [
    W_MFLR_R0,
    w_std(31, 1, 0x5E8),        # save r31 (paired with the restore below)
    w_ld(31, 1, 0x448),         # reload the argument the prologue chunk spilled
    w_std(0, 1, 0x600),
    w_lwz(11, 31, 0xC),         # ... and use it
    None,                       # bl (case 4 only; a plain lift gets a load)
    w_ld(0, 1, 0x600),
    W_MTLR_R0,
    w_ld(31, 1, 0x5E8),         # epilogue: restore r31
    w_addi(1, 1, 0x5F0),
    W_BLR,
]
words1 = list(CASE1)
words1[5] = w_lwz(12, 31, 0x10)
body = lift(words1)
check("ctx->gpr[31] = vm_read64(ctx->gpr[1] + 0x448);" in body,
      "argument reload into a saved register stays a real load", body)
check("uint64_t _cs_31 = ctx->gpr[31];" in body and body.count("ctx->gpr[31] = _cs_31;") == 1,
      "the paired epilogue restore alone uses the register snapshot", body)

# 2. Pure tail entry with an outgoing stack-argument store of r27 (never
#    reloaded from 0x70): the epilogue restore from the original function's
#    save slot keeps its memory snapshot.
body = lift([
    w_std(27, 1, 0x70),         # stack argument for a call, not a save
    w_lwz(3, 27, 0x4),
    w_ld(27, 1, 0x238),         # tail-entry restore (save lives upstream)
    w_addi(1, 1, 0x250),
    W_BLR,
])
check("uint64_t _cs_27 = vm_read64(ctx->gpr[1] + 0x238);" in body
      and "ctx->gpr[27] = _cs_27;" in body,
      "tail-entry restore keeps its memory snapshot next to an argument store", body)

# 3. A split body that does not save r31 (its prologue chunk did): the
#    spilled-argument reload is the first load of r31 and keeps its memory
#    snapshot; the epilogue restore from another slot stays a real load.
body = lift([
    W_MFLR_R0,
    w_ld(31, 1, 0x448),
    w_std(0, 1, 0x600),
    w_lwz(11, 31, 0xC),
    w_ld(0, 1, 0x600),
    W_MTLR_R0,
    w_ld(31, 1, 0x5E8),
    w_addi(1, 1, 0x5F0),
    W_BLR,
])
check("uint64_t _cs_31 = vm_read64(ctx->gpr[1] + 0x448);" in body
      and body.count("ctx->gpr[31] = _cs_31;") == 1
      and "ctx->gpr[31] = vm_read64(ctx->gpr[1] + 0x5E8);" in body,
      "unpaired split body: unchanged (memory snapshot, then a real load)", body)

# 4. Case 1 with a call, lifted with --slotcheck "cs" (M1), if available.
if hasattr(PPULifter(), "slotcheck"):
    words4 = list(CASE1)
    words4[5] = w_bl(BASE + 4 * 5, 0x20000)
    body = lift(words4, slotcheck="cs")
    check("ctx->gpr[31] = vm_read64(ctx->gpr[1] + 0x448);" in body
          and body.count("ctx->gpr[31] = _cs_31;") == 1,
          "--slotcheck lift keeps the argument reload a real load", body)
else:
    print("SKIP: this lifter has no --slotcheck")

if failed:
    print("%d check(s) failed" % failed)
    sys.exit(1)
print("all checks passed")
