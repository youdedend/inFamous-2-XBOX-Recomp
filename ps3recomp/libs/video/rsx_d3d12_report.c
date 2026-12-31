/*
 * ps3recomp - the D3D12 half of exact ZPASS reports (occlusion queries) and of
 * copy-on-sample for a draw that samples its own colour target. The policy
 * (segments, delivery, the texture-cache epoch) is platform-neutral in
 * rsx_report.c; rsx_d3d12_backend.c calls these around its replay.
 *
 * One query heap of `capacity` occlusion queries and one readback buffer. The
 * backend runs one command list at a time (render_frame waits for the previous
 * one before recording), so a single readback buffer is enough: resolve before
 * Close, collect after the next GPU wait, before the next resolve.
 */
#if defined(_WIN32)
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <windows.h>
#include <d3d12.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include <d3dcompiler.h>

#include "rsx_report.h"
#include "rsx_d3d12_report.h"
#include "rsx_res_scale.h"   /* rsx_rs_norm_count (RES_SCALE) */
#include "rsx_texture_layout.h"   /* PF6 REPORT_GPU: the CPU upload's layout and decode */

static ID3D12QueryHeap* s_zq_heap;
static ID3D12Resource*  s_zq_rb;
static uint32_t* s_zq_seg;       /* segment of each query of the list being recorded */
static uint32_t* s_zq_rseg;      /* ... of the list resolved into s_zq_rb */
static uint32_t* s_zq_div;       /* RES_SCALE: host samples per guest pixel of each query (1) */
static uint32_t* s_zq_rdiv;      /* ... of the resolved list */
static uint32_t  s_zq_cap, s_zq_n, s_zq_resolved;
static int       s_zq_ok = -1;

int rsx_zpass_init(ID3D12Device* dev, uint32_t capacity)
{
    if (s_zq_ok >= 0) return s_zq_ok;
    s_zq_ok = 0;
    if (!dev || !capacity) return 0;
    D3D12_QUERY_HEAP_DESC qd;
    memset(&qd, 0, sizeof qd);
    qd.Type = D3D12_QUERY_HEAP_TYPE_OCCLUSION;
    qd.Count = capacity;
    D3D12_HEAP_PROPERTIES hp;
    memset(&hp, 0, sizeof hp);
    hp.Type = D3D12_HEAP_TYPE_READBACK;
    D3D12_RESOURCE_DESC bd;
    memset(&bd, 0, sizeof bd);
    bd.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER;
    bd.Width = (UINT64)capacity * 8u; bd.Height = 1; bd.DepthOrArraySize = 1;
    bd.MipLevels = 1; bd.SampleDesc.Count = 1; bd.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
    s_zq_seg = (uint32_t*)calloc(capacity, sizeof(uint32_t));
    s_zq_rseg = (uint32_t*)calloc(capacity, sizeof(uint32_t));
    s_zq_div = (uint32_t*)calloc(capacity, sizeof(uint32_t));
    s_zq_rdiv = (uint32_t*)calloc(capacity, sizeof(uint32_t));
    if (!s_zq_seg || !s_zq_rseg || !s_zq_div || !s_zq_rdiv ||
        FAILED(dev->lpVtbl->CreateQueryHeap(dev, &qd, &IID_ID3D12QueryHeap, (void**)&s_zq_heap)) ||
        FAILED(dev->lpVtbl->CreateCommittedResource(dev, &hp, D3D12_HEAP_FLAG_NONE, &bd,
               D3D12_RESOURCE_STATE_COPY_DEST, NULL, &IID_ID3D12Resource, (void**)&s_zq_rb))) {
        fprintf(stderr, "[ZPASS] occlusion queries unavailable: ZPASS reports carry 0%c", 10);
        return 0;
    }
    s_zq_cap = capacity;
    s_zq_ok = 1;
    return 1;
}

int rsx_zpass_begin(ID3D12GraphicsCommandList* cl, uint32_t seg)
{
    if (s_zq_ok != 1 || !seg) return -1;
    if (s_zq_n >= s_zq_cap) {
        static int n = 0; if (n++ < 2)
            fprintf(stderr, "[ZPASS] more than %u counted draws in one list: the rest uncounted%c",
                    s_zq_cap, 10);
        return -1;
    }
    const uint32_t q = s_zq_n++;
    s_zq_seg[q] = seg;
    s_zq_div[q] = 1u;
    cl->lpVtbl->BeginQuery(cl, s_zq_heap, D3D12_QUERY_TYPE_OCCLUSION, q);
    return (int)q;
}

void rsx_zpass_set_div(int q, uint32_t div)
{
    if (q >= 0 && (uint32_t)q < s_zq_n && div) s_zq_div[q] = div;
}

void rsx_zpass_end(ID3D12GraphicsCommandList* cl, int q)
{
    if (q >= 0) cl->lpVtbl->EndQuery(cl, s_zq_heap, D3D12_QUERY_TYPE_OCCLUSION, (UINT)q);
}

void rsx_zpass_resolve(ID3D12GraphicsCommandList* cl)
{
    if (!s_zq_n) return;
    if (s_zq_resolved) {   /* never collected: the GPU wait was skipped somewhere */
        static int n = 0; if (n++ < 2)
            fprintf(stderr, "[ZPASS] %u counts dropped: the previous list was not collected%c",
                    s_zq_resolved, 10);
    }
    cl->lpVtbl->ResolveQueryData(cl, s_zq_heap, D3D12_QUERY_TYPE_OCCLUSION, 0, s_zq_n, s_zq_rb, 0);
    memcpy(s_zq_rseg, s_zq_seg, (size_t)s_zq_n * sizeof(uint32_t));
    memcpy(s_zq_rdiv, s_zq_div, (size_t)s_zq_n * sizeof(uint32_t));
    s_zq_resolved = s_zq_n;
    s_zq_n = 0;
}

uint32_t rsx_zpass_resolved(void) { return s_zq_resolved; }

uint32_t rsx_zpass_collect(void)
{
    if (!s_zq_resolved) return 0;
    const uint32_t n = s_zq_resolved;
    s_zq_resolved = 0;
    UINT64* c = NULL;
    D3D12_RANGE rr = {0, (SIZE_T)n * 8u};
    if (FAILED(s_zq_rb->lpVtbl->Map(s_zq_rb, 0, &rr, (void**)&c)) || !c) {
        fprintf(stderr, "[ZPASS] query readback could not be mapped: %u draws uncounted%c", n, 10);
        return 0;
    }
    for (uint32_t i = 0; i < n; i++)   /* RES_SCALE: a scaled target's count in guest pixels */
        rsx_report_add_samples(s_zq_rseg[i], rsx_rs_norm_count((uint64_t)c[i], s_zq_rdiv[i]));
    D3D12_RANGE wr = {0, 0};
    s_zq_rb->lpVtbl->Unmap(s_zq_rb, 0, &wr);
    return n;
}

uint32_t rsx_zpass_reset(void)
{
    const uint32_t n = s_zq_n + s_zq_resolved;
    s_zq_n = 0;
    s_zq_resolved = 0;
    return n;
}

static void barrier(ID3D12GraphicsCommandList* cl, ID3D12Resource* r,
                    D3D12_RESOURCE_STATES from, D3D12_RESOURCE_STATES to)
{
    if (from == to) return;
    D3D12_RESOURCE_BARRIER b;
    memset(&b, 0, sizeof b);
    b.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
    b.Transition.pResource = r;
    b.Transition.Subresource = D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES;
    b.Transition.StateBefore = from;
    b.Transition.StateAfter = to;
    cl->lpVtbl->ResourceBarrier(cl, 1, &b);
}

/* ---- PF6 REPORT_GPU: a planned unit's record texels, composed on the GPU ----
 * What the CPU path does for the consumer of a pending report: wait for the
 * list holding its draws, add each query's count to its segment, write the
 * record {u64 timer, u32 sat32(folded + segments), u32 0} big-endian, then
 * upload the 4xh Y16_X16 texture over it -- rsx_texture_decode swaps each
 * word's 16-bit halves into an R16G16_UNORM texel. Here, in the list of the
 * draw itself: this list's queries are resolved into s_rg_q, a compute pass
 * (one thread a texel) adds the counts of this list's queries recorded before
 * the draw whose segment is in the row's range -- each query's segment and
 * divisor are uploaded beside its count, and each count is normalised as
 * rsx_zpass_collect does (rsx_rs_norm_count); no order is assumed -- to the
 * samples already collected (the plan's base: every earlier list was
 * collected at this render_frame's start), saturates as deliver_n does and
 * writes (W << 16 | W >> 16) for each big-endian word W into a staging
 * footprint, and CopyTextureRegion moves it into a pool texture of the CPU
 * upload's shape (R16G16_UNORM, 4 x h, 1 level).
 * Resource states: s_rg_q and s_rg_stage are buffers, created in COMMON; a
 * buffer decays to COMMON when the list that used it has run, so each list
 * starts them at COMMON (rsx_rgpu_list_begin) and every transition names the
 * state it really is in. The pool textures (not simultaneous-access) keep the
 * state their explicit transitions leave (PIXEL_SHADER_RESOURCE between
 * composes); the upload buffers stay GENERIC_READ, the readback COPY_DEST.
 * The pipeline and its ~140 resources are made on a thread of their own when
 * the device comes up (rsx_rgpu_prewarm); until it is done a consumer takes
 * the old delivery -- no hitch at the first lamp. */
#define RG_K      32u                 /* pool textures per row count h (1..4) */
#define RG_STAGE  64u                 /* staging footprints, 1 KB each (4 rows at RowPitch 256) */
#define RG_PLANB  512u                /* plan data per compose */
#define RG_RING   (RG_PLANB * 512u)   /* a list's plan data: more than the composes one list can hold */
#define RG_VMAX   256u                /* composes read back per list (REPORT_GPU_VERIFY) */
static volatile LONG s_rg_ok;         /* 0 untried, 2 being made, 1 ready, -1 unavailable */
static ID3D12RootSignature* s_rg_rs;
static ID3D12PipelineState* s_rg_pso;
static ID3D12Resource* s_rg_q;        /* this list's counts, 8 B a query (DEFAULT) */
static D3D12_RESOURCE_STATES s_rg_qst;
static uint32_t s_rg_qwm;             /* queries of this list resolved into it */
static ID3D12Resource* s_rg_qinfo;    /* each query's segment and RES_SCALE divisor, 8 B (UPLOAD, mapped) */
static uint32_t* s_rg_qinfom;
static uint32_t s_rg_iwm;             /* queries of this list whose segment / divisor are written */
static ID3D12Resource* s_rg_stage;    /* staging footprints (DEFAULT, UAV) */
static D3D12_RESOURCE_STATES s_rg_sst;
static uint32_t s_rg_snext;
static ID3D12Resource* s_rg_up;       /* plan data (UPLOAD, mapped) */
static uint8_t* s_rg_upm;
static uint32_t s_rg_upo;
static ID3D12Resource* s_rg_pool[4][RG_K];
static D3D12_RESOURCE_STATES s_rg_pst[4][RG_K];
static uint32_t s_rg_done[4][RG_K];   /* the plan composed into the slot in this list (0 none) */
static unsigned long long s_rg_n, s_rg_lists, s_rg_bug;
static ID3D12Resource* s_rg_vrb;      /* REPORT_GPU_VERIFY: the staging footprints read back */
typedef struct { uint32_t id, h, fmt; rsx_rplan_row row[4]; } RgVer;
static RgVer s_rg_ver[RG_VMAX];
static uint32_t s_rg_vn, s_rg_vpend;
static unsigned long long s_rg_vrows, s_rg_vbad, s_rg_vunk, s_rg_vskip, s_rg_vlists;
typedef struct { ID3D12Device* dev; uint32_t nq; int verify; } RgInit;
static RgInit s_rg_init;              /* the init's arguments (the thread reads them) */

static const char k_rg_cs[] =
    "ByteAddressBuffer Q : register(t0);\n"          /* this list's counts: UINT64 a query */
    "ByteAddressBuffer P : register(t1);\n"          /* the plan: 64 B a row */
    "ByteAddressBuffer D : register(t2);\n"          /* each query's segment, divisor */
    "RWByteAddressBuffer O : register(u0);\n"        /* staging: row r at oofs + 256 r */
    "cbuffer K : register(b0) { uint oofs; uint h; uint k2; uint k3; };\n"
    "uint2 add64(uint2 a, uint2 b) { uint lo = a.x + b.x; return uint2(lo, a.y + b.y + (lo < a.x ? 1u : 0u)); }\n"
    "uint2 div64(uint2 n, uint d) {\n"
    "    uint qh = n.y / d; uint r = n.y - qh * d; uint ql = 0u;\n"
    "    for (int i = 31; i >= 0; i--) {\n"
    "        uint top = r >> 31;\n"
    "        r = (r << 1) | ((n.x >> (uint)i) & 1u);\n"
    "        ql = ql << 1;\n"
    "        if (top != 0u || r >= d) { r -= d; ql |= 1u; }\n"
    "    }\n"
    "    return uint2(ql, qh);\n"
    "}\n"
    "[numthreads(4, 4, 1)]\n"
    "void main(uint3 t : SV_GroupThreadID) {\n"
    "    if (t.y >= h) return;\n"
    "    uint b = t.y * 64u;\n"
    "    uint mode = P.Load(b);\n"
    "    uint W;\n"
    "    if (mode != 0u || t.x != 2u) W = P.Load(b + 4u + t.x * 4u);\n"
    "    else {\n"
    "        uint2 s = uint2(P.Load(b + 20u), P.Load(b + 24u));\n"
    "        uint qa = P.Load(b + 28u), qb = P.Load(b + 32u), lo = P.Load(b + 36u), hi = P.Load(b + 40u);\n"
    "        for (uint q = qa; q < qb; q++) {\n"
    "            uint2 m = D.Load2(q * 8u);\n"
    "            if (m.x < lo || m.x > hi) continue;\n"
    "            uint2 c = Q.Load2(q * 8u);\n"
    "            if (m.y > 1u) {\n"
    "                uint2 n = div64(add64(c, uint2(m.y >> 1, 0u)), m.y);\n"
    "                c = ((c.x | c.y) != 0u && (n.x | n.y) == 0u) ? uint2(1u, 0u) : n;\n"
    "            }\n"
    "            s = add64(s, c);\n"
    "        }\n"
    "        W = s.y != 0u ? 0xFFFFFFFFu : s.x;\n"
    "    }\n"
    "    O.Store(oofs + t.y * 256u + t.x * 4u, (W << 16) | (W >> 16));\n"
    "}\n";

static ID3D12Resource* rg_buffer(ID3D12Device* dev, UINT64 bytes, D3D12_HEAP_TYPE ht, D3D12_RESOURCE_FLAGS fl,
                                 D3D12_RESOURCE_STATES st)
{
    D3D12_HEAP_PROPERTIES hp;
    memset(&hp, 0, sizeof hp);
    hp.Type = ht;
    D3D12_RESOURCE_DESC rd;
    memset(&rd, 0, sizeof rd);
    rd.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER; rd.Width = bytes; rd.Height = 1; rd.DepthOrArraySize = 1;
    rd.MipLevels = 1; rd.Format = DXGI_FORMAT_UNKNOWN; rd.SampleDesc.Count = 1;
    rd.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR; rd.Flags = fl;
    ID3D12Resource* r = NULL;
    if (FAILED(dev->lpVtbl->CreateCommittedResource(dev, &hp, D3D12_HEAP_FLAG_NONE, &rd, st, NULL,
                                                    &IID_ID3D12Resource, (void**)&r))) return NULL;
    return r;
}

static void rg_bar(ID3D12GraphicsCommandList* cl, ID3D12Resource* r, D3D12_RESOURCE_STATES* cur,
                   D3D12_RESOURCE_STATES to)
{
    if (*cur == to) return;
    barrier(cl, r, *cur, to);
    *cur = to;
}

/* Two transitions in one call (each skipped when already in place). */
static void rg_bar2(ID3D12GraphicsCommandList* cl, ID3D12Resource* a, D3D12_RESOURCE_STATES* acur,
                    D3D12_RESOURCE_STATES ato, ID3D12Resource* b, D3D12_RESOURCE_STATES* bcur,
                    D3D12_RESOURCE_STATES bto)
{
    D3D12_RESOURCE_BARRIER rb[2];
    UINT n = 0;
    memset(rb, 0, sizeof rb);
    if (*acur != ato) {
        rb[n].Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION; rb[n].Transition.pResource = a;
        rb[n].Transition.Subresource = D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES;
        rb[n].Transition.StateBefore = *acur; rb[n].Transition.StateAfter = ato; n++; *acur = ato;
    }
    if (*bcur != bto) {
        rb[n].Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION; rb[n].Transition.pResource = b;
        rb[n].Transition.Subresource = D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES;
        rb[n].Transition.StateBefore = *bcur; rb[n].Transition.StateAfter = bto; n++; *bcur = bto;
    }
    if (n) cl->lpVtbl->ResourceBarrier(cl, n, rb);
}

/* The CPU upload's shape for this texture: R16G16 texels, linear rows of 16
 * bytes (rsx_texture_layout_pitched, as vp_upload_tex_slot's chain has it). */
static int rg_shape_ok(uint32_t fmt, uint32_t w, uint32_t h)
{
    if (w != 4u || h < 1u || h > 4u) return 0;
    rsx_tex_layout tl;
    rsx_texture_layout_pitched(fmt, w, h, 16u, &tl);
    return tl.fmt == RSX_TEXFMT_R16G16 && !tl.compressed && !tl.swizzled && tl.row_bytes == 16u &&
           tl.bytes_per_texel == 4u && tl.dst_bytes_per_texel == 4u;
}

/* The pipeline and its resources (any thread: ID3D12Device is free-threaded,
 * D3DCompile is thread-safe; nothing here is read before s_rg_ok says 1). */
static int rg_init(ID3D12Device* dev, uint32_t nq, int verify)
{
    ID3DBlob* cb = NULL; ID3DBlob* e = NULL;
    HRESULT hr = D3DCompile(k_rg_cs, sizeof(k_rg_cs) - 1, "rgpu_cs", NULL, NULL, "main", "cs_5_0", 0, 0, &cb, &e);
    if (FAILED(hr) || !cb) {
        fprintf(stderr, "[REPORT-GPU] compose shader failed: %s -- reports delivered as before%c",
                e ? (const char*)e->lpVtbl->GetBufferPointer(e) : "?", 10);
        if (e) e->lpVtbl->Release(e);
        return 0;
    }
    D3D12_ROOT_PARAMETER rp[5];
    memset(rp, 0, sizeof rp);
    for (int i = 0; i < 3; i++) { rp[i].ParameterType = D3D12_ROOT_PARAMETER_TYPE_SRV; rp[i].Descriptor.ShaderRegister = (UINT)i; }
    rp[3].ParameterType = D3D12_ROOT_PARAMETER_TYPE_UAV; rp[3].Descriptor.ShaderRegister = 0;
    rp[4].ParameterType = D3D12_ROOT_PARAMETER_TYPE_32BIT_CONSTANTS;
    rp[4].Constants.ShaderRegister = 0; rp[4].Constants.Num32BitValues = 4;
    for (int i = 0; i < 5; i++) rp[i].ShaderVisibility = D3D12_SHADER_VISIBILITY_ALL;
    D3D12_ROOT_SIGNATURE_DESC rsd;
    memset(&rsd, 0, sizeof rsd);
    rsd.NumParameters = 5; rsd.pParameters = rp;
    ID3DBlob* sig = NULL; ID3DBlob* err = NULL;
    hr = D3D12SerializeRootSignature(&rsd, D3D_ROOT_SIGNATURE_VERSION_1, &sig, &err);
    if (err) err->lpVtbl->Release(err);
    if (FAILED(hr) || !sig) { cb->lpVtbl->Release(cb); return 0; }
    hr = dev->lpVtbl->CreateRootSignature(dev, 0, sig->lpVtbl->GetBufferPointer(sig), sig->lpVtbl->GetBufferSize(sig),
                                          &IID_ID3D12RootSignature, (void**)&s_rg_rs);
    sig->lpVtbl->Release(sig);
    if (FAILED(hr) || !s_rg_rs) { cb->lpVtbl->Release(cb); return 0; }
    D3D12_COMPUTE_PIPELINE_STATE_DESC pd;
    memset(&pd, 0, sizeof pd);
    pd.pRootSignature = s_rg_rs;
    pd.CS.pShaderBytecode = cb->lpVtbl->GetBufferPointer(cb);
    pd.CS.BytecodeLength = cb->lpVtbl->GetBufferSize(cb);
    hr = dev->lpVtbl->CreateComputePipelineState(dev, &pd, &IID_ID3D12PipelineState, (void**)&s_rg_pso);
    cb->lpVtbl->Release(cb);
    if (FAILED(hr) || !s_rg_pso) return 0;
    if (!nq) nq = 1u;
    s_rg_q = rg_buffer(dev, (UINT64)nq * 8u, D3D12_HEAP_TYPE_DEFAULT, D3D12_RESOURCE_FLAG_NONE,
                       D3D12_RESOURCE_STATE_COMMON);
    s_rg_qst = D3D12_RESOURCE_STATE_COMMON;
    s_rg_qinfo = rg_buffer(dev, (UINT64)nq * 8u, D3D12_HEAP_TYPE_UPLOAD, D3D12_RESOURCE_FLAG_NONE,
                           D3D12_RESOURCE_STATE_GENERIC_READ);
    s_rg_stage = rg_buffer(dev, (UINT64)RG_STAGE * 1024u, D3D12_HEAP_TYPE_DEFAULT,
                           D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS, D3D12_RESOURCE_STATE_COMMON);
    s_rg_sst = D3D12_RESOURCE_STATE_COMMON;
    s_rg_up = rg_buffer(dev, RG_RING, D3D12_HEAP_TYPE_UPLOAD, D3D12_RESOURCE_FLAG_NONE,
                        D3D12_RESOURCE_STATE_GENERIC_READ);
    if (verify)
        s_rg_vrb = rg_buffer(dev, (UINT64)RG_VMAX * 1024u, D3D12_HEAP_TYPE_READBACK, D3D12_RESOURCE_FLAG_NONE,
                             D3D12_RESOURCE_STATE_COPY_DEST);
    if (!s_rg_q || !s_rg_qinfo || !s_rg_stage || !s_rg_up || (verify && !s_rg_vrb)) return 0;
    D3D12_RANGE nr = {0, 0};
    if (FAILED(s_rg_qinfo->lpVtbl->Map(s_rg_qinfo, 0, &nr, (void**)&s_rg_qinfom)) || !s_rg_qinfom ||
        FAILED(s_rg_up->lpVtbl->Map(s_rg_up, 0, &nr, (void**)&s_rg_upm)) || !s_rg_upm) return 0;
    /* the pool: the descriptor vp_upload_tex_slot creates for this texture
     * (DEFAULT heap, TEXTURE2D, w x h, one level, R16G16_UNORM, no flags) */
    for (uint32_t h = 1; h <= 4u; h++)
        for (uint32_t k = 0; k < RG_K; k++) {
            D3D12_HEAP_PROPERTIES hp;
            memset(&hp, 0, sizeof hp);
            hp.Type = D3D12_HEAP_TYPE_DEFAULT;
            D3D12_RESOURCE_DESC td;
            memset(&td, 0, sizeof td);
            td.Dimension = D3D12_RESOURCE_DIMENSION_TEXTURE2D;
            td.Width = 4; td.Height = h; td.DepthOrArraySize = 1; td.MipLevels = 1;
            td.Format = DXGI_FORMAT_R16G16_UNORM; td.SampleDesc.Count = 1;
            td.Layout = D3D12_TEXTURE_LAYOUT_UNKNOWN;
            if (FAILED(dev->lpVtbl->CreateCommittedResource(dev, &hp, D3D12_HEAP_FLAG_NONE, &td,
                    D3D12_RESOURCE_STATE_COPY_DEST, NULL, &IID_ID3D12Resource, (void**)&s_rg_pool[h - 1u][k])))
                return 0;
            s_rg_pst[h - 1u][k] = D3D12_RESOURCE_STATE_COPY_DEST;
        }
    return 1;
}

/* Init and publish: 1 ready, -1 not (logged), with how long it took. */
static void rg_init_publish(const char* where)
{
    LARGE_INTEGER f, t0, t1;
    QueryPerformanceFrequency(&f); QueryPerformanceCounter(&t0);
    const int ok = s_rg_init.dev && rg_init(s_rg_init.dev, s_rg_init.nq, s_rg_init.verify);
    QueryPerformanceCounter(&t1);
    const double ms = (double)(t1.QuadPart - t0.QuadPart) * 1000.0 / (double)f.QuadPart;
    if (ok)
        fprintf(stderr, "[REPORT-GPU] a consumer's record texels are composed on the GPU (REPORT_GPU=1; =0 the flush and"
                        " wait per consumer): ready in %.1f ms (%s)%s%c", ms, where,
                s_rg_init.verify ? ", REPORT_GPU_VERIFY on" : "", 10);
    else
        fprintf(stderr, "[REPORT-GPU] the compose pipeline is unavailable (%.1f ms, %s): reports delivered as before%c",
                ms, where, 10);
    InterlockedExchange(&s_rg_ok, ok ? 1 : -1);
}
static DWORD WINAPI rg_init_thread(LPVOID p)
{
    (void)p;
    rg_init_publish("its own thread, at device init");
    return 0;
}

void rsx_rgpu_prewarm(ID3D12Device* dev, uint32_t capacity)
{
    if (!dev || InterlockedCompareExchange(&s_rg_ok, 2, 0) != 0) return;   /* started already */
    s_rg_init.dev = dev; s_rg_init.nq = capacity; s_rg_init.verify = rsx_report_gpu_verify();
    HANDLE th = CreateThread(NULL, 0, rg_init_thread, NULL, 0, NULL);
    if (th) CloseHandle(th);
    else rg_init_publish("inline: no thread");
}

int rsx_rgpu_ready(ID3D12Device* dev, uint32_t fmt, uint32_t w, uint32_t h)
{
    if (!rg_shape_ok(fmt, w, h) || s_zq_ok != 1) return 0;
    const LONG st = s_rg_ok;
    if (st == 1) return 1;
    if (st == 0 && dev && InterlockedCompareExchange(&s_rg_ok, 2, 0) == 0) {   /* no prewarm (tests): here */
        s_rg_init.dev = dev; s_rg_init.nq = s_zq_cap; s_rg_init.verify = rsx_report_gpu_verify();
        rg_init_publish("on first use");
        return s_rg_ok == 1;
    }
    return 0;          /* being made on its thread (the old delivery meanwhile), or unavailable */
}

/* The texture a live plan composes into, its rows obtainable (the prepass
 * binds only then, so the replay's compose cannot fail); NULL otherwise. */
ID3D12Resource* rsx_rgpu_texture(uint32_t id, uint32_t* ea, uint32_t* fmt)
{
    if (s_rg_ok != 1) return NULL;
    rsx_rplan_row row[4];
    const int h = rsx_report_plan_rows(id, row, ea, fmt);
    if (h < 1 || h > 4) return NULL;
    return s_rg_pool[h - 1][id % RG_K];
}

void rsx_rgpu_list_begin(void)
{
    if (s_rg_ok != 1) return;
    s_rg_qwm = 0; s_rg_iwm = 0; s_rg_upo = 0; s_rg_snext = 0; s_rg_vn = 0;
    s_rg_qst = s_rg_sst = D3D12_RESOURCE_STATE_COMMON;   /* buffers: COMMON once their last list ran */
    memset(s_rg_done, 0, sizeof s_rg_done);
}

void rsx_rgpu_list_end(ID3D12GraphicsCommandList* cl)
{
    (void)cl;
    if (s_rg_ok != 1) return;
    s_rg_vpend = s_rg_vn;
    if (s_rg_upo) s_rg_lists++;
}

void rsx_rgpu_reset(void)
{
    s_rg_qwm = s_rg_iwm = s_rg_upo = s_rg_snext = s_rg_vn = s_rg_vpend = 0;
    s_rg_qst = s_rg_sst = D3D12_RESOURCE_STATE_COMMON;
    memset(s_rg_done, 0, sizeof s_rg_done);
}

/* The span [qa, qb) of this list's queries recorded so far that holds every
 * query of segments lo..hi (the shader sums only those inside it: no order is
 * assumed); [0, 0) when there is none. */
static void rg_seg_span(uint32_t lo, uint32_t hi, uint32_t* qa, uint32_t* qb)
{
    uint32_t a = 0, b = 0;
    int any = 0;
    for (uint32_t q = 0; q < s_zq_n; q++)
        if (s_zq_seg[q] >= lo && s_zq_seg[q] <= hi) { if (!any) a = q; b = q + 1u; any = 1; }
    *qa = any ? a : 0u; *qb = any ? b : 0u;
}

int rsx_rgpu_compose(ID3D12GraphicsCommandList* cl, uint32_t id)
{
    if (s_rg_ok != 1) { s_rg_bug++; return -1; }
    rsx_rplan_row row[4];
    uint32_t ea = 0, fmt = 0;
    const int h = rsx_report_plan_rows(id, row, &ea, &fmt);
    if (h < 1 || h > 4) { s_rg_bug++; return -1; }
    const uint32_t k = id % RG_K;
    if (s_rg_done[h - 1][k] == id) return 0;
    if (s_rg_upo + RG_PLANB > RG_RING) {                 /* more composes than live plans: cannot happen */
        s_rg_bug++;
        static int n = 0; if (n++ < 4) fprintf(stderr, "[REPORT-GPU] BUG: plan data full in one list%c", 10);
        return -1;
    }
    uint8_t* pd = s_rg_upm + s_rg_upo;
    memset(pd, 0, RG_PLANB);
    for (int r = 0; r < h; r++) {
        uint32_t* o = (uint32_t*)(pd + 64 * r);
        o[0] = row[r].mode;
        o[1] = row[r].w[0]; o[2] = row[r].w[1]; o[3] = row[r].w[2]; o[4] = row[r].w[3];
        if (row[r].mode == 0) {
            o[5] = (uint32_t)row[r].base; o[6] = (uint32_t)(row[r].base >> 32);
            rg_seg_span(row[r].lo, row[r].hi, &o[7], &o[8]);
            o[9] = row[r].lo; o[10] = row[r].hi;
        }
    }
    /* this list's queries so far: counts resolved, segments and divisors written */
    if (s_zq_n > s_rg_qwm) {
        rg_bar(cl, s_rg_q, &s_rg_qst, D3D12_RESOURCE_STATE_COPY_DEST);
        cl->lpVtbl->ResolveQueryData(cl, s_zq_heap, D3D12_QUERY_TYPE_OCCLUSION, s_rg_qwm, s_zq_n - s_rg_qwm,
                                     s_rg_q, (UINT64)s_rg_qwm * 8u);
        s_rg_qwm = s_zq_n;
    }
    for (; s_rg_iwm < s_zq_n; s_rg_iwm++) {
        s_rg_qinfom[2u * s_rg_iwm] = s_zq_seg[s_rg_iwm];
        s_rg_qinfom[2u * s_rg_iwm + 1u] = s_zq_div[s_rg_iwm];
    }
    rg_bar2(cl, s_rg_q, &s_rg_qst, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE,
            s_rg_stage, &s_rg_sst, D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
    const uint32_t slot = s_rg_snext++ % RG_STAGE;
    cl->lpVtbl->SetComputeRootSignature(cl, s_rg_rs);
    cl->lpVtbl->SetPipelineState(cl, s_rg_pso);
    cl->lpVtbl->SetComputeRootShaderResourceView(cl, 0, s_rg_q->lpVtbl->GetGPUVirtualAddress(s_rg_q));
    cl->lpVtbl->SetComputeRootShaderResourceView(cl, 1, s_rg_up->lpVtbl->GetGPUVirtualAddress(s_rg_up) + s_rg_upo);
    cl->lpVtbl->SetComputeRootShaderResourceView(cl, 2, s_rg_qinfo->lpVtbl->GetGPUVirtualAddress(s_rg_qinfo));
    cl->lpVtbl->SetComputeRootUnorderedAccessView(cl, 3, s_rg_stage->lpVtbl->GetGPUVirtualAddress(s_rg_stage));
    const uint32_t kc[4] = { slot * 1024u, (uint32_t)h, 0u, 0u };
    cl->lpVtbl->SetComputeRoot32BitConstants(cl, 4, 4, kc, 0);
    cl->lpVtbl->Dispatch(cl, 1, 1, 1);
    ID3D12Resource* pool = s_rg_pool[h - 1][k];
    rg_bar2(cl, s_rg_stage, &s_rg_sst, D3D12_RESOURCE_STATE_COPY_SOURCE, pool, &s_rg_pst[h - 1][k],
            D3D12_RESOURCE_STATE_COPY_DEST);
    D3D12_TEXTURE_COPY_LOCATION dst, src;
    memset(&dst, 0, sizeof dst); memset(&src, 0, sizeof src);
    dst.pResource = pool; dst.Type = D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX; dst.SubresourceIndex = 0;
    src.pResource = s_rg_stage; src.Type = D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT;
    src.PlacedFootprint.Offset = (UINT64)slot * 1024u;
    src.PlacedFootprint.Footprint.Format = DXGI_FORMAT_R16G16_UNORM;
    src.PlacedFootprint.Footprint.Width = 4; src.PlacedFootprint.Footprint.Height = (UINT)h;
    src.PlacedFootprint.Footprint.Depth = 1; src.PlacedFootprint.Footprint.RowPitch = 256;
    cl->lpVtbl->CopyTextureRegion(cl, &dst, 0, 0, 0, &src, NULL);
    if (s_rg_vrb) {                                      /* REPORT_GPU_VERIFY: the footprint read back */
        if (s_rg_vn < RG_VMAX) {
            cl->lpVtbl->CopyBufferRegion(cl, s_rg_vrb, (UINT64)s_rg_vn * 1024u, s_rg_stage, (UINT64)slot * 1024u, 1024u);
            RgVer* v = &s_rg_ver[s_rg_vn++];
            v->id = id; v->h = (uint32_t)h; v->fmt = fmt;
            memcpy(v->row, row, sizeof row);
        } else s_rg_vskip++;
    }
    rg_bar2(cl, pool, &s_rg_pst[h - 1][k], D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE, s_rg_stage, &s_rg_sst,
            D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
    s_rg_upo += RG_PLANB;
    s_rg_done[h - 1][k] = id;
    s_rg_n++;
    return 1;
}

/* REPORT_GPU_VERIFY, after the GPU ran the list: each composed row against what
 * the exact path gives at that draw -- the record bytes (the timer, the value
 * by deliver_n's own formula over the now complete segments, or the delivered
 * value; the raw words for a row with nothing pending) through the CPU
 * upload's decoder -- and each composed value against the value the report's
 * delivery writes (rsx_report_verify_gpu_value). */
void rsx_rgpu_collected(void)
{
    if (!s_rg_vpend || !s_rg_vrb) { s_rg_vpend = 0; return; }
    const uint32_t nv = s_rg_vpend;
    s_rg_vpend = 0;
    const uint8_t* m = NULL;
    D3D12_RANGE rr = {0, (SIZE_T)nv * 1024u};
    if (FAILED(s_rg_vrb->lpVtbl->Map(s_rg_vrb, 0, &rr, (void**)&m)) || !m) return;
    for (uint32_t i = 0; i < nv; i++) {
        const RgVer* v = &s_rg_ver[i];
        for (uint32_t r = 0; r < v->h; r++) {
            const rsx_rplan_row* w = &v->row[r];
            uint32_t W[4];
            if (w->mode == 2) memcpy(W, w->w, sizeof W);
            else {
                uint32_t val = 0;
                if (!rsx_report_seq_value(w->seq, &val)) { s_rg_vunk++; continue; }
                W[0] = w->w[0]; W[1] = w->w[1]; W[2] = val; W[3] = 0;
            }
            uint8_t be[16], want[16];
            for (int k = 0; k < 4; k++) {
                be[4 * k] = (uint8_t)(W[k] >> 24); be[4 * k + 1] = (uint8_t)(W[k] >> 16);
                be[4 * k + 2] = (uint8_t)(W[k] >> 8); be[4 * k + 3] = (uint8_t)W[k];
            }
            rsx_tex_layout tl;
            rsx_texture_layout_pitched(v->fmt, 4u, 1u, 16u, &tl);
            rsx_texture_decode(want, 16u, be, 4u, 1u, &tl, 0);
            const uint8_t* got = m + (size_t)i * 1024u + (size_t)r * 256u;
            s_rg_vrows++;
            if (memcmp(got, want, 16)) {
                s_rg_vbad++;
                static int n = 0; if (n++ < 16)
                    fprintf(stderr, "[RPTVER] MISMATCH plan %u row %u (mode %u, report #%u): composed "
                                    "%02X%02X%02X%02X %02X%02X%02X%02X %02X%02X%02X%02X %02X%02X%02X%02X, the exact"
                                    " path's texels %02X%02X%02X%02X %02X%02X%02X%02X %02X%02X%02X%02X %02X%02X%02X%02X%c",
                            v->id, r, w->mode, w->seq,
                            got[0], got[1], got[2], got[3], got[4], got[5], got[6], got[7],
                            got[8], got[9], got[10], got[11], got[12], got[13], got[14], got[15],
                            want[0], want[1], want[2], want[3], want[4], want[5], want[6], want[7],
                            want[8], want[9], want[10], want[11], want[12], want[13], want[14], want[15], 10);
            }
            if (w->mode != 2) {                          /* the composed value word, back from its texel */
                const uint32_t t = (uint32_t)got[8] | ((uint32_t)got[9] << 8) | ((uint32_t)got[10] << 16) |
                                   ((uint32_t)got[11] << 24);
                rsx_report_verify_gpu_value(w->seq, (t << 16) | (t >> 16));
            }
        }
    }
    D3D12_RANGE wr = {0, 0};
    s_rg_vrb->lpVtbl->Unmap(s_rg_vrb, 0, &wr);
    if (++s_rg_vlists % 120u == 1u || s_rg_vbad) {
        static unsigned long long last_bad = ~0ull;
        if (s_rg_vlists % 120u == 1u || s_rg_vbad != last_bad) {
            unsigned long long dc = 0, db = 0;
            rsx_report_verify_counts(&dc, &db);
            fprintf(stderr, "[RPTVER] %llu lists with composes (%llu in all): %llu composes, %llu rows compared with the exact path's"
                            " texels, %llu differ, %llu not comparable, %llu not read back; delivered values compared"
                            " with the GPU's %llu, %llu differ; bugs %llu%c",
                    s_rg_vlists, s_rg_lists, s_rg_n, s_rg_vrows, s_rg_vbad, s_rg_vunk, s_rg_vskip, dc, db, s_rg_bug, 10);
            last_bad = s_rg_vbad;
        }
    }
}

void rsx_d3d12_snapshot_copy(ID3D12GraphicsCommandList* cl,
                             ID3D12Resource* dst, D3D12_RESOURCE_STATES* dst_state,
                             ID3D12Resource* src, D3D12_RESOURCE_STATES src_state)
{
    barrier(cl, src, src_state, D3D12_RESOURCE_STATE_COPY_SOURCE);
    barrier(cl, dst, *dst_state, D3D12_RESOURCE_STATE_COPY_DEST);
    cl->lpVtbl->CopyResource(cl, dst, src);
    barrier(cl, dst, D3D12_RESOURCE_STATE_COPY_DEST, D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE);
    barrier(cl, src, D3D12_RESOURCE_STATE_COPY_SOURCE, src_state);
    *dst_state = D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE;
}
#else
typedef int rsx_d3d12_report_not_built;   /* D3D12 only: an empty unit elsewhere */
#endif /* _WIN32 */
