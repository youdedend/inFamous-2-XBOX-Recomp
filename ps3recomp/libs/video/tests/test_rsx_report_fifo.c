/*
 * ps3recomp - reports through the method decoder (rsx_commands.c + rsx_report.c):
 * the hooks in rsx_process_method, SET_BEGIN_END and the draw methods.
 *
 *   A  inFamous 2's query pair as the FIFO carries it (0x1A8 = 0xFEED0001,
 *      CLEAR_REPORT_VALUE 1, ZPASS enable, an immediate-mode box, GET_REPORT,
 *      ZPASS disable), then the consumer: texture unit 0 set to the records
 *      (TEXTURE_OFFSET/FORMAT/CONTROL0/IMAGE_RECT/CONTROL3 as func_00131924
 *      builds them) and a BEGIN -- the records are in memory before the draw.
 *   B  a back-end label write (0x1D6C/0x1D70) and SET_REFERENCE deliver the
 *      reports before them.
 *   C  RENDER_ENABLE 0x02000000 | offset drops the draws (immediate-mode and
 *      DRAW_ARRAYS) while that report is 0; 0x01000000 draws again.
 *   D  INVALIDATE_TEXTURE_CACHE (0x1FD8) moves the texture-cache epoch.
 * The backend counts each draw as (vertex count x 10) samples.
 *
 * Build (clang-cl, from libs/video/tests):
 *   clang-cl -O2 -msse4.1 -I.. -I../../../include test_rsx_report_fifo.c ../rsx_commands.c
 *            ../rsx_vertex_fetch.c ../rsx_report.c -Fe:test_rsx_report_fifo.exe
 */
#include "rsx_commands.h"
#include "rsx_report.h"

#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

/* --- the runtime pieces rsx_commands.c / rsx_report.c link against --------- */
uint8_t* vm_base;
uint32_t ppu_hle_inject_base = 0x20000000u;
void ps3_ms(const char* key) { (void)key; }
#define MEM 0x00400000u                   /* host-backed EAs [0, 4 MB) */
#define EA_IO 0x00100000u                 /* IO offset 0 */
#define EA_LOCAL 0x00300000u              /* RSX local memory (imm scratch etc.) */
static uint8_t* p8(uint64_t a) { a &= 0xFFFFFFFFu; return a + 4 <= MEM ? vm_base + a : NULL; }
void vm_write32(uint64_t a, uint32_t v)
{
    uint8_t* p = p8(a);
    if (p) { p[0] = (uint8_t)(v >> 24); p[1] = (uint8_t)(v >> 16); p[2] = (uint8_t)(v >> 8); p[3] = (uint8_t)v; }
}
uint32_t vm_read32(uint64_t a)
{
    const uint8_t* p = p8(a);
    return p ? ((uint32_t)p[0] << 24) | ((uint32_t)p[1] << 16) | ((uint32_t)p[2] << 8) | p[3] : 0u;
}
u32 cellGcmResolveIO(u32 io) { return io < 0x100000u ? EA_IO + io : 0u; }
u32 cellGcmResolveLocated(int local, u32 off) { return local ? EA_LOCAL + (off & 0xFFFFFu) : cellGcmResolveIO(off); }
u32 cellGcmResolveOffset(u32 off) { return cellGcmResolveLocated(1, off); }
/* WAIT_EVENTS (runtime/syscalls/wait_events.h): rsx_commands.c's label writes
 * call wev_note; off here. Unused where rsx_commands.c predates it. */
volatile uint32_t g_wev_on, g_wev_any;
void wev_poke(uint32_t src, uint32_t ea, uint32_t size) { (void)src; (void)ea; (void)size; }

static int s_pass, s_fail;
#define CHECK(c, ...) do { if (c) s_pass++; else { s_fail++; printf("[FAIL] line %d: ", __LINE__); \
                           printf(__VA_ARGS__); printf("\n"); } } while (0)

/* --- the backend: records each draw's segment; measure "runs" them --------- */
typedef struct { uint32_t seg; uint64_t samples; int done; } Rec;
static Rec s_rec[64]; static int s_nrec, s_ndraws, s_measures;
static void be_draw_arrays(void* ud, u32 prim, u32 first, u32 count)
{
    (void)ud; (void)prim; (void)first;
    s_ndraws++;
    const uint32_t seg = rsx_report_draw_tag();          /* as vp_record_cb does */
    if (seg && s_nrec < 64) { s_rec[s_nrec].seg = seg; s_rec[s_nrec].samples = (uint64_t)count * 10u;
                              s_rec[s_nrec].done = 0; s_nrec++; }
}
static int be_measure(void* ud, uint32_t seg_hi)
{
    (void)ud; s_measures++;
    for (int i = 0; i < s_nrec; i++)
        if (!s_rec[i].done && s_rec[i].seg <= seg_hi) { rsx_report_add_samples(s_rec[i].seg, s_rec[i].samples); s_rec[i].done = 1; }
    return 1;
}

static rsx_backend g_be;
static rsx_state   g_state;
static void m(u32 method, u32 data) { rsx_process_method(&g_state, method, data); }
static u32 fbits(float f) { u32 u; memcpy(&u, &f, 4); return u; }

/* An immediate-mode primitive of n vertices (SET_VERTEX_DATA4F_M attribute 0). */
static void imm_box(int n)
{
    m(0x1808u, 5u);                                       /* BEGIN triangles */
    for (int v = 0; v < n; v++)
        for (int w = 0; w < 4; w++) m(0x1C00u + 4u * (u32)w, fbits((float)(v + w)));
    m(0x1808u, 0u);                                       /* END: the draw */
}
static void query(u32 offset, int n)                       /* func_00131A80 */
{
    m(0x17C8u, 1u); m(0x17CCu, 1u);
    imm_box(n);
    m(0x1800u, (1u << 24) | offset);
    m(0x17CCu, 0u);
}

int main(void)
{
    vm_base = (uint8_t*)calloc(1, MEM);
#ifdef _WIN32
    _putenv("REPORT_LOG=0");
#else
    putenv((char*)"REPORT_LOG=0");
#endif
    rsx_state_init(&g_state);
    g_be.draw_arrays = be_draw_arrays;
    rsx_set_backend(&g_be);
    rsx_report_reset();
    { rsx_report_backend rb = { be_measure, NULL, NULL }; rsx_report_set_backend(&rb); }

    /* A */
    m(0x01A8u, 0xFEED0001u);
    query(0x14080u, 36);
    query(0x14090u, 12);
    CHECK(s_ndraws == 2 && s_nrec == 2, "two counted draws (%d, %d)", s_ndraws, s_nrec);
    CHECK(rsx_report_pending() == 2 && vm_read32(EA_IO + 0x14088u) == 0u, "pending, memory untouched");
    m(0x1A00u, 0x14080u);                                 /* unit 0: offset */
    m(0x1A04u, 0x0001F52Au);                              /* format: main, Y16_X16 | LN | UN */
    m(0x1A0Cu, 0x80078000u);                              /* control0: enabled */
    m(0x1A18u, (4u << 16) | 2u);                          /* image rect 4x2 */
    m(0x1840u, (1u << 20) | 16u);                         /* control3: pitch 16 */
    m(0x1808u, 5u);                                       /* the consumer's BEGIN */
    CHECK(rsx_report_pending() == 0 && s_measures == 1, "consumer BEGIN delivered both (measures %d)", s_measures);
    CHECK(vm_read32(EA_IO + 0x14088u) == 360u && vm_read32(EA_IO + 0x14098u) == 120u,
          "values %u / %u, want 360 / 120", vm_read32(EA_IO + 0x14088u), vm_read32(EA_IO + 0x14098u));
    m(0x1808u, 0u);
    m(0x1A0Cu, 0u);                                       /* unit 0 off again */

    /* B */
    query(0x200u, 3);
    CHECK(rsx_report_pending() == 1, "pending before the label");
    m(0x1D6Cu, 0x40u); m(0x1D70u, 1u);                    /* back-end label */
    CHECK(rsx_report_pending() == 0 && vm_read32(EA_IO + 0x208u) == 30u, "label write delivered (%u)",
          vm_read32(EA_IO + 0x208u));
    query(0x210u, 6);
    m(0x0050u, 7u);                                       /* SET_REFERENCE */
    CHECK(rsx_report_pending() == 0 && vm_read32(EA_IO + 0x218u) == 60u, "reference delivered");

    /* C */
    m(0x17C8u, 1u); m(0x17CCu, 1u);
    m(0x1800u, (1u << 24) | 0x300u);                      /* nothing drawn: 0 */
    m(0x17CCu, 0u);
    m(0x1E98u, 0x02000000u | 0x300u);
    const int before = s_ndraws;
    imm_box(3);
    m(0x1808u, 5u); m(0x1814u, (2u << 24) | 0u); m(0x1808u, 0u);   /* DRAW_ARRAYS 3 */
    CHECK(s_ndraws == before, "RENDER_ENABLE on a 0 report: draws dropped (%d)", s_ndraws - before);
    m(0x1E98u, 0x01000000u);
    imm_box(3);
    CHECK(s_ndraws == before + 1, "RENDER_ENABLE 0x01000000: drawn");

    /* D */
    { const u32 e = rsx_report_tex_epoch(); m(0x1FD8u, 1u);
      CHECK(rsx_report_tex_epoch() == e + 1u, "0x1FD8 epoch"); }

    printf("test_rsx_report_fifo: %d passed, %d failed\n", s_pass, s_fail);
    return s_fail ? 1 : 0;
}
