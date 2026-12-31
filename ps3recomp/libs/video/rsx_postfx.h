/*
 * ps3recomp - PC post-processing of the game's picture: anti-aliasing and
 * sharpening (libs/video/rsx_postfx.c for the D3D12 passes; the backend,
 * rsx_d3d12_backend.c, decides when they run).
 *
 * Two settings-store rows (libs/system/options.c, Graphics tab):
 *   aa       off | fast      "Off" is the PS3 picture: no pass, no pipeline,
 *                            no texture is created. "Fast" is one full-screen
 *                            edge-smoothing pass of our own (FXAA-class: luma,
 *                            a local-contrast threshold, the edge's direction,
 *                            a short search for the ends of the edge along it,
 *                            a sub-pixel blend).
 *   sharpen  0..100 (%)      0 is the PS3 picture (no pass). Otherwise a
 *                            contrast-adaptive sharpen of our own (CAS-like):
 *                            per pixel the min / max of the 3x3 cross give an
 *                            amount sqrt(saturate(min(mn, 1 - mx) / mx)),
 *                            scaled by the setting, that weighs a negative-lobe
 *                            cross (rsx_pfx_cas_weight below; the shader is the
 *                            same formula). It runs after the anti-aliasing.
 *
 * Where (the backend): only on host images, after every copy the title can
 * read back. A title hook names its final scene-composite program(s)
 * (rsx_postfx_set_scene_end): right after such a draw the display surface is
 * copied (the scene, before the HUD); at the end of the frame the passes read
 * that copy and write the presented picture, keeping the game's own pixel
 * wherever the finished frame differs from the copy (drawn after the scene:
 * HUD, text, menus). With no program named the passes take the whole frame.
 * Frames that draw a named movie program (rsx_postfx_set_movie) are left alone.
 *
 * Unit tests: tests/test_postfx.c (the pure parts below), tests/test_postfx_warp.c
 * (the D3D12 passes on WARP).
 */
#ifndef RSX_POSTFX_H
#define RSX_POSTFX_H

#include <math.h>
#include <stdlib.h>
#include <string.h>

/* ---- pure parts (no D3D; tested by tests/test_postfx.c) ------------------- */

enum { RSX_PFX_AA_OFF = 0, RSX_PFX_AA_FAST = 1 };

/* The aa row's text: "off" / "0" / "ps3" / "none" -> off,
 * "fast" / "fxaa" / "1" -> fast; anything else -1. Case and surrounding
 * spaces ignored. */
static inline int rsx_pfx_parse_aa(const char* s)
{
    char b[16];
    size_t k = 0;
    if (!s) return -1;
    while (*s == ' ' || *s == '\t') s++;
    for (; *s && k + 1 < sizeof b; s++) {
        char c = *s;
        if (c == ' ' || c == '\t' || c == '\r' || c == '\n') break;
        if (c >= 'A' && c <= 'Z') c = (char)(c - 'A' + 'a');
        b[k++] = c;
    }
    b[k] = 0;
    if (!strcmp(b, "off") || !strcmp(b, "0") || !strcmp(b, "ps3") || !strcmp(b, "none")) return RSX_PFX_AA_OFF;
    if (!strcmp(b, "fast") || !strcmp(b, "fxaa") || !strcmp(b, "1")) return RSX_PFX_AA_FAST;
    return -1;
}

/* The sharpen row's text: a whole percentage 0..100
 * (a trailing '%' allowed); anything else -1. */
static inline int rsx_pfx_parse_sharpen(const char* s)
{
    if (!s) return -1;
    while (*s == ' ' || *s == '\t') s++;
    if (*s < '0' || *s > '9') return -1;
    char* end;
    const long v = strtol(s, &end, 10);
    if (*end == '%') end++;
    while (*end == ' ' || *end == '\t' || *end == '\r' || *end == '\n') end++;
    if (*end || v < 0 || v > 100) return -1;
    return (int)v;
}

/* The sharpen's negative-lobe weight for one channel of one pixel: mn / mx
 * are the min / max over the 3x3 cross (centre, N, S, W, E), s the setting as
 * 0..1. amount = sqrt(saturate(min(mn, 1 - mx) / mx)) is high where the cross
 * has headroom on both sides (soft detail) and falls to 0 at strong edges and
 * near black or white, so those are left alone (no halos, no clipping); the
 * setting scales it to at most 1/5 (the weight's range is [-0.2, 0]). */
#define RSX_PFX_CAS_PEAK 0.2f
static inline float rsx_pfx_cas_weight(float mn, float mx, float s)
{
    float r = fminf(mn, 1.0f - mx) / fmaxf(mx, 1.0f / 65536.0f);
    r = r < 0.0f ? 0.0f : (r > 1.0f ? 1.0f : r);
    if (s < 0.0f) s = 0.0f;
    if (s > 1.0f) s = 1.0f;
    return -sqrtf(r) * s * RSX_PFX_CAS_PEAK;
}

/* The filtered value of one channel: c the centre, n / s / w / e its cross.
 * out = (c + wt * (n + s + w + e)) / (1 + 4 wt), clamped to [0, 1]: a
 * normalised kernel (weights sum to 1), so flat colour is unchanged; s = 0
 * gives wt = 0, the identity. The CPU twin of the shader (rsx_postfx.c). */
static inline float rsx_pfx_cas_px(float c, float n, float s_, float w, float e, float s)
{
    const float mn = fminf(fminf(fminf(n, s_), fminf(w, e)), c);
    const float mx = fmaxf(fmaxf(fmaxf(n, s_), fmaxf(w, e)), c);
    const float wt = rsx_pfx_cas_weight(mn, mx, s);
    float o = (c + wt * (n + s_ + w + e)) / (1.0f + 4.0f * wt);
    return o < 0.0f ? 0.0f : (o > 1.0f ? 1.0f : o);
}

/* RSX_PFX_SCENE_END=<hex id>[,<hex id>...] | frame | hook: up to `max`
 * program ids into ids; returns the count, 0 for "frame" (the whole frame,
 * no scene end), -1 for "hook" / empty (keep the title hook's list), -2 for a
 * malformed list. */
static inline int rsx_pfx_parse_ids(const char* s, unsigned* ids, int max)
{
    if (!s || !*s || !strcmp(s, "hook")) return -1;
    if (!strcmp(s, "frame") || !strcmp(s, "none")) return 0;
    int n = 0;
    while (*s) {
        while (*s == ' ' || *s == ',') s++;
        if (!*s) break;
        char* end;
        const unsigned long long v = strtoull(s, &end, 16);
        if (end == s || v == 0 || v > 0xFFFFFFFFull || n >= max) return -2;
        ids[n++] = (unsigned)v;
        s = end;
        while (*s == ' ') s++;
        if (*s && *s != ',') return -2;
    }
    return n ? n : -2;
}

/* The passes for a frame: aa (RSX_PFX_AA_*), sharpen 0..100, masked (a scene
 * copy and the finished frame are there: keep the game's pixel where they
 * differ). Fills up to 2 steps in order; returns their count (0 = nothing to
 * do: the PS3 picture). A step's src is the scene (0) or the previous step's
 * output (1); dst is the temporary texture (0) or the presented picture (1);
 * only the step writing the presented picture applies the mask. */
enum { RSX_PFX_FXAA = 1, RSX_PFX_CAS = 2 };
typedef struct { int kind, src_prev, dst_out, masked; } rsx_pfx_step;
static inline int rsx_pfx_plan(int aa, int sharpen, int masked, rsx_pfx_step* st)
{
    int n = 0;
    const int a = aa == RSX_PFX_AA_FAST, c = sharpen > 0 && sharpen <= 100;
    if (a) { st[n].kind = RSX_PFX_FXAA; st[n].src_prev = 0; st[n].dst_out = !c; st[n].masked = !c && masked; n++; }
    if (c) { st[n].kind = RSX_PFX_CAS; st[n].src_prev = a; st[n].dst_out = 1; st[n].masked = masked; n++; }
    return n;
}

/* ---- the D3D12 passes (rsx_postfx.c) --------------------------------------- */
/* (RSX_PFX_NO_D3D12: a title's code that only names its programs, without the D3D12 headers) */
#if defined(_WIN32) && !defined(RSX_PFX_NO_D3D12)
#include <d3d12.h>
#ifdef __cplusplus
extern "C" {
#endif

/* One full-screen pass: kind RSX_PFX_FXAA or RSX_PFX_CAS over src (w x h,
 * fmt, PIXEL_SHADER_RESOURCE) into rtv (w x h, dfmt, RENDER_TARGET). With
 * scene and final (both w x h, PIXEL_SHADER_RESOURCE) the pass keeps final's
 * pixel wherever final != scene (RGB) and writes the filtered one elsewhere,
 * with final's alpha; without them every pixel is filtered (src's alpha).
 * sharpen 0..1 (CAS). maskvis: tint the kept pixels (debug). Changes the
 * list's root signature, pipeline, descriptor heaps, render targets,
 * viewport, scissor and topology. 0 = not drawn (logged once). */
int rsx_pfx_pass(ID3D12Device* dev, ID3D12GraphicsCommandList* cl, int kind, ID3D12Resource* src,
                 ID3D12Resource* scene, ID3D12Resource* final_, DXGI_FORMAT fmt, unsigned w, unsigned h,
                 D3D12_CPU_DESCRIPTOR_HANDLE rtv, DXGI_FORMAT dfmt, float sharpen, int maskvis);

/* Pipelines created so far (0 until the first pass: the PS3 values create none). */
int rsx_pfx_pipelines(void);

/* A compile or pipeline creation failed: no pass runs again this session. */
int rsx_pfx_failed(void);

#ifdef __cplusplus
}
#endif
#endif /* _WIN32 */

/* ---- backend API (rsx_d3d12_backend.c) ------------------------------------- */
#ifdef __cplusplus
extern "C" {
#endif
/* The title's final scene-composite fragment program(s), by the 32-bit id
 * the RSX_CAP manifest prints (fphash=): the passes take the picture right
 * after such a draw into the presented display surface, before the HUD.
 * n = 0: none (the whole frame). Up to 8; any time (read per frame). */
void rsx_postfx_set_scene_end(const unsigned* ids, int n);
/* Movie programs: a frame that draws one gets no pass. Up to 8. */
void rsx_postfx_set_movie(const unsigned* ids, int n);
#ifdef __cplusplus
}
#endif

#endif /* RSX_POSTFX_H */
