/* SPU_DRAIN trampoline model -- runtime state + stub hooks (faithful-adopt).
 *
 * Milestone 1 lands the execution-model plumbing; the per-transfer hooks
 * (lockstep gate, flight recorder, SPURS task-launch) are inert stubs here and
 * gain real bodies in their own milestones. Keeping them as real out-of-line
 * functions (not macros) means the SPU_DRAIN/SPU_RET call sites are already in
 * place -- later milestones only replace the bodies. */
#include "spu_context.h"
#include <setjmp.h>
#include "spu_sandbox.h"   /* SPU_JOB_VERIFY hooks */
#include "../savestate/ss_core.h"   /* save-state SPU park at drain hops */
#include <stdio.h>
#include <stdlib.h>

/* See spu_context.h `irq_frame`. */
typedef struct spu_irq_frame {
    jmp_buf               env;
    struct spu_irq_frame* prev;
    uint32_t              depth;
    int                   image_id;
} spu_irq_frame;

/* Pending cross-function transfer target for this host thread's SPU context. */
SPU_THREAD_LOCAL void (*g_spu_trampoline_fn)(spu_context*) = 0;
SPU_THREAD_LOCAL int g_spu_lookup_gated;
SPU_THREAD_LOCAL int g_spu_interp_irq_break;

/* SPU_NO_GOTO for code lifted with --regions (see the generated header):
 *   1 = every backward edge hops through the trampoline again;
 *   2 = every edge that was a hop in the per-block lift hops -- the exact
 *       legacy transfer sequence, without a relift (A/B comparisons).
 * Lockstep needs 1 (a goto spin loop never reaches yz_lockstep_tick), and the
 * per-hop dispatch hacks need 2. Diagnostics are NOT forced: changing the
 * execution model under a probe would hide what it measures. */
int g_spu_no_goto = 0;
__attribute__((constructor)) static void spu_no_goto_init(void)
{
    const char* e = getenv("SPU_NO_GOTO");
    int v = (e && *e && *e != '0') ? (atoi(e) >= 2 ? 2 : 1) : 0;
    if (!(e && *e)) {
        const char* l = getenv("SPU_LOCKSTEP");
        if (l && *l && *l != '0') v = 1;
        if (getenv("SPU_TAILRET") || getenv("SPU_JOBDRAIN")) v = 2;
    }
    g_spu_no_goto = v;
    if (v) fprintf(stderr, "[spu] region gotos reduced: g_spu_no_goto=%d\n", v);
}

/* Speculative windows of register-cached lifted code (spu_helpers.h,
 * spu_lifter.py _rc_windows): the failed fast attempts one invocation of a
 * lifted function may make before its windows run their exact statements
 * only. SPU_WINDOWS=0 turns the fast copies off at run time, SPU_WINDOWS=<n>
 * sets n. That is a correctness switch, not a speed baseline: with the fast
 * copies compiled in but not taken, the exact statements can run slower than
 * in a build without windows (+11% on jobmod_d0d15ec83992's 0xDA28 loop, -3%
 * on plug_00821000's 0x20720 loop, Zen 5), and so does the rest of an
 * invocation that has used up its attempts. Measure speed against a build
 * without windows: -DSPU_WIN_ENABLE=0 compiles them out (the old code). */
int g_spu_win_tries = 4;
__attribute__((constructor)) static void spu_win_init(void)
{
    const char* e = getenv("SPU_WINDOWS");
    if (e && *e) {
        g_spu_win_tries = atoi(e) < 0 ? 0 : atoi(e);
        fprintf(stderr, "[spu] speculative windows: %d failed attempt(s) per call%s\n",
                g_spu_win_tries, g_spu_win_tries ? "" : " (off)");
    }
}
SPU_THREAD_LOCAL uint32_t g_spu_pch[8];
SPU_THREAD_LOCAL unsigned g_spu_pch_n;

/* SPU_FLOWRING=1: per-thread ring of the last 64 control transfers with the
 * registers that decide where a return lands (r0, r1) and the host depth, so
 * a kernel that ends up somewhere impossible can be traced back to the
 * transfer that went wrong. Tags: I indirect dispatch, D drain hop, R driver
 * restart, T interrupt taken, E iret restore, H interpreter host call. */
static SPU_THREAD_LOCAL struct { uint32_t pc, r0, r1, depth; char tag; } s_flow[512];
static SPU_THREAD_LOCAL unsigned s_flow_n;
int spu_flowring_on(void)
{
    static int s_on = -1;
    if (s_on < 0) { s_on = getenv("SPU_FLOWRING") ? 1 : 0; g_spu_flowring = s_on; }
    return s_on;
}
/* SPU_DUMP_AT_MS=<ms> (with SPU_FLOWRING=1): once the clock passes <ms>, every
 * SPU thread dumps its own state and recent transfers at its next transfer --
 * "what is each SPU doing" at a freeze, which no per-event trigger answers
 * when the SPUs are busy rather than faulting. Threads parked in a host wait
 * make no transfers and stay silent, which is itself the answer for them. */
/* Set by the PPU spin detector on a long stall (ppu_loader.cpp): every SPU
 * thread dumps at its next transfer, as SPU_DUMP_AT_MS does. */
volatile int g_spu_dump_request = 0;
static void spu_flow_dump_now(spu_context* ctx)
{
    static SPU_THREAD_LOCAL int t_done;
    static unsigned long long s_at = ~0ull;
    if (t_done) return;
    if (s_at == ~0ull) { const char* e = getenv("SPU_DUMP_AT_MS");
                         s_at = e ? strtoull(e, 0, 0) : 0ull; }
    const int req = g_spu_dump_request;
    if (!s_at && !req) return;
    extern unsigned long long ps3_ms_now(void);   /* GetTickCount64: since OS boot */
    static unsigned long long s_t0;                /* so count from the first SPU transfer */
    unsigned long long now = ps3_ms_now();
    if (!s_t0) s_t0 = now;
    if (!req && now - s_t0 < s_at) return;
    t_done = 1;
    static volatile long s_lock;
    while (__sync_lock_test_and_set(&s_lock, 1)) { }
    fprintf(stderr, "[spu-state] spu_id=0x%X img=%d ovl=%d task=%d pc=0x%05X lr=0x%05X r1=0x%05X "
            "depth=%u status=0x%X int=%d policy=%d transfers=%u\n",
            ctx->spu_id, ctx->image_id, (int)ctx->resident_ovl, (int)ctx->resident_task,
            (uint32_t)ctx->pc & SPU_LS_MASK, ctx->gpr[0]._u32[0] & SPU_LS_MASK,
            ctx->gpr[1]._u32[0] & SPU_LS_MASK, ctx->host_depth, ctx->status,
            ctx->int_enable, ctx->policy_mode, s_flow_n);
    for (unsigned s = 0; s < 4; s++)
        if (ctx->resident_code[s].image_id)
            fprintf(stderr, "[spu-state]   code slot %u: image %d LS 0x%05X+0x%X src 0x%08X\n", s,
                    ctx->resident_code[s].image_id, ctx->resident_code[s].lsa,
                    ctx->resident_code[s].size, ctx->resident_code[s].source_ea);
    unsigned n = s_flow_n < 160 ? s_flow_n : 160;
    for (unsigned k = 0; k < n; k++) {
        unsigned i = (s_flow_n - n + k) & 511u;
        fprintf(stderr, "[spu-state]   %c pc=%05X r0=%08X r1=%08X d=%u\n", s_flow[i].tag,
                s_flow[i].pc, s_flow[i].r0, s_flow[i].r1, s_flow[i].depth);
    }
    /* Guest memory named in SPU_SPIN_DUMP=<hexEA>:<hexLen>[,...] -- once, by
     * the first thread to dump (the same snapshot for every SPU's story). */
    { static int s_mem_done;
      const char* e = s_mem_done ? 0 : getenv("SPU_SPIN_DUMP");
      s_mem_done = 1;
      extern uint8_t* vm_base;
      while (e && *e && vm_base) {
          char* end; uint32_t xa = (uint32_t)strtoul(e, &end, 16), xl = 0x80;
          if (end == e) break;
          if (*end == ':') { e = end + 1; xl = (uint32_t)strtoul(e, &end, 16); }
          if (xl > 0x400) xl = 0x400;
          for (uint32_t o = 0; o < xl; o += 16) {
              const uint8_t* q = vm_base + xa + o;
              fprintf(stderr, "[spu-state] mem 0x%08X: %02X%02X%02X%02X %02X%02X%02X%02X"
                      " %02X%02X%02X%02X %02X%02X%02X%02X\n", xa + o,
                      q[0],q[1],q[2],q[3], q[4],q[5],q[6],q[7],
                      q[8],q[9],q[10],q[11], q[12],q[13],q[14],q[15]);
          }
          e = (*end == ',') ? end + 1 : end;
      } }
    fflush(stderr);
    __sync_lock_release(&s_lock);
}
void spu_flow_note(spu_context* ctx, char tag)
{
    if (!spu_flowring_on()) return;
    unsigned i = s_flow_n++ & 511u;
    s_flow[i].pc = (uint32_t)ctx->pc & SPU_LS_MASK;
    s_flow[i].r0 = ctx->gpr[0]._u32[0];
    s_flow[i].r1 = ctx->gpr[1]._u32[0];
    s_flow[i].depth = ctx->host_depth;
    s_flow[i].tag = tag;
    spu_flow_dump_now(ctx);
}
void spu_flow_dump(spu_context* ctx, const char* why)
{
    static volatile long s_once = 0;
    if (!spu_flowring_on() || s_once++) return;
    unsigned n = s_flow_n < 512 ? s_flow_n : 512;
    fprintf(stderr, "[flow] img=%d %s -- last %u transfers (oldest first):\n",
            ctx->image_id, why, n);
    for (unsigned k = 0; k < n; k++) {
        unsigned i = (s_flow_n - n + k) & 511u;
        fprintf(stderr, "[flow]  %c pc=%05X r0=%08X r1=%08X d=%u\n", s_flow[i].tag,
                s_flow[i].pc, s_flow[i].r0, s_flow[i].r1, s_flow[i].depth);
    }
    /* The frame the last return read its link from, and the WWS handler's
     * runtime-built save/restore stub (the usual suspect for a stray store). */
    { uint32_t r1 = ctx->gpr[1]._u32[0] & SPU_LS_MASK & ~15u;
      uint32_t lo = (r1 >= 0x40u ? r1 - 0x40u : 0u);
      const uint32_t ranges[2][2] = { { lo, lo + 0x140u }, { 0x3FE80u, 0x40000u } };
      for (int r = 0; r < 2; r++)
          for (uint32_t a = ranges[r][0]; a < ranges[r][1] && a + 15 < SPU_LS_SIZE; a += 16) {
              const uint8_t* q = ctx->ls + a;
              fprintf(stderr, "[flow] LS %05X: %02X%02X%02X%02X %02X%02X%02X%02X %02X%02X%02X%02X %02X%02X%02X%02X\n",
                      a, q[0],q[1],q[2],q[3], q[4],q[5],q[6],q[7],
                      q[8],q[9],q[10],q[11], q[12],q[13],q[14],q[15]);
          } }
    fflush(stderr);
}

/* yz_lockstep_tick now has its real body in spu_lockstep.c (milestone 2). */

/* SPURS task-launch interception at a trampoline hop (milestone: SPURS kernel).
 * No-op until then. */

/* PM flow trace (SPURS_PM_FLOW=1): record every cross-function transfer of ONE
 * policy-module run (the ctx spurs_policy.c arms) so the post-claim decision
 * path can be reconstructed offline. Written by the drain-loop hook below;
 * armed/dumped by spu_run_policy_module. */
uint32_t          g_pm_flow_buf[8192];
volatile unsigned g_pm_flow_n = 0;
void* volatile    g_pm_flow_ctx = 0;

#include <stdlib.h>
#include <stdio.h>

/* Sync-model ring-drain: the wwsjob PM's job ring drains only when jobs mark
 * their record's "done" bit (0x8000 in the record's first halfword @LS 0xDF0).
 * On hardware the async load-completion INTERRUPT sets it; our loads complete
 * synchronously, so a job whose code never got a ring slot stays "pending"
 * forever and the ring deadlocks (scan re-bails at LS 0x2318). When we observe
 * that bail spin, the in-flight loads HAVE in fact completed in our model, so
 * set the done bit on the pending records -- the faithful sync equivalent of
 * the completion interrupt. Env SPU_JOBDRAIN (default off while validating). */
extern void spu_halt(spu_context*);
/* Last 32 drain steps on this host thread (pc), for post-mortems of a run that
 * ended where it should not have (spurs_policy.c, [pm-end]). */
/* (Exported: spu_ib_inline, spu_context.h, records the hops it stands in for.) */
SPU_THREAD_LOCAL uint32_t g_spu_recent[32];
SPU_THREAD_LOCAL unsigned g_spu_recent_n;
unsigned spu_recent_pcs(uint32_t* out, unsigned max)
{
    unsigned n = g_spu_recent_n < 32 ? g_spu_recent_n : 32, k = n < max ? n : max;
    for (unsigned i = 0; i < k; i++) out[i] = g_spu_recent[(g_spu_recent_n - k + i) & 31];
    return k;
}

/* The env switches spu_task_launch_check reads, decoded once: -1 = not read
 * yet, else bit 0 = SPU_NO_LS0_END and bit 1 = any of its diagnostics
 * (SPU_EXITTRACE / SPU_STEPTRACE / SPU_JOBDRAIN). One int, so a thread that
 * sees it set sees all of it. With no diagnostic armed -- every normal run --
 * a drain hop does the ring store, the stack-reset check, the LS-0 job-end
 * check and the PM flow record, and nothing else; with one armed it runs the
 * full original sequence below, unchanged. */
static volatile int s_tlc_mode = -1;
static void spu_task_launch_check_full(spu_context* ctx);
/* The decoded mode (spu_channels.c's cached dispatch is only on with 0). */
int spu_tlc_mode(void)
{
    int mode = s_tlc_mode;
    if (mode < 0) {
        mode = (getenv("SPU_NO_LS0_END") ? 1 : 0) |
               ((getenv("SPU_EXITTRACE") || getenv("SPU_STEPTRACE") ||
                 getenv("SPU_JOBDRAIN")) ? 2 : 0);
        s_tlc_mode = mode;
    }
    return mode;
}
/* spu_check_stack_reset (spu_channels.c) does nothing unless pc is one of the
 * registered stack-reset entries; their pcs are mirrored here so a hop that
 * cannot match skips the call. */
extern unsigned g_spu_srst_n;
extern uint32_t g_spu_srst_pc[16];
extern void spu_check_stack_reset(spu_context*, void (*)(spu_context*));
/* ---- Save-state SPU park (runtime/savestate/ss_core.h) --------------------
 * Every drain hop -- the depth-0 SPU_DRAIN of spu_run_with_halt (through
 * spu_task_launch_check) and every spu_drain_call loop -- runs spu_tlc_body
 * below, so a park request is seen at the next hop of every lifted SPU
 * thread. There ctx->pc is the hop's target and none of it has run:
 * re-dispatching pc continues exactly (spu_restart_dispatch). While a park
 * is pending spu_ss_force_hops makes every region back-edge such a hop
 * (g_spu_no_goto = 1, read by the lifted SPU_BACKEDGE_EXIT) and turns the
 * inline computed-branch hop off (spu_ibfast_hold), so no SPU loop runs past
 * one. Both go back the moment the park is released. */
static int s_ss_saved_no_goto = -1;
static void spu_ss_force_hops(int on)
{
    extern void spu_ibfast_hold(int on);
    if (on) {
        static int s_said = 0;
        if (!s_said++)   /* M0: the snapshot-time SPU execution mode, named once */
            fprintf(stderr, "[ss] SPU park mode: g_spu_no_goto %d -> %d, inline computed-branch hop"
                            " held off (g_spu_ibfast was %u) while a park is pending\n",
                    g_spu_no_goto, g_spu_no_goto ? g_spu_no_goto : 1, (unsigned)g_spu_ibfast);
        if (s_ss_saved_no_goto < 0) s_ss_saved_no_goto = g_spu_no_goto;
        if (!g_spu_no_goto) g_spu_no_goto = 1;
        spu_ibfast_hold(1);
    } else {
        spu_ibfast_hold(0);
        if (s_ss_saved_no_goto >= 0) { g_spu_no_goto = s_ss_saved_no_goto; s_ss_saved_no_goto = -1; }
    }
}
static void spu_ss_describe(const void* p, ss_spu_desc* d)
{
    const spu_context* c = (const spu_context*)p;
    d->spu_id = c->spu_id; d->pc = c->pc & SPU_LS_MASK; d->image_id = (uint32_t)c->image_id;
    d->host_depth = c->host_depth; d->status = c->status;
    d->irq_saved = c->irq_saved; d->resv_valid = c->resv_valid;
}
const ss_spu_ops g_spu_ss_ops = { spu_ss_describe, spu_ss_force_hops };
static __attribute__((noinline)) void spu_ss_tick(spu_context* ctx)
{
    ss_spu_park_point(ctx, SS_SPU_AT_HOP);   /* not while an interrupt handler is live */
}

static inline __attribute__((always_inline)) void spu_tlc_body(spu_context* ctx, void* fn)
{
    if (SS_SPU_PENDING()) spu_ss_tick(ctx);
    g_spu_recent[g_spu_recent_n++ & 31] = (uint32_t)ctx->pc & SPU_LS_MASK;
    for (unsigned i = 0, n = g_spu_srst_n; i < n; i++)
        if (ctx->pc == g_spu_srst_pc[i]) { spu_check_stack_reset(ctx, (void (*)(spu_context*))fn); break; }
    int mode = s_tlc_mode;
    if (__builtin_expect(mode < 0, 0)) mode = spu_tlc_mode();
    if (__builtin_expect(mode & 2, 0)) { spu_task_launch_check_full(ctx); return; }
    /* = the full sequence with SPU_EXITTRACE / SPU_STEPTRACE / SPU_JOBDRAIN
     * unset: their blocks are no-ops then */
    if (!(mode & 1) && ctx->steps++ && (ctx->pc & SPU_LS_MASK) == 0 &&
        !ctx->policy_mode && ctx->image_id > 0) {
        static int _n = 0;
        if (_n++ < 8)
            fprintf(stderr, "[spurs-job] img=%d branched to LS 0 -- job complete\n",
                    ctx->image_id);
        spu_halt(ctx);
        return;
    }
    if (g_pm_flow_ctx == (void*)ctx && g_pm_flow_n < 8192)
        g_pm_flow_buf[g_pm_flow_n++] = ctx->pc;
}
void spu_task_launch_check(spu_context* ctx, void* fn)
{
    spu_tlc_body(ctx, fn);
}
static void spu_task_launch_check_full(spu_context* ctx)
{
    /* A SPURS job returning to LS 0 is finished -- its crt tail-jumps to the
     * resident job manager, and with the job loaded at 0 that lands on its own
     * entry. Planting a return address in r0 catches the jobs that get there
     * via `bi $r0`, but some branch to 0 DIRECTLY, which the lifter turns into
     * a plain trampoline that never reaches spu_indirect_branch. The drain sees
     * every step, so catch it here too. Step 0 is the real entry. */
    static int s_no_ls0 = -1;
    if (s_no_ls0 < 0) s_no_ls0 = getenv("SPU_NO_LS0_END") ? 1 : 0;
    /* SPU_EXITTRACE=<img>: remember the last PCs this image executed and dump
     * them when the job ends. "Why did it exit here" is a question about the
     * path taken, and a forward trace from the entry never reaches far enough
     * to show it. */
    static int64_t s_et = -2;
    if (s_et == -2) { const char* e = getenv("SPU_EXITTRACE");
                      s_et = e ? strtol(e, 0, 0) : -1; }
    static uint32_t s_ring[64]; static uint32_t s_ri;
    if (s_et >= 0 && ctx->image_id == s_et)
        s_ring[s_ri++ & 63] = (uint32_t)ctx->pc & SPU_LS_MASK;

    if (!s_no_ls0 && ctx->steps++ && (ctx->pc & SPU_LS_MASK) == 0 &&
        !ctx->policy_mode && ctx->image_id > 0) {
        static int _n = 0;
        if (_n++ < 8)
            fprintf(stderr, "[spurs-job] img=%d branched to LS 0 -- job complete\n",
                    ctx->image_id);
        if (s_et >= 0 && ctx->image_id == s_et) {
            fprintf(stderr, "[spu-exit] img=%d last PCs:", ctx->image_id);
            for (int i = 32; i >= 1; i--)
                fprintf(stderr, " %05X", s_ring[(s_ri - i) & 63]);
            fputc(10, stderr); fflush(stderr);
        }
        spu_halt(ctx);
        return;
    }
    /* SPU_STEPTRACE=<img>: pc and the argument registers at every trampoline
     * step. This runs on each drain iteration, so it is the finest-grained
     * view of a register file changing under a running job. */
    { static int64_t s_t = -2;
      if (s_t == -2) { const char* e = getenv("SPU_STEPTRACE"); s_t = e ? strtol(e,0,0) : -1; }
      static int64_t s_from = -2;
      if (s_from == -2) { const char* e = getenv("SPU_STEPTRACE_FROM");
                          s_from = e ? strtol(e,0,16) : -1; }
      static int s_armed = 0;
      if (s_t >= 0 && ctx->image_id == s_t) {
          if (s_from >= 0 && !s_armed &&
              ((uint32_t)ctx->pc & SPU_LS_MASK) == (uint32_t)s_from) s_armed = 1;
          static int n = 0;
          if ((s_from < 0 || s_armed) && n++ < 40) {
              fprintf(stderr, "[step] pc=0x%05X r1=0x%05X r2=0x%08X r3=0x%08X r4=0x%08X\n",
                      (uint32_t)ctx->pc & SPU_LS_MASK, ctx->gpr[1]._u32[0],
                      ctx->gpr[2]._u32[0], ctx->gpr[3]._u32[0], ctx->gpr[4]._u32[0]);
              fflush(stderr);
          }
      } }
    if (g_pm_flow_ctx == (void*)ctx && g_pm_flow_n < 8192)
        g_pm_flow_buf[g_pm_flow_n++] = ctx->pc;

    static int s_on = -1;
    if (s_on < 0) s_on = getenv("SPU_JOBDRAIN") ? 1 : 0;
    if (!s_on || ctx->image_id != 2 || !ctx->policy_mode) return;

    /* 0x2318 = the type-2 load's ring-full bail (resets scan, retries). */
    if ((ctx->pc & 0x3FFFF) != 0x2318) return;

    static unsigned s_bail = 0;
    if (++s_bail < 4096) return;      /* only after a real spin, not one pass */
    s_bail = 0;

    /* Set bit 31 (the 0x8000 first-halfword done flag) on each pending record
     * the release sweep scans (16 slots, 4-byte stride at LS 0xDF0), for any
     * record that is non-empty and not already done. */
    int marked = 0;
    for (int i = 0; i < 16; i++) {
        uint8_t* r = &ctx->ls[0xDF0 + i * 4];
        uint32_t w = ((uint32_t)r[0] << 24) | ((uint32_t)r[1] << 16) |
                     ((uint32_t)r[2] << 8) | r[3];
        if (w == 0 || (w & 0x80000000u)) continue;
        w |= 0x80000000u;
        r[0] = (uint8_t)(w >> 24); r[1] = (uint8_t)(w >> 16);
        r[2] = (uint8_t)(w >> 8);  r[3] = (uint8_t)w;
        marked++;
    }
    static int _n = 0;
    if (marked && _n++ < 12)
        fprintf(stderr, "[pm-jobdrain] ring-full spin: marked %d pending records done\n", marked);
}

/* Restore the active image after a lifted call bracket. The brsl/bisl emission
 * saves image_id in a call-site local and hands it back here so an image
 * adopted inside the callee cannot leak into the caller's continuation. A
 * persistent LS-0xA00 workload module (module_img_a00) is re-applied since the
 * plain restore would undo it. */
void (spu_img_restore)(spu_context* ctx, int32_t saved_img)   /* = spu_img_restore_inline */
{
    ctx->image_id = ctx->module_img_a00 ? ctx->module_img_a00 : saved_img;
}

/* spu_ch_wake now has its real body in spu_channels.c (milestone 3). */

/* --- SPU interrupt dispatch (drain-loop hook) ------------------------------
 * Called when int_enable && (event_status & event_mask): architectural SPU
 * interrupt. srr0 <- the interrupted continuation (ctx->pc already holds the
 * pending transfer target), interrupts disable, and control vectors through
 * the guest-planted branch instruction at LS 0 (the WWS jobmanager's entry
 * writes `bra 0xA2C` there; its handler drives the DMA-list job pipeline and
 * returns via iret). If LS 0 holds no br/bra, the interrupt is NOT taken --
 * we log once and resume normal flow rather than jump into zeros. */
#include <stdio.h>
#include <stdlib.h>

/* ---- Deferred DMA-list stall-and-notify delivery --------------------------
 * Real MFC hardware processes a queued list command (the WWS job manager's
 * barriered null list, MFC_GETLB) ASYNCHRONOUSLY: the stall-and-notify -- and
 * the interrupt it raises -- land after the SPU has run on past the code that
 * armed it. We execute the list synchronously inside `wrch MFC_Cmd`, so the
 * interrupt was delivered before the job manager had stored
 * g_WwsJob_loadJobState = kReadCommands (LS 0x12A0).
 *
 * Its interrupt handler gates the Load->Run advance on BOTH the ch25 stall mask
 * carrying tag 0 (kLoadJob_readCommands) AND loadJobState == kReadCommands. With
 * the state still kNone it correctly declined to advance -- and because
 * MFC_RdListStallStat is "accumulative, clear on read" that single stall was
 * consumed, so no later interrupt could ever advance it: the job never ran and
 * LBP's loading thread deadlocked on a completion that never came.
 *
 * Holding the interrupt off for N drain ticks was tried and DISPROVEN: a probe
 * at the stall site shows loadJobState is ALREADY 0 when the GETLB is issued, so
 * the arming store never ran on this path at all -- it is not an interrupt-timing
 * race. (The pm takes trychangefreetoloadjob's early-exit `ceqhi jobHeader,1 /
 * brhz cond1,Exit` to LS 0x2D30, skipping the Load setup.) Default OFF; kept
 * env-gated for experiments: SPU_SN_DEFER=<n> ticks (0 = immediate, faithful
 * to the current synchronous list execution). */
void* volatile   g_sn_defer_ctx = 0;
volatile unsigned g_sn_defer     = 0;

unsigned spu_sn_defer_ticks(void)
{
    static int s_n = -1;
    if (s_n < 0) { const char* e = getenv("SPU_SN_DEFER"); s_n = e ? atoi(e) : 0; }
    return (unsigned)(s_n < 0 ? 0 : s_n);
}

/* ---- Interrupt register preservation --------------------------------------
 * Hardware contract: an SPU interrupt handler preserves every register (the
 * WWS jobmanager guarantees it with a save/restore shim it installs at the
 * TOP of LS, ~0x3FEC0 -- interrupthandlerasm.spu.s). That shim lies OUTSIDE
 * the PM image our lifter processed, so the lifted handler runs WITHOUT the
 * save/restore and eats the interrupted code's live registers. Measured
 * mid-GetBufferTag: the fsmbi mask registers (r13/r15) arrived zeroed at the
 * packing selbs, the BufferTag's lanes collapsed, the job saw a NULL buffer
 * and bailed -- LBP's loading freeze.
 *
 * Enforce the contract host-side: snapshot the full GPR file when the
 * interrupt is taken, restore it when the handler irets (detected in
 * spu_indirect_branch: pc == saved srr0 with interrupts re-enabled -- during
 * the handler int_enable stays 0, so the first enabled dispatch at srr0 IS
 * the irete). State the handler legitimately publishes lives in LS/channels
 * and is untouched. Per-ctx slots; no nesting (interrupts stay disabled
 * until iret). */
static void spu_irq_regs_save(spu_context* ctx)
{
    ctx->irq_saved = 1;
    ctx->irq_resume_pc = ctx->srr0;
    memcpy(ctx->irq_gpr, ctx->gpr, sizeof ctx->irq_gpr);
}

/* Called from spu_indirect_branch on every dispatch. Restores + clears when
 * the iret lands. Returns 1 if a restore happened (diagnostic). */
/* Drop any saved register file belonging to this context. The save slots are
 * keyed by RAW POINTER, and an spu_context is typically a stack local -- so a
 * later, unrelated run lands on the same address and inherits the earlier
 * context's registers wholesale. A fresh run must never do that. */
void spu_irq_regs_forget(spu_context* ctx)
{
    ctx->irq_saved = 0;
}

int spu_irq_regs_maybe_restore(spu_context* ctx)
{
    {
        if (ctx->irq_saved) {
            if ((ctx->pc & SPU_LS_MASK) == (ctx->irq_resume_pc & SPU_LS_MASK) &&
                ctx->int_enable) {
                { spu_sbx* sb = spu_sbx_of(ctx);   /* SPU_JOB_VERIFY: iret, before any longjmp */
                  if (sb && sb->mode == SPU_SBX_REC) sb->ops->rec_irq(sb, ctx, 0); }
                memcpy(ctx->gpr, ctx->irq_gpr, sizeof ctx->irq_gpr);
                SPU_FLOW_NOTE(ctx, 'E');
                ctx->irq_saved = 0;
                /* The iret completed below the frame that took the interrupt:
                 * abandon the handler's host frames and resume there. */
                spu_irq_frame* f = (spu_irq_frame*)ctx->irq_frame;
                if (f && ctx->host_depth <= f->depth)
                    ctx->irq_frame = f->prev;      /* returned to its loop the ordinary way */
                if (f && ctx->host_depth > f->depth) {
                    { static int s_it = -1; if (s_it < 0) s_it = getenv("SPU_IRQTRACE") ? 1 : 0;
                      static int _n = 0;
                      if (s_it && _n++ < 200)
                          fprintf(stderr, "[irq] IRET at depth %u unwinds to taking frame depth %u (srr0=0x%05X)\n",
                                  ctx->host_depth, f->depth, ctx->pc & SPU_LS_MASK); }
                    longjmp(f->env, 1);
                }
                if (!f && ctx->host_depth > 0) {
                    /* Taken by the top-level driver loop (depth 0), which
                     * keeps no frame: the driver's own restart re-enters at
                     * srr0 with the host stack empty, which is that frame. */
                    { static int s_it = -1; if (s_it < 0) s_it = getenv("SPU_IRQTRACE") ? 1 : 0;
                      static int _n = 0;
                      if (s_it && _n++ < 200)
                          fprintf(stderr, "[irq] IRET at depth %u unwinds to the driver (srr0=0x%05X)\n",
                                  ctx->host_depth, ctx->pc & SPU_LS_MASK); }
                    extern void spu_restart_dispatch(spu_context*);
                    spu_restart_dispatch(ctx);
                }
                return 1;
            }
            return 0;
        }
    }
    return 0;
}

void (*spu_take_interrupt(spu_context* ctx,
                          void (*tf)(spu_context*)))(spu_context*)
{
    /* Stall-and-notify still settling: let the SPU run on (see above). */
    if (g_sn_defer && g_sn_defer_ctx == (void*)ctx) {
        if (--g_sn_defer == 0) g_sn_defer_ctx = 0;
        return tf;
    }
    const uint8_t* v = ctx->ls;      /* vector word at LS 0, big-endian */
    uint32_t w = ((uint32_t)v[0] << 24) | ((uint32_t)v[1] << 16) |
                 ((uint32_t)v[2] << 8) | v[3];
    uint32_t op9 = w >> 23;          /* top 9 opcode bits */
    uint32_t target;
    if (op9 == 0x060) {              /* bra i16 (absolute) */
        target = ((w >> 7) & 0xFFFF) << 2;
    } else if (op9 == 0x064) {       /* br i16 (relative to LS 0) */
        target = (((w >> 7) & 0xFFFF) << 2) & SPU_LS_MASK;
    } else {
        static int _w = 0;
        if (_w++ < 4)
            fprintf(stderr, "[spu-int] pending (st=0x%X mask=0x%X) but LS0 word "
                    "0x%08X is no branch -- not taken\n",
                    ctx->event_status, ctx->event_mask, w);
        return tf;
    }
    SPU_FLOW_NOTE(ctx, 'T');
    { static SPU_THREAD_LOCAL uint32_t s_prev_pc, s_prev_depth;
      uint32_t p = (uint32_t)ctx->pc & SPU_LS_MASK;
      if (p == s_prev_pc && ctx->host_depth > s_prev_depth)
          spu_flow_dump(ctx, "host depth grew between two interrupts at the same pc");
      s_prev_pc = p; s_prev_depth = ctx->host_depth; }
    ctx->srr0 = ctx->pc;             /* resume point for iret */
    ctx->int_enable = 0;
    /* Taken in a SPURS taskset task's code: the handler's dispatch below the
     * task region clears resident_task, and the iret's dispatch back into the
     * task would then look like a policy resume (spu_indirect_branch: a
     * longjmp over the task's live frames). Not seen (PF4 review: the task
     * shares the WWS jobs' SPUs under SPU_TASKSET_LLE); said once if it is. */
    if (__builtin_expect(ctx->resident_task != 0, 0)) {
        static volatile int _t = 0;
        if (_t < 4) { _t++;
            fprintf(stderr, "[irq] taken in taskset task code: task=%d srr0=0x%05X depth=%u img=%d "
                    "events=0x%X&0x%X\n", (int)ctx->resident_task, ctx->srr0 & SPU_LS_MASK,
                    ctx->host_depth, ctx->image_id, ctx->event_status, ctx->event_mask); }
    }
    spu_irq_regs_save(ctx);          /* hardware contract: handler preserves regs */
    { spu_sbx* sb = spu_sbx_of(ctx);   /* SPU_JOB_VERIFY: journal the handler's effects */
      if (sb && sb->mode == SPU_SBX_REC) sb->ops->rec_irq(sb, ctx, 1); }
    { static int s_it = -1; if (s_it < 0) s_it = getenv("SPU_IRQTRACE") ? 1 : 0;
      if (s_it) { static int _n = 0; if (_n++ < 200)
        fprintf(stderr, "[irq] TAKE srr0=0x%05X depth=%d r13=%08X r15=%08X\n",
                ctx->srr0 & SPU_LS_MASK, ctx->host_depth,
                ctx->gpr[13]._u32[0], ctx->gpr[15]._u32[0]); } }
    ctx->pc = target & SPU_LS_MASK;
    { static int _n = 0;
      if (_n < 16 && ++_n) {   /* capped without writing the shared counter forever */
          /* WWS Load->Run diagnosis: the job-manager interrupt handler advances
           * g_WwsJob_loadJobState kReadCommands(1)->kExecuteCommands(2) only if
           * (a) the ch25 stall mask has tag 0 (kLoadJob_readCommands) AND
           * (b) loadJobState's HALFWORDS compare equal to 1 (ceqhi).
           * Log both at interrupt entry so we can see which test fails. */
          const uint8_t* js = ctx->ls + 0x12A0;   /* g_WwsJob_loadJobState quadword */
          fprintf(stderr, "[spu-int] TAKEN img=%d events=0x%X&0x%X vector->0x%05X "
                  "(srr0=0x%05X) stallstat=0x%X parked=0x%X loadJobState@12A0=%02X%02X%02X%02X "
                  "%02X%02X%02X%02X %02X%02X%02X%02X %02X%02X%02X%02X\n", ctx->image_id,
                  ctx->event_status, ctx->event_mask, ctx->pc, ctx->srr0,
                  ctx->list_stall_stat, ctx->list_stall_mask,
                  js[0],js[1],js[2],js[3], js[4],js[5],js[6],js[7],
                  js[8],js[9],js[10],js[11], js[12],js[13],js[14],js[15]); } }
    return spu_indirect_branch;
}

/* See the declaration in spu_context.h. */
void spu_depth_guard(spu_context* ctx)
{
    /* The limit lives in g_spu_host_depth_max (spu_context.h) so the inline
     * drain fast path can test it; 0 until read, as before. */
    uint32_t s_max = g_spu_host_depth_max;
    if (!s_max) {
        const char* e = getenv("SPU_HOST_DEPTH_MAX");
        s_max = e ? (uint32_t)strtoul(e, 0, 0) : 2000u;
        g_spu_host_depth_max = s_max;
    }

    /* Ring of recent drain sites. When the depth trips, the useful question is
     * not "where are we" but "what cycle got us here" -- one pc names a point,
     * a ring names the loop.
     *
     * Per thread: it was one process-wide ring, which every SPU thread stored
     * into on every lifted call -- the same cache line written from four cores
     * millions of times a second, which made this 2.5% of inFamous 2's SPU
     * threads -- and the report then interleaved four threads' sites. The
     * drains that take the inline fast path (spu_drain_call_inline: nothing
     * pending, back at the return pc) do not record; a runaway recursion grows
     * through drains that DO run a transfer, and those all come through here. */
    enum { RING = 32 };
    static SPU_THREAD_LOCAL uint32_t s_ring[RING];
    static SPU_THREAD_LOCAL uint32_t s_n;
    s_ring[s_n % RING] = ((uint32_t)ctx->pc & SPU_LS_MASK);
    s_n++;

    if (ctx->host_depth < s_max) return;
    static int s_reported = 0;
    if (s_reported < 1) {   /* one report: five SPU threads all trip together */
        s_reported++;
        fprintf(stderr, "[spu-depth] img=%d pc=0x%05X lr=0x%05X host_depth=%u"
                        " -- lifted call recursion, halting the SPU\n",
                ctx->image_id, (uint32_t)ctx->pc & SPU_LS_MASK,
                ctx->gpr[0]._u32[0] & SPU_LS_MASK, ctx->host_depth);
        fprintf(stderr, "[spu-depth] recent drain sites (oldest first):");
        uint32_t start = (s_n > RING) ? (s_n - RING) : 0;
        for (uint32_t k = start; k < s_n; k++)
            fprintf(stderr, " %05X", s_ring[k % RING]);
        fprintf(stderr, "\n");
        fflush(stderr);
    }
    spu_flow_dump(ctx, "host depth overflow");
    { extern void spu_halt(spu_context*); spu_halt(ctx); }
}

/* See spu_context.h. Env-gated: SPU_TAILRET=1. */
int spu_tailret_enabled(void)
{
    static int s_on = -1;
    if (s_on < 0) { const char* e = getenv("SPU_TAILRET"); s_on = (e && e[0] == 0x31) ? 1 : 0;
                    g_spu_tailret = s_on; }
    return s_on;
}

/* A return may use any register, not only r0. Running that branch target
 * inside this drain executes the caller's continuation twice (once here,
 * once when its real host frame resumes), including its stack adjustment.
 *
 * One kind of "wrong" pc is safe to run here, and must be: a lifted ENTRY
 * that has no host frame of its own. Every WWS job module starts with
 *
 *     ila $r0, entry+0xAC ; a $r0, $r0, $r126 ; br body
 *
 * so the body ends `bi $r0` at a point the entry function tail-jumped to and
 * whose host frame is therefore gone: the continuation exists only as the
 * lifted function seeded at that address. Unwinding instead (the restart
 * below) leaves the manager unable to resume at ITS return point, which is a
 * plain r0 drain with no entry, and the job ends on a garbage r0. So when the
 * callee comes back on a lifted entry, run it in this drain until the pc
 * reaches return_pc; only a pc with no lifted code behind it is unwound. */
typedef void (*spu_drain_fn)(spu_context*);
extern spu_drain_fn spu_lookup(uint32_t addr, int image_id);

/* SPU_FPMODE=rz|ftz|rzftz|ieee (default rz): the host thread's SSE rounding
 * for SPU single precision. The SPU FPU truncates; the helpers' fast path
 * (spu_helpers.h) computes in host floats, so with the host's round-to-nearest
 * ~1/3 of fa/fm/fma results came out one ulp high -- and the frest/fi/fnms/fma
 * reciprocal sequence then overshot 1/x for ~40% of x, which SPU code may
 * assume cannot happen. Round toward zero makes the helpers bit-exact against
 * the ISA (verified on 3M vectors; their slow path handles exponent 255,
 * denormals and saturation in software, so DAZ/FTZ -- "ftz" -- is not needed).
 * Called first thing by every SPU host thread; "ieee" keeps the host default.
 * The double-precision helpers then truncate too (the SPU's DP default is
 * round-to-nearest: DP results may differ by an ulp; DP is rare in SPU code).
 *
 * PS3RECOMP_SPU_FP_RZDAZ (CMake option, on by default): the lifted SPU code
 * is built with SPU_HELPERS_FP_RZDAZ, whose float fast paths rely on the host
 * reading denormal operands as zero and flushing denormal results (DAZ+FTZ)
 * under round-toward-zero, and drop the operand and boundary tests that
 * otherwise route those lanes to software: the same bits as "rz", for less
 * than half the work. So that mode ("rzftz") is forced here whatever
 * SPU_FPMODE says, and spu_run_with_halt brackets every run of lifted code
 * with spu_host_fp_enter/leave, which also covers a thread that is not an SPU
 * host thread. The double-precision helpers clear DAZ/FTZ around their own
 * operation, so they are unaffected. */
#include <xmmintrin.h>
#include <string.h>

/* Host ISA of the lifted SPU code (PS3RECOMP_SPU_HOST_ISA in CMakeLists.txt,
 * passed here as PS3RECOMP_SPU_HOST_ISA_LEVEL): spu_helpers.h runs the SPU's
 * float, shuffle and rotate instructions as AVX-512 code at level 4, AVX2/FMA3
 * at level 3, SSE4.2 at level 2. A CPU or OS without them would die on the
 * first such SPU instruction with an illegal-instruction fault and no hint
 * why, so check once, here -- this file is built for the runtime's own
 * baseline, and every SPU host thread comes through spu_host_fp_init before
 * any lifted code. AVX-512 also needs the OS to save the opmask and ZMM state
 * (XCR0 bits 5-7), which an old OS or a hypervisor can leave off. */
#if defined(PS3RECOMP_SPU_HOST_ISA_LEVEL) && PS3RECOMP_SPU_HOST_ISA_LEVEL >= 2 && \
    (defined(_M_X64) || defined(__x86_64__)) && !defined(_M_ARM64EC)
#  if defined(_MSC_VER)
#    include <intrin.h>
static void spu_isa_cpuid(int leaf, int r[4]) { __cpuidex(r, leaf, 0); }
#  else
#    include <cpuid.h>
static void spu_isa_cpuid(int leaf, int r[4]) {
    unsigned a, b, c, d; __cpuid_count((unsigned)leaf, 0u, a, b, c, d);
    r[0] = (int)a; r[1] = (int)b; r[2] = (int)c; r[3] = (int)d;
}
#  endif
static unsigned long long spu_isa_xcr0(void) {
#  if defined(__clang__) || defined(__GNUC__)
    unsigned lo, hi;
    __asm__ volatile("xgetbv" : "=a"(lo), "=d"(hi) : "c"(0));   /* _xgetbv needs -mxsave */
    return ((unsigned long long)hi << 32) | lo;
#  else
    return _xgetbv(0);
#  endif
}
static void spu_host_isa_check(void)
{
    /* Set only once the CPU passed: a thread that finds it set may run lifted
     * code; threads racing the first check all run it (CPUID is cheap). */
    static volatile int verified;
    if (verified) return;
    int r0[4], r1[4], r7[4] = {0, 0, 0, 0}, x0[4], x1[4] = {0, 0, 0, 0};
    spu_isa_cpuid(0, r0);
    spu_isa_cpuid(1, r1);
    if (r0[0] >= 7) spu_isa_cpuid(7, r7);
    spu_isa_cpuid((int)0x80000000u, x0);
    if ((unsigned)x0[0] >= 0x80000001u) spu_isa_cpuid((int)0x80000001u, x1);
    const unsigned c1 = (unsigned)r1[2], b7 = (unsigned)r7[1];
    int ok = (c1 >> 9 & 1) && (c1 >> 19 & 1) && (c1 >> 20 & 1) && (c1 >> 23 & 1);   /* SSSE3 SSE4.1 SSE4.2 POPCNT */
    const char* need = "x86-64-v2 (SSSE3, SSE4.1/4.2, POPCNT)";
    const char* rebuild = "baseline";
#  if PS3RECOMP_SPU_HOST_ISA_LEVEL >= 3
    ok = ok && (c1 >> 12 & 1) && (c1 >> 22 & 1) && (c1 >> 28 & 1) && (c1 >> 29 & 1)   /* FMA MOVBE AVX F16C */
            && (b7 >> 3 & 1) && (b7 >> 5 & 1) && (b7 >> 8 & 1)                        /* BMI1 AVX2 BMI2 */
            && ((unsigned)x1[2] >> 5 & 1)                                              /* LZCNT */
            && (c1 >> 27 & 1) && (spu_isa_xcr0() & 6) == 6;                            /* OS saves XMM+YMM */
    need = "x86-64-v3 (AVX2, FMA3, BMI1/2, LZCNT, MOVBE, F16C, with AVX enabled by the OS)";
#  endif
#  if PS3RECOMP_SPU_HOST_ISA_LEVEL >= 4
    if (ok) rebuild = "x86-64-v3 (the default)";        /* a v3 build would run here */
    ok = ok && (b7 >> 16 & 1) && (b7 >> 17 & 1) && (b7 >> 28 & 1) && (b7 >> 30 & 1) && (b7 >> 31 & 1) /* AVX512 F DQ CD BW VL */
            && (spu_isa_xcr0() & 0xE6) == 0xE6;                                        /* + opmask, ZMM0-15 hi, ZMM16-31 */
    need = "x86-64-v4 (AVX-512F/BW/CD/DQ/VL, with AVX-512 state enabled by the OS)";
#  endif
    if (!ok) {
        fprintf(stderr, "[spu] FATAL: this build's lifted SPU code was compiled for %s, which this "
                        "CPU does not provide. Rebuild with -DPS3RECOMP_SPU_HOST_ISA=%s.\n", need, rebuild);
        fflush(stderr);
        exit(1);
    }
    verified = 1;
}
#else
static void spu_host_isa_check(void) {}
#endif

void spu_host_fp_init(void)
{
    spu_host_isa_check();
    static int mode = -1;
    if (mode < 0) { const char* env = getenv("SPU_FPMODE"); const char* e = env; int m = 0;
                    if (!e) e = "rz";
                    if (strstr(e, "rz"))  m |= 1;
                    if (strstr(e, "ftz")) m |= 2;
#if defined(PS3RECOMP_SPU_FP_RZDAZ) && PS3RECOMP_SPU_FP_RZDAZ
                    if (env && m != 3)
                        fprintf(stderr, "[spu-fp] SPU_FPMODE=%s ignored: this build's lifted SPU code "
                                        "needs round-toward-zero + DAZ+FTZ (PS3RECOMP_SPU_FP_RZDAZ)\n", env);
                    m = 3;
#endif
                    if (m) fprintf(stderr, "[spu-fp] SPU host threads: %s%s\n",
                                   (m & 1) ? "round-toward-zero " : "", (m & 2) ? "DAZ+FTZ" : "");
                    mode = m; }
    if (!mode) return;
    unsigned int csr = _mm_getcsr();
    if (mode & 1) csr = (csr & ~0x6000u) | 0x6000u;   /* RC = toward zero */
    if (mode & 2) csr |= 0x8040u;                     /* FTZ | DAZ */
    _mm_setcsr(csr);
}

/* spu_run_with_halt's bracket around lifted code. With PS3RECOMP_SPU_FP_RZDAZ
 * the helpers are exact only under round-toward-zero + DAZ + FTZ: enter puts
 * the calling thread in that mode and returns its MXCSR, leave puts that back.
 * On an SPU host thread (spu_host_fp_init) both are one stmxcsr and a
 * compare; a run on any other thread -- an HLE job on a PPU thread -- still
 * gets the mode, and the thread's own mode afterwards. (A halt longjmps back
 * inside the bracket: setjmp is taken after enter.) No-ops without the option. */
unsigned spu_host_fp_enter(void)
{
    /* Every run of lifted code comes through here -- also HLE cellSpurs and
     * job threads that never call spu_host_fp_init -- so this is where the
     * CPU must be known to run it. One load once verified. */
    spu_host_isa_check();
#if defined(PS3RECOMP_SPU_FP_RZDAZ) && PS3RECOMP_SPU_FP_RZDAZ
    const unsigned csr = _mm_getcsr();
    if ((csr & 0xE040u) != 0xE040u) _mm_setcsr(csr | 0xE040u);
    return csr;
#else
    return 0;
#endif
}
void spu_host_fp_leave(unsigned saved)
{
#if defined(PS3RECOMP_SPU_FP_RZDAZ) && PS3RECOMP_SPU_FP_RZDAZ
    if ((_mm_getcsr() ^ saved) & 0xFFC0u) _mm_setcsr(saved);
#else
    (void)saved;
#endif
}

void (spu_drain_call)(spu_context* ctx, uint32_t return_pc)   /* fast path: spu_drain_call_inline */
{
    spu_depth_guard(ctx);
    /* The frame an interrupt taken in THIS loop returns to. It stays armed
     * after the handler's first host function returns -- the handler keeps
     * running as trampolines of this loop -- until its iret fires or the
     * loop exits, whichever first. */
    spu_irq_frame f;
    f.prev = 0; f.depth = 0; f.image_id = 0;
    /* The enclosing loop's ib_ret / ib_dep (spu_context.h): this loop's
     * replace them while it runs a transfer, and every way out of the loop
     * puts them back (a longjmp past it lands in a loop that sets its own
     * before it runs anything, or in spu_run_with_halt, which clears them). */
    const uint32_t ib_ret0 = ctx->ib_ret, ib_dep0 = ctx->ib_dep;
#define SPU_DRAIN_POP_IRQ() do { if (ctx->irq_frame == &f) {                       \
        if (ctx->irq_saved && getenv("SPU_IRQTRACE")) { static int _pn = 0;           \
            if (_pn++ < 40)                                                            \
                fprintf(stderr, "[irq] frame depth %u dropped at line %d with the "   \
                        "handler live: pc=0x%05X return_pc=0x%05X depth=%u\n",        \
                        f.depth, __LINE__, (unsigned)(ctx->pc & SPU_LS_MASK),          \
                        (unsigned)(return_pc & SPU_LS_MASK), ctx->host_depth); }       \
        ctx->irq_frame = f.prev; } ctx->drain_ret_pc = 0;                               \
        ctx->ib_ret = ib_ret0; ctx->ib_dep = ib_dep0; } while (0)
    for (;;) {
        while (g_spu_trampoline_fn) {
            if (g_spu_trampoline_fn == spu_indirect_branch &&
                (ctx->pc & SPU_LS_MASK) == (return_pc & SPU_LS_MASK)) {
                g_spu_trampoline_fn = 0;
                SPU_DRAIN_POP_IRQ();
                return;
            }
            void (*fn)(spu_context*) = g_spu_trampoline_fn;
            g_spu_trampoline_fn = 0;
            ctx->drain_ret_pc = return_pc & SPU_LS_MASK;   /* re-set: a nested drain changed it */
            ctx->ib_ret = return_pc & SPU_LS_MASK;         /* this loop runs the transfer */
            /* (a loop at depth 0 -- no caller runs one while the cache is on
             * -- would look like the depth-0 SPU_DRAIN: it gets none) */
            ctx->ib_dep = ctx->host_depth ? ctx->host_depth + 1u : 0u;
            g_spu_pch[g_spu_pch_n++ & 7u] = (uint32_t)ctx->pc & SPU_LS_MASK;
            SPU_FLOW_NOTE(ctx, 'D');
            SPU_LOCKSTEP_TICK(ctx);
            spu_tlc_body(ctx, (void*)fn);
            if (ctx->int_enable && (ctx->event_status & ctx->event_mask)) {
                void (*vf)(spu_context*) = spu_take_interrupt(ctx, fn);
                if (!ctx->int_enable) {   /* taken (a take clears the enable; a deferral leaves it) */
                    /* Interrupt taken here: this loop is the frame the iret
                     * comes back to, however deep the handler leaves from. */
                    if (ctx->irq_frame != &f) {
                        f.prev = (spu_irq_frame*)ctx->irq_frame;
                        f.depth = ctx->host_depth;
                        f.image_id = ctx->image_id;
                        ctx->irq_frame = &f;
                    }
                    if (setjmp(f.env) == 0) {
                        vf(ctx);
                    } else {
                        /* iret fired deeper: registers restored, pc = srr0 */
                        ctx->host_depth = f.depth;
                        ctx->image_id = f.image_id;
                        g_spu_trampoline_fn = spu_indirect_branch;
                        SPU_DRAIN_POP_IRQ();
                    }
                    continue;
                }
            }
            fn(ctx);
        }
        if ((ctx->pc & SPU_LS_MASK) == (return_pc & SPU_LS_MASK)) {
            SPU_DRAIN_POP_IRQ();
            return;
        }
        {
            uint32_t pc = ctx->pc & SPU_LS_MASK;
            /* Same resolution order as spu_indirect_branch (co-resident code
             * regions first). Checking only the overlay and the base image
             * missed policy-module code: the Wws_Job stall handler rejoining
             * its lifted loop at 0xA60 out of the interpreter landed here,
             * found nothing, and the restart below threw away every host
             * frame -- including the job the interrupt was taken in. */
            extern spu_drain_fn spu_lifted_lookup(const spu_context*, uint32_t);
            spu_drain_fn fn = spu_lifted_lookup(ctx, pc);
            /* gated (SPU_INTERP_IMG): code of a listed image -- redispatch it
             * here like a lifted entry; spu_indirect_branch interprets it */
            if (fn || g_spu_lookup_gated) {
                /* volatile: this loop setjmp()s, and a plain static the compiler
                 * kept in a register across it was rolled back by every longjmp
                 * -- the "first 8" cap printed 700k lines in two minutes. */
                { static volatile int _n = 0; if (_n++ < 8)
                    fprintf(stderr, "[spu] drain-resume return_pc=0x%05X at lifted entry 0x%05X img=%d depth=%d ovl=%d\n",
                            (unsigned)(return_pc & SPU_LS_MASK), pc, ctx->image_id, ctx->host_depth,
                            (int)ctx->resident_ovl); }
                SPU_FLOW_NOTE(ctx, 'X');
                { static SPU_THREAD_LOCAL uint32_t s_hw;
                  if (ctx->host_depth > s_hw + 3) { s_hw = ctx->host_depth;
                      fprintf(stderr, "[spu] depth high-water %u: drain-resume return_pc=0x%05X"
                              " at 0x%05X img=%d lr=0x%05X\n", ctx->host_depth,
                              (unsigned)(return_pc & SPU_LS_MASK), pc, ctx->image_id,
                              ctx->gpr[0]._u32[0] & SPU_LS_MASK); } }
                g_spu_trampoline_fn = spu_indirect_branch;
                continue;
            }
        }
        {
            extern void spu_restart_dispatch(spu_context*);
            SPU_DRAIN_POP_IRQ();
            spu_restart_dispatch(ctx);
            return;
        }
    }
#undef SPU_DRAIN_POP_IRQ
}
