/*
 * ps3recomp - Timer and time syscalls (implementation)
 */

#include "sys_timer.h"
#include "sys_event.h"
#include "../memory/vm.h"
#include "../savestate/ss_core.h"   /* save-state S3 park points */
#include "../savestate/ss_state.h"  /* save-state TIME anchor, KOBJ assertion (M4b) */
#include "../platform/guest_clock.h"   /* the one guest clock (save states M4c) */
#include <stdlib.h>   /* getenv -- an implicit decl returns int, truncating the pointer */
#include <string.h>
#include <stdlib.h>

/* ---------------------------------------------------------------------------
 * Globals
 * -----------------------------------------------------------------------*/
sys_timer_info g_sys_timers[SYS_TIMER_MAX];

#ifdef _WIN32
static LARGE_INTEGER s_qpc_freq;
static int           s_qpc_init = 0;

static void ensure_qpc_init(void)
{
    if (!s_qpc_init) {
        QueryPerformanceFrequency(&s_qpc_freq);
        s_qpc_init = 1;
    }
}

int64_t lv2_usec_deadline(uint64_t usec)
{
    LARGE_INTEGER now;
    ensure_qpc_init();
    QueryPerformanceCounter(&now);
    return now.QuadPart +
        (int64_t)((usec * (uint64_t)s_qpc_freq.QuadPart) / 1000000ULL);
}

int lv2_deadline_passed(int64_t deadline)
{
    LARGE_INTEGER now;
    QueryPerformanceCounter(&now);
    return now.QuadPart >= deadline;
}
#endif

/* WAIT_EVENTS: event-driven waits for registered guest poll loops
 * (wait_events.h). Here, after ensure_qpc_init / s_qpc_freq, which it uses. */
#include "wait_events.inc"

/* ---------------------------------------------------------------------------
 * PPU timebase (mftb/mftbu) -- THE guest clock.
 *
 * One global monotonic counter scaled to the PS3 timebase (79.8 MHz),
 * anchored at first use. The old lifter emission was a per-call-site
 * static that advanced 16667 ticks PER READ -- not a clock at all: every
 * guest timing loop (media pacers, throttles, profilers) computed garbage
 * from it, and each call site had a PRIVATE counter that only moved when
 * polled. Overflow-safe split multiply (rem < qpf, so
 * rem * 79.8e6 < ~8e14 << 2^63).
 * -----------------------------------------------------------------------*/
/* GUEST_TIME_SCALE=<f> (experiment, default 1): every clock the guest reads
 * -- the PPU timebase, sys_time_get_system_time, sys_time_get_current_time,
 * the SPU decrementer -- advances at f times real time. At 1-2 fps a game
 * that integrates with real frame time sees ~1 s steps; f = 0.05 makes those
 * steps look like 50 ms. Sleeps and timeouts are not scaled. */
double ps3_guest_time_scale(void)
{
    static double s = -1.0;
    if (s < 0.0) { const char* e = getenv("GUEST_TIME_SCALE"); double v = e ? atof(e) : 1.0;
                   s = (v > 0.0 && v <= 1000.0) ? v : 1.0; }
    return s;
}
/* GUEST_TIME_SCALE_AFTER=<s>: the scale applies only from <s> seconds after
 * the first clock read, so boot, movies and cutscenes keep their speed. The
 * mapping is piecewise linear in host time (continuous, monotonic): a delta
 * between two host instants is real up to the switch and scaled after it. */
#ifdef _WIN32
static LONGLONG s_gts_switch_qpc = -1;
static void gts_init(void)
{
    if (s_gts_switch_qpc >= 0) return;
    ensure_qpc_init();
    const char* e = getenv("GUEST_TIME_SCALE_AFTER");
    const double after = e ? atof(e) : 0.0;
    s_gts_switch_qpc = ps3_guest_qpc() + (LONGLONG)(after * (double)s_qpc_freq.QuadPart);   /* (guest QPC) */
}
/* scaled length of the host interval [a, b] (QPC ticks) */
uint64_t ps3_guest_dilate_qpc(int64_t a, int64_t b)
{
    const double sc = ps3_guest_time_scale();
    if (sc == 1.0 || b <= a) return (uint64_t)(b - a);
    gts_init();
    const int64_t sw = s_gts_switch_qpc;
    if (b <= sw) return (uint64_t)(b - a);
    const int64_t from = a > sw ? a : sw;
    return (uint64_t)(from - a) + (uint64_t)((double)(b - from) * sc);
}
/* the same in nanoseconds of QPC time (the SPU decrementer's clock) */
uint64_t ps3_guest_dilate_ns(uint64_t a_ns, uint64_t b_ns)
{
    const double sc = ps3_guest_time_scale();
    if (sc == 1.0 || b_ns <= a_ns) return b_ns - a_ns;
    gts_init();
    const uint64_t q = (uint64_t)s_qpc_freq.QuadPart, sw = (uint64_t)s_gts_switch_qpc;
    const uint64_t sw_ns = (sw / q) * 1000000000ull + (sw % q) * 1000000000ull / q;
    if (b_ns <= sw_ns) return b_ns - a_ns;
    const uint64_t from = a_ns > sw_ns ? a_ns : sw_ns;
    return (from - a_ns) + (uint64_t)((double)(b_ns - from) * sc);
}
#else
uint64_t ps3_guest_dilate_qpc(int64_t a, int64_t b) { return (uint64_t)(b - a); }
uint64_t ps3_guest_dilate_ns(uint64_t a_ns, uint64_t b_ns) { return b_ns - a_ns; }
#endif

#ifdef _WIN32
/* The time base's anchor: the guest QPC at its first read. File scope for
 * the save-state clock controls below (ps3_guest_clock_set_tb). */
static LONGLONG s_tb_t0 = 0;

/* The inverse of ps3_guest_dilate_qpc from a: the b with dilate(a, b) == d. */
static LONGLONG guest_undilate_fwd(LONGLONG a, uint64_t d)
{
    const double sc = ps3_guest_time_scale();
    if (sc == 1.0) return a + (LONGLONG)d;
    gts_init();
    const LONGLONG sw = s_gts_switch_qpc;
    const LONGLONG from = a > sw ? a : sw;
    const uint64_t pre = (uint64_t)(from - a);       /* real-speed ticks before the switch */
    if (d <= pre) return a + (LONGLONG)d;
    return from + (LONGLONG)((double)(d - pre) / sc + 0.999);
}
/* ... and back from b: the a with dilate(a, b) == d (a clock's base that
 * makes it read d ticks at b: a save-state anchor's restore). */
int64_t ps3_guest_undilate_back(int64_t b, uint64_t d)
{
    const double sc = ps3_guest_time_scale();
    if (sc == 1.0) return b - (LONGLONG)d;
    gts_init();
    const LONGLONG sw = s_gts_switch_qpc;
    if (b <= sw) return b - (LONGLONG)d;
    const uint64_t scaled = (uint64_t)((double)(b - sw) * sc);   /* dilated ticks after the switch */
    if (d <= scaled) return b - (LONGLONG)((double)d / sc);
    return sw - (LONGLONG)(d - scaled);
}
#endif

uint64_t ppu_timebase_now(void)
{
#ifdef _WIN32
    ensure_qpc_init();
    const LONGLONG now = ps3_guest_qpc();             /* the one guest clock (guest_clock.h) */
    if (!s_tb_t0) s_tb_t0 = now;   /* benign race: same anchor either way */
    uint64_t d = ps3_guest_dilate_qpc(s_tb_t0, now);
    uint64_t q = (uint64_t)s_qpc_freq.QuadPart;
    return (d / q) * PS3_TIMEBASE_FREQ + (d % q) * PS3_TIMEBASE_FREQ / q;
#else
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (uint64_t)ts.tv_sec * PS3_TIMEBASE_FREQ +
           (uint64_t)ts.tv_nsec * PS3_TIMEBASE_FREQ / 1000000000ull;
#endif
}

/* ---------------------------------------------------------------------------
 * The one guest clock's controls (save states M4c; runtime/platform/
 * guest_clock.h, engine design 6.4), registered with the save-state TIME
 * section in sys_timer_init. All three run on the save-state coordinator
 * with every guest thread parked or gone.
 *   freeze  guest time stands still at this instant (a save, its capture to
 *           its release; a load, its discard to its restore)
 *   thaw    it goes on from the frozen instant: the bias takes the frozen
 *           span (the bias first, then the frozen word: a reader that sees
 *           it unfrozen sees the new bias)
 *   set     frozen at the instant the time base reads tb -- a load's TIME
 *           restore: guest time then goes on from the snapshot's, whatever
 *           this session's own clock reads
 * -----------------------------------------------------------------------*/
#ifdef _WIN32
static void guest_clock_freeze(void)
{
    if (g_guest_qpc_frozen) return;
    const long long g = ps3_guest_qpc();
    g_guest_qpc_frozen = g ? g : 1;
}
static void guest_clock_thaw(void)
{
    const long long f = g_guest_qpc_frozen;
    if (!f) return;
    LARGE_INTEGER q;
    QueryPerformanceCounter(&q);
    g_guest_qpc_bias = f - q.QuadPart;
    MemoryBarrier();
    g_guest_qpc_frozen = 0;
}
static void guest_clock_set_tb(uint64_t tb)
{
    ensure_qpc_init();
    if (!s_tb_t0) s_tb_t0 = ps3_guest_qpc();          /* (never read yet: anchor it now) */
    const uint64_t q = (uint64_t)s_qpc_freq.QuadPart;
    /* the dilated QPC ticks the time base counts tb in, rounded up so the
     * first read after the load never reads less than tb */
    const uint64_t d = (tb / PS3_TIMEBASE_FREQ) * q + ((tb % PS3_TIMEBASE_FREQ) * q + PS3_TIMEBASE_FREQ - 1) /
                       PS3_TIMEBASE_FREQ;
    const long long g = guest_undilate_fwd(s_tb_t0, d);
    g_guest_qpc_frozen = g ? g : 1;
}
/* set_qpc (M5): a slot saved by another process. The snapshot's own guest
 * QPC comes back -- converted if this host counts at another frequency --
 * and the time base's anchor moves so it reads tb there (rounded up, as
 * set_tb). Every absolute guest-clock value in the image (report and flip
 * timestamps, s_audio_start_us's base, deadlines the game stored) is then
 * in this process's epoch too. In the saving process this is set_tb's
 * instant, within one QPC tick. GUEST_TIME_SCALE's switch instant stays
 * this process's (an experiment: a dilated slot across a restart is not
 * exact). */
static void guest_clock_set_qpc(uint64_t q, uint64_t f, uint64_t tb)
{
    ensure_qpc_init();
    const uint64_t fq = (uint64_t)s_qpc_freq.QuadPart;
    uint64_t g = q;
    if (f && f != fq) g = (q / f) * fq + (q % f) * fq / f;
    const uint64_t d = (tb / PS3_TIMEBASE_FREQ) * fq + ((tb % PS3_TIMEBASE_FREQ) * fq + PS3_TIMEBASE_FREQ - 1) /
                       PS3_TIMEBASE_FREQ;
    const int64_t t0 = ps3_guest_undilate_back((int64_t)g, d);
    const LONGLONG old_t0 = s_tb_t0;
    s_tb_t0 = t0 ? (LONGLONG)t0 : 1;
    g_guest_qpc_frozen = g ? (long long)g : 1;
    /* (the world is stopped: a log line is fine) another process's epoch -- a slot loaded after a restart */
    if (old_t0 && (s_tb_t0 - old_t0 > (LONGLONG)fq / 1000 || old_t0 - s_tb_t0 > (LONGLONG)fq / 1000)) {
        LARGE_INTEGER now;
        QueryPerformanceCounter(&now);
        fprintf(stderr, "[ss] guest clock: the snapshot's epoch is another process's -- time base re-anchored by"
                        " %+.3f s (QPC at %u Hz%s), guest QPC %+.3f s from this host's now\n",
                (double)(s_tb_t0 - old_t0) / (double)fq, (unsigned)fq, f && f != fq ? ", converted" : "",
                (double)((int64_t)g - (int64_t)now.QuadPart) / (double)fq);
    }
}
static const ss_guest_clock_ops k_guest_clock_ops = { guest_clock_freeze, guest_clock_thaw, guest_clock_set_tb,
                                                      guest_clock_set_qpc };
#endif

static void write_be32(uint32_t addr, uint32_t val)
{
    uint32_t* p = (uint32_t*)vm_to_host(addr);
#if __BYTE_ORDER__ == __ORDER_LITTLE_ENDIAN__ || defined(_WIN32)
    val = ((val >> 24) & 0xFF) | ((val >> 8) & 0xFF00) |
          ((val <<  8) & 0xFF0000) | ((val << 24) & 0xFF000000u);
#endif
    *p = val;
}

static void write_be64(uint32_t addr, uint64_t val)
{
    uint64_t* p = (uint64_t*)vm_to_host(addr);
#if __BYTE_ORDER__ == __ORDER_LITTLE_ENDIAN__ || defined(_WIN32)
    val = ((val >> 56) & 0xFFULL) |
          ((val >> 40) & 0xFF00ULL) |
          ((val >> 24) & 0xFF0000ULL) |
          ((val >>  8) & 0xFF000000ULL) |
          ((val <<  8) & 0xFF00000000ULL) |
          ((val << 24) & 0xFF0000000000ULL) |
          ((val << 40) & 0xFF000000000000ULL) |
          ((val << 56) & 0xFF00000000000000ULL);
#endif
    *p = val;
}

/* Called on entry to every sys_timer_usleep. A guest poll loop sleeps here
 * between looks at whatever it is waiting for -- an RSX label, a flag another
 * thread sets -- which makes this the one place a host-side producer the guest
 * is waiting on can be nudged without a hook in the guest load/store path.
 * cellGcmSys installs its FIFO walker poke (cellGcm_fifo_poke); NULL
 * otherwise. Must be cheap: some titles call usleep 100k times a second. */
extern void (*g_lv2_usleep_hook)(void);
void (*g_lv2_usleep_hook)(void) = 0;

/* ---------------------------------------------------------------------------
 * sys_timer_usleep
 *
 * r3 = microseconds
 * -----------------------------------------------------------------------*/
/* USLEEP_CLAMP=<lr>:<us>[,<lr>:<us>...] (lr hex, us decimal; at most 16): a
 * sys_timer_usleep reached with one of these guest return addresses sleeps at
 * most <us>. The SPU Light Task Kicker re-checks the RSX labels it waits for
 * every 900 / 100 / 100 / 500 us (per state, EBOOT table 0x6F2360) and the Edge
 * kicker every 500 us: poll periods tuned for a 30 fps PS3 frame that sit on
 * the RSX walker's critical path here -- it waits at a SEMAPHORE_ACQUIRE for
 * the lighting the kicker launches. Sub-ms sleeps are a spin in this runtime
 * anyway, so a shorter period costs no more CPU, only more polls. Poll loops
 * only: the guest re-checks its condition after every sleep.
 *   USLEEP_CLAMP=337430:20,337464:20,338CE8:20,338D10:20 */
static uint64_t usleep_clamp(uint32_t lr, uint64_t usec)
{
    /* Parsed once; guest threads race on the first calls, so each parses
     * into locals and the table is published with a release store (every
     * racer writes the same values). */
    static int n = -1;
    static uint32_t c_lr[16], c_us[16];
    int cnt = __atomic_load_n(&n, __ATOMIC_ACQUIRE);
    if (cnt < 0) {
        uint32_t l_lr[16], l_us[16];
        int k = 0;
        const char* e = getenv("USLEEP_CLAMP");
        while (e && *e && k < 16) {
            char* end;
            const unsigned long a = strtoul(e, &end, 16);
            if (*end != ':') break;
            const unsigned long u = strtoul(end + 1, &end, 10);
            l_lr[k] = (uint32_t)a; l_us[k] = (uint32_t)u; k++;
            while (*end == ',' || *end == ' ') end++;
            e = end;
        }
        for (int i = 0; i < k; i++) { c_lr[i] = l_lr[i]; c_us[i] = l_us[i]; }
        if (k && __atomic_load_n(&n, __ATOMIC_ACQUIRE) < 0)
            fprintf(stderr, "[usleep] USLEEP_CLAMP: %d site(s)\n", k);
        __atomic_store_n(&n, k, __ATOMIC_RELEASE);
        cnt = k;
    }
    for (int i = 0; i < cnt; i++)
        if (c_lr[i] == lr) return usec < c_us[i] ? usec : c_us[i];
    return usec;
}

/* KICKER_TRACE=1: once a second per kicker, how long one kick cycle spends in
 * each state of its poll loop -- the RSX -> SPU -> RSX hand-off of a frame,
 * timed from the guest's own state variable (inFamous 2, EBOOT f1c20717):
 *   SPU Light Task Kicker (object in r31, state at +0x318): 0 = waiting for
 *   the RSX label at +0x184, 1 = the label at +0x188, 2 = the light tasks it
 *   kicked still running on the SPUs, 3 = the tail (func_00507114); 4 = done,
 *   which the main thread polls for every 10 us (func_003374BC).
 *   Edge kicker (object in r31, state at +0x6A0): 0..2 polled, 3 = done.
 * Every usleep at a kicker's poll sites is stamped with the state it saw, and
 * the time to its next poll is charged to that state. The first poll of a
 * cycle (lr = the loop's first bl) follows the semaphore wait, which is not
 * charged; the last poll of a cycle is charged its sleep. Each kicker is one
 * guest thread, so its record has a single writer. */
typedef struct {
    uint32_t lr_first, lr_loop, st_off; const char* name;
    unsigned long long t_prev, sl_prev, t_win; int st_prev;
    double acc[8]; unsigned polls[8], cycles;
} kick_tr_t;
static kick_tr_t s_ktr[2] = {
    { 0x00337430u, 0x00337464u, 0x318u, "light-kicker" },
    { 0x00338CE8u, 0x00338D10u, 0x6A0u, "edge-kicker" },
};
static void kicker_trace(ppu_context* ctx, uint64_t usec)
{
    static int on = -1;
    if (on < 0) { const char* e = getenv("KICKER_TRACE"); on = (e && *e && *e != '0') ? 1 : 0; }
    if (!on) return;
    const uint32_t lr = (uint32_t)ctx->lr;
    kick_tr_t* k = NULL;
    for (int i = 0; i < 2; i++)
        if (lr == s_ktr[i].lr_first || lr == s_ktr[i].lr_loop) k = &s_ktr[i];
    if (!k) return;
    extern unsigned long long ps3_qpc_us(void);
    const unsigned long long now = ps3_qpc_us();
    const uint8_t* q = vm_base + (uint32_t)((uint32_t)ctx->gpr[31] + k->st_off);
    const int st = (int)(q[3] & 7u);                      /* big-endian word, small value */
    if (k->t_prev) {
        if (lr == k->lr_first) { k->acc[k->st_prev] += (double)k->sl_prev; k->cycles++; }
        else                   k->acc[k->st_prev] += (double)(now - k->t_prev);
    }
    k->polls[st]++;
    k->t_prev = now; k->sl_prev = usec; k->st_prev = st;
    if (!k->t_win) k->t_win = now;
    if (now - k->t_win >= 1000000ull) {
        const double c = k->cycles ? (double)k->cycles : 1.0;
        fprintf(stderr, "[kicker] %s %.2fs: %u cycles | ms/cycle in state 0 %.3f, 1 %.3f, 2 %.3f, 3 %.3f"
                        " | polls/cycle %.1f %.1f %.1f %.1f\n",
                k->name, (double)(now - k->t_win) / 1e6, k->cycles,
                k->acc[0] / 1e3 / c, k->acc[1] / 1e3 / c, k->acc[2] / 1e3 / c, k->acc[3] / 1e3 / c,
                k->polls[0] / c, k->polls[1] / c, k->polls[2] / c, k->polls[3] / c);
        for (int i = 0; i < 8; i++) { k->acc[i] = 0.0; k->polls[i] = 0; }
        k->cycles = 0; k->t_win = now;
    }
}

static int64_t sys_timer_usleep_body(ppu_context* ctx)
{
    kicker_trace(ctx, LV2_ARG_U64(ctx, 0));               /* KICKER_TRACE (off by default) */
    uint64_t usec = usleep_clamp((uint32_t)ctx->lr, LV2_ARG_U64(ctx, 0));
    { void (*hook)(void) = g_lv2_usleep_hook; if (hook) hook(); }
    { extern unsigned long long ps3_qpc_us(void);
      static int n=0; if (n++ < 60)
        fprintf(stderr, "[WAIT] t=%lluus timer_usleep(%llu us) lr=0x%08llX cia=0x%08llX\n", ps3_qpc_us(),
        (unsigned long long)usec, (unsigned long long)ctx->lr, (unsigned long long)ctx->cia); }
    /* PS3_POLLTOP=<seconds>: name the usleep poll sites.
     *
     * A title that is "hung" is usually not blocked on anything -- every thread
     * is spinning on sys_timer_usleep waiting for a flag, and [BLOCKSUM] only
     * says "syscall 141, 12s". This histograms the callers over a window and
     * prints the top ones, so the answer is a guest address rather than a
     * count. Keyed on ctx->lr: a host-stack backtrace through lifted code has
     * no unwind tables and invents chains (see the Guitar Hero III writeup),
     * and lr is the only guest chain that survives.
     *
     * Deliberately unlocked: the counts are a diagnostic, and a lost increment
     * under a race cannot change which site is at the top of a 30k-per-second
     * poll. */
    { static long s_pt = -1;
      if (s_pt < 0) { const char* e = getenv("PS3_POLLTOP");
                      s_pt = e ? (long)strtoul(e, 0, 10) : 0;
                      if (s_pt < 0) s_pt = 0; }
      if (s_pt > 0) {
        enum { PT_MAX = 128 };
        static uint32_t pt_lr[PT_MAX]; static uint32_t pt_n[PT_MAX];
        static uint64_t pt_us[PT_MAX]; static int pt_used = 0;
        static uint32_t pt_tid[PT_MAX];
        static unsigned long long pt_win = 0;
        uint32_t lr = (uint32_t)ctx->lr;
        int i = 0;
        for (; i < pt_used; i++) if (pt_lr[i] == lr) break;
        if (i == pt_used && pt_used < PT_MAX) {
            pt_lr[pt_used] = lr;
            /* The thread matters as much as the site: "who is waiting" is the
             * half that says whether a poll is the engine idling or the main
             * thread stuck. */
            pt_tid[pt_used] = (uint32_t)ctx->thread_id;
            pt_used++;
        }
        if (i < PT_MAX) { pt_n[i]++; pt_us[i] += usec; }
        { extern unsigned long long ps3_qpc_us(void);
          unsigned long long now = ps3_qpc_us();
          if (!pt_win) pt_win = now;
          else if (now - pt_win >= (unsigned long long)s_pt * 1000000ull) {
            fprintf(stderr, "--- usleep poll sites (last %lds) ---\n", s_pt);
            for (int k = 0; k < 8; k++) {
              int best = -1;
              for (int j = 0; j < pt_used; j++)
                if (pt_n[j] && (best < 0 || pt_n[j] > pt_n[best])) best = j;
              if (best < 0) break;
              fprintf(stderr, "  %8u calls  %6llums slept  tid=%-3u lr=0x%08X\n",
                      pt_n[best], (unsigned long long)(pt_us[best] / 1000),
                      pt_tid[best], pt_lr[best]);
              pt_n[best] = 0;
            }
            fflush(stderr);
            for (int j = 0; j < pt_used; j++) { pt_n[j] = 0; pt_us[j] = 0; }
            pt_win = now;
          } } } }

    /* PS3_WAIT_OBJ=<lr-hex>: when a usleep spin is reached from this return
     * address, dump the registers and the object they point at. A poll loop
     * tells you WHERE it is spinning; this tells you WHAT it is spinning on,
     * which is the part you actually need to find who never releases it. */
    { static long s_wo = -1;
      if (s_wo < 0) { const char* e = getenv("PS3_WAIT_OBJ");
                      s_wo = e ? (long)strtoul(e, 0, 16) : 0; }
      if (s_wo && (uint32_t)ctx->lr == (uint32_t)s_wo) {
        static int _n = 0;
        if (_n++ < 8) {
          /* Dump the words at EVERY plausible object register, not just r29.
           * Which register holds the object is per-title -- r29 was right for
           * the title this was written for and is a spin COUNTER in Guitar
           * Hero III, where the object is in r30/r31. Printing one guess makes
           * the tool silently report the wrong memory as "the thing it waits
           * on", which is worse than printing nothing. */
          fprintf(stderr, "[wait-obj] lr=0x%08X sleep=%lluus", (uint32_t)ctx->lr,
                  (unsigned long long)usec);
          static const int regs[] = { 28, 29, 30, 31, 3 };
          for (unsigned ri = 0; ri < sizeof regs / sizeof regs[0]; ri++) {
            const int r = regs[ri];
            const uint32_t o = (uint32_t)ctx->gpr[r];
            fprintf(stderr, "  r%d=0x%08X", r, o);
            /* Only deref something that looks like a guest pointer: a small
             * integer is a count, and dumping "memory at 4" is noise. */
            if (vm_base && o >= 0x10000u) {
              fprintf(stderr, "[");
              for (int w = 0; w < 4; w++) {
                const uint8_t* q = vm_base + o + (unsigned)w * 4u;
                uint32_t v = ((uint32_t)q[0] << 24) | ((uint32_t)q[1] << 16) |
                             ((uint32_t)q[2] << 8)  | (uint32_t)q[3];
                fprintf(stderr, "%s%08X", w ? " " : "", v);
              }
              fprintf(stderr, "]");
            }
          }
          fprintf(stderr, "\n"); fflush(stderr);
        } } }

    /* POLLSITE: resolve the host chain of the 1ms poller (LBP bringup) to
     * guest functions -- names the stage that is starving. */
    { static int _ps = -1; if (_ps < 0) _ps = getenv("POLLSITE") ? 12 : 0;
      if (_ps > 0 && usec == 1000) { _ps--;
        extern void ppu_log_host_chain(const char*);
        ppu_log_host_chain("usleep1ms"); } }

    /* Save-state S3: a sleep is an idle wait (guest pollers sleep here), so it
     * may park at its start; while armed (always, unless SAVESTATES=0) a long
     * one is sliced so it can park in the middle too -- needed: a stop must
     * not wait out a 100 ms sleep. Unarmed: one load, and the sleep below as
     * before. */
    /* Resume (M4c): ss_resume_sleep below sleeps what is left (the payload's
     * deadline on the guest clock) and returns CELL_OK. */
    if (SS_UNLIKELY(g_ss_req != 0)) {
        ss_wait_rec wr;
        memset(&wr, 0, sizeof wr);
        wr.nid_or_sc = (uint32_t)ctx->gpr[11];
        wr.deadline_ns = ss_guest_ns() + usec * 1000ull + 1ull;
        SS_WAIT_POINT_EX(ctx, SS_W_USLEEP, (uint32_t)usec, &wr);
    }
    /* Only a sleep longer than one slice is sliced: a shorter one has just
     * had its park point, and sleeps below exactly as it does unarmed (the
     * same timer -- or the WAIT_EVENTS wait, which a stop now leaves on --
     * so frame pacing built on short sleeps is unchanged). */
    if (g_ss_armed && usec > (uint64_t)ss_slice_ms(0xFFFFFFFFul) * 1000ull) {
        ss_ppu_sleep_us(ctx, usec, SS_W_USLEEP);
        return CELL_OK;
    }

#ifdef _WIN32
    /* WAIT_EVENTS (wait_events.h): a registered guest poll loop blocks on a
     * host event its writers signal, bounded by its period; 0 = sleep below. */
    if (wev_usleep(ctx, usec)) return CELL_OK;
    /* Use high-resolution sleep via waitable timer for better precision */
    if (usec >= 1000) {
        HANDLE timer = CreateWaitableTimerExW(NULL, NULL,
            0x00000002 /* CREATE_WAITABLE_TIMER_HIGH_RESOLUTION */, TIMER_ALL_ACCESS);
        if (!timer) timer = CreateWaitableTimerExW(NULL, NULL, 0, TIMER_ALL_ACCESS);
        if (timer) {
            LARGE_INTEGER due;
            due.QuadPart = -((LONGLONG)usec * 10); /* 100ns units, negative = relative */
            SetWaitableTimer(timer, &due, 0, NULL, NULL, FALSE);
            WaitForSingleObject(timer, INFINITE);
            CloseHandle(timer);
        } else {
            Sleep((DWORD)(usec / 1000));
        }
    } else if (usec > 0) {
        /* Sub-millisecond sleep. Sleep()/waitable timers round up to the
         * ~0.5-1 ms scheduler quantum, far too coarse for a guest that relies
         * on accurate microsecond pacing -- a short usleep() spin waiting on
         * another thread to make progress otherwise collapses to a single yield
         * and busy-spins at full speed (so the wait is effectively a no-op).
         * Busy-wait to a precise QPC deadline, yielding inside the spin
         * (SwitchToThread) so a sibling host thread the guest may be waiting on
         * still gets the core. Mirrors RPCS3's "Usleep Only" TSC busy-tail. */
        ensure_qpc_init();
        LARGE_INTEGER qpc_start, qpc_now;
        QueryPerformanceCounter(&qpc_start);
        const int64_t qpc_deadline = qpc_start.QuadPart +
            (int64_t)((usec * (uint64_t)s_qpc_freq.QuadPart) / 1000000ULL);
        const int64_t qpc_64us = (int64_t)((64ULL * (uint64_t)s_qpc_freq.QuadPart) / 1000000ULL);
        static __declspec(thread) int64_t t_last_yield = 0;
        do {
            QueryPerformanceCounter(&qpc_now);
            if (qpc_now.QuadPart - t_last_yield >= qpc_64us) {
                t_last_yield = qpc_now.QuadPart;
                SwitchToThread();
            } else {
                YieldProcessor();
            }
        } while (qpc_now.QuadPart < qpc_deadline);
    }
#else
    if (usec > 0) {
        struct timespec ts;
        ts.tv_sec  = (time_t)(usec / 1000000);
        ts.tv_nsec = (long)((usec % 1000000) * 1000);
        nanosleep(&ts, NULL);
    }
#endif

    return CELL_OK;
}

/* PS3_POLLTIME=<seconds>: the wall time actually spent inside sys_timer_usleep,
 * per (guest thread, lr), printed every <seconds> as ms per second. PS3_POLLTOP
 * counts calls and sums the REQUESTED microseconds, which for a usleep(1) poll
 * under-reports the real spin several-fold (each pass is a SwitchToThread + QPC).
 * Sub-ms sleeps are spins here, so this is also the CPU a poll burns. inFamous 2's
 * main thread, once per frame: lr 0x001DB7DC = waiting for the SPU Light Task
 * Kicker to reach state 4 (func_003374BC, usleep(10)); lr 0x00370600 / 0x00370640
 * / 0x00370668 = waiting on a WWS job-queue barrier (func_003705D8 via
 * func_0037163C, usleep(1)) -- i.e. on SPU jobs to finish; func_0037163C is
 * reached from func_000C6850 (lr 0x1DB7C8 site), from func_003374BC after the
 * kicker is done, and at 0x1DB7F4. PS3_POLLTIME_R31=370600,370640,370668 also
 * keys those sites by r31 (= the barrier's address, one per WWS queue), so the
 * queues the main thread waits on are told apart. Unset: one load per call. */
#ifdef _WIN32
typedef struct { uint32_t lr, tid, obj, calls; long long ticks; } polltime_slot;
static polltime_slot s_pt_slot[96];
static int s_pt_used;
static long long s_pt_t0, s_pt_freq;
static SRWLOCK s_pt_lock = SRWLOCK_INIT;
static uint32_t s_pt_r31[8]; static int s_pt_nr31;
static int polltime_secs(void)
{
    static int v = -1;
    if (v < 0) {
        const char* e = getenv("PS3_POLLTIME"); int s = e ? atoi(e) : 0;
        const char* r = getenv("PS3_POLLTIME_R31");
        while (r && *r && s_pt_nr31 < 8) {
            char* end; const unsigned long a = strtoul(r, &end, 16);
            if (end == r) break;
            s_pt_r31[s_pt_nr31++] = (uint32_t)a;
            r = (*end == ',') ? end + 1 : end;
        }
        v = s > 0 ? s : 0;   /* racing first calls compute the same values */
    }
    return v;
}
static void polltime_note(uint32_t lr, uint32_t tid, uint32_t obj, long long ticks, long long now, int secs)
{
    AcquireSRWLockExclusive(&s_pt_lock);
    if (!s_pt_freq) { LARGE_INTEGER f; QueryPerformanceFrequency(&f); s_pt_freq = f.QuadPart; s_pt_t0 = now; }
    int i = 0;
    for (; i < s_pt_used; i++)
        if (s_pt_slot[i].lr == lr && s_pt_slot[i].tid == tid && s_pt_slot[i].obj == obj) break;
    if (i == s_pt_used && s_pt_used < 96) {
        s_pt_slot[i].lr = lr; s_pt_slot[i].tid = tid; s_pt_slot[i].obj = obj; s_pt_used++; }
    if (i < 96) { s_pt_slot[i].ticks += ticks; s_pt_slot[i].calls++; }
    const double win = (double)(now - s_pt_t0) / (double)s_pt_freq;
    if (win >= (double)secs) {
        fprintf(stderr, "[polltime] %.2fs: usleep wall time per (guest tid, lr), ms per second:\n", win);
        for (int k = 0; k < 14; k++) {
            int b = -1;
            for (int j = 0; j < s_pt_used; j++)
                if (s_pt_slot[j].calls && (b < 0 || s_pt_slot[j].ticks > s_pt_slot[b].ticks)) b = j;
            if (b < 0) break;
            fprintf(stderr, "[polltime]   tid=%-3u lr=0x%08X r31=0x%08X %8.1f ms/s  %8.0f calls/s\n",
                    s_pt_slot[b].tid, s_pt_slot[b].lr, s_pt_slot[b].obj,
                    1000.0 * (double)s_pt_slot[b].ticks / (double)s_pt_freq / win,
                    (double)s_pt_slot[b].calls / win);
            s_pt_slot[b].calls = 0;
        }
        for (int j = 0; j < s_pt_used; j++) { s_pt_slot[j].calls = 0; s_pt_slot[j].ticks = 0; }
        s_pt_t0 = now;
    }
    ReleaseSRWLockExclusive(&s_pt_lock);
}
#endif

/* CHAIN_TRACE=<file.csv> (diagnostic, off by default; NOTES 2026-10-27, PF1): the
 * frame's PPU -> RSX -> SPU chain, one CSV row per main-thread kicker wait. A
 * "wait" is a run of usleep calls from the lrs named in CHAIN_LR_K (the main
 * thread's wait for the light kicker; inFamous 2 1.04: 1EF2A0) with less than
 * 300 us between one call's return and the next call; CHAIN_LR_B names the
 * barrier waits (WWS job queues: 38AA3C,38AA7C,38AAA4,38B4C8,38B4F4,38B520) and
 * CHAIN_LR_S any other poll, summed per frame. The walker stamps the first
 * readback of a frame (begin / end) and the first back-end label after it
 * (runtime/platform/chain_trace.h). CHAIN_LR_L names the light kicker's poll sites (1.04:
 * 350C54,350C88): each poll stamps the first time a kicker cycle was seen in
 * state 0..3 (the word at r31+0x318: 0 / 1 = waiting for its two RSX labels,
 * 2 = its lighting jobs running, 3 = the tail). Columns (QPC us, ms): see the
 * header row. Off: one load. The walker's stamps reach this file through
 * runtime/platform/chain_trace.h's hook block, filled here when it turns on. */
#ifdef _WIN32
#include "../platform/chain_trace.h"
static int s_chain_state = -1;      /* -1 undecided, 0 off, 1 on */
static void chain_note_hook(int kind);
static void chain_idle_hook(int k, double ms);
typedef struct { uint32_t lr[8]; int n; } chain_set;
static chain_set s_ch_k, s_ch_b, s_ch_s, s_ch_l;
/* the light kicker: per cycle, the first poll seen in each state */
typedef struct { unsigned long long t[4]; int top; } chain_kc;
static chain_kc s_ch_kc[16];
static unsigned s_ch_kcn;
static FILE* s_ch_f;
static SRWLOCK s_ch_lock = SRWLOCK_INIT;
static unsigned long long s_ch_freq;
/* the walker's stamps: a small ring of (readback begin, readback end, label) per frame */
typedef struct { unsigned long long rb0, rb1, lab, pres; double idle[3]; } chain_rb;
/* the walker since its last present: idle ms by what it waited on (0 a semaphore
 * acquire, 1 the put pointer, 2 anything else) */
static double s_ch_idle[3];
static unsigned long long s_ch_pres;
static chain_rb s_ch_rb[16];
static unsigned s_ch_rbn;           /* rings written (the current one is rbn & 15) */
static int s_ch_rb_open;            /* a readback since the last label */
/* the main thread: the open K wait's row, and the B / S waits since the last K wait */
typedef struct { unsigned long long prev_ke, b0, b1, ks, ke; double bms, sms; } chain_row;
static chain_row s_ch_row;
static unsigned long long s_ch_acc_b0, s_ch_acc_b1;
static double s_ch_acc_bms, s_ch_acc_sms;
static unsigned s_ch_frames;
static unsigned long long chain_now_us(void)
{
    LARGE_INTEGER q; QueryPerformanceCounter(&q);
    const unsigned long long v = (unsigned long long)q.QuadPart;
    return (v / s_ch_freq) * 1000000ull + (v % s_ch_freq) * 1000000ull / s_ch_freq;
}
static void chain_parse(const char* e, chain_set* s)
{
    while (e && *e && s->n < 8) {
        char* end; const unsigned long a = strtoul(e, &end, 16);
        if (end == e) break;
        s->lr[s->n++] = (uint32_t)a;
        e = (*end == ',') ? end + 1 : end;
    }
}
static int chain_on(void)
{
    if (s_chain_state >= 0) return s_chain_state;
    AcquireSRWLockExclusive(&s_ch_lock);
    if (s_chain_state < 0) {
        const char* f = getenv("CHAIN_TRACE");
        int on = 0;
        if (f && *f && !(f[0] == '0' && !f[1])) {
            LARGE_INTEGER fr; QueryPerformanceFrequency(&fr); s_ch_freq = (unsigned long long)fr.QuadPart;
            chain_parse(getenv("CHAIN_LR_K"), &s_ch_k);
            chain_parse(getenv("CHAIN_LR_B"), &s_ch_b);
            chain_parse(getenv("CHAIN_LR_S"), &s_ch_s);
            chain_parse(getenv("CHAIN_LR_L"), &s_ch_l);
            s_ch_f = fopen(f, "w");
            if (s_ch_f && s_ch_k.n) {
                fprintf(s_ch_f, "frame,prev_ke_us,b0_us,b1_us,ks_us,ke_us,b_ms,s_ms,rb0_us,rb1_us,label_us,"
                                "kst0_us,kst1_us,kst2_us,kst3_us,pres_us,idle_sema_ms,idle_put_ms,idle_other_ms\n");
                on = 1;
            }
            fprintf(stderr, "[chain] CHAIN_TRACE -> %s: %s (%d K, %d B, %d S, %d L lrs)\n", f,
                    on ? "on" : "OFF (no file or no CHAIN_LR_K)", s_ch_k.n, s_ch_b.n, s_ch_s.n, s_ch_l.n);
        }
        if (on) {                                    /* the walker's stamps (chain_trace.h) */
            g_ps3_chain.note = chain_note_hook;
            g_ps3_chain.idle = chain_idle_hook;
            MemoryBarrier();
            g_ps3_chain.on = 1;
        }
        s_chain_state = on;
    }
    ReleaseSRWLockExclusive(&s_ch_lock);
    return s_chain_state;
}
static int chain_in(const chain_set* s, uint32_t lr)
{
    for (int i = 0; i < s->n; i++) if (s->lr[i] == lr) return 1;
    return 0;
}
/* The walker's idle waits (cellGcmSys.c): k 0 a semaphore acquire, 1 the put
 * pointer, 2 anything else. */
static void chain_idle_hook(int k, double ms)
{
    if (k < 0 || k > 2) k = 2;
    AcquireSRWLockExclusive(&s_ch_lock);
    s_ch_idle[k] += ms;
    ReleaseSRWLockExclusive(&s_ch_lock);
}
/* The walker (rsx_d3d12_backend.c / rsx_commands.c): 1 readback begin, 2 readback
 * end, 3 a back-end label, 4 a present (the end of a frame's last batch). */
static void chain_note_hook(int kind)
{
    const unsigned long long t = chain_now_us();
    AcquireSRWLockExclusive(&s_ch_lock);
    chain_rb* r = &s_ch_rb[s_ch_rbn & 15u];
    if (kind == 1 && !s_ch_rb_open) {
        r->rb0 = t; r->rb1 = 0; r->lab = 0; s_ch_rb_open = 1;
        r->pres = s_ch_pres;
        for (int i = 0; i < 3; i++) r->idle[i] = s_ch_idle[i];
    }
    else if (kind == 4) { s_ch_pres = t; for (int i = 0; i < 3; i++) s_ch_idle[i] = 0.0; }
    else if (kind == 2 && s_ch_rb_open) r->rb1 = t;
    else if (kind == 3 && s_ch_rb_open) { r->lab = t; s_ch_rb_open = 0; s_ch_rbn++; }
    ReleaseSRWLockExclusive(&s_ch_lock);
}
static void chain_flush_row(void)   /* under the lock: the K wait in s_ch_row is complete */
{
    const chain_row* w = &s_ch_row;
    /* the latest completed readback whose label came before the K wait's end */
    const chain_rb* best = NULL;
    for (unsigned i = 0; i < 16; i++) {
        const chain_rb* r = &s_ch_rb[i];
        if (r->lab && r->lab <= w->ke + 50 && (!best || r->lab > best->lab)) best = r;
    }
    /* the latest kicker cycle that reached state 3 before the K wait's end */
    const chain_kc* kc = NULL;
    for (unsigned i = 0; i < 16; i++) {
        const chain_kc* c = &s_ch_kc[i];
        if (c->t[3] && c->t[3] <= w->ke + 50 && (!kc || c->t[3] > kc->t[3])) kc = c;
    }
    fprintf(s_ch_f, "%u,%llu,%llu,%llu,%llu,%llu,%.3f,%.3f,%llu,%llu,%llu,%llu,%llu,%llu,%llu,%llu,%.3f,%.3f,%.3f\n",
            s_ch_frames++, w->prev_ke, w->b0, w->b1, w->ks, w->ke, w->bms, w->sms,
            best ? best->rb0 : 0ull, best ? best->rb1 : 0ull, best ? best->lab : 0ull,
            kc ? kc->t[0] : 0ull, kc ? kc->t[1] : 0ull, kc ? kc->t[2] : 0ull, kc ? kc->t[3] : 0ull,
            best ? best->pres : 0ull, best ? best->idle[0] : 0.0, best ? best->idle[1] : 0.0,
            best ? best->idle[2] : 0.0);
    if ((s_ch_frames & 63u) == 0) fflush(s_ch_f);
}
static void chain_note_kicker(const ppu_context* ctx, unsigned long long t)
{
    if (!vm_base) return;
    const uint8_t* q = vm_base + (uint32_t)((uint32_t)ctx->gpr[31] + 0x318u);
    const uint32_t st = ((uint32_t)q[0] << 24) | ((uint32_t)q[1] << 16) | ((uint32_t)q[2] << 8) | q[3];
    if (st > 3u) return;
    AcquireSRWLockExclusive(&s_ch_lock);
    chain_kc* c = &s_ch_kc[s_ch_kcn & 15u];
    if ((int)st < c->top) {                          /* back to an earlier state: a new cycle */
        s_ch_kcn++;
        c = &s_ch_kc[s_ch_kcn & 15u];
        memset(c, 0, sizeof *c);
    }
    if (!c->t[st]) c->t[st] = t;
    if ((int)st > c->top) c->top = (int)st;
    ReleaseSRWLockExclusive(&s_ch_lock);
}
static void chain_note_wait(uint32_t lr, unsigned long long a, unsigned long long b)
{
    const int k = chain_in(&s_ch_k, lr), bb = !k && chain_in(&s_ch_b, lr), ss = !k && !bb && chain_in(&s_ch_s, lr);
    if (!k && !bb && !ss) return;
    AcquireSRWLockExclusive(&s_ch_lock);
    if (k) {
        if (!s_ch_row.ks || a > s_ch_row.ke + 300) {   /* a new K wait: the last one's row is complete */
            const unsigned long long prev = s_ch_row.ke;
            if (s_ch_row.ks) chain_flush_row();
            s_ch_row.prev_ke = prev;
            s_ch_row.b0 = s_ch_acc_b0; s_ch_row.b1 = s_ch_acc_b1;
            s_ch_row.bms = s_ch_acc_bms; s_ch_row.sms = s_ch_acc_sms;
            s_ch_acc_b0 = s_ch_acc_b1 = 0; s_ch_acc_bms = s_ch_acc_sms = 0.0;
            s_ch_row.ks = a;
        }
        s_ch_row.ke = b;
    } else if (bb) {
        if (!s_ch_acc_b0) s_ch_acc_b0 = a;
        s_ch_acc_b1 = b;
        s_ch_acc_bms += (double)(b - a) / 1000.0;
    } else {
        s_ch_acc_sms += (double)(b - a) / 1000.0;
    }
    ReleaseSRWLockExclusive(&s_ch_lock);
}
#endif

int64_t sys_timer_usleep(ppu_context* ctx)
{
#ifdef _WIN32
    if (s_chain_state != 0 && chain_on()) {         /* CHAIN_TRACE */
        const unsigned long long a = chain_now_us();
        if (s_ch_l.n && chain_in(&s_ch_l, (uint32_t)ctx->lr)) chain_note_kicker(ctx, a);
        const int64_t r = sys_timer_usleep_body(ctx);
        chain_note_wait((uint32_t)ctx->lr, a, chain_now_us());
        return r;
    }
    const int secs = polltime_secs();
    if (secs) {
        const uint32_t lr = (uint32_t)ctx->lr, tid = (uint32_t)ctx->thread_id;
        uint32_t obj = 0;
        for (int i = 0; i < s_pt_nr31; i++) if (s_pt_r31[i] == lr) obj = (uint32_t)ctx->gpr[31];
        LARGE_INTEGER a, b;
        QueryPerformanceCounter(&a);
        const int64_t r = sys_timer_usleep_body(ctx);
        QueryPerformanceCounter(&b);
        polltime_note(lr, tid, obj, b.QuadPart - a.QuadPart, b.QuadPart, secs);
        return r;
    }
#endif
    return sys_timer_usleep_body(ctx);
}

/* ---------------------------------------------------------------------------
 * sys_timer_sleep
 *
 * r3 = seconds
 * -----------------------------------------------------------------------*/
int64_t sys_timer_sleep(ppu_context* ctx)
{
    uint32_t sec = LV2_ARG_U32(ctx, 0);

    if (g_ss_armed) {                         /* save state: sliced, parks between slices (needed:
                                               * a stop cannot wait out a sleep of seconds) */
        ss_ppu_sleep_us(ctx, (uint64_t)sec * 1000000ull, SS_W_SLEEP);
        return CELL_OK;
    }
#ifdef _WIN32
    Sleep(sec * 1000);
#else
    sleep(sec);
#endif

    return CELL_OK;
}

/* ---------------------------------------------------------------------------
 * sys_time_get_current_time
 *
 * r3 = pointer to receive seconds (u64*)
 * r4 = pointer to receive nanoseconds (u64*)
 * -----------------------------------------------------------------------*/
#ifdef _WIN32
/* The wall clock's anchor: Unix-epoch ns and the QPC count at the first read
 * (-1: not read yet). File scope for the save-state TIME anchor below. */
static int64_t s_epoch_ns0 = -1, s_qpc0;

/* The guest wall clock at QPC count q, in ns since 1970 (anchored). */
static uint64_t wall_ns_at(int64_t q)
{
    const uint64_t dq = ps3_guest_dilate_qpc(s_qpc0, q);
    return (uint64_t)s_epoch_ns0
         + (dq / (uint64_t)s_qpc_freq.QuadPart) * 1000000000ULL
         + (dq % (uint64_t)s_qpc_freq.QuadPart) * 1000000000ULL / (uint64_t)s_qpc_freq.QuadPart;
}

/* Save states (TIME, M4b): what sys_time_get_current_time would report now,
 * 0 if the guest never read the wall clock. A time value of this file's, so
 * an anchor of the foundation's TIME section (ss_time_anchor_add, registered
 * in sys_timer_init): M4c re-anchors s_epoch_ns0 / s_qpc0 from it (engine
 * design 6.4). Everything parked: a QPC read, nothing else. */
static uint64_t ss_anchor_wall_ns(void)
{
    if (s_epoch_ns0 < 0) return 0;
    return wall_ns_at(ps3_guest_qpc());
}
/* A load (M4c), inside TIME's restore (the guest clock frozen at the
 * snapshot's instant): the wall clock reads the snapshot's value now and
 * goes on from it -- or, if the guest never read it then, anchors afresh at
 * its next read. */
static void ss_anchor_wall_restore(uint64_t saved, const ss_time_info* at)
{
    (void)at;
    if (!saved) { s_epoch_ns0 = -1; return; }
    ensure_qpc_init();
    s_qpc0 = ps3_guest_qpc();
    s_epoch_ns0 = (int64_t)saved;
}
static const ss_time_anchor k_ss_anchor_wall = { "sys_time.wall_ns", ss_anchor_wall_ns, ss_anchor_wall_restore };
#endif

int64_t sys_time_get_current_time(ppu_context* ctx)
{
    uint32_t sec_addr  = LV2_ARG_PTR(ctx, 0);
    uint32_t nsec_addr = LV2_ARG_PTR(ctx, 1);

    uint64_t sec, nsec;

#ifdef _WIN32
    /* The wall clock, as on the PS3 (and the POSIX branch below): seconds
     * since the Unix epoch. This returned QPC time since host boot -- the
     * title's calendar code saw a date a few days after 1 Jan 1970. Anchored
     * to the system time once and advanced by QPC, so it never steps back. */
    ensure_qpc_init();
    const int64_t now = ps3_guest_qpc();              /* the one guest clock (guest_clock.h) */
    if (s_epoch_ns0 < 0) {
        FILETIME ft;
        GetSystemTimePreciseAsFileTime(&ft);
        const uint64_t t100 = ((uint64_t)ft.dwHighDateTime << 32) | ft.dwLowDateTime;
        s_qpc0 = now;
        s_epoch_ns0 = (int64_t)((t100 - 116444736000000000ULL) * 100ULL);   /* 1601 -> 1970 */
    }
    const uint64_t ns = wall_ns_at(now);
    sec  = ns / 1000000000ULL;
    nsec = ns % 1000000000ULL;
#else
    struct timespec ts;
    clock_gettime(CLOCK_REALTIME, &ts);
    sec  = (uint64_t)ts.tv_sec;
    nsec = (uint64_t)ts.tv_nsec;
#endif

    if (sec_addr != 0) {
        write_be64(sec_addr, sec);
    }
    if (nsec_addr != 0) {
        write_be64(nsec_addr, nsec);
    }

    return CELL_OK;
}

/* ---------------------------------------------------------------------------
 * sys_time_get_timezone (syscall 144): minutes from UTC and the summer-time
 * minutes, both s32.
 *
 * KNOWN ISSUE, left as found: inFamous 2 hangs at its splash screens (it never
 * reaches load_menu_catalog) whenever this writes plausible values -- tested
 * 0/0, -300/0, 0/60, with both the old boot-relative clock and the Unix-epoch
 * sys_time_get_current_time. It boots only when the outputs are left
 * untouched, as the old unimplemented-syscall stub did (the title's time
 * library then reads its own stack: timezone happened to be 0, summer time
 * leftover words such as 0x6AC5273C). A real PS3 writes real values, so the
 * fault is downstream of this call and not yet found. Default: write nothing
 * (the behaviour every working run had). TZ_WRITE=1 writes TZ_MINUTES /
 * TZ_SUMMER (default 0/0) to reproduce the hang; TZ_LOG=1 logs what the
 * caller's memory holds.
 * -----------------------------------------------------------------------*/
int64_t sys_time_get_timezone(ppu_context* ctx)
{
    const uint32_t tz_addr = LV2_ARG_PTR(ctx, 0);
    const uint32_t st_addr = LV2_ARG_PTR(ctx, 1);
    static int wr = -1, lg = -1;
    if (wr < 0) wr = getenv("TZ_WRITE") ? 1 : 0;
    if (lg < 0) lg = getenv("TZ_LOG") ? 1 : 0;
    if (lg) {
        static int n = 0; if (n++ < 12) {
            const uint8_t* a = tz_addr ? (const uint8_t*)vm_to_host(tz_addr) : NULL;
            const uint8_t* b = st_addr ? (const uint8_t*)vm_to_host(st_addr) : NULL;
            fprintf(stderr, "[TZ] tz@0x%X=%02X%02X%02X%02X st@0x%X=%02X%02X%02X%02X lr=0x%llX%c",
                    tz_addr, a ? a[0] : 0, a ? a[1] : 0, a ? a[2] : 0, a ? a[3] : 0,
                    st_addr, b ? b[0] : 0, b ? b[1] : 0, b ? b[2] : 0, b ? b[3] : 0,
                    (unsigned long long)ctx->lr, 10); }
    }
    if (wr) {
        const char* tz = getenv("TZ_MINUTES"); const char* st = getenv("TZ_SUMMER");
        if (tz_addr) write_be32(tz_addr, (uint32_t)(tz ? atoi(tz) : 0));
        if (st_addr) write_be32(st_addr, (uint32_t)(st ? atoi(st) : 0));
    }
    return CELL_OK;
}

/* ---------------------------------------------------------------------------
 * sys_time_get_timebase_frequency
 *
 * Returns the PS3 timebase frequency in r3.
 * -----------------------------------------------------------------------*/
int64_t sys_time_get_timebase_frequency(ppu_context* ctx)
{
    (void)ctx;
    return (int64_t)PS3_TIMEBASE_FREQ;
}

/* ---------------------------------------------------------------------------
 * Periodic timer thread
 * -----------------------------------------------------------------------*/

/* Forward declaration */
static void timer_send_event(sys_timer_info* t);

#ifdef _WIN32
static DWORD WINAPI timer_thread_proc(LPVOID param)
{
    sys_timer_info* t = (sys_timer_info*)param;

    while (t->running) {
        DWORD ms = (DWORD)(t->period_usec / 1000);
        if (ms == 0) ms = 1;

        DWORD result = WaitForSingleObject(t->stop_event, ms);
        if (result == WAIT_OBJECT_0) {
            break; /* stop signaled */
        }

        if (t->running) {
            timer_send_event(t);
        }
    }

    return 0;
}
#else
static void* timer_thread_proc(void* param)
{
    sys_timer_info* t = (sys_timer_info*)param;

    pthread_mutex_lock(&t->mtx);
    while (!t->stop_flag) {
        struct timespec ts;
        clock_gettime(CLOCK_REALTIME, &ts);
        ts.tv_sec  += (time_t)(t->period_usec / 1000000);
        ts.tv_nsec += (long)((t->period_usec % 1000000) * 1000);
        if (ts.tv_nsec >= 1000000000L) {
            ts.tv_sec++;
            ts.tv_nsec -= 1000000000L;
        }

        int rc = pthread_cond_timedwait(&t->cv, &t->mtx, &ts);
        if (t->stop_flag) break;

        if (rc == ETIMEDOUT) {
            pthread_mutex_unlock(&t->mtx);
            timer_send_event(t);
            pthread_mutex_lock(&t->mtx);
        }
    }
    pthread_mutex_unlock(&t->mtx);

    return NULL;
}
#endif

static void timer_send_event(sys_timer_info* t)
{
    if (t->event_queue_id <= 0 || t->event_queue_id > SYS_EVENT_QUEUE_MAX)
        return;

    sys_event_queue_info* q = &g_sys_event_queues[t->event_queue_id - 1];
    if (!q->active)
        return;

    sys_event_t evt;
    evt.source = t->source;
    evt.data1  = t->data1;
    evt.data2  = 0;
    evt.data3  = 0;

    /* Push event (ignore if queue full) */
#ifdef _WIN32
    EnterCriticalSection(&q->lock);
#else
    pthread_mutex_lock(&q->lock);
#endif

    if (q->count < q->capacity) {
        q->buffer[q->tail] = evt;
        q->tail = (q->tail + 1) % q->capacity;
        q->count++;
#ifdef _WIN32
        WakeConditionVariable(&q->not_empty);
#else
        pthread_cond_signal(&q->not_empty);
#endif
    }

#ifdef _WIN32
    LeaveCriticalSection(&q->lock);
#else
    pthread_mutex_unlock(&q->lock);
#endif
}

/* ---------------------------------------------------------------------------
 * sys_timer_create
 *
 * r3 = pointer to receive timer ID (u32*)
 * -----------------------------------------------------------------------*/
int64_t sys_timer_create(ppu_context* ctx)
{
    uint32_t id_out_addr = LV2_ARG_PTR(ctx, 0);

    int slot = -1;
    for (int i = 0; i < SYS_TIMER_MAX; i++) {
        if (!g_sys_timers[i].active) { slot = i; break; }
    }
    if (slot < 0)
        return (int64_t)(int32_t)CELL_EAGAIN;

    sys_timer_info* t = &g_sys_timers[slot];
    memset(t, 0, sizeof(*t));
    t->active  = 1;
    t->running = 0;
    t->event_queue_id = 0;

#ifdef _WIN32
    t->stop_event    = NULL;
    t->thread_handle = NULL;
    t->timer_handle  = NULL;
#else
    pthread_mutex_init(&t->mtx, NULL);
    pthread_cond_init(&t->cv, NULL);
    t->stop_flag = 0;
#endif

    uint32_t timer_id = (uint32_t)(slot + 1);
    if (id_out_addr != 0) {
        write_be32(id_out_addr, timer_id);
    }

    return CELL_OK;
}

/* ---------------------------------------------------------------------------
 * sys_timer_destroy
 *
 * r3 = timer_id
 * -----------------------------------------------------------------------*/
int64_t sys_timer_destroy(ppu_context* ctx)
{
    uint32_t timer_id = LV2_ARG_U32(ctx, 0);

    if (timer_id == 0 || timer_id > SYS_TIMER_MAX)
        return (int64_t)(int32_t)CELL_ESRCH;

    sys_timer_info* t = &g_sys_timers[timer_id - 1];
    if (!t->active)
        return (int64_t)(int32_t)CELL_ESRCH;

    /* Stop if running */
    if (t->running) {
        t->running = 0;
#ifdef _WIN32
        if (t->stop_event) SetEvent(t->stop_event);
        if (t->thread_handle) {
            WaitForSingleObject(t->thread_handle, 3000);
            CloseHandle(t->thread_handle);
        }
        if (t->stop_event) CloseHandle(t->stop_event);
#else
        pthread_mutex_lock(&t->mtx);
        t->stop_flag = 1;
        pthread_cond_signal(&t->cv);
        pthread_mutex_unlock(&t->mtx);
        pthread_join(t->thread, NULL);
        pthread_mutex_destroy(&t->mtx);
        pthread_cond_destroy(&t->cv);
#endif
    }

    t->active = 0;
    return CELL_OK;
}

/* ---------------------------------------------------------------------------
 * sys_timer_connect_event_queue
 *
 * r3 = timer_id
 * r4 = queue_id
 * r5 = source
 * r6 = data1
 * -----------------------------------------------------------------------*/
int64_t sys_timer_connect_event_queue(ppu_context* ctx)
{
    uint32_t timer_id = LV2_ARG_U32(ctx, 0);
    uint32_t queue_id = LV2_ARG_U32(ctx, 1);
    uint64_t source   = LV2_ARG_U64(ctx, 2);
    uint64_t data1    = LV2_ARG_U64(ctx, 3);

    if (timer_id == 0 || timer_id > SYS_TIMER_MAX)
        return (int64_t)(int32_t)CELL_ESRCH;

    sys_timer_info* t = &g_sys_timers[timer_id - 1];
    if (!t->active)
        return (int64_t)(int32_t)CELL_ESRCH;

    if (queue_id == 0 || queue_id > SYS_EVENT_QUEUE_MAX)
        return (int64_t)(int32_t)CELL_ESRCH;

    t->event_queue_id = (int32_t)queue_id;
    t->source         = source;
    t->data1          = data1;

    return CELL_OK;
}

/* ---------------------------------------------------------------------------
 * sys_timer_disconnect_event_queue
 *
 * r3 = timer_id
 * -----------------------------------------------------------------------*/
int64_t sys_timer_disconnect_event_queue(ppu_context* ctx)
{
    uint32_t timer_id = LV2_ARG_U32(ctx, 0);

    if (timer_id == 0 || timer_id > SYS_TIMER_MAX)
        return (int64_t)(int32_t)CELL_ESRCH;

    sys_timer_info* t = &g_sys_timers[timer_id - 1];
    if (!t->active)
        return (int64_t)(int32_t)CELL_ESRCH;

    t->event_queue_id = 0;
    return CELL_OK;
}

/* ---------------------------------------------------------------------------
 * sys_timer_start
 *
 * r3 = timer_id
 * r4 = base_time (absolute start time, 0 = now)
 * r5 = period_usec
 * -----------------------------------------------------------------------*/
int64_t sys_timer_start(ppu_context* ctx)
{
    uint32_t timer_id    = LV2_ARG_U32(ctx, 0);
    /* uint64_t base_time = LV2_ARG_U64(ctx, 1); -- ignored for now */
    uint64_t period      = LV2_ARG_U64(ctx, 2);

    if (timer_id == 0 || timer_id > SYS_TIMER_MAX)
        return (int64_t)(int32_t)CELL_ESRCH;

    sys_timer_info* t = &g_sys_timers[timer_id - 1];
    if (!t->active)
        return (int64_t)(int32_t)CELL_ESRCH;

    if (t->running)
        return (int64_t)(int32_t)CELL_EBUSY;

    if (period == 0)
        return (int64_t)(int32_t)CELL_EINVAL;

    t->period_usec = period;
    t->running     = 1;

#ifdef _WIN32
    t->stop_event    = CreateEventA(NULL, TRUE, FALSE, NULL);
    t->thread_handle = CreateThread(NULL, 0, timer_thread_proc, t, 0, NULL);
#else
    t->stop_flag = 0;
    pthread_create(&t->thread, NULL, timer_thread_proc, t);
#endif

    return CELL_OK;
}

/* ---------------------------------------------------------------------------
 * sys_timer_stop
 *
 * r3 = timer_id
 * -----------------------------------------------------------------------*/
int64_t sys_timer_stop(ppu_context* ctx)
{
    uint32_t timer_id = LV2_ARG_U32(ctx, 0);

    if (timer_id == 0 || timer_id > SYS_TIMER_MAX)
        return (int64_t)(int32_t)CELL_ESRCH;

    sys_timer_info* t = &g_sys_timers[timer_id - 1];
    if (!t->active)
        return (int64_t)(int32_t)CELL_ESRCH;

    if (!t->running)
        return CELL_OK;

    t->running = 0;

#ifdef _WIN32
    if (t->stop_event) SetEvent(t->stop_event);
    if (t->thread_handle) {
        WaitForSingleObject(t->thread_handle, 3000);
        CloseHandle(t->thread_handle);
        t->thread_handle = NULL;
    }
    if (t->stop_event) {
        CloseHandle(t->stop_event);
        t->stop_event = NULL;
    }
#else
    pthread_mutex_lock(&t->mtx);
    t->stop_flag = 1;
    pthread_cond_signal(&t->cv);
    pthread_mutex_unlock(&t->mtx);
    pthread_join(t->thread, NULL);
#endif

    return CELL_OK;
}

/* Save states (KOBJ, M4b; engine design 4.2, 6.2): the title creates no lv2
 * timer, so the section saves none and asserts the table empty -- a save
 * waits while one is live (its host thread would push events into a queue
 * being captured). Returns the live count, naming the first in why. Unlocked
 * read (ppu_sysprx.cpp calls it with every guest thread parked). */
int sys_timer_ss_live(char* why, size_t n)
{
    int live = 0, first = -1;
    for (int i = 0; i < SYS_TIMER_MAX; i++)
        if (g_sys_timers[i].active) { if (first < 0) first = i; live++; }
    if (live)
        snprintf(why, n, "%d sys_timer live (id %d%s): a save cannot hold one yet",
                 live, first + 1, g_sys_timers[first].running ? ", running" : "");
    return live;
}

/* Save states (M4c, KOBJ's teardown -- FIRST, before the event queues it
 * posts to lose their locks): a load leaves no lv2 timer live (an image
 * never holds one). A running timer's host thread is a service thread, not a
 * guest one: it is stopped and waited for as sys_timer_stop does, and the
 * table is empty, as sys_timer_init leaves it. Then WAIT_EVENTS: no watch
 * survives a load (design 6.2). None is published at a stop -- a waiter
 * parks at the start of its usleep, before it publishes -- but a slot keeps
 * its last watch, episode and wake tag, and its event may hold a late
 * poke's wake: all cleared, so a recreated thread of that tid starts its
 * slot afresh (the slot's host event and timer are kept). */
#ifdef _WIN32
static void wev_ss_reset(void)
{
    const LONG n = s_wev_nslots < WEV_MAX_SLOTS ? s_wev_nslots : WEV_MAX_SLOTS;
    for (LONG i = 0; i < n; i++) {
        wev_slot* sl = &s_wev_slot[i];
        if (sl->seq & 1) sl->seq++;                   /* (never odd at a stop: even = stable) */
        sl->site = NULL;
        sl->site_ix = 0;
        memset((void*)&sl->w, 0, sizeof sl->w);
        sl->lo = 0;
        sl->hi = 0;
        sl->woken = 0;
        sl->t_poke = 0;
        sl->ep_site = -1;
        sl->ep_start = 0;
        sl->ep_last = 0;
        if (sl->ev) ResetEvent(sl->ev);
        if (sl->timer) CancelWaitableTimer(sl->timer);
    }
    g_wev_any = 0;
    for (int k = 0; k < 3; k++) g_wev_mask[k] = 0;
}
#endif

void sys_timer_ss_teardown(void)
{
    for (int i = 0; i < SYS_TIMER_MAX; i++) {
        sys_timer_info* t = &g_sys_timers[i];
        if (!t->active) continue;
#ifdef _WIN32
        if (t->running) {
            t->running = 0;
            if (t->stop_event) SetEvent(t->stop_event);
            if (t->thread_handle) {
                WaitForSingleObject(t->thread_handle, 3000);
                CloseHandle(t->thread_handle);
            }
        }
        if (t->stop_event) CloseHandle(t->stop_event);
#else
        if (t->running) {
            t->running = 0;
            pthread_mutex_lock(&t->mtx);
            t->stop_flag = 1;
            pthread_cond_signal(&t->cv);
            pthread_mutex_unlock(&t->mtx);
            pthread_join(t->thread, NULL);
        }
        pthread_mutex_destroy(&t->mtx);
        pthread_cond_destroy(&t->cv);
#endif
    }
    memset(g_sys_timers, 0, sizeof(g_sys_timers));
#ifdef _WIN32
    wev_ss_reset();
#endif
}

/* ---------------------------------------------------------------------------
 * Registration
 *
 * NOTE: There are syscall number collisions in the existing table:
 *   SYS_TIMER_USLEEP (141) == SYS_EVENT_FLAG_WAIT (141)
 *   SYS_TIMER_SLEEP  (142) == SYS_EVENT_FLAG_TRYWAIT (142)
 *   SYS_TIME_GET_CURRENT_TIME (145) == SYS_EVENT_FLAG_CANCEL (145)
 * The event flag handlers are registered separately and will win.
 * Timer sleep/time functions should be called via wrapper functions
 * or fixed syscall numbers should be assigned.
 * For now, we register the timer-specific syscalls that don't collide.
 * -----------------------------------------------------------------------*/
/* Save states (M4c): a thread a load resumes from sys_timer_usleep or
 * sys_timer_sleep sleeps what was left of its sleep -- the payload's
 * deadline on the guest clock, which stood still from the snapshot to the
 * release -- through the same parkable slices, and returns CELL_OK. */
static void ss_resume_sleep_kind(ppu_context* ctx, uint32_t obj, const ss_wait_rec* rec, int kind)
{
    uint64_t left_us = obj;                           /* (no deadline: the whole sleep again) */
    if (rec && rec->deadline_ns) {
        const uint64_t now = ss_guest_ns();
        left_us = rec->deadline_ns > now ? (rec->deadline_ns - now) / 1000ull : 0;
    }
    if (left_us) {
        if (g_ss_armed) ss_ppu_sleep_us(ctx, left_us, kind);
#ifdef _WIN32
        else Sleep((DWORD)((left_us + 999) / 1000));
#endif
    }
    ctx->gpr[3] = CELL_OK;
}
static void ss_resume_usleep(ppu_context* ctx, uint32_t obj, const ss_wait_rec* rec)
{
    ss_resume_sleep_kind(ctx, obj, rec, SS_W_USLEEP);
}
static void ss_resume_sleep(ppu_context* ctx, uint32_t obj, const ss_wait_rec* rec)
{
    ss_resume_sleep_kind(ctx, obj, rec, SS_W_SLEEP);
}

void sys_timer_init(lv2_syscall_table* tbl)
{
    memset(g_sys_timers, 0, sizeof(g_sys_timers));

#ifdef _WIN32
    ensure_qpc_init();
    /* Save states: the wall clock's TIME anchor, once (before any save); the
     * one guest clock's controls and the sleeps' resumers (M4c). */
    { static int s_ss_anchored;
      if (!s_ss_anchored) { s_ss_anchored = 1; ss_time_anchor_add(&k_ss_anchor_wall); } }
    ss_time_set_clock_ops(&k_guest_clock_ops);
#endif
    ss_set_wait_resumer(SS_W_USLEEP, ss_resume_usleep);
    ss_set_wait_resumer(SS_W_SLEEP, ss_resume_sleep);

    lv2_syscall_register(tbl, SYS_TIMER_CREATE,                   sys_timer_create);
    lv2_syscall_register(tbl, SYS_TIMER_DESTROY,                  sys_timer_destroy);
    lv2_syscall_register(tbl, SYS_TIMER_START,                    sys_timer_start);
    lv2_syscall_register(tbl, SYS_TIMER_STOP,                     sys_timer_stop);
    lv2_syscall_register(tbl, SYS_TIMER_CONNECT_EVENT_QUEUE,      sys_timer_connect_event_queue);
    lv2_syscall_register(tbl, SYS_TIMER_DISCONNECT_EVENT_QUEUE,   sys_timer_disconnect_event_queue);

    /* These have conflicting numbers with event flag syscalls.
     * Register them here -- last registration wins. If events are
     * registered after timers, the event handlers will override.
     * The runtime should dispatch timer_usleep/sleep/get_current_time
     * via direct function calls instead. */
    lv2_syscall_register(tbl, SYS_TIME_GET_TIMEBASE_FREQUENCY, sys_time_get_timebase_frequency);
    lv2_syscall_register(tbl, SYS_TIME_GET_TIMEZONE,           sys_time_get_timezone);

    /* Register these but be aware of collisions */
    lv2_syscall_register(tbl, SYS_TIMER_USLEEP,            sys_timer_usleep);
    lv2_syscall_register(tbl, SYS_TIMER_SLEEP,             sys_timer_sleep);
    lv2_syscall_register(tbl, SYS_TIME_GET_CURRENT_TIME,   sys_time_get_current_time);
}
