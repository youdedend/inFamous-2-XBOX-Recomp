/*
 * ps3recomp - PF5 VCACHE_ADMIT2 / VCACHE_EVAC (rsx_vertex_fetch.h): the
 * converted-vertex cache admits a range on its second sighting and empties a
 * slab a few hot ranges keep -- the real cache code on a fake guest memory,
 * without a GPU.
 *
 * Frames of 15 batches (the gate fight's count) draw ranges of five kinds,
 * interleaved: hot (the same buffer and content every frame), one-shot (a new
 * buffer every frame: a key never seen again), changing (the same buffer, new
 * content every frame), walk (W new buffers a frame, each drawn in 4
 * consecutive frames, then never again: geometry passed on a walk) and late
 * (a new buffer every 4 frames, drawn every frame from then on: geometry that
 * comes into view and stays). The region (8 slabs) and the table (512
 * entries) are small, so that -- as inFamous 2's gate fight and busy street
 * did with 256 MB and 32768 entries -- the old first-sighting admission fills
 * every slab around hot ranges, the full table forgets hot entries and admits
 * them again in other slabs, and the cache freezes with hot ranges outside
 * it; so that the walk's cold entries fill the table (PF5's early builds: no
 * room for a marker in the table, or slot 0 forgotten -- a hot entry among
 * them -- at every admission); and so that each late range lands in the slab
 * being filled among walk copies and keeps it from recycling for good: with
 * admit2 alone the cache freezes again, the slabs being emptied keep it free.
 * Checked, for the four combinations of admit2 and evac_on:
 *   exactness   every range the cache serves (a hit, an admission or a move
 *               out of a slab being emptied) is, in the arena, byte for byte
 *               the reference conversion of the guest bytes now
 *               (rsx_vfetch_convert);
 *   GPU safety  at the end of every batch B, every draw served in B or B-1
 *               still reads the bytes it was served (render_frame waits for
 *               the GPU before it submits a batch: B-1 may run while B is
 *               recorded, so neither may be overwritten);
 *   both on     in the steady state nothing is nofit, every hot and late
 *               draw and 99% of the walk ranges' third and fourth draws are
 *               served from the cache (a key the filter lost, or a refused
 *               admission, takes the stream path once more), no one-shot range
 *               is ever admitted (each is held back once), slabs are recycled
 *               and emptied;
 *   admit2 only the late ranges' freeze (nofit in the last frames);
 *   both off    (the old path) the freeze: hot draws nofit every frame;
 *   and a range seen twice is admitted on its second sighting.
 * And the VCACHE_VERIFY oracle agrees (0 differing, 0 unsafe) and catches two
 * planted faults: a corrupted copy (DIFF) and a recycled slab the current
 * batch reads (UNSAFE; its bytes also change under the independent check).
 * Single-threaded; nothing else writes the guest buffers between draws.
 *
 * From external/ps3recomp:
 *   clang-cl /nologo /O1 -msse4.1 -D_CRT_SECURE_NO_WARNINGS -I include -I libs/video
 *     libs/video/tests/test_vcache_admit2.c libs/video/rsx_vertex_fetch.c /Fe:T/test_vcache_admit2.exe
 */
#include "rsx_vertex_fetch.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

u8* vm_base;
u32 cellGcmResolveOffset(u32 offset) { return offset; }
u32 cellGcmResolveLocated(int location, u32 offset) { (void)location; return offset; }

static int s_fail;
#define CHECK(c, ...) do { if (!(c)) { s_fail++; printf("FAIL %s:%d: ", __FILE__, __LINE__); printf(__VA_ARGS__); printf("\n"); } } while (0)

#define GUEST_MB 64u
#define NSLAB 8u                 /* region: 8 slabs of 1 MB               */
#define NENT 512u                /* table entries                          */
#define BPF 15u                  /* batches a frame                        */
#define FRAMES 160u
#define TAIL 20u
#define NHOT 40u                 /* hot ranges, 16 KB each (640 KB)        */
#define NONE 60u                 /* one-shot ranges a frame, 4 KB each     */
#define NCHG 4u                  /* changing ranges, 4 KB each             */
#define NWALK 24u                /* walk ranges begun a frame, 8 KB each, drawn 4 frames */
#define LATE_EVERY 4u            /* a late range begun every 4 frames, 8 KB, drawn every frame after */
#define HOT_V 1024u              /* vertices (x 16 bytes)                  */
#define ONE_V 256u
#define CHG_V 256u
#define WALK_V 512u
#define HOT_OFF(k)  (0x00100000u + (k) * 0x8000u)      /* .. 0x00240000     */
#define CHG_OFF(k)  (0x00300000u + (k) * 0x2000u)
#define ONE_OFF(j)  (0x00400000u + (j) * 0x400u)       /* .. +9.4 MB (overlapping buffers: new keys) */
#define WALK_OFF(j) (0x01000000u + (j) * 0x800u)       /* .. +7.6 MB        */
#define LATE_OFF(k) (0x01800000u + (k) * 0x2000u)      /* .. +320 KB        */
#define BIG_OFF(k)  (0x02000000u + (k) * 0x10000u)     /* test 4            */

enum { K_HOT, K_ONE, K_CHG, K_WALK, K_LATE };

static rsx_state s_st;
static u8* s_arena;
static u8* s_ref;

typedef struct { u64 g, bytes, h; u32 batch; } served_t;
static served_t s_srv[2][8192];
static u32 s_nsrv[2];

static u64 fnv(const u8* p, u64 n)
{
    u64 h = 1469598103934665603ull;
    for (u64 i = 0; i < n; i++) h = (h ^ p[i]) * 1099511628211ull;
    return h;
}

static void attr_at(u32 off)   /* attribute 0: float4, 16-byte stride, at guest offset off */
{
    rsx_vertex_attrib* a = &s_st.vertex_attribs[0];
    a->offset = off; a->stride = 16; a->size = 4; a->type = 2; a->frequency = 0; a->enabled = 1;
}

static void fill(u32 off, u32 nv, u32 seed)   /* big-endian guest floats */
{
    for (u32 i = 0; i < nv * 4u; i++) {
        const float f = (float)((seed * 7919u + i) & 0xFFFFFu) * 0.25f;
        u32 b; memcpy(&b, &f, 4);
        u8* q = vm_base + off + i * 4u;
        q[0] = (u8)(b >> 24); q[1] = (u8)(b >> 16); q[2] = (u8)(b >> 8); q[3] = (u8)b;
    }
}

/* one: one-shot draws served; late / late_n: late ranges' draws (after their first two) served / made */
typedef struct { u64 served, hits, admits, nofit, held, diff, chg, one, late, late_n; } tally_t;
static void add(tally_t* a, const tally_t* b)
{
    a->served += b->served; a->hits += b->hits; a->admits += b->admits; a->nofit += b->nofit;
    a->held += b->held; a->diff += b->diff; a->chg += b->chg; a->one += b->one;
    a->late += b->late; a->late_n += b->late_n;
}

static rsx_vcache s_c;

/* One draw of range [0, nv-1] of the buffer at guest offset off in batch b:
 * 0 not served (stream path), 1 admitted, 2 a hit. */
static int draw(u32 off, u32 nv, u32 b, tally_t* t)
{
    attr_at(off);
    rsx_vfetch_plan p;
    rsx_vfetch_plan_init(&p, &s_st, 1u, 0, nv - 1u);
    const u64 h0 = s_c.hits, m0 = s_c.misses, n0 = s_c.nofit, k0 = s_c.held;
    u64 g; int hit;
    const int ok = rsx_vcache_get(&s_c, &p, 16u, s_arena, b, &g, &hit);
    t->hits += s_c.hits - h0; t->admits += s_c.misses - m0; t->nofit += s_c.nofit - n0; t->held += s_c.held - k0;
    if (!ok) return 0;
    t->served++;
    const u64 bytes = (u64)nv * 16u;
    rsx_vfetch_convert(&p, NULL, 0, nv, s_ref, 16u);
    if (memcmp(s_arena + g, s_ref, (size_t)bytes)) t->diff++;
    served_t* s = &s_srv[b & 1u][s_nsrv[b & 1u]++];
    s->g = g; s->bytes = bytes; s->h = fnv(s_arena + g, bytes); s->batch = b;
    return hit ? 2 : 1;
}

/* The end of batch b: every draw of b and of b-1 still reads what it was served. */
static void batch_end(u32 b, tally_t* t)
{
    for (u32 k = 0; k < 2u && k <= b; k++) {
        const u32 bb = b - k;
        for (u32 i = 0; i < s_nsrv[bb & 1u]; i++) {
            const served_t* s = &s_srv[bb & 1u][i];
            if (s->batch == bb && fnv(s_arena + s->g, s->bytes) != s->h) t->chg++;
        }
    }
    s_nsrv[(b + 1u) & 1u] = 0;   /* batch b+1 reuses b-1's list */
}

static void cache_new(int admit2, int evac, int verify)
{
    memset(s_arena, 0, (size_t)NSLAB << 20);
    CHECK(rsx_vcache_init(&s_c, 0, (u64)NSLAB << 20, NENT) == 1, "init");
    CHECK(s_c.admit2 == 1 && s_c.evac_on == 1, "init: admit2 and evac_on default on");
    s_c.admit2 = (u32)admit2;
    s_c.evac_on = (u32)evac;
    if (verify) CHECK(rsx_vcache_verify_on(&s_c) == 1, "verify_on");
    s_nsrv[0] = s_nsrv[1] = 0;
}

/* FRAMES frames; *all over every frame, *last over the last TAIL, *walk34
 * the walk ranges' third and fourth draws served from the cache in the last
 * TAIL frames. */
static void run(tally_t* all, tally_t* last, u64* walk34)
{
    memset(all, 0, sizeof *all); memset(last, 0, sizeof *last); *walk34 = 0;
    u32 batch = 1;
    for (u32 f = 0; f < FRAMES; f++) {
        for (u32 k = 0; k < NCHG; k++) fill(CHG_OFF(k), CHG_V, 1000u + f * 31u + k);   /* new content */
        const u32 nlate = f / LATE_EVERY + 1u;                    /* late ranges begun so far */
        const u32 n = NHOT + NONE + NCHG + 4u * NWALK + nlate;
        tally_t ft; memset(&ft, 0, sizeof ft);
        u32 nh = 0, no = 0, nc = 0, nw = 0, nl = 0, cur = batch;
        for (u32 i = 0; i < n; i++) {
            const u32 b = batch + (i * BPF) / n;
            if (b != cur) { batch_end(cur, &ft); cur = b; }
            /* interleave the kinds in proportion */
            int kind;
            if (no < NONE && no * n <= i * NONE) kind = K_ONE;
            else if (nc < NCHG && nc * n <= i * NCHG) kind = K_CHG;
            else if (nw < 4u * NWALK && nw * n <= i * 4u * NWALK) kind = K_WALK;
            else if (nl < nlate && nl * n <= i * nlate) kind = K_LATE;
            else if (nh < NHOT) kind = K_HOT;
            else kind = no < NONE ? K_ONE : nc < NCHG ? K_CHG : nw < 4u * NWALK ? K_WALK : K_LATE;
            int r;
            switch (kind) {
            case K_ONE: if (draw(ONE_OFF(f * NONE + no), ONE_V, b, &ft)) ft.one++; no++; break;
            case K_CHG: draw(CHG_OFF(nc), CHG_V, b, &ft); nc++; break;
            case K_HOT: draw(HOT_OFF(nh), HOT_V, b, &ft); nh++; break;
            case K_LATE: {                     /* begun in frame nl * LATE_EVERY */
                r = draw(LATE_OFF(nl), WALK_V, b, &ft);
                if (f >= nl * LATE_EVERY + 2u) { ft.late_n++; if (r) ft.late++; }
                nl++;
                break; }
            default: {                         /* walk: age nw / NWALK frames */
                const u32 age = nw / NWALK, j = nw % NWALK;
                nw++;
                if (f < age) break;
                r = draw(WALK_OFF((f - age) * NWALK + j), WALK_V, b, &ft);
                if (age >= 2u && r && f + TAIL >= FRAMES) (*walk34)++;
                break; }
            }
        }
        batch_end(cur, &ft);
        batch += BPF;
        add(all, &ft);
        if (f + TAIL >= FRAMES) add(last, &ft);
    }
}

int main(void)
{
    vm_base = (u8*)calloc(GUEST_MB, 1u << 20);
    s_arena = (u8*)malloc((size_t)NSLAB << 20);
    s_ref = (u8*)malloc(1u << 20);
    if (!vm_base || !s_arena || !s_ref) { printf("FAIL: memory\n"); return 1; }
    for (u32 k = 0; k < NHOT; k++) fill(HOT_OFF(k), HOT_V, k);
    fill(ONE_OFF(0), (FRAMES * NONE * 0x400u + ONE_V * 16u) / 16u, 50000u);
    fill(WALK_OFF(0), (FRAMES * NWALK * 0x800u + WALK_V * 16u) / 16u, 90000u);
    fill(LATE_OFF(0), (FRAMES / LATE_EVERY + 2u) * 0x2000u / 16u, 70000u);

    /* 1. the four combinations (m: bit 0 admit2, bit 1 evac_on), the oracle attached */
    tally_t a[4], l[4]; u64 w34[4], rec[4], mv[4];
    for (int m = 0; m < 4; m++) {
        cache_new(m & 1, m >> 1, 1);
        run(&a[m], &l[m], &w34[m]);
        rec[m] = s_c.recycled; mv[m] = s_c.moved;
        const rsx_vcache_ver* v = s_c.ver;
        printf("admit2=%d evac=%d: %u frames: served %llu (hits %llu, admitted %llu, moved %llu), nofit %llu, held %llu,"
               " slabs recycled %llu, emptied %llu | last %u frames: hits %llu (walk 3rd/4th draws served %llu of %u,"
               " late draws %llu of %llu), admits %llu, nofit %llu, held %llu | copies differing %llu, changed under a"
               " running batch %llu |"
               " oracle: %llu compared, %llu differing, %llu writes, %llu unsafe\n", m & 1, m >> 1, FRAMES,
               (unsigned long long)a[m].served, (unsigned long long)a[m].hits, (unsigned long long)a[m].admits,
               (unsigned long long)mv[m], (unsigned long long)a[m].nofit, (unsigned long long)a[m].held,
               (unsigned long long)rec[m], (unsigned long long)s_c.evacs, TAIL,
               (unsigned long long)l[m].hits, (unsigned long long)w34[m], TAIL * 2u * NWALK,
               (unsigned long long)l[m].late, (unsigned long long)l[m].late_n,
               (unsigned long long)l[m].admits, (unsigned long long)l[m].nofit, (unsigned long long)l[m].held,
               (unsigned long long)a[m].diff, (unsigned long long)a[m].chg, (unsigned long long)v->draws,
               (unsigned long long)v->diff_draws, (unsigned long long)v->writes, (unsigned long long)v->unsafe_writes);
        CHECK(a[m].diff == 0, "m%d: %llu served copies differ from the reference", m, (unsigned long long)a[m].diff);
        CHECK(a[m].chg == 0, "m%d: %llu draws of B / B-1 changed while B was recorded", m, (unsigned long long)a[m].chg);
        CHECK(v->draws == a[m].served && v->diff_draws == 0 && v->unsafe_writes == 0, "m%d: the oracle disagrees", m);
    }
    CHECK(l[0].nofit > 0, "both off: no nofit in the last frames (the scenario does not reproduce the old freeze)");
    CHECK(l[1].nofit > 0, "admit2 only: no nofit in the last frames (the late ranges do not reproduce the freeze)");
    CHECK(l[3].nofit == 0, "both on: %llu nofit in the last %u frames", (unsigned long long)l[3].nofit, TAIL);
    CHECK(l[3].late == l[3].late_n, "both on: late draws served %llu of %llu",
          (unsigned long long)l[3].late, (unsigned long long)l[3].late_n);
    CHECK(l[3].hits >= TAIL * NHOT, "both on: %llu hits in the last frames, want >= %u",
          (unsigned long long)l[3].hits, TAIL * NHOT);
    CHECK(w34[3] * 100u >= TAIL * 2u * NWALK * 99u, "both on: walk ranges' 3rd / 4th draws served %llu of %u (a stall?)",
          (unsigned long long)w34[3], TAIL * 2u * NWALK);
    CHECK(rec[3] > 0 && mv[3] > 0, "both on: no slab recycled / no copy moved (the scenario does not exercise them)");
    CHECK(a[3].held >= (u64)FRAMES * NONE, "both on: %llu held, want every one-shot (%u)",
          (unsigned long long)a[3].held, FRAMES * NONE);
    CHECK(a[1].one == 0 && a[3].one == 0, "admit2: %llu / %llu one-shot draws served from the cache",
          (unsigned long long)a[1].one, (unsigned long long)a[3].one);
    CHECK(a[0].one > 0 && a[2].one > 0, "admit2=0: no one-shot draw admitted (the scenario does not exercise it)");

    /* 2. a range seen once is held; its second sighting admits it; then it hits */
    {
        cache_new(1, 1, 0);
        tally_t t; memset(&t, 0, sizeof t);
        CHECK(draw(HOT_OFF(0), HOT_V, 1, &t) == 0 && s_c.held == 1, "first sighting: held");
        CHECK(draw(HOT_OFF(0), HOT_V, 1, &t) == 1 && s_c.misses == 1, "second sighting: admitted");
        CHECK(draw(HOT_OFF(0), HOT_V, 2, &t) == 2 && s_c.hits == 1, "third sighting: a hit");
        CHECK(t.diff == 0, "copy differs");
        cache_new(0, 1, 0);
        memset(&t, 0, sizeof t);
        CHECK(draw(HOT_OFF(0), HOT_V, 1, &t) == 1 && s_c.held == 0, "admit2=0: admitted on sight");
    }

    /* 3. the oracle catches a corrupted copy */
    {
        cache_new(1, 1, 1);
        tally_t t; memset(&t, 0, sizeof t);
        draw(HOT_OFF(1), HOT_V, 1, &t); draw(HOT_OFF(1), HOT_V, 1, &t);   /* held, admitted */
        CHECK(s_nsrv[1] == 1, "admitted");
        s_arena[s_srv[1][0].g + 37u] ^= 0x40u;                        /* planted: a stale byte */
        draw(HOT_OFF(1), HOT_V, 2, &t);                               /* a hit on it */
        CHECK(s_c.ver->diff_draws == 1 && s_c.ver->diff_bytes == 1, "the oracle missed a corrupted copy (%llu / %llu)",
              (unsigned long long)s_c.ver->diff_draws, (unsigned long long)s_c.ver->diff_bytes);
        CHECK(t.diff == 1, "the test's own check missed it");
    }

    /* 4. the oracle catches a recycle under a running batch: a planted
     * bookkeeping fault (every slab stamped "old") while batch B-1 read every
     * slab; B then admits new ranges into recycled slabs */
    {
        const u32 nv = 4096u, nfill = (NSLAB << 20) / (nv * 16u) - 1u;   /* 64 KB ranges: the region but one */
        for (u32 k = 0; k < nfill + 2u * NSLAB; k++) fill(BIG_OFF(k), nv, 300000u + k);
        cache_new(1, 0, 1);
        tally_t t; memset(&t, 0, sizeof t);
        u32 b = 100;
        for (u32 r = 0; r < 3; r++, b++) {                            /* held, admitted, hit: every slab read */
            for (u32 k = 0; k < nfill; k++) draw(BIG_OFF(k), nv, b, &t);
            batch_end(b, &t);
        }
        CHECK(s_c.misses == nfill && s_c.hits == nfill && t.chg == 0 && s_c.ver->unsafe_writes == 0,
              "setup: %llu admitted, %llu hits", (unsigned long long)s_c.misses, (unsigned long long)s_c.hits);
        for (u32 s = 0; s < NSLAB; s++) s_c.slab_last[s] = 0;         /* planted: every slab looks old */
        s_c.nofree_batch = ~0u;
        for (u32 k = nfill; k < nfill + 2u * NSLAB; k++) {             /* new ranges, seen twice: admitted */
            draw(BIG_OFF(k), nv, b, &t);
            draw(BIG_OFF(k), nv, b, &t);
        }
        batch_end(b, &t);
        CHECK(s_c.ver->unsafe_writes > 0, "the oracle missed a recycle under a running batch");
        CHECK(t.chg > 0, "the test's own check missed it");
        printf("planted faults: a corrupted copy -> oracle 1 draw / 1 byte differing; slabs recycled under batch B-1"
               " -> oracle %llu unsafe writes, %llu draws changed under the independent check\n",
               (unsigned long long)s_c.ver->unsafe_writes, (unsigned long long)t.chg);
    }

    if (s_fail) { printf("%d check(s) FAILED\n", s_fail); return 1; }
    printf("test_vcache_admit2: all passed\n");
    return 0;
}
