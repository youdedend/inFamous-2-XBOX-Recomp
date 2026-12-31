/*
 * ps3recomp - guest texture residency for the D3D12 backend: guest-write
 * tracking, the content hash, and the key -> slot map.
 *
 * The backend keeps every guest texture it has uploaded resident in a slot and
 * has one question to answer each time a draw binds one: have the guest bytes
 * under it changed since the slot read them? It used to answer by re-reading
 * them -- a 1024-sample sparse checksum per distinct texture per batch, after
 * a linear scan of all 1024 slots per binding -- which costs more than the
 * uploads it saves once a scene binds several hundred distinct textures a
 * batch, and still misses an update that touches none of the sampled words
 * (a glyph rasterised into a font atlas, a decal stamped into a tile).
 *
 * This header holds the parts that do not depend on D3D12, so a test can drive
 * them without a device -- with real writer threads on a write-watched arena,
 * checking after every quiescent round that no resident texture is stale.
 *
 * ---------------------------------------------------------------------------
 * Who writes guest memory under a texture (and therefore what must be seen)
 * ---------------------------------------------------------------------------
 *   - Lifted PPU scalar stores: vm_write8/16/32/64 (ppu_loader.cpp).
 *   - Lifted PPU VECTOR stores (stvx & co.) and dcbz: inline memcpy/memset into
 *     vm_base in the generated code. No hook can see them short of re-lifting.
 *   - HLE code: vm_write* / vm_memcpy_to / vm_memset (ppu_memory.h) and raw
 *     GUEST_PTR memcpy in libs/.
 *   - cellFsRead / cellFsReadWithOffset: fread straight into vm_base
 *     (ppu_fs.cpp) -- a KERNEL write.
 *   - SPU DMA PUT / PUTL lists / PUTLLC / PUTLLUC: memcpy in
 *     mfc_do_transfer_impl (spu_dma.h) and the lock-line commits
 *     (spu_coherency.c). Bink's decoded planes and anything SPU-decompressed
 *     (psarc/zlib streaming) arrive this way.
 *   - RSX-side copies run by the runtime: NV3089 scaled image (vm_write32 per
 *     texel, linear destination) and its NV309E swizzled-destination path (raw
 *     memcpy), NV308A inline image (vm_write32), all in cellGcmSys.c. NV0039
 *     (m2mf) is not implemented, so it writes nothing today.
 *   - The backend's own render-target / zeta readbacks into guest memory
 *     (rsx_d3d12_readback_surface, zeta readback): raw stores.
 *   - Render-target aliases are NOT guest writes: a surface the backend draws
 *     exists only on the GPU, and a texture bound at its offset samples the
 *     off_rt resource directly (off_rt_find_tex runs before the uploader). The
 *     guest bytes at that offset change only through a readback, above.
 *
 * Every one of those is a CPU store (or a kernel copy) into the one guest
 * arena, which is why the primary mechanism is the OS's own page tracking:
 *
 * 1. Write watch (when the host reserved the arena with MEM_WRITE_WATCH).
 *    GetWriteWatch reports every 4 KB page written since its last reset, by
 *    any thread, including fread/ReadFile -- buffered and unbuffered -- and
 *    SSE/non-temporal stores (each verified on a guest-shaped arena: 4 GB
 *    reserve, 64 KB VEH demand commit). A page costs nothing until it is
 *    reset; the first write after a reset takes one soft fault (~0.45 us
 *    measured) on the WRITING thread -- the PPU or an SPU -- so resets are
 *    rationed:
 *      - a page under a resident texture is reset when it is tracked and each
 *        time a harvest reports it, unless it was dirty TC_HOT_STREAK harvests
 *        running (a hot neighbour, a vertex ring sharing the page): then it
 *        is left dirty, re-armed every 64 rounds;
 *      - PF3 (TEX_WW_RSX, default 1; 0 = off): a page the RSX's own copies
 *        (NV3089 / NV309E / NV308A in cellGcmSys.c, on the walker thread)
 *        wrote within the last TC_RSX_ROUNDS rounds is left dirty too. inFamous
 *        2 NV3089-copies two 3.5 MB surfaces to main memory every frame for its
 *        SPU jobs (the RSX samples them as well: tracked); reset after every
 *        frame's report, each of their ~1800 pages took a soft fault on the
 *        walker's next copy -- ~0.75 ms of a 17 ms frame, before the label the
 *        SPU lighting waits for. Left dirty, the pages are reported by every
 *        harvest, so a write by any other thread is still seen; their slots
 *        are re-hashed at each bind (they are re-uploaded every frame anyway).
 *        (A general rule -- any page dirty 3 times within 16 harvests is hot
 *        -- was measured too: 0.6 ms better than none, 0.4 ms worse than this
 *        one, as more textures bound in every batch are then re-hashed);
 *      - any other dirty page inside the harvested span is reset the first
 *        time it is seen, so data written once (everything loaded at level
 *        start) stops being reported; seen dirty again, it is written
 *        repeatedly and is left dirty, re-armed every 256 rounds. A write-
 *        heavy page nobody samples thus costs its writer at most a couple of
 *        faults per ~256 batches, and the render thread ~17 ns per harvest.
 *
 * 2. No write watch (another host, or TEX_WW=0): the backend falls back to the
 *    sparse checksum per bound texture per batch, exactly the old behaviour
 *    (a software-only scheme cannot be made complete: see vector stores).
 *
 * Generation rule (round = one texture prepass that binds anything):
 *   - tc_wt_round_begin raises the round to r and harvests: every dirty page
 *     some slot reads gets gen = r. Bytes read during round r are read after
 *     that harvest's resets, so they include every write the harvest saw.
 *   - A write that lands after a page's reset is reported by the next harvest
 *     (gen = r+1 or later).
 *   - A slot whose bytes were read (or verified) in round v is stale iff one of
 *     its pages has gen > v. last_dirty (the newest gen handed out) makes the
 *     common no-writes case O(1).
 *   - A page left dirty on purpose (hot) is reported by every harvest, so its
 *     slots are re-verified every round -- by content hash, so a write that
 *     did not change the texture's bytes costs a hash, not an upload.
 *   - GetWriteWatch (no reset) then ResetWriteWatch on the reported runs: a
 *     write landing between the two is not reported again, which is safe
 *     because every read of that page happens after the reset (the slot is
 *     either already stale with gen = r, or reads after the harvest).
 *
 * Which round a batch is judged by (TX1, TEX_FENCE; the backend's
 * tex_fence_hook and tc_round_ensure). The backend records the FIFO's draws
 * and validates and reads their textures when it replays them (render_frame).
 * On a PS3 the RSX reads a texture when it draws, and a completion point after
 * the draw -- NV406E SET_REFERENCE (cellGcmFinish's fence), a back-end label
 * (0x1D70) -- reaches the PPU and the SPUs only after those reads: a writer the
 * game releases with it cannot change what the draws before it read. The
 * walker passes such a point long before the replay, so without a rule a write
 * it released could land before the batch's harvest and be uploaded for the
 * draws before it, a copy NEWER than the memory at their fence (inFamous 2's
 * water job, NOTES TX1). The rule: at a fence with records pending the backend
 * harvests (tc_wt_fence_harvest) and keeps the round; the next record starts a
 * new batch, so every record of a batch with a fence precedes it; at that
 * batch's first validation, while the fence's harvest is still the latest
 * (tc_wt_fence_current), no round begins: each slot is judged by the writes
 * harvested up to the fence, and a write after it is reported by the next
 * batch's harvest -- where the draws after the fence are. A slot that is
 * judged written (a write since it was last read: the replay reads it again)
 * could also be rewritten after the fence, before the replay (the same texture
 * written on both sides of it). One up to TEX_FENCE_COPY_MAX (256 KB) has its
 * bytes copied at the fence and the replay reads the copy; so has a larger one
 * over a page the hot rule leaves dirty (every harvest reports it: a movie's
 * planes) while the fence's such copies stay within TEX_FENCE_HOT_MAX (4 MB).
 * Any other larger one is watched instead: the fence's harvest reset its pages
 * (a hot one over the budget is reset then), so at the replay the write watch itself says
 * whether anything wrote it since (tc_wt_written_now, asked before and after
 * the read): nothing -- the guest memory is the bytes at the fence; something
 * -- counted ([TEXFENCE] "rewritten after the fence"). A larger one over pages
 * TEX_WW_RSX keeps dirty (tc_wt_span_rsx: every harvest reports them;
 * inFamous 2's two 3.5 MB copy targets) is hashed at the fence and compared
 * at the replay, counted the same way. A slot the fence marked is not evicted
 * in its batch's prepass (unless nothing else is free: counted); a fence that
 * lapses (a record after it, a harvest since) takes its marks with it; at
 * most TEX_FENCE_MAX fences open per guest frame (the state: tc_fence below).
 * A texture with no slot at the fence (first bound in the fenced batch) is
 * copied by key, up to the cap and 1 MB a fence (tc_fznew). PF3_VERIFY
 * compares every bind of a fenced batch with the bytes at its fence.
 */
#ifndef PS3RECOMP_RSX_TEX_CACHE_H
#define PS3RECOMP_RSX_TEX_CACHE_H

#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <windows.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define TC_PAGE_SHIFT  12u
#define TC_NPAGES      (1u << 20)                 /* 4 GB guest space / 4 KB    */
#define TC_REG_SHIFT   14u                        /* harvest regions: 64 MB     */
#define TC_NREG        (TC_NPAGES >> TC_REG_SHIFT)
#define TC_HOT_STREAK  3u                         /* dirty this many harvests in a row: leave it dirty */
#define TC_RSX_ROUNDS  16u                        /* TEX_WW_RSX: an RSX write keeps its pages dirty this long */

/* ---------------------------------------------------------------------------
 * Write tracking
 * -----------------------------------------------------------------------*/
typedef struct {
    uint32_t* gen;       /* [TC_NPAGES] last round a write to a TRACKED page was seen */
    uint16_t* ref;       /* [TC_NPAGES] resident slots reading the page               */
    uint8_t*  streak;    /* [TC_NPAGES] consecutive harvests the page was dirty (bits
                          * 0-6); bit 7: reset once already while nobody tracked it */
    uint8_t*  seen;      /* [TC_NPAGES] low byte of the last round it was dirty       */
    uint8_t*  base;      /* vm_base                                                   */
    uint32_t  round;     /* current round (render thread)                             */
    uint32_t  last_dirty;/* newest gen handed out                                     */
    int       os_ww;     /* GetWriteWatch works on the guest arena                    */
    uint32_t  lo[TC_NREG], hi[TC_NREG];   /* tracked page bounds per region, [lo,hi)  */
    int       bounds_stale;               /* a page dropped to ref 0: recompute       */
    uint32_t* rsx_round; /* [TC_NPAGES] TEX_WW_RSX: the first round whose harvest sees the
                          * page's last write by the RSX's own copies (0 = none);
                          * NULL = the rule is off                                       */
    uint32_t  rsx_kept;  /* stats: tracked dirty pages left dirty by that rule            */
    PVOID*    hits;
    ULONG_PTR cap;
    /* stats since the last tc_wt_stats_clear */
    double    harvest_s;
    uint32_t  harvests, dirty_tracked, dirty_other, resets, hot_kept;
} tc_wtrack;

static tc_wtrack s_tcw;

static double tc_now(void)
{
    static LARGE_INTEGER f; LARGE_INTEGER c;
    if (!f.QuadPart) QueryPerformanceFrequency(&f);
    QueryPerformanceCounter(&c);
    return (double)c.QuadPart / (double)f.QuadPart;
}

/* Probe: does GetWriteWatch accept the arena? It succeeds only inside a region
 * reserved with MEM_WRITE_WATCH; the probed page need not be committed. */
static int tc_wt_probe(uint8_t* arena)
{
    PVOID one[1]; ULONG_PTR n = 1; DWORD gran = 0;
    return arena && GetWriteWatch(0, arena, 0x1000, one, &n, &gran) == 0;
}

/* Render thread, once. allow_ww = 0 forces checksum validation. Returns
 * whether write watch is in use (0 also when the arrays cannot be had). */
static int tc_wt_init(uint8_t* arena, int allow_ww)
{
    if (s_tcw.gen) return s_tcw.os_ww;
    memset(&s_tcw, 0, sizeof s_tcw);
    for (uint32_t k = 0; k < TC_NREG; k++) { s_tcw.lo[k] = 0xFFFFFFFFu; s_tcw.hi[k] = 0; }
    s_tcw.base  = arena;
    s_tcw.round = 1;
    if (!allow_ww || !tc_wt_probe(arena)) return 0;
    /* Demand-zero: only the pages under tracked textures are ever touched. */
    uint8_t* mem = (uint8_t*)VirtualAlloc(NULL, (SIZE_T)TC_NPAGES * (4 + 2 + 1 + 1 + 4),
                                          MEM_RESERVE | MEM_COMMIT, PAGE_READWRITE);
    PVOID* hits = (PVOID*)malloc((size_t)(1u << 15) * sizeof(PVOID));
    if (!mem || !hits) {
        if (mem) VirtualFree(mem, 0, MEM_RELEASE);
        free(hits);
        return 0;
    }
    s_tcw.gen    = (uint32_t*)(void*)mem;
    s_tcw.ref    = (uint16_t*)(void*)(mem + (size_t)TC_NPAGES * 4);
    s_tcw.streak = mem + (size_t)TC_NPAGES * 6;
    s_tcw.seen   = mem + (size_t)TC_NPAGES * 7;
    s_tcw.hits   = hits;
    s_tcw.cap    = 1u << 15;
    s_tcw.os_ww  = 1;
    /* TEX_WW_RSX (PF3; see tc_wt_harvest_span): default 1, 0 = off. */
    { const char* e = getenv("TEX_WW_RSX");
      if (!(e && *e == '0')) s_tcw.rsx_round = (uint32_t*)(void*)(mem + (size_t)TC_NPAGES * 8);
      fprintf(stderr, "[TEXCACHE] pages the RSX's own copies write stay dirty for %u rounds after each write%s%c",
              TC_RSX_ROUNDS, s_tcw.rsx_round ? " (TEX_WW_RSX=1)" : ": off (TEX_WW_RSX=0)", 10); }
    return 1;
}

static inline void tc_wt_pages(uint32_t ea, uint32_t len, uint32_t* p0, uint32_t* p1)
{
    uint64_t end = (uint64_t)ea + (len ? len : 1u) - 1u;
    if (end > 0xFFFFFFFFull) end = 0xFFFFFFFFull;
    *p0 = ea >> TC_PAGE_SHIFT;
    *p1 = (uint32_t)(end >> TC_PAGE_SHIFT);
}

static void tc_wt_reset_run(uint32_t p0, uint32_t p1x)    /* pages [p0, p1x) */
{
    if (p1x <= p0) return;
    ResetWriteWatch(s_tcw.base + ((uint64_t)p0 << TC_PAGE_SHIFT),
                    (SIZE_T)(p1x - p0) << TC_PAGE_SHIFT);
    s_tcw.resets++;
}

static void tc_wt_bounds_add(uint32_t p0, uint32_t p1)    /* pages [p0, p1] */
{
    for (uint32_t k = p0 >> TC_REG_SHIFT; k <= (p1 >> TC_REG_SHIFT) && k < TC_NREG; k++) {
        const uint32_t rlo = k << TC_REG_SHIFT, rhi = (k + 1u) << TC_REG_SHIFT;
        const uint32_t a = p0 > rlo ? p0 : rlo;
        const uint32_t b = (p1 + 1u) < rhi ? (p1 + 1u) : rhi;
        if (a < s_tcw.lo[k]) s_tcw.lo[k] = a;
        if (b > s_tcw.hi[k]) s_tcw.hi[k] = b;
    }
}

/* Bounds only grow as spans are tracked; the caller rebuilds them from its
 * live spans (tc_wt_bounds_clear + tc_wt_bounds_span per slot) when
 * bounds_stale says something was untracked, so the harvest stops scanning
 * memory nothing reads any more. */
static void tc_wt_bounds_clear(void)
{
    for (uint32_t k = 0; k < TC_NREG; k++) { s_tcw.lo[k] = 0xFFFFFFFFu; s_tcw.hi[k] = 0; }
    s_tcw.bounds_stale = 0;
}
static void tc_wt_bounds_span(uint32_t ea, uint32_t len)
{
    if (!len) return;
    uint32_t p0, p1;
    tc_wt_pages(ea, len, &p0, &p1);
    tc_wt_bounds_add(p0, p1);
}

/* Render thread: a slot is about to read [ea, ea+len). MUST run before the
 * bytes are read: a page nobody tracked yet is reset here, so a write that
 * lands after this point is reported. A page already tracked was reset by the
 * last harvest (or is hot and permanently reported), so a write since then
 * shows up in the next harvest either way. */
static void tc_wt_track(uint32_t ea, uint32_t len)
{
    if (!len || !s_tcw.os_ww) return;
    uint32_t p0, p1;
    tc_wt_pages(ea, len, &p0, &p1);
    uint32_t run0 = 0, runx = 0;
    for (uint32_t p = p0; ; p++) {
        if (s_tcw.ref[p]++ == 0) {
            if (runx == p && runx) runx = p + 1;
            else { tc_wt_reset_run(run0, runx); run0 = p; runx = p + 1; }
        }
        if (p == p1) break;
    }
    tc_wt_reset_run(run0, runx);
    tc_wt_bounds_add(p0, p1);
}

/* Render thread: the slot that read [ea, ea+len) no longer holds it. */
static void tc_wt_untrack(uint32_t ea, uint32_t len)
{
    if (!len || !s_tcw.os_ww) return;
    uint32_t p0, p1;
    tc_wt_pages(ea, len, &p0, &p1);
    for (uint32_t p = p0; ; p++) {
        if (s_tcw.ref[p] && --s_tcw.ref[p] == 0) s_tcw.bounds_stale = 1;
        if (p == p1) break;
    }
}

/* TEX_WW_RSX: [ea, ea+len) was just written by the RSX's own copies (NV3089 /
 * NV309E / NV308A, cellGcmSys.c, through g_gcm_rsx_write_note) on the walker
 * thread, between two harvests: the next harvest (round + 1) is the first to
 * see it. The walker only (gcm_2d_method under the FIFO lock, the thread the
 * harvests run on): the round is read unlocked; nothing but the stamp is
 * touched. */
static void tc_wt_rsx_write(uint32_t ea, uint32_t len)
{
    if (!s_tcw.rsx_round || !len) return;
    uint32_t p0, p1;
    tc_wt_pages(ea, len, &p0, &p1);
    const uint32_t r = s_tcw.round + 1u;
    for (uint32_t p = p0; ; p++) {
        s_tcw.rsx_round[p] = r;
        if (p == p1) break;
    }
}

/* One harvest over [p0, p1x). */
static void tc_wt_harvest_span(uint32_t p0, uint32_t p1x, uint32_t r)
{
    uint8_t* a   = s_tcw.base + ((uint64_t)p0  << TC_PAGE_SHIFT);
    uint8_t* end = s_tcw.base + ((uint64_t)p1x << TC_PAGE_SHIFT);
    const uint8_t rb = (uint8_t)r, rprev = (uint8_t)(r - 1u);
    const int rearm_tracked = (r & 63u) == 0;    /* left-dirty pages are reset once in a while */
    const int rearm_other   = (r & 255u) == 0;
    while (a < end) {
        ULONG_PTR n = s_tcw.cap; DWORD gran = 0;
        if (GetWriteWatch(0, a, (SIZE_T)(end - a), s_tcw.hits, &n, &gran) != 0) {
            fprintf(stderr, "[TEXCACHE] GetWriteWatch failed (%lu): every texture is stale "
                            "this round%c", GetLastError(), 10);
            /* Fail safe: treat every tracked page as written. */
            s_tcw.last_dirty = r;
            for (uint32_t p = p0; p < p1x; p++) if (s_tcw.ref[p]) s_tcw.gen[p] = r;
            return;
        }
        uint32_t run0 = 0, runx = 0;
        for (ULONG_PTR i = 0; i < n; i++) {
            const uint32_t p = (uint32_t)(((uint8_t*)s_tcw.hits[i] - s_tcw.base) >> TC_PAGE_SHIFT);
            const uint32_t st   = s_tcw.streak[p] & 0x7Fu;
            const uint32_t once = s_tcw.streak[p] & 0x80u;
            const uint32_t nst  = (st && s_tcw.seen[p] == rprev) ? (st < 127u ? st + 1u : 127u) : 1u;
            s_tcw.seen[p] = rb;
            int reset, rsxk = 0;
            if (s_tcw.ref[p]) {
                s_tcw.gen[p] = r; s_tcw.last_dirty = r; s_tcw.dirty_tracked++;
                s_tcw.streak[p] = (uint8_t)(nst | once);
                reset = nst < TC_HOT_STREAK || rearm_tracked;
                /* TEX_WW_RSX: written by the RSX's own copies within the last
                 * TC_RSX_ROUNDS rounds: left dirty, so the next copy does not
                 * fault on it. Being dirty it is reported by every harvest, so a
                 * write by anyone else is seen as surely as after a reset; once
                 * the copies stop, the rules above apply again. */
                if (s_tcw.rsx_round && s_tcw.rsx_round[p] && r - s_tcw.rsx_round[p] < TC_RSX_ROUNDS) {
                    if (reset) { s_tcw.rsx_kept++; rsxk = 1; }
                    reset = 0;
                }
            } else {
                s_tcw.dirty_other++;
                s_tcw.streak[p] = (uint8_t)(nst | 0x80u);
                reset = !once || rearm_other;
            }
            if (!reset) { if (!rsxk) s_tcw.hot_kept++; continue; }   /* the two counts apart */
            if (runx == p && runx) runx = p + 1;
            else { tc_wt_reset_run(run0, runx); run0 = p; runx = p + 1; }
        }
        tc_wt_reset_run(run0, runx);
        if (n < s_tcw.cap) break;
        a = (uint8_t*)s_tcw.hits[n - 1] + ((size_t)1 << TC_PAGE_SHIFT);
    }
}

/* Render thread, once per round, before any slot of that round is validated
 * or read. Returns the new round. */
static uint32_t tc_wt_round_begin(void)
{
    const uint32_t r = ++s_tcw.round;
    if (!s_tcw.os_ww) return r;
    const double t0 = tc_now();
    for (uint32_t k = 0; k < TC_NREG; k++)
        if (s_tcw.lo[k] < s_tcw.hi[k]) tc_wt_harvest_span(s_tcw.lo[k], s_tcw.hi[k], r);
    s_tcw.harvest_s += tc_now() - t0;
    s_tcw.harvests++;
    /* TC_HARVEST_LOG=1 (diagnostic): every 256 rounds, what the harvest scans
     * (regions, MB) against the tracked pages themselves (runs merged over
     * gaps up to 256 KB / 1 MB / 4 MB: calls and MB). */
    { static int lg = -1;
      if (lg < 0) { const char* e = getenv("TC_HARVEST_LOG"); lg = (e && *e == '1') ? 1 : 0; }
      if (lg && (r & 255u) == 0) {
          uint32_t nreg = 0; uint64_t span = 0, trk = 0;
          static const uint32_t gaps[3] = { 64u, 256u, 1024u };     /* pages */
          uint32_t runs[3] = {0, 0, 0}; uint64_t cov[3] = {0, 0, 0};
          for (uint32_t k = 0; k < TC_NREG; k++) {
              if (s_tcw.lo[k] >= s_tcw.hi[k]) continue;
              nreg++; span += s_tcw.hi[k] - s_tcw.lo[k];
              for (int gi = 0; gi < 3; gi++) {
                  uint32_t run0 = 0, last = 0; int open = 0;
                  for (uint32_t p = s_tcw.lo[k]; p < s_tcw.hi[k]; p++) {
                      if (!s_tcw.ref[p]) continue;
                      if (gi == 0) trk++;
                      if (open && p - last <= gaps[gi]) { last = p; continue; }
                      if (open) { runs[gi]++; cov[gi] += last + 1u - run0; }
                      run0 = last = p; open = 1;
                  }
                  if (open) { runs[gi]++; cov[gi] += last + 1u - run0; }
              }
          }
          fprintf(stderr, "[TCHARVEST] round %u: %u regions, %.1f MB scanned per harvest (%.3f ms avg) | tracked"
                          " %.1f MB | runs over gaps <=256K %u (%.1f MB), <=1M %u (%.1f MB), <=4M %u (%.1f MB)%c",
                  r, nreg, (double)span / 256.0, s_tcw.harvests ? s_tcw.harvest_s * 1e3 / s_tcw.harvests : 0.0,
                  (double)trk / 256.0, runs[0], (double)cov[0] / 256.0, runs[1], (double)cov[1] / 256.0,
                  runs[2], (double)cov[2] / 256.0, 10);
      } }
    return r;
}

/* Has any page of [ea, ea+len) been written after round `since` began? */
static inline int tc_wt_dirty_since(uint32_t ea, uint32_t len, uint32_t since)
{
    if (s_tcw.last_dirty <= since) return 0;     /* nothing written since: O(1) */
    uint32_t p0, p1;
    tc_wt_pages(ea, len, &p0, &p1);
    for (uint32_t p = p0; ; p++) {
        if (s_tcw.gen[p] > since) return 1;
        if (p == p1) break;
    }
    return 0;
}

/* TX1 TEX_FENCE (see "Which round a batch is judged by" above). The fence's
 * harvest is an ordinary round; the batch that holds only records before the
 * fence is judged by it while no other harvest has run since. */
static inline uint32_t tc_wt_fence_harvest(void) { return tc_wt_round_begin(); }
static inline int tc_wt_fence_current(uint32_t fz_round)
{
    return fz_round != 0 && fz_round == s_tcw.round;
}
/* Does [ea, ea+len) cover a page the hot rule leaves dirty (dirty
 * TC_HOT_STREAK harvests running; one re-armed this round counts too)? */
static inline int tc_wt_span_hot(uint32_t ea, uint32_t len)
{
    uint32_t p0, p1;
    if (!s_tcw.os_ww || !len) return 0;
    tc_wt_pages(ea, len, &p0, &p1);
    for (uint32_t p = p0; ; p++) {
        if ((s_tcw.streak[p] & 0x7Fu) >= TC_HOT_STREAK) return 1;
        if (p == p1) break;
    }
    return 0;
}
/* Has anything written a page of [ea, ea+len) since the last reset of its
 * write watch (no reset here)? Failure counts as written. */
static int tc_wt_written_now(uint32_t ea, uint32_t len)
{
    uint32_t p0, p1;
    if (!s_tcw.os_ww || !len) return 1;
    tc_wt_pages(ea, len, &p0, &p1);
    ULONG_PTR n = 1; DWORD gran = 0; PVOID one[1];
    if (GetWriteWatch(0, s_tcw.base + ((uint64_t)p0 << TC_PAGE_SHIFT),
                      (SIZE_T)(p1 - p0 + 1u) << TC_PAGE_SHIFT, one, &n, &gran) != 0) return 1;
    return n != 0;
}
/* Reset the write watch of [ea, ea+len): a write from now on is reported (by
 * tc_wt_written_now, the next harvest). A page the hot rule left dirty then
 * costs its writer one soft fault. */
static void tc_wt_reset_span(uint32_t ea, uint32_t len)
{
    uint32_t p0, p1;
    if (!s_tcw.os_ww || !len) return;
    tc_wt_pages(ea, len, &p0, &p1);
    tc_wt_reset_run(p0, p1 + 1u);
}
/* Does [ea, ea+len) cover a page the TEX_WW_RSX rule keeps dirty (an RSX copy
 * wrote it within the last TC_RSX_ROUNDS rounds)? */
static inline int tc_wt_span_rsx(uint32_t ea, uint32_t len)
{
    uint32_t p0, p1;
    if (!s_tcw.rsx_round || !len) return 0;
    tc_wt_pages(ea, len, &p0, &p1);
    for (uint32_t p = p0; ; p++) {
        if (s_tcw.rsx_round[p] && s_tcw.round - s_tcw.rsx_round[p] < TC_RSX_ROUNDS) return 1;
        if (p == p1) break;
    }
    return 0;
}

/* ---------------------------------------------------------------------------
 * TX1 TEX_FENCE: a fence's state (the backend: tex_fence_hook opens it,
 * tc_round_ensure judges the fenced batch, tex_fence_capture marks the slots
 * its records sample, tc_alloc_slot keeps them, vp_upload_tex_slot reads them).
 * A fence holds its batch only if every record of the batch precedes it and no
 * harvest ran since (tc_fz_judge); otherwise it lapses -- its serial moves on,
 * so its marks (copies, watches, hashes) count no more -- and the batch begins
 * a round as before. A marked slot that carries a copy, a watch or a hash is
 * not given to another texture during its batch's prepass (tc_fz_protected),
 * and the replay uses them only for the batch the fence judged
 * (tc_fz_active). Kept here so tests/test_tex_cache_rsx.c drives the same code.
 * -----------------------------------------------------------------------*/
#define TC_FZ_SLOTS 4096u
enum { TC_FZ_NONE = 0, TC_FZ_WATCH = 1, TC_FZ_HASH = 2 };
typedef struct {
    uint32_t batch;               /* the batch the fenced records replay as (0 = none) */
    uint32_t round;               /* its harvest's round */
    uint32_t draws;               /* the records before it */
    uint32_t used;                /* the batch tc_fz_judge said the fence holds */
    uint32_t id;                  /* the fence's serial, which marks carry */
    uint32_t chk[TC_FZ_SLOTS];    /* per slot: the serial of the fence that marked it */
    uint32_t capo[TC_FZ_SLOTS];   /* its copy at the fence: offset + 1 in the copy buffer (0 = none) */
    uint8_t  watch[TC_FZ_SLOTS];  /* TC_FZ_WATCH: ask the write watch; TC_FZ_HASH: compare hash[] */
    uint64_t hash[TC_FZ_SLOTS];   /* TC_FZ_HASH: the hash of its bytes at the fence */
} tc_fence;

/* At a fence with n records pending for batch b: the harvest; a new serial. */
static inline uint32_t tc_fz_open(tc_fence* f, uint32_t b, uint32_t n)
{
    f->round = tc_wt_fence_harvest();
    f->batch = b; f->draws = n; f->used = 0;
    if (!++f->id) ++f->id;
    return f->round;
}
/* Batch b's first validation (draw_count records): 1 = the fence holds it (no
 * round of its own), 0 = no fence, -1 = the fence lapsed (a record after it,
 * or a harvest since): its marks stop counting, harvest as before. */
static inline int tc_fz_judge(tc_fence* f, uint32_t b, uint32_t draw_count)
{
    if (f->batch != b) return 0;
    if (tc_wt_fence_current(f->round) && f->draws == draw_count) { f->used = b; return 1; }
    if (!++f->id) ++f->id;
    return -1;
}
/* Mark slot s for the current fence (copy / watch cleared); 0 if marked already. */
static inline int tc_fz_mark(tc_fence* f, uint32_t s)
{
    if (f->chk[s] == f->id) return 0;
    f->chk[s] = f->id; f->capo[s] = 0; f->watch[s] = TC_FZ_NONE;
    return 1;
}
/* The replay of batch b: does slot s carry the fence's copy / watch / hash? */
static inline int tc_fz_active(const tc_fence* f, uint32_t s, uint32_t b)
{
    return f->used == b && f->chk[s] == f->id;
}
/* Batch b's prepass: is slot s kept for the record that samples it? */
static inline int tc_fz_protected(const tc_fence* f, uint32_t s, uint32_t b)
{
    return f->batch == b && f->chk[s] == f->id && (f->capo[s] || f->watch[s]);
}
/* Slot s now holds another texture: what the fence kept for the old one goes. */
static inline void tc_fz_forget(tc_fence* f, uint32_t s) { f->capo[s] = 0; f->watch[s] = TC_FZ_NONE; }
/* A texture with no slot at the fence (its first bind is in the fenced batch):
 * its key, the serial of the fence that looked at it, its copy (offset + 1; 0
 * = not copied: a render target's, too large, unreadable, over the budget). */
#define TC_FZ_NEW 64u
typedef struct { uint32_t id, off, w, h, fmt, cube, kmips, kpitch, span, capo; } tc_fznew;

/* ---------------------------------------------------------------------------
 * Content hash: every byte, independent multiply-xorshift lanes. Each lane's
 * step is a bijection of its state for a given word, and the lanes (and a
 * partial last word) are folded together with the same step, so two inputs
 * of the same length that differ in exactly one 8-byte word always hash
 * differently; anything else collides with probability ~2^-64.
 *
 * What it is spent on. A page under a texture that is written every frame is
 * reported by every harvest, and the texture is then hashed in full at its
 * next bind (and a new texture once, at its upload). In inFamous 2 those are
 * full-screen 32-bit images the title rewrites in main memory every frame
 * (it NV3089-copies a 1280x720 colour target and its depth buffer to
 * 0x473F3B80 / 0x47777B80 for its SPU jobs, 3.5 MB each). In gameplay their
 * bytes change from frame to frame (PERF: "0 re-hashed same"), so the hash
 * only confirms the upload that follows (linear A8R8G8B8: see the pshufb path
 * in rsx_texture_decode); in the menu an image rewritten with the same bytes
 * is re-hashed and its upload saved. TEX_HASHLOG=<n> (backend) names each
 * re-hashed texture.
 *
 * The original 4-lane form (tc_hash64_v1) is bound by its multiply chains at
 * ~9.8 GB/s whatever cache level the bytes are in -- tc_hash64 was 4.7% of
 * the render thread in gameplay. tc_hash64_v2 runs 32 lanes, lane k taking
 * word k of each 256-byte block: with AVX-512 that is 4 vectors of 8 lanes,
 * ~140 GB/s on bytes another core or this one just wrote (L3) and ~59 GB/s
 * from DRAM on a 9800X3D; the portable form of the SAME function ~28 GB/s.
 * Both forms return the same value for every input, so which one runs is a
 * speed choice only.
 *
 * TEX_FASTHASH=0 brings back the original 4-lane hash, =1 forces the portable
 * 32-lane form; default: AVX-512 when the CPU and the OS support it. The
 * choice is made once, before the first hash: a stored hash is only ever
 * compared with one computed by the same function.
 * -----------------------------------------------------------------------*/
static inline uint64_t tc_mix(uint64_t h, uint64_t w)
{
    h ^= w;
    h *= 0x9FB21C651E98DF25ull;
    return h ^ (h >> 29);
}

/* The original hash: four lanes (TEX_FASTHASH=0). */
static uint64_t tc_hash64_v1(const uint8_t* p, size_t n)
{
    uint64_t a = 0x9E3779B97F4A7C15ull ^ (uint64_t)n, b = 0xC2B2AE3D27D4EB4Full;
    uint64_t c = 0x165667B19E3779F9ull, d = 0x27D4EB2F165667C5ull;
    size_t i = 0;
    for (; i + 32 <= n; i += 32) {
        uint64_t w0, w1, w2, w3;
        memcpy(&w0, p + i, 8);      memcpy(&w1, p + i + 8, 8);
        memcpy(&w2, p + i + 16, 8); memcpy(&w3, p + i + 24, 8);
        a = tc_mix(a, w0); b = tc_mix(b, w1); c = tc_mix(c, w2); d = tc_mix(d, w3);
    }
    for (; i + 8 <= n; i += 8) { uint64_t w; memcpy(&w, p + i, 8); a = tc_mix(a, w); }
    if (i < n) { uint64_t w = 0; memcpy(&w, p + i, n - i); b = tc_mix(b, w ^ 0x80u); }
    uint64_t h = tc_mix(a, b + 0x632BE59BD9B4E019ull);
    h = tc_mix(h, c + 0x85EBCA77C2B2AE63ull);
    h = tc_mix(h, d + 0x27D4EB2F165667C5ull);
    return tc_mix(h, (uint64_t)n);
}

/* tc_hash64_v2: 32 lanes. The block loop is the only part with a vector
 * form; the lane seeds, the words after the last whole block, the fold and
 * the length are shared code, so both forms agree by construction. */
#define TC_HLANES 32u
static inline void tc_h2_seed(uint64_t* s, size_t n)
{
    for (uint32_t k = 0; k < TC_HLANES; k++)
        s[k] = (0x9E3779B97F4A7C15ull * (uint64_t)(k + 1u)) ^ (uint64_t)n;
}
static inline uint64_t tc_h2_finish(uint64_t* s, const uint8_t* p, size_t i, size_t n)
{
    for (uint32_t k = 0; i + 8 <= n; i += 8, k++) {      /* < 32 words remain */
        uint64_t w; memcpy(&w, p + i, 8); s[k] = tc_mix(s[k], w);
    }
    uint64_t h = 0x27D4EB2F165667C5ull;
    for (uint32_t k = 0; k < TC_HLANES; k++)
        h = tc_mix(h, s[k] + 0x632BE59BD9B4E019ull * (uint64_t)(k + 1u));
    if (i < n) { uint64_t w = 0; memcpy(&w, p + i, n - i); h = tc_mix(h, w ^ 0x80u); }
    return tc_mix(h, (uint64_t)n);
}
static uint64_t tc_hash64_v2(const uint8_t* p, size_t n)
{
    uint64_t s[TC_HLANES];
    tc_h2_seed(s, n);
    size_t i = 0;
    for (; i + 8u * TC_HLANES <= n; i += 8u * TC_HLANES)
        for (uint32_t k = 0; k < TC_HLANES; k++) {
            uint64_t w; memcpy(&w, p + i + 8u * k, 8); s[k] = tc_mix(s[k], w);
        }
    return tc_h2_finish(s, p, i, n);
}

/* x64 with MSVC-style intrinsics (cl, clang-cl): __cpuid/__cpuidex/_xgetbv. */
#if (defined(_M_X64) || defined(__x86_64__)) && defined(_MSC_VER)
#include <immintrin.h>
#include <intrin.h>
#if defined(__clang__) || defined(__GNUC__)
#define TC_TARGET_AVX512 __attribute__((target("avx512f,avx512dq")))
#define TC_TARGET_XSAVE  __attribute__((target("xsave")))
#else
#define TC_TARGET_AVX512
#define TC_TARGET_XSAVE
#endif
TC_TARGET_AVX512 static inline __m512i tc_mix8(__m512i h, __m512i w, __m512i k)
{
    h = _mm512_xor_si512(h, w);
    h = _mm512_mullo_epi64(h, k);
    return _mm512_xor_si512(h, _mm512_srli_epi64(h, 29));
}
/* tc_hash64_v2 with the block loop 8 lanes per instruction. */
TC_TARGET_AVX512 static uint64_t tc_hash64_v2_avx512(const uint8_t* p, size_t n)
{
    uint64_t s[TC_HLANES];
    tc_h2_seed(s, n);
    size_t i = 0;
    if (n >= 8u * TC_HLANES) {
        const __m512i k = _mm512_set1_epi64((long long)0x9FB21C651E98DF25ull);
        __m512i a = _mm512_loadu_si512(s),      b = _mm512_loadu_si512(s + 8);
        __m512i c = _mm512_loadu_si512(s + 16), d = _mm512_loadu_si512(s + 24);
        for (; i + 8u * TC_HLANES <= n; i += 8u * TC_HLANES) {
            a = tc_mix8(a, _mm512_loadu_si512(p + i),       k);
            b = tc_mix8(b, _mm512_loadu_si512(p + i + 64),  k);
            c = tc_mix8(c, _mm512_loadu_si512(p + i + 128), k);
            d = tc_mix8(d, _mm512_loadu_si512(p + i + 192), k);
        }
        _mm512_storeu_si512(s, a);      _mm512_storeu_si512(s + 8, b);
        _mm512_storeu_si512(s + 16, c); _mm512_storeu_si512(s + 24, d);
    }
    return tc_h2_finish(s, p, i, n);
}
TC_TARGET_XSAVE static int tc_os_avx512(void)
{
    /* XCR0: SSE, AVX, opmask, ZMM0-15 upper halves, ZMM16-31 all saved */
    return (_xgetbv(0) & 0xE6u) == 0xE6u;
}
static int tc_cpu_avx512(void)
{
    int r[4];
    __cpuid(r, 0);
    if (r[0] < 7) return 0;
    __cpuid(r, 1);
    if (!(r[2] & (1 << 27))) return 0;                  /* OSXSAVE */
    __cpuidex(r, 7, 0);
    if (!(r[1] & (1 << 16)) || !(r[1] & (1 << 17))) return 0;   /* AVX512F, AVX512DQ */
    return tc_os_avx512();
}
#define TC_HAVE_AVX512_PATH 1
#endif

typedef uint64_t (*tc_hash_fn)(const uint8_t*, size_t);
static tc_hash_fn s_tc_hashfn;

/* Pick the hash once (render thread, before the first hash). */
static tc_hash_fn tc_hash_select(void)
{
    if (s_tc_hashfn) return s_tc_hashfn;
    const char* e = getenv("TEX_FASTHASH");
    tc_hash_fn f = tc_hash64_v2;
    const char* what = "32-lane, portable";
    if (e && *e == '0') { f = tc_hash64_v1; what = "original 4-lane (TEX_FASTHASH=0)"; }
#ifdef TC_HAVE_AVX512_PATH
    else if (!(e && *e == '1') && tc_cpu_avx512()) { f = tc_hash64_v2_avx512; what = "32-lane, AVX-512"; }
#endif
    else if (e && *e == '1') what = "32-lane, portable (TEX_FASTHASH=1)";
    fprintf(stderr, "[TEXCACHE] content hash: %s%c", what, 10);
    s_tc_hashfn = f;
    return f;
}

static inline uint64_t tc_hash64(const uint8_t* p, size_t n)
{
    const tc_hash_fn f = s_tc_hashfn ? s_tc_hashfn : tc_hash_select();
    return f(p, n);
}

/* ---------------------------------------------------------------------------
 * Key -> slot: chained hash over the slot array. The slot type embeds the key
 * fields and a `hnext` link (slot index + 1, 0 = end of chain).
 * -----------------------------------------------------------------------*/
#define TC_MAP_BUCKETS 4096u          /* power of two, 4x the slot count */

static inline uint32_t tc_key_hash(uint32_t off, uint32_t w, uint32_t h, uint32_t fmt,
                                   int cube, uint32_t mips)
{
    uint64_t k = 0x9E3779B97F4A7C15ull;
    k ^= off;                                          k *= 0xBF58476D1CE4E5B9ull;
    k ^= ((uint64_t)w << 32) | h;                      k *= 0x94D049BB133111EBull;
    k ^= ((uint64_t)fmt << 32) | ((uint64_t)mips << 1) | (uint64_t)(cube & 1);
    k *= 0xBF58476D1CE4E5B9ull;
    k ^= k >> 31;
    return (uint32_t)k & (TC_MAP_BUCKETS - 1u);
}

#endif /* PS3RECOMP_RSX_TEX_CACHE_H */
