/* rsx_rt_oracle.h -- R1's stream oracle (diagnostic; included by rsx_d3d12_backend.c).
 *
 * RT_STREAM_LOG=<file>[,<n>]: the frame command list goes through a hashing pass-through proxy
 * (rsx_rt_oracle_gen.h, generated from the SDK's vtable): every command-list call -- its method and arguments --
 * and the descriptor writes made by the thread recording the list (CreateShaderResourceView, CopyDescriptorsSimple,
 * CreateSampler at the hot sites, rth_desc) are mixed into the batch's hash, which is written at the list's
 * Close: "<load> <seq> <reason> <records> <calls> <hash> <unhashed> <outside>". Pointers (interfaces, CPU / GPU
 * descriptor handles, GPU virtual addresses) are named by the order of their first sighting since the last
 * save-state load, so two runs that issue the same calls from the same state hash alike whatever the
 * allocator's addresses; the first <n> batches (default 48) after each load are logged. The post-load frames
 * are deterministic run to run (CELLMARK identity), so the same scene from the same state compares across
 * builds and modes -- the pre-R1 exe built with this oracle, RENDER_THREAD=0 and RENDER_THREAD=1.
 * "outside": descriptor writes by a thread that was not recording the list at the time (0 expected).
 * Off: the proxy is not installed and each hook is one branch. */
#include <stdint.h>
static struct {
    int on;                    /* -1 unknown, 0 off, 1 on */
    FILE* f;
    unsigned nmax;
    unsigned long long h;      /* the open list's hash */
    unsigned calls, unhashed, outside, seq;
    unsigned long long loads;
    DWORD owner;               /* the thread that made the latest list call */
    const char* why;
    unsigned rec;
    uintptr_t* key;            /* canonical names: open addressing, 1 << 20 entries */
    unsigned* val;
    unsigned n, full;
} s_rth = { -1 };
#define RTH_CAP (1u << 20)
static inline void rth_mixv(unsigned long long v)
{
    unsigned long long h = s_rth.h ^ v;
    h *= 0x9E3779B97F4A7C15ull; h ^= h >> 29; h *= 0xBF58476D1CE4E5B9ull; h ^= h >> 32;
    s_rth.h = h;
}
static void rth_u64(unsigned long long v) { rth_mixv(v); }
static void rth_bytes(const void* p, size_t n)
{
    if (!p) { rth_mixv(0xA5A5ull); return; }
    const unsigned char* b = (const unsigned char*)p;
    unsigned long long acc = 0; size_t i = 0;
    for (; i + 8 <= n; i += 8) { memcpy(&acc, b + i, 8); rth_mixv(acc); }
    acc = 0; if (i < n) { memcpy(&acc, b + i, n - i); rth_mixv(acc ^ ((unsigned long long)(n - i) << 56)); }
}
static void rth_dump_canon(uintptr_t k, unsigned id);
/* names: objects (kind 0), GPU virtual addresses (1), CPU (2) and GPU (3) descriptor handles -- separate spaces */
static void rth_canon_k(uintptr_t k, unsigned kind);
/* An object (ID3D12Resource, pipeline, heap, root signature...) is named by a number kept in its own private
 * data (the load's generation and the order of first sighting since it): an address the allocator gives a new
 * object after an old one was released is a new name, as it should be. */
static const GUID s_rth_guid = { 0x7c1d5a31, 0x2e4b, 0x4f6a, { 0x9b, 0x52, 0x31, 0x52, 0x54, 0x48, 0x4e, 0x31 } };
static unsigned s_rth_oid;
static void rth_canon(const void* p)
{
    if (!p) { rth_mixv(0); return; }
    ID3D12Object* o = (ID3D12Object*)(uintptr_t)p;
    struct { unsigned long long gen; unsigned id, pad; } v; UINT sz = sizeof v;
    if (FAILED(o->lpVtbl->GetPrivateData(o, &s_rth_guid, &sz, &v)) || sz != sizeof v || v.gen != s_rth.loads + 1u) {
        v.gen = s_rth.loads + 1u; v.id = ++s_rth_oid; v.pad = 0;
        o->lpVtbl->SetPrivateData(o, &s_rth_guid, sizeof v, &v);
    }
    rth_mixv(0x200000000ull | v.id);
    rth_dump_canon((uintptr_t)p, v.id);
}
#define rth_va(x)   rth_canon_k((uintptr_t)(x), 1)
#define rth_hcpu(x) rth_canon_k((uintptr_t)(x), 2)
#define rth_hgpu(x) rth_canon_k((uintptr_t)(x), 3)
/* GPU addresses inside the per-batch streams (vp_vb's two halves and its vertex cache, vp_ib, vp_cb, vp_fpcb):
 * named by (buffer, offset) with the halves taken relative to the batch's parity -- which half a batch uses
 * depends on how many batches ran before the load, so two runs' same batches would differ only by it. */
static struct { uintptr_t base; unsigned long long half, size; } s_rthb[4];
static int s_rthb_n, s_rth_par;
static int s_rth_halves = 0;   /* off: the arena view and a half's view share an address at parity 0 -- compare
                                * runs whose first batch after the load had the same parity and frame index */
static void rth_canon_k(uintptr_t k, unsigned kind)
{
    if (kind == 1 && k && s_rth_halves)
        for (int b = 0; b < s_rthb_n; b++)
            if (k >= s_rthb[b].base && k - s_rthb[b].base < s_rthb[b].size) {
                unsigned long long off = k - s_rthb[b].base;
                if (s_rth_par && off < 2 * s_rthb[b].half) off = off < s_rthb[b].half ? off + s_rthb[b].half : off - s_rthb[b].half;
                rth_mixv(0xB00000000ull | (unsigned)b); rth_mixv(off);
                return;
            }
    if (k) k ^= (uintptr_t)kind << 58;
    if (!k) { rth_mixv(0); return; }
    if (s_rth.full) { rth_mixv(0xFFFFFFFFull); return; }
    unsigned i = (unsigned)((k * 0x9E3779B97F4A7C15ull) >> 44) & (RTH_CAP - 1u);
    while (s_rth.key[i] && s_rth.key[i] != k) i = (i + 1u) & (RTH_CAP - 1u);
    if (!s_rth.key[i]) {
        if (s_rth.n >= RTH_CAP / 2u) { s_rth.full = 1; rth_mixv(0xFFFFFFFFull); return; }
        s_rth.key[i] = k; s_rth.val[i] = ++s_rth.n;
    }
    rth_mixv(0x100000000ull | s_rth.val[i]);
    rth_dump_canon(k, s_rth.val[i]);
}
static void rth_barrier(const D3D12_RESOURCE_BARRIER* b)
{
    rth_mixv(((unsigned long long)b->Type << 8) | (unsigned long long)b->Flags);
    if (b->Type == D3D12_RESOURCE_BARRIER_TYPE_TRANSITION) {
        rth_canon(b->Transition.pResource); rth_mixv(b->Transition.Subresource);
        rth_mixv(((unsigned long long)b->Transition.StateBefore << 32) | (unsigned)b->Transition.StateAfter);
    } else if (b->Type == D3D12_RESOURCE_BARRIER_TYPE_ALIASING) {
        rth_canon(b->Aliasing.pResourceBefore); rth_canon(b->Aliasing.pResourceAfter);
    } else rth_canon(b->UAV.pResource);
}
static void rth_copyloc(const D3D12_TEXTURE_COPY_LOCATION* l)
{
    if (!l) { rth_mixv(0); return; }
    rth_canon(l->pResource); rth_mixv((unsigned long long)l->Type);
    if (l->Type == D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX) rth_mixv(l->SubresourceIndex);
    else {
        const D3D12_PLACED_SUBRESOURCE_FOOTPRINT* p = &l->PlacedFootprint;
        rth_mixv(p->Offset); rth_mixv((unsigned long long)p->Footprint.Format);
        rth_mixv(((unsigned long long)p->Footprint.Width << 32) | p->Footprint.Height);
        rth_mixv(((unsigned long long)p->Footprint.Depth << 32) | p->Footprint.RowPitch);
    }
}
/* RT_STREAM_DUMP=<load>:<seq>:<file> (debug): every call of that batch -- its index, the previous call's method,
 * the hash after it -- to find where two streams part. */
static FILE* s_rth_dump; static unsigned long long s_rth_dl; static unsigned s_rth_ds; static int s_rth_pm;
static void rth_dump_canon(uintptr_t k, unsigned id)
{
    if (s_rth_dump && s_rth.loads == s_rth_dl && s_rth.seq == s_rth_ds)
        fprintf(s_rth_dump, "  canon %llX -> %u%c", (unsigned long long)k, id, 10);
}
static void rth_call(int m)
{
    s_rth.owner = GetCurrentThreadId();
    if (s_rth_dump && s_rth.loads == s_rth_dl && s_rth.seq == s_rth_ds)
        fprintf(s_rth_dump, "%u %d %016llX%c", s_rth.calls, s_rth_pm, s_rth.h, 10);
    s_rth_pm = m;
    s_rth.calls++; rth_mixv(0xC0000000ull | (unsigned)m);
}
static void rth_unhashed(int m) { (void)m; s_rth.unhashed++; }
static void rth_reset(void) { s_rth.h = 0x5EEDull; s_rth.calls = 1; s_rth.unhashed = 0; s_rth.outside = 0; }
static void rth_close(void)
{
    if (s_rth.seq < s_rth.nmax)
        fprintf(s_rth.f, "%llu %u %s %u %u %016llX %u %u p%d f%u\n", s_rth.loads, s_rth.seq, s_rth.why ? s_rth.why : "?",
                s_rth.rec, s_rth.calls, s_rth.h, s_rth.unhashed, s_rth.outside, s_rth_par, s_d3d.frame_index);
    if (s_rth_dump && s_rth.loads == s_rth_dl && s_rth.seq == s_rth_ds) {
        fprintf(s_rth_dump, "close %016llX%c", s_rth.h, 10);
        fclose(s_rth_dump); s_rth_dump = NULL;
    }
    s_rth.seq++;
    if ((s_rth.seq & 15u) == 0) fflush(s_rth.f);
}
#include "rsx_rt_oracle_gen.h"
static RthList s_rth_list;
static int rth_on(void)
{
    if (s_rth.on >= 0) return s_rth.on;
    s_rth.on = 0;
    const char* e = getenv("RT_STREAM_LOG");
    if (!e || !*e || (e[0] == '0' && !e[1])) return 0;
    char path[MAX_PATH]; snprintf(path, sizeof path, "%s", e);
    char* c = strrchr(path, ',');
    s_rth.nmax = 48;
    if (c && c > path + 2) { s_rth.nmax = (unsigned)atoi(c + 1); *c = 0; }
    s_rth.key = (uintptr_t*)calloc(RTH_CAP, sizeof(uintptr_t));
    s_rth.val = (unsigned*)calloc(RTH_CAP, sizeof(unsigned));
    s_rth.f = (s_rth.key && s_rth.val) ? fopen(path, "w") : NULL;
    if (!s_rth.f) { fprintf(stderr, "[RTSTREAM] cannot write %s -- off%c", path, 10); return 0; }
    fprintf(stderr, "[RTSTREAM] command stream hashes -> %s (%u batches after each load)%c", path, s_rth.nmax, 10);
    { const char* d = getenv("RT_STREAM_DUMP"); char fn[MAX_PATH]; unsigned long long dl = 0; unsigned ds = 0;
      if (d && sscanf(d, "%llu:%u:%259s", &dl, &ds, fn) == 3) { s_rth_dump = fopen(fn, "w"); s_rth_dl = dl; s_rth_ds = ds; } }
    s_rth.on = 1;
    return 1;
}
static ID3D12GraphicsCommandList* rth_wrap(ID3D12GraphicsCommandList* real)
{
    if (!real || !rth_on()) return real;
    s_rth_list.lpVtbl = &rth_vtbl; s_rth_list.real = real;
    return (ID3D12GraphicsCommandList*)&s_rth_list;
}
static ID3D12GraphicsCommandList* rth_real(ID3D12GraphicsCommandList* l)
{
    return (l == (ID3D12GraphicsCommandList*)&s_rth_list) ? s_rth_list.real : l;
}
/* render_frame (the walker): the batch about to be recorded */
static void rth_batch(const char* why, unsigned records)
{
    if (s_rth.on <= 0) return;
    s_rth.why = why; s_rth.rec = records;
    s_rth_par = s_d3d.vp_parity;      /* the half the batch's records use */
    if (!s_rthb_n && s_d3d.vp_vb && s_d3d.vp_ib && s_d3d.vp_cb && s_d3d.vp_fpcb) {
        ID3D12Resource* const r[4] = { s_d3d.vp_vb, s_d3d.vp_ib, s_d3d.vp_cb, s_d3d.vp_fpcb };
        const unsigned long long h[4] = { (unsigned long long)MAX_VERTICES * 256u, (4ull << 20) * 4u,
                                          (unsigned long long)MAX_DRAWS * VP_CB_STRIDE, (unsigned long long)VP_FPCB_HALF };
        for (int i = 0; i < 4; i++) {
            s_rthb[i].base = (uintptr_t)r[i]->lpVtbl->GetGPUVirtualAddress(r[i]);
            s_rthb[i].half = h[i];
            s_rthb[i].size = i == 0 && s_d3d.vp_arena_bytes ? s_d3d.vp_arena_bytes : 2 * h[i];
        }
        s_rthb_n = 4;
    }
}
/* a save-state load (after its GPU wait): names start again */
static void rth_load(void)
{
    if (s_rth.on <= 0) return;
    memset(s_rth.key, 0, RTH_CAP * sizeof(uintptr_t)); s_rth.n = 0; s_rth.full = 0;
    s_rth.seq = 0; s_rth.loads++; s_rth_oid = 0;
    fflush(s_rth.f);
}
/* a descriptor write: kind, the destination handle, the source / resource, and the description's bytes */
static void rth_desc(unsigned kind, unsigned long long dst, const void* res, const void* desc, size_t n)
{
    if (s_rth.on <= 0) return;
    if (s_rth.owner != GetCurrentThreadId()) { s_rth.outside++; return; }
    rth_mixv(0xD0000000ull | kind); rth_hcpu(dst);
    if (kind == 1) rth_hcpu((uintptr_t)res); else rth_canon(res);
    rth_bytes(desc, n);
}
/* a call on another interface of the list (ID3D12GraphicsCommandList1::OMSetDepthBounds) */
static void rth_ext(unsigned kind, float a, float b)
{
    if (s_rth.on <= 0) return;
    unsigned ua, ub; memcpy(&ua, &a, 4); memcpy(&ub, &b, 4);
    rth_call(1000 + (int)kind); rth_mixv(((unsigned long long)ua << 32) | ub);
}
