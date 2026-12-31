#!/usr/bin/env python3
"""--cont-list: save-state continuations, emission and end to end.

`ppu_lifter.py --cont-list` emits, for listed guest return addresses (or
whole functions), the rest of each lifted function from that return address
as a separate continuation, plus a table runtime/ppu/ppu_resume.cpp registers
and validates parked chains against. This test pins:

  * the list parser (return addresses, func_X+0xOFF chain tokens, whole
    functions, skipped junk);
  * that the list never changes the normal lifted output (an empty list emits
    nothing; a non-empty one only adds the continuation file);
  * the clone: entered by `switch (ra)`, epilogue restoring r14-r31 from the
    guest frame (the guest's own `ld`) where the normal body uses _cs_ copies;
  * the exit model per return address -- the frame the continuation pops and
    where it reloads LR -- including a TAIL FRAGMENT that pops its owner's
    frame from a lifted function of its own (the critic's correction), a
    thread main loop (never returns), an alloca'd frame popped through the
    back chain, and a frameless syscall wrapper;
  * P0 self-resume on that lifted program (Windows / clang-cl only):
    runtime/savestate/tests/test_ss_selfresume.cpp with the real
    runtime/savestate/ss_core.c and runtime/ppu/ppu_selfresume.cpp -- both
    guest threads asked to resume over and over at their HLE / syscall
    entries, each time from their guest stacks alone, must still end with the
    reference hashes; and with the --legacy-indirect-lr lift the main
    thread's stale saved LR must be refused every time (never resumed);
  * end to end: the save-state study's continuation proof of concept as REAL
    PPC code (the same program runtime/ppu/tests/test_cont_resume.cpp carries
    hand-written), lifted with --cont-list, compiled with that driver and the
    real runtime/ppu/ppu_resume.cpp: snapshots at five times and a
    three-generation chain, each loaded in a fresh process, must end with the
    study's reference hashes; the walk's refusals (including a call mismatch
    and a stale saved LR, which need the guest code in memory) and the
    PPU_RESUME_CHECK_EVERY probe; and the negative control -- the same program
    lifted --legacy-indirect-lr (no LR store before bctrl) must be REFUSED at
    save time as a stale LR.

The compile step needs clang-cl (Windows; LLVM's default install path is
tried) or a C++ compiler ($CXX, clang++, g++); without one it is skipped.
Run: py -3 tools/test_ppu_cont.py
"""
import os
import shutil
import subprocess
import sys
import tempfile

TOOLS = os.path.dirname(os.path.abspath(__file__))
ROOT = os.path.dirname(TOOLS)
sys.path.insert(0, TOOLS)

import ppu_disasm                                       # noqa: E402
import ppu_lifter                                       # noqa: E402
from ppu_lifter import PPULifter, parse_cont_list       # noqa: E402

FAILS = []


def check(cond, msg):
    if not cond:
        FAILS.append(msg)
        print("FAIL:", msg)


# ---- a tiny PPC assembler (the forms the program uses) ----------------------
def D(op, rt, ra, d):      return (op << 26) | (rt << 21) | (ra << 16) | (d & 0xFFFF)
def DS(op, rt, ra, d, x):  return (op << 26) | (rt << 21) | (ra << 16) | (d & 0xFFFC) | x
def X(rs, ra, rb, xo):     return (31 << 26) | (rs << 21) | (ra << 16) | (rb << 11) | (xo << 1)
def li(rt, v):             return D(14, rt, 0, v)
def lis(rt, v):            return D(15, rt, 0, v)
def addi(rt, ra, v):       return D(14, rt, ra, v)
def mulli(rt, ra, v):      return D(7, rt, ra, v)
def lwz(rt, ra, d):        return D(32, rt, ra, d)
def stw(rs, ra, d):        return D(36, rs, ra, d)
def ori(ra, rs, v):        return D(24, rs, ra, v)
def ld(rt, ra, d):         return DS(58, rt, ra, d, 0)
def std(rs, ra, d):        return DS(62, rs, ra, d, 0)
def stdu(rs, ra, d):       return DS(62, rs, ra, d, 1)
def mr(ra, rs):            return X(rs, ra, rs, 444)
def xor(ra, rs, rb):       return X(rs, ra, rb, 316)
def add(rt, ra, rb):       return X(rt, ra, rb, 266)
def mulld(rt, ra, rb):     return X(rt, ra, rb, 233)
def stdux(rs, ra, rb):     return X(rs, ra, rb, 181)
def cmpld(ra, rb):         return (31 << 26) | (1 << 21) | (ra << 16) | (rb << 11) | (32 << 1)
def md(op_xo, ra, rs, sh, m):                       # rldicl (0) / rldicr (1)
    mf = ((m & 31) << 1) | (m >> 5)
    return (30 << 26) | (rs << 21) | (ra << 16) | ((sh & 31) << 11) | (mf << 5) | (op_xo << 2) | ((sh >> 5) << 1)
def srdi(ra, rs, n):       return md(0, ra, rs, 64 - n, n)
def sldi(ra, rs, n):       return md(1, ra, rs, n, 63 - n)
def mtctr(rs):             return 0x7C0903A6 | (rs << 21)
MFLR_R0, MTLR_R0, BCTRL, SC, BLR, NOP = 0x7C0802A6, 0x7C0803A6, 0x4E800421, 0x44000002, 0x4E800020, 0x60000000


class Asm:
    def __init__(self, base):
        self.base, self.w, self.fix = base, [], []

    @property
    def pc(self):
        return self.base + 4 * len(self.w)

    def __call__(self, *ws):
        self.w.extend(ws)
        return self

    def bl(self, to):  self.w.append((18 << 26) | ((to - self.pc) & 0x3FFFFFC) | 1); return self.pc
    def b(self, to):   self.w.append((18 << 26) | ((to - self.pc) & 0x3FFFFFC)); return self
    def blt(self, to): self.w.append((16 << 26) | (12 << 21) | ((to - self.pc) & 0xFFFC)); return self


# ---- the program (critic/cont/guest_cont.cpp as PPC code) -------------------
OBJ_STUB = 0x19000
NID = 0x12345678


def program():
    funcs, ras = {}, {}

    a = Asm(0x10000)                                   # main thread entry, r3 = obj
    a(stdu(1, 1, -0x90), MFLR_R0, std(29, 1, 0x78), std(30, 1, 0x80), std(31, 1, 0x88),
      std(0, 1, 0xA0), mr(31, 3), li(30, 0), li(29, 7), stw(29, 1, 0x70))
    loop = a.pc
    a(mr(3, 31), mr(4, 30))
    ras["main"] = a.bl(0x10100)
    a(lwz(0, 1, 0x70), mulli(29, 29, 31), add(29, 29, 3), add(29, 29, 0), srdi(9, 29, 7),
      stw(9, 1, 0x70), addi(30, 30, 1), lis(9, 0x80), lwz(9, 9, 0), cmpld(30, 9))
    a.blt(loop)
    a(lis(9, 0x80), std(29, 9, 0x10), ld(0, 1, 0xA0), ld(29, 1, 0x78), ld(30, 1, 0x80),
      ld(31, 1, 0x88), MTLR_R0, addi(1, 1, 0x90), BLR)
    funcs[0x10000] = a

    a = Asm(0x10100)                                   # frame owner of the fragment below
    a(stdu(1, 1, -0x80), MFLR_R0, std(31, 1, 0x78), std(0, 1, 0x90), std(3, 1, 0x70),
      addi(31, 4, 100), mr(3, 4))
    ras["leafcall"] = a.bl(0x10200)
    a(mr(4, 3), ld(3, 1, 0x70)).b(0x10180)
    funcs[0x10100] = a

    a = Asm(0x10180)                                   # TAIL FRAGMENT: 0x10100's frame
    a(lwz(9, 3, 0), lwz(9, 9, 0), lwz(0, 9, 0), std(2, 1, 0x28), mtctr(0), lwz(2, 9, 4))
    ras["vcall"] = a.pc + 4
    a(BCTRL, ld(2, 1, 0x28), xor(3, 3, 31), ld(0, 1, 0x90), ld(31, 1, 0x78), MTLR_R0,
      addi(1, 1, 0x80), BLR)
    funcs[0x10180] = a

    a = Asm(0x10200)                                   # leaf
    a(mulli(3, 3, 3), add(3, 3, 4), BLR)
    funcs[0x10200] = a

    a = Asm(0x10300)                                   # vtable target
    a(stdu(1, 1, -0x90), MFLR_R0, std(30, 1, 0x80), std(31, 1, 0x88), std(0, 1, 0xA0),
      mr(30, 3), mulli(31, 4, 3), li(3, 1))
    ras["hle"] = a.bl(OBJ_STUB)
    # (r10, not the PoC's r0: `addi r0,r0,1` is `li r0,1` -- rA=0 reads as 0)
    a(lwz(10, 30, 8), addi(10, 10, 1), stw(10, 30, 8), add(3, 3, 31), add(3, 3, 10),
      ld(0, 1, 0xA0), ld(30, 1, 0x80), ld(31, 1, 0x88), MTLR_R0, addi(1, 1, 0x90), BLR)
    funcs[0x10300] = a

    a = Asm(0x11000)                                   # worker thread entry
    a(stdu(1, 1, -0x80), MFLR_R0, std(30, 1, 0x70), std(31, 1, 0x78), std(0, 1, 0x90),
      li(31, 13), li(30, 0))
    loop = a.pc
    a(mr(3, 30))
    ras["worker"] = a.bl(0x11100)
    a(xor(31, 31, 3), li(9, 1), sldi(9, 9, 40), ori(9, 9, 0x1B3), mulld(31, 31, 9),
      addi(30, 30, 1), lis(9, 0x80), lwz(9, 9, 0), cmpld(30, 9))
    a.blt(loop)
    a(lis(9, 0x80), std(31, 9, 0x18), ld(0, 1, 0x90), ld(30, 1, 0x70), ld(31, 1, 0x78),
      MTLR_R0, addi(1, 1, 0x80), BLR)
    funcs[0x11000] = a

    a = Asm(0x11100)                                   # syscall site
    a(stdu(1, 1, -0x80), MFLR_R0, std(31, 1, 0x78), std(0, 1, 0x90), mulld(31, 3, 3),
      li(3, 2), li(11, 0x99))
    ras["sc"] = a.pc + 4
    a(SC, add(3, 3, 31), ld(0, 1, 0x90), ld(31, 1, 0x78), MTLR_R0, addi(1, 1, 0x80), BLR)
    funcs[0x11100] = a

    # Exit-model shapes the program itself does not run.
    a = Asm(0x12000)                                   # a thread's main loop
    a(stdu(1, 1, -0x70), MFLR_R0, std(0, 1, 0x80))
    loop = a.pc
    ras["noreturn"] = a.bl(0x10200)
    a.b(loop)
    funcs[0x12000] = a

    a = Asm(0x12100)                                   # alloca, popped through the back chain
    a(stdu(1, 1, -0x80), MFLR_R0, std(0, 1, 0x90))
    ras["alloca1"] = a.bl(0x10200)
    a(ld(0, 1, 0), stdux(0, 1, 9))
    ras["alloca2"] = a.bl(0x10200)
    a(ld(11, 1, 0), ld(0, 11, 0x10), MTLR_R0, mr(1, 11), BLR)
    funcs[0x12100] = a

    a = Asm(0x12200)                                   # frameless syscall wrapper
    a(MFLR_R0, std(0, 1, 0x10), li(11, 0x99))
    ras["frameless"] = a.pc + 4
    a(SC, ld(0, 1, 0x10), MTLR_R0, BLR)
    funcs[0x12200] = a

    a = Asm(OBJ_STUB)                                  # import stub (lifted as ps3_hle_call)
    a(NOP, NOP, NOP, NOP, NOP, NOP, NOP, BLR)
    funcs[OBJ_STUB] = a
    return funcs, ras


def lift(funcs, cont_text=None, legacy=False):
    lifter = PPULifter()
    lifter.header_name = "lifted.h"
    lifter.hle_stub_nids = {OBJ_STUB: NID}
    lifter.legacy_indirect_lr = legacy
    lifter.function_entries = {b for b in funcs if b not in (0x10180, OBJ_STUB)}
    if cont_text is not None:
        lifter.cont_ras, lifter.cont_funcs, _ = parse_cont_list(cont_text)
    words = {}
    for base, a in sorted(funcs.items()):
        for i, w in enumerate(a.w):
            words[base + 4 * i] = w
        insns = [ppu_disasm.decode(w, base + 4 * i) for i, w in enumerate(a.w)]
        lifter.lift_function(insns, base, base + 4 * len(a.w))
    return lifter, words


def rows_of(cont_src):
    """{ra: (owner, callee, r1_off, lr_off, call_kind, exit_kind, flags)} from the table."""
    out = {}
    for l in cont_src.splitlines():
        l = l.strip()
        if l.startswith("{ 0x") and "cont_" in l:
            f = [x.strip().rstrip("u") for x in l.strip("{}, ").split(",")]
            out[int(f[0], 16)] = (int(f[1], 16), int(f[3], 16), int(f[4]), int(f[5]),
                                  int(f[6]), int(f[7]), int(f[8]))
    return out


def test_abi_in_sync():
    """The table entry the lifter emits and runtime/ppu/ppu_resume.h's must be
    the same struct (token for token: one ODR definition), with the same ABI
    number and the same exit/flag/call-kind values."""
    import re
    hdr = open(os.path.join(ROOT, "runtime", "ppu", "ppu_resume.h"), encoding="utf-8").read()

    def toks(s):
        a = s.index("typedef struct ppu_cont_entry {")
        t = s[a:s.index("} ppu_cont_entry;", a)]
        return " ".join(re.sub(r"/\*.*?\*/", " ", t, flags=re.S).split())
    check(toks(hdr) == toks(ppu_lifter.CONT_PREAMBLE), "ppu_cont_entry differs between lifter and runtime")
    defs = dict((k, int(v, 0)) for k, v in re.findall(r"\b(PPU_CONT_\w+)\s*=\s*(0x[0-9A-Fa-f]+|\d+)", hdr))
    defs["PPU_CONT_ABI"] = int(re.search(r"#define PPU_CONT_ABI (\d+)", hdr).group(1))
    for name, val in (("PPU_CONT_ABI", ppu_lifter.CONT_ABI),
                      ("PPU_CONT_EXIT_UNKNOWN", ppu_lifter.CONT_EXIT_UNKNOWN),
                      ("PPU_CONT_EXIT_RETURNS", ppu_lifter.CONT_EXIT_RETURNS),
                      ("PPU_CONT_EXIT_NORETURN", ppu_lifter.CONT_EXIT_NORETURN),
                      ("PPU_CONT_F_R1_BC", ppu_lifter.CONT_F_R1_BC),
                      ("PPU_CONT_F_LR_BC", ppu_lifter.CONT_F_LR_BC),
                      ("PPU_CONT_F_LR_W32", ppu_lifter.CONT_F_LR_W32),
                      ("PPU_CONT_F_PARTIAL", ppu_lifter.CONT_F_PARTIAL),
                      ("PPU_CONT_CALL_BL", 1), ("PPU_CONT_CALL_INDIRECT", 2),
                      ("PPU_CONT_CALL_SC", 3), ("PPU_CONT_CALL_BCL", 4)):
        check(defs.get(name) == val, f"{name}: runtime {defs.get(name)} lifter {val}")
    check(f"#define PPU_CONT_ABI {ppu_lifter.CONT_ABI}" in ppu_lifter.CONT_PREAMBLE, "preamble ABI number")


def test_parser():
    ras, funcs, skipped = parse_cont_list(
        "# comment 0x11111110\n"
        "run-1.log tag=nc tid=1 lr=00478504 depth=2: func_0047840C+0xF8 func_00010338+0x184\n"
        "0x00010034, 00010038 ra:0x1003C fn:0x00012000 libsre_func_3000B504 func_00011000\n"
        "0x10035 [('func_0001024C', 362)]\n")
    check(ras == {0x00478504, 0x000104BC, 0x10034, 0x10038, 0x1003C}, f"parser RAs {sorted(map(hex, ras))}")
    check(funcs == {0x12000, 0x3000B504, 0x11000}, f"parser functions {sorted(map(hex, funcs))}")
    check("0x10035" in skipped and "tag=nc" in skipped and "lr=00478504" in skipped,
          f"parser skips junk and unaligned addresses: {skipped}")


def test_emission(funcs, ras):
    plain, _ = lift(funcs)
    listed, words = lift(funcs, "fn:0x10000 fn:0x10100 fn:0x10180 fn:0x10300 fn:0x11000 fn:0x11100 "
                                "fn:0x12000 fn:0x12100 fn:0x12200 0x10008 0x30001000")
    check(plain.emit_source() == listed.emit_source() and plain.emit_header() == listed.emit_header(),
          "a cont list must not change the normal lifted output")
    src0, _, _ = plain.emit_cont_source(words)
    check(src0 is None, "no list -> no continuation file")
    src, rep, st = listed.emit_cont_source(words)
    check(src is not None and st["ras"] == len(ras) + 0, f"one continuation per call site: {st}")
    if src is None:
        return None, None
    check("static void contf_00010000(ppu_context* ctx, uint32_t ra) {" in src, "owner clone")
    check(f"static void cont_{ras['main']:08X}(ppu_context* ctx) {{ contf_00010000(ctx, 0x{ras['main']:08X}u); }}" in src,
          "per-RA entry")
    clone = src.split("static void contf_00010000", 1)[1].split("\n}\n", 1)[0]
    body = plain.emit_source().split("void func_00010000(ppu_context* ctx) {", 1)[1].split("\n}\n", 1)[0]
    check("ctx->gpr[29] = vm_read64(ctx->gpr[1] + 0x78);" in clone and "_cs_" not in clone,
          "the clone restores r29 from the guest frame")
    check("ctx->gpr[29] = _cs_29;" in body, "the normal body keeps its _cs_ copy")
    check(f"R_{ras['main']:08X}: ;" in clone and f"case 0x{ras['main']:08X}u: goto R_{ras['main']:08X};" in clone,
          "entered at the return-site label")
    check("s_cont_registered = ppu_cont_register(s_cont_table" in src, "table registered")
    r = rows_of(src)
    E_RET, E_NORET = ppu_lifter.CONT_EXIT_RETURNS, ppu_lifter.CONT_EXIT_NORETURN
    BC = ppu_lifter.CONT_F_R1_BC | ppu_lifter.CONT_F_LR_BC
    want = {
        "main":      (0x10000, 0x10100, 0x90, 0xA0, 1, E_RET, 0),
        "leafcall":  (0x10100, 0x10200, 0x80, 0x90, 1, E_RET, 0),
        "vcall":     (0x10180, 0,       0x80, 0x90, 2, E_RET, 0),   # the fragment pops its OWNER's frame
        "hle":       (0x10300, OBJ_STUB, 0x90, 0xA0, 1, E_RET, 0),
        "worker":    (0x11000, 0x11100, 0x80, 0x90, 1, E_RET, 0),
        "sc":        (0x11100, 0,       0x80, 0x90, 3, E_RET, 0),
        "noreturn":  (0x12000, 0x10200, 0, 0, 1, E_NORET, 0),
        "alloca1":   (0x12100, 0x10200, 0, 0x10, 1, E_RET, BC),
        "alloca2":   (0x12100, 0x10200, 0, 0x10, 1, E_RET, BC),
        "frameless": (0x12200, 0,       0, 0x10, 3, E_RET, 0),
    }
    for k, v in want.items():
        check(r.get(ras[k]) == v, f"{k} @0x{ras[k]:08X}: table {r.get(ras[k])} want {v}")
    check("not a lifted call site (no continuation): 0x00010008" in rep, "unresolved RA reported")
    check("1 listed return address(es) outside this image" in rep, "outside-image RA reported")
    return listed, words


DRIVER = os.path.join(ROOT, "runtime", "ppu", "tests", "test_cont_resume.cpp")


def find_cxx():
    cands = [os.environ.get("CXX")] if os.environ.get("CXX") else []
    if os.name == "nt":
        cands += [shutil.which("clang-cl"), r"C:\Program Files\LLVM\bin\clang-cl.exe"]
    cands += [shutil.which("clang++"), shutil.which("g++"), shutil.which("c++")]
    for c in cands:
        if c and os.path.exists(c):
            return c
    return None


def build(cxx, tmp, lifter, words, name):
    d = os.path.join(tmp, name)
    os.makedirs(d, exist_ok=True)
    legacy = lifter.legacy_indirect_lr
    lifter.legacy_indirect_lr = False                # the header with sc_ra (same layout)
    open(os.path.join(d, "lifted.h"), "w").write(lifter.emit_header())
    lifter.legacy_indirect_lr = legacy
    open(os.path.join(d, "lifted.cpp"), "w").write(lifter.emit_source())
    src, _, _ = lifter.emit_cont_source(words)
    open(os.path.join(d, "lifted_cont.cpp"), "w").write(
        "\n".join(lifter._preamble_lines()) + "\n" + src)
    base = min(words)
    n = (max(words) - base) // 4 + 1
    img = [words.get(base + 4 * i, 0) for i in range(n)]
    with open(os.path.join(d, "guest_image.inc"), "w") as f:
        f.write(f"static const uint32_t g_image_base = 0x{base:08X}u;\n")
        f.write("static const uint32_t g_image[] = {\n")
        for i in range(0, n, 8):
            f.write("    " + ", ".join(f"0x{w:08X}u" for w in img[i:i + 8]) + ",\n")
        f.write("};\n")
    exe = os.path.join(d, "cont_e2e.exe" if os.name == "nt" else "cont_e2e")
    srcs = [DRIVER, os.path.join(d, "lifted.cpp"), os.path.join(d, "lifted_cont.cpp")]
    if os.path.basename(cxx).lower().startswith("clang-cl"):
        cmd = ([cxx, "/nologo", "/std:c++20", "/EHsc", "/O1", "/w", "-DCONT_TEST_LIFTED",
                "-D_CRT_SECURE_NO_WARNINGS", f"/I{d}"] + srcs + [f"/Fe:{exe}", f"/Fo:{d}\\"])
    else:
        cmd = ([cxx, "-std=c++20", "-O1", "-w", "-DCONT_TEST_LIFTED", f"-I{d}"] + srcs
               + ["-o", exe, "-lpthread"])
    r = subprocess.run(cmd, capture_output=True, text=True, cwd=d, timeout=900)
    check(r.returncode == 0, f"{name}: compile failed:\n" + (r.stdout + r.stderr)[-3000:])
    return (exe, d) if r.returncode == 0 else (None, d)


SR_DRIVER = os.path.join(ROOT, "runtime", "savestate", "tests", "test_ss_selfresume.cpp")
SR_GLUE = os.path.join(ROOT, "runtime", "savestate", "tests", "test_ss_selfresume_glue.c")
SS_CORE = os.path.join(ROOT, "runtime", "savestate", "ss_core.c")
# ss_core.c hands window-menu requests to ss_ui.c (ss_frame_tick -> ss_ui_service)
SS_UI = os.path.join(ROOT, "runtime", "savestate", "ss_ui.c")
# ... and captures a save's sections through ss_state.c (M4b)
SS_STATE = os.path.join(ROOT, "runtime", "savestate", "ss_state.c")


def build_sr(cxx, d):
    """The P0 self-resume driver on the guest lifted into d by build().
    runtime/savestate/ss_core.c is only built for Windows hosts so far."""
    if not os.path.basename(cxx).lower().startswith("clang-cl"):
        print("SKIP self-resume end to end: needs clang-cl")
        return None
    exe = os.path.join(d, "sr_e2e.exe")
    cmd = [cxx, "/nologo", "/std:c++20", "/EHsc", "/O1", "/w", "-DCONT_TEST_LIFTED",
           "-D_CRT_SECURE_NO_WARNINGS", f"/I{d}", SR_DRIVER, os.path.join(d, "lifted.cpp"),
           os.path.join(d, "lifted_cont.cpp"), SR_GLUE, SS_CORE, SS_STATE, SS_UI, f"/Fe:{exe}", f"/Fo:{d}\\"]
    r = subprocess.run(cmd, capture_output=True, text=True, cwd=d, timeout=900)
    check(r.returncode == 0, "self-resume driver: compile failed:\n" + (r.stdout + r.stderr)[-3000:])
    return exe if r.returncode == 0 else None


def run_sr(exe, args, what):
    r = subprocess.run([exe] + args, capture_output=True, text=True, timeout=900)
    tail = [l for l in r.stdout.splitlines()
            if l.startswith(("[test]", "[neg]", "[on]", "[timer]", "[atroot]", "[atroot-reuse]", "[on-legacy]",
                           "PASS", "FAIL"))]
    print("\n".join(tail))
    check(r.returncode == 0, f"{what} failed (rc={r.returncode}):\n" + r.stdout[-4000:] + r.stderr[-1500:])
    return r.returncode == 0


def test_end_to_end(funcs, ras):
    cxx = find_cxx()
    if not cxx:
        print("SKIP end-to-end: no C++ compiler (set CXX)")
        return
    every = " ".join(f"fn:0x{b:X}" for b in funcs if b != OBJ_STUB)
    with tempfile.TemporaryDirectory() as tmp:
        lifter, words = lift(funcs, every)
        exe, d = build(cxx, tmp, lifter, words, "m1")
        if exe:
            r = subprocess.run([exe, "all", d], capture_output=True, text=True, timeout=900)
            tail = [l for l in r.stdout.splitlines() if l.startswith(("[test]", "[neg]", "[probe]", "PASS", "FAIL"))]
            print("\n".join(tail))
            check(r.returncode == 0, "end to end failed:\n" + r.stdout[-4000:] + r.stderr[-1500:])
            sr = build_sr(cxx, d)
            if sr:
                run_sr(sr, ["all", d], "self-resume end to end")
        # The negative control: no LR store before the bctrl -> the slot
        # 0x10300's prologue saves names the leaf call's return site; the
        # snapshot must be refused as a stale LR.
        lifter, words = lift(funcs, every, legacy=True)
        exe, d = build(cxx, tmp, lifter, words, "legacy")
        if exe:
            r = subprocess.run([exe, "save", "20", os.path.join(d, "x.bin")], capture_output=True,
                               text=True, timeout=300)
            ok = r.returncode == 3 and "stale-lr" in r.stdout
            print("[legacy] save refused (stale LR)" if ok else "[legacy] NOT refused")
            check(ok, f"legacy lift must be refused at save (rc={r.returncode}):\n" + r.stdout[-2000:])
            sr = build_sr(cxx, d)
            if sr and run_sr(sr, ["on-legacy"], "self-resume on the legacy lift"):
                print("[legacy] self-resume refused the stale LR every time (main never resumed)")


def main():
    test_abi_in_sync()
    test_parser()
    funcs, ras = program()
    test_emission(funcs, ras)
    test_end_to_end(funcs, ras)
    if FAILS:
        print(f"{len(FAILS)} FAILED")
        return 1
    print("ok: --cont-list parser, emission, exit models, resume end to end, self-resume, legacy refused")
    return 0


if __name__ == "__main__":
    sys.exit(main())
