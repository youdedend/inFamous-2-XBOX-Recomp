/*
 * ps3recomp - RSX reports (exact ZPASS counts into guest memory), RENDER_ENABLE,
 * zcull binding state and the texture-cache epoch. See rsx_report.h for the
 * hardware rules and their sources.
 *
 * Counter model. The hardware has one ZPASS counter: it counts samples that
 * pass while ZPASS_PIXEL_COUNT_ENABLE is on, CLEAR_REPORT_VALUE(1) zeroes it,
 * GET_REPORT(1) stores its current value. Here the draw stream is cut into
 * SEGMENTS at every clear, enable change and report; each recorded draw
 * carries the segment it counts into (rsx_report_draw_tag, 0 = off), the
 * backend measures each draw (D3D12 occlusion query) and adds its samples to
 * the segment (rsx_report_add_samples), and a report's value is the sum of
 * the segments after the last clear up to the report. Segments live in a
 * ring; one evicted while still inside the counter's range is folded into a
 * running sum, so the value stays exact however long the counter runs.
 *
 * Delivery. A GET_REPORT whose segments recorded no draw is written at once
 * (its value is known). Otherwise it waits (REPORT_SYNC=1) for the first point
 * where something could read it -- a draw sampling memory under it, a
 * RENDER_ENABLE test of it, a label / semaphore / reference write -- and is
 * then measured (one flush + GPU wait for every pending report together) and
 * written. REPORT_SYNC=0 measures and writes at GET_REPORT.
 */
#include "rsx_report.h"
#include "rsx_commands.h"   /* rsx_state, rsx_texture_state (rsx_report_begin) */
#include "../../runtime/savestate/ss_state.h"   /* field lists (GCM_'s "rsx_report" record) */
#include "../../runtime/platform/guest_clock.h"   /* the one guest clock (save states M4c) */

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#ifdef _WIN32
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <windows.h>
#else
#include <time.h>
#endif

/* Runtime services (ppu_loader.cpp, cellGcmSys.c); the unit test provides its own. */
extern uint32_t vm_read32(uint64_t a);
extern void     vm_write32(uint64_t a, uint32_t v);
extern uint32_t cellGcmResolveIO(uint32_t offset);            /* 0: IO page unmapped */
extern uint32_t cellGcmResolveLocated(int local, uint32_t offset);
extern uint32_t ppu_hle_inject_base;                          /* runtime/memory/vm.h */

/* The local report area (REPORT_LOCATION_LOCAL, 2048 records of 16 bytes) in
 * the HLE inject window, clear of the labels (+0x0000), control (+0x2000),
 * offset tables (+0x3000/+0x5000), sys_rsx (+0x30000..0x40000) and the codec
 * scratch (+0x40000..+0x5xxxx). */
#define RSX_REPORT_LOCAL_OFF 0x60000u

/* Same clock and formula as cellGcmSys.c get_timestamp_ns (cellGcmGetTimeStamp). */
static uint64_t report_now_ns(void)
{
#ifdef _WIN32
    /* the one guest clock (runtime/platform/guest_clock.h; save states M4c) */
    static LARGE_INTEGER f; static int have = 0;
    if (!have) { QueryPerformanceFrequency(&f); have = 1; }
    return (uint64_t)((double)ps3_guest_qpc() * 1000000000.0 / (double)f.QuadPart);
#else
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (uint64_t)ts.tv_sec * 1000000000ULL + (uint64_t)ts.tv_nsec;
#endif
}

typedef struct { uint32_t seg, draws; uint64_t samples; } SegEnt;
#define SEG_RING 4096u
typedef struct {
    uint32_t ea, dma, off, type;
    uint32_t lo, hi;          /* segments (lo..hi] of the counter, lo = clear point */
    uint64_t ts, folded;      /* timer; samples of evicted segments in range */
    int counted;              /* a draw was recorded in the range: needs the GPU */
    uint32_t seq;             /* GET number (PF6: plan rows name their report by it) */
} Pend;
#define PEND_MAX 64

/* PF6 REPORT_GPU: one planned texture unit of one SET_BEGIN_END(prim). Rows
 * are 16 bytes of the texture: kind 1 the latest report pending there at the
 * BEGIN (named by its GET number; final once delivered), kind 2 none pending
 * -- the four words memory held. Ids count from 1; a plan is live while its
 * slot still holds its id and id >= plan_oldest. */
typedef struct {
    uint32_t id, ea, fmt;
    uint8_t unit, h;
    struct { uint8_t kind, final_valid; uint32_t seq, lo, hi, final, raw[4]; uint64_t ts; } row[4];
} RPlan;
#define RPLAN_N 256u
enum { RFB_ROUTE, RFB_SHAPE, RFB_ROW, RFB_WINDOW, RFB_BACKEND, RFB_STOPPED, RFB_N };
static const char* const k_rfb[RFB_N] = { "route", "shape", "row", "window", "backend", "stopped" };
#define RVER_N 1024u

static struct {
    int init;
    int exact, sync, log, cond;
    rsx_report_backend be; int have_be;
    uint32_t dma; int dma_set;
    int zp_on;
    uint32_t seg, zp_base;
    uint64_t folded;
    SegEnt ring[SEG_RING];
    Pend pend[PEND_MAX]; int npend;
    uint32_t render_mode, render_off, render_dma;
    int draw_skip;            /* RENDER_ENABLE's condition is false (0 = draw: zero-init safe) */
    uint32_t tex_epoch;
    uint32_t zcull_stats, zcull_en, zcull_c0, zcull_c1, scull;
    rsx_zcull_binding zc[RSX_ZCULL_COUNT];
    int nlog;
    unsigned long long n_get, n_flush;
    int precise;              /* REPORT_PRECISE (default 1) */
    int owed_n;               /* the first owed_n pending reports: the old texture rule
                               * would have delivered them by now (a FIFO prefix) */
    uint32_t skip_mask;       /* units of the latest BEGIN the precise rule skipped */
    int stat; uint64_t stat_t;                  /* REPORT_STAT: last print (ns) */
    unsigned long long st_n[8]; const char* st_why[8];   /* deliveries by reason */
    unsigned long long st_skip, st_owed, st_unknown;
    uint32_t wr_ea[32]; int nwr;                /* record addresses written (rsx_report_written_overlap) */
    unsigned long long n_begin;                 /* SET_BEGIN_END(prim) count (RB_SEQ) */
    int rbseq, rb_open, rb_stops; unsigned long long rb_begin; uint64_t rb_t;   /* RB_SEQ: open blit */
    /* PF6 REPORT_GPU */
    int gpu, gpu_verify;
    int gpu_stop;                               /* a violation: no new plan (the live ones go on) */
    uint32_t seq;                               /* the last GET number (Pend.seq) */
    uint32_t plan_next, plan_oldest;            /* plan ids: live in [plan_oldest, plan_next) */
    uint32_t unit_plans, unit_plan_first;       /* the latest BEGIN's planned units, its first plan */
    RPlan plan[RPLAN_N];
    unsigned long long st_plans, st_pdraws, st_fb[RFB_N], st_e2d, st_viol;
    struct { uint32_t seq, v; } dv[RVER_N], gv[RVER_N];   /* VERIFY: values delivered / composed, by seq */
    unsigned long long st_vcmp, st_vbad;
} s;

static int env_int(const char* n, int def)
{
    const char* e = getenv(n);
    return (e && *e) ? atoi(e) : def;
}

static void report_init(void)
{
    if (s.init) return;
    s.init = 1;
    s.exact = env_int("REPORT_EXACT", 1);
    s.sync  = env_int("REPORT_SYNC", 1);
    s.log   = env_int("REPORT_LOG", 8);
    s.cond  = env_int("RENDER_COND", 1);
    s.precise = env_int("REPORT_PRECISE", 1);
    s.stat    = env_int("REPORT_STAT", 0);
    s.rbseq   = env_int("RB_SEQ", 0);
    s.gpu        = env_int("REPORT_GPU", 1) != 0;
    s.gpu_verify = s.gpu && env_int("REPORT_GPU_VERIFY", 0) > 0;
    s.plan_next = s.plan_oldest = 1;
    s.seg = 1; s.zp_base = 0;
    s.draw_skip = 0;
    s.render_mode = 1;
    if (s.exact)
        fprintf(stderr, "[REPORT] exact ZPASS reports into guest memory (REPORT_SYNC=%d, REPORT_LOG=%d;"
                        " REPORT_EXACT=0 = old host array)%c", s.sync, s.log, 10);
}

int rsx_report_exact_on(void) { report_init(); return s.exact; }
int rsx_report_gpu_on(void)    { if (!s.init) report_init(); return s.exact && s.gpu; }
int rsx_report_gpu_verify(void) { if (!s.init) report_init(); return s.exact && s.gpu && s.gpu_verify; }
int rsx_report_pending(void)  { return s.npend; }
uint32_t rsx_report_tex_epoch(void) { return s.tex_epoch; }
int rsx_report_draw_allowed(void) { return !s.draw_skip; }

void rsx_report_set_backend(const rsx_report_backend* be)
{
    report_init();
    if (be) { s.be = *be; s.have_be = 1; } else { memset(&s.be, 0, sizeof s.be); s.have_be = 0; }
}

void rsx_report_reset(void)
{
    rsx_report_backend be = s.be; int have = s.have_be;
    memset(&s, 0, sizeof s);
    report_init();
    s.be = be; s.have_be = have;
}

void rsx_report_encode(uint8_t out[16], uint64_t timer_ns, uint32_t value)
{
    for (int i = 0; i < 8; i++) out[i] = (uint8_t)(timer_ns >> (56 - 8 * i));
    out[8]  = (uint8_t)(value >> 24); out[9]  = (uint8_t)(value >> 16);
    out[10] = (uint8_t)(value >> 8);  out[11] = (uint8_t)value;
    out[12] = out[13] = out[14] = out[15] = 0;
}

uint32_t rsx_report_local_base(void) { return ppu_hle_inject_base + RSX_REPORT_LOCAL_OFF; }

uint32_t rsx_report_sink_ea(uint32_t dma, uint32_t off)
{
    switch (dma) {
    case RSX_DMA_REPORT_LOCAL:
        if (off + 16u <= RSX_REPORT_LOCAL_N * 16u) return rsx_report_local_base() + off;
        break;
    case RSX_DMA_REPORT_MAIN: {
        if (off >= 0x01000000u) break;
        const uint32_t ea = cellGcmResolveIO(RSX_REPORT_MAIN_IO + off);
        if (ea) return ea;
        break; }
    case RSX_DMA_HOST_BUFFER: {
        const uint32_t ea = cellGcmResolveIO(off);
        if (ea) return ea;
        break; }
    case RSX_DMA_FRAME_BUFFER:
        return cellGcmResolveLocated(1, off);
    default: break;
    }
    { static int n = 0; if (n++ < 8)
        fprintf(stderr, "[REPORT] offset 0x%X in context DMA 0x%08X has no guest address: not written%c",
                off, dma, 10); }
    return RSX_REPORT_NO_EA;
}

/* ---- segments ------------------------------------------------------------ */
static SegEnt* seg_slot(uint32_t seg)
{
    SegEnt* e = &s.ring[seg % SEG_RING];
    if (e->seg != seg) {
        /* evicting a segment still inside the counter's range: keep its samples */
        if (e->seg > s.zp_base && e->samples) {
            s.folded += e->samples;
            { static int n = 0; if (n++ < 2)
                fprintf(stderr, "[REPORT] counter range spans more than %u segments: older ones folded%c",
                        SEG_RING, 10); }
        }
        e->seg = seg; e->draws = 0; e->samples = 0;
    }
    return e;
}

static void seg_next(void)
{
    s.seg++;
    if (s.have_be && s.be.seg_break) s.be.seg_break(s.be.ud);
}

uint32_t rsx_report_draw_tag(void)
{
    if (!s.init) report_init();
    if (!s.exact || !s.zp_on) return 0;
    seg_slot(s.seg)->draws++;
    return s.seg;
}

void rsx_report_add_samples(uint32_t seg, uint64_t samples)
{
    if (!seg) return;
    SegEnt* e = &s.ring[seg % SEG_RING];
    if (e->seg == seg) { e->samples += samples; return; }
    if (seg > s.zp_base) s.folded += samples;     /* evicted, still counted */
}

/* Segments lo..hi still in the ring (an evicted one is in the folded sum). */
static uint64_t seg_sum(uint32_t lo, uint32_t hi)
{
    uint64_t t = 0;
    if (hi < lo) return 0;
    if (hi - lo >= SEG_RING) {               /* longer than the ring: every live entry */
        for (uint32_t i = 0; i < SEG_RING; i++)
            if (s.ring[i].seg >= lo && s.ring[i].seg <= hi) t += s.ring[i].samples;
        return t;
    }
    for (uint32_t g = lo; ; g++) {
        const SegEnt* e = &s.ring[g % SEG_RING];
        if (e->seg == g) t += e->samples;
        if (g == hi) break;
    }
    return t;
}

static int seg_counted(uint32_t lo, uint32_t hi)
{
    if (hi < lo) return 0;
    if (hi - lo >= SEG_RING) {
        for (uint32_t i = 0; i < SEG_RING; i++)
            if (s.ring[i].seg >= lo && s.ring[i].seg <= hi && s.ring[i].draws) return 1;
        return 0;
    }
    for (uint32_t g = lo; ; g++) {
        const SegEnt* e = &s.ring[g % SEG_RING];
        if (e->seg == g && e->draws) return 1;
        if (g == hi) break;
    }
    return 0;
}

/* ---- delivery ------------------------------------------------------------ */
static void write_record(const Pend* p, uint32_t value, const char* why)
{
    { int k = 0;                       /* remember where records go (32 places; more are not volatile) */
      while (k < s.nwr && s.wr_ea[k] != p->ea) k++;
      if (k == s.nwr && s.nwr < 32) s.wr_ea[s.nwr++] = p->ea; }
    uint8_t rec[16];
    rsx_report_encode(rec, p->ts, value);
    uint32_t was[4] = {0, 0, 0, 0};
    if (s.log > 0 && s.nlog < s.log)
        for (int i = 0; i < 4; i++) was[i] = vm_read32((uint64_t)p->ea + 4u * (uint32_t)i);
    for (int i = 0; i < 4; i++) {
        const uint32_t w = ((uint32_t)rec[4 * i] << 24) | ((uint32_t)rec[4 * i + 1] << 16) |
                           ((uint32_t)rec[4 * i + 2] << 8) | rec[4 * i + 3];
        vm_write32((uint64_t)p->ea + 4u * (uint32_t)i, w);
    }
    /* PF6 REPORT_GPU: a live plan's row of this report now holds its value (a
     * compose after this delivery uses it, not the pending entry). */
    if (p->seq && s.plan_next != s.plan_oldest)       /* any plan live (never with REPORT_GPU=0) */
        for (uint32_t id = s.plan_oldest; id != s.plan_next; id++) {
            RPlan* pl = &s.plan[id % RPLAN_N];
            if (pl->id != id) continue;
            for (int r = 0; r < pl->h; r++)
                if (pl->row[r].kind == 1 && pl->row[r].seq == p->seq) { pl->row[r].final = value; pl->row[r].final_valid = 1; }
        }
    if (s.gpu_verify && p->seq) {                /* REPORT_GPU_VERIFY: the delivered value against the GPU's */
        s.dv[p->seq % RVER_N].seq = p->seq; s.dv[p->seq % RVER_N].v = value;
        if (s.gv[p->seq % RVER_N].seq == p->seq) {
            s.st_vcmp++;
            if (s.gv[p->seq % RVER_N].v != value) {
                s.st_vbad++;
                static int n = 0; if (n++ < 16)
                    fprintf(stderr, "[RPTVER] MISMATCH delivered report #%u at 0x%08X: written %u, the GPU composed %u%c",
                            p->seq, p->ea, value, s.gv[p->seq % RVER_N].v, 10);
            }
        }
    }
    if (s.log > 0 && s.nlog < s.log) {
        s.nlog++;
        fprintf(stderr, "[REPORT] GET type %u dma 0x%08X off 0x%X (index %u) -> ea 0x%08X: memory held "
                        "{%08X%08X, %u, %u}, now value %u (segments %u..%u, %s)%c",
                p->type, p->dma, p->off, p->off / 16u, p->ea, was[0], was[1], was[2], was[3], value,
                p->lo, p->hi, why, 10);
    }
}

static void stat_note(const char* why)
{
    int i = 0;
    for (; i < 8 && s.st_why[i] && s.st_why[i] != why; i++) {}
    if (i == 8) i = 7;                     /* the rest share the last slot */
    if (!s.st_why[i]) s.st_why[i] = why;
    s.st_n[i]++;
    const uint64_t now = report_now_ns();
    if (!s.stat_t) s.stat_t = now;
    if (now - s.stat_t < 2000000000ull) return;
    const double secs = (double)(now - s.stat_t) / 1e9;
    fprintf(stderr, "[REPORT-STAT] %.1fs: deliveries/s", secs);
    for (int k = 0; k < 8 && s.st_why[k]; k++) {
        fprintf(stderr, " %s %.1f", s.st_why[k], (double)s.st_n[k] / secs);
        s.st_n[k] = 0;
    }
    fprintf(stderr, " | draws with a skipped unit/s %.1f, owed deliveries/s %.1f, draws the rule could not"
                    " judge/s %.1f, precise %d",
            (double)s.st_skip / secs, (double)s.st_owed / secs, (double)s.st_unknown / secs, s.precise);
    if (s.gpu) {                                 /* PF6 REPORT_GPU */
        fprintf(stderr, " | GPU: plans/s %.1f in draws/s %.1f, not planned/s", (double)s.st_plans / secs,
                (double)s.st_pdraws / secs);
        for (int k = 0; k < RFB_N; k++) { fprintf(stderr, " %s %.1f", k_rfb[k], (double)s.st_fb[k] / secs); s.st_fb[k] = 0; }
        fprintf(stderr, ", 2D-engine deliveries/s %.1f, violations %llu", (double)s.st_e2d / secs, s.st_viol);
        s.st_plans = s.st_pdraws = s.st_e2d = 0;
    }
    fprintf(stderr, "%c", 10);
    s.st_skip = s.st_owed = s.st_unknown = 0;
    s.stat_t = now;
}

/* Write the first k pending reports into guest memory, in FIFO order; the
 * rest stay pending. may_measure 0 (rsx_report_deliver_complete): their draws
 * are all collected already -- no measurement. */
static void deliver_n_ex(int k, const char* why, int may_measure)
{
    if (k > s.npend) k = s.npend;
    if (k <= 0) return;
    if (s.stat) stat_note(why);
    uint32_t need = 0;
    for (int i = 0; i < k; i++)
        if (s.pend[i].counted && s.pend[i].hi > need) need = s.pend[i].hi;
    int ok = 1;
    if (need && may_measure) {
        ok = (s.have_be && s.be.measure) ? s.be.measure(s.be.ud, need) : -1;
        s.n_flush++;
        if (ok == 0) {   /* the backend cannot measure right now: keep them */
            static int n = 0; if (n++ < 4)
                fprintf(stderr, "[REPORT] %d report(s) not measurable at %s: delivered later%c",
                        k, why, 10);
            return;
        }
    }
    for (int i = 0; i < k; i++) {
        const Pend* p = &s.pend[i];
        uint32_t v;
        if (p->type != RSX_REPORT_ZPASS) {
            v = 0;                       /* zcull statistics / unknown types: not modelled */
        } else if (p->counted && ok < 0) {
            static int n = 0; if (n++ < 2)
                fprintf(stderr, "[REPORT] this backend has no sample counter: ZPASS reports carry 0xFFFF%c", 10);
            v = 0xFFFFu;
        } else {
            const uint64_t t = p->folded + seg_sum(p->lo, p->hi);
            v = t > 0xFFFFFFFFull ? 0xFFFFFFFFu : (uint32_t)t;
        }
        write_record(p, v, why);
    }
    s.owed_n = s.owed_n > k ? s.owed_n - k : 0;
    if (k == s.npend) s.skip_mask = 0;   /* nothing pending: a skipped unit reads delivered bytes */
    s.npend -= k;
    if (s.npend) memmove(s.pend, s.pend + k, (size_t)s.npend * sizeof s.pend[0]);
}

static void deliver_n(int k, const char* why) { deliver_n_ex(k, why, 1); }
static void deliver_all(const char* why) { deliver_n(s.npend, why); }

int rsx_report_deliver_complete(uint32_t seg_limit, const char* why)
{
    int k = 0;
    while (k < s.npend && (!s.pend[k].counted || s.pend[k].hi < seg_limit)) k++;
    if (k) deliver_n_ex(k, why, 0);
    return k;
}

int rsx_report_pending_overlap(uint32_t ea, uint32_t len)
{
    for (int i = 0; i < s.npend; i++)
        if ((uint64_t)s.pend[i].ea + 16u > ea && s.pend[i].ea < (uint64_t)ea + len) return 1;
    return 0;
}

/* RB_SEQ=<n>: after each 2D-engine copy out of a rendered surface (the frame's
 * G-buffer readback), the first point the PPU or an SPU can observe progress at,
 * and how many draws and how long the walker went on in between -- whether a
 * readback could complete later than the copy without anything seeing it. */
void rsx_report_note_blit(const char* what)
{
    if (!s.init) report_init();
    if (s.rbseq <= 0) return;
    if (!s.rb_open) { s.rb_open = 1; s.rb_stops = 0; s.rb_begin = s.n_begin; s.rb_t = report_now_ns(); }
    fprintf(stderr, "[RB-SEQ] %s at draw %llu%c", what, s.n_begin, 10);
}
static void rb_seq_sync(const char* why)
{
    if (!s.rb_open) return;
    s.rb_open = 0;
    fprintf(stderr, "[RB-SEQ]   first observer after it: %s, %llu draws and %.0f us later (%d walker stops between)%c",
            why, s.n_begin - s.rb_begin, (double)(report_now_ns() - s.rb_t) / 1000.0, s.rb_stops, 10);
    if (--s.rbseq <= 0) s.rbseq = 0;
}

void rsx_report_sync(const char* why)
{
    if (s.rb_open) rb_seq_sync(why ? why : "sync");
    if (s.npend) deliver_all(why ? why : "sync");
}

static void get_report(uint32_t data)
{
    const uint32_t type = data >> 24, off = data & 0xFFFFFFu;
    if (!s.dma_set) {
        static int n = 0; if (n++ < 2)
            fprintf(stderr, "[REPORT] GET_REPORT before any SET_CONTEXT_DMA_REPORT: using the local report area%c", 10);
        s.dma = RSX_DMA_REPORT_LOCAL;
    }
    s.n_get++;
    const uint32_t ea = rsx_report_sink_ea(s.dma, off);
    if (ea == RSX_REPORT_NO_EA) { if (type == RSX_REPORT_ZPASS) seg_next(); return; }
    Pend p;
    memset(&p, 0, sizeof p);
    p.ea = ea; p.dma = s.dma; p.off = off; p.type = type; p.ts = report_now_ns();
    p.seq = ++s.seq; if (!p.seq) p.seq = ++s.seq;
    if (type == RSX_REPORT_ZPASS) {
        p.lo = s.zp_base + 1u; p.hi = s.seg; p.folded = s.folded;
        p.counted = seg_counted(p.lo, p.hi);
        /* A backend without a sample counter (not D3D12) never tags a draw, so
         * "nothing counted" would write a silent 0: give it 0xFFFF (the old
         * "visible" convention), logged in deliver_all. */
        if (!s.have_be || !s.be.measure) p.counted = 1;
        seg_next();                      /* later draws: a new segment, same counter */
    } else {
        /* 2..5 = ZCULL_STATS..STATS3: zcull is not modelled (it never changes
         * a ZPASS count: it only rejects tiles the depth test would fail). */
        static int n = 0; if (n++ < 4)
            fprintf(stderr, "[REPORT] GET_REPORT type %u (%s) is not modelled: value 0%c", type,
                    (type >= 2 && type <= 5) ? "zcull statistics" : "unknown type", 10);
    }
    /* Keep FIFO order: a full queue is delivered before this one is added. */
    if (s.npend == PEND_MAX) deliver_all("queue-full");
    s.pend[s.npend++] = p;
    if (!p.counted || !s.sync || !s.have_be || !s.be.measure)
        deliver_all(p.counted ? "at GET_REPORT" : "no draws counted");
}

void rsx_report_begin_draw(const uint32_t* tex_ea, const uint32_t* tex_len, int n)
{
    if (!s.init) report_init();
    if (s.npend && tex_ea) {
        for (int i = 0; i < s.npend && s.npend; i++) {
            const uint32_t a = s.pend[i].ea;
            for (int u = 0; u < n; u++)
                if (tex_len[u] && a + 16u > tex_ea[u] && a < tex_ea[u] + tex_len[u]) {
                    deliver_all("texture read");
                    break;
                }
        }
    }
    s.draw_skip = 0;
    if (!s.exact || !s.cond || s.render_mode == 1) return;
    if (s.render_mode == 2) {
        const uint32_t ea = rsx_report_sink_ea(s.render_dma, s.render_off);
        if (ea == RSX_REPORT_NO_EA) return;
        for (int i = 0; i < s.npend; i++)
            if (s.pend[i].ea == ea) { deliver_all("render-enable"); break; }
        const uint32_t v = vm_read32((uint64_t)ea + 8u);
        s.draw_skip = v == 0;
        { static int k = 0; if (k++ < 8)
            fprintf(stderr, "[RENDER_ENABLE] conditional on report off 0x%X (ea 0x%08X) = %u: %s%c",
                    s.render_off, ea, v, v ? "draw" : "skip", 10); }
        return;
    }
    { static int k = 0; if (k++ < 4)
        fprintf(stderr, "[RENDER_ENABLE] mode %u is not known: drawing%c", s.render_mode, 10); }
}

/* ---- copy-on-sample policy ------------------------------------------------
 * A draw that samples its own colour target must not read the live render
 * target (a D3D12 read/write hazard). Mode 2 (default) copies the target
 * before every such draw: the texels are what memory holds when the draw
 * starts, the same rule every other texture of this backend follows (an
 * offscreen target sampled while unbound reads its latest contents, whatever
 * the texture-cache epoch). Mode 1 is the texture-cache hypothesis: the RSX
 * texture cache (invalidated by INVALIDATE_TEXTURE_CACHE 0x1FD8) would keep
 * what the first such draw after the invalidate fetched, so one copy per
 * epoch (and per frame). No hardware test shows the cache keeping a whole
 * surface -- it is a few KB, a 1280x720 target is MB -- so by the
 * two-evidence rule (GROUND_TRUTH 1.2) it is opt-in. Mode 0 keeps the old
 * live view, for A/B only. */
int rsx_selfsample_mode(void)
{
    static int m = -1;
    if (m < 0) { m = env_int("RT_SELFSAMPLE", 2); if (m < 0 || m > 2) m = 2; }
    return m;
}

int rsx_selfsample_need_copy(int mode, int have_copy, uint32_t copy_epoch, uint32_t draw_epoch)
{
    if (mode <= 0) return 0;
    if (mode >= 2 || !have_copy) return 1;
    return copy_epoch != draw_epoch;
}

int rsx_selfsample_reuse_level(void)
{
    static int m = -1;
    if (m < 0) {
        m = env_int("RT_SELFSAMPLE_REUSE", 2);
        if (m < 0 || m > 2) {                   /* the kill switch: a value it does not know turns reuse off */
            fprintf(stderr, "[SELFSAMPLE] RT_SELFSAMPLE_REUSE=%s is not 0, 1 or 2: 0 (a copy for every unit)%c",
                    getenv("RT_SELFSAMPLE_REUSE"), 10);
            m = 0;
        }
    }
    return m;
}

void rsx_ss_copied(rsx_ss_copy* c, uint32_t loop, uint32_t wn)
{
    c->loop = loop; c->clean = 1; c->bar = 0; c->wbad = 0; c->wfirst = wn;
}

void rsx_ss_barrier(rsx_ss_copy* c, uint32_t loop)
{
    if (c->loop == loop) { c->clean = 0; c->bar = 1; }   /* written copies too: their writers' coverage misses it */
}

int rsx_ss_takes_writer(const rsx_ss_copy* c, uint32_t loop)
{
    return c->loop && c->loop == loop && !c->bar && !c->wbad;
}

void rsx_ss_written(rsx_ss_copy* c, int drawable)
{
    c->clean = 0;
    if (!drawable) c->wbad = 1;
}

void rsx_ss_covered(rsx_ss_copy* c, uint32_t wn)
{
    c->clean = 1; c->bar = 0; c->wfirst = wn;
}

int rsx_ss_decide(const rsx_ss_copy* c, uint32_t loop, int level, uint32_t writers, uint32_t maxw)
{
    if (level <= 0 || !c->loop || c->loop != loop) return RSX_SS_COPY;
    if (c->clean) return RSX_SS_REUSE;
    if (level < 2 || c->bar || c->wbad || !writers || writers > maxw) return RSX_SS_COPY;
    return RSX_SS_COVER;
}

uint32_t rsx_selfsample_writes(uint32_t bound, uint32_t cmask, int all)
{
    uint32_t w = 0;
    int gap = 0;
    for (int t = 0; t < 4; t++) {
        if (!((bound >> t) & 1u)) { if (t) gap = 1; continue; }
        if (all || gap || ((cmask >> (4 * t)) & 0xFu)) w |= 1u << t;
    }
    return w;
}

uint32_t rsx_report_tex_span(uint32_t format, uint32_t control0, uint32_t image_rect,
                             uint32_t control3)
{
    if (!(control0 & 0x80000000u)) return 0;               /* TEXTURE_CONTROL0 enable */
    const uint64_t w = image_rect >> 16, h = image_rect & 0xFFFFu;
    const uint64_t pitch = control3 & 0xFFFFFu, depth = control3 >> 20;
    uint64_t len = (pitch ? pitch : w * 16u) * (h ? h : 1u);
    if (format & 4u) len *= 6u;                             /* cube */
    if (depth > 1u) len *= depth;                           /* 3D */
    if (((format >> 16) & 0xFFFFu) > 1u) len *= 2u;          /* mipmaps: < 2x level 0 */
    return len > 0x4000000u ? 0x4000000u : (uint32_t)len;
}

/* ---- PF6 REPORT_GPU: plans ------------------------------------------------- */
/* -1 when units idx[0..nk) of this draw can all be planned, else the reason. */
static int plan_check(const struct rsx_state* st, const uint32_t* ea, const int* unit, const int* idx, int nk)
{
    if (!s.have_be || !s.be.plan_ok) return RFB_BACKEND;
    if (s.plan_next - s.plan_oldest + (uint32_t)nk > RPLAN_N / 2u) return RFB_WINDOW;
    for (int j = 0; j < nk; j++) {
        const rsx_texture_state* t = &st->textures[unit[idx[j]]];
        const uint32_t a = ea[idx[j]], fmt = (t->format >> 8) & 0xFFu;
        const uint32_t w = t->image_rect >> 16, h = t->image_rect & 0xFFFFu;
        /* Y16_X16, linear (pitch 16: one 16-byte record a row), 2D, one level, 4 x 1..4 */
        if ((fmt & 0x9Fu) != 0x95u || !(fmt & 0x20u) || (t->format & 4u) || ((t->format >> 4) & 0xFu) != 2u ||
            ((t->format >> 16) & 0xFFFFu) > 1u || w != 4u || h < 1u || h > 4u ||
            (t->control3 & 0xFFFFFu) != 16u || (t->control3 >> 20) > 1u || (a & 15u)) return RFB_SHAPE;
        /* each row: pending reports there are ZPASS ones exactly at it (or none) */
        for (uint32_t r = 0; r < h; r++)
            for (int i = 0; i < s.npend; i++) {
                const Pend* p = &s.pend[i];
                if (p->ea + 16u > a + 16u * r && p->ea < a + 16u * (r + 1u) &&
                    (p->ea != a + 16u * r || p->type != RSX_REPORT_ZPASS || !p->counted || !p->seq)) return RFB_ROW;
            }
        if (!s.be.plan_ok(s.be.ud, unit[idx[j]], a, fmt, w, h)) return RFB_BACKEND;
    }
    return -1;
}

static void plan_make(const struct rsx_state* st, int u, uint32_t a)
{
    const rsx_texture_state* t = &st->textures[u];
    RPlan* pl = &s.plan[s.plan_next % RPLAN_N];
    memset(pl, 0, sizeof *pl);
    pl->id = s.plan_next++;
    if (!s.plan_next) s.plan_next = s.plan_oldest = 1;     /* (2^32 plans: start over) */
    pl->ea = a; pl->fmt = (t->format >> 8) & 0xFFu; pl->unit = (uint8_t)u; pl->h = (uint8_t)(t->image_rect & 0xFFFFu);
    for (int r = 0; r < pl->h; r++) {
        const uint32_t ra = a + 16u * (uint32_t)r;
        int i = s.npend - 1;
        while (i >= 0 && s.pend[i].ea != ra) i--;            /* the latest report there: memory at this draw */
        if (i >= 0) {
            pl->row[r].kind = 1; pl->row[r].seq = s.pend[i].seq; pl->row[r].ts = s.pend[i].ts;
            pl->row[r].lo = s.pend[i].lo; pl->row[r].hi = s.pend[i].hi;
        } else {
            pl->row[r].kind = 2;                             /* none pending: the bytes memory holds now */
            for (int k = 0; k < 4; k++) pl->row[r].raw[k] = vm_read32((uint64_t)ra + 4u * (uint32_t)k);
        }
    }
}

/* The draw's live units over pending reports, ea/len/unit[0..n): plan them all
 * (the delivery below then skips them) or none (it delivers as before).
 * Returns the units left for the delivery check. */
static int plan_units(const struct rsx_state* st, uint32_t* ea, uint32_t* len, int* unit, int n, int route)
{
    int idx[RSX_MAX_TEXTURES], nk = 0;
    for (int k = 0; k < n; k++)
        for (int i = 0; i < s.npend; i++)
            if (s.pend[i].ea + 16u > ea[k] && s.pend[i].ea < ea[k] + len[k]) { idx[nk++] = k; break; }
    if (!nk) return n;
    const int why = s.gpu_stop ? RFB_STOPPED : route ? plan_check(st, ea, unit, idx, nk) : RFB_ROUTE;
    if (why >= 0) { s.st_fb[why]++; return n; }
    s.unit_plan_first = s.plan_next;
    for (int j = 0; j < nk; j++) {
        plan_make(st, unit[idx[j]], ea[idx[j]]);
        s.unit_plans |= 1u << unit[idx[j]];
    }
    s.st_plans += (unsigned long long)nk; s.st_pdraws++;
    /* the old rule delivered every pending report here: they are owed to the
     * next walker stop / flip / user command / 2D-engine operation (labels,
     * semaphores, references and RENDER_ENABLE deliver everything anyway) */
    if (s.owed_n < s.npend) s.owed_n = s.npend;
    int m = 0;
    for (int k = 0, j = 0; k < n; k++) {
        if (j < nk && idx[j] == k) { j++; continue; }
        ea[m] = ea[k]; len[m] = len[k]; unit[m] = unit[k]; m++;
    }
    return m;
}

uint32_t rsx_report_unit_plans(uint32_t* first)
{
    if (first) *first = s.unit_plan_first;
    return s.unit_plans;
}

static RPlan* plan_live(uint32_t id)
{
    if (!id || id - s.plan_oldest >= s.plan_next - s.plan_oldest) return NULL;
    RPlan* pl = &s.plan[id % RPLAN_N];
    return pl->id == id ? pl : NULL;
}

int rsx_report_plan_info(uint32_t id, uint32_t* ea, uint32_t* fmt)
{
    const RPlan* pl = plan_live(id);
    if (!pl) return 0;
    if (ea) *ea = pl->ea;
    if (fmt) *fmt = pl->fmt;
    return pl->h;
}

int rsx_report_plan_rows(uint32_t id, rsx_rplan_row* rows, uint32_t* ea, uint32_t* fmt)
{
    const RPlan* pl = plan_live(id);
    if (!pl) return 0;
    for (int r = 0; r < pl->h; r++) {
        rsx_rplan_row* o = &rows[r];
        memset(o, 0, sizeof *o);
        if (pl->row[r].kind == 2) {
            o->mode = 2;
            memcpy(o->w, pl->row[r].raw, sizeof o->w);
            continue;
        }
        o->seq = pl->row[r].seq;
        o->w[0] = (uint32_t)(pl->row[r].ts >> 32); o->w[1] = (uint32_t)pl->row[r].ts; o->w[3] = 0;
        if (pl->row[r].final_valid) { o->mode = 1; o->w[2] = pl->row[r].final; continue; }
        int i = 0;
        while (i < s.npend && s.pend[i].seq != pl->row[r].seq) i++;
        if (i == s.npend) {                      /* delivered without its value reaching the plan: a bug */
            rsx_report_plan_violation("a planned report left the queue without its value");
            return 0;
        }
        o->mode = 0; o->lo = s.pend[i].lo; o->hi = s.pend[i].hi;
        o->base = s.pend[i].folded + seg_sum(s.pend[i].lo, s.pend[i].hi);
    }
    if (ea) *ea = pl->ea;
    if (fmt) *fmt = pl->fmt;
    return pl->h;
}

void rsx_report_plans_replayed(void)
{
    s.plan_oldest = s.unit_plans ? s.unit_plan_first : s.plan_next;
}

void rsx_report_plan_violation(const char* what)
{
    s.st_viol++;
    { static int n = 0; if (n++ < 8)
        fprintf(stderr, "[REPORT-GPU] BUG: %s -- no new plan for the rest of the run%c", what, 10); }
    s.gpu_stop = 1;
}

void rsx_report_engine2d(const char* why)
{
    if (!s.gpu || !s.owed_n) return;
    if (!s.npend) { s.owed_n = 0; return; }
    s.st_e2d++;
    deliver_n(s.owed_n, why);
}

int rsx_report_seq_value(uint32_t seq, uint32_t* v)
{
    for (int i = 0; i < s.npend; i++)
        if (s.pend[i].seq == seq) {
            const uint64_t t = s.pend[i].folded + seg_sum(s.pend[i].lo, s.pend[i].hi);
            *v = t > 0xFFFFFFFFull ? 0xFFFFFFFFu : (uint32_t)t;
            return 1;
        }
    if (seq && s.dv[seq % RVER_N].seq == seq) { *v = s.dv[seq % RVER_N].v; return 2; }
    return 0;
}

void rsx_report_verify_gpu_value(uint32_t seq, uint32_t v)
{
    if (!seq) return;
    s.gv[seq % RVER_N].seq = seq; s.gv[seq % RVER_N].v = v;
    if (s.dv[seq % RVER_N].seq == seq) {         /* delivered already: compare now */
        s.st_vcmp++;
        if (s.dv[seq % RVER_N].v != v) {
            s.st_vbad++;
            static int n = 0; if (n++ < 16)
                fprintf(stderr, "[RPTVER] MISMATCH report #%u: delivered %u, the GPU composed %u%c",
                        seq, s.dv[seq % RVER_N].v, v, 10);
        }
    }
}

/* REPORT_GPU_VERIFY counters for the backend's [RPTVER] line. */
void rsx_report_verify_counts(unsigned long long* cmp, unsigned long long* bad)
{
    *cmp = s.st_vcmp; *bad = s.st_vbad;
}

void rsx_report_begin(const struct rsx_state* st)
{
    if (!s.init) report_init();
    s.skip_mask = 0;
    s.n_begin++;
    s.unit_plans = 0;                    /* PF6: this BEGIN's plans (none yet) */
    if (!s.npend || !st) { rsx_report_begin_draw(NULL, NULL, 0); return; }
    /* REPORT_PRECISE: only the units this draw's program can fetch read memory
     * (the backend knows the program's texture mask); unknown = every unit.
     * route: the backend vouched for the draw's path (REPORT_GPU plans need it). */
    uint32_t live = 0xFFFFFFFFu;
    int route = 0;
    if (s.precise && s.have_be && s.be.draw_reads) {
        uint32_t m = 0;
        if (s.be.draw_reads(s.be.ud, st, &m)) { live = m; route = 1; }
        else s.st_unknown++;
    }
    /* REPORT_TEXREAD_DEFER=1, an A/B probe with WRONG values: no texture
     * read delivers; every report a texture covers is owed to the next walker
     * stop, flip, user command or label -- the delivery timeline a GPU-side
     * delivery of the record texels would have. Nothing is checked. */
    static int defer = -1;
    if (defer < 0) defer = env_int("REPORT_TEXREAD_DEFER", 0);
    if (defer) live = 0;
    uint32_t ea[RSX_MAX_TEXTURES], len[RSX_MAX_TEXTURES];
    int n = 0, unit[RSX_MAX_TEXTURES];
    for (int u = 0; u < RSX_MAX_TEXTURES; u++) {
        const rsx_texture_state* t = &st->textures[u];
        const uint32_t l = rsx_report_tex_span(t->format, t->control0, t->image_rect, t->control3);
        if (!l) continue;
        const uint32_t loc = t->format & 3u;
        uint32_t a = loc == 2u ? cellGcmResolveIO(t->offset) : cellGcmResolveLocated(1, t->offset);
        if (!a || a == 0xFFFFFFFFu) continue;
        if (!(live & (1u << u))) {      /* bound but not fetched: did the old rule deliver here? */
            for (int i = 0; i < s.npend; i++)
                if (s.pend[i].ea + 16u > a && s.pend[i].ea < a + l) { s.skip_mask |= 1u << u; break; }
            continue;
        }
        ea[n] = a; len[n] = l; unit[n] = u; n++;
    }
    /* The old rule delivered here; unless a fetched unit delivers below, the
     * reports pending now (exactly what the old rule wrote here; later GETs
     * stay pending as before) are owed to the next walker stop or flip
     * (rsx_report_idle). */
    if (s.skip_mask) { if (s.owed_n < s.npend) s.owed_n = s.npend; s.st_skip++; }
    if (defer) s.skip_mask = 0;          /* the probe reads before delivery on purpose */
    /* PF6 REPORT_GPU: the units left read pending reports -- planned, their
     * texels are composed on the GPU and nothing is delivered here. */
    if (s.gpu && s.exact && !defer && n) n = plan_units(st, ea, len, unit, n, route);
    /* REPORT_WHY=<n>: the first n "texture read" deliveries, with the report and the texture
     * whose upper-bound span covers it -- to tell a real read of a report from a span that
     * only reaches it. */
    { static int why = -1; if (why < 0) why = env_int("REPORT_WHY", 0);
      if (why > 0)
        for (int i = 0; i < s.npend; i++)
            for (int k = 0; k < n; k++)
                if (s.pend[i].ea + 16u > ea[k] && s.pend[i].ea < ea[k] + len[k]) {
                    const rsx_texture_state* t = &st->textures[unit[k]];
                    why--;
                    fprintf(stderr, "[REPORT-WHY] report ea 0x%08X (dma 0x%08X off 0x%X, %d pending) inside unit %d: "
                                    "ea 0x%08X span 0x%X (at +0x%X) fmt 0x%08X rect %ux%u pitch %u depth %u ctl0 0x%08X%c",
                            s.pend[i].ea, s.pend[i].dma, s.pend[i].off, s.npend, unit[k], ea[k], len[k],
                            s.pend[i].ea - ea[k], t->format, t->image_rect >> 16, t->image_rect & 0xFFFFu,
                            t->control3 & 0xFFFFFu, t->control3 >> 20, t->control0, 10);
                    i = s.npend; break;
                } }
    rsx_report_begin_draw(ea, len, n);
}

void rsx_report_idle(const char* why)
{
    if (s.rb_open && why) {
        if (strcmp(why, "walker stop")) rb_seq_sync(why);   /* flips, user commands */
        else s.rb_stops++;
    }
    if (!s.owed_n) return;
    if (!s.npend) { s.owed_n = 0; return; }
    s.st_owed++;
    deliver_n(s.owed_n, why);
}

uint32_t rsx_report_skip_mask(void) { return s.skip_mask; }

int rsx_report_written_overlap(uint32_t ea, uint32_t len)
{
    for (int k = 0; k < s.nwr; k++)
        if ((uint64_t)s.wr_ea[k] + 16u > ea && s.wr_ea[k] < (uint64_t)ea + len) return 1;
    return 0;
}

void rsx_report_precise_violation(const char* what)
{
    static int n = 0;
    if (n++ < 8)
        fprintf(stderr, "[REPORT] REPORT_PRECISE check: %s -- the precise texture rule is off for the "
                        "rest of the run%c", what, 10);
    s.precise = 0;
}

/* ---- methods ------------------------------------------------------------- */
int rsx_report_method(uint32_t method, uint32_t data)
{
    if (!s.init) report_init();
    switch (method) {
    case RSX_M_INVALIDATE_TEXTURE_CACHE:
        s.tex_epoch++;
        return 1;
    case RSX_M_ZCULL_STATS_ENABLE: s.zcull_stats = data; return 1;
    case RSX_M_ZCULL_EN:           s.zcull_en = data;   goto zlog;
    case RSX_M_ZCULL_CONTROL0:     s.zcull_c0 = data;   goto zlog;
    case RSX_M_ZCULL_CONTROL1:     s.zcull_c1 = data;   goto zlog;
    case RSX_M_SCULL_CONTROL:      s.scull = data;      goto zlog;
    case RSX_M_INVALIDATE_ZCULL:
    case RSX_M_CLEAR_ZCULL_SURFACE:
    zlog:
        { static int n = 0; if (n++ < 6)
            fprintf(stderr, "[ZCULL] method 0x%04X = 0x%08X (state only: zcull never changes a"
                            " picture or a ZPASS count)%c", method, data, 10); }
        return 1;
    default: break;
    }
    if (!s.exact) return 0;
    switch (method) {
    case RSX_M_SET_CONTEXT_DMA_REPORT:
        if (!s.dma_set || s.dma != data) {
            static int n = 0; if (n++ < 4)
                fprintf(stderr, "[REPORT] SET_CONTEXT_DMA_REPORT 0x%08X (%s)%c", data,
                        data == RSX_DMA_REPORT_LOCAL ? "local report area" :
                        data == RSX_DMA_REPORT_MAIN ? "main: IO 0x0E000000 + offset" :
                        data == RSX_DMA_HOST_BUFFER ? "main memory: IO offset" :
                        data == RSX_DMA_FRAME_BUFFER ? "local memory offset" : "unknown handle", 10);
        }
        s.dma = data; s.dma_set = 1;
        return 1;
    case RSX_M_CLEAR_REPORT_VALUE:
        if (data == RSX_REPORT_ZPASS) {
            s.zp_base = s.seg;           /* segments <= base no longer count */
            s.folded = 0;
            seg_next();
        } else { static int n = 0; if (n++ < 4)
            fprintf(stderr, "[REPORT] CLEAR_REPORT_VALUE type %u (zcull statistics: not modelled)%c", data, 10); }
        return 1;
    case RSX_M_ZPASS_PIXEL_COUNT_ENABLE: {
        const int on = data != 0;
        if (on != s.zp_on) { s.zp_on = on; seg_next(); }
        return 1; }
    case RSX_M_GET_REPORT:
        get_report(data);
        return 1;
    case RSX_M_RENDER_ENABLE:
        s.render_mode = data >> 24; s.render_off = data & 0xFFFFFFu; s.render_dma = s.dma;
        { static int n = 0; if (n++ < 8)
            fprintf(stderr, "[RENDER_ENABLE] 0x%08X (%s)%c", data,
                    s.render_mode == 1 ? "always" : s.render_mode == 2 ? "while the report is non-zero" : "unknown mode", 10); }
        return 1;
    default: break;
    }
    return 0;
}

/* ---- zcull --------------------------------------------------------------- */
uint32_t rsx_zcull_bind(uint32_t index, const rsx_zcull_binding* b)
{
    if (index >= RSX_ZCULL_COUNT || !b) return 0;
    uint32_t bad = 0;
    if (b->offset & 0xFFFu)      bad |= 1u;      /* GCM_ZCULL_ALIGN_OFFSET 4096 (T2 PSL1GHT) */
    if (b->width & 63u)          bad |= 2u;      /* GCM_ZCULL_ALIGN_WIDTH 64 */
    if (b->height & 63u)         bad |= 4u;      /* GCM_ZCULL_ALIGN_HEIGHT 64 */
    if (b->cull_start & 0xFFFu)  bad |= 8u;      /* GCM_ZCULL_ALIGN_CULLSTART 4096 */
    if (b->z_format != 1u && b->z_format != 2u) bad |= 16u;   /* GCM_ZCULL_Z16 / Z24S8 */
    if (b->dir > 1u)             bad |= 32u;     /* GCM_ZCULL_LESS / GREATER */
    if (b->format > 1u)          bad |= 64u;     /* GCM_ZCULL_MSB / LONES */
    if (b->sfunc > 7u)           bad |= 128u;    /* GCM_SCULL_SFUNC_NEVER..ALWAYS */
    s.zc[index] = *b;
    s.zc[index].bound = 1;
    return bad;
}

void rsx_zcull_unbind(uint32_t index)
{
    if (index < RSX_ZCULL_COUNT) s.zc[index].bound = 0;
}

const rsx_zcull_binding* rsx_zcull_get(uint32_t index)
{
    return index < RSX_ZCULL_COUNT ? &s.zc[index] : NULL;
}

/* ---- save states: the GCM_ section's "rsx_report" record ------------------
 * The RSX register state this file holds (cellGcmSys.c's GCM_ writes it; its
 * check refuses while a report is still pending): the report context DMA,
 * ZPASS enable, RENDER_ENABLE, the zcull registers and bindings, the texture-
 * cache epoch, the precise rule's owed / skipped state and the record
 * addresses written so far. The ZPASS counter is saved as its value -- the
 * samples since the last CLEAR_REPORT_VALUE, folded ones included -- and
 * whether a draw counted into it: a load (M4c) gives it back as one segment
 * (the one just above a fresh base, below), the same value any later
 * GET_REPORT reads. Left out: the backend hooks (host pointers), the segment
 * ring and the pending queue (rebuilt / empty), the switches read at init and
 * the statistics. precise is this session's switch (a violation turns it off
 * for the run): captured for the dump, never written back, and not compared
 * by the load's fidelity check. The scratch below is filled with every thread
 * parked (no lock, no allocation); a load reads the image into it too
 * (rsx_report_ss_scratch), on the same thread. */
typedef struct rsx_report_ss {
    uint32_t dma; int32_t dma_set, zp_on;
    uint32_t render_mode, render_off, render_dma; int32_t draw_skip;
    uint32_t tex_epoch;
    uint32_t zcull_stats, zcull_en, zcull_c0, zcull_c1, scull;
    rsx_zcull_binding zc[RSX_ZCULL_COUNT];
    uint64_t zp_value; int32_t zp_counted;
    int32_t  owed_n; uint32_t skip_mask;
    uint32_t wr_ea[32]; int32_t nwr;
    int32_t  precise;                 /* this session's: a violation turns it off (no-restore) */
    int32_t  npend;                   /* 0: check() refuses otherwise (no-restore) */
} rsx_report_ss;
static const ss_field k_ss_report_fields[] = {
    SS_MEMBER(rsx_report_ss, dma), SS_MEMBER(rsx_report_ss, dma_set), SS_MEMBER(rsx_report_ss, zp_on),
    SS_MEMBER(rsx_report_ss, render_mode), SS_MEMBER(rsx_report_ss, render_off),
    SS_MEMBER(rsx_report_ss, render_dma), SS_MEMBER(rsx_report_ss, draw_skip),
    SS_MEMBER(rsx_report_ss, tex_epoch),
    SS_MEMBER(rsx_report_ss, zcull_stats), SS_MEMBER(rsx_report_ss, zcull_en),
    SS_MEMBER(rsx_report_ss, zcull_c0), SS_MEMBER(rsx_report_ss, zcull_c1), SS_MEMBER(rsx_report_ss, scull),
    SS_MEMBER(rsx_report_ss, zc),
    SS_MEMBER(rsx_report_ss, zp_value), SS_MEMBER(rsx_report_ss, zp_counted),
    SS_MEMBER(rsx_report_ss, owed_n), SS_MEMBER(rsx_report_ss, skip_mask),
    SS_MEMBER(rsx_report_ss, wr_ea), SS_MEMBER(rsx_report_ss, nwr),
    SS_MEMBER_F(rsx_report_ss, precise, SS_FF_NO_RESTORE | SS_FF_HOST),
    SS_MEMBER_F(rsx_report_ss, npend, SS_FF_NO_RESTORE),
};
const ss_list g_ss_list_gcm_report = SS_LIST("rsx_report", k_ss_report_fields);
static rsx_report_ss s_ss_rec;

/* GCM_'s check: the GPU flush before a capture delivers every pending report
 * (rsx_d3d12_backend_ss_quiesce); one left means the backend could not
 * measure it, and its value is not known yet. */
int rsx_report_ss_check(char* why, size_t n)
{
    if (!s.npend) return 0;
    if (why && n)
        snprintf(why, n, "%d RSX report(s) not delivered yet (the first at 0x%08X)", s.npend, s.pend[0].ea);
    return 1;
}

/* The record GCM_ writes with g_ss_list_gcm_report. */
const void* rsx_report_ss_record(void)
{
    rsx_report_ss* r = &s_ss_rec;
    memset(r, 0, sizeof *r);
    r->dma = s.dma; r->dma_set = s.dma_set; r->zp_on = s.zp_on;
    r->render_mode = s.render_mode; r->render_off = s.render_off; r->render_dma = s.render_dma;
    r->draw_skip = s.draw_skip; r->tex_epoch = s.tex_epoch;
    r->zcull_stats = s.zcull_stats; r->zcull_en = s.zcull_en;
    r->zcull_c0 = s.zcull_c0; r->zcull_c1 = s.zcull_c1; r->scull = s.scull;
    memcpy(r->zc, s.zc, sizeof r->zc);
    if (s.seg > s.zp_base) {
        r->zp_value = s.folded + seg_sum(s.zp_base + 1u, s.seg);
        r->zp_counted = seg_counted(s.zp_base + 1u, s.seg);
    } else {
        r->zp_value = s.folded;
    }
    r->owed_n = s.owed_n; r->skip_mask = s.skip_mask;
    memcpy(r->wr_ea, s.wr_ea, sizeof r->wr_ea); r->nwr = s.nwr;
    r->precise = s.precise; r->npend = s.npend;
    return r;
}

/* ---- save states: the load (M4c) ------------------------------------------
 * cellSysmodule.c's GCM_ teardown / restore call these on the frame-clock
 * thread -- the walker's own -- with every guest thread discarded and the
 * GPU idle; nothing here calls the save-state engine (the glue reads the
 * image), so test_rsx_report.c still builds this file alone.
 *
 * The counter restarts ABOVE every segment the old state used: the base
 * moves to the current segment and the counter is the one segment after it.
 * A draw of the old state whose samples still arrive (the renderer reset
 * runs between teardown and restore and may finish a batch) then names a
 * segment at or under the base, which rsx_report_add_samples ignores, where
 * restarting at segment 1 would let it land in a live segment of the new
 * numbering. A wrap of the 32-bit count (never, in practice) starts over. */
static void seg_restart(void)
{
    if (s.seg >= 0xFFFFFF00u) s.seg = 0;
    s.zp_base = s.seg;
    s.seg = s.zp_base + 1u;
    s.folded = 0;
    memset(s.ring, 0, sizeof s.ring);
}

/* Teardown, the old state's guest memory still in place: nothing pending or
 * owed (a report the discarded world queued is never delivered: guest memory
 * is replaced anyway), the counter emptied, an open RB_SEQ observation
 * dropped. The registers, bindings and switches stay -- a valid state, which
 * the restore then overwrites. */
void rsx_report_ss_teardown(void)
{
    if (!s.init) report_init();
    s.npend = 0;
    s.owed_n = 0;
    s.skip_mask = 0;
    s.rb_open = 0;
    s.unit_plans = 0;                    /* PF6: no plan outlives the world it was made in */
    s.plan_oldest = s.plan_next;
    seg_restart();
}

/* The record a load reads the image into (ss_read_fields_at with
 * g_ss_list_gcm_report): the capture scratch, zeroed -- the capture uses it
 * only inside a stop, on this same thread. Fields the list marks
 * SS_FF_NO_RESTORE (precise, npend) stay 0. */
void* rsx_report_ss_scratch(void)
{
    memset(&s_ss_rec, 0, sizeof s_ss_rec);
    return &s_ss_rec;
}

/* The image's record, before anything uses it: every flag 0 or 1, every
 * count inside its array. 0, or 1 with the field and its value in why. Reads
 * rec only (GCM_'s check_image calls it with the world running). */
int rsx_report_ss_validate(const void* rec, char* why, size_t n)
{
    const rsx_report_ss* r = (const rsx_report_ss*)rec;
    const char* bad = NULL;
    long long v = 0, hi = 1;
#define RR_BAD(cond, name, val, max) \
    do { if (!bad && (cond)) { bad = (name); v = (long long)(val); hi = (max); } } while (0)
    RR_BAD((uint32_t)r->dma_set > 1u, "dma_set", r->dma_set, 1);
    RR_BAD((uint32_t)r->zp_on > 1u, "zp_on", r->zp_on, 1);
    RR_BAD((uint32_t)r->draw_skip > 1u, "draw_skip", r->draw_skip, 1);
    RR_BAD((uint32_t)r->zp_counted > 1u, "zp_counted", r->zp_counted, 1);
    for (uint32_t i = 0; i < RSX_ZCULL_COUNT; i++)
        RR_BAD((unsigned)r->zc[i].bound > 1u, "zc[].bound", r->zc[i].bound, 1);
    RR_BAD(r->owed_n < 0 || r->owed_n > PEND_MAX, "owed_n", r->owed_n, PEND_MAX);
    RR_BAD(r->nwr < 0 || r->nwr > 32, "nwr", r->nwr, 32);
#undef RR_BAD
    if (!bad) return 0;
    if (why && n) snprintf(why, n, "rsx_report.%s: %lld (0..%lld)", bad, v, hi);
    return 1;
}

/* Restore: the registers, the zcull bindings (what rsx_zcull_bind records;
 * zcull has no host object to rebuild), the texture-cache epoch, the owed /
 * skipped state and the record addresses as they were; the pending queue
 * empty (a strict save had none); the ZPASS counter as ONE segment just
 * above a fresh base (seg_restart), holding the saved value and whether a
 * draw counted into it -- so the next GET_REPORT reads the saved value plus
 * whatever is drawn from here, and a capture right after reads the record
 * back unchanged. 0, or 1 with why (rsx_report_ss_validate; nothing written). */
int rsx_report_ss_restore(const void* rec, char* why, size_t n)
{
    if (rsx_report_ss_validate(rec, why, n)) return 1;
    const rsx_report_ss* r = (const rsx_report_ss*)rec;
    if (!s.init) report_init();
    s.dma = r->dma; s.dma_set = r->dma_set; s.zp_on = r->zp_on;
    s.render_mode = r->render_mode; s.render_off = r->render_off; s.render_dma = r->render_dma;
    s.draw_skip = r->draw_skip; s.tex_epoch = r->tex_epoch;
    s.zcull_stats = r->zcull_stats; s.zcull_en = r->zcull_en;
    s.zcull_c0 = r->zcull_c0; s.zcull_c1 = r->zcull_c1; s.scull = r->scull;
    memcpy(s.zc, r->zc, sizeof s.zc);
    s.owed_n = r->owed_n; s.skip_mask = r->skip_mask;
    memcpy(s.wr_ea, r->wr_ea, sizeof s.wr_ea); s.nwr = r->nwr;
    s.npend = 0;
    s.rb_open = 0;
    s.unit_plans = 0;                    /* PF6: no plan outlives the world it was made in */
    s.plan_oldest = s.plan_next;
    seg_restart();
    SegEnt* e = &s.ring[s.seg % SEG_RING];
    e->seg = s.seg;
    e->draws = (uint32_t)r->zp_counted;
    e->samples = r->zp_value;
    return 0;
}
