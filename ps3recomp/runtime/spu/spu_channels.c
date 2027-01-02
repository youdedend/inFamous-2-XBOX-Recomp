/*
 * ps3recomp - SPU channel + indirect-branch runtime glue
 *
 * Implements the externs the SPU lifter (tools/spu_lifter.py) emits:
 *   - spu_rdch / spu_rchcnt / spu_wrch : SPU channel access. MFC channels are
 *     routed to the DMA engine (spu_dma.h); mailboxes, signal notification,
 *     events and the decrementer use the spu_context channel fields.
 *   - spu_indirect_branch : resolves ctx->pc to a lifted spu_func_* via a
 *     registry that generated code populates by calling spu_recomp_register().
 *
 * The MFC engine state is kept per spu_context here (spu_context.h does not
 * embed one), in a small lazily-populated registry.
 */

#include "spu_dma.h"
#include "spu_coherency.h" /* lock-line lock + PPU-write coherence bitmap */
#include "spu_helpers.h"   /* spu_splat_u32 / spu_ls_read128 (SMC microstep) */
#include "spu_lockstep.h"
#include "spu_interp.h"    /* spu_lifted_fn / spu_lifted_lookup -- defined below */
#include "../savestate/ss_core.h"   /* save-state SPU hold points */
#include "../savestate/ss_state.h"  /* save state: SPUC's part, its field list (end of this file) */
#include "../syscalls/wait_events.h"   /* WAIT_EVENTS: wev_note on line commits */
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <setjmp.h>
#ifndef _WIN32
#include <sched.h>   /* sched_yield */
#endif
#include <time.h>
#include "../platform/win32_compat.h"
#include "../platform/guest_clock.h"   /* the one guest clock: the decrementers (save states M4c) */
static void spu_jobhist_note(int img);   /* SPU_JOBHIST (below) */

#ifdef __cplusplus
extern "C" {
#endif

/* The SPU decrementer ticks at the PS3 timebase, 79.8 MHz -- the same clock
 * sys_time_get_timebase_frequency reports to the PPU. Titles calibrate real
 * delays against it, so the rate has to be right, not merely non-zero. */
#define SPU_DECREMENTER_HZ  79800000ull

#ifdef _WIN32
/* A QueryPerformanceCounter value as spu_host_ns reports it. Split the divide
 * to keep the multiply from overflowing: QPC counters are large enough that
 * (count * 1e9) wraps a u64 within hours of uptime. */
static uint64_t spu_qpc_ns(uint64_t c, uint64_t f)
{
    return (c / f) * 1000000000ull + (c % f) * 1000000000ull / f;
}
#endif

/* The SPU decrementers' clock: the one guest clock (runtime/platform/
 * guest_clock.h; save states M4c) -- it stands still across a save, and a
 * load re-anchors every context's decrementer on it (SPUC). */
static uint64_t spu_host_ns(void)
{
#ifdef _WIN32
    static LARGE_INTEGER s_freq;
    if (!s_freq.QuadPart) QueryPerformanceFrequency(&s_freq);
    return spu_qpc_ns((uint64_t)ps3_guest_qpc(), (uint64_t)s_freq.QuadPart);
#else
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (uint64_t)ts.tv_sec * 1000000000ull + (uint64_t)ts.tv_nsec;
#endif
}

/* Decrementer ticks between two spu_host_ns instants, dilated like every
 * guest clock (GUEST_TIME_SCALE, sys_timer.c). SPU_RdDec counts down by it,
 * and the save state records each decrementer as the value a read would
 * return now (SPUC). Whole seconds and the remainder apart: elapsed * 79.8e6
 * wraps a u64 after 231 s, and every long-lived context (policy modules, SPU
 * threads) then saw its decrementer jump back ~16 s every 231 s. */
static uint32_t spu_dec_ticks(uint64_t base_ns, uint64_t now_ns)
{
    extern uint64_t ps3_guest_dilate_ns(uint64_t a, uint64_t b);   /* GUEST_TIME_SCALE (sys_timer.c) */
    const uint64_t elapsed = ps3_guest_dilate_ns(base_ns, now_ns);
    return (uint32_t)((elapsed / 1000000000ull) * SPU_DECREMENTER_HZ
                      + (elapsed % 1000000000ull) * SPU_DECREMENTER_HZ / 1000000000ull);
}

/* ---------------------------------------------------------------------------
 * Clean SPU job abort (longjmp). The `br .` halt idiom and other terminal
 * spins can't be escaped by setting a status flag (lifted code never checks
 * it), so spu_halt() longjmps back to spu_run_with_halt() in the dispatcher.
 * -----------------------------------------------------------------------*/
#if defined(_MSC_VER)
#  define SPU_TLS __declspec(thread)
#else
#  define SPU_TLS __thread
#endif
/* Called after an SPU atomic commits a 128-byte line, with the lock-line lock
 * released. cellSpurs sets it so a PPU blocked in cellSpursEventFlagWait wakes
 * when a task sets the flag, instead of on its next 2 ms poll. */
void (*g_spu_line_commit_hook)(uint32_t line) = 0;
/* SPU_LS_WATCH=0x1BE80[,0x927D80...]: watch up to 4 16-byte LS lines (reads
 * and writes) in every SPU image. See spu_ls_watch_hit2 for the fast path. */
#define SPU_WATCH_MAX 4
int g_spu_ls_watch_n = -1;
static unsigned s_spu_ls_watch[SPU_WATCH_MAX];
unsigned* spu_ls_watch_list(int* out_n)
{
    if (g_spu_ls_watch_n < 0) {
        int n = 0; const char* e = getenv("SPU_LS_WATCH");
        while (e && *e && n < SPU_WATCH_MAX) {
            s_spu_ls_watch[n++] = (unsigned)strtoul(e, (char**)&e, 0) & ~0xFu;
            while (*e == ',' || *e == ' ') e++;
        }
        g_spu_ls_watch_n = n;
    }
    *out_n = g_spu_ls_watch_n;
    return s_spu_ls_watch;
}
void spu_ls_watch_slow(uint32_t lsa, int is_write, const uint8_t* p, uint32_t pc, uint32_t lr)
{
    int n; spu_ls_watch_list(&n);
    if (!n) return;
    uint32_t a = lsa & (SPU_LS_MASK & ~0xFu);
    for (int i = 0; i < g_spu_ls_watch_n; i++) {
        if (s_spu_ls_watch[i] == a) {
            fprintf(stderr, "[spu-watch %s 0x%05X pc=0x%05X lr=0x%05X] "
                "%02X%02X%02X%02X %02X%02X%02X%02X %02X%02X%02X%02X %02X%02X%02X%02X\n",
                is_write ? "WR" : "rd", a, pc, lr,
                p[0],p[1],p[2],p[3], p[4],p[5],p[6],p[7],
                p[8],p[9],p[10],p[11], p[12],p[13],p[14],p[15]);
            fflush(stderr);
            break;
        }
    }
}

static SPU_TLS jmp_buf s_spu_halt_env;
static SPU_TLS int     s_spu_halt_armed = 0;
/* The next spu_run_with_halt on this thread is a save-state load's resume
 * (spu_run_resumed, M4c): the context is a restored one, mid-run. */
static SPU_TLS int     s_spu_resume_run = 0;

/* A non-local return replaces the old host call chain without changing
 * any architectural registers, local store, or pending guest work. */
void spu_restart_dispatch(spu_context* ctx)
{
    SPU_FLOW_NOTE(ctx, 'R');
    g_spu_trampoline_fn = 0;
    if (s_spu_halt_armed) longjmp(s_spu_halt_env, 2);
    fprintf(stderr, "[spu] non-local return outside execution driver at 0x%05X\n", ctx->pc);
    ctx->status = SPU_STATUS_STOPPED_BY_HALT;
}

/* SPU->PPU outbound-mailbox delivery hook. The SPU writing WrOutMbox /
 * WrOutIntrMbox must wake PPU code blocked on the SPURS event queue bound to
 * the SPU thread group (e.g. cellSpursInitialize). lv2_register.c installs a
 * handler that maps spu_group_id -> connected event queue and pushes an event.
 * NULL until installed (plain SPU jobs with no PPU listener stay a no-op). */
int (*g_spu_user_event_hook)(spu_context*, uint32_t) = NULL;
void (*g_spu_out_mbox_hook)(uint32_t group_id, uint32_t spu_id,
                            int is_intr, uint32_t value) = 0;

/* Every MFC PUT an SPU completes, if anyone is listening. Installed by the GCM
 * layer (libs/video/cellGcmSys.c), which needs it to find the RSX pushbuffer:
 * a title whose SPUs build the command stream never tells libgcm where that
 * stream is, so the only evidence is the DMA that writes it. NULL until
 * installed, so a title with no SPU-built FIFO pays nothing. */
void (*g_spu_put_hook)(uint32_t ea, uint32_t size) = 0;
/* Every MFC GET (and GET list element) an SPU completes, and every input a
 * host-staged SPURS job is given (spurs_job.c), with the image the SPU runs
 * (spu_context.image_id) and the local-store bytes it just landed in, which
 * the hook may rewrite: the renderer's resolution scaling installs one while a
 * scaled factor is active, to give Edge Geometry jobs the host sample grid
 * (rsx_rs_edge_vp_patch). A raw SPU's local store is guest memory: not
 * reported. NULL otherwise, so an unscaled run pays one load per GET. */
void (*g_spu_get_hook)(int image_id, uint32_t ea, uint8_t* ls, uint32_t size) = 0;

void spu_halt(spu_context* ctx)
{
    /* Register/context dump at halt-asserts: the WWS job's parameter guard
     * (heqi 0x1650 in job_wws_7BD900) checks (r12 bit0) & (r9 16-aligned) &
     * (r15 != 0) -- job descriptor/ABI values our execute path must supply.
     * Dump the low registers + the job's parameter area so a firing assert
     * names exactly which input is wrong. */
    { static int _n = 0;
      if (_n < 6 && ctx->status == SPU_STATUS_STOPPED_BY_HALT) { _n++;
        fprintf(stderr, "[spu-halt] img=%d pc=0x%05X regs:", ctx->image_id,
                ctx->pc & SPU_LS_MASK);
        for (int r = 3; r <= 16; r++)
            fprintf(stderr, " r%d=%08X", r, ctx->gpr[r]._u32[0]);
        fprintf(stderr, " r80=%08X r85=%08X\n",
                ctx->gpr[80]._u32[0], ctx->gpr[85]._u32[0]);
        fflush(stderr);
      } }
    if (s_spu_halt_armed) { s_spu_halt_armed = 0; longjmp(s_spu_halt_env, 1); }
}

/* Diagnostic: dump the taskset-policy scheduler's working tables (LS 0x2700..)
 * at func_00000E60 entry, to reverse why it computes "no runnable task". Env
 * YDKJ_E60. Called from the lifted taskset policy. */
void spu_dbg_e60(spu_context* ctx)
{
    static int s_e = -1; if (s_e < 0) s_e = getenv("YDKJ_E60") ? 1 : 0;
    if (!s_e) return;
    static int _d = 0; if (_d++ >= 6) return;
    const uint8_t* L = ctx->ls;
    #define RD(o) (((uint32_t)L[(o)]<<24)|((uint32_t)L[(o)+1]<<16)|((uint32_t)L[(o)+2]<<8)|L[(o)+3])
    fprintf(stderr, "[E60] r20=%08X r24=%08X | run2700=%08X ready2710=%08X pend2720=%08X en2730=%08X sig2740=%08X wait2750=%08X x2770=%08X\n",
            ctx->gpr[20]._u32[0], ctx->gpr[24]._u32[0],
            RD(0x2700), RD(0x2710), RD(0x2720), RD(0x2730), RD(0x2740), RD(0x2750), RD(0x2770));
    #undef RD
    fflush(stderr);
}

/* SPU `stop` / stop-and-signal. A real SPU stop HALTS the core; the previous
 * lifted emission only did `status=...; return;`, which unwound ONE frame and
 * let the caller's service loop keep running -- so a SPURS policy doing
 * stop-and-signal in a loop spun millions of times instead of yielding. Halt the
 * host SPU thread (longjmp to spu_run_with_halt) so the job stops AT the stop,
 * with ctx->status + the outbound mailbox value available for the dispatcher to
 * service. Env YDKJ_STOP_NOHALT restores the old (looping) behavior for A/B. */
void spu_stop(spu_context* ctx)
{
    /* A lifted `stop` sets status and RETURNS to its caller -- for a SPURS
     * policy this is stop-and-signal: it returns up into the kernel/policy
     * service loop, which continues (i.e. the SPU "resumes" past the stop). That
     * resume-by-return behavior is correct; the previous spin was caused by the
     * lack of (a) a PPU listener for the outbound mailbox and (b) mailbox
     * backpressure -- both handled in the channel write path, not here. So by
     * default DO NOT halt. Env YDKJ_STOP_HALT forces a hard halt (longjmp) for
     * A/B experiments (it makes the kernel terminate, which the game restarts). */
    static int s_halt = -1;
    if (s_halt < 0) s_halt = getenv("YDKJ_STOP_HALT") ? 1 : 0;
    ctx->status = SPU_STATUS_STOPPED_BY_STOP;
    if (s_halt) spu_halt(ctx);
}

/* lv2's half of sys_spu_thread_receive_event (stop 0x110) and
 * sys_spu_thread_tryreceive_event (stop 0x111). The SPU has named an SPU
 * queue number in its outbound mailbox; take the PPU event queue bound to it
 * with sys_spu_thread_bind_queue, wait for an event (0x110) or just look
 * (0x111), and answer through the inbound mailbox the way lv2 does:
 * {CELL_OK, data1, data2, data3}, or a single error word (CELL_EINVAL when
 * nothing is bound, CELL_EBUSY when a try finds the queue empty). Returns 1
 * when the stop was serviced and the SPU should continue after it, 0 to leave
 * the stop to spu_stop. Lifted code calls this for those two codes only. */
int spu_service_stop(spu_context* ctx)
{
    const uint32_t code = ctx->stop_code;
    if (code != 0x110u && code != 0x111u) return 0;
    if (ctx->ch_out_mbox.count == 0) return 0;          /* no queue named */
    typedef struct { uint64_t source, data1, data2, data3; } evt_t;
    extern uint32_t lv2_spu_bound_queue(const void* sctx, uint32_t spuq_num);
    extern int sys_event_queue_receive_for_spu(uint32_t queue_id, int block, void* out);
    const uint32_t spuq_num = spu_channel_read(&ctx->ch_out_mbox);
    const uint32_t q = lv2_spu_bound_queue(ctx, spuq_num);
    ctx->rcv_evt_i = 0;
    if (!q) {
        ctx->rcv_evt[0] = 0x80010002u;                   /* CELL_EINVAL */
        ctx->rcv_evt_n = 1;
    } else {
        evt_t e;
        int rc = sys_event_queue_receive_for_spu(q, code == 0x110u, &e);
        if (rc == 0) {
            ctx->rcv_evt[0] = 0;                         /* CELL_OK */
            ctx->rcv_evt[1] = (uint32_t)e.data1;
            ctx->rcv_evt[2] = (uint32_t)e.data2;
            ctx->rcv_evt[3] = (uint32_t)e.data3;
            ctx->rcv_evt_n = 4;
        } else {
            ctx->rcv_evt[0] = rc == 1 ? 0x8001000Au : (uint32_t)rc;   /* CELL_EBUSY */
            ctx->rcv_evt_n = 1;
        }
    }
    { static int _n = 0; if (_n++ < 8)
        fprintf(stderr, "[spu] stop 0x%X: spuq_num=0x%X -> queue %u, reply 0x%08X (%d word%s)\n",
                code, spuq_num, q, ctx->rcv_evt[0], ctx->rcv_evt_n,
                ctx->rcv_evt_n == 1 ? "" : "s"); }
    ctx->status = SPU_STATUS_RUNNING;
    return 1;
}

/* Run a lifted SPU entry with a halt landing pad. Returns 1 if the job halted
 * (via spu_halt), 0 if it returned normally. */
int spu_run_with_halt(void (*entry)(spu_context*), spu_context* ctx)
{
    int halted = 0;
    const unsigned outer_csr = spu_host_fp_enter();   /* the MXCSR mode the lifted helpers were built for */
    /* Job-args probe: image-1 (the WWS job binary) entries arrive at the crt
     * with r3/r4 zeroed in SOME runs while the jm2 runner sets them -- count
     * and stamp every image-1 run here to find the argless caller. */
    if (ctx->image_id == 1) {
        static int _n = 0;
        if (_n < 12) { _n++;
            fprintf(stderr, "[rwh] #%d img=1 ctx=%p r3=%08X r4=%08X entry=%p\n",
                    _n, (void*)ctx, ctx->gpr[3]._u32[0], ctx->gpr[4]._u32[0],
                    (void*)entry);
            fflush(stderr); }
    }
    /* Also discard any saved register file keyed to this context pointer:
     * contexts are stack locals, so the address recurs and a stale save from
     * an earlier run would be restored over this job's arguments. */
    /* A save-state load's resume (spu_run_resumed) keeps both: the context
     * is the snapshot's, mid-run -- its interrupt state and step count are
     * its own, not a stale run's. */
    if (!s_spu_resume_run) {
        { extern void spu_irq_regs_forget(spu_context*); spu_irq_regs_forget(ctx); }
        ctx->steps = 0;   /* fresh run: step 0 is the entry */
    }
    s_spu_resume_run = 0;
    /* The host stack is empty here by definition, so no lifted caller frame
     * is live. A persistent context (a SPURS policy module re-entered every
     * scheduling quantum) otherwise carries the depth its last quantum
     * halted at: two frames per quantum for an idle job manager, and the
     * recursion guard halted the SPU at 2000 after a few minutes of idling. */
    ctx->host_depth = 0;
    ctx->irq_frame = 0;
    ctx->drain_ret_pc = 0;
    ctx->ib_dep = 0;    /* no drain loop is running a transfer (spu_ib_inline) */
    /* Nest-safe: a job run synchronously from inside another SPU's execution
     * re-enters here on the same host thread. The halt target is per-thread,
     * so save the outer one and put it back on the way out -- otherwise the
     * outer run's next halt longjmps into this (by then dead) frame, and a
     * stack-local job context skips its coherency unregister (GH3: crashes in
     * spu_coh_notify_write on a freed stack). */
    jmp_buf outer_env; const int outer_armed = s_spu_halt_armed;
    if (outer_armed) memcpy(outer_env, s_spu_halt_env, sizeof(jmp_buf));
    /* An interpreter run that longjmps out (halt / restart) never resets the
     * interrupt-break flag it set: start clean, restore the caller's on exit. */
    const int outer_irqb = g_spu_interp_irq_break;
    g_spu_interp_irq_break = 0;
    s_spu_halt_armed = 1;
    g_spu_trampoline_fn = 0;                        /* no stale transfer pending */
    /* Lockstep gate (env SPU_LOCKSTEP, default off): join the round-robin
     * ring and BLOCK until this ctx holds the run token, so only one lifted SPU
     * executes at a time. No-op when unarmed. The thread-local halt env above
     * makes a token pause/resume mid-run safe. */
    yz_lockstep_register(ctx);
    switch (setjmp(s_spu_halt_env)) {
    case 1:
        halted = 1;
        g_spu_trampoline_fn = 0;
        break;
    case 2:
        /* A one-way guest stack reset invalidates every lifted host caller.
         * Re-enter its target with the same guest state on the driver stack. */
        ctx->host_depth = 0;
        g_spu_interp_irq_break = 0;   /* the interpreter frames that set it are gone */
        g_spu_trampoline_fn = 0;
        /* The IRQ frame and drain return point lived in the host frames just
         * discarded; an iret must not longjmp into that dead stack. */
        ctx->irq_frame = 0;
        ctx->drain_ret_pc = 0;
        ctx->ib_dep = 0;
        spu_indirect_branch(ctx);
        ctx->ib_dep = 1;    /* the SPU_DRAIN below runs the transfers now */
        SPU_DRAIN(ctx);
        break;
    default:
        /* SPU_DRAIN trampoline model: the top-level entry runs until its first
         * cross-function tail transfer, which sets g_spu_trampoline_fn and
         * returns; the drain loop re-enters each queued target until the SPU
         * halts (stop -> longjmp) or the trampoline empties. Nested brsl/bisl
         * calls drain inside their own call brackets (see the lifter). */
        entry(ctx);
        { static int _e = 0;
          if (getenv("SPU_ARGWATCH") && _e < 8) { _e++;
              fprintf(stderr, "[argwatch] after entry(): img=%d pc=0x%05X "
                      "r2=0x%08X r3=0x%08X r4=0x%08X\n", ctx->image_id,
                      (uint32_t)ctx->pc & SPU_LS_MASK, ctx->gpr[2]._u32[0],
                      ctx->gpr[3]._u32[0], ctx->gpr[4]._u32[0]);
              fflush(stderr); } }
        ctx->ib_dep = 1;
        SPU_DRAIN(ctx);
    }
    ctx->ib_dep = 0;    /* lifted code run on ctx outside a run is in no drain loop */
    yz_lockstep_unregister(ctx);   /* leave the ring; hand the token onward */
    s_spu_halt_armed = outer_armed;
    if (outer_armed) memcpy(s_spu_halt_env, outer_env, sizeof(jmp_buf));
    g_spu_interp_irq_break = outer_irqb;
    spu_host_fp_leave(outer_csr);
    return halted;
}

/* A save-state load's resume of a lifted SPU thread (M4c; engine design 4.3
 * step 5): the restored context run from ctx->pc -- spu_run_with_halt with
 * its interrupt state (irq_saved, the saved register file) and step count
 * kept; host_depth, the IRQ frame and the drain return point start empty as
 * for any run (the host frames they belonged to are gone). Returns as
 * spu_run_with_halt does. */
int spu_run_resumed(spu_context* ctx)
{
    s_spu_resume_run = 1;
    return spu_run_with_halt(spu_indirect_branch, ctx);
}

/* ===========================================================================
 * Per-context MFC engine registry
 *
 * One MFC engine per live SPU context, in a small table. A thread group starts
 * all of its threads at once and each one arrives here on its first DMA, so the
 * table is written concurrently by as many host threads as the group has.
 *
 * Two rules keep that safe without putting a lock on the lookup, which every
 * MFC channel access goes through:
 *
 *   - A slot's owner field is written only by the thread that owns the context
 *     in it: the claim below, and the release when that context is done. Every
 *     reader is comparing the field against ITS OWN context pointer, so a read
 *     that races a claim either matches (its own slot, which only it can have
 *     written) or does not, and can never be handed another context's engine.
 *   - Choosing which free slot to claim is done under a lock. It used to be a
 *     scan followed by a store, and two threads that scanned before either
 *     stored both took the same slot and then shared one engine's queue and tag
 *     state -- one SPU's tag wait satisfied by the other SPU's transfer.
 * ===========================================================================*/
#define SPU_MAX_CONTEXTS 8

/* The owners and the engines are kept apart, and each engine has cache lines
 * of its own. As one array of {owner, engine} pairs, slot i+1's owner pointer
 * shared a line with slot i's tag_completed -- which slot i's SPU thread
 * rewrites on every DMA -- so every MFC channel access by the SPUs in the
 * later slots, all of which scan the owners from slot 0, missed the cache
 * once per slot it passed. The owners are now one read-mostly line (written
 * only at claim and release) and each engine starts a fresh line. */
static __attribute__((aligned(64))) spu_context* volatile s_mfc_owner[SPU_MAX_CONTEXTS];
typedef struct {
    __attribute__((aligned(64))) mfc_engine mfc;
} spu_mfc_slot;
static spu_mfc_slot s_mfc_slots[SPU_MAX_CONTEXTS];
static SRWLOCK      s_mfc_claim_lock = SRWLOCK_INIT;
/* The engine every context past the eighth shares (mfc_for, below). At file
 * scope so the save state can read it: a context with no slot of its own is
 * served by this one once no slot is free (SPUC, spuc_mfc_peek). */
static mfc_engine   s_mfc_fallback;
static int          s_mfc_fallback_init = 0;

static mfc_engine* mfc_for(spu_context* ctx)
{
    for (int i = 0; i < SPU_MAX_CONTEXTS; i++)
        if (s_mfc_owner[i] == ctx)
            return &s_mfc_slots[i].mfc;

    /* No slot yet: take one. The engine is initialized before the slot is
     * published, so it is never visible to anyone in a half-reset state. */
    mfc_engine* e = NULL;
    AcquireSRWLockExclusive(&s_mfc_claim_lock);
    for (int i = 0; i < SPU_MAX_CONTEXTS && !e; i++) {
        if (s_mfc_owner[i] != NULL) continue;
        mfc_engine_init(&s_mfc_slots[i].mfc);
        s_mfc_owner[i] = ctx;
        e = &s_mfc_slots[i].mfc;
    }
    if (!e) {
        /* Out of slots: fall back to a shared engine (correct for single-SPU).
         * Reachable only with more than SPU_MAX_CONTEXTS contexts running at
         * the same time, which is more SPUs than the machine has -- and the
         * sharing is silent, so say it once. Its one-time init is inside the
         * lock as well, or two threads arriving together would each memset an
         * engine the other is already using. */
        if (!s_mfc_fallback_init) {
            mfc_engine_init(&s_mfc_fallback);
            s_mfc_fallback_init = 1;
            fprintf(stderr, "[SPU] more than %d contexts hold an MFC engine at "
                    "once; the rest share one\n", SPU_MAX_CONTEXTS);
            fflush(stderr);
        }
        e = &s_mfc_fallback;
    }
    ReleaseSRWLockExclusive(&s_mfc_claim_lock);
    return e;
}

/* Give the slot `ctx` holds back to the table, called when its context is done.
 * Slots used to be claimed and never released, so a title with more SPU
 * contexts over its life than there are slots ran the rest of them on the
 * shared fallback engine -- and by then it is not a fresh engine but whatever
 * tag and queue state the previous owners left in it.
 *
 * Only the owner calls this, and only after its SPU has stopped, so the engine
 * is idle. The next claimant re-initializes it. A context that never issued a
 * DMA holds no slot and this is a scan that finds nothing. */
void spu_mfc_release(spu_context* ctx)
{
    if (!ctx) return;
    AcquireSRWLockExclusive(&s_mfc_claim_lock);
    for (int i = 0; i < SPU_MAX_CONTEXTS; i++) {
        if (s_mfc_owner[i] != ctx) continue;
        s_mfc_owner[i] = NULL;
        break;
    }
    ReleaseSRWLockExclusive(&s_mfc_claim_lock);
}

/* ===========================================================================
 * Atomic reservation (GETLLAR / PUTLLC / PUTLLUC) -- real lock-line semantics
 *
 * Multiple SPU kernel threads (the SPURS workload runtime runs several SPUs on
 * one shared lock-free queue) issue GETLLAR/PUTLLC on the SAME 128-byte lines.
 * Without honoring the reservation, two SPUs both "claim" the same slot and the
 * queue corrupts (observed: the 2nd claim returns garbage [1,1,1,1] -> the SPU
 * traps). PUTLLC must FAIL when the line changed since GETLLAR. We implement the
 * compare-and-swap under one global lock across all SPU host threads.
 * ===========================================================================*/
extern uint8_t* vm_base;

/* The spinlock guarding all atomic line ops now lives in spu_coherency.c as
 * spu_lockline_lock/unlock. It used to be a file-static here, which serialized
 * SPU against SPU but left the PPU free to store into a line in the middle of
 * a PUTLLC's compare-and-commit -- the update the SPU was about to make would
 * be written over, and the SPU would never learn the line had changed. Same
 * lock, same critical sections, now shared with the PPU store paths. */

/* SPU_IDLEPROBE counters (reported from spu_rdch, see spu_idleprobe_tick). */
static volatile long long s_ip_getllar, s_ip_putllc_ok, s_ip_putllc_fail;
static int spu_idleprobe_on(void);
/* Who commits: (image, pc, line) of successful PUTLLCs, under the lock-line
 * lock (the PUTLLC path holds it), reported and cleared by the tick. */
static struct { int img; uint32_t pc, ea; unsigned n; } s_ip_who[64];
static void spu_idleprobe_who(const spu_context* ctx, uint32_t ea)
{
    int img = ctx->image_id;
    for (unsigned s = 0; s < 4; ++s)
        if (ctx->resident_code[s].image_id && ctx->pc >= ctx->resident_code[s].lsa &&
            ctx->pc - ctx->resident_code[s].lsa < ctx->resident_code[s].size)
            img = ctx->resident_code[s].image_id;
    if (ctx->resident_ovl && ctx->pc >= 0x4000) img = ctx->resident_ovl;
    uint32_t pc = ctx->pc & 0x3FFFF, line = ea & ~127u;
    int f = -1;
    for (int i = 0; i < 64; i++) {
        if (s_ip_who[i].n && s_ip_who[i].img == img && s_ip_who[i].pc == pc && s_ip_who[i].ea == line)
            { s_ip_who[i].n++; return; }
        if (!s_ip_who[i].n && f < 0) f = i;
    }
    if (f >= 0) { s_ip_who[f].img = img; s_ip_who[f].pc = pc; s_ip_who[f].ea = line; s_ip_who[f].n = 1; }
}

/* Total PUTLLC attempts (all SPUs). The PM flow trace (spurs_policy.c) reads
 * the delta across one policy run to find the run that performed a claim. */
volatile unsigned g_spu_putllc_count = 0;
/* PUTLLCs that hit the WATCHED sync line (g_barrier_sync_watch) -- isolates the
 * work-run on the stalled job queue from the dozen idle jobmanager instances. */
volatile unsigned g_spu_putllc_sync_hit = 0;

/* Lowest LS address treated as "not job code". Jobs load at 0 and
 * their stacks top out well below this; a branch at or above it with no
 * lifted code is a runaway, not a service call. */
#define SPU_JM2_KERNEL_BASE 0x15000u

/* Link-register value handed to a SPURS job so its final `bi $r0` lands
 * somewhere we recognise. The real job manager passes a return address into
 * itself; we have no manager, so we pass this and treat arriving here as job
 * completion. Chosen above the context/descriptor we park near the top of LS. */
#define SPU_JOB_RETURN_LS   0x3FF00u

/* Returns 1 if `cmd` is an atomic line op and was handled here, else 0.
 * Not inlined into spu_wrch_impl: its report buffers (SPU_ATOM_EA's 1 KB line
 * dump) gave every channel write a 1.3 KB frame, a stack cookie and a full
 * callee-saved spill. spu_wrch_impl tests spu_sbx_is_atomic() first, the same
 * four commands this classifies, so plain DMA never pays the call. */
#ifdef __AVX2__
#include <immintrin.h>
#endif

static inline int spu_line_eq128(const uint8_t* a, const uint8_t* b)
{
#ifdef __AVX2__
    __m256i d0 = _mm256_xor_si256(_mm256_loadu_si256((const __m256i*)(a + 0)),
                                  _mm256_loadu_si256((const __m256i*)(b + 0)));
    __m256i d1 = _mm256_xor_si256(_mm256_loadu_si256((const __m256i*)(a + 32)),
                                  _mm256_loadu_si256((const __m256i*)(b + 32)));
    __m256i d2 = _mm256_xor_si256(_mm256_loadu_si256((const __m256i*)(a + 64)),
                                  _mm256_loadu_si256((const __m256i*)(b + 64)));
    __m256i d3 = _mm256_xor_si256(_mm256_loadu_si256((const __m256i*)(a + 96)),
                                  _mm256_loadu_si256((const __m256i*)(b + 96)));
    __m256i acc = _mm256_or_si256(_mm256_or_si256(d0, d1), _mm256_or_si256(d2, d3));
    return _mm256_testz_si256(acc, acc) != 0;
#else
    return memcmp(a, b, MFC_ATOMIC_LINE) == 0;
#endif
}

static inline void spu_line_copy128_dual(uint8_t* dst1, uint8_t* dst2, const uint8_t* src)
{
#ifdef __AVX2__
    __m256i v0 = _mm256_loadu_si256((const __m256i*)(src + 0));
    __m256i v1 = _mm256_loadu_si256((const __m256i*)(src + 32));
    __m256i v2 = _mm256_loadu_si256((const __m256i*)(src + 64));
    __m256i v3 = _mm256_loadu_si256((const __m256i*)(src + 96));
    _mm256_storeu_si256((__m256i*)(dst1 + 0), v0);
    _mm256_storeu_si256((__m256i*)(dst1 + 32), v1);
    _mm256_storeu_si256((__m256i*)(dst1 + 64), v2);
    _mm256_storeu_si256((__m256i*)(dst1 + 96), v3);
    _mm256_storeu_si256((__m256i*)(dst2 + 0), v0);
    _mm256_storeu_si256((__m256i*)(dst2 + 32), v1);
    _mm256_storeu_si256((__m256i*)(dst2 + 64), v2);
    _mm256_storeu_si256((__m256i*)(dst2 + 96), v3);
#else
    memcpy(dst1, src, MFC_ATOMIC_LINE);
    memcpy(dst2, dst1, MFC_ATOMIC_LINE);
#endif
}

static __attribute__((noinline)) int spu_mfc_atomic(spu_context* ctx, uint32_t cmd)
{
    /* Classify FIRST. Every MFC_Cmd write lands here, and only the switch at
     * the bottom used to filter -- so the uncommitted-EA guard below reported
     * ORDINARY DMA as `[spu-atomic]`. A plain put (0x20) to a garbage EA read
     * as an atomic spin, which is a genuinely misleading place to start
     * debugging from. Non-atomic commands belong to the DMA engine. */
    if (cmd != MFC_GETLLAR_CMD && cmd != MFC_PUTLLC_CMD &&
        cmd != MFC_PUTLLUC_CMD && cmd != MFC_PUTQLLUC_CMD)
        return 0;

    uint32_t ea  = ctx->mfc_eal & ~(uint32_t)(MFC_ATOMIC_LINE - 1);
    uint32_t lsa = ctx->mfc_lsa & SPU_LS_MASK;
    uint8_t* ls  = &ctx->ls[lsa];
    uint8_t* mem = vm_base + ea;

    { static int s_t = -1; if (s_t < 0) s_t = getenv("SPU_POLLTRACE") ? 1 : 0;
      if (s_t) { static uint64_t s_n = 0; static uint32_t s_lastea = 0;
        if ((++s_n % 2000000) == 0 || ea != s_lastea) {
          if ((s_n % 2000000) == 0)
            fprintf(stderr, "[atomcnt] %llu atomic ops; last cmd=0x%X ea=0x%08X\n",
                    (unsigned long long)s_n, cmd, ea);
          s_lastea = ea; } } }
    /* SPU_ATOMTRACE=1 keeps the old 40-line cap; =<N> raises it. A busy image
     * (FMOD) exhausts 40 before a quieter one issues its first atomic, which
     * reads as "that image never does atomics" when it simply never got a line. */
    { static int s_at = -1;
      if (s_at < 0) { const char* e = getenv("SPU_ATOMTRACE");
                      int v = e ? atoi(e) : 0; s_at = e ? (v > 1 ? v : 40) : 0; }
      if (s_at) { static int _a=0; if (_a++ < s_at)
        fprintf(stderr, "[atom] cmd=0x%02X ea=0x%08X (img=%d)\n", cmd, ea, ctx->image_id); } }
    /* cri task (img22) atomic on the taskset: dump the loaded bitset line so we can
     * see if the task reads MY taskset (0x4005E000) with my READY bit, or elsewhere. */
    { static int s_ct=-1; if(s_ct<0) s_ct=getenv("SPU_ATOMTRACE")?1:0;
      if(s_ct && ctx->image_id==22 && cmd==0xD0 && mfc_ea_range_committed(ea,16)) {
        static int _c=0; if(_c++<24){
          uint8_t* m=vm_base+ea;
          #define BW(o) (((uint32_t)m[o]<<24)|((uint32_t)m[o+1]<<16)|((uint32_t)m[o+2]<<8)|m[o+3])
          fprintf(stderr,"[cri-atom] GETLLAR ea=0x%08X line[0..0x30]: %08X %08X %08X %08X | %08X %08X %08X %08X | %08X %08X %08X %08X\n",
            ea, BW(0),BW(4),BW(8),BW(0xC), BW(0x10),BW(0x14),BW(0x18),BW(0x1C), BW(0x20),BW(0x24),BW(0x28),BW(0x2C));
          #undef BW
        } } }
    /* YDKJ_CRI_R4: dump the CellSpursTaskset bitsets when the policy atomically
     * touches my taskset (0x0F000000), to watch the task-activation state machine
     * (why task0 isn't selected+first-run). running@0 ready@0x10 pending@0x20
     * enabled@0x30 signalled@0x40 waiting@0x50 (each 16B; word0 = MSB, task0=bit127). */
    { static int s_td = -1; if (s_td < 0) s_td = (getenv("YDKJ_CRI_CHAIN") && getenv("SPU_ATOMTRACE")) ? 1 : 0;
      if (s_td && ea >= 0x0F000000u && ea < 0x0F001900u) {
        extern uint8_t* vm_base;
        static int _t=0; if (vm_base && _t++ < 24) {
            uint8_t* t = vm_base + 0x0F000000u;
            #define TW(o) (((uint32_t)t[o]<<24)|((uint32_t)t[o+1]<<16)|((uint32_t)t[o+2]<<8)|t[o+3])
            fprintf(stderr, "[tset] %s run=%08X rdy=%08X pnd=%08X ena=%08X sig=%08X wait=%08X | wid=%08X last=%02X\n",
                    cmd==0xD0?"GET":cmd==0xB4?"PUT":"?", TW(0x00), TW(0x10), TW(0x20), TW(0x30), TW(0x40), TW(0x50), TW(0x74), t[0x73]);
            #undef TW
        }
      } }

    /* Guard atomic line ops against an uncommitted/garbage EA (e.g. a SPURS
     * policy computing a lock-line address from an incomplete instance context).
     * Same rationale as the DMA EA guard: a bad guest atomic must not segfault
     * the host. GETLLAR returns a zeroed line (no reservation); PUTLLC fails. */
    if (!mfc_ea_range_committed(ea, MFC_ATOMIC_LINE)) {
        static int s_w = 0;
        if (s_w++ < 16)
            fprintf(stderr, "[spu-atomic] cmd=0x%X ea=0x%08X pc=0x%05X img=%d uncommitted -- skipped\n",
                    cmd, ea, (uint32_t)ctx->pc & SPU_LS_MASK, ctx->image_id);
        if (cmd == MFC_GETLLAR_CMD) {
            memset(ls, 0, MFC_ATOMIC_LINE);
            ctx->resv_ea = ea; ctx->resv_valid = 0; ctx->atomic_stat = 4;
        } else {
            ctx->atomic_stat = 1;   /* PUTLLC failure (line "moved") */
        }
        return 1;
    }

    /* SPU_ATOM_EA=<hex>: log every lock-line atomic touching that EA`s 128B line.
     * SPU_ATOM_FULL=1 additionally dumps 32 bytes of the line before and after.
     *
     * Built into ONE buffer and written with a single fprintf: several SPU host
     * threads and the PPU all write stderr, so a dump split across many fprintf
     * calls comes out shredded and unreadable exactly when it matters. */
    { static int s_ae = -1; static uint32_t s_aea;
      if (s_ae < 0) { const char* e = getenv("SPU_ATOM_EA");
        s_aea = e ? (uint32_t)strtoul(e, 0, 16) & ~127u : 0; s_ae = s_aea ? 1 : 0;
        if (s_ae == 1) { extern uint32_t g_barrier_sync_watch;
            g_barrier_sync_watch = s_aea; } /* arm PUTLLC OK/FAIL verdict log */ }
      if (s_ae == 1 && ((uint32_t)ea & ~127u) == s_aea) {
          static int _n = 0, s_cap = -1;
          /* SPU_ATOM_EA_MAX=<n>: lines to print (default 48, 0 = unlimited). */
          if (s_cap < 0) { const char* m = getenv("SPU_ATOM_EA_MAX"); s_cap = m ? atoi(m) : 48; }
          if (!s_cap || _n++ < s_cap) {
              extern uint8_t* vm_base;
              const uint8_t* r = vm_base + ((uint32_t)ea & ~127u);
              static int s_af = -1;
              if (s_af < 0) { const char* f = getenv("SPU_ATOM_FULL"); s_af = f ? (atoi(f) > 1 ? 2 : 1) : 0; }
              char buf[1024]; int p = 0;
              /* lr (gpr[0]) as well as pc: these atomics sit in generic helpers,
               * so pc names the HELPER and only lr names the real caller. */
              p += snprintf(buf + p, sizeof buf - p,
                            "[atom-ea] cmd=0x%X img=%d pc=0x%05X lr=0x%05X ea=0x%08X",
                            cmd, ctx->image_id, (uint32_t)ctx->pc & SPU_LS_MASK,
                            ctx->gpr[0]._u32[0] & SPU_LS_MASK, (uint32_t)ea);
              int nb = s_af == 2 ? 128 : s_af ? 64 : 8;   /* 64 covers +0x30 pendingRecv; =2 the whole line */
              p += snprintf(buf + p, sizeof buf - p, " RAM=");
              for (int i = 0; i < nb && p < (int)sizeof buf - 4; i++)
                  p += snprintf(buf + p, sizeof buf - p, "%02X%s", r[i],
                                (i % 4 == 3) ? " " : "");
              if (cmd == MFC_PUTLLC_CMD) {
                  p += snprintf(buf + p, sizeof buf - p, " STORE=");
                  for (int i = 0; i < nb && p < (int)sizeof buf - 4; i++)
                      p += snprintf(buf + p, sizeof buf - p, "%02X%s", ls[i],
                                    (i % 4 == 3) ? " " : "");
              }
              fprintf(stderr, "%s\n", buf); fflush(stderr);
          }
      } }
    /* Bink sync-line atomic trace (armed by the PPU-side producer probe). */
    { extern uint32_t g_barrier_sync_watch;
      uint32_t b = g_barrier_sync_watch;
      if (b && ea >= (b & ~127u) && ea < ((b + 0xC0 + 127) & ~127u)) {
          static int _n = 0;
          if (_n++ < 64)
              fprintf(stderr, "[sync-atomic] %s img=%d pc=0x%05X ea=0x%08X\n",
                      cmd == MFC_GETLLAR_CMD ? "GETLLAR" :
                      cmd == MFC_PUTLLC_CMD ? "PUTLLC" : "PUTLLUC",
                      ctx->image_id, (uint32_t)ctx->pc, ea);
      } }
    switch (cmd) {
    case MFC_GETLLAR_CMD:
#ifdef _WIN32
        if (spu_idleprobe_on()) _InterlockedIncrement64(&s_ip_getllar);
#endif
        /* Lockstep tick: a guest GETLLAR..PUTLLC poll loop is intra-function
         * (all gotos), so it never crosses the SPU_DRAIN tick site -- without a
         * tick here a polling SPU would hold the run token forever while the
         * peer that must WRITE the line waits for it (canersaka ticks the
         * GETLLAR fast+slow paths for exactly this reason). */
        yz_lockstep_tick(ctx);
        spu_lockline_lock();
        /* Tell the PPU store paths this line is live, so a store into it goes
         * through the lock and raises SPU_EVENT_LR here instead of landing
         * unannounced. Nothing else about this transaction changes. */
        spu_coh_reserve(ctx, ea);

        /* ONE read of guest memory, then the snapshot from that copy.
         *
         * This used to memcpy from `mem` twice -- once to the local store, once
         * to resv_line -- and a PPU store landing BETWEEN the two reads gave the
         * SPU a stale line and a fresh snapshot. That is a permanent deadlock,
         * and it is the one this port spent a session chasing: the SPU compares
         * its (stale) copy, finds produced == consumed, and sleeps on
         * MFC_LLR_LOST_EVENT; spu_resv_lost_poll then compares memory against a
         * snapshot that ALREADY has the new value, finds no difference, and
         * never raises the event. Measured at a freeze: mirror 0x9E, snapshot
         * 0x9F, memory 0x9F, and the SPU polling rchcnt 1.6 billion times.
         *
         * Hardware cannot produce that state: GETLLAR is a single atomic
         * 128-byte read, so the reserved data and the reservation come from the
         * same instant. Copying the snapshot from `ls` restores that property,
         * and a store that lands after the read now leaves BOTH stale -- which
         * is what makes the lost-reservation event fire. */
        /* Single-pass 128-byte load into both local store and reservation snapshot. */
        spu_line_copy128_dual(ls, ctx->resv_line, mem);
        /* MFC_RdAtomicStat after a GETLLAR reads 4 (GETLLAR complete), not 0:
         * Havok's SPU allocator (GH3 collide task, LS 0xA66C) re-issues the
         * GETLLAR until that bit is set, and spun forever on 0. PUTLLUC is 2. */
        ctx->resv_ea = ea; ctx->resv_valid = 1; ctx->atomic_stat = 4;
        ctx->dbg_getllar++;
        /* A GETLLAR re-issued millions of times on one line is an SPU spin-wait
         * that nobody is releasing (a ticket lock, a counter barrier). Say so
         * once per line with the line's head, so the stuck word is visible
         * without a per-function probe. */
        { static SPU_THREAD_LOCAL uint32_t t_ea; static SPU_THREAD_LOCAL unsigned long t_n;
          static int s_llar_yield = -1;
          if (s_llar_yield < 0) {
              const char* e = getenv("IF2_SPU_LLAR_YIELD");
              s_llar_yield = (e && *e == '0') ? 0 : 1;
          }
          if (ea != t_ea) { t_ea = ea; t_n = 0; }
          else {
              ++t_n;
#ifdef _WIN32
              if (s_llar_yield && t_n > 16384 && (t_n & 1023u) == 0) {
                  YieldProcessor();
                  SwitchToThread();
              }
#endif
              if (t_n == 4000000) {
              const uint8_t* m = vm_base + ea;
              fprintf(stderr, "[spu-spin] img=%d pc=0x%05X lr=0x%05X GETLLAR ea=0x%08X x4M; line:"
                              " %02X%02X%02X%02X %02X%02X%02X%02X %02X%02X%02X%02X %02X%02X%02X%02X\n",
                      ctx->image_id, (unsigned)(ctx->pc & SPU_LS_MASK), ctx->gpr[0]._u32[0] & SPU_LS_MASK, ea,
                      m[0],m[1],m[2],m[3], m[4],m[5],m[6],m[7], m[8],m[9],m[10],m[11], m[12],m[13],m[14],m[15]);
              /* The first 16 bytes rarely decide a spin. A SPURS kernel idling
               * in the system service re-reads the instance header (ready
               * counts, contention, signals, idle mask, workload state) and
               * decides from its own context at LS 0x180..0x21F (priorities,
               * runnable bits, idle flag) -- dump both so "why is nothing
               * scheduled" can be read off one report. */
              for (uint32_t o = 0; o < 0x100; o += 16) {
                  fprintf(stderr, "[spu-spin]   ea+0x%02X:", o);
                  for (uint32_t i = 0; i < 16; i += 4)
                      fprintf(stderr, " %02X%02X%02X%02X", m[o+i], m[o+i+1], m[o+i+2], m[o+i+3]);
                  fprintf(stderr, "\n");
              }
              for (uint32_t o = 0x180; o < 0x220; o += 16) {
                  fprintf(stderr, "[spu-spin]   ls 0x%03X:", o);
                  for (uint32_t i = 0; i < 16; i += 4)
                      fprintf(stderr, " %02X%02X%02X%02X", ctx->ls[o+i], ctx->ls[o+i+1],
                              ctx->ls[o+i+2], ctx->ls[o+i+3]);
                  fprintf(stderr, "\n");
              }
              /* SPU_SPIN_DUMP=<hexEA>:<hexLen>[,...]: more guest memory to print
               * with the report (a workload table, a taskset header) -- state
               * that is only meaningful at the moment of the stall. */
              { const char* e = getenv("SPU_SPIN_DUMP");
                while (e && *e) {
                    char* end; uint32_t xa = (uint32_t)strtoul(e, &end, 16), xl = 0x80;
                    if (end == e) break;
                    if (*end == ':') { e = end + 1; xl = (uint32_t)strtoul(e, &end, 16); }
                    if (xl > 0x400) xl = 0x400;
                    for (uint32_t o = 0; o < xl; o += 16) {
                        const uint8_t* q = vm_base + xa + o;
                        fprintf(stderr, "[spu-spin]   0x%08X: %02X%02X%02X%02X %02X%02X%02X%02X"
                                " %02X%02X%02X%02X %02X%02X%02X%02X\n", xa + o,
                                q[0],q[1],q[2],q[3], q[4],q[5],q[6],q[7],
                                q[8],q[9],q[10],q[11], q[12],q[13],q[14],q[15]);
                    }
                    e = (*end == ',') ? end + 1 : end;
                } }
              fflush(stderr);
          } } }
        spu_lockline_unlock();
        /* SPU_LLARWATCH=<hex EA>: every GETLLAR of that line, with the LSA it
         * used and the first word as it lands in BOTH places.
         *
         * The deadlock this settles: at a freeze the reservation snapshot holds
         * the fresh produced value (0xC9) while the SPU's local-store mirror
         * still holds the stale one (0xC8) -- and the compare reads the mirror.
         * Both memcpys above copy from the same `mem`, so that can only happen
         * if `lsa` was not where the SPU asked. Reading ctx->mfc_lsa from a
         * later poll cannot prove it (by then the SPU has issued other DMA and
         * overwritten the field, which is exactly the compare-two-moments
         * mistake that has cost this port ten retractions). So log it HERE, at
         * the GETLLAR, with the word that actually landed. */
        { static int s_lw2 = -2; static uint32_t s_lwea;
          if (s_lw2 == -2) { const char* e6 = getenv("SPU_LLARWATCH");
                             s_lw2 = e6 ? 1 : 0;
                             s_lwea = e6 ? (uint32_t)strtoul(e6, 0, 16) & ~127u : 0u; }
          if (s_lw2 && (ea & ~127u) == s_lwea) {
              static unsigned long ln;
              /* A histogram of the LSAs this line's GETLLARs use, not a
               * sample of them. resv_line has exactly one writer -- this
               * GETLLAR -- and it copies to &ls[mfc_lsa] from the same source,
               * so a snapshot that is fresh while LS 0x10800 is stale can only
               * mean some GETLLAR ran with a DIFFERENT mfc_lsa. Sampling every
               * 256th hit would miss exactly those. Count them all and print
               * every LSA seen. */
              { static uint32_t seen[8]; static unsigned long cnt[8]; static int ns;
                int f = -1;
                for (int z = 0; z < ns; z++) if (seen[z] == lsa) { f = z; break; }
                if (f < 0 && ns < 8) { f = ns; seen[ns] = lsa; cnt[ns] = 0; ns++; }
                if (f >= 0) cnt[f]++;
                if ((ln % 4096) == 0) {
                    fprintf(stderr, "[llar-lsa] %lu GETLLARs on 0x%08X;", ln, ea);
                    for (int z = 0; z < ns; z++)
                        fprintf(stderr, " lsa=0x%05X x%lu", seen[z], cnt[z]);
                    fprintf(stderr, "\n"); fflush(stderr);
                } }
              if (++ln <= 8 || (ln % 256) == 0) {
                  const uint8_t* q = (const uint8_t*)ls;
                  const uint32_t landed = ((uint32_t)q[0] << 24) | ((uint32_t)q[1] << 16)
                                        | ((uint32_t)q[2] << 8) | q[3];
                  const uint8_t* m8 = (const uint8_t*)mem;
                  const uint32_t frommem = ((uint32_t)m8[0] << 24) | ((uint32_t)m8[1] << 16)
                                         | ((uint32_t)m8[2] << 8) | m8[3];
                  const uint8_t* mir = ctx->ls + 0x10800u;
                  const uint32_t mirw = ((uint32_t)mir[0] << 24) | ((uint32_t)mir[1] << 16)
                                      | ((uint32_t)mir[2] << 8) | mir[3];
                  fprintf(stderr, "[llar] n=%lu spu%u pc=0x%05X lsa=0x%05X"
                                  " ea=0x%08X mem=0x%08X landed=0x%08X"
                                  " mirror[0x10800]=0x%08X r90=0x%08X\n",
                          ln, (unsigned)(ctx->spu_id & 7u),
                          (uint32_t)ctx->pc & SPU_LS_MASK, lsa, ea,
                          frommem, landed, mirw, ctx->gpr[90]._u32[0]);
                  fflush(stderr);
              }
          } }
        return 1;

    case MFC_PUTLLC_CMD:
        g_spu_putllc_count++;   /* run-scoped delta read by the PM flow trace */
        { extern uint32_t g_barrier_sync_watch;
          uint32_t b = g_barrier_sync_watch;
          if (b && (ea & ~127u) == (b & ~127u)) g_spu_putllc_sync_hit++; }
        spu_lockline_lock();
        if (ctx->resv_valid && ctx->resv_ea == ea &&
            spu_line_eq128(mem, ctx->resv_line)) {
            { extern void spu_lockguard_check(spu_context*, uint32_t, const uint8_t*, uint32_t, const char*);
              spu_lockguard_check(ctx, ea, ls, MFC_ATOMIC_LINE, "PUTLLC"); }
            memcpy(mem, ls, MFC_ATOMIC_LINE);          /* commit local store */
            /* A committing PUTLLC is a line write like any other, so every
             * PEER reservation on it is lost and its SPU takes SPU_EVENT_LR.
             * Silent, this is the same lost update the PPU half was added to
             * close, with an SPU on the writing side: a peer is never told to
             * re-read, so it goes on polling a line it believes it still owns,
             * and a peer parked on RdEventStat sleeps through the commit it
             * was waiting for.
             *
             * Our own reservation is dropped FIRST so the notify does not
             * raise a self-LR: hardware CONSUMES the reservation on a
             * successful PUTLLC, it does not report it lost. Already under the
             * lock-line lock, which is what spu_coh_notify_write expects. */
            ctx->resv_valid = 0;
            { static int s_w = -1;
              if (s_w < 0) s_w = getenv("SPU_PUTLLC_WHY") ? 1 : 0;
              if (s_w) { static unsigned long long n;
                  if ((++n % 100000) == 1)
                      /* ...and the first four words of the line being written.
                       * A succeeding PUTLLC that repeats millions of times is a
                       * livelock, and the only useful question is what the SPU
                       * keeps seeing there -- the count alone cannot answer it. */
                      { uint32_t w[8] = {0,0,0,0,0,0,0,0};
                        for (int _i = 0; _i < 8; _i++) {
                            uint32_t t = 0;
                            memcpy(&t, (const unsigned char*)ctx->ls + ((lsa + _i*4) & SPU_LS_MASK), 4);
                            w[_i] = __builtin_bswap32(t);
                        }
                        fprintf(stderr, "[putllc-ok] %llu: img=%d ctx=%p ea=0x%08X"
                                        " line=%08X %08X %08X %08X %08X %08X %08X %08X\n",
                                n, ctx->image_id, (void*)ctx, ea,
                                w[0], w[1], w[2], w[3], w[4], w[5], w[6], w[7]); } } }
            spu_coh_notify_write(ea);
            /* ...and every PPU reservation on it: a PPU lwarx reserves the
             * whole line, so a PPU that read this line's other fields after
             * its lwarx must not commit (spu_coherency.h -- libsre's LFQueue
             * push lost the pop waiter this registers). Still under the
             * lock-line lock, which the PPU store-conditional re-checks in. */
            spu_coh_break_ppu(ea, MFC_ATOMIC_LINE);
            ctx->atomic_stat = 0;                      /* PUTLLC_SUCCESS */
#ifdef _WIN32
            if (spu_idleprobe_on()) { _InterlockedIncrement64(&s_ip_putllc_ok); spu_idleprobe_who(ctx, ea); }
#endif
        } else {
            ctx->atomic_stat = 1;                      /* PUTLLC_FAILURE -> retry */
#ifdef _WIN32
            if (spu_idleprobe_on()) _InterlockedIncrement64(&s_ip_putllc_fail);
#endif
            /* SPU_PUTLLC_WHY=1: which of the three conditions failed.
             * A PUTLLC retry loop that never succeeds is a livelock, and
             * "failed" alone cannot distinguish a lost reservation from a line
             * another agent is rewriting -- opposite causes, opposite fixes. */
            { static int s_w = -1;
              if (s_w < 0) s_w = getenv("SPU_PUTLLC_WHY") ? 1 : 0;
              if (s_w) {
                  static unsigned long long n_noresv, n_ea, n_line;
                  if (!ctx->resv_valid)            n_noresv++;
                  else if (ctx->resv_ea != ea)     n_ea++;
                  else                             n_line++;
                  static unsigned long long total;
                  if ((++total % 500000) == 0) {
                      fprintf(stderr, "[putllc-why] %llu fails: no-reservation=%llu"
                                      " ea-mismatch=%llu line-changed=%llu"
                                      " (last ea=0x%08X img=%d resv_ea=0x%08X"
                                      " getllar=%llu)\n",
                              total, n_noresv, n_ea, n_line, ea, ctx->image_id,
                              ctx->resv_ea, (unsigned long long)ctx->dbg_getllar);
                      fflush(stderr);
                  }
              } }
        }
        { extern uint32_t g_barrier_sync_watch;
          uint32_t b = g_barrier_sync_watch;
          if (b && ea >= (b & ~127u) && ea < ((b + 0xC0 + 127) & ~127u)) {
              static int _n = 0;
              if (_n++ < 96 && ctx->atomic_stat == 0) {
                  uint32_t sn = ((uint32_t)ctx->ls[0x1C8]<<24)|((uint32_t)ctx->ls[0x1C9]<<16)|
                                ((uint32_t)ctx->ls[0x1CA]<<8)|ctx->ls[0x1CB];
                  extern uint8_t* vm_base;
                  const uint8_t* r = vm_base + b + 0x70;   /* row 3 (sync+0x40+16*3) */
                  fprintf(stderr, "[sync-atomic] PUTLLC-OK spuNum=%u ea=+0x%X lanes@row3={%u %u %u %u %u %u %u}\n",
                          sn, ea - b,
                          (r[2]<<8)|r[3],(r[4]<<8)|r[5],(r[6]<<8)|r[7],(r[8]<<8)|r[9],
                          (r[10]<<8)|r[11],(r[12]<<8)|r[13],(r[14]<<8)|r[15]);
              }
          } }
        /* SPU_ATOM_EA: the [atom-ea] line above prints every ATTEMPT, before
         * the compare. Say which of them committed, or a retried failure reads
         * as a lost update. */
        { static int s_v = -1; static uint32_t s_vl;
          if (s_v < 0) { const char* e = getenv("SPU_ATOM_EA");
                         s_vl = e ? (uint32_t)strtoul(e, 0, 16) & ~127u : 0; s_v = s_vl ? 1 : 0; }
          if (s_v && (ea & ~127u) == s_vl)
              fprintf(stderr, "[atom-ea] PUTLLC %s lr=0x%05X ea=0x%08X\n",
                      ctx->atomic_stat ? "FAIL" : "OK",
                      ctx->gpr[0]._u32[0] & SPU_LS_MASK, ea); }
        ctx->resv_valid = 0;                           /* reservation consumed */
        spu_lockline_unlock();
        if (ctx->atomic_stat == 0 && g_spu_line_commit_hook) g_spu_line_commit_hook(ea & ~127u);
        /* WAIT_EVENTS: a blocked guest poll loop may watch this line (a WWS
         * job queue's lanes). After the unlock, whose locked exchange orders
         * the line's stores before the mask load. */
        if (ctx->atomic_stat == 0) wev_note_fenced(WEV_SRC_SPU, ea & ~127u, 128u);
        return 1;

    case MFC_PUTLLUC_CMD:
    case MFC_PUTQLLUC_CMD:
        spu_lockline_lock();
        { extern void spu_lockguard_check(spu_context*, uint32_t, const uint8_t*, uint32_t, const char*);
          spu_lockguard_check(ctx, ea, ls, MFC_ATOMIC_LINE, "PUTLLUC"); }
        memcpy(mem, ls, MFC_ATOMIC_LINE);              /* unconditional store */
        /* Unconditional, so it invalidates EVERY reservation on the line --
         * this SPU's included, which is why the notify runs before the
         * bookkeeping below rather than after it. A peer left holding a
         * reservation here would commit a PUTLLC against a snapshot this store
         * has already overwritten. */
        spu_coh_notify_write(ea);
        spu_coh_break_ppu(ea, MFC_ATOMIC_LINE);      /* PPU reservations too */
        ctx->resv_valid = 0; ctx->atomic_stat = 2;   /* PUTLLUC complete */
        spu_lockline_unlock();
        if (g_spu_line_commit_hook) g_spu_line_commit_hook(ea & ~127u);
        wev_note_fenced(WEV_SRC_SPU, ea & ~127u, 128u);   /* WAIT_EVENTS, as for PUTLLC */
        return 1;

    default:
        return 0;
    }
}

static int channel_is_mfc(uint32_t ch)
{
    switch (ch) {
    case MFC_WrMSSyncReq: case MFC_RdTagMask:  case MFC_LSA:
    case MFC_EAH:         case MFC_EAL:         case MFC_Size:
    case MFC_TagID:       case MFC_Cmd:         case MFC_WrTagMask:
    case MFC_WrTagUpdate: case MFC_RdTagStat:   case MFC_RdListStallStat:
    case MFC_WrListStallAck: case MFC_RdAtomicStat:
        return 1;
    default:
        return 0;
    }
}

/* ===========================================================================
 * Channel write
 * ===========================================================================*/
/* SPU_CHHIST=1: which channels a job actually touches, and how often. A
 * worker that never issues an MFC command is either not being handed its
 * work descriptor or is waiting on a channel we never satisfy; the channel
 * mix distinguishes those. -1 until the first write reads the variable. */
static int s_wrch_chhist = -1;
static __attribute__((noinline, cold)) void spu_wrch_chhist(uint32_t channel)
{
    if (s_wrch_chhist < 0) { const char* e = getenv("SPU_CHHIST"); s_wrch_chhist = e ? (atoi(e) > 0 ? atoi(e) : 2000) : 0; }
    if (s_wrch_chhist) { static unsigned long long w[128]; static unsigned long long n;
        w[channel & 127]++;
        if ((++n % (unsigned long long)s_wrch_chhist) == 0) { fprintf(stderr, "[chw] %llu writes:%c", n, 10);
            for (int i = 0; i < 128; i++) if (w[i])
                fprintf(stderr, "   wrch ch%-3d %llu%c", i, w[i], 10); } }
}

static void spu_wrch_other(spu_context* ctx, uint32_t channel, uint32_t v);

/* The MFC channels -- nine of them per DMA -- are handled here without a
 * frame to speak of; everything else is spu_wrch_other's. */
static void spu_wrch_impl(spu_context* ctx, uint32_t channel, u128 value)
{
    if (__builtin_expect(s_wrch_chhist != 0, 0)) spu_wrch_chhist(channel);
    uint32_t v = value._u32[0];  /* channel writes use the preferred slot */

    /* PS3_SPU_FASTCH (default 1, kill-switch =0): fast path for plain
     * MFC_WrTagUpdate and non-atomic MFC_Cmd (GET/PUT). */
    static int s_fastch = -1;
    if (s_fastch < 0) {
        const char* e = getenv("PS3_SPU_FASTCH");
        s_fastch = (e && *e == '0') ? 0 : 1;
    }
    if (__builtin_expect(s_fastch && channel == MFC_WrTagUpdate, 0)) {
        mfc_channel_write(mfc_for(ctx), ctx, MFC_WrTagUpdate, v);
        if (v != 0 && (ctx->event_mask & 0x1u)) {
            ctx->event_status |= 0x1u;
            spu_ch_wake(ctx);
        }
        return;
    }
    if (__builtin_expect(s_fastch && channel == MFC_Cmd && (v == 0x20u || v == 0x40u), 0)) {
        mfc_channel_write(mfc_for(ctx), ctx, MFC_Cmd, v);
        return;
    }

    if (channel_is_mfc(channel)) {
        /* Atomic line ops (GETLLAR/PUTLLC/...) need real reservation semantics,
         * not the plain GET/PUT the DMA engine would do. */
        if (channel == MFC_Cmd && spu_sbx_is_atomic(v) && spu_mfc_atomic(ctx, v))
            return;
        mfc_channel_write(mfc_for(ctx), ctx, channel, v);
        /* MFC tag-status-update EVENT producer (channel-stall milestone). Our
         * DMA completes synchronously, so the instant the program arms tag
         * notification (MFC_WrTagUpdate with a non-zero mode = any/all), the
         * tags in MFC_WrTagMask are already complete -- pend the tag event
         * (bit 0, MFC_TAG_STATUS_UPDATE_EVENT) when the SPU has it enabled, and
         * wake any host thread blocked in rdch SPU_RdEventStat. This is the
         * long-missing producer for event_status (previously only ever cleared
         * via WrEventAck -> RdEventStat waits could never complete). */
        if (channel == MFC_WrTagUpdate && v != 0 && (ctx->event_mask & 0x1u)) {
            ctx->event_status |= 0x1u;
            spu_ch_wake(ctx);
        }
        return;
    }
    spu_wrch_other(ctx, channel, v);
}

static __attribute__((noinline)) void spu_wrch_other(spu_context* ctx, uint32_t channel, uint32_t v)
{
    switch (channel) {
    case SPU_WrOutMbox:
        /* A raw SPU's outbound mailbox is one entry deep and wrch stalls while
         * it is full. Buffering instead let two replies queue up, and a PPU
         * that tests bit 0 of the count -- Tornado Outbreak's boot handshake,
         * func_000D5A10 -- read count 2 as empty and spun forever (an
         * intermittent boot hang). Raw SPUs only: their reader is the PPU
         * polling the MMIO window, whereas SPURS-thread mailboxes are drained
         * by paths that do not wake a stalled writer. A raw SPU's local store
         * is the guest window, not its own buffer. */
        if (ctx->ls != ctx->ls_store)
            while (ctx->ch_out_mbox.count >= SPU_MBOX_DEPTH && ctx->status != SPU_STATUS_STOPPED)
                Sleep(0);
        spu_channel_write(&ctx->ch_out_mbox, v);
        /* SPU_DBG_MBOX=1: depth after the write. The image-1 SPUs publish their
         * LS work buffer here (LS 0x11D4) and then poll it, and the guest sets
         * class-2 mask 0x3 -- which excludes the plain-mailbox bit 0x10 -- so
         * this write raises no interrupt and the PPU must POLL to see it. If the
         * depth climbs and stays, nobody is polling and the message is stranded.
         * That is the difference between "the PPU is slow" and "the PPU never
         * looks", which no other probe here distinguishes. */
        { static int _d = -1; if (_d < 0) _d = getenv("SPU_DBG_MBOX") ? 1 : 0;
          if (_d) { static unsigned long _n = 0; if (++_n <= 24)
            fprintf(stderr, "[spu-outmbox] spu=%X wrote 0x%08X depth=%u\n",
                    ctx->spu_id, v, (unsigned)ctx->ch_out_mbox.count); } }
        { static int s_t = -1; if (s_t < 0) s_t = getenv("SPU_MBOXTRACE") ? 1 : 0;
          if (s_t) fprintf(stderr, "[spu-mbox] OUT  grp=0x%X spu=0x%X val=0x%08X\n",
                           ctx->spu_group_id, ctx->spu_id, v); }
        /* Plain mailbox data is consumed by the following interrupt request. */
        break;
    case SPU_WrOutIntrMbox:
        { static int s_t = -1; if (s_t < 0) s_t = getenv("SPU_MBOXTRACE") ? 1 : 0;
          if (s_t) fprintf(stderr, "[spu-mbox] INTR grp=0x%X spu=0x%X val=0x%08X\n",
                           ctx->spu_group_id, ctx->spu_id, v); }
        if (g_spu_user_event_hook && g_spu_user_event_hook(ctx, v)) break;
        spu_channel_write(&ctx->ch_out_intr_mbox, v);
        if (g_spu_out_mbox_hook) g_spu_out_mbox_hook(ctx->spu_group_id, ctx->spu_id, 1, v);
        break;
    case SPU_WrDec:          ctx->decrementer = v;
                             ctx->dec_base_ns = spu_host_ns();              break;
    case SPU_WrEventMask:    ctx->event_mask = v;                           break; /* WrEventMask */
    case SPU_WrEventAck:
        /* Under the lock-line lock, because every producer of the LR bit sets
         * it under that lock: the PPU coherent store, and a peer SPU's PUTLLC,
         * PUTLLUC or plain PUT. A bare read-modify-write here can read
         * event_status, have a concurrent |= SPU_EVENT_LR land in between, and
         * write the stale value back. The edge is then gone, and an SPU that
         * has just acknowledged the events it read goes back to sleep believing
         * it still holds a reservation it has already lost, which is the parked
         * SPURS kernel this whole mechanism exists to wake. */
        spu_lockline_lock();
        ctx->event_status &= ~v;
        spu_lockline_unlock();
        break;
    case SPU_WrSRR0:         ctx->srr0 = v;                                 break;
    default:
        /* Unknown / unhandled channel write -- ignore (matches a no-op SPU). */
        break;
    }
}

/* ===========================================================================
 * Channel-stall contract (faithful-adopt, from canersaka's fork).
 *
 * A blocking spu_rdch on an empty read channel parks the SPU host thread on a
 * per-SPU CV until a producer (mailbox/signal write, event raise) calls
 * spu_ch_wake -- never fabricating a value. Under SPU_LOCKSTEP the wait
 * releases the run token first (block_begin) so a peer SPU that must post the
 * awaited data is never blocked on this ctx. A 10 ms re-poll is the missed-wake
 * safety net. Opt-in (env SPU_CH_BLOCK=1), default OFF while the producers
 * (mailbox/signal writes, MFC tag-status event raise) are being wired -- until
 * then blocking a read whose producer is missing would hang, so default stays
 * legacy non-blocking with zero regression, exactly like the lockstep gate.
 * ===========================================================================*/
/* Set by runtime/spu/spu_raw.c once a raw SPU exists. A raw SPU runs on its own
 * host thread against a PPU that pokes its mailboxes by MMIO, so an empty
 * RdInMbox must PARK, not fabricate a zero -- there is no scheduler above it to
 * retry. Off unless a raw SPU is actually created, so no other port changes. */
int g_spu_force_ch_block = 0;

static int yz_ch_block(void)
{
    static int v = -1;
    if (v < 0) v = getenv("SPU_CH_BLOCK") ? 1 : 0;
    return v || g_spu_force_ch_block;
}

/* Would rdch complete right now? Plain reads + the 10 ms re-poll cover cross-
 * thread visibility (x86 TSO + the wait syscall's barrier); the s43 atomics are
 * a later refinement. */
/* MFC_LLR_LOST_EVENT (0x400) -- the only producer for it.
 *
 * The SPU "wait until another processor touches this variable" idiom is: GETLLAR
 * the 128-byte line, set the event mask to Lr, then block in
 * `rdch SPU_RdEventStat` until the reservation is lost. Nothing ever raised that
 * bit, so an SPU using it waited forever -- ps1_netemu's GPU core (SPU 4) parks
 * at pc=0x0A5E8 with evmask=0x400 exactly here while the PPU spins waiting on the
 * SPU. Deadlock, and the reason the PS1 core never starts.
 *
 * Losing a reservation means the reserved line changed, and GETLLAR already
 * snapshots it, so compare against that snapshot rather than hooking every store.
 * ponytail: polled, not store-hooked -- one 128-byte memcmp per 10 ms poll on an
 * already-blocked SPU, and nothing at all on the PPU store path. The ceiling is
 * one poll of wake latency, and an A-B-A write that restores the same bytes
 * between polls is missed; hook the writers if either ever matters.
 */
/* Lost reservations found by this poll while the SPU was parked: a writer
 * the coherency layer does not hook (raw vm_base stores, e.g. lifted PPU stvx).
 * Each one cost a parked SPU up to one 10 ms poll; SPU_IDLEPROBE reports it. */
static volatile long s_lr_poll_wakes;
static void spu_resv_lost_poll(spu_context* ctx)
{
    if (!(ctx->event_mask & 0x400u) || !ctx->resv_valid) return;
    if (!vm_base || ctx->resv_ea == 0) return;
    if (memcmp(vm_base + ctx->resv_ea, ctx->resv_line, 128) != 0) {
        ctx->resv_valid = 0;
        ctx->event_status |= 0x400u;
        if (ctx->status == SPU_STATUS_WAITING_CHANNEL) _InterlockedIncrement(&s_lr_poll_wakes);
    }
}

static int spu_ch_ready(spu_context* ctx, uint32_t channel)
{
    if (channel == SPU_RdEventStat) spu_resv_lost_poll(ctx);
    switch (channel) {
    case SPU_RdInMbox:      return ctx->rcv_evt_n != 0 || ctx->ch_in_mbox.count != 0;
    case SPU_RdSigNotify1:  return ctx->ch_sig_notify[0].count != 0;
    case SPU_RdSigNotify2:  return ctx->ch_sig_notify[1].count != 0;
    case SPU_RdEventStat:   return (ctx->event_status & ctx->event_mask) != 0;
    default:                return 1;   /* non-blocking channels: always ready */
    }
}

/* Signal the per-SPU wait CV so a blocked spu_rdch re-checks its predicate.
 * MUST be called by every producer AFTER it makes a read predicate true. */
void spu_ch_wake(spu_context* ctx)
{
    if (!ctx) return;
    /* Take and drop the waiter's lock first. The waiter re-checks its
     * predicate and enqueues on the CV under this lock; without it a wake that
     * lands between the two is lost and the SPU sleeps out its 10 ms timeout.
     * That window was harmless while nothing parked on RdEventStat; with idle
     * SPURS kernels parking (spu_ch_lr_wait_parks) it is the hot path. The
     * lock is held only across a check + enqueue, never across the lock-line
     * lock, so taking it here (often under the lock-line lock) cannot invert. */
    AcquireSRWLockExclusive((SRWLOCK*)&ctx->ch_wait_lock);
    ReleaseSRWLockExclusive((SRWLOCK*)&ctx->ch_wait_lock);
    WakeAllConditionVariable((CONDITION_VARIABLE*)&ctx->ch_wait_cv);
}

/* A lost-reservation wait -- `rdch SPU_RdEventStat` with ONLY the Lr event
 * enabled and a live reservation -- parks even without SPU_CH_BLOCK, because
 * it always has a producer: every hooked write to the reserved line clears
 * resv_valid, raises Lr and wakes the context (spu_coh_notify_write), and the
 * 10 ms re-poll backs up unhooked writers.
 *
 * libsre's SPURS system service idle handler (policy module 0x30021480, LS
 * 0x11A8) waits exactly this way. Non-blocking, the rdch returned at once, the
 * handler's PUTLLC committed an identical line and looped: every idle kernel
 * SPU spun a host core at ~1.5M GETLLAR/PUTLLC pairs per 2 s, and each commit
 * killed its peers' reservations. On hardware the rdch returns only once the
 * reservation is lost, so the PUTLLC after it always fails -- which is what
 * happens here now too.
 *
 * Exactly Lr: the tag-group producer fires only at WrTagUpdate, so Tg|Lr could
 * park with nothing to wake it; signal-notify bits are never raised in
 * event_status. Not policy-mode or stack-local contexts (host threads that
 * are not SPU threads; transient job-ABI contexts), and not contexts the
 * coherency registry does not hold. SPU_LR_PARK=0 restores the old return. */
extern int spu_coh_is_registered(const spu_context* ctx);
static int spu_ch_lr_wait_parks(spu_context* ctx, uint32_t channel)
{
    static int en = -1;
    if (en < 0) { const char* e = getenv("SPU_LR_PARK"); en = (e && *e == '0') ? 0 : 1; }
    if (!en || channel != SPU_RdEventStat || ctx->event_mask != SPU_EVENT_LR ||
        !ctx->resv_valid || ctx->policy_mode || !vm_base || ctx->resv_ea == 0)
        return 0;   /* resv_ea 0 / no vm_base: the 10 ms poll could not back it up */
#ifdef _WIN32
    { ULONG_PTR lo = 0, hi = 0; GetCurrentThreadStackLimits(&lo, &hi);
      if ((ULONG_PTR)ctx >= lo && (ULONG_PTR)ctx < hi) return 0; }
#else
    return 0;   /* no portable stack-range test here: keep the old behaviour */
#endif
    return spu_coh_is_registered(ctx);
}

/* Block the calling SPU host thread until `channel` is readable. */
static void spu_ch_wait(spu_context* ctx, uint32_t channel, const char* op)
{
    const int lr_park = !yz_ch_block() && spu_ch_lr_wait_parks(ctx, channel);
    if (!(yz_ch_block() || lr_park) || spu_ch_ready(ctx, channel)) return;

    /* LR parks are the normal idle state of a SPURS kernel (thousands a
     * second): only the first few are worth a line. */
    { static unsigned long bn = 0, ln = 0; unsigned long n = lr_park ? ++ln : ++bn;
      if (lr_park ? n <= 8 : (n <= 50 || (n % 512) == 0))
        fprintf(stderr, "[ch-block] spu=%X pc=0x%05X op=%s ch=%u evstat=0x%X evmask=0x%X\n",
                ctx->spu_id, ctx->pc & SPU_LS_MASK, op, channel,
                ctx->event_status, ctx->event_mask); }

    ctx->status = SPU_STATUS_WAITING_CHANNEL;
    yz_lockstep_block_begin(ctx);          /* release the run token before the OS wait */
    {
        unsigned long long start = GetTickCount64(), next_hb = 2000;
        while (!spu_ch_ready(ctx, channel)) {
            AcquireSRWLockExclusive((SRWLOCK*)&ctx->ch_wait_lock);
            if (!spu_ch_ready(ctx, channel))
                SleepConditionVariableSRW((CONDITION_VARIABLE*)&ctx->ch_wait_cv,
                                          (SRWLOCK*)&ctx->ch_wait_lock, 10, 0);
            ReleaseSRWLockExclusive((SRWLOCK*)&ctx->ch_wait_lock);
            /* save-state hold: in the wait, the channel not read yet */
            if (SS_SPU_PENDING()) ss_spu_park_point(ctx, SS_SPU_W_CHANNEL);
            unsigned long long waited = GetTickCount64() - start;
            if (waited >= next_hb && (!lr_park || waited >= 30000)) {
                fprintf(stderr, "[ch-wait] spu=%X pc=0x%05X ch=%u waited=%llums evstat=0x%X evmask=0x%X resv[valid=%d ea=0x%08X]\n",
                        ctx->spu_id, ctx->pc & SPU_LS_MASK, channel, waited,
                        ctx->event_status, ctx->event_mask,
                        ctx->resv_valid, ctx->resv_ea);
                fflush(stderr);
                next_hb = ((waited / 2000) + 1) * 2000;
            }
        }
    }
    yz_lockstep_block_end(ctx);            /* rejoin the rotation, reacquire the token */
    ctx->status = SPU_STATUS_RUNNING;
}

/* SPU_IDLEPROBE=1: why idle SPURS kernels spin. Every 2 s: GETLLARs, PUTLLC
 * successes/failures, and `rdch SPU_RdEventStat` reads that found an event
 * already pending (return at once) vs. ones that had to block -- summed over
 * all SPU threads. A kernel parked properly shows blocked reads, not GETLLARs. */
static volatile long long s_ip_ev_imm, s_ip_ev_block, s_ip_ev_nomask, s_ip_t0;
static int spu_idleprobe_on(void)
{
    static int v = -1;
    if (v < 0) v = getenv("SPU_IDLEPROBE") ? 1 : 0;
    return v;
}
static void spu_idleprobe_tick(void)
{
#ifdef _WIN32
    long long now = (long long)GetTickCount64();
    long long t0 = s_ip_t0;
    if (!t0) { _InterlockedCompareExchange64(&s_ip_t0, now, 0); return; }
    if (now - t0 < 2000 || _InterlockedCompareExchange64(&s_ip_t0, now, t0) != t0) return;
    fprintf(stderr, "[idleprobe] 2s: getllar=%lld putllc ok=%lld fail=%lld | rdch EventStat: "
            "immediate=%lld blocked=%lld nomask=%lld\n",
            (long long)_InterlockedExchange64(&s_ip_getllar, 0),
            (long long)_InterlockedExchange64(&s_ip_putllc_ok, 0),
            (long long)_InterlockedExchange64(&s_ip_putllc_fail, 0),
            (long long)_InterlockedExchange64(&s_ip_ev_imm, 0),
            (long long)_InterlockedExchange64(&s_ip_ev_block, 0),
            (long long)_InterlockedExchange64(&s_ip_ev_nomask, 0));
    fprintf(stderr, "[idleprobe]   lr wakes by 10ms poll (unhooked writer): %ld"
                    " | PPU reservations broken by SPU writes (total): %ld\n",
            (long)_InterlockedExchange(&s_lr_poll_wakes, 0), (long)g_ppu_resv_spu_breaks);
    spu_lockline_lock();
    for (int k = 0; k < 6; k++) {
        int b = -1;
        for (int i = 0; i < 64; i++) if (s_ip_who[i].n && (b < 0 || s_ip_who[i].n > s_ip_who[b].n)) b = i;
        if (b < 0) break;
        fprintf(stderr, "[idleprobe]   putllc ok: img=%d pc=0x%05X line=0x%08X x%u\n",
                s_ip_who[b].img, s_ip_who[b].pc, s_ip_who[b].ea, s_ip_who[b].n);
        s_ip_who[b].n = 0;
    }
    memset(s_ip_who, 0, sizeof s_ip_who);
    spu_lockline_unlock();
#endif
}

/* ===========================================================================
 * Channel read (returns value in the preferred word slot)
 * ===========================================================================*/
/* The read probes (SPU_CHHIST, SPU_POLLTRACE): -1 until the first read
 * through spu_rdch_full reads them. */
static int s_rdch_chhist = -1, s_rdch_polltrace = -1;

static __attribute__((noinline)) u128 spu_rdch_full(spu_context* ctx, uint32_t channel)
{
    { if (s_rdch_chhist < 0) { const char* e = getenv("SPU_CHHIST"); s_rdch_chhist = e ? (atoi(e) > 0 ? atoi(e) : 2000) : 0; }
      if (s_rdch_chhist) { static unsigned long long r[128]; static unsigned long long n;
          r[channel & 127]++;
          if ((++n % (unsigned long long)s_rdch_chhist) == 0) { fprintf(stderr, "[chr] %llu reads:%c", n, 10);
              for (int i = 0; i < 128; i++) if (r[i])
                  fprintf(stderr, "   rdch ch%-3d %llu%c", i, r[i], 10); } } }
    /* Block (never fabricate) on an empty producer-fed read channel (opt-in
     * SPU_CH_BLOCK). RdEventStat now has a producer (the MFC tag-status event
     * raise above), but only block it when the SPU has actually enabled events
     * (event_mask != 0) -- a masked-off read must return 0 immediately, not
     * park forever. RdInMbox/RdSigNotify park on their PPU producers. */
    if (channel == SPU_RdInMbox || channel == SPU_RdSigNotify1 || channel == SPU_RdSigNotify2)
        spu_ch_wait(ctx, channel, "rdch");
    else if (channel == SPU_RdEventStat && ctx->event_mask != 0) {
#ifdef _WIN32
        if (spu_idleprobe_on()) {
            spu_resv_lost_poll(ctx);
            _InterlockedIncrement64((ctx->event_status & ctx->event_mask) ? &s_ip_ev_imm : &s_ip_ev_block);
            spu_idleprobe_tick();
        }
#endif
        spu_ch_wait(ctx, channel, "rdch");
    }
#ifdef _WIN32
    else if (channel == SPU_RdEventStat && spu_idleprobe_on())
        _InterlockedIncrement64(&s_ip_ev_nomask);
#endif

    uint32_t v = 0;

    { if (s_rdch_polltrace < 0) s_rdch_polltrace = getenv("SPU_POLLTRACE") ? 1 : 0;
      if (s_rdch_polltrace) { static uint64_t s_c[10] = {0}; static uint64_t s_tot = 0;
        int b = (channel==SPU_RdInMbox)?0:(channel==SPU_RdSigNotify1)?1:(channel==SPU_RdSigNotify2)?2:
                (channel==SPU_RdDec)?3:(channel==SPU_RdEventStat)?4:(channel==SPU_RdEventMask)?5:
                (channel==MFC_RdTagStat)?6:(channel==MFC_RdAtomicStat)?7:(channel==SPU_RdMachStat)?8:9;
        s_c[b]++;
        if ((++s_tot % 2000000) == 0)
          fprintf(stderr, "[rdch] InMbox=%llu Sig1=%llu Sig2=%llu Dec=%llu EvStat=%llu EvMask=%llu TagStat=%llu AtomStat=%llu MachStat=%llu other=%llu\n",
            (unsigned long long)s_c[0],(unsigned long long)s_c[1],(unsigned long long)s_c[2],(unsigned long long)s_c[3],
            (unsigned long long)s_c[4],(unsigned long long)s_c[5],(unsigned long long)s_c[6],(unsigned long long)s_c[7],
            (unsigned long long)s_c[8],(unsigned long long)s_c[9]); } }

    if (channel_is_mfc(channel)) {
        v = mfc_channel_read(mfc_for(ctx), ctx, channel);
        return spu_make_preferred_u32(v);
    }

    switch (channel) {
    case SPU_RdInMbox:
        if (ctx->rcv_evt_n > 0) { v = ctx->rcv_evt[ctx->rcv_evt_i++]; ctx->rcv_evt_n--; }
        else v = spu_channel_read(&ctx->ch_in_mbox);
        break;
    case SPU_RdSigNotify1:  v = spu_channel_read(&ctx->ch_sig_notify[0]); break;
    case SPU_RdSigNotify2:  v = spu_channel_read(&ctx->ch_sig_notify[1]); break;
    /* The decrementer must actually DECREMENT. Returning the latched WrDec
     * value verbatim makes every `rdch $ch8` deadline poll spin forever: the
     * elapsed-time term is always zero, so the deadline never passes. LBP's
     * wwsjob SPURS policy module hangs on exactly that at LS 0x2D68:
     *
     *     2d6c:  lqa   $2, 0x1530     ; deadline
     *     2d74:  rdch  $5, $ch8       ; now  <- always read 0
     *     2d78:  sf    $6, $2, $5     ; now - deadline
     *     2d80:  cgti  $5, $6, 0
     *     2d88:  binz  $2, $0         ; leave once it goes positive
     *
     * It never leaves, never reaches its first DMA, and blocks the workload.
     * Wraparound on subtract is deliberate -- it is what hardware does, and the
     * `cgti > 0` test above is written to tolerate it. */
    case SPU_RdDec: {
        /* Never armed by a WrDec: stamp the base on first read rather than
         * measuring from epoch 0, which would subtract the host's entire
         * uptime and hand back a wild value to code that has every right to
         * read the decrementer before writing it. */
        if (!ctx->dec_base_ns) ctx->dec_base_ns = spu_host_ns();
        v = ctx->decrementer - spu_dec_ticks(ctx->dec_base_ns, spu_host_ns());
        break;
    }
    case SPU_RdEventMask:   v = ctx->event_mask;                        break;
    case SPU_RdEventStat:   spu_resv_lost_poll(ctx); v = ctx->event_status; break;
    case SPU_RdMachStat:    v = (ctx->status == SPU_STATUS_RUNNING) ? 1 : 0; break;
    case SPU_RdSRR0:        v = ctx->srr0;                              break;
    default:
        v = 0;
        break;
    }
    return spu_make_preferred_u32(v);
}

/* The MFC channels (RdTagStat after every tag wait, RdAtomicStat after every
 * atomic) with neither read probe armed are only the engine read at the end of
 * spu_rdch_full: no wait applies to them. Taken here without its frame. */
static u128 spu_rdch_impl(spu_context* ctx, uint32_t channel)
{
    if (channel_is_mfc(channel) && s_rdch_chhist == 0 && s_rdch_polltrace == 0)
        return spu_make_preferred_u32(mfc_channel_read(mfc_for(ctx), ctx, channel));
    return spu_rdch_full(ctx, channel);
}

/* ===========================================================================
 * Channel count (rchcnt) -- how many entries can be read/written right now
 * ===========================================================================*/
static uint32_t spu_rchcnt_impl(spu_context* ctx, uint32_t channel)
{
    /* SPU_WHOPOLLS=<n>: rchcnt/park accounting PER SPU, printed every n calls
     * with the pc each SPU is sitting at.
     *
     * SPU_CHHIST sums every SPU into one histogram, which is exactly the wrong
     * shape for a deadlock: it showed rchcnt ch0/ch4 climbing past 1.7 billion
     * while MFC_WrTagUpdate (ch23) stayed frozen, i.e. somebody polls forever
     * and somebody else stopped doing DMA -- without saying whether that is one
     * SPU or two. The freeze under investigation is the PPU-side spin in
     * func_000D2298 waiting for spu4 to advance a counter at 0x002DF008, so
     * which SPU is parked, and on what, is the whole question. */
    { static int s_w = -1;
      if (s_w < 0) { const char* e = getenv("SPU_WHOPOLLS");
        s_w = e ? (atoi(e) > 0 ? atoi(e) : 4000000) : 0; }
      if (s_w) { static unsigned long long c[8][40]; static unsigned long long n;
          static uint32_t lastpc[8], lastst[8], lastmask[8];
          static uint32_t lastsig[8][2], lastmb[8], lastrea[8];
          static int lastrv[8], lastrd[8];
          static uint32_t lastline[8][8], lastls[8][8];
          static uint32_t lastlsa[8], lastr90[8];
          const unsigned sp = (unsigned)(ctx->spu_id & 7u);
          if (channel < 40u) c[sp][channel]++;
          lastpc[sp] = (uint32_t)ctx->pc & SPU_LS_MASK;
          lastst[sp] = ctx->event_status; lastmask[sp] = ctx->event_mask;
          lastsig[sp][0] = ctx->ch_sig_notify[0].count;
          lastsig[sp][1] = ctx->ch_sig_notify[1].count;
          lastmb[sp] = ctx->ch_in_mbox.count;
          lastrv[sp] = ctx->resv_valid; lastrea[sp] = ctx->resv_ea;
          lastlsa[sp] = ctx->mfc_lsa & SPU_LS_MASK;
          lastr90[sp] = ctx->gpr[90]._u32[0];
          lastrd[sp] = (ctx->resv_valid && vm_base && ctx->resv_ea)
                     ? (memcmp(vm_base + ctx->resv_ea, ctx->resv_line, 128) != 0)
                     : -1;
          { static int s_ld2 = -2; static uint32_t s_lo2;
            if (s_ld2 == -2) { const char* e5 = getenv("SPU_LSDUMP");
                               s_ld2 = e5 ? 1 : 0;
                               s_lo2 = e5 ? (uint32_t)strtoul(e5,0,16) : 0u; }
            if (s_ld2 && ctx->ls)
                for (int z = 0; z < 8; z++) {
                    const uint8_t* l8 = ctx->ls + ((s_lo2 + z * 4) & SPU_LS_MASK);
                    lastls[sp][z] = ((uint32_t)l8[0] << 24) | ((uint32_t)l8[1] << 16)
                                  | ((uint32_t)l8[2] << 8) | l8[3];
                } }
          for (int z = 0; z < 8; z++) {
              const uint8_t* b8 = ctx->resv_line + z * 4;
              lastline[sp][z] = ((uint32_t)b8[0] << 24) | ((uint32_t)b8[1] << 16)
                              | ((uint32_t)b8[2] << 8) | b8[3];
          }
          if ((++n % (unsigned long long)s_w) == 0) {
              fprintf(stderr, "[whopolls] %llu rchcnt calls\n", n);
              for (unsigned q = 0; q < 8; q++) {
                  int any = 0;
                  for (unsigned k = 0; k < 40; k++) if (c[q][k]) any = 1;
                  if (!any) continue;
                  /* The channel state each poll is actually testing. Counts
                   * alone cannot say whether a poll returns 0 or 1, and that is
                   * the difference between "the SPU is not being told" and "the
                   * SPU is told and ignores it". */
                  fprintf(stderr, "   spu%u pc=0x%05X ev[st=%08X mask=%08X]"
                                  " sig[%u %u] inmbox=%u", q, lastpc[q],
                          lastst[q], lastmask[q], lastsig[q][0], lastsig[q][1],
                          lastmb[q]);
                  /* The reservation is the other half of an evmask=0x400 wait:
                   * spu_resv_lost_poll returns immediately unless resv_valid,
                   * so a cleared reservation is indistinguishable from "nobody
                   * wrote the line" in event_status alone -- and they are
                   * different bugs. diff says whether the line has actually
                   * changed under the snapshot right now. */
                  /* mfc_lsa and r90 alongside the reservation. GETLLAR
                   * copies the line to &ls[mfc_lsa] and to resv_line from the
                   * same source, so a snapshot that disagrees with the local
                   * store can only mean mfc_lsa was not what the SPU asked for
                   * -- and the SPU computes both that LSA and the address its
                   * compare reads from r90. Printing the two together is what
                   * decides it. */
                  fprintf(stderr, " resv[v=%d ea=0x%08X diff=%d]"
                                  " mfc_lsa=0x%05X r90=0x%08X",
                          lastrv[q], lastrea[q], lastrd[q],
                          lastlsa[q], lastr90[q]);
                  /* And the line itself. "The reservation is intact and the
                   * line has not changed" still does not say what the SPU is
                   * waiting FOR; the words do. Snapshot side, so it is exactly
                   * what the SPU last read. */
                  /* SPU_LSDUMP=<hex LS offset>: 8 words of this SPU's local
                   * store. The reserved line says what the SPU can SEE; its LS
                   * says what it BELIEVES. For the spu4 deadlock those are the
                   * two numbers to compare -- its consumed counter is staged at
                   * LS 0x10888 (the counter PUT's lsa 0x10880, +8). */
                  { static int s_ld = -2; static uint32_t s_lo;
                    if (s_ld == -2) { const char* e4 = getenv("SPU_LSDUMP");
                                      s_ld = e4 ? 1 : 0;
                                      s_lo = e4 ? (uint32_t)strtoul(e4,0,16) : 0u; }
                    if (s_ld) {
                        fprintf(stderr, " ls[0x%05X:", s_lo);
                        for (int z = 0; z < 8; z++)
                            fprintf(stderr, " %08X", lastls[q][z]);
                        fprintf(stderr, "]");
                    } }
                  if (lastrv[q]) {
                      fprintf(stderr, " line[");
                      for (int z = 0; z < 8; z++)
                          fprintf(stderr, "%s%08X", z ? " " : "", lastline[q][z]);
                      fprintf(stderr, "]");
                  }
                  for (unsigned k = 0; k < 40; k++) if (c[q][k])
                      fprintf(stderr, " ch%u=%llu", k, c[q][k]);
                  fprintf(stderr, "\n");
              }
              fflush(stderr);
          } } }
    /* SPU_CHHIST also covers rchcnt. It used to instrument only wrch/rdch,
     * which is the one place a parked persistent worker is guaranteed NOT to
     * appear: park_on_empty_inmbox halts from inside THIS function, so a
     * worker that polls rchcnt and parks produced a completely empty channel
     * histogram and read as 'never touches a channel'. */
    { static int s_c = -1;
      if (s_c < 0) { const char* e = getenv("SPU_CHHIST");
        s_c = e ? (atoi(e) > 0 ? atoi(e) : 2000) : 0; }
      if (s_c) { static unsigned long long c[128]; static unsigned long long n;
          c[channel & 127]++;
          if ((++n % (unsigned long long)s_c) == 0) {
              fprintf(stderr, "[chc] %llu rchcnt:%c", n, 10);
              for (int i = 0; i < 128; i++) if (c[i])
                  fprintf(stderr, "   rchcnt ch%-3d %llu%c", i, c[i], 10);
              fflush(stderr); } } }
    { static int s_t = -1; if (s_t < 0) s_t = getenv("SPU_POLLTRACE") ? 1 : 0;
      if (s_t) { static uint64_t s_cnt[8] = {0}; static uint64_t s_total = 0;
        int b = (channel==SPU_RdInMbox)?0:(channel==SPU_RdEventStat)?1:(channel==SPU_RdSigNotify1)?2:
                (channel==SPU_RdSigNotify2)?3:(channel==MFC_RdTagStat)?4:(channel==SPU_WrOutMbox)?5:
                (channel==SPU_WrOutIntrMbox)?6:7;
        s_cnt[b]++;
        if ((++s_total % 2000000) == 0)
          fprintf(stderr, "[pollcnt] InMbox=%llu EvStat=%llu Sig1=%llu Sig2=%llu TagStat=%llu OutMbox=%llu OutIntr=%llu other=%llu (ch last=%u)\n",
                  (unsigned long long)s_cnt[0],(unsigned long long)s_cnt[1],(unsigned long long)s_cnt[2],
                  (unsigned long long)s_cnt[3],(unsigned long long)s_cnt[4],(unsigned long long)s_cnt[5],
                  (unsigned long long)s_cnt[6],(unsigned long long)s_cnt[7], channel); } }
    switch (channel) {
    case SPU_RdInMbox:
        /* Synchronous persistent-worker park: after its handshake the SPU polls
         * the inbound mailbox for PPU commands; if empty and parking is armed,
         * halt (longjmp out of spu_run_with_halt) instead of spinning forever. */
        /* A pending sys_spu_thread_receive_event reply counts as readable
         * mailbox words: the worker checks rchcnt to decide whether its reply
         * has arrived, and parking on an "empty" inbox that actually holds the
         * reply strands it. */
        if (ctx->park_on_empty_inmbox && ctx->rcv_evt_n == 0 &&
            ctx->ch_in_mbox.count == 0) {
            extern void spu_halt(spu_context*);
            spu_halt(ctx);
        }
        return (uint32_t)ctx->rcv_evt_n + ctx->ch_in_mbox.count;           /* readable */
    /* Free slots, CLAMPED. The queue behind each channel is SPU_CHANNEL_CAP
     * deep -- deeper than the hardware depth reported here -- so `count` can
     * exceed the depth and a bare subtraction underflows, telling the SPU it
     * has four billion free slots. That silently converts a bounded mailbox
     * into an unbounded one for any title that polls before writing, which is
     * every SPU-heavy one. */
    case SPU_WrOutMbox:
        return ctx->ch_out_mbox.count >= SPU_MBOX_DEPTH
             ? 0u : (uint32_t)(SPU_MBOX_DEPTH - ctx->ch_out_mbox.count);
    case SPU_WrOutIntrMbox:
        return ctx->ch_out_intr_mbox.count >= SPU_INTR_MBOX_DEPTH
             ? 0u : (uint32_t)(SPU_INTR_MBOX_DEPTH - ctx->ch_out_intr_mbox.count);
    case SPU_RdSigNotify1:   return ctx->ch_sig_notify[0].count;
    case SPU_RdSigNotify2:   return ctx->ch_sig_notify[1].count;
    case MFC_Cmd:            return MFC_QUEUE_DEPTH - mfc_for(ctx)->queue_count;
    /* An enabled event pending, or 0 -- NOT the `default: 1` this used to fall
     * through to. The SPU idiom is `rchcnt SPU_RdEventStat; brnz -> rdch`: it
     * asks whether an event is pending and only commits to the BLOCKING read if
     * the answer is yes. Answering 1 unconditionally lured it into a read that
     * then parked forever, because rdch correctly blocks while
     * (event_status & event_mask) == 0 -- rchcnt and rdch disagreed.
     *
     * ps1_netemu's audio SPU does exactly this at LS 0x8934 and parked at
     * 0x0A5E8 waiting for MFC_LLR_LOST_EVENT on a line nothing was ever going
     * to touch; on hardware it would simply have fallen through to 0x893C and
     * kept working. Same condition as spu_ch_ready's case, including the
     * lost-reservation poll, so the two now agree by construction. */
    case SPU_RdEventStat:
        spu_resv_lost_poll(ctx);
        return (ctx->event_status & ctx->event_mask) != 0;
    case MFC_RdTagStat:      return 1;  /* synchronous: status always ready */
    /* Stall-and-notify status is a single-value channel: count is 1 while a
     * newly-stalled tag is pending to be read, else 0. The wwsjob interrupt
     * handler gates on this (rchcnt $ch25; brz IhcExit) -- returning the old
     * default of 1 made it enter on spurious interrupts with an empty stat,
     * running IhcLoop on a zero mask (clz(0) -> bogus tagId/ack). */
    case MFC_RdListStallStat: return ctx->list_stall_stat ? 1 : 0;
    default:                 return 1;  /* default: channel ready */
    }
}

/* SPU_JOB_VERIFY (spu_sandbox.h): the channel ABI the lifted code and the
 * interpreter both call. A sandboxed clone's ops are answered by its sandbox
 * and reach nothing below; a recorded context journals each op and performs
 * it exactly as before. Off: one load and a not-taken branch -- the sandbox
 * half is out of line (spu_*_sbx), so the common path has no frame to set up
 * before it tail-calls the implementation. */
static __attribute__((noinline)) void spu_wrch_sbx(spu_context* ctx, uint32_t channel, const u128* value)
{
    spu_sbx* sb = spu_sbx_of(ctx);
    if (sb == 0) { spu_wrch_impl(ctx, channel, *value); return; }
    if (sb->mode != SPU_SBX_REC) { sb->ops->wrch(sb, ctx, channel, value->_u32[0]); return; }
    sb->ops->rec_chan(sb, ctx, SPU_SBX_EV_WRCH, channel, value->_u32[0]);
    spu_wrch_impl(ctx, channel, *value);
    if (channel == MFC_Cmd && spu_sbx_is_atomic(value->_u32[0]))
        sb->ops->rec_atomic(sb, ctx, value->_u32[0]);
}
void spu_wrch(spu_context* ctx, uint32_t channel, u128 value)
{
    if (__builtin_expect(g_spu_sbx_live != 0, 0)) { spu_wrch_sbx(ctx, channel, &value); return; }
    spu_wrch_impl(ctx, channel, value);
}
static __attribute__((noinline)) u128 spu_rdch_sbx(spu_context* ctx, uint32_t channel)
{
    spu_sbx* sb = spu_sbx_of(ctx);
    if (sb == 0) return spu_rdch_impl(ctx, channel);
    if (sb->mode != SPU_SBX_REC) return spu_make_preferred_u32(sb->ops->rdch(sb, ctx, channel));
    const u128 v = spu_rdch_impl(ctx, channel);   /* may block: journaled with what it got */
    sb->ops->rec_chan(sb, ctx, SPU_SBX_EV_RDCH, channel, v._u32[0]);
    return v;
}
u128 spu_rdch(spu_context* ctx, uint32_t channel)
{
    if (__builtin_expect(g_spu_sbx_live != 0, 0)) return spu_rdch_sbx(ctx, channel);
    return spu_rdch_impl(ctx, channel);
}
static __attribute__((noinline)) uint32_t spu_rchcnt_sbx(spu_context* ctx, uint32_t channel)
{
    spu_sbx* sb = spu_sbx_of(ctx);
    if (sb == 0) return spu_rchcnt_impl(ctx, channel);
    if (sb->mode != SPU_SBX_REC) return sb->ops->rchcnt(sb, ctx, channel);
    const uint32_t v = spu_rchcnt_impl(ctx, channel);
    sb->ops->rec_chan(sb, ctx, SPU_SBX_EV_RCHCNT, channel, v);
    return v;
}
uint32_t spu_rchcnt(spu_context* ctx, uint32_t channel)
{
    if (__builtin_expect(g_spu_sbx_live != 0, 0)) return spu_rchcnt_sbx(ctx, channel);
    return spu_rchcnt_impl(ctx, channel);
}

/* ===========================================================================
 * Indirect-branch dispatch + function registry
 * ===========================================================================*/
typedef void (*spu_fn)(spu_context*);

typedef struct {
    uint32_t addr;
    spu_fn   fn;
    int      image_id;   /* which recompiled image this function belongs to */
} spu_reg_entry;

/* One entry per lifted SPU function across EVERY registered image, and a game
 * that lifts its whole SPU workload set has a lot of them: Yakuza: Dead Souls
 * registers ~170k (cri_audio alone is ~35k, gs_task ~9k, the job binaries ~11k).
 * At 65536 the registry silently truncated every image registered past the cap
 * -- and the SPURS job-chain policy, the job binaries and the Edge geometry
 * task (gs_task) register LAST, so their functions were dropped wholesale and
 * every indirect branch into them fell through to a branch-to-0. Size it for
 * the real workload; the overflow is now loud (see spu_register_function). */
#define SPU_FN_REGISTRY_MAX 262144
static spu_reg_entry s_registry[SPU_FN_REGISTRY_MAX];
static uint32_t s_registry_count = 0;

/* Accessor for the sampling profiler in ppu_loader.cpp. Its address->function
 * map is built from the PPU table alone, which leaves the SPU-lifted bodies as
 * unowned gaps -- and an [entry, next_entry) extent then charges every SPU
 * sample to whichever PPU function happens to precede it. That produced a
 * confident and completely wrong "99% of guest time in one PPU function".
 * Handing the SPU host pointers over lets the map cover both, so the gaps are
 * real entries and the extents mean something. */
uint32_t spu_registry_size(void) { return s_registry_count; }

/* DMA skip windows (spu_dma.h spu_dma_skip_hit). Set before the first SPU
 * thread runs; 0 windows leaves the transfer path as it was. */
volatile int g_spu_dma_skip_n = 0;
spu_dma_skip_win g_spu_dma_skip[4];
int spu_dma_skip_set(int image_id, uint32_t lo, uint32_t hi)
{
    if (g_spu_dma_skip_n >= 4 || hi <= lo) return 0;
    g_spu_dma_skip[g_spu_dma_skip_n].image = image_id;
    g_spu_dma_skip[g_spu_dma_skip_n].lo = lo;
    g_spu_dma_skip[g_spu_dma_skip_n].hi = hi;
    g_spu_dma_skip_n++;
    return 1;
}
/* Every window off (a title whose replacement work became unavailable puts
 * the job back whole: its transfers move bytes again from the next one on). */
void spu_dma_skip_clear(void) { g_spu_dma_skip_n = 0; }

static void spu_ibfast_regs_changed(void);
spu_fn spu_registry_replace(int image_id, uint32_t addr, spu_fn fn)
{
    for (uint32_t i = 0; i < s_registry_count; i++)
        if (s_registry[i].addr == addr && s_registry[i].image_id == image_id) {
            spu_fn old = s_registry[i].fn;
            s_registry[i].fn = fn;
            spu_ibfast_regs_changed();
            return old;
        }
    return NULL;
}

int spu_registry_entry(uint32_t i, void** host, uint32_t* ls_addr)
{
    if (i >= s_registry_count) return 0;
    if (host)    *host    = (void*)s_registry[i].fn;
    if (ls_addr) *ls_addr = s_registry[i].addr;
    return 1;
}

/* Hash index over the registry. spu_lookup runs on EVERY guest indirect
 * branch -- with the Bink decoder live that is millions of dispatches per
 * second, and the old linear scan (~950 binkspu entries walked per branch)
 * dominated movie playback. Buckets chain in REGISTRATION ORDER (tail
 * append) so the first-registered-match-wins semantics of the linear scan
 * are preserved exactly; the image-id wildcard rules stay in the bucket
 * walk, which is 1-3 entries (same LS addr across overlapping images).
 * Registration is startup-single-threaded; lookups treat the index as
 * read-only. Chain links store index+1 so zero-init means "empty". */
#define SPU_FN_HASH_SIZE 131072   /* power of two, ~= MAX/2 -> load factor ~2 */
static uint32_t s_hash_head[SPU_FN_HASH_SIZE];
static uint32_t s_hash_tail[SPU_FN_HASH_SIZE];
static uint32_t s_hash_next[SPU_FN_REGISTRY_MAX];

static inline uint32_t spu_fn_hash(uint32_t addr)
{
    return ((addr >> 2) * 2654435761u) & (SPU_FN_HASH_SIZE - 1);
}

/* Image currently being registered. SPURS images (kernel/policy/job) overlap in
 * LS, so each registers under a distinct id via spu_begin_image() before calling
 * its (prefixed) spu_recomp_register(). Single-image callers leave it 0. */
static int s_reg_image = 0;
void spu_begin_image(int image_id) { s_reg_image = image_id; }

/* Cached computed-branch dispatch (spu_context.ibc; spu_indirect_branch below
 * and spu_ib_inline in spu_context.h). s_ibfast_on: -1 = environment not read
 * yet, 0 = off for this run, 1 = on, 2 = check mode (spu_ibfast_init).
 * s_ibfast_gen counts the registrations
 * of anything the resolver reads (functions, stack-reset entries, taskset
 * task entries and ELFs): each one moves g_spu_ibfast, so every context's
 * cached answers stop matching. Registration runs from static constructors
 * before the SPU threads start; a late one is still seen, as by spu_lookup's
 * own cache. */
#ifdef SPU_IBC_STATS
unsigned long long g_spu_ibc_stat[5];
/* The counters, every 2^22 full resolutions (SPU_IBC_STATS builds only;
 * the increments are not atomic, so the sums across SPU threads are
 * approximate). Build every TU with SPU_IBC_STATS: lifted code counts the
 * inline hits (spu_ib_inline). */
static void spu_ibc_stat_report(void)
{
    fprintf(stderr, "[spu-ibc] stats: inline-hits=%llu resolver-cache-hits=%llu fills=%llu "
            "full-resolutions=%llu checked=%llu\n", g_spu_ibc_stat[0], g_spu_ibc_stat[1],
            g_spu_ibc_stat[2], g_spu_ibc_stat[3], g_spu_ibc_stat[4]);
}
#endif
static int s_ibfast_on = -1;
static uint32_t s_ibfast_gen = 1;
/* Save-state SPU park (spu_drain.c spu_ss_force_hops): while held the inline
 * hop stays off, so every computed branch goes through a drain loop. */
static volatile int s_ibfast_held = 0;
static void spu_ibfast_regs_changed(void)
{
    if (++s_ibfast_gen == 0) s_ibfast_gen = 1;
    if (s_ibfast_on == 1 && !s_ibfast_held) g_spu_ibfast = s_ibfast_gen;
}
void spu_ibfast_hold(int on)
{
    s_ibfast_held = on;
    g_spu_ibfast = (!on && s_ibfast_on == 1) ? s_ibfast_gen : 0;
}

void spu_register_function(uint32_t addr, spu_fn fn)
{
    if (s_registry_count >= SPU_FN_REGISTRY_MAX) {
        /* Silent truncation here dropped whole late-registered SPU images and
         * cost a multi-round hunt (the branch-to-0 looked like a lifter/overlay
         * bug). Never again: say so, once, loudly, with the number to raise the
         * cap to. */
        static int warned = 0;
        if (!warned) {
            warned = 1;
            fprintf(stderr,
                    "[spu] FATAL: SPU function registry full at %u entries "
                    "(SPU_FN_REGISTRY_MAX=%u) -- image %d function 0x%05X and all "
                    "later registrations DROPPED. Raise SPU_FN_REGISTRY_MAX.\n",
                    s_registry_count, (unsigned)SPU_FN_REGISTRY_MAX,
                    s_reg_image, addr);
            fflush(stderr);
        }
        return;
    }
    uint32_t i = s_registry_count;
    s_registry[i].addr = addr;
    s_registry[i].fn = fn;
    s_registry[i].image_id = s_reg_image;
    s_registry_count = i + 1;
    uint32_t h = spu_fn_hash(addr);
    s_hash_next[i] = 0;
    if (s_hash_head[h] == 0)
        s_hash_head[h] = i + 1;
    else
        s_hash_next[s_hash_tail[h] - 1] = i + 1;
    s_hash_tail[h] = i + 1;
    spu_ibfast_regs_changed();
}

/* Report a CROSS-IMAGE match: the registry served a function some other image
 * registered at this address, because one side's image_id was the 0 wildcard.
 *
 * This is a real hazard, reported with evidence by @canersaka (#59): SPURS job
 * chains load job binaries into descriptor-assigned LS slots, so the same binary
 * can sit at different addresses on different rounds. If the lift was fixed-base
 * and the exact match misses, the wildcard can serve ANOTHER image's function at
 * that address -- the job then runs the wrong program end to end, returns
 * cleanly, and the only symptom is something three layers downstream that never
 * happens. Their words: one log line would have saved a day.
 *
 * Logging, not refusing. Refusing the wildcard outright was measured and does
 * NOT survive contact: a dormant task image can register spans overlapping the
 * resident kernel's low LS range, so a legitimate service-to-kernel yield gets
 * falsely rejected. Telling resident from dormant needs residency tracking the
 * registry does not have. So this reports and keeps going.
 *
 * Deduped per (addr, from, to): spu_lookup runs millions of times a second, and
 * a substitution that repeats every dispatch would bury the log it is meant to
 * make readable. */
static void spu_report_cross_image(uint32_t addr, int want, int got)
{
    enum { SEEN_MAX = 64 };
    static struct { uint32_t addr; int want, got; } seen[SEEN_MAX];
    static unsigned n_seen = 0;
    for (unsigned i = 0; i < n_seen; i++)
        if (seen[i].addr == addr && seen[i].want == want && seen[i].got == got)
            return;
    if (n_seen < SEEN_MAX) {
        seen[n_seen].addr = addr; seen[n_seen].want = want; seen[n_seen].got = got;
        n_seen++;
    }
    fprintf(stderr,
            "[spu] CROSS-IMAGE dispatch: LS 0x%05X requested by image %d, served "
            "by image %d's function (id-0 wildcard). If this job was loaded at a "
            "runtime-chosen base, it may be running the WRONG program -- see "
            "issue #59.\n", addr, want, got);
}

/* SPU_INTERP_IMG=<id>[,<id>|<lo>-<hi>...]: every execution of the listed
 * images' code runs in the SPU interpreter instead of their lifted functions
 * -- an A/B test of a suspect lift (job modules 200-226, JobChain/plugin PIC
 * images 130-164; not the kernel or policy modules). Lifted code never calls
 * across images, so it suffices that no lookup resolves into a listed image:
 * spu_lookup's hit path refuses it and sets g_spu_lookup_gated, which makes
 * spu_indirect_branch / spu_lifted_lookup / drain-resume stop resolving and
 * hand the pc to the interpreter (spu_interp_listed). Residency bookkeeping
 * is untouched. The interpreter is ~50x slower. */
static unsigned char s_interp_img[512];
static volatile int s_interp_img_on = -1;
static void spu_interp_img_init(void)
{
    const char* e = getenv("SPU_INTERP_IMG");
    int any = 0;
    while (e && *e) {
        char* end; long lo = strtol(e, &end, 0), hi = lo;
        if (end == e) break;
        if (*end == '-') { const char* s2 = end + 1; hi = strtol(s2, &end, 0); if (end == s2) hi = lo; }
        for (long i = lo; i <= hi && i < 512; i++) if (i > 0) { s_interp_img[i] = 1; any = 1; }
        e = (*end == ',') ? end + 1 : end;
        if (*e && *e != ',' && (*e < '0' || *e > '9')) break;
    }
    if (any) fprintf(stderr, "[spu-interp-img] listed images run in the interpreter (SPU_INTERP_IMG=%s)\n",
                     getenv("SPU_INTERP_IMG"));
    s_interp_img_on = any;
}

/* Per-thread direct-mapped cache in front of the registry walk.
 *
 * A bucket chains every image that registered a function at that LS address,
 * in registration order, and the walk is a chain of dependent loads through
 * s_hash_next / s_registry. Images lifted at a shared base make those chains
 * long exactly where dispatch is hot: inFamous 2's 35 --pic images all lift at
 * 0x20000, so a job calling a DA7ABA5E plugin's entry (0x20030, image 164 --
 * registered last) walked 35 entries per call. The answer for a key never
 * changes while the registry does not: it is append-only, the first
 * registered match wins, and a later registration can only turn a miss into a
 * hit. So each SPU thread keeps the last answer per key, and drops them all
 * when s_registry_count moves. Registration runs from static constructors,
 * before any SPU thread (the index is read without locks for the same reason).
 *
 * Cached: misses, and hits in exactly the requested image. Not cached (the
 * walk runs every time, as before): a cross-image wildcard hit (it reports),
 * and everything while SPU_INTERP_IMG is armed (a hit there gates). */
#define SPU_LKC_BITS 10
typedef struct { uint32_t addr; int32_t img; spu_fn fn; } spu_lkc_ent;
static SPU_TLS spu_lkc_ent t_lkc[1u << SPU_LKC_BITS];
static SPU_TLS uint32_t    t_lkc_gen;   /* s_registry_count the entries belong to */
#define SPU_LKC_NOIMG ((int32_t)0x80000000)   /* an invalidated entry's image: never looked up */
static SPU_TLS int t_lk_wild;   /* set by a wildcard (cross-image) hit; spu_indirect_branch clears it */

/* The registry walk (the whole lookup before the cache). *exact: the answer
 * may be cached -- a miss, or a hit registered under image_id itself. */
static spu_fn spu_lookup_walk(uint32_t addr, int image_id, int* exact)
{
    /* Match the context's active image; image_id 0 (context or entry) matches
     * any, for back-compat with single-image contexts. */
    for (uint32_t n = s_hash_head[spu_fn_hash(addr)]; n; n = s_hash_next[n - 1]) {
        const spu_reg_entry* e = &s_registry[n - 1];
        if (e->addr == addr &&
            (image_id == 0 || e->image_id == 0 || e->image_id == image_id)) {
            *exact = 0;
            /* SPU_INTERP_IMG: a listed image's code is interpreted -- refuse
             * the hit and stop the walk (no fall-through to another image). */
            if (s_interp_img_on > 0 && e->image_id > 0 && e->image_id < 512 && s_interp_img[e->image_id]) {
                g_spu_lookup_gated = 1;
                return NULL;
            }
            /* One compare on the return path; the report itself is rare. */
            if (e->image_id != image_id) {
                spu_report_cross_image(addr, image_id, e->image_id);
                t_lk_wild = 1;
            } else
                *exact = 1;
            return e->fn;
        }
    }
    *exact = 1;
    return NULL;
}

spu_fn spu_lookup(uint32_t addr, int image_id)   /* exported: clang-built fast-path dispatch (spu_dispatch_mt.c) needs it */
{
    if (s_interp_img_on < 0) spu_interp_img_init();
    int exact;
    if (__builtin_expect(s_interp_img_on != 0 || image_id == SPU_LKC_NOIMG, 0))
        return spu_lookup_walk(addr, image_id, &exact);
    const uint32_t gen = s_registry_count;
    if (__builtin_expect(t_lkc_gen != gen, 0)) {
        for (uint32_t i = 0; i < (1u << SPU_LKC_BITS); i++) {
            t_lkc[i].addr = 0xFFFFFFFFu; t_lkc[i].img = SPU_LKC_NOIMG; t_lkc[i].fn = NULL;
        }
        t_lkc_gen = gen;
    }
    spu_lkc_ent* c = &t_lkc[(((addr >> 2) ^ ((uint32_t)image_id * 0x9E3779B1u)) * 0x85EBCA77u)
                            >> (32 - SPU_LKC_BITS)];
    if (__builtin_expect(c->addr == addr && c->img == image_id, 1)) return c->fn;
    const spu_fn fn = spu_lookup_walk(addr, image_id, &exact);
    if (exact) { c->addr = addr; c->img = image_id; c->fn = fn; }
    return fn;
}

/* Which image registered a function at this LS address, or -1 if none did.
 *
 * Deliberately NOT spu_lookup(addr, 0): that call means "dispatch here in a
 * context with no image", so it reports a cross-image substitution for every
 * hit in a real image. This is a question about the registry, not a dispatch,
 * and it runs once per SPU thread start. First match wins, in registration
 * order, so it agrees with which function spu_lookup would actually serve. */
int spu_image_of_function(uint32_t addr)
{
    for (uint32_t n = s_hash_head[spu_fn_hash(addr)]; n; n = s_hash_next[n - 1]) {
        const spu_reg_entry* e = &s_registry[n - 1];
        if (e->addr == addr) return e->image_id;
    }
    return -1;
}

/* Does a lifted function exist at this LS address (any image)? Lets the lv2
 * layer decide between real SPU execution and the PPU-fallback paths. */
int spu_have_function(uint32_t addr)
{
    return spu_image_of_function(addr) >= 0;
}

/* The pure interpreter's fast-path "is this LSA already lifted?" probe
 * (spu_interp.c, rejoin path). It IS the registry lookup, so overlay eviction and
 * self-modifying-code invalidation are honored automatically. Lived in
 * spu_fn_registry.c before the registry was consolidated into this TU. */
/* Drop a --pic slot whose bytes no longer match its image (see
 * spu_pic_slot_intact): the pc then resolves like any unlifted code. */
void spu_pic_slot_drop(spu_context* ctx, unsigned s, uint32_t pc)
{
    static volatile long n;
    long k = _InterlockedIncrement(&n);
    if (k <= 16 || (k & 1023) == 0)
        fprintf(stderr, "[spu-pic] image %d @0x%05X+0x%X replaced (bytes at pc 0x%05X differ) -- slot dropped (#%ld)\n",
                ctx->resident_code[s].image_id, ctx->resident_code[s].lsa,
                ctx->resident_code[s].size, pc & SPU_LS_MASK, k);
    ctx->resident_code[s].image_id = 0;
    spu_res_changed(ctx);
}

spu_lifted_fn spu_lifted_lookup(const spu_context* ctx, uint32_t lsa)
{
    g_spu_lookup_gated = 0;
    if (!ctx) return (spu_lifted_fn)spu_lookup(lsa, 0);
    if (spu_sbx_isolated(ctx)) return NULL;   /* SPU_JOB_VERIFY clone: pure interpretation */
    /* Resolve in the same order as spu_indirect_branch: co-resident code
     * regions, the launched task, the streamed overlay, then the base image.
     * The interpreter rejoins lifted code only where this finds a function,
     * and a base-image-only lookup never matched policy-module code: inFamous
     * 2's Wws_Job PM (a sticky region at LS 0xA00) entered the interpreter
     * from its stall-notify handler's SMC stub and stayed there for good --
     * and the interpreter takes no interrupts, so every later DMA-list stall
     * went unserviced and the job pipeline wedged. */
    for (unsigned slot = 0; slot < 4; ++slot) {
        if (ctx->resident_code[slot].image_id && lsa >= ctx->resident_code[slot].lsa &&
            lsa - ctx->resident_code[slot].lsa < ctx->resident_code[slot].size) {
            uint32_t pb = ctx->resident_code[slot].pic_base;
            if (!pb) return (spu_lifted_fn)spu_lookup(lsa, ctx->resident_code[slot].image_id);
            if (!spu_pic_slot_intact(ctx, slot, lsa)) {
                spu_pic_slot_drop((spu_context*)ctx, slot, lsa); continue; }
            /* A --pic image: look up its lift address, and publish the bias
             * its code will run with (the caller dispatches it next). */
            ((spu_context*)ctx)->pic_bias = ctx->resident_code[slot].lsa - pb;
            return (spu_lifted_fn)spu_lookup(lsa - ctx->pic_bias, ctx->resident_code[slot].image_id);
        }
    }
    spu_fn fn = NULL;
    if (ctx->resident_task) fn = spu_lookup(lsa, ctx->resident_task);
    if (!fn && !g_spu_lookup_gated && ctx->resident_ovl) fn = spu_lookup(lsa, ctx->resident_ovl);
    if (!fn && !g_spu_lookup_gated) fn = spu_lookup(lsa, ctx->image_id);
    return (spu_lifted_fn)fn;
}

/* ---- Swappable code overlays (see spu_context.resident_ovl) --------------
 * A title registers each runtime-streamed overlay's SOURCE content EA with
 * the image id its lifted functions were registered under. The MFC GET path
 * marks that overlay resident in the streaming context; dispatch retries a
 * primary-image miss against the resident overlay's registry. */
typedef struct { uint32_t src_ea; int image_id; uint8_t sig[16]; int has_sig; uint32_t span; int sticky;
                 uint32_t pic_base; uint32_t content_ea; } spu_ovl_src;
/* 6 FMOD codec/DSP overlays + up to 89 WWS job-code modules (all stream into
 * the same job code buffer at LS 0x4000, dispatched by content signature). */
#define SPU_OVL_SRC_MAX 192
static spu_ovl_src s_ovl_src[SPU_OVL_SRC_MAX];
static int s_ovl_src_count = 0;

/* Every MFC GET (and every element of a GET list) asks spu_overlay_note_get
 * whether it brought in a registered code image: a walk over the whole table
 * (~100 entries in inFamous 2, 62 of them a 16-byte signature compare). Almost
 * no transfer is code, so two 4096-bit filters answer "certainly not" first:
 * one over the source EAs of the EA-keyed entries, one over the first 8 bytes
 * of the signatures. A transfer that passes either runs the unchanged walk, so
 * a false positive only costs the walk it always used to cost. Both are
 * filled where entries are appended (registration: static constructors). */
static uint64_t s_ovl_ea_filter[64], s_ovl_sig_filter[64];
static inline uint32_t spu_ovl_fh(uint64_t k) { return (uint32_t)((k * 0x9E3779B97F4A7C15ull) >> 52); }
static void spu_ovl_filter_add(const spu_ovl_src* o)
{
    uint64_t k;
    if (o->has_sig) memcpy(&k, o->sig, 8); else k = o->src_ea;
    const uint32_t h = spu_ovl_fh(k);
    (o->has_sig ? s_ovl_sig_filter : s_ovl_ea_filter)[h >> 6] |= 1ull << (h & 63);
}
/* Could any entry match this GET (the hit test of the walk in note_get)? */
static inline int spu_ovl_may_match(uint32_t ea, const uint8_t* ls, uint32_t size)
{
    uint32_t h = spu_ovl_fh(ea);
    if ((s_ovl_ea_filter[h >> 6] >> (h & 63)) & 1) return 1;
    if (size < 64u) return 0;          /* a signature hit needs >= 64 (--pic) / 512 bytes */
    uint64_t k; memcpy(&k, ls, 8);
    h = spu_ovl_fh(k);
    return (int)((s_ovl_sig_filter[h >> 6] >> (h & 63)) & 1);
}
/* Index+1 of the first entry per image that has a span (0 = none): what
 * spu_ovl_image_sticky scanned the table for, on every DMA into a resident
 * code region. Recorded when the span is set; sticky is read from the entry. */
#define SPU_OVL_IMG_IDX 512
static uint16_t s_ovl_first_span[SPU_OVL_IMG_IDX];
static void spu_ovl_note_span(int i)
{
    const int img = s_ovl_src[i].image_id;
    if (img >= 0 && img < SPU_OVL_IMG_IDX && !s_ovl_first_span[img])
        s_ovl_first_span[img] = (uint16_t)(i + 1);
}

void spu_overlay_register_source(uint32_t content_ea, int image_id)
{
    if (s_ovl_src_count < SPU_OVL_SRC_MAX) {
        s_ovl_src[s_ovl_src_count].src_ea = content_ea;
        s_ovl_src[s_ovl_src_count].image_id = image_id;
        s_ovl_src[s_ovl_src_count].has_sig = 0;
        spu_ovl_filter_add(&s_ovl_src[s_ovl_src_count]);
        s_ovl_src_count++;
    }
}

/* Register a bounded code image that may coexist with other streamed images.
 * Its functions must be translated at the local-store addresses used by the title. */
void spu_overlay_register_region(uint32_t content_ea, uint32_t span, int image_id)
{
    if (!span || span > SPU_LS_SIZE || s_ovl_src_count >= SPU_OVL_SRC_MAX) return;
    spu_overlay_register_source(content_ea, image_id);
    s_ovl_src[s_ovl_src_count - 1].span = span;
    spu_ovl_note_span(s_ovl_src_count - 1);
}

/* Like spu_overlay_register_region, but the region survives DMAs that write
 * INTO it from elsewhere. A SPURS policy module keeps its own variables (job
 * state, list elements, buffers) inside its loaded image, so the first data
 * DMA would otherwise drop the whole module and every pc in it would miss.
 * It is replaced only when another registered image is DMA'd to the same LS
 * address. (inFamous 2: libsre kernel + PMs at 0xA00, tools/lift_policy.py.) */
void spu_overlay_register_region_sticky(uint32_t content_ea, uint32_t span, int image_id)
{
    spu_overlay_register_region(content_ea, span, image_id);
    if (s_ovl_src_count && s_ovl_src[s_ovl_src_count - 1].image_id == image_id)
        s_ovl_src[s_ovl_src_count - 1].sticky = 1;
}

/* A position-independent code image (tools/lift_jobchain.py, spu_lifter.py
 * --pic): lifted once at pic_base, run wherever it is DMA'd. SPURS JobChain
 * job binaries are loaded at whatever LS address the policy module's buffer
 * allocation gives them -- inFamous 2's menu loads them at 20+ addresses --
 * so no fixed-address lift can match them and every one ran interpreted. */
void spu_overlay_register_region_pic(uint32_t content_ea, uint32_t span, int image_id,
                                     uint32_t pic_base, const uint8_t* sig)
{
    /* SPU_PIC_SKIP=<lo>-<hi>[,...]: leave those --pic images unregistered (they
     * run in the interpreter) -- bisects a lifted image that misbehaves. */
    { const char* e = getenv("SPU_PIC_SKIP");
      while (e && *e) { int lo = 0, hi = 0, n = sscanf(e, "%d-%d", &lo, &hi);
          if (n == 1) hi = lo;
          if (n >= 1 && image_id >= lo && image_id <= hi) {
              fprintf(stderr, "[spu-ovl] SPU_PIC_SKIP: image %d (ea 0x%08X) not registered\n",
                      image_id, content_ea);
              return; }
          e = strchr(e, ','); if (e) e++; } }
    spu_overlay_register_region(content_ea, span, image_id);
    if (s_ovl_src_count && s_ovl_src[s_ovl_src_count - 1].image_id == image_id) {
        s_ovl_src[s_ovl_src_count - 1].pic_base = pic_base;
        s_ovl_src[s_ovl_src_count - 1].content_ea = content_ea;
    }
    /* Also by content: a job may stream the same binary from a copy (inFamous
     * 2's WWS jobs call a JobChain-format binary they DMA themselves). */
    if (sig && s_ovl_src_count < SPU_OVL_SRC_MAX) {
        spu_ovl_src* o = &s_ovl_src[s_ovl_src_count++];
        memset(o, 0, sizeof *o);
        o->image_id = image_id; o->span = span; o->pic_base = pic_base;
        o->content_ea = content_ea;
        memcpy(o->sig, sig, 16); o->has_sig = 1;
        spu_ovl_filter_add(o);
        if (span) spu_ovl_note_span(s_ovl_src_count - 1);
    }
}

static int spu_ovl_image_sticky(int image_id)
{
    if (image_id >= 0 && image_id < SPU_OVL_IMG_IDX) {
        const unsigned i = s_ovl_first_span[image_id];
        return i ? s_ovl_src[i - 1].sticky : 0;
    }
    for (int i = 0; i < s_ovl_src_count; i++)
        if (s_ovl_src[i].image_id == image_id && s_ovl_src[i].span) return s_ovl_src[i].sticky;
    return 0;
}

/* Register one-way runtime entries that replace the guest call stack.
 * Matching the resolved function, not just its LS address, avoids affecting
 * unrelated overlays using the same address. Registration precedes execution. */
static struct { uint32_t entry; int image_id; } s_stack_reset[16];
static unsigned s_stack_reset_count;
/* The entries' pcs, for the drain hop (spu_drain.c spu_tlc_body), which only
 * calls spu_check_stack_reset when ctx->pc is one of them. */
unsigned g_spu_srst_n;
uint32_t g_spu_srst_pc[16];
void spu_register_stack_reset_entry(uint32_t entry, int image_id)
{
    if (s_stack_reset_count < 16) {
        s_stack_reset[s_stack_reset_count].entry = entry & SPU_LS_MASK;
        s_stack_reset[s_stack_reset_count++].image_id = image_id;
        g_spu_srst_pc[g_spu_srst_n] = entry & SPU_LS_MASK;
        g_spu_srst_n = s_stack_reset_count;
        spu_ibfast_regs_changed();
    }
}

/* Also called before direct trampoline transfers: generated calls can enter
 * a stack-switching routine without going through spu_indirect_branch. */
void spu_check_stack_reset(spu_context* ctx, void (*fn)(spu_context*))
{
    if (!ctx->host_depth || !s_spu_halt_armed || ctx->policy_mode) return;
    for (unsigned i = 0; i < s_stack_reset_count; ++i)
        if (ctx->pc == s_stack_reset[i].entry &&
            fn == spu_lookup(ctx->pc, s_stack_reset[i].image_id)) {
            g_spu_trampoline_fn = 0;
            longjmp(s_spu_halt_env, 2);
        }
}

/* SPURS taskset TASK entries (see spu_context.resident_task). A taskset can hold
 * several tasks whose lifts share the SAME LS base -- the co-resident task-code
 * region -- so no LS address identifies which task owns it. The title registers
 * each task's ELF ENTRY point with the image id its functions were registered
 * under; spu_indirect_branch adopts that image the moment the policy branches
 * into the entry from outside the region. This is what lets each such task be
 * registered under its own real image id instead of the id-0 wildcard, so a
 * dormant co-resident task can no longer shadow the one the policy launched. */
#define SPU_TASK_ENTRY_MAX 16
static struct { uint32_t entry; int image_id; } s_task_entry[SPU_TASK_ENTRY_MAX];
static int s_task_entry_count = 0;
void spu_taskset_register_task_entry(uint32_t entry, int image_id)
{
    if (s_task_entry_count < SPU_TASK_ENTRY_MAX) {
        s_task_entry[s_task_entry_count].entry = entry & SPU_LS_MASK;
        s_task_entry[s_task_entry_count].image_id = image_id;
        s_task_entry_count++;
        spu_ibfast_regs_changed();
    }
}
static int spu_taskset_task_image(uint32_t entry)
{
    for (int i = 0; i < s_task_entry_count; i++)
        if (s_task_entry[i].entry == entry) return s_task_entry[i].image_id;
    return 0;
}
/* Resume PCs and even fresh entry PCs overlap between task ELFs. The
 * taskset policy's TaskInfo identifies which ELF it has actually loaded. */
static struct { uint32_t elf_ea; int image_id, policy_image_id; }
    s_task_elf[SPU_TASK_ENTRY_MAX];
static int s_task_elf_count;
void spu_taskset_register_task_elf(uint32_t elf_ea, int image_id, int policy_image_id)
{
    if (s_task_elf_count < SPU_TASK_ENTRY_MAX) {
        s_task_elf[s_task_elf_count].elf_ea = elf_ea & ~7u;
        s_task_elf[s_task_elf_count].image_id = image_id;
        s_task_elf[s_task_elf_count++].policy_image_id = policy_image_id;
        spu_ibfast_regs_changed();
    }
}
/* The taskset PM may be a co-resident code REGION (real libsre kernel; see
 * spu_overlay_register_region_sticky) rather than the resident overlay. */
static int spu_code_slot_holds(const spu_context* ctx, int image_id)
{
    for (unsigned slot = 0; slot < 4; ++slot)
        if (ctx->resident_code[slot].image_id == image_id) return 1;
    return 0;
}
static int spu_taskset_resident_image(const spu_context* ctx)
{
    const uint8_t* p = ctx->ls + 0x2794; /* SpursTasksetContext.taskInfo.elf */
    uint32_t elf = (((uint32_t)p[0] << 24) | ((uint32_t)p[1] << 16) |
                    ((uint32_t)p[2] << 8) | p[3]) & ~7u;
    for (int i = 0; i < s_task_elf_count; ++i)
        if (s_task_elf[i].elf_ea == elf &&
            (s_task_elf[i].policy_image_id == ctx->resident_ovl ||
             spu_code_slot_holds(ctx, s_task_elf[i].policy_image_id)))
            return s_task_elf[i].image_id;
    return 0;
}
/* Lowest LS address of the shared task-code region: the taskset tasks all lift
 * at LS 0x3000 (below it is the SPURS kernel/policy/context, 0x290..0x2FFF). */
#define SPU_TASKSET_TASK_LO 0x3000u

/* Content-signature variant: FMOD COPIES codec overlays to the heap before
 * streaming them into the swap slot, so the source EA is unknowable ahead of
 * time -- match the first 16 bytes of the streamed content instead. */
void spu_overlay_register_sig(const uint8_t sig[16], int image_id)
{
    if (s_ovl_src_count < SPU_OVL_SRC_MAX) {
        s_ovl_src[s_ovl_src_count].src_ea = 0;
        s_ovl_src[s_ovl_src_count].image_id = image_id;
        memcpy(s_ovl_src[s_ovl_src_count].sig, sig, 16);
        s_ovl_src[s_ovl_src_count].has_sig = 1;
        spu_ovl_filter_add(&s_ovl_src[s_ovl_src_count]);
        s_ovl_src_count++;
    }
}

/* Called from the MFC GET path after the copy: ls points at the JUST-COPIED
 * bytes. EA match first (exact, cheap), then content signature for sizeable
 * chunks (overlay bodies are >= 0x500 bytes). */
/* SPU_DUMP_OVL=<dir>[,<lsa>]: write out every distinct code body streamed into
 * LS <lsa> (default 0x5000, the job code buffer), so job bodies the title
 * keeps in its own data can be lifted. A body larger than one DMA arrives as
 * consecutive GETs (contiguous EA and LS); those are appended to the same
 * file. One file per source EA: ovl_<ea>.bin. */
/* Out of line, behind s_ovl_dump_on (-1 = env not read yet): inlined into
 * spu_overlay_note_get its path buffer gave every GET a 600-byte frame, a
 * stack-cookie check and eight saved registers. */
static int s_ovl_dump_on = -1;
static __attribute__((noinline, cold)) void spu_ovl_dump(spu_context* ctx, uint32_t ea, uint32_t lsa, const uint8_t* ls, uint32_t size)
{
    static char s_dir[400]; static uint32_t s_lsa = 0x5000;
    if (s_ovl_dump_on < 0) { const char* e = getenv("SPU_DUMP_OVL"); s_ovl_dump_on = e && *e;
        if (s_ovl_dump_on) { snprintf(s_dir, sizeof s_dir, "%s", e);
                    char* c = strchr(s_dir, ','); if (c) { *c = 0; s_lsa = (uint32_t)strtoul(c + 1, 0, 0); } } }
    if (!s_ovl_dump_on) return;
    static uint32_t s_seen[256]; static unsigned s_n;
    static SPU_TLS uint32_t t_src, t_next_ea, t_next_lsa;
    FILE* f = NULL; char path[512];
    if (lsa == s_lsa && size >= 256) {
        for (unsigned i = 0; i < s_n; i++) if (s_seen[i] == ea) { t_src = 0; return; }
        if (s_n < 256) s_seen[s_n++] = ea;
        t_src = ea;
        snprintf(path, sizeof path, "%s/ovl_%08X.bin", s_dir, ea);
        f = fopen(path, "wb");
        fprintf(stderr, "[spu-ovl-dump] img=%d body ea=0x%08X size=%u -> %s\n", ctx->image_id, ea, size, path);
    } else if (t_src && ea == t_next_ea && lsa == t_next_lsa) {
        snprintf(path, sizeof path, "%s/ovl_%08X.bin", s_dir, t_src);
        f = fopen(path, "ab");
    } else { t_src = 0; return; }
    if (f) { fwrite(ls, 1, size, f); fclose(f); }
    t_next_ea = ea + size; t_next_lsa = lsa + size;
}

/* SPU_LOCKGUARD=<hex ea>: the word at that EA is a ticket lock (serving,next
 * halfwords). Log any SPU write that moves either halfword by anything other
 * than 0 or +1 -- a stale whole-line store rolling the lock back. `src` is the
 * new bytes for [ea, ea+size). */
void spu_lockguard_check(spu_context* ctx, uint32_t ea, const uint8_t* src, uint32_t size, const char* what)
{
    static int64_t s_g = -2;
    if (s_g == -2) { const char* e = getenv("SPU_LOCKGUARD"); s_g = e ? (int64_t)strtoul(e, 0, 16) : -1; }
    if (s_g < 0 || !vm_base) return;
    uint32_t g = (uint32_t)s_g;
    if (g < ea || g + 4 > ea + size) return;
    const uint8_t* o = vm_base + g; const uint8_t* n = src + (g - ea);
    unsigned os = (o[0] << 8) | o[1], on = (o[2] << 8) | o[3];
    unsigned ns = (n[0] << 8) | n[1], nn = (n[2] << 8) | n[3];
    int bad = !(ns == os || ns == ((os + 1) & 0xFFFF)) || !(nn == on || nn == ((on + 1) & 0xFFFF));
    if (bad) { static int c; if (c++ < 32)
        fprintf(stderr, "[lockguard] %s img=%d pc=0x%05X ea=0x%08X size=%u: %04X/%04X -> %04X/%04X\n",
                what, ctx ? ctx->image_id : -1, ctx ? (unsigned)(ctx->pc & SPU_LS_MASK) : 0u,
                ea, size, os, on, ns, nn); }
}

/* note_get's eviction of resident code slot `slot` by the GET [lsa, lsa+size)
 * from ea: out of line, the per-GET slot scan stays small. */
static __attribute__((noinline, cold)) void spu_ovl_evict(spu_context* ctx, unsigned slot, uint32_t ea,
                                                          const uint8_t* ls, uint32_t lsa, uint32_t size,
                                                          uint32_t base, int switched)
{
    if (switched && spu_ovl_image_sticky(ctx->resident_code[slot].image_id)) {
        int known = 0;
        for (int i = 0; i < s_ovl_src_count && !known; i++)
            known = s_ovl_src[i].has_sig ? memcmp(ls, s_ovl_src[i].sig, 16) == 0
                                         : s_ovl_src[i].src_ea == ea;
        if (!known) { static int _w = 0; if (_w++ < 16)
            fprintf(stderr, "[spu-ovl] UNLIFTED code EA 0x%08X (%u bytes) loaded at LS 0x%05X "
                    "over resident image %d -- evicted; it runs unlifted until it is lifted "
                    "(policy modules: tools/lift_policy.py)\n", ea, size, lsa,
                    ctx->resident_code[slot].image_id); }
    }
    /* SPU_PIC_DBG=1: a --pic slot dropped by an overlapping DMA. If the
     * registered span is longer than what the policy module loads, its
     * own buffer DMAs land inside the span and evict a live job. */
    if (ctx->resident_code[slot].pic_base) {
        static int s_pd = -1; if (s_pd < 0) s_pd = getenv("SPU_PIC_DBG") ? 1 : 0;
        static int _e = 0;
        if (s_pd && _e++ < 40)
            fprintf(stderr, "[spu-pic] evict image %d @0x%05X+0x%X by DMA ea=0x%08X lsa=0x%05X size=0x%X%s\n",
                    ctx->resident_code[slot].image_id, base, ctx->resident_code[slot].size,
                    ea, lsa, size, switched ? " (switched)" : "");
    }
    ctx->resident_code[slot].image_id = 0;
    spu_res_changed(ctx);
}

void spu_overlay_note_get(spu_context* ctx, uint32_t ea, const uint8_t* ls, uint32_t size)
{
    uint32_t lsa = (uint32_t)(ls - ctx->ls);
    if (__builtin_expect(s_ovl_dump_on != 0, 0)) spu_ovl_dump(ctx, ea, lsa, ls, size);
    for (unsigned slot = 0; slot < 4; ++slot) {
        if (!ctx->resident_code[slot].image_id) continue;
        uint32_t base = ctx->resident_code[slot].lsa;
        uint32_t end = base + ctx->resident_code[slot].size;
        /* Sticky keeps a module alive across its own partial data DMAs, but a
         * whole new code image landing on its BASE is a module switch. Keeping
         * the slot then runs the old module's lifted code over the new bytes:
         * inFamous 2's libsre JobChain PM (0x3002A180, not lifted at the time)
         * replaced the system service PM at 0xA00, the SPU went on executing
         * system-service code, hit its stopd and re-entered it forever, and
         * Wwise's audio job chain never ran. */
        int switched = lsa == base && size >= 512 && ea != ctx->resident_code[slot].source_ea;
        /* A --pic slot with known content is kept across DMAs that land inside
         * it without covering its base -- a job's own data GETs into its image
         * (they used to drop live jobs to the interpreter); dispatch re-checks
         * the bytes (spu_pic_slot_intact), so code that really was overwritten
         * still loses its slot. */
        if (ctx->resident_code[slot].pic_base && ctx->resident_code[slot].content_ea &&
            !(lsa <= base && base < lsa + size))
            continue;
        if (lsa < end && lsa + size > base &&
            (lsa < base || ea != ctx->resident_code[slot].source_ea + (lsa - base)) &&
            (!spu_ovl_image_sticky(ctx->resident_code[slot].image_id) || switched))
            spu_ovl_evict(ctx, slot, ea, ls, lsa, size, base, switched);
    }
    /* No registered image can match (see s_ovl_ea_filter): nothing below
     * would happen. */
    if (__builtin_expect(!spu_ovl_may_match(ea, ls, size), 1)) return;
    for (int i = 0; i < s_ovl_src_count; i++) {
        const spu_ovl_src* o = &s_ovl_src[i];
        /* A --pic header (4 x ila with arbitrary immediates) is distinctive
         * enough to trust on a smaller transfer than a plugin's. */
        int hit = o->has_sig ? (size >= (o->pic_base ? 64u : 512u) && memcmp(ls, o->sig, 16) == 0)
                             : (o->src_ea == ea);
        if (hit) {
            if (o->span) {
                if (lsa + o->span > SPU_LS_SIZE) return;
                int pick = -1;
                for (unsigned slot = 0; slot < 4 && pick < 0; ++slot)
                    if (!ctx->resident_code[slot].image_id || ctx->resident_code[slot].lsa == lsa)
                        pick = (int)slot;
                /* Full: a --pic job binary replaces another --pic slot, round
                 * robin (a job chain streams one binary after another to new
                 * addresses; the policy module's sticky slot must stay). */
                if (pick < 0 && o->pic_base) {
                    static SPU_TLS unsigned rr;
                    for (unsigned k = 0; k < 4 && pick < 0; ++k) {
                        unsigned slot = (rr + k) & 3u;
                        if (ctx->resident_code[slot].pic_base) { pick = (int)slot; rr = slot + 1; }
                    }
                }
                if (pick < 0) {
                    fprintf(stderr, "[spu-ovl] no free resident code span for image %d\n", o->image_id);
                    return;
                }
                {   /* a re-load of the image already there changes nothing dispatch reads */
                    const uint32_t ce = o->pic_base ? o->content_ea : 0;
                    if (ctx->resident_code[pick].image_id != o->image_id || ctx->resident_code[pick].lsa != lsa ||
                        ctx->resident_code[pick].size != o->span || ctx->resident_code[pick].pic_base != o->pic_base ||
                        ctx->resident_code[pick].content_ea != ce)
                        spu_res_changed(ctx);
                }
                ctx->resident_code[pick].lsa = lsa;
                ctx->resident_code[pick].size = o->span;
                ctx->resident_code[pick].source_ea = ea;
                ctx->resident_code[pick].image_id = o->image_id;
                ctx->resident_code[pick].pic_base = o->pic_base;
                ctx->resident_code[pick].content_ea = o->pic_base ? o->content_ea : 0;
                spu_jobhist_note(o->image_id);
                if (o->pic_base) { static int _n = 0;
                    static int s_pd2 = -1; if (s_pd2 < 0) s_pd2 = getenv("SPU_PIC_DBG") ? 1 : 0;
                    if (_n < (s_pd2 ? 200 : 24) && ++_n)   /* (no shared store once capped) */
                    fprintf(stderr, "[spu-ovl] pic image %d (ea 0x%08X) loaded at LS 0x%05X, bias 0x%X, "
                            "GET 0x%X of span 0x%X%s\n",
                            o->image_id, ea, lsa, lsa - o->pic_base, size, o->span,
                            o->has_sig ? " (sig)" : ""); }
                return;
            }
            spu_jobhist_note(o->image_id);
            if (ctx->resident_ovl != o->image_id) {
                ctx->resident_ovl = o->image_id;
                spu_res_changed(ctx);
                { static int _n = 0; if (_n++ < 32)
                    fprintf(stderr, "[spu-ovl] img=%d streamed overlay src=0x%08X "
                            "-> LS 0x%05X size=%u -> resident ovl image %d%s\n",
                            ctx->image_id, ea, (uint32_t)(ls - ctx->ls), size,
                            ctx->resident_ovl, o->has_sig ? " (sig match)" : ""); }
            }
            return;
        }
    }
}

/* SPU_JOBHIST=1: how often each job module (WWS, 200+) and position-
 * independent image (JobChain jobs 130+, plugins 160+) is brought into an
 * SPU, cumulative, printed every 10 s -- which SPU jobs a phase of the game
 * runs at all, and how often. */
static long long s_jh_cnt[512];
static void spu_jobhist_note(int img)
{
    static int on = -1;
    if (on < 0) on = getenv("SPU_JOBHIST") ? 1 : 0;
    if (!on || img <= 0 || img >= 512) return;
    __atomic_fetch_add(&s_jh_cnt[img], 1, __ATOMIC_RELAXED);
    extern unsigned long long ps3_ms_now(void);
    static unsigned long long s_last;
    const unsigned long long now = ps3_ms_now();
    unsigned long long last = __atomic_load_n(&s_last, __ATOMIC_RELAXED);
    if (now - last < 10000ull) return;
    if (!__atomic_compare_exchange_n(&s_last, &last, now, 0, __ATOMIC_RELAXED, __ATOMIC_RELAXED)) return;
    char buf[2048]; int o = snprintf(buf, sizeof buf, "[jobhist] t=%llus", now / 1000ull);
    for (int i = 1; i < 512 && o > 0 && o < (int)sizeof buf - 24; i++) {
        const long long c = __atomic_load_n(&s_jh_cnt[i], __ATOMIC_RELAXED);
        if (c) o += snprintf(buf + o, sizeof buf - (size_t)o, " %d:%lld", i, c);
    }
    fprintf(stderr, "%s\n", buf);
}

/* Match a 16-byte module header against the registered content signatures.
 * Returns the overlay image id, or 0 if none. Used by the WWS job-code dispatch
 * path: the job manager streams a module into the code buffer via a DMA LIST
 * (per-element GETs the single-transfer note_get hook doesn't see as one >=512
 * chunk), so resident_ovl is set at branch-in time by matching the buffer head. */
/* Image id of the WWS job-manager policy module (the "Wws_Job" SPURS PM).
 * 2 when the PM is its own SPU image (the HLE-kernel ports); a title that runs
 * the real libsre kernel with the PM as a co-resident code region sets it to
 * that region's image id (inFamous 2: tools/lift_policy.py). */
int g_spu_wws_pm_image = 2;

static int spu_in_wws_pm(const spu_context* ctx)
{
    if (ctx->image_id == g_spu_wws_pm_image) return 1;
    for (unsigned slot = 0; slot < 4; ++slot)
        if (ctx->resident_code[slot].image_id == g_spu_wws_pm_image) return 1;
    return 0;
}

int spu_overlay_match_sig(const uint8_t hdr[16])
{
    for (int i = 0; i < s_ovl_src_count; i++) {
        const spu_ovl_src* o = &s_ovl_src[i];
        if (o->has_sig && memcmp(hdr, o->sig, 16) == 0)
            return o->image_id;
    }
    return 0;
}

/* HLE of the taskset Policy Module's task-syscall entry (LS 0xA70). A SPURS task
 * (e.g. the cri_mpv task, image 22) reads syscallAddr from its SpursTasksetContext
 * (LS 0x27C4) and branches to it to perform a task syscall (EXIT/YIELD/WAIT/POLL).
 * The real kernel has the PM code resident at 0xA70; we don't, so we plant 0xA70 as
 * syscallAddr (in the cri dispatch) and INTERCEPT a branch to it here to HLE the
 * syscall. num = r3&0xF (0x10 bit = the "2" variant), args in r4. Adopted from the
 * JonathanDC64/ps3recomp fork (aaea4158) which uses this to run SPURS tasks clean. */
/* Write the event bits a PPU-side Set owed this wait object into guest memory,
 * at object+0x00 (events) and every object+0x30 slot (pendingRecv).
 *
 * Called from the WAIT_SIGNAL handler immediately before control returns to the
 * guest. Doing it at Set time loses a race: the guest reads object+0x30 the
 * instant it resumes, and a task that took the latched-wake path was never
 * parked for the Set to target. Here the guest demonstrably has not read yet.
 *
 * ponytail: fills all 16 slots rather than the one the guest picked -- the slot
 * index is derived from state we do not model, and a wrong slot delivers
 * nothing. Narrow it if a title ever cares which slot fired. */
static void spu_ef_deliver_owed(spu_context* ctx, uint32_t wobj)
{
    (void)ctx;
    static int s_od = -1;
    if (s_od < 0) s_od = getenv("SPURS_EF_OBJ_DELIVER") ? 1 : 0;
    if (!s_od || !wobj || !vm_base) return;
    extern uint16_t spu_ef_bits_take(uint32_t);
    uint16_t bits = spu_ef_bits_take(wobj);
    if (!bits) return;
    uint8_t* m = vm_base + wobj;
    m[0] = (uint8_t)(bits >> 8); m[1] = (uint8_t)bits;          /* +0x00 events */
    for (uint32_t s = 0; s < 16; s++) {                          /* +0x30 slots */
        m[0x30 + 2*s]     = (uint8_t)(bits >> 8);
        m[0x30 + 2*s + 1] = (uint8_t)bits;
    }
    { static int _n = 0; if (_n++ < 8)
        fprintf(stderr, "[spu] delivered owed bits=0x%04X to object 0x%08X \n",
                (unsigned)bits, wobj); }
}

void spu_spurs_taskset_syscall(spu_context* ctx)   /* non-static: also called by the pure interpreter (spu_interp.c) */
{
    uint32_t raw = ctx->gpr[3]._u32[0];
    uint32_t num = raw & 0x0F;
    /* SPU_SYSCALL_IMG=<n>: every syscall of image n, uncapped (the 24-line
     * budget is spent by FMOD's WAIT_SIGNAL loop long before a later task). */
    static int s_si = -2;
    if (s_si == -2) { const char* e = getenv("SPU_SYSCALL_IMG"); s_si = e ? atoi(e) : -1; }
    { static int _n = 0; if (_n++ < 24 || ctx->image_id == s_si)
        fprintf(stderr, "[spu] SPURS taskset syscall num=%u (raw=0x%X args=0x%08X) image=%d link/r0=0x%05X wobj@2FDC=0x%02X%02X%02X%02X\n",
                num, raw, ctx->gpr[4]._u32[0], ctx->image_id, ctx->gpr[0]._u32[0] & SPU_LS_MASK,
                ctx->ls[0x2FDC], ctx->ls[0x2FDD], ctx->ls[0x2FDE], ctx->ls[0x2FDF]); }
    /* The task-API argument is passed in LOCAL STORE at 0x2FD0, not in r4: the
     * caller does shufb(arg,...) -> stqd 0x2FD0 and only then sets r3 = number
     * (see func_00026DE0 / func_000272AC in image 22). Logging r4 shows caller
     * leftovers and hides what the task actually asked for. */
    { static int s_sa = -1; if (s_sa < 0) s_sa = getenv("YDKJ_SYSCALL_ARG") ? 1 : 0;
      if (s_sa) { static int _n = 0; if (_n++ < 40) {
        const uint8_t* a = &ctx->ls[0x2FD0];
        fprintf(stderr, "[spu] syscall num=%u LS[0x2FD0]=%02X%02X%02X%02X %02X%02X%02X%02X"
                        " %02X%02X%02X%02X %02X%02X%02X%02X img=%d\n",
                num, a[0],a[1],a[2],a[3], a[4],a[5],a[6],a[7],
                a[8],a[9],a[10],a[11], a[12],a[13],a[14],a[15], ctx->image_id);
        fflush(stderr); } } }
    /* NOTE (YDKJ cri_mpv): the cri task's BOOTSTRAP (func_00003040) calls the
     * task-API syscall and EXPECTS IT TO RETURN, then branches to the real task
     * entry (0x3050). Halting on num=0 here kills the task at bootstrap before it
     * runs. So for image 22 we DON'T halt on num=0 -- we return so the bootstrap
     * continues to the decode entry. (A genuine end-of-task EXIT would re-enter and
     * spin; if that happens, gate a real halt after the task has done work.)
     * For non-cri images keep the fork's EXIT=halt semantics. Env YDKJ_CRI_EXIT_HALT
     * forces the old halt behaviour for comparison. */
    /* The cri bootstrap calls EXIT once and EXPECTS IT TO RETURN, then branches to
     * the real task entry -- so image 22 cannot halt on the first one. But a task
     * that has since done work and calls EXIT again means it: returning there makes
     * it re-enter and spin (observed: 6x num=0 from link 0x26E18 once the task is
     * woken). Honour the first call, halt on the rest. Each task runs on its own
     * host thread, so a thread-local count is per task. */
    static _Thread_local int s_exit_seen = 0;
    if (num == 0 && ctx->image_id == 22 && !getenv("YDKJ_CRI_EXIT_HALT")) {
        if (s_exit_seen++ == 0) { ctx->gpr[3]._u32[0] = 0; return; }   /* bootstrap */
        { static int _n = 0; if (_n++ < 8)
            fprintf(stderr, "[spu] cri task EXIT #%d -- halting (was spinning)\n",
                    s_exit_seen); }
        ctx->status = SPU_STATUS_STOPPED_BY_STOP;
        spu_halt(ctx);
        return;
    }
    if (num == 0 && (ctx->image_id != 22 || getenv("YDKJ_CRI_EXIT_HALT"))) {
        ctx->status = SPU_STATUS_STOPPED_BY_STOP;
        spu_halt(ctx);          /* longjmp out to spu_run_with_halt; post-run writes exit code */
        return;
    }
    /* WAIT_SIGNAL(2): REAL semantics (RPCS3 spursTasksetProcessSyscall) --
     * consume the task's bit in the guest taskset's `signalled` bitset, or
     * SLEEP this task's host thread until _cellSpursSendSignal /
     * cellSpursEventFlagSet delivers one (the FMOD mixer's flag-A wait path:
     * the task registers its wait slot in the flag struct with atomics, then
     * syscalls WAIT_SIGNAL; the PPU-side Set satisfies the slot and signals).
     * Returning "success" here without waiting made the task spin on empty
     * work state forever -- the LBP boot deadlock. taskset/taskId come from
     * the SpursTasksetContext this runtime planted at LS 0x2700. */
    if (num == 2) {
        uint32_t ts  = ((uint32_t)ctx->ls[0x27BC] << 24) | ((uint32_t)ctx->ls[0x27BD] << 16) |
                       ((uint32_t)ctx->ls[0x27BE] << 8)  |  (uint32_t)ctx->ls[0x27BF];
        uint32_t tid = ((uint32_t)ctx->ls[0x27D4] << 24) | ((uint32_t)ctx->ls[0x27D5] << 16) |
                       ((uint32_t)ctx->ls[0x27D6] << 8)  |  (uint32_t)ctx->ls[0x27D7];
        /* The guest names its wait OBJECT in the task-API argument at LS 0x2FD0
         * (low nibble is flags). It reads its received event bits from
         * object+0x30, so this is both who to wake and where to deliver. */
        uint32_t wobj = (((uint32_t)ctx->ls[0x2FDC] << 24) |
                         ((uint32_t)ctx->ls[0x2FDD] << 16) |
                         ((uint32_t)ctx->ls[0x2FDE] << 8)  |
                          (uint32_t)ctx->ls[0x2FDF]) & ~0xFu;
        /* SPURS_EF_SPU_REPLY=1 -- DIAGNOSTIC BISECT, NOT A FIX.
         *
         * The guest task is supposed to set its SPU->PPU flag (object+0x100)
         * when a work cycle completes; it never does, so the PPU blocks on that
         * flag forever and can never enqueue the next unit of work. That is a
         * cycle: we cannot see what the PPU would do next without breaking it.
         *
         * On RE-ENTRY to WAIT_SIGNAL for the same object the previous cycle has
         * finished, so set the flag on the task`s behalf and watch where the PPU
         * goes. This FABRICATES guest state -- the repo`s own history says faked
         * success is the most expensive kind of bug (see the unresolved-NID note
         * in ppu_hle.cpp), so it stays opt-in and must never become the default.
         * If the PPU advances, the answer is what the task must do to earn it. */
        { static int s_rp = -1;
          if (s_rp < 0) { const char* e = getenv("SPURS_EF_SPU_REPLY");
                          s_rp = e ? atoi(e) : 0; }   /* 2 = reply on EVERY entry */
          if (s_rp && wobj) {
              static uint32_t seen[8]; static int seen_n = 0;
              int again = 0;
              for (int i = 0; i < seen_n; i++) if (seen[i] == wobj) { again = 1; break; }
              if (s_rp >= 2) again = 1;   /* force: answer "would the PPU move at all?" */
              if (!again) { if (seen_n < 8) seen[seen_n++] = wobj; }
              else {
                  extern void spurs_ef_set_from_spu(uint32_t, uint16_t);
                  spurs_ef_set_from_spu(wobj + 0x100u, 1);
                  static int _n = 0;
                  if (_n++ < 8)
                      fprintf(stderr, "[spu] SPU-REPLY: set flag 0x%08X for object "
                                      "0x%08X (cycle complete)\n", wobj + 0x100u, wobj);
              }
          } }

        if (ts) {
            extern int spu_taskset_wait_signal(uint32_t, uint32_t);
            /* Park = OS-level wait on this SPU's host thread. Under the lockstep
             * gate the thread HOLDS the global run token here; parking without
             * releasing it starves every other lifted SPU (observed: FMOD task 1
             * parks in WAIT_SIGNAL holding the token -> the mixer never runs
             * again -> the PPU audio pump blocks forever on flag 0x94F600). */
            /* Publish that this task is parked so a PPU-side event-flag Set can
             * reach it even though it registered no wait slot in the flag. */
            extern void spu_taskset_parked_add(uint32_t, uint32_t, uint32_t);
            extern void spu_taskset_parked_del(uint32_t, uint32_t);
            extern int spu_taskset_consume_wake(uint32_t);
            if (spu_taskset_consume_wake(ts)) {   /* a Set beat us to the park */
                spu_ef_deliver_owed(ctx, wobj);
                ctx->gpr[3]._u32[0] = 0;
                return;
            }
            yz_lockstep_block_begin(ctx);
            spu_taskset_parked_add(ts, tid, wobj);
            spu_taskset_wait_signal(ts, tid);
            spu_taskset_parked_del(ts, tid);
            yz_lockstep_block_end(ctx);
            spu_ef_deliver_owed(ctx, wobj);
        }
        ctx->gpr[3]._u32[0] = 0;
        return;
    }
    /* EXIT(0, cri bootstrap)/YIELD(1)/POLL(3)/RECV_WKL_FLAG(4):
     * report success and resume (return -> lifted caller continues at its link). */
    ctx->gpr[3]._u32[0] = 0;
}

/* ---------------------------------------------------------------------------
 * Micro-interpreter for RUNTIME-GENERATED stub code (SMC).
 *
 * The WWS jobmanager's interrupt handler GENERATES a register save/restore
 * stub above the static image (LS 0x3FEC0: a chain of stqd/lqd plus a `bi`
 * terminator, written at interrupt entry) and calls it. No lift can exist for
 * bytes that only come into being at runtime, so when the indirect dispatch
 * finds no registered function we interpret the LIVE LS bytes directly for
 * the small instruction set such stubs use, and exit back into lifted code at
 * the first branch (trampoline re-dispatch). Returns 1 if it executed to a
 * branch, 0 on an unknown opcode (caller falls through to BRANCH-TO-0). */
static int spu_smc_microstep(spu_context* ctx)
{
    uint32_t pc = ctx->pc & SPU_LS_MASK & ~3u;
    for (int steps = 0; steps < 4096; steps++) {
        uint32_t w = ((uint32_t)ctx->ls[pc] << 24) | ((uint32_t)ctx->ls[pc+1] << 16) |
                     ((uint32_t)ctx->ls[pc+2] << 8) | ctx->ls[pc+3];
        uint32_t op11 = w >> 21, op9 = w >> 23, op8 = w >> 24, op7 = w >> 25;
        uint32_t rt = w & 0x7F, ra = (w >> 7) & 0x7F, rb = (w >> 14) & 0x7F;
        int32_t  i10 = (int32_t)(w << 8) >> 22;               /* bits 14-23 sext */
        int32_t  i16 = (int32_t)(int16_t)((w >> 7) & 0xFFFF);
        (void)rb;

        if (op11 == 0x1A8 || op11 == 0x1A9 || op11 == 0x1AA || op11 == 0x1AB) {
            /* bi / bisl / iret / bisled (+E/D interrupt bits) */
            if (op11 == 0x1AB &&                       /* bisled: only on event */
                (ctx->event_status & ctx->event_mask) == 0) { pc += 4; continue; }
            if (w & 0x40000) ctx->int_enable = 1;
            else if (w & 0x80000) ctx->int_enable = 0;
            uint32_t tgt = (op11 == 0x1AA) ? ctx->srr0
                                           : ctx->gpr[ra]._u32[0];
            if (op11 == 0x1A9 || op11 == 0x1AB)    /* link = {pc+4,0,0,0}, as lifted code / spu_interp */
                ctx->gpr[rt] = spu_link(pc + 4);
            ctx->pc = tgt & SPU_LS_MASK & ~3u;
            g_spu_trampoline_fn = spu_indirect_branch;
            return 1;
        }
        if (op11 >= 0x128 && op11 <= 0x12B) {
            /* biz / binz / bihz / bihnz rt,ra (+E/D bits, taken-only) */
            uint32_t cv = ctx->gpr[rt]._u32[0];
            int taken;
            switch (op11) {
            case 0x128: taken = (cv == 0); break;                     /* biz  */
            case 0x129: taken = (cv != 0); break;                     /* binz */
            case 0x12A: taken = ((cv & 0xFFFF) == 0); break;          /* bihz */
            default:    taken = ((cv & 0xFFFF) != 0); break;          /* bihnz*/
            }
            if (!taken) { pc += 4; continue; }
            if (w & 0x40000) ctx->int_enable = 1;
            else if (w & 0x80000) ctx->int_enable = 0;
            ctx->pc = ctx->gpr[ra]._u32[0] & SPU_LS_MASK & ~3u;
            g_spu_trampoline_fn = spu_indirect_branch;
            return 1;
        }
        if (op9 == 0x064 || op9 == 0x060 || op9 == 0x066 || op9 == 0x062) {
            /* br / bra / brsl / brasl */
            uint32_t tgt = (op9 == 0x060 || op9 == 0x062)
                         ? ((uint32_t)i16 << 2)
                         : (pc + ((uint32_t)i16 << 2));
            if (op9 == 0x066 || op9 == 0x062)      /* link = {pc+4,0,0,0} */
                ctx->gpr[rt] = spu_link(pc + 4);
            ctx->pc = tgt & SPU_LS_MASK & ~3u;
            g_spu_trampoline_fn = spu_indirect_branch;
            return 1;
        }
        if (op9 == 0x040 || op9 == 0x042 || op9 == 0x044 || op9 == 0x046) {
            /* brz / brnz / brhz / brhnz rt,label (relative) */
            uint32_t cv = ctx->gpr[rt]._u32[0];
            int taken;
            switch (op9) {
            case 0x040: taken = (cv == 0); break;
            case 0x042: taken = (cv != 0); break;
            case 0x044: taken = ((cv & 0xFFFF) == 0); break;
            default:    taken = ((cv & 0xFFFF) != 0); break;
            }
            if (!taken) { pc += 4; continue; }
            ctx->pc = (pc + ((uint32_t)i16 << 2)) & SPU_LS_MASK & ~3u;
            g_spu_trampoline_fn = spu_indirect_branch;
            return 1;
        }
        if (op8 == 0x24) {                                    /* stqd rt,i10(ra) */
            uint32_t a = (ctx->gpr[ra]._u32[0] + ((uint32_t)i10 << 4)) & SPU_LS_MASK & ~15u;
            spu_ls_write128(ctx, a, ctx->gpr[rt]);
            pc += 4; continue;
        }
        if (op8 == 0x34) {                                    /* lqd rt,i10(ra) */
            uint32_t a = (ctx->gpr[ra]._u32[0] + ((uint32_t)i10 << 4)) & SPU_LS_MASK & ~15u;
            ctx->gpr[rt] = spu_ls_read128(ctx, a);
            pc += 4; continue;
        }
        if (op9 == 0x041 || op9 == 0x061) {                   /* stqa / lqa (abs) */
            /* I16 is a WORD address (LSA = I16 || 0b00), as in stqr/lqr just
             * below. `<< 4` put the WWS stall handler's save stub (stqa r0..r75
             * to 0x3F9C0+16n) at 0x3E700+64n instead -- right across the
             * interrupted job's stack; the matching lqa restore read the same
             * wrong slots, so registers survived while saved links did not. */
            uint32_t a = (((w >> 7) & 0xFFFF) << 2) & SPU_LS_MASK & ~15u;
            if (op9 == 0x041) spu_ls_write128(ctx, a, ctx->gpr[rt]);
            else              ctx->gpr[rt] = spu_ls_read128(ctx, a);
            pc += 4; continue;
        }
        if (op9 == 0x047 || op9 == 0x067) {                   /* stqr / lqr (rel) */
            uint32_t a = (pc + ((uint32_t)i16 << 2)) & SPU_LS_MASK & ~15u;
            if (op9 == 0x047) spu_ls_write128(ctx, a, ctx->gpr[rt]);
            else              ctx->gpr[rt] = spu_ls_read128(ctx, a);
            pc += 4; continue;
        }
        if (op8 == 0x44) {                                    /* xori rt,ra,i10 */
            /* Runtime-generated job stubs toggle their own instruction words.
             * Use the signed RI10 immediate, just like statically lifted xori. */
            ctx->gpr[rt] = spu_xori(ctx->gpr[ra], i10);
            pc += 4; continue;
        }
        if (op8 == 0x1C) {                                    /* ai rt,ra,i10 */
            u128 r = ctx->gpr[ra];
            for (int k = 0; k < 4; k++) r._u32[k] += (uint32_t)i10;
            ctx->gpr[rt] = r; pc += 4; continue;
        }
        if (op11 == 0x040 || op11 == 0x0C0) {                 /* sf / a (word) */
            u128 x = ctx->gpr[ra], y = ctx->gpr[rb], r;
            for (int k = 0; k < 4; k++)
                r._u32[k] = (op11 == 0x040) ? y._u32[k] - x._u32[k]
                                            : x._u32[k] + y._u32[k];
            ctx->gpr[rt] = r; pc += 4; continue;
        }
        if (op9 == 0x081) { ctx->gpr[rt] = spu_splat_u32((uint32_t)i16); pc += 4; continue; }  /* il  */
        if (op9 == 0x082) { ctx->gpr[rt] = spu_splat_u32(((w >> 7) & 0xFFFF) << 16); pc += 4; continue; } /* ilhu */
        if (op9 == 0x0C1) { u128 r = ctx->gpr[rt];            /* iohl */
            for (int k = 0; k < 4; k++) r._u32[k] |= (w >> 7) & 0xFFFF;
            ctx->gpr[rt] = r; pc += 4; continue; }
        if (op7 == 0x21)  { ctx->gpr[rt] = spu_splat_u32((w >> 7) & 0x3FFFF); pc += 4; continue; } /* ila */
        if (op11 == 0x201 || op11 == 0x001) { pc += 4; continue; }  /* nop/lnop */
        if (op11 == 0x002 || op11 == 0x003) { pc += 4; continue; }  /* sync/dsync */
        /* Branch hints, all no-ops for execution: hbr is the 11-bit-opcode RR
         * form (0x1AC), hbra and hbrr are the 7-bit-opcode RI18 form (0x08,
         * 0x09) -- the same op7 group as ila (0x21) above, NOT op9. Testing
         * op9 here never matched either (hbrr 0x12033296 has op9 0x24), so a
         * runtime-generated stub carrying a branch hint decoded to UNKNOWN,
         * the microstep bailed, and the SPU fell into branch-to-0. */
        /* sagemono reached the same fix independently in #166, from a different
         * witness (hbrr 0x1200048C rather than 0x12033296). Same line, same
         * diagnosis, arrived at separately -- which is about as good as
         * corroboration gets for a decode bug. */
        if (op11 == 0x1AC || op7 == 0x08 || op7 == 0x09) { pc += 4; continue; } /* hbr/hbra/hbrr */

        /* Hand off to the real interpreter rather than giving up.
         *
         * This microstepper knows a dozen opcodes -- enough for the
         * runtime-generated stubs it was written for -- and spu_interp.c is a
         * full, selftested SPU interpreter that was already sitting here
         * unused on this path. Bailing on the first ordinary instruction is
         * strictly worse than running it.
         *
         * It matters for overlay code: a SPURS job policy module DMAs its job
         * bodies into local store and branches to them, so there is no lifted
         * body to find and the fallback IS the execution path. Guitar Hero
         * III`s job kernel dies here on an `ilh` at LS 0x6638 -- a perfectly
         * ordinary instruction the interpreter handles -- and with it the
         * decompression job it was running never completes. */
        { static int _n = 0;
          if (_n++ < 8)
              fprintf(stderr, "[spu-smc] microstep img=%d pc=0x%05X word 0x%08X not in the"
                      " microstep set -- handing to the interpreter (steps=%d)\n",
                      ctx->image_id, pc, w, steps); }
        ctx->pc = pc;
        /* Stop at the drain's return point too: it sits mid-function, so it is
         * no lifted entry, and a job's return would otherwise run on through
         * the caller's code (GH3's song-freeze; see drain_ret_pc). */
        { uint32_t at = spu_interp_run_until(ctx, pc, ctx->drain_ret_pc);
          if (!at) return 0;
          /* The interpreter stopped because it reached lifted code: hand that
           * pc back to the dispatcher, as every branch exit above does. Inside
           * a drain the missing hand-off went unnoticed (the drain re-resolves
           * the pc itself), but at depth 0 -- after a restart -- nothing did,
           * and the SPU thread simply ended: inFamous 2's Wwise job module 225
           * stepped from 0x4388 into its lifted 0x43A8, the SPURS kernel thread
           * "ran out" and the game froze on the loading screen. */
          if (ctx->status == SPU_STATUS_RUNNING &&
              (at & SPU_LS_MASK) != (ctx->drain_ret_pc & SPU_LS_MASK))
              g_spu_trampoline_fn = spu_indirect_branch;
          return 1; }
    }
    { static int _n = 0; if (_n++ < 4)
        fprintf(stderr, "[spu-smc] microstep img=%d runaway (4096 steps from 0x%05X)\n",
                ctx->image_id, ctx->pc & SPU_LS_MASK); }
    return 0;
}

/* SPU_PIC_VERIFY=<lo>-<hi>[:N]: differential check of lifted --pic images.
 * When an indirect call (bisl) enters a registered function of a resident
 * --pic image in [lo, hi] from outside it, run the call TWICE: first the
 * interpreter on a cloned context (pure interpretation, stopping at the link
 * address), then the lifted code for real; then diff all 128 registers and
 * the whole local store. The first N calls per image are checked (default 8).
 * Only for self-contained code -- no channel I/O (the clone would issue it
 * too): inFamous 2's DA7ABA5E plugins (images 160..164) qualify. */
static int s_pv_lo = -2;   /* SPU_PIC_VERIFY low image id: -2 = env not read, -1 = off */
static int spu_pic_verify(spu_context* ctx)
{
    static int hi = -1, lim = 8;
    static SPU_TLS int busy;
    static volatile long cnt[256];
    if (s_pv_lo == -2) { const char* e = getenv("SPU_PIC_VERIFY"); s_pv_lo = -1;
        if (e && sscanf(e, "%d-%d", &s_pv_lo, &hi) >= 1) { if (hi < s_pv_lo) hi = s_pv_lo;
            const char* c = strchr(e, ':'); if (c) lim = atoi(c + 1); } else s_pv_lo = -1; }
    if (s_pv_lo < 0 || busy || spu_sbx_of(ctx)) return 0;   /* not inside an SPU_JOB_VERIFY run */
    uint32_t pc = ctx->pc & SPU_LS_MASK;
    int s = -1;
    for (int k = 0; k < 4; k++)
        if (ctx->resident_code[k].image_id >= s_pv_lo && ctx->resident_code[k].image_id <= hi &&
            ctx->resident_code[k].pic_base && pc >= ctx->resident_code[k].lsa &&
            pc - ctx->resident_code[k].lsa < ctx->resident_code[k].size) { s = k; break; }
    if (s < 0) return 0;
    const int img = ctx->resident_code[s].image_id;
    const uint32_t lsa = ctx->resident_code[s].lsa, pb = ctx->resident_code[s].pic_base;
    const uint32_t ret = ctx->gpr[0]._u32[0] & SPU_LS_MASK;
    if (ret >= lsa && ret - lsa < ctx->resident_code[s].size) return 0;   /* internal */
    if (!spu_lookup(pc - lsa + pb, img)) return 0;
    if (_InterlockedIncrement(&cnt[img & 255]) > lim) return 0;
    spu_context* sh = (spu_context*)_aligned_malloc(sizeof *sh, 64);
    if (!sh) return 0;
    busy = 1;
    memcpy(sh, ctx, sizeof *sh);
    sh->ls = sh->ls_store;
    if (ctx->ls != ctx->ls_store) memcpy(sh->ls_store, ctx->ls, SPU_LS_SIZE);
    memset(sh->resident_code, 0, sizeof sh->resident_code);
    sh->resident_ovl = 0; sh->resident_task = 0; sh->policy_mode = 0;
    sh->image_id = 254;            /* nothing is lifted for it: pure interpretation */
    sh->host_depth = 0; sh->int_enable = 0;
    sh->ib_dep = 0; spu_res_changed(sh);
    uint32_t send = spu_interp_run_until(sh, pc, ret);
    /* the real (lifted) call, run to its return here */
    void (*saved_tr)(spu_context*) = g_spu_trampoline_fn;
    g_spu_trampoline_fn = 0;
    ctx->host_depth++;
    spu_indirect_branch(ctx);
    spu_drain_call(ctx, ret);
    ctx->host_depth--;
    (void)saved_tr;
    int ngd = 0, nld = 0; char gl[600]; int gp = 0; gl[0] = 0;
    for (int r = 0; r < 128; r++)
        if (memcmp(&sh->gpr[r], &ctx->gpr[r], 16)) {
            if (ngd < 6) gp += snprintf(gl + gp, sizeof gl - gp, " r%d lift=%08X%08X%08X%08X interp=%08X%08X%08X%08X",
                r, ctx->gpr[r]._u32[3], ctx->gpr[r]._u32[2], ctx->gpr[r]._u32[1], ctx->gpr[r]._u32[0],
                sh->gpr[r]._u32[3], sh->gpr[r]._u32[2], sh->gpr[r]._u32[1], sh->gpr[r]._u32[0]);
            ngd++; }
    uint32_t first_ld = 0, last_ld = 0;
    for (uint32_t a = 0; a < SPU_LS_SIZE; a += 16)
        if (memcmp(sh->ls + a, ctx->ls + a, 16)) { if (!nld) first_ld = a; last_ld = a; nld++; }
    fprintf(stderr, "[pic-verify] img=%d entry=0x%05X(+0x%X) ret=0x%05X interp-end=0x%05X: %s gpr-diffs=%d ls-diff-lines=%d",
            img, pc, pc - lsa, ret, send, (ngd || nld || send != ret) ? "MISMATCH" : "ok", ngd, nld);
    if (nld) fprintf(stderr, " ls[0x%05X..0x%05X]", first_ld, last_ld + 15);
    fprintf(stderr, "%s\n", gl);
    if (nld) {   /* the first differing line, both ways */
        const uint8_t* a = ctx->ls + first_ld; const uint8_t* b = sh->ls + first_ld;
        fprintf(stderr, "[pic-verify]   0x%05X lift  :", first_ld);
        for (int i = 0; i < 16; i++) fprintf(stderr, " %02X", a[i]);
        fprintf(stderr, "\n[pic-verify]   0x%05X interp:", first_ld);
        for (int i = 0; i < 16; i++) fprintf(stderr, " %02X", b[i]);
        fprintf(stderr, "\n");
    }
    _aligned_free(sh);
    busy = 0;
    ctx->pc = ret;
    g_spu_trampoline_fn = spu_indirect_branch;   /* the caller's drain sees pc == its return pc */
    return 1;
}

#include "spu_jobverify.inc"   /* SPU_JOB_VERIFY: uses the statics above */

/* SPU_INTERP_IMG: interpret code of a listed image from ctx->pc until it
 * returns to the drain's return pc (or rejoins lifted code of another image,
 * which then trampolines on), as the lifted function would have. */
static void spu_interp_listed(spu_context* ctx)
{
    g_spu_lookup_gated = 0;
    const uint32_t pc = ctx->pc & SPU_LS_MASK;
    const uint32_t stop = ctx->drain_ret_pc & SPU_LS_MASK;   /* captured: nested drains rewrite it */
    { static int n = 0; if (n++ < 8)
        fprintf(stderr, "[spu-interp-img] interpreting from pc=0x%05X (ovl %d, stop 0x%05X)\n",
                pc, (int)ctx->resident_ovl, stop); }
    const int prev_irqb = g_spu_interp_irq_break;   /* nests; a longjmp out is reset in spu_run_with_halt */
    g_spu_interp_irq_break = 1;
    spu_interp_run_until(ctx, pc, stop);
    g_spu_interp_irq_break = prev_irqb;
    if (ctx->status == SPU_STATUS_STOPPED_BY_HALT) { spu_halt(ctx); return; }   /* lifted HALT parity */
    if (ctx->status == SPU_STATUS_RUNNING && (!stop || (ctx->pc & SPU_LS_MASK) != stop))
        g_spu_trampoline_fn = spu_indirect_branch;   /* rejoined lifted code / interrupt pending */
}

/* Is any of spu_indirect_branch's per-dispatch probes switched on (-1 = not
 * read yet)? Each probe still reads and honours its own variable; this only
 * skips the lot when none is set. */
static int s_ib_diag = -1;
static int spu_ib_diag_on(void)
{
    if (s_ib_diag < 0)
        s_ib_diag = (getenv("SPU_IBCOV") || getenv("SPU_POLLTRACE") || getenv("YDKJ_POLTRACE") ||
                     getenv("SPU_JOBTRACE") || getenv("LBP_HLE_JOBDONE") || getenv("SPU_JOBEXEC")) ? 1 : 0;
    return s_ib_diag;
}

/* Is the cached dispatch allowed for this run? Off when any diagnostic that
 * the full resolver or a drain hop would run per transfer is armed (each is
 * keyed on its variable being present at all), with SPU_NO_GOTO (whose point
 * is the legacy transfer sequence) and with SPU_IBFAST=0. SPU_IBFAST=check
 * fills the caches but answers nothing from them: every computed branch they
 * could have answered is resolved in full and compared ([spu-ibc] lines). */
static void spu_ibfast_init(void)
{
    static const char* const k_off[] = {
        "SPU_PIC_VERIFY", "SPU_JOB_VERIFY", "SPU_FLOWRING", "SPU_LOCKSTEP",
        "SPU_TAILRET", "SPU_PCHIST", "SPURS_PM_FLOW", "SPU_INTERP_IMG", "SPU_IBCOV",
        "SPU_POLLTRACE", "YDKJ_POLTRACE", "SPU_JOBTRACE", "LBP_HLE_JOBDONE", "SPU_JOBEXEC",
        "SPU_NO_LS0_END", "SPU_EXITTRACE", "SPU_STEPTRACE", "SPU_JOBDRAIN", "SPU_NO_GOTO",
    };
    extern int spu_tlc_mode(void);
    extern int g_spu_no_goto;
    const char* e = getenv("SPU_IBFAST");
    int on = !(e && *e == '0');
    const int check = e && (!strcmp(e, "check") || !strcmp(e, "2"));
    for (unsigned i = 0; on && i < sizeof k_off / sizeof k_off[0]; i++)
        if (getenv(k_off[i])) on = 0;
    if (on && (spu_tlc_mode() != 0 || g_spu_no_goto)) on = 0;
    if (s_interp_img_on < 0) spu_interp_img_init();
    if (on && (spu_ib_diag_on() || s_interp_img_on)) on = 0;
    s_ibfast_on = on && check ? 2 : on;
    if (s_ibfast_on == 1 && !s_ibfast_held) g_spu_ibfast = s_ibfast_gen;
    if (e && *e) fprintf(stderr, "[spu] cached computed-branch dispatch %s (SPU_IBFAST=%s)\n",
                         s_ibfast_on == 2 ? "in check mode" : on ? "on" : "off", e);
}

/* SPU_IBFAST=check: the answer the cache holds for ctx->pc (what the fast
 * paths would have done), NULL if none; spu_ibc_check_end compares it with
 * what the full resolver then did. */
typedef struct { void (*fn)(spu_context*); uint32_t gen, bias; int pic; } spu_ibc_pred;
static spu_ibc_pred spu_ibc_check_begin(const spu_context* ctx)
{
    spu_ibc_pred r = { NULL, 0, 0, 0 };
    const uint32_t pc = ctx->pc;
    const spu_ibc_ent* e = &ctx->ibc[SPU_IBC_IDX(pc)];
    if (ctx->ibc_ggen != s_ibfast_gen || e->pc != pc || e->gen != ctx->res_gen ||
        e->img != ctx->image_id || ctx->irq_saved)
        return r;
    if (e->pic) {
        const unsigned slot = e->pic - 1u;
        if (!spu_pic_slot_intact(ctx, slot, pc)) return r;   /* the fast path would not take it either */
        r.pic = 1;
        r.bias = ctx->resident_code[slot].lsa - ctx->resident_code[slot].pic_base;
    }
    r.fn = e->fn;
    r.gen = ctx->res_gen;
    return r;
}
static void spu_ibc_check_end(const spu_context* ctx, const spu_ibc_pred* pr, void (*fn)(spu_context*),
                              const char* how)
{
    static volatile long s_checked, s_bad;
    if (!pr->fn) return;
    const long k = _InterlockedIncrement(&s_checked);
    SPU_IBC_STAT(4);
    const int bad = fn != pr->fn || ctx->res_gen != pr->gen || (pr->pic && ctx->pic_bias != pr->bias);
    if (bad) {
        const long b = _InterlockedIncrement(&s_bad);
        if (b <= 32)
            fprintf(stderr, "[spu-ibc] CHECK MISMATCH (%s) pc=0x%05X img=%d ovl=%d task=%d depth=%u: cached %p, "
                    "resolved %p, residency gen %u -> %u%s\n", how, ctx->pc & SPU_LS_MASK, ctx->image_id,
                    ctx->resident_ovl, ctx->resident_task, ctx->host_depth, (void*)pr->fn, (void*)fn,
                    pr->gen, ctx->res_gen, pr->pic && ctx->pic_bias != pr->bias ? " (pic bias differs)" : "");
    }
    if ((k & 0xFFFFFF) == 0 || (bad && s_bad <= 32))
        fprintf(stderr, "[spu-ibc] check: %ld cached answers verified, %ld mismatches\n", k, (long)s_bad);
}

/* Record what the full resolver just did for ctx->pc -- fn, resolved through
 * the resident code slots / task / overlay / image (resident code slot `slot`,
 * or -1), with no other effect -- so the next computed branch to pc under the
 * same residency (res_gen), image and registry (g_spu_ibfast) takes it
 * straight (spu_indirect_branch's first lines, spu_ib_inline). Refused for the
 * addresses whose dispatch does more than that: the policy-module kernel
 * services, the taskset syscall, the job-return and LS-0 job-end addresses, a
 * registered stack reset, and a taskset task address whose resident task the
 * resolver would (re)decide from local store or adopt now. */
static void spu_ibc_fill(spu_context* ctx, void (*fn)(spu_context*), int slot)
{
    const uint32_t pc = ctx->pc;
    if (pc == 0 || pc == SPU_JOB_RETURN_LS || pc == SPURS_PM_EXIT_TO_KERNEL_LS ||
        pc == SPURS_PM_SELECT_WORKLOAD_LS || pc == SPURS_TASKSET_PM_SYSCALL_LS)
        return;
    for (unsigned i = 0; i < s_stack_reset_count; ++i)
        if (s_stack_reset[i].entry == pc) return;
    if (pc >= SPU_TASKSET_TASK_LO) {
        if (!ctx->resident_task && spu_taskset_task_image(pc)) return;
        for (int i = 0; i < s_task_elf_count; ++i)
            if (s_task_elf[i].policy_image_id == ctx->resident_ovl ||
                spu_code_slot_holds(ctx, s_task_elf[i].policy_image_id))
                return;
    }
    if (ctx->ibc_ggen != s_ibfast_gen) {
        for (unsigned i = 0; i < SPU_IBC_N; ++i) ctx->ibc[i].pc = SPU_IBC_NOPC;
        ctx->ibc_ggen = s_ibfast_gen;
    }
    spu_ibc_ent* e = &ctx->ibc[SPU_IBC_IDX(pc)];
    SPU_IBC_STAT(2);
    e->pc = pc;
    e->gen = ctx->res_gen;
    e->img = ctx->image_id;
    e->pic = (slot >= 0 && ctx->resident_code[slot].pic_base) ? (uint32_t)slot + 1u : 0u;
    e->fn = fn;
}

#if defined(__clang__)
#  define SPU_IB_TAIL(f) do { __attribute__((musttail)) return (f)(ctx); } while (0)
#else
#  define SPU_IB_TAIL(f) do { (f)(ctx); return; } while (0)
#endif

/* SPU_TASKSET_LLE (NOTES 2026-10-27, PF4): who runs a SPURS taskset task's
 * syscalls when the taskset's policy module is lifted code at LS 0xA70 (the
 * real libsre kernel holds it as a co-resident region; the lookups in
 * spu_indirect_branch miss it). Off, the HLE (spu_spurs_taskset_syscall) runs
 * them, and its WAIT_SIGNAL parks the SPU's host thread until a signal: the
 * SPU is held for the whole wait. On, Sony's policy module runs them: a waiting
 * task is saved to its context save area and the SPU goes back to the SPURS
 * kernel, which runs other workloads on it and brings the task back, on
 * whichever SPU it picks, once it is signalled -- what a PS3 does. inFamous 2's
 * psarc decompressor task waits for requests all game long, so with the HLE
 * one of its five CellSpursKernelGroup SPUs never ran a WWS job (max
 * contention 5): the gate fight ran its jobs on four. A title opts in
 * (spu_taskset_lle_configure, before its first SPU thread starts); the
 * toolkit's default stays the HLE. SPU_TASKSET_LLE=1 | 0 overrides the title's
 * choice (0 = the HLE, the kill switch). Decided once, at the first query (a
 * task's first syscall or resume). The policy path needs two residency rules
 * the HLE never exercised: a task's syscall runs the policy as a nested call
 * that gives the task its residency back when the policy returns
 * (spu_taskset_pm_call), and a task taken up from the policy drops the
 * streamed overlay its ELF replaced (both below). */
static int s_taskset_lle_cfg;               /* the title's choice: 0 the HLE (the toolkit default), 1 the policy */
static volatile int s_taskset_lle = -1;     /* -1 undecided */
void spu_taskset_lle_configure(int on) { s_taskset_lle_cfg = on ? 1 : 0; }
int spu_taskset_lle_on(void)
{
    const int d = s_taskset_lle;
    if (__builtin_expect(d >= 0, 1)) return d;
    int v = s_taskset_lle_cfg;
    const char* e = getenv("SPU_TASKSET_LLE");
    int bad = 0;
    if (e && *e) {
        if (e[0] == '0' && !e[1]) v = 0;
        else if (e[0] == '1' && !e[1]) v = 1;
        else bad = 1;
    }
    if (__sync_val_compare_and_swap(&s_taskset_lle, -1, v) == -1) {
        if (bad) fprintf(stderr, "[spu] SPU_TASKSET_LLE=%s not understood (0 | 1): the title's choice\n", e);
        fprintf(stderr, "[spu] taskset tasks: %s (%s)\n",
                v ? "Sony's policy module -- a waiting task gives its SPU back to the SPURS kernel"
                  : "the HLE syscall -- a waiting task parks its SPU's host thread",
                e && *e && !bad ? (v ? "SPU_TASKSET_LLE=1" : "SPU_TASKSET_LLE=0")
                                : "the title's choice; SPU_TASKSET_LLE=0 | 1 overrides");
    }
    return s_taskset_lle;
}

/* TASK_PUTLOG=<file> (diagnostic, PF4's oracle): one line per MFC PUT that a
 * SPURS taskset task's own code issues (resident_task set: its pc is in the
 * task region) -- "<task image> <ea> <size> <FNV-1a 64 of the bytes>" -- the
 * task's output, to compare between the HLE and the policy module
 * (SPU_TASKSET_LLE) over the same boot. The policy module's own context-save
 * DMA runs outside the task region and is not logged. Routes every DMA to the
 * diagnostic path (spu_dma.h's gate). */
static FILE* s_task_putlog;
static int s_task_putlog_state = -1;        /* -1 unread, 0 off, 1 on */
static SRWLOCK s_task_putlog_lock = SRWLOCK_INIT;
void spu_task_put_note(const spu_context* ctx, uint32_t ea, const uint8_t* src, uint32_t size)
{
    if (s_task_putlog_state == 0 || !ctx->resident_task) return;
    AcquireSRWLockExclusive(&s_task_putlog_lock);
    if (s_task_putlog_state < 0) {
        const char* f = getenv("TASK_PUTLOG");
        s_task_putlog = f && *f ? fopen(f, "w") : NULL;
        s_task_putlog_state = s_task_putlog ? 1 : 0;
        fprintf(stderr, "[spu] TASK_PUTLOG -> %s: %s\n", f ? f : "(unset)", s_task_putlog ? "on" : "OFF");
    }
    if (s_task_putlog) {
        uint64_t h = 1469598103934665603ull;
        for (uint32_t i = 0; i < size; i++) { h ^= src[i]; h *= 1099511628211ull; }
        fprintf(s_task_putlog, "%d %08X %u %016llX\n", ctx->resident_task, ea, size, (unsigned long long)h);
        fflush(s_task_putlog);
    }
    ReleaseSRWLockExclusive(&s_task_putlog_lock);
}

/* SPU_TASKSET_LLE: a task's syscall -- a bisl straight to the policy's entry
 * at 0xA70 (inFamous 2's psarc task's WAIT_SIGNAL) or a call to a wrapper that
 * tail-branches there (its POLL, YIELD) -- run as the call it is. The policy
 * either returns to the task's link -- POLL, YIELD with nothing else ready, a
 * WAIT_SIGNAL whose signal is already latched -- or never comes back here: it
 * saves the task and gives the SPU back (0x808, the stack reset: a longjmp to
 * depth 0) or resumes a saved task (the TaskInfo resume in
 * spu_indirect_branch: a longjmp). Policy code runs with no task resident, as
 * any dispatch below the task region; a return gives the task its residency
 * back. Left cleared, the task's next computed branch took the "the policy
 * resumed a saved task" path -- a longjmp to depth 0 over its own live
 * frames -- and a few returns later it branched to LS 0 (NOTES 2026-10-27,
 * PF4: every policy-module cold boot, at the end of the world load). Here and
 * not in the caller's drain: a bisl's dispatch clears the residency before
 * its bracket's drain runs. */
static __attribute__((noinline)) void spu_taskset_pm_call(spu_context* ctx, spu_lifted_fn pm)
{
    const int rt = ctx->resident_task;
    const uint32_t lr = ctx->gpr[0]._u32[0] & SPU_LS_MASK;
    const int32_t si = (int32_t)ctx->image_id;
    ctx->resident_task = 0;
    spu_res_changed(ctx);
    ctx->host_depth++;
    ctx->drain_ret_pc = lr;
    pm(ctx);
    spu_drain_call(ctx, lr);
    ctx->host_depth--;
    spu_img_restore(ctx, si);
    if (!ctx->resident_task) { ctx->resident_task = rt; spu_res_changed(ctx); }
    /* back at the link, as the HLE's return: dispatched when no host frame is live */
    if (ctx->host_depth == 0) g_spu_trampoline_fn = spu_indirect_branch;
}

void spu_indirect_branch(spu_context* ctx)
{
    /* Real SPU bi/bisl mask the target to the 256 KB local store; the high bits
     * of a computed pointer (e.g. a packed handle like 0x7a028803) are ignored.
     * Without this, any indirect branch through such a value fails the lookup
     * and falls into branch-to-0. All lifted funcs live below SPU_LS_SIZE, so
     * masking is a no-op for already-valid targets. */
    ctx->pc &= SPU_LS_MASK;
    /* Cached: the answer the code below gave for this pc under the same
     * residency, image and registry, when it did nothing else (spu_ibc_fill).
     * Pending interrupt-register restores and --pic slots whose bytes may have
     * been overwritten since still go the full way. */
    {
        const uint32_t pc = ctx->pc, gg = g_spu_ibfast;
        const spu_ibc_ent* e = &ctx->ibc[SPU_IBC_IDX(pc)];
        if (__builtin_expect(gg != 0 && ctx->ibc_ggen == gg && e->pc == pc && e->gen == ctx->res_gen &&
                             e->img == ctx->image_id && ctx->irq_saved == 0, 1)) {
            void (*const hit)(spu_context*) = e->fn;
            SPU_IBC_STAT(1);
            if (e->pic == 0) SPU_IB_TAIL(hit);
            const unsigned slot = e->pic - 1u;
            if (spu_pic_slot_intact(ctx, slot, pc)) {
                ctx->pic_bias = ctx->resident_code[slot].lsa - ctx->resident_code[slot].pic_base;
                SPU_IB_TAIL(hit);
            }
        }
    }
    if (__builtin_expect(s_ibfast_on < 0, 0)) spu_ibfast_init();
    t_lk_wild = 0;
    spu_ibc_pred ib_pred = { NULL, 0, 0, 0 };
    if (__builtin_expect(s_ibfast_on == 2, 0)) ib_pred = spu_ibc_check_begin(ctx);
    SPU_IBC_STAT(3);
#ifdef SPU_IBC_STATS
    if ((g_spu_ibc_stat[3] & 0x3FFFFFu) == 0) spu_ibc_stat_report();
#endif
    /* Every guest indirect branch comes through here, so each disabled
     * diagnostic below is a load and a branch, not a call (the gates are -1
     * until the function behind them has read its env). */
    if (__builtin_expect(s_pv_lo != -1, 0) && spu_pic_verify(ctx)) return;
    if (__builtin_expect(s_jv_on != 0, 0) && spu_job_verify(ctx)) return;    /* SPU_JOB_VERIFY (spu_jobverify.inc) */
    SPU_FLOW_NOTE(ctx, 'I');
    /* Interrupt-return register restore (see spu_drain.c spu_irq_regs_save):
     * the WWS handler's save/restore shim lives at unlifted top-of-LS, so we
     * enforce the preserve-all-registers hardware contract here -- the first
     * interrupts-enabled dispatch at the saved srr0 is the irete.
     * (spu_irq_regs_maybe_restore does nothing unless irq_saved.) */
    { extern int spu_irq_regs_maybe_restore(spu_context*);
      if (ctx->irq_saved && spu_irq_regs_maybe_restore(ctx)) {
          static int s_it = -1; if (s_it < 0) s_it = getenv("SPU_IRQTRACE") ? 1 : 0;
          static int _r = 0;
          if (s_it && _r++ < 200)
              fprintf(stderr, "[irq] IRET restore at srr0=0x%05X\n", ctx->pc & SPU_LS_MASK);
      } }
    /* SPURS kernel services (policy-module runs only): the HLE kernel plants
     * these two reserved addresses as exitToKernelAddr / selectWorkloadAddr in
     * the SpursKernelContext (spurs_policy.c). */
    if (ctx->policy_mode) {
        extern volatile unsigned g_spurs_pm_polls, g_spurs_pm_exited;
        if (ctx->pc == SPURS_PM_EXIT_TO_KERNEL_LS) {
            /* Module exit: the workload returned to the kernel (drained/yield).
             * Print gated: fires once per policy run = thousands/sec. */
            g_spurs_pm_exited = 1;
            { static int s_t = -1; if (s_t < 0) s_t = getenv("SPURS_PM_TRACE") ? 1 : 0;
              if (s_t) { static unsigned long _n = 0; unsigned long n = ++_n;
                if (n <= 64 || (n & 0xFFF) == 0)
                    fprintf(stderr, "[spurs-pm] exit-to-kernel#%lu (r3=0x%08X polls=%u)\n",
                            n, ctx->gpr[3]._u32[0], g_spurs_pm_polls); } }
            ctx->status = SPU_STATUS_STOPPED_BY_STOP;
            spu_halt(ctx);
            return;
        }
        if (ctx->pc == SPURS_PM_SELECT_WORKLOAD_LS) {
            /* cellSpursModulePoll: report "no contention — keep running".
             * (One virtual SPU per workload here, so nothing ever preempts.) */
            unsigned n = ++g_spurs_pm_polls;
            if (n <= 4 || (n % 4096) == 0)
                fprintf(stderr, "[spurs-pm] poll #%u (r3=0x%08X) -> continue\n",
                        n, ctx->gpr[3]._u32[0]);
            ctx->gpr[3] = spu_make_preferred_u32(0);
            ctx->pc = ctx->gpr[0]._u32[0] & SPU_LS_MASK;
            return;
        }
    }
    /* Synthetic HLE tasks have no resident taskset policy at 0xA70. Real
     * tasksets use the SAME syscall address, so the API table alone is not
     * evidence that this is an HLE context. LLE tasks must enter Sony's policy
     * to yield/select workloads instead of parking an entire SPU host thread.
     * Image 22 is the legacy standalone HLE CRI task runner. */
    if (ctx->pc == SPURS_TASKSET_PM_SYSCALL_LS) {
        uint32_t sc = ((uint32_t)ctx->ls[0x27C4] << 24) | ((uint32_t)ctx->ls[0x27C5] << 16)
                    | ((uint32_t)ctx->ls[0x27C6] << 8)  | ctx->ls[0x27C7];
        /* A task dispatched standalone (no policy module in this local store)
         * runs on the SpursTasksetContext spu_workload.c plants, whose
         * syscallAddr is this address; nothing is lifted at 0xA70 for it, so
         * the only alternative to the HLE is the synthesised-stop exit below
         * -- which is how LBP's audio tasks (images 6/7) ended on their first
         * syscall and left the loading thread waiting on their event flag. */
        int lifted = spu_lookup(SPURS_TASKSET_PM_SYSCALL_LS, ctx->image_id) ||
            (ctx->resident_task && spu_lookup(SPURS_TASKSET_PM_SYSCALL_LS, ctx->resident_task)) ||
            (ctx->resident_ovl  && spu_lookup(SPURS_TASKSET_PM_SYSCALL_LS, ctx->resident_ovl));
        /* SPU_TASKSET_LLE=1: a taskset policy module held as a co-resident
         * code REGION (the real libsre kernel: inFamous 2's pm_30023680,
         * image 122, sticky at LS 0xA00) is lifted code at 0xA70 too. The
         * three lookups above miss it, so every task syscall took the HLE
         * below, whose WAIT_SIGNAL parks the SPU host thread until a signal:
         * the psarc decompressor task (taskset 0x47D7E380) held one of the
         * five CellSpursKernelGroup SPUs for the whole run (host profile:
         * SPU tid 0x2004 0% busy, 100% in spu_taskset_wait_signal) and the
         * WWS job queues (max contention 5) ran on four. Sony's PM saves a
         * waiting task to its context save area (0xC00 bytes here) and gives
         * the SPU back to the kernel; the resume path at the task-region
         * check further down (TaskInfo -> longjmp to depth 0) brings it back
         * on whichever SPU the kernel picks. A title's choice
         * (spu_taskset_lle_on above; inFamous 2 opts in, PF4). */
        spu_lifted_fn lle_pm = NULL;
        { if (!lifted && spu_taskset_lle_on() &&
              (lle_pm = spu_lifted_lookup(ctx, SPURS_TASKSET_PM_SYSCALL_LS)) != NULL) {
              lifted = 1;
              { static int _n = 0; if (_n++ < 4)
                  fprintf(stderr, "[spu] taskset syscall num=%u -> LLE policy module (img=%d task=%d)\n",
                          ctx->gpr[3]._u32[0] & 0xFu, ctx->image_id, (int)ctx->resident_task); }
          } }
        int standalone = !ctx->policy_mode && sc == SPURS_TASKSET_PM_SYSCALL_LS && !lifted;
        if (ctx->image_id == 22 || standalone ||
            (ctx->policy_mode && sc == SPURS_TASKSET_PM_SYSCALL_LS)) {
            spu_spurs_taskset_syscall(ctx);
            ctx->pc = ctx->gpr[0]._u32[0] & SPU_LS_MASK;
            /* The syscall returns to its link as SPU_RET does: with no host
             * bracket live (host_depth 0) the link is dispatched, not returned
             * to. That is a save-state load's resume of a task parked in
             * WAIT_SIGNAL (spu_run_resumed: its callers' host frames were
             * discarded, the run starts here) -- without it the run ended at
             * the task's return address, "ran out" with nothing dispatched. */
            if (ctx->host_depth == 0) g_spu_trampoline_fn = spu_indirect_branch;
            return;
        }
        /* A task's syscall into the policy module: a call (spu_taskset_pm_call). */
        if (lle_pm && ctx->resident_task) {
            spu_taskset_pm_call(ctx, lle_pm);
            return;
        }
    }
    /* YDKJ_CRI_R4: the taskset policy entry (LS 0xA00, image 23) writes r4 into
     * SpursTasksetContext.taskset @LS 0x27B8 (per RPCS3 cellSpursSpu.cpp). Our
     * kernel->policy handoff doesn't convey the taskset EA, so the policy DMAs
     * the taskset from garbage -> waiting!=0 -> wrong resume path -> savedContextLr=0.
     * Inject r4 = taskset EA (0x0F000000) at the policy entry dispatch (this is the
     * exact point before the entry reads r4, after the kernel's arg setup). */
    if (ctx->image_id == SPU_RESOLVER_ONLY_IMAGE_ID && !getenv("YDKJ_NO_CRI_R4")) {
        static int s_r4 = -1; if (s_r4 < 0) s_r4 = getenv("YDKJ_CRI_CHAIN") ? 1 : 0;
        if (s_r4) {
            /* Force ctxt->taskset @LS 0x27B8 = the REAL game taskset EA on every
             * image-23 branch, so the policy's atomic reads + context-EA computation
             * use the actual taskset (the r4 handoff sets it to garbage 0x0000FFFF via
             * a path we can't intercept). Was hardcoded 0x0F000000, which mismatched
             * the game's real taskset (0x45F1B000) -> policy DMA'd garbage. */
            extern uint32_t g_ydkj_real_taskset_ea;
            uint32_t ts = g_ydkj_real_taskset_ea ? g_ydkj_real_taskset_ea : 0x0F000000u;
            ctx->ls[0x27B8]=0x00; ctx->ls[0x27B9]=0x00; ctx->ls[0x27BA]=0x00; ctx->ls[0x27BB]=0x00;
            ctx->ls[0x27BC]=(uint8_t)(ts>>24); ctx->ls[0x27BD]=(uint8_t)(ts>>16); ctx->ls[0x27BE]=(uint8_t)(ts>>8); ctx->ls[0x27BF]=(uint8_t)ts;
            if (ctx->pc == 0xA00u) { static int _n=0; if (_n++ < 4)
                fprintf(stderr, "[cri-r4] policy entry pc=0xA00: forced ctxt->taskset LS[0x27B8]=0x0F000000\n"); }
        }
    }
    /* The per-dispatch probes below (SPU_IBCOV, SPU_POLLTRACE, YDKJ_POLTRACE,
     * and further down SPU_JOBTRACE, LBP_HLE_JOBDONE, SPU_JOBEXEC) each read
     * their own env once; s_ib_diag says whether any of them is set at all. */
    if (__builtin_expect(s_ib_diag != 0, 0) && spu_ib_diag_on()) {
    /* SPU_IBCOV: image-3 (Bink SPU) PC-page coverage. Track which 0x1000-byte LS
     * pages the task's indirect branches land in; dump the set periodically. If
     * coverage stays in the kernel/wait region (~0x13xxx) the decode routine never
     * runs; if it spans a wide high range, decode executes but doesn't output. */
    { static int s_cov = -1; if (s_cov < 0) s_cov = getenv("SPU_IBCOV") ? 1 : 0;
      if (s_cov && ctx->image_id == 3) {
        static uint8_t pages[64] = {0};   /* 64 pages * 0x1000 = 256KB LS */
        static uint64_t hits = 0;
        uint32_t pg = (ctx->pc & 0x3FFFF) >> 12;
        int newp = 0;
        if (pg < 64 && !pages[pg]) { pages[pg] = 1; newp = 1; }
        ++hits;
        if (newp || (hits % 200000) == 0) {
            char line[400]; int p = snprintf(line, sizeof line, "[ibcov3] hits=%llu tgt=0x%05X pages:", (unsigned long long)hits, ctx->pc & 0x3FFFF);
            for (int i = 0; i < 64; i++) if (pages[i]) p += snprintf(line+p, sizeof(line)-p, " 0x%X", i<<12);
            fprintf(stderr, "%s\n", line); }
      } }
    { static int s_t = -1; if (s_t < 0) s_t = getenv("SPU_POLLTRACE") ? 1 : 0;
      if (s_t) { static uint64_t s_n = 0; static uint32_t s_last = 0; static uint64_t s_run = 0;
        if (ctx->pc == s_last) s_run++; else { s_last = ctx->pc; s_run = 1; }
        if ((++s_n % 2000000) == 0)
          fprintf(stderr, "[ibranch] %llu indirect branches; current target=0x%05X run=%llu\n",
                  (unsigned long long)s_n, ctx->pc, (unsigned long long)s_run); } }
    /* Policy-entry trace: the SPURS policy at LS 0xA00 branches on
     * r8 = word at LS[r6] (must be 32 for the path that sets the dispatch ptr
     * LS[0x780]). Log r3..r6 + the word the kernel handed it, to see why the
     * wrong branch is taken. Env YDKJ_POLTRACE. */
    if (ctx->pc == 0xA00u) {
        static int64_t pt=-2; if (pt==-2){ const char* e=getenv("YDKJ_POLTRACE"); pt=e?1:0; }
        if (pt) { static int _p=0; if (_p++ < 8) {
            /* re-lifted policy entry uses r80 (kernel-set context base): r44=LS[r80+0xC0] */
            uint32_t r80=ctx->gpr[80]._u32[0] & SPU_LS_MASK;
            const uint8_t* q = ctx->ls + ((r80+0xC0)&SPU_LS_MASK);
            uint32_t ctxw = ((uint32_t)q[0]<<24)|((uint32_t)q[1]<<16)|((uint32_t)q[2]<<8)|q[3];
            fprintf(stderr, "[POLTRACE] policy@0xA00 r3=%08X r4=%08X r80=%08X  LS[r80+0xC0]=%08X\n",
                ctx->gpr[3]._u32[0], ctx->gpr[4]._u32[0], r80, ctxw);
            fflush(stderr);
        } }
    }
    }   /* s_ib_diag */
    /* Resolve both fresh launches and mid-function resumes from TaskInfo.
     * A scheduler call temporarily leaves the task region, but its return PC
     * is usually not an ELF entry. Prefer the policy's selected ELF so tasks
     * sharing an entry address cannot shadow one another. Keep the legacy
     * entry-only mapping for runners that have not registered ELF metadata. */
    if (ctx->pc < SPU_TASKSET_TASK_LO) {
        if (ctx->resident_task) { ctx->resident_task = 0; spu_res_changed(ctx); }
    } else {
        int ti = spu_taskset_resident_image(ctx);
        if (ti && !ctx->resident_task && ctx->host_depth &&
            s_spu_halt_armed && !ctx->policy_mode) {
            /* The policy restored a task's guest registers and branches to
             * its saved PC. Its host frames still belong to the scheduler or
             * an earlier task invocation; none can satisfy this task's return.
             * Resume at depth zero so SPU_RET follows the restored guest link.
             * The policy loaded the task's ELF over the task region for this:
             * a streamed overlay there is gone. Under SPU_TASKSET_LLE the SPUs
             * that run WWS jobs run the task too, and a job module left as
             * resident_ovl resolved the task addresses the task's lift has no
             * entry for (a computed branch into the middle of a function) to
             * the job module's code (NOTES 2026-10-27, PF4). This assumes a
             * task never runs with a streamed overlay of its own (inFamous 2's
             * one task has none; a title whose tasks stream code would need
             * the task's overlay named here). With the HLE (SPU_TASKSET_LLE=0)
             * the old path: the overlay stays named. */
            ctx->resident_task = ti;
            if (spu_taskset_lle_on()) ctx->resident_ovl = 0;
            spu_res_changed(ctx);
            spu_ibc_check_end(ctx, &ib_pred, NULL, "task resume");
            g_spu_trampoline_fn = 0;
            longjmp(s_spu_halt_env, 2);
        }
        if (!ti && !ctx->resident_task) ti = spu_taskset_task_image(ctx->pc);
        if (ti && ctx->resident_task != ti) {
            /* Taken up at depth 0 (a resumed run that starts in the policy, a
             * launch from a kernel at depth 0): the overlay goes as at the
             * resume above (SPU_TASKSET_LLE only). */
            if (!ctx->resident_task && spu_taskset_lle_on()) ctx->resident_ovl = 0;
            ctx->resident_task = ti; spu_res_changed(ctx);
        }
    }
    /* The launched task owns the shared task-code region: resolve it there FIRST
     * so a co-resident task at the same LS base cannot shadow it. (resident_task
     * is 0 outside the region, so this only ever fires for genuine task code.) */
    spu_fn fn = NULL;
    int code_owner = 0, owner_slot = -1;
    g_spu_lookup_gated = 0;   /* earlier lookups in this function may have set it */
    for (unsigned slot = 0; slot < 4; ++slot) {
        if (ctx->resident_code[slot].image_id && ctx->pc >= ctx->resident_code[slot].lsa &&
            ctx->pc - ctx->resident_code[slot].lsa < ctx->resident_code[slot].size) {
            if (ctx->resident_code[slot].pic_base && !spu_pic_slot_intact(ctx, slot, ctx->pc)) {
                spu_pic_slot_drop(ctx, slot, ctx->pc); continue; }
            code_owner = ctx->resident_code[slot].image_id;
            owner_slot = (int)slot;
            if (ctx->resident_code[slot].pic_base) {   /* --pic image: run it biased */
                ctx->pic_bias = ctx->resident_code[slot].lsa - ctx->resident_code[slot].pic_base;
                fn = spu_lookup(ctx->pc - ctx->pic_bias, code_owner);
            } else
                fn = spu_lookup(ctx->pc, code_owner);
            break;
        }
    }
    if (!code_owner && !g_spu_lookup_gated && ctx->resident_task)
        fn = spu_lookup(ctx->pc, ctx->resident_task);
    /* Resident overlay next: streamed code overwrote that LS range, so its lift
     * is the truth there -- the base image's stale bytes at the same addresses
     * may also be registered (historical junk lifts) and must lose. */
    if (!code_owner && !fn && !g_spu_lookup_gated && ctx->resident_ovl) fn = spu_lookup(ctx->pc, ctx->resident_ovl);
    if (!code_owner && !fn && !g_spu_lookup_gated) fn = spu_lookup(ctx->pc, ctx->image_id);
    if (g_spu_lookup_gated) { spu_interp_listed(ctx); return; }   /* SPU_INTERP_IMG */
    /* resolved by the residency alone (the fallbacks below read local store) */
    const spu_fn fn_resident = fn;
    if (__builtin_expect(ib_pred.fn != NULL, 0)) spu_ibc_check_end(ctx, &ib_pred, fn, "resolve");
    /* The job returned through the link register we planted: it is finished.
     * Its outermost frame ends in `bi $r0`, and r0 was 0 -- so without this the
     * return landed on LS 0, which is the job's OWN entry, and it ran a second
     * lap with dead registers: re-reading its parameters through a now-zero
     * context pointer and spinning on a DMA to what were really its own
     * opcodes. The work is already done by the time it returns. */
    if (!ctx->policy_mode && ctx->pc == SPU_JOB_RETURN_LS) {
        static int _n = 0;
        if (_n++ < 4)
            fprintf(stderr, "[spurs-job] img=%d returned to the job manager \n",
                    ctx->image_id);
        spu_halt(ctx);
        return;
    }
    /* Branch into high LS with no lifted code there.
     *
     * This was added believing the jobs called a resident SPURS job-manager
     * kernel at 0x16100 / 0x18160 / 0x1A100. That was WRONG. Those "absolute
     * branches" were the disassembler decoding ASCII as instructions: the
     * bytes behind one of them are 30 2C 20 43, i.e. "0, C" from the string
     * "ch0, F:0:400, 100, Channel 0 level, %". Every job embeds the same
     * parameter-description text, which is why the same phantom target
     * appeared in 9 of 12 unrelated images and looked like a shared ABI.
     *
     * The guard is kept because branching into unlifted high local store is
     * still an error worth stopping at rather than executing whatever is
     * there -- but it is a backstop, not a kernel interface. */
    /* SPU exit: the CRT does not branch to a `stop` in the image -- it BUILDS one
     * in memory and jumps to it. ps1_netemu's GPU core ends with
     *
     *     ori $r80,$r3,0 / andi $r80,$r80,255 / iohl $r80,0x2000
     *     stqd $r80,0x10($r1) / sync / ai $r3,$r1,16 / bi $r3
     *
     * i.e. `stop (0x2000 | status)` assembled onto the stack and executed there.
     * That target is a stack address with no lifted code, so the unlifted-branch
     * guard below called a clean exit "branched into unlifted LS 0x3FFB0 -- ending
     * the job" and reported stop_code 0, which reads as a runaway and sent a long
     * chase after phantom memory corruption. Decode the target word instead: a
     * `stop` is opcode 0 in the top 11 bits, so this is unambiguous. */
    if (!fn) {
        uint32_t p0 = ctx->pc & SPU_LS_MASK;
        if (p0 + 3 < SPU_LS_SIZE) {
            uint32_t w = ((uint32_t)ctx->ls[p0] << 24) | ((uint32_t)ctx->ls[p0+1] << 16) |
                         ((uint32_t)ctx->ls[p0+2] << 8) | ctx->ls[p0+3];
            if ((w >> 21) == 0u) {                 /* stop / stopd */
                ctx->stop_code = w & 0x3FFFu;
                static int _n = 0;
                if (_n++ < 8) {
                    fprintf(stderr, "[spu] img=%d exit: synthesised stop 0x%04X at LS 0x%05X"
                            " (lr=0x%05X depth=%u ovl=%d) last PCs:",
                            ctx->image_id, ctx->stop_code, p0,
                            ctx->gpr[0]._u32[0] & SPU_LS_MASK, ctx->host_depth,
                            (int)ctx->resident_ovl);
                    for (unsigned q = 0; q < 8; q++)
                        fprintf(stderr, " 0x%05X", g_spu_pch[(g_spu_pch_n + q) & 7u]);
                    fprintf(stderr, "\n");
                    { extern void spu_flow_dump(spu_context*, const char*);
                      spu_flow_dump(ctx, "synthesised stop"); }
                }
                spu_halt(ctx);
                return;
            }
        }
    }

    /* Not inside an interrupt handler, though: the WWS stall-notify handler
     * builds its register save/restore shim at LS 0x3FEC0 and `brasl`s to it.
     * That used to be reached only from the interpreter; now that the
     * interpreter rejoins lifted policy-module code (spu_lifted_lookup), the
     * call comes from lifted code and must fall through to the SMC microstep
     * below instead of ending the kernel. */
    if (!fn && !ctx->policy_mode && !ctx->irq_saved && ctx->pc >= SPU_JM2_KERNEL_BASE) {
        static uint32_t seen[16]; static int n_seen = 0;
        int known = 0;
        for (int i = 0; i < n_seen; i++) if (seen[i] == ctx->pc) { known = 1; break; }
        if (!known && n_seen < 16) {
            seen[n_seen++] = ctx->pc;
            fprintf(stderr, "[spu] img=%d branched into unlifted LS 0x%05X "
                    "(lr=0x%05X) -- ending the job\n",
                    ctx->image_id, ctx->pc, ctx->gpr[0]._u32[0] & SPU_LS_MASK);
            { fprintf(stderr, "      last dispatched PCs (oldest first):");
              for (unsigned q = 0; q < 8; q++) {
                  unsigned idx = (g_spu_pch_n + q) & 7u;
                  if (g_spu_pch_n > q || g_spu_pch[idx]) fprintf(stderr, " 0x%05X", g_spu_pch[idx]);
              }
              fprintf(stderr, "%c", 10); }
            /* Is there real code at the target, or is the pc garbage? Eight
             * words at the target and at the return address separate "the lift
             * missed a function" from "this branch should never have happened". */
            { uint32_t a[2]; a[0] = ctx->pc & SPU_LS_MASK;
              a[1] = ctx->gpr[0]._u32[0] & SPU_LS_MASK;
              for (int k = 0; k < 2; k++) {
                  fprintf(stderr, "      LS[0x%05X]:", a[k]);
                  for (uint32_t o = 0; o < 32 && a[k] + o + 3 < SPU_LS_SIZE; o += 4)
                      fprintf(stderr, " %02X%02X%02X%02X",
                              ctx->ls[a[k]+o], ctx->ls[a[k]+o+1],
                              ctx->ls[a[k]+o+2], ctx->ls[a[k]+o+3]);
                  fprintf(stderr, "\n");
              } }
            fflush(stderr);
        }
        /* SPU_INTERP_UNLIFTED=1: if real code is present at the target, run it
         * through the interpreter instead of ending the job. No lift can exist
         * for a module the title loads at runtime -- You Don't Know Jack's FMOD
         * mixer relocates a DSP plugin into local store and calls it -- and the
         * interpreter rejoins the compiled path as soon as it reaches a lifted
         * address, which is what the plugin's return does. Opt-in so titles
         * that reach here on a genuinely bad pc keep the loud stop. */
        { uint32_t p = ctx->pc & SPU_LS_MASK;
          uint32_t w0 = ((uint32_t)ctx->ls[p] << 24) | ((uint32_t)ctx->ls[p+1] << 16) |
                        ((uint32_t)ctx->ls[p+2] << 8) | ctx->ls[p+3];
          static int s_iu = -1;
          if (s_iu < 0) { const char* e = getenv("SPU_INTERP_UNLIFTED"); s_iu = e ? 1 : 0; }
          if (s_iu && w0) {
              static int _n = 0;
              if (_n++ < 8)
                  fprintf(stderr, "[spu] img=%d interpreting unlifted LS 0x%05X "
                          "(runtime-loaded code)\n", ctx->image_id, p);
              /* Stop at the bracket's return point, as spu_smc_microstep does.
               * spu_interp_run had none: a job returning to its caller's
               * bracket (the JobChain PM's link 0x2570) ran on through the
               * caller's continuation in the interpreter up to the next lifted
               * entry -- and the caller's lifted bracket, still live on the
               * host stack, then ran that same continuation again: job-chain
               * bookkeeping twice per runtime-loaded job. Interrupts are handed
               * back to the drain as for SPU_INTERP_IMG. SPU_INTERP_UNLIFTED_NOSTOP=1
               * restores the old run. */
              static int s_nostop = -1;
              if (s_nostop < 0) s_nostop = getenv("SPU_INTERP_UNLIFTED_NOSTOP") ? 1 : 0;
              if (s_nostop) {
                  if (spu_interp_run(ctx, p) && ctx->status == SPU_STATUS_RUNNING &&
                      (ctx->pc & SPU_LS_MASK) != (ctx->drain_ret_pc & SPU_LS_MASK))
                      g_spu_trampoline_fn = spu_indirect_branch;
                  return;
              }
              const uint32_t stop = ctx->drain_ret_pc & SPU_LS_MASK;
              const int prev_irqb = g_spu_interp_irq_break;
              g_spu_interp_irq_break = 1;
              spu_interp_run_until(ctx, p, stop);
              g_spu_interp_irq_break = prev_irqb;
              if (ctx->status == SPU_STATUS_STOPPED_BY_HALT) { spu_halt(ctx); return; }
              /* Rejoined lifted code, or an interrupt is pending: dispatch on. */
              if (ctx->status == SPU_STATUS_RUNNING && (!stop || (ctx->pc & SPU_LS_MASK) != stop))
                  g_spu_trampoline_fn = spu_indirect_branch;
              return;
          } }
        spu_halt(ctx);
        return;
    }
    /* WWS job-code overlay match: the PM (image 2) streams a job module into the
     * code buffer (base = LS[0x1320]) and branches to base+entryOffset. Its 16-byte
     * ila header identifies which of the 89 lifted job modules it is; match it and
     * mark that overlay resident so the module's lifted functions dispatch. The
     * module arrives via a DMA LIST, so the single-GET note_get hook never fired. */
    if (!fn && spu_in_wws_pm(ctx) && ctx->pc >= 0x4000 && ctx->pc < 0x3E000) {
        uint32_t codeBase = ((uint32_t)ctx->ls[0x1320] << 24) | ((uint32_t)ctx->ls[0x1321] << 16) |
                            ((uint32_t)ctx->ls[0x1322] << 8) | ctx->ls[0x1323];
        if (codeBase + 16 <= SPU_LS_SIZE) {
            extern int spu_overlay_match_sig(const uint8_t hdr[16]);
            int img = spu_overlay_match_sig(&ctx->ls[codeBase]);
            if (img) {
                if (ctx->resident_ovl != img) {
                    ctx->resident_ovl = img;
                    spu_res_changed(ctx);
                    spu_jobhist_note(img);
                    static int _n = 0; if (_n++ < 32)
                        fprintf(stderr, "[spu-ovl] WWS job module resident: codeBase=0x%05X "
                                "pc=0x%05X -> overlay image %d\n", codeBase, ctx->pc & SPU_LS_MASK, img);
                }
                fn = spu_lookup(ctx->pc, img);
                if (g_spu_lookup_gated) { spu_interp_listed(ctx); return; }   /* SPU_INTERP_IMG */
            }
        }
    }
    /* WWS job-code fallback: the jobmanager PM (image 2) stages each job's
     * code into an LS buffer and branches into it. The staged blobs are
     * lifted as their own images at their LS residence addresses (image 1 =
     * job_wws_7BD900 at the 0x14400-region buffer); the PM's own table can
     * never contain them. On a policy-module miss inside the job-buffer
     * range, retry against the job image before falling to the interpreter. */
    /* WWS job-code fallback -- but ONLY when real code is staged at the target.
     * A PM job whose code buffer is empty (the {0xA400,0} null-code placeholder)
     * must NOT resolve to image-1's unrelated function that happens to share the
     * file offset: that ran garbage, the job did no work, and its ring slot
     * never advanced -> the loader's job ring deadlocked. An empty buffer falls
     * through to the null-job handling below. */
    if (!fn && ctx->image_id == 2 && ctx->policy_mode &&
        ctx->pc >= 0x4000 && ctx->pc < 0x3E000) {
        uint32_t w0 = ((uint32_t)ctx->ls[ctx->pc] << 24) | ((uint32_t)ctx->ls[ctx->pc+1] << 16) |
                      ((uint32_t)ctx->ls[ctx->pc+2] << 8) | ctx->ls[ctx->pc+3];
        if (w0 != 0)
            fn = spu_lookup(ctx->pc, 1);
        if (g_spu_lookup_gated) { spu_interp_listed(ctx); return; }   /* SPU_INTERP_IMG */
    }
    /* Null-code PM job (empty buffer): return control to the dispatcher's own
     * host-call bracket so its post-job continuation runs the completion
     * bookkeeping -- exactly as a real job that did nothing and returned.
     * (Falling to the SMC microstep would log a spurious BRANCH-TO-0 on the
     * 0x00000000 word; this is the same outcome, quiet.) */
    if (!fn && ctx->image_id == 2 && ctx->policy_mode &&
        ctx->pc >= 0x4000 && ctx->pc < 0x3E000 &&
        ((uint32_t)ctx->ls[ctx->pc] | ctx->ls[ctx->pc+1] |
         ctx->ls[ctx->pc+2] | ctx->ls[ctx->pc+3]) == 0) {
        static int _n = 0;
        if (_n++ < 8) {
            /* Ground-truth dump of the WWS code-buffer resolution at dispatch
             * (wwsjob-rosetta offsets). jobEntry = lsaJobCodeBuffer + [buf+0x10];
             * lsaJobCodeBuffer = Gbt_bufferPageNum<<10 from the RunJob command.
             * If the code buffer really is 0x4000 but empty -> the code LOAD is
             * the bug; if lsaJobCodeBuffer should be 0x14400 -> the RunJob
             * buffer-set resolution is. Dump both + the bufferSetArray rows. */
            uint32_t lsaCode = (uint32_t)ctx->ls[0x1330]<<24 | ctx->ls[0x1331]<<16 |
                               ctx->ls[0x1332]<<8 | ctx->ls[0x1333];
            uint32_t runJob  = (uint32_t)ctx->ls[0x12E0]<<24 | ctx->ls[0x12E1]<<16 |
                               ctx->ls[0x12E2]<<8 | ctx->ls[0x12E3];
            const uint8_t* bs = ctx->ls + 0xDF0;   /* g_WwsJob_bufferSetArray */
            fprintf(stderr, "[pm-jobres] pc=0x%05X lsaJobCodeBuffer(0x1330)=0x%08X "
                    "runJobNum(0x12E0)=0x%08X code@14400:%02X%02X%02X%02X\n"
                    "           bufferSetArray[0xDF0]: %02X%02X%02X%02X %02X%02X%02X%02X "
                    "%02X%02X%02X%02X %02X%02X%02X%02X\n",
                    ctx->pc & SPU_LS_MASK, lsaCode, runJob,
                    ctx->ls[0x14400],ctx->ls[0x14401],ctx->ls[0x14402],ctx->ls[0x14403],
                    bs[0],bs[1],bs[2],bs[3], bs[4],bs[5],bs[6],bs[7],
                    bs[8],bs[9],bs[10],bs[11], bs[12],bs[13],bs[14],bs[15]);
        }
        return;   /* enclosing SPU_DRAIN bracket resumes the dispatcher */
    }
    /* JOB-BODY EXECUTION probe: the WWS job manager enters a staged job via
     * `bie pJobCode` (changeloadtorunjob.spu), an INDIRECT branch to
     * lsaJobCodeBuffer + entryOffset. A successful dispatch with the pc inside
     * the job code buffer and a jobmod overlay resident (image ids 200+) is the
     * proof the lifted job module actually runs. Env SPU_JOBEXEC=1. */
    /* SPU_JOBTRACE=1: log EVERY dispatcher entry while a job module (overlay
     * id >= 200) is resident -- the job's cross-function control-flow trail.
     * The pm-flow drain hook can't see a job that performs no channel ops
     * (LBP's frozen job runs as a complete no-op: entry, no DMAs, return);
     * this names its early-out path instead. */
    if (__builtin_expect(s_ib_diag != 0, 0) && spu_ib_diag_on()) {   /* see s_ib_diag above */
    { static int s_jt = -1;
      if (s_jt < 0) { const char* e = getenv("SPU_JOBTRACE"); s_jt = e ? 1 : 0; }
      if (s_jt && ctx->resident_ovl >= 200) { static int _n = 0;
        uint32_t p = ctx->pc & SPU_LS_MASK;
        /* Full trail, but only start logging once the job body proper begins
         * (pc in the job code buffer >= 0x4000) so the cap isn't spent on the
         * PM code the job calls back into -- and keep logging thereafter. */
        static int _armed = 0;
        if (p >= 0x4000) _armed = 1;
        if (_armed && _n++ < 1500) {
            fprintf(stderr, "[jobtrace] pc=0x%05X lr=0x%05X%s",
                    p, ctx->gpr[0]._u32[0] & SPU_LS_MASK,
                    fn ? "" : " (no lift)");
            /* JobApi entries: args r3-r5. Post-job return 0x3308: result r3 +
             * the job's saved GetBufferTag result r80. */
            if (p == 0x2F30 || p == 0x1700 || p == 0x1770 || p == 0x17C8)
                fprintf(stderr, " args r3=%08X.%08X r4=%08X r5=%08X",
                        ctx->gpr[3]._u32[0], ctx->gpr[3]._u32[1],
                        ctx->gpr[4]._u32[0], ctx->gpr[5]._u32[0]);
            if (p == 0x3308 || p == 0x3258)
                fprintf(stderr, " r3=%08X.%08X.%08X.%08X r80=%08X.%08X",
                        ctx->gpr[3]._u32[0], ctx->gpr[3]._u32[1],
                        ctx->gpr[3]._u32[2], ctx->gpr[3]._u32[3],
                        ctx->gpr[80]._u32[0], ctx->gpr[80]._u32[1]);
            /* Mid-GetBufferTag: r8 = the set/buf id bytes computed at 0x2F30
             * entry; if wrong here, something clobbered it ACROSS the
             * GetLogicalBuffer call (interrupt delivery?). */
            if (p == 0x2F6C)
                fprintf(stderr, " r8=%08X r10=%08X r13=%08X r15=%08X int=%d",
                        ctx->gpr[8]._u32[0], ctx->gpr[10]._u32[0],
                        ctx->gpr[13]._u32[0], ctx->gpr[15]._u32[0],
                        ctx->int_enable);
            if (p == 0x3030)   /* final BufferTag in r7 (result) */
                fprintf(stderr, " BufferTag r7=%08X.%08X",
                        ctx->gpr[7]._u32[0], ctx->gpr[7]._u32[1]);
            fprintf(stderr, "\n");
        }
      } }
    /* LBP_HLE_JOBDONE=1: HLE the WWS job COMPLETION. Our lifted SPURS PM never
     * reaches the store/DecrementDependency phase (the multi-SPU barrier never
     * converges), so a job's completion word -- passed by the PPU as param[4],
     * an EA in the 0x470Axxxx pool, embedded in the job's command list at LS
     * ~0xC00 -- is never written, and the PPU JobManagerWorker (guest-fn
     * 0x521BD4) spins on it forever (loading freeze). When a job body actually
     * dispatches (overlay >=200, entry 0x4A40), scan its staged command list
     * for the completion EA and write it nonzero, unblocking the worker. This
     * fakes ONLY the done-signal (not the job's data DMA), so it tests how far
     * the boot gets once loading stops deadlocking. */
    if (ctx->pc == 0x4A40 && ctx->resident_ovl >= 200) {
        static int s_hd = -1;
        if (s_hd < 0) { const char* e = getenv("LBP_HLE_JOBDONE"); s_hd = e ? 1 : 0; }
        if (s_hd) {
            extern uint8_t* vm_base;
            int wrote = 0;
            for (uint32_t o = 0xC00; o + 4 <= 0xE80 && wrote < 4; o += 4) {
                uint32_t w = (ctx->ls[o]<<24)|(ctx->ls[o+1]<<16)|(ctx->ls[o+2]<<8)|ctx->ls[o+3];
                if ((w & 0xFFFF0000u) == 0x470A0000u && vm_base) {
                    /* write nonzero to the completion word in main RAM (BE) */
                    if (vm_base[w]==0 && vm_base[w+1]==0 && vm_base[w+2]==0 && vm_base[w+3]==0) {
                        vm_base[w+3] = 1;
                        static int _n = 0; if (_n++ < 24)
                            fprintf(stderr, "[hle-jobdone] wrote completion 0x%08X=1 (job overlay %d)\n",
                                    w, ctx->resident_ovl);
                        wrote++;
                    }
                }
            }
        }
    }
    if (fn && ctx->pc >= 0x4000 && ctx->resident_ovl >= 200) {
        static int s_je = -1;
        if (s_je < 0) { const char* e = getenv("SPU_JOBEXEC"); s_je = e ? 1 : 0; }
        if (s_je) { static int _n = 0; if (_n++ < 24)
            fprintf(stderr, "[jobexec] DISPATCH job code pc=0x%05X overlay=%d "
                    "runJobNum=0x%02X%02X%02X%02X\n",
                    ctx->pc & SPU_LS_MASK, ctx->resident_ovl,
                    ctx->ls[0x12E0], ctx->ls[0x12E1], ctx->ls[0x12E2], ctx->ls[0x12E3]);
          /* SPU_JOBEXEC_DUMP=<path>: write the full 256KB LS the first time a job
           * entry (pc==codeBuffer+entryOffset) dispatches, to diff vs the RPCS3
           * oracle SPU4 dump (why our job bails where the oracle's runs). */
          static int s_dumped = 0;
          if (!s_dumped && ctx->pc == 0x4A40) {
              const char* dp = getenv("SPU_JOBEXEC_DUMP");
              if (dp) { FILE* f = fopen(dp, "wb");
                  if (f) { fwrite(ctx->ls, 1, SPU_LS_SIZE, f); fclose(f);
                      fprintf(stderr, "[jobexec] dumped LS at job entry -> %s\n", dp); }
                  s_dumped = 1; } } }
    }
    }   /* s_ib_diag */
    if (fn) {
        spu_check_stack_reset(ctx, fn);
        if (fn == fn_resident && s_ibfast_on > 0 && !t_lk_wild &&
            ctx->image_id != SPU_RESOLVER_ONLY_IMAGE_ID)
            spu_ibc_fill(ctx, fn, owner_slot);
        /* MUSTTAIL: a guest loop that iterates through an indirect branch (the
         * Bink decoder's per-command dispatch does) must not grow the host
         * stack -- a plain call here leaked a resolver+callee frame per
         * iteration and blew the thread stack ~4k iterations into the first
         * really-decoding movie frame (silent 0x80000001 death). */
        SPU_IB_TAIL(fn);
    }
    /* wwsjob JOB-CODE entry probe: the PM stages each job's code into a
     * buffer above its static image (0x3700..) and branches into it. No lift
     * exists at those pcs (the code arrives at runtime), so the branch lands
     * here. Log the entry + leading bytes -- the bytes identify WHICH job
     * blob was staged (match against lifted job images for dispatch). */
    /* Staged-job "return to kernel": a jm2-protocol job binary ends by
     * jumping to LS 0 (the jm2 kernel's home on real hardware). Inside the
     * wwsjob PM's LS, address 0 holds the interrupt VECTOR instead -- letting
     * the jump proceed runs the interrupt handler as the job's continuation
     * and wedges the pipeline (lanes freeze mid-queue). The PM called the job
     * with a return link in r0 (0x31C8 sets 0x3258); route the kernel-return
     * there: the PM resumes its post-job flow, which is exactly what the jm2
     * kernel hand-back does on hardware. */
    if (ctx->image_id == 2 && ctx->policy_mode && ctx->pc == 0 &&
        (ctx->gpr[0]._u32[0] & SPU_LS_MASK) >= 0xA00 &&
        (ctx->gpr[0]._u32[0] & SPU_LS_MASK) < 0x3700) {
        static int _n = 0;
        if (_n++ < 8)
            fprintf(stderr, "[wws-jobret] staged job returned to kernel (LS 0); "
                    "resuming PM at link 0x%05X\n", ctx->gpr[0]._u32[0] & SPU_LS_MASK);
        ctx->pc = ctx->gpr[0]._u32[0] & SPU_LS_MASK;
        spu_indirect_branch(ctx);      /* re-dispatch at the rewritten pc */
        return;
    }

    /* A SPURS *job* that branches back to LS 0 has RETURNED TO THE JOB MANAGER.
     * That is how a jm2 job signals completion: its crt tail-jumps to the
     * resident manager, which on hardware loads the next job and sets up r3/r4
     * afresh. We load the job at LS 0 and have no manager, so the jump lands on
     * the job's OWN entry and it runs a second lap -- with dead registers.
     *
     * Tokyo Jungle showed exactly that: lap one is correct at every step and
     * does the real work, then the crt jumps to 0 and lap two re-reads its
     * parameters through a now-zero context pointer (hence the reads of LS 0x20
     * and the DMA addresses that were really its own opcodes) and spins forever.
     * The work was already finished before the jump; the second lap is noise.
     *
     * The initial entry is called directly, not through here, so any arrival at
     * LS 0 in this path is a re-entry. Treat it as job end. */
    if (!ctx->policy_mode && ctx->pc == 0 && ctx->image_id > 0) {
        static int _n = 0;
        if (_n++ < 8)
            fprintf(stderr, "[spurs-job] img=%d returned to the job manager "
                    "(branch to LS 0) -- job complete\n", ctx->image_id);
        spu_halt(ctx);
        return;
    }
    if (ctx->image_id == 2 &&
        ((ctx->pc >= 0x3700 && ctx->pc < 0x3FE80) ||
         (ctx->pc < 0xA00 && ctx->pc != SPURS_PM_EXIT_TO_KERNEL_LS &&
          ctx->pc != SPURS_PM_SELECT_WORKLOAD_LS))) {
        static int _n = 0;
        if (_n < 12) {
            _n++;
            const uint8_t* p = ctx->ls + (ctx->pc & SPU_LS_MASK);
            fprintf(stderr, "[wws-jobentry] pc=0x%05X lr=0x%05X bytes:"
                    " %02X%02X%02X%02X %02X%02X%02X%02X %02X%02X%02X%02X %02X%02X%02X%02X\n",
                    ctx->pc & SPU_LS_MASK, ctx->gpr[0]._u32[0] & SPU_LS_MASK,
                    p[0],p[1],p[2],p[3], p[4],p[5],p[6],p[7],
                    p[8],p[9],p[10],p[11], p[12],p[13],p[14],p[15]);
            /* Companion state: the OTHER load target (the real 0x100-byte
             * loads land at 0x14400 -- possibly the actual job code, with the
             * entry computed from the wrong slot's base) + the job records
             * the entry math reads (0x1320 base block, 0x1440 batch record). */
            { const uint8_t* q = ctx->ls + 0x14400;
              const uint8_t* r1 = ctx->ls + 0x1320;
              const uint8_t* r2 = ctx->ls + 0x1440;
              fprintf(stderr, "[wws-jobentry]   LS14400: %02X%02X%02X%02X %02X%02X%02X%02X"
                      "  LS1320: %02X%02X%02X%02X %02X%02X%02X%02X %02X%02X%02X%02X %02X%02X%02X%02X"
                      "  LS1440: %02X%02X%02X%02X %02X%02X%02X%02X\n",
                      q[0],q[1],q[2],q[3], q[4],q[5],q[6],q[7],
                      r1[0],r1[1],r1[2],r1[3], r1[4],r1[5],r1[6],r1[7],
                      r1[8],r1[9],r1[10],r1[11], r1[12],r1[13],r1[14],r1[15],
                      r2[0],r2[1],r2[2],r2[3], r2[4],r2[5],r2[6],r2[7]); }
            fflush(stderr);
        }
    }
    /* SPU_MISS_DIAG=1: why a pc fell through to the interpreter -- who owned
     * it, which WWS module the code buffer holds, and which lifted images DO
     * have a function there. Once per distinct pc. */
    { static int s_md = -1;
      if (s_md < 0) { const char* e = getenv("SPU_MISS_DIAG"); s_md = (e && *e != '0') ? 1 : 0; }
      if (s_md) {
        static uint32_t seen[64]; static int n_seen = 0;
        uint32_t p = ctx->pc & SPU_LS_MASK; int known = 0;
        for (int i = 0; i < n_seen; i++) if (seen[i] == p) { known = 1; break; }
        if (!known && n_seen < 64) {
            seen[n_seen++] = p;
            uint32_t cb = ((uint32_t)ctx->ls[0x1320] << 24) | ((uint32_t)ctx->ls[0x1321] << 16) |
                          ((uint32_t)ctx->ls[0x1322] << 8) | ctx->ls[0x1323];
            int mimg = (cb + 16 <= SPU_LS_SIZE) ? spu_overlay_match_sig(&ctx->ls[cb]) : 0;
            fprintf(stderr, "[spu-miss] pc=0x%05X lr=0x%05X img=%d ovl=%d owner=%d task=%d pol=%d "
                    "codeBase=0x%05X sig-img=%d lookup(sig-img)=%s slots:",
                    p, ctx->gpr[0]._u32[0] & SPU_LS_MASK, ctx->image_id, ctx->resident_ovl,
                    code_owner, ctx->resident_task, ctx->policy_mode, cb, mimg,
                    mimg ? (spu_lookup(p, mimg) ? "HIT" : "miss") : "-");
            for (unsigned s = 0; s < 4; ++s)
                if (ctx->resident_code[s].image_id)
                    fprintf(stderr, " [%d@0x%05X+0x%X]", ctx->resident_code[s].image_id,
                            ctx->resident_code[s].lsa, ctx->resident_code[s].size);
            fprintf(stderr, " lifted-in:");
            for (int im = 1; im < 256; im++) if (spu_lookup(p, im)) fprintf(stderr, " %d", im);
            /* The enclosing JobChain-format binary, if any: its 4-ila header
             * with `xor; br +8` at +0x10 (tools/lift_jobchain.py). */
            for (uint32_t a = p & ~15u, k = 0; k < 0x2000 && a >= 16; a -= 16, k += 16)
                if (ctx->ls[a+16] == 0x44 && ctx->ls[a+17] == 0x01 && ctx->ls[a+18] == 0x28 &&
                    ctx->ls[a+19] == 0x50 && ctx->ls[a+20] == 0x32 && ctx->ls[a+23] == 0x80) {
                    const uint8_t* h = ctx->ls + a;
                    fprintf(stderr, " jobhdr@0x%05X:%02X%02X%02X%02X%02X%02X%02X%02X", a,
                            h[0], h[1], h[2], h[3], h[4], h[5], h[6], h[7]);
                    break;
                }
            /* The enclosing "DA7ABA5E" code plugin, if any: 4 x ila, the magic,
             * code offset, size (tools/lift_jobchain.py find_plugins). With
             * SPU_MISS_DUMP_DIR the whole blob is saved, so plugins streamed
             * from game data (not the EBOOT) can be lifted too. */
            for (uint32_t a = p & ~15u, k = 0; k < 0x8000 && a >= 16; a -= 16, k += 16)
                if (ctx->ls[a] == 0xDA && ctx->ls[a+1] == 0x7A && ctx->ls[a+2] == 0xBA && ctx->ls[a+3] == 0x5E) {
                    const uint8_t* h = ctx->ls + a - 16;
                    uint32_t co = ((uint32_t)h[20] << 24) | ((uint32_t)h[21] << 16) | ((uint32_t)h[22] << 8) | h[23];
                    uint32_t sz = ((uint32_t)h[24] << 24) | ((uint32_t)h[25] << 16) | ((uint32_t)h[26] << 8) | h[27];
                    fprintf(stderr, " plughdr@0x%05X:%02X%02X%02X%02X%02X%02X%02X%02X code+0x%X size=0x%X (pc=+0x%X)",
                            a - 16, h[0], h[1], h[2], h[3], h[4], h[5], h[6], h[7], co, sz, p - (a - 16));
                    { const char* dd = getenv("SPU_MISS_DUMP_DIR");
                      if (dd && *dd && sz > 0 && sz <= 0x20000 && (a - 16) + sz <= SPU_LS_SIZE) {
                          char fn[512];
                          snprintf(fn, sizeof fn, "%s/plug_%02X%02X%02X%02X%02X%02X%02X%02X_%X.bin", dd,
                                   h[0], h[1], h[2], h[3], h[4], h[5], h[6], h[7], sz);
                          FILE* f = fopen(fn, "wb");
                          if (f) { fwrite(h, 1, sz, f); fclose(f); fprintf(stderr, " -> %s", fn); } } }
                    break;
                }
            fprintf(stderr, "%c", 10);
        } } }
    /* No lifted function at this PC: it may be RUNTIME-GENERATED code (the
     * WWS jobmanager writes a save/restore stub above its static
     * image and calls it). Interpret the live LS bytes; on success the next
     * branch re-enters lifted code via the trampoline. */
    if (spu_smc_microstep(ctx))
        return;
    /* Cap the unresolved-branch log PER IMAGE: a global cap let one noisy
     * image (the FMOD mixer's overlay calls) exhaust it and silently hide
     * every other image's misses -- LBP's loading jobs skipped their command
     * handlers for a whole session without a single log line. */
    { enum { BT0_MAX_IMG = 64, BT0_PER_IMG = 12 };
      static int _bt0[BT0_MAX_IMG];
      unsigned img = (ctx->image_id >= 0 && ctx->image_id < BT0_MAX_IMG)
                     ? (unsigned)ctx->image_id : 0;
      if (_bt0[img]++ < BT0_PER_IMG)
        fprintf(stderr, "[SPU] BRANCH-TO-0 unresolved pc=0x%05X image=%d lr=0x%05X\n",
                ctx->pc, ctx->image_id, ctx->gpr[0]._u32[0] & SPU_LS_MASK); }
    /* One-shot: the FMOD null-handler DSP node carries a PPU descriptor EA at
     * node+0x14 (observed 0x93C3C0). Dump it to identify which plugin/unit
     * type never got its SPU code streamed (env SPU_DSPDESC=<hex ea>). */
    { static int _d = -1; static uint32_t _ea = 0;
      if (_d < 0) { const char* e = getenv("SPU_DSPDESC");
        _ea = e ? (uint32_t)strtoul(e, 0, 16) : 0; _d = _ea ? 1 : 0; }
      if (_d == 1) { _d = 2;
        extern uint8_t* vm_base;
        fprintf(stderr, "[dspdesc] RAM[0x%08X]:", _ea);
        for (int k = 0; k < 0x60; k += 4)
            fprintf(stderr, " %02X%02X%02X%02X", vm_base[_ea+k], vm_base[_ea+k+1],
                    vm_base[_ea+k+2], vm_base[_ea+k+3]);
        fprintf(stderr, "\n"); fflush(stderr); } }
    /* SPU_MISS_DUMP_IMG=<n>: reserve the deep-dump budget for image n's misses
     * (the global 2-shot budget was always consumed by an earlier image's
     * misses, hiding the one under investigation). Unset = old behavior. */
    { static int s_img = -2; static uint32_t s_pcmin = 0;
      if (s_img == -2) { const char* e = getenv("SPU_MISS_DUMP_IMG"); s_img = e ? atoi(e) : -1;
        const char* p = getenv("SPU_MISS_DUMP_PCMIN"); s_pcmin = p ? (uint32_t)strtoul(p,0,0) : 0; }
      static int _n=0;
      uint32_t misspc = ctx->pc & SPU_LS_MASK;
      if ((s_img < 0 || ctx->image_id == s_img) && misspc >= s_pcmin && _n++ < 2) {
        fprintf(stderr, "[SPU] branch-to-0 lr=0x%05X r1=0x%05X\n",
                ctx->gpr[0]._u32[0] & SPU_LS_MASK, ctx->gpr[1]._u32[0] & SPU_LS_MASK);
#ifdef _WIN32
        void* frames[24]; unsigned short fn = RtlCaptureStackBackTrace(0, 24, frames, NULL);
        char* base = (char*)GetModuleHandleA(NULL);
        fprintf(stderr, "[SPU] host bt RVAs:");
        for (unsigned short i = 0; i < fn; i++)
            fprintf(stderr, " 0x%zX", (size_t)((char*)frames[i] - base));
        fprintf(stderr, "\n");
#endif
        /* State-diff oracle: dump full LS + all GPRs at the branch-to-0 so it can
         * be compared byte-for-byte against the RPCS3 savestate LS of the same
         * (cri_mpv) task. Path from YDKJ_SPU_LSDUMP, else ./recomp_spu_ls.bin. */
        const char* dp = getenv("YDKJ_SPU_LSDUMP");
        if (!dp || !*dp) dp = "recomp_spu_ls.bin";
        FILE* lf = fopen(dp, "wb");
        if (lf) { fwrite(ctx->ls, 1, SPU_LS_SIZE, lf); fclose(lf);
                  fprintf(stderr, "[SPU] dumped 256KB LS -> %s\n", dp); }
        fprintf(stderr, "[SPU] image_id=%d  GPR dump (r0..r127, hi64:lo64 of each quadword, preferred slot = _u32[0]):\n", ctx->image_id);
        for (int g = 0; g < 128; g++) {
            fprintf(stderr, " r%-3d=%08X %08X %08X %08X", g,
                    ctx->gpr[g]._u32[0], ctx->gpr[g]._u32[1],
                    ctx->gpr[g]._u32[2], ctx->gpr[g]._u32[3]);
            if ((g & 1) == 1) fprintf(stderr, "\n");
        }
        fprintf(stderr, "\n");
        /* echo the dispatch chain values the way func_00026DE0 computes them */
        { uint32_t bec0 = ctx->ls[0xBEC0]<<24 | ctx->ls[0xBEC1]<<16 | ctx->ls[0xBEC2]<<8 | ctx->ls[0xBEC3];
          fprintf(stderr, "[SPU] LS[0xBEC0].w0=0x%08X  LS[0x2d4e0:16]=%02X%02X%02X%02X %02X%02X%02X%02X %02X%02X%02X%02X %02X%02X%02X%02X\n",
            bec0,
            ctx->ls[0x2d4e0],ctx->ls[0x2d4e1],ctx->ls[0x2d4e2],ctx->ls[0x2d4e3],
            ctx->ls[0x2d4e4],ctx->ls[0x2d4e5],ctx->ls[0x2d4e6],ctx->ls[0x2d4e7],
            ctx->ls[0x2d4e8],ctx->ls[0x2d4e9],ctx->ls[0x2d4ea],ctx->ls[0x2d4eb],
            ctx->ls[0x2d4ec],ctx->ls[0x2d4ed],ctx->ls[0x2d4ee],ctx->ls[0x2d4ef]); }
    } }
    ctx->status = SPU_STATUS_STOPPED_BY_HALT;
}

/* ===========================================================================
 * Execution trace (for §3 validation: diff vs RPCS3 SPU interpreter)
 *
 * When the lifter is invoked with --trace, every emitted instruction is
 * surrounded by spu_trace_pc(ctx, PC) before execution and spu_trace_rt(
 * ctx, RT) after, for instructions whose destination is the rt slot. The
 * output is one line per event:
 *
 *     <PC-5hex>                          - PC about to execute
 *       r<rt> <hi-64hex> <lo-64hex>      - register written, post-state
 *
 * Direct to stderr by default; call spu_trace_init(path) once at startup
 * to redirect to a file. The format is intentionally minimal and stable
 * so a small converter can line it up against an RPCS3.log SPU trace.
 * ===========================================================================*/
static FILE* s_trace_fp = NULL;

void spu_trace_init(const char* path)
{
    if (!path || !*path) { s_trace_fp = stderr; return; }
    s_trace_fp = fopen(path, "w");
    if (!s_trace_fp) s_trace_fp = stderr;
}

/* Bounded by design: a --trace lift emits one call PER INSTRUCTION, so an image
 * that spins (a persistent SPURS policy module polling its job queue never
 * returns) would otherwise write stderr until the disk fills. The cap keeps the
 * useful part -- the entry path plus enough revolutions to show what the loop
 * tests -- and the tail IS the loop. SPU_TRACE_MAX=0 restores unbounded.
 * SPU_TRACE_FILE redirects off stderr so the trace does not interleave with the
 * boot log. */
/* Trace output is OPT-IN at runtime: a --trace lift bakes the calls into the
 * generated C forever, so a trace-lifted image shipped in a title build (LBP's
 * job kernel, kept from the WWS verification) would otherwise spew the
 * per-instruction log into every boot. Enable with SPU_TRACE=1 (stderr) or
 * SPU_TRACE_FILE=<path>. */
static long long s_trace_left = -1;     /* -1 uninit, -2 unbounded, 0 off */
/* Set when spu_trace_pc suppressed its line (gates below): the paired
 * spu_trace_rt call for the same instruction must also stay silent. */
static SPU_THREAD_LOCAL int s_trace_suppress;

void spu_trace_pc(spu_context* ctx, uint32_t pc)
{
    (void)ctx;
    /* SPU_TRACE_AT_WALL=1: hold the trace until the PPU's job-barrier probe
     * arms g_barrier_sync_watch, so the budget covers the post-ticket claim/
     * stage pass instead of boot-time idle polling. */
    { static int s_aw = -1;
      if (s_aw < 0) s_aw = getenv("SPU_TRACE_AT_WALL") ? 1 : 0;
      if (s_aw) { extern uint32_t g_barrier_sync_watch;
                  if (!g_barrier_sync_watch) { s_trace_suppress = 1; return; } } }
    /* SPU_TRACE_FLOWCTX=1: trace ONLY the run the SPURS_PM_FLOW tracer armed
     * (the stalled queue's spu0 dispatch) -- post-wall idle dispatches of the
     * other 13 jobmanager wids otherwise exhaust the budget in under a second. */
    { static int s_fc = -1;
      if (s_fc < 0) s_fc = getenv("SPU_TRACE_FLOWCTX") ? 1 : 0;
      if (s_fc) { extern void* volatile g_pm_flow_ctx;
                  if (g_pm_flow_ctx != (void*)ctx) { s_trace_suppress = 1; return; } } }
    /* SPU_TRACE_IMG=<n>: trace only contexts running image n (e.g. 1 = the
     * WWS job binary, to catch the crt corrupting the job's r3/r4 args). */
    { static int64_t s_ti = -2;
      if (s_ti == -2) { const char* e = getenv("SPU_TRACE_IMG");
                        s_ti = e ? atoll(e) : -1; }
      if (s_ti >= 0 && ctx->image_id != (int)s_ti) { s_trace_suppress = 1; return; } }
    s_trace_suppress = 0;
    if (s_trace_left < 0) {
        if (s_trace_left == -1) {
            const char* p = getenv("SPU_TRACE_FILE");
            if ((!p || !*p) && !getenv("SPU_TRACE")) { s_trace_left = 0; return; }
            if (p && *p && !s_trace_fp) spu_trace_init(p);
            const char* m = getenv("SPU_TRACE_MAX");
            s_trace_left = (m && *m) ? atoll(m) : 200000;
            if (s_trace_left == 0) s_trace_left = -2;   /* -2 = unbounded */
        }
    }
    if (!s_trace_fp) s_trace_fp = stderr;
    if (s_trace_left == 0) return;
    if (s_trace_left > 0 && --s_trace_left == 0) {
        fprintf(s_trace_fp, "-- SPU_TRACE_MAX reached; trace stopped --\n");
        fflush(s_trace_fp);
        return;
    }
    fprintf(s_trace_fp, "%05X\n", pc & SPU_LS_MASK);
}

void spu_trace_rt(spu_context* ctx, uint32_t rt)
{
    if (s_trace_suppress) return;          /* paired _pc line was gated out */
    if (s_trace_left == 0) return;         /* tracing off/stopped (see _pc) */
    if (!s_trace_fp) s_trace_fp = stderr;
    u128 v = ctx->gpr[rt & 0x7F];
    fprintf(s_trace_fp, "  r%-3u %016llX %016llX\n",
            (unsigned)(rt & 0x7F),
            (unsigned long long)v._u64[0],
            (unsigned long long)v._u64[1]);
}

/* ===========================================================================
 * Save state: SPUC, the SPU contexts -- this file's part (runtime/savestate/
 * ss_state.h; engine design 5.2 / 6.2)
 *
 * The section itself -- its ops, every record it writes and reads -- is in
 * lv2_register.c beside SPUG, whose thread table owns the contexts (the way
 * cellSysmodule.c holds GCM_ and AUDI for their files). This file only
 * describes its part: the context field by field (spu_context_ss.inc, which
 * also says what is left out and what a load rebuilds instead), and what it
 * keeps for a context beside spu_context -- the decrementer's clock, the MFC
 * engine, the lifted-image tables a context's image ids index -- as plain
 * functions, with no call into the save-state engine: the SPU host tests
 * that compile this file in (test_spu_mfc_slots.c, test_spu_lockline_peer.c)
 * link without it.
 *
 * A capture reads with every SPU host thread parked -- at a drain hop or an
 * audited host wait, outside the lock-line lock and every channel lock -- so
 * nothing on that side takes a lock or allocates. A load writes with every
 * SPU host thread gone (discarded), before RECREATE starts the image's.
 * ===========================================================================*/
static const ss_field k_spuc_ctx_fields[] = {
#define SS_CTX(m)      SS_MEMBER(spu_context, m),
#define SS_CTX_NR(m)   SS_MEMBER_F(spu_context, m, SS_FF_NO_RESTORE),
#define SS_CTX_HOST(m) SS_MEMBER_F(spu_context, m, SS_FF_NO_RESTORE | SS_FF_HOST),
#include "spu_context_ss.inc"
#undef SS_CTX
#undef SS_CTX_NR
#undef SS_CTX_HOST
};
const ss_list spu_channels_ss_contexts_list = SS_LIST("contexts", k_spuc_ctx_fields);

/* The engine mfc_for would hand ctx, without claiming one: its own slot's;
 * the overflow engine when no slot is free and that exists; else NULL, a
 * fresh engine (every tag complete) on its next DMA. */
static const mfc_engine* spuc_mfc_peek(const spu_context* ctx, int* slot)
{
    int any_free = 0;
    for (int i = 0; i < SPU_MAX_CONTEXTS; i++) {
        if (s_mfc_owner[i] == ctx) { *slot = i; return &s_mfc_slots[i].mfc; }
        if (!s_mfc_owner[i]) any_free = 1;
    }
    if (!any_free && s_mfc_fallback_init) { *slot = -2; return &s_mfc_fallback; }
    *slot = -1;
    return NULL;
}

/* This file's modes that keep SPU state outside the contexts (SPUC's strict
 * check, and a load's check_image: a session in one of them has state a load
 * would not replace): a debug mode that runs SPU code off the drain loop
 * (SPU_LOCKSTEP's token ring, an SPU_JOB_VERIFY clone in flight) and a raw
 * SPU (its local store is the guest window and its host thread no lv2 SPU
 * thread's). 0, or an ss_reason with the blocker in why. */
int spu_channels_ss_check(char* why, size_t n)
{
    if (g_yz_lockstep_on == 1) { snprintf(why, n, "SPU_LOCKSTEP is on"); return SS_REASON_DEBUG_SWITCH; }
    if (g_spu_sbx_live) { snprintf(why, n, "an SPU_JOB_VERIFY run in flight"); return SS_REASON_DEBUG_SWITCH; }
    if (g_spu_force_ch_block) { snprintf(why, n, "a raw SPU"); return SS_REASON_SPU_EXTRA; }
    return 0;
}

/* One lv2 context's strict eligibility: not inside an interrupt handler (its
 * saved register file and handler frame are mid-flight), not on a guest
 * local-store window, no MFC command queued. */
int spu_channels_ss_check_ctx(const spu_context* c, uint32_t tid, char* why, size_t n)
{
    if (c->irq_saved) {
        snprintf(why, n, "SPU 0x%X inside an interrupt handler (pc 0x%05X, returns to 0x%05X)", tid,
                 (unsigned)(c->pc & SPU_LS_MASK), (unsigned)(c->irq_resume_pc & SPU_LS_MASK));
        return SS_REASON_SPU_BUSY;
    }
    if (c->ls != c->ls_store) {
        snprintf(why, n, "SPU 0x%X runs on a guest local-store window", tid);
        return SS_REASON_SPU_EXTRA;
    }
    int slot;
    const mfc_engine* e = spuc_mfc_peek(c, &slot);
    if (e && e->queue_count) {
        snprintf(why, n, "SPU 0x%X: %u MFC commands queued", tid, e->queue_count);
        return SS_REASON_SPU_BUSY;
    }
    return 0;
}

/* The capture's one instant (ss_capture_info's guest QPC, TIME's host.qpc)
 * on the decrementers' clock; 0: now. Every decrementer is read at it, not
 * at SPUC's turn: MAPS and GMEM run in between (~20 ms, more for a larger
 * image), and a load re-bases the guest clock and these together, so a later
 * instant would put every SPU clock that far ahead of the PPU timebase. */
uint64_t spu_channels_ss_now(uint64_t qpc, uint64_t qpc_freq)
{
#ifdef _WIN32
    if (qpc && qpc_freq) return spu_qpc_ns(qpc, qpc_freq);
#else
    (void)qpc; (void)qpc_freq;
#endif
    return spu_host_ns();
}

/* The decrementer as SPU_RdDec reads it at `now`; *armed: dec_base_ns is set
 * (a WrDec or a read), else it reads `decrementer` as written. */
uint32_t spu_channels_ss_dec(const spu_context* c, uint64_t now, uint32_t* armed)
{
    *armed = c->dec_base_ns != 0;
    return *armed ? c->decrementer - spu_dec_ticks(c->dec_base_ns, now) : c->decrementer;
}

/* ctx's MFC engine as mfc_for would hand it, without claiming one: returns
 * its slot (-1 none yet: a fresh engine on its next DMA; -2 the shared
 * overflow engine), with its completed tag groups (~0 for a fresh one) and
 * its queued commands (DMA completes synchronously: 0 at a stop). */
int spu_channels_ss_mfc(const spu_context* c, uint32_t* tags, uint32_t* queued)
{
    int slot;
    const mfc_engine* e = spuc_mfc_peek(c, &slot);
    *tags = e ? e->tag_completed : 0xFFFFFFFFu;
    *queued = e ? e->queue_count : 0u;
    return slot;
}

/* A fingerprint of the tables a context's image ids index (image_id,
 * resident_ovl / _code / _task, module_img_a00): every lifted function's LS
 * address and image in registration order, every overlay source's EA and
 * image. Static constructors hand the ids out in that order, so two builds
 * -- or two runs of one -- agree on what an id names iff they agree on this
 * (FNV-1a over the values; the registry is complete before any SPU thread
 * runs, so it is read without a lock). */
uint64_t spu_channels_ss_image_table(void)
{
    uint64_t h = 0xCBF29CE484222325ull;
#define SPUC_MIX(v) (h = (h ^ (uint64_t)(uint32_t)(v)) * 0x100000001B3ull)
    SPUC_MIX(s_registry_count);
    for (uint32_t i = 0; i < s_registry_count; i++) {
        SPUC_MIX(s_registry[i].addr);
        SPUC_MIX(s_registry[i].image_id);
    }
    SPUC_MIX(s_ovl_src_count);
    for (int i = 0; i < s_ovl_src_count; i++) {
        SPUC_MIX(s_ovl_src[i].src_ea);
        SPUC_MIX(s_ovl_src[i].image_id);
    }
#undef SPUC_MIX
    return h;
}

/* A load (SPUC's restore; every SPU host thread gone): the decrementer reads
 * `value` and counts down from here (armed), or holds it as written. The
 * guest clock is frozen at the snapshot's instant until the release, so the
 * count goes on from exactly where the snapshot's was. */
void spu_channels_ss_set_dec(spu_context* c, uint32_t value, int armed)
{
    c->decrementer = value;
    c->dec_base_ns = 0;
    if (armed) {
        const uint64_t now = spu_host_ns();
        c->dec_base_ns = now ? now : 1;   /* (0 reads as never armed) */
    }
}

/* A load: ctx's MFC engine, claimed as its first DMA would claim one (a free
 * slot, else the overflow engine), with the image's completed tag groups --
 * a list parked at a stall-and-notify element keeps its tag incomplete until
 * its MFC_WrListStallAck. Nothing is queued: a save refuses queued commands. */
void spu_channels_ss_set_mfc(spu_context* c, uint32_t tags)
{
    mfc_engine* e = mfc_for(c);
    e->tag_completed = tags;
    e->queue_count = 0;
}

/* A load's TEARDOWN, after lv2_register.c has freed every context: no engine
 * has an owner and the overflow engine is gone, as at boot (a claim
 * initialises the engine it hands out). Every SPU host thread is gone, so
 * nothing holds the claim lock. */
void spu_channels_ss_teardown(void)
{
    AcquireSRWLockExclusive(&s_mfc_claim_lock);
    for (int i = 0; i < SPU_MAX_CONTEXTS; i++) s_mfc_owner[i] = NULL;
    s_mfc_fallback_init = 0;
    ReleaseSRWLockExclusive(&s_mfc_claim_lock);
}

/* RECREATE, just before a restored context's thread resumes: its lock-line
 * reservation is dropped the way a write to the line by another agent drops
 * one (spu_coh_notify_write: resv_valid 0, SPU_EVENT_LR raised). The notify
 * registry that delivers such a write is not in the image, and losing a
 * reservation is always legal: a SPURS kernel parked on its Lr wait (LS
 * 0x1178) wakes, takes the line again and waits again. Lr is raised whatever
 * event_mask says, as the notify raises it: a reservation lost with no event
 * would leave an Lr wait the SPU arms later with nothing to end it. Done here
 * and not in the restore, so the fidelity check right after the restore
 * compares the context exactly as captured. */
void spu_channels_ss_resume(spu_context* c)
{
    if (!c->resv_valid) return;
    c->resv_valid = 0;
    c->event_status |= SPU_EVENT_LR;
}

#ifdef __cplusplus
}
#endif