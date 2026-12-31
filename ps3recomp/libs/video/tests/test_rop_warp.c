/*
 * ps3recomp - the RSX ROP rules of libs/video/rsx_rop.h on a real D3D12 device
 * (WARP), against the hardware rules written out here independently
 * (docs/GROUND_TRUTH.md 5.1).
 *
 * Every case builds its pipelines exactly as the backend does --
 * rsx_rop_make_plan (guest state -> key + epilogue variant),
 * rsx_rop_apply_epilogue on a decompiler-shaped pixel shader,
 * rsx_rop_fill_blend / rsx_rop_fill_ds for the PSO, a second draw for
 * a signed blend's negative pass -- renders over a known destination, reads
 * the target back and compares every texel:
 *   W0  (no device) every toggle off: the blend description is the old
 *       backend's, field for field
 *   W1  ADD_SIGNED (0xF006F006, ONE/ONE): all 256 destination x 256 source
 *       codes per channel, exact; the old mapping (FUNC_ADD) for contrast
 *   W2  ADD_SIGNED with SRC_ALPHA / ONE_MINUS_SRC_ALPHA (the title's sites
 *       0x2EC8F4 and 0x4274B0): the factors are ignored, exact
 *   W3  REVERSE_SUBTRACT_SIGNED (0xF005), exact
 *   W4  two overlapping primitives in one draw (-5 then +3): exact wherever
 *       no intermediate sum saturates (the documented approximation)
 *   W5  SET_BLEND_ENABLE_MRT 0x3 / 0x9 / 0x8 on four targets; the old mirror
 *   W6  XRGB targets (ROP_XRGB=1): DST_ALPHA reads 1, the X byte 0 / 255
 *   W7  no blending on an fp32 target
 *   W8  CONSTANT_COLOR / ONE_MINUS_CONSTANT_ALPHA through
 *       D3D12_BLEND_ALPHA_FACTOR (skipped when the device lacks it)
 *   W9  the 8-bit source rounding before an alpha blend (ROP_ROUND8), exact;
 *       the unrounded source for contrast
 *   W10 a signed draw under a stencil-writing state (EQUAL 0, INCR): exact,
 *       the stencil incremented once (rsx_rop_fill_ds: N does the stencil ops)
 *   W11 depth LESS without writes against an equal stored depth: nothing drawn
 *   W12 depth LESS with writes: exact, the depth written
 *   W13 depth NOT_EQUAL with writes: exact
 *       (W10-W13 also run the first version's rule -- N relaxed LESS ->
 *       LESS_EQUAL always, no stencil ops -- for contrast: W10, W11, W13 differ)
 *   WD  (no device) rsx_rop_fill_ds field by field
 *
 * Windows only. From external/ps3recomp:
 *   clang-cl /nologo /O2 -I libs/video libs/video/tests/test_rop_warp.c d3d12.lib dxgi.lib dxguid.lib
 *            d3dcompiler.lib /Fe:T/trw.exe && T/trw.exe
 */
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef _CRT_SECURE_NO_WARNINGS
#define _CRT_SECURE_NO_WARNINGS
#endif
#include <windows.h>
#include <d3d12.h>
#include <dxgi1_4.h>
#include <d3dcompiler.h>
#include <math.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "rsx_rop.h"
#pragma comment(lib, "d3d12.lib")
#pragma comment(lib, "dxgi.lib")
#pragma comment(lib, "d3dcompiler.lib")
#pragma comment(lib, "dxguid.lib")

static int s_fail, s_pass, s_skip;
#define CHECK(c, ...) do { if (c) s_pass++; else { s_fail++; printf("[FAIL] " __VA_ARGS__); printf("\n"); } } while (0)

static ID3D12Device* s_dev;
static ID3D12CommandQueue* s_q;
static ID3D12CommandAllocator* s_al;
static ID3D12GraphicsCommandList* s_cl;
static ID3D12Fence* s_fence;
static UINT64 s_fv;
static HANDLE s_ev;
static ID3D12RootSignature* s_rs;
static ID3DBlob* s_vs;
static ID3D12DescriptorHeap* s_rtv_heap;
static UINT s_rtv_inc;

#define REL(p) do { if (p) { (p)->lpVtbl->Release(p); (p) = NULL; } } while (0)

static void submit_wait(void)
{
    s_cl->lpVtbl->Close(s_cl);
    ID3D12CommandList* l[1] = { (ID3D12CommandList*)s_cl };
    s_q->lpVtbl->ExecuteCommandLists(s_q, 1, l);
    s_q->lpVtbl->Signal(s_q, s_fence, ++s_fv);
    if (s_fence->lpVtbl->GetCompletedValue(s_fence) < s_fv) {
        s_fence->lpVtbl->SetEventOnCompletion(s_fence, s_fv, s_ev);
        WaitForSingleObject(s_ev, INFINITE);
    }
    s_al->lpVtbl->Reset(s_al);
    s_cl->lpVtbl->Reset(s_cl, s_al, NULL);
}

static void barrier(ID3D12Resource* r, D3D12_RESOURCE_STATES a, D3D12_RESOURCE_STATES b)
{
    D3D12_RESOURCE_BARRIER br;
    memset(&br, 0, sizeof br);
    br.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
    br.Transition.pResource = r;
    br.Transition.Subresource = D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES;
    br.Transition.StateBefore = a; br.Transition.StateAfter = b;
    s_cl->lpVtbl->ResourceBarrier(s_cl, 1, &br);
}

static ID3D12Resource* buffer(D3D12_HEAP_TYPE type, UINT64 size, D3D12_RESOURCE_STATES st)
{
    D3D12_HEAP_PROPERTIES hp; memset(&hp, 0, sizeof hp); hp.Type = type;
    D3D12_RESOURCE_DESC bd; memset(&bd, 0, sizeof bd);
    bd.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER; bd.Width = size; bd.Height = 1; bd.DepthOrArraySize = 1;
    bd.MipLevels = 1; bd.SampleDesc.Count = 1; bd.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
    ID3D12Resource* r = NULL;
    if (FAILED(s_dev->lpVtbl->CreateCommittedResource(s_dev, &hp, D3D12_HEAP_FLAG_NONE, &bd, st, NULL,
                                                      &IID_ID3D12Resource, (void**)&r))) return NULL;
    return r;
}

/* A render target of w x h texels of bpp bytes, filled from init (tight rows),
 * left in RENDER_TARGET; its RTV in slot. */
typedef struct { ID3D12Resource* rt; DXGI_FORMAT fmt; UINT w, h, bpp; D3D12_CPU_DESCRIPTOR_HANDLE rtv; } Tgt;

static int target(Tgt* t, DXGI_FORMAT fmt, UINT w, UINT h, UINT bpp, int slot, const void* init)
{
    memset(t, 0, sizeof *t);
    t->fmt = fmt; t->w = w; t->h = h; t->bpp = bpp;
    D3D12_HEAP_PROPERTIES hp; memset(&hp, 0, sizeof hp); hp.Type = D3D12_HEAP_TYPE_DEFAULT;
    D3D12_RESOURCE_DESC td; memset(&td, 0, sizeof td);
    td.Dimension = D3D12_RESOURCE_DIMENSION_TEXTURE2D; td.Width = w; td.Height = h; td.DepthOrArraySize = 1;
    td.MipLevels = 1; td.Format = fmt; td.SampleDesc.Count = 1; td.Flags = D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET;
    if (FAILED(s_dev->lpVtbl->CreateCommittedResource(s_dev, &hp, D3D12_HEAP_FLAG_NONE, &td,
            D3D12_RESOURCE_STATE_COPY_DEST, NULL, &IID_ID3D12Resource, (void**)&t->rt))) return 0;
    D3D12_CPU_DESCRIPTOR_HANDLE h0;
    s_rtv_heap->lpVtbl->GetCPUDescriptorHandleForHeapStart(s_rtv_heap, &h0);
    t->rtv.ptr = h0.ptr + (SIZE_T)slot * s_rtv_inc;
    s_dev->lpVtbl->CreateRenderTargetView(s_dev, t->rt, NULL, t->rtv);
    const UINT pitch = (w * bpp + 255u) & ~255u;
    ID3D12Resource* up = buffer(D3D12_HEAP_TYPE_UPLOAD, (UINT64)pitch * h, D3D12_RESOURCE_STATE_GENERIC_READ);
    if (!up) return 0;
    unsigned char* p = NULL;
    up->lpVtbl->Map(up, 0, NULL, (void**)&p);
    for (UINT y = 0; y < h; y++) memcpy(p + (size_t)y * pitch, (const unsigned char*)init + (size_t)y * w * bpp, w * bpp);
    up->lpVtbl->Unmap(up, 0, NULL);
    D3D12_TEXTURE_COPY_LOCATION dst, src;
    memset(&dst, 0, sizeof dst); memset(&src, 0, sizeof src);
    dst.pResource = t->rt; dst.Type = D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX;
    src.pResource = up; src.Type = D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT;
    src.PlacedFootprint.Footprint.Format = fmt; src.PlacedFootprint.Footprint.Width = w;
    src.PlacedFootprint.Footprint.Height = h; src.PlacedFootprint.Footprint.Depth = 1;
    src.PlacedFootprint.Footprint.RowPitch = pitch;
    s_cl->lpVtbl->CopyTextureRegion(s_cl, &dst, 0, 0, 0, &src, NULL);
    barrier(t->rt, D3D12_RESOURCE_STATE_COPY_DEST, D3D12_RESOURCE_STATE_RENDER_TARGET);
    submit_wait();
    up->lpVtbl->Release(up);
    return 1;
}

static void readback(Tgt* t, void* out)
{
    const UINT pitch = (t->w * t->bpp + 255u) & ~255u;
    ID3D12Resource* rb = buffer(D3D12_HEAP_TYPE_READBACK, (UINT64)pitch * t->h, D3D12_RESOURCE_STATE_COPY_DEST);
    barrier(t->rt, D3D12_RESOURCE_STATE_RENDER_TARGET, D3D12_RESOURCE_STATE_COPY_SOURCE);
    D3D12_TEXTURE_COPY_LOCATION dst, src;
    memset(&dst, 0, sizeof dst); memset(&src, 0, sizeof src);
    src.pResource = t->rt; src.Type = D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX;
    dst.pResource = rb; dst.Type = D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT;
    dst.PlacedFootprint.Footprint.Format = t->fmt; dst.PlacedFootprint.Footprint.Width = t->w;
    dst.PlacedFootprint.Footprint.Height = t->h; dst.PlacedFootprint.Footprint.Depth = 1;
    dst.PlacedFootprint.Footprint.RowPitch = pitch;
    s_cl->lpVtbl->CopyTextureRegion(s_cl, &dst, 0, 0, 0, &src, NULL);
    barrier(t->rt, D3D12_RESOURCE_STATE_COPY_SOURCE, D3D12_RESOURCE_STATE_RENDER_TARGET);
    submit_wait();
    unsigned char* p = NULL;
    D3D12_RANGE rr = { 0, (SIZE_T)pitch * t->h };
    rb->lpVtbl->Map(rb, 0, &rr, (void**)&p);
    for (UINT y = 0; y < t->h; y++) memcpy((unsigned char*)out + (size_t)y * t->w * t->bpp, p + (size_t)y * pitch, t->w * t->bpp);
    rb->lpVtbl->Unmap(rb, 0, NULL);
    rb->lpVtbl->Release(rb);
}

static ID3DBlob* compile(const char* src, const char* target_profile)
{
    ID3DBlob *b = NULL, *e = NULL;
    HRESULT hr = D3DCompile(src, strlen(src), "rop", NULL, NULL, "main", target_profile, 0, 0, &b, &e);
    if (FAILED(hr)) {
        printf("compile failed: %s\n%s\n", e ? (const char*)e->lpVtbl->GetBufferPointer(e) : "?", src);
        REL(e); return NULL;
    }
    REL(e);
    return b;
}

/* Two full-screen triangles per 6 vertices (SV_PrimitiveID 0, 1, ...). */
static const char s_vs_src[] =
    "struct VSOut { float4 pos : SV_Position; };\n"
    "VSOut main(uint id : SV_VertexID) {\n"
    "    VSOut o; const uint k = id % 3u;\n"
    "    const float2 p = k == 0u ? float2(-1, -1) : (k == 1u ? float2(-1, 3) : float2(3, -1));\n"
    "    o.pos = float4(p, 0.0, 1.0); return o; }\n";   /* depth 0: exact in D24 */

/* A decompiler-shaped program: the tail rsx_rop_apply_epilogue patches. */
static void ps_single(char* out, size_t n, const char* expr)
{
    snprintf(out, n,
        "struct PSInput { float4 position : SV_Position; };\n"
        "float4 main(PSInput input, uint prim : SV_PrimitiveID) : SV_TARGET {\n"
        "    const float x = floor(input.position.x), y = floor(input.position.y);\n"
        "    float4 _o = %s;\n"
        "    return (_o == _o) ? _o : (float4)0;\n}\n", expr);
}
static void ps_mrt4(char* out, size_t n, const char* expr)
{
    snprintf(out, n,
        "struct PSInput { float4 position : SV_Position; };\n"
        "struct PSOutput {\n    float4 t0 : SV_TARGET0;\n    float4 t1 : SV_TARGET1;\n"
        "    float4 t2 : SV_TARGET2;\n    float4 t3 : SV_TARGET3;\n};\n"
        "PSOutput main(PSInput input) {\n"
        "    PSOutput _out;\n"
        "    _out.t0 = %s;\n    _out.t1 = _out.t0;\n    _out.t2 = _out.t0;\n    _out.t3 = _out.t0;\n"
        "    return _out;\n}\n", expr);
}

/* The first version's negative-pass rule (relax LESS/GREATER always, no
 * stencil writes, pass P untouched) -- kept here only as the W10-W13 contrast. */
static void old_fill_ds_pass_n(D3D12_DEPTH_STENCIL_DESC* ds)
{
    ds->DepthWriteMask = D3D12_DEPTH_WRITE_MASK_ZERO;
    if (ds->DepthFunc == D3D12_COMPARISON_FUNC_LESS) ds->DepthFunc = D3D12_COMPARISON_FUNC_LESS_EQUAL;
    else if (ds->DepthFunc == D3D12_COMPARISON_FUNC_GREATER) ds->DepthFunc = D3D12_COMPARISON_FUNC_GREATER_EQUAL;
    ds->StencilWriteMask = 0;
}

/* The backend's pipeline for (key, rop) and this pixel shader; ds = the
 * guest's depth/stencil state (NULL: none bound), old_rule = the contrast. */
static ID3D12PipelineState* pso_ds(const char* ps_src, uint32_t key, uint32_t rop, int nrt, DXGI_FORMAT fmt,
                                   const D3D12_DEPTH_STENCIL_DESC* ds, int old_rule)
{
    static char hlsl[16384];
    snprintf(hlsl, sizeof hlsl, "%s", ps_src);
    if (rop && rsx_rop_apply_epilogue(hlsl, sizeof hlsl, rop) < 0) { printf("epilogue failed\n"); return NULL; }
    ID3DBlob* ps = compile(hlsl, "ps_5_0");
    if (!ps) return NULL;
    D3D12_GRAPHICS_PIPELINE_STATE_DESC pd;
    memset(&pd, 0, sizeof pd);
    pd.pRootSignature = s_rs;
    pd.VS.pShaderBytecode = s_vs->lpVtbl->GetBufferPointer(s_vs); pd.VS.BytecodeLength = s_vs->lpVtbl->GetBufferSize(s_vs);
    pd.PS.pShaderBytecode = ps->lpVtbl->GetBufferPointer(ps); pd.PS.BytecodeLength = ps->lpVtbl->GetBufferSize(ps);
    pd.RasterizerState.FillMode = D3D12_FILL_MODE_SOLID;
    pd.RasterizerState.CullMode = D3D12_CULL_MODE_NONE;
    pd.RasterizerState.DepthClipEnable = TRUE;
    rsx_rop_fill_blend(&pd.BlendState, key, rop, nrt, 0xFFFFu);
    if (ds) {
        pd.DepthStencilState = *ds;
        pd.DSVFormat = DXGI_FORMAT_D24_UNORM_S8_UINT;
    } else {
        pd.DepthStencilState.DepthEnable = FALSE;
        pd.DepthStencilState.DepthFunc = D3D12_COMPARISON_FUNC_LESS;
    }
    if (old_rule) { if (rsx_rop_pass(rop) == 2) old_fill_ds_pass_n(&pd.DepthStencilState); }
    else if (rsx_rop_pass(rop)) rsx_rop_fill_ds(&pd.DepthStencilState, rop);
    pd.SampleMask = UINT_MAX;
    pd.PrimitiveTopologyType = D3D12_PRIMITIVE_TOPOLOGY_TYPE_TRIANGLE;
    pd.NumRenderTargets = (UINT)nrt;
    for (int r = 0; r < nrt; r++) pd.RTVFormats[r] = fmt;
    pd.SampleDesc.Count = 1;
    ID3D12PipelineState* p = NULL;
    HRESULT hr = s_dev->lpVtbl->CreateGraphicsPipelineState(s_dev, &pd, &IID_ID3D12PipelineState, (void**)&p);
    ps->lpVtbl->Release(ps);
    if (FAILED(hr)) { printf("CreateGraphicsPipelineState failed 0x%08lX\n", (unsigned long)hr); return NULL; }
    return p;
}
static ID3D12PipelineState* pso(const char* ps_src, uint32_t key, uint32_t rop, int nrt, DXGI_FORMAT fmt)
{
    return pso_ds(ps_src, key, rop, nrt, fmt, NULL, 0);
}

/* A D24S8 depth/stencil target for W10-W13 (its DSV in s_dsv). */
static ID3D12DescriptorHeap* s_dsv_heap;
static D3D12_CPU_DESCRIPTOR_HANDLE s_dsv;
static ID3D12Resource* zbuffer(UINT w, UINT h, float depth, UINT8 stencil)
{
    D3D12_HEAP_PROPERTIES hp; memset(&hp, 0, sizeof hp); hp.Type = D3D12_HEAP_TYPE_DEFAULT;
    D3D12_RESOURCE_DESC td; memset(&td, 0, sizeof td);
    td.Dimension = D3D12_RESOURCE_DIMENSION_TEXTURE2D; td.Width = w; td.Height = h; td.DepthOrArraySize = 1;
    td.MipLevels = 1; td.Format = DXGI_FORMAT_D24_UNORM_S8_UINT; td.SampleDesc.Count = 1;
    td.Flags = D3D12_RESOURCE_FLAG_ALLOW_DEPTH_STENCIL;
    D3D12_CLEAR_VALUE cv; memset(&cv, 0, sizeof cv);
    cv.Format = DXGI_FORMAT_D24_UNORM_S8_UINT; cv.DepthStencil.Depth = depth; cv.DepthStencil.Stencil = stencil;
    ID3D12Resource* z = NULL;
    if (FAILED(s_dev->lpVtbl->CreateCommittedResource(s_dev, &hp, D3D12_HEAP_FLAG_NONE, &td,
            D3D12_RESOURCE_STATE_DEPTH_WRITE, &cv, &IID_ID3D12Resource, (void**)&z))) return NULL;
    if (!s_dsv_heap) {
        D3D12_DESCRIPTOR_HEAP_DESC hd; memset(&hd, 0, sizeof hd);
        hd.Type = D3D12_DESCRIPTOR_HEAP_TYPE_DSV; hd.NumDescriptors = 1;
        s_dev->lpVtbl->CreateDescriptorHeap(s_dev, &hd, &IID_ID3D12DescriptorHeap, (void**)&s_dsv_heap);
        s_dsv_heap->lpVtbl->GetCPUDescriptorHandleForHeapStart(s_dsv_heap, &s_dsv);
    }
    s_dev->lpVtbl->CreateDepthStencilView(s_dev, z, NULL, s_dsv);
    s_cl->lpVtbl->ClearDepthStencilView(s_cl, s_dsv, D3D12_CLEAR_FLAG_DEPTH | D3D12_CLEAR_FLAG_STENCIL,
                                        depth, stencil, 0, NULL);
    submit_wait();
    return z;
}

/* Draw nverts through the plan's pipelines (two for a signed blend), like
 * the backend's replay; with ds, against the zbuffer in s_dsv. */
static int draw_ds(Tgt* t, int nrt, const char* ps_src, const rsx_rop_plan* pl, const float bf[4], UINT nverts,
                   const D3D12_DEPTH_STENCIL_DESC* ds, int old_rule, UINT sref)
{
    ID3D12PipelineState* p0 = pso_ds(ps_src, pl->key, pl->rop, nrt, t[0].fmt, ds, old_rule);
    ID3D12PipelineState* p1 = rsx_rop_pass(pl->rop) == 1
        ? pso_ds(ps_src, pl->key, rsx_rop_pass_n(pl->rop), nrt, t[0].fmt, ds, old_rule) : NULL;
    if (!p0 || (rsx_rop_pass(pl->rop) == 1 && !p1)) { REL(p0); REL(p1); return 0; }
    D3D12_CPU_DESCRIPTOR_HANDLE rtv[4];
    for (int r = 0; r < nrt; r++) rtv[r] = t[r].rtv;
    D3D12_VIEWPORT vp = { 0.0f, 0.0f, (float)t[0].w, (float)t[0].h, 0.0f, 1.0f };
    D3D12_RECT sc = { 0, 0, (LONG)t[0].w, (LONG)t[0].h };
    s_cl->lpVtbl->SetGraphicsRootSignature(s_cl, s_rs);
    s_cl->lpVtbl->RSSetViewports(s_cl, 1, &vp);
    s_cl->lpVtbl->RSSetScissorRects(s_cl, 1, &sc);
    s_cl->lpVtbl->OMSetRenderTargets(s_cl, (UINT)nrt, rtv, FALSE, ds ? &s_dsv : NULL);
    if (ds) s_cl->lpVtbl->OMSetStencilRef(s_cl, sref);
    if (bf) s_cl->lpVtbl->OMSetBlendFactor(s_cl, bf);
    s_cl->lpVtbl->IASetPrimitiveTopology(s_cl, D3D_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
    s_cl->lpVtbl->SetPipelineState(s_cl, p0);
    s_cl->lpVtbl->DrawInstanced(s_cl, nverts, 1, 0, 0);
    if (p1) {
        s_cl->lpVtbl->SetPipelineState(s_cl, p1);
        s_cl->lpVtbl->DrawInstanced(s_cl, nverts, 1, 0, 0);
    }
    submit_wait();
    REL(p0); REL(p1);
    return 1;
}
static int draw(Tgt* t, int nrt, const char* ps_src, const rsx_rop_plan* pl, const float bf[4], UINT nverts)
{
    return draw_ds(t, nrt, ps_src, pl, bf, nverts, NULL, 0, 0);
}

/* ---- the hardware rules (docs/GROUND_TRUTH.md 5.1), written out here ---- */
static int u8_of(double v) { v = v != v ? 0.0 : v < 0 ? 0 : v > 1 ? 1 : v; return (int)floor(v * 255.0 + 0.5); }
static int s8_of(int u) { return u >= 128 ? u - 256 : u; }
static int clamp8(int v) { return v < 0 ? 0 : v > 255 ? 255 : v; }

static rsx_rop_cfg cfg_new(void)
{
    rsx_rop_cfg c; memset(&c, 0, sizeof c);
    c.mrt = 1; c.sgn = 1; c.f32off = 1; c.round8 = 1;
    return c;
}
static rsx_rop_in in_of(uint32_t en, uint32_t mrt, uint32_t sf, uint32_t df, uint32_t eq, uint32_t fmt)
{
    rsx_rop_in i; i.blend_enable = en; i.blend_enable_mrt = mrt; i.sfactor = sf; i.dfactor = df;
    i.equation = eq; i.surface_format = fmt; return i;
}

#define N 256u
static unsigned char s_init[N * N * 4], s_out[N * N * 4];

static void init_dst_x(unsigned char a_override, int use_a)
{
    for (UINT y = 0; y < N; y++) for (UINT x = 0; x < N; x++) {
        unsigned char* p = &s_init[(y * N + x) * 4];
        p[0] = p[1] = p[2] = (unsigned char)x; p[3] = use_a ? a_override : (unsigned char)x;
    }
}

/* The source codes of the exhaustive pixel shader, per channel and row. */
static int src_code(int ch, int y)
{
    switch (ch) { case 0: return y; case 1: return 255 - y; case 2: return (y * 37) % 256; default: return y; }
}
/* ...slightly off the codes: the rounding to 8 bits is part of the rule */
static const char s_expr_codes[] =
    "(float4(y, 255.0 - y, fmod(y * 37.0, 256.0), y) + float4(0.3, -0.3, 0.2, 0.0)) / 255.0";

/* W1-W3: a signed equation over every (destination, source) code pair. */
static void signed_case(const char* name, uint32_t sf, uint32_t df, uint32_t eq, int sub, const rsx_rop_cfg* cfg,
                        int expect_exact)
{
    char ps[2048];
    ps_single(ps, sizeof ps, s_expr_codes);
    init_dst_x(0, 0);
    Tgt t;
    if (!target(&t, DXGI_FORMAT_R8G8B8A8_UNORM, N, N, 4, 0, s_init)) { CHECK(0, "%s: target", name); return; }
    const rsx_rop_in in = in_of(1, 0, sf, df, eq, RSX_ROP_FMT_A8R8G8B8);
    const rsx_rop_plan pl = rsx_rop_make_plan(&in, cfg);
    if (!draw(&t, 1, ps, &pl, NULL, 3)) { CHECK(0, "%s: draw", name); REL(t.rt); return; }
    readback(&t, s_out);
    int bad = 0, shown = 0;
    for (int y = 0; y < (int)N; y++) for (int x = 0; x < (int)N; x++) for (int c = 0; c < 4; c++) {
        const int u = src_code(c, y);
        const int want = clamp8(sub ? x - s8_of(u) : x + s8_of(u));
        const int got = s_out[((size_t)y * N + (size_t)x) * 4 + (size_t)c];
        if (got != want) { bad++; if (expect_exact && shown++ < 4)
            printf("  %s: dst %d src %d ch %d: got %d, want %d\n", name, x, u, c, got, want); }
    }
    if (expect_exact)
        CHECK(bad == 0, "%s: %d of %u texel channels differ from the RSX rule", name, bad, N * N * 4u);
    else {
        printf("  %s (old mapping): %d of %u texel channels differ from the RSX rule, e.g. dst 128 src 253 -> %d"
               " (RSX 125)\n", name, bad, N * N * 4u, s_out[((size_t)(255 - 253) * N + 128) * 4 + 1]);
        CHECK(bad > 0, "%s: the old mapping should differ", name);
    }
    REL(t.rt);
}

/* W4: two overlapping primitives in one draw: -5 (u8 251) then +3. */
static void overlap_case(void)
{
    char ps[2048];
    ps_single(ps, sizeof ps, "(prim == 0u ? 251.0 : 3.0).xxxx / 255.0");
    init_dst_x(0, 0);
    Tgt t;
    if (!target(&t, DXGI_FORMAT_R8G8B8A8_UNORM, N, 4, 4, 0, s_init)) { CHECK(0, "W4: target"); return; }
    const rsx_rop_cfg c = cfg_new();
    const rsx_rop_in in = in_of(1, 0, 0x00010001, 0x00010001, 0xF006F006, RSX_ROP_FMT_A8R8G8B8);
    const rsx_rop_plan pl = rsx_rop_make_plan(&in, &c);
    if (!draw(&t, 1, ps, &pl, NULL, 6)) { CHECK(0, "W4: draw"); REL(t.rt); return; }
    readback(&t, s_out);
    int bad_in = 0, diff_out = 0;
    for (int x = 0; x < (int)N; x++) {
        const int hw = clamp8(clamp8(x - 5) + 3);                     /* primitive order */
        const int got = s_out[(size_t)x * 4];
        if (x >= 5 && x <= 252) { if (got != hw) bad_in++; }
        else if (got != hw) diff_out++;
    }
    CHECK(bad_in == 0, "W4: %d destinations in [5,252] differ from the primitive-order result", bad_in);
    printf("  W4: outside [5,252] (an intermediate sum saturates) %d of 8 destinations differ -- the"
           " documented two-pass approximation\n", diff_out);
    REL(t.rt);
}

/* W5: per-target blend enables on four targets: dst 128, src 64, ADD ONE/ONE. */
static void mrt_case(uint32_t m, const rsx_rop_cfg* cfg, const char* name, const int want[4])
{
    char ps[2048];
    ps_mrt4(ps, sizeof ps, "(64.0 / 255.0).xxxx");
    static unsigned char init[64 * 4 * 4];
    memset(init, 128, sizeof init);
    Tgt t[4];
    for (int r = 0; r < 4; r++)
        if (!target(&t[r], DXGI_FORMAT_R8G8B8A8_UNORM, 64, 4, 4, r, init)) { CHECK(0, "%s: target", name); return; }
    const rsx_rop_in in = in_of(m & 1u, m & 0xEu, 0x00010001, 0x00010001, 0x80068006, RSX_ROP_FMT_A8R8G8B8);
    const rsx_rop_plan pl = rsx_rop_make_plan(&in, cfg);
    if (!draw(t, 4, ps, &pl, NULL, 3)) { CHECK(0, "%s: draw", name); return; }
    int got[4];
    for (int r = 0; r < 4; r++) { readback(&t[r], s_out); got[r] = s_out[0]; REL(t[r].rt); }
    CHECK(got[0] == want[0] && got[1] == want[1] && got[2] == want[2] && got[3] == want[3],
          "%s: targets %d %d %d %d, want %d %d %d %d", name, got[0], got[1], got[2], got[3],
          want[0], want[1], want[2], want[3]);
}

/* W6: XRGB. dst = (x, x, x, 0x33), src = (200, 100, 50, 153)/255. */
static void xrgb_case(const char* name, uint32_t fmt, uint32_t en, uint32_t sf, uint32_t df, int xrgb,
                      int want_alpha, int mode)
{
    char ps[2048];
    ps_single(ps, sizeof ps, "float4(200.0, 100.0, 50.0, 153.0) / 255.0");
    init_dst_x(0x33, 1);
    Tgt t;
    if (!target(&t, DXGI_FORMAT_R8G8B8A8_UNORM, N, 2, 4, 0, s_init)) { CHECK(0, "%s: target", name); return; }
    rsx_rop_cfg c = cfg_new(); c.xrgb = xrgb;
    const rsx_rop_in in = in_of(en, 0, sf, df, 0x80068006, fmt);
    const rsx_rop_plan pl = rsx_rop_make_plan(&in, &c);
    if (!draw(&t, 1, ps, &pl, NULL, 3)) { CHECK(0, "%s: draw", name); REL(t.rt); return; }
    readback(&t, s_out);
    static const int src[3] = { 200, 100, 50 };
    int bad = 0, abad = 0;
    for (int x = 0; x < (int)N; x++) {
        for (int ch = 0; ch < 3; ch++) {
            int want;
            if (mode == 0) want = x;                                        /* (1-DA)*src + DA*dst, DA = 1 */
            else if (mode == 1) want = (int)floor((src[ch] * 153 + x * (255 - 153)) / 255.0 + 0.5);
            else want = src[ch];                                            /* no blend */
            if (abs(s_out[(size_t)x * 4 + (size_t)ch] - want) > (mode == 1 ? 0 : 0)) bad++;
        }
        if (want_alpha >= 0 && s_out[(size_t)x * 4 + 3] != want_alpha) abad++;
    }
    CHECK(bad == 0 && abad == 0, "%s: %d colour, %d alpha texels wrong (alpha[0]=%d)", name, bad, abad, s_out[3]);
    REL(t.rt);
}

/* W10-W13: a guest depth/stencil state for the signed draw and the marker. */
static D3D12_DEPTH_STENCIL_DESC ds_desc(int depth, D3D12_COMPARISON_FUNC zf, int zwrite, int stencil,
                                        D3D12_COMPARISON_FUNC sf, D3D12_STENCIL_OP pass_op, UINT8 swmask)
{
    D3D12_DEPTH_STENCIL_DESC d; memset(&d, 0, sizeof d);
    d.DepthEnable = depth ? TRUE : FALSE;
    d.DepthWriteMask = zwrite ? D3D12_DEPTH_WRITE_MASK_ALL : D3D12_DEPTH_WRITE_MASK_ZERO;
    d.DepthFunc = zf;
    d.StencilEnable = stencil ? TRUE : FALSE;
    d.StencilReadMask = 0xFF; d.StencilWriteMask = swmask;
    d.FrontFace.StencilFailOp = D3D12_STENCIL_OP_KEEP; d.FrontFace.StencilDepthFailOp = D3D12_STENCIL_OP_KEEP;
    d.FrontFace.StencilPassOp = pass_op; d.FrontFace.StencilFunc = sf;
    d.BackFace = d.FrontFace;
    return d;
}

/* ADD_SIGNED over the W1 code grid (depth 0 everywhere) under ds, against a
 * zbuffer cleared to (zclear, sclear); then, with mark, a plain magenta draw
 * under mark that must cover every texel (it checks what the signed draw left
 * in depth/stencil). Returns the texel channels that differ from the RSX rule
 * (want_drawn: the RSX blends these fragments), or -1. */
static int signed_ds_case(const D3D12_DEPTH_STENCIL_DESC* ds, float zclear, UINT8 sclear, UINT sref, int want_drawn,
                          int old_rule, const D3D12_DEPTH_STENCIL_DESC* mark, UINT mref, int* mark_bad)
{
    char ps[2048];
    ps_single(ps, sizeof ps, s_expr_codes);
    init_dst_x(0, 0);
    Tgt t;
    if (!target(&t, DXGI_FORMAT_R8G8B8A8_UNORM, N, N, 4, 0, s_init)) return -1;
    ID3D12Resource* z = zbuffer(N, N, zclear, sclear);
    if (!z) { REL(t.rt); return -1; }
    const rsx_rop_cfg c = cfg_new();
    const rsx_rop_in in = in_of(1, 0, 0x00010001, 0x00010001, 0xF006F006, RSX_ROP_FMT_A8R8G8B8);
    const rsx_rop_plan pl = rsx_rop_make_plan(&in, &c);
    if (!draw_ds(&t, 1, ps, &pl, NULL, 3, ds, old_rule, sref)) { REL(z); REL(t.rt); return -1; }
    readback(&t, s_out);
    int bad = 0;
    for (int y = 0; y < (int)N; y++) for (int x = 0; x < (int)N; x++) for (int ch = 0; ch < 4; ch++) {
        const int want = want_drawn ? clamp8(x + s8_of(src_code(ch, y))) : x;
        if (s_out[((size_t)y * N + (size_t)x) * 4 + (size_t)ch] != want) bad++;
    }
    if (mark && mark_bad) {
        char pm[1024];
        ps_single(pm, sizeof pm, "float4(1.0, 0.0, 1.0, 1.0)");
        rsx_rop_plan none; memset(&none, 0, sizeof none);
        *mark_bad = -1;
        if (draw_ds(&t, 1, pm, &none, NULL, 3, mark, 0, mref)) {
            readback(&t, s_out);
            *mark_bad = 0;
            for (size_t i = 0; i < (size_t)N * N; i++)
                if (s_out[i * 4] != 255 || s_out[i * 4 + 1] != 0 || s_out[i * 4 + 2] != 255) (*mark_bad)++;
        }
    }
    REL(z); REL(t.rt);
    return bad;
}

/* WD: rsx_rop_fill_ds field by field (no device). */
static void fill_ds_case(void)
{
    const uint32_t rp = RSX_ROP_PASS_P | RSX_ROP_SGN_RGB, rn = rsx_rop_pass_n(rp);
    D3D12_DEPTH_STENCIL_DESC g = ds_desc(1, D3D12_COMPARISON_FUNC_LESS, 1, 1, D3D12_COMPARISON_FUNC_EQUAL,
                                         D3D12_STENCIL_OP_INCR_SAT, 0xFF), d = g;
    rsx_rop_fill_ds(&d, 0);
    CHECK(!memcmp(&d, &g, sizeof d), "WD: no pass leaves the state alone");
    d = g; rsx_rop_fill_ds(&d, RSX_ROP_ROUND8);
    CHECK(!memcmp(&d, &g, sizeof d), "WD: round8 alone leaves the state alone");
    d = g; rsx_rop_fill_ds(&d, rp);
    CHECK(d.StencilWriteMask == 0 && d.DepthWriteMask == D3D12_DEPTH_WRITE_MASK_ALL &&
          d.DepthFunc == D3D12_COMPARISON_FUNC_LESS && d.StencilEnable, "WD: P tests and writes depth, no stencil writes");
    d = g; rsx_rop_fill_ds(&d, rn);
    CHECK(d.StencilWriteMask == 0xFF && d.DepthWriteMask == D3D12_DEPTH_WRITE_MASK_ZERO &&
          d.DepthFunc == D3D12_COMPARISON_FUNC_LESS_EQUAL && d.FrontFace.StencilPassOp == D3D12_STENCIL_OP_INCR_SAT,
          "WD: N does the stencil ops, no depth writes, LESS -> LESS_EQUAL");
    d = ds_desc(1, D3D12_COMPARISON_FUNC_LESS, 0, 0, D3D12_COMPARISON_FUNC_ALWAYS, D3D12_STENCIL_OP_KEEP, 0xFF);
    rsx_rop_fill_ds(&d, rn);
    CHECK(d.DepthFunc == D3D12_COMPARISON_FUNC_LESS, "WD: N without depth writes keeps LESS");
    d = ds_desc(1, D3D12_COMPARISON_FUNC_GREATER, 1, 0, D3D12_COMPARISON_FUNC_ALWAYS, D3D12_STENCIL_OP_KEEP, 0xFF);
    rsx_rop_fill_ds(&d, rn);
    CHECK(d.DepthFunc == D3D12_COMPARISON_FUNC_GREATER_EQUAL, "WD: GREATER -> GREATER_EQUAL");
    d = ds_desc(1, D3D12_COMPARISON_FUNC_NOT_EQUAL, 1, 0, D3D12_COMPARISON_FUNC_ALWAYS, D3D12_STENCIL_OP_KEEP, 0xFF);
    rsx_rop_fill_ds(&d, rn);
    CHECK(d.DepthFunc == D3D12_COMPARISON_FUNC_ALWAYS, "WD: NOT_EQUAL with depth writes -> ALWAYS");
    d = ds_desc(1, D3D12_COMPARISON_FUNC_EQUAL, 1, 0, D3D12_COMPARISON_FUNC_ALWAYS, D3D12_STENCIL_OP_KEEP, 0xFF);
    rsx_rop_fill_ds(&d, rn);
    CHECK(d.DepthFunc == D3D12_COMPARISON_FUNC_EQUAL, "WD: EQUAL kept");
}

/* W0: with every toggle off, rsx_rop_fill_blend builds exactly the blend
 * description the backend built before (RT0 from the key, mirrored to every
 * target, the write masks per target). */
static void legacy_desc_case(void)
{
    static const uint32_t f[] = { 0x0000, 0x0001, 0x0302, 0x0303, 0x0304, 0x0305, 0x0306, 0x0308, 0x8001, 0x8004 };
    static const uint32_t e[] = { 0x8006, 0x8007, 0x800A, 0x800B, 0xF006 };
    rsx_rop_cfg co; memset(&co, 0, sizeof co);
    int bad = 0, n = 0;
    for (int en = 0; en < 2; en++) for (int a = 0; a < 10; a++) for (int b = 0; b < 10; b++)
    for (int q = 0; q < 5; q++) for (int nrt = 1; nrt <= 4; nrt++) {
        const uint32_t sf = f[a] | (f[(a + 1) % 10] << 16), df = f[b] | (f[(b + 3) % 10] << 16);
        const uint32_t eq = e[q] | (e[(q + 2) % 5] << 16), wc = 0x7F3Fu >> (en + q);
        const rsx_rop_in in = in_of((uint32_t)en, 0, sf, df, eq, RSX_ROP_FMT_A8R8G8B8);
        const uint32_t key = rsx_rop_make_plan(&in, &co).key;
        D3D12_BLEND_DESC want, got;
        memset(&want, 0, sizeof want); memset(&got, 0, sizeof got);
        D3D12_RENDER_TARGET_BLEND_DESC* r0 = &want.RenderTarget[0];   /* the old vp_get_fp_pso code */
        const uint32_t blend = key;
        r0->BlendEnable    = (blend & 1) ? TRUE : FALSE;
        r0->SrcBlend       = (blend & 1) ? (D3D12_BLEND)((blend >> 1)  & 0x1F) : D3D12_BLEND_ONE;
        r0->DestBlend      = (blend & 1) ? (D3D12_BLEND)((blend >> 6)  & 0x1F) : D3D12_BLEND_ZERO;
        r0->BlendOp        = (blend & 1) ? (D3D12_BLEND_OP)((blend >> 21) & 0x7) : D3D12_BLEND_OP_ADD;
        r0->SrcBlendAlpha  = (blend & 1) ? (D3D12_BLEND)((blend >> 11) & 0x1F) : D3D12_BLEND_ONE;
        r0->DestBlendAlpha = (blend & 1) ? (D3D12_BLEND)((blend >> 16) & 0x1F) : D3D12_BLEND_ZERO;
        r0->BlendOpAlpha   = (blend & 1) ? (D3D12_BLEND_OP)((blend >> 24) & 0x7) : D3D12_BLEND_OP_ADD;
        r0->RenderTargetWriteMask = D3D12_COLOR_WRITE_ENABLE_ALL;
        for (int r = 0; r < nrt; r++) want.RenderTarget[r] = want.RenderTarget[0];
        want.IndependentBlendEnable = nrt > 1 ? TRUE : FALSE;
        for (int r = 0; r < nrt; r++) want.RenderTarget[r].RenderTargetWriteMask = (UINT8)((wc >> (4 * r)) & 0xF);
        rsx_rop_fill_blend(&got, key, 0, nrt, wc);
        n++;
        if (memcmp(&want, &got, sizeof want)) { if (bad++ < 3) printf("  W0 sf=%08X df=%08X eq=%08X nrt=%d\n", sf, df, eq, nrt); }
    }
    CHECK(bad == 0, "W0 legacy blend description: %d of %d differ from the old code", bad, n);
}

int main(void)
{
    legacy_desc_case();
    fill_ds_case();
    IDXGIFactory4* fac = NULL; IDXGIAdapter* warp = NULL;
    if (FAILED(CreateDXGIFactory1(&IID_IDXGIFactory4, (void**)&fac)) ||
        FAILED(fac->lpVtbl->EnumWarpAdapter(fac, &IID_IDXGIAdapter, (void**)&warp)) ||
        FAILED(D3D12CreateDevice((IUnknown*)warp, D3D_FEATURE_LEVEL_11_0, &IID_ID3D12Device, (void**)&s_dev))) {
        printf("[FAIL] no WARP D3D12 device\n"); return 1;
    }
    D3D12_COMMAND_QUEUE_DESC qd; memset(&qd, 0, sizeof qd); qd.Type = D3D12_COMMAND_LIST_TYPE_DIRECT;
    s_dev->lpVtbl->CreateCommandQueue(s_dev, &qd, &IID_ID3D12CommandQueue, (void**)&s_q);
    s_dev->lpVtbl->CreateCommandAllocator(s_dev, D3D12_COMMAND_LIST_TYPE_DIRECT, &IID_ID3D12CommandAllocator, (void**)&s_al);
    s_dev->lpVtbl->CreateCommandList(s_dev, 0, D3D12_COMMAND_LIST_TYPE_DIRECT, s_al, NULL,
                                     &IID_ID3D12GraphicsCommandList, (void**)&s_cl);
    s_dev->lpVtbl->CreateFence(s_dev, 0, D3D12_FENCE_FLAG_NONE, &IID_ID3D12Fence, (void**)&s_fence);
    s_ev = CreateEventA(NULL, FALSE, FALSE, NULL);
    D3D12_DESCRIPTOR_HEAP_DESC hd; memset(&hd, 0, sizeof hd);
    hd.Type = D3D12_DESCRIPTOR_HEAP_TYPE_RTV; hd.NumDescriptors = 8;
    s_dev->lpVtbl->CreateDescriptorHeap(s_dev, &hd, &IID_ID3D12DescriptorHeap, (void**)&s_rtv_heap);
    s_rtv_inc = s_dev->lpVtbl->GetDescriptorHandleIncrementSize(s_dev, D3D12_DESCRIPTOR_HEAP_TYPE_RTV);
    {
        D3D12_ROOT_SIGNATURE_DESC rd; memset(&rd, 0, sizeof rd);
        ID3DBlob *sig = NULL, *err = NULL;
        if (FAILED(D3D12SerializeRootSignature(&rd, D3D_ROOT_SIGNATURE_VERSION_1, &sig, &err))) {
            printf("[FAIL] root signature\n"); return 1; }
        s_dev->lpVtbl->CreateRootSignature(s_dev, 0, sig->lpVtbl->GetBufferPointer(sig), sig->lpVtbl->GetBufferSize(sig),
                                           &IID_ID3D12RootSignature, (void**)&s_rs);
        REL(sig); REL(err);
    }
    s_vs = compile(s_vs_src, "vs_5_0");
    if (!s_vs || !s_rs) { printf("[FAIL] setup\n"); return 1; }

    const rsx_rop_cfg cn = cfg_new();
    rsx_rop_cfg co; memset(&co, 0, sizeof co);              /* every toggle off: the old mapping */

    /* W1-W3 */
    signed_case("W1 ADD_SIGNED ONE/ONE", 0x00010001, 0x00010001, 0xF006F006, 0, &cn, 1);
    signed_case("W1 ADD_SIGNED, BLEND_SIGNED=0", 0x00010001, 0x00010001, 0xF006F006, 0, &co, 0);
    signed_case("W2 ADD_SIGNED SRC_ALPHA/1-SRC_ALPHA", 0x03020302, 0x03030303, 0xF006F006, 0, &cn, 1);
    signed_case("W3 REVERSE_SUBTRACT_SIGNED", 0x00010001, 0x00010001, 0xF005F005, 1, &cn, 1);
    /* W4 */
    overlap_case();
    /* W5: target 0 SET_BLEND_ENABLE, MRT 1-3 SET_BLEND_ENABLE_MRT (title values) */
    { const int w9[4] = { 192, 64, 64, 192 }, w8[4] = { 64, 64, 64, 192 }, w3[4] = { 192, 192, 64, 64 },
                w9old[4] = { 192, 192, 192, 192 };
      mrt_case(0x9, &cn, "W5 MRT 0x9", w9);
      mrt_case(0x8, &cn, "W5 MRT 0x8", w8);
      mrt_case(0x3, &cn, "W5 MRT 0x3", w3);
      mrt_case(0x9, &co, "W5 MRT 0x9, BLEND_MRT=0 (old mirror)", w9old); }
    /* W6 */
    xrgb_case("W6 X8R8G8B8_Z 1-DST_ALPHA/DST_ALPHA", RSX_ROP_FMT_X8R8G8B8_Z8R8G8B8, 1, 0x03050305, 0x03040304, 1, 0, 0);
    xrgb_case("W6 X8R8G8B8_O SRC_ALPHA/1-SRC_ALPHA (X kept)", RSX_ROP_FMT_X8R8G8B8_O8R8G8B8, 1, 0x03020302, 0x03030303, 1,
              0x33, 1);
    xrgb_case("W6 X8R8G8B8_O no blend", RSX_ROP_FMT_X8R8G8B8_O8R8G8B8, 0, 0, 0, 1, 255, 2);
    xrgb_case("W6 X8R8G8B8_Z no blend", RSX_ROP_FMT_X8R8G8B8_Z8R8G8B8, 0, 0, 0, 1, 0, 2);
    xrgb_case("W6 A8R8G8B8 no blend keeps the shader alpha", RSX_ROP_FMT_A8R8G8B8, 0, 0, 0, 1, 153, 2);
    /* W7: fp32 */
    {
        char ps[1024];
        ps_single(ps, sizeof ps, "(0.25).xxxx");
        static float init[64 * 4];
        for (int i = 0; i < 64 * 4; i++) init[i] = 0.5f;
        for (int pass = 0; pass < 2; pass++) {
            Tgt t;
            if (!target(&t, DXGI_FORMAT_R32G32B32A32_FLOAT, 64, 1, 16, 0, init)) { CHECK(0, "W7 target"); break; }
            const rsx_rop_in in = in_of(1, 0, 0x00010001, 0x00010001, 0x80068006, RSX_ROP_FMT_F_W32Z32Y32X32);
            const rsx_rop_plan pl = rsx_rop_make_plan(&in, pass ? &co : &cn);
            static float out[64 * 4];
            if (draw(&t, 1, ps, &pl, NULL, 3)) readback(&t, out);
            if (!pass) CHECK(out[0] == 0.25f && out[255] == 0.25f, "W7 fp32: not blended (%g)", (double)out[0]);
            else CHECK(out[0] == 0.75f, "W7 fp32, BLEND_F32=0: blended (%g)", (double)out[0]);
            REL(t.rt);
        }
    }
    /* W8: CONSTANT_COLOR / ONE_MINUS_CONSTANT_ALPHA, K = 0xCC336699 = (0.2, 0.4, 0.6, 0.8) */
    {
        D3D12_FEATURE_DATA_D3D12_OPTIONS13 o13; memset(&o13, 0, sizeof o13);
        const int af = SUCCEEDED(s_dev->lpVtbl->CheckFeatureSupport(s_dev, D3D12_FEATURE_D3D12_OPTIONS13, &o13, sizeof o13))
                       && o13.AlphaBlendFactorSupported;
        printf("  W8: D3D12_BLEND_ALPHA_FACTOR %s on this device\n", af ? "supported" : "NOT supported");
        for (int pass = 0; pass < 2; pass++) {
            if (!pass && !af) { s_skip++; printf("[SKIP] W8 with ALPHA_FACTOR\n"); continue; }
            char ps[1024];
            ps_single(ps, sizeof ps, "(1.0).xxxx");
            init_dst_x(0, 0);
            Tgt t;
            if (!target(&t, DXGI_FORMAT_R8G8B8A8_UNORM, N, 2, 4, 0, s_init)) { CHECK(0, "W8 target"); break; }
            rsx_rop_cfg c = cfg_new(); c.alpha_factor = !pass;
            const rsx_rop_in in = in_of(1, 0, 0x00018001, 0x00008004, 0x80068006, RSX_ROP_FMT_A8R8G8B8);
            const rsx_rop_plan pl = rsx_rop_make_plan(&in, &c);
            float k[4];
            const int ca = 1, cc = 1;
            rsx_rop_blend_constant(0xCC336699u, 0, RSX_ROP_FMT_A8R8G8B8, 0, ca && !cc && !c.alpha_factor, k);
            if (!draw(&t, 1, ps, &pl, k, 3)) { CHECK(0, "W8 draw"); REL(t.rt); break; }
            readback(&t, s_out);
            static const int kc[3] = { 0x33, 0x66, 0x99 };
            int bad = 0;
            for (int x = 0; x < (int)N; x++) for (int ch = 0; ch < 3; ch++) {
                const int want = (int)floor(kc[ch] + x * (255 - 0xCC) / 255.0 + 0.5);
                if (abs(s_out[(size_t)x * 4 + (size_t)ch] - want) > 1) bad++;
            }
            if (!pass) CHECK(bad == 0 && (pl.notes & RSX_ROP_NOTE_KCONFLICT) == 0,
                             "W8 ALPHA_FACTOR: %d texel channels off by more than 1", bad);
            else { printf("  W8 without ALPHA_FACTOR (old): %d of %u texel channels wrong (noted: %s)\n", bad, N * 3u,
                          (pl.notes & RSX_ROP_NOTE_KCONFLICT) ? "yes" : "no");
                   CHECK(bad > 0 && (pl.notes & RSX_ROP_NOTE_KCONFLICT), "W8 old path differs and is noted"); }
            REL(t.rt);
        }
    }
    /* W9a: the round8 epilogue itself, read back exactly through an fp32
     * target: every export becomes floor(x * 255 + 0.5) / 255 (x = code +
     * 0.45 -> code, code + 0.55 -> code + 1, 255.3 -> 255, -0.2 -> 0). */
    {
        char ps[1024];
        ps_single(ps, sizeof ps, "float4(x + 0.45, x + 0.55, x * 1.5 - 64.2, 255.3) / 255.0");
        static float init[N * 4];
        memset(init, 0, sizeof init);
        Tgt t;
        if (target(&t, DXGI_FORMAT_R32G32B32A32_FLOAT, N, 1, 16, 0, init)) {
            rsx_rop_plan pl; memset(&pl, 0, sizeof pl);
            pl.rop = RSX_ROP_ROUND8;                      /* no blend: the epilogue alone */
            static float out[N * 4];
            int bad = 0;
            if (draw(&t, 1, ps, &pl, NULL, 3)) {
                readback(&t, out);
                for (int x = 0; x < (int)N; x++) {
                    const double in4[4] = { x + 0.45, x + 0.55, x * 1.5 - 64.2, 255.3 };
                    for (int ch = 0; ch < 4; ch++) {
                        const int code = u8_of(in4[ch] / 255.0);
                        if (fabs(out[x * 4 + ch] - code / 255.0) > 1e-6) bad++;
                    }
                }
            } else bad = -1;
            CHECK(bad == 0, "W9a round8 epilogue: %d of %u exports not on the 8-bit code", bad, N * 4u);
            REL(t.rt);
        } else CHECK(0, "W9a target");
    }
    /* W9b: SRC_ALPHA / ONE_MINUS_SRC_ALPHA on an 8-bit target with the source
     * just off the codes. The RSX blends the rounded operands; how the device
     * rounds the blend itself is its own (WARP: within 1 of the exact rule) --
     * the case reports both and checks +-1 and that round8 never hurts. */
    {
        char ps[1024];
        ps_single(ps, sizeof ps, "float4((y + 0.45).xxx, fmod(y * 7.0, 256.0) + 0.45) / 255.0");
        int exact[2] = { 0, 0 }, off1[2] = { 0, 0 };
        static unsigned char keep[N * N * 4];
        for (int pass = 0; pass < 2; pass++) {
            init_dst_x(0, 0);
            Tgt t;
            if (!target(&t, DXGI_FORMAT_R8G8B8A8_UNORM, N, N, 4, 0, s_init)) { CHECK(0, "W9b target"); break; }
            rsx_rop_cfg c = cfg_new(); c.round8 = !pass;
            const rsx_rop_in in = in_of(1, 0, 0x03020302, 0x03030303, 0x80068006, RSX_ROP_FMT_A8R8G8B8);
            const rsx_rop_plan pl = rsx_rop_make_plan(&in, &c);
            if (!draw(&t, 1, ps, &pl, NULL, 3)) { CHECK(0, "W9b draw"); REL(t.rt); break; }
            readback(&t, pass ? s_out : keep);
            const unsigned char* o = pass ? s_out : keep;
            for (int y = 0; y < (int)N; y++) for (int x = 0; x < (int)N; x++) {
                const int u = u8_of((y + 0.45) / 255.0), a = u8_of((((y * 7) % 256) + 0.45) / 255.0);
                const int want = (int)floor((u * a + x * (255 - a)) / 255.0 + 0.5);
                const int d = abs((int)o[((size_t)y * N + (size_t)x) * 4] - want);
                if (d == 0) exact[pass]++; else if (d == 1) off1[pass]++;
            }
            REL(t.rt);
        }
        const int tot = (int)(N * N);
        printf("  W9b alpha blend vs the exact 8-bit rule: round8 %d exact, %d off by 1, %d worse;"
               " unrounded source %d exact, %d off by 1, %d worse; identical outputs: %s\n",
               exact[0], off1[0], tot - exact[0] - off1[0], exact[1], off1[1], tot - exact[1] - off1[1],
               memcmp(keep, s_out, sizeof keep) ? "no" : "yes (this device rounds the source to the target first)");
        CHECK(exact[0] + off1[0] == tot, "W9b round8: every texel within 1 of the rule");
        CHECK(exact[0] >= exact[1], "W9b round8 is never further from the rule than the unrounded source");
    }
    /* W10-W13: the signed draw's two passes under depth/stencil states
     * (rsx_rop_fill_ds); the first version's rule for contrast. */
    {
        const D3D12_DEPTH_STENCIL_DESC st = ds_desc(0, D3D12_COMPARISON_FUNC_ALWAYS, 0, 1, D3D12_COMPARISON_FUNC_EQUAL,
                                                    D3D12_STENCIL_OP_INCR_SAT, 0xFF);
        const D3D12_DEPTH_STENCIL_DESC st_mark = ds_desc(0, D3D12_COMPARISON_FUNC_ALWAYS, 0, 1,
                                                         D3D12_COMPARISON_FUNC_EQUAL, D3D12_STENCIL_OP_KEEP, 0);
        const D3D12_DEPTH_STENCIL_DESC z_less_ro = ds_desc(1, D3D12_COMPARISON_FUNC_LESS, 0, 0,
                                                           D3D12_COMPARISON_FUNC_ALWAYS, D3D12_STENCIL_OP_KEEP, 0);
        const D3D12_DEPTH_STENCIL_DESC z_less_w = ds_desc(1, D3D12_COMPARISON_FUNC_LESS, 1, 0,
                                                          D3D12_COMPARISON_FUNC_ALWAYS, D3D12_STENCIL_OP_KEEP, 0);
        const D3D12_DEPTH_STENCIL_DESC z_ne_w = ds_desc(1, D3D12_COMPARISON_FUNC_NOT_EQUAL, 1, 0,
                                                        D3D12_COMPARISON_FUNC_ALWAYS, D3D12_STENCIL_OP_KEEP, 0);
        const D3D12_DEPTH_STENCIL_DESC z_mark = ds_desc(1, D3D12_COMPARISON_FUNC_EQUAL, 0, 0,
                                                        D3D12_COMPARISON_FUNC_ALWAYS, D3D12_STENCIL_OP_KEEP, 0);
        int mk = 0, mko = 0;
        int b = signed_ds_case(&st, 1.0f, 0, 0, 1, 0, &st_mark, 1, &mk);
        CHECK(b == 0 && mk == 0, "W10 stencil EQUAL 0 / INCR: %d channels off the rule, %d texels with stencil != 1",
              b, mk);
        int bo = signed_ds_case(&st, 1.0f, 0, 0, 1, 1, &st_mark, 1, &mko);
        printf("  W10 first-version rule: %d channels off the rule (the negative pass tested the incremented"
               " stencil), %d texels with stencil != 1\n", bo, mko);
        CHECK(bo > 0, "W10 contrast: the first version's rule should differ");
        b = signed_ds_case(&z_less_ro, 0.0f, 0, 0, 0, 0, NULL, 0, NULL);
        CHECK(b == 0, "W11 LESS, no depth writes, stored depth equal: %d channels changed (none should)", b);
        bo = signed_ds_case(&z_less_ro, 0.0f, 0, 0, 0, 1, NULL, 0, NULL);
        printf("  W11 first-version rule: %d channels changed (its negative pass tested LESS_EQUAL)\n", bo);
        CHECK(bo > 0, "W11 contrast: the first version's rule should differ");
        b = signed_ds_case(&z_less_w, 1.0f, 0, 0, 1, 0, &z_mark, 0, &mk);
        CHECK(b == 0 && mk == 0, "W12 LESS with depth writes: %d channels off the rule, %d texels with depth != 0", b, mk);
        b = signed_ds_case(&z_ne_w, 1.0f, 0, 0, 1, 0, &z_mark, 0, &mk);
        CHECK(b == 0 && mk == 0, "W13 NOT_EQUAL with depth writes: %d channels off the rule, %d texels with depth != 0",
              b, mk);
        bo = signed_ds_case(&z_ne_w, 1.0f, 0, 0, 1, 1, NULL, 0, NULL);
        printf("  W13 first-version rule: %d channels off the rule (its negative pass failed NOT_EQUAL)\n", bo);
        CHECK(bo > 0, "W13 contrast: the first version's rule should differ");
    }

    printf("test_rop_warp: %d passed, %d failed, %d skipped\n", s_pass, s_fail, s_skip);
    return s_fail ? 1 : 0;
}
