/*
 * A lifted call into code that has no lift returns to its lifted caller once.
 *
 * SPU_INTERP_UNLIFTED=1 lets spu_indirect_branch's unlifted-branch guard run
 * code that has no lifted function -- a module the title loads at runtime, or
 * a block of a lifted function that the lift never learned was a branch
 * target (a jump-table case: inFamous 2's JobChain job 0x008A0900 reaches
 * +0xED4 / +0xEE0 / +0xF64 / +0x1050 only through `bi $r2` off a four-entry
 * PC-relative table, and none of them is a lifted entry). The interpreter
 * runs until it reaches lifted code or `ctx->drain_ret_pc`, the return
 * address of the innermost lifted frame still live on the host stack.
 *
 * That stop is what keeps the caller's continuation from running twice. The
 * caller's code after the call is in local store as well as lifted; if the
 * interpreter does not stop at the call's return address it runs on through
 * that continuation, and the caller's host frame -- still waiting in its
 * call bracket -- runs it again when the bracket's drain comes back to the
 * return address (job-chain bookkeeping twice per job: list appends, DMA
 * puts, atomic updates). So each scenario below counts every piece of guest
 * code in local store as it runs, interpreted or lifted, and checks:
 *
 *   A  a lifted `bisl` into an unlifted function, in a loop (the JobChain
 *      policy module's job-call shape): every piece runs once per pass;
 *   B  the same call two lifted frames below a policy-module bracket: the
 *      interpreter must stop at the INNER call's link, not at the bracket's
 *      return, and both lifted callers resume in their own frames;
 *   C  a lifted callee's computed `bi` into an unlifted block of its own
 *      function, which then rejoins a lifted block that returns (the
 *      jump-table shape above);
 *   D  an unlifted callee that itself calls a lifted helper (the interpreter's
 *      host-call bracket) before returning.
 *
 * Every lifted function here is written out as the lifter's lowering of the
 * guest code next to it (spu_lifter.py: brsl / bisl brackets, SPU_RET,
 * computed `bi`, `stop`). `bisl` stores the call's return address in
 * ctx->drain_ret_pc before dispatching, as spu_lifter.py lowers it.
 *
 * Negative control (A, second copy): the same program with the `bisl`
 * lowered WITHOUT that store -- what spu_lifter.py emitted for lifts made
 * without --regions. drain_ret_pc then names no live frame (0 here: nothing
 * has drained yet), the interpreter runs the caller's continuation, and the
 * caller's frame runs it again: the continuation counter reads 3 for 2
 * passes. The check asserts that, so a runtime change that makes the guard
 * stop correctly on its own shows up here (update the expectation then); it
 * is also what shows the counters can see a double execution at all. (In the
 * guard's old no-stop mode, SPU_INTERP_UNLIFTED_NOSTOP=1, which main() clears,
 * A, B and D fail: the interpreter runs every caller's continuation itself.)
 *
 * No game code: every program below is assembled here from a dozen opcodes.
 *
 * Build (Windows, clang-cl; from the toolkit root, the runtime's own flags):
 *   clang-cl /O2 /std:c17 -MD -msse4.1 -fno-strict-aliasing -ffp-contract=off \
 *       -I include -I runtime/spu -I runtime/platform \
 *       runtime/spu/tests/test_spu_interp_unlifted_call.c \
 *       runtime/spu/spu_channels.c runtime/spu/spu_drain.c runtime/spu/spu_interp.c \
 *       runtime/spu/spu_coherency.c runtime/spu/spu_lockstep.c \
 *       runtime/spu/spu_workload.c runtime/spu/spurs_policy.c runtime/spu/spurs_job.c \
 *       runtime/spu/spu_tsp_weak.c runtime/spu/spu_vm_pagemap.c \
 *       runtime/spu/spurs_policy_blob_weak.c runtime/platform/win32_compat.c \
 *       /Fe:test_spu_interp_unlifted_call.exe
 *
 * Exit code: 0 if all passed, 1 if any failed. Final line prints a summary.
 */

#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "spu_context.h"
#include "spu_helpers.h"

typedef void (*test_spu_fn)(spu_context*);
void spu_begin_image(int image_id);
void spu_register_function(uint32_t addr, test_spu_fn fn);
int  spu_run_with_halt(void (*entry)(spu_context*), spu_context* ctx);
void spu_stop(spu_context* ctx);

/* Guest memory: nothing here issues a DMA. */
uint8_t* vm_base = NULL;
uint32_t ppu_vm_size = 0;

#define TEST_IMG 61   /* the image every lifted function below registers under */

/* ---------------------------------------------------------------------------
 * Harness
 * -----------------------------------------------------------------------*/
static int g_pass, g_fail;
static void check(int ok, const char* what)
{
    if (ok) { g_pass++; return; }
    g_fail++;
    printf("  FAIL: %s\n", what);
}

/* A guest counter: the preferred word of its quadword. */
static uint32_t cnt(const spu_context* c, uint32_t a) { return spu_ls_read32(c, a); }

/* ---------------------------------------------------------------------------
 * A dozen SPU opcodes, assembled straight into local store
 * -----------------------------------------------------------------------*/
static spu_context* T;   /* the context being assembled into */
static uint32_t at;      /* LS address of the next instruction */

static uint32_t ri10(uint32_t op8, unsigned rt, unsigned ra, int i10)
{ return op8 << 24 | ((uint32_t)i10 & 0x3FFu) << 14 | (ra & 0x7Fu) << 7 | (rt & 0x7Fu); }
static uint32_t ri16(uint32_t op9, unsigned rt, uint32_t i16)
{ return op9 << 23 | (i16 & 0xFFFFu) << 7 | (rt & 0x7Fu); }
static uint32_t ri18(uint32_t op7, unsigned rt, uint32_t i18)
{ return op7 << 25 | (i18 & 0x3FFFFu) << 7 | (rt & 0x7Fu); }
static uint32_t rr(uint32_t op11, unsigned rt, unsigned ra, unsigned rb)
{ return op11 << 21 | (rb & 0x7Fu) << 14 | (ra & 0x7Fu) << 7 | (rt & 0x7Fu); }

static void org(uint32_t a)  { at = a; }
static void emit(uint32_t w) { spu_ls_write32(T, at, w); at += 4; }
static uint32_t rel(uint32_t target) { return (uint32_t)((int32_t)(target - at) >> 2); }

static void lqa(unsigned rt, uint32_t a)            { emit(ri16(0x061, rt, a >> 2)); }
static void stqa(unsigned rt, uint32_t a)           { emit(ri16(0x041, rt, a >> 2)); }
static void ai(unsigned rt, unsigned ra, int i)     { emit(ri10(0x1C, rt, ra, i)); }
static void ori(unsigned rt, unsigned ra, int i)    { emit(ri10(0x04, rt, ra, i)); }
static void clgti(unsigned rt, unsigned ra, int i)  { emit(ri10(0x5C, rt, ra, i)); }
static void ila(unsigned rt, uint32_t v)            { emit(ri18(0x21, rt, v)); }
static void bi(unsigned ra)                         { emit(rr(0x1A8, 0, ra, 0)); }
static void bisl(unsigned rt, unsigned ra)          { emit(rr(0x1A9, rt, ra, 0)); }
static void br(uint32_t t)                          { emit(ri16(0x064, 0, rel(t))); }
static void brsl(unsigned rt, uint32_t t)           { emit(ri16(0x066, rt, rel(t))); }
static void brz(unsigned rt, uint32_t t)            { emit(ri16(0x040, rt, rel(t))); }
static void stop(uint32_t code)                     { emit(code & 0x3FFFu); }
/* counter++ through register r: lqa / ai 1 / stqa */
static void inc(unsigned r, uint32_t c)             { lqa(r, c); ai(r, r, 1); stqa(r, c); }

/* ---------------------------------------------------------------------------
 * The lifter's lowering of the same instructions
 * -----------------------------------------------------------------------*/
static void l_inc(spu_context* c, unsigned r, uint32_t a)
{
    c->gpr[r] = spu_ls_read128(c, a);
    c->gpr[r] = spu_ai(c->gpr[r], 1);
    spu_ls_write128(c, a, c->gpr[r]);
}

/* bisl rt, ra -- an indirect call. `publish` = the --regions lowering, which
 * stores the return address in drain_ret_pc before the dispatch. */
#define L_BISL(c, link_rt, tgt_rt, link, publish) do {                          \
        (c)->gpr[link_rt] = spu_link(link);                                     \
        { int32_t _si = (int32_t)(c)->image_id;                                 \
          (c)->pc = (c)->gpr[tgt_rt]._u32[0]; (c)->host_depth++;                \
          if (publish) (c)->drain_ret_pc = (link);                              \
          spu_indirect_branch(c); spu_drain_call((c), (link));                  \
          (c)->host_depth--; spu_img_restore((c), _si); }                       \
    } while (0)

/* brsl rt, f -- a direct call into a lifted function */
#define L_BRSL(c, link_rt, f, link) do {                                        \
        (c)->gpr[link_rt] = spu_link(link);                                     \
        { int32_t _si = (int32_t)(c)->image_id; (c)->host_depth++;              \
          f(c); spu_drain_call((c), (link));                                    \
          (c)->host_depth--; spu_img_restore((c), _si); }                       \
    } while (0)

#define L_STOP(c, code) do {                                                    \
        (c)->stop_code = (code); (c)->status = SPU_STATUS_STOPPED_BY_STOP;      \
        spu_stop(c); return;                                                    \
    } while (0)

static spu_context* new_ctx(void)
{
    spu_context* c = (spu_context*)calloc(1, sizeof *c);
    if (!c) { printf("out of memory\n"); exit(2); }
    spu_context_init(c, 0);
    c->image_id = TEST_IMG;
    c->status = SPU_STATUS_RUNNING;
    T = c;
    return c;
}

/* ---------------------------------------------------------------------------
 * A: lifted bisl into an unlifted function, twice round a loop
 *
 *   base+0x00  loop: counter ITER++          (r20)
 *   base+0x0C        ila  r3, base+0x100
 *   base+0x10        bisl r0, r3             link base+0x14
 *   base+0x14        counter CONT++          (r21)
 *   base+0x20        clgti r22, r21, 1
 *   base+0x24        brz  r22, loop
 *   base+0x28        stop 0x123
 *   base+0x100 X:    counter X++ (r30) ; bi r0      -- not lifted
 *
 * Copy 0 lowers the bisl as --regions does; copy 1 is the negative control.
 * -----------------------------------------------------------------------*/
static const uint32_t A_BASE[2] = { 0x20000, 0x24000 };
static const uint32_t A_ITER[2] = { 0x30000, 0x30040 };
static const uint32_t A_CONT[2] = { 0x30010, 0x30050 };
static const uint32_t A_X[2]    = { 0x30020, 0x30060 };
static int a_lifted_cont[2];

static void a_asm(int v)
{
    const uint32_t b = A_BASE[v];
    org(b);
    inc(20, A_ITER[v]);
    ila(3, b + 0x100);
    bisl(0, 3);
    inc(21, A_CONT[v]);
    clgti(22, 21, 1);
    brz(22, b);
    stop(0x123);
    org(b + 0x100);
    inc(30, A_X[v]);
    bi(0);
}

static void a_body(spu_context* c, int v)
{
    const uint32_t b = A_BASE[v];
loop:
    l_inc(c, 20, A_ITER[v]);
    c->gpr[3] = spu_splat_u32(b + 0x100);
    L_BISL(c, 0, 3, b + 0x14, v == 0);
    l_inc(c, 21, A_CONT[v]); a_lifted_cont[v]++;
    c->gpr[22] = spu_clgti(c->gpr[21], 1);
    if (c->gpr[22]._u32[0] == 0) { c->pc = b; goto loop; }
    L_STOP(c, 0x123);
}
static void a_P0(spu_context* c) { a_body(c, 0); }
static void a_P1(spu_context* c) { a_body(c, 1); }

static void test_loop_call(void)
{
    for (int v = 0; v < 2; v++) {
        spu_context* c = new_ctx();
        a_asm(v);
        spu_run_with_halt(v ? a_P1 : a_P0, c);
        if (v == 0) {
            check(c->status == SPU_STATUS_STOPPED_BY_STOP && c->stop_code == 0x123,
                  "A: the looped call runs to its stop");
            check(cnt(c, A_ITER[0]) == 2 && cnt(c, A_X[0]) == 2,
                  "A: the unlifted callee runs once per pass");
            check(cnt(c, A_CONT[0]) == 2,
                  "A: the caller's continuation runs once per pass (no double execution)");
            check(a_lifted_cont[0] == 2,
                  "A: the interpreter stops at the link -- the continuation runs lifted, in the caller's frame");
        } else {
            printf("  negative control (bisl lowered without drain_ret_pc): CONT=%u X=%u lifted=%d\n",
                   cnt(c, A_CONT[1]), cnt(c, A_X[1]), a_lifted_cont[1]);
            check(cnt(c, A_CONT[1]) == 3 && a_lifted_cont[1] == 2,
                  "A negative control: without its return address the interpreter runs the "
                  "continuation and the caller's frame runs it again (3 for 2 passes)");
        }
        free(c);
    }
}

/* ---------------------------------------------------------------------------
 * B: the call two lifted frames below a policy-module bracket
 *
 *   0x21000 PM:  ila r3, J ; bisl r0, r3 (link R = 0x21008)
 *   0x21008      counter PM++ (r20) ; stop 0x124
 *   0x21100 J:   ori r81, r0, 0 ; brsl r0, F (link 0x21108)
 *   0x21108      counter J++ (r21) ; ori r0, r81, 0 ; bi r0
 *   0x21200 F:   ori r80, r0, 0 ; ila r3, X ; bisl r0, r3 (link 0x2120C)
 *   0x2120C      counter F++ (r22) ; ori r0, r80, 0 ; bi r0
 *   0x21300 X:   counter X++ (r30) ; bi r0          -- not lifted
 * -----------------------------------------------------------------------*/
enum { B_PM = 0x21000, B_J = 0x21100, B_F = 0x21200, B_X = 0x21300,
       BC_PM = 0x30100, BC_J = 0x30110, BC_F = 0x30120, BC_X = 0x30130 };
static int b_lifted[3];

static void b_asm(void)
{
    org(B_PM); ila(3, B_J); bisl(0, 3); inc(20, BC_PM); stop(0x124);
    org(B_J);  ori(81, 0, 0); brsl(0, B_F); inc(21, BC_J); ori(0, 81, 0); bi(0);
    org(B_F);  ori(80, 0, 0); ila(3, B_X); bisl(0, 3); inc(22, BC_F); ori(0, 80, 0); bi(0);
    org(B_X);  inc(30, BC_X); bi(0);
}
static void b_F(spu_context* c)
{
    c->gpr[80] = spu_ori(c->gpr[0], 0);
    c->gpr[3] = spu_splat_u32(B_X);
    L_BISL(c, 0, 3, B_F + 0xC, 1);
    l_inc(c, 22, BC_F); b_lifted[2]++;
    c->gpr[0] = spu_ori(c->gpr[80], 0);
    SPU_RET(c);
}
static void b_J(spu_context* c)
{
    c->gpr[81] = spu_ori(c->gpr[0], 0);
    L_BRSL(c, 0, b_F, B_J + 8);
    l_inc(c, 21, BC_J); b_lifted[1]++;
    c->gpr[0] = spu_ori(c->gpr[81], 0);
    SPU_RET(c);
}
static void b_PM(spu_context* c)
{
    c->gpr[3] = spu_splat_u32(B_J);
    L_BISL(c, 0, 3, B_PM + 8, 1);
    l_inc(c, 20, BC_PM); b_lifted[0]++;
    L_STOP(c, 0x124);
}

static void test_nested_call(void)
{
    spu_context* c = new_ctx();
    b_asm();
    spu_run_with_halt(b_PM, c);
    check(c->status == SPU_STATUS_STOPPED_BY_STOP && c->stop_code == 0x124,
          "B: the policy bracket runs to its stop");
    check(cnt(c, BC_X) == 1 && cnt(c, BC_F) == 1 && cnt(c, BC_J) == 1 && cnt(c, BC_PM) == 1,
          "B: every piece of guest code runs exactly once");
    check(b_lifted[2] == 1 && b_lifted[1] == 1 && b_lifted[0] == 1,
          "B: the interpreter stops at the inner call's link, not the bracket's -- "
          "both lifted callers resume in their own frames");
    check(c->host_depth == 0, "B: every call bracket unwound");
    free(c);
}

/* ---------------------------------------------------------------------------
 * C: a lifted callee's computed branch into an unlifted block of its own
 *    function (the jump-table shape), which rejoins a lifted block
 *
 *   0x22000 C:  brsl r0, G (link 0x22004)
 *   0x22004     counter C++ (r20) ; stop 0x125
 *   0x22100 G:  ila r2, 0x22140 ; bi r2   (stands in for the table load)
 *   0x22140 B:  counter B++ (r30) ; br K           -- not lifted
 *   0x22180 K:  counter K++ (r31) ; bi r0          -- a lifted block of G
 * -----------------------------------------------------------------------*/
enum { C_C = 0x22000, C_G = 0x22100, C_B = 0x22140, C_K = 0x22180,
       CC_C = 0x30200, CC_B = 0x30210, CC_K = 0x30220 };
static int c_lifted[2];

static void c_asm(void)
{
    org(C_C); brsl(0, C_G); inc(20, CC_C); stop(0x125);
    org(C_G); ila(2, C_B); bi(2);
    org(C_B); inc(30, CC_B); br(C_K);
    org(C_K); inc(31, CC_K); bi(0);
}
static void c_G(spu_context* c)
{
    c->gpr[2] = spu_splat_u32(C_B);
    c->pc = c->gpr[2]._u32[0]; g_spu_trampoline_fn = spu_indirect_branch;
}
static void c_K(spu_context* c) { l_inc(c, 31, CC_K); c_lifted[1]++; SPU_RET(c); }
static void c_C(spu_context* c)
{
    L_BRSL(c, 0, c_G, C_C + 4);
    l_inc(c, 20, CC_C); c_lifted[0]++;
    L_STOP(c, 0x125);
}

static void test_jump_table_block(void)
{
    spu_context* c = new_ctx();
    c_asm();
    spu_run_with_halt(c_C, c);
    check(c->status == SPU_STATUS_STOPPED_BY_STOP && c->stop_code == 0x125,
          "C: the caller runs to its stop");
    check(cnt(c, CC_B) == 1 && cnt(c, CC_K) == 1 && cnt(c, CC_C) == 1,
          "C: the unlifted block, the lifted block it rejoins and the caller's continuation run once each");
    check(c_lifted[1] == 1 && c_lifted[0] == 1,
          "C: the interpreter hands the rejoin to the lifted block and the caller resumes lifted");
    free(c);
}

/* ---------------------------------------------------------------------------
 * D: an unlifted callee that calls a lifted helper
 *
 *   0x23000 D:  ila r3, X ; bisl r0, r3 (link 0x23008)
 *   0x23008     counter D++ (r20) ; stop 0x126
 *   0x23100 X:  ori r79, r0, 0 ; brsl r0, H (link 0x23108)
 *   0x23108     counter X++ (r30) ; ori r0, r79, 0 ; bi r0   -- not lifted
 *   0x23200 H:  counter H++ (r31) ; bi r0
 * -----------------------------------------------------------------------*/
enum { D_D = 0x23000, D_X = 0x23100, D_H = 0x23200,
       DC_D = 0x30300, DC_X = 0x30310, DC_H = 0x30320 };
static int d_lifted[2];

static void d_asm(void)
{
    org(D_D); ila(3, D_X); bisl(0, 3); inc(20, DC_D); stop(0x126);
    org(D_X); ori(79, 0, 0); brsl(0, D_H); inc(30, DC_X); ori(0, 79, 0); bi(0);
    org(D_H); inc(31, DC_H); bi(0);
}
static void d_H(spu_context* c) { l_inc(c, 31, DC_H); d_lifted[1]++; SPU_RET(c); }
static void d_D(spu_context* c)
{
    c->gpr[3] = spu_splat_u32(D_X);
    L_BISL(c, 0, 3, D_D + 8, 1);
    l_inc(c, 20, DC_D); d_lifted[0]++;
    L_STOP(c, 0x126);
}

static void test_callee_calls_lifted(void)
{
    spu_context* c = new_ctx();
    d_asm();
    spu_run_with_halt(d_D, c);
    check(c->status == SPU_STATUS_STOPPED_BY_STOP && c->stop_code == 0x126,
          "D: the caller runs to its stop");
    check(cnt(c, DC_H) == 1 && cnt(c, DC_X) == 1 && cnt(c, DC_D) == 1,
          "D: helper, unlifted callee and caller's continuation run once each");
    check(d_lifted[1] == 1 && d_lifted[0] == 1,
          "D: the helper runs lifted and the caller resumes lifted");
    free(c);
}

int main(void)
{
    printf("SPU interpreter fallback: lifted call into unlifted code\n");
#ifdef _WIN32
    _putenv("SPU_INTERP_UNLIFTED=1");
    _putenv("SPU_INTERP_UNLIFTED_NOSTOP=");
#else
    setenv("SPU_INTERP_UNLIFTED", "1", 1);
    unsetenv("SPU_INTERP_UNLIFTED_NOSTOP");
#endif
    spu_begin_image(TEST_IMG);
    spu_register_function(A_BASE[0], a_P0);
    spu_register_function(A_BASE[1], a_P1);
    spu_register_function(B_PM, b_PM);
    spu_register_function(B_J, b_J);
    spu_register_function(B_F, b_F);
    spu_register_function(C_C, c_C);
    spu_register_function(C_G, c_G);
    spu_register_function(C_K, c_K);
    spu_register_function(D_D, d_D);
    spu_register_function(D_H, d_H);
    spu_begin_image(0);

    test_loop_call();
    test_nested_call();
    test_jump_table_block();
    test_callee_calls_lifted();

    printf("%d passed, %d failed\n", g_pass, g_fail);
    return g_fail ? 1 : 0;
}

/* ---------------------------------------------------------------------------
 * The rest of the program the runtime files reach for. None is reached here.
 * -----------------------------------------------------------------------*/
static void unexpected(const char* f) { fprintf(stderr, "unexpected call: %s\n", f); exit(3); }
uint32_t g_barrier_sync_watch = 0;
uint32_t g_spu_image_ls_start = 0, g_spu_image_span = 0, g_spu_image_src_ea = 0;
uint32_t g_ydkj_real_spurs_ea = 0, g_ydkj_real_taskid = 0, g_ydkj_real_taskset_ea = 0;
uint32_t lv2_spu_bound_queue(const void* s, uint32_t n) { (void)s; (void)n; unexpected("lv2_spu_bound_queue"); return 0; }
int sys_event_queue_receive_for_spu(uint32_t q, int b, void* o) { (void)q; (void)b; (void)o; unexpected("sys_event_queue_receive_for_spu"); return 0; }
uint64_t ps3_guest_dilate_ns(uint64_t a, uint64_t b) { return b - a; }
unsigned long long ps3_ms_now(void) { return 0; }
void spurs_ef_set_from_spu(void) { unexpected("spurs_ef_set_from_spu"); }
void spurs_pm_build_context(void) { unexpected("spurs_pm_build_context"); }
void ydkj_wake_all_event_flags(void) { unexpected("ydkj_wake_all_event_flags"); }
/* ppu_memory.h's store hooks (spu_workload.c's guest stores) */
int g_resv_store_active = 0;
void ppu_resv_break_store(uint64_t ea) { (void)ea; }
uint32_t g_ww_lo = 0, g_ww_hi = 0;
void ps3_ww_report_inline(uint32_t addr, uint64_t val, int width) { (void)addr; (void)val; (void)width; }
