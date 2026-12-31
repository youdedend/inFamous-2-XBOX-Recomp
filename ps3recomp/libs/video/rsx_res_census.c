/*
 * ps3recomp - internal resolution scaling, phase 0: the surface census.
 * See rsx_res_census.h. Pure C (no D3D): the backend converts its records.
 * Everything here runs on the RSX walker thread (render_frame and the NV3089
 * readback hook), so the tables need no lock.
 */
#include "rsx_res_census.h"
#include "rsx_res_class.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define RCZ_ZOFF_MAX 32
#define RCZ_FP_MAX   6

typedef struct {
    unsigned long long first_frame, last_frame;
    /* window counters (reset at each report) */
    unsigned long long draws, fs, geom, zgeom, clears;
    unsigned long long reads, rd_src[RSX_RCZ_NSRC], rd_lin, rd_near, rd_packed, rd_dcmp, rd_un;
    unsigned long long readbacks, ss_copies, ztest_ops, zwrite_ops;
    unsigned readers[RCZ_FP_MAX]; int nreaders;
    unsigned xreaders[RCZ_FP_MAX]; int nxreaders;   /* readers whose target's class differs from the key's */
    int consumer_cls_mask;        /* classes of the targets of ops reading it (bit per class) */
} rcz_stat;

static struct {
    int on, every;
    rsx_rc_table t;
    rcz_stat st[RSX_RC_MAX];
    unsigned long long frame, frames_win, ops_win, flush_batches_win;
    /* primitives */
    unsigned long long prim_points, prim_lines, prim_strip;
    unsigned prim_fp[RCZ_FP_MAX]; int nprim_fp;
    /* backbuffer draws */
    unsigned long long bb_draws, bb_ztest;
    unsigned bb_zeta[4]; int nbb_zeta;
    /* frame copies */
    unsigned long long sc_reads, db_reads;
    unsigned sc_fp[RCZ_FP_MAX], db_fp[RCZ_FP_MAX]; int nsc_fp, ndb_fp;
    int sc_cls_mask, db_cls_mask, sc_lin, sc_near, db_lin, db_near;
    /* self-sample */
    unsigned long long ss_copies, ss_unique, ss_bytes, ss_calls;
    unsigned ss_last_op, ss_last_off; int ss_have_last;
    /* readbacks */
    unsigned long long rb_colour, rb_zeta;
    /* zeta offsets: sizes seen and the first depth access at a new size */
    struct {
        unsigned off, nsz, sw[4], sh[4];
        unsigned lw, lh;            /* size of the last depth access */
        int pending;                /* a new size whose first depth access is not seen yet */
        unsigned pw, ph;            /* the size it changed from */
        unsigned long long n_clear, n_write, n_test, n_none_first;
        unsigned long long n_change;
        char last_note[96];
    } z[RCZ_ZOFF_MAX];
    int nz;
    unsigned long long reports;
} R;

static int rcz_env_int(const char* n, int d)
{
    const char* e = getenv(n);
    return (e && *e) ? atoi(e) : d;
}

int rsx_rcz_on(void)
{
    static int init = 0;
    if (!init) {
        init = 1;
        R.on = rcz_env_int("RSX_RES_DRYRUN", 0) != 0;
        R.every = rcz_env_int("RSX_RES_DRYRUN_EVERY", 600);
        if (R.every < 30) R.every = 30;
        rsx_rc_init(&R.t, 1280, 720);
        if (R.on)
            fprintf(stderr, "[RSCENSUS] on: surface census every %d presented frames "
                            "(RSX_RES_DRYRUN; logging only, nothing is scaled)\n", R.every);
    }
    return R.on;
}

static void fp_note(unsigned* list, int* n, unsigned id)
{
    for (int i = 0; i < *n; i++) if (list[i] == id) return;
    if (*n < RCZ_FP_MAX) list[(*n)++] = id;
}

void rsx_rcz_batch_begin(unsigned dispw, unsigned disph, int flush)
{
    if (!rsx_rcz_on()) return;
    R.t.dispw = dispw; R.t.disph = disph;
    if (flush) R.flush_batches_win++;
}

static int node_colour(unsigned off, unsigned w, unsigned h, unsigned fmt)
{
    rsx_rc_key k; k.off = off; k.w = w; k.h = h; k.fmt = fmt & 0x1Fu; k.zeta = 0;
    return rsx_rc_add(&R.t, &k);
}
static int node_zeta(unsigned off, unsigned w, unsigned h)
{
    rsx_rc_key k; k.off = off; k.w = w; k.h = h; k.fmt = 0; k.zeta = 1;
    return rsx_rc_add(&R.t, &k);
}
/* The zeta node a texture read of zeta `off` at w x h addresses: the node of
 * that size, else the largest node at the offset. */
static int node_zeta_read(unsigned off, unsigned w, unsigned h)
{
    int best = -1;
    for (int i = 0; i < R.t.count; i++) {
        const rsx_rc_node* n = &R.t.n[i];
        if (!n->k.zeta || n->k.off != off) continue;
        if (n->k.w == w && n->k.h == h) return i;
        if (best < 0 || n->k.w * n->k.h > R.t.n[best].k.w * R.t.n[best].k.h) best = i;
    }
    return best >= 0 ? best : node_zeta(off, w, h);
}
/* The colour node a texture read of an OffRT addresses (exact key, else any
 * size/format at the offset -- the backend's off_rt_find_tex fallback). */
static int node_colour_read(unsigned off, unsigned w, unsigned h, unsigned fmt)
{
    for (int i = 0; i < R.t.count; i++) {
        const rsx_rc_node* n = &R.t.n[i];
        if (!n->k.zeta && n->k.off == off && n->k.w == w && n->k.h == h) return i;
    }
    return node_colour(off, w, h, fmt);
}

static void seen(int i)
{
    if (i < 0) return;
    rcz_stat* s = &R.st[i];
    if (!s->first_frame) s->first_frame = R.frame + 1;
    s->last_frame = R.frame + 1;
}

static int filt_linear(unsigned filt)
{
    const unsigned mn = (filt >> 16) & 0xFFu, mg = (filt >> 24) & 0xFu;
    return mg != 1u || (mn != 1u && mn != 3u && mn != 5u);
}

static void zeta_access(const rsx_rcz_op* op, unsigned w, unsigned h)
{
    int zi = -1;
    for (int i = 0; i < R.nz; i++) if (R.z[i].off == op->zeta_off) { zi = i; break; }
    if (zi < 0) {
        if (R.nz >= RCZ_ZOFF_MAX) return;
        zi = R.nz++;
        memset(&R.z[zi], 0, sizeof R.z[zi]);
        R.z[zi].off = op->zeta_off;
    }
    int f = 0;
    for (unsigned k = 0; k < R.z[zi].nsz; k++) if (R.z[zi].sw[k] == w && R.z[zi].sh[k] == h) f = 1;
    if (!f && R.z[zi].nsz < 4) { R.z[zi].sw[R.z[zi].nsz] = w; R.z[zi].sh[R.z[zi].nsz] = h; R.z[zi].nsz++; }
    /* What this op does to depth. */
    int kind;   /* 0 none, 1 clear, 2 write-only (ALWAYS + write), 3 test (reads) */
    if (op->is_clear) kind = (op->clr_mask & 1u) ? 1 : 0;
    else if (!(op->ds_key & 1u)) kind = 0;
    else kind = (((op->ds_key >> 2) & 7u) == 7u) ? ((op->ds_key & 2u) ? 2 : 0) : 3;
    if (kind == 0) return;
    if (R.z[zi].lw && (R.z[zi].lw != w || R.z[zi].lh != h)) {
        R.z[zi].pending = 1; R.z[zi].pw = R.z[zi].lw; R.z[zi].ph = R.z[zi].lh;
        R.z[zi].n_change++;
    }
    if (R.z[zi].pending) {
        R.z[zi].pending = 0;
        if (kind == 1) R.z[zi].n_clear++;
        else if (kind == 2) R.z[zi].n_write++;
        else R.z[zi].n_test++;
        snprintf(R.z[zi].last_note, sizeof R.z[zi].last_note, "%ux%u->%ux%u first %s fp=%08X",
                 R.z[zi].pw, R.z[zi].ph, w, h, kind == 1 ? "CLEAR" : kind == 2 ? "WRITE" : "TEST",
                 op->fp_id);
    }
    R.z[zi].lw = w; R.z[zi].lh = h;
}

void rsx_rcz_op_feed(const rsx_rcz_op* op)
{
    if (!rsx_rcz_on() || !op) return;
    R.ops_win++;
    const unsigned w = op->rt_w, h = op->rt_h;
    /* Targets: A (the backbuffer has no node: it is the presented surface,
     * guest size by construction), MRT planes, the zeta node; one group. */
    int a = op->rt_off ? node_colour(op->rt_off, w, h, op->rt_fmt) : -1;
    int m[3] = { -1, -1, -1 };
    for (int k = 0; k < 3; k++) if (op->mrt[k]) m[k] = node_colour(op->mrt[k], w, h, op->rt_fmt);
    int z = op->zeta_bound ? node_zeta(op->zeta_off, w, h) : -1;
    const int grp = a >= 0 ? a : (m[0] >= 0 ? m[0] : z);
    for (int k = 0; k < 3; k++) rsx_rc_union(&R.t, grp, m[k]);
    if (a >= 0 || m[0] >= 0) rsx_rc_union(&R.t, grp, z);
    int targets[5] = { a, m[0], m[1], m[2], z };
    unsigned f = 0;
    if (op->display) f |= RSX_RC_F_DISPLAY;
    if (op->is_clear) f |= RSX_RC_F_CLEARED;
    else if (op->fullscreen) f |= RSX_RC_F_FS;
    else { f |= RSX_RC_F_GEOM; if (op->ds_key & 1u) f |= RSX_RC_F_ZGEOM; }
    for (int k = 0; k < 4; k++) {
        if (targets[k] < 0) continue;
        rsx_rc_flag(&R.t, targets[k], f);
        seen(targets[k]);
        rcz_stat* s = &R.st[targets[k]];
        if (op->is_clear) { if (op->clr_mask & 0xF0u) s->clears++; }
        else { s->draws++; if (op->fullscreen) s->fs++; else { s->geom++; if (op->ds_key & 1u) s->zgeom++; } }
    }
    if (z >= 0) {
        unsigned zf = f & ~RSX_RC_F_DISPLAY;
        if (op->is_clear && !(op->clr_mask & 3u)) zf &= ~RSX_RC_F_CLEARED;
        rsx_rc_flag(&R.t, z, zf);
        seen(z);
        rcz_stat* s = &R.st[z];
        if (op->is_clear) { if (op->clr_mask & 3u) s->clears++; }
        else {
            s->draws++;
            if (op->ds_key & 1u) s->ztest_ops++;
            if ((op->ds_key & 3u) == 3u) s->zwrite_ops++;
        }
        zeta_access(op, w, h);
    }
    if (op->is_clear) return;
    /* Backbuffer draws. */
    if (op->backbuffer_draw) {
        R.bb_draws++;
        if (op->ds_key & 1u) {
            R.bb_ztest++;
            int f2 = 0;
            for (int k = 0; k < R.nbb_zeta; k++) if (R.bb_zeta[k] == op->zeta_off) f2 = 1;
            if (!f2 && R.nbb_zeta < 4) R.bb_zeta[R.nbb_zeta++] = op->zeta_off;
        }
    }
    /* READ units. */
    const int tgt_cls_node = grp;
    for (unsigned r = 0; r < op->nread && r < 16; r++) {
        const rsx_rcz_read* rd = &op->rd[r];
        int n = -1;
        if (rd->src == RSX_RCZ_SRC_OFFRT || rd->src == RSX_RCZ_SRC_DBSNAP)
            n = node_colour_read(rd->off, rd->w, rd->h, rd->fmt);
        else if (rd->src == RSX_RCZ_SRC_ZALIAS)
            n = node_zeta_read(rd->off, rd->w, rd->h);
        const int lin = filt_linear(rd->filt);
        const unsigned ccls = tgt_cls_node >= 0 ? rsx_rc_class(&R.t, tgt_cls_node) : RSX_RC_MAIN;
        if (rd->src == RSX_RCZ_SRC_SCREENCOPY) {
            R.sc_reads++; fp_note(R.sc_fp, &R.nsc_fp, op->fp_id);
            R.sc_cls_mask |= 1 << ccls; if (lin) R.sc_lin++; else R.sc_near++;
        }
        if (rd->src == RSX_RCZ_SRC_DBSNAP) {
            R.db_reads++; fp_note(R.db_fp, &R.ndb_fp, op->fp_id);
            R.db_cls_mask |= 1 << ccls; if (lin) R.db_lin++; else R.db_near++;
        }
        if (n < 0) continue;
        if (rd->mode == 1u || rd->mode == 2u) rsx_rc_flag(&R.t, n, RSX_RC_F_DEPTHTEX);
        seen(n);
        rcz_stat* s = &R.st[n];
        s->reads++;
        s->rd_src[rd->src < RSX_RCZ_NSRC ? rd->src : 0]++;
        if (lin) s->rd_lin++; else s->rd_near++;
        if (rd->src == RSX_RCZ_SRC_ZALIAS && rd->mode == 0u) s->rd_packed++;
        if (rd->mode == 1u || rd->mode == 2u) s->rd_dcmp++;
        if (rd->unnorm) s->rd_un++;
        fp_note(s->readers, &s->nreaders, op->fp_id);
        if (ccls != rsx_rc_class(&R.t, n)) fp_note(s->xreaders, &s->nxreaders, op->fp_id);
        s->consumer_cls_mask |= 1 << ccls;
    }
}

void rsx_rcz_readback(unsigned base, unsigned w, unsigned h, unsigned fmt, int zeta)
{
    if (!rsx_rcz_on()) return;
    int n = zeta ? node_zeta_read(base, w, h) : node_colour_read(base, w, h, fmt);
    if (zeta) R.rb_zeta++; else R.rb_colour++;
    if (n >= 0) { seen(n); R.st[n].readbacks++; }
}

void rsx_rcz_selfsample(unsigned op, unsigned target_off, unsigned w, unsigned h, unsigned bpp, int copied)
{
    if (!rsx_rcz_on()) return;
    R.ss_calls++;
    if (copied) { R.ss_copies++; R.ss_bytes += (unsigned long long)w * h * bpp; }
    if (!R.ss_have_last || R.ss_last_op != op || R.ss_last_off != target_off) R.ss_unique++;
    R.ss_have_last = 1; R.ss_last_op = op; R.ss_last_off = target_off;
    for (int i = 0; i < R.t.count; i++)
        if (!R.t.n[i].k.zeta && R.t.n[i].k.off == target_off && R.t.n[i].k.w == w && R.t.n[i].k.h == h) {
            if (copied) R.st[i].ss_copies++;
            break;
        }
}

void rsx_rcz_prim(unsigned topology_class, unsigned fp_id)
{
    if (!rsx_rcz_on()) return;
    if (topology_class == 1u) R.prim_points++;
    else if (topology_class == 2u) R.prim_lines++;
    else if (topology_class == 3u) R.prim_strip++;
    else return;
    fp_note(R.prim_fp, &R.nprim_fp, fp_id);
}

static double per(unsigned long long n) { return R.frames_win ? (double)n / (double)R.frames_win : 0.0; }

static void fmt_fps(char* b, size_t bn, const unsigned* l, int n)
{
    size_t p = 0; b[0] = 0;
    for (int i = 0; i < n && p + 10 < bn; i++) p += (size_t)snprintf(b + p, bn - p, " %08X", l[i]);
}
static void fmt_cls(char* b, size_t bn, int mask)
{
    size_t p = 0; b[0] = 0;
    for (unsigned c = 0; c < RSX_RC_NCLASS && p + 10 < bn; c++)
        if (mask & (1 << c)) p += (size_t)snprintf(b + p, bn - p, "%s%s", p ? "," : "", rsx_rc_name(c));
    if (!p) snprintf(b, bn, "-");
}

void rsx_rcz_report(const char* why)
{
    if (!rsx_rcz_on()) return;
    R.reports++;
    const rsx_rc_factors slice = { 2.0, 2.0, 1.0, 1.0, 1.0, 1.0 };              /* RES_SCALE=2 */
    const rsx_rc_factors nat   = { 2560.0 / 1280.0, 1080.0 / 720.0, 1.0, 2.0, 1.0, 1.0 }; /* native 64:27, ps3 shadows/effects, aux match */
    fprintf(stderr, "[RSCENSUS] ---- report %llu (%s): frame %llu, %llu frames in this window, %.1f ops/frame, "
                    "%.2f readback-flush batches/frame, %d keys%s ----\n",
            R.reports, why ? why : "", R.frame, R.frames_win, per(R.ops_win), per(R.flush_batches_win),
            R.t.count, R.t.full ? " (TABLE FULL: keys dropped)" : "");
    unsigned long long mb_now = 0, mb_x2 = 0, mb_nat = 0;
    for (int i = 0; i < R.t.count; i++) {
        const rsx_rc_node* n = &R.t.n[i];
        rcz_stat* s = &R.st[i];
        const unsigned own = rsx_rc_own_class(&R.t, i), cls = rsx_rc_class(&R.t, i);
        const int root = rsx_rc_root(&R.t, i);
        const rsx_rs_dims d2 = rsx_rc_host(cls, n->k.w, n->k.h, &slice);
        const rsx_rs_dims dn = rsx_rc_host(cls, n->k.w, n->k.h, &nat);
        const unsigned bpp = n->k.zeta ? 4u : ((n->k.fmt & 0x1Fu) == 0x0Bu ? 8u : (n->k.fmt & 0x1Fu) == 0x0Cu ? 16u : 4u);
        mb_now += (unsigned long long)n->k.w * n->k.h * bpp;
        mb_x2 += (unsigned long long)d2.hw * d2.hh * bpp;
        mb_nat += (unsigned long long)dn.hw * dn.hh * bpp;
        if (!s->draws && !s->clears && !s->reads && !s->readbacks) continue;   /* idle in this window */
        char rf[96], xf[96], cc[64];
        fmt_fps(rf, sizeof rf, s->readers, s->nreaders);
        fmt_fps(xf, sizeof xf, s->xreaders, s->nxreaders);
        fmt_cls(cc, sizeof cc, s->consumer_cls_mask);
        if (n->k.zeta)
            fprintf(stderr, "[RSCENSUS] key zeta   0x%08X @%ux%u        grp#%d own=%s cls=%s%s x2=%ux%u nat=%ux%u | "
                            "ops/f %.1f ztest %.1f zwrite %.1f clr %.2f | reads/f %.2f packed %.2f dcmp %.2f near %.2f lin %.2f "
                            "| rb/f %.2f | readers%s -> %s | other-class readers%s | frames %llu..%llu\n",
                    n->k.off, n->k.w, n->k.h, root, rsx_rc_name(own), rsx_rc_name(cls),
                    own != cls ? " (PROPAGATED)" : "", d2.hw, d2.hh, dn.hw, dn.hh,
                    per(s->draws), per(s->ztest_ops), per(s->zwrite_ops), per(s->clears),
                    per(s->reads), per(s->rd_packed), per(s->rd_dcmp), per(s->rd_near), per(s->rd_lin),
                    per(s->readbacks), rf, cc, s->nxreaders ? xf : " -", s->first_frame, s->last_frame);
        else
            fprintf(stderr, "[RSCENSUS] key colour 0x%08X %ux%u f%02X grp#%d own=%s cls=%s%s x2=%ux%u nat=%ux%u | "
                            "draws/f %.1f (fs %.1f geom %.1f ztest %.1f) clr %.2f | reads/f %.2f (rt %.2f snap %.2f) "
                            "near %.2f lin %.2f dcmp %.2f un %.2f | rb/f %.2f ss/f %.2f | readers%s -> %s | "
                            "other-class readers%s | frames %llu..%llu\n",
                    n->k.off, n->k.w, n->k.h, n->k.fmt, root, rsx_rc_name(own), rsx_rc_name(cls),
                    own != cls ? " (PROPAGATED)" : "", d2.hw, d2.hh, dn.hw, dn.hh,
                    per(s->draws), per(s->fs), per(s->geom), per(s->zgeom), per(s->clears),
                    per(s->reads), per(s->rd_src[RSX_RCZ_SRC_OFFRT]), per(s->rd_src[RSX_RCZ_SRC_DBSNAP]),
                    per(s->rd_near), per(s->rd_lin), per(s->rd_dcmp), per(s->rd_un), per(s->readbacks), per(s->ss_copies),
                    rf, cc, s->nxreaders ? xf : " -", s->first_frame, s->last_frame);
    }
    fprintf(stderr, "[RSCENSUS] surface memory of all keys: %.1f MB now, %.1f MB at x2 (main only), %.1f MB at native "
                    "full classes\n", mb_now / 1048576.0, mb_x2 / 1048576.0, mb_nat / 1048576.0);
    for (int i = 0; i < R.nz; i++) {
        if (R.z[i].nsz < 2) continue;
        char sz[64]; size_t p = 0; sz[0] = 0;
        for (unsigned k = 0; k < R.z[i].nsz; k++)
            p += (size_t)snprintf(sz + p, sizeof sz - p, " %ux%u", R.z[i].sw[k], R.z[i].sh[k]);
        fprintf(stderr, "[RSCENSUS] zeta 0x%08X bound at sizes%s: depth size changes %llu (%.2f/f), first depth "
                        "access after a change: clear %llu write-only %llu TEST %llu | last: %s\n",
                R.z[i].off, sz, R.z[i].n_change, per(R.z[i].n_change), R.z[i].n_clear, R.z[i].n_write,
                R.z[i].n_test, R.z[i].last_note[0] ? R.z[i].last_note : "-");
    }
    { char b[96]; fmt_fps(b, sizeof b, R.prim_fp, R.nprim_fp);
      fprintf(stderr, "[RSCENSUS] primitives: points %.2f/f lines %.2f/f line strips %.2f/f%s%s\n",
              per(R.prim_points), per(R.prim_lines), per(R.prim_strip), R.nprim_fp ? " fp" : "", b); }
    { char b[64]; size_t p = 0; b[0] = 0;
      for (int k = 0; k < R.nbb_zeta; k++) p += (size_t)snprintf(b + p, sizeof b - p, " 0x%X", R.bb_zeta[k]);
      fprintf(stderr, "[RSCENSUS] backbuffer draws (display, not redirected): %.2f/f, with the depth test %.2f/f%s%s\n",
              per(R.bb_draws), per(R.bb_ztest), R.nbb_zeta ? " zeta" : "", b); }
    { char b1[96], b2[96], c1[64], c2[64];
      fmt_fps(b1, sizeof b1, R.sc_fp, R.nsc_fp); fmt_fps(b2, sizeof b2, R.db_fp, R.ndb_fp);
      fmt_cls(c1, sizeof c1, R.sc_cls_mask); fmt_cls(c2, sizeof c2, R.db_cls_mask);
      fprintf(stderr, "[RSCENSUS] frame copies: screen copy reads %.2f/f (near %llu lin %llu) by%s into %s | "
                      "DB_SNAP reads %.2f/f (near %llu lin %llu) by%s into %s\n",
              per(R.sc_reads), (unsigned long long)R.sc_near, (unsigned long long)R.sc_lin, R.nsc_fp ? b1 : " -", c1,
              per(R.db_reads), (unsigned long long)R.db_near, (unsigned long long)R.db_lin, R.ndb_fp ? b2 : " -", c2); }
    fprintf(stderr, "[RSCENSUS] self-sample: %.2f copies/f (%.2f calls/f, %.2f unique op+plane/f), %.3f GB/f copied "
                    "(x2: %.3f, native 2.0x1.5: %.3f)\n",
            per(R.ss_copies), per(R.ss_calls), per(R.ss_unique), per(R.ss_bytes) / 1073741824.0,
            4.0 * per(R.ss_bytes) / 1073741824.0, 3.0 * per(R.ss_bytes) / 1073741824.0);
    fprintf(stderr, "[RSCENSUS] NV3089 readbacks written: colour %.2f/f zeta %.2f/f\n",
            per(R.rb_colour), per(R.rb_zeta));
    /* new window */
    for (int i = 0; i < R.t.count; i++) {
        rcz_stat* s = &R.st[i];
        unsigned long long ff = s->first_frame, lf = s->last_frame;
        memset(s, 0, sizeof *s);
        s->first_frame = ff; s->last_frame = lf;
    }
    R.frames_win = R.ops_win = R.flush_batches_win = 0;
    R.prim_points = R.prim_lines = R.prim_strip = 0; R.nprim_fp = 0;
    R.bb_draws = R.bb_ztest = 0; R.nbb_zeta = 0;
    R.sc_reads = R.db_reads = 0; R.nsc_fp = R.ndb_fp = 0; R.sc_cls_mask = R.db_cls_mask = 0;
    R.sc_lin = R.sc_near = R.db_lin = R.db_near = 0;
    R.ss_copies = R.ss_unique = R.ss_bytes = R.ss_calls = 0;
    R.rb_colour = R.rb_zeta = 0;
    for (int i = 0; i < R.nz; i++) { R.z[i].n_clear = R.z[i].n_write = R.z[i].n_test = R.z[i].n_change = 0; }
}

void rsx_rcz_frame_end(unsigned long long frame)
{
    if (!rsx_rcz_on()) return;
    R.frame = frame;
    R.frames_win++;
    R.ss_have_last = 0;
    if (R.frames_win >= (unsigned long long)R.every) rsx_rcz_report("periodic");
}
