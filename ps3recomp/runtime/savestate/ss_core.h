/*
 * ps3recomp - save-state core: safepoints, stop-the-world, and the M2 census.
 *
 * True save states snapshot the guest in GUEST terms at a moment when every
 * guest thread is parked at a call boundary (see the save-state plan, M0-M7).
 * This is the part every later milestone stands on: where threads may park,
 * the park/release protocol, and the coordinator that drives a stop from the
 * frame clock. A stop runs on REQUEST (M4a): a CENSUS (milestone M2: stop the
 * world, record where everything parked and how long it took, write every PPU
 * thread's guest back chain, release), or a SAVE / LOAD / HOLD / SELFTEST,
 * whose stop is then checked for ELIGIBILITY (see "requests" below). A SAVE
 * that is eligible is CAPTURED into an image in RAM (M4b: ss_state.h, every
 * section's capture() with the world still stopped); nothing is restored yet
 * (M4c) and nothing reaches a slot file (M5).
 *
 * ALWAYS ON (M4a). Save states are armed at startup: every thread root keeps
 * its record, the wrapped host waits run in SS_SLICE_MS slices so a blocked
 * thread notices a stop, and there is no periodic stop -- the coordinator
 * only serves requests. Armed and idle, every hook is still one load of a
 * zero global; the slicing is the whole cost.
 *
 * SWITCHES
 *   SAVESTATES=0           the kill switch: nothing armed, no slicing, no
 *                          thread roots recorded, every request refused
 *                          (SS_R_OFF) -- every hook is one load of a zero
 *                          global and every wrapped wait the plain call it
 *                          wraps, exactly the code before M4a
 *   SS_CENSUS=<sec>        a census request every <sec> seconds (e.g. 5)
 *   SS_CENSUS_START=<sec>  no census before this many seconds after start (0)
 *   SS_SAVE_AT=<s>[,<s>..] a SAVE request at each of these process times
 *                          (seconds after start; the scripted test of the
 *                          strict check and the capture): one "[ss]
 *                          SS_SAVE_AT" line each
 *   SS_DUMP=<s>[,<s>..]    the same, and each captured image is also written
 *                          raw to <SS_DIR or .\savestates>\dump-<n>.p3ssraw
 *                          (after the release; tools/ss_inspect.py reads it)
 *                          with its size, the committed and non-zero guest
 *                          memory and an XPRESS_HUFF estimate of the slot file
 *                          logged: one "[ss] SS_DUMP" line each
 *   SS_SPU_AUDITED=<img>:<where>:<pc>[,...]  replaces the table of SPU host
 *                          waits a strict save accepts (the title's, from
 *                          ss_set_spu_audited; where = ch-wait|wait-signal|
 *                          stop-receive; "none" = drain hops only)
 *   SS_TIER1_MS=<ms>       phase 1 (blocking waits only) length (150)
 *   SS_TIMEOUT_MS=<ms>     give up on a stop after this long (500), release,
 *                          retry (a census at the next flip, SS_RETRIES
 *                          times, 1; any other request after SS_RETRY_GAP)
 *   SS_RETRY_GAP=<n>       a request that is not a census starts its next
 *                          stop no sooner than <n> times the last stop's
 *                          length after it (4): a refused request keeps the
 *                          game stopped at most 1/(n+1) of its retry window
 *   SS_SPU_TIMEOUT_MS=<ms> how long the SPUs get to park (200)
 *   SS_CAPTURE_GRACE_MS=<ms>  how much longer the stop's watchdog waits while
 *                          a SAVE's GPU flush and capture run (20000; a GPU
 *                          fence wait alone may take 3 x 2 s before it
 *                          gives up)
 *   SS_SLICE_MS=<ms>       longest single host wait while armed (10), so a
 *                          blocked thread notices a stop
 *   SS_SPU=0               leave the SPUs running (PPU + walker census only)
 *   SS_SPU_EXPECT=<n>      SPU host threads the title should have (7: M0 check)
 *   SS_BRIDGE_PARK=0       refuse parks inside a libsre bridge call (default:
 *                          allow, and record the bridge)
 *   SS_CHAINS=<file>       chain output (ss_chains.txt; "-" = none)
 *   SS_VERBOSE=1           one line per parked thread in the log too
 *   SS_SELFTEST_EVERY=<s>  (M4c) a SELFTEST every <s> seconds: capture state
 *                          A and load it again in the same stop (a round
 *                          trip); one "[ss] load request #N" line each
 *   SS_SELFTEST_AB=<s>     (M4c) capture A (a held SAVE), play <s> seconds,
 *                          load A; then play <s> seconds and again
 *   SS_SELFTEST_START=<s>  no selftest before this many seconds (30)
 *   SS_VERIFY=0|1          the fidelity check after a load's restore
 *                          (capture again, compare with the image section by
 *                          section): default on for selftests, off for other
 *                          loads; 1 = always, 0 = never
 *   SS_DISCARD_MS=<ms>     how long a load waits for discarded threads (2000)
 *   SS_FATAL_BOX=0         no message box when a load fails past its point
 *                          of no return (scripted runs: the log and exit 3)
 *
 * P0 -- PER-THREAD SELF-RESUME (independent of the requests, off unless set;
 * see the P0 section at the end of this header):
 *   SS_SELFRESUME=<ms>         every <ms> ms ask each selected guest thread
 *                              to resume itself at its next eligible S1/S2
 *   SS_SELFRESUME_TID=<n>[,<m>...]  only these guest thread ids (default all)
 *   SS_SELFRESUME_START=<s>    no request in the first <s> seconds (0)
 *   SS_SELFRESUME_LOG=<n>      a "[ss] tid=N resumed ..." line for each of a
 *                              thread's first <n> resumes, then every 100th
 *                              (default 1000000; 0 = summaries only)
 *
 * SAFEPOINTS (PPU)
 *   S1  lv2_syscall entry, before anything else in it      SS_AT_SC  (r11)
 *   S2  ps3_hle_call entry, before anything else in it     SS_AT_HLE (nid)
 *   S3  inside the blocking kernel waits (ss_wait_handle,
 *       ss_sleep_cv_cs, ss_ppu_sleep_us, SS_WAIT_POINT)    SS_IN_WAIT (kind)
 * Two tiers: g_ss_req == 1 parks only at S3 (where threads idle every frame);
 * after SS_TIER1_MS it becomes 2 and any S1/S2 parks too. A park is refused
 * inside a guest callback (ppu_guest_call), with a trampoline pending, and --
 * with SS_BRIDGE_PARK=0 -- inside a libsre bridge. A park is non-destructive:
 * releasing it just lets the call (or the wait) go on.
 *
 * SPU: a snap tick at every drain-loop hop (spu_drain.c), with the region
 * back-edges forced through the drain loop (g_spu_no_goto) and the inline
 * computed-branch hop off while a park is pending; hold points in the host
 * waits an SPU blocks in (channel waits, taskset WAIT_SIGNAL, stop 0x110).
 *
 * ORDER OF A STOP (ss_frame_tick on the frame-clock thread, right after a flip)
 *   1 the cellAudio mixer parks between blocks (its notify queue would fill)
 *   2 PPU threads park, tier 1 then tier 2; SPUs, the RSX walker and vblank
 *     keep running so a PPU spin that waits on them can finish
 *   3 the walker drains to get == put (or to its park / acquire)
 *   4 SPUs park
 *   5 capture (the census) or the eligibility check (the other purposes);
 *     an eligible SAVE then flushes the renderer and waits for the GPU
 *     (ss_host_ops.gpu_idle), runs every section's check() and captures
 *     every section into the staging buffer (ss_state_capture)
 *   6 release SPU, walker timers, PPU, mixer; a SAVE's image is sealed (its
 *     CRCs) and, for SS_DUMP, written out -- the game running again
 */
#ifndef PS3RECOMP_SS_CORE_H
#define PS3RECOMP_SS_CORE_H

#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

struct ppu_context;

/* ---- gates read inline at the hook sites ------------------------------- */
extern volatile int  g_ss_armed;    /* armed: always, unless SAVESTATES=0 (fixed at startup) */
extern volatile long g_ss_req;      /* PPU stop: 0 none, 1 tier 1 (S3), 2 tier 2 (any) */
extern volatile long g_ss_spu_req;  /* SPU park pending */
extern volatile long g_ss_mix_req;  /* audio mixer park pending */
extern volatile int       g_ss_sr_on;    /* SS_SELFRESUME is set (fixed at startup) */
extern volatile long long g_ss_sr_mask;  /* P0: bit tid-1 = that thread is asked to self-resume */

#if defined(__GNUC__) || defined(__clang__)
#  define SS_UNLIKELY(x) __builtin_expect(!!(x), 0)
#else
#  define SS_UNLIKELY(x) (x)
#endif

/* Where a PPU thread parked. */
enum { SS_AT_NONE = 0, SS_AT_SC = 1, SS_AT_HLE = 2, SS_IN_WAIT = 3 };

/* S3 wait kinds. "sc" = the wait is inside an lv2 syscall (its continuation is
 * ctx->sc_ra), otherwise inside an HLE import (continuation ctx->lr). */
enum ss_wait_kind {
    SS_W_NONE = 0,
    SS_W_SEM,          /* sc  sys_semaphore_wait                     */
    SS_W_EQUEUE,       /* sc  sys_event_queue_receive                */
    SS_W_EFLAG,        /* sc  sys_event_flag_wait                    */
    SS_W_JOIN,         /* sc  sys_ppu_thread_join                    */
    SS_W_USLEEP,       /* sc  sys_timer_usleep                       */
    SS_W_SLEEP,        /* sc  sys_timer_sleep                        */
    SS_W_SPU_JOIN,     /* sc  sys_spu_thread_group_join              */
    SS_W_MUTEX,        /* sc  sys_mutex_lock                         */
    SS_W_COND,         /* sc  sys_cond_wait                          */
    SS_W_LWMUTEX,      /* hle sys_lwmutex_lock                       */
    SS_W_LWCOND,       /* hle sys_lwcond_wait, waiting for a signal  */
    SS_W_LWCOND_REACQ, /* hle sys_lwcond_wait, re-taking its mutex   */
    SS_W_SPINLOCK,     /* hle sys_spinlock_lock                      */
    SS_W_NET,          /* hle select / poll (offline sleeps)         */
    SS_W__COUNT
};
const char* ss_wait_name(int kind);
int         ss_wait_is_syscall(int kind);

/* ---- setup -------------------------------------------------------------- */
#define SS_SAVE_AT_MAX 64           /* SS_SAVE_AT / SS_DUMP times (a soak: one every 10 s for 10 min) */
typedef struct ss_config {
    int      on;                /* armed with no periodic stop (always-on mode); ss_init
                                 * sets it unless SAVESTATES=0, ss_default_config does not */
    double   period_s;          /* SS_CENSUS: a census request every period_s; 0 = none */
    double   start_s;           /* SS_CENSUS_START */
    double   save_at[SS_SAVE_AT_MAX];   /* SS_SAVE_AT: process times of the SAVE requests */
    int      n_save_at;
    char     spu_audited[256];  /* SS_SPU_AUDITED; "" = the title's table (ss_set_spu_audited) */
    unsigned tier1_ms;          /* SS_TIER1_MS */
    unsigned timeout_ms;        /* SS_TIMEOUT_MS */
    unsigned spu_timeout_ms;    /* SS_SPU_TIMEOUT_MS */
    unsigned mixer_timeout_ms;  /* how long the mixer gets (100) */
    unsigned slice_ms;          /* SS_SLICE_MS */
    unsigned walker_ms;         /* walker drain budget (50) */
    unsigned noflip_ms;         /* start without a flip after this (250) */
    int      retries;           /* SS_RETRIES */
    unsigned retry_gap;         /* SS_RETRY_GAP */
    int      bridge_park;       /* SS_BRIDGE_PARK */
    int      spu;               /* SS_SPU */
    int      spu_expect;        /* SS_SPU_EXPECT */
    int      verbose;           /* SS_VERBOSE */
    char     chains_path[260];  /* SS_CHAINS; "" = none */
    double   dump_at[SS_SAVE_AT_MAX];   /* SS_DUMP: SAVE requests that also write the raw image */
    int      n_dump_at;
    unsigned capture_grace_ms;  /* SS_CAPTURE_GRACE_MS (appended) */
    /* (appended, M4c) */
    double   selftest_every_s;  /* SS_SELFTEST_EVERY: a round trip every this many seconds; 0 none */
    double   selftest_ab_s;     /* SS_SELFTEST_AB: capture A, play this long, load A; 0 none */
    double   selftest_start_s;  /* SS_SELFTEST_START */
    int      verify;            /* SS_VERIFY: -1 default (selftests on), 0 never, 1 always */
    unsigned discard_ms;        /* SS_DISCARD_MS */
    int      fatal_box;         /* SS_FATAL_BOX */
} ss_config;
void ss_default_config(ss_config* c);
/* The switches above into *c (ss_default_config first). Returns 0 when
 * SAVESTATES=0 turns everything off (*c is then the unarmed default). */
int  ss_config_from_env(ss_config* c);
void ss_init(void);                      /* reads the environment, then ss_enable; idempotent */
/* Arms when c->on, or when c->period_s > 0, c->n_save_at > 0 or
 * c->n_dump_at > 0 (a request source implies arming); otherwise disarms,
 * refusing (SS_REASON_OFF) a request still waiting. Tests and ss_init. */
void ss_configure(const ss_config* c);
/* Always-on arming without a census period: g_ss_armed = 1, roots record,
 * host waits sliced, no periodic stop (the current configuration, or the
 * default one if none was set); the capture's staging buffer is reserved
 * (ss_state_enable). Returns 1. */
int  ss_enable(void);

/* What the frame clock provides (main.cpp). Any member may be NULL. */
typedef struct ss_walker_info {
    uint32_t get, put;          /* FIFO IO offsets */
    uint32_t park_off;          /* self-jump the walker stands on (~0: none) */
    uint32_t acq_pos;           /* SEMAPHORE_ACQUIRE it waits at (~0: none) */
    uint32_t ref_q;             /* fences queued, not yet published */
    uint32_t pending;           /* vblank/flip bits not yet delivered */
    uint32_t flip_status, vblank, wake_kind, pumping;
} ss_walker_info;
typedef struct ss_host_ops {
    int  (*walker_pass)(void);                     /* one FIFO pass (+ present a pending flip) */
    void (*walker_info)(ss_walker_info* w);
    void (*walker_rebase)(unsigned long long ms);  /* the walker was stopped this long */
    void (*wake_coordinator)(void);                /* end the frame clock's idle wait */
    /* A SAVE, everything parked and the walker drained, before its capture:
     * execute what the renderer has recorded (no present), deliver the
     * pending reports and wait for the GPU, so every result the guest can
     * observe is in guest memory. Returns 1 if it did, 0 with nothing to
     * do (no device), < 0 if the GPU did not go idle (its fence wait gave
     * up): work could still land in guest memory, so that stop is refused
     * (SS_REASON_GPU) and retried. (Appended.) */
    int  (*gpu_idle)(void);
    /* (appended, M4c) A LOAD's release: the frame clock goes on from the
     * restored guest flip count (s_last_flip = flip_count, next tick now). */
    void (*resync_clock)(unsigned flip_count);
    /* (appended, M4c) 1 while the window runs a modal loop (a drag, a menu):
     * a LOAD / SELFTEST waits until it is over (no D3D12 teardown inside
     * DispatchMessage; critique #4). */
    int  (*in_modal)(void);
    /* (appended, M4c) The guest flip count now (after a restore: the
     * snapshot's), for resync_clock. NULL: the count ss_frame_tick saw. */
    unsigned (*flip_count)(void);
    /* (appended, M4c) A LOAD's teardown, every guest thread gone and the GPU
     * idle: drop the renderer's caches derived from guest memory
     * (rsx_d3d12_backend_ss_reset). Run after every section's teardown. */
    void (*gpu_reset)(void);
} ss_host_ops;
void ss_set_host_ops(const ss_host_ops* ops);

/* What the PPU scaffold provides (ppu_loader.cpp). Any member may be NULL. */
typedef struct ss_ppu_ops {
    uint32_t (*func_start)(uint32_t guest_addr);   /* lifted function holding it, 0: none */
    int      (*is_code)(uint32_t guest_addr);      /* inside a lifted function */
    uint32_t (*host_fn_guest)(void* host_fn);      /* host function start -> guest fn, 0: not lifted */
    void     (*icall_state)(int* depth, int* vcall_sp);   /* calling thread's indirect-call depth */
    int      (*tramp_pending)(void);               /* calling thread has a trampoline pending */
    const uint32_t*    sc_inflight;                /* g_sc_inflight[tid] */
    const char* const* hle_inflight;               /* g_hle_inflight[tid] */
    int      inflight_n;
    unsigned long main_host_tid;                   /* host thread running guest tid 1 */
    /* (appended, M4c) the NID the calling thread's innermost ps3_hle_call
     * entered with (S2's thread-local): an HLE wait's default nid_or_sc */
    uint32_t (*hle_nid)(void);
} ss_ppu_ops;
void ss_set_ppu_ops(const ss_ppu_ops* ops);

/* ---- PPU safepoints ----------------------------------------------------- */
/* S1/S2 slow path (call through SS_SAFEPOINT): a census park (g_ss_req), and
 * then a P0 self-resume (g_ss_sr_mask) -- which does not return when it
 * resumes: it longjmps to the thread's root. */
void ss_ppu_safepoint(struct ppu_context* ctx, int at, uint32_t num, int tramp);
#define SS_SAFEPOINT(ctx, at, num, tramp) do {                                   \
        if (SS_UNLIKELY(g_ss_req != 0 || g_ss_sr_mask != 0))                     \
            ss_ppu_safepoint((ctx), (at), (num), (tramp));                        \
    } while (0)

/* S3: park point inside a blocking wait. Call it with no host lock held and
 * with the wait's own accounting undone; when it returns the caller simply
 * carries on waiting (re-checking its predicate). Returns microseconds parked.
 * A LOAD may DISCARD the parked thread instead: it never returns then (a
 * longjmp to the thread's root; see "the load" below) -- so nothing the
 * caller's frames hold may need undoing but what C++ destructors undo. */
uint64_t ss_ppu_wait_point(struct ppu_context* ctx, int kind, uint32_t obj);
#define SS_WAIT_POINT(ctx, kind, obj) \
    (SS_UNLIKELY(g_ss_req != 0) ? ss_ppu_wait_point((ctx), (kind), (obj)) : (uint64_t)0)

/* ---- S3 payloads and resumers (M4c; engine design 4.4) ------------------ */
/* What a resumed wait needs beyond the parked context, passed by every S3
 * site with its park point (the _ex variants; the plain ones pass none):
 *   nid_or_sc     the call to re-issue: 0 = the default, filled in at the
 *                 park -- r11 for a syscall wait, the NID ps3_hle_call
 *                 entered with (S2's thread-local, ss_ppu_ops.hle_nid) for an
 *                 HLE one
 *   a, b, c       kind-specific, below
 *   deadline_ns   a sleep's end on the guest clock (ss_guest_ns), 0 = none
 * Kind           rule              payload
 *   SEM EQUEUE EFLAG JOIN SPU_JOIN MUTEX
 *                  re-issue          -- (sc)
 *   LWMUTEX SPINLOCK NET
 *                  re-issue          -- (nid)
 *   USLEEP SLEEP   the rest          deadline_ns
 *   LWCOND         the rest          a = lwmutex EA, b = recursion to put back,
 *                                    c = the wait's timeout (ms, as passed)
 *   LWCOND_REACQ   the rest          a = lwmutex EA, b = recursion, c = the
 *                                    return code it writes (ETIMEDOUT after a
 *                                    timed-out wait)
 *   COND           the rest          a = sys_mutex id, b = lock depth
 * RE-ISSUE: the call again from its entry -- lv2_syscall (r11 intact) or
 * ps3_hle_call(nid) -- then the continuations from sc_ra / lr. Valid because
 * every such site writes no argument register before its park point (each
 * site carries an audit comment saying so). THE REST: a resumer the owner
 * registers (ss_set_wait_resumer) does what the call had left to do from
 * the park point -- it may block again, through the same parkable waits --
 * and leaves r3 (and any other result register) as the call would; then
 * the continuations run as for a re-issue. */
typedef struct ss_wait_rec {
    uint32_t nid_or_sc;
    uint32_t a, b, c;
    uint64_t deadline_ns;
} ss_wait_rec;
uint64_t ss_ppu_wait_point_ex(struct ppu_context* ctx, int kind, uint32_t obj, const ss_wait_rec* rec);
#define SS_WAIT_POINT_EX(ctx, kind, obj, rec) \
    (SS_UNLIKELY(g_ss_req != 0) ? ss_ppu_wait_point_ex((ctx), (kind), (obj), (rec)) : (uint64_t)0)
typedef void (*ss_wait_resume_fn)(struct ppu_context* ctx, uint32_t obj, const ss_wait_rec* rec);
void ss_set_wait_resumer(int kind, ss_wait_resume_fn fn);   /* static init / the owner's init */
ss_wait_resume_fn ss_wait_resumer(int kind);                /* NULL: re-issue (or none: see below) */
/* 1 if a thread parked in this kind can be resumed: a re-issue kind, or one
 * whose owner registered its resumer. A strict save refuses a park in a kind
 * that cannot (SS_REASON_NOT_RESUMABLE). */
int  ss_wait_resumable(int kind);
/* The guest clock in ns (guest_clock.h): sleeps' deadlines. */
uint64_t ss_guest_ns(void);

/* Host waits with park points. Unarmed, each is exactly the call it wraps.
 * Armed, the wait runs in SS_SLICE_MS slices and parks between them when a
 * stop is pending; time spent parked does not count against `ms`.
 *   ss_wait_handle   -> WaitForSingleObject(h, ms)
 *   ss_sleep_cv_cs   -> SleepConditionVariableCS(cv, cs, ms). Armed, it
 *                       sleeps at most one slice and returns TRUE -- a
 *                       spurious wakeup -- after a park (lock dropped and
 *                       re-taken) and after a slice that timed out (a wake
 *                       sent while the waiter re-took the lock is lost to
 *                       the CV, not to the caller's predicate loop). So the
 *                       caller loops on its predicate, and `ms` is INFINITE
 *                       or the time it still has (sys_cond_wait)
 *   ss_sleep_cv_cs_dl -> the same for a timed wait that passes the same `ms`
 *                       on every call: *dl (0 before the first call) keeps
 *                       its deadline across the slices; FALSE with
 *                       ERROR_TIMEOUT once it passed */
#ifdef _WIN32
unsigned long ss_wait_handle(struct ppu_context* ctx, void* handle, unsigned long ms,
                             int kind, uint32_t obj);
int           ss_sleep_cv_cs(struct ppu_context* ctx, void* cv, void* cs, unsigned long ms,
                             int kind, uint32_t obj);
int           ss_sleep_cv_cs_dl(struct ppu_context* ctx, void* cv, void* cs, unsigned long ms,
                                uint64_t* dl, int kind, uint32_t obj);
/* The same with the site's S3 payload (rec may be NULL). */
unsigned long ss_wait_handle_ex(struct ppu_context* ctx, void* handle, unsigned long ms,
                                int kind, uint32_t obj, const ss_wait_rec* rec);
int           ss_sleep_cv_cs_ex(struct ppu_context* ctx, void* cv, void* cs, unsigned long ms,
                                int kind, uint32_t obj, const ss_wait_rec* rec);
int           ss_sleep_cv_cs_dl_ex(struct ppu_context* ctx, void* cv, void* cs, unsigned long ms,
                                   uint64_t* dl, int kind, uint32_t obj, const ss_wait_rec* rec);
#endif
/* Armed only: sleep `us` in slices with park points (callers keep their own
 * sleep when !g_ss_armed). Each park records the sleep's deadline, so a
 * resumed sleep sleeps what was left. */
void          ss_ppu_sleep_us(struct ppu_context* ctx, uint64_t us, int kind);
/* min(ms, SS_SLICE_MS) when armed, else ms (INFINITE included). */
unsigned long ss_slice_ms(unsigned long ms);

/* Guest callbacks (ppu_guest_call) and libsre bridge calls (ps3_hle_call)
 * nest guest code inside a host call: no park inside a callback, a bridge is
 * recorded. Thread-local depths; ss_thread_root_reset clears them after a
 * longjmp to a thread root skipped the matching leave. */
void ss_cb_enter(void);
void ss_cb_leave(void);
void ss_bridge_enter(uint32_t nid, uint32_t caller_r1, uint32_t slice_r1, uint32_t caller_r2);
void ss_bridge_leave(void);
void ss_thread_root_reset(void);

/* ---- SPU ---------------------------------------------------------------- */
enum { SS_SPU_LIFTED = 1, SS_SPU_FALLBACK = 2 };
enum { SS_SPU_AT_HOP = 1, SS_SPU_W_CHANNEL, SS_SPU_W_SIGNAL, SS_SPU_W_EQUEUE };
typedef struct ss_spu_desc {
    uint32_t spu_id, pc, image_id, host_depth, status;
    int      irq_saved, resv_valid;
} ss_spu_desc;
typedef struct ss_spu_ops {
    void (*describe)(const void* spu_ctx, ss_spu_desc* d);
    void (*force_hops)(int on);      /* every loop through the drain loop, inline hop off */
} ss_spu_ops;
/* An SPU host thread starts / ends (lv2 group_start's thread procs). ctx NULL
 * = any context this thread runs (PPU-fallback threads). */
void ss_spu_thread_begin(const void* ctx, uint32_t tid, uint32_t group, int kind,
                         const ss_spu_ops* ops);
void ss_spu_thread_end(void);
/* Park point: a drain hop (SS_SPU_AT_HOP) or a host wait (SS_SPU_W_*), no
 * host lock held. ctx NULL = this thread's registered context. A LOAD
 * discards a parked SPU host thread from here: unregistered, then a longjmp
 * to its discard root (never returns). */
void ss_spu_park_point(const void* ctx, int where);
/* The calling SPU host thread's DISCARD ROOT (M4c): a jmp_buf* its thread
 * proc set up with setjmp after ss_spu_thread_begin; a discard longjmps
 * there with SS_ROOT_DISCARD and the proc returns at once (no finish event,
 * no exit status: the thread belongs to the state being thrown away). NULL
 * clears it. A registered SPU thread without one cannot be discarded: a
 * LOAD refuses it (SS_REASON_SPU_EXTRA). */
void ss_spu_set_root(void* jmpbuf);
#define SS_SPU_PENDING() SS_UNLIKELY(g_ss_spu_req != 0)

/* ---- audio mixer -------------------------------------------------------- */
void ss_mixer_present(int on);                      /* mixer thread started / stopping */
void ss_mixer_park_point(int queue_fill, int queue_cap);   /* top of the mixer loop */

/* ---- coordinator -------------------------------------------------------- */
/* Call once per frame-clock iteration (and from the modal-loop tick) with the
 * guest's flip count; does nothing unless armed or a save / load request from
 * the window (ss_ui.h, g_ss_ui_pending) is waiting -- that is handed on first.
 * Armed with no request and no request source (SS_CENSUS, SS_SAVE_AT) it
 * notes the flip count and returns. */
void ss_frame_tick(unsigned flip_count);
int  ss_stop_in_progress(void);
/* (M5) The guest flip count the coordinator last saw (0: the game has not
 * presented a frame yet). Any thread; armed only (0 when unarmed). */
unsigned ss_flip_count(void);
/* (M5) Where an SS_SAVE_AT capture goes next: called on the frame-clock
 * thread right after its "[ss] SS_SAVE_AT t=..." line, with the image
 * sealed (ss_image_last) when ok -- the slot glue (ss_slots.c) writes it to
 * the slot SS_SAVE_SLOT names. NULL: the capture stays in RAM. */
typedef void (*ss_save_at_sink_fn)(int ok, int reason, double t);
void ss_set_save_at_sink(ss_save_at_sink_fn fn);
/* (M5) Whether this build has a continuation for return address ra: 1 yes
 * (*noreturn: the continuation never returns, so nothing above it in the
 * chain runs), 0 no, 2 ra is not in lifted code at all (a chain's walk has
 * gone past its root), -1 unknown (no continuation table registered). For a
 * load's check that every chain of the image can be resumed. */
int  ss_cont_covered(uint32_t ra, int* noreturn);

/* ---- requests (M4a; engine design 4.1) ----------------------------------- */
/* Every stop is a request: the window menu and hotkeys (M5), SS_SAVE_AT, the
 * census (SS_CENSUS), later SS_SELFTEST_EVERY and the overlay's freeze. One
 * at a time: ss_request_submit copies the request (any thread); the
 * coordinator starts its stop at the next flip and, once every thread is
 * parked, checks ELIGIBILITY:
 *   STRICT (SAVE, SELFTEST, HOLD -- a save may follow a hold): every
 *     RUNNING/DETACHED PPU thread parked outside a guest callback, a libsre
 *     bridge and a pending trampoline, with a root record and a strict walk
 *     (ss_sr_ops.walk) that is ok; every registered SPU host thread parked at
 *     a drain hop or at an audited restartable host wait (ss_set_spu_audited),
 *     with no interrupt handler in flight, no foreign / extra SPU context and
 *     no PPU-fallback SPU thread; the mixer parked; the walker idle, parked
 *     or at an acquire and not being pumped; no guest code on host threads;
 *     no thread or SPU thread in transition (ss_transition_*); every check
 *     added with ss_add_check passing (the game's own save, a guest file
 *     open for writing); not booting (no flip yet); no debug switch that
 *     breaks parking (PPU_THREADGATE, RD_SPU_INTERP). Each parked thread's
 *     S3 kind is recorded (the M4c resumers), not judged.
 *   LENIENT (LOAD): the same, except WHERE a thread is parked: any S1/S2/S3
 *     park can be discarded, bridges included (the strict walk, bridge,
 *     trampoline, SPU pc / interrupt / fallback and walker checks do not
 *     apply); a park inside a callback cannot happen, and is refused.
 * The checks that need no stop -- the debug switch, booting, the added
 * checks, the transitions -- are also read BEFORE each stop, with the world
 * running: while one blocks there is no stop (a debug switch, fixed at
 * startup, refuses the request at once), and they are judged again with
 * everything parked.
 * Not eligible (or not converged): release, and again after SS_RETRY_GAP
 * times the stop's length (at the next flip at the earliest) until
 * give_up_s -- or until the next stop could not start before it -- then
 * done(0, the last FIRST blocking reason). A census has no eligibility and
 * no pre-check: it is done when a stop converged, or after its SS_RETRIES
 * retries (at the next flip).
 * CAPTURE (M4b). Before each stop of a SAVE, with the world running, the
 * staging buffer grows to what a capture can need (ss_state_prepare; a
 * failure is a pre-check blocker, SS_REASON_CAPTURE). At an eligible stop,
 * still stopped: the GPU made idle (ss_host_ops.gpu_idle), every section's
 * check() (ss_state_check: a refusal is that section's reason, retried like
 * any other), every section's capture() (ss_state_capture: an overflow is
 * SS_REASON_CAPTURE, retried after the buffer grew). The stop's watchdog --
 * a parked thread that has waited far longer than any stop takes releases
 * everything, the coordinator being wedged -- allows SS_CAPTURE_GRACE_MS
 * more from the GPU flush to the release, and the coordinator checks
 * after the flush and after the capture that it did not fire: a stop it
 * released is refused (SS_REASON_CAPTURE, "watchdog"), with no section's
 * check() run against the running world and no image kept. Then the
 * release, and with the game running: the image sealed (CRC32C), one
 * "[ss] save request #N: captured ..." line with the pause (stop + gpu +
 * capture), and for SS_RQ_DUMP the raw file; done(1, SS_REASON_OK), and
 * ss_image_last() is the image until the next capture starts (with
 * SS_RQ_HOLD: ss_image_held(), until released or replaced).
 * LOAD and SELFTEST (M4c): see "the load" below. HOLD runs its stop and
 * check, then is done(0, SS_REASON_NOT_YET). */
enum ss_purpose { SS_P_CENSUS = 1, SS_P_SAVE, SS_P_LOAD, SS_P_HOLD, SS_P_SELFTEST, SS_P__N };
enum {                                             /* ss_request.flags */
    SS_RQ_DUMP   = 1u,                             /* SAVE: also write the raw image */
    SS_RQ_HOLD   = 2u,                             /* SAVE: keep the image (ss_image_held) for a later LOAD */
    SS_RQ_VERIFY = 4u,                             /* LOAD / SELFTEST: run the fidelity check */
    /* LOAD (M5): the image's chunk CRCs were checked as it was read (a slot
     * file, ss_file.h): its validation before the stop skips them (a second
     * CRC32C pass over ~350 MB on the frame clock); everything else is checked */
    SS_RQ_CRC_CHECKED = 8u
};
struct ss_image;
typedef struct ss_request {
    int      purpose;                              /* SS_P_* */
    int      slot;                                 /* SAVE / LOAD: the slot (-1: none) */
    double   give_up_s;                            /* retry window; 0 = 3 s */
    void   (*done)(int ok, int reason, void* user);   /* on the frame-clock thread */
    void*    user;
    unsigned flags;                                /* SS_RQ_* (appended) */
    /* LOAD (appended, M4c): the image to load -- validated before the stop
     * (CRCs, layouts, park kinds); it must stay valid until done() (a held
     * image: ss_image_held). NULL: done(0, SS_REASON_NOT_YET). */
    const struct ss_image* image;
} ss_request;
enum { SS_R_QUEUED = 1, SS_R_BUSY = 0, SS_R_OFF = -1, SS_R_INVALID = -2 };
int ss_request_submit(const ss_request* r);   /* any thread; one at a time */
int ss_busy(void);                            /* a request is queued or running */

/* Why a request was refused (design section 7). ss_reason_text is the
 * user-facing text; the blocker (a thread's name, an SPU, a file) is
 * ss_request_result.detail, to append in parentheses. */
enum ss_reason {
    SS_REASON_OK = 0,
    SS_REASON_NOT_YET,         /* that part of the engine is not built yet (M4b / M4c) */
    SS_REASON_OFF,             /* SAVESTATES=0, or disarmed while it waited */
    SS_REASON_BOOTING,         /* no flip yet */
    SS_REASON_DEBUG_SWITCH,    /* PPU_THREADGATE / RD_SPU_INTERP */
    SS_REASON_THREAD_BUSY,     /* a PPU thread never reached a safepoint (a straggler) */
    SS_REASON_CALLBACK,        /* ... it was inside a guest callback */
    SS_REASON_GAME_SAVING,     /* cellSaveData is inside an operation */
    SS_REASON_FILE_WRITE,      /* a guest file is open for writing */
    SS_REASON_TRANSITION,      /* a PPU thread or an SPU thread starting or exiting */
    SS_REASON_BRIDGE,          /* parked inside a libsre bridge call */
    SS_REASON_TRAMPOLINE,      /* parked with a trampoline pending */
    SS_REASON_NOT_RESUMABLE,   /* the strict walk failed (no continuation, ...) */
    SS_REASON_NO_ROOT,         /* a thread without a root record */
    SS_REASON_SPU_BUSY,        /* an SPU did not park, or not at a restartable pc */
    SS_REASON_SPU_EXTRA,       /* an extra SPU context, or a PPU-fallback SPU thread */
    SS_REASON_AUDIO,           /* the cellAudio mixer did not park */
    SS_REASON_GPU,             /* the RSX walker is busy */
    SS_REASON_HOST_GUEST,      /* guest code ran on a host thread during the stop */
    SS_REASON_SECTION,         /* a save-state section's check() refused (no reason of its own) */
    SS_REASON_CAPTURE,         /* the capture failed: staging buffer full / out of memory, a section's error */
    SS_REASON_IMAGE,           /* (M4c) the image to load is damaged, or another build's (a layout) */
    SS_REASON_WRITING,         /* (M5) a slot file is still being written from the last capture */
    SS_REASON__N
};
const char* ss_reason_text(int reason);   /* "the game is saving its progress, ..." */
const char* ss_reason_name(int reason);   /* "game-saving" (logs, statistics) */

typedef struct ss_request_result {
    int      purpose, ok, reason;
    unsigned seq;              /* request number in the log */
    unsigned attempts;         /* stops it ran */
    double   stopped_ms;       /* ... their total length: the game stood still that long */
    double   waited_ms;        /* submit -> done */
    double   eligible_ms;      /* submit -> the eligible stop; < 0: none */
    char     detail[96];       /* the first blocker: thread name, "SPU 0x2003", a file */
    char     why[192];         /* the same for the log: kind, return address, pc */
    /* a SAVE that was captured (appended) */
    double   pause_ms;         /* its eligible stop: stop + gpu + capture */
    double   gpu_ms, capture_ms;
    unsigned long long image_bytes;
    /* a LOAD / SELFTEST that loaded (appended, M4c): its phases (ms), the
     * fidelity check, the threads it recreated */
    double   discard_ms, teardown_ms, restore_ms, verify_ms, recreate_ms, release_ms;
    int      verified;         /* the fidelity check ran */
    unsigned verify_compared, verify_differ;   /* sections */
    unsigned ppu_recreated, spu_recreated, norestore;
} ss_request_result;
void ss_last_request(ss_request_result* out);   /* the last finished one (also inside done) */

typedef struct ss_request_stats {
    unsigned done, ok, not_yet, refused, attempts;
    unsigned by_reason[SS_REASON__N];
    double   eligible_ms_max;
    /* captured SAVEs (appended): the pause of each one's eligible stop */
    unsigned captured;
    double   pause_p50, pause_p95, pause_max;
} ss_request_stats;
void ss_get_request_stats(int purpose, ss_request_stats* out);   /* purpose 0: all */
/* "[ss] requests <when>: save 4 (ok 3, refused 1: not-resumable x1, ...)".
 * Logged after every request that is not a census, at exit() and wherever
 * the title ends the process another way (ExitProcess skips atexit). */
void ss_request_summary(const char* when);

/* Transitions a snapshot cannot hold (the table-busy counters): a PPU thread
 * being created or exiting, an SPU host thread starting or ending. Begin /
 * end pairs from any thread; a strict or lenient stop waits until both are
 * zero. Plain counters: they cost the same armed or not. */
enum { SS_TR_PPU_THREAD = 0, SS_TR_SPU_THREAD, SS_TR__N };
void ss_transition_begin(int what);
void ss_transition_end(int what);

/* Eligibility checks the rest of the runtime adds (up to 8, any time, any
 * thread): fn fills `what` (a name for the log and the refusal, e.g. the
 * file) and returns non-zero while a snapshot must wait -- reason is what
 * the refusal says. Called on the coordinator: before a request's stop with
 * the world running (advisory), with every guest thread parked, and after a
 * stop that did not converge, to name the reason. So keep it a read of the
 * subsystem's own state, no lock, safe while that state changes under it
 * (fixed-size arrays, no pointer chased that a close may free). */
typedef int (*ss_check_fn)(char* what, unsigned what_n);
void ss_add_check(int reason, ss_check_fn fn);

/* The SPU host waits a strict save accepts besides a drain hop (an exact
 * pc): rows (lifted image id, where it parked, LS pc) the SPU study audited
 * as exact or restartable -- run again from that pc after a load, the SPU
 * does what continuing would have done. An image id means "this title's SPU
 * images in registration order" (ss_spu_desc.image_id, the "img=" of a
 * census "spu" line), so the toolkit has no rows: the project registers its
 * table at startup, before the first request (rows are copied).
 * SS_SPU_AUDITED / ss_config.spu_audited replace it for an experiment.
 * To extend: find the park in a census (SS_CHAINS "spu ... where= pc= img="),
 * audit what the SPU does from that pc again -- an idempotent prefix (channel
 * reads re-issued, a reservation re-taken) or an exact resume -- then add a
 * row to the project's table (and to tools/ss_census.py's SPU_AUDITED). */
typedef struct ss_spu_audit {
    uint32_t image_id;
    int      where;             /* SS_SPU_W_CHANNEL / SS_SPU_W_SIGNAL / SS_SPU_W_EQUEUE */
    uint32_t pc;
} ss_spu_audit;
void ss_set_spu_audited(const ss_spu_audit* rows, int n);

/* Results, for tests and tools. Census stops only (the "[ss] census" lines
 * and their summary), except `stops` and `watchdogs`: every stop of every
 * purpose. */
typedef struct ss_stats {
    unsigned attempts, ok, fail_ppu, fail_spu, mixer_late, censuses;
    double   ppu_p50, ppu_p95, ppu_max;     /* converged attempts, ms */
    double   stop_p50, stop_p95, stop_max;  /* whole stop, ms */
    unsigned within_500;                    /* converged within 500 ms */
    unsigned strict_stops;                  /* ...every parked thread passed the strict walk */
    unsigned stops;                         /* stops of any purpose (a census, a save, ...) */
    unsigned watchdogs;                     /* stops the watchdog released (appended) */
} ss_stats;
void ss_get_stats(ss_stats* s);
/* Called with everything parked at every converged stop whatever its purpose
 * (tests), after an eligible SAVE's sections were captured. */
extern void (*g_ss_on_capture)(void* user);
extern void*  g_ss_on_capture_user;

/* ---- P0: per-thread self-resume (SS_SELFRESUME) ------------------------- */
/* The first in-game run of the machinery a fresh-process load will use. A
 * requested thread at an S1/S2 entry -- the ENTRY context of an HLE call or
 * syscall: nothing of the call done yet -- checks that its guest call chain
 * can be rebuilt from the continuation table (runtime/ppu/ppu_resume.h),
 * copies its context, and longjmps to its thread root, discarding every host
 * frame between. The root resets the host thread-local state those frames
 * held (the indirect-call depth and vcall stack, the callback / bridge
 * depths, the trampoline), restores the copy, re-issues the call and runs the
 * continuations to the root -- `blr`, in software. Guest memory, the other
 * threads and every kernel object are left alone.
 * Eligible: on the root's own context (not a callback's), no guest callback /
 * libsre bridge nested, no trampoline pending, a return address recorded, and
 * every frame of the chain has a continuation and checks out. A thread that
 * is not eligible stays requested and tries again at its next S1/S2 entry;
 * the reasons are counted, return addresses with no continuation are logged
 * once each ("[ss-resume] missing 0x...", ready for config/ss_cont_list.txt),
 * a chain that has continuations but fails a check is logged as REFUSED. */
#define SS_ROOT_RESUME 0x5352     /* what a root's setjmp returns for a self-resume */

/* Thread roots: the host function that calls a guest thread's entry, around
 * `switch (setjmp(*jmpbuf))` (sys_ppu_thread.c's thread proc; ppu_run for the
 * main thread). Enter before the setjmp, leave after the entry returned; at
 * case SS_ROOT_RESUME run the scaffold's thread-root reset, then
 * ss_root_resume. All three are inert unless SS_SELFRESUME is set -- except
 * that armed (always, unless SAVESTATES=0) ss_root_enter / leave also keep
 * each thread's root record (its entry LR, r1 and stack range), for the
 * strict walk of a census or a save ("  strict" lines in SS_CHAINS).
 * SS_SELFRESUME_ATROOT=1 also requests each selected thread as it enters its
 * root, so it self-resumes at its first eligible S1/S2 entry: the way to run
 * threads that park for good once started (the SPURS handlers) through P0. */
void ss_root_enter(void* jmpbuf /* jmp_buf* */, struct ppu_context* ctx);
void ss_root_leave(void);
/* Restore the snapshot into the thread's context and run the thread from it.
 * Returns when the guest entry function returns, like the first run did. */
void ss_root_resume(void);

/* Why a requested thread did not resume at an S1/S2 entry. check() returns
 * SS_SR_OK, SS_SR_NO_RA, SS_SR_NOT_COVERED, or SS_SR_REFUSED_BASE + the
 * ppu_resume error (a chain WITH continuations that failed a check). */
enum { SS_SR_OK = 0, SS_SR_NO_RA, SS_SR_NOT_COVERED, SS_SR_REFUSED,
       SS_SR_CALLBACK, SS_SR_NO_ROOT, SS_SR_TRAMP, SS_SR_BRIDGE, SS_SR_NO_OPS,
       SS_SR__N };
#define SS_SR_REFUSED_BASE 100
typedef struct ss_sr_root {
    uint32_t root_lr;             /* LR the guest entry was called with */
    uint32_t root_sp;             /* r1 it was called with */
    uint32_t stack_lo, stack_hi;  /* the thread's guest stack [lo, hi) */
} ss_sr_root;
/* The strict walk of a parked thread's chain (the census, M4a-0): what a save
 * would check before it accepts the thread -- every frame has a continuation
 * and agrees with the stack, up to the root. Nothing is logged or resumed. */
enum { SS_SRW_MISSING = 1, SS_SRW_UNMODELLED, SS_SRW_PARTIAL };
enum { SS_SRW_MAXMISS = 8 };
typedef struct ss_sr_walk_out {
    int      verdict;     /* SS_SR_OK, SS_SR_NO_RA, SS_SR_NOT_COVERED, SS_SR_REFUSED_BASE + error */
    int      why;         /* NOT_COVERED: SS_SRW_MISSING / _UNMODELLED / _PARTIAL */
    int      frames;      /* frames the walk went through */
    int      root;        /* how it ended (ppu_resume.h PPU_RESUME_ROOT_*), 0 = it did not */
    uint32_t err_ra;      /* the first return address that is not covered or failed */
    int      nmiss;       /* return addresses with no continuation (all of the chain's) */
    uint32_t miss[SS_SRW_MAXMISS];
} ss_sr_walk_out;

/* The PPU half (runtime/ppu/ppu_selfresume.cpp registers it at static init). */
typedef struct ss_sr_ops {
    int         (*check)(const struct ppu_context* ctx, int at, uint32_t num,
                         const ss_sr_root* root, int* frames);
    uint32_t    (*run)(struct ppu_context* ctx, int at, uint32_t num, const ss_sr_root* root);
    uint32_t    (*count)(void);               /* continuations registered */
    const char* (*strerror)(int err);         /* a ppu_resume error */
    /* at: SS_AT_SC (first return address sc_ra) or SS_AT_HLE (lr); root NULL =
     * not recorded (the chain then ends at return address 0, any r1). */
    void        (*walk)(const struct ppu_context* ctx, int at, const ss_sr_root* root,
                        ss_sr_walk_out* out);
    /* (appended, M4c) a load's resume of a thread parked inside an S3 wait
     * of `kind`: the kind's resumer (ss_wait_resumer) or a re-issue, then
     * the continuations to the root. Returns the continuations run. */
    uint32_t    (*run_wait)(struct ppu_context* ctx, int kind, uint32_t obj, const ss_wait_rec* rec,
                            const ss_sr_root* root);
    /* (appended, M5) the continuation table: 1 if ra has a continuation
     * (*noreturn set when it never returns), 0 if not (ss_cont_covered) */
    int         (*cont_lookup)(uint32_t ra, int* noreturn);
} ss_sr_ops;
void ss_set_sr_ops(const ss_sr_ops* ops);

typedef struct ss_sr_stats {
    unsigned requests, resumes, roots, overdue, ctx_changed;
    unsigned skip[SS_SR__N];
    unsigned refused[16];                     /* by ppu_resume error */
    double   lat_avg_ms, lat_max_ms, frames_avg;
    int      frames_max, icall_max;
    unsigned long long host_sp_drift;         /* bytes the root's frame moved between resumes */
} ss_sr_stats;
void ss_sr_get_stats(unsigned tid, ss_sr_stats* out);   /* tid 0: all threads */
void ss_sr_summary(const char* when);
/* Tests: arm without the environment (period_ms 0 = no timer requests), and
 * raise one thread's request by hand. */
void ss_sr_configure(unsigned period_ms, unsigned long long tid_mask, double start_s, long log_n);
void ss_sr_request(unsigned tid);

/* ---- the load (M4c; engine design 4.3) ---------------------------------- */
/* A LOAD request carries an image (ss_request.image, normally the held one);
 * a SELFTEST captures state A at its eligible stop and loads A in the same
 * stop -- a round trip. Before the stop, with the world running: the image
 * validates (ss_image_validate), every PPU thread in it has a park record
 * whose kind is resumable, every section's check_image accepts its part
 * (ss_state_check_image), and this build can recreate threads (sys_ppu_
 * thread.c registers ss_set_ppu_recreate) -- else done(0, ...) with no stop.
 * At the stop (lenient for LOAD, strict for SELFTEST), also: every parked PPU
 * thread has a root, every SPU host thread a discard root, none waits in
 * sys_cond_wait (its waiter record lives on its host stack), no modal loop.
 * Then, on the coordinator (ss_state.h "THE LOAD" is the sections' side):
 *   DISCARD   every parked PPU thread but main wakes with a discard verdict,
 *             drops the park lock and longjmps to its root with
 *             SS_ROOT_DISCARD; the root returns from the host thread proc at
 *             once -- no FINISHED, no finish event, no table write. Main
 *             longjmps to its root too and waits at the load gate. SPU host
 *             threads unregister and longjmp to their discard root. The
 *             coordinator waits for every one of those host threads to exit
 *             and for main at the gate (SS_DISCARD_MS, 2000). The POINT OF
 *             NO RETURN: from here on a failure ends the process.
 *   TEARDOWN / RESTORE / VERIFY   ss_state_teardown, ss_state_restore,
 *             and (SS_VERIFY, SS_RQ_VERIFY) a capture into the spare bank
 *             compared with the image (ss_state_verify)
 *   RECREATE  ss_core's own tables reset (parks, roots, P0, SPU slots); the
 *             SPU threads the image runs started in resume mode (lv2_
 *             register.c, ss_set_spu_recreate), every RUNNING / DETACHED PPU
 *             thread but main started in resume mode at its slot (ss_set_
 *             ppu_recreate): all held at the gate
 *   RELEASE   the guest clock thawed (time continues from the snapshot),
 *             the gate opened (main and every recreated thread resume from
 *             its park record), the mixer released, the walker rebased, the
 *             frame clock resynced (ss_host_ops.resync_clock), every
 *             section's after_release
 * One "[ss] load request #N ..." line per load: the pause by phase and the
 * fidelity check's result (each differing section's first field). After
 * the point of no return a failure -- a thread that does not unwind in
 * time, a restore error -- prints "[ss] FATAL ..." and ends the process
 * with a message box (SS_FATAL_BOX=0: none) and exit code 3: never a game
 * running on a half state. */
#define SS_ROOT_DISCARD 0x5344      /* what a root's setjmp returns when a load discards the thread */
/* PPUT's restore: the park record thread `tid` resumes from (every RUNNING /
 * DETACHED slot; main's too). ctx is copied. 0, or -1 for a bad tid. */
int  ss_load_set_park(unsigned tid, int at, int tier, uint32_t num, uint32_t obj, const ss_wait_rec* rec,
                      const ss_sr_root* root, int root_valid, const struct ppu_context* ctx);
int  ss_loading(void);              /* between a load's discard and its release */
/* The S3 payload of thread `tid`'s park in the stop in progress -- during a
 * load, of its restored park record. 1 = filled. (PPUT's capture.) */
int  ss_ppu_wait_rec(unsigned tid, ss_wait_rec* out);
/* Thread recreation, registered by the owners (sys_ppu_thread.c,
 * lv2_register.c) at their init. ppu: start slot `tid`'s host thread in
 * resume mode (its root takes ss_root_load_enter / ss_root_load_run);
 * 0 or -1 with why. spu: start every lv2 SPU thread the restored tables
 * say runs, in resume mode (held at ss_load_gate_wait); the number started,
 * or -1 with why. */
typedef int (*ss_ppu_recreate_fn)(unsigned tid, char* why, size_t why_n);
typedef int (*ss_spu_recreate_fn)(char* why, size_t why_n);
void ss_set_ppu_recreate(ss_ppu_recreate_fn fn);
void ss_set_spu_recreate(ss_spu_recreate_fn fn);
/* (appended) The session's own SPU work a load would not replace -- the async
 * runner, a raw SPU, a debug switch -- read again in every stop a load runs
 * in (lv2_register.c registers it): 0, or an ss_reason with why. */
typedef int (*ss_load_session_fn)(char* why, size_t why_n);
void ss_set_load_session_check(ss_load_session_fn fn);
/* PPUT's check of an image before a load (sys_ppu_thread.c): every RUNNING /
 * DETACHED thread has a park record, of a resumable kind. 0, or non-zero
 * with why (the load is refused: SS_REASON_IMAGE / NOT_RESUMABLE). */
void ss_set_ppu_image_check(int (*fn)(const struct ss_image* img, char* why, size_t why_n));
/* A recreated PPU thread's root: in place of ss_root_enter, the root record
 * of its restored park (critique H3: never its restored, nested context). */
void ss_root_load_enter(void* jmpbuf, struct ppu_context* ctx);
/* At the root -- case 0 of a recreated thread, or main's SS_ROOT_DISCARD
 * case (discarded = 1: main tells the coordinator it is at the gate): wait
 * at the load gate, put the restored park record into the thread's context,
 * resume it (S1 / S2: re-issue; S3: re-issue or the kind's resumer; then the
 * continuations to the root). Returns when the entry function returns. */
void ss_root_load_run(int discarded);
/* A recreated SPU host thread: wait until the load's release. */
void ss_load_gate_wait(void);

#ifdef __cplusplus
}
#endif

#endif /* PS3RECOMP_SS_CORE_H */
