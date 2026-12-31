/*
 * ps3recomp - internal resolution scaling, the pure parts (CPU only):
 * libs/video/rsx_res_scale.h (guest <-> host geometry, pick, seed upscale,
 * factor parsing / clamping, occlusion-count normalisation), the classifier
 * libs/video/rsx_res_class.h, and the census module libs/video/rsx_res_census.c
 * fed a synthetic gate-like frame (no game data: offsets and sizes only).
 *
 *   clang-cl /nologo /O2 /W3 -I libs\video libs\video\tests\test_res_scale.c libs\video\rsx_res_census.c /Fe:t.exe && t.exe
 *   cc -O2 -I libs/video libs/video/tests/test_res_scale.c libs/video/rsx_res_census.c -lm -o /tmp/t && /tmp/t
 *
 *   identity.*   factor 1 is the identity, bit for bit, against rsx_raster.h
 *                (host map, rects, pick, guest_of; 19k rects)
 *   own.*        host pixel ownership = the pixel-centre rule, edges monotone,
 *                surface edges exact, at 10 factor sets x 10 title sizes
 *   route.*      full-surface libgcm transforms take route 1 on the host frame
 *   scalevp.*    integer factors: the replay-time viewport scaling of a
 *                record's guest-frame map (rsx_rs_scale_vp) covers exactly
 *                the pixels of the record-time host map (rsx_rs_host_map) and
 *                keeps the baked epilogue lanes (route 1 and route 2)
 *   pick.*       x3 picks the exact 1x sample, x2 is +0.25 px (critique C5),
 *                pick then guest_of returns the guest pixel (seed round trip)
 *   clamp.*      factors < 1 clamp to 1 per axis (C13), 16384 limit
 *   parse.*      RES_SCALE values
 *   norm.*       occlusion counts normalised by kx * ky, non-zero stays >= 1
 *   class.*      the classifier on a synthetic frame: union over op binding
 *                graphs (C8: 0xF770000 at 512x288 joins the particles' class),
 *                zeta nodes keyed by bound size (256^2 reflection vs 512x288),
 *                shadow by depth-mode reads, post, tiny, isotropic factors
 *   census.*     the census module runs on synthetic ops without crashing and
 *                its report names the keys (smoke test; prints the report)
 *   edge.*       the Edge Geometry viewport rewrite (RSX_RES_EDGECULL): which
 *                128-byte blocks match, the scale and flavor rewrites at x2 /
 *                x3 / x4, what is left alone (other sizes, MSAA, offsets, k 1,
 *                mode off, a scissor the u16 fields cannot hold), parsing
 */
#include <stdio.h>
#include <string.h>
#include <stdlib.h>
#include "rsx_res_scale.h"
#include "rsx_res_class.h"
#include "rsx_res_census.h"

static int g_fail, g_pass;
#define CHECK(c, ...) do { if (c) g_pass++; else { g_fail++; if (g_fail < 40) { printf("FAIL %s:%d: ", __FILE__, __LINE__); printf(__VA_ARGS__); printf("\n"); } } } while (0)

typedef struct { const char* name; double sx, sy; } Factor;
static const Factor k_factors[] = {
    { "native 64:27 2560x1080", 2560.0 / 1280, 1080.0 / 720 },
    { "window 1707x720",        1707.0 / 1280, 720.0 / 720 },
    { "native 16:9 1920x1080",  1920.0 / 1280, 1080.0 / 720 },
    { "x2",                     2.0, 2.0 },
    { "x3",                     3.0, 3.0 },
    { "x4",                     4.0, 4.0 },
    { "150% native 3840x1620",  3840.0 / 1280, 1620.0 / 720 },
    { "200% native 5120x2160",  5120.0 / 1280, 2160.0 / 720 },
    { "3440x1440 43:18",        3440.0 / 1280, 1440.0 / 720 },
    { "75% native 1920x810",    1920.0 / 1280, 810.0 / 720 },
};
typedef struct { unsigned w, h; } Surf;
static const Surf k_surfs[] = {   /* the title's gameplay surface sizes (design 2.1) */
    { 1280, 720 }, { 1280, 180 }, { 320, 180 }, { 160, 90 }, { 80, 45 },
    { 40, 22 }, { 20, 11 }, { 512, 288 }, { 256, 256 }, { 1024, 1024 },
};
#define NF (sizeof k_factors / sizeof *k_factors)
#define NS (sizeof k_surfs / sizeof *k_surfs)

static int same_f(const float* a, const float* b, int n) { return memcmp(a, b, sizeof(float) * (size_t)n) == 0; }

static void t_identity(void)
{
    rsx_rs_dims d = rsx_rs_surface(1280, 720, 1.0, 1.0);
    CHECK(rsx_rs_is_identity(&d), "identity.dims");
    unsigned n = 0, bad = 0;
    for (int x = -40; x <= 1300; x += 7)
        for (int w = 1; w <= 1320; w += 13) {
            int y = (x * 3) % 700, h = (w * 5) % 740 + 1;
            rsx_rect r = rsx_rect_xywh((unsigned)(x < 0 ? 0 : x), (unsigned)(y < 0 ? 0 : y), (unsigned)w, (unsigned)h);
            if (!rsx_rect_eq(r, rsx_rs_rect(r, &d))) bad++;
            float gs[2], go[2];
            rsx_raster_rect_xform((unsigned)(x < 0 ? 0 : x), (unsigned)(y < 0 ? 0 : y), (unsigned)w, (unsigned)h, gs, go);
            if (x < 0) go[0] = (float)x + gs[0];
            float vp0[4], k0[4], vp1[4], k1[4], vp2[4];
            int r0 = rsx_raster_host_map(gs[0], gs[1], go[0], go[1], 1280, 720, 0, vp0, k0);
            int r1 = rsx_rs_host_map(gs[0], gs[1], go[0], go[1], &d, 0, vp1, k1);
            if (r0 != r1 || !same_f(vp0, vp1, 4) || !same_f(k0, k1, 4)) bad++;
            if (!rsx_rs_scale_vp(vp0, 1, 1, vp2) || !same_f(vp0, vp2, 4)) bad++;    /* replay scaling at x1 */
            if (!rsx_rect_eq(r, rsx_rs_scale_rect(r, 1, 1))) bad++;
            n++;
        }
    CHECK(bad == 0, "identity.rects: %u of %u differ", bad, n);
    for (unsigned i = 0; i < 1280; i++)
        if (rsx_rs_pick(i, 1280, 1280) != i || rsx_rs_guest_of(i, 1280, 1280) != i) { CHECK(0, "identity.pick %u", i); break; }
    unsigned iw, ih;
    rsx_rs_internal_size(RSX_RS_PS3, 0, 0, 0, 1280, 720, 2560, 1080, &iw, &ih);
    CHECK(iw == 1280 && ih == 720, "identity.ps3 internal size %ux%u", iw, ih);
    CHECK(rsx_rs_norm_count(12345, 1) == 12345 && rsx_rs_norm_count(0, 1) == 0, "identity.norm");
    printf("[identity] %u rects: host map, rect, replay scaling, pick bitwise equal at factor 1\n", n);
}

static void t_ownership(void)
{
    unsigned bad = 0, checks = 0;
    for (size_t f = 0; f < NF; f++)
        for (size_t s = 0; s < NS; s++) {
            rsx_rs_dims d = rsx_rs_surface(k_surfs[s].w, k_surfs[s].h, k_factors[f].sx, k_factors[f].sy);
            for (int axis = 0; axis < 2; axis++) {
                unsigned gl = axis ? d.gh : d.gw, hl = axis ? d.hh : d.hw;
                checks++;
                if (rsx_rs_edge(0, gl, hl) != 0 || rsx_rs_edge((int)gl, gl, hl) != (int)hl) bad++;
                int prev = 0;
                for (unsigned g = 1; g <= gl; g++) { int e = rsx_rs_edge((int)g, gl, hl); if (e < prev) bad++; prev = e; }
                for (unsigned g0 = 0; g0 + 1 < gl; g0 += (gl / 7) + 1) {
                    unsigned g1 = g0 + 1 + (gl / 3); if (g1 > gl) g1 = gl;
                    int h0 = rsx_rs_edge((int)g0, gl, hl), h1 = rsx_rs_edge((int)g1, gl, hl);
                    for (unsigned i = 0; i < hl; i++) {
                        double c = ((double)i + 0.5) * (double)gl / (double)hl;
                        int own = (int)i >= h0 && (int)i < h1, want = c >= g0 && c < g1;
                        checks++;
                        if (own != want) bad++;
                    }
                }
                for (unsigned g = 0; g < gl; g++) {
                    unsigned p = rsx_rs_pick(g, gl, hl);
                    int a = rsx_rs_edge((int)g, gl, hl), b = rsx_rs_edge((int)g + 1, gl, hl);
                    checks++;
                    if (p >= hl || (b > a && ((int)p < a || (int)p >= b))) bad++;
                    /* seed round trip: the guest pixel of the picked texel is g */
                    if (rsx_rs_guest_of(p, gl, hl) != g) bad++;
                }
            }
        }
    CHECK(bad == 0, "own: %u of %u checks failed", bad, checks);
    printf("[own] %u ownership / partition / pick-span / seed round-trip checks\n", checks);
}

static void t_route(void)
{
    printf("[route] full-surface viewport host dims per factor (1280x720 1280x180 320x180 512x288 256x256 1024x1024):\n");
    for (size_t f = 0; f < NF; f++) {
        printf("    %-24s", k_factors[f].name);
        for (size_t s = 0; s < NS; s++) {
            rsx_rs_dims d = rsx_rs_surface(k_surfs[s].w, k_surfs[s].h, k_factors[f].sx, k_factors[f].sy);
            float gs[2], go[2], vp[4], k[4];
            rsx_raster_rect_xform(0, 0, d.gw, d.gh, gs, go);
            int route = rsx_rs_host_map(gs[0], gs[1], go[0], go[1], &d, 0, vp, k);
            int ok = route == RSX_RASTER_ROUTE_VIEWPORT && vp[0] == 0.0f && vp[1] == 0.0f &&
                     vp[2] == (float)d.hw && vp[3] == (float)d.hh && k[0] == 1.0f && k[1] == 1.0f;
            CHECK(ok, "route.%s %ux%u: route %d vp %g,%g %gx%g host %ux%u", k_factors[f].name, d.gw, d.gh, route,
                  vp[0], vp[1], vp[2], vp[3], d.hw, d.hh);
            if (s < 3 || s >= 7) printf(" %ux%u", d.hw, d.hh);
        }
        printf("\n");
    }
}

/* The pixels a D3D viewport vp (TopLeft, size) + epilogue lanes k cover for
 * the NDC square, per axis, by the pixel-centre rule: x_window = (ndc' + 1) *
 * W / 2 + X with ndc' = ndc * k0 + k2 (w = 1). */
static void covered(const float vp[4], const float k[4], rsx_rect* r)
{
    double xa = (-1.0 * k[0] + k[2] + 1.0) * vp[2] / 2.0 + vp[0], xb = (1.0 * k[0] + k[2] + 1.0) * vp[2] / 2.0 + vp[0];
    double ya = (1.0 - (1.0 * k[1] + k[3])) * vp[3] / 2.0 + vp[1], yb = (1.0 - (-1.0 * k[1] + k[3])) * vp[3] / 2.0 + vp[1];
    if (xa > xb) { double t = xa; xa = xb; xb = t; }
    if (ya > yb) { double t = ya; ya = yb; yb = t; }
    r->x0 = rsx_raster_centre_edge(xa); r->x1 = rsx_raster_centre_edge(xb);
    r->y0 = rsx_raster_centre_edge(ya); r->y1 = rsx_raster_centre_edge(yb);
}

static void t_scalevp(void)
{
    unsigned n = 0, bad = 0, r1 = 0, r2 = 0;
    for (unsigned k = 2; k <= 4; k++) {
        rsx_rs_dims d = rsx_rs_surface(1280, 720, (double)k, (double)k);
        CHECK(rsx_rs_is_integer(&d), "scalevp.integer x%u", k);
        for (int pass = 0; pass < 2; pass++)
            for (int x = -64; x < 1280; x += 37)
                for (int w = 2; w < 1400; w += 61) {
                    const int y = (x * 5 + 700) % 700, h = 2 + (w * 3) % 720;
                    float gs[2], go[2];
                    /* pass 0: libgcm integer rects (route 1); pass 1: a fractional
                     * transform or a forced epilogue (route 2) */
                    rsx_raster_rect_xform(0, (unsigned)y, (unsigned)w, (unsigned)h, gs, go);
                    go[0] = (float)x + gs[0];
                    if (pass) { gs[0] += 0.25f; go[1] += 0.375f; }
                    float vpg[4], kg[4], vph[4], kh[4], vps[4];
                    const int rg = rsx_raster_host_map(gs[0], gs[1], go[0], go[1], 1280, 720, pass, vpg, kg);
                    const int rh = rsx_rs_host_map(gs[0], gs[1], go[0], go[1], &d, pass, vph, kh);
                    rsx_rs_scale_vp(vpg, k, k, vps);
                    n++;
                    if (rg == RSX_RASTER_ROUTE_VIEWPORT) r1++; else r2++;
                    rsx_rect a, b;
                    covered(vps, kg, &a);   /* replay: guest-frame lanes on the scaled viewport */
                    covered(vph, kh, &b);   /* record at host size */
                    if (rg != rh || !rsx_rect_eq(a, b)) { bad++; if (bad < 4)
                        printf("  x%u pass %d x=%d w=%d: route %d/%d covers [%d,%d)x[%d,%d) vs [%d,%d)x[%d,%d)\n", k, pass,
                               x, w, rg, rh, a.x0, a.x1, a.y0, a.y1, b.x0, b.x1, b.y0, b.y1); }
                    /* the guest ownership rect times k is the host one */
                    const rsx_rect go_ = rsx_rect_xywh(x < 0 ? 0u : (unsigned)x, (unsigned)y, (unsigned)w, (unsigned)h);
                    if (!rsx_rect_eq(rsx_rs_scale_rect(go_, k, k), rsx_rs_rect(go_, &d))) bad++;
                }
    }
    CHECK(bad == 0, "scalevp: %u of %u transforms differ between replay scaling and the host map", bad, n);
    printf("[scalevp] x2..x4: %u transforms (%u route 1, %u route 2): replay scaling == record-time host map\n", n, r1, r2);
}

static void t_pick(void)
{
    unsigned bad3 = 0, bad2 = 0;
    for (unsigned i = 0; i < 1280; i++) {
        if (fabs(rsx_rs_pick_offset(i, 1280, 3840)) > 1e-12) bad3++;
        if (fabs(rsx_rs_pick_offset(i, 1280, 2560) - 0.25) > 1e-12) bad2++;
    }
    CHECK(bad3 == 0, "pick.x3 exact: %u off", bad3);
    CHECK(bad2 == 0, "pick.x2 +0.25: %u off", bad2);
    CHECK(rsx_rs_pick(0, 1280, 2560) == 1 && rsx_rs_pick(10, 1280, 2560) == 21, "pick.x2 = 2i+1");
    CHECK(rsx_rs_pick(0, 1280, 3840) == 1 && rsx_rs_pick(10, 1280, 3840) == 31, "pick.x3 = 3i+1");
    CHECK(rsx_rs_pick(0, 720, 1080) == 0 && rsx_rs_pick(1, 720, 1080) == 2 && rsx_rs_pick(2, 720, 1080) == 3,
          "pick.x1.5 0,2,3");
    double mx = 0.0;
    for (unsigned i = 0; i < 1280; i++) { double o = fabs(rsx_rs_pick_offset(i, 1280, 1707)); if (o > mx) mx = o; }
    CHECK(mx <= 0.375 + 1e-9, "pick.window 1707: max offset %g", mx);
    /* the shader's integer form floor((2i+1) * hw / (2 gw)) == the double form */
    unsigned badi = 0;
    for (unsigned hl = 1280; hl <= 5120; hl += 427)
        for (unsigned i = 0; i < 1280; i++) {
            unsigned p = (2u * i + 1u) * hl / (2u * 1280u); if (p > hl - 1u) p = hl - 1u;
            if (p != rsx_rs_pick(i, 1280, hl)) badi++;
        }
    CHECK(badi == 0, "pick.shader integer form: %u differ", badi);
    printf("[pick] x3 exact (0 px), x2 +0.25 px, window 1707x720 max %.3f px; shader form == pick\n", mx);
}

static void t_clamp_parse_norm(void)
{
    CHECK(rsx_rs_host_len(1280, 0.5) == 1280 && rsx_rs_host_len(720, 0.0) == 720, "clamp.below1");
    rsx_rs_dims d = rsx_rs_surface(1280, 720, 0.75, 2.0);
    CHECK(d.hw == 1280 && d.hh == 1440 && d.kx == 1.0 && d.ky == 2.0, "clamp.per-axis %ux%u", d.hw, d.hh);
    CHECK(rsx_rs_host_len(4096, 8.0) == 16384, "clamp.max");
    unsigned iw, ih;
    rsx_rs_internal_size(RSX_RS_PERCENT, 50, 0, 0, 1280, 720, 2560, 1080, &iw, &ih);
    CHECK(iw == 1280 && ih == 720, "clamp.50%% native -> guest %ux%u", iw, ih);
    rsx_rs_internal_size(RSX_RS_NATIVE, 0, 0, 0, 1280, 720, 1707, 720, &iw, &ih);
    CHECK(iw == 1707 && ih == 720, "clamp.native window %ux%u", iw, ih);
    rsx_rs_internal_size(RSX_RS_MULT, 4, 0, 0, 1280, 720, 2560, 1080, &iw, &ih);
    CHECK(iw == 5120 && ih == 2880, "internal.x4 %ux%u", iw, ih);
    int ok;
    CHECK(rsx_rs_parse_scale(NULL, &ok) == 0 && ok, "parse.unset");
    CHECK(rsx_rs_parse_scale("0", &ok) == 0 && ok && rsx_rs_parse_scale("ps3", &ok) == 0 && ok, "parse.0");
    CHECK(rsx_rs_parse_scale("1", &ok) == 1 && ok, "parse.1");
    CHECK(rsx_rs_parse_scale("2", &ok) == 2 && ok && rsx_rs_parse_scale("x3", &ok) == 3 && ok, "parse.2/x3");
    CHECK(rsx_rs_parse_scale("4", &ok) == 4 && ok, "parse.4");
    CHECK(rsx_rs_parse_scale("5", &ok) == 0 && !ok && rsx_rs_parse_scale("2.5", &ok) == 0 && !ok, "parse.bad");
    CHECK(rsx_rs_norm_count(4 * 256, 4) == 256, "norm.x2 half-screen occluder");
    CHECK(rsx_rs_norm_count(1, 4) == 1 && rsx_rs_norm_count(0, 4) == 0, "norm.nonzero stays >= 1");
    CHECK(rsx_rs_norm_count(9 * 1000 + 4, 9) == 1000 && rsx_rs_norm_count(9 * 1000 + 5, 9) == 1001, "norm.round");
}

/* An EdgeGeomViewportInfo as a title's PPU fills it (big-endian; SDK layout,
 * synthetic values): full-target scissor, depth range, an arbitrary matrix,
 * viewport scale (w/2, -h/2, s, 0) and offset (w/2, h/2, o, 0), flavor 0. */
static void edge_vp(uint8_t* p, unsigned w, unsigned h, unsigned sx0, unsigned sy0, unsigned sw, unsigned sh)
{
    memset(p, 0xEE, RSX_RS_EDGE_VP_SIZE);   /* the padding carries whatever was there */
    rsx_rs_put_be16(p, sx0); rsx_rs_put_be16(p + 2, sy0); rsx_rs_put_be16(p + 4, sw); rsx_rs_put_be16(p + 6, sh);
    rsx_rs_put_bef(p + 0x08, -1.0f); rsx_rs_put_bef(p + 0x0C, 1.0f);
    for (int i = 0; i < 16; i++) rsx_rs_put_bef(p + 0x10 + 4 * i, (float)(i % 5) * 0.25f - 0.5f);
    rsx_rs_put_bef(p + 0x50, (float)w * 0.5f); rsx_rs_put_bef(p + 0x54, -(float)h * 0.5f);
    rsx_rs_put_bef(p + 0x58, 1.0f); rsx_rs_put_bef(p + 0x5C, 0.0f);
    rsx_rs_put_bef(p + 0x60, (float)w * 0.5f); rsx_rs_put_bef(p + 0x64, (float)h * 0.5f);
    rsx_rs_put_bef(p + 0x68, 0.0f); rsx_rs_put_bef(p + 0x6C, 0.0f);
    p[0x70] = 0;
}
static void t_edge(void)
{
    uint8_t v[RSX_RS_EDGE_VP_SIZE], o[RSX_RS_EDGE_VP_SIZE];
    edge_vp(v, 1280, 720, 0, 0, 1280, 720);
    CHECK(rsx_rs_edge_vp_match(v, 1280, 720), "edge.match full viewport");
    CHECK(!rsx_rs_edge_vp_match(v, 1024, 1024) && !rsx_rs_edge_vp_match(v, 512, 288), "edge.other target sizes");
    /* x2 flavor: nothing scaled, the 2x2 pattern; every other byte as it was */
    memcpy(o, v, sizeof o);
    CHECK(rsx_rs_edge_vp_patch(o, 1280, 720, 2, RSX_RS_EDGE_FLAVOR) == 1, "edge.x2 flavor patched");
    CHECK(o[0x70] == RSX_RS_GCM_SQUARE_CENTERED_4 && !memcmp(o, v, 0x70) && !memcmp(o + 0x71, v + 0x71, 0x0F),
          "edge.x2 flavor = pattern only");
    /* x2 scale */
    memcpy(o, v, sizeof o);
    CHECK(rsx_rs_edge_vp_patch(o, 1280, 720, 2, RSX_RS_EDGE_SCALE) == 1, "edge.x2 scale patched");
    CHECK(rsx_rs_be16(o + 4) == 2560 && rsx_rs_be16(o + 6) == 1440 && rsx_rs_be16(o) == 0 &&
          rsx_rs_bef(o + 0x50) == 1280.0f && rsx_rs_bef(o + 0x54) == -720.0f &&
          rsx_rs_bef(o + 0x60) == 1280.0f && rsx_rs_bef(o + 0x64) == 720.0f && o[0x70] == 0,
          "edge.x2 scale values");
    CHECK(!memcmp(o + 0x08, v + 0x08, 0x48) && !memcmp(o + 0x58, v + 0x58, 8) && !memcmp(o + 0x68, v + 0x68, 8) &&
          !memcmp(o + 0x71, v + 0x71, 0x0F), "edge.x2 scale keeps depth, matrix, z lanes, padding");
    /* x3: scale in either mode (no pattern for odd factors) */
    memcpy(o, v, sizeof o);
    CHECK(rsx_rs_edge_vp_patch(o, 1280, 720, 3, RSX_RS_EDGE_FLAVOR) == 1 && rsx_rs_be16(o + 4) == 3840 &&
          rsx_rs_bef(o + 0x60) == 1920.0f && o[0x70] == 0, "edge.x3 flavor = scale x3");
    /* x4 flavor: scale 2 plus the pattern */
    memcpy(o, v, sizeof o);
    CHECK(rsx_rs_edge_vp_patch(o, 1280, 720, 4, RSX_RS_EDGE_FLAVOR) == 1 && rsx_rs_be16(o + 4) == 2560 &&
          rsx_rs_bef(o + 0x54) == -720.0f && o[0x70] == RSX_RS_GCM_SQUARE_CENTERED_4, "edge.x4 flavor = x2 + pattern");
    memcpy(o, v, sizeof o);
    CHECK(rsx_rs_edge_vp_patch(o, 1280, 720, 4, RSX_RS_EDGE_SCALE) == 1 && rsx_rs_be16(o + 4) == 5120 &&
          rsx_rs_bef(o + 0x50) == 2560.0f, "edge.x4 scale");
    /* a patched block no longer matches: a second GET of the same LS bytes is not rewritten twice */
    CHECK(!rsx_rs_edge_vp_match(o, 1280, 720), "edge.patched block does not match again");
    /* left alone */
    memcpy(o, v, sizeof o);
    CHECK(rsx_rs_edge_vp_patch(o, 1280, 720, 1, RSX_RS_EDGE_SCALE) == 0 && !memcmp(o, v, sizeof o), "edge.k1 untouched");
    CHECK(rsx_rs_edge_vp_patch(o, 1280, 720, 2, RSX_RS_EDGE_OFF) == 0 && !memcmp(o, v, sizeof o), "edge.off untouched");
    o[0x70] = 4;
    CHECK(rsx_rs_edge_vp_patch(o, 1280, 720, 2, RSX_RS_EDGE_SCALE) == 0 && o[0x70] == 4, "edge.MSAA flavor untouched");
    edge_vp(o, 1280, 720, 0, 0, 1280, 720);
    rsx_rs_put_bef(o + 0x60, 700.0f);   /* a viewport not at the origin */
    CHECK(!rsx_rs_edge_vp_match(o, 1280, 720), "edge.offset viewport untouched");
    edge_vp(o, 1280, 720, 0, 0, 1280, 721);
    CHECK(!rsx_rs_edge_vp_match(o, 1280, 720), "edge.scissor outside the target");
    edge_vp(o, 1280, 720, 100, 50, 640, 360);   /* a scissor inside: matched, scaled with it */
    CHECK(rsx_rs_edge_vp_patch(o, 1280, 720, 3, RSX_RS_EDGE_SCALE) == 1 && rsx_rs_be16(o) == 300 &&
          rsx_rs_be16(o + 2) == 150 && rsx_rs_be16(o + 4) == 1920 && rsx_rs_be16(o + 6) == 1080, "edge.inner scissor x3");
    edge_vp(o, 16384, 720, 0, 0, 16384, 720);   /* 16384 * 4 does not fit a u16 */
    CHECK(rsx_rs_edge_vp_patch(o, 16384, 720, 4, RSX_RS_EDGE_SCALE) == 0 && rsx_rs_be16(o + 4) == 16384,
          "edge.u16 overflow untouched");
    int ok;
    CHECK(rsx_rs_parse_edgecull(NULL, &ok) == RSX_RS_EDGE_FLAVOR && ok, "edge.parse unset = auto");
    CHECK(rsx_rs_parse_edgecull("scale", &ok) == RSX_RS_EDGE_SCALE && ok &&
          rsx_rs_parse_edgecull("flavor", &ok) == RSX_RS_EDGE_FLAVOR && ok &&
          rsx_rs_parse_edgecull("off", &ok) == RSX_RS_EDGE_OFF && ok, "edge.parse values");
    CHECK(rsx_rs_parse_edgecull("x", &ok) == RSX_RS_EDGE_FLAVOR && !ok, "edge.parse bad");
}

/* One op of the synthetic frame. */
static void op(rsx_rc_table* t, unsigned a_off, unsigned w, unsigned h, unsigned fmt, const unsigned* mrt, int nm,
               unsigned zoff, int depth_geom, int fullscreen, int display)
{
    rsx_rc_key k = { a_off, w, h, fmt, 0 };
    int a = rsx_rc_add(t, &k);
    unsigned f = (display ? RSX_RC_F_DISPLAY : 0u) |
                 (fullscreen ? RSX_RC_F_FS : (RSX_RC_F_GEOM | (depth_geom ? RSX_RC_F_ZGEOM : 0u)));
    rsx_rc_flag(t, a, f);
    for (int i = 0; i < nm; i++) {
        rsx_rc_key km = { mrt[i], w, h, fmt, 0 };
        int m = rsx_rc_add(t, &km);
        rsx_rc_flag(t, m, f);
        rsx_rc_union(t, a, m);
    }
    rsx_rc_key kz = { zoff, w, h, 0, 1 };
    int z = rsx_rc_add(t, &kz);
    rsx_rc_flag(t, z, f & ~RSX_RC_F_DISPLAY);
    rsx_rc_union(t, a, z);
}
static unsigned cls_of(rsx_rc_table* t, unsigned off, unsigned w, unsigned h, int zeta)
{
    for (int i = 0; i < t->count; i++)
        if (t->n[i].k.off == off && t->n[i].k.w == w && t->n[i].k.h == h && t->n[i].k.zeta == zeta)
            return rsx_rc_class(t, i);
    return 999u;
}

static void t_class(void)
{
    rsx_rc_table t;
    rsx_rc_init(&t, 1280, 720);
    const unsigned gb[3] = { 0xE3C000, 0x3B0000, 0x11C0000 };
    op(&t, 0xAB8000, 1280, 720, 8, gb, 3, 0x10000, 1, 0, 0);            /* G-buffer MRT, depth geometry */
    op(&t, 0xF2F0000, 1024, 1024, 8, NULL, 0, 0xF2F0000, 1, 0, 0);      /* sun cascades */
    { rsx_rc_key kz = { 0xF2F0000, 1024, 1024, 0, 1 };                  /* sampled as DEPTH (PCF) */
      rsx_rc_flag(&t, rsx_rc_find(&t, &kz), RSX_RC_F_DEPTHTEX); }
    op(&t, 0x11C0000, 1280, 720, 8, NULL, 0, 0x10000, 0, 1, 0);         /* sun / compose, full-screen */
    op(&t, 0xF6F0000, 256, 256, 8, NULL, 0, 0xF770000, 1, 0, 0);        /* reflection */
    op(&t, 0xAB8000, 1280, 180, 8, NULL, 0, 0xAB8000, 0, 1, 0);         /* separable downsample */
    op(&t, 0xE3C000, 320, 180, 8, NULL, 0, 0xE3C000, 0, 1, 0);          /* DOF / bloom 320x180 */
    op(&t, 0xF770000, 512, 288, 8, NULL, 0, 0xF770000, 0, 1, 0);        /* depth downsample, full-screen */
    op(&t, 0xB9E000, 512, 288, 8, NULL, 0, 0xF770000, 1, 0, 0);         /* particles, depth-tested */
    op(&t, 0xD06000, 20, 11, 8, NULL, 0, 0xD06000, 0, 1, 0);            /* exposure */
    op(&t, 0x3B0000, 1280, 720, 8, NULL, 0, 0x10000, 1, 0, 1);          /* HUD into display 0 */
    op(&t, 0x5000000, 700, 300, 8, NULL, 0, 0x5000000, 0, 0, 0);        /* odd shape, no depth: other */
    CHECK(cls_of(&t, 0xAB8000, 1280, 720, 0) == RSX_RC_MAIN, "class.gbuffer main");
    CHECK(cls_of(&t, 0x3B0000, 1280, 720, 0) == RSX_RC_MAIN, "class.display plane main");
    CHECK(cls_of(&t, 0x10000, 1280, 720, 1) == RSX_RC_MAIN, "class.zeta 0x10000 main");
    CHECK(cls_of(&t, 0xF2F0000, 1024, 1024, 0) == RSX_RC_SHADOW, "class.cascade colour shadow (propagated)");
    CHECK(cls_of(&t, 0xF2F0000, 1024, 1024, 1) == RSX_RC_SHADOW, "class.cascade zeta shadow");
    CHECK(cls_of(&t, 0xF6F0000, 256, 256, 0) == RSX_RC_AUX, "class.reflection aux");
    CHECK(cls_of(&t, 0xF770000, 256, 256, 1) == RSX_RC_AUX, "class.0xF770000@256 aux");
    CHECK(cls_of(&t, 0xF770000, 512, 288, 1) == RSX_RC_SCENE, "class.0xF770000@512x288 scene (not aux)");
    /* C8: the 512x288 depth downsample colour is "post" by its own rule, scene by its group */
    { rsx_rc_key k = { 0xF770000, 512, 288, 8, 0 }; int i = rsx_rc_find(&t, &k);
      CHECK(i >= 0 && rsx_rc_own_class(&t, i) == RSX_RC_POST && rsx_rc_class(&t, i) == RSX_RC_SCENE,
            "class.C8 propagation: own %s group %s", i >= 0 ? rsx_rc_name(rsx_rc_own_class(&t, i)) : "?",
            i >= 0 ? rsx_rc_name(rsx_rc_class(&t, i)) : "?"); }
    CHECK(cls_of(&t, 0xB9E000, 512, 288, 0) == RSX_RC_SCENE, "class.particles scene");
    CHECK(cls_of(&t, 0xAB8000, 1280, 180, 0) == RSX_RC_POST, "class.1280x180 post");
    CHECK(cls_of(&t, 0xE3C000, 320, 180, 0) == RSX_RC_POST, "class.320x180 post");
    CHECK(cls_of(&t, 0xD06000, 20, 11, 0) == RSX_RC_TINY, "class.exposure tiny");
    CHECK(cls_of(&t, 0x5000000, 700, 300, 0) == RSX_RC_OTHER, "class.other");
    /* host sizes */
    const rsx_rc_factors nat = { 2.0, 1.5, 2.0, 2.0, 1.0, 1.0 };
    rsx_rs_dims d = rsx_rc_host(RSX_RC_AUX, 256, 256, &nat);
    CHECK(d.hw == 512 && d.hh == 512, "class.aux isotropic %ux%u", d.hw, d.hh);
    d = rsx_rc_host(RSX_RC_MAIN, 1280, 720, &nat);
    CHECK(d.hw == 2560 && d.hh == 1080, "class.main native %ux%u", d.hw, d.hh);
    d = rsx_rc_host(RSX_RC_TINY, 20, 11, &nat);
    CHECK(d.hw == 20 && d.hh == 11, "class.tiny 1x");
    CHECK(rsx_rc_screen_fraction(512, 288, 1280, 720) && rsx_rc_screen_fraction(160, 90, 1280, 720) &&
          !rsx_rc_screen_fraction(256, 256, 1280, 720) && rsx_rc_screen_fraction(40, 22, 1280, 720),
          "class.screen fraction");
    printf("[class] %d keys; C8 propagation, zeta-by-size, shadow/aux/post/tiny/other as expected\n", t.count);
}

static void t_census(void)
{
    /* RSX_RES_DRYRUN must be set before the first call (rsx_rcz_on reads it once) */
#ifdef _WIN32
    _putenv("RSX_RES_DRYRUN=1");
#else
    setenv("RSX_RES_DRYRUN", "1", 1);
#endif
    CHECK(rsx_rcz_on() == 1, "census.on");
    rsx_rcz_batch_begin(1280, 720, 0);
    rsx_rcz_op o;
    memset(&o, 0, sizeof o);
    o.rt_off = 0xAB8000; o.rt_w = 1280; o.rt_h = 720; o.rt_fmt = 8;
    o.mrt[0] = 0xE3C000; o.mrt[1] = 0x3B0000; o.zeta_off = 0x10000; o.zeta_bound = 1; o.ds_key = 0xF;
    o.vertex_count = 300; o.fp_id = 0x11111111;
    rsx_rcz_op_feed(&o);
    memset(&o, 0, sizeof o);   /* the sun pass reads the G-buffer and the depth as colour */
    o.rt_off = 0x11C0000; o.rt_w = 1280; o.rt_h = 720; o.rt_fmt = 8; o.zeta_off = 0x10000; o.zeta_bound = 1;
    o.vertex_count = 3; o.fullscreen = 1; o.fp_id = 0x6B8AE6FE; o.nread = 2;
    o.rd[0].src = RSX_RCZ_SRC_OFFRT; o.rd[0].off = 0xAB8000; o.rd[0].w = 1280; o.rd[0].h = 720; o.rd[0].fmt = 8;
    o.rd[0].filt = 0x01010000u;
    o.rd[1].src = RSX_RCZ_SRC_ZALIAS; o.rd[1].off = 0x10000; o.rd[1].w = 1280; o.rd[1].h = 720; o.rd[1].filt = 0x01010000u;
    rsx_rcz_op_feed(&o);
    memset(&o, 0, sizeof o);   /* zeta 0xF770000: 256^2 written, then 512x288 tested */
    o.rt_off = 0xF6F0000; o.rt_w = 256; o.rt_h = 256; o.zeta_off = 0xF770000; o.zeta_bound = 1; o.ds_key = 0xF;
    o.vertex_count = 900; o.fp_id = 0x22222222;
    rsx_rcz_op_feed(&o);
    o.rt_off = 0xB9E000; o.rt_w = 512; o.rt_h = 288; o.ds_key = 0x1 | (3u << 2);
    rsx_rcz_op_feed(&o);
    rsx_rcz_readback(0xE3C000, 1280, 720, 8, 0);
    rsx_rcz_readback(0x10000, 1280, 720, 0, 1);
    rsx_rcz_selfsample(0, 0xAB8000, 1280, 720, 4, 1);
    rsx_rcz_selfsample(0, 0xAB8000, 1280, 720, 4, 0);
    rsx_rcz_prim(1, 0x33333333);
    for (int f = 0; f < 3; f++) rsx_rcz_frame_end((unsigned long long)f + 1);
    rsx_rcz_report("test");
    CHECK(1, "census.report ran");
}

int main(void)
{
    t_identity();
    t_ownership();
    t_route();
    t_scalevp();
    t_pick();
    t_clamp_parse_norm();
    t_class();
    t_census();
    t_edge();
    printf("test_res_scale: %d passed, %d failed\n", g_pass, g_fail);
    return g_fail ? 1 : 0;
}
