/*
 * ps3recomp - RSX guest vertex fetch
 *
 * Reading a vertex out of guest memory is RSX semantics, not host-API
 * semantics: big-endian components, the NV4097 type encodings, the vertex
 * frequency divisor, and the context-DMA bit in the array offset. Nothing
 * about it is specific to D3D12, Metal or anything else.
 *
 * It nevertheless existed twice -- once in rsx_d3d12_backend.c and again in
 * rsx_metal_backend.m, whose header openly said "ported from the D3D12
 * backend's read_vp_vertex" -- and the two copies had already drifted apart in
 * two ways that matter:
 *
 *   - A DISABLED attribute array must feed the constant vertex attribute
 *     register (NV4097_SET_VERTEX_DATA4F_M), exactly like glColor4f with the
 *     colour array switched off. The D3D12 copy learned this the hard way
 *     (defaulting to black multiplied Rubber Ducky's duck texture away); the
 *     Metal copy substituted caller-supplied literals and never read the
 *     register at all.
 *
 *   - A LOCAL (VRAM) array offset must resolve as local. Routing it through
 *     cellGcmResolveOffset lets the IO table win for any offset whose page the
 *     IO window also covers, and the array silently reads from empty main
 *     memory. The D3D12 copy resolves LOCAL explicitly; the Metal copy did
 *     not, which is that bug still sitting there.
 *
 * So this is the D3D12 version, which is the one that has met real games,
 * lifted out to a single definition. A third backend that needs vertices calls
 * this rather than porting the logic a third time.
 */
#ifndef PS3RECOMP_RSX_VERTEX_FETCH_H
#define PS3RECOMP_RSX_VERTEX_FETCH_H

#include "rsx_commands.h"
#include <stddef.h>

#ifdef __cplusplus
extern "C" {
#endif

/* Guest memory, and the RSX offset -> effective address resolvers.
 *
 * Declared here because every backend that reads guest data needs them, and
 * each one was otherwise carrying its own local `extern` block -- which is how
 * the Metal backend ended up with a use whose declaration lived inside a
 * duplicated fetch routine, and lost it when that duplicate was removed.
 *
 * location: 0 = MAIN (IO-mapped system memory), 1 = LOCAL (VRAM). Resolving
 * LOCAL through cellGcmResolveOffset instead lets the IO table shadow it; see
 * the note on rsx_fetch_attrib below. */
extern u8* vm_base;
u32 cellGcmResolveOffset(u32 offset);
u32 cellGcmResolveLocated(int location, u32 offset);

/* Big-endian scalar reads. Every component in a guest vertex array is stored
 * in the PS3's byte order, so these are the bottom of every fetch path. */
float rsx_rd_bef(const u8* p);      /* 4-byte IEEE float          */
float rsx_rd_half_be(const u8* p);  /* 2-byte IEEE half -> float  */

/* Fetch attribute `idx` (0..15) of vertex `vi` as a float4 into `out`.
 *
 * `out` is always fully written: when the attribute's array is disabled or
 * has a zero stride, it receives the constant vertex attribute register for
 * that slot, which is what the hardware feeds. Components the attribute does
 * not supply (size < 4) keep that register's value.
 *
 * Handles the frequency divisor (instancing) and resolves the array offset
 * through the correct context DMA. Reads guest memory; requires vm_base.
 */
void rsx_fetch_attrib(const rsx_state* st, int idx, u32 vi, float out[4]);

/* ---- Per-draw fetch plan ------------------------------------------------
 *
 * rsx_fetch_attrib decodes the attribute descriptor, copies the constant
 * register and resolves the array offset again for every attribute of every
 * vertex. A plan does that once per draw, for just the attributes the vertex
 * shader reads (`mask`), and resolves each array to ONE linear host range when
 * the RSX offset -> EA mapping is linear over the elements the draw can touch
 * (vertices vlo..vhi). The conversion is then a load, a byte swap and a store.
 *
 * rsx_vfetch_convert is bit-exact with rsx_fetch_attrib for every attribute in
 * the mask: anything the fast path does not cover -- a mapping that is not
 * linear over the range, an unknown type, an element outside the planned
 * range -- is handed to rsx_fetch_attrib itself (RSX_VF_SLOW).
 *
 * Linearity: cellGcmResolveLocated(LOCAL, o) is localAddress + o, and
 * cellGcmResolveOffset maps 1 MB pages (offset >> 20), each page either to
 * VRAM or through the IO table; within a page both are o + constant. So a
 * range is linear exactly when every 1 MB page boundary inside it continues
 * the line from its first element, which is what the plan checks.
 * VFETCH_CHECK=1 re-fetches every converted vertex through rsx_fetch_attrib
 * and reports the first mismatches (diagnostic). */
#define RSX_VF_CONST 0   /* disabled / zero stride: the constant register   */
#define RSX_VF_FAST  1   /* linear host range, known type                   */
#define RSX_VF_SLOW  2   /* per vertex through rsx_fetch_attrib             */

typedef struct rsx_vf_slot {
    u8  mode;       /* RSX_VF_*                                             */
    u8  type;       /* NV4097 vertex type (FAST)                            */
    u8  n;          /* components read from memory, 1..4                    */
    u8  fmode;      /* 0 per vertex, 1 divide (instance), 2 modulo (repeat) */
    u8  idx;        /* attribute index 0..15                                */
    u8  bytes;      /* bytes of one element in memory (FAST)                */
    u8  loc;        /* 1 = LOCAL (offset bit 31 clear), 0 = MAIN            */
    u8  pad;
    u32 freq;       /* frequency divisor (fmode 1/2)                        */
    u32 stride;     /* guest array stride                                   */
    u32 off;        /* offset & 0x7FFFFFFF                                  */
    u32 elo, ehi;   /* element range ea0 covers (FAST)                      */
    u32 ea0;        /* resolved EA of element elo (FAST)                    */
    float k[4];     /* constant register vertex_data4f[idx]                 */
} rsx_vf_slot;

typedef struct rsx_vfetch_plan {
    const rsx_state* st;
    u32 mask;       /* planned attributes; output slot order is ascending   */
    u32 nslots;     /* popcount(mask): output vertex = nslots float4        */
    u32 vlo, vhi;   /* vertex range the plan covers                         */
    int hashable;   /* every slot CONST or FAST (rsx_vfetch_hash works)     */
    rsx_vf_slot s[16];
} rsx_vfetch_plan;

/* Build a plan for attributes `mask` of vertices vlo..vhi (inclusive). */
void rsx_vfetch_plan_init(rsx_vfetch_plan* p, const rsx_state* st, u32 mask,
                          u32 vlo, u32 vhi);
/* Convert n vertices -- vis[0..n-1], or first..first+n-1 when vis is NULL --
 * to nslots float4 each, out_stride bytes apart. `out` may be write-combined
 * memory: it is only ever written, 16 bytes at a time, in order. */
void rsx_vfetch_convert(const rsx_vfetch_plan* p, const u32* vis, u32 first,
                        u32 n, void* out, u32 out_stride);
/* Everything a converted vertex depends on except guest memory contents:
 * mask, per-slot mode/type/size/stride/frequency/offset/context and constant
 * registers; with_mapping adds each FAST slot's resolved EA (the offset ->
 * EA mapping can change over time, e.g. cellGcmMapMainMemory). */
u64  rsx_vfetch_plan_sig(const rsx_vfetch_plan* p, int with_mapping);
/* 64-bit content hash of the guest bytes every FAST slot reads for the
 * planned range (overlapping interleaved spans are hashed once). Returns 0
 * and leaves *h alone when the plan is not hashable. */
int  rsx_vfetch_hash(const rsx_vfetch_plan* p, u64* h);
/* Raw 64-bit hash of a byte span (exposed for tests). */
u64  rsx_vhash64(const u8* p, size_t n, u64 seed);
/* The content hash rsx_vfetch_hash uses: rsx_vhash64 for spans under 256
 * bytes (and in builds without SSE4.1), a vector XXH3-style loop above; the
 * SSE and AVX2 loops give the same value. */
u64  rsx_vhash64x(const u8* p, size_t n, u64 seed);

/* ---- Primitive expansion ------------------------------------------------
 * The VP path draws triangle lists. rsx_vexpand writes, in triangle-list
 * order, the position (0..count-1) of each stream entry: TRIANGLES as is,
 * QUADS (v0,v1,v2)(v0,v2,v3), TRIANGLE_STRIP with alternating winding,
 * TRIANGLE_FAN around entry 0 -- the expansion the per-primitive upload paths
 * have always done. Returns the number written (rsx_vexpand_count), 0 for a
 * primitive the VP path does not draw. */
u32 rsx_vexpand_count(u32 prim, u32 count);
u32 rsx_vexpand(u32 prim, u32 count, u32* order);
/* Highest stream entry the expansion reads + 1 (QUADS ignore a partial quad). */
u32 rsx_vexpand_used(u32 prim, u32 count);

/* ---- Unique-vertex assignment --------------------------------------------
 * Direct-mapped table: guest vertex index -> output element, valid for one
 * generation (one draw record, one buffer half, one fetch plan). A collision
 * only costs a duplicate conversion, never a wrong vertex. */
#define RSX_VDEDUPE_BITS 12
typedef struct rsx_vdedupe_ent {
    u32 vi, g, e, pad;      /* one 16-byte entry: a probe touches one line */
} rsx_vdedupe_ent;
typedef struct rsx_vdedupe {
    u32 gen;
    rsx_vdedupe_ent t[1u << RSX_VDEDUPE_BITS];
} rsx_vdedupe;
void rsx_vdedupe_reset(rsx_vdedupe* d);   /* new generation */
/* For guest indices vis[0..n-1]: ib[j] = element of vis[j]. Unseen indices get
 * *next_elem, *next_elem + 1, ... and are appended to newv (capacity n).
 * Returns how many were new. */
u32 rsx_vdedupe_run(rsx_vdedupe* d, const u32* vis, u32 n, u32* next_elem,
                    u32* ib, u32* newv);

/* ---- Cross-batch converted-vertex cache ---------------------------------
 *
 * A draw's planned vertex range [vlo, vhi] converted once into a persistent
 * region of the vertex arena and reused by later draws -- this frame or the
 * next -- that plan the same range with the same signature (attributes,
 * constants, resolved addresses, output stride) AND whose guest bytes hash the
 * same (rsx_vfetch_hash: every byte the conversion reads). No write tracking
 * is needed for correctness; with it, the hash could be skipped.
 *
 * The region is 1 MB slabs filled in turn. Every use stamps its slab with the
 * batch number; a slab is recycled only when its stamp is at least min_age
 * batches old. GPU safety needs 2 (render_frame waits for the GPU before it
 * records the next batch, so batch B-2 has finished when batch B is being
 * built, while B-1 may still be executing); the default is larger
 * (RSX_VCACHE_MIN_AGE) so that slabs the current frames keep hitting are not
 * recycled: a frame's draws reach the cache in the same cyclic order every
 * frame, and with a 2-batch age a working set even slightly larger than the
 * region evicted every range just before its next use -- 0 hits, every draw
 * paying hash + conversion (verifier's vbench: 4688 static 32 KB ranges in a
 * 64 MB region, 0 hits in 4 frames). With the longer age the region keeps the
 * ranges it holds and the overflow takes the per-record path (nofit), which
 * is detected before the content hash is computed. Entries in a recycled slab
 * die with it (slab generation). Ranges whose content keeps changing (dynamic
 * buffers) are bypassed for a while so they do not churn slabs.
 *
 * Why the region filled up (PF5, NOTES 2026-10-27; the [VCSTAT] census):
 * inFamous 2 draws ~1000 ranges a frame at the prologue's gate fight (~90 on
 * the busy street) that it never draws again -- geometry written to new
 * addresses every frame. Admitted on sight, their dead copies filled every
 * slab around the few ranges the frames still hit (each hit re-stamps its
 * slab), and their live entries filled the table, which then forgot hot
 * ranges (slot 0 of a full probe window) and admitted them again in other
 * slabs. Within 4-9 s of a load all 256 slabs were pinned, holding 4-22 MB of
 * ranges any frame still hit and 153-206 MB of orphaned copies; nothing was
 * admitted after that and 130-4500 draws a frame converted every frame.
 *
 * admit2 (VCACHE_ADMIT2, default on; PF5): a range is admitted on its second
 * sighting. A key the table does not hold is looked up in a direct-mapped
 * filter of first sightings beside the table (seen[], RSX_VCACHE_SEEN slots);
 * not there, it is written there and the draw converts into the stream half,
 * as a range that does not fit does -- no hash, no slab, no table entry;
 * there, the range is admitted. The filter only says "seen": a key another
 * overwrote costs one more stream conversion, a 64-bit key matched by chance
 * an admission one sighting early (the old path's every admission). And an
 * admission whose probe window holds only live entries takes the least
 * recently used one that no draw used for min_age batches (each entry's
 * `last`: its admission, hits, moves and bypassed sightings); with none it is
 * refused -- the stream path; the key stays in the filter -- rather than
 * forgetting slot 0, which may be a range the frames still hit (on the busy
 * street that took the region from 115 recyclable slabs to none in 25 s even
 * with the filter: ~130 forgets a frame). admit2 = 0: a range is admitted on
 * its first sighting and a full window forgets slot 0 (the old path).
 *
 * evac (VCACHE_EVAC, default on; PF5): a slab a few ranges the frames still
 * hit keep from recycling -- one admitted late (its content changed, new
 * geometry came into view) among copies long dead -- is emptied. As the
 * allocator opens a slab, or finds none to open, and fewer than nslab / 8 (at
 * least 2) slabs are free or recyclable, the slab whose live copies hold the
 * fewest bytes is chosen (slab_live, kept per admission, move and recycling;
 * never the current slab); a hit on a copy in it converts the range again
 * into the current slab, as a miss would, or takes the stream path when there
 * is no room -- either way no draw reads the slab any more, so its stamp ages
 * and the allocator recycles it by the usual rule (min_age: no new GPU-safety
 * assumption). One slab at a time: at most 1 MB of conversions per min_age
 * batches. Without it, admit2's pinned slabs still grew ~18 a minute on a
 * street walk in one place, and a region with late hot ranges in every slab
 * freezes again (tests/test_vcache_admit2.c). evac = 0: no slab is emptied
 * (the old path).
 *
 * Neither part changes what a draw reads: a copy is still served only for the
 * same key and the same content hash, every write into the region is an
 * admission (or a move) into a slab the allocator opened under min_age, and
 * the filter, the table's victim and the slab chosen are bookkeeping that
 * never writes the arena. VCACHE_VERIFY checks both claims draw by draw. */
typedef struct rsx_vcache_ent {
    u64 sig, h, g;          /* plan signature, content hash, arena offset   */
    u32 lo, hi, stride;
    u32 slab_gen;
    u16 slab;
    u8  dyn, bypass;
    u32 last;               /* batch of its last use (admit2's victim)      */
    u32 vbat, vep;          /* batch and sync epoch its content was last
                             * hashed (or converted) in: a hit in the same
                             * pair skips the hash (rsx_vemit_sync)        */
    u32 pad[2];
} rsx_vcache_ent;
_Static_assert(sizeof(rsx_vcache_ent) == 64, "rsx_vcache_ent: one cache line");

/* VCACHE_STATS (diagnostic; the backend's [VCSTAT] census): beside the
 * table, each entry's admission batch, last use and hits, and a set of every
 * range key ever looked up (how often, how big), so that a census can say
 * what keeps the slabs from being recycled -- the ranges the frames still hit
 * in each, and how much of each is dead. NULL (the default): nothing is kept;
 * nothing the cache decides reads it either way. */
typedef struct rsx_vcache_dg { u32 born, last, hits, adm; } rsx_vcache_dg;
typedef struct rsx_vcache_key { u64 k; u32 first, n, bytes, pad; } rsx_vcache_key;
#define RSX_VCD_KEYS (1u << 22)
typedef struct rsx_vcache_diag {
    rsx_vcache_dg*  ent;    /* nent, parallel to the table                  */
    rsx_vcache_key* key;    /* RSX_VCD_KEYS slots, open addressing          */
    u32 nkey, key_full;     /* keys held; sightings the set had no room for */
    /* since the last census: admissions by why the range had no live copy --
     * a key never seen before, its content changed, its copy's slab was
     * recycled, the table had forgotten it (seen before, no entry; with admit2
     * a third or later sighting), its second sighting (admit2); nofit on a
     * key's first sighting / a later one; live entries overwritten (all probe
     * slots live); copies replaced unhit / after hits */
    u64 adm_first, adm_changed, adm_dead, adm_forgot, adm_second;
    u64 nofit_first, nofit_seen;
    u64 forget, die0, die1;
} rsx_vcache_diag;

typedef struct rsx_vcache {
    u64 base;               /* arena byte offset of the region             */
    u32 nslab, cur;
    u32* slab_gen;
    u32* slab_last;         /* batch that last referenced the slab         */
    u32* slab_used;         /* bytes allocated (0 = never used)            */
    rsx_vcache_ent* ent;
    u32 nent;               /* power of two                                */
    u32 min_age;            /* batches a slab must go unreferenced before
                             * it is recycled; >= 2 (GPU safety)           */
    u32 nofree_batch;       /* batch in which no slab was recyclable       */
    u64 hits, misses, bypassed, nofit;   /* statistics                     */
    u64 recycled;           /* statistic: used slabs taken again           */
    u64 held;               /* statistic: first sightings left to the stream (admit2) */
    u64 refused;            /* statistic: admissions with no entry to take (admit2) */
    u32 admit2;             /* admit on the second sighting (init: 1)      */
    u64* seen;              /* admit2: RSX_VCACHE_SEEN keys of first sightings (0 = empty) */
    u32 evac_on;            /* empty slabs kept by a few hot ranges (init: 1) */
    u32 evac;               /* the slab being emptied (~0u: none)          */
    u32* slab_live;         /* evac: bytes of the table's live copies in each slab */
    u64 moved, evacs;       /* statistics: copies moved out; slabs chosen  */
    rsx_vcache_diag* dg;    /* VCACHE_STATS; NULL = off                    */
    struct rsx_vcache_ver* ver;   /* VCACHE_VERIFY; NULL = off             */
} rsx_vcache;

#define RSX_VCACHE_SLAB (1u << 20)
#define RSX_VCACHE_MIN_AGE 16u   /* default min_age: a few frames of batches */
#define RSX_VCACHE_SEEN (1u << 17)   /* admit2's filter: 1 MB; ~1000 new keys a frame
                                      * overwrite a given slot with p ~0.8% a frame */
/* Region [base, base + bytes) of the arena; nent: entry table size (pow2).
 * Sets min_age to RSX_VCACHE_MIN_AGE; a caller may raise it (never below 2).
 * Sets admit2 and evac_on (a caller may clear them: the old path). */
int  rsx_vcache_init(rsx_vcache* c, u64 base, u64 bytes, u32 nent);
/* Converted copy of plan p's range at `stride` bytes per vertex: on success
 * returns 1 and *g = arena offset of vertex p->vlo (vertex v at
 * *g + (v - p->vlo) * stride), *hit says whether it was reused. Returns 0
 * when the caller should convert into its per-batch stream instead (plan not
 * hashable, range too large for a slab, bypassed as dynamic, or no slab old
 * enough to recycle). arena: host pointer of arena offset 0 (write-only). */
int  rsx_vcache_get(rsx_vcache* c, const rsx_vfetch_plan* p, u32 stride,
                    u8* arena, u32 batch, u64* g, int* hit);

/* VCACHE_STATS: attach the diagnostic tables (0: out of memory); clear the
 * entries' stamps after the table was cleared (the key set stays). */
int  rsx_vcache_diag_on(rsx_vcache* c);
void rsx_vcache_diag_clear(rsx_vcache* c);
/* The census as of `batch` (a slab is "pinned" while its stamp is younger
 * than min_age; an entry is "hot" while its last use is): slabs used /
 * recyclable / pinned, pinned slabs by the hot ranges in them (0, 1, 2-4, 5+)
 * and the hot KB they hold (p50 / p90); bytes used, in hot copies, in cold
 * live copies (and of those never hit), orphaned (no entry: a superseded or
 * forgotten copy); keys in admit2's filter; keys first seen before `since`
 * seen once / more often and the bytes of their ranges. Needs c->dg. */
typedef struct rsx_vcache_census {
    u32 used, recyclable, pinned, pin_by[4], hot_kb_p50, hot_kb_p90;
    u64 used_b, hot_b, cold_b, cold0_b, orphan_b;
    u32 live, hot, seen, keys, once, evac_kb;
    u64 once_b, multi_b;
} rsx_vcache_census;
void rsx_vcache_census_run(const rsx_vcache* c, u32 batch, u32 since, rsx_vcache_census* o);

/* VCACHE_VERIFY (diagnostic; the backend's [VCVERIFY]; PF5): every draw the
 * cache serves -- a hit, an admission or a move -- also runs the conversion it
 * replaces: the plan's whole range converted afresh from the guest bytes
 * (the converter the stream path runs for a draw the cache does not serve)
 * into cached memory and compared with
 * the copy the draw's indices name in the arena, i.e. the bytes the GPU reads
 * (per vertex the 16 bytes of each attribute the layout holds; the arena is
 * write-combined: read with streaming loads). And every conversion into the
 * region is checked against the draws that read the bytes it overwrites,
 * from stamps per 16 bytes kept beside the cache's own (slab) bookkeeping:
 * no byte a draw of this batch, or of the previous one, read may be
 * rewritten -- render_frame waits for the GPU before it submits a batch, not
 * before the walker records the next one, so the previous batch may still be
 * running. Counts only: nothing the cache decides reads it. */
typedef struct rsx_vcache_ver {
    u32* ref;               /* per 16 bytes of the region: 1 + the last batch a served draw read them in */
    u8*  tmp;               /* the fresh conversion                        */
    u64  tmp_cap;
    u64  draws, bytes, diff_draws, diff_bytes;   /* served draws compared, bytes, differing */
    u64  writes, unsafe_writes, unsafe_gran;     /* conversions into the region checked; unsafe ones */
    u64  odd_stride;        /* draws whose stride is not 16 x the attributes (compared per attribute) */
    u32  nlog;              /* detail lines printed (at most 8)            */
} rsx_vcache_ver;
int  rsx_vcache_verify_on(rsx_vcache* c);      /* allocates c->ver; 0 on failure */
/* The table was cleared with the GPU idle: no draw reads the region. */
void rsx_vcache_verify_clear(rsx_vcache* c);

/* ---- One draw entry: vertices + triangle-list indices --------------------
 *
 * For one DRAW_ARRAYS / DRAW_INDEX_ARRAY entry (`count` stream entries from
 * `first`; indexed reads the index array exactly as the old read_guest_index
 * did): expands the primitive to a triangle list of u32 indices into ib, each
 * naming a converted vertex by its arena element number (arena offset /
 * stride). Vertices come from the cache (whole planned range, when dense
 * enough and hashable) or are converted into the stream half once per
 * distinct guest vertex (dd: the caller resets it for each new record; it is
 * also reset here when the attribute setup changes). Not reentrant (one
 * static scratch buffer): the RSX thread's. */
typedef struct rsx_vemit {
    const rsx_state* st;
    u32 prim, first, count;
    int indexed;
    u32 mask, stride;           /* layout: attributes, 16 * popcount(mask)  */
    u8* arena;                  /* host pointer of arena offset 0           */
    u64 half0, half_bytes;      /* this batch's stream half in the arena    */
    u32 vb_used;                /* in/out: bytes used in the stream half    */
    u32* ib;                    /* out: the entry's indices                 */
    rsx_vdedupe* dd;
    u64* dd_sig;                /* plan signature dd belongs to (0 = none)  */
    rsx_vcache* vc;             /* NULL: no cache                           */
    u32 batch;
    u32 converted;              /* out: vertices converted                  */
    int cached;                 /* out: indices name cached vertices        */
} rsx_vemit;
/* Returns the number of indices written to ib (rsx_vexpand_count), 0 when
 * the primitive draws nothing or the stream half has no room.
 *
 * VEMIT_FAST (default on; VEMIT_FAST=0 runs the reference code): the same
 * function with cheaper internals -- prefetches of the guest index / vertex
 * lines and of the path's own tables ahead of their use, a one-pass fetch
 * plan, both plan signatures in one pass, a byte-mark distinct count, a fused
 * dedupe probe, a per-slot specialised conversion doing the same operations.
 * Every output (ib, arena bytes, vb_used, dedupe table, cache state) is
 * bit-identical to the reference; the test vb4.c checks that differentially. */
u32 rsx_vemit_run(rsx_vemit* e);
/* A stream-only range of RSX local memory [lo, hi) (offsets): vertex data there is written fresh for every
 * draw (a title's per-frame vertex ring), so a draw with an attribute in it skips the converted-vertex
 * cache (the density count, signatures and probe a ring draw would only waste) and takes the stream path.
 * 0, 0 = none (the default). */
void rsx_vemit_set_stream_range(u32 lo, u32 hi);
/* A sync point in the command stream: anything that lets another processor run on (a label, semaphore,
 * report, reference write), changes where commands come from (jump, call, return), or is not a 3D-class
 * method (copies, blits). Guest memory may change from here on as far as the command stream is concerned, so
 * converted-vertex cache hits hash their range again (VC_SKIPHASH=0: always hash). */
void rsx_vemit_sync(void);

/* Prefetch hint for an entry about to be emitted: the index span (indexed) or
 * the head of each enabled attribute array from `first` (non-indexed). Call
 * it as early as the entry is known -- the backend does, before it builds the
 * record (constant bank, program lookup), so the guest lines are on their way
 * while that runs. Reads nothing, writes nothing, never faults; VPREFETCH=0
 * (or VEMIT_FAST=0) turns it -- and rsx_vemit_run's own prefetches -- off. */
void rsx_vemit_prefetch(const rsx_state* st, u32 prim, u32 first, u32 count, int indexed);

#ifdef __cplusplus
}
#endif
#endif /* PS3RECOMP_RSX_VERTEX_FETCH_H */
