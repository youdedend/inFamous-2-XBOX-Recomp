/*
 * ps3recomp - RSX raster geometry: the window transform, pixel ownership
 * (viewport clip, scissor, surface clip), the clear rectangle and the fragment
 * window conventions (SHADER_WINDOW), as pure functions. Header-only so the
 * D3D12 backend and libs/video/tests/test_raster_warp.c run the same code.
 *
 * The hardware model (docs/GROUND_TRUTH.md 5.2):
 *
 *  - SET_VIEWPORT_OFFSET 0x0A20 / SET_VIEWPORT_SCALE 0x0A30 (floats) ARE the
 *    x/y window transform: window = ndc * scale + offset per axis, fractions
 *    included, y counted down from row 0 of the surface.
 *      T2: PSL1GHT rsxSetViewport writes scale/offset exactly as given, next
 *          to the integer rect.
 *      T4: Mesa nouveau (MIT, NV30/NV40) nv30_validate_viewport writes
 *          VIEWPORT_TRANSLATE/SCALE from the API transform unrounded and
 *          derives the integer VIEWPORT_HORIZ/VERT from translate -/+ |scale|.
 *      T3: inFamous 2's viewport writer (EBOOT 0x501C90, called from 0x20B28C
 *          and 0x2E7C68) computes offset = (x + w/2, y + h/2), scale = (w/2,
 *          -h/2), z from the depth range, from an UNCLAMPED integer rect (y
 *          already flipped from its GL-style bottom-up rect, y = H - y1),
 *          while its scissor (0x501DF0, from 0x20B16C) is that rect clamped to
 *          the surface and flipped the same way (y = H - min(H, y1)) -- zero-
 *          sized (x 0, y H, w 0, h 0) when the rect is off the surface. So the
 *          title relies on the transform reaching past the surface and on the
 *          scissor to clip it; a negative x/y also wraps in the 16-bit integer
 *          rect (libgcm inserts w above the low 16 bits of x).
 *
 *  - The transform's own pixel clip is the image of the NDC square (the GL/D3D
 *    clip volume, -w <= x, y <= w; T2): pixels whose centre lies in
 *    [o - |s|, o + |s|) per axis. Whether NV40 gets it by exact clipping or by
 *    guard-band clipping plus the integer VIEWPORT_HORIZONTAL/VERTICAL rect is
 *    not public; for libgcm's own writer the two agree except where the rect
 *    wraps. RSX_VPCLIP_RECT is the other reading (an A/B), NONE neither.
 *
 *  - SET_SCISSOR 0x08C0 / 0x08C4 clips draws AND CLEAR_SURFACE.
 *      T2: GL 2.1 4.1.2 / 4.2.3 (the scissor test applies to Clear).
 *      T4: nouveau nv30_clear_render_target / nv30_clear_depth_stencil clear
 *          a sub-rectangle by programming SCISSOR_HORIZ/VERT and then
 *          CLEAR_BUFFERS; nv30_clear validates the GL scissor first, and with
 *          it off programs 0x10000000 (x 0, w 4096). A clear does not obey the
 *          viewport: nouveau's sub-rectangle clears leave VIEWPORT_HORIZ as it
 *          was. A zero-sized scissor keeps no pixel (the title writes one for
 *          an off-surface rect, see above).
 *
 *  - SET_SURFACE_CLIP_HORIZONTAL 0x0200 / _VERTICAL 0x0204 (PSL1GHT
 *    rsxSetSurface: x | width << 16) bounds both.
 *
 *  - SET_SHADER_WINDOW 0x1D88 (envytools COORD_CONVENTIONS): height bits 0-11,
 *    origin bit 12 (1 = bottom: WPOS.y = height - y), pixel centre bit 16 (0 =
 *    half-integer centres, 1 = integer: WPOS.xy - 0.5). It changes what the
 *    fragment program reads as f[WPOS], not where pixels land. T4: nouveau
 *    sets it from the fragment program's TGSI FS_COORD_ORIGIN /
 *    FS_COORD_PIXEL_CENTER properties (nvfx_fragprog.c), never adjusting the
 *    viewport for it, and advertises all four conventions as native. PSL1GHT
 *    rsxSetSurface writes origin 1 (bottom) with half centres, and the title's
 *    own transform puts NDC +1 on row 0 (scale.y < 0): rows are counted down
 *    from row 0 whatever the origin bit. Rasterisation samples pixel centres
 *    (i + 0.5, j + 0.5), as D3D does. f[WPOS] = (x, y, z, 1/w)
 *    (NV_fragment_program 3.11.1.1, T2).
 */
#ifndef RSX_RASTER_H
#define RSX_RASTER_H

#include <math.h>

/* [x0, x1) x [y0, y1) in surface pixels. Never x1 < x0: an empty rect has
 * x1 == x0 or y1 == y0. */
typedef struct { int x0, y0, x1, y1; } rsx_rect;

static inline rsx_rect rsx_rect_xywh(unsigned x, unsigned y, unsigned w, unsigned h)
{
    rsx_rect r;
    r.x0 = (int)x; r.y0 = (int)y; r.x1 = (int)(x + w); r.y1 = (int)(y + h);
    return r;
}

static inline rsx_rect rsx_rect_and(rsx_rect a, rsx_rect b)
{
    rsx_rect r;
    r.x0 = a.x0 > b.x0 ? a.x0 : b.x0;
    r.y0 = a.y0 > b.y0 ? a.y0 : b.y0;
    r.x1 = a.x1 < b.x1 ? a.x1 : b.x1;
    r.y1 = a.y1 < b.y1 ? a.y1 : b.y1;
    if (r.x1 < r.x0) r.x1 = r.x0;
    if (r.y1 < r.y0) r.y1 = r.y0;
    return r;
}

static inline int rsx_rect_empty(rsx_rect r) { return r.x1 <= r.x0 || r.y1 <= r.y0; }

static inline int rsx_rect_eq(rsx_rect a, rsx_rect b)
{
    return a.x0 == b.x0 && a.y0 == b.y0 && a.x1 == b.x1 && a.y1 == b.y1;
}

/* Does r cover all of a w x h surface? */
static inline int rsx_rect_covers(rsx_rect r, unsigned w, unsigned h)
{
    return r.x0 <= 0 && r.y0 <= 0 && r.x1 >= (int)w && r.y1 >= (int)h;
}

/* The guest registers raster geometry reads (rsx_state field names). */
typedef struct {
    float    sx, sy, ox, oy;        /* VIEWPORT_SCALE / VIEWPORT_OFFSET x, y  */
    unsigned vx, vy, vw, vh;        /* VIEWPORT_HORIZONTAL / _VERTICAL       */
    unsigned scx, scy, scw, sch;    /* SET_SCISSOR                           */
    unsigned cx, cy, cw, ch;        /* SURFACE_CLIP_HORIZONTAL / _VERTICAL   */
} rsx_raster_regs;

/* The viewport's own pixel clip (RASTER_VPCLIP). */
enum { RSX_VPCLIP_NONE = 0, RSX_VPCLIP_FOOTPRINT = 1, RSX_VPCLIP_RECT = 2 };

/* Is the x/y transform usable: finite, and a nonzero scale on both axes (all
 * zero = never programmed; the registers reset to 0 here). */
static inline int rsx_raster_xform_valid(float sx, float sy, float ox, float oy)
{
    const float big = 1.0e7f;
    return sx == sx && sy == sy && ox == ox && oy == oy &&
           sx != 0.0f && sy != 0.0f &&
           sx > -big && sx < big && sy > -big && sy < big &&
           ox > -big && ox < big && oy > -big && oy < big;
}

/* First pixel whose centre is at or right of / below edge e: ceil(e - 0.5),
 * clamped to +-2^20. */
static inline int rsx_raster_centre_edge(double e)
{
    double v = ceil(e - 0.5);
    if (!(v == v)) v = 0.0;
    if (v < -1048576.0) v = -1048576.0;
    if (v >  1048576.0) v =  1048576.0;
    return (int)v;
}

/* Pixels whose centre (i + 0.5, j + 0.5) lies in the image of the NDC square
 * under window = ndc * s + o -- what a rasteriser with the top-left rule
 * covers for a primitive exactly filling the square: [o - |s|, o + |s|) per
 * axis, the left / top edge in, the right / bottom edge out. */
static inline rsx_rect rsx_raster_footprint(float sx, float sy, float ox, float oy)
{
    const double ax = fabs((double)sx), ay = fabs((double)sy);
    rsx_rect r;
    r.x0 = rsx_raster_centre_edge((double)ox - ax);
    r.x1 = rsx_raster_centre_edge((double)ox + ax);
    r.y0 = rsx_raster_centre_edge((double)oy - ay);
    r.y1 = rsx_raster_centre_edge((double)oy + ay);
    if (r.x1 < r.x0) r.x1 = r.x0;
    if (r.y1 < r.y0) r.y1 = r.y0;
    return r;
}

/* The surface clip as a rect; w or h 0 (never programmed) = unbounded. */
static inline rsx_rect rsx_raster_surface_rect(unsigned cx, unsigned cy, unsigned cw, unsigned ch)
{
    return rsx_rect_xywh(cx, cy, cw ? cw : 4096u, ch ? ch : 4096u);
}

/* Pixel ownership of a draw: viewport clip (vpclip) & scissor (when
 * use_scissor) & surface clip. */
static inline rsx_rect rsx_raster_draw_own(const rsx_raster_regs* g, int vpclip, int use_scissor)
{
    rsx_rect r = rsx_raster_surface_rect(g->cx, g->cy, g->cw, g->ch);
    if (vpclip == RSX_VPCLIP_FOOTPRINT)
        r = rsx_rect_and(r, rsx_raster_footprint(g->sx, g->sy, g->ox, g->oy));
    else if (vpclip == RSX_VPCLIP_RECT)
        r = rsx_rect_and(r, rsx_rect_xywh(g->vx, g->vy, g->vw, g->vh));
    if (use_scissor)
        r = rsx_rect_and(r, rsx_rect_xywh(g->scx, g->scy, g->scw, g->sch));
    return r;
}

/* Pixels CLEAR_SURFACE writes: scissor & surface clip (no viewport). */
static inline rsx_rect rsx_raster_clear_own(const rsx_raster_regs* g)
{
    return rsx_rect_and(rsx_rect_xywh(g->scx, g->scy, g->scw, g->sch),
                        rsx_raster_surface_rect(g->cx, g->cy, g->cw, g->ch));
}

/* The guest's x/y window transform as a clip-space affine map for a host
 * viewport (0, 0, fw, fh):
 *     pos.xy = p.xy * scale + p.w * offset
 *     scale  = ( 2 sx / fw, -2 sy / fh)
 *     offset = ( 2 ox / fw - 1, 1 - 2 oy / fh)
 * D3D then maps NDC x to (x + 1) fw / 2 and y to (1 - y) fh / 2, i.e. back to
 * ndc * s + o (w is untouched, so interpolation and clipping in w are as
 * before). Computed in double: libgcm's s = (w/2, -h/2), o = (x + w/2,
 * y + h/2) on a full fw x fh surface gives exactly (1, 1) and (0, 0). */
static inline void rsx_raster_xy_epilogue(float sx, float sy, float ox, float oy,
                                          unsigned fw, unsigned fh, float scale[2], float offset[2])
{
    const double w = fw ? (double)fw : 1.0, h = fh ? (double)fh : 1.0;
    scale[0]  = (float)(2.0 * (double)sx / w);
    scale[1]  = (float)(-2.0 * (double)sy / h);
    offset[0] = (float)(2.0 * (double)ox / w - 1.0);
    offset[1] = (float)(1.0 - 2.0 * (double)oy / h);
}

/* The transform an integer viewport rect stands for when it is the D3D
 * viewport with identity x/y (the old path): s = (w/2, -h/2), o = (x + w/2,
 * y + h/2). */
static inline void rsx_raster_rect_xform(unsigned x, unsigned y, unsigned w, unsigned h, float s[2], float o[2])
{
    s[0] = (float)w * 0.5f;            s[1] = -(float)h * 0.5f;
    o[0] = (float)x + (float)w * 0.5f; o[1] = (float)y + (float)h * 0.5f;
}

/* How a D3D12 host carries the guest x/y transform. Two routes:
 *  1 (RSX_RASTER_ROUTE_VIEWPORT), for a window rect [o - |s|, o + |s|] with
 *    integer edges -- every libgcm transform (s = (w/2, -h/2), o = (x + w/2,
 *    y + h/2)), so every draw of inFamous 2 (EBOOT 0x501C90): the D3D viewport
 *    IS the transform -- TopLeft = o - |s|, size = 2 |s| per axis, an origin
 *    off the target included (D3D12 viewports may extend past the render
 *    target) -- and the VS epilogue only mirrors an axis whose guest scale has
 *    the other sign: posscale.xy = +-1, posoffset.xy = 0 (negation is exact).
 *    For a libgcm rect inside the target that is the old path's D3D state bit
 *    for bit. (Route 2 is NOT bit-identical there: D3D's (ndc' + 1) * fw / 2
 *    of the epilogue's ndc' = ndc * 2s / fw + 2o / fw - 1 rounds differently
 *    from the old (ndc + 1) * w / 2 + x -- on a frame whose w / fw is not
 *    dyadic the snapped vertices move by 1/256 px: WARP,
 *    raster-verify exp_nondyadic, 76 edge pixels in 192 triangles on 1280x720,
 *    interpolants off by up to 3e-4.)
 *  2 (RSX_RASTER_ROUTE_EPILOGUE): the viewport is the frame (0, 0, fw, fh) and
 *    the epilogue carries the whole map (rsx_raster_xy_epilogue). For a
 *    window rect with a fractional edge (D3D's own viewport clip is not the
 *    pixel-centre footprint there: WARP drops the row whose centre lies
 *    between the integer part of a fractional bottom edge and the edge,
 *    test_raster_warp "fractional"), one past D3D12's viewport range
 *    [-32768, 32767] (D3D12_VIEWPORT_BOUNDS_MIN/MAX), or when the caller needs
 *    geometry outside the NDC square kept (force_epilogue: RASTER_VPCLIP 0/2
 *    -- a D3D viewport always clips x/y to its own rect).
 * vp = TopLeftX, TopLeftY, Width, Height; k = posscale.xy, posoffset.xy. */
enum { RSX_RASTER_ROUTE_VIEWPORT = 1, RSX_RASTER_ROUTE_EPILOGUE = 2 };
static inline int rsx_raster_host_map(float sx, float sy, float ox, float oy, unsigned fw, unsigned fh,
                                      int force_epilogue, float vp[4], float k[4])
{
    const float ax = fabsf(sx), ay = fabsf(sy);
    const float x0 = ox - ax, y0 = oy - ay, w = 2.0f * ax, h = 2.0f * ay;
    if (!force_epilogue && x0 >= -32768.0f && y0 >= -32768.0f &&
        (double)x0 + (double)w <= 32767.0 && (double)y0 + (double)h <= 32767.0 &&
        floorf(x0) == x0 && floorf(y0) == y0 && floorf(w) == w && floorf(h) == h) {
        vp[0] = x0; vp[1] = y0; vp[2] = w; vp[3] = h;
        k[0] = sx > 0.0f ? 1.0f : -1.0f; k[1] = sy < 0.0f ? 1.0f : -1.0f;
        k[2] = 0.0f; k[3] = 0.0f;
        return RSX_RASTER_ROUTE_VIEWPORT;
    }
    float s2[2], o2[2];
    rsx_raster_xy_epilogue(sx, sy, ox, oy, fw, fh, s2, o2);
    vp[0] = 0.0f; vp[1] = 0.0f; vp[2] = (float)(fw ? fw : 1u); vp[3] = (float)(fh ? fh : 1u);
    k[0] = s2[0]; k[1] = s2[1]; k[2] = o2[0]; k[3] = o2[1];
    return RSX_RASTER_ROUTE_EPILOGUE;
}

/* Window position of an NDC point under the guest transform (the reference
 * the mechanism test rasterises against). */
static inline double rsx_raster_window(double ndc, float s, float o) { return ndc * (double)s + (double)o; }

/* SHADER_WINDOW fields. Height 0 in the 12-bit field is 4096. */
static inline unsigned rsx_shader_window_height(unsigned sw) { unsigned h = sw & 0xFFFu; return h ? h : 4096u; }
static inline int rsx_shader_window_bottom(unsigned sw) { return (int)((sw >> 12) & 1u); }
static inline int rsx_shader_window_center_int(unsigned sw) { return (int)((sw >> 16) & 1u); }

/* What the fragment program's f[WPOS].xy is, given D3D's SV_Position.xy
 * (pixel centre (i + 0.5, j + 0.5), j down from row 0):
 *     WPOS.x = pos.x + k[0]
 *     WPOS.y = pos.y * k[1] + k[2]          k[3] = the window height
 * origin bottom: y = height - pos.y; integer centres: both - 0.5. */
static inline void rsx_raster_wpos_consts(unsigned sw, float k[4])
{
    const float c = rsx_shader_window_center_int(sw) ? -0.5f : 0.0f;
    const float h = (float)rsx_shader_window_height(sw);
    const int bottom = rsx_shader_window_bottom(sw);
    k[0] = c;
    k[1] = bottom ? -1.0f : 1.0f;
    k[2] = bottom ? h + c : c;
    k[3] = h;
}

#endif /* RSX_RASTER_H */
