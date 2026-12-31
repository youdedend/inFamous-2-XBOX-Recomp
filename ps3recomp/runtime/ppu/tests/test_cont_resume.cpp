/*
 * Regression test for save-state continuations: runtime/ppu/ppu_resume.cpp
 * (continuation table, chain validation, dispatcher) and, through
 * tools/test_ppu_cont.py, tools/ppu_lifter.py --cont-list.
 *
 * It is the save-state study's continuation-dispatch proof of concept
 * (scratch critic/cont) kept as a test, now on the REAL runtime. Two guest
 * threads in lifted shape run a frame barrier through an HLE call and an
 * inline `sc`; the main thread's chain goes through a vtable call (bctrl) made
 * from a TAIL FRAGMENT that shares its owner's frame. A save request parks
 * both threads at an HLE / syscall ENTRY (a thread blocked in the barrier is
 * cancelled back to its entry), validates both guest chains with
 * ppu_resume_walk, writes ctx + park records + guest memory, and exits. A
 * FRESH process loads that, validates again, and resumes each thread in a new
 * host thread with ppu_resume_run: re-issue the parked call, then run
 * continuations from ctx->lr -- the hardware's blr -- to the thread's root.
 * The final hashes must equal an uninterrupted run's, for snapshots at five
 * times and for a three-generation chain (save, load+save, load+save, load),
 * and must equal the study's reference values (main CBE47D7BB88F303D, worker
 * 02AD1D424229760D, counter 400000). In-process negative tests check that the
 * walk refuses what it must (no continuation, a corrupted back chain, a
 * misaligned r1, a syscall with no recorded return address, an unmodelled
 * exit; with real guest code in memory also a call mismatch and a stale LR),
 * that a table of the wrong ABI is refused, and PPU_RESUME_CHECK_EVERY's probe
 * validates every live chain.
 *
 * Two guests:
 *   default            the PoC's hand-written guest (lifted shape, the
 *                      continuations written the way --cont-list emits them),
 *                      self-contained: no lifter needed;
 *   -DCONT_TEST_LIFTED the same program as real PPC code, lifted by
 *                      ppu_lifter.py with --cont-list (lifted.h, the lifted
 *                      sources and guest_image.inc come from
 *                      tools/test_ppu_cont.py, which builds and runs this).
 *
 * Build and run from external/ps3recomp:
 *   Windows: clang-cl /nologo /std:c++20 /EHsc /O1 runtime\ppu\tests\test_cont_resume.cpp
 *                     /Fe:test_cont_resume.exe && test_cont_resume.exe [scratch-dir]
 *   POSIX:   c++ -std=c++20 -O1 runtime/ppu/tests/test_cont_resume.cpp -lpthread
 *                     -o test_cont_resume && ./test_cont_resume [scratch-dir]
 * Exit status 0 = pass.
 */
#define _CRT_SECURE_NO_WARNINGS 1
#ifdef CONT_TEST_LIFTED
#  include "lifted.h"
#else
#  include "../ppu_context.h"
#endif
#define PPU_RESUME_HAVE_CONTEXT 1
#include "../ppu_resume.cpp"

#include <condition_variable>
#include <string>
#include <thread>
#include <vector>
#ifdef _WIN32
#  include <process.h>
#else
#  include <sys/wait.h>
#  include <unistd.h>
#endif

/* ---------------- guest memory and the lifted-code ABI ---------------- */
enum : uint32_t { VM_SIZE = 16u << 20 };
extern "C" uint8_t* vm_base = nullptr;
extern "C" uint32_t ppu_vm_size = VM_SIZE;
extern "C" PPU_THREAD_LOCAL void (*g_trampoline_fn)(void*) = nullptr;
extern "C" void (*g_ppu_resume_probe)(ppu_context*, int, uint32_t) = nullptr;
extern "C" PPU_THREAD_LOCAL int g_ppu_bridge_depth = 0;
extern "C" PPU_THREAD_LOCAL ppu_context* g_active_ctx = nullptr;   /* ppu_selfresume.cpp sets it */
/* Called first in ps3_hle_call / lv2_syscall below, the way the scaffold
 * calls its save-state safepoint (runtime/savestate/tests/test_ss_selfresume
 * puts SS_SAFEPOINT here). */
static void (*g_test_entry_hook)(ppu_context* ctx, int kind, uint32_t nid) = nullptr;

static uint64_t be(uint64_t a, unsigned w) { uint64_t v = 0; for (unsigned i = 0; i < w; i++) v = (v << 8) | vm_base[(uint32_t)a + i]; return v; }
static void wbe(uint64_t a, uint64_t v, unsigned w) { for (unsigned i = 0; i < w; i++) vm_base[(uint32_t)a + i] = (uint8_t)(v >> (8 * (w - 1 - i))); }
extern "C" uint8_t  vm_read8 (uint64_t a) { return (uint8_t)be(a, 1); }
extern "C" uint16_t vm_read16(uint64_t a) { return (uint16_t)be(a, 2); }
extern "C" uint32_t vm_read32(uint64_t a) { return (uint32_t)be(a, 4); }
extern "C" uint64_t vm_read64(uint64_t a) { return be(a, 8); }
extern "C" void vm_write8 (uint64_t a, uint8_t  v) { wbe(a, v, 1); }
extern "C" void vm_write16(uint64_t a, uint16_t v) { wbe(a, v, 2); }
extern "C" void vm_write32(uint64_t a, uint32_t v) { wbe(a, v, 4); }
extern "C" void vm_write64(uint64_t a, uint64_t v) { wbe(a, v, 8); }
extern "C" int ppu_stwcx32(uint64_t, uint32_t, uint32_t) { return 0; }
extern "C" int ppu_stdcx64(uint64_t, uint64_t, uint64_t) { return 0; }
extern "C" uint64_t ppu_timebase_now(void) { return 0; }
extern "C" void ps3_indirect_call(ppu_context* ctx);

static void drain(ppu_context* c) { while (g_trampoline_fn) { auto f = g_trampoline_fn; g_trampoline_fn = 0; f(c); } }
typedef void (*guest_fn)(ppu_context*);

/* Guest address map (both guests). */
enum : uint32_t {
    MAIN_ENTRY = 0x00010000, WORKER_ENTRY = 0x00011000, VTBL_TARGET = 0x00010300,
    NID_BARRIER = 0x12345678u, SC_BARRIER = 0x99,
    ITER_ADDR = 0x00800000, MAIN_HASH = 0x00800010, WORKER_HASH = 0x00800018,
    OBJ = 0x00100000, OBJ_COUNTER = OBJ + 8, ITER = 400000,
    MAIN_SP = 0x00F00000 - 48, WORKER_SP = 0x00E00000 - 48,
    MAIN_STACK_LO = 0x00E80000, WORKER_STACK_LO = 0x00D80000,
};
/* The study's reference (critic/cont: o.txt). */
static const uint64_t REF_MAIN = 0xCBE47D7BB88F303Dull, REF_WORKER = 0x02AD1D424229760Dull;

#ifndef CONT_TEST_LIFTED
/* ===================== the PoC's hand-written guest =====================
 * critic/cont/guest_cont.cpp: lifted-shape functions with the M1 stores
 * (ctx->lr before the bctrl, ctx->sc_ra before the sc), and continuations
 * cut the way ppu_lifter.py --cont-list cuts them -- the rest of the function
 * from the return address, callee-saved registers and LR reloaded from the
 * guest frame, not from _cs_ host copies. Its bctrl / sc return addresses
 * (0xF00000xx) are labels with no guest code behind them, so the walk's
 * call-at-ra-4 and link checks have nothing to read and are skipped here;
 * the lifted guest exercises them. */
#define DRAIN_TRAMPOLINE(ctx) drain(ctx)
extern "C" void ps3_hle_call(uint32_t nid, ppu_context* ctx);
void func_00010000(ppu_context* ctx); void func_00010100(ppu_context* ctx);
void func_00010180(ppu_context* ctx); void func_00010200(ppu_context* ctx);
void func_00010300(ppu_context* ctx); void func_00011000(ppu_context* ctx);
void func_00011100(ppu_context* ctx); void func_00019000(ppu_context* ctx);

void func_00010000(ppu_context* ctx) {
        uint64_t _cs_29 = ctx->gpr[29];
        uint64_t _cs_30 = ctx->gpr[30];
        uint64_t _cs_31 = ctx->gpr[31];
        vm_write64(ctx->gpr[1] + -0x90, ctx->gpr[1]); ctx->gpr[1] += -0x90;
        ctx->gpr[0] = ctx->lr;
        vm_write64(ctx->gpr[1] + 0x78, ctx->gpr[29]);
        vm_write64(ctx->gpr[1] + 0x80, ctx->gpr[30]);
        vm_write64(ctx->gpr[1] + 0x88, ctx->gpr[31]);
        vm_write64(ctx->gpr[1] + 0xA0, ctx->gpr[0]);
        ctx->gpr[31] = ctx->gpr[3] | ctx->gpr[3];
        ctx->gpr[30] = (int64_t)(int32_t)(0);
        ctx->gpr[29] = (int64_t)(int32_t)(7);
        vm_write32(ctx->gpr[1] + 0x70, (uint32_t)ctx->gpr[29]);
loc_00010030:
        ctx->gpr[3] = ctx->gpr[31] | ctx->gpr[31];
        ctx->gpr[4] = ctx->gpr[30] | ctx->gpr[30];
        ctx->lr = 0x00010038; func_00010100(ctx); DRAIN_TRAMPOLINE(ctx);
        ctx->gpr[0] = vm_read32(ctx->gpr[1] + 0x70);
        ctx->gpr[29] = ctx->gpr[29] * 31 + ctx->gpr[3] + ctx->gpr[0];
        vm_write32(ctx->gpr[1] + 0x70, (uint32_t)(ctx->gpr[29] >> 7));
        ctx->gpr[30] = ctx->gpr[30] + (int64_t)(1);
        { uint64_t a = (uint64_t)ctx->gpr[30]; uint64_t b = (uint64_t)vm_read32(0x00800000); uint32_t cr_val = (a < b) ? 8 : (a > b) ? 4 : 2; ctx->cr = (ctx->cr & ~(0xFu << 28)) | (cr_val << 28); }
        if (((ctx->cr >> 28) & 8)) goto loc_00010030;
        vm_write64(0x00800010, ctx->gpr[29]);
        ctx->gpr[0] = vm_read64(ctx->gpr[1] + 0xA0);
        ctx->gpr[29] = _cs_29;
        ctx->gpr[30] = _cs_30;
        ctx->gpr[31] = _cs_31;
        ctx->lr = ctx->gpr[0];
        ctx->gpr[1] = ctx->gpr[1] + (int64_t)(0x90);
        return;
}
void func_00010100(ppu_context* ctx) {
        uint64_t _cs_31 = ctx->gpr[31];
        vm_write64(ctx->gpr[1] + -0x80, ctx->gpr[1]); ctx->gpr[1] += -0x80;
        ctx->gpr[0] = ctx->lr;
        vm_write64(ctx->gpr[1] + 0x78, ctx->gpr[31]);
        vm_write64(ctx->gpr[1] + 0x90, ctx->gpr[0]);
        vm_write64(ctx->gpr[1] + 0x70, ctx->gpr[3]);
        ctx->gpr[31] = ctx->gpr[4] + (int64_t)(100);
        ctx->gpr[3] = ctx->gpr[4] | ctx->gpr[4];
        ctx->lr = 0x00010120; func_00010200(ctx); DRAIN_TRAMPOLINE(ctx);
        ctx->gpr[4] = ctx->gpr[3] | ctx->gpr[3];
        ctx->gpr[3] = vm_read64(ctx->gpr[1] + 0x70);
        { g_trampoline_fn = (void(*)(void*))func_00010180; return; }
        (void)_cs_31;
}
void func_00010180(ppu_context* ctx) {          /* tail fragment: func_00010100's frame */
        uint64_t _cs_31 = vm_read64(ctx->gpr[1] + 0x78);
        ctx->gpr[9] = vm_read32(ctx->gpr[3] + 0x0);
        ctx->gpr[9] = vm_read32(ctx->gpr[9] + 0x0);
        ctx->gpr[0] = vm_read32(ctx->gpr[9] + 0x0);
        vm_write64(ctx->gpr[1] + 0x28, ctx->gpr[2]);
        ctx->ctr = (uint32_t)ctx->gpr[0];
        ctx->gpr[2] = vm_read32(ctx->gpr[9] + 0x4);
        ctx->lr = 0xF0000008; ps3_indirect_call(ctx); DRAIN_TRAMPOLINE(ctx);
        ctx->gpr[2] = vm_read64(ctx->gpr[1] + 0x28);
        ctx->gpr[3] = ctx->gpr[3] ^ ctx->gpr[31];
        ctx->gpr[0] = vm_read64(ctx->gpr[1] + 0x90);
        ctx->gpr[31] = _cs_31;
        ctx->lr = ctx->gpr[0];
        ctx->gpr[1] = ctx->gpr[1] + (int64_t)(0x80);
        return;
}
void func_00010200(ppu_context* ctx) {
        ctx->gpr[3] = ctx->gpr[3] * 3 + ctx->gpr[4];
        return;
}
void func_00010300(ppu_context* ctx) {
        uint64_t _cs_30 = ctx->gpr[30];
        uint64_t _cs_31 = ctx->gpr[31];
        vm_write64(ctx->gpr[1] + -0x90, ctx->gpr[1]); ctx->gpr[1] += -0x90;
        ctx->gpr[0] = ctx->lr;
        vm_write64(ctx->gpr[1] + 0x80, ctx->gpr[30]);
        vm_write64(ctx->gpr[1] + 0x88, ctx->gpr[31]);
        vm_write64(ctx->gpr[1] + 0xA0, ctx->gpr[0]);
        ctx->gpr[30] = ctx->gpr[3] | ctx->gpr[3];
        ctx->gpr[31] = ctx->gpr[4] * 3;
        ctx->gpr[3] = (int64_t)(int32_t)(1);
        ctx->lr = 0x00010328; func_00019000(ctx); DRAIN_TRAMPOLINE(ctx);
        ctx->gpr[0] = vm_read32(ctx->gpr[30] + 0x8);
        ctx->gpr[0] = ctx->gpr[0] + (int64_t)(1);
        vm_write32(ctx->gpr[30] + 0x8, (uint32_t)ctx->gpr[0]);
        ctx->gpr[3] = ctx->gpr[3] + ctx->gpr[31] + ctx->gpr[0];
        ctx->gpr[0] = vm_read64(ctx->gpr[1] + 0xA0);
        ctx->gpr[30] = _cs_30;
        ctx->gpr[31] = _cs_31;
        ctx->lr = ctx->gpr[0];
        ctx->gpr[1] = ctx->gpr[1] + (int64_t)(0x90);
        return;
}
void func_00011000(ppu_context* ctx) {
        uint64_t _cs_30 = ctx->gpr[30];
        uint64_t _cs_31 = ctx->gpr[31];
        vm_write64(ctx->gpr[1] + -0x80, ctx->gpr[1]); ctx->gpr[1] += -0x80;
        ctx->gpr[0] = ctx->lr;
        vm_write64(ctx->gpr[1] + 0x70, ctx->gpr[30]);
        vm_write64(ctx->gpr[1] + 0x78, ctx->gpr[31]);
        vm_write64(ctx->gpr[1] + 0x90, ctx->gpr[0]);
        ctx->gpr[31] = (int64_t)(int32_t)(13);
        ctx->gpr[30] = (int64_t)(int32_t)(0);
loc_00011020:
        ctx->gpr[3] = ctx->gpr[30] | ctx->gpr[30];
        ctx->lr = 0x00011028; func_00011100(ctx); DRAIN_TRAMPOLINE(ctx);
        ctx->gpr[31] = (ctx->gpr[31] ^ ctx->gpr[3]) * 0x100000001B3ULL;
        ctx->gpr[30] = ctx->gpr[30] + (int64_t)(1);
        { uint64_t a = (uint64_t)ctx->gpr[30]; uint64_t b = (uint64_t)vm_read32(0x00800000); uint32_t cr_val = (a < b) ? 8 : (a > b) ? 4 : 2; ctx->cr = (ctx->cr & ~(0xFu << 28)) | (cr_val << 28); }
        if (((ctx->cr >> 28) & 8)) goto loc_00011020;
        vm_write64(0x00800018, ctx->gpr[31]);
        ctx->gpr[0] = vm_read64(ctx->gpr[1] + 0x90);
        ctx->gpr[30] = _cs_30;
        ctx->gpr[31] = _cs_31;
        ctx->lr = ctx->gpr[0];
        ctx->gpr[1] = ctx->gpr[1] + (int64_t)(0x80);
        return;
}
void func_00011100(ppu_context* ctx) {
        uint64_t _cs_31 = ctx->gpr[31];
        vm_write64(ctx->gpr[1] + -0x80, ctx->gpr[1]); ctx->gpr[1] += -0x80;
        ctx->gpr[0] = ctx->lr;
        vm_write64(ctx->gpr[1] + 0x78, ctx->gpr[31]);
        vm_write64(ctx->gpr[1] + 0x90, ctx->gpr[0]);
        ctx->gpr[31] = ctx->gpr[3] * ctx->gpr[3];
        ctx->gpr[3] = (int64_t)(int32_t)(2);
        ctx->gpr[11] = (int64_t)(int32_t)(0x99);
        ctx->sc_ra = 0xF0000010; lv2_syscall(ctx);
        ctx->gpr[3] = ctx->gpr[3] + ctx->gpr[31];
        ctx->gpr[0] = vm_read64(ctx->gpr[1] + 0x90);
        ctx->gpr[31] = _cs_31;
        ctx->lr = ctx->gpr[0];
        ctx->gpr[1] = ctx->gpr[1] + (int64_t)(0x80);
        return;
}
void func_00019000(ppu_context* ctx) {
        ps3_hle_call(0x12345678u, ctx); return;  /* import stub */
}

/* ---- continuations, in --cont-list's shape: one clone per function,
 * entered by return address, plus a cont_<RA> per site and the table ---- */
static void contf_00010000(ppu_context* ctx, uint32_t ra) {
        switch (ra) {
        case 0x00010038u: goto R_00010038;
        default: ppu_cont_bad_entry(ctx, 0x00010000u, ra); return;
        }
loc_00010030:
        ctx->gpr[3] = ctx->gpr[31] | ctx->gpr[31];
        ctx->gpr[4] = ctx->gpr[30] | ctx->gpr[30];
        ctx->lr = 0x00010038; func_00010100(ctx); DRAIN_TRAMPOLINE(ctx);
        R_00010038: ;
        ctx->gpr[0] = vm_read32(ctx->gpr[1] + 0x70);
        ctx->gpr[29] = ctx->gpr[29] * 31 + ctx->gpr[3] + ctx->gpr[0];
        vm_write32(ctx->gpr[1] + 0x70, (uint32_t)(ctx->gpr[29] >> 7));
        ctx->gpr[30] = ctx->gpr[30] + (int64_t)(1);
        { uint64_t a = (uint64_t)ctx->gpr[30]; uint64_t b = (uint64_t)vm_read32(0x00800000); uint32_t cr_val = (a < b) ? 8 : (a > b) ? 4 : 2; ctx->cr = (ctx->cr & ~(0xFu << 28)) | (cr_val << 28); }
        if (((ctx->cr >> 28) & 8)) goto loc_00010030;
        vm_write64(0x00800010, ctx->gpr[29]);
        ctx->gpr[0] = vm_read64(ctx->gpr[1] + 0xA0);
        ctx->gpr[29] = vm_read64(ctx->gpr[1] + 0x78);
        ctx->gpr[30] = vm_read64(ctx->gpr[1] + 0x80);
        ctx->gpr[31] = vm_read64(ctx->gpr[1] + 0x88);
        ctx->lr = ctx->gpr[0];
        ctx->gpr[1] = ctx->gpr[1] + (int64_t)(0x90);
        return;
}
static void contf_00010180(ppu_context* ctx, uint32_t ra) {
        switch (ra) {
        case 0xF0000008u: goto R_F0000008;
        default: ppu_cont_bad_entry(ctx, 0x00010180u, ra); return;
        }
        R_F0000008: ;
        ctx->gpr[2] = vm_read64(ctx->gpr[1] + 0x28);
        ctx->gpr[3] = ctx->gpr[3] ^ ctx->gpr[31];
        ctx->gpr[0] = vm_read64(ctx->gpr[1] + 0x90);
        ctx->gpr[31] = vm_read64(ctx->gpr[1] + 0x78);
        ctx->lr = ctx->gpr[0];
        ctx->gpr[1] = ctx->gpr[1] + (int64_t)(0x80);
        return;
}
static void contf_00010300(ppu_context* ctx, uint32_t ra) {
        switch (ra) {
        case 0x00010328u: goto R_00010328;
        default: ppu_cont_bad_entry(ctx, 0x00010300u, ra); return;
        }
        R_00010328: ;
        ctx->gpr[0] = vm_read32(ctx->gpr[30] + 0x8);
        ctx->gpr[0] = ctx->gpr[0] + (int64_t)(1);
        vm_write32(ctx->gpr[30] + 0x8, (uint32_t)ctx->gpr[0]);
        ctx->gpr[3] = ctx->gpr[3] + ctx->gpr[31] + ctx->gpr[0];
        ctx->gpr[0] = vm_read64(ctx->gpr[1] + 0xA0);
        ctx->gpr[30] = vm_read64(ctx->gpr[1] + 0x80);
        ctx->gpr[31] = vm_read64(ctx->gpr[1] + 0x88);
        ctx->lr = ctx->gpr[0];
        ctx->gpr[1] = ctx->gpr[1] + (int64_t)(0x90);
        return;
}
static void contf_00011000(ppu_context* ctx, uint32_t ra) {
        switch (ra) {
        case 0x00011028u: goto R_00011028;
        default: ppu_cont_bad_entry(ctx, 0x00011000u, ra); return;
        }
loc_00011020:
        ctx->gpr[3] = ctx->gpr[30] | ctx->gpr[30];
        ctx->lr = 0x00011028; func_00011100(ctx); DRAIN_TRAMPOLINE(ctx);
        R_00011028: ;
        ctx->gpr[31] = (ctx->gpr[31] ^ ctx->gpr[3]) * 0x100000001B3ULL;
        ctx->gpr[30] = ctx->gpr[30] + (int64_t)(1);
        { uint64_t a = (uint64_t)ctx->gpr[30]; uint64_t b = (uint64_t)vm_read32(0x00800000); uint32_t cr_val = (a < b) ? 8 : (a > b) ? 4 : 2; ctx->cr = (ctx->cr & ~(0xFu << 28)) | (cr_val << 28); }
        if (((ctx->cr >> 28) & 8)) goto loc_00011020;
        vm_write64(0x00800018, ctx->gpr[31]);
        ctx->gpr[0] = vm_read64(ctx->gpr[1] + 0x90);
        ctx->gpr[30] = vm_read64(ctx->gpr[1] + 0x70);
        ctx->gpr[31] = vm_read64(ctx->gpr[1] + 0x78);
        ctx->lr = ctx->gpr[0];
        ctx->gpr[1] = ctx->gpr[1] + (int64_t)(0x80);
        return;
}
static void contf_00011100(ppu_context* ctx, uint32_t ra) {
        switch (ra) {
        case 0xF0000010u: goto R_F0000010;
        default: ppu_cont_bad_entry(ctx, 0x00011100u, ra); return;
        }
        R_F0000010: ;
        ctx->gpr[3] = ctx->gpr[3] + ctx->gpr[31];
        ctx->gpr[0] = vm_read64(ctx->gpr[1] + 0x90);
        ctx->gpr[31] = vm_read64(ctx->gpr[1] + 0x78);
        ctx->lr = ctx->gpr[0];
        ctx->gpr[1] = ctx->gpr[1] + (int64_t)(0x80);
        return;
}
static void cont_00010038(ppu_context* ctx) { contf_00010000(ctx, 0x00010038u); }
static void cont_00010328(ppu_context* ctx) { contf_00010300(ctx, 0x00010328u); }
static void cont_00011028(ppu_context* ctx) { contf_00011000(ctx, 0x00011028u); }
static void cont_F0000008(ppu_context* ctx) { contf_00010180(ctx, 0xF0000008u); }
static void cont_F0000010(ppu_context* ctx) { contf_00011100(ctx, 0xF0000010u); }
/* {ra, owner, fn, callee, r1_off, lr_off, call_kind, exit_kind, exit_flags}: the
 * fragment 0x10180's return site exits through its OWNER's 0x80-byte frame. */
static const ppu_cont_entry s_hand_table[] = {
    { 0x00010038u, 0x00010000u, cont_00010038, 0x00010100u, 0x90, 0xA0, PPU_CONT_CALL_BL, PPU_CONT_EXIT_RETURNS, 0, 0 },
    { 0x00010328u, 0x00010300u, cont_00010328, 0x00019000u, 0x90, 0xA0, PPU_CONT_CALL_BL, PPU_CONT_EXIT_RETURNS, 0, 0 },
    { 0x00011028u, 0x00011000u, cont_00011028, 0x00011100u, 0x80, 0x90, PPU_CONT_CALL_BL, PPU_CONT_EXIT_RETURNS, 0, 0 },
    { 0xF0000008u, 0x00010180u, cont_F0000008, 0, 0x80, 0x90, PPU_CONT_CALL_INDIRECT, PPU_CONT_EXIT_RETURNS, 0, 0 },
    { 0xF0000010u, 0x00011100u, cont_F0000010, 0, 0x80, 0x90, PPU_CONT_CALL_SC, PPU_CONT_EXIT_RETURNS, 0, 0 },
};
static const int s_hand_registered = ppu_cont_register(
    s_hand_table, 5, (uint32_t)sizeof(ppu_cont_entry), PPU_CONT_ABI, "test");

static guest_fn lookup_fn(uint32_t a)
{
    switch (a) {
    case 0x10000: return func_00010000; case 0x10300: return func_00010300;
    case 0x11000: return func_00011000;
    }
    return nullptr;
}
static void load_image(void) {}
static const bool HAVE_CODE = false;
#else
/* ===================== the lifted guest ===================== */
#include "guest_image.inc"       /* g_image_base, g_image[] (the PPC words lifted) */
static guest_fn lookup_fn(uint32_t a)
{
    for (uint64_t i = 0; i < function_table_count; i++)
        if ((uint32_t)function_table[i].addr == a) return function_table[i].func;
    return nullptr;
}
static void load_image(void)
{
    for (size_t i = 0; i < sizeof g_image / sizeof g_image[0]; i++)
        wbe(g_image_base + 4 * i, g_image[i], 4);
}
static const bool HAVE_CODE = true;
#endif

extern "C" void ps3_indirect_call(ppu_context* ctx)
{
    guest_fn f = lookup_fn((uint32_t)ctx->ctr);
    if (!f) { fprintf(stderr, "unresolved icall 0x%llX\n", (unsigned long long)ctx->ctr); abort(); }
    f(ctx);
    drain(ctx);
}

/* ---------------- threads, the frame barrier, safepoints ---------------- */
enum { NT = 2 };
struct ParkRec { ppu_context ctx; int kind; uint32_t nid; int valid; };
static ppu_context g_ctx[NT];
static std::mutex g_mx;
static std::condition_variable g_cv;
static int g_arrived = 0;
static uint32_t g_frame = 0;               /* the "kernel object" state */
static std::atomic<int> g_snap_req{0};
static int g_parked = 0;
static ParkRec g_park[NT];
static const char* g_snap_path = nullptr;
static bool g_capture = false;             /* neg tests: keep the parks in memory */
static std::condition_variable g_captured_cv;
static bool g_captured = false;
static PPU_THREAD_LOCAL int t_idx;

static ppu_resume_park park_of(int idx)
{
    ppu_resume_park p;
    memset(&p, 0, sizeof p);
    p.kind = g_park[idx].kind;
    p.nid = g_park[idx].nid;
    p.root_lr = 0;                          /* threads are entered with LR 0 */
    p.stack_lo = idx == 0 ? MAIN_STACK_LO : WORKER_STACK_LO;
    p.stack_hi = idx == 0 ? MAIN_SP + 48 : WORKER_SP + 48;
    return p;
}

static int validate(int idx, const char* when)
{
    static ppu_resume_chain ch;
    ppu_resume_park p = park_of(idx);
    int err = ppu_resume_walk(&g_park[idx].ctx, &p, &ch);
    char buf[1024];
    ppu_resume_format_chain(&ch, buf, sizeof buf);
    printf("[%s] thread %d %s chain (%d frames):%s\n", when, idx,
           g_park[idx].kind == PPU_PARK_SC ? "sc" : "hle", ch.n, buf);
    fflush(stdout);
    return err;
}

static void write_snapshot()
{
    for (int i = 0; i < NT; i++)
        if (validate(i, "save")) { printf("[save] REFUSED\n"); fflush(stdout); _exit(3); }
    FILE* f = fopen(g_snap_path, "wb");
    if (!f) _exit(5);
    fwrite("CONTSNP1", 1, 8, f);
    fwrite(&g_arrived, sizeof g_arrived, 1, f);
    fwrite(&g_frame, sizeof g_frame, 1, f);
    fwrite(g_park, sizeof g_park, 1, f);
    fwrite(vm_base, 1, VM_SIZE, f);
    fclose(f);
    printf("[save] wrote %s at frame %u\n", g_snap_path, g_frame);
    fflush(stdout);
    _exit(0);
}

/* Park this thread at an HLE/syscall ENTRY: record the entry ctx and the call. */
static void park_locked(const ppu_context* entry, int kind, uint32_t nid, std::unique_lock<std::mutex>& lk)
{
    g_park[t_idx].ctx = *entry; g_park[t_idx].kind = kind; g_park[t_idx].nid = nid; g_park[t_idx].valid = 1;
    if (++g_parked == NT) {
        if (!g_capture) write_snapshot();
        g_captured = true;
        g_captured_cv.notify_all();
    }
    for (;;) g_cv.wait(lk);                 /* never released: the process exits */
}
static void safepoint(const ppu_context* ctx, int kind, uint32_t nid)
{
    if (!g_snap_req.load()) return;
    std::unique_lock<std::mutex> lk(g_mx);
    park_locked(ctx, kind, nid, lk);
}
static uint32_t barrier_arrive(const ppu_context* entry, int kind, uint32_t nid)
{
    std::unique_lock<std::mutex> lk(g_mx);
    uint32_t my = g_frame;
    if (++g_arrived == NT) { g_arrived = 0; g_frame++; g_cv.notify_all(); return g_frame; }
    while (g_frame == my) {
        if (g_snap_req.load()) { g_arrived--; park_locked(entry, kind, nid, lk); }  /* cancel -> entry */
        g_cv.wait(lk);
    }
    return g_frame;
}
extern "C" void ps3_hle_call(uint32_t nid, ppu_context* ctx)
{
    if (g_test_entry_hook) g_test_entry_hook(ctx, PPU_PARK_HLE, nid);
    if (g_ppu_resume_probe) g_ppu_resume_probe(ctx, PPU_PARK_HLE, nid);   /* as the scaffold does */
    safepoint(ctx, PPU_PARK_HLE, nid);
    if (nid == NID_BARRIER) {
        ppu_context e = *ctx;
        ctx->gpr[3] = (uint64_t)barrier_arrive(&e, PPU_PARK_HLE, nid) * 1000 + e.gpr[3];
        return;
    }
    abort();
}
extern "C" void lv2_syscall(ppu_context* ctx)
{
    if (g_test_entry_hook) g_test_entry_hook(ctx, PPU_PARK_SC, (uint32_t)ctx->gpr[11]);
    if (g_ppu_resume_probe) g_ppu_resume_probe(ctx, PPU_PARK_SC, (uint32_t)ctx->gpr[11]);
    safepoint(ctx, PPU_PARK_SC, (uint32_t)ctx->gpr[11]);
    if (ctx->gpr[11] == SC_BARRIER) {
        ppu_context e = *ctx;
        ctx->gpr[3] = (uint64_t)barrier_arrive(&e, PPU_PARK_SC, SC_BARRIER) * 1000 + e.gpr[3];
        return;
    }
    abort();
}

/* ---------------- running, resuming ---------------- */
static void fresh_thread(int idx, uint32_t entry, uint32_t sp, uint64_t r3)
{
    t_idx = idx;
    ppu_context* ctx = &g_ctx[idx];
    memset(ctx, 0, sizeof *ctx);
    ctx->gpr[1] = sp; ctx->gpr[3] = r3; ctx->thread_id = (uint64_t)idx + 1; ctx->lr = 0;
    guest_fn f = lookup_fn(entry);
    if (!f) { fprintf(stderr, "entry 0x%08X not lifted\n", entry); abort(); }
    f(ctx);
    drain(ctx);
}
static void resume_thread(int idx)
{
    t_idx = idx;
    ParkRec p = g_park[idx];
    ppu_resume_park pk = park_of(idx);
    ppu_context* ctx = &g_ctx[idx];
    *ctx = p.ctx;
    uint32_t steps = ppu_resume_run(ctx, &pk);
    printf("[resume] thread %d reached its root after %u continuation(s)\n", idx, steps);
    fflush(stdout);
}
static void init_world(void)
{
    memset(vm_base, 0, VM_SIZE);
    load_image();
    vm_write32(ITER_ADDR, ITER);
    vm_write32(OBJ, 0x00100100);           /* obj->vtbl */
    vm_write32(0x00100100, 0x00100200);    /* vtbl[0] -> OPD */
    vm_write32(0x00100200, VTBL_TARGET); vm_write32(0x00100204, 0x00700000);
}
static void start_fresh(std::thread th[NT])
{
    th[0] = std::thread(fresh_thread, 0, MAIN_ENTRY, (uint32_t)MAIN_SP, (uint64_t)OBJ);
    th[1] = std::thread(fresh_thread, 1, WORKER_ENTRY, (uint32_t)WORKER_SP, (uint64_t)0);
}
static void request_snapshot(void)
{
    { std::lock_guard<std::mutex> lk(g_mx); g_parked = 0; memset(g_park, 0, sizeof g_park); g_snap_req = 1; }
    g_cv.notify_all();
}
static int finish(const char* result_path)
{
    char line[200];
    snprintf(line, sizeof line, "frame=%u main=%016llX worker=%016llX counter=%u", g_frame,
             (unsigned long long)vm_read64(MAIN_HASH), (unsigned long long)vm_read64(WORKER_HASH),
             vm_read32(OBJ_COUNTER));
    printf("[done] %s\n", line);
    fflush(stdout);
    if (result_path) { FILE* f = fopen(result_path, "w"); if (f) { fprintf(f, "%s\n", line); fclose(f); } }
    return 0;
}

/* ---------------- negative tests (in process, threads parked) ---------------- */
static int g_fail;
#define CHECK(c) do { if (!(c)) { printf("FAIL line %d: %s\n", __LINE__, #c); g_fail++; } } while (0)

static int walk_ctx(const ppu_context* c, int kind, int idx, ppu_resume_chain* ch)
{
    ppu_resume_park p = park_of(idx);
    p.kind = kind;
    return ppu_resume_walk(c, &p, ch);
}

static void neg_dummy(ppu_context*) { abort(); }

static void neg_tests(void)
{
    static ppu_resume_chain ch;
    ParkRec m = g_park[0], w = g_park[1];
    CHECK(m.valid && w.valid && m.kind == PPU_PARK_HLE && w.kind == PPU_PARK_SC);
    /* Both live chains validate, end at the thread root, main's runs through the
     * bctrl made from the tail fragment, in its owner's frame. */
    CHECK(walk_ctx(&m.ctx, m.kind, 0, &ch) == PPU_RESUME_OK && ch.root == PPU_RESUME_ROOT_LR && ch.n == 3);
    if (ch.n == 3) {
        CHECK(ch.f[1].e->call_kind == PPU_CONT_CALL_INDIRECT && ch.f[1].e->owner == 0x00010180u);
        CHECK(ch.f[1].sp == ch.f[0].sp + 0x90 && ch.f[2].sp == ch.f[1].sp + 0x80);
        if (HAVE_CODE) CHECK(ch.f[1].link == 1);   /* main's bl into 0x10100 made the 0x80 frame */
    }
    CHECK(walk_ctx(&w.ctx, w.kind, 1, &ch) == PPU_RESUME_OK && ch.root == PPU_RESUME_ROOT_LR && ch.n == 2);
    /* No continuation for the return address. */
    ppu_context c = m.ctx; c.lr = 0x00010004;
    CHECK(walk_ctx(&c, PPU_PARK_HLE, 0, &ch) == PPU_RESUME_ERR_NO_CONT && ch.err_ra == 0x00010004u);
    /* ...while the probe's census walk steps over that frame with the ABI back
     * chain and still checks the two above it. */
    { ppu_resume_park p = park_of(0);
      CHECK(walk_impl(&c, &p, &ch, 1) == PPU_RESUME_OK && ch.missing == 1 && ch.n == 3 &&
            !ch.f[0].e && ch.f[1].e && ch.f[2].e && ch.root == PPU_RESUME_ROOT_LR); }
    /* A syscall that recorded no return address (code lifted without sc_ra). */
    c = w.ctx; c.sc_ra = 0;
    CHECK(walk_ctx(&c, PPU_PARK_SC, 1, &ch) == PPU_RESUME_ERR_NO_RA);
    /* r1 misaligned / outside the stack. */
    c = m.ctx; c.gpr[1] += 4;
    CHECK(walk_ctx(&c, PPU_PARK_HLE, 0, &ch) == PPU_RESUME_ERR_SP);
    /* A corrupted back chain: the frame is not the shape the continuation pops. */
    const uint32_t sp0 = (uint32_t)m.ctx.gpr[1];
    const uint64_t bc0 = vm_read64(sp0);
    vm_write64(sp0, bc0 + 0x10);
    CHECK(walk_ctx(&m.ctx, PPU_PARK_HLE, 0, &ch) == PPU_RESUME_ERR_FRAME_SHAPE && ch.err_sp == sp0);
    vm_write64(sp0, bc0);
    /* An exit the lifter could not model is refused. */
    static const ppu_cont_entry unk[] = {
        { 0x00FFFF00u, 0x00FFFE00u, neg_dummy, 0, 0, 0, PPU_CONT_CALL_INDIRECT, PPU_CONT_EXIT_UNKNOWN, 0, 0 } };
    CHECK(ppu_cont_register(unk, 1, (uint32_t)sizeof(ppu_cont_entry), PPU_CONT_ABI, "neg") == 1);
    c = m.ctx; c.lr = 0x00FFFF00;
    CHECK(walk_ctx(&c, PPU_PARK_HLE, 0, &ch) == PPU_RESUME_ERR_EXIT_UNKNOWN);
    /* A table of another ABI is not taken. */
    CHECK(ppu_cont_register(unk, 1, (uint32_t)sizeof(ppu_cont_entry) + 8, PPU_CONT_ABI, "bad") == 0);
    CHECK(ppu_cont_register(unk, 1, (uint32_t)sizeof(ppu_cont_entry), PPU_CONT_ABI + 1, "bad") == 0);
    if (HAVE_CODE) {
        /* The image in memory is not the one lifted: the call at ra-4 differs. */
        const uint32_t ra0 = (uint32_t)m.ctx.lr, ins = vm_read32(ra0 - 4);
        vm_write32(ra0 - 4, 0x60000000u);  /* nop */
        CHECK(walk_ctx(&m.ctx, PPU_PARK_HLE, 0, &ch) == PPU_RESUME_ERR_CALL_MISMATCH);
        vm_write32(ra0 - 4, ins);
        /* A STALE saved LR (what a lift without the bctrl LR store leaves): the
         * slot names the return site of the last `bl` (into the leaf 0x10200),
         * whose frame is the right size -- only the link check catches it. */
        const ppu_cont_entry* stale = nullptr;
        for (int k = 0; k < s_nimg && !stale; k++)
            for (uint32_t i = 0; i < s_img[k].n; i++)
                if (s_img[k].t[i].call_kind == PPU_CONT_CALL_BL && s_img[k].t[i].callee == 0x00010200u &&
                    s_img[k].t[i].owner == 0x00010100u)
                    stale = &s_img[k].t[i];
        CHECK(stale != nullptr);
        if (stale) {
            const uint32_t slot = sp0 + 0x90 + 0x10;      /* func_00010300's LR save slot */
            const uint64_t saved = vm_read64(slot);
            vm_write64(slot, stale->ra);
            CHECK(walk_ctx(&m.ctx, PPU_PARK_HLE, 0, &ch) == PPU_RESUME_ERR_LINK);
            vm_write64(slot, saved);
        }
    }
    CHECK(walk_ctx(&m.ctx, PPU_PARK_HLE, 0, &ch) == PPU_RESUME_OK);   /* all restored */
}

/* ---------------- the orchestrator ---------------- */
static std::string g_self;

static int spawn(const std::vector<std::string>& args)
{
#ifdef _WIN32
    std::vector<std::string> q;
    for (const auto& a : args) q.push_back(a.find(' ') == std::string::npos ? a : "\"" + a + "\"");
    std::vector<const char*> av;
    std::string exe = "\"" + g_self + "\"";
    av.push_back(exe.c_str());
    for (const auto& a : q) av.push_back(a.c_str());
    av.push_back(nullptr);
    fflush(stdout);
    return (int)_spawnv(_P_WAIT, g_self.c_str(), av.data());
#else
    fflush(stdout);
    pid_t pid = fork();
    if (pid == 0) {
        std::vector<char*> av;
        av.push_back((char*)g_self.c_str());
        for (const auto& a : args) av.push_back((char*)a.c_str());
        av.push_back(nullptr);
        execv(g_self.c_str(), av.data());
        _exit(127);
    }
    int st = 0;
    waitpid(pid, &st, 0);
    return WIFEXITED(st) ? WEXITSTATUS(st) : 128;
#endif
}
static std::string slurp(const std::string& p)
{
    FILE* f = fopen(p.c_str(), "rb");
    if (!f) return "";
    char b[256] = {0};
    size_t n = fread(b, 1, sizeof b - 1, f);
    fclose(f);
    std::string s(b, n);
    while (!s.empty() && (s.back() == '\n' || s.back() == '\r')) s.pop_back();
    return s;
}
static void set_env(const char* k, const char* v)
{
#ifdef _WIN32
    _putenv_s(k, v ? v : "");
#else
    if (v) setenv(k, v, 1); else unsetenv(k);
#endif
}

#ifndef CONT_TEST_NO_MAIN    /* test_ss_selfresume.cpp brings its own */
static int orchestrate(const std::string& dir)
{
    auto P = [&](const char* n) { return dir + "/" + n; };
    auto t0 = std::chrono::steady_clock::now();
    CHECK(spawn({"run", P("ref.txt")}) == 0);
    const double ms = (double)std::chrono::duration_cast<std::chrono::milliseconds>(
                          std::chrono::steady_clock::now() - t0).count();
    const std::string ref = slurp(P("ref.txt"));
    char want[200];
    snprintf(want, sizeof want, "frame=%u main=%016llX worker=%016llX counter=%u", (unsigned)ITER,
             (unsigned long long)REF_MAIN, (unsigned long long)REF_WORKER, (unsigned)ITER);
    printf("[test] reference run %.0f ms: %s\n", ms, ref.c_str());
    CHECK(ref == want);                                  /* the study's numbers */
    /* Five snapshot times across the run, each loaded in a fresh process. */
    int saved = 0;
    const double frac[] = { 0.03, 0.1, 0.2, 0.35, 0.5 };
    for (double fr : frac) {
        char t[32], s[64], r[64];
        snprintf(t, sizeof t, "%d", (int)(ms * fr) > 0 ? (int)(ms * fr) : 1);
        snprintf(s, sizeof s, "s%d.bin", (int)(fr * 100));
        snprintf(r, sizeof r, "s%d.txt", (int)(fr * 100));
        remove(P(s).c_str());
        int rc = spawn({"save", t, P(s)});
        if (rc == 4) { printf("[test] save at %s ms: run finished first (skipped)\n", t); continue; }
        CHECK(rc == 0);
        if (rc) continue;
        saved++;
        CHECK(spawn({"load", P(s), P(r)}) == 0);
        const std::string got = slurp(P(r));
        printf("[test] snapshot at %s ms -> %s\n", t, got.c_str());
        CHECK(got == ref);
    }
    CHECK(saved >= 3);
    /* Three generations: save, load + save, load + save, load. */
    char t1[32], t2[32];
    snprintf(t1, sizeof t1, "%d", (int)(ms * 0.2) > 0 ? (int)(ms * 0.2) : 1);
    snprintf(t2, sizeof t2, "%d", (int)(ms * 0.05) > 0 ? (int)(ms * 0.05) : 1);
    int rc = spawn({"save", t1, P("c0.bin")});
    CHECK(rc == 0);
    if (!rc) {
        CHECK(spawn({"load", P("c0.bin"), P("c0.txt"), t2, P("c1.bin")}) == 0);
        CHECK(spawn({"load", P("c1.bin"), P("c1.txt"), t2, P("c2.bin")}) == 0);
        CHECK(spawn({"load", P("c2.bin"), P("c2.txt")}) == 0);
        const std::string got = slurp(P("c2.txt"));
        printf("[test] three generations -> %s\n", got.c_str());
        CHECK(got == ref);
    }
    /* Negative tests, in a child (its parked threads never come back). */
    CHECK(spawn({"neg"}) == 0);
    /* The PPU_RESUME_CHECK_EVERY probe: every chain of a full run validates. */
    set_env("PPU_RESUME_CHECK_EVERY", "1");
    CHECK(spawn({"probe", P("probe.txt")}) == 0);
    set_env("PPU_RESUME_CHECK_EVERY", nullptr);
    CHECK(slurp(P("probe.txt")) == ref);
    printf("%s: continuation resume (%d failure%s)\n", g_fail ? "FAIL" : "PASS", g_fail,
           g_fail == 1 ? "" : "s");
    return g_fail ? 1 : 0;
}

int main(int argc, char** argv)
{
    g_self = argv[0];
    vm_base = (uint8_t*)calloc(1, VM_SIZE);
    const std::string mode = argc > 1 ? argv[1] : "all";
    std::thread th[NT];
    if (mode == "all" || (mode != "run" && mode != "save" && mode != "load" && mode != "neg" &&
                          mode != "probe")) {
        const std::string dir = argc > 2 ? argv[2] : (mode == "all" ? "." : mode);
        return orchestrate(dir);
    }
    if (mode == "neg") {
        init_world();
        g_capture = true;
        start_fresh(th);
        std::this_thread::sleep_for(std::chrono::milliseconds(10));
        request_snapshot();
        { std::unique_lock<std::mutex> lk(g_mx); g_captured_cv.wait(lk, [] { return g_captured; }); }
        neg_tests();
        printf("[neg] %s (%d failure%s)\n", g_fail ? "FAIL" : "pass", g_fail, g_fail == 1 ? "" : "s");
        fflush(stdout);
        _exit(g_fail ? 1 : 0);
    }
    if (mode == "run" || mode == "probe") {
        init_world();
        start_fresh(th);
        for (auto& t : th) t.join();
        if (mode == "probe") {
            const uint64_t bad = s_n_samples.load() - s_n_ok.load();
            printf("[probe] samples=%llu ok=%llu refused=%llu\n", (unsigned long long)s_n_samples.load(),
                   (unsigned long long)s_n_ok.load(), (unsigned long long)bad);
            if (!s_n_samples.load() || bad) { finish(nullptr); return 1; }
        }
        return finish(argc > 2 ? argv[2] : nullptr);
    }
    if (mode == "save") {
        if (argc < 4) return 2;
        g_snap_path = argv[3];
        init_world();
        start_fresh(th);
        std::this_thread::sleep_for(std::chrono::milliseconds(atoi(argv[2])));
        request_snapshot();
        for (auto& t : th) t.join();      /* only if the run finished before every thread parked */
        return 4;
    }
    /* load <snap> <result> [<ms> <snap2>] */
    if (argc < 4) return 2;
    FILE* f = fopen(argv[2], "rb");
    char mg[8];
    if (!f || fread(mg, 1, 8, f) != 8 || memcmp(mg, "CONTSNP1", 8)) { printf("bad snapshot\n"); return 1; }
    if (fread(&g_arrived, sizeof g_arrived, 1, f) != 1 || fread(&g_frame, sizeof g_frame, 1, f) != 1 ||
        fread(g_park, sizeof g_park, 1, f) != 1 || fread(vm_base, 1, VM_SIZE, f) != VM_SIZE) {
        printf("short snapshot\n"); return 1; }
    fclose(f);
    printf("[load] frame=%u arrived=%d\n", g_frame, g_arrived);
    for (int i = 0; i < NT; i++)
        if (validate(i, "load")) { printf("[load] REFUSED\n"); return 3; }
    if (argc >= 6) g_snap_path = argv[5];
    for (int i = 0; i < NT; i++) th[i] = std::thread(resume_thread, i);
    if (argc >= 6) {
        std::this_thread::sleep_for(std::chrono::milliseconds(atoi(argv[4])));
        request_snapshot();
    }
    for (auto& t : th) t.join();
    if (argc >= 6) return 4;              /* finished before the second snapshot */
    return finish(argv[3]);
}
#endif /* CONT_TEST_NO_MAIN */
