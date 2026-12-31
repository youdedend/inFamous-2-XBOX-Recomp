/*
 * ps3recomp - RSX reports, RENDER_ENABLE, zcull binding and the copy-on-sample
 * policy (libs/video/rsx_report.c), without a GPU.
 *
 * Encodes the hardware rules (rsx_report.h; T2 PSL1GHT libgcm inline
 * commands, T4 Mesa nouveau nv30_query.c) and replays inFamous 2's own method
 * stream (T3: SET_CONTEXT_DMA_REPORT 0xFEED0001 at 0x4EF5DC/0x1326B0;
 * func_00131A80: CLEAR_REPORT_VALUE(1), ZPASS enable, a box, GET_REPORT
 * (1 << 24 | 0x14080), ZPASS disable; then the same box with the depth test
 * off into 0x14090; func_000E43AC binds the two records as a 4x2 Y16_X16
 * texture). Guest memory, the IO map and the backend's sample counter are
 * fakes here; test_report_d3d12.c does the counting on a real D3D12 device.
 *
 * From external/ps3recomp:
 *   clang-cl /nologo -I include -I libs/video libs/video/tests/test_rsx_report.c
 *            libs/video/rsx_report.c /Fe:T/test_rsx_report.exe
 */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <stdint.h>
#include "rsx_report.h"
#include "rsx_commands.h"
#include "../../../runtime/savestate/ss_state.h"   /* the GCM_ section's "rsx_report" field list */

/* rsx_report.c's save-state part (cellSysmodule.c's GCM_ glue declares them the same way) */
extern const ss_list g_ss_list_gcm_report;
const void* rsx_report_ss_record(void);
void  rsx_report_ss_teardown(void);
void* rsx_report_ss_scratch(void);
int   rsx_report_ss_validate(const void* rec, char* why, size_t n);
int   rsx_report_ss_restore(const void* rec, char* why, size_t n);

/* ---- fakes: guest memory windows, IO map ----------------------------------- */
uint32_t ppu_hle_inject_base = 0x20000000u;
#define WIN 0x100000u
static struct { uint32_t base; uint8_t* mem; } s_win[] = {
    {0x40400000u, NULL},   /* cellGcmInit ioAddress: IO 0.. */
    {0x20000000u, NULL},   /* HLE inject window (local report area at +0x60000) */
    {0xC0000000u, NULL},   /* RSX local memory */
    {0x30000000u, NULL},   /* main memory the test maps at IO 0x0E000000 */
};
static int s_main_mapped = 0;
static uint8_t* host(uint64_t ea)
{
    for (size_t i = 0; i < sizeof s_win / sizeof s_win[0]; i++)
        if (ea >= s_win[i].base && ea + 4 <= (uint64_t)s_win[i].base + WIN) return s_win[i].mem + (ea - s_win[i].base);
    return NULL;
}
static unsigned s_bad_access;
uint32_t vm_read32(uint64_t a)
{
    const uint8_t* p = host(a);
    if (!p) { s_bad_access++; return 0; }
    return ((uint32_t)p[0] << 24) | ((uint32_t)p[1] << 16) | ((uint32_t)p[2] << 8) | p[3];
}
void vm_write32(uint64_t a, uint32_t v)
{
    uint8_t* p = host(a);
    if (!p) { s_bad_access++; return; }
    p[0] = (uint8_t)(v >> 24); p[1] = (uint8_t)(v >> 16); p[2] = (uint8_t)(v >> 8); p[3] = (uint8_t)v;
}
uint32_t cellGcmResolveIO(uint32_t io)
{
    if (io < 0x07900000u) return io < WIN ? 0x40400000u + io : 0u;   /* only the first MB is backed */
    if (s_main_mapped && io >= 0x0E000000u && io < 0x0E000000u + WIN) return 0x30000000u + (io - 0x0E000000u);
    return 0;
}
uint32_t cellGcmResolveLocated(int local, uint32_t off)
{
    return local ? 0xC0000000u + off : cellGcmResolveIO(off);
}

/* ---- fake backend: draws with known sample counts ------------------------ */
typedef struct { uint32_t seg; uint64_t samples; int done; } FakeDraw;
static FakeDraw s_draws[64]; static int s_ndraws;
static int s_measures;
static int fake_measure(void* ud, uint32_t seg_hi)
{
    (void)ud;
    s_measures++;
    for (int i = 0; i < s_ndraws; i++)
        if (!s_draws[i].done && s_draws[i].seg <= seg_hi) {
            rsx_report_add_samples(s_draws[i].seg, s_draws[i].samples);
            s_draws[i].done = 1;
        }
    return 1;
}
static int s_breaks;
static void fake_break(void* ud) { (void)ud; s_breaks++; }
/* draw_reads: the units the next draw's program samples (REPORT_PRECISE) */
static int s_reads_known; static uint32_t s_reads_mask; static int s_reads_calls;
static int fake_draw_reads(void* ud, const struct rsx_state* st, uint32_t* mask)
{
    (void)ud; (void)st;
    s_reads_calls++;
    if (!s_reads_known) return 0;
    *mask = s_reads_mask;
    return 1;
}
/* plan_ok (PF6 REPORT_GPU): whether the backend can compose a planned unit */
static int s_plan_ok = 1, s_plan_ok_calls, s_plan_ok_unit = -1;
static uint32_t s_plan_ok_ea;
static int fake_plan_ok(void* ud, int unit, uint32_t ea, uint32_t fmt, uint32_t w, uint32_t h)
{
    (void)ud; (void)fmt; (void)w; (void)h;
    s_plan_ok_calls++; s_plan_ok_unit = unit; s_plan_ok_ea = ea;
    return s_plan_ok;
}
/* The GPU compose of plan row r, modelled: its base plus the samples of the draws not yet measured (the
 * list being recorded) in its segments, saturated. */
static uint32_t compose_row(const rsx_rplan_row* row)
{
    if (row->mode != 0) return row->w[2];
    uint64_t v = row->base;
    for (int i = 0; i < s_ndraws; i++)
        if (!s_draws[i].done && s_draws[i].seg >= row->lo && s_draws[i].seg <= row->hi) v += s_draws[i].samples;
    return v > 0xFFFFFFFFull ? 0xFFFFFFFFu : (uint32_t)v;
}
static void draw(uint64_t samples)
{
    const uint32_t seg = rsx_report_draw_tag();
    if (seg && s_ndraws < 64) { s_draws[s_ndraws].seg = seg; s_draws[s_ndraws].samples = samples;
                                s_draws[s_ndraws].done = 0; s_ndraws++; }
}

static int s_pass, s_fail;
#define CHECK(c, ...) do { if (c) s_pass++; else { s_fail++; printf("[FAIL] line %d: ", __LINE__); \
                           printf(__VA_ARGS__); printf("\n"); } } while (0)

static void env(const char* kv)
{
#ifdef _WIN32
    _putenv(kv);
#else
    putenv((char*)kv);
#endif
}
static void fresh(void)
{
    for (size_t i = 0; i < sizeof s_win / sizeof s_win[0]; i++) memset(s_win[i].mem, 0, WIN);
    s_ndraws = 0; s_measures = 0; s_breaks = 0; s_bad_access = 0;
    rsx_report_reset();
    rsx_report_backend be = { fake_measure, fake_break, NULL };
    rsx_report_set_backend(&be);
}
static uint32_t rd(uint32_t ea, int word) { return vm_read32((uint64_t)ea + 4u * (uint32_t)word); }
static void m(uint32_t method, uint32_t data) { rsx_report_method(method, data); }

/* The save-state record (a private struct) through its field list: its size, a field by name,
 * and the first field two records differ in -- SS_FF_HOST fields skipped, as the load's
 * fidelity check does. */
static size_t ss_rec_size(void)
{
    size_t n = 0;
    for (uint32_t i = 0; i < g_ss_list_gcm_report.n; i++) {
        const size_t e = (size_t)(uintptr_t)g_ss_list_gcm_report.f[i].at + g_ss_list_gcm_report.f[i].size;
        if (e > n) n = e;
    }
    return n;
}
static uint8_t* ss_rec_field(uint8_t* rec, const char* name)
{
    for (uint32_t i = 0; i < g_ss_list_gcm_report.n; i++)
        if (!strcmp(g_ss_list_gcm_report.f[i].name, name)) return rec + (uintptr_t)g_ss_list_gcm_report.f[i].at;
    return NULL;
}
static const char* ss_rec_diff(const uint8_t* a, const uint8_t* b)
{
    for (uint32_t i = 0; i < g_ss_list_gcm_report.n; i++) {
        const ss_field* f = &g_ss_list_gcm_report.f[i];
        if (f->flags & SS_FF_HOST) continue;
        if (memcmp(a + (uintptr_t)f->at, b + (uintptr_t)f->at, f->size)) return f->name;
    }
    return NULL;
}

/* The texture func_00131924 builds over the report pair: format 0x0001F52A
 * (location 2 = main, Y16_X16 | LN | UN, 1 level), 4x2, pitch 16, enabled. */
static void bind_report_texture(rsx_state* st, uint32_t io)
{
    memset(st, 0, sizeof *st);
    st->textures[0].offset = io;
    st->textures[0].format = 0x0001F52Au;
    st->textures[0].control0 = 0x80078000u;
    st->textures[0].image_rect = (4u << 16) | 2u;
    st->textures[0].control3 = (1u << 20) | 16u;
}

int main(void)
{
    for (size_t i = 0; i < sizeof s_win / sizeof s_win[0]; i++) s_win[i].mem = (uint8_t*)calloc(1, WIN);
    env("REPORT_LOG=0");

    /* 1. The record: big-endian {u64 timer, u32 value, u32 0}. */
    { uint8_t r[16]; rsx_report_encode(r, 0x0102030405060708ull, 0xA1B2C3D4u);
      static const uint8_t want[16] = {1,2,3,4,5,6,7,8, 0xA1,0xB2,0xC3,0xD4, 0,0,0,0};
      CHECK(!memcmp(r, want, 16), "CellGcmReportData encoding"); }

    /* 2. Sinks: HOST_BUFFER = IO offset, REPORT_MAIN = IO 0x0E000000 + offset,
     * REPORT_LOCAL = the 2048-record area, FRAME_BUFFER = local memory. */
    fresh();
    CHECK(rsx_report_sink_ea(RSX_DMA_HOST_BUFFER, 0x14080u) == 0x40414080u, "HOST_BUFFER 0x14080 -> 0x%08X",
          rsx_report_sink_ea(RSX_DMA_HOST_BUFFER, 0x14080u));
    CHECK(rsx_report_sink_ea(RSX_DMA_REPORT_MAIN, 0x14080u) == RSX_REPORT_NO_EA, "MAIN without IO 0x0E000000 mapped");
    s_main_mapped = 1;
    CHECK(rsx_report_sink_ea(RSX_DMA_REPORT_MAIN, 0x14080u) == 0x30014080u, "MAIN 0x14080 -> 0x%08X",
          rsx_report_sink_ea(RSX_DMA_REPORT_MAIN, 0x14080u));
    s_main_mapped = 0;
    CHECK(rsx_report_sink_ea(RSX_DMA_REPORT_LOCAL, 16u * 5u) == rsx_report_local_base() + 80u, "LOCAL index 5");
    CHECK(rsx_report_sink_ea(RSX_DMA_REPORT_LOCAL, 16u * 2048u) == RSX_REPORT_NO_EA, "LOCAL index 2048 is out of range");
    CHECK(rsx_report_sink_ea(RSX_DMA_FRAME_BUFFER, 0x100u) == 0xC0000100u, "FRAME_BUFFER");
    CHECK(rsx_report_sink_ea(0x12345678u, 0) == RSX_REPORT_NO_EA, "unknown DMA handle");

    /* 3. inFamous 2's two queries, then the consumer draw. Nothing is in
     * memory until something can read it; one measurement serves both. */
    fresh();
    rsx_state st;
    m(RSX_M_SET_CONTEXT_DMA_REPORT, RSX_DMA_HOST_BUFFER);
    m(RSX_M_CLEAR_REPORT_VALUE, 1); m(RSX_M_ZPASS_PIXEL_COUNT_ENABLE, 1);
    draw(1234);                                   /* the box, depth-tested */
    m(RSX_M_GET_REPORT, (1u << 24) | 0x14080u);
    m(RSX_M_ZPASS_PIXEL_COUNT_ENABLE, 0);
    m(RSX_M_CLEAR_REPORT_VALUE, 1); m(RSX_M_ZPASS_PIXEL_COUNT_ENABLE, 1);
    draw(5000);                                   /* the same box, depth test off */
    m(RSX_M_GET_REPORT, (1u << 24) | 0x14090u);
    m(RSX_M_ZPASS_PIXEL_COUNT_ENABLE, 0);
    CHECK(rsx_report_pending() == 2 && rd(0x40414080u, 2) == 0 && s_measures == 0,
          "lazy: 2 pending, nothing written yet (pending %d, measures %d)", rsx_report_pending(), s_measures);
    memset(&st, 0, sizeof st);                    /* an unrelated draw: no texture over the sink */
    st.textures[0].offset = 0x100000u; st.textures[0].format = 0x0001F52Au; st.textures[0].control0 = 0x80000000u;
    st.textures[0].image_rect = (4u << 16) | 2u; st.textures[0].control3 = 16u;
    rsx_report_begin(&st);
    CHECK(rsx_report_pending() == 2, "a draw not reading the sink delivers nothing");
    bind_report_texture(&st, 0x14080u);
    rsx_report_begin(&st);                        /* func_000E43AC's draw samples it */
    CHECK(rsx_report_pending() == 0 && s_measures == 1, "consumer draw: delivered with one measurement (%d)", s_measures);
    CHECK(rd(0x40414080u, 2) == 1234u && rd(0x40414080u, 3) == 0u, "report 0 value %u", rd(0x40414080u, 2));
    CHECK(rd(0x40414090u, 2) == 5000u && rd(0x40414090u, 3) == 0u, "report 1 value %u", rd(0x40414090u, 2));
    CHECK(rd(0x40414080u, 0) | rd(0x40414080u, 1), "timer written");
    CHECK(rsx_report_draw_allowed() == 1, "no RENDER_ENABLE: draws");
    CHECK(s_breaks >= 6, "segment breaks reported to the backend (%d)", s_breaks);

    /* 4. The counter accumulates until CLEAR_REPORT_VALUE; disabled draws do
     * not count. */
    fresh();
    m(RSX_M_SET_CONTEXT_DMA_REPORT, RSX_DMA_HOST_BUFFER);
    m(RSX_M_CLEAR_REPORT_VALUE, 1); m(RSX_M_ZPASS_PIXEL_COUNT_ENABLE, 1);
    draw(100);
    m(RSX_M_GET_REPORT, (1u << 24) | 0x100u);
    draw(50);
    m(RSX_M_ZPASS_PIXEL_COUNT_ENABLE, 0);
    draw(999);                                    /* counting off */
    CHECK(rsx_report_draw_tag() == 0, "no segment while counting is off");
    m(RSX_M_GET_REPORT, (1u << 24) | 0x110u);
    m(RSX_M_ZPASS_PIXEL_COUNT_ENABLE, 1);
    m(RSX_M_CLEAR_REPORT_VALUE, 1);
    draw(7);
    m(RSX_M_GET_REPORT, (1u << 24) | 0x120u);
    rsx_report_sync("label");
    CHECK(rd(0x40400100u, 2) == 100u, "first report 100, got %u", rd(0x40400100u, 2));
    CHECK(rd(0x40400110u, 2) == 150u, "no clear: 150, got %u", rd(0x40400110u, 2));
    CHECK(rd(0x40400120u, 2) == 7u, "after a clear: 7, got %u", rd(0x40400120u, 2));

    /* 5. A report whose range recorded no draw is known at once. */
    fresh();
    m(RSX_M_SET_CONTEXT_DMA_REPORT, RSX_DMA_HOST_BUFFER);
    m(RSX_M_CLEAR_REPORT_VALUE, 1); m(RSX_M_ZPASS_PIXEL_COUNT_ENABLE, 1);
    vm_write32(0x40400208u, 0xDEADBEEFu);
    m(RSX_M_GET_REPORT, (1u << 24) | 0x200u);
    CHECK(rsx_report_pending() == 0 && s_measures == 0 && rd(0x40400200u, 2) == 0u,
          "no draws: written at once without the GPU (value %u)", rd(0x40400200u, 2));

    /* 6. REPORT_SYNC=0: measured and written at GET_REPORT. */
    env("REPORT_SYNC=0"); fresh();
    m(RSX_M_SET_CONTEXT_DMA_REPORT, RSX_DMA_HOST_BUFFER);
    m(RSX_M_CLEAR_REPORT_VALUE, 1); m(RSX_M_ZPASS_PIXEL_COUNT_ENABLE, 1);
    draw(42);
    m(RSX_M_GET_REPORT, (1u << 24) | 0x300u);
    CHECK(rsx_report_pending() == 0 && s_measures == 1 && rd(0x40400300u, 2) == 42u, "REPORT_SYNC=0");
    env("REPORT_SYNC=1");

    /* 7. RENDER_ENABLE: 0x01000000 always; 0x02000000|off while the report at
     * off is non-zero -- after delivering a pending report there. */
    fresh();
    m(RSX_M_SET_CONTEXT_DMA_REPORT, RSX_DMA_HOST_BUFFER);
    m(RSX_M_CLEAR_REPORT_VALUE, 1); m(RSX_M_ZPASS_PIXEL_COUNT_ENABLE, 1);
    draw(0);                                      /* fully occluded */
    m(RSX_M_GET_REPORT, (1u << 24) | 0x400u);
    m(RSX_M_ZPASS_PIXEL_COUNT_ENABLE, 0);
    m(RSX_M_RENDER_ENABLE, 0x02000000u | 0x400u);
    rsx_report_begin(NULL);
    CHECK(rsx_report_pending() == 0 && rsx_report_draw_allowed() == 0, "occluded: conditional draw skipped");
    m(RSX_M_CLEAR_REPORT_VALUE, 1); m(RSX_M_ZPASS_PIXEL_COUNT_ENABLE, 1);
    draw(3);
    m(RSX_M_GET_REPORT, (1u << 24) | 0x400u);
    m(RSX_M_ZPASS_PIXEL_COUNT_ENABLE, 0);
    rsx_report_begin(NULL);
    CHECK(rsx_report_draw_allowed() == 1 && rd(0x40400400u, 2) == 3u, "visible: conditional draw drawn");
    m(RSX_M_RENDER_ENABLE, 0x01000000u);
    rsx_report_begin(NULL);
    CHECK(rsx_report_draw_allowed() == 1, "RENDER_ENABLE 0x01000000: always");
    env("RENDER_COND=0"); fresh();
    m(RSX_M_SET_CONTEXT_DMA_REPORT, RSX_DMA_HOST_BUFFER);
    m(RSX_M_RENDER_ENABLE, 0x02000000u | 0x500u);  /* report there reads 0 */
    rsx_report_begin(NULL);
    CHECK(rsx_report_draw_allowed() == 1, "RENDER_COND=0 ignores the condition");
    env("RENDER_COND=1");

    /* 8. Local report area and report types the model does not count. */
    fresh();
    m(RSX_M_SET_CONTEXT_DMA_REPORT, RSX_DMA_REPORT_LOCAL);
    m(RSX_M_GET_REPORT, (2u << 24) | 0x30u);      /* ZCULL_STATS: value 0, timer set */
    CHECK(rd(rsx_report_local_base() + 0x30u, 2) == 0u &&
          (rd(rsx_report_local_base() + 0x30u, 0) | rd(rsx_report_local_base() + 0x30u, 1)) != 0u,
          "zcull statistics report: value 0, timer written");

    /* 9. The texture-cache epoch and the copy-on-sample policy. */
    fresh();
    { const uint32_t e0 = rsx_report_tex_epoch();
      m(RSX_M_INVALIDATE_TEXTURE_CACHE, 1); m(RSX_M_INVALIDATE_TEXTURE_CACHE, 2);
      CHECK(rsx_report_tex_epoch() == e0 + 2u, "0x1FD8 bumps the epoch"); }
    CHECK(rsx_selfsample_need_copy(1, 0, 0, 5) == 1, "mode 1: first use copies");
    CHECK(rsx_selfsample_need_copy(1, 1, 5, 5) == 0, "mode 1: same epoch reuses the copy");
    CHECK(rsx_selfsample_need_copy(1, 1, 5, 6) == 1, "mode 1: a new epoch copies again");
    CHECK(rsx_selfsample_need_copy(2, 1, 5, 5) == 1, "mode 2: every draw copies");
    CHECK(rsx_selfsample_need_copy(0, 0, 0, 0) == 0, "mode 0: live view");
    /* The default copies before every such draw (memory as the draw starts);
     * the per-epoch cache model (1) has no hardware test: opt-in. */
    if (!getenv("RT_SELFSAMPLE"))
        CHECK(rsx_selfsample_mode() == 2, "RT_SELFSAMPLE unset: mode %d, want 2", rsx_selfsample_mode());
    /* PF2: the copy reuse's bookkeeping -- the targets a draw writes. */
    CHECK(rsx_selfsample_writes(0xFu, 0x0487u, 0) == 0x7u, "cmask 0x487 writes A, B and C, not D");
    CHECK(rsx_selfsample_writes(0x7u, 0x0007u, 0) == 0x1u, "cmask 0x7 writes A only");
    CHECK(rsx_selfsample_writes(0x7u, 0x0000u, 0) == 0x0u, "a fully masked draw writes no plane");
    CHECK(rsx_selfsample_writes(0x7u, 0x0000u, 1) == 0x7u, "no guest pipeline: every bound target");
    CHECK(rsx_selfsample_writes(0xDu, 0x0007u, 0) == 0xDu, "B unbound: C and D counted after the gap");
    CHECK(rsx_selfsample_writes(0x6u, 0x0070u, 0) == 0x2u, "A the backbuffer: B written, C not");
    CHECK(rsx_selfsample_writes(0x0u, 0xFFFFu, 1) == 0x0u, "nothing bound: nothing written");
    if (!getenv("RT_SELFSAMPLE_REUSE"))
        CHECK(rsx_selfsample_reuse_level() == 2, "RT_SELFSAMPLE_REUSE unset: level %d, want 2",
              rsx_selfsample_reuse_level());
    /* PF2: a copy's standing through a replay loop (rsx_ss_*). */
    { rsx_ss_copy c;
      memset(&c, 0, sizeof c);
      CHECK(rsx_ss_decide(&c, 1, 2, 0, 8) == RSX_SS_COPY, "no copy yet: copy");
      CHECK(!rsx_ss_takes_writer(&c, 1), "no copy yet: no writer recorded");
      rsx_ss_copied(&c, 1, 0);
      CHECK(rsx_ss_decide(&c, 1, 2, 0, 8) == RSX_SS_REUSE, "clean: reused");
      CHECK(rsx_ss_decide(&c, 1, 1, 0, 8) == RSX_SS_REUSE, "clean at level 1: reused");
      CHECK(rsx_ss_decide(&c, 1, 0, 0, 8) == RSX_SS_COPY, "level 0: copy");
      CHECK(rsx_ss_decide(&c, 2, 2, 0, 8) == RSX_SS_COPY, "a copy of another loop: copy");
      CHECK(rsx_ss_takes_writer(&c, 1) && !rsx_ss_takes_writer(&c, 2), "writers of its own loop only");
      rsx_ss_written(&c, 1);
      CHECK(rsx_ss_decide(&c, 1, 2, 1, 8) == RSX_SS_COVER, "one writer: brought up to date");
      CHECK(rsx_ss_decide(&c, 1, 2, 8, 8) == RSX_SS_COVER, "maxw writers: brought up to date");
      CHECK(rsx_ss_decide(&c, 1, 2, 9, 8) == RSX_SS_COPY, "more than maxw writers: copy");
      CHECK(rsx_ss_decide(&c, 1, 1, 1, 8) == RSX_SS_COPY, "written at level 1: copy");
      CHECK(rsx_ss_decide(&c, 1, 2, 0, 8) == RSX_SS_COPY, "written, no writer record: copy");
      rsx_ss_covered(&c, 5);
      CHECK(rsx_ss_decide(&c, 1, 2, 0, 8) == RSX_SS_REUSE && c.wfirst == 5u, "covered: clean, writers from 5 on");
      /* The review's H1: a clear (or a display snapshot) after a write. */
      rsx_ss_written(&c, 1);
      rsx_ss_barrier(&c, 1);
      CHECK(rsx_ss_decide(&c, 1, 2, 1, 8) == RSX_SS_COPY, "written then cleared: copy (the writer misses the clear)");
      CHECK(!rsx_ss_takes_writer(&c, 1), "a barred copy records no writer");
      rsx_ss_written(&c, 1);
      CHECK(rsx_ss_decide(&c, 1, 2, 1, 8) == RSX_SS_COPY, "barred, then written: still copy");
      rsx_ss_copied(&c, 1, 7);
      CHECK(rsx_ss_decide(&c, 1, 2, 0, 8) == RSX_SS_REUSE && !c.bar && c.wfirst == 7u, "a new copy: clean");
      rsx_ss_barrier(&c, 1);
      CHECK(rsx_ss_decide(&c, 1, 2, 0, 8) == RSX_SS_COPY, "clean then cleared: copy");
      rsx_ss_copied(&c, 1, 7);
      rsx_ss_barrier(&c, 2);
      CHECK(rsx_ss_decide(&c, 1, 2, 0, 8) == RSX_SS_REUSE, "another loop's barrier leaves it");
      rsx_ss_written(&c, 0);
      CHECK(rsx_ss_decide(&c, 1, 2, 1, 8) == RSX_SS_COPY && !rsx_ss_takes_writer(&c, 1),
            "a writer that cannot be drawn again: copy, no more records");
      rsx_ss_copied(&c, 1, 8);
      CHECK(rsx_ss_decide(&c, 1, 2, 0, 8) == RSX_SS_REUSE && !c.wbad, "a new copy clears wbad"); }

    /* 10. The texture span bound (the consumer's 4x2 Y16_X16 at pitch 16). */
    CHECK(rsx_report_tex_span(0x0001F52Au, 0x80078000u, (4u << 16) | 2u, (1u << 20) | 16u) == 32u,
          "4x2 pitch 16 -> %u bytes", rsx_report_tex_span(0x0001F52Au, 0x80078000u, (4u << 16) | 2u, (1u << 20) | 16u));
    CHECK(rsx_report_tex_span(0x0001F52Au, 0, (4u << 16) | 2u, 16u) == 0u, "disabled unit reads nothing");

    /* 11. A counter running past the segment ring stays exact. */
    fresh();
    m(RSX_M_SET_CONTEXT_DMA_REPORT, RSX_DMA_HOST_BUFFER);
    m(RSX_M_CLEAR_REPORT_VALUE, 1);
    { uint64_t want = 0;
      for (int i = 0; i < 2500; i++) {             /* 5000 segment boundaries, no clear */
          m(RSX_M_ZPASS_PIXEL_COUNT_ENABLE, 1);
          if (s_ndraws < 60) { draw(3); want += 3; }
          m(RSX_M_ZPASS_PIXEL_COUNT_ENABLE, 0);
          if (s_ndraws == 60) { fake_measure(NULL, 0xFFFFFFFFu); s_ndraws = 0; }
      }
      fake_measure(NULL, 0xFFFFFFFFu);
      m(RSX_M_ZPASS_PIXEL_COUNT_ENABLE, 1); draw(1); want += 1;
      m(RSX_M_GET_REPORT, (1u << 24) | 0x600u);
      rsx_report_sync("label");
      CHECK(rd(0x40400600u, 2) == (uint32_t)want, "long counter: %u, want %llu", rd(0x40400600u, 2),
            (unsigned long long)want); }

    /* 12. No sample counter (a backend without one): 0xFFFF, logged. */
    fresh();
    rsx_report_set_backend(NULL);
    m(RSX_M_SET_CONTEXT_DMA_REPORT, RSX_DMA_HOST_BUFFER);
    m(RSX_M_CLEAR_REPORT_VALUE, 1); m(RSX_M_ZPASS_PIXEL_COUNT_ENABLE, 1);
    draw(10);
    m(RSX_M_GET_REPORT, (1u << 24) | 0x700u);
    rsx_report_sync("label");
    CHECK(rd(0x40400700u, 2) == 0xFFFFu, "no counter: 0xFFFF, got 0x%X", rd(0x40400700u, 2));
    /* Such a backend never tags a draw (no vp_record_cb): still 0xFFFF, at once,
     * not a silent "nothing counted" 0. */
    m(RSX_M_CLEAR_REPORT_VALUE, 1);
    m(RSX_M_GET_REPORT, (1u << 24) | 0x710u);
    CHECK(rsx_report_pending() == 0 && rd(0x40400710u, 2) == 0xFFFFu,
          "no counter, no tagged draw: 0xFFFF at once, got 0x%X", rd(0x40400710u, 2));

    /* 13. REPORT_EXACT=0: the report methods are left to the old path. */
    env("REPORT_EXACT=0"); fresh();
    CHECK(rsx_report_method(RSX_M_GET_REPORT, (1u << 24) | 0x800u) == 0 &&
          rsx_report_method(RSX_M_CLEAR_REPORT_VALUE, 1) == 0 &&
          rsx_report_method(RSX_M_ZPASS_PIXEL_COUNT_ENABLE, 1) == 0, "REPORT_EXACT=0 hands them back");
    CHECK(rsx_report_draw_tag() == 0 && rd(0x40400800u, 1) == 0, "REPORT_EXACT=0 counts and writes nothing");
    env("REPORT_EXACT=1");

    /* 14. Zcull binding state (cellGcmBindZcull's 12 parameters). */
    fresh();
    { rsx_zcull_binding b = { 0x10000u, 1280u, 720u, 0x1000u, 2u, 0u, 0u, 1u, 7u, 0x80u, 0xFFu, 0 };
      CHECK(rsx_zcull_bind(1, &b) == 4u, "720 is not a multiple of 64: mask 4, got 0x%X", rsx_zcull_bind(1, &b));
      const rsx_zcull_binding* g = rsx_zcull_get(1);
      CHECK(g && g->bound && g->width == 1280u && g->height == 720u && g->sref == 0x80u && g->smask == 0xFFu,
            "binding stored");
      b.height = 768u;
      CHECK(rsx_zcull_bind(2, &b) == 0u, "aligned binding: mask 0");
      b.offset = 0x10010u; b.z_format = 3u; b.sfunc = 9u;
      CHECK(rsx_zcull_bind(3, &b) == (1u | 16u | 128u), "offset, zFormat, sFunc flagged");
      rsx_zcull_unbind(1);
      CHECK(!rsx_zcull_get(1)->bound && rsx_zcull_get(2)->bound, "unbind");
      CHECK(rsx_zcull_bind(8, &b) == 0u && rsx_zcull_get(8) == NULL, "index 8 is out of range"); }

    /* 15. The gate's sun glow, ten lights (logs run-20261021-230755): per light
     * box 1 (depth-tested) -> GET 0x14080, box 2 (untested) -> GET 0x14090,
     * then the consumer samples both records as unit 0. From the second light
     * on, unit 0 is still bound to the record texture while the boxes draw,
     * but the box program samples no unit. The old rule (any enabled unit)
     * delivers before every box 2 as well: 1 + 2 x 9 = 19 measurements. The
     * precise rule (only units the program samples) leaves box 2 alone and
     * delivers both records at the consumer: 10, with the same bytes. */
    { uint32_t vals_old[10][2], vals_new[10][2];
      for (int arm = 0; arm < 4; arm++) {
          /* arm 0: no draw_reads (old rule); 1: precise; 2: draw_reads cannot
           * tell (old rule); 3: REPORT_PRECISE=0 with a backend that could */
          if (arm == 3) env("REPORT_PRECISE=0");
          fresh();
          rsx_report_backend be = { fake_measure, fake_break, NULL, arm ? fake_draw_reads : NULL };
          rsx_report_set_backend(&be);
          s_reads_calls = 0;
          rsx_state box, cons;
          memset(&box, 0, sizeof box);
          m(RSX_M_SET_CONTEXT_DMA_REPORT, RSX_DMA_HOST_BUFFER);
          int skipped = 0;
          for (int L = 0; L < 10; L++) {
              rsx_state* bst = L ? &cons : &box;      /* light 1: unit 0 not bound yet */
              s_reads_known = (arm != 2); s_reads_mask = 0u;    /* the box program samples nothing */
              m(RSX_M_CLEAR_REPORT_VALUE, 1); m(RSX_M_ZPASS_PIXEL_COUNT_ENABLE, 1);
              rsx_report_begin(bst); draw(100u + (uint32_t)L);
              m(RSX_M_GET_REPORT, (1u << 24) | 0x14080u);
              m(RSX_M_ZPASS_PIXEL_COUNT_ENABLE, 0);
              m(RSX_M_CLEAR_REPORT_VALUE, 1); m(RSX_M_ZPASS_PIXEL_COUNT_ENABLE, 1);
              rsx_report_begin(bst); draw(900u + (uint32_t)L);
              if (rsx_report_skip_mask() == 1u) skipped++;
              m(RSX_M_GET_REPORT, (1u << 24) | 0x14090u);
              m(RSX_M_ZPASS_PIXEL_COUNT_ENABLE, 0);
              bind_report_texture(&cons, 0x14080u);
              s_reads_mask = 1u;                       /* the consumer samples unit 0 */
              rsx_report_begin(&cons);
              uint32_t (*v)[2] = arm == 1 ? vals_new : vals_old;
              v[L][0] = rd(0x40414080u, 2); v[L][1] = rd(0x40414090u, 2);
          }
          const int want = arm == 1 ? 10 : 19;
          CHECK(s_measures == want, "sun glow arm %d: %d measurements, want %d", arm, s_measures, want);
          CHECK(skipped == (arm == 1 ? 9 : 0), "sun glow arm %d: box 2 skipped %d times", arm, skipped);
          CHECK(rsx_report_pending() == 0, "sun glow arm %d: nothing left pending", arm);
          if (arm == 0) CHECK(s_reads_calls == 0, "no draw_reads without the callback");
          if (arm == 3) env("REPORT_PRECISE=1");
      }
      CHECK(!memcmp(vals_old, vals_new, sizeof vals_old), "sun glow: same record values under both rules");
      CHECK(vals_new[9][0] == 109u && vals_new[9][1] == 909u, "light 10 values %u %u", vals_new[9][0], vals_new[9][1]); }

    /* 16. A report the old rule would have delivered and nothing else reads is
     * owed: delivered at the next walker stop, not left pending. */
    fresh();
    { rsx_report_backend be = { fake_measure, fake_break, NULL, fake_draw_reads };
      rsx_report_set_backend(&be);
      rsx_state st2;
      bind_report_texture(&st2, 0x14080u);
      m(RSX_M_SET_CONTEXT_DMA_REPORT, RSX_DMA_HOST_BUFFER);
      m(RSX_M_CLEAR_REPORT_VALUE, 1); m(RSX_M_ZPASS_PIXEL_COUNT_ENABLE, 1);
      draw(77);
      m(RSX_M_GET_REPORT, (1u << 24) | 0x14080u);
      m(RSX_M_ZPASS_PIXEL_COUNT_ENABLE, 0);
      s_reads_known = 1; s_reads_mask = 0u;
      rsx_report_begin(&st2);
      CHECK(rsx_report_pending() == 1 && rsx_report_skip_mask() == 1u && s_measures == 0,
            "unsampled unit over the record: skipped, still pending");
      rsx_report_idle("walker stop");
      CHECK(rsx_report_pending() == 0 && s_measures == 1 && rd(0x40414080u, 2) == 77u,
            "owed: delivered at the walker stop (value %u)", rd(0x40414080u, 2));
      rsx_report_idle("walker stop");
      CHECK(s_measures == 1, "nothing owed: no second measurement");
      /* Only what the old rule would have written is owed: box 2 skips with A
       * pending, GET B follows, the walker stops before the consumer -- A
       * reaches memory there, B stays pending (and its memory untouched)
       * until the consumer, as before. */
      m(RSX_M_CLEAR_REPORT_VALUE, 1); m(RSX_M_ZPASS_PIXEL_COUNT_ENABLE, 1);
      draw(11);
      m(RSX_M_GET_REPORT, (1u << 24) | 0x14080u);                 /* A */
      m(RSX_M_ZPASS_PIXEL_COUNT_ENABLE, 0);
      m(RSX_M_CLEAR_REPORT_VALUE, 1); m(RSX_M_ZPASS_PIXEL_COUNT_ENABLE, 1);
      s_reads_mask = 0u;
      rsx_report_begin(&st2);                                     /* box 2: unit 0 skipped */
      draw(22);
      m(RSX_M_GET_REPORT, (1u << 24) | 0x14090u);                 /* B */
      m(RSX_M_ZPASS_PIXEL_COUNT_ENABLE, 0);
      vm_write32(0x40414098u, 0x5A5A5A5Au);                       /* B's value word, as memory held it */
      rsx_report_idle("walker stop");
      CHECK(rd(0x40414080u, 2) == 11u && rsx_report_pending() == 1 && rd(0x40414098u, 0) == 0x5A5A5A5Au,
            "walker stop: owed A written (%u), B still pending (%d) and untouched", rd(0x40414080u, 2),
            rsx_report_pending());
      s_reads_mask = 1u;
      rsx_report_begin(&st2);                                     /* the consumer */
      CHECK(rsx_report_pending() == 0 && rd(0x40414090u, 2) == 22u, "consumer: B delivered (%u)",
            rd(0x40414090u, 2));
      memset(&st2, 0, sizeof st2);
      rsx_report_begin(&st2);
      CHECK(rsx_report_skip_mask() == 0u, "skip mask cleared at the next BEGIN");
      /* A violation reported by the backend turns the rule off. */
      const int m0 = s_measures;
      m(RSX_M_CLEAR_REPORT_VALUE, 1); m(RSX_M_ZPASS_PIXEL_COUNT_ENABLE, 1);
      draw(5);
      m(RSX_M_GET_REPORT, (1u << 24) | 0x14080u);
      m(RSX_M_ZPASS_PIXEL_COUNT_ENABLE, 0);
      rsx_report_precise_violation("test");
      bind_report_texture(&st2, 0x14080u);
      rsx_report_begin(&st2);
      CHECK(rsx_report_pending() == 0 && s_measures == m0 + 1, "after a violation: the old rule delivers"); }

    /* 17. Save states (M4c): what a load puts back. State A -- registers, a zcull binding,
     * RENDER_ENABLE on a delivered report, a counter at 45 still counting -- is captured; the
     * session goes on (another counter, other registers, a report left pending, a draw tagged);
     * the load's teardown drops what is pending, a late sample of that draw (the renderer reset
     * finishing its batch) is ignored, the restore gives A back field for field, and the counter
     * goes on from 45 as one segment. */
    fresh();
    { static uint8_t a[4096], b[4096], bad[4096];
      const size_t rn = ss_rec_size();
      CHECK(rn > 0 && rn <= sizeof a, "record size %u", (unsigned)rn);
      m(RSX_M_SET_CONTEXT_DMA_REPORT, RSX_DMA_HOST_BUFFER);
      m(RSX_M_ZCULL_EN, 3); m(RSX_M_ZCULL_CONTROL0, 0x10u); m(RSX_M_SCULL_CONTROL, 0x77u);
      m(RSX_M_INVALIDATE_TEXTURE_CACHE, 0); m(RSX_M_INVALIDATE_TEXTURE_CACHE, 0);
      { rsx_zcull_binding zb = { 0x20000u, 1280u, 704u, 0u, 2u, 0u, 1u, 0u, 3u, 0x10u, 0xFFu, 0 };
        rsx_zcull_bind(5, &zb); }
      m(RSX_M_RENDER_ENABLE, 0x02000000u | 0x14080u);
      m(RSX_M_CLEAR_REPORT_VALUE, 1); m(RSX_M_ZPASS_PIXEL_COUNT_ENABLE, 1);
      draw(40);
      m(RSX_M_GET_REPORT, (1u << 24) | 0x14080u);
      rsx_report_sync("label");
      draw(2); draw(3);
      fake_measure(NULL, 0xFFFFFFFFu);                 /* the save's GPU flush */
      const uint32_t epoch_a = rsx_report_tex_epoch();
      CHECK(rsx_report_pending() == 0 && rd(0x40414080u, 2) == 40u, "state A: report delivered (%u)",
            rd(0x40414080u, 2));
      memcpy(a, rsx_report_ss_record(), rn);
      CHECK(ss_rec_field(a, "zp_value") && *(const uint64_t*)ss_rec_field(a, "zp_value") == 45u,
            "A's counter: 45");
      /* the session goes on */
      m(RSX_M_CLEAR_REPORT_VALUE, 1); draw(1000);
      m(RSX_M_SET_CONTEXT_DMA_REPORT, RSX_DMA_REPORT_LOCAL);
      m(RSX_M_ZCULL_EN, 0); rsx_zcull_unbind(5); m(RSX_M_RENDER_ENABLE, 0x01000000u);
      m(RSX_M_INVALIDATE_TEXTURE_CACHE, 0);
      m(RSX_M_GET_REPORT, (1u << 24) | 0x40u);
      CHECK(rsx_report_pending() == 1, "B: a report pending");
      const uint32_t old_seg = rsx_report_draw_tag();
      /* the load */
      rsx_report_ss_teardown();
      CHECK(rsx_report_pending() == 0, "teardown: nothing pending");
      rsx_report_add_samples(old_seg, 5000);
      char why[160];
      void* sc = rsx_report_ss_scratch();
      memcpy(sc, a, rn);                               /* what the glue's ss_read_fields_at writes */
      why[0] = 0;
      CHECK(rsx_report_ss_restore(sc, why, sizeof why) == 0, "restore: %s", why);
      rsx_report_add_samples(old_seg, 7000);
      memcpy(b, rsx_report_ss_record(), rn);
      const char* d = ss_rec_diff(a, b);
      CHECK(!d, "a capture right after the restore reads A back (first difference: %s)", d ? d : "");
      CHECK(rsx_zcull_get(5)->bound && rsx_zcull_get(5)->height == 704u && !rsx_zcull_get(1)->bound,
            "zcull bindings back");
      CHECK(rsx_report_tex_epoch() == epoch_a, "texture-cache epoch back");
      CHECK(rd(rsx_report_local_base() + 0x40u, 2) == 0u, "B's pending report never written");
      rsx_report_begin_draw(NULL, NULL, 0);
      CHECK(rsx_report_draw_allowed() == 1, "RENDER_ENABLE back: on the report at 0x14080 (40: draw)");
      draw(7);
      m(RSX_M_GET_REPORT, (1u << 24) | 0x14090u);
      rsx_report_sync("label");
      CHECK(rd(0x40414090u, 2) == 52u, "the counter goes on from A: %u, want 45 + 7", rd(0x40414090u, 2));
      /* again, from here: the base keeps rising, the record stays equal */
      memcpy(a, rsx_report_ss_record(), rn);
      rsx_report_ss_teardown();
      sc = rsx_report_ss_scratch(); memcpy(sc, a, rn);
      CHECK(rsx_report_ss_restore(sc, why, sizeof why) == 0, "second restore: %s", why);
      memcpy(b, rsx_report_ss_record(), rn);
      d = ss_rec_diff(a, b);
      CHECK(!d, "second round trip equal (first difference: %s)", d ? d : "");
      /* precise is host state: never written back, not compared */
      memcpy(bad, a, rn);
      *(int32_t*)ss_rec_field(bad, "precise") ^= 1;
      CHECK(!ss_rec_diff(a, bad), "precise is skipped like the fidelity check skips it");
      /* the image is not trusted: refused by name, nothing written */
      const uint32_t ep = rsx_report_tex_epoch();
      memcpy(bad, a, rn);
      *(int32_t*)ss_rec_field(bad, "nwr") = 33;
      *(uint32_t*)ss_rec_field(bad, "tex_epoch") = ep + 100u;
      why[0] = 0;
      CHECK(rsx_report_ss_validate(bad, why, sizeof why) == 1 && strstr(why, "rsx_report.nwr: 33"), "'%s'", why);
      CHECK(rsx_report_ss_restore(bad, why, sizeof why) == 1 && rsx_report_tex_epoch() == ep,
            "a refused record writes nothing");
      memcpy(bad, a, rn);
      *(int32_t*)ss_rec_field(bad, "zp_counted") = 2;
      why[0] = 0;
      CHECK(rsx_report_ss_validate(bad, why, sizeof why) == 1 && strstr(why, "zp_counted"), "'%s'", why); }

    /* 18. PF6 REPORT_GPU (the default) with a backend that can compose: the sun glow's ten consumers are
     * planned -- nothing measured or written there --, each plan's rows are the two records as the old
     * delivery would have written them at that draw (the compose, modelled, gives the old values), and
     * the reports are owed: the walker stop writes all twenty, one measurement, FIFO order. */
    { uint32_t want[10][2], got[10][2], ts[2] = {0, 0};
      int planned = 0, rows_ok = 1;
      fresh();
      rsx_report_backend be = { fake_measure, fake_break, NULL, fake_draw_reads, fake_plan_ok };
      rsx_report_set_backend(&be);
      s_plan_ok = 1; s_plan_ok_calls = 0;
      rsx_state cons;
      memset(&cons, 0, sizeof cons);
      m(RSX_M_SET_CONTEXT_DMA_REPORT, RSX_DMA_HOST_BUFFER);
      for (int L = 0; L < 10; L++) {
          s_reads_known = 1; s_reads_mask = 0u;            /* the box program samples nothing */
          m(RSX_M_CLEAR_REPORT_VALUE, 1); m(RSX_M_ZPASS_PIXEL_COUNT_ENABLE, 1);
          rsx_report_begin(&cons); draw(100u + (uint32_t)L);
          m(RSX_M_GET_REPORT, (1u << 24) | 0x14080u);
          m(RSX_M_ZPASS_PIXEL_COUNT_ENABLE, 0);
          m(RSX_M_CLEAR_REPORT_VALUE, 1); m(RSX_M_ZPASS_PIXEL_COUNT_ENABLE, 1);
          rsx_report_begin(&cons); draw(900u + (uint32_t)L);
          m(RSX_M_GET_REPORT, (1u << 24) | 0x14090u);
          m(RSX_M_ZPASS_PIXEL_COUNT_ENABLE, 0);
          bind_report_texture(&cons, 0x14080u);
          s_reads_mask = 1u;                               /* the consumer samples unit 0 */
          rsx_report_begin(&cons);
          uint32_t first = 0;
          if (rsx_report_unit_plans(&first) == 1u) planned++;
          rsx_rplan_row rows[4]; uint32_t ea = 0, fmt = 0;
          const int h = rsx_report_plan_rows(first, rows, &ea, &fmt);
          if (h != 2 || ea != 0x40414080u || fmt != 0xF5u || rows[0].mode || rows[1].mode || rows[1].w[3]) rows_ok = 0;
          got[L][0] = compose_row(&rows[0]); got[L][1] = compose_row(&rows[1]);
          want[L][0] = 100u + (uint32_t)L; want[L][1] = 900u + (uint32_t)L;
          ts[0] = rows[1].w[0]; ts[1] = rows[1].w[1];
      }
      CHECK(planned == 10 && rows_ok, "REPORT_GPU: 10 consumers planned (%d), rows as the records (%d)", planned, rows_ok);
      CHECK(s_measures == 0 && rsx_report_pending() == 20 && rd(0x40414080u, 2) == 0u,
            "REPORT_GPU: no measurement, 20 pending, memory untouched (%d, %d)", s_measures, rsx_report_pending());
      CHECK(!memcmp(got, want, sizeof got), "REPORT_GPU: composed = the old delivery's values (light 10: %u %u)",
            got[9][0], got[9][1]);
      CHECK(s_plan_ok_calls == 10, "plan_ok asked once a consumer (%d)", s_plan_ok_calls);
      rsx_report_idle("walker stop");
      CHECK(rsx_report_pending() == 0 && s_measures == 1 && rd(0x40414080u, 2) == 109u && rd(0x40414090u, 2) == 909u,
            "REPORT_GPU: owed, delivered at the walker stop with one measurement (%d): %u %u", s_measures,
            rd(0x40414080u, 2), rd(0x40414090u, 2));
      CHECK(rd(0x40414090u, 0) == ts[0] && rd(0x40414090u, 1) == ts[1], "the last plan's timer is the record's"); }

    /* 19. A plan whose report is delivered before its compose (a label in between) carries the written
     * value; a row with nothing pending carries the words memory held at the draw. Plans die with the
     * replay of their records, except the latest BEGIN's (a record carried into the next batch). */
    { fresh();
      rsx_report_backend be = { fake_measure, fake_break, NULL, fake_draw_reads, fake_plan_ok };
      rsx_report_set_backend(&be);
      s_plan_ok = 1; s_reads_known = 1; s_reads_mask = 1u;
      rsx_state cons; bind_report_texture(&cons, 0x14080u);
      m(RSX_M_SET_CONTEXT_DMA_REPORT, RSX_DMA_HOST_BUFFER);
      vm_write32(0x40414090u, 0x11111111u); vm_write32(0x40414094u, 0x22222222u);
      vm_write32(0x40414098u, 0x33333333u); vm_write32(0x4041409Cu, 0x44444444u);
      m(RSX_M_CLEAR_REPORT_VALUE, 1); m(RSX_M_ZPASS_PIXEL_COUNT_ENABLE, 1);
      draw(321);
      m(RSX_M_GET_REPORT, (1u << 24) | 0x14080u);
      m(RSX_M_ZPASS_PIXEL_COUNT_ENABLE, 0);
      rsx_report_begin(&cons);
      uint32_t first = 0;
      CHECK(rsx_report_unit_plans(&first) == 1u && s_measures == 0, "one record pending: planned");
      rsx_rplan_row rows[4]; uint32_t ea = 0, fmt = 0;
      int h = rsx_report_plan_rows(first, rows, &ea, &fmt);
      CHECK(h == 2 && rows[0].mode == 0 && compose_row(&rows[0]) == 321u && rows[1].mode == 2 &&
            rows[1].w[0] == 0x11111111u && rows[1].w[3] == 0x44444444u,
            "row 0 the pending report, row 1 memory's words (modes %u %u)", rows[0].mode, rows[1].mode);
      vm_write32(0x40414090u, 0x55555555u);                /* memory after the draw: not what it read */
      rsx_report_sync("label");
      h = rsx_report_plan_rows(first, rows, &ea, &fmt);
      CHECK(h == 2 && rows[0].mode == 1 && rows[0].w[2] == 321u && rows[0].w[0] == rd(0x40414080u, 0) &&
            rows[0].w[1] == rd(0x40414080u, 1) && rows[1].w[0] == 0x11111111u,
            "delivered first: the row carries the written record (%u); row 1 as at the draw", rows[0].w[2]);
      rsx_report_plans_replayed();
      CHECK(rsx_report_plan_info(first, NULL, NULL) == 2, "the latest BEGIN's plan lives through a replay");
      memset(&cons, 0, sizeof cons);
      rsx_report_begin(&cons);
      rsx_report_plans_replayed();
      CHECK(rsx_report_plan_info(first, NULL, NULL) == 0 && rsx_report_plan_rows(first, rows, &ea, &fmt) == 0,
            "dead after the next BEGIN's replay"); }

    /* 20. What cannot be planned takes the old delivery, measured at the consumer: no plan_ok, plan_ok
     * says no, a draw the backend cannot judge, another shape, a report only partly in a row; and
     * REPORT_GPU=0, the kill switch. */
    { static const char* const names[6] = { "no plan_ok", "plan_ok 0", "route unknown", "8x2 texture",
                                            "report straddling a row", "REPORT_GPU=0" };
      for (int arm = 0; arm < 6; arm++) {
          if (arm == 5) env("REPORT_GPU=0");
          fresh();
          rsx_report_backend be = { fake_measure, fake_break, NULL, fake_draw_reads, arm == 0 ? NULL : fake_plan_ok };
          rsx_report_set_backend(&be);
          s_plan_ok = arm != 1; s_reads_known = arm != 2; s_reads_mask = 1u;
          rsx_state cons; bind_report_texture(&cons, 0x14080u);
          if (arm == 3) cons.textures[0].image_rect = (8u << 16) | 2u;
          m(RSX_M_SET_CONTEXT_DMA_REPORT, RSX_DMA_HOST_BUFFER);
          m(RSX_M_CLEAR_REPORT_VALUE, 1); m(RSX_M_ZPASS_PIXEL_COUNT_ENABLE, 1);
          draw(55);
          m(RSX_M_GET_REPORT, (1u << 24) | (arm == 4 ? 0x14088u : 0x14080u));
          m(RSX_M_ZPASS_PIXEL_COUNT_ENABLE, 0);
          rsx_report_begin(&cons);
          CHECK(rsx_report_unit_plans(NULL) == 0 && rsx_report_pending() == 0 && s_measures == 1,
                "%s: delivered at the consumer as before (pending %d, measures %d)", names[arm],
                rsx_report_pending(), s_measures);
          if (arm == 5) { CHECK(!rsx_report_gpu_on(), "REPORT_GPU=0: off"); env("REPORT_GPU=1"); }
      } }

    /* 21. A 2D-engine operation lets owed reports land first; a later report stays pending, as at a walker
     * stop; with nothing owed it does nothing. A load (teardown) drops every plan. */
    { fresh();
      rsx_report_backend be = { fake_measure, fake_break, NULL, fake_draw_reads, fake_plan_ok };
      rsx_report_set_backend(&be);
      s_plan_ok = 1; s_reads_known = 1; s_reads_mask = 1u;
      rsx_state cons; bind_report_texture(&cons, 0x14080u);
      m(RSX_M_SET_CONTEXT_DMA_REPORT, RSX_DMA_HOST_BUFFER);
      m(RSX_M_CLEAR_REPORT_VALUE, 1); m(RSX_M_ZPASS_PIXEL_COUNT_ENABLE, 1);
      draw(7);
      m(RSX_M_GET_REPORT, (1u << 24) | 0x14080u);
      m(RSX_M_ZPASS_PIXEL_COUNT_ENABLE, 0);
      rsx_report_engine2d("2D engine");
      CHECK(rsx_report_pending() == 1 && s_measures == 0, "nothing owed: the 2D engine delivers nothing");
      rsx_report_begin(&cons);
      uint32_t first = 0;
      CHECK(rsx_report_unit_plans(&first) == 1u, "planned: owed");
      m(RSX_M_CLEAR_REPORT_VALUE, 1); m(RSX_M_ZPASS_PIXEL_COUNT_ENABLE, 1);
      draw(8);
      m(RSX_M_GET_REPORT, (1u << 24) | 0x140A0u);
      m(RSX_M_ZPASS_PIXEL_COUNT_ENABLE, 0);
      rsx_report_engine2d("2D engine");
      CHECK(rsx_report_pending() == 1 && rd(0x40414080u, 2) == 7u && s_measures == 1 && rd(0x404140A0u, 2) == 0u,
            "owed: written at the 2D engine (%u); the later report pending (%d)", rd(0x40414080u, 2),
            rsx_report_pending());
      bind_report_texture(&cons, 0x140A0u);
      rsx_report_begin(&cons);
      CHECK(rsx_report_unit_plans(&first) == 1u, "the later report's consumer: planned");
      rsx_report_ss_teardown();
      CHECK(rsx_report_unit_plans(NULL) == 0 && rsx_report_plan_info(first, NULL, NULL) == 0 && !rsx_report_pending(),
            "a load drops every plan and pending report"); }

    /* 22. REPORT_GPU_VERIFY's tables: the value the GPU composed is compared with the value the delivery
     * writes, whichever comes first. */
    { env("REPORT_GPU_VERIFY=1"); fresh();
      rsx_report_backend be = { fake_measure, fake_break, NULL, fake_draw_reads, fake_plan_ok };
      rsx_report_set_backend(&be);
      s_plan_ok = 1; s_reads_known = 1; s_reads_mask = 1u;
      rsx_state cons; bind_report_texture(&cons, 0x14080u);
      m(RSX_M_SET_CONTEXT_DMA_REPORT, RSX_DMA_HOST_BUFFER);
      for (int k = 0; k < 2; k++) {
          m(RSX_M_CLEAR_REPORT_VALUE, 1); m(RSX_M_ZPASS_PIXEL_COUNT_ENABLE, 1);
          draw(40u + (uint32_t)k);
          m(RSX_M_GET_REPORT, (1u << 24) | (0x14080u + 16u * (uint32_t)k));
          m(RSX_M_ZPASS_PIXEL_COUNT_ENABLE, 0);
      }
      rsx_report_begin(&cons);
      uint32_t first = 0, v = 0;
      rsx_rplan_row rows[4]; uint32_t ea = 0, fmt = 0;
      CHECK(rsx_report_unit_plans(&first) == 1u && rsx_report_plan_rows(first, rows, &ea, &fmt) == 2, "planned");
      CHECK(rsx_report_seq_value(rows[0].seq, &v) == 1 && v == 0u, "pending, nothing measured yet: %u", v);
      fake_measure(NULL, 0xFFFFFFFFu);                    /* the list ran: counts collected */
      CHECK(rsx_report_seq_value(rows[0].seq, &v) == 1 && v == 40u, "pending, collected: %u", v);
      rsx_report_verify_gpu_value(rows[0].seq, 40u);      /* composed right */
      rsx_report_verify_gpu_value(rows[1].seq, 99u);      /* composed wrong */
      unsigned long long cmp = 0, bad = 0;
      rsx_report_verify_counts(&cmp, &bad);
      CHECK(cmp == 0 && bad == 0, "nothing delivered yet: nothing compared");
      rsx_report_sync("label");
      rsx_report_verify_counts(&cmp, &bad);
      CHECK(cmp == 2 && bad == 1, "at the delivery: 2 compared, 1 differs (%llu, %llu)", cmp, bad);
      CHECK(rsx_report_seq_value(rows[1].seq, &v) == 2 && v == 41u, "delivered: the written value %u", v);
      rsx_report_verify_gpu_value(rows[1].seq, 41u);      /* a later compose of a delivered report */
      rsx_report_verify_counts(&cmp, &bad);
      CHECK(cmp == 3 && bad == 1, "after the delivery: compared at once (%llu, %llu)", cmp, bad);
      env("REPORT_GPU_VERIFY=0"); }

    /* 23. PF6 review: plan_ok is asked with the unit and the texture's address; a violation stops NEW plans only
     * -- a live plan still learns its report's value at the delivery, owed reports still land at the 2D engine,
     * a new consumer delivers as before; rsx_report_deliver_complete writes the prefix whose draws are all
     * collected, without a measurement. */
    { fresh();
      rsx_report_backend be = { fake_measure, fake_break, NULL, fake_draw_reads, fake_plan_ok };
      rsx_report_set_backend(&be);
      s_plan_ok = 1; s_reads_known = 1; s_reads_mask = 1u;
      rsx_state cons; bind_report_texture(&cons, 0x14080u);
      m(RSX_M_SET_CONTEXT_DMA_REPORT, RSX_DMA_HOST_BUFFER);
      m(RSX_M_CLEAR_REPORT_VALUE, 1); m(RSX_M_ZPASS_PIXEL_COUNT_ENABLE, 1);
      draw(31);
      m(RSX_M_GET_REPORT, (1u << 24) | 0x14080u);
      m(RSX_M_ZPASS_PIXEL_COUNT_ENABLE, 0);
      rsx_report_begin(&cons);
      uint32_t first = 0;
      CHECK(rsx_report_unit_plans(&first) == 1u && s_plan_ok_unit == 0 && s_plan_ok_ea == 0x40414080u,
            "plan_ok asked for unit 0 at the texture's address (%d, 0x%08X)", s_plan_ok_unit, s_plan_ok_ea);
      rsx_report_plan_violation("test");
      rsx_report_engine2d("2D engine");
      CHECK(rsx_report_pending() == 0 && rd(0x40414080u, 2) == 31u, "after a violation: the owed report still lands at"
            " the 2D engine (%u)", rd(0x40414080u, 2));
      rsx_rplan_row rows[4]; uint32_t ea = 0, fmt = 0;
      CHECK(rsx_report_plan_rows(first, rows, &ea, &fmt) == 2 && rows[0].mode == 1 && rows[0].w[2] == 31u,
            "after a violation: the live plan carries the written value");
      m(RSX_M_CLEAR_REPORT_VALUE, 1); m(RSX_M_ZPASS_PIXEL_COUNT_ENABLE, 1);
      draw(5);
      m(RSX_M_GET_REPORT, (1u << 24) | 0x14080u);
      m(RSX_M_ZPASS_PIXEL_COUNT_ENABLE, 0);
      const int m0 = s_measures;
      rsx_report_begin(&cons);
      CHECK(rsx_report_unit_plans(NULL) == 0 && rsx_report_pending() == 0 && s_measures == m0 + 1 &&
            rd(0x40414080u, 2) == 5u, "after a violation: a new consumer delivers as before");
      /* deliver_complete: A's draw collected, B's not yet run */
      m(RSX_M_CLEAR_REPORT_VALUE, 1); m(RSX_M_ZPASS_PIXEL_COUNT_ENABLE, 1);
      draw(7);
      m(RSX_M_GET_REPORT, (1u << 24) | 0x14100u);                  /* A */
      m(RSX_M_ZPASS_PIXEL_COUNT_ENABLE, 0);
      fake_measure(NULL, 0xFFFFFFFFu);                             /* A's list ran */
      m(RSX_M_CLEAR_REPORT_VALUE, 1); m(RSX_M_ZPASS_PIXEL_COUNT_ENABLE, 1);
      draw(9);
      m(RSX_M_GET_REPORT, (1u << 24) | 0x14110u);                  /* B */
      m(RSX_M_ZPASS_PIXEL_COUNT_ENABLE, 0);
      const int m1 = s_measures;
      CHECK(rsx_report_pending_overlap(0x40414100u, 32u) && !rsx_report_pending_overlap(0x40414120u, 16u),
            "pending_overlap");
      CHECK(rsx_report_deliver_complete(s_draws[s_ndraws - 1].seg, "test") == 1 && rsx_report_pending() == 1 &&
            s_measures == m1 && rd(0x40414100u, 2) == 7u && rd(0x40414110u, 2) == 0u,
            "deliver_complete: A written without a measurement, B (its draw not run) pending");
      rsx_report_sync("label");
      CHECK(rsx_report_pending() == 0 && rd(0x40414110u, 2) == 9u, "B at the label: %u", rd(0x40414110u, 2)); }

    CHECK(s_bad_access == 0, "no access outside the fake windows (%u)", s_bad_access);
    printf("test_rsx_report: %d passed, %d failed\n", s_pass, s_fail);
    return s_fail ? 1 : 0;
}
