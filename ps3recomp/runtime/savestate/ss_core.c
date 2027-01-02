/*
 * ps3recomp - save-state core (see ss_core.h for the model and the switches).
 *
 * Threads involved and what each does here:
 *   guest PPU threads   park at S1/S2/S3 (ss_ppu_safepoint / ss_ppu_wait_point)
 *   lv2 SPU threads     park at drain hops and in host waits (ss_spu_park_point)
 *   cellAudio mixer     parks between blocks (ss_mixer_park_point)
 *   frame clock         coordinates (ss_frame_tick); it is also the RSX walker,
 *                       so the walker is "parked" whenever the coordinator is
 *                       busy in a synchronous step
 * One lock + one condition variable carry every park; each class has its own
 * generation counter, bumped on release, so a parked thread waits exactly
 * until the stop it parked in is over -- or, for a LOAD (M4c), until the
 * coordinator gives that stop's generation a DISCARD verdict: the thread
 * drops the lock and longjmps to its root, and a recreated one (or main)
 * waits at the load gate until the release.
 */
#include "ss_core.h"
#include "ss_state.h"
#include "ss_ui.h"
#include "../ppu/ppu_context.h"
#include "../syscalls/sys_ppu_thread.h"
#include "../platform/win32_compat.h"
#include "../platform/guest_clock.h"

#include <setjmp.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#ifdef _WIN32
#  include <windows.h>
#  ifndef PS3RECOMP_UWP
#    pragma comment(lib, "user32.lib")    /* MessageBoxA: a load that fails past its point of no return */
#  endif
#else
#  include <pthread.h>
#endif

extern uint8_t* vm_base;

volatile int  g_ss_armed   = 0;
volatile long g_ss_req     = 0;
volatile long g_ss_spu_req = 0;
volatile long g_ss_mix_req = 0;
void (*g_ss_on_capture)(void* user) = 0;
void*  g_ss_on_capture_user = 0;

#define SS_MAX_TID    PPU_THREAD_MAX      /* guest tids 1..64 = thread-table slot + 1 */
#define SS_BRIDGE_MAX 4
#define SS_CHAIN_MAX  48
#define SS_SPU_MAX    16
#define SS_HIST       4096
#define SS_HOSTBT     6

/* ---------------------------------------------------------------------------
 * Small helpers
 * -----------------------------------------------------------------------*/
static uint64_t ss_now_us(void)
{
    static LARGE_INTEGER f;
    LARGE_INTEGER c;
    if (!f.QuadPart) QueryPerformanceFrequency(&f);
    QueryPerformanceCounter(&c);
    return (uint64_t)(c.QuadPart / f.QuadPart) * 1000000ull +
           (uint64_t)(c.QuadPart % f.QuadPart) * 1000000ull / (uint64_t)f.QuadPart;
}

static const char* const k_wait_name[SS_W__COUNT] = {
    "none", "sem", "equeue", "eflag", "join", "usleep", "sleep", "spu_join",
    "mutex", "cond", "lwmutex", "lwcond", "lwcond_reacq", "spinlock", "net",
};
const char* ss_wait_name(int k) { return (k >= 0 && k < SS_W__COUNT) ? k_wait_name[k] : "?"; }
int ss_wait_is_syscall(int k) { return k >= SS_W_SEM && k <= SS_W_COND; }

static const char* spu_where_name(int w)
{
    switch (w) {
    case SS_SPU_AT_HOP:     return "hop";
    case SS_SPU_W_CHANNEL:  return "ch-wait";
    case SS_SPU_W_SIGNAL:   return "wait-signal";
    case SS_SPU_W_EQUEUE:   return "stop-receive";
    default:                return "?";
    }
}

/* ---------------------------------------------------------------------------
 * Configuration
 * -----------------------------------------------------------------------*/
static ss_config s_cfg;
static volatile long s_inited;
static int s_cfg_set;                 /* ss_configure has run */
static const char* s_debug_switch;    /* set at startup, breaks parking or a restore: saves refused */

void ss_default_config(ss_config* c)
{
    memset(c, 0, sizeof *c);
    c->tier1_ms = 150;  c->timeout_ms = 500;  c->spu_timeout_ms = 200;
    c->mixer_timeout_ms = 100;  c->slice_ms = 10;  c->walker_ms = 50;
    c->noflip_ms = 250;  c->retries = 1;  c->retry_gap = 4;  c->bridge_park = 1;  c->spu = 1;
    c->spu_expect = 7;  c->capture_grace_ms = 20000;
    c->selftest_start_s = 30.0;  c->verify = -1;  c->discard_ms = 2000;  c->fatal_box = 1;
    strcpy(c->chains_path, "ss_chains.txt");
}

static unsigned env_u(const char* n, unsigned d)
{
    const char* e = getenv(n);
    return (e && *e) ? (unsigned)strtoul(e, 0, 10) : d;
}

/* SAVESTATES=0 (or off / no / false): the kill switch. */
static int env_off(const char* n)
{
    const char* e = getenv(n);
    if (!e || !*e) return 0;
    char v[8];
    size_t k = 0;
    for (; e[k] && k + 1 < sizeof v; k++) v[k] = (char)((e[k] >= 'A' && e[k] <= 'Z') ? e[k] + 32 : e[k]);
    v[k] = 0;
    return !strcmp(v, "0") || !strcmp(v, "off") || !strcmp(v, "no") || !strcmp(v, "false");
}

/* Coordinator state (frame-clock thread only). */
enum { CO_IDLE = 0, CO_MIXER, CO_PPU };
static struct {
    int      st, reentry, retries, spu_req;
    uint64_t t_init, t_next, t_attempt, t_mix, t_ppu, t_tier2;
    uint64_t t_census;                /* the next census request is due */
    int      sat_next;                /* the next SS_SAVE_AT entry */
    int      dump_next;               /* the next SS_DUMP entry */
    unsigned last_flip;
    uint64_t t_first_flip;            /* play time: from the first flip ... */
    uint64_t stopped_us;              /* ... minus every stop */
    uint64_t t_selftest;              /* M4c: the next selftest is due (SS_SELFTEST_EVERY / _AB) */
    int      ab_phase;                /* SS_SELFTEST_AB: 0 capture A next, 1 load A next */
    unsigned selftests;               /* selftest requests submitted */
} co;

static void release_all(void);
static void release_ppu_and_mixer(void);
static void sr_init_env(void);
static void rq_cancel(int reason);
static void rq_atexit(void);
static void audit_configure(const char* spec);

/* "70,90,110": seconds after start, into out[] (SS_SAVE_AT, SS_DUMP). */
static void parse_times(const char* p, double* out, int* n)
{
    while (p && *p && *n < SS_SAVE_AT_MAX) {
        char* end;
        const double t = strtod(p, &end);
        if (end == p) { p++; continue; }
        if (t >= 0) out[(*n)++] = t;
        p = end;
    }
}

int ss_config_from_env(ss_config* c)
{
    ss_default_config(c);
    if (env_off("SAVESTATES")) return 0;              /* everything stays off */
    if (!ss_ui_cfg_int("enabled", 1)) return 0;       /* savestates.ini: enabled = 0 (M5), the same */
    c->on = 1;
    { const char* e = getenv("SS_CENSUS"); if (e && *e && atof(e) > 0) c->period_s = atof(e); }
    { const char* s = getenv("SS_CENSUS_START"); if (s && *s) c->start_s = atof(s); }
    c->tier1_ms       = env_u("SS_TIER1_MS", c->tier1_ms);
    c->timeout_ms     = env_u("SS_TIMEOUT_MS", c->timeout_ms);
    c->spu_timeout_ms = env_u("SS_SPU_TIMEOUT_MS", c->spu_timeout_ms);
    c->capture_grace_ms = env_u("SS_CAPTURE_GRACE_MS", c->capture_grace_ms);
    c->slice_ms       = env_u("SS_SLICE_MS", c->slice_ms);
    c->retries        = (int)env_u("SS_RETRIES", (unsigned)c->retries);
    c->retry_gap      = env_u("SS_RETRY_GAP", c->retry_gap);
    c->bridge_park    = (int)env_u("SS_BRIDGE_PARK", (unsigned)c->bridge_park);
    c->spu            = (int)env_u("SS_SPU", (unsigned)c->spu);
    c->spu_expect     = (int)env_u("SS_SPU_EXPECT", (unsigned)c->spu_expect);
    c->verbose        = (int)env_u("SS_VERBOSE", 0);
    { const char* p = getenv("SS_CHAINS");
      if (p && *p) {
          if (!strcmp(p, "-")) c->chains_path[0] = 0;
          else { strncpy(c->chains_path, p, sizeof c->chains_path - 1);
                 c->chains_path[sizeof c->chains_path - 1] = 0; }
      } }
    parse_times(getenv("SS_SAVE_AT"), c->save_at, &c->n_save_at);
    parse_times(getenv("SS_DUMP"), c->dump_at, &c->n_dump_at);
    { const char* e = getenv("SS_SELFTEST_EVERY"); if (e && *e && atof(e) > 0) c->selftest_every_s = atof(e); }
    { const char* e = getenv("SS_SELFTEST_AB");    if (e && *e && atof(e) > 0) c->selftest_ab_s = atof(e); }
    { const char* e = getenv("SS_SELFTEST_START"); if (e && *e) c->selftest_start_s = atof(e); }
    { const char* e = getenv("SS_VERIFY");         if (e && *e) c->verify = atoi(e) ? 1 : 0; }
    c->discard_ms = env_u("SS_DISCARD_MS", c->discard_ms);
    c->fatal_box  = !env_off("SS_FATAL_BOX");
    { const char* p = getenv("SS_SPU_AUDITED");
      if (p && *p) { strncpy(c->spu_audited, p, sizeof c->spu_audited - 1);
                     c->spu_audited[sizeof c->spu_audited - 1] = 0; } }
    return 1;
}

static int cmp_d(const void* a, const void* b)
{
    const double x = *(const double*)a, y = *(const double*)b;
    return x < y ? -1 : x > y;
}

static int ppu_park_of(unsigned tid, int* at, int* tier, uint32_t* num, uint32_t* obj,
                       const ppu_context** ctx, struct ss_sr_root* root, int* rv);

void ss_configure(const ss_config* c)
{
    if (co.st != CO_IDLE || g_ss_req || g_ss_spu_req || g_ss_mix_req) release_all();
    s_cfg = *c;
    if (s_cfg.period_s > 0 || s_cfg.n_save_at > 0 || s_cfg.n_dump_at > 0 ||
        s_cfg.selftest_every_s > 0 || s_cfg.selftest_ab_s > 0) s_cfg.on = 1;   /* a request source arms */
    if (s_cfg.slice_ms == 0) s_cfg.slice_ms = 1;
    if (s_cfg.timeout_ms < s_cfg.tier1_ms) s_cfg.tier1_ms = s_cfg.timeout_ms;
    if (s_cfg.n_save_at < 0) s_cfg.n_save_at = 0;
    if (s_cfg.n_save_at > SS_SAVE_AT_MAX) s_cfg.n_save_at = SS_SAVE_AT_MAX;
    if (s_cfg.n_dump_at < 0) s_cfg.n_dump_at = 0;
    if (s_cfg.n_dump_at > SS_SAVE_AT_MAX) s_cfg.n_dump_at = SS_SAVE_AT_MAX;
    qsort(s_cfg.save_at, (size_t)s_cfg.n_save_at, sizeof s_cfg.save_at[0], cmp_d);
    qsort(s_cfg.dump_at, (size_t)s_cfg.n_dump_at, sizeof s_cfg.dump_at[0], cmp_d);
    audit_configure(s_cfg.spu_audited);
    co.t_init = ss_now_us();
    co.t_next = co.t_init;
    co.t_census = co.t_init + (uint64_t)(s_cfg.start_s * 1e6);
    co.t_selftest = co.t_init + (uint64_t)(s_cfg.selftest_start_s * 1e6);
    co.ab_phase = 0;
    co.sat_next = 0;
    co.dump_next = 0;
    co.st = CO_IDLE;
    s_cfg_set = 1;
    if (!s_cfg.on) rq_cancel(SS_REASON_OFF);
    g_ss_armed = s_cfg.on ? 1 : 0;
    if (s_cfg.on) g_ppu_ss_park_of = ppu_park_of;    /* PPUT saves the park records */
}

int ss_enable(void)
{
    if (!s_cfg_set) {
        ss_config c;
        ss_default_config(&c);
        c.on = 1;
        ss_configure(&c);
    }
    s_cfg.on = 1;
    g_ss_armed = 1;
    /* The capture's staging buffer: its address range (no memory) and the
     * margin committed; it grows before a save, outside its stop. */
    static int s_state_on;
    if (!s_state_on) { s_state_on = 1; ss_state_enable(); }
    g_ppu_ss_park_of = ppu_park_of;                  /* PPUT saves the park records */
    return 1;
}

void ss_init(void)
{
    if (InterlockedCompareExchange(&s_inited, 1, 0) != 0) return;
    ss_config c;
    if (!ss_config_from_env(&c)) {
        /* The kill switch: not even P0 (SS_SELFRESUME) arms. */
        fprintf(stderr, "[ss] save states OFF (SAVESTATES=0, or enabled = 0 in savestates.ini): nothing armed, no slicing, no thread"
                        " roots; every request is refused\n");
        fflush(stderr);
        return;
    }
    sr_init_env();                                    /* P0: SS_SELFRESUME */
    if (getenv("PPU_THREADGATE")) s_debug_switch = "PPU_THREADGATE";      /* gated threads never park */
    else if (getenv("RD_SPU_INTERP")) s_debug_switch = "RD_SPU_INTERP";   /* an equeue re-issue side effect */
    ss_configure(&c);
    ss_enable();
    atexit(rq_atexit);                                /* the request summary (exit() only) */
    fprintf(stderr, "[ss] save states armed (always on; SAVESTATES=0 turns them off): no periodic stop,"
                    " host waits sliced at %u ms; a stop: tier 1 %u ms, give up at %u ms, spu %s (%u ms),"
                    " bridge parks %s%s%s\n",
            c.slice_ms, c.tier1_ms, c.timeout_ms, c.spu ? "on" : "off", c.spu_timeout_ms,
            c.bridge_park ? "allowed" : "refused", s_debug_switch ? "; saves refused: " : "",
            s_debug_switch ? s_debug_switch : "");
    if (c.period_s > 0)
        fprintf(stderr, "[ss] census armed: every %.1f s from t=%.1f s; tier 1 %u ms, give up at %u ms"
                        " (%d retr%s), spu %s (%u ms, expect %d threads), host waits sliced at %u ms,"
                        " bridge parks %s, chains -> %s\n",
                c.period_s, c.start_s, c.tier1_ms, c.timeout_ms, c.retries, c.retries == 1 ? "y" : "ies",
                c.spu ? "on" : "off", c.spu_timeout_ms, c.spu_expect, c.slice_ms,
                c.bridge_park ? "allowed" : "refused", c.chains_path[0] ? c.chains_path : "(none)");
    if (c.n_save_at > 0) {
        char b[512];
        int p = 0;
        b[0] = 0;
        for (int i = 0; i < s_cfg.n_save_at && p < (int)sizeof b - 16; i++)
            p += snprintf(b + p, sizeof b - p, "%s%.1f", i ? "," : "", s_cfg.save_at[i]);
        fprintf(stderr, "[ss] SS_SAVE_AT: a save request at t=%s s (strict check, capture to RAM)\n", b);
    }
    if (c.n_dump_at > 0) {
        char b[512];
        int p = 0;
        b[0] = 0;
        for (int i = 0; i < s_cfg.n_dump_at && p < (int)sizeof b - 16; i++)
            p += snprintf(b + p, sizeof b - p, "%s%.1f", i ? "," : "", s_cfg.dump_at[i]);
        fprintf(stderr, "[ss] SS_DUMP: a save request at t=%s s, its image written raw to %s\\dump-<n>.p3ssraw\n",
                b, ss_ui_dir());
    }
    if (c.selftest_every_s > 0 || c.selftest_ab_s > 0)
        fprintf(stderr, "[ss] selftest (M4c): %s%.1f s%s, from t=%.1f s; fidelity check %s\n",
                c.selftest_every_s > 0 ? "a round trip (capture A, load A) every " : "capture A, play ",
                c.selftest_every_s > 0 ? c.selftest_every_s : c.selftest_ab_s,
                c.selftest_every_s > 0 ? "" : ", load A, play, again", c.selftest_start_s,
                c.verify == 0 ? "off (SS_VERIFY=0)" : "on");
    if (getenv("PPU_THREADGATE"))
        fprintf(stderr, "[ss] WARNING: PPU_THREADGATE is set -- gated (suspended) threads never park\n");
    fflush(stderr);
}

#if defined(__GNUC__) || defined(__clang__)
__attribute__((constructor)) static void ss_ctor(void) { ss_init(); }
#endif

unsigned long ss_slice_ms(unsigned long ms)
{
    return (g_ss_armed && ms > s_cfg.slice_ms) ? s_cfg.slice_ms : ms;
}

static ss_host_ops s_host;
static ss_ppu_ops  s_ppu;
void ss_set_host_ops(const ss_host_ops* o) { if (o) s_host = *o; }
void ss_set_ppu_ops(const ss_ppu_ops* o)   { if (o) s_ppu = *o; }

/* ---------------------------------------------------------------------------
 * Park/release plumbing
 * -----------------------------------------------------------------------*/
static SRWLOCK            s_lk = SRWLOCK_INIT;
static CONDITION_VARIABLE s_cv = CONDITION_VARIABLE_INIT;
static volatile long s_gen, s_spu_gen, s_mix_gen;
static const ss_spu_ops* volatile s_spu_ops;

static void wake_coordinator(void)
{
    if (s_host.wake_coordinator) s_host.wake_coordinator();
}

/* Watchdog. A parked thread that has waited far longer than any stop can take
 * -- the coordinator stopped ticking: a frame clock wedged in a present, a
 * closed window -- releases everything itself, so a census can never hang the
 * game. Every parked thread checks on each 50 ms wakeup, with s_lk held.
 * From a SAVE's GPU flush to its release (s_co_capturing) the coordinator is
 * busy, not wedged -- a GPU fence wait alone may take 3 x 2 s before it gives
 * up -- so the limit is capture_grace_ms longer; save_capture checks
 * afterwards that it did not fire anyway (stop_intact). */
static volatile uint64_t s_stop_t0;     /* when the current stop was requested; 0 = none */
static volatile long s_watchdog_fired;
static volatile long s_co_capturing;    /* a SAVE's GPU flush, check and capture, until its release */
/* A LOAD between its discard and its release (M4c): the world is the
 * coordinator's alone -- the watchdog never fires then (the mixer, still
 * parked, would otherwise release itself into a half-restored state; H1). */
static volatile long s_loading;
static void release_all_locked(void)
{
    InterlockedExchange(&g_ss_req, 0);
    InterlockedIncrement(&s_gen);
    InterlockedExchange(&g_ss_mix_req, 0);
    InterlockedIncrement(&s_mix_gen);
    if (g_ss_spu_req) {
        InterlockedExchange(&g_ss_spu_req, 0);
        InterlockedIncrement(&s_spu_gen);
        if (s_spu_ops && s_spu_ops->force_hops) s_spu_ops->force_hops(0);
    }
    s_stop_t0 = 0;
    InterlockedExchange(&s_co_capturing, 0);
    ss_time_thaw();                       /* (a save's frozen guest clock goes on) */
    WakeAllConditionVariable(&s_cv);
}
static void watchdog(void)
{
    const uint64_t t0 = s_stop_t0;
    if (!t0 || s_loading) return;
    const uint64_t now = ss_now_us();
    uint64_t lim = (uint64_t)(2u * s_cfg.timeout_ms + s_cfg.spu_timeout_ms +
                              s_cfg.mixer_timeout_ms + 2000u) * 1000ull;
    if (s_co_capturing) lim += (uint64_t)s_cfg.capture_grace_ms * 1000ull;
    if (now < t0 || now - t0 < lim) return;
    release_all_locked();
    if (InterlockedIncrement(&s_watchdog_fired) <= 4) {
        fprintf(stderr, "[ss] WATCHDOG: a stop has been pending %.0f ms without the coordinator"
                        " finishing it -- released every parked thread\n", (double)(now - t0) / 1000.0);
        fflush(stderr);
    }
}

/* ---------------------------------------------------------------------------
 * PPU threads
 * -----------------------------------------------------------------------*/
typedef struct ss_bridge_rec { uint32_t nid, caller_r1, slice_r1, caller_r2; } ss_bridge_rec;

enum { REFUSE_NONE = 0, REFUSE_TIER1, REFUSE_CB, REFUSE_TRAMP, REFUSE_BRIDGE };
static const char* const k_refuse[] = { "-", "tier1", "callback", "trampoline", "bridge" };

typedef struct ss_thr {
    volatile long state;          /* 1 = parked in stop `gen` */
    volatile long gen;
    int      at, tier;
    uint32_t num, obj;
    ss_wait_rec rec;              /* an S3 park's payload (M4c) */
    unsigned long host_tid;       /* the host thread parked (a load's discard waits for it to exit) */
    uint64_t t_park_us;
    int      cb_depth, br_depth, icall_depth, vcall_sp, tramp;
    ss_bridge_rec br[SS_BRIDGE_MAX];
    ppu_context ctx;
    /* safepoint visits during the current stop (straggler diagnosis) */
    volatile long visit_gen;
    uint64_t visit_us;
    int      visit_at, visit_refuse;
    uint32_t visit_num, visit_lr;
    unsigned visits;
    /* per-thread totals */
    unsigned n_parks, n_tier1, n_straggler;
    double   sum_ms, max_ms;
} ss_thr;
static ss_thr s_thr[SS_MAX_TID + 1];
static volatile long s_unreg_visits;

static PPU_THREAD_LOCAL int t_cb_depth;
static PPU_THREAD_LOCAL int t_br_depth;
static PPU_THREAD_LOCAL ss_bridge_rec t_br[SS_BRIDGE_MAX];

void ss_cb_enter(void) { t_cb_depth++; }
void ss_cb_leave(void) { if (t_cb_depth > 0) t_cb_depth--; }
void ss_bridge_enter(uint32_t nid, uint32_t r1, uint32_t slice, uint32_t r2)
{
    int d = t_br_depth++;
    if (d >= 0 && d < SS_BRIDGE_MAX) {
        t_br[d].nid = nid; t_br[d].caller_r1 = r1; t_br[d].slice_r1 = slice; t_br[d].caller_r2 = r2;
    }
}
void ss_bridge_leave(void) { if (t_br_depth > 0) t_br_depth--; }
void ss_thread_root_reset(void) { t_cb_depth = 0; t_br_depth = 0; }

static ss_thr* thr_of(const struct ppu_context* ctx)
{
    const uint64_t tid = ctx ? ctx->thread_id : 0;
    if (tid == 0 || tid > SS_MAX_TID) { InterlockedIncrement(&s_unreg_visits); return 0; }
    return &s_thr[tid];
}

static void note_visit(ss_thr* r, int at, uint32_t num, int refuse, uint32_t lr)
{
    const long g = s_gen;
    if (r->visit_gen != g) { r->visit_gen = g; r->visits = 0; }
    r->visits++;
    r->visit_us = ss_now_us();
    r->visit_at = at; r->visit_num = num; r->visit_refuse = refuse; r->visit_lr = lr;
}

static int refusal(long req, int tramp, int s3)
{
    if (t_cb_depth > 0) return REFUSE_CB;
    if (tramp) return REFUSE_TRAMP;
    if (t_br_depth > 0 && !s_cfg.bridge_park) return REFUSE_BRIDGE;
    if (!s3 && req < 2) return REFUSE_TIER1;
    return REFUSE_NONE;
}

/* A LOAD's discard verdicts (M4c): the PPU / SPU stop generation whose
 * parked threads are thrown away instead of released (-1: none). Written by
 * the coordinator under s_lk before it bumps the generation. */
static volatile long s_discard_gen = -1, s_spu_discard_gen = -1;
static void discard_self(void);

/* An S3 park's payload, its defaults filled in: the call to re-issue is r11
 * for a syscall wait and the NID ps3_hle_call entered with for an HLE one. */
static void rec_fill(ss_wait_rec* d, const struct ppu_context* ctx, int at, uint32_t kind, const ss_wait_rec* rec)
{
    if (rec) *d = *rec; else memset(d, 0, sizeof *d);
    if (at != SS_IN_WAIT || d->nid_or_sc) return;
    if (ss_wait_is_syscall((int)kind)) d->nid_or_sc = (uint32_t)ctx->gpr[11];
    else if (s_ppu.hle_nid) d->nid_or_sc = s_ppu.hle_nid();
}

static void ppu_park(struct ppu_context* ctx, ss_thr* r, int at, uint32_t num, uint32_t obj, const ss_wait_rec* rec)
{
    int icall = -1, vsp = -1;
    if (s_ppu.icall_state) s_ppu.icall_state(&icall, &vsp);   /* this thread's own TLS */
    const int tramp = s_ppu.tramp_pending ? s_ppu.tramp_pending() : 0;   /* (an S3 park allows one) */
    const uint64_t t = ss_now_us();
    ss_wait_rec wr;
    rec_fill(&wr, ctx, at, num, rec);
    AcquireSRWLockExclusive(&s_lk);
    const long req = g_ss_req;
    if (req) {
        const long gen = s_gen;
        r->at = at; r->num = num; r->obj = obj; r->tier = (int)req; r->t_park_us = t;
        r->rec = wr;
        r->host_tid = GetCurrentThreadId();
        r->cb_depth = t_cb_depth; r->br_depth = t_br_depth;
        r->icall_depth = icall; r->vcall_sp = vsp; r->tramp = tramp;
        memcpy(r->br, t_br, sizeof r->br);
        memcpy(&r->ctx, ctx, sizeof r->ctx);
        r->gen = gen;
        InterlockedExchange(&r->state, 1);
        wake_coordinator();
        while (g_ss_req && s_gen == gen) {
            SleepConditionVariableSRW(&s_cv, &s_lk, 50, 0);
            watchdog();
        }
        InterlockedExchange(&r->state, 0);
        if (s_discard_gen == gen) {
            /* A LOAD threw this stop's world away: no return into the call
             * (its frames belong to the old state). The lock first. */
            ReleaseSRWLockExclusive(&s_lk);
            discard_self();
        }
    }
    ReleaseSRWLockExclusive(&s_lk);
}

static void sr_safepoint(struct ppu_context* ctx, int at, uint32_t num, int tramp);

void ss_ppu_safepoint(struct ppu_context* ctx, int at, uint32_t num, int tramp)
{
    if (!ctx) return;
    const long req = g_ss_req;
    if (req) {
        ss_thr* r = thr_of(ctx);
        if (r) {
            const int why = refusal(req, tramp, 0);
            note_visit(r, at, num, why, (uint32_t)ctx->lr);
            if (why == REFUSE_NONE) ppu_park(ctx, r, at, num, 0, NULL);
        }
    }
    /* P0 after a census park, never before: a released park just goes on. */
    if (g_ss_sr_mask) sr_safepoint(ctx, at, num, tramp);
}

/* Would an S3 park point park this thread now? (No side effects: refusals
 * are thread-local, so the answer holds for the rest of the caller's wait.) */
static int ss_can_park(const struct ppu_context* ctx)
{
    const uint64_t tid = ctx ? ctx->thread_id : 0;
    if (!g_ss_req || tid == 0 || tid > SS_MAX_TID) return 0;
    return refusal(g_ss_req, 0, 1) == REFUSE_NONE;
}

uint64_t ss_ppu_wait_point_ex(struct ppu_context* ctx, int kind, uint32_t obj, const ss_wait_rec* rec)
{
    const long req = g_ss_req;
    if (!req || !ctx) return 0;
    ss_thr* r = thr_of(ctx);
    if (!r) return 0;
    const int why = refusal(req, 0, 1);
    note_visit(r, SS_IN_WAIT, (uint32_t)kind, why, (uint32_t)ctx->lr);
    if (why != REFUSE_NONE) return 0;
    const uint64_t t0 = ss_now_us();
    ppu_park(ctx, r, SS_IN_WAIT, (uint32_t)kind, obj, rec);
    return ss_now_us() - t0;
}

uint64_t ss_ppu_wait_point(struct ppu_context* ctx, int kind, uint32_t obj)
{
    return ss_ppu_wait_point_ex(ctx, kind, obj, NULL);
}

uint64_t ss_guest_ns(void) { return ps3_guest_ns(); }

/* ---- the S3 resumers (M4c): a kind's owner registers the rest of its call */
static ss_wait_resume_fn s_resumer[SS_W__COUNT];
/* The kinds a resume re-issues from the call's entry (ss_core.h's table). */
static const unsigned char k_reissue[SS_W__COUNT] = {
    0, /* none */ 1, /* sem */ 1, /* equeue */ 1, /* eflag */ 1, /* join */ 0, /* usleep */ 0, /* sleep */
    1, /* spu_join */ 1, /* mutex */ 0, /* cond */ 1, /* lwmutex */ 0, /* lwcond */ 0, /* lwcond_reacq */
    1, /* spinlock */ 1, /* net */
};
void ss_set_wait_resumer(int kind, ss_wait_resume_fn fn) { if (kind > 0 && kind < SS_W__COUNT) s_resumer[kind] = fn; }
ss_wait_resume_fn ss_wait_resumer(int kind) { return (kind > 0 && kind < SS_W__COUNT) ? s_resumer[kind] : NULL; }
int ss_wait_resumable(int kind)
{
    return kind > 0 && kind < SS_W__COUNT && (k_reissue[kind] || s_resumer[kind] != NULL);
}

#ifdef _WIN32
/* Park policy for the wrapped waits: a thread parks when it is IDLE -- about
 * to block, or blocked a whole slice -- and never at the moment it is woken
 * with something to do. A woken waiter carries on, does its work and comes
 * back to wait (and parks then); parking it before it consumed the wakeup
 * would stall whoever is spinning on its result, and that thread may not have
 * a safepoint at all. */
unsigned long ss_wait_handle_ex(struct ppu_context* ctx, void* h, unsigned long ms, int kind, uint32_t obj,
                                const ss_wait_rec* rec)
{
    if (!g_ss_armed) return WaitForSingleObject((HANDLE)h, ms);
    const uint64_t t0 = ss_now_us();
    uint64_t parked = 0;
    if (g_ss_req) {                       /* about to block: take it if it is free, else park */
        const DWORD r = WaitForSingleObject((HANDLE)h, 0);
        if (r != WAIT_TIMEOUT || ms == 0) return r;
        parked += ss_ppu_wait_point_ex(ctx, kind, obj, rec);
    }
    for (;;) {
        DWORD slice = s_cfg.slice_ms;
        if (ms != INFINITE) {
            const uint64_t el = (ss_now_us() - t0 - parked) / 1000ull;
            if (el >= ms) return WaitForSingleObject((HANDLE)h, 0);
            if (ms - el < slice) slice = (DWORD)(ms - el);
        }
        const DWORD r = WaitForSingleObject((HANDLE)h, slice);
        if (r != WAIT_TIMEOUT) return r;
        if (g_ss_req) parked += ss_ppu_wait_point_ex(ctx, kind, obj, rec);
    }
}

unsigned long ss_wait_handle(struct ppu_context* ctx, void* h, unsigned long ms, int kind, uint32_t obj)
{
    return ss_wait_handle_ex(ctx, h, ms, kind, obj, NULL);
}

/* One armed CV wait: at most one slice, then back to the caller. A slice that
 * times out is handed back as a spurious wakeup, never slept on again here:
 * a waiter whose slice expired is off the CV's wait list while it re-takes
 * the lock, so a wake sent in that window (the signaller changes the
 * predicate and wakes with the lock held) finds nobody, and only the
 * caller's predicate loop can see that it came true. `dl` carries a timed
 * wait's deadline across calls (NULL: ms is INFINITE or the time the caller
 * has left, recomputed by it after every return). */
static int cv_wait(struct ppu_context* ctx, CONDITION_VARIABLE* cv, CRITICAL_SECTION* cs,
                   unsigned long ms, uint64_t* dl, int kind, uint32_t obj, const ss_wait_rec* rec)
{
    if (g_ss_req) {                       /* about to block (the caller's predicate is false) */
        if (ss_can_park(ctx)) {
            /* Park with the lock dropped. Whatever it guarded may have
             * moved meanwhile, so hand back a spurious wakeup: the
             * caller's loop re-checks its predicate. Time parked does not
             * count against a deadline. (A load's discard leaves from the
             * park with the lock dropped: nothing to undo.) */
            LeaveCriticalSection(cs);
            const uint64_t parked = ss_ppu_wait_point_ex(ctx, kind, obj, rec);
            EnterCriticalSection(cs);
            if (dl && *dl) *dl += parked;
            return TRUE;
        }
        /* refused (inside a callback, say): record the visit -- it cannot
         * park, so the lock may stay held -- and wait on normally */
        (void)ss_ppu_wait_point_ex(ctx, kind, obj, rec);
    }
    DWORD slice = s_cfg.slice_ms;
    int last = 0;                         /* this slice ends at the caller's deadline */
    if (ms != INFINITE) {
        uint64_t left = ms;
        if (dl) {
            const uint64_t now = ss_now_us();
            if (!*dl) *dl = now + (uint64_t)ms * 1000ull;
            left = *dl > now ? (*dl - now + 999) / 1000 : 0;
        }
        if (left == 0) { SetLastError(ERROR_TIMEOUT); return FALSE; }
        if (left <= slice) { slice = (DWORD)left; last = 1; }
    }
    if (SleepConditionVariableCS(cv, cs, slice))
        return TRUE;                      /* woken: let the caller look (a busy waiter parks on its next call) */
    if (GetLastError() != ERROR_TIMEOUT || last) return FALSE;   /* (a timeout: ERROR_TIMEOUT) */
    return TRUE;                          /* a whole slice idle: the caller re-checks and calls
                                           * again, and parks then if a stop is pending */
}

int ss_sleep_cv_cs_ex(struct ppu_context* ctx, void* cv, void* cs, unsigned long ms, int kind, uint32_t obj,
                      const ss_wait_rec* rec)
{
    if (!g_ss_armed)
        return SleepConditionVariableCS((CONDITION_VARIABLE*)cv, (CRITICAL_SECTION*)cs, ms);
    return cv_wait(ctx, (CONDITION_VARIABLE*)cv, (CRITICAL_SECTION*)cs, ms, 0, kind, obj, rec);
}

int ss_sleep_cv_cs_dl_ex(struct ppu_context* ctx, void* cv, void* cs, unsigned long ms, uint64_t* dl,
                         int kind, uint32_t obj, const ss_wait_rec* rec)
{
    if (!g_ss_armed)
        return SleepConditionVariableCS((CONDITION_VARIABLE*)cv, (CRITICAL_SECTION*)cs, ms);
    return cv_wait(ctx, (CONDITION_VARIABLE*)cv, (CRITICAL_SECTION*)cs, ms, dl, kind, obj, rec);
}

int ss_sleep_cv_cs(struct ppu_context* ctx, void* cv, void* cs, unsigned long ms, int kind, uint32_t obj)
{
    return ss_sleep_cv_cs_ex(ctx, cv, cs, ms, kind, obj, NULL);
}

int ss_sleep_cv_cs_dl(struct ppu_context* ctx, void* cv, void* cs, unsigned long ms, uint64_t* dl,
                      int kind, uint32_t obj)
{
    return ss_sleep_cv_cs_dl_ex(ctx, cv, cs, ms, dl, kind, obj, NULL);
}
#endif

/* The last part of a sliced sleep, in one wait on the high-resolution timer
 * the unarmed sys_timer_usleep uses: no spin (a 30 ms sleep needs no
 * microsecond tail, and a spin that yields can lose its core for a quantum). */
static void sleep_tail_us(uint64_t us)
{
#ifdef _WIN32
    HANDLE t = CreateWaitableTimerW(NULL, TRUE, NULL);
    if (t) {
        LARGE_INTEGER due;
        due.QuadPart = -(LONGLONG)(us * 10);  /* 100 ns units, negative = relative */
        SetWaitableTimer(t, &due, 0, NULL, NULL, FALSE);
        WaitForSingleObject(t, INFINITE);
        CloseHandle(t);
        return;
    }
#endif
    Sleep((DWORD)((us + 999) / 1000));
}

void ss_ppu_sleep_us(struct ppu_context* ctx, uint64_t us, int kind)
{
    const uint64_t t0 = ss_now_us();
    uint64_t parked = 0;
    for (;;) {
        const uint64_t el = ss_now_us() - t0 - parked;
        if (el >= us) return;
        const uint64_t rem = us - el;
        if (rem > (uint64_t)s_cfg.slice_ms * 1000ull) Sleep(s_cfg.slice_ms);
        else sleep_tail_us(rem);              /* the rest: the sleep ends unless it parks below */
        if (g_ss_req) {
            /* the park's payload: where the sleep ends on the guest clock, so
             * a resumed sleep (a load) sleeps only what is left */
            ss_wait_rec wr;
            memset(&wr, 0, sizeof wr);
            const uint64_t el2 = ss_now_us() - t0 - parked;
            wr.deadline_ns = ss_guest_ns() + (el2 < us ? (us - el2) * 1000ull : 0ull) + 1ull;
            parked += ss_ppu_wait_point_ex(ctx, kind, (uint32_t)us, &wr);
        }
    }
}

/* ---------------------------------------------------------------------------
 * SPU threads
 * -----------------------------------------------------------------------*/
typedef struct ss_spu_slot {
    volatile long used;
    const void*   ctx;
    uint32_t      tid, group;
    int           kind;
    volatile long state, gen;
    int           where;
    uint64_t      t_park_us;
    ss_spu_desc   d;
    unsigned      irq_skips, n_parks;
    double        max_ms;
    int           foreign;      /* parked while running a context not its own */
    unsigned long host_tid;     /* its host thread (a load's discard waits for it to exit) */
    void*         root;         /* its discard root (ss_spu_set_root), NULL: none */
} ss_spu_slot;
static ss_spu_slot s_spu[SS_SPU_MAX];
static PPU_THREAD_LOCAL ss_spu_slot* t_spu;
static volatile long s_spu_foreign;         /* park points reached on unregistered contexts */
static const void* volatile s_spu_foreign_ctx;
static volatile uint32_t s_spu_foreign_pc, s_spu_foreign_img;
static volatile long s_spu_reg_total;

void ss_spu_thread_begin(const void* ctx, uint32_t tid, uint32_t group, int kind, const ss_spu_ops* ops)
{
    if (ops && !s_spu_ops) s_spu_ops = ops;
    for (int i = 0; i < SS_SPU_MAX; i++) {
        ss_spu_slot* s = &s_spu[i];
        if (s->used || InterlockedCompareExchange(&s->used, 2, 0) != 0) continue;
        s->ctx = ctx; s->tid = tid; s->group = group; s->kind = kind;
        s->state = 0; s->gen = -1; s->irq_skips = 0; s->n_parks = 0; s->max_ms = 0;
        s->host_tid = GetCurrentThreadId(); s->root = NULL;
        t_spu = s;
        InterlockedExchange(&s->used, 1);
        const long n = InterlockedIncrement(&s_spu_reg_total);
        if (g_ss_armed)
            fprintf(stderr, "[ss] spu thread registered: tid=0x%X group=0x%X ctx=%p kind=%s (#%ld)\n",
                    tid, group, ctx, kind == SS_SPU_FALLBACK ? "fallback" : "lifted", n);
        return;
    }
    if (g_ss_armed)
        fprintf(stderr, "[ss] WARNING: more than %d SPU host threads -- tid 0x%X is not tracked\n",
                SS_SPU_MAX, tid);
}

void ss_spu_thread_end(void)
{
    ss_spu_slot* s = t_spu;
    if (!s) return;
    t_spu = 0;
    AcquireSRWLockExclusive(&s_lk);
    s->ctx = 0;
    s->root = NULL;
    InterlockedExchange(&s->used, 0);
    ReleaseSRWLockExclusive(&s_lk);
}

void ss_spu_set_root(void* jb)
{
    ss_spu_slot* s = t_spu;
    if (s) s->root = jb;
}

void ss_spu_park_point(const void* ctx, int where)
{
    if (!g_ss_spu_req) return;
    ss_spu_slot* s = t_spu;
    const int foreign = !s || (ctx && s->ctx && s->ctx != ctx);
    if (foreign) {
        /* Not the registered SPU thread's own context: an extra one is live
         * (a policy module, a nested job, an async or raw SPU). Counted for
         * the M0 check. A registered thread still parks (its host thread is
         * what has to stop); SPU code on any other thread -- an HLE job run
         * on a PPU thread -- is never parked and never waited for. */
        InterlockedIncrement(&s_spu_foreign);
        if (ctx && ctx != s_spu_foreign_ctx) {
            if (s_spu_ops && s_spu_ops->describe) {
                ss_spu_desc d;
                memset(&d, 0, sizeof d);
                s_spu_ops->describe(ctx, &d);
                s_spu_foreign_pc = d.pc; s_spu_foreign_img = d.image_id;
            }
            s_spu_foreign_ctx = ctx;
        }
        if (!s) return;
    }
    const void* c = ctx ? ctx : s->ctx;
    ss_spu_desc d;
    memset(&d, 0, sizeof d);
    if (c && s_spu_ops && s_spu_ops->describe) s_spu_ops->describe(c, &d);
    if (where == SS_SPU_AT_HOP && d.irq_saved) { s->irq_skips++; return; }   /* handler in flight */
    const uint64_t t = ss_now_us();
    AcquireSRWLockExclusive(&s_lk);
    if (g_ss_spu_req) {
        const long gen = s_spu_gen;
        s->d = d; s->where = where; s->t_park_us = t; s->gen = gen; s->foreign = foreign;
        InterlockedExchange(&s->state, 1);
        while (g_ss_spu_req && s_spu_gen == gen) {
            SleepConditionVariableSRW(&s_cv, &s_lk, 50, 0);
            watchdog();
        }
        InterlockedExchange(&s->state, 0);
        if (s_spu_discard_gen == gen && s->root) {
            /* A LOAD threw this world away: unregistered (critique H2: no
             * ghost slot for the next stop to wait on), then back to the
             * thread proc's discard root, every nested run with it (C8). */
            void* jb = s->root;
            s->ctx = 0;
            s->root = NULL;
            t_spu = 0;
            InterlockedExchange(&s->used, 0);
            ReleaseSRWLockExclusive(&s_lk);
            longjmp(*(jmp_buf*)jb, SS_ROOT_DISCARD);
        }
    }
    ReleaseSRWLockExclusive(&s_lk);
}

/* ---------------------------------------------------------------------------
 * cellAudio mixer
 * -----------------------------------------------------------------------*/
static volatile long s_mix_live;
static struct { volatile long state, gen; int fill, cap; uint64_t t_park_us; } s_mix;

void ss_mixer_present(int on) { InterlockedExchange(&s_mix_live, on ? 1 : 0); }

void ss_mixer_park_point(int fill, int cap)
{
    if (!g_ss_mix_req) return;
    const uint64_t t = ss_now_us();
    AcquireSRWLockExclusive(&s_lk);
    if (g_ss_mix_req) {
        const long gen = s_mix_gen;
        s_mix.fill = fill; s_mix.cap = cap; s_mix.t_park_us = t; s_mix.gen = gen;
        InterlockedExchange(&s_mix.state, 1);
        wake_coordinator();
        while (g_ss_mix_req && s_mix_gen == gen) {
            SleepConditionVariableSRW(&s_cv, &s_lk, 50, 0);
            watchdog();
        }
        InterlockedExchange(&s_mix.state, 0);
    }
    ReleaseSRWLockExclusive(&s_lk);
}

/* ---------------------------------------------------------------------------
 * Census capture
 * -----------------------------------------------------------------------*/
typedef struct { uint32_t sp, ra, word; } ss_frame;
typedef struct {
    unsigned tid;
    char     name[32];
    int      parked;
    /* parked */
    int      at, tier;
    uint32_t num, obj;
    double   ms;
    int      cb, br, icall, vcall, tramp;
    ss_bridge_rec brr[SS_BRIDGE_MAX];
    uint32_t r1, lr, sc_ra, r2, ra0, ra0_word;
    ss_frame f[SS_CHAIN_MAX];
    int      nf;
    const char* end;
    /* the strict walk a save would run (ss_sr_ops.walk), and whether the
     * thread's root record was known for it */
    int      strict_on, strict_rec;
    ss_sr_walk_out strict;
    /* straggler */
    uint32_t sc_inflight, prof_pc, tcia, tlr;
    const char* hle_inflight;
    int      visit_at, visit_refuse;
    uint32_t visit_num, visit_lr;
    double   visit_ago_ms;
    unsigned visits;
    uint32_t hostbt[SS_HOSTBT];
    int      nhost;
    int      host_rip_lifted;
} ss_cap_thr;

typedef struct ss_capture {
    unsigned attempt;
    int      purpose;                      /* SS_P_*: of the request this stop serves */
    double   t_s;
    int      ok;
    const char* why;
    double   ppu_ms, spu_ms, walker_ms, stop_ms, mixer_ms;
    double   gpu_ms, capture_ms;               /* a SAVE: gpu_idle, every section's capture() */
    int      captured;                         /* a SAVE's image is in the staging buffer */
    int      loaded;                           /* a LOAD / SELFTEST loaded its image in this stop (M4c) */
    int      total, parked, tier1, tier2, last_tid;
    int      strict_n, strict_ok;          /* parked threads walked / passing (ss_sr_ops.walk) */
    int      walker_passes, walker_idle;
    ss_walker_info w0, w1;
    int      mix_live, mix_parked, mix_fill, mix_cap;
    int      spu_on, nspu, spu_parked;
    struct { uint32_t tid, group; int kind, parked, where, foreign; double ms; ss_spu_desc d; unsigned irq_skips; } spu[SS_SPU_MAX];
    long     spu_foreign;
    const void* spu_foreign_ctx;
    uint32_t spu_foreign_pc, spu_foreign_img;
    int      spu_no_goto_note;
    long     unreg_visits;
    int      nthr;
    ss_cap_thr thr[SS_MAX_TID];
} ss_capture;
static ss_capture s_cap;

/* Census stops only (their "[ss] census #N" numbers, the summary line),
 * except `stops`, every stop of any purpose: a save's stops would mix into
 * the census figures. */
static struct {
    unsigned started, attempts, ok, fail_ppu, fail_spu, mixer_late, censuses, within_500;
    unsigned strict_stops;               /* ok censuses where every parked thread walked strict-ok */
    float    ppu[SS_HIST], stop[SS_HIST];
    unsigned n;
    unsigned stops;
} s_st;

/* Root records for the census's strict walk: written by ss_root_enter on the
 * thread itself (P0 keeps its own copy in t_root), read by the coordinator
 * with that thread parked. `valid` is the writer's token (0 = none), so an
 * old host thread on its way out never clears the record of the new thread
 * that took its tid. */
typedef struct ss_root_tab { volatile long valid; ss_sr_root r; } ss_root_tab;
static ss_root_tab s_roots[SS_MAX_TID + 1];
static ss_sr_ops s_sr_ops;

/* A LOAD's park records (M4c): what each RUNNING / DETACHED thread of the
 * image resumes from, handed over by PPUT's restore (ss_load_set_park) and
 * consumed by that thread at the release (ss_root_load_run). During the load
 * they stand in for the parks of a stop, so the fidelity check's capture of
 * PPUT writes them back as they were captured. */
typedef struct ss_lpark {
    volatile long valid;
    int      at, tier;
    uint32_t num, obj;
    ss_wait_rec rec;
    ss_sr_root  root;
    int      root_valid;
    ppu_context ctx;
} ss_lpark;
static ss_lpark s_lpark[SS_MAX_TID + 1];

/* g_ppu_ss_park_of (the PPUT section's capture, sys_ppu_thread.c): thread
 * `tid`'s park record in the stop in progress -- read on the coordinator
 * with that thread parked, so the record and its root hold still. During a
 * load: its restored park record. */
static int ppu_park_of(unsigned tid, int* at, int* tier, uint32_t* num, uint32_t* obj,
                       const ppu_context** ctx, struct ss_sr_root* root, int* rv)
{
    if (!tid || tid > SS_MAX_TID) return 0;
    if (s_loading) {
        const ss_lpark* p = &s_lpark[tid];
        if (!p->valid) return 0;
        *at = p->at; *tier = p->tier; *num = p->num; *obj = p->obj; *ctx = &p->ctx;
        *rv = p->root_valid;
        if (*rv) *root = p->root;
        return 1;
    }
    const ss_thr* r = &s_thr[tid];
    if (r->state != 1 || r->gen != s_gen) return 0;
    *at = r->at; *tier = r->tier; *num = r->num; *obj = r->obj; *ctx = &r->ctx;
    *rv = s_roots[tid].valid != 0;
    if (*rv) *root = s_roots[tid].r;
    return 1;
}

int ss_ppu_wait_rec(unsigned tid, ss_wait_rec* out)
{
    if (!tid || tid > SS_MAX_TID || !out) return 0;
    if (s_loading) {
        if (!s_lpark[tid].valid) return 0;
        *out = s_lpark[tid].rec;
        return 1;
    }
    const ss_thr* r = &s_thr[tid];
    if (r->state != 1 || r->gen != s_gen) return 0;
    *out = r->rec;
    return 1;
}

int ss_load_set_park(unsigned tid, int at, int tier, uint32_t num, uint32_t obj, const ss_wait_rec* rec,
                     const ss_sr_root* root, int root_valid, const struct ppu_context* ctx)
{
    if (!tid || tid > SS_MAX_TID || !ctx) return -1;
    ss_lpark* p = &s_lpark[tid];
    p->at = at; p->tier = tier; p->num = num; p->obj = obj;
    if (rec) p->rec = *rec; else memset(&p->rec, 0, sizeof p->rec);
    p->root_valid = root_valid && root;
    if (p->root_valid) p->root = *root; else memset(&p->root, 0, sizeof p->root);
    memcpy(&p->ctx, ctx, sizeof p->ctx);
    p->ctx.reserve_addr = 0;              /* a reservation never survives a load */
    p->ctx.reserve_valid = 0;
    InterlockedExchange(&p->valid, 1);
    return 0;
}

int ss_loading(void) { return s_loading != 0; }

static uint32_t rd32(uint32_t a)
{
    const uint8_t* p = vm_base + a;
    return ((uint32_t)p[0] << 24) | ((uint32_t)p[1] << 16) | ((uint32_t)p[2] << 8) | p[3];
}

static int is_code(uint32_t a)
{
    if (a < 0x10000u || (a & 3u)) return 0;
    if (s_ppu.is_code) return s_ppu.is_code(a);
    return a < 0x40000000u;
}

static const char* link_kind(uint32_t w)
{
    const uint32_t op = w >> 26;
    if (op == 18 && (w & 1u)) return "bl";
    if (op == 16 && (w & 1u)) return "bcl";
    if (op == 19 && (w & 0x7FFu) == 0x421u) return "bcctrl";
    if (op == 19 && (w & 0x7FFu) == 0x021u) return "bclrl";
    if (w == 0x44000002u) return "sc";
    return "?";
}

/* `bl`/`bcl` target of the call word at ra-4 (0 for an indirect call). */
static uint32_t call_target(uint32_t ra, uint32_t w)
{
    const uint32_t op = w >> 26;
    if (op == 18) {
        int32_t li = (int32_t)(w & 0x03FFFFFCu);
        if (li & 0x02000000) li -= 0x04000000;
        return (w & 2u) ? (uint32_t)li : (ra - 4u) + (uint32_t)li;
    }
    if (op == 16) {
        int32_t bd = (int32_t)(w & 0xFFFCu);
        if (bd & 0x8000) bd -= 0x10000;
        return (w & 2u) ? (uint32_t)bd : (ra - 4u) + (uint32_t)bd;
    }
    return 0;
}

/* The ELFv1 back chain: a frame's word 0 is its caller's sp, and a callee
 * saves its return address at caller_sp + 0x10 -- so the return address of
 * the function owning frame N is at [[sp_N] + 0x10]. M1 made those slots
 * exact (the lifter now stores lr before every indirect call, and a 7-minute
 * slotcheck run measured zero mismatches). Low words: all of it is 32-bit. */
static void walk_chain(ss_cap_thr* c, const ppu_context* ctx, unsigned tid)
{
    const uint32_t lo = (uint32_t)ctx->gpr[1];
    uint32_t hi = 0;
    const ppu_thread_info* ti = &g_ppu_threads[tid - 1];
    if (ti->stack_size && lo >= ti->stack_addr && lo < ti->stack_addr + ti->stack_size)
        hi = ti->stack_addr + ti->stack_size;
    else {                                        /* main thread: no recorded range */
        hi = lo + 0x100000u;
        if (lo < 0x10000000u && hi > 0x10000000u) hi = 0x10000000u;
    }
    c->nf = 0;
    c->end = "depth";
    if (!vm_base) { c->end = "no-vm"; return; }
    uint32_t sp = lo;
    for (int d = 0; d < SS_CHAIN_MAX; d++) {
        if (!sp || (sp & 7u) || sp + 8u > hi) { c->end = "range"; return; }
        const uint32_t bhi = rd32(sp), back = rd32(sp + 4);
        if (!back && !bhi) { c->end = "root"; return; }
        if (bhi || back <= sp || back + 0x18u > hi || back - sp > 0x100000u) { c->end = "bad-back"; return; }
        const uint32_t ra = rd32(back + 0x14);
        ss_frame* f = &c->f[c->nf++];
        f->sp = sp; f->ra = ra;
        f->word = is_code(ra) ? rd32(ra - 4) : 0;
        sp = back;
    }
}

#ifdef _WIN32
static uintptr_t s_img_lo, s_img_hi;
static void image_range(void)
{
    if (s_img_lo) return;
    const uint8_t* b = (const uint8_t*)GetModuleHandleA(NULL);
    const IMAGE_DOS_HEADER* dh = (const IMAGE_DOS_HEADER*)b;
    const IMAGE_NT_HEADERS* nh = (const IMAGE_NT_HEADERS*)(b + dh->e_lfanew);
    s_img_lo = (uintptr_t)b;
    s_img_hi = (uintptr_t)b + nh->OptionalHeader.SizeOfImage;
}

static uint32_t host_to_guest(uint64_t pc)
{
    if (!s_ppu.host_fn_guest || pc < s_img_lo || pc >= s_img_hi) return 0;
    ULONG64 ib = 0;
    PRUNTIME_FUNCTION f = RtlLookupFunctionEntry((DWORD64)pc, &ib, NULL);
    if (!f) return 0;
    return s_ppu.host_fn_guest((void*)(uintptr_t)(ib + f->BeginAddress));
}

/* Where is a thread that did not park? Suspend it just long enough to copy its
 * rip and the top of its host stack (nothing that could take a lock while it
 * is stopped), then resolve what was copied: the rip, and every stack word
 * that falls inside a lifted function -- return addresses into the guest
 * frames it is running, most recent first. */
static void sample_host(unsigned long host_tid, ss_cap_thr* c)
{
    c->nhost = 0; c->host_rip_lifted = 0;
    if (!host_tid || host_tid == GetCurrentThreadId()) return;
    image_range();
    HANDLE h = OpenThread(THREAD_SUSPEND_RESUME | THREAD_GET_CONTEXT | THREAD_QUERY_INFORMATION,
                          FALSE, (DWORD)host_tid);
    if (!h) return;
    enum { NW = 2048 };
    static uint64_t words[NW];
    uint64_t rip = 0;
    int nw = 0;
    if (SuspendThread(h) != (DWORD)-1) {
        CONTEXT k;
        memset(&k, 0, sizeof k);
        k.ContextFlags = CONTEXT_CONTROL;
        if (GetThreadContext(h, &k)) {
            rip = k.Rip;
            MEMORY_BASIC_INFORMATION mi;
            if (VirtualQuery((void*)(uintptr_t)k.Rsp, &mi, sizeof mi) && mi.State == MEM_COMMIT) {
                const uintptr_t end = (uintptr_t)mi.BaseAddress + mi.RegionSize;
                const uintptr_t sp = (uintptr_t)k.Rsp & ~(uintptr_t)7;
                nw = (int)((end - sp) / 8);
                if (nw > NW) nw = NW;
                memcpy(words, (const void*)sp, (size_t)nw * 8);
            }
        }
        ResumeThread(h);
    }
    CloseHandle(h);
    uint32_t g = host_to_guest(rip);
    if (g) { c->hostbt[c->nhost++] = g; c->host_rip_lifted = 1; }
    for (int i = 0; i < nw && c->nhost < SS_HOSTBT; i++) {
        g = host_to_guest(words[i]);
        if (g && (c->nhost == 0 || c->hostbt[c->nhost - 1] != g)) c->hostbt[c->nhost++] = g;
    }
}
#endif

static void capture_threads(uint64_t t_ppu)
{
    s_cap.nthr = 0; s_cap.total = 0; s_cap.parked = 0; s_cap.tier1 = 0; s_cap.tier2 = 0;
    s_cap.last_tid = 0; s_cap.strict_n = 0; s_cap.strict_ok = 0;
    uint64_t t_last = 0;
    const uint64_t now = ss_now_us();
    for (int i = 0; i < PPU_THREAD_MAX; i++) {
        const ppu_thread_info* ti = &g_ppu_threads[i];
        if (ti->state != PPU_THREAD_STATE_RUNNING && ti->state != PPU_THREAD_STATE_DETACHED) continue;
        const unsigned tid = (unsigned)i + 1;
        ss_thr* r = &s_thr[tid];
        ss_cap_thr* c = &s_cap.thr[s_cap.nthr++];
        memset(c, 0, sizeof *c);
        c->tid = tid;
        strncpy(c->name, ti->name[0] ? ti->name : (tid == 1 ? "main" : "?"), sizeof c->name - 1);
        s_cap.total++;
        if (r->state == 1 && r->gen == s_gen) {
            c->parked = 1;
            s_cap.parked++;
            c->at = r->at; c->tier = r->tier; c->num = r->num; c->obj = r->obj;
            c->ms = r->t_park_us > t_ppu ? (double)(r->t_park_us - t_ppu) / 1000.0 : 0.0;
            if (r->t_park_us > t_last) { t_last = r->t_park_us; s_cap.last_tid = (int)tid; }
            if (r->tier >= 2) s_cap.tier2++; else s_cap.tier1++;
            c->cb = r->cb_depth; c->br = r->br_depth; c->icall = r->icall_depth; c->vcall = r->vcall_sp;
            c->tramp = r->tramp;
            memcpy(c->brr, r->br, sizeof c->brr);
            c->r1 = (uint32_t)r->ctx.gpr[1]; c->lr = (uint32_t)r->ctx.lr;
            c->sc_ra = r->ctx.sc_ra; c->r2 = (uint32_t)r->ctx.gpr[2];
            const int sc = r->at == SS_AT_SC || (r->at == SS_IN_WAIT && ss_wait_is_syscall((int)r->num));
            c->ra0 = sc ? c->sc_ra : c->lr;
            c->ra0_word = (vm_base && is_code(c->ra0)) ? rd32(c->ra0 - 4) : 0;
            walk_chain(c, &r->ctx, tid);
            if (s_sr_ops.walk && vm_base) {
                /* The walk a save would run: continuations + the stack, up to
                 * the root (its record, if this thread entered one). */
                c->strict_rec = s_roots[tid].valid != 0;
                s_sr_ops.walk(&r->ctx, sc ? SS_AT_SC : SS_AT_HLE,
                              c->strict_rec ? &s_roots[tid].r : 0, &c->strict);
                c->strict_on = 1;
                s_cap.strict_n++;
                s_cap.strict_ok += c->strict.verdict == SS_SR_OK;
            }
        } else {
            c->sc_inflight  = s_ppu.sc_inflight && tid < (unsigned)s_ppu.inflight_n ? s_ppu.sc_inflight[tid] : 0;
            c->hle_inflight = s_ppu.hle_inflight && tid < (unsigned)s_ppu.inflight_n ? s_ppu.hle_inflight[tid] : 0;
            c->prof_pc = ti->prof_pc;
            c->tcia = (uint32_t)ti->ctx.cia; c->tlr = (uint32_t)ti->ctx.lr;   /* racy; main's is not live */
            if (r->visit_gen == s_gen && r->visits) {
                c->visits = r->visits; c->visit_at = r->visit_at; c->visit_num = r->visit_num;
                c->visit_refuse = r->visit_refuse; c->visit_lr = r->visit_lr;
                c->visit_ago_ms = (double)(now - r->visit_us) / 1000.0;
            }
#ifdef _WIN32
            sample_host(tid == 1 && s_ppu.main_host_tid ? s_ppu.main_host_tid : (unsigned long)ti->host_tid, c);
#endif
        }
    }
    s_cap.ppu_ms = t_last > t_ppu ? (double)(t_last - t_ppu) / 1000.0 : 0.0;
}

static void capture_spu(uint64_t t0)
{
    s_cap.nspu = 0; s_cap.spu_parked = 0;
    for (int i = 0; i < SS_SPU_MAX; i++) {
        ss_spu_slot* s = &s_spu[i];
        if (s->used != 1) continue;
        int k = s_cap.nspu++;
        s_cap.spu[k].tid = s->tid; s_cap.spu[k].group = s->group; s_cap.spu[k].kind = s->kind;
        s_cap.spu[k].irq_skips = s->irq_skips;
        if (s->state == 1 && s->gen == s_spu_gen) {
            s_cap.spu[k].parked = 1; s_cap.spu_parked++;
            s_cap.spu[k].where = s->where; s_cap.spu[k].d = s->d; s_cap.spu[k].foreign = s->foreign;
            s_cap.spu[k].ms = s->t_park_us > t0 ? (double)(s->t_park_us - t0) / 1000.0 : 0.0;
        } else {
            s_cap.spu[k].parked = 0; s_cap.spu[k].where = 0; s_cap.spu[k].foreign = 0;
            memset(&s_cap.spu[k].d, 0, sizeof s_cap.spu[k].d);
            if (s->ctx && s_spu_ops && s_spu_ops->describe) s_spu_ops->describe(s->ctx, &s_cap.spu[k].d);
        }
    }
    s_cap.spu_foreign = s_spu_foreign;
    s_cap.spu_foreign_ctx = s_spu_foreign_ctx;
    s_cap.spu_foreign_pc = s_spu_foreign_pc;
    s_cap.spu_foreign_img = s_spu_foreign_img;
}

/* ---------------------------------------------------------------------------
 * Reporting
 * -----------------------------------------------------------------------*/
static void fmt_at(char* b, size_t n, int at, uint32_t num, uint32_t obj)
{
    switch (at) {
    case SS_AT_SC:   snprintf(b, n, "sc:%u", num); break;
    case SS_AT_HLE:  snprintf(b, n, "hle:0x%08X", num); break;
    case SS_IN_WAIT: snprintf(b, n, "wait:%s:0x%X", ss_wait_name((int)num), obj); break;
    default:         snprintf(b, n, "-"); break;
    }
}

static void fmt_fn(char* b, size_t n, uint32_t a)
{
    const uint32_t s = s_ppu.func_start ? s_ppu.func_start(a) : 0;
    if (s) snprintf(b, n, "func_%08X+0x%X", s, a - s);
    else   snprintf(b, n, "0x%08X", a);
}

static int cmp_f(const void* a, const void* b)
{
    const float x = *(const float*)a, y = *(const float*)b;
    return x < y ? -1 : x > y;
}

static double pct(const float* v, unsigned n, double p)
{
    if (!n) return 0;
    static float tmp[SS_HIST];
    memcpy(tmp, v, n * sizeof *v);
    qsort(tmp, n, sizeof *tmp, cmp_f);
    unsigned i = (unsigned)(p * (n - 1) + 0.5);
    return tmp[i < n ? i : n - 1];
}

void ss_get_stats(ss_stats* o)
{
    memset(o, 0, sizeof *o);
    o->attempts = s_st.attempts; o->ok = s_st.ok; o->fail_ppu = s_st.fail_ppu;
    o->fail_spu = s_st.fail_spu; o->mixer_late = s_st.mixer_late; o->censuses = s_st.censuses;
    o->within_500 = s_st.within_500;
    o->strict_stops = s_st.strict_stops;
    o->stops = s_st.stops;
    o->watchdogs = (unsigned)s_watchdog_fired;
    const unsigned n = s_st.n < SS_HIST ? s_st.n : SS_HIST;
    o->ppu_p50 = pct(s_st.ppu, n, 0.5); o->ppu_p95 = pct(s_st.ppu, n, 0.95); o->ppu_max = pct(s_st.ppu, n, 1.0);
    o->stop_p50 = pct(s_st.stop, n, 0.5); o->stop_p95 = pct(s_st.stop, n, 0.95); o->stop_max = pct(s_st.stop, n, 1.0);
}

static void report(void)
{
    char b[96];
    const ss_cap_thr* last = 0;
    for (int i = 0; i < s_cap.nthr; i++) if ((int)s_cap.thr[i].tid == s_cap.last_tid) last = &s_cap.thr[i];
    if (last) fmt_at(b, sizeof b, last->at, last->num, last->obj); else strcpy(b, "-");
    const ss_walker_info* w = &s_cap.w1;
    char wk[96];
    if (!s_host.walker_info) strcpy(wk, "n/a");
    else snprintf(wk, sizeof wk, "%s get=0x%X put=0x%X%s%s refq=%u pend=%u",
                  w->get == w->put ? "idle" : (w->park_off != 0xFFFFFFFFu ? "park" :
                                               (w->acq_pos != 0xFFFFFFFFu ? "acquire" : "busy")),
                  w->get, w->put, w->park_off != 0xFFFFFFFFu ? " parked-at-selfjump" : "",
                  w->acq_pos != 0xFFFFFFFFu ? " at-acquire" : "", w->ref_q, w->pending);
    char sb[40] = "";
    if (s_cap.strict_n) snprintf(sb, sizeof sb, " strict=%d/%d", s_cap.strict_ok, s_cap.strict_n);
    fprintf(stderr, "[ss] census #%u t=%.1fs %s%s%s ppu=%.1fms %d/%d parked (tier1 %d, tier2 %d; last tid=%d '%s' at %s)"
                    " walker=%s %.1fms/%d pass(es) spu=%s%d/%d %.2fms foreign=%ld stop=%.1fms mixer=%s audioq=%d/%d%s\n",
            s_cap.attempt, s_cap.t_s, s_cap.ok ? "OK" : "FAIL", s_cap.ok ? "" : " ",
            s_cap.ok ? "" : s_cap.why, s_cap.ppu_ms, s_cap.parked, s_cap.total, s_cap.tier1, s_cap.tier2,
            s_cap.last_tid, last ? last->name : "-", b, wk, s_cap.walker_ms, s_cap.walker_passes,
            s_cap.spu_on ? "" : "off ", s_cap.spu_parked, s_cap.nspu, s_cap.spu_ms, s_cap.spu_foreign, s_cap.stop_ms,
            !s_cap.mix_live ? "none" : (s_cap.mix_parked ? "parked" : "LATE"),
            s_cap.mix_fill, s_cap.mix_cap, sb);
    /* stragglers (PPU) */
    for (int i = 0; i < s_cap.nthr; i++) {
        const ss_cap_thr* c = &s_cap.thr[i];
        if (c->parked) {
            if (s_cfg.verbose) {
                fmt_at(b, sizeof b, c->at, c->num, c->obj);
                fprintf(stderr, "[ss]   tid=%u '%s' tier%d %s %.1fms cb=%d br=%d frames=%d\n",
                        c->tid, c->name, c->tier, b, c->ms, c->cb, c->br, c->nf);
            }
            continue;
        }
        char v[96] = "never reached a safepoint during the stop";
        if (c->visits) {
            fmt_at(b, sizeof b, c->visit_at, c->visit_num, 0);
            snprintf(v, sizeof v, "%u safepoint visit(s), last %s %.1fms ago lr=0x%08X refused=%s",
                     c->visits, b, c->visit_ago_ms, c->visit_lr, k_refuse[c->visit_refuse]);
        }
        char hb[160] = "";
        int p = 0;
        for (int k = 0; k < c->nhost && p < 140; k++)
            p += snprintf(hb + p, sizeof hb - p, " func_%08X", c->hostbt[k]);
        fprintf(stderr, "[ss]   STRAGGLER tid=%u '%s' in sc=%u hle=%s prof_pc=0x%08X cia=0x%08X lr=0x%08X;"
                        " %s; host:%s%s\n",
                c->tid, c->name, c->sc_inflight, c->hle_inflight ? c->hle_inflight : "-",
                c->prof_pc, c->tcia, c->tlr, v, c->host_rip_lifted ? " (in lifted code)" : "",
                c->nhost ? hb : " (no lifted frame)");
    }
    /* SPU */
    for (int k = 0; k < s_cap.nspu; k++) {
        if (s_cap.spu[k].parked && !s_cfg.verbose) continue;
        const ss_spu_desc* d = &s_cap.spu[k].d;
        fprintf(stderr, "[ss]   spu tid=0x%X group=0x%X %s %s%s %.2fms pc=0x%05X img=%u depth=%u irq=%d resv=%d irq-skips=%u\n",
                s_cap.spu[k].tid, s_cap.spu[k].group, s_cap.spu[k].parked ? "parked" : "NOT PARKED",
                s_cap.spu[k].parked ? spu_where_name(s_cap.spu[k].where) : "-",
                s_cap.spu[k].foreign ? " (foreign ctx)" : "", s_cap.spu[k].ms,
                d->pc, d->image_id, d->host_depth, d->irq_saved, d->resv_valid, s_cap.spu[k].irq_skips);
    }
    if (s_cap.spu_on && s_cfg.spu_expect && s_cap.nspu != s_cfg.spu_expect) {
        static int last_n = -1;
        if (last_n != s_cap.nspu) {
            last_n = s_cap.nspu;
            fprintf(stderr, "[ss] M0 CHECK: %d SPU host thread(s) registered, expected %d (SS_SPU_EXPECT)\n",
                    s_cap.nspu, s_cfg.spu_expect);
        }
    }
    if (s_cap.spu_foreign && s_cap.spu_foreign_ctx) {
        /* once per distinct context */
        static const void* seen[16];
        static int nseen;
        int known = 0;
        for (int i = 0; i < nseen; i++) if (seen[i] == s_cap.spu_foreign_ctx) known = 1;
        if (!known) {
            if (nseen < 16) seen[nseen++] = s_cap.spu_foreign_ctx;
            fprintf(stderr, "[ss] M0 CHECK: SPU code ran on a context that is not a registered SPU"
                            " thread's while SPUs were parking (ctx=%p pc=0x%05X img=%u; %ld park"
                            " point(s) this stop) -- an extra SPU context is live (policy module,"
                            " async job, raw SPU?)\n",
                    s_cap.spu_foreign_ctx, s_cap.spu_foreign_pc, s_cap.spu_foreign_img, s_cap.spu_foreign);
        }
    }
    if (s_cap.unreg_visits) {
        static long last_u = 0;
        if (s_cap.unreg_visits != last_u) {
            last_u = s_cap.unreg_visits;
            fprintf(stderr, "[ss] note: %ld safepoint visit(s) from contexts with no guest thread id"
                            " (host-thread callbacks) -- never parked\n", s_cap.unreg_visits);
        }
    }
    ss_stats st;
    ss_get_stats(&st);
    char ss[48] = "";
    if (s_sr_ops.walk) snprintf(ss, sizeof ss, "; strict-pass stops=%u", st.strict_stops);
    fprintf(stderr, "[ss] summary: attempts=%u ok=%u (%.1f%%) within500=%u (%.1f%%) fail: ppu=%u spu=%u;"
                    " mixer-late=%u; ppu ms p50=%.1f p95=%.1f max=%.1f; stop ms p50=%.1f p95=%.1f max=%.1f%s\n",
            st.attempts, st.ok, st.attempts ? 100.0 * st.ok / st.attempts : 0.0,
            st.within_500, st.attempts ? 100.0 * st.within_500 / st.attempts : 0.0,
            st.fail_ppu, st.fail_spu, st.mixer_late, st.ppu_p50, st.ppu_p95, st.ppu_max,
            st.stop_p50, st.stop_p95, st.stop_max, ss);
    fflush(stderr);
}

/* Where the chains text of a stop goes: the SS_CHAINS file (a census), or a
 * save's CHNS section (the same text, written into the image). */
typedef struct chains_out { FILE* f; ss_writer* w; } chains_out;
#if defined(__GNUC__) || defined(__clang__)
__attribute__((format(printf, 2, 3)))
#endif
static void ch_printf(chains_out* o, const char* fmt, ...)
{
    va_list ap;
    va_start(ap, fmt);
    if (o->f) vfprintf(o->f, fmt, ap);
    else ss_text_vprintf(o->w, fmt, ap);
    va_end(ap);
}

/* One stop's block: its census line, every thread (parked: its chain and
 * strict walk; not parked: a straggler line), every SPU, "end census". */
static void chains_emit(chains_out* o)
{
    char b[96], fn[48];
    ch_printf(o, "census %u t=%.3f status=%s%s%s ppu_ms=%.2f spu_ms=%.3f walker_ms=%.2f stop_ms=%.2f"
                 " threads=%d parked=%d tier1=%d tier2=%d spu=%d/%d audioq=%d/%d",
              s_cap.attempt, s_cap.t_s, s_cap.ok ? "ok" : "fail", s_cap.ok ? "" : ":", s_cap.ok ? "" : s_cap.why,
              s_cap.ppu_ms, s_cap.spu_ms, s_cap.walker_ms, s_cap.stop_ms, s_cap.total, s_cap.parked,
              s_cap.tier1, s_cap.tier2, s_cap.spu_parked, s_cap.nspu, s_cap.mix_fill, s_cap.mix_cap);
    if (s_cap.strict_n) ch_printf(o, " strict=%d/%d", s_cap.strict_ok, s_cap.strict_n);
    ch_printf(o, "\n");
    for (int i = 0; i < s_cap.nthr; i++) {
        const ss_cap_thr* c = &s_cap.thr[i];
        if (!c->parked) {
            ch_printf(o, "straggler tid=%u name=\"%s\" sc=%u hle=%s prof_pc=0x%08X visits=%u refused=%s host=",
                      c->tid, c->name, c->sc_inflight, c->hle_inflight ? c->hle_inflight : "-", c->prof_pc,
                      c->visits, k_refuse[c->visit_refuse]);
            for (int k = 0; k < c->nhost; k++) ch_printf(o, "%sfunc_%08X", k ? "," : "", c->hostbt[k]);
            ch_printf(o, "\n");
            continue;
        }
        fmt_at(b, sizeof b, c->at, c->num, c->obj);
        ch_printf(o, "thread tid=%u name=\"%s\" tier=%d at=%s ms=%.2f cb=%d br=%d icall=%d vcall=%d"
                     " r1=0x%08X r2=0x%08X lr=0x%08X sc_ra=0x%08X\n",
                  c->tid, c->name, c->tier, b, c->ms, c->cb, c->br, c->icall, c->vcall,
                  c->r1, c->r2, c->lr, c->sc_ra);
        for (int k = 0; k < c->br && k < SS_BRIDGE_MAX; k++)
            ch_printf(o, "  bridge %d nid=0x%08X caller_r1=0x%08X slice_r1=0x%08X caller_r2=0x%08X\n",
                      k, c->brr[k].nid, c->brr[k].caller_r1, c->brr[k].slice_r1, c->brr[k].caller_r2);
        fmt_fn(fn, sizeof fn, c->ra0);
        ch_printf(o, "  ra0 ra=0x%08X %s link=%s\n", c->ra0, fn, link_kind(c->ra0_word));
        for (int k = 0; k < c->nf; k++) {
            const ss_frame* fr = &c->f[k];
            fmt_fn(fn, sizeof fn, fr->ra);
            const uint32_t tgt = call_target(fr->ra, fr->word);
            if (tgt)
                ch_printf(o, "  frame %d sp=0x%08X ra=0x%08X %s link=%s calls=0x%08X\n",
                          k, fr->sp, fr->ra, fn, link_kind(fr->word), tgt);
            else
                ch_printf(o, "  frame %d sp=0x%08X ra=0x%08X %s link=%s\n",
                          k, fr->sp, fr->ra, fn, link_kind(fr->word));
        }
        ch_printf(o, "  end %s depth=%d\n", c->end, c->nf);
        if (c->strict_on) {
            /* "  strict <verdict>": the walk a save would run (ss_sr_ops.walk).
             * ok | no-ra | not-covered (missing / unmodelled / partial) |
             * refused:<ppu_resume error>; missing= lists every return address
             * of the chain with no continuation (ready for the --cont-list). */
            const ss_sr_walk_out* w = &c->strict;
            static const char* const k_end[] = { "none", "lr", "zero-bc", "noreturn" };
            static const char* const k_nc[] = { "?", "missing", "unmodelled", "partial" };
            char v[64];
            if (w->verdict == SS_SR_OK) strcpy(v, "ok");
            else if (w->verdict == SS_SR_NO_RA) strcpy(v, "no-ra");
            else if (w->verdict == SS_SR_NOT_COVERED)
                snprintf(v, sizeof v, "not-covered:%s", k_nc[(unsigned)w->why < 4 ? w->why : 0]);
            else if (w->verdict >= SS_SR_REFUSED_BASE)
                snprintf(v, sizeof v, "refused:%s", s_sr_ops.strerror ? s_sr_ops.strerror(w->verdict - SS_SR_REFUSED_BASE) : "?");
            else snprintf(v, sizeof v, "?%d", w->verdict);
            ch_printf(o, "  strict %s frames=%d end=%s rec=%d", v, w->frames,
                      k_end[(unsigned)w->root < 4 ? w->root : 0], c->strict_rec);
            if (w->verdict != SS_SR_OK && w->err_ra) ch_printf(o, " at=0x%08X", w->err_ra);
            for (int k = 0; k < w->nmiss && k < SS_SRW_MAXMISS; k++)
                ch_printf(o, "%s0x%08X", k ? "," : " missing=", w->miss[k]);
            ch_printf(o, "\n");
        }
    }
    for (int k = 0; k < s_cap.nspu; k++) {
        const ss_spu_desc* d = &s_cap.spu[k].d;
        ch_printf(o, "spu tid=0x%X group=0x%X kind=%s %s where=%s ms=%.3f pc=0x%05X img=%u depth=%u status=0x%X"
                     " irq=%d resv=%d foreign=%d\n",
                  s_cap.spu[k].tid, s_cap.spu[k].group, s_cap.spu[k].kind == SS_SPU_FALLBACK ? "fallback" : "lifted",
                  s_cap.spu[k].parked ? "parked" : "not-parked",
                  s_cap.spu[k].parked ? spu_where_name(s_cap.spu[k].where) : "-", s_cap.spu[k].ms,
                  d->pc, d->image_id, d->host_depth, d->status, d->irq_saved, d->resv_valid,
                  s_cap.spu[k].foreign);
    }
    ch_printf(o, "end census %u\n", s_cap.attempt);
}

static void write_chains(void)
{
    if (!s_cfg.chains_path[0]) return;
    /* One file per run: the first census of this process truncates it. */
    static int s_opened = 0;
    FILE* f = fopen(s_cfg.chains_path, s_opened ? "a" : "w");
    if (!f) {
        static int warned = 0;
        if (!warned++) fprintf(stderr, "[ss] cannot open %s for writing\n", s_cfg.chains_path);
        return;
    }
    if (!s_opened) {
        s_opened = 1;
        fprintf(f, "# ss_chains: save-state census (runtime/savestate/ss_core.c), period %.1f s,"
                   " tier 1 %u ms, timeout %u ms; summarise with tools/ss_census.py\n",
                s_cfg.period_s, s_cfg.tier1_ms, s_cfg.timeout_ms);
    }
    chains_out o = { f, NULL };
    chains_emit(&o);
    fclose(f);
}

/* ---------------------------------------------------------------------------
 * Requests, eligibility and reasons (M4a; see ss_core.h)
 *
 * One request at a time in s_rq: a submitter (any thread) takes it from FREE
 * to FILLING with a compare-exchange, copies the request and publishes it
 * QUEUED; the coordinator takes it ACTIVE, runs its stops and, when done,
 * sets it FREE before calling done() (so done may submit the next one).
 * Everything else in s_rq is the coordinator's.
 * -----------------------------------------------------------------------*/
static const char* const k_purpose[SS_P__N] = { "?", "census", "save", "load", "hold", "selftest" };
static const char* purpose_name(int p) { return (p > 0 && p < SS_P__N) ? k_purpose[p] : "?"; }

static const struct { const char* name; const char* text; } k_reason[SS_REASON__N] = {
    { "ok",            "done" },
    { "not-yet",       "this part of save states is not built yet" },
    { "off",           "save states are turned off (SAVESTATES=0)" },
    { "booting",       "available once the game is running" },
    { "debug-switch",  "not available with this debug switch set" },
    { "thread-busy",   "the game is busy" },
    { "callback",      "the game is busy" },
    { "game-saving",   "the game is saving its progress, try again in a moment" },
    { "file-write",    "the game is installing or writing data" },
    { "transition",    "the game is busy" },
    { "bridge",        "the game is busy" },
    { "trampoline",    "the game is busy" },
    { "not-resumable", "the game is busy" },
    { "no-root",       "the game is busy" },
    { "spu-busy",      "the game is busy" },
    { "spu-extra",     "the game is busy" },
    { "audio",         "the game is busy" },
    { "gpu",           "the game is busy" },
    { "host-guest",    "the game is busy" },
    { "section",       "the game is busy" },
    { "capture",       "the state could not be captured" },
    { "image",         "this save state cannot be loaded (damaged, or made by another build)" },
    { "writing",       "a save state is still being written, try again in a moment" },
};
const char* ss_reason_name(int r) { return (r >= 0 && r < SS_REASON__N) ? k_reason[r].name : "?"; }
const char* ss_reason_text(int r) { return (r >= 0 && r < SS_REASON__N) ? k_reason[r].text : "the game is busy"; }

/* ---- transitions (the table-busy counters) ------------------------------- */
static volatile long s_tr[SS_TR__N];
void ss_transition_begin(int w) { if (w >= 0 && w < SS_TR__N) InterlockedIncrement(&s_tr[w]); }
void ss_transition_end(int w)
{
    if (w < 0 || w >= SS_TR__N) return;
    for (;;) {                                        /* never below zero: an unpaired end is ignored */
        const long v = s_tr[w];
        if (v <= 0 || InterlockedCompareExchange(&s_tr[w], v - 1, v) == v) return;
    }
}

/* ---- checks the rest of the runtime adds ---------------------------------- */
#define SS_CHECK_MAX 8
static struct { volatile long ready; int reason; ss_check_fn fn; } s_chk[SS_CHECK_MAX];
static volatile long s_nchk;
void ss_add_check(int reason, ss_check_fn fn)
{
    if (!fn) return;
    const long i = InterlockedIncrement(&s_nchk) - 1;
    if (i >= SS_CHECK_MAX) {
        fprintf(stderr, "[ss] WARNING: more than %d eligibility checks -- one for '%s' is not kept\n",
                SS_CHECK_MAX, ss_reason_name(reason));
        return;
    }
    s_chk[i].reason = reason;
    s_chk[i].fn = fn;
    InterlockedExchange(&s_chk[i].ready, 1);
}

/* ---- the SPU host waits a strict save accepts ----------------------------- */
/* Besides a drain hop (an exact pc), an SPU may be parked only in a host wait
 * the title's SPU study audited as exact or restartable (ss_set_spu_audited;
 * see ss_core.h). Image ids are per title, so the toolkit's own table is
 * empty: with no title table only drain hops pass. SS_SPU_AUDITED=img:where:
 * pc,... (or "none") replaces the table for an experiment. */
#define SS_AUDIT_MAX 32
static ss_spu_audit s_audit[SS_AUDIT_MAX];         /* in force */
static int s_naudit;
static ss_spu_audit s_audit_title[SS_AUDIT_MAX];   /* the title's (ss_set_spu_audited) */
static int s_naudit_title;

static int where_from_name(const char* s, size_t n)
{
    static const int k[] = { SS_SPU_AT_HOP, SS_SPU_W_CHANNEL, SS_SPU_W_SIGNAL, SS_SPU_W_EQUEUE };
    for (size_t i = 0; i < sizeof k / sizeof k[0]; i++) {
        const char* nm = spu_where_name(k[i]);
        if (strlen(nm) == n && !strncmp(nm, s, n)) return k[i];
    }
    return 0;
}

static void audit_configure(const char* spec)
{
    s_naudit = 0;
    if (!spec || !*spec) {
        memcpy(s_audit, s_audit_title, sizeof s_audit);
        s_naudit = s_naudit_title;
        return;
    }
    for (const char* p = spec; *p && s_naudit < SS_AUDIT_MAX;) {   /* "41:ch-wait:0x1178,..." */
        const size_t n = strcspn(p, ",");
        char tok[64];
        if (n && n < sizeof tok) {
            memcpy(tok, p, n);
            tok[n] = 0;
            char* c1 = strchr(tok, ':');
            char* c2 = c1 ? strchr(c1 + 1, ':') : 0;
            if (c1 && c2) {
                const int w = where_from_name(c1 + 1, (size_t)(c2 - c1 - 1));
                if (w) {
                    s_audit[s_naudit].image_id = (uint32_t)strtoul(tok, 0, 10);
                    s_audit[s_naudit].where = w;
                    s_audit[s_naudit].pc = (uint32_t)strtoul(c2 + 1, 0, 16);
                    s_naudit++;
                }
            }
        }
        p += n;
        if (*p == ',') p++;
    }
}

void ss_set_spu_audited(const ss_spu_audit* rows, int n)
{
    if (n < 0 || !rows) n = 0;
    if (n > SS_AUDIT_MAX) n = SS_AUDIT_MAX;
    memcpy(s_audit_title, rows, (size_t)n * sizeof *rows);
    s_naudit_title = n;
    audit_configure(s_cfg.spu_audited);               /* (an SS_SPU_AUDITED override stays) */
    if (g_ss_armed) {
        fprintf(stderr, "[ss] strict saves accept %d audited SPU host wait(s) besides drain hops%s\n",
                s_naudit, s_cfg.spu_audited[0] ? " (SS_SPU_AUDITED)" : " (the title's table)");
        fflush(stderr);
    }
}

static int spu_audited(const ss_spu_desc* d, int where)
{
    for (int i = 0; i < s_naudit; i++)
        if (s_audit[i].image_id == d->image_id && s_audit[i].where == where && s_audit[i].pc == d->pc)
            return 1;
    return 0;
}

/* ---- the request slot ----------------------------------------------------- */
enum { RQ_FREE = 0, RQ_FILLING, RQ_QUEUED, RQ_ACTIVE };
static struct {
    volatile long state;
    ss_request    r;
    unsigned      seq, attempts;
    double        stopped_ms;                /* the stops' total length */
    uint64_t      t_submit, t_take;
    int           reason;                    /* the last stop's (or pre-check's) first blocker */
    int           pre_reason;                /* the pre-check's last blocker (logged when it changes) */
    char          detail[96], why[192];
    int           s3[SS_W__COUNT], s1, s2;   /* the eligible stop's parks by kind */
    int           validated;                 /* a LOAD's image passed its checks (once per request) */
} s_rq;

/* The fidelity check after this request's restore: SS_VERIFY=1 always, =0
 * never; by default a selftest's, or a request that asks (SS_RQ_VERIFY). */
static int rq_verify(void)
{
    if (s_cfg.verify == 0) return 0;
    if (s_cfg.verify == 1) return 1;
    return (s_rq.r.flags & SS_RQ_VERIFY) || s_rq.r.purpose == SS_P_SELFTEST;
}
static volatile long     s_rq_seq;
static ss_request_result s_last;
static struct { ss_request_stats p[SS_P__N]; } s_rqs;   /* [0]: unused (ss_get_request_stats sums) */
/* The pause of every captured SAVE's eligible stop (its percentiles). */
#define SS_PAUSE_HIST 256
static float    s_pause[SS_PAUSE_HIST];
static unsigned s_npause;

int ss_request_submit(const ss_request* r)
{
    if (!r || r->purpose < SS_P_CENSUS || r->purpose >= SS_P__N) return SS_R_INVALID;
    if (!g_ss_armed) return SS_R_OFF;
    if (InterlockedCompareExchange(&s_rq.state, RQ_FILLING, RQ_FREE) != RQ_FREE) return SS_R_BUSY;
    s_rq.r = *r;
    if (!(s_rq.r.give_up_s > 0)) s_rq.r.give_up_s = 3.0;
    s_rq.attempts = 0;                                /* (the slot is the submitter's until QUEUED) */
    s_rq.stopped_ms = 0;
    s_rq.validated = 0;
    s_rq.reason = s_rq.pre_reason = SS_REASON_OK;
    s_rq.detail[0] = 0;
    s_rq.why[0] = 0;
    s_rq.seq = (unsigned)InterlockedIncrement(&s_rq_seq);
    s_rq.t_submit = ss_now_us();
    InterlockedExchange(&s_rq.state, RQ_QUEUED);
    wake_coordinator();
    return SS_R_QUEUED;
}

int ss_busy(void) { return s_rq.state != RQ_FREE; }

void ss_last_request(ss_request_result* out) { if (out) *out = s_last; }

void ss_get_request_stats(int purpose, ss_request_stats* o)
{
    memset(o, 0, sizeof *o);
    for (int p = 1; p < SS_P__N; p++) {
        if (purpose && p != purpose) continue;
        const ss_request_stats* s = &s_rqs.p[p];
        o->done += s->done; o->ok += s->ok; o->not_yet += s->not_yet; o->refused += s->refused;
        o->attempts += s->attempts;
        for (int k = 0; k < SS_REASON__N; k++) o->by_reason[k] += s->by_reason[k];
        if (s->eligible_ms_max > o->eligible_ms_max) o->eligible_ms_max = s->eligible_ms_max;
        o->captured += s->captured;
    }
    if (purpose == 0 || purpose == SS_P_SAVE) {
        const unsigned n = s_npause < SS_PAUSE_HIST ? s_npause : SS_PAUSE_HIST;
        o->pause_p50 = pct(s_pause, n, 0.5);
        o->pause_p95 = pct(s_pause, n, 0.95);
        o->pause_max = pct(s_pause, n, 1.0);
    }
}

void ss_request_summary(const char* when)
{
    char b[900];
    int p = 0;
    b[0] = 0;
    for (int k = 1; k < SS_P__N && p < (int)sizeof b - 120; k++) {
        const ss_request_stats* s = &s_rqs.p[k];
        if (!s->done) continue;
        p += snprintf(b + p, sizeof b - p, "%s%s %u (ok %u", p ? "; " : "", purpose_name(k), s->done, s->ok);
        if (s->not_yet) p += snprintf(b + p, sizeof b - p, ", not-yet %u", s->not_yet);
        if (s->refused) {
            p += snprintf(b + p, sizeof b - p, ", refused %u:", s->refused);
            for (int r = 0; r < SS_REASON__N && p < (int)sizeof b - 60; r++)
                if (s->by_reason[r]) p += snprintf(b + p, sizeof b - p, " %s x%u", ss_reason_name(r), s->by_reason[r]);
        }
        p += snprintf(b + p, sizeof b - p, ", %u stop(s)", s->attempts);
        if (s->eligible_ms_max > 0 && k != SS_P_CENSUS)
            p += snprintf(b + p, sizeof b - p, ", eligible within %.0f ms", s->eligible_ms_max);
        if (k == SS_P_SAVE && s->captured) {
            ss_request_stats t;
            ss_get_request_stats(SS_P_SAVE, &t);
            p += snprintf(b + p, sizeof b - p, ", %u captured, pause ms p50=%.1f p95=%.1f max=%.1f",
                          s->captured, t.pause_p50, t.pause_p95, t.pause_max);
        }
        p += snprintf(b + p, sizeof b - p, ")");
    }
    if (!p) return;
    fprintf(stderr, "[ss] requests %s: %s\n", when ? when : "", b);
    fflush(stderr);
}

static void rq_atexit(void) { ss_request_summary("exit"); }

static int blocked(int reason, const char* detail, const char* fmt, ...)
{
    s_rq.reason = reason;
    snprintf(s_rq.detail, sizeof s_rq.detail, "%s", detail ? detail : "");
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(s_rq.why, sizeof s_rq.why, fmt, ap);
    va_end(ap);
    return reason;
}

static void strict_verdict(const ss_sr_walk_out* w, char* v, size_t n)
{
    static const char* const k_nc[] = { "?", "missing", "unmodelled", "partial" };
    if (w->verdict == SS_SR_OK) snprintf(v, n, "ok");
    else if (w->verdict == SS_SR_NO_RA) snprintf(v, n, "no-ra");
    else if (w->verdict == SS_SR_NOT_COVERED)
        snprintf(v, n, "not-covered:%s", k_nc[(unsigned)w->why < 4 ? w->why : 0]);
    else if (w->verdict >= SS_SR_REFUSED_BASE)
        snprintf(v, n, "refused:%s", s_sr_ops.strerror ? s_sr_ops.strerror(w->verdict - SS_SR_REFUSED_BASE) : "?");
    else snprintf(v, n, "?%d", w->verdict);
}

/* What every stop waits for, converged or not: the game's state rather than
 * one thread's park -- and the better reason when a stop times out (a thread
 * stuck in the game's own save is "saving", not "busy"). */
static int world_check(void)
{
    if (s_debug_switch) return blocked(SS_REASON_DEBUG_SWITCH, s_debug_switch, "%s is set", s_debug_switch);
    if (co.last_flip == 0) return blocked(SS_REASON_BOOTING, "", "no flip yet");
    const long n = s_nchk < SS_CHECK_MAX ? s_nchk : SS_CHECK_MAX;
    for (long i = 0; i < n; i++) {
        if (!s_chk[i].ready) continue;
        char w[96];
        w[0] = 0;
        if (s_chk[i].fn(w, sizeof w)) return blocked(s_chk[i].reason, w, "%s", w);
    }
    if (s_tr[SS_TR_PPU_THREAD] > 0)
        return blocked(SS_REASON_TRANSITION, "a thread starting or exiting",
                       "%ld PPU thread(s) being created or exiting", s_tr[SS_TR_PPU_THREAD]);
    if (s_tr[SS_TR_SPU_THREAD] > 0)
        return blocked(SS_REASON_TRANSITION, "an SPU thread starting or ending",
                       "%ld SPU host thread(s) starting or ending", s_tr[SS_TR_SPU_THREAD]);
    return SS_REASON_OK;
}

/* A converged stop, everything still parked: may it be saved (strict) or
 * discarded by a load (lenient)? Returns the first blocking reason. */
static int eligibility(int strict, int spu_ok)
{
    const int w = world_check();
    if (w) return w;
    memset(s_rq.s3, 0, sizeof s_rq.s3);
    s_rq.s1 = s_rq.s2 = 0;
    for (int i = 0; i < s_cap.nthr; i++) {
        const ss_cap_thr* c = &s_cap.thr[i];
        char at[64];
        if (!c->parked) return blocked(SS_REASON_THREAD_BUSY, c->name, "tid=%u '%s' did not park", c->tid, c->name);
        fmt_at(at, sizeof at, c->at, c->num, c->obj);
        if (c->cb > 0)
            return blocked(SS_REASON_CALLBACK, c->name, "tid=%u '%s' %s inside a guest callback", c->tid, c->name, at);
        if (c->at == SS_IN_WAIT && c->num < SS_W__COUNT) s_rq.s3[c->num]++;   /* recorded: the M4c resumers */
        else if (c->at == SS_AT_SC) s_rq.s1++;
        else s_rq.s2++;
        if (!strict) continue;                        /* a load discards a park wherever it is */
        if (c->br > 0)
            return blocked(SS_REASON_BRIDGE, c->name, "tid=%u '%s' %s inside a libsre bridge (nid 0x%08X)",
                           c->tid, c->name, at, c->brr[0].nid);
        if (c->tramp)
            return blocked(SS_REASON_TRAMPOLINE, c->name, "tid=%u '%s' %s with a trampoline pending", c->tid, c->name, at);
        if (!c->strict_on)
            return blocked(SS_REASON_NOT_RESUMABLE, c->name, "tid=%u '%s': this build has no strict walk"
                           " (runtime/ppu/ppu_selfresume.cpp)", c->tid, c->name);
        if (!c->strict_rec)
            return blocked(SS_REASON_NO_ROOT, c->name, "tid=%u '%s' %s has no root record", c->tid, c->name, at);
        if (c->strict.verdict != SS_SR_OK) {
            char v[64];
            strict_verdict(&c->strict, v, sizeof v);
            return blocked(SS_REASON_NOT_RESUMABLE, c->name, "tid=%u '%s' %s: strict %s at=0x%08X",
                           c->tid, c->name, at, v, c->strict.err_ra);
        }
    }
    int nreg = 0;
    for (int i = 0; i < SS_SPU_MAX; i++) if (s_spu[i].used == 1) nreg++;
    if (!s_cfg.spu && nreg)
        return blocked(SS_REASON_SPU_BUSY, "SPU", "%d SPU host thread(s) left running (SS_SPU=0)", nreg);
    if (s_cap.spu_foreign)
        return blocked(SS_REASON_SPU_EXTRA, "SPU", "%ld park point(s) on an SPU context no registered thread"
                       " owns (ctx=%p pc=0x%05X img=%u)", s_cap.spu_foreign, s_cap.spu_foreign_ctx,
                       s_cap.spu_foreign_pc, s_cap.spu_foreign_img);
    for (int k = 0; k < s_cap.nspu; k++) {
        const ss_spu_desc* d = &s_cap.spu[k].d;
        char who[24];
        snprintf(who, sizeof who, "SPU 0x%X", s_cap.spu[k].tid);
        if (!s_cap.spu[k].parked)
            return blocked(SS_REASON_SPU_BUSY, who, "spu tid=0x%X did not park in %u ms (pc=0x%05X img=%u)",
                           s_cap.spu[k].tid, s_cfg.spu_timeout_ms, d->pc, d->image_id);
        if (s_cap.spu[k].foreign)
            return blocked(SS_REASON_SPU_EXTRA, who, "spu tid=0x%X parked running a context not its own",
                           s_cap.spu[k].tid);
        if (!strict) continue;
        if (s_cap.spu[k].kind == SS_SPU_FALLBACK)
            return blocked(SS_REASON_SPU_EXTRA, who, "spu tid=0x%X is a PPU-fallback SPU thread (its state"
                           " lives in a host function)", s_cap.spu[k].tid);
        if (d->irq_saved)
            return blocked(SS_REASON_SPU_BUSY, who, "spu tid=0x%X: an interrupt handler in flight", s_cap.spu[k].tid);
        if (s_cap.spu[k].where != SS_SPU_AT_HOP && !spu_audited(d, s_cap.spu[k].where))
            return blocked(SS_REASON_SPU_BUSY, who, "spu tid=0x%X parked at an unaudited host wait %s"
                           " pc=0x%05X img=%u", s_cap.spu[k].tid, spu_where_name(s_cap.spu[k].where),
                           d->pc, d->image_id);
    }
    if (!spu_ok)
        return blocked(SS_REASON_SPU_BUSY, "SPU", "the SPUs did not all park in %u ms", s_cfg.spu_timeout_ms);
    if (s_cap.mix_live && !s_cap.mix_parked)
        return blocked(SS_REASON_AUDIO, "audio", "the cellAudio mixer did not park in %u ms", s_cfg.mixer_timeout_ms);
    if (strict && s_host.walker_info) {
        const ss_walker_info* wk = &s_cap.w1;
        const int at_rest = wk->get == wk->put || wk->park_off != 0xFFFFFFFFu || wk->acq_pos != 0xFFFFFFFFu;
        if (!at_rest || wk->pumping)
            return blocked(SS_REASON_GPU, "graphics", "the RSX walker is %s (get=0x%X put=0x%X)",
                           wk->pumping ? "being pumped" : "busy", wk->get, wk->put);
    }
    if (s_cap.unreg_visits)
        return blocked(SS_REASON_HOST_GUEST, "a host callback", "%ld safepoint visit(s) from contexts with no"
                       " guest thread id", s_cap.unreg_visits);
    s_rq.reason = SS_REASON_OK;
    s_rq.detail[0] = 0;
    s_rq.why[0] = 0;
    return SS_REASON_OK;
}

/* A stop that timed out: the game's state first, then the first straggler. */
static int abort_reason(void)
{
    const int w = world_check();
    if (w) return w;
    for (int i = 0; i < s_cap.nthr; i++) {
        const ss_cap_thr* c = &s_cap.thr[i];
        if (c->parked) continue;
        const int ref = c->visits ? c->visit_refuse : REFUSE_NONE;
        const int r = ref == REFUSE_CB ? SS_REASON_CALLBACK : ref == REFUSE_BRIDGE ? SS_REASON_BRIDGE :
                      ref == REFUSE_TRAMP ? SS_REASON_TRAMPOLINE : SS_REASON_THREAD_BUSY;
        return blocked(r, c->name, "tid=%u '%s' did not park in %u ms (sc=%u hle=%s, %u safepoint visit(s),"
                       " refused=%s)", c->tid, c->name, s_cfg.timeout_ms, c->sc_inflight,
                       c->hle_inflight ? c->hle_inflight : "-", c->visits, k_refuse[c->visit_refuse]);
    }
    return blocked(SS_REASON_THREAD_BUSY, "", "the stop timed out");
}

static void parks_text(char* b, size_t n)
{
    size_t p = 0;
    b[0] = 0;
    for (int k = 1; k < SS_W__COUNT && p + 24 < n; k++)
        if (s_rq.s3[k]) p += (size_t)snprintf(b + p, n - p, "%s%s %d", p ? ", " : "", ss_wait_name(k), s_rq.s3[k]);
    if (s_rq.s1 && p + 24 < n) p += (size_t)snprintf(b + p, n - p, "%ssc %d", p ? ", " : "", s_rq.s1);
    if (s_rq.s2 && p + 24 < n) p += (size_t)snprintf(b + p, n - p, "%shle %d", p ? ", " : "", s_rq.s2);
}

/* One line per stop of a request that is not a census (the first three, every
 * tenth and the eligible one): no "census" tag, so tools/ss_census.py does
 * not count it, and no STRAGGLER lines for the same reason. */
static void attempt_line(int reason)
{
    const unsigned n = s_rq.attempts;
    if (!(n <= 3 || n % 10 == 0 || reason == SS_REASON_OK || s_cfg.verbose)) return;
    const int strict = s_cap.purpose != SS_P_LOAD;
    char v[400];
    if (reason == SS_REASON_OK) {
        char pk[200];
        parks_text(pk, sizeof pk);
        snprintf(v, sizeof v, "eligible (%s); parks: %s", strict ? "strict" : "lenient", pk);
    } else {
        snprintf(v, sizeof v, "refused: %s (%s)%s%s", ss_reason_name(reason), s_rq.detail,
                 strcmp(s_rq.why, s_rq.detail) ? " " : "", strcmp(s_rq.why, s_rq.detail) ? s_rq.why : "");
    }
    fprintf(stderr, "[ss] %s #%u t=%.1fs attempt %u: %s%s ppu=%.1fms %d/%d parked spu=%d/%d stop=%.1fms -> %s\n",
            purpose_name(s_cap.purpose), s_cap.attempt, s_cap.t_s, n, s_cap.ok ? "converged" : "FAIL ",
            s_cap.ok ? "" : s_cap.why, s_cap.ppu_ms, s_cap.parked, s_cap.total, s_cap.spu_parked, s_cap.nspu,
            s_cap.stop_ms, v);
    for (int i = 0; i < s_cap.nthr && !s_cap.ok; i++) {
        const ss_cap_thr* c = &s_cap.thr[i];
        if (c->parked) continue;
        char hb[160] = "";
        int p = 0;
        for (int k = 0; k < c->nhost && p < 140; k++) p += snprintf(hb + p, sizeof hb - p, " func_%08X", c->hostbt[k]);
        fprintf(stderr, "[ss]   %s straggler tid=%u '%s' sc=%u hle=%s prof_pc=0x%08X visits=%u refused=%s host:%s\n",
                purpose_name(s_cap.purpose), c->tid, c->name, c->sc_inflight,
                c->hle_inflight ? c->hle_inflight : "-", c->prof_pc, c->visits, k_refuse[c->visit_refuse],
                c->nhost ? hb : " (no lifted frame)");
    }
    fflush(stderr);
}

/* ---- the capture (M4b; ss_state.h) ----------------------------------------- */
#define SS_MB 1048576.0

/* Play time: wall time since the first flip, every stop taken out (the one
 * in progress too). */
static uint64_t play_ms(uint64_t now)
{
    if (!co.t_first_flip || now <= co.t_first_flip) return 0;
    const uint64_t run = now - co.t_first_flip;
    const uint64_t stopped = co.stopped_us + (co.st != CO_IDLE && now > co.t_attempt ? now - co.t_attempt : 0);
    return run > stopped ? (run - stopped) / 1000ull : 0;
}

/* CHNS: the stop's chains text, as the census writes it -- in the image for
 * tools/ss_inspect.py, and for the refusal messages of a load (M4c). */
static int chns_capture(ss_writer* w)
{
    ss_text_begin(w, "chains");
    chains_out o = { NULL, w };
    chains_emit(&o);
    ss_text_end(w);
    return ss_writer_error(w);
}
static const ss_section_ops k_chns_ops = {
    SS_FOURCC('C', 'H', 'N', 'S'), 1, SS_SEC_OPTIONAL | SS_SEC_INFO | SS_SEC_NO_VERIFY, SS_ORDER_INFO + 10,
    NULL, chns_capture, NULL, NULL, NULL,
    "census chains", NULL, NULL, NULL,
};
SS_SECTION_REGISTER(k_chns_ops)

/* KNDS: the numbering of the values other sections save raw -- a park's `at`
 * and wait kind (PPUT), an SPU's park point (SPUC). Field lists hash names and
 * sizes only, so a renumbered enum passes them and is read as another kind,
 * after the point of no return. This section saves nothing of note; its
 * layout hash is these names at their numbers, so a state of a build that
 * numbers them otherwise is refused before anything stops (M7b: states of
 * other builds load). OPTIONAL: a state from before it loads unchecked. A new
 * kind: add it here at its number (the assert below). */
#define SS_KND(name, v) { name, NULL, (uint32_t)(v), 0u }
static const ss_field k_knd_at[] = {
    SS_KND("none", SS_AT_NONE), SS_KND("sc", SS_AT_SC), SS_KND("hle", SS_AT_HLE), SS_KND("wait", SS_IN_WAIT),
};
static const ss_field k_knd_wait[] = {
    SS_KND("none", SS_W_NONE), SS_KND("sem", SS_W_SEM), SS_KND("equeue", SS_W_EQUEUE), SS_KND("eflag", SS_W_EFLAG),
    SS_KND("join", SS_W_JOIN), SS_KND("usleep", SS_W_USLEEP), SS_KND("sleep", SS_W_SLEEP),
    SS_KND("spu_join", SS_W_SPU_JOIN), SS_KND("mutex", SS_W_MUTEX), SS_KND("cond", SS_W_COND),
    SS_KND("lwmutex", SS_W_LWMUTEX), SS_KND("lwcond", SS_W_LWCOND), SS_KND("lwcond_reacq", SS_W_LWCOND_REACQ),
    SS_KND("spinlock", SS_W_SPINLOCK), SS_KND("net", SS_W_NET), SS_KND("count", SS_W__COUNT),
};
_Static_assert(SS_W__COUNT == 15, "a new wait kind: add it to k_knd_wait (KNDS) at its number");
static const ss_field k_knd_spu[] = {
    SS_KND("hop", SS_SPU_AT_HOP), SS_KND("ch-wait", SS_SPU_W_CHANNEL), SS_KND("wait-signal", SS_SPU_W_SIGNAL),
    SS_KND("stop-receive", SS_SPU_W_EQUEUE),
};
#undef SS_KND
static const ss_list k_knd_list_at = SS_LIST("park at", k_knd_at);
static const ss_list k_knd_list_wait = SS_LIST("wait kinds", k_knd_wait);
static const ss_list k_knd_list_spu = SS_LIST("spu park points", k_knd_spu);
static const ss_list* const k_knd_lists[] = { &k_knd_list_at, &k_knd_list_wait, &k_knd_list_spu, NULL };
static int knd_capture(ss_writer* w)
{
    ss_write_u64(w, "wait_kinds", SS_W__COUNT);
    return ss_writer_error(w);
}
static int knd_restore(ss_reader* r) { (void)r; return SS_OK; }   /* (its layout hash is the point) */
static const ss_section_ops k_knd_ops = {
    SS_FOURCC('K', 'N', 'D', 'S'), 1, SS_SEC_OPTIONAL | SS_SEC_NO_VERIFY, SS_ORDER_TITLE + 60,
    NULL, knd_capture, NULL, knd_restore, NULL,
    "value numbering", k_knd_lists, NULL, NULL, NULL,
};
SS_SECTION_REGISTER(k_knd_ops)

/* The stop as eligibility() judged it, still in force: nothing released it
 * since -- the watchdog, which a parked thread fires, releases everything
 * (g_ss_req 0, every generation bumped). Read under s_lk, where it does. */
typedef struct stop_gens { long gen, spu_gen, mix_gen; } stop_gens;
static int stop_intact(const stop_gens* g)
{
    AcquireSRWLockShared(&s_lk);
    const int ok = g_ss_req != 0 && s_gen == g->gen && s_spu_gen == g->spu_gen && s_mix_gen == g->mix_gen;
    ReleaseSRWLockShared(&s_lk);
    return ok;
}

/* An eligible SAVE, everything still parked: the GPU made idle (so the
 * sections' checks see every GPU result delivered -- a pending report is
 * not a reason to refuse), the sections' own checks, every section captured
 * into the staging buffer. Returns the first blocking reason (the stop is
 * then refused, and retried). The watchdog allows capture_grace_ms more
 * meanwhile; if it fired anyway, nothing runs against the released world
 * (KOBJ's check probes live semaphores) and no image is kept. */
static int save_capture(void)
{
    stop_gens g;
    g.gen = s_gen; g.spu_gen = s_spu_gen; g.mix_gen = s_mix_gen;
    InterlockedExchange(&s_co_capturing, 1);          /* until the release (release_ppu_and_mixer) */
    char why[192], f4[5];
    uint32_t fc = 0;
    why[0] = 0;
    const uint64_t t0 = ss_now_us();
    const int idle = s_host.gpu_idle ? s_host.gpu_idle() : 0;
    s_cap.gpu_ms = (double)(ss_now_us() - t0) / 1000.0;
    if (!stop_intact(&g))
        return blocked(SS_REASON_CAPTURE, "watchdog", "the stop's watchdog released every thread during the"
                       " GPU flush (%.0f ms): nothing checked or captured", s_cap.gpu_ms);
    if (idle < 0)
        return blocked(SS_REASON_GPU, "GPU", "the GPU did not go idle (its fence wait gave up after %.0f ms)",
                       s_cap.gpu_ms);
    /* Guest time stands still from here to the release (the one guest
     * clock, design 6.4): the capture's instant is the snapshot's, and the
     * game sees no jump when it goes on. */
    ss_time_freeze();
    int r = ss_state_check(why, sizeof why, &fc);
    if (r) {
        const ss_section_ops* o = ss_section_find(fc);
        return blocked(r > 0 && r < SS_REASON__N ? r : SS_REASON_SECTION,
                       o && o->name ? o->name : ss_fourcc_str(fc, f4), "section %s: %s",
                       ss_fourcc_str(fc, f4), why[0] ? why : "not now");
    }
    const uint64_t t1 = ss_now_us();
    /* the chains' census line: a converged stop, its length so far */
    s_cap.ok = 1;
    s_cap.why = "";
    s_cap.stop_ms = (double)(t1 - co.t_attempt) / 1000.0;
    ss_capture_info ci;
    memset(&ci, 0, sizeof ci);
    ci.seq = s_rq.seq;
    ci.purpose = s_cap.purpose;
    ci.flip_count = co.last_flip;
    ci.play_ms = play_ms(t1);
    ci.t_s = (double)(t1 - co.t_init) / 1e6;
    r = ss_state_capture(&ci, why, sizeof why, &fc);
    s_cap.capture_ms = (double)(ss_now_us() - t1) / 1000.0;
    if (r) return blocked(SS_REASON_CAPTURE, fc ? ss_fourcc_str(fc, f4) : "capture", "%s", why);
    if (!stop_intact(&g))                             /* (the image stays unsealed: ss_image_last() NULL) */
        return blocked(SS_REASON_CAPTURE, "watchdog", "the stop's watchdog released every thread during the"
                       " capture (%.0f ms): the image is discarded", s_cap.capture_ms);
    s_cap.captured = 1;
    return SS_REASON_OK;
}

/* ===========================================================================
 * The load (M4c; ss_core.h "the load", engine design 4.3)
 * =========================================================================*/
static ss_ppu_recreate_fn s_ppu_recreate;
static ss_spu_recreate_fn s_spu_recreate;
void ss_set_ppu_recreate(ss_ppu_recreate_fn fn) { s_ppu_recreate = fn; }
void ss_set_spu_recreate(ss_spu_recreate_fn fn) { s_spu_recreate = fn; }
static ss_load_session_fn s_load_session;
void ss_set_load_session_check(ss_load_session_fn fn) { s_load_session = fn; }

/* The load gate: recreated threads and main wait here from their recreation
 * (main: its discard) to the release. Opened (0) outside a load. */
static volatile long s_gate_closed;
static volatile long s_main_at_gate;      /* main reached the gate after its discard */
void ss_load_gate_wait(void)
{
    if (!s_gate_closed) return;
    AcquireSRWLockExclusive(&s_lk);
    while (s_gate_closed) SleepConditionVariableSRW(&s_cv, &s_lk, 50, 0);
    ReleaseSRWLockExclusive(&s_lk);
}

/* The last load's figures (ss_request_result's load part). */
static struct {
    double discard_ms, teardown_ms, restore_ms, verify_ms, recreate_ms, release_ms;
    int verified;
    unsigned ppu, spu, norestore;
    int main;                                 /* main resumed at the gate */
    ss_verify_result v;
} s_lres;

/* A failure past the point of no return: the old state is gone, the new one
 * incomplete -- never run on that. One FATAL line, the request summary, a
 * message box unless SS_FATAL_BOX=0, exit code 3. */
#if defined(__GNUC__) || defined(__clang__)
__attribute__((format(printf, 1, 2), noreturn))
#endif
static void load_fatal(const char* fmt, ...)
{
    char b[400];
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(b, sizeof b, fmt, ap);
    va_end(ap);
    fprintf(stderr, "[ss] FATAL: %s request #%u failed past its point of no return: %s -- the old state is"
                    " gone and the new one is incomplete; exiting (code 3)\n",
            s_rq.r.purpose == SS_P_SELFTEST ? "selftest" : "load", s_rq.seq, b);
    ss_request_summary("fatal");
    fflush(stderr);
    fflush(stdout);
#ifdef _WIN32
#  ifndef PS3RECOMP_UWP
    if (s_cfg.fatal_box) {
        char m[600];
        snprintf(m, sizeof m, "Loading the save state failed, and the game cannot go on:\n\n%s\n\n"
                              "The game will close. Your own game saves are not affected.", b);
        MessageBoxA(NULL, m, "Save state", MB_OK | MB_ICONERROR | MB_TOPMOST | MB_SETFOREGROUND);
    }
#  endif
    ExitProcess(3);
#else
    _exit(3);
#endif
}

/* A parked PPU thread's discard: to its root, which tells a discard apart
 * from an exit (SS_ROOT_DISCARD). Called with no lock held. */
static void discard_self(void);

/* What a load needs of its stop beyond the eligibility of its purpose:
 * every parked PPU thread has a root to be discarded to and no sys_cond
 * waiter on its host stack; every SPU host thread a discard root; the build
 * can recreate threads; no modal loop; the sections it will tear down and
 * restore are every registered one, once (ss_state_order_check: without PPUT
 * or SPUC the threads cannot be resumed, which is found only past the point
 * of no return). Returns the first blocking reason. */
static int load_checks(void)
{
    if (!s_ppu_recreate || !s_sr_ops.run)
        return blocked(SS_REASON_NOT_YET, "", "this build cannot recreate threads (no PPU recreate / resume ops)");
    {
        char w[160];
        w[0] = 0;
        if (ss_state_order_check(w, sizeof w))
            return blocked(SS_REASON_NOT_RESUMABLE, "the save-state engine", "%s", w);
    }
    if (s_host.in_modal && s_host.in_modal())
        return blocked(SS_REASON_THREAD_BUSY, "the window", "the window is in a modal loop (a drag or a menu)");
    for (int i = 0; i < s_cap.nthr; i++) {
        const ss_cap_thr* c = &s_cap.thr[i];
        if (!s_roots[c->tid].valid)
            return blocked(SS_REASON_NO_ROOT, c->name, "tid=%u '%s' has no thread root to be discarded to",
                           c->tid, c->name);
        if (c->at == SS_IN_WAIT && c->num == SS_W_COND)
            return blocked(SS_REASON_NOT_RESUMABLE, c->name, "tid=%u '%s' waits in sys_cond_wait (its waiter"
                           " record is on the host stack a discard throws away)", c->tid, c->name);
    }
    for (int i = 0; i < SS_SPU_MAX; i++)
        if (s_spu[i].used == 1 && !s_spu[i].root)
            return blocked(SS_REASON_SPU_EXTRA, "SPU", "SPU 0x%X has no discard root (a PPU-fallback thread?)",
                           s_spu[i].tid);
    /* The session's own SPU work a load would not replace (the async runner,
     * a raw SPU, a debug switch): the sections' check_image read it once for
     * the request, and it may have changed since -- read again, parked. */
    if (s_load_session) {
        char w[160];
        w[0] = 0;
        const int rc = s_load_session(w, sizeof w);
        if (rc) return blocked(rc, "SPU", "this session: %s, which a load does not replace", w);
    }
    return SS_REASON_OK;
}

/* The image's own check (PPUT, sys_ppu_thread.c): every thread it resumes
 * has a park record of a resumable kind. 0, or non-zero with why. */
static int (*s_ppu_image_check)(const ss_image* img, char* why, size_t why_n);
void ss_set_ppu_image_check(int (*fn)(const ss_image* img, char* why, size_t why_n)) { s_ppu_image_check = fn; }

static void sr_reset_all(void);

/* The load proper, on the coordinator, every guest thread parked and the
 * GPU idle: DISCARD .. RELEASE. Returns only if it succeeded; a failure past
 * the discard ends the process (load_fatal). */
static void load_run(const ss_image* img, int verify)
{
    memset(&s_lres, 0, sizeof s_lres);
    char why[256];
    uint64_t t = ss_now_us();
    /* ---- DISCARD ----------------------------------------------------------- */
    InterlockedExchange(&s_loading, 1);               /* watchdog off, parks read as the load's */
    InterlockedExchange(&s_gate_closed, 1);
    InterlockedExchange(&s_main_at_gate, 0);
    ss_time_freeze();                                 /* (a selftest's capture already froze it) */
    HANDLE hw[SS_MAX_TID + SS_SPU_MAX];
    char   hn[SS_MAX_TID + SS_SPU_MAX][40];
    int nh = 0, main_parked = 0;
    for (unsigned tid = 1; tid <= SS_MAX_TID; tid++) {
        const ss_thr* r = &s_thr[tid];
        if (r->state != 1 || r->gen != s_gen) continue;
        if (s_ppu.main_host_tid && r->host_tid == s_ppu.main_host_tid) { main_parked = 1; continue; }
        HANDLE h = OpenThread(SYNCHRONIZE, FALSE, r->host_tid);
        if (!h) continue;                             /* (gone already) */
        snprintf(hn[nh], sizeof hn[nh], "PPU tid %u '%s'", tid, g_ppu_threads[tid - 1].name);
        hw[nh++] = h;
    }
    for (int i = 0; i < SS_SPU_MAX; i++) {
        const ss_spu_slot* s = &s_spu[i];
        if (s->used != 1 || s->state != 1 || s->gen != s_spu_gen) continue;
        HANDLE h = OpenThread(SYNCHRONIZE, FALSE, s->host_tid);
        if (!h) continue;
        snprintf(hn[nh], sizeof hn[nh], "SPU 0x%X", s->tid);
        hw[nh++] = h;
    }
    AcquireSRWLockExclusive(&s_lk);
    s_discard_gen = s_gen;
    s_spu_discard_gen = s_spu_gen;
    InterlockedExchange(&g_ss_req, 0);
    InterlockedIncrement(&s_gen);
    InterlockedExchange(&g_ss_spu_req, 0);
    InterlockedIncrement(&s_spu_gen);
    ReleaseSRWLockExclusive(&s_lk);
    WakeAllConditionVariable(&s_cv);
    if (s_spu_ops && s_spu_ops->force_hops) s_spu_ops->force_hops(0);
    co.spu_req = 0;
    const uint64_t dl = ss_now_us() + (uint64_t)s_cfg.discard_ms * 1000ull;
    for (int i = 0; i < nh; i++) {
        const uint64_t now = ss_now_us();
        const DWORD ms = now < dl ? (DWORD)((dl - now + 999) / 1000) : 0;
        if (WaitForSingleObject(hw[i], ms) != WAIT_OBJECT_0)
            load_fatal("%s did not unwind within %u ms of its discard", hn[i], s_cfg.discard_ms);
        CloseHandle(hw[i]);
    }
    while (main_parked && !s_main_at_gate) {
        if (ss_now_us() >= dl) load_fatal("the main thread did not reach the load gate within %u ms", s_cfg.discard_ms);
        Sleep(1);
    }
    s_discard_gen = -1;
    s_spu_discard_gen = -1;
    /* ss_core's own tables: nothing of the old world's threads stays (H2/H3) */
    for (unsigned tid = 0; tid <= SS_MAX_TID; tid++) {
        s_thr[tid].state = 0;
        s_thr[tid].gen = -1;
        InterlockedExchange(&s_roots[tid].valid, 0);
        InterlockedExchange(&s_lpark[tid].valid, 0);
    }
    for (int i = 0; i < SS_SPU_MAX; i++) {
        if (s_spu[i].used) { s_spu[i].ctx = 0; s_spu[i].root = NULL; InterlockedExchange(&s_spu[i].used, 0); }
    }
    s_unreg_visits = 0;
    sr_reset_all();
    const uint64_t t1 = ss_now_us();
    s_lres.discard_ms = (double)(t1 - t) / 1000.0;
    /* ---- TEARDOWN / RESTORE ------------------------------------------------- */
    ss_state_teardown();
    if (s_host.gpu_reset) s_host.gpu_reset();         /* the renderer's derived caches (design 6.2) */
    const uint64_t t2 = ss_now_us();
    s_lres.teardown_ms = (double)(t2 - t1) / 1000.0;
    uint32_t fc = 0;
    why[0] = 0;
    if (ss_state_restore(img, why, sizeof why, &fc, &s_lres.norestore) != SS_OK) load_fatal("restore: %s", why);
    const uint64_t t3 = ss_now_us();
    s_lres.restore_ms = (double)(t3 - t2) / 1000.0;
    /* ---- VERIFY ------------------------------------------------------------- */
    if (verify) {
        ss_capture_info ci;
        memset(&ci, 0, sizeof ci);
        ci.seq = s_rq.seq;
        ci.purpose = s_rq.r.purpose;
        ci.flip_count = s_host.flip_count ? s_host.flip_count() : co.last_flip;
        ci.play_ms = play_ms(t3);
        ci.t_s = (double)(t3 - co.t_init) / 1e6;
        why[0] = 0;
        if (ss_state_capture(&ci, why, sizeof why, &fc) == SS_OK) {
            ss_state_verify(img, ss_image_captured(), &s_lres.v);
            s_lres.verified = 1;
        } else {
            char f4[5];
            fprintf(stderr, "[ss] load #%u: the fidelity check could not capture (section %s: %s)\n", s_rq.seq,
                    ss_fourcc_str(fc, f4), why);
        }
    }
    const uint64_t t4 = ss_now_us();
    s_lres.verify_ms = (double)(t4 - t3) / 1000.0;
    /* ---- RECREATE ------------------------------------------------------------ */
    if (s_spu_recreate) {
        why[0] = 0;
        const int n = s_spu_recreate(why, sizeof why);
        if (n < 0) load_fatal("SPU threads: %s", why);
        s_lres.spu = (unsigned)n;
    }
    /* main (guest tid 1, ppu_thread_register_main) is the process's main
     * thread inside ppu_run: never recreated, it resumes at the gate */
    const int have_main = s_ppu.main_host_tid != 0;
    for (unsigned tid = 1; tid <= SS_MAX_TID; tid++) {
        if (!s_lpark[tid].valid || (tid == 1 && have_main)) continue;
        why[0] = 0;
        if (s_ppu_recreate(tid, why, sizeof why) != 0) load_fatal("PPU tid %u: %s", tid, why);
        s_lres.ppu++;
    }
    if (main_parked && !s_lpark[1].valid)
        load_fatal("the image has no park record for the main thread");
    if (have_main && !main_parked && s_lpark[1].valid)
        load_fatal("the main thread was not parked, its park record has nobody to resume it");
    s_lres.main = main_parked;
    const uint64_t t5 = ss_now_us();
    s_lres.recreate_ms = (double)(t5 - t4) / 1000.0;
    /* ---- RELEASE -------------------------------------------------------------- */
    ss_time_thaw();                                   /* guest time goes on from the snapshot's */
    AcquireSRWLockExclusive(&s_lk);
    InterlockedExchange(&s_gate_closed, 0);
    ReleaseSRWLockExclusive(&s_lk);
    WakeAllConditionVariable(&s_cv);
    release_ppu_and_mixer();                          /* the mixer (no PPU thread is parked) */
    if (s_host.walker_rebase) s_host.walker_rebase((ss_now_us() - t3 + 999) / 1000);   /* (from the restore) */
    const unsigned flips = s_host.flip_count ? s_host.flip_count() : co.last_flip;
    if (s_host.resync_clock) s_host.resync_clock(flips);
    co.last_flip = flips;
    InterlockedExchange(&s_loading, 0);
    ss_state_after_release();
    s_lres.release_ms = (double)(ss_now_us() - t5) / 1000.0;
}

/* SS_DUMP: the raw image to <SS_DIR or .\savestates>\dump-<n>.p3ssraw, and
 * what a slot file of it would weigh: XPRESS_HUFF on 32 of GMEM's chunks
 * spread over it, on every chunk of the other sections. */
static void dump_image(const ss_image* img, const ss_mem_stats* m)
{
    static unsigned s_dump_n;
    char path[600], why[256];
    if (!ss_ui_ensure_dir()) {
        fprintf(stderr, "[ss] SS_DUMP: cannot create the folder %s\n", ss_ui_dir());
        return;
    }
#ifdef _WIN32
    snprintf(path, sizeof path, "%s\\dump-%u.p3ssraw", ss_ui_dir(), ++s_dump_n);
#else
    snprintf(path, sizeof path, "%s/dump-%u.p3ssraw", ss_ui_dir(), ++s_dump_n);
#endif
    double wms = 0;
    why[0] = 0;
    if (ss_image_write_file(img, path, &wms, why, sizeof why) != SS_OK) {
        fprintf(stderr, "[ss] SS_DUMP #%u: %s\n", s_dump_n, why);
        return;
    }
    const uint32_t k_gmem = SS_FOURCC('G', 'M', 'E', 'M');
    ss_compress_est g;
    memset(&g, 0, sizeof g);
    double est = 0, est_ms = 0;
    int measured = 0;
    for (uint32_t i = 0; i < img->hdr.nsections; i++) {
        const ss_sec_ent* e = &img->sec[i];
        ss_compress_est t;
        const int rc = ss_image_estimate_compressed(img, e->fourcc, e->fourcc == k_gmem ? 32u : 0xFFFFFFFFu, &t);
        if (e->fourcc == k_gmem) g = t;
        est += (rc == SS_OK ? t.ratio : 1.0) * (double)e->size;
        est_ms += t.ms;
        measured |= rc == SS_OK && t.chunks > 0;
    }
    const double image_mb = (double)img->hdr.file_size / SS_MB;
    char ratio[160] = "no estimate (the Compression API is Windows only)";
    if (measured)
        snprintf(ratio, sizeof ratio, "XPRESS_HUFF on %u of %u GMEM chunks: %.1f%% at %.0f MB/s -> a slot file of"
                 " about %.0f MB (%.1f%% of the image; %.0f ms)", g.chunks, g.of, 100.0 * g.ratio, g.mb_s,
                 est / SS_MB, image_mb > 0 ? 100.0 * (est / SS_MB) / image_mb : 0.0, est_ms);
    fprintf(stderr, "[ss] SS_DUMP #%u -> %s: %.1f MB written in %.0f ms; guest memory %.1f MB committed, %.1f MB"
                    " non-zero (%u pages; %.1f MB unreadable, %u regions); %s\n", s_dump_n, path, image_mb, wms,
            (double)m->committed / SS_MB, (double)m->nonzero / SS_MB, m->pages, (double)m->unreadable / SS_MB,
            m->regions, ratio);
}

/* A captured SAVE, after the release: seal the image (CRC32C), report it,
 * and for SS_RQ_DUMP write it out. The game runs again, but this is the
 * frame-clock thread: time spent here is a frame hitch, not a pause. */
static void save_done(uint64_t now)
{
    (void)now;
    if (!s_cap.captured) return;
    const double seal_ms = ss_state_seal();
    const ss_image* img = ss_image_last();
    if (!img) return;
    ss_mem_stats m;
    ss_state_mem_stats(&m);
    char secs[480], f4[5];
    int p = 0;
    secs[0] = 0;
    for (uint32_t i = 0; i < img->hdr.nsections && p < (int)sizeof secs - 48; i++) {
        const ss_sec_ent* e = &img->sec[i];
        const int big = e->size >= (1u << 20);
        p += snprintf(secs + p, sizeof secs - p, "%s%s %.1f %s %.1f ms", i ? ", " : "", ss_fourcc_str(e->fourcc, f4),
                      big ? (double)e->size / SS_MB : (double)e->size / 1024.0, big ? "MB" : "KB",
                      (double)e->capture_us / 1000.0);
    }
    const double stop = s_cap.stop_ms - s_cap.gpu_ms - s_cap.capture_ms;
    fprintf(stderr, "[ss] save request #%u: captured %.1f MB in %u sections -- pause %.1f ms = stop %.1f + gpu %.1f"
                    " + capture %.1f (MAPS scan %.1f, GMEM copy %.1f); guest memory %.1f MB committed, %.1f MB"
                    " non-zero; sealed in %.1f ms; staging %.0f MB; sections: %s\n",
            s_rq.seq, (double)img->hdr.file_size / SS_MB, img->hdr.nsections, s_cap.stop_ms, stop > 0 ? stop : 0.0,
            s_cap.gpu_ms, s_cap.capture_ms, m.scan_ms, m.copy_ms, (double)m.committed / SS_MB,
            (double)m.nonzero / SS_MB, seal_ms, (double)ss_state_staging_bytes() / SS_MB, secs);
    fflush(stderr);
    if (s_rq.r.flags & SS_RQ_DUMP) dump_image(img, &m);
    if (s_rq.r.flags & SS_RQ_HOLD) (void)ss_image_hold();   /* (a later LOAD's image: SS_SELFTEST_AB) */
}

/* A LOAD / SELFTEST that loaded: one line, the pause by phase and the
 * fidelity check (each differing section with its first field). */
static void load_done(void)
{
    const double stop = s_cap.stop_ms - s_lres.discard_ms - s_lres.teardown_ms - s_lres.restore_ms -
                        s_lres.verify_ms - s_lres.recreate_ms - s_lres.release_ms -
                        (s_cap.purpose == SS_P_SELFTEST ? s_cap.capture_ms + s_cap.gpu_ms : 0.0);
    char vb[900];
    int p = 0;
    vb[0] = 0;
    if (!s_lres.verified) snprintf(vb, sizeof vb, "fidelity check off");
    else if (!s_lres.v.differ)
        snprintf(vb, sizeof vb, "fidelity check: %u section(s) equal (%.1f ms)", s_lres.v.compared, s_lres.v.ms);
    else {
        char f4[5];
        p = snprintf(vb, sizeof vb, "fidelity check: %u of %u section(s) DIFFER (%.1f ms):", s_lres.v.differ,
                     s_lres.v.compared, s_lres.v.ms);
        for (unsigned i = 0; i < s_lres.v.n && p > 0 && p < (int)sizeof vb - 80; i++) {
            const ss_verify_sec* v = &s_lres.v.sec[i];
            if (!v->diffs) continue;
            p += snprintf(vb + p, sizeof vb - p, " %s x%u (%.*s);", ss_fourcc_str(v->fourcc, f4), v->diffs,
                          120, v->first);
        }
    }
    fprintf(stderr, "[ss] load request #%u (%s): loaded -- pause %.1f ms = stop %.1f%s + discard %.1f + teardown %.1f"
                    " + restore %.1f + verify %.1f + recreate %.1f + release %.1f; %u PPU%s + %u SPU thread(s)"
                    " resumed; %u section(s) without restore yet; %s\n",
            s_rq.seq, s_cap.purpose == SS_P_SELFTEST ? "selftest round trip" : "load", s_cap.stop_ms,
            stop > 0 ? stop : 0.0, "", s_lres.discard_ms, s_lres.teardown_ms, s_lres.restore_ms, s_lres.verify_ms,
            s_lres.recreate_ms, s_lres.release_ms, s_lres.ppu, s_lres.main ? " + main" : "", s_lres.spu,
            s_lres.norestore, vb);
    if (s_cap.purpose == SS_P_SELFTEST)
        fprintf(stderr, "[ss]   (selftest #%u: capture of state A %.1f ms, gpu %.1f ms, inside the stop)\n",
                s_rq.seq, s_cap.capture_ms, s_cap.gpu_ms);
    if (s_lres.verified)
        for (unsigned i = 0; i < s_lres.v.n; i++) {
            const ss_verify_sec* v = &s_lres.v.sec[i];
            char f4[5];
            if (v->diffs) fprintf(stderr, "[ss]   verify %s: %u difference(s), first: %s\n",
                                  ss_fourcc_str(v->fourcc, f4), v->diffs, v->first);
        }
    fflush(stderr);
}

static void rq_complete(int ok, int reason, uint64_t now, uint64_t t_elig)
{
    const ss_request r = s_rq.r;
    ss_request_result* o = &s_last;
    memset(o, 0, sizeof *o);
    o->purpose = r.purpose; o->ok = ok; o->reason = reason;
    o->seq = s_rq.seq; o->attempts = s_rq.attempts; o->stopped_ms = s_rq.stopped_ms;
    o->waited_ms = now > s_rq.t_submit ? (double)(now - s_rq.t_submit) / 1000.0 : 0.0;
    o->eligible_ms = t_elig ? (double)(t_elig - s_rq.t_submit) / 1000.0 : -1.0;
    if (reason != SS_REASON_OK && reason != SS_REASON_NOT_YET) {
        snprintf(o->detail, sizeof o->detail, "%s", s_rq.detail);
        snprintf(o->why, sizeof o->why, "%s", s_rq.why);
    }
    const int captured = ok && r.purpose == SS_P_SAVE && s_cap.captured;   /* (s_cap: its eligible stop) */
    if (captured) {
        const ss_image* img = ss_image_last() ? ss_image_last() : ss_image_held();
        o->pause_ms = s_cap.stop_ms;
        o->gpu_ms = s_cap.gpu_ms;
        o->capture_ms = s_cap.capture_ms;
        o->image_bytes = img ? img->hdr.file_size : 0;
        s_pause[s_npause++ % SS_PAUSE_HIST] = (float)s_cap.stop_ms;
    }
    if (ok && s_cap.loaded && (r.purpose == SS_P_LOAD || r.purpose == SS_P_SELFTEST)) {
        o->pause_ms = s_cap.stop_ms;
        o->gpu_ms = s_cap.gpu_ms;
        o->capture_ms = s_cap.capture_ms;
        o->discard_ms = s_lres.discard_ms; o->teardown_ms = s_lres.teardown_ms;
        o->restore_ms = s_lres.restore_ms; o->verify_ms = s_lres.verify_ms;
        o->recreate_ms = s_lres.recreate_ms; o->release_ms = s_lres.release_ms;
        o->verified = s_lres.verified;
        o->verify_compared = s_lres.v.compared; o->verify_differ = s_lres.v.differ;
        o->ppu_recreated = s_lres.ppu; o->spu_recreated = s_lres.spu; o->norestore = s_lres.norestore;
    }
    const int pi = (r.purpose > 0 && r.purpose < SS_P__N) ? r.purpose : 0;
    if (pi) {
        ss_request_stats* st = &s_rqs.p[pi];
        st->done++;
        st->attempts += s_rq.attempts;
        if (ok) st->ok++;
        else if (reason == SS_REASON_NOT_YET) st->not_yet++;
        else { st->refused++; if (reason > 0 && reason < SS_REASON__N) st->by_reason[reason]++; }
        if (o->eligible_ms > st->eligible_ms_max) st->eligible_ms_max = o->eligible_ms;
        st->captured += (unsigned)captured;
    }
    if (r.purpose != SS_P_CENSUS) {
        char el[48] = "never";
        if (o->eligible_ms >= 0) snprintf(el, sizeof el, "%.1f ms", o->eligible_ms);
        if (reason == SS_REASON_OK || reason == SS_REASON_NOT_YET)
            fprintf(stderr, "[ss] request #%u %s: %s [%s], attempts %u (stopped %.1f ms), eligible after %s,"
                            " waited %.1f ms\n", o->seq, purpose_name(r.purpose), ok ? "ok" : "not done",
                    ss_reason_name(reason), o->attempts, o->stopped_ms, el, o->waited_ms);
        else
            fprintf(stderr, "[ss] request #%u %s: refused [%s] %s%s%s%s%s%s, attempts %u (stopped %.1f ms),"
                            " eligible after %s, waited %.1f ms\n", o->seq, purpose_name(r.purpose),
                    ss_reason_name(reason), ss_reason_text(reason), o->detail[0] ? " (" : "", o->detail,
                    o->detail[0] ? ")" : "", o->why[0] && strcmp(o->why, o->detail) ? ": " : "",
                    o->why[0] && strcmp(o->why, o->detail) ? o->why : "", o->attempts, o->stopped_ms,
                    el, o->waited_ms);
    }
    if (r.purpose == SS_P_CENSUS) co.t_census = now + (uint64_t)(s_cfg.period_s * 1e6);
    InterlockedExchange(&s_rq.state, RQ_FREE);
    if (r.done) r.done(ok, reason, r.user);
    if (r.purpose != SS_P_CENSUS) ss_request_summary("so far");   /* (ExitProcess skips the atexit one) */
    fflush(stderr);
}

/* A request still waiting when the engine is disarmed. */
static void rq_cancel(int reason)
{
    const long st = s_rq.state;
    if (st == RQ_QUEUED || st == RQ_ACTIVE) rq_complete(0, reason, ss_now_us(), 0);
}

static void rq_take(uint64_t now)
{
    if (InterlockedCompareExchange(&s_rq.state, RQ_ACTIVE, RQ_QUEUED) != RQ_QUEUED) return;
    s_rq.t_take = now;
    s_rq.attempts = 0;
    s_rq.stopped_ms = 0;
    s_rq.reason = s_rq.pre_reason = SS_REASON_OK;
    s_rq.detail[0] = 0;
    s_rq.why[0] = 0;
    co.retries = 0;
    co.t_next = now;                                  /* its first stop at the next flip */
}

/* A stop of the active request is over (released). */
static void rq_attempt_done(uint64_t now, int converged, int reason)
{
    if (s_rq.state != RQ_ACTIVE) return;              /* cancelled meanwhile */
    const int p = s_rq.r.purpose;
    if (p == SS_P_CENSUS) {
        if (converged) { rq_complete(1, SS_REASON_OK, now, now); return; }
        if (co.retries < s_cfg.retries) { co.retries++; co.t_next = now; return; }   /* again at the next flip */
        rq_complete(0, reason ? reason : SS_REASON_THREAD_BUSY, now, 0);
        return;
    }
    if (reason == SS_REASON_OK) {
        /* The stop was eligible. A SAVE was captured in it (M4b): seal and
         * report it, the game running again. Restore (M4c) takes over the
         * rest from this point. */
        if (p == SS_P_SAVE) {
            save_done(now);
            rq_complete(1, SS_REASON_OK, now, now);
            return;
        }
        if ((p == SS_P_LOAD || p == SS_P_SELFTEST) && s_cap.loaded) {
            load_done();
            rq_complete(1, SS_REASON_OK, now, now);
            return;
        }
        static const char* const k_next[SS_P__N] = { "", "", "", ("no image to load, or no thread recreation"
                                                     " in this build"), "holding: not built yet",
                                                     "no thread recreation in this build" };
        fprintf(stderr, "[ss] %s request: %s OK (%s)\n", purpose_name(p), p == SS_P_LOAD ? "lenient" : "strict",
                k_next[p]);
        rq_complete(0, SS_REASON_NOT_YET, now, now);
        return;
    }
    /* Not eligible, or not converged: the next stop no sooner than retry_gap
     * times this one's length after it (the next flip at the earliest), so a
     * refused request keeps the game stopped at most 1/(retry_gap+1) of its
     * retry window -- 35-40 ms stops at every 17 ms flip would run the game
     * at a third of its speed. Done once that next stop is past give_up_s. */
    const uint64_t gap = (uint64_t)(s_cap.stop_ms * 1000.0 * (double)s_cfg.retry_gap);
    if ((double)(now + gap - s_rq.t_submit) >= s_rq.r.give_up_s * 1e6) rq_complete(0, reason, now, 0);
    else co.t_next = now + gap;
}

/* Before each stop of a request: the blockers that need no stop (world_check:
 * the debug switch, booting, the added checks, the transitions), read with
 * the world running. While one blocks there is no stop -- it would freeze
 * the game only to learn what is already known -- and the pre-check runs
 * again at the next flip until give_up_s; a debug switch (fixed at startup)
 * refuses at once. Advisory: a stop that starts is judged again with
 * everything parked. A census has none (it measures the stop itself).
 * Returns 1: start the stop. */
static int rq_precheck(uint64_t now)
{
    if (s_rq.r.purpose == SS_P_CENSUS) return 1;
    int reason = world_check();
    const int p = s_rq.r.purpose;
    /* the capture order (SS1): every registered section, once. It does not get
     * better, so a broken one ends the request here, with no stop -- a save
     * would write an image without some sections, a load tear down and restore
     * without them (load_checks checks again inside the stop) */
    if (reason == SS_REASON_OK) {
        char why[160];
        why[0] = 0;
        if (ss_state_order_check(why, sizeof why)) {
            rq_complete(0, blocked(SS_REASON_NOT_RESUMABLE, "the save-state engine", "%s", why), now, 0);
            return 0;
        }
    }
    if (reason == SS_REASON_OK && (p == SS_P_SAVE || p == SS_P_SELFTEST)) {
        /* the staging buffer grows here, never inside the stop (M4b) */
        char why[160];
        why[0] = 0;
        if (ss_state_prepare(why, sizeof why) != SS_OK) reason = blocked(SS_REASON_CAPTURE, "memory", "%s", why);
    }
    if (reason == SS_REASON_OK && (p == SS_P_LOAD || p == SS_P_SELFTEST)) {
        /* M4c: no load from inside the window's modal loop (critique #4) */
        if (s_host.in_modal && s_host.in_modal())
            reason = blocked(SS_REASON_THREAD_BUSY, "the window", "the window is in a modal loop (a drag or a menu)");
        /* the image a LOAD carries, once per request: CRCs, every record,
         * every layout this build has (ss_image_validate), then PPUT's own
         * check (every thread it resumes parked in a resumable kind), then
         * every section's check_image (a file changed on disk, ...) */
        if (reason == SS_REASON_OK && p == SS_P_LOAD && s_rq.r.image && !s_rq.validated) {
            char why[192];
            why[0] = 0;
            if (ss_image_validate_ex(s_rq.r.image, !(s_rq.r.flags & SS_RQ_CRC_CHECKED), why, sizeof why) != SS_OK)
                reason = blocked(SS_REASON_IMAGE, "the image", "%s", why);
            else if (s_ppu_image_check && s_ppu_image_check(s_rq.r.image, why, sizeof why))
                reason = blocked(SS_REASON_NOT_RESUMABLE, "the image", "%s", why);
            else if (ss_state_check_image(s_rq.r.image, why, sizeof why, NULL) != SS_OK)
                reason = blocked(SS_REASON_IMAGE, "the image", "%s", why);   /* (a section's check_image) */
            if (reason == SS_REASON_OK) s_rq.validated = 1;
            else { rq_complete(0, reason, now, 0); return 0; }   /* (an image does not get better) */
        }
        /* the fidelity check captures into the bank the image does not use */
        if (reason == SS_REASON_OK && rq_verify()) {
            char why[160];
            why[0] = 0;
            if (ss_state_prepare_spare(why, sizeof why) != SS_OK)
                reason = blocked(SS_REASON_CAPTURE, "memory", "%s", why);
        }
    }
    if (reason == SS_REASON_OK) { s_rq.pre_reason = SS_REASON_OK; return 1; }
    if (reason != s_rq.pre_reason) {                  /* once per blocker, not per flip */
        s_rq.pre_reason = reason;
        const int dw = strcmp(s_rq.why, s_rq.detail) != 0;
        fprintf(stderr, "[ss] %s #%u t=%.1fs: no stop: %s%s%s%s%s%s\n", purpose_name(s_rq.r.purpose), s_rq.seq,
                (double)(now - co.t_init) / 1e6, ss_reason_name(reason), s_rq.detail[0] ? " (" : "",
                s_rq.detail, s_rq.detail[0] ? ")" : "", dw ? " " : "", dw ? s_rq.why : "");
        fflush(stderr);
    }
    if (reason == SS_REASON_DEBUG_SWITCH || (double)(now - s_rq.t_submit) >= s_rq.r.give_up_s * 1e6)
        rq_complete(0, reason, now, 0);
    else co.t_next = now;                             /* again at the next flip */
    return 0;
}

/* ---- request sources: SS_SAVE_AT, SS_DUMP and the census --------------------- */
static void at_done(const char* src, double t, int ok, int reason)
{
    ss_request_result o;
    ss_last_request(&o);
    if (ok)
        fprintf(stderr, "[ss] %s t=%.1f -> ok: captured %.1f MB, pause %.1f ms (gpu %.1f, capture %.1f),"
                        " attempts %u, waited %.0f ms\n", src, t, (double)o.image_bytes / SS_MB, o.pause_ms,
                o.gpu_ms, o.capture_ms, o.attempts, o.waited_ms);
    else
        fprintf(stderr, "[ss] %s t=%.1f -> refused: %s%s%s%s [%s], attempts %u, waited %.0f ms\n",
                src, t, ss_reason_text(reason), o.detail[0] ? " (" : "", o.detail, o.detail[0] ? ")" : "",
                ss_reason_name(reason), o.attempts, o.waited_ms);
    fflush(stderr);
}
static ss_save_at_sink_fn s_save_at_sink;
void ss_set_save_at_sink(ss_save_at_sink_fn fn) { s_save_at_sink = fn; }
static void sat_done(int ok, int reason, void* user)
{
    const int i = (int)(intptr_t)user;
    const double t = (i >= 0 && i < s_cfg.n_save_at) ? s_cfg.save_at[i] : -1.0;
    at_done("SS_SAVE_AT", t, ok, reason);
    if (s_save_at_sink) s_save_at_sink(ok, reason, t);   /* (M5: SS_SAVE_SLOT writes it to a slot) */
}
static void dump_done(int ok, int reason, void* user)
{
    const int i = (int)(intptr_t)user;
    at_done("SS_DUMP", (i >= 0 && i < s_cfg.n_dump_at) ? s_cfg.dump_at[i] : -1.0, ok, reason);
}

/* SS_SELFTEST_EVERY / SS_SELFTEST_AB (M4c): what the selftest requests
 * report, and when the next is due. A round trip (SELFTEST) or the LOAD of
 * an A-B pair: its load line is load_done's; this adds the outcome. */
static void selftest_done(int ok, int reason, void* user)
{
    const int kind = (int)(intptr_t)user;            /* 0 round trip, 1 AB capture, 2 AB load */
    const uint64_t now = ss_now_us();
    ss_request_result o;
    ss_last_request(&o);
    if (kind == 1) {                                  /* A captured and held: load it s seconds later */
        if (ok && ss_image_held()) co.ab_phase = 1;
        co.t_selftest = now + (uint64_t)(s_cfg.selftest_ab_s * 1e6);
        fprintf(stderr, "[ss] selftest A-B #%u: state A %s%s%s; loading it in %.1f s\n", o.seq,
                ok ? "captured and held" : "NOT captured: ", ok ? "" : ss_reason_name(reason),
                ok ? "" : " (retry)", s_cfg.selftest_ab_s);
    } else {
        co.ab_phase = 0;
        co.t_selftest = now + (uint64_t)((kind == 2 ? s_cfg.selftest_ab_s : s_cfg.selftest_every_s) * 1e6);
        fprintf(stderr, "[ss] selftest %s #%u: %s%s%s%s pause %.1f ms (restore %.1f, verify %.1f)%s\n",
                kind == 2 ? "A-B load" : "round trip", o.seq, ok ? "ok" : "refused: ",
                ok ? "" : ss_reason_name(reason), ok ? "" : " ", ok ? "" : o.why, o.pause_ms, o.restore_ms,
                o.verify_ms, !ok ? "" : !o.verified ? ", no fidelity check" :
                o.verify_differ ? ", fidelity check: sections differ (see the load line)" : ", fidelity check: equal");
    }
    fflush(stderr);
}

static void sources_tick(uint64_t now)
{
    if ((s_cfg.selftest_every_s > 0 || s_cfg.selftest_ab_s > 0) && co.t_first_flip && now >= co.t_selftest) {
        ss_request r;
        memset(&r, 0, sizeof r);
        r.slot = -1;
        r.done = selftest_done;
        r.give_up_s = 10.0;
        if (s_cfg.selftest_every_s > 0) {
            r.purpose = SS_P_SELFTEST;
            r.flags = SS_RQ_VERIFY;
            r.user = (void*)(intptr_t)0;
        } else if (co.ab_phase == 0) {
            r.purpose = SS_P_SAVE;
            r.flags = SS_RQ_HOLD;
            r.user = (void*)(intptr_t)1;
        } else {
            r.purpose = SS_P_LOAD;
            r.flags = SS_RQ_VERIFY;
            r.image = ss_image_held();
            r.user = (void*)(intptr_t)2;
        }
        if (ss_request_submit(&r) == SS_R_QUEUED) {
            co.selftests++;
            co.t_selftest = ~0ull;                    /* (done sets the next one) */
            return;
        }
    }
    if (co.sat_next < s_cfg.n_save_at &&
        now >= co.t_init + (uint64_t)(s_cfg.save_at[co.sat_next] * 1e6)) {
        ss_request r;
        memset(&r, 0, sizeof r);
        r.purpose = SS_P_SAVE;
        r.slot = -1;
        r.done = sat_done;
        r.user = (void*)(intptr_t)co.sat_next;
        if (ss_request_submit(&r) == SS_R_QUEUED) co.sat_next++;
        return;
    }
    if (co.dump_next < s_cfg.n_dump_at &&
        now >= co.t_init + (uint64_t)(s_cfg.dump_at[co.dump_next] * 1e6)) {
        ss_request r;
        memset(&r, 0, sizeof r);
        r.purpose = SS_P_SAVE;
        r.slot = -1;
        r.flags = SS_RQ_DUMP;
        r.done = dump_done;
        r.user = (void*)(intptr_t)co.dump_next;
        if (ss_request_submit(&r) == SS_R_QUEUED) co.dump_next++;
        return;
    }
    if (s_cfg.period_s > 0 && now >= co.t_census) {   /* (the next one is due period_s after this one is done) */
        ss_request r;
        memset(&r, 0, sizeof r);
        r.purpose = SS_P_CENSUS;
        r.slot = -1;
        (void)ss_request_submit(&r);
    }
}

/* ---------------------------------------------------------------------------
 * Coordinator
 * -----------------------------------------------------------------------*/
static int roster_parked(int* total)
{
    int t = 0, p = 0;
    for (int i = 0; i < PPU_THREAD_MAX; i++) {
        const int st = g_ppu_threads[i].state;
        if (st != PPU_THREAD_STATE_RUNNING && st != PPU_THREAD_STATE_DETACHED) continue;
        t++;
        const ss_thr* r = &s_thr[i + 1];
        if (r->state == 1 && r->gen == s_gen) p++;
    }
    *total = t;
    return p;
}

static void release_spu(void)
{
    if (!co.spu_req) return;
    AcquireSRWLockExclusive(&s_lk);
    InterlockedExchange(&g_ss_spu_req, 0);
    InterlockedIncrement(&s_spu_gen);
    ReleaseSRWLockExclusive(&s_lk);
    WakeAllConditionVariable(&s_cv);
    if (s_spu_ops && s_spu_ops->force_hops) s_spu_ops->force_hops(0);
    co.spu_req = 0;
}

static void release_ppu_and_mixer(void)
{
    ss_time_thaw();                       /* guest time goes on (a save froze it; else nothing) */
    AcquireSRWLockExclusive(&s_lk);
    InterlockedExchange(&g_ss_req, 0);
    InterlockedIncrement(&s_gen);
    InterlockedExchange(&g_ss_mix_req, 0);
    InterlockedIncrement(&s_mix_gen);
    s_stop_t0 = 0;
    InterlockedExchange(&s_co_capturing, 0);
    ReleaseSRWLockExclusive(&s_lk);
    WakeAllConditionVariable(&s_cv);
}

int ss_stop_in_progress(void) { return co.st != CO_IDLE; }

static void release_all(void)
{
    release_spu();
    release_ppu_and_mixer();
    co.st = CO_IDLE;
}

static void begin_attempt(uint64_t now)
{
    memset(&s_cap, 0, offsetof(ss_capture, thr));
    s_st.stops++;
    s_cap.purpose = s_rq.r.purpose;
    s_cap.attempt = s_cap.purpose == SS_P_CENSUS ? ++s_st.started : s_rq.seq;   /* census #N / request #N */
    s_rq.attempts++;
    s_stop_t0 = now;
    s_cap.t_s = (double)(now - co.t_init) / 1e6;
    s_spu_foreign = 0; s_spu_foreign_ctx = 0;
    s_unreg_visits = 0;
    co.t_attempt = now;
    s_cap.mix_live = s_mix_live ? 1 : 0;
    if (s_cap.mix_live) {
        InterlockedExchange(&g_ss_mix_req, 1);
        co.t_mix = now;
        co.st = CO_MIXER;
    } else {
        co.t_ppu = now;
        InterlockedExchange(&g_ss_req, 1);
        co.st = CO_PPU;
    }
}

static void begin_ppu(uint64_t now)
{
    s_cap.mix_parked = (s_mix.state == 1 && s_mix.gen == s_mix_gen) ? 1 : 0;
    if (s_cap.mix_live) {
        s_cap.mixer_ms = (double)(now - co.t_mix) / 1000.0;
        if (s_cap.mix_parked) { s_cap.mix_fill = s_mix.fill; s_cap.mix_cap = s_mix.cap; }
        else if (s_cap.purpose == SS_P_CENSUS) s_st.mixer_late++;
    }
    co.t_ppu = now;
    co.t_tier2 = 0;
    InterlockedExchange(&g_ss_req, 1);
    co.st = CO_PPU;
}

static void walker_drain(void)
{
    const uint64_t t0 = ss_now_us();
    s_cap.walker_passes = 0; s_cap.walker_idle = 0;
    if (s_host.walker_info) s_host.walker_info(&s_cap.w0);
    s_cap.w1 = s_cap.w0;
    if (s_host.walker_pass && s_host.walker_info) {
        for (;;) {
            ss_walker_info a, z;
            s_host.walker_info(&a);
            if (a.get == a.put) { s_cap.walker_idle = 1; break; }
            if (ss_now_us() - t0 > (uint64_t)s_cfg.walker_ms * 1000ull || s_cap.walker_passes >= 64) break;
            s_host.walker_pass();
            s_cap.walker_passes++;
            s_host.walker_info(&z);
            if (z.get == a.get && z.put == a.put && s_cap.walker_passes > 1) break;   /* parked / acquire */
        }
        s_host.walker_info(&s_cap.w1);
    }
    s_cap.walker_ms = (double)(ss_now_us() - t0) / 1000.0;
}

static int spu_park_all(void)
{
    s_cap.spu_on = s_cfg.spu;
    if (!s_cfg.spu) return 1;
    int reg = 0;
    for (int i = 0; i < SS_SPU_MAX; i++) if (s_spu[i].used == 1) reg++;
    if (!reg) return 1;
    const uint64_t t0 = ss_now_us();
    if (s_spu_ops && s_spu_ops->force_hops) s_spu_ops->force_hops(1);
    InterlockedExchange(&g_ss_spu_req, 1);
    co.spu_req = 1;
    int ok = 0;
    for (unsigned spins = 0;; spins++) {
        int n = 0, p = 0;
        for (int i = 0; i < SS_SPU_MAX; i++) {
            const ss_spu_slot* s = &s_spu[i];
            if (s->used != 1) continue;
            n++;
            if (s->state == 1 && s->gen == s_spu_gen) p++;
        }
        if (p == n) { ok = 1; break; }
        if (ss_now_us() - t0 > (uint64_t)s_cfg.spu_timeout_ms * 1000ull) break;
        if (spins < 200) SwitchToThread(); else Sleep(1);
    }
    capture_spu(t0);
    double mx = 0;
    for (int k = 0; k < s_cap.nspu; k++) if (s_cap.spu[k].parked && s_cap.spu[k].ms > mx) mx = s_cap.spu[k].ms;
    s_cap.spu_ms = ok ? mx : (double)(ss_now_us() - t0) / 1000.0;
    return ok;
}

/* A stop is over (everything released): the census's statistics and report,
 * or the request's attempt line, then the request decides what is next. */
static void finish(uint64_t now, int ok, const char* why, int reason)
{
    s_cap.ok = ok;
    s_cap.why = why;
    s_cap.stop_ms = (double)(now - co.t_attempt) / 1000.0;
    if (s_rq.state == RQ_ACTIVE) s_rq.stopped_ms += s_cap.stop_ms;
    if (now > co.t_attempt) co.stopped_us += now - co.t_attempt;   /* (not play time) */
    if (s_cap.purpose == SS_P_CENSUS) {
        s_st.attempts++;
        const unsigned k = s_st.n % SS_HIST;
        if (ok) {
            s_st.ok++;
            s_st.censuses++;
            if (s_cap.ppu_ms <= 500.0) s_st.within_500++;
            s_st.ppu[k] = (float)s_cap.ppu_ms;
            s_st.stop[k] = (float)s_cap.stop_ms;
            s_st.n++;
            if (s_cap.strict_n && s_cap.strict_n == s_cap.parked && s_cap.strict_ok == s_cap.strict_n)
                s_st.strict_stops++;
        }
        for (int i = 0; i < s_cap.nthr; i++) {
            const ss_cap_thr* c = &s_cap.thr[i];
            ss_thr* r = &s_thr[c->tid];
            if (c->parked) {
                r->n_parks++; if (c->tier < 2) r->n_tier1++;
                r->sum_ms += c->ms; if (c->ms > r->max_ms) r->max_ms = c->ms;
            } else r->n_straggler++;
        }
        report();
        write_chains();
    } else {
        attempt_line(reason);
    }
    co.st = CO_IDLE;
    rq_attempt_done(now, ok, reason);
}

static void stop_converged(void)
{
    /* everything below is synchronous on the frame-clock thread: the walker
     * runs only here, so it is parked by construction until we return */
    walker_drain();
    const int spu_ok = spu_park_all();
    capture_threads(co.t_ppu);                        /* chains read with everything stopped */
    s_cap.unreg_visits = s_unreg_visits;
    /* The other purposes: is this stop one a save (strict) or a load
     * (lenient) can use? Judged now, with everything still parked. */
    int reason = SS_REASON_OK;
    const int p = s_cap.purpose;
    if (p != SS_P_CENSUS) reason = eligibility(p != SS_P_LOAD, spu_ok);
    /* An eligible SAVE is captured now, still stopped (M4b). */
    if (reason == SS_REASON_OK && p == SS_P_SAVE) reason = save_capture();
    /* An eligible LOAD / SELFTEST that this build can run (thread recreation
     * registered; a LOAD with an image): the load's own checks; a SELFTEST
     * then captures state A and holds it, a LOAD flushes the renderer and
     * waits for the GPU -- then the load itself, from the discard (the point
     * of no return) to the release (M4c). Otherwise "not yet" as before. */
    const ss_image* img = NULL;
    int do_load = 0;
    stop_gens lg;                                     /* the stop a load runs in (the watchdog can end it) */
    lg.gen = s_gen; lg.spu_gen = s_spu_gen; lg.mix_gen = s_mix_gen;
    if (reason == SS_REASON_OK && (p == SS_P_LOAD || p == SS_P_SELFTEST) && s_ppu_recreate && s_sr_ops.run &&
        (p == SS_P_SELFTEST || s_rq.r.image)) {
        reason = load_checks();
        if (reason == SS_REASON_OK && p == SS_P_SELFTEST) {
            reason = save_capture();
            if (reason == SS_REASON_OK && !(img = ss_image_hold()))
                reason = blocked(SS_REASON_CAPTURE, "capture", "the captured state could not be held");
            char why[192];
            why[0] = 0;
            if (reason == SS_REASON_OK && s_ppu_image_check && s_ppu_image_check(img, why, sizeof why))
                reason = blocked(SS_REASON_NOT_RESUMABLE, "state A", "%s", why);
        } else if (reason == SS_REASON_OK) {
            img = s_rq.r.image;
            InterlockedExchange(&s_co_capturing, 1);  /* the watchdog's grace for the GPU flush, as a save's */
            const uint64_t t0 = ss_now_us();
            const int idle = s_host.gpu_idle ? s_host.gpu_idle() : 0;
            s_cap.gpu_ms = (double)(ss_now_us() - t0) / 1000.0;
            if (idle < 0)
                reason = blocked(SS_REASON_GPU, "GPU", "the GPU did not go idle (its fence wait gave up after %.0f ms)",
                                 s_cap.gpu_ms);
            else if (!stop_intact(&lg))
                reason = blocked(SS_REASON_CAPTURE, "watchdog", "the stop's watchdog released every thread during the"
                                 " load's GPU flush (%.0f ms): nothing discarded", s_cap.gpu_ms);
        }
        do_load = reason == SS_REASON_OK;
        if (!do_load && p == SS_P_SELFTEST) ss_image_release();
    }
    if (g_ss_on_capture && g_ss_req) g_ss_on_capture(g_ss_on_capture_user);   /* (not after the watchdog) */
    /* From here the watchdog stops counting: the stop found intact and
     * s_loading set together, under the lock its park loops hold while they
     * check -- a stop it released is never loaded into. (After the census
     * hook: s_loading makes parks read as the load's.) */
    if (do_load) {
        AcquireSRWLockExclusive(&s_lk);
        const int intact = g_ss_req != 0 && s_gen == lg.gen && s_spu_gen == lg.spu_gen && s_mix_gen == lg.mix_gen;
        if (intact) InterlockedExchange(&s_loading, 1);
        ReleaseSRWLockExclusive(&s_lk);
        if (!intact) {
            do_load = 0;
            reason = blocked(SS_REASON_CAPTURE, "watchdog", "the stop's watchdog released every thread before the"
                             " load began: nothing discarded");
            if (p == SS_P_SELFTEST) ss_image_release();
        }
    }
    if (do_load) {
        load_run(img, rq_verify());                   /* returns released (a failure never returns) */
        if (p == SS_P_SELFTEST) ss_image_release();
        s_cap.loaded = 1;
        finish(ss_now_us(), 1, "", SS_REASON_OK);
        return;
    }
    ss_time_thaw();                                   /* (before any SPU reads the clock again) */
    const uint64_t t_rel = ss_now_us();
    release_spu();
    if (s_host.walker_rebase) s_host.walker_rebase((t_rel - co.t_attempt + 999) / 1000);
    release_ppu_and_mixer();
    if (s_cap.purpose == SS_P_CENSUS && !spu_ok) {
        s_st.fail_spu++;
        reason = blocked(SS_REASON_SPU_BUSY, "SPU", "spu-timeout");
    }
    finish(t_rel, spu_ok, spu_ok ? "" : "spu-timeout", reason);
}

static void stop_abort(const char* why)
{
    if (s_host.walker_info) s_host.walker_info(&s_cap.w1);
    capture_threads(co.t_ppu);                        /* parked chains + stragglers */
    s_cap.unreg_visits = s_unreg_visits;
    const int reason = abort_reason();
    const uint64_t t_rel = ss_now_us();
    release_ppu_and_mixer();
    if (s_host.walker_rebase) s_host.walker_rebase((t_rel - co.t_attempt + 999) / 1000);
    if (s_cap.purpose == SS_P_CENSUS) s_st.fail_ppu++;
    finish(t_rel, 0, why, reason);
}

unsigned ss_flip_count(void) { return co.last_flip; }

void ss_frame_tick(unsigned flip_count)
{
    /* Save / load requests from the window menu and hotkeys (ss_ui.h): taken
     * here, at the frame clock's step, never in the window procedure. */
    if (g_ss_ui_pending && !co.reentry) {
        co.reentry = 1;
        ss_ui_service(flip_count);
        co.reentry = 0;
    }
    if (!g_ss_armed) {
        /* disarmed with a request still queued (a submit that raced ss_configure) */
        if (s_rq.state == RQ_QUEUED && !co.reentry) rq_complete(0, SS_REASON_OFF, ss_now_us(), 0);
        return;
    }
    if (co.reentry) return;
    const int flipped = flip_count != co.last_flip;
    co.last_flip = flip_count;
    if (SS_UNLIKELY(!co.t_first_flip) && flip_count) co.t_first_flip = ss_now_us();   /* play time */
    /* Armed and idle -- the common case, every iteration: no request, no
     * request source. (The flip count is kept, so a request still starts
     * right after a flip.) */
    if (co.st == CO_IDLE && s_rq.state == RQ_FREE && s_cfg.period_s <= 0 && co.sat_next >= s_cfg.n_save_at &&
        co.dump_next >= s_cfg.n_dump_at && s_cfg.selftest_every_s <= 0 && s_cfg.selftest_ab_s <= 0)
        return;
    co.reentry = 1;
    const uint64_t now = ss_now_us();
    switch (co.st) {
    case CO_IDLE:
        if (s_rq.state == RQ_FREE) sources_tick(now);
        if (s_rq.state == RQ_QUEUED) rq_take(now);
        if (s_rq.state == RQ_ACTIVE && now >= co.t_next &&
            (flipped || now - co.t_next >= (uint64_t)s_cfg.noflip_ms * 1000ull) && rq_precheck(now))
            begin_attempt(now);
        break;
    case CO_MIXER:
        if ((s_mix.state == 1 && s_mix.gen == s_mix_gen) || !s_mix_live ||
            now - co.t_mix >= (uint64_t)s_cfg.mixer_timeout_ms * 1000ull)
            begin_ppu(now);
        break;
    case CO_PPU: {
        int total = 0;
        const int parked = roster_parked(&total);
        const uint64_t el = now - co.t_ppu;
        if (parked == total) { stop_converged(); break; }
        if (g_ss_req == 1 && el >= (uint64_t)s_cfg.tier1_ms * 1000ull) {
            InterlockedExchange(&g_ss_req, 2);
            co.t_tier2 = now;
        }
        if (el >= (uint64_t)s_cfg.timeout_ms * 1000ull) stop_abort("ppu-timeout");
        break; }
    }
    co.reentry = 0;
}

/* ===========================================================================
 * P0: per-thread self-resume (SS_SELFRESUME; see ss_core.h)
 *
 * A requested thread (its bit in g_ss_sr_mask) that reaches an S1/S2 entry
 * with nothing nested above its own root -- no guest callback, no libsre
 * bridge, no trampoline pending, on the root's own context -- asks the PPU
 * half (ss_sr_ops.check: runtime/ppu/ppu_selfresume.cpp) whether its guest
 * chain can be rebuilt from the continuation table. If it can, it copies its
 * context (the call's ENTRY context) and longjmps to its root, which discards
 * every host frame above the root. The root resets the host thread-local
 * state those frames held and calls ss_root_resume: restore the copy,
 * re-issue the call, run the continuations up to the root (ss_sr_ops.run).
 * Not touched: guest memory, other threads, kernel objects.
 *
 * Threads: the timer thread raises requests; each guest thread consumes its
 * own and is the only writer of its record's counters (the timer writes only
 * requests / overdue / t_req, the summary reads everything unlocked).
 * =========================================================================*/
volatile int       g_ss_sr_on   = 0;
volatile long long g_ss_sr_mask = 0;

void ss_set_sr_ops(const ss_sr_ops* o) { if (o) s_sr_ops = *o; }   /* (s_sr_ops: above) */

int ss_cont_covered(uint32_t ra, int* noreturn)
{
    if (noreturn) *noreturn = 0;
    if (!s_sr_ops.cont_lookup) return -1;
    if (s_sr_ops.cont_lookup(ra, noreturn)) return 1;
    if (s_ppu.is_code && !s_ppu.is_code(ra)) return 2;   /* not lifted code: past the chain's root */
    return 0;
}

static struct {
    unsigned           period_ms;
    unsigned long long sel;          /* selected tids, bit tid-1 */
    double             start_s;
    long               log_n;
    uint64_t           t0;
    int                at_root;      /* SS_SELFRESUME_ATROOT: request each selected thread at its root */
} s_srcfg;
static volatile long      s_sr_timer_started;
static volatile long long s_sr_rooted;          /* tids that have a root (bit tid-1) */

typedef struct ss_root_rec {
    void*               jb;                     /* jmp_buf* of the root's setjmp */
    struct ppu_context* ctx;                    /* the thread's own context */
    ss_sr_root          r;
} ss_root_rec;
static PPU_THREAD_LOCAL ss_root_rec t_root;

typedef struct ss_sr_thr {
    ppu_context snap;                           /* entry context of the call it resumes with */
    int      at, frames, icall, vcall;
    uint32_t num, ra;
    volatile uint64_t t_req;                    /* when the pending request was raised; 0 none */
    uint64_t t_req_taken, t_park;
    unsigned requests, resumes, overdue, roots, ctx_changed;
    unsigned skip[SS_SR__N];
    unsigned refused[16];
    double   lat_sum_ms, lat_max_ms;
    unsigned long long frames_sum;
    int      frames_max, icall_max;
    uintptr_t host_sp0;
    unsigned long long host_sp_drift;
} ss_sr_thr;
static ss_sr_thr s_sr[SS_MAX_TID + 1];

static void sr_or(volatile long long* p, unsigned long long b)
{
#ifdef _WIN32
    InterlockedOr64((volatile LONG64*)p, (LONG64)b);
#else
    __atomic_fetch_or((long long*)p, (long long)b, __ATOMIC_SEQ_CST);
#endif
}
static void sr_and(volatile long long* p, unsigned long long b)
{
#ifdef _WIN32
    InterlockedAnd64((volatile LONG64*)p, (LONG64)b);
#else
    __atomic_fetch_and((long long*)p, (long long)b, __ATOMIC_SEQ_CST);
#endif
}

/* ---- requests ------------------------------------------------------------ */
void ss_sr_request(unsigned tid)
{
    if (!g_ss_sr_on || tid == 0 || tid > SS_MAX_TID) return;
    const unsigned long long b = 1ull << (tid - 1);
    if ((unsigned long long)g_ss_sr_mask & b) { s_sr[tid].overdue++; return; }
    s_sr[tid].requests++;
    s_sr[tid].t_req = ss_now_us();
    sr_or(&g_ss_sr_mask, b);
}

static void sr_request_all(void)
{
    const unsigned long long want = (unsigned long long)s_sr_rooted & s_srcfg.sel;
    if (!want) return;
    for (unsigned t = 1; t <= SS_MAX_TID; t++)
        if (want & (1ull << (t - 1))) ss_sr_request(t);
}

#ifdef _WIN32
static DWORD WINAPI sr_timer_proc(LPVOID arg)
#else
static void* sr_timer_proc(void* arg)
#endif
{
    (void)arg;
    const uint32_t n = s_sr_ops.count ? s_sr_ops.count() : 0;
    fprintf(stderr, "[ss] self-resume: %u continuation(s) registered%s\n", n,
            !s_sr_ops.run ? " -- NO PPU HALF (runtime/ppu/ppu_selfresume.cpp is not in this build):"
                            " nothing will resume"
            : n ? "" : " -- NONE: relift with --cont-list config/ss_cont_list.txt; every thread"
                       " will be skipped as not-covered");
    fflush(stderr);
    const uint64_t t_start = s_srcfg.t0 + (uint64_t)(s_srcfg.start_s * 1e6);
    uint64_t next_sum = ss_now_us() + 10000000ull;
    for (;;) {
        Sleep(s_srcfg.period_ms ? s_srcfg.period_ms : 1000);
        const uint64_t now = ss_now_us();
        if (s_srcfg.period_ms && now >= t_start) sr_request_all();
        if (now >= next_sum) {
            next_sum = now + 10000000ull;
            ss_sr_summary("periodic");
        }
    }
}

static void sr_atexit(void) { ss_sr_summary("exit"); }

static void sr_timer_start(void)
{
    if (InterlockedCompareExchange(&s_sr_timer_started, 1, 0) != 0) return;
    atexit(sr_atexit);
#ifdef _WIN32
    HANDLE h = CreateThread(NULL, 64 * 1024, sr_timer_proc, NULL, 0, NULL);
    if (h) CloseHandle(h);
#else
    pthread_t th;
    if (pthread_create(&th, NULL, sr_timer_proc, NULL) == 0) pthread_detach(th);
#endif
}

void ss_sr_configure(unsigned period_ms, unsigned long long tid_mask, double start_s, long log_n)
{
    s_srcfg.period_ms = period_ms;
    s_srcfg.sel = tid_mask;
    s_srcfg.start_s = start_s;
    s_srcfg.log_n = log_n;
    s_srcfg.t0 = ss_now_us();
    g_ss_sr_on = 1;
}

static void sr_init_env(void)
{
    const char* e = getenv("SS_SELFRESUME");
    if (!e || !*e || atoi(e) <= 0) return;
    unsigned long long sel = ~0ull;
    const char* t = getenv("SS_SELFRESUME_TID");
    if (t && *t) {
        sel = 0;
        for (const char* p = t; *p;) {
            char* end;
            const unsigned long v = strtoul(p, &end, 10);
            if (end == p) { p++; continue; }
            if (v >= 1 && v <= SS_MAX_TID) sel |= 1ull << (v - 1);
            p = end;
        }
    }
    const char* st = getenv("SS_SELFRESUME_START");
    const char* lg = getenv("SS_SELFRESUME_LOG");
    ss_sr_configure((unsigned)atoi(e), sel, (st && *st) ? atof(st) : 0.0,
                    (lg && *lg) ? atol(lg) : 1000000L);
    { const char* ar = getenv("SS_SELFRESUME_ATROOT"); s_srcfg.at_root = ar && *ar && *ar != '0'; }
    char who[200];
    if (sel == ~0ull) strcpy(who, "all");
    else {
        int p = 0;
        who[0] = 0;
        for (unsigned i = 1; i <= SS_MAX_TID && p < (int)sizeof who - 8; i++)
            if (sel & (1ull << (i - 1))) p += snprintf(who + p, sizeof who - p, "%s%u", p ? "," : "", i);
        if (!p) strcpy(who, "none (SS_SELFRESUME_TID names no thread 1..64)");
    }
    fprintf(stderr, "[ss] self-resume armed (SS_SELFRESUME): every %u ms, threads %s, from t=%.1f s,"
                    " a line for each of a thread's first %ld resumes then every 100th%s\n",
            s_srcfg.period_ms, who, s_srcfg.start_s, s_srcfg.log_n,
            s_srcfg.at_root ? "; each also requested at its root (SS_SELFRESUME_ATROOT)" : "");
    fflush(stderr);
}

/* ---- roots --------------------------------------------------------------- */
static PPU_THREAD_LOCAL unsigned t_root_tid;   /* the s_roots[] record this thread wrote */
static PPU_THREAD_LOCAL long     t_root_tok;   /* ... and its token there */
static volatile long s_root_tok;

/* The root record of thread `tid`: the census's / a save's copy (read by the
 * coordinator while the thread is parked) and the thread's own (t_root:
 * where a self-resume or a load's discard longjmps to). */
static void root_record(void* jb, struct ppu_context* ctx, const ss_sr_root* rr)
{
    const uint64_t tid = ctx->thread_id;
    if (tid >= 1 && tid <= SS_MAX_TID) {
        long tok = InterlockedIncrement(&s_root_tok);
        if (!tok) tok = InterlockedIncrement(&s_root_tok);   /* (0 means none) */
        s_roots[tid].r = *rr;
        InterlockedExchange(&s_roots[tid].valid, tok);
        t_root_tid = (unsigned)tid;
        t_root_tok = tok;
    }
    memset(&t_root, 0, sizeof t_root);
    t_root.jb = jb;
    t_root.ctx = ctx;
    t_root.r = *rr;
}

static void sr_root_requests(uint64_t tid);

void ss_root_enter(void* jb, struct ppu_context* ctx)
{
    if (!jb || !ctx || (!g_ss_sr_on && !g_ss_armed)) return;
    const uint64_t tid = ctx->thread_id;
    ss_sr_root rr;
    rr.root_lr = (uint32_t)ctx->lr;
    rr.root_sp = (uint32_t)ctx->gpr[1];
    /* main has no recorded stack range: below its entry r1 */
    rr.stack_lo = 0x10000u;
    rr.stack_hi = rr.root_sp + 0x10u;
    if (tid >= 1 && tid <= SS_MAX_TID) {
        const ppu_thread_info* ti = &g_ppu_threads[tid - 1];
        if (ti->stack_size && rr.root_sp >= ti->stack_addr && rr.root_sp < ti->stack_addr + ti->stack_size) {
            rr.stack_lo = ti->stack_addr;
            rr.stack_hi = ti->stack_addr + ti->stack_size;
        }
    }
    /* Armed (always, M4a) the thread keeps its jump buffer too: a load's
     * discard (M4c) longjmps there; P0 only adds its requests below. */
    root_record(jb, ctx, &rr);
    if (!g_ss_sr_on) return;
    sr_root_requests(tid);
}

/* A recreated thread's root (M4c): the root record of its restored park --
 * never one derived from its restored, deeply nested context (H3). */
void ss_root_load_enter(void* jb, struct ppu_context* ctx)
{
    if (!jb || !ctx) return;
    const uint64_t tid = ctx->thread_id;
    ss_sr_root rr;
    memset(&rr, 0, sizeof rr);
    if (tid >= 1 && tid <= SS_MAX_TID && s_lpark[tid].valid && s_lpark[tid].root_valid) rr = s_lpark[tid].root;
    root_record(jb, ctx, &rr);
    if (g_ss_sr_on) sr_root_requests(tid);
}

/* A parked thread a load discards: to its root (ss_core.h "the load"). */
static void discard_self(void)
{
    if (t_root.jb) longjmp(*(jmp_buf*)t_root.jb, SS_ROOT_DISCARD);
    fprintf(stderr, "[ss] FATAL: a load discarded a thread with no root (host thread %lu)\n",
            (unsigned long)GetCurrentThreadId());
    fflush(stderr);
    abort();
}

/* P0's state and every root record, after a load's discard: the threads they
 * belonged to are gone (critique H2 / H3). */
static void sr_reset_all(void)
{
    sr_and(&g_ss_sr_mask, 0);
    sr_and(&s_sr_rooted, 0);
    for (unsigned t = 0; t <= SS_MAX_TID; t++) { s_sr[t].t_req = 0; s_sr[t].host_sp0 = 0; }
}

void ss_root_load_run(int discarded)
{
    struct ppu_context* ctx = t_root.ctx;
    const uint64_t tid = ctx ? ctx->thread_id : 0;
    if (discarded) InterlockedExchange(&s_main_at_gate, 1);   /* (main, after its discard) */
    ss_load_gate_wait();
    if (!ctx || tid == 0 || tid > SS_MAX_TID || !s_lpark[tid].valid) {
        fprintf(stderr, "[ss] FATAL: a thread reached its load gate with no park record to resume (tid=%llu)\n",
                (unsigned long long)tid);
        fflush(stderr);
        abort();
    }
    ss_lpark* p = &s_lpark[tid];
    const int at = p->at;
    const uint32_t num = p->num, obj = p->obj;
    const ss_wait_rec rec = p->rec;
    ss_sr_root root = p->root;
    if (!p->root_valid) memset(&root, 0, sizeof root);
    memcpy(ctx, &p->ctx, sizeof *ctx);
    InterlockedExchange(&p->valid, 0);                /* consumed */
    if (discarded) root_record(t_root.jb, ctx, &root);   /* main: the image's root (the same entry) */
    ss_thread_root_reset();
    if (at == SS_IN_WAIT) {
        if (!s_sr_ops.run_wait) {
            fprintf(stderr, "[ss] FATAL: tid=%llu resumes from a %s wait, and this build has no S3 resume\n",
                    (unsigned long long)tid, ss_wait_name((int)num));
            fflush(stderr);
            abort();
        }
        s_sr_ops.run_wait(ctx, (int)num, obj, &rec, &root);
    } else {
        s_sr_ops.run(ctx, at, num, &root);            /* S1 / S2: re-issue the call, then the continuations */
    }
}

static void sr_root_requests(uint64_t tid)
{
    if (tid >= 1 && tid <= SS_MAX_TID) {
        const unsigned long long b = 1ull << (tid - 1);
        sr_and(&g_ss_sr_mask, ~b);
        s_sr[tid].t_req = 0;
        /* A new root is a new host thread (the kernel reuses a tid once its
         * thread exited): the host-frame drift check compares resumes of
         * this thread only, not its stack with the old thread's. */
        s_sr[tid].host_sp0 = 0;
        sr_or(&s_sr_rooted, b);
        if (s_srcfg.at_root && (s_srcfg.sel & b)) ss_sr_request((unsigned)tid);
    }
    sr_timer_start();
}

void ss_root_leave(void)
{
    /* Only this thread's own record: by now a joiner (or a detached exit)
     * may have freed the slot, and a new thread taken its tid and entered. */
    int mine = 0;
    if (t_root_tid) {
        mine = InterlockedCompareExchange(&s_roots[t_root_tid].valid, 0, t_root_tok) == t_root_tok;
        t_root_tid = 0;
    }
    if (!g_ss_sr_on) { memset(&t_root, 0, sizeof t_root); return; }   /* (no jump to a frame that is gone) */
    const struct ppu_context* ctx = t_root.ctx;
    if (ctx && mine && ctx->thread_id >= 1 && ctx->thread_id <= SS_MAX_TID) {
        const unsigned long long b = 1ull << (ctx->thread_id - 1);
        sr_and(&s_sr_rooted, ~b);
        sr_and(&g_ss_sr_mask, ~b);
    }
    memset(&t_root, 0, sizeof t_root);
}

/* ---- the safepoint half --------------------------------------------------- */
static void sr_safepoint(struct ppu_context* ctx, int at, uint32_t num, int tramp)
{
    const uint64_t tid = ctx->thread_id;
    if (tid == 0 || tid > SS_MAX_TID) return;               /* host-thread callbacks */
    const unsigned long long b = 1ull << (tid - 1);
    if (!((unsigned long long)g_ss_sr_mask & b)) return;
    ss_sr_thr* s = &s_sr[tid];
    int why, frames = 0;
    if (t_cb_depth > 0)                         why = SS_SR_CALLBACK;
    else if (!t_root.jb || t_root.ctx != ctx)   why = SS_SR_NO_ROOT;   /* not the root's context */
    else if (tramp)                             why = SS_SR_TRAMP;
    else if (t_br_depth > 0)                    why = SS_SR_BRIDGE;
    else if (!s_sr_ops.check || !s_sr_ops.run)  why = SS_SR_NO_OPS;
    else why = s_sr_ops.check(ctx, at, num, &t_root.r, &frames);
    if (why == SS_SR_OK) {
        memcpy(&s->snap, ctx, sizeof s->snap);
        s->at = at;
        s->num = num;
        s->frames = frames;
        s->ra = at == SS_AT_SC ? (uint32_t)ctx->sc_ra : (uint32_t)ctx->lr;
        s->t_park = ss_now_us();
        s->t_req_taken = s->t_req;
        s->t_req = 0;
        int d = -1, v = -1;
        if (s_ppu.icall_state) s_ppu.icall_state(&d, &v);   /* what the root reset will drop */
        s->icall = d;
        s->vcall = v;
        sr_and(&g_ss_sr_mask, ~b);
        longjmp(*(jmp_buf*)t_root.jb, SS_ROOT_RESUME);       /* -> the thread root */
    }
    if (why >= SS_SR_REFUSED_BASE) {
        s->skip[SS_SR_REFUSED]++;
        s->refused[(why - SS_SR_REFUSED_BASE) & 15]++;
    } else if (why > 0 && why < SS_SR__N) {
        s->skip[why]++;
    }
}

/* ---- the root half -------------------------------------------------------- */
static void sr_ctx_diff(unsigned tid, const ppu_context* a, const ppu_context* b)
{
    char d[400];
    int p = 0;
#define SR_CMP(f) if (memcmp(&a->f, &b->f, sizeof a->f) && p < (int)sizeof d - 24) \
                      p += snprintf(d + p, sizeof d - p, " " #f)
    SR_CMP(gpr); SR_CMP(fpr); SR_CMP(vr); SR_CMP(cr); SR_CMP(lr); SR_CMP(ctr); SR_CMP(xer);
    SR_CMP(fpscr); SR_CMP(vscr); SR_CMP(cia); SR_CMP(thread_id); SR_CMP(reserve_addr);
    SR_CMP(reserve_value); SR_CMP(reserve_valid); SR_CMP(sc_ra);
#undef SR_CMP
    fprintf(stderr, "[ss] tid=%u: the thread's context changed between its park and its root:%s"
                    " (restored from the snapshot; logged once per thread)\n", tid, p ? d : " padding");
}

void ss_root_resume(void)
{
    struct ppu_context* ctx = t_root.ctx;
    const uint64_t tid = ctx ? ctx->thread_id : 0;
    if (!ctx || tid == 0 || tid > SS_MAX_TID || !s_sr_ops.run) {
        fprintf(stderr, "[ss] FATAL: a self-resume reached a thread root with no root record"
                        " (tid=%llu)\n", (unsigned long long)tid);
        fflush(stderr);
        abort();
    }
    ss_sr_thr* s = &s_sr[tid];
    volatile int marker = 0;
    const uintptr_t hsp = (uintptr_t)&marker;
    ss_thread_root_reset();
    /* The reservation fields are not the thread's alone: any other PPU
     * store or SPU commit to the reserved line breaks it by writing this
     * context's reserve_addr (ppu_resv_break_*). Not a change the discarded
     * host frames made, so not compared. */
    {
        ppu_context a, b;
        memcpy(&a, ctx, sizeof a);
        memcpy(&b, &s->snap, sizeof b);
        a.reserve_addr = b.reserve_addr = 0;
        a.reserve_value = b.reserve_value = 0;
        a.reserve_valid = b.reserve_valid = 0;
        if (memcmp(&a, &b, sizeof a) != 0 && s->ctx_changed++ == 0)
            sr_ctx_diff((unsigned)tid, &a, &b);
    }
    memcpy(ctx, &s->snap, sizeof *ctx);
    /* A context switch drops the reservation. The lifted stwcx. tests
     * reserve_addr == ea (0 = none), the older helpers reserve_valid. */
    ctx->reserve_addr = 0;
    ctx->reserve_valid = 0;
    const uint64_t tr = s->t_req_taken;
    const double lat = (tr && s->t_park > tr) ? (double)(s->t_park - tr) / 1000.0 : 0.0;
    const unsigned n = ++s->resumes;
    s->lat_sum_ms += lat;
    if (lat > s->lat_max_ms) s->lat_max_ms = lat;
    s->frames_sum += (unsigned long long)s->frames;
    if (s->frames > s->frames_max) s->frames_max = s->frames;
    if (s->icall > s->icall_max) s->icall_max = s->icall;
    if (!s->host_sp0) s->host_sp0 = hsp;
    else {
        const unsigned long long dr = hsp > s->host_sp0 ? hsp - s->host_sp0 : s->host_sp0 - hsp;
        if (dr > s->host_sp_drift) s->host_sp_drift = dr;
    }
    if (s_srcfg.log_n < 0 || (long)n <= s_srcfg.log_n || n % 100 == 0) {
        char at[48], fn[48];
        fmt_at(at, sizeof at, s->at, s->num, 0);
        fmt_fn(fn, sizeof fn, s->ra);
        fprintf(stderr, "[ss] tid=%u resumed frames=%d at %s ra=0x%08X %s icall=%d after %.1f ms (#%u)\n",
                (unsigned)tid, s->frames, at, s->ra, fn, s->icall, lat, n);
    }
    s_sr_ops.run(ctx, s->at, s->num, &t_root.r);   /* re-issue, continuations to the root */
    s->roots++;
}

/* ---- results -------------------------------------------------------------- */
void ss_sr_get_stats(unsigned tid, ss_sr_stats* o)
{
    memset(o, 0, sizeof *o);
    double lat = 0, lat_max = 0;
    unsigned long long fr = 0;
    for (unsigned t = tid ? tid : 1; t <= (tid ? tid : (unsigned)SS_MAX_TID); t++) {
        if (t > SS_MAX_TID) break;
        const ss_sr_thr* s = &s_sr[t];
        o->requests += s->requests; o->resumes += s->resumes; o->roots += s->roots;
        o->overdue += s->overdue; o->ctx_changed += s->ctx_changed;
        for (int k = 0; k < SS_SR__N; k++) o->skip[k] += s->skip[k];
        for (int k = 0; k < 16; k++) o->refused[k] += s->refused[k];
        lat += s->lat_sum_ms;
        if (s->lat_max_ms > lat_max) lat_max = s->lat_max_ms;
        fr += s->frames_sum;
        if (s->frames_max > o->frames_max) o->frames_max = s->frames_max;
        if (s->icall_max > o->icall_max) o->icall_max = s->icall_max;
        if (s->host_sp_drift > o->host_sp_drift) o->host_sp_drift = s->host_sp_drift;
    }
    o->lat_avg_ms = o->resumes ? lat / o->resumes : 0.0;
    o->lat_max_ms = lat_max;
    o->frames_avg = o->resumes ? (double)fr / o->resumes : 0.0;
}

static void sr_refused_text(const ss_sr_stats* st, char* b, size_t n)
{
    size_t p = 0;
    b[0] = 0;
    for (int k = 0; k < 16 && p + 1 < n; k++) {
        if (!st->refused[k]) continue;
        const char* nm = s_sr_ops.strerror ? s_sr_ops.strerror(k) : "?";
        const int w = snprintf(b + p, n - p, "%s%s=%u", p ? " " : " (", nm, st->refused[k]);
        if (w > 0) p += (size_t)w;
    }
    if (p && p + 1 < n) snprintf(b + p, n - p, ")");
}

void ss_sr_summary(const char* when)
{
    if (!g_ss_sr_on) return;
    ss_sr_stats t;
    ss_sr_get_stats(0, &t);
    char rb[256];
    sr_refused_text(&t, rb, sizeof rb);
    fprintf(stderr, "[ss] selfresume %s: requests=%u resumed=%u roots=%u overdue=%u |"
                    " not-covered=%u no-ra=%u callback=%u trampoline=%u bridge=%u no-root=%u no-ops=%u |"
                    " REFUSED=%u%s | ctx-changed=%u host-sp-drift=%llu | latency ms avg=%.2f max=%.1f |"
                    " frames avg=%.1f max=%d | icall-depth-at-park max=%d | %u continuations\n",
            when, t.requests, t.resumes, t.roots, t.overdue, t.skip[SS_SR_NOT_COVERED],
            t.skip[SS_SR_NO_RA], t.skip[SS_SR_CALLBACK], t.skip[SS_SR_TRAMP], t.skip[SS_SR_BRIDGE],
            t.skip[SS_SR_NO_ROOT], t.skip[SS_SR_NO_OPS], t.skip[SS_SR_REFUSED], rb, t.ctx_changed,
            t.host_sp_drift, t.lat_avg_ms, t.lat_max_ms, t.frames_avg, t.frames_max, t.icall_max,
            s_sr_ops.count ? s_sr_ops.count() : 0u);
    if (!strcmp(when, "exit")) {
        for (unsigned tid = 1; tid <= SS_MAX_TID; tid++) {
            ss_sr_stats s;
            ss_sr_get_stats(tid, &s);
            if (!s.requests && !s.resumes) continue;
            sr_refused_text(&s, rb, sizeof rb);
            fprintf(stderr, "[ss]   tid=%u '%s' requests=%u resumed=%u roots=%u overdue=%u not-covered=%u"
                            " no-ra=%u callback=%u bridge=%u no-root=%u REFUSED=%u%s lat-max=%.1fms"
                            " frames-max=%d\n",
                    tid, g_ppu_threads[tid - 1].name[0] ? g_ppu_threads[tid - 1].name : "?",
                    s.requests, s.resumes, s.roots, s.overdue, s.skip[SS_SR_NOT_COVERED],
                    s.skip[SS_SR_NO_RA], s.skip[SS_SR_CALLBACK], s.skip[SS_SR_BRIDGE],
                    s.skip[SS_SR_NO_ROOT], s.skip[SS_SR_REFUSED], rb, s.lat_max_ms, s.frames_max);
        }
    }
    fflush(stderr);
}
