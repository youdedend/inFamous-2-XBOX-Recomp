/*
 * ps3recomp - internal resolution scaling: the surface classifier (pure).
 * Header-only; the census (rsx_res_census.c) feeds it from the D3D12 backend's
 * records and libs/video/tests/test_res_scale.c feeds it a synthetic frame.
 *
 * A node is a surface key: a colour surface (offset, guest w x h, RSX format)
 * or a zeta binding (zeta offset, the w x h of the target it was bound with --
 * one zeta offset bound with targets of two sizes is two nodes, because the
 * two uses never share a host size: 0xF770000 is the reflection's 256x256
 * depth and the particles' 512x288 depth). The class decides the factor.
 *
 * Classes are propagated over the batch's binding graph (critique C8): within
 * one op, target A, its MRT planes and its zeta node are unioned (union-find),
 * so every plane and the zeta take ONE factor. The rules then run on the
 * group's union of flags, first match wins (design 3.2, with the critique's
 * corrections):
 *   tiny    w * h < 4096                                   -> 1 always
 *   main    a display buffer or its redirected alias, or the display size
 *   shadow  a zeta sampled through a DEPTH-mode unit (shadow compare), with
 *           the colour planes bound with it
 *   scene   a screen fraction drawn by depth-tested geometry
 *   aux     not screen-shaped, drawn by depth-tested geometry
 *   post    a screen fraction or a separable pass of one, drawn only by
 *           full-screen passes
 *   other   anything else                                  -> 1
 * Every member of a group has the same guest size (MRT planes share the op's
 * clip, a zeta node is keyed by it), so size rules are uniform per group.
 * Rules that need batch knowledge (depth-tested geometry, full-screen only,
 * sampled as depth) are only known after a batch: a key's first frame is
 * provisional (C8). READ units only: the census passes fp_texmask-filtered
 * reads (C1/C6), never the units merely left set.
 */
#ifndef RSX_RES_CLASS_H
#define RSX_RES_CLASS_H

#include <string.h>
#include "rsx_res_scale.h"

#define RSX_RC_MAX 256

enum { RSX_RC_TINY = 0, RSX_RC_MAIN, RSX_RC_SHADOW, RSX_RC_SCENE, RSX_RC_AUX, RSX_RC_POST,
       RSX_RC_OTHER, RSX_RC_NCLASS };

static inline const char* rsx_rc_name(unsigned c)
{
    static const char* const n[RSX_RC_NCLASS] = { "tiny", "main", "shadow", "scene", "aux", "post", "other" };
    return c < RSX_RC_NCLASS ? n[c] : "?";
}

/* Node flags (what the batches showed). */
#define RSX_RC_F_DISPLAY  0x01u   /* a display buffer or its redirected alias      */
#define RSX_RC_F_GEOM     0x02u   /* drawn by geometry (not a full-screen pass)    */
#define RSX_RC_F_ZGEOM    0x04u   /* ... with the depth test on                    */
#define RSX_RC_F_FS       0x08u   /* drawn by a full-screen pass                   */
#define RSX_RC_F_DEPTHTEX 0x10u   /* (zeta) read through a DEPTH-mode unit         */
#define RSX_RC_F_CLEARED  0x20u   /* cleared                                       */

typedef struct {
    unsigned off, w, h, fmt;   /* fmt: RSX surface colour format; 0 for a zeta */
    int zeta;
} rsx_rc_key;

typedef struct {
    rsx_rc_key k;
    int parent;
    unsigned flags;            /* this key's own flags */
    unsigned gflags;           /* (at a root) the union of its group's flags */
} rsx_rc_node;

typedef struct {
    rsx_rc_node n[RSX_RC_MAX];
    int count, full;
    unsigned dispw, disph;     /* the guest display size (1280x720) */
} rsx_rc_table;

static inline void rsx_rc_init(rsx_rc_table* t, unsigned dispw, unsigned disph)
{
    memset(t, 0, sizeof *t);
    t->dispw = dispw; t->disph = disph;
}

static inline int rsx_rc_key_eq(const rsx_rc_key* a, const rsx_rc_key* b)
{
    return a->off == b->off && a->w == b->w && a->h == b->h && a->zeta == b->zeta &&
           (a->zeta || a->fmt == b->fmt);
}

static inline int rsx_rc_find(const rsx_rc_table* t, const rsx_rc_key* k)
{
    for (int i = 0; i < t->count; i++) if (rsx_rc_key_eq(&t->n[i].k, k)) return i;
    return -1;
}

/* -1 when the table is full (t->full counts the misses). */
static inline int rsx_rc_add(rsx_rc_table* t, const rsx_rc_key* k)
{
    int i = rsx_rc_find(t, k);
    if (i >= 0) return i;
    if (t->count >= RSX_RC_MAX) { t->full++; return -1; }
    i = t->count++;
    t->n[i].k = *k;
    if (k->zeta) t->n[i].k.fmt = 0;
    t->n[i].parent = i;
    t->n[i].flags = 0;
    t->n[i].gflags = 0;
    return i;
}

static inline int rsx_rc_root(rsx_rc_table* t, int i)
{
    while (t->n[i].parent != i) {
        t->n[i].parent = t->n[t->n[i].parent].parent;   /* path halving */
        i = t->n[i].parent;
    }
    return i;
}

static inline void rsx_rc_union(rsx_rc_table* t, int a, int b)
{
    if (a < 0 || b < 0) return;
    a = rsx_rc_root(t, a); b = rsx_rc_root(t, b);
    if (a == b) return;
    if (b < a) { int x = a; a = b; b = x; }   /* the older node stays the root */
    t->n[b].parent = a;
    t->n[a].gflags |= t->n[b].gflags;
}

static inline void rsx_rc_flag(rsx_rc_table* t, int i, unsigned f)
{
    if (i < 0) return;
    t->n[i].flags |= f;
    t->n[i].gflags |= f;
    t->n[rsx_rc_root(t, i)].gflags |= f;
}

/* The display's aspect within 1 px: h == round(w * dh / dw) +- 1. */
static inline int rsx_rc_screen_fraction(unsigned w, unsigned h, unsigned dw, unsigned dh)
{
    if (!w || !h || !dw || !dh || w > dw || h > dh) return 0;
    const double want = (double)w * (double)dh / (double)dw;
    return fabs((double)h - want) <= 1.0;
}

/* A separable pass of the display: full width or full height, the other axis
 * a fraction. */
static inline int rsx_rc_separable(unsigned w, unsigned h, unsigned dw, unsigned dh)
{
    return (w == dw && h < dh) || (h == dh && w < dw);
}

/* The class of a group with union flags f and guest size w x h. */
static inline unsigned rsx_rc_rule(unsigned f, unsigned w, unsigned h, unsigned dw, unsigned dh)
{
    if ((unsigned long long)w * h < 4096u) return RSX_RC_TINY;
    if ((f & RSX_RC_F_DISPLAY) || (w == dw && h == dh)) return RSX_RC_MAIN;
    if (f & RSX_RC_F_DEPTHTEX) return RSX_RC_SHADOW;
    const int frac = rsx_rc_screen_fraction(w, h, dw, dh), sep = rsx_rc_separable(w, h, dw, dh);
    if (frac && (f & RSX_RC_F_ZGEOM)) return RSX_RC_SCENE;
    if (!frac && !sep && (f & RSX_RC_F_ZGEOM)) return RSX_RC_AUX;
    if ((frac || sep) && (f & RSX_RC_F_FS) && !(f & RSX_RC_F_GEOM)) return RSX_RC_POST;
    return RSX_RC_OTHER;
}

/* A node's own class (its flags alone) and its group's class. */
static inline unsigned rsx_rc_own_class(const rsx_rc_table* t, int i)
{
    const rsx_rc_node* n = &t->n[i];
    return rsx_rc_rule(n->flags, n->k.w, n->k.h, t->dispw, t->disph);
}
static inline unsigned rsx_rc_class(rsx_rc_table* t, int i)
{
    const int r = rsx_rc_root(t, i);
    return rsx_rc_rule(t->n[r].gflags, t->n[i].k.w, t->n[i].k.h, t->dispw, t->disph);
}

/* Factors per class. Isotropic classes (shadow, aux) take one factor: native
 * 2.0x1.5 would turn a 256^2 reflection into 512x384 (design 3.2). */
typedef struct { double main_x, main_y, shadow, aux, post_x, post_y; } rsx_rc_factors;

static inline rsx_rs_dims rsx_rc_host(unsigned cls, unsigned w, unsigned h, const rsx_rc_factors* f)
{
    switch (cls) {
    case RSX_RC_MAIN: case RSX_RC_SCENE: return rsx_rs_surface(w, h, f->main_x, f->main_y);
    case RSX_RC_SHADOW: return rsx_rs_surface(w, h, f->shadow, f->shadow);
    case RSX_RC_AUX:    return rsx_rs_surface(w, h, f->aux, f->aux);
    case RSX_RC_POST:   return rsx_rs_surface(w, h, f->post_x, f->post_y);
    default:            return rsx_rs_surface(w, h, 1.0, 1.0);
    }
}

#endif /* RSX_RES_CLASS_H */
