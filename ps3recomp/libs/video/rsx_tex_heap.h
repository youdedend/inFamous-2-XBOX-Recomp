/*
 * rsx_tex_heap.h -- ST1 TEX_PLACED's range allocator (rsx_d3d12_backend.c tph_*): placement of textures in a
 * fixed-size heap. A heap keeps its free ranges sorted by offset; a block is taken first fit at the resource's
 * alignment (the space before an aligned start stays a free range), and a block given back merges with the free
 * ranges it touches, so a fully freed heap is one range again. Pure C, no D3D: the backend keeps one per 32 MB
 * D3D12 heap (heap is its ID3D12Heap*); a released heap's slot is cleared (tph_heap_clear) and takes nothing.
 * TphDefer: blocks given back only later (the backend's failure path: the resource made on them waits in its
 * graveyard for the next GPU wait) -- a listed block still counts as taken until tph_defer_drain.
 * Test: libs/video/tests/test_tex_heap.c.
 */
#ifndef RSX_TEX_HEAP_H
#define RSX_TEX_HEAP_H

#include <stdlib.h>
#include <string.h>

typedef struct { unsigned long long off, len; } TphRange;
typedef struct {
    void* heap;                          /* the backend's heap object */
    TphRange* fr; int nfr, cap;          /* free ranges, sorted by offset, none adjacent */
    unsigned long long used, size;       /* bytes taken; the heap's size */
} TphHeap;

/* An empty heap of `size` bytes: one free range. 1 = ok. */
static int tph_heap_init(TphHeap* H, void* heap, unsigned long long size)
{
    memset(H, 0, sizeof *H);
    H->fr = (TphRange*)malloc(16 * sizeof *H->fr);
    if (!H->fr) return 0;
    H->heap = heap; H->cap = 16; H->nfr = 1; H->size = size;
    H->fr[0].off = 0; H->fr[0].len = size;
    return 1;
}
static int tph_grow(TphHeap* H)
{
    if (H->nfr < H->cap) return 1;
    TphRange* n = (TphRange*)realloc(H->fr, (size_t)H->cap * 2 * sizeof *n);
    if (!n) return 0;
    H->fr = n; H->cap *= 2;
    return 1;
}
/* First fit of `size` bytes at an `align`-aligned offset (align a power of two). 1 and *off when it fits. */
static int tph_take(TphHeap* H, unsigned long long size, unsigned long long align, unsigned long long* off)
{
    for (int i = 0; i < H->nfr; i++) {
        const unsigned long long ro = H->fr[i].off, re = ro + H->fr[i].len;
        const unsigned long long a = (ro + align - 1u) & ~(align - 1u);
        if (a + size > re || a + size < a) continue;
        const unsigned long long head = a - ro, tail = re - (a + size);
        if (head && tail) {                                /* split: the tail becomes range i + 1 */
            if (!tph_grow(H)) return 0;
            memmove(&H->fr[i + 2], &H->fr[i + 1], (size_t)(H->nfr - i - 1) * sizeof *H->fr);
            H->nfr++;
            H->fr[i].len = head;
            H->fr[i + 1].off = a + size; H->fr[i + 1].len = tail;
        } else if (head) H->fr[i].len = head;
        else if (tail) { H->fr[i].off = a + size; H->fr[i].len = tail; }
        else { memmove(&H->fr[i], &H->fr[i + 1], (size_t)(H->nfr - i - 1) * sizeof *H->fr); H->nfr--; }
        H->used += size;
        *off = a;
        return 1;
    }
    return 0;
}
/* Give [off, off + len) back, merged with its neighbours. 1 = ok; 0 = no memory for a new range (the block
 * is lost to the heap, nothing else). */
static int tph_give(TphHeap* H, unsigned long long off, unsigned long long len)
{
    int i = 0;
    while (i < H->nfr && H->fr[i].off < off) i++;
    const int prev = i > 0 && H->fr[i - 1].off + H->fr[i - 1].len == off;
    const int next = i < H->nfr && off + len == H->fr[i].off;
    if (prev && next) {
        H->fr[i - 1].len += len + H->fr[i].len;
        memmove(&H->fr[i], &H->fr[i + 1], (size_t)(H->nfr - i - 1) * sizeof *H->fr);
        H->nfr--;
    } else if (prev) H->fr[i - 1].len += len;
    else if (next) { H->fr[i].off = off; H->fr[i].len += len; }
    else {
        if (!tph_grow(H)) return 0;
        memmove(&H->fr[i + 1], &H->fr[i], (size_t)(H->nfr - i) * sizeof *H->fr);
        H->fr[i].off = off; H->fr[i].len = len;
        H->nfr++;
    }
    H->used -= len;
    return 1;
}

/* A released heap's slot (its D3D12 heap gone): takes nothing until tph_heap_init again. */
static void tph_heap_clear(TphHeap* H)
{
    free(H->fr);
    memset(H, 0, sizeof *H);
}

typedef struct { int hi; unsigned long long off, len; } TphPend;   /* a block of heap hi to give back later */
typedef struct { TphPend* p; int n, cap; } TphDefer;
/* 1 = listed; 0 = no memory for the list (the block stays taken: lost to its heap, nothing else). */
static int tph_defer_put(TphDefer* D, int hi, unsigned long long off, unsigned long long len)
{
    if (D->n == D->cap) {
        const int nc = D->cap ? D->cap * 2 : 32;
        TphPend* q = (TphPend*)realloc(D->p, (size_t)nc * sizeof *q);
        if (!q) return 0;
        D->p = q; D->cap = nc;
    }
    D->p[D->n].hi = hi; D->p[D->n].off = off; D->p[D->n].len = len;
    D->n++;
    return 1;
}
/* Every listed block back to its heap (H: the heaps by index); the list empties. Returns the blocks given back;
 * *lost counts those that found no memory for a free range. */
static int tph_defer_drain(TphDefer* D, TphHeap* H, int* lost)
{
    int n = 0;
    for (int i = 0; i < D->n; i++) {
        if (tph_give(&H[D->p[i].hi], D->p[i].off, D->p[i].len)) n++;
        else if (lost) (*lost)++;
    }
    D->n = 0;
    return n;
}

#endif /* RSX_TEX_HEAP_H */
