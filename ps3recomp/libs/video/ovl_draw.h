/*
 * ps3recomp - the options overlay's draw list (header-only, OS-free apart
 * from the font header's types).
 *
 * Everything the overlay draws is a quad with a mode the pixel shader
 * resolves analytically: rounded rectangles (filled or as a border) from a
 * signed distance with 1-pixel anti-aliasing, soft shadows, triangles
 * (arrows) and text glyphs copied 1:1 from the GDI atlas (point sampling at
 * integer pixel positions). One PSO, one texture, premultiplied alpha, one
 * DrawInstanced per scissor run (ovl_gpu.h records it).
 */
#ifndef PS3RECOMP_OVL_DRAW_H
#define PS3RECOMP_OVL_DRAW_H

#include <math.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>
#include "ovl_font_gdi.h"

enum { OVL_M_RRECT = 0, OVL_M_TEXT = 1, OVL_M_SHADOW = 2, OVL_M_TRI = 3 };

typedef struct {
    float x, y;          /* pixel position */
    float u, v;          /* atlas texel coordinates (text) */
    float lx, ly;        /* position relative to the shape's centre (pixels) */
    float hx, hy;        /* the shape's half size */
    float r, g, b, a;    /* premultiplied colour */
    float radius, border, mode, extra;   /* extra: shadow feather / triangle direction */
} ovl_vtx;

#define OVL_MAXCMD 128
typedef struct { int x0, y0, x1, y1; unsigned first, count; } ovl_cmd;

typedef struct {
    ovl_vtx* v; unsigned nv, cap;
    ovl_cmd  cmd[OVL_MAXCMD]; int ncmd;
    const ovl_font* font;
    int W, H;
    int oom;             /* an allocation failed: the frame is incomplete */
} ovl_list;

typedef struct { float r, g, b, a; } ovl_rgba;

static inline ovl_rgba ovl_col(unsigned rgb, float a)   /* 0xRRGGBB, straight alpha -> premultiplied */
{
    ovl_rgba c = { ((rgb >> 16) & 255) / 255.0f * a, ((rgb >> 8) & 255) / 255.0f * a, (rgb & 255) / 255.0f * a, a };
    return c;
}

static inline void ovl_begin(ovl_list* L, int W, int H, const ovl_font* f)
{
    L->nv = 0; L->W = W; L->H = H; L->font = f; L->oom = 0;
    L->cmd[0].x0 = 0; L->cmd[0].y0 = 0; L->cmd[0].x1 = W; L->cmd[0].y1 = H; L->cmd[0].first = 0; L->cmd[0].count = 0;
    L->ncmd = 1;
}

static inline void ovl_list_free(ovl_list* L) { free(L->v); memset(L, 0, sizeof *L); }

static inline void ovl_scissor(ovl_list* L, int x0, int y0, int x1, int y1)
{
    if (x0 < 0) x0 = 0;
    if (y0 < 0) y0 = 0;
    if (x1 > L->W) x1 = L->W;
    if (y1 > L->H) y1 = L->H;
    if (x1 < x0) x1 = x0;
    if (y1 < y0) y1 = y0;
    ovl_cmd* c = &L->cmd[L->ncmd - 1];
    if (c->count == 0) { c->x0 = x0; c->y0 = y0; c->x1 = x1; c->y1 = y1; c->first = L->nv; return; }
    if (L->ncmd == OVL_MAXCMD) return;
    c = &L->cmd[L->ncmd++];
    c->x0 = x0; c->y0 = y0; c->x1 = x1; c->y1 = y1; c->first = L->nv; c->count = 0;
}

static inline ovl_vtx* ovl_alloc(ovl_list* L, unsigned n)
{
    if (L->nv + n > L->cap) {
        unsigned cap = L->cap ? L->cap * 2 : 8192;
        while (L->nv + n > cap) cap *= 2;
        ovl_vtx* nvp = (ovl_vtx*)realloc(L->v, (size_t)cap * sizeof(ovl_vtx));
        if (!nvp) { L->oom = 1; return NULL; }
        L->v = nvp; L->cap = cap;
    }
    ovl_vtx* p = L->v + L->nv;
    L->nv += n;
    L->cmd[L->ncmd - 1].count += n;
    return p;
}

/* A quad covering [x0,x1]x[y0,y1] (+pad for AA / shadow), 6 vertices. top / bot: a vertical gradient. */
static inline void ovl_quad(ovl_list* L, float x0, float y0, float x1, float y1, float pad,
                            ovl_rgba top, ovl_rgba bot, float radius, float border, int mode, float extra,
                            float u0, float v0, float u1, float v1)
{
    float cx = (x0 + x1) * 0.5f, cy = (y0 + y1) * 0.5f, hx = (x1 - x0) * 0.5f, hy = (y1 - y0) * 0.5f;
    float X0 = x0 - pad, Y0 = y0 - pad, X1 = x1 + pad, Y1 = y1 + pad;
    const float xs[6] = { X0, X1, X0, X0, X1, X1 }, ys[6] = { Y0, Y0, Y1, Y1, Y0, Y1 };
    const float us[6] = { u0, u1, u0, u0, u1, u1 }, vs[6] = { v0, v0, v1, v1, v0, v1 };
    ovl_vtx* v = ovl_alloc(L, 6);
    if (!v) return;
    for (int i = 0; i < 6; i++) {
        float t = (y1 > y0) ? (ys[i] - y0) / (y1 - y0) : 0.0f;
        if (t < 0) t = 0;
        if (t > 1) t = 1;
        v[i].x = xs[i]; v[i].y = ys[i]; v[i].u = us[i]; v[i].v = vs[i];
        v[i].lx = xs[i] - cx; v[i].ly = ys[i] - cy; v[i].hx = hx; v[i].hy = hy;
        v[i].r = top.r + (bot.r - top.r) * t; v[i].g = top.g + (bot.g - top.g) * t;
        v[i].b = top.b + (bot.b - top.b) * t; v[i].a = top.a + (bot.a - top.a) * t;
        v[i].radius = radius; v[i].border = border; v[i].mode = (float)mode; v[i].extra = extra;
    }
}

static inline void ovl_rect(ovl_list* L, float x0, float y0, float x1, float y1, ovl_rgba c, float radius)
{ ovl_quad(L, x0, y0, x1, y1, 1.0f, c, c, radius, 0.0f, OVL_M_RRECT, 0, 0, 0, 0, 0); }
static inline void ovl_rect_v(ovl_list* L, float x0, float y0, float x1, float y1, ovl_rgba top, ovl_rgba bot, float radius)
{ ovl_quad(L, x0, y0, x1, y1, 1.0f, top, bot, radius, 0.0f, OVL_M_RRECT, 0, 0, 0, 0, 0); }
static inline void ovl_frame(ovl_list* L, float x0, float y0, float x1, float y1, ovl_rgba c, float radius, float w)
{ ovl_quad(L, x0, y0, x1, y1, 1.0f, c, c, radius, w, OVL_M_RRECT, 0, 0, 0, 0, 0); }
static inline void ovl_shadow(ovl_list* L, float x0, float y0, float x1, float y1, ovl_rgba c, float radius, float feather)
{ ovl_quad(L, x0, y0, x1, y1, feather * 2.0f, c, c, radius, 0.0f, OVL_M_SHADOW, feather, 0, 0, 0, 0); }
static inline void ovl_circle(ovl_list* L, float cx, float cy, float r, ovl_rgba c, float border)
{ ovl_quad(L, cx - r, cy - r, cx + r, cy + r, 1.0f, c, c, r, border, OVL_M_RRECT, 0, 0, 0, 0, 0); }
/* dir: 0 up, 1 right, 2 down, 3 left; border > 0: outline */
static inline void ovl_tri(ovl_list* L, float cx, float cy, float r, int dir, ovl_rgba c, float border)
{ ovl_quad(L, cx - r, cy - r, cx + r, cy + r, 1.0f, c, c, 0.0f, border, OVL_M_TRI, (float)dir, 0, 0, 0, 0); }

/* Text at (x, baseline y), snapped to integer pixels. Returns the advance. */
static inline float ovl_text(ovl_list* L, int face, float x, float y, const char* s, ovl_rgba c)
{
    const ovl_font* F = L->font;
    if (!F || !s) return 0;
    const ovl_face* fc = &F->face[face];
    float pen = floorf(x + 0.5f), base = floorf(y + 0.5f);
    int prev = -1;
    for (const unsigned char* p = (const unsigned char*)s; *p; ) {
        unsigned cp = ovl_utf8_next(&p);
        int i = ovl_font_index(cp);
        if (i < 0 || !fc->g[i].present) i = ovl_font_index('?');
        if (prev >= 0) pen += ovl_font_kern(fc, prev, i);
        const ovl_glyph* g = &fc->g[i];
        if (g->w && g->h) {   /* every glyph at an integer pixel (supersampled faces have fractional advances) */
            float gx = floorf(pen + 0.5f) + g->ox, gy = base + g->oy;
            ovl_quad(L, gx, gy, gx + g->w, gy + g->h, 0.0f, c, c, 0, 0, OVL_M_TEXT, 0,
                     (float)g->x, (float)g->y, (float)(g->x + g->w), (float)(g->y + g->h));
        }
        pen += g->adv;
        prev = i;
    }
    return ceilf(pen - floorf(x + 0.5f) - 0.01f);
}

static inline float ovl_text_w(const ovl_list* L, int face, const char* s)
{ return L->font && s ? ceilf(ovl_font_measure(L->font, face, s) - 0.01f) : 0.0f; }

/* Text cut to maxw with an ellipsis when it does not fit. */
static inline float ovl_text_fit(ovl_list* L, int face, float x, float y, const char* s, ovl_rgba c, float maxw)
{
    if (!s) return 0;
    if (ovl_text_w(L, face, s) <= maxw) return ovl_text(L, face, x, y, s, c);
    char buf[256];
    size_t n = strlen(s);
    if (n > sizeof buf - 4) n = sizeof buf - 4;
    while (n > 0) {
        while (n > 0 && ((unsigned char)s[n] & 0xC0) == 0x80) n--;   /* not inside a UTF-8 sequence */
        memcpy(buf, s, n);
        memcpy(buf + n, "\xE2\x80\xA6", 4);                             /* ... */
        if (ovl_text_w(L, face, buf) <= maxw) break;
        n--;
    }
    if (!n) return 0;
    return ovl_text(L, face, x, y, buf, c);
}

#endif /* PS3RECOMP_OVL_DRAW_H */
