/*
 * ps3recomp - immediate-mode (SET_VERTEX_DATA* inside BEGIN/END) assembly test
 *
 * What a backend's draw_arrays is handed for an immediate-mode primitive, read
 * back the way the D3D12 VCOMPACT path reads it (rsx_vfetch_plan_init +
 * rsx_vfetch_convert) and the way the per-attribute path does
 * (rsx_fetch_attrib):
 *
 *   A  a 12-vertex fan around the screen centre whose per-vertex weight goes
 *      to attribute 8 with SET_VERTEX_DATA1F_M, position with DATA2F_M, while
 *      the guest still has an attribute-8 array enabled from an earlier draw
 *      (the shape of inFamous 2's depth-of-field composite);
 *   B  an attribute the primitive never pushes (register set with 4F before
 *      BEGIN) while its array is still enabled;
 *   C  DATA1F / DATA3F / DATA_SCALED4S as register writes;
 *   D  DATA3F position and DATA_SCALED4S attribute inside a primitive;
 *   E  the IMM_DIAG trace (rsx_imm_trace_current) of A;
 *   F  an attribute pushed after the vertex's attribute 0 (each vertex takes
 *      the previous one's value; IMM_DIAG's late mask flags it).
 *
 * IMM_FIX (rsx_commands.h) selects the behaviour under test; the expectations
 * follow it, so the same binary checks the fix (default) and documents the old
 * behaviour (IMM_FIX=0). Built against a rsx_commands.h without the fix it
 * checks the old behaviour. run: test_rsx_imm.exe; IMM_FIX=0 test_rsx_imm.exe;
 * IMM_DIAG=1 test_rsx_imm.exe.
 *
 * Build (clang-cl, from libs/video/tests):
 *   clang-cl -O2 -msse4.1 -I.. -I../../../include test_rsx_imm.c ../rsx_commands.c
 *            ../rsx_vertex_fetch.c ../rsx_report.c -Fe:test_rsx_imm.exe
 */
#include "rsx_commands.h"
#include "rsx_vertex_fetch.h"

#include <math.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

/* --- the runtime pieces rsx_commands.c / rsx_vertex_fetch.c link against --- */
uint8_t* vm_base;
uint32_t ppu_hle_inject_base = 0x20000000u;
void ps3_ms(const char* key) { (void)key; }
void vm_write32(uint32_t a, uint32_t v) { (void)a; (void)v; }
/* rsx_report.c (reports; this test issues none) */
uint32_t vm_read32(uint64_t a) { (void)a; return 0; }
u32 cellGcmResolveIO(u32 offset) { (void)offset; return 0; }
/* Two windows of "local memory": the immediate-mode scratch block at the top
 * of 256 MB and a stale vertex array at 0x02000000. Linear inside each 1 MB
 * page, as rsx_vf_linear requires. */
#define EA_SCRATCH 0x00100000u
#define EA_STALE   0x00200000u
#define OFF_STALE  0x02000000u
u32 cellGcmResolveLocated(int location, u32 offset)
{
    if (location == 1 && offset >= 0x0FF00000u && offset < 0x10000000u) return EA_SCRATCH + (offset - 0x0FF00000u);
    if (location == 1 && offset >= OFF_STALE && offset < OFF_STALE + 0x100000u) return EA_STALE + (offset - OFF_STALE);
    return 0x00080000u;   /* anything else: a zero page */
}
u32 cellGcmResolveOffset(u32 offset) { return cellGcmResolveLocated(1, offset & 0x7FFFFFFFu); }

static int failures;
#define CHECK(cond, ...) do { if (!(cond)) { failures++; printf("[FAIL] "); printf(__VA_ARGS__); printf("\n"); } } while (0)

/* --- recording backend ---------------------------------------------------- */
static const rsx_state* g_st;
static int   g_calls;
static u32   g_prim, g_first, g_count;
static float g_plan[64][2][4];
static float g_ref[64][16][4];
static int   g_have_trace;
#ifdef RSX_IMM_TRACE_WORDS
static rsx_imm_trace g_tr;
#endif
static u32 g_mask = 0x0101u;     /* the attributes the "vertex program" reads */

static void rb_set_vertex_attribs(void* ud, const rsx_state* s) { (void)ud; g_st = s; }
static void rb_draw_arrays(void* ud, u32 prim, u32 first, u32 count)
{
    (void)ud;
    g_calls++; g_prim = prim; g_first = first; g_count = count;
    if (!g_st || count > 64) return;
    /* VCOMPACT: a plan over the VS inputs, converted to float4 slots */
    rsx_vfetch_plan p;
    rsx_vfetch_plan_init(&p, g_st, g_mask, first, first + count - 1u);
    float out[64][2][4];
    rsx_vfetch_convert(&p, NULL, first, count, out, (u32)sizeof out[0]);
    memcpy(g_plan, out, sizeof out);
    /* per-attribute reference */
    for (u32 v = 0; v < count; v++)
        for (int a = 0; a < 16; a++) rsx_fetch_attrib(g_st, a, first + v, g_ref[v][a]);
    g_have_trace = 0;
#ifdef RSX_IMM_TRACE_WORDS
    const rsx_imm_trace* t = rsx_imm_trace_current();
    if (t) { g_tr = *t; g_have_trace = 1; }
#endif
}

static rsx_backend g_be;
static rsx_state   g_state;

static void m(u32 method, u32 data) { rsx_process_method(&g_state, method, data); }
static u32 fbits(float f) { u32 u; memcpy(&u, &f, 4); return u; }
static int feq(float a, float b) { return fabsf(a - b) <= 1e-6f * (1.0f + fabsf(b)); }

#define M_BEGIN_END   0x1808u
#define M_FMT(i)      (0x1740u + 4u * (i))
#define M_OFF(i)      (0x1680u + 4u * (i))
#define M_2F(i, w)    (0x1880u + 8u * (i) + 4u * (w))
#define M_4F(i, w)    (0x1C00u + 16u * (i) + 4u * (w))
#define M_1F(i)       (0x1E40u + 4u * (i))
#define M_3F(i, w)    (0x1500u + 16u * (i) + 4u * (w))
#define M_S4S(i, w)   (0x0A80u + 8u * (i) + 4u * (w))

static void be32f(u8* p, float f) { u32 u = fbits(f); p[0] = (u8)(u >> 24); p[1] = (u8)(u >> 16); p[2] = (u8)(u >> 8); p[3] = (u8)u; }

/* attribute 8 left on a float2 array of 16 elements at OFF_STALE, as an
 * earlier mesh's texcoords would be: element k = (3 + k, 10 + k) */
static void enable_stale_attr8(void)
{
    for (int k = 0; k < 16; k++) {
        be32f(vm_base + EA_STALE + 8u * (u32)k + 0, 3.0f + (float)k);
        be32f(vm_base + EA_STALE + 8u * (u32)k + 4, 10.0f + (float)k);
    }
    m(M_FMT(8), 0x2u | (2u << 4) | (8u << 8));   /* float32 x2, stride 8 */
    m(M_OFF(8), OFF_STALE);                       /* bit 31 clear: local   */
}

int main(void)
{
    vm_base = (uint8_t*)calloc(1, 0x00400000u);
    if (!vm_base) return 2;
    rsx_state_init(&g_state);
    g_be.set_vertex_attribs = rb_set_vertex_attribs;
    g_be.draw_arrays = rb_draw_arrays;
    rsx_set_backend(&g_be);
#ifdef RSX_IMM_TRACE_WORDS
    const int fix = rsx_imm_fix();
#else
    const int fix = 0;           /* built against the header without the fix */
#endif
    const int diag = getenv("IMM_DIAG") != NULL;
    printf("IMM_FIX=%d IMM_DIAG=%d\n", fix, diag);

    /* ---- A: the depth-of-field fan ----------------------------------- */
    {
        static const float X[5] = { 640, 0, 1280, 1280, 0 }, Y[5] = { 360, 0, 0, 720, 720 };
        static const float W[5] = { 0.0f, 0.75f, 0.75f, 0.75f, 0.75f };   /* centre sharp, corners blurred */
        static const int tri[12] = { 0, 1, 2,  0, 2, 3,  0, 3, 4,  0, 4, 1 };
        enable_stale_attr8();
        m(M_FMT(0), 0x2u | (3u << 4) | (12u << 8));  /* attribute 0 also left on an array */
        m(M_OFF(0), OFF_STALE + 0x1000u);
        g_calls = 0;
        m(M_BEGIN_END, 5);
        for (int v = 0; v < 12; v++) {
            const int c = tri[v];
            m(M_1F(8), fbits(W[c]));                  /* weight first, then the position */
            m(M_2F(0, 0), fbits(X[c]));
            m(M_2F(0, 1), fbits(Y[c]));
        }
        m(M_BEGIN_END, 0);
        CHECK(g_calls == 1, "A: one draw_arrays (got %d)", g_calls);
        CHECK(g_prim == 5 && g_first == 0 && g_count == 12, "A: prim 5 first 0 count 12 (got %u %u %u)", g_prim, g_first, g_count);
        int bad_pos = 0, bad_w = 0, mism = 0;
        for (int v = 0; v < 12 && g_count == 12; v++) {
            const int c = tri[v];
            const float* p0 = g_plan[v][0]; const float* p8 = g_plan[v][1];
            if (!feq(p0[0], X[c]) || !feq(p0[1], Y[c]) || !feq(p0[2], 0) || !feq(p0[3], 1)) bad_pos++;
            float e8[4];
            if (fix & 1) { e8[0] = W[c]; e8[1] = 0; e8[2] = 0; e8[3] = 1; }
            else if (fix & 2) { e8[0] = 0; e8[1] = 0; e8[2] = 0; e8[3] = 1; }   /* 1F dropped: the register */
            else {        /* old: 1F dropped, attribute 8 = stale array element v */
                e8[0] = 3.0f + (float)v; e8[1] = 10.0f + (float)v; e8[2] = 0; e8[3] = 1;
            }
            if (!feq(p8[0], e8[0]) || !feq(p8[1], e8[1]) || !feq(p8[2], e8[2]) || !feq(p8[3], e8[3])) {
                if (bad_w++ < 3) printf("  A v%d a8 got (%g %g %g %g) want (%g %g %g %g)\n", v,
                                        p8[0], p8[1], p8[2], p8[3], e8[0], e8[1], e8[2], e8[3]);
            }
            for (int k = 0; k < 4; k++) if (!feq(g_ref[v][0][k], p0[k]) || !feq(g_ref[v][8][k], p8[k])) mism++;
        }
        CHECK(!bad_pos, "A: positions of the fan (%d bad)", bad_pos);
        CHECK(!bad_w, "A: attribute 8 per vertex %s (%d bad)", (fix & 1) ? "= the pushed weights" :
          (fix & 2) ? "= the register (1F dropped)" : "= the stale array (old behaviour)", bad_w);
        CHECK(!mism, "A: VCOMPACT plan and rsx_fetch_attrib agree (%d lanes differ)", mism);
        /* E: the trace of this primitive */
#ifdef RSX_IMM_TRACE_WORDS
        if (diag) {
            CHECK(g_have_trace, "E: trace live during draw_arrays");
            if (g_have_trace) {
                CHECK(g_tr.primitive == 5 && g_tr.nverts == 12, "E: prim/nverts (%u/%u)", g_tr.primitive, g_tr.nverts);
                CHECK(g_tr.nwords_total == 36, "E: 36 vertex-data words seen (%u)", g_tr.nwords_total);
                CHECK(g_tr.ndropped == ((fix & 1) ? 0u : 12u), "E: dropped words %u", g_tr.ndropped);
                CHECK(g_tr.pushed_mask == ((fix & 1) ? 0x0101u : 0x0001u), "E: pushed 0x%X", g_tr.pushed_mask);
                CHECK(g_tr.stale_mask == ((fix & 1) ? 0u : 0x0100u), "E: stale 0x%X", g_tr.stale_mask);
                CHECK(g_tr.guest_arrays[8].offset == OFF_STALE, "E: guest array of a8 recorded");
                CHECK(g_tr.verts && feq(g_tr.verts[1][0][0], 0.0f) && feq(g_tr.verts[2][0][0], 1280.0f), "E: register snapshots");
                if (g_tr.nwords) CHECK(g_tr.method[0] == M_1F(8) && g_tr.dropped[0] == ((fix & 1) ? 0 : 1),
                                       "E: first word 0x%04X dropped=%u", g_tr.method[0], g_tr.dropped[0]);
                CHECK(g_tr.late_mask == 0, "E: no attribute written after the last vertex (late 0x%X)", g_tr.late_mask);
            }
        } else
            CHECK(!g_have_trace, "E: no trace without IMM_DIAG");
#endif
    }

    /* ---- B: attribute never pushed, array still enabled ------------------ */
    {
        enable_stale_attr8();
        m(M_4F(8, 0), fbits(0.25f)); m(M_4F(8, 1), 0); m(M_4F(8, 2), 0); m(M_4F(8, 3), fbits(1.0f));
        g_calls = 0;
        m(M_BEGIN_END, 5);
        for (int v = 0; v < 3; v++) { m(M_2F(0, 0), fbits(10.0f * (float)v)); m(M_2F(0, 1), fbits(5.0f)); }
        m(M_BEGIN_END, 0);
        CHECK(g_calls == 1 && g_count == 3, "B: one 3-vertex draw");
        int bad = 0;
        for (int v = 0; v < 3; v++) {
            const float* p8 = g_plan[v][1];
            const float want = (fix & 2) ? 0.25f : 3.0f + (float)v;
            if (!feq(p8[0], want)) { bad++; printf("  B v%d a8.x got %g want %g\n", v, p8[0], want); }
        }
        CHECK(!bad, "B: unpushed attribute 8 reads %s", (fix & 2) ? "the register" : "the stale array (old behaviour)");
        /* the guest's array state is back after the draw */
        CHECK(g_state.vertex_attribs[8].enabled && g_state.vertex_attribs[8].offset == OFF_STALE,
              "B: guest array state restored after the flush");
    }

    /* ---- C: register writes with 1F / 3F / SCALED4S ---------------------- */
    {
        m(M_1F(3), fbits(2.5f));
        m(M_3F(5, 0), fbits(1.0f)); m(M_3F(5, 1), fbits(2.0f)); m(M_3F(5, 2), fbits(3.0f));
        m(M_S4S(6, 0), (u32)(u16)16384 | ((u32)(u16)(s16)-32767 << 16));
        m(M_S4S(6, 1), 0u | ((u32)(u16)32767 << 16));
        const float* r3 = g_state.vertex_data4f[3];
        const float* r5 = g_state.vertex_data4f[5];
        const float* r6 = g_state.vertex_data4f[6];
        if (fix & 1) {
            CHECK(feq(r3[0], 2.5f) && feq(r3[1], 0) && feq(r3[2], 0) && feq(r3[3], 1), "C: 1F register (%g %g %g %g)", r3[0], r3[1], r3[2], r3[3]);
            CHECK(feq(r5[0], 1) && feq(r5[1], 2) && feq(r5[2], 3) && feq(r5[3], 1), "C: 3F register (%g %g %g %g)", r5[0], r5[1], r5[2], r5[3]);
            CHECK(feq(r6[0], 16384.0f / 32767.0f) && feq(r6[1], -1) && feq(r6[2], 0) && feq(r6[3], 1),
                  "C: SCALED4S register (%g %g %g %g)", r6[0], r6[1], r6[2], r6[3]);
        } else {
            CHECK(feq(r3[0], 0) && feq(r5[0], 0) && feq(r6[0], 0), "C: undecoded (old behaviour)");
        }
    }

    /* ---- D: DATA3F position, SCALED4S attribute inside a primitive ------- */
    {
        g_mask = 0x0005u;          /* a0 + a2 */
        m(M_FMT(8), 0); m(M_FMT(0), 0);   /* no arrays left over */
        g_calls = 0;
        m(M_BEGIN_END, 5);
        for (int v = 0; v < 3; v++) {
            m(M_S4S(2, 0), (u32)(u16)(s16)(v * 1000) | ((u32)(u16)(s16)-1000 << 16));
            m(M_S4S(2, 1), 0u | ((u32)(u16)32767 << 16));
            m(M_3F(0, 0), fbits((float)v)); m(M_3F(0, 1), fbits(2.0f)); m(M_3F(0, 2), fbits(0.5f));
        }
        m(M_BEGIN_END, 0);
        if (fix & 1) {
            CHECK(g_calls == 1 && g_count == 3, "D: 3F position emits 3 vertices (calls %d count %u)", g_calls, g_count);
            int bad = 0;
            for (int v = 0; v < 3 && g_count == 3; v++) {
                const float* p0 = g_plan[v][0]; const float* p2 = g_plan[v][1];
                if (!feq(p0[0], (float)v) || !feq(p0[1], 2) || !feq(p0[2], 0.5f) || !feq(p0[3], 1)) bad++;
                if (!feq(p2[0], (float)(v * 1000) / 32767.0f) || !feq(p2[1], -1000.0f / 32767.0f) ||
                    !feq(p2[2], 0) || !feq(p2[3], 1)) bad++;
            }
            CHECK(!bad, "D: 3F position + SCALED4S attribute per vertex (%d bad)", bad);
        } else
            CHECK(g_calls == 0, "D: 3F position emits nothing (old behaviour)");
        g_mask = 0x0101u;
    }

    /* ---- F: attribute pushed AFTER the vertex's attribute 0 --------------- */
    /* The snapshot at the attribute-0 write gives each vertex the value the
     * attribute had BEFORE it -- the previous vertex's. IMM_DIAG flags it. */
    {
        m(M_4F(8, 0), fbits(-7.0f)); m(M_4F(8, 1), 0); m(M_4F(8, 2), 0); m(M_4F(8, 3), fbits(1.0f));
        g_calls = 0;
        m(M_BEGIN_END, 5);
        for (int v = 0; v < 3; v++) {
            m(M_2F(0, 0), fbits((float)v)); m(M_2F(0, 1), fbits(1.0f));
            m(M_4F(8, 0), fbits(0.5f * (float)v)); m(M_4F(8, 1), 0); m(M_4F(8, 2), 0); m(M_4F(8, 3), fbits(1.0f));
        }
        m(M_BEGIN_END, 0);
        CHECK(g_calls == 1 && g_count == 3, "F: one 3-vertex draw");
        for (int v = 0; v < 3 && g_count == 3; v++) {
            const float want = v ? 0.5f * (float)(v - 1) : -7.0f;   /* the previous vertex's value */
            CHECK(feq(g_plan[v][1][0], want), "F: v%d a8.x %g (snapshot) want %g", v, g_plan[v][1][0], want);
        }
#ifdef RSX_IMM_TRACE_WORDS
        if (diag && g_have_trace)
            CHECK(g_tr.late_mask == 0x0100u, "F: late mask 0x%X (want 0x100)", g_tr.late_mask);
#endif
    }

    printf("%s (%d failure%s)\n", failures ? "FAILED" : "PASSED", failures, failures == 1 ? "" : "s");
    free(vm_base);
    return failures ? 1 : 0;
}
