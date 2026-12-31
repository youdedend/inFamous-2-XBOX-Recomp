/*
 * ps3recomp - the options overlay's glyph atlas (header-only, Windows).
 *
 * Text comes from a Windows system font (Segoe UI) rasterised with GDI: no
 * font file ships and nothing new is linked (gdi32 already is).
 * GetGlyphOutlineW(GGO_GRAY8_BITMAP) gives a hinted, 65-level coverage bitmap
 * per glyph at the exact pixel size, so text drawn 1:1 at integer positions
 * (the renderer point-samples the atlas) is as crisp as GDI's own at any
 * window size, DPI or aspect. One R8 atlas holds every face (size x weight)
 * of one UI scale; the overlay builds a new one on a worker thread when the
 * scale changes and keeps drawing with the old one until it is ready.
 *
 * Small faces (below OVL_FONT_SS_BELOW = 22 px) are rasterised by GDI at 4x their
 * size and box-filtered down, with fractional advances: GDI's hinting at 11-21
 * px snaps stems so hard that glyph widths drift by a pixel (Segoe UI's 'm' at
 * 15 px: 10 px of ink in a 13 px advance, so every "m" is followed by a gap).
 * At 4x the hinting is only a nudge, so shapes and spacing stay the design's;
 * each glyph is still placed at an integer pixel (the pen is fractional).
 *
 * Glyphs: ASCII 32..126 plus OVL_FONT_NEXTRA symbols (arrows, x, bullet, ...).
 * Kerning: GetKerningPairsW, looked up in a per-face table.
 */
#ifndef PS3RECOMP_OVL_FONT_GDI_H
#define PS3RECOMP_OVL_FONT_GDI_H

#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <windows.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <math.h>

#define OVL_FONT_MAXFACE   8
#define OVL_FONT_FIRST     32
#define OVL_FONT_LAST      126
#define OVL_FONT_NEXTRA    20
#define OVL_FONT_NGLYPH    (OVL_FONT_LAST - OVL_FONT_FIRST + 1 + OVL_FONT_NEXTRA)
#ifndef OVL_FONT_SS_BELOW
#define OVL_FONT_SS_BELOW  22       /* faces smaller than this (px) are supersampled 4x */
#endif

typedef struct {
    unsigned short x, y, w, h;   /* atlas rectangle */
    short ox, oy;                /* bitmap top-left relative to the pen (y down, baseline 0) */
    float adv;                   /* advance (fractional for supersampled faces) */
    unsigned char present;
} ovl_glyph;

typedef struct {
    int px, weight;
    int ascent, descent, line;   /* pixels */
    ovl_glyph g[OVL_FONT_NGLYPH];
    signed char* kern;           /* OVL_FONT_NGLYPH^2 pair adjustments in quarter pixels, or NULL */
    int ss;                      /* 1: GDI-hinted at the size; 4: rasterised 4x and box-filtered */
} ovl_face;

typedef struct {
    int w, h;
    unsigned char* pix;          /* 8-bit coverage, w*h */
    ovl_face face[OVL_FONT_MAXFACE];
    int nface;
    float scale;                 /* the UI scale the faces were built for */
    double build_ms;
    char family[64];             /* the face GDI actually used */
} ovl_font;

/* extra code points after ASCII */
static const unsigned short ovl_font_extra[OVL_FONT_NEXTRA] = {
    0x00B0 /* degree */, 0x00D7 /* times */, 0x2013, 0x2014, 0x2026 /* ellipsis */, 0x2022 /* bullet */,
    0x2190, 0x2192, 0x2191, 0x2193 /* arrows */, 0x00B7, 0x2212 /* minus */, 0x2122, 0x00A9,
    0x25B8, 0x25BE, 0x2264, 0x2265, 0x00BD, 0x2715 };

static inline int ovl_font_index(unsigned cp)
{
    if (cp >= OVL_FONT_FIRST && cp <= OVL_FONT_LAST) return (int)(cp - OVL_FONT_FIRST);
    for (int i = 0; i < OVL_FONT_NEXTRA; i++) if (ovl_font_extra[i] == cp) return OVL_FONT_LAST - OVL_FONT_FIRST + 1 + i;
    return -1;
}
static inline unsigned ovl_font_cp(int idx)
{
    return idx <= OVL_FONT_LAST - OVL_FONT_FIRST ? (unsigned)(idx + OVL_FONT_FIRST)
                                                 : ovl_font_extra[idx - (OVL_FONT_LAST - OVL_FONT_FIRST + 1)];
}

/* Next code point of a UTF-8 string (advances *p). */
static inline unsigned ovl_utf8_next(const unsigned char** pp)
{
    const unsigned char* p = *pp;
    unsigned cp = *p++;
    if (cp >= 0xE0 && p[0] && p[1]) { cp = ((cp & 15) << 12) | ((p[0] & 63) << 6) | (p[1] & 63); p += 2; }
    else if (cp >= 0xC0 && p[0]) { cp = ((cp & 31) << 6) | (p[0] & 63); p += 1; }
    *pp = p;
    return cp;
}

static inline int ovl_font_fdiv(int a, int b) { return a >= 0 ? a / b : -((-a + b - 1) / b); }

static inline void ovl_font_free(ovl_font* F)
{
    if (!F) return;
    for (int i = 0; i < F->nface; i++) free(F->face[i].kern);
    free(F->pix);
    memset(F, 0, sizeof *F);
}

/* Build an atlas holding nf faces {px, weight}. Returns 0 on failure. */
static inline int ovl_font_build(ovl_font* F, const char* family, const int (*faces)[2], int nf, float scale)
{
    LARGE_INTEGER f0, f1, fq;
    QueryPerformanceFrequency(&fq); QueryPerformanceCounter(&f0);
    memset(F, 0, sizeof *F);
    F->scale = scale;
    snprintf(F->family, sizeof F->family, "%s", family);
    HDC dc = CreateCompatibleDC(NULL);
    if (!dc) return 0;
    typedef struct { unsigned char* bmp; int w, h, face, idx; } tmpg;
    tmpg* tg = (tmpg*)calloc((size_t)nf * OVL_FONT_NGLYPH, sizeof(tmpg));
    if (!tg) { DeleteDC(dc); return 0; }
    int ntg = 0;
    const MAT2 ident = { {0, 1}, {0, 0}, {0, 0}, {0, 1} };
    const UINT ggo = GGO_GRAY8_BITMAP;   /* hinted at the exact size (GGO_UNHINTED has no effect on bitmaps) */
    /* GGO's 65 levels are linear coverage; GDI's own grayscale TextOut of light text on a dark ground
     * (what the overlay draws) lifts partial pixels about as sqrt(c), which keeps thin stems from looking
     * faint and the spacing after them from looking too wide at small sizes ("m any"). Below 1/16 the
     * curve is linear (no halo); 0 and 64 stay 0 and 255. */
    unsigned char cov[65];
    for (int v = 0; v <= 64; v++) {
        const double c = v / 64.0;
        const double a = c < 1.0 / 16.0 ? c * 4.0 : sqrt(c);
        cov[v] = (unsigned char)(a * 255.0 + 0.5);
    }
    wchar_t wfam[64];
    MultiByteToWideChar(CP_UTF8, 0, family, -1, wfam, 64);
    for (int fi = 0; fi < nf && fi < OVL_FONT_MAXFACE; fi++) {
        ovl_face* fc = &F->face[fi];
        fc->px = faces[fi][0]; fc->weight = faces[fi][1];
        const int ss = fc->px < OVL_FONT_SS_BELOW ? 4 : 1;
        fc->ss = ss;
        HFONT hf = CreateFontW(-fc->px * ss, 0, 0, 0, fc->weight, FALSE, FALSE, FALSE, DEFAULT_CHARSET,
                               OUT_TT_ONLY_PRECIS, CLIP_DEFAULT_PRECIS, ANTIALIASED_QUALITY,
                               DEFAULT_PITCH | FF_SWISS, wfam);
        HGDIOBJ old = SelectObject(dc, hf);
        if (fi == 0) {
            wchar_t used[64] = {0};
            if (GetTextFaceW(dc, 64, used))
                WideCharToMultiByte(CP_UTF8, 0, used, -1, F->family, (int)sizeof F->family, NULL, NULL);
        }
        TEXTMETRICW tm; GetTextMetricsW(dc, &tm);
        fc->ascent = (tm.tmAscent + ss / 2) / ss; fc->descent = (tm.tmDescent + ss / 2) / ss;
        fc->line = (tm.tmHeight + tm.tmExternalLeading + ss / 2) / ss;
        WORD gi[OVL_FONT_NGLYPH];
        wchar_t cps[OVL_FONT_NGLYPH];
        for (int i = 0; i < OVL_FONT_NGLYPH; i++) cps[i] = (wchar_t)ovl_font_cp(i);
        GetGlyphIndicesW(dc, cps, OVL_FONT_NGLYPH, gi, GGI_MARK_NONEXISTING_GLYPHS);
        for (int i = 0; i < OVL_FONT_NGLYPH; i++) {
            ovl_glyph* g = &fc->g[i];
            if (gi[i] == 0xFFFF) continue;
            GLYPHMETRICS gm;
            DWORD need = GetGlyphOutlineW(dc, cps[i], ggo, &gm, 0, NULL, &ident);
            if (need == GDI_ERROR) continue;
            g->present = 1;
            g->adv = (float)gm.gmCellIncX / (float)ss;
            /* the ss x ss cells of the target pixels: the pen (x = 0) and the baseline (y = 0) are cell edges */
            const int ox = ovl_font_fdiv(gm.gmptGlyphOrigin.x, ss), oy = ovl_font_fdiv(-gm.gmptGlyphOrigin.y, ss);
            g->ox = (short)ox;
            g->oy = (short)oy;
            if (!need || cps[i] == ' ') continue;          /* blank glyph */
            unsigned char* raw = (unsigned char*)malloc(need);
            if (!raw) continue;
            GetGlyphOutlineW(dc, cps[i], ggo, &gm, need, raw, &ident);
            const int pitch = (int)((gm.gmBlackBoxX + 3) & ~3u);
            const int w4 = (int)gm.gmBlackBoxX, h4 = (int)gm.gmBlackBoxY;
            const int sx = gm.gmptGlyphOrigin.x - ox * ss, sy = -gm.gmptGlyphOrigin.y - oy * ss;   /* 0..ss-1 */
            tmpg* t = &tg[ntg++];
            t->w = (sx + w4 + ss - 1) / ss; t->h = (sy + h4 + ss - 1) / ss; t->face = fi; t->idx = i;
            t->bmp = (unsigned char*)malloc((size_t)t->w * t->h);
            unsigned* acc = (unsigned*)calloc((size_t)t->w * t->h, sizeof(unsigned));
            if (acc)
                for (int y = 0; y < h4; y++)
                    for (int x = 0; x < w4; x++) {
                        const unsigned v = raw[y * pitch + x];          /* 0..64 */
                        acc[((sy + y) / ss) * t->w + (sx + x) / ss] += v > 64 ? 64 : v;
                    }
            const unsigned full = 64u * (unsigned)(ss * ss);
            for (int k = 0; k < t->w * t->h; k++) {
                const unsigned a = acc ? acc[k] : 0;
                t->bmp[k] = cov[(a * 64u + full / 2) / full];
            }
            free(acc);
            free(raw);
        }
        DWORD nk = GetKerningPairsW(dc, 0, NULL);
        if (nk) {
            KERNINGPAIR* kp = (KERNINGPAIR*)malloc(nk * sizeof(KERNINGPAIR));
            fc->kern = (signed char*)calloc((size_t)OVL_FONT_NGLYPH * OVL_FONT_NGLYPH, 1);
            if (kp && fc->kern) {
                nk = GetKerningPairsW(dc, nk, kp);
                for (DWORD k = 0; k < nk; k++) {
                    int a = ovl_font_index(kp[k].wFirst), b = ovl_font_index(kp[k].wSecond);
                    int d = (kp[k].iKernAmount * 4 + (kp[k].iKernAmount >= 0 ? ss / 2 : -ss / 2)) / ss;   /* quarter px */
                    if (a < 0 || b < 0 || !d) continue;
                    if (d < -127) d = -127;
                    if (d > 127) d = 127;
                    fc->kern[a * OVL_FONT_NGLYPH + b] = (signed char)d;
                }
            }
            free(kp);
        }
        SelectObject(dc, old);
        DeleteObject(hf);
        F->nface = fi + 1;
    }
    DeleteDC(dc);
    /* shelf pack, 512 wide (1024 when the faces are large) */
    int W = 512, x = 1, y = 1, shelf = 0;
    long long total = 0;
    for (int i = 0; i < ntg; i++) total += (long long)(tg[i].w + 2) * (tg[i].h + 2);
    if (total > 512LL * 400) W = 1024;
    if (total > 1024LL * 900) W = 2048;
    for (int i = 0; i < ntg; i++) {
        if (x + tg[i].w + 1 > W) { x = 1; y += shelf + 1; shelf = 0; }
        ovl_glyph* g = &F->face[tg[i].face].g[tg[i].idx];
        g->x = (unsigned short)x; g->y = (unsigned short)y; g->w = (unsigned short)tg[i].w; g->h = (unsigned short)tg[i].h;
        x += tg[i].w + 1;
        if (tg[i].h > shelf) shelf = tg[i].h;
    }
    int H = y + shelf + 1, H2 = 64;
    while (H2 < H) H2 *= 2;
    F->w = W; F->h = H2;
    F->pix = (unsigned char*)calloc((size_t)W * H2, 1);
    for (int i = 0; i < ntg; i++) {
        ovl_glyph* g = &F->face[tg[i].face].g[tg[i].idx];
        if (F->pix)
            for (int yy = 0; yy < g->h; yy++) memcpy(F->pix + (size_t)(g->y + yy) * W + g->x, tg[i].bmp + yy * g->w, g->w);
        free(tg[i].bmp);
    }
    free(tg);
    QueryPerformanceCounter(&f1);
    F->build_ms = (double)(f1.QuadPart - f0.QuadPart) * 1000.0 / (double)fq.QuadPart;
    return F->pix != NULL && F->nface == nf;
}

static inline float ovl_font_kern(const ovl_face* fc, int a, int b)
{
    return fc->kern ? (float)fc->kern[a * OVL_FONT_NGLYPH + b] * 0.25f : 0.0f;
}

/* Width of a UTF-8 string in pixels (fractional for supersampled faces). */
static inline float ovl_font_measure(const ovl_font* F, int face, const char* s)
{
    const ovl_face* fc = &F->face[face];
    float w = 0;
    int prev = -1;
    for (const unsigned char* p = (const unsigned char*)s; p && *p; ) {
        unsigned cp = ovl_utf8_next(&p);
        int i = ovl_font_index(cp);
        if (i < 0 || !fc->g[i].present) i = ovl_font_index('?');
        if (prev >= 0) w += ovl_font_kern(fc, prev, i);
        w += fc->g[i].adv;
        prev = i;
    }
    return w;
}

#endif /* PS3RECOMP_OVL_FONT_GDI_H */
