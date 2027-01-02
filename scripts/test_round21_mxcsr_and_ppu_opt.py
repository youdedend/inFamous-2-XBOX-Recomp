#!/usr/bin/env python3
"""Host unit tests for Round 21: j201 MXCSR fix + ppu_opt_tail.py + ppu_reg_locals.py."""
import subprocess
import sys
import tempfile
from pathlib import Path

SNIPPET = r"""#include <cstdint>
struct ppu_context {
    uint64_t gpr[32];
    double fpr[32];
    uint32_t cr;
    uint32_t xer;
    uint64_t lr;
    uint64_t ctr;
};
extern void (*g_trampoline_fn)(void*);
#define DRAIN_TRAMPOLINE(ctx) do { while (g_trampoline_fn) { auto f = g_trampoline_fn; g_trampoline_fn = nullptr; ((void(*)(ppu_context*))f)(ctx); } } while (0)
extern void ps3_indirect_call(ppu_context* ctx);
extern void lv2_syscall(ppu_context* ctx);
extern void ps3_hle_call(ppu_context* ctx, uint32_t nid);
extern void func_00020000(ppu_context* ctx);

void func_00010000(ppu_context* ctx) {
    ctx->gpr[3] = ctx->gpr[4] + 1;
    ctx->gpr[5] = ctx->gpr[3] + 2;
    ps3_indirect_call(ctx);
    ctx->gpr[3] = ctx->gpr[3] + 3;
    lv2_syscall(ctx);
    ctx->gpr[4] = ctx->gpr[3] + 4;
    ps3_hle_call(ctx, 0x12345678u);
    ctx->gpr[3] = ctx->gpr[4] + 5;
    { g_trampoline_fn = (void(*)(void*))func_00020000; return; }
}
"""


def main() -> int:
    j201 = Path("src/if2_j201_native.c").read_text(encoding="utf-8")
    assert "(_mm_getcsr() & CSR_SPU) != CSR_SPU" not in j201, "j201 must not decline on MXCSR"
    assert "_mm_setcsr((old_csr & ~0x6000u) | CSR_SPU)" in j201, "j201 must set MXCSR"
    assert "SPU_RET(ctx);" in j201, "j201 must call SPU_RET(ctx)"

    with tempfile.TemporaryDirectory() as td:
        p = Path(td) / "ppu_recomp_0.cpp"
        p.write_text(SNIPPET, encoding="utf-8")
        r1 = subprocess.run([sys.executable, "tools/ppu_opt_tail.py", str(p)], check=True)
        assert r1.returncode == 0
        after_tail = p.read_text(encoding="utf-8")
        assert "{ return func_00020000(ctx); }" in after_tail
        assert "#undef DRAIN_TRAMPOLINE" in after_tail

        r2 = subprocess.run(
            [sys.executable, "tools/ppu_reg_locals.py", str(p), "-o", str(p), "--stats"],
            check=True,
        )
        assert r2.returncode == 0
        after_rl = p.read_text(encoding="utf-8")
        # Dirty locals must be flushed before indirect call, syscall, HLE call, and tail return
        assert "rl_g3" in after_rl, "expected reg-locals rewrite"
        assert "ctx->gpr[3] = rl_g3;" in after_rl, "expected flush of dirty rl_g3"
        # Must compile cleanly as C++
        obj = Path(td) / "ppu_recomp_0.o"
        subprocess.run(["g++", "-O2", "-std=c++17", "-c", str(p), "-o", str(obj)], check=True)

    print("round21 MXCSR & PPU tail/reg-locals unit tests passed")
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
