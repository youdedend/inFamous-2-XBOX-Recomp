/*
 * ps3recomp - internal resolution scaling, phase 0: the surface census
 * (RSX_RES_DRYRUN=1). Logging only: it changes no resource, binding or value.
 *
 * The D3D12 backend feeds every op of every batch (after its texture prepass,
 * so each READ unit's source is known), every NV3089 readback and every
 * self-sample copy; the census keeps the classifier's table
 * (rsx_res_class.h) and per-key statistics, and prints a report every
 * RSX_RES_DRYRUN_EVERY presented frames (default 600) as [RSCENSUS] lines:
 *   - per surface key: own class and the class propagated over the op
 *     binding graph, the host size the slice (RES_SCALE=2: main x2) and a
 *     full native set (main/scene 2.0x1.5, shadow/post x1, aux match) would
 *     give, draws per frame split full-screen / geometry / depth-tested, clears,
 *     reads per frame by source and filter (READ units only: fp_texmask), the
 *     programs that read it, readbacks and self-sample copies;
 *   - zeta offsets bound at several target sizes and what the first depth
 *     access at a new size does (clear / write-only / test = reads the other
 *     size's depth);
 *   - POINTS / LINES primitives (thinner at scale);
 *   - display-buffer (backbuffer) draws DISPLAY_REDIRECT did not move, with
 *     the depth test;
 *   - frame-copy consumers: the screen copy (SCREEN_AS_TEX) and DB_SNAP
 *     snapshots, by program and the consumer's target class (eye adaptation);
 *   - self-sample copies per frame and unique (op, plane) pairs, with bytes.
 */
#ifndef RSX_RES_CENSUS_H
#define RSX_RES_CENSUS_H

#ifdef __cplusplus
extern "C" {
#endif

/* Where a READ unit's texture came from (the backend's prepass choice). */
enum {
    RSX_RCZ_SRC_NULL = 0,     /* null view (unresolved / unsupported)            */
    RSX_RCZ_SRC_OFFRT,        /* an offscreen RT this backend renders            */
    RSX_RCZ_SRC_ZALIAS,       /* a zeta read as colour (its packed alias)        */
    RSX_RCZ_SRC_SCREENCOPY,   /* s_screen_copy (previous frame, SCREEN_AS_TEX)   */
    RSX_RCZ_SRC_DBSNAP,       /* a display buffer's alias after a DB_SNAP copy   */
    RSX_RCZ_SRC_SUBVP,        /* SUBVP_RTT capture (debug)                       */
    RSX_RCZ_SRC_GUEST,        /* a guest-memory texture (upload)                 */
    RSX_RCZ_NSRC
};

typedef struct {
    unsigned unit, src;           /* RSX_RCZ_SRC_*                                   */
    unsigned off, w, h, fmt;      /* the source surface: OffRT key (raw off, guest
                                   * w x h, RSX surface fmt) / zeta off + the
                                   * texture's w x h / guest texture raw, w x h, fmt */
    unsigned filt;                /* TEXTURE_FILTER                                  */
    unsigned mode;                /* fp_tkey mode: 0 plain, 1 depth packed, 2 depth, 3 signed */
    int main_mem;                 /* a guest texture in main memory                  */
    int unnorm;                   /* a UN (texel-coordinate) unit: GetDimensions-based  */
} rsx_rcz_read;

typedef struct {
    unsigned op;
    int is_clear;
    unsigned clr_mask;
    unsigned rt_off, rt_w, rt_h, rt_fmt;   /* rt_off 0: the backbuffer; w/h guest (resolved, never 0) */
    unsigned mrt[3];
    int display;                  /* target A is a display buffer (or its redirected alias) */
    int backbuffer_draw;          /* drawn into the swap-chain backbuffer (not redirected)   */
    unsigned zeta_off;
    int zeta_bound;               /* the replay binds the op's zeta (depth model)            */
    unsigned ds_key;              /* bit 0 test, 1 write, 2-4 func (7 = ALWAYS), 5 stencil   */
    unsigned topology, vertex_count;
    int fullscreen;               /* <= 4 vertices whose viewport covers the target          */
    unsigned fp_id;
    unsigned nread;
    rsx_rcz_read rd[16];
} rsx_rcz_op;

/* Logging on (RSX_RES_DRYRUN=1; read once). */
int  rsx_rcz_on(void);
void rsx_rcz_batch_begin(unsigned dispw, unsigned disph, int flush);
void rsx_rcz_op_feed(const rsx_rcz_op* op);
/* An NV3089 readback that wrote guest memory: the surface's guest key. */
void rsx_rcz_readback(unsigned base, unsigned w, unsigned h, unsigned fmt, int zeta);
/* A self-sample copy (rt_selfsample): the op, the target and its bytes. */
void rsx_rcz_selfsample(unsigned op, unsigned target_off, unsigned w, unsigned h, unsigned bpp, int copied);
/* A guest draw's primitive class at the draw callback (rsx_primitive_topology:
 * 1 POINTS, 2 LINES, 3 LINE_STRIP / LINE_LOOP; others are ignored). */
void rsx_rcz_prim(unsigned topology_class, unsigned fp_addr);
/* After a presented frame; prints the report every RSX_RES_DRYRUN_EVERY frames. */
void rsx_rcz_frame_end(unsigned long long frame);
/* Print now (also used by tests). */
void rsx_rcz_report(const char* why);

#ifdef __cplusplus
}
#endif
#endif /* RSX_RES_CENSUS_H */
