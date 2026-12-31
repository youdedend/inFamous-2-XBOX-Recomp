/*
 * ps3recomp - internal resolution scaling: the pure part (guest <-> host
 * pixel geometry, the readback pick, the seed upscale, factor parsing and
 * clamping, occlusion-count normalisation). Header-only like rsx_raster.h, so
 * the D3D12 backend and libs/video/tests/test_res_scale.c run the same code.
 * Design: scratch design/res-scale (design.md + critique.md, 2026-10-20).
 *
 * Model. A guest surface keeps its guest size (w, h) everywhere the guest can
 * see it: surface-cache keys, pitches, NV3089 readbacks, report counts,
 * display-buffer checks. The backend may give its D3D resource a larger host
 * size (hw, hh); the EFFECTIVE per-axis factors are kx = hw / w, ky = hh / h
 * (not the nominal scale), so a full-surface rect always lands on integer
 * host edges. Host pixel i covers guest x in [i / k, (i + 1) / k); its centre
 * is (i + 0.5) / k.
 *
 * Every function is the identity when hw == w and hh == h (tested
 * exhaustively against rsx_raster.h): with scaling off nothing here changes a
 * value.
 *
 * Factors are clamped to >= 1 per axis (critique C13): below 1x a 1-2 px guest
 * rect can map to 0 host px (draws vanish), the readback pick becomes a
 * nearest DOWNscale (the SPU would light duplicated texels) and the title is
 * CPU-bound anyway. A smaller output is the present pass's job.
 *
 * The pick (resolve to guest, what an NV3089 readback hands the SPU) is
 * floor((i + 0.5) * hl / gl): the host texel whose area holds the guest
 * pixel's centre. It is the 1x sample only at ODD integer factors (critique
 * C5): at x3 the picked texel's centre IS the guest centre; at x2 the centre
 * lies on a host texel edge and the texel right of / below it is taken, its
 * centre +0.25 guest px off (rsx_rs_pick_offset). Fractional factors are
 * approximate (up to +-0.375 px).
 */
#ifndef RSX_RES_SCALE_H
#define RSX_RES_SCALE_H

#include <math.h>
#include <stdint.h>
#include <string.h>
#include "rsx_raster.h"

#define RSX_RS_MAX_DIM    16384u   /* D3D12_REQ_TEXTURE2D_U_OR_V_DIMENSION */
#define RSX_RS_MAX_FACTOR 4        /* RES_SCALE integer modes: x2..x4 */

/* RES_SCALE (the experimental knob of this phase):
 *   unset / "0" / "off" / "ps3"   0: scaling off -- the legacy code paths run
 *   "1"                            1: the scaling plumbing runs at factor 1
 *                                     (host sizes == guest sizes; a test mode
 *                                     that must give today's output)
 *   "2" .. "4" (or "x2" .. "x4")   n: main-class surfaces at n x the guest size
 * *ok = 0 for anything else (the caller logs it and keeps 0). */
static inline int rsx_rs_parse_scale(const char* v, int* ok)
{
    *ok = 1;
    if (!v || !*v || !strcmp(v, "0") || !strcmp(v, "off") || !strcmp(v, "ps3")) return 0;
    if (v[0] == 'x' || v[0] == 'X') v++;
    if (v[0] >= '1' && v[0] <= '0' + RSX_RS_MAX_FACTOR && v[1] == 0) return v[0] - '0';
    *ok = 0;
    return 0;
}

/* A nominal factor as used: >= 1 (C13), at most 16, NaN -> 1. */
static inline double rsx_rs_clamp_factor(double s)
{
    if (!(s >= 1.0)) return 1.0;
    return s > 16.0 ? 16.0 : s;
}

/* Host length of a guest length g at nominal scale s (clamped >= 1):
 * round-half-up, >= 1, at most RSX_RS_MAX_DIM. s == 1 returns g untouched. */
static inline unsigned rsx_rs_host_len(unsigned g, double s)
{
    s = rsx_rs_clamp_factor(s);
    if (s == 1.0 || g == 0) return g;
    double v = floor((double)g * s + 0.5);
    if (v < (double)g) v = (double)g;   /* never below the guest size */
    if (v > (double)RSX_RS_MAX_DIM) v = (double)RSX_RS_MAX_DIM;
    return (unsigned)v;
}

typedef struct {
    unsigned gw, gh;   /* guest size (the cache key)            */
    unsigned hw, hh;   /* host resource size                    */
    double   kx, ky;   /* effective factors hw / gw, hh / gh    */
} rsx_rs_dims;

static inline rsx_rs_dims rsx_rs_surface(unsigned gw, unsigned gh, double sx, double sy)
{
    rsx_rs_dims d;
    d.gw = gw; d.gh = gh;
    d.hw = rsx_rs_host_len(gw, sx);
    d.hh = rsx_rs_host_len(gh, sy);
    d.kx = gw ? (double)d.hw / (double)gw : 1.0;
    d.ky = gh ? (double)d.hh / (double)gh : 1.0;
    return d;
}

static inline rsx_rs_dims rsx_rs_dims_of(unsigned gw, unsigned gh, unsigned hw, unsigned hh)
{
    rsx_rs_dims d;
    d.gw = gw; d.gh = gh; d.hw = hw; d.hh = hh;
    d.kx = gw ? (double)hw / (double)gw : 1.0;
    d.ky = gh ? (double)hh / (double)gh : 1.0;
    return d;
}

static inline int rsx_rs_is_identity(const rsx_rs_dims* d) { return d->hw == d->gw && d->hh == d->gh; }

/* Both axes an exact integer multiple (the replay-time scaling below is then
 * exact: libgcm's integer rects stay integer, the VS epilogue is unchanged). */
static inline int rsx_rs_is_integer(const rsx_rs_dims* d)
{
    return d->gw && d->gh && d->hw % d->gw == 0 && d->hh % d->gh == 0;
}

/* A guest pixel edge (integer, ownership rects) on the host grid: the first
 * host pixel whose centre lies at or right of / below the edge -- the
 * pixel-centre rule rsx_raster_footprint uses, so adjacent guest rects stay
 * adjacent (no gap, no overlap) at any factor. (g * hw) / gw in double, so a
 * surface edge lands exactly on hw. */
static inline int rsx_rs_edge(int g, unsigned gl, unsigned hl)
{
    if (gl == hl || gl == 0) return g;
    return rsx_raster_centre_edge((double)g * (double)hl / (double)gl);
}

static inline rsx_rect rsx_rs_rect(rsx_rect r, const rsx_rs_dims* d)
{
    if (rsx_rs_is_identity(d)) return r;
    rsx_rect o;
    o.x0 = rsx_rs_edge(r.x0, d->gw, d->hw); o.x1 = rsx_rs_edge(r.x1, d->gw, d->hw);
    o.y0 = rsx_rs_edge(r.y0, d->gh, d->hh); o.y1 = rsx_rs_edge(r.y1, d->gh, d->hh);
    if (o.x1 < o.x0) o.x1 = o.x0;
    if (o.y1 < o.y0) o.y1 = o.y0;
    return o;
}

/* The guest window transform (window = ndc * s + o, guest pixels) as a host
 * transform: both lanes times k, multiplication before the division so that
 * libgcm's integer rects map to integer host edges. */
static inline void rsx_rs_xform(float sx, float sy, float ox, float oy, const rsx_rs_dims* d,
                                float s[2], float o[2])
{
    if (rsx_rs_is_identity(d)) { s[0] = sx; s[1] = sy; o[0] = ox; o[1] = oy; return; }
    s[0] = (float)((double)sx * d->hw / d->gw); s[1] = (float)((double)sy * d->hh / d->gh);
    o[0] = (float)((double)ox * d->hw / d->gw); o[1] = (float)((double)oy * d->hh / d->gh);
}

/* Record-time host raster map of a draw on a host frame: the scaled transform
 * through the existing route chooser. With identity dims this is exactly
 * rsx_raster_host_map(sx, sy, ox, oy, gw, gh, ...). Needed for fractional
 * factors (a later phase); integer factors use rsx_rs_scale_vp at replay. */
static inline int rsx_rs_host_map(float sx, float sy, float ox, float oy, const rsx_rs_dims* d,
                                  int force_epilogue, float vp[4], float k[4])
{
    float s[2], o[2];
    rsx_rs_xform(sx, sy, ox, oy, d, s, o);
    return rsx_raster_host_map(s[0], s[1], o[0], o[1], d->hw, d->hh, force_epilogue, vp, k);
}

/* Replay-time scaling for INTEGER factors. A record's raster map is computed
 * at record time against the guest frame (fw, fh) and the epilogue lanes are
 * baked into its constant slot then. For k = hw / gw integer:
 *   route 1 (vp = libgcm's integer rect, k-lanes = +-1 mirrors, 0): the host
 *     map of the scaled transform is route 1 again with vp * k and the SAME
 *     lanes;
 *   route 2 (vp = the frame, lanes = 2s/fw, -2s/fh, 2o/fw - 1, 1 - 2o/fh):
 *     2(s k)/(fw k) = 2s/fw -- the SAME lanes, on the frame vp * k.
 * So the baked epilogue stays valid and only the D3D viewport scales: the
 * factor can differ between record and replay without a re-record. (At
 * factor 2 every product is exact in float; test_res_scale checks both
 * routes against rsx_rs_host_map.) Route 1 leaving D3D12's viewport range
 * after the multiplication is reported by the return value 0. */
static inline int rsx_rs_scale_vp(const float vp[4], unsigned kx, unsigned ky, float out[4])
{
    out[0] = vp[0] * (float)kx; out[1] = vp[1] * (float)ky;
    out[2] = vp[2] * (float)kx; out[3] = vp[3] * (float)ky;
    return out[0] >= -32768.0f && out[1] >= -32768.0f &&
           (double)out[0] + (double)out[2] <= 32767.0 && (double)out[1] + (double)out[3] <= 32767.0;
}

/* An ownership / clear rect for an integer factor: every edge times k
 * (== rsx_rs_rect at integer factors). */
static inline rsx_rect rsx_rs_scale_rect(rsx_rect r, unsigned kx, unsigned ky)
{
    rsx_rect o;
    o.x0 = r.x0 * (int)kx; o.x1 = r.x1 * (int)kx;
    o.y0 = r.y0 * (int)ky; o.y1 = r.y1 * (int)ky;
    return o;
}

/* Readback / resolve-to-guest pick: the host texel whose area contains guest
 * pixel i's centre, floor((i + 0.5) * hl / gl). One rule for colour and depth
 * so the normals and the depth the SPU pairs come from the same host sample.
 * Integer k: i * k + k / 2 (x2: 2i + 1, x3: 3i + 1). */
static inline unsigned rsx_rs_pick(unsigned i, unsigned gl, unsigned hl)
{
    if (gl == hl || gl == 0) return i;
    if (hl % gl == 0) { const unsigned k = hl / gl; return i * k + k / 2u; }
    double v = floor(((double)i + 0.5) * (double)hl / (double)gl);
    if (v > (double)(hl - 1)) v = (double)(hl - 1);
    return (unsigned)v;
}

/* Where the picked texel's centre lies, in guest pixels, relative to the guest
 * pixel's centre (0 = the exact 1x sample position). */
static inline double rsx_rs_pick_offset(unsigned i, unsigned gl, unsigned hl)
{
    if (!hl) return 0.0;
    return ((double)rsx_rs_pick(i, gl, hl) + 0.5) * (double)gl / (double)hl - ((double)i + 0.5);
}

/* Guest pixel whose area contains host pixel i's centre (the inverse view:
 * the seed upscale, nearest). pick then guest_of returns i. */
static inline unsigned rsx_rs_guest_of(unsigned i, unsigned gl, unsigned hl)
{
    if (gl == hl || hl == 0) return i;
    double v = floor(((double)i + 0.5) * (double)gl / (double)hl);
    if (v > (double)(gl - 1)) v = (double)(gl - 1);
    return (unsigned)v;
}

/* ZPASS occlusion counts (RSX_RES_REPORTNORM): a host query counts host
 * samples; a draw into a target scaled by kx * ky (an integer, div) counts
 * div per guest pixel. Normalised: round(c / div), and a non-zero count stays
 * >= 1 (the title's visible/total ratio is unchanged either way; absolute
 * thresholds stay resolution-independent). div <= 1 returns c. */
static inline uint64_t rsx_rs_norm_count(uint64_t c, uint32_t div)
{
    if (div <= 1u) return c;
    uint64_t n = (c + div / 2u) / div;
    return (c && !n) ? 1u : n;
}

/* Internal display size (a later phase's modes; here for the tests and the
 * menu API to come):
 *   RSX_RS_PS3      the guest size (the old path, untouched)
 *   RSX_RS_NATIVE   the output picture rect
 *   RSX_RS_MULT     n x the guest size
 *   RSX_RS_PERCENT  pct % of the native size, per axis
 *   RSX_RS_FIXED    an explicit W x H
 * Clamped to >= the guest size per axis (C13: the present pass downscales)
 * and to RSX_RS_MAX_DIM. */
enum { RSX_RS_PS3 = 0, RSX_RS_NATIVE, RSX_RS_MULT, RSX_RS_PERCENT, RSX_RS_FIXED };
static inline void rsx_rs_internal_size(int mode, double arg, unsigned fw, unsigned fh,
                                        unsigned gw, unsigned gh, unsigned outw, unsigned outh,
                                        unsigned* iw, unsigned* ih)
{
    double w = gw, h = gh;
    switch (mode) {
    case RSX_RS_NATIVE:  w = outw; h = outh; break;
    case RSX_RS_MULT:    w = gw * arg; h = gh * arg; break;
    case RSX_RS_PERCENT: w = floor(outw * arg / 100.0 + 0.5); h = floor(outh * arg / 100.0 + 0.5); break;
    case RSX_RS_FIXED:   w = fw; h = fh; break;
    default:             break;
    }
    if (!(w >= gw)) w = gw;
    if (!(h >= gh)) h = gh;
    if (w > RSX_RS_MAX_DIM) w = RSX_RS_MAX_DIM;
    if (h > RSX_RS_MAX_DIM) h = RSX_RS_MAX_DIM;
    *iw = (unsigned)w; *ih = (unsigned)h;
}

/* ---- Edge Geometry's small-primitive culling (RSX_RES_EDGECULL) ----------
 * Many titles run Sony's Edge Geometry library as SPU jobs: skinning, blend
 * shapes and triangle culling before the RSX sees a mesh. Its culling drops,
 * besides back faces and what lies outside the frustum, every triangle that
 * covers no SAMPLE POSITION of the render target -- slivers and micro-
 * triangles that fall between pixel centres. It finds the sample grid from
 * the EdgeGeomViewportInfo the PPU hands each job (128 bytes, big-endian,
 * fetched by the job with one 128-byte DMA GET):
 *   +0x00 u16 scissorArea[4] (x, y, w, h)   +0x08 f32 depthRange[2]
 *   +0x10 f32 viewProjectionMatrix[16]     +0x50 f32 viewportScales[4]
 *   +0x60 f32 viewportOffsets[4]           +0x70 u8  sampleFlavor (libgcm's
 *         CELL_GCM_SURFACE_CENTER_1 = 0, DIAGONAL_CENTERED_2 = 3,
 *         SQUARE_CENTERED_4 = 4, SQUARE_ROTATED_4 = 5), then padding.
 * A main-class target at k x the guest size samples k x k host centres per
 * guest pixel, so a triangle culled for missing the ONE guest centre can
 * cover host centres: the host image gets holes wherever such triangles sat
 * (inFamous 2 at x2: a speckled grid over Cole's face, whose dense mesh is
 * full of them). The fix rewrites the job's copy of the viewport -- the LS
 * bytes right after the DMA, never guest memory -- so Edge culls against the
 * host grid:
 *   scale   scissor, viewportScales.xy and viewportOffsets.xy times k (the
 *           grid is the host pixel grid; the frustum, the scissor and back
 *           faces are scale-invariant);
 *   flavor  for an even k, the guest grid with the 2x2 ordered sample
 *           pattern (SQUARE_CENTERED_4: samples at +-1/4 px around the
 *           centre = the x2 host centres), scaled by k / 2 (x4: x2 plus the
 *           pattern); odd k as scale.
 * Only a viewport at the origin of the gw x gh display with one sample per
 * pixel is touched (other targets -- shadow maps, reflections, the 512x288
 * particle buffer -- stay 1x and keep their viewports). */
#define RSX_RS_EDGE_VP_SIZE 128u
enum { RSX_RS_EDGE_OFF = 0, RSX_RS_EDGE_SCALE = 1, RSX_RS_EDGE_FLAVOR = 2 };
#define RSX_RS_GCM_SQUARE_CENTERED_4 4u
static inline uint32_t rsx_rs_be32(const uint8_t* p)
{
    return ((uint32_t)p[0] << 24) | ((uint32_t)p[1] << 16) | ((uint32_t)p[2] << 8) | p[3];
}
static inline void rsx_rs_put_be32(uint8_t* p, uint32_t v)
{
    p[0] = (uint8_t)(v >> 24); p[1] = (uint8_t)(v >> 16); p[2] = (uint8_t)(v >> 8); p[3] = (uint8_t)v;
}
static inline float rsx_rs_bef(const uint8_t* p) { uint32_t u = rsx_rs_be32(p); float f; memcpy(&f, &u, 4); return f; }
static inline void rsx_rs_put_bef(uint8_t* p, float f) { uint32_t u; memcpy(&u, &f, 4); rsx_rs_put_be32(p, u); }
static inline unsigned rsx_rs_be16(const uint8_t* p) { return ((unsigned)p[0] << 8) | p[1]; }
static inline void rsx_rs_put_be16(uint8_t* p, unsigned v) { p[0] = (uint8_t)(v >> 8); p[1] = (uint8_t)v; }
/* RSX_RES_EDGECULL values: unset / "auto" = flavor (2), "scale" (1),
 * "flavor" (2), "off" / "0" (0). *ok = 0 for anything else (auto kept). */
static inline int rsx_rs_parse_edgecull(const char* v, int* ok)
{
    *ok = 1;
    if (!v || !*v || !strcmp(v, "auto") || !strcmp(v, "flavor")) return RSX_RS_EDGE_FLAVOR;
    if (!strcmp(v, "scale")) return RSX_RS_EDGE_SCALE;
    if (!strcmp(v, "off") || !strcmp(v, "0")) return RSX_RS_EDGE_OFF;
    *ok = 0;
    return RSX_RS_EDGE_FLAVOR;
}
/* Is p (a 128-byte GET) the viewport of a gw x gh target at the origin with
 * one sample per pixel: |scale.xy| * 2 == (gw, gh), offset.xy == |scale.xy|,
 * the scissor inside the target, flavor CENTER_1? */
static inline int rsx_rs_edge_vp_match(const uint8_t* p, unsigned gw, unsigned gh)
{
    if (!gw || !gh || p[0x70] != 0u) return 0;
    const float sx = fabsf(rsx_rs_bef(p + 0x50)), sy = fabsf(rsx_rs_bef(p + 0x54));
    const float ox = rsx_rs_bef(p + 0x60), oy = rsx_rs_bef(p + 0x64);
    if (sx * 2.0f != (float)gw || sy * 2.0f != (float)gh || ox != sx || oy != sy) return 0;
    const unsigned x = rsx_rs_be16(p), y = rsx_rs_be16(p + 2), w = rsx_rs_be16(p + 4), h = rsx_rs_be16(p + 6);
    return w && h && x + w <= gw && y + h <= gh;
}
/* Rewrite a matching viewport (rsx_rs_edge_vp_match) for host factor k in
 * the given mode; 1 = rewritten, 0 = left as it is (no match, k < 2, mode
 * off, or a scissor the u16 fields cannot hold at the scale). */
static inline int rsx_rs_edge_vp_patch(uint8_t* p, unsigned gw, unsigned gh, unsigned k, int mode)
{
    if (k < 2u || mode == RSX_RS_EDGE_OFF || !rsx_rs_edge_vp_match(p, gw, gh)) return 0;
    unsigned s = k;
    uint8_t flavor = 0;
    if (mode == RSX_RS_EDGE_FLAVOR && (k % 2u) == 0u) { s = k / 2u; flavor = RSX_RS_GCM_SQUARE_CENTERED_4; }
    if ((rsx_rs_be16(p) + rsx_rs_be16(p + 4)) * s > 0xFFFFu ||
        (rsx_rs_be16(p + 2) + rsx_rs_be16(p + 6)) * s > 0xFFFFu) return 0;
    if (s > 1u) {
        for (int i = 0; i < 4; i++) rsx_rs_put_be16(p + 2 * i, rsx_rs_be16(p + 2 * i) * s);
        for (int i = 0; i < 2; i++) {
            rsx_rs_put_bef(p + 0x50 + 4 * i, rsx_rs_bef(p + 0x50 + 4 * i) * (float)s);
            rsx_rs_put_bef(p + 0x60 + 4 * i, rsx_rs_bef(p + 0x60 + 4 * i) * (float)s);
        }
    }
    p[0x70] = flavor;
    return 1;
}

#endif /* RSX_RES_SCALE_H */
