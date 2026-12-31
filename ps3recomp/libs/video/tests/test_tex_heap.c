/*
 * ps3recomp - ST1 TEX_PLACED's range allocator (rsx_tex_heap.h), no GPU.
 *
 * A 32 MB heap gets random takes (4 KB .. 3 MB in 4 KB steps, aligned 4 KB or 64 KB like the small and default
 * placement alignments) and gives (random live blocks), 200,000 operations over 16 seeds, against a model of the
 * live blocks. A third of the gives are deferred (TphDefer: the backend's failure path, a resource buried until the
 * next GPU wait) and the list is drained every 40 operations: a deferred block must stay taken -- no take may
 * overlap it -- until the drain gives it back. After every operation: every live or deferred block lies in the heap
 * at its alignment and overlaps no other; the free ranges are sorted, non-empty, never adjacent (coalesced) and
 * overlap no live or deferred block; free + live + deferred bytes = the heap and `used` = the live + deferred
 * bytes. A take that fails must have had no aligned gap of that size (checked against the free ranges). Then
 * everything is given back: one free range [0, 32 MB), used 0. Plus fixed cases: an exact fit, a head-and-tail
 * split, merging with the previous, the next and both neighbours; deferral across two heaps; a cleared (released)
 * heap takes nothing until it is initialised again.
 *
 * Build (clang-cl): clang-cl /nologo /O2 /W3 test_tex_heap.c /Fe:test_tex_heap.exe   (include path: libs/video)
 */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "../rsx_tex_heap.h"

#define HEAP (32ull << 20)
static int fails;
#define CHECK(c, ...) do { if (!(c)) { if (fails++ < 20) { printf("FAIL %s:%d: ", __FILE__, __LINE__); printf(__VA_ARGS__); printf("\n"); } } } while (0)

typedef struct { unsigned long long off, len; } Blk;
static Blk live[4096], pend[4096];
static int nlive, npend;

static unsigned long long rng = 88172645463325252ull;
static unsigned long long rnd(void) { rng ^= rng << 13; rng ^= rng >> 7; rng ^= rng << 17; return rng; }

static void check(const TphHeap* H, const char* where)
{
    unsigned long long freeb = 0, liveb = 0;
    for (int i = 0; i < H->nfr; i++) {
        CHECK(H->fr[i].len > 0, "%s: empty free range %d", where, i);
        CHECK(H->fr[i].off + H->fr[i].len <= HEAP, "%s: free range %d past the heap", where, i);
        if (i) CHECK(H->fr[i - 1].off + H->fr[i - 1].len < H->fr[i].off, "%s: free ranges %d/%d adjacent or overlapping", where, i - 1, i);
        freeb += H->fr[i].len;
    }
    for (int s = 0; s < 2; s++) {
        const Blk* B = s ? pend : live;
        const int nb = s ? npend : nlive;
        for (int k = 0; k < nb; k++) {
            liveb += B[k].len;
            for (int i = 0; i < H->nfr; i++)
                CHECK(B[k].off + B[k].len <= H->fr[i].off || H->fr[i].off + H->fr[i].len <= B[k].off,
                      "%s: %s block %d overlaps free range %d", where, s ? "deferred" : "live", k, i);
        }
    }
    CHECK(freeb + liveb == HEAP, "%s: free %llu + live/deferred %llu != heap", where, freeb, liveb);
    CHECK(H->used == liveb, "%s: used %llu != live + deferred %llu", where, H->used, liveb);
}
static int gap_exists(const TphHeap* H, unsigned long long size, unsigned long long align)
{
    for (int i = 0; i < H->nfr; i++) {
        const unsigned long long a = (H->fr[i].off + align - 1) & ~(align - 1);
        if (a + size <= H->fr[i].off + H->fr[i].len) return 1;
    }
    return 0;
}
static int overlaps_any(unsigned long long off, unsigned long long size)
{
    for (int k = 0; k < nlive; k++) if (!(off + size <= live[k].off || live[k].off + live[k].len <= off)) return 1;
    for (int k = 0; k < npend; k++) if (!(off + size <= pend[k].off || pend[k].off + pend[k].len <= off)) return 1;
    return 0;
}

int main(void)
{
    TphHeap H;
    unsigned long long o1, o2, o3;
    /* fixed cases */
    CHECK(tph_heap_init(&H, NULL, HEAP), "init");
    CHECK(tph_take(&H, HEAP, 4096, &o1) && o1 == 0 && H.nfr == 0, "exact fit of the whole heap");
    CHECK(!tph_take(&H, 4096, 4096, &o2), "a full heap takes nothing");
    CHECK(tph_give(&H, 0, HEAP) && H.nfr == 1 && H.fr[0].len == HEAP && H.used == 0, "whole heap back");
    CHECK(tph_take(&H, 4096, 4096, &o1) && o1 == 0, "first 4 KB");
    CHECK(tph_take(&H, 65536, 65536, &o2) && o2 == 65536 && H.nfr == 2, "64 KB aligned: a head range stays (%d)", H.nfr);
    CHECK(H.fr[0].off == 4096 && H.fr[0].len == 61440 && H.fr[1].off == 131072, "head [4K,64K) and tail from 128K");
    CHECK(tph_take(&H, 8192, 4096, &o3) && o3 == 4096, "the head is used first fit");
    CHECK(tph_give(&H, o3, 8192) && H.nfr == 2, "give into the head: merges with the head's rest");
    CHECK(tph_give(&H, o1, 4096) && H.nfr == 2 && H.fr[0].off == 0 && H.fr[0].len == 65536, "merge with the next");
    CHECK(tph_give(&H, o2, 65536) && H.nfr == 1 && H.fr[0].off == 0 && H.fr[0].len == HEAP && H.used == 0, "merge both sides");
    nlive = npend = 0; check(&H, "fixed");
    free(H.fr);

    /* deferral across two heaps; a cleared heap */
    {
        TphHeap HH[2];
        TphDefer D;
        memset(&D, 0, sizeof D);
        unsigned long long a, b, c;
        int lost = 0;
        CHECK(tph_heap_init(&HH[0], NULL, HEAP) && tph_heap_init(&HH[1], NULL, HEAP), "init two heaps");
        CHECK(tph_take(&HH[0], 1ull << 20, 4096, &a) && a == 0, "a: [0, 1 MB) of heap 0");
        CHECK(tph_take(&HH[1], 2ull << 20, 65536, &b) && b == 0, "b: [0, 2 MB) of heap 1");
        CHECK(tph_defer_put(&D, 0, a, 1ull << 20) && tph_defer_put(&D, 1, b, 2ull << 20) && D.n == 2, "defer a and b");
        CHECK(HH[0].used == (1ull << 20) && HH[1].used == (2ull << 20), "deferred blocks still count as taken");
        CHECK(tph_take(&HH[0], 4096, 4096, &c) && c == (1ull << 20), "a take after the deferral does not reuse a (%llu)", c);
        CHECK(tph_defer_drain(&D, HH, &lost) == 2 && !lost && D.n == 0, "the drain gives both back");
        CHECK(HH[1].used == 0 && HH[1].nfr == 1 && HH[1].fr[0].len == HEAP, "heap 1 whole again");
        CHECK(tph_give(&HH[0], c, 4096) && HH[0].used == 0 && HH[0].nfr == 1, "heap 0 whole again");
        CHECK(tph_take(&HH[0], 4096, 4096, &c) && c == 0, "a's space is taken first fit after the drain");
        tph_heap_clear(&HH[0]);
        CHECK(HH[0].heap == NULL && HH[0].size == 0 && !tph_take(&HH[0], 4096, 4096, &c), "a cleared heap takes nothing");
        CHECK(tph_heap_init(&HH[0], NULL, HEAP) && tph_take(&HH[0], 4096, 4096, &c) && c == 0, "initialised again after a clear");
        free(HH[0].fr); free(HH[1].fr); free(D.p);
    }

    /* random */
    long ops = 0, takes = 0, gives = 0, defers = 0, drains = 0, nofit = 0;
    for (int seed = 1; seed <= 16; seed++) {
        rng = 0x9E3779B97F4A7C15ull * (unsigned long long)seed;
        TphDefer D;
        memset(&D, 0, sizeof D);
        CHECK(tph_heap_init(&H, NULL, HEAP), "init %d", seed);
        nlive = npend = 0;
        for (int n = 0; n < 12500; n++, ops++) {
            const int take = nlive == 0 || (nlive < 4096 && (rnd() % 100) < 55);
            if (take) {
                const unsigned long long size = 4096ull * (1 + rnd() % (rnd() % 8 ? 64 : 768));
                const unsigned long long align = (rnd() % 3) ? 4096 : 65536;
                unsigned long long off;
                if (tph_take(&H, size, align, &off)) {
                    CHECK(off % align == 0 && off + size <= HEAP, "take: misaligned or past the heap");
                    CHECK(!overlaps_any(off, size), "take: overlaps a live or deferred block");
                    live[nlive].off = off; live[nlive].len = size; nlive++;
                    takes++;
                } else {
                    nofit++;
                    CHECK(!gap_exists(&H, size, align), "take refused although a gap fits (size %llu align %llu)", size, align);
                }
            } else {
                const int k = (int)(rnd() % (unsigned long long)nlive);
                if (npend < 4096 && rnd() % 3 == 0) {
                    CHECK(tph_defer_put(&D, 0, live[k].off, live[k].len), "defer");
                    pend[npend++] = live[k];
                    defers++;
                } else {
                    CHECK(tph_give(&H, live[k].off, live[k].len), "give");
                    gives++;
                }
                live[k] = live[--nlive];
            }
            if (n % 40 == 39 || npend == 4096) {
                int lost = 0;
                const int back = tph_defer_drain(&D, &H, &lost);
                CHECK(back == npend && !lost && D.n == 0, "drain: %d of %d back, %d lost", back, npend, lost);
                npend = 0; drains++;
            }
            if ((n & 15) == 0) check(&H, "random");
        }
        { int lost = 0; CHECK(tph_defer_drain(&D, &H, &lost) == npend && !lost, "final drain"); npend = 0; }
        while (nlive) { CHECK(tph_give(&H, live[nlive - 1].off, live[nlive - 1].len), "drain"); nlive--; }
        CHECK(H.nfr == 1 && H.fr[0].off == 0 && H.fr[0].len == HEAP && H.used == 0, "seed %d: all back, one range", seed);
        free(H.fr); free(D.p);
    }
    printf("test_tex_heap: %ld random operations (%ld takes, %ld gives, %ld deferred in %ld drains, %ld refused with no"
           " aligned gap), 16 seeds: %s (%d failure(s))\n", ops, takes, gives, defers, drains, nofit,
           fails ? "FAIL" : "PASS", fails);
    return fails ? 1 : 0;
}
