/*
 * ps3recomp - video-out gamma: state and the D3D12 present pass.
 * See rsx_videoout_gamma.h for the semantics, the evidence and the switches.
 */
#include "rsx_videoout_gamma.h"

#include <stdio.h>
#include <stdlib.h>

/* The accepted value, as float bits: written by the title's thread
 * (cellVideoOutSetGamma), read by the render thread. An aligned 32-bit
 * store/load is atomic on every host this builds for. */
static volatile uint32_t s_gamma_bits = 0x3F800000u;   /* 1.0f */

void rsx_videoout_gamma_set(float gamma)
{
    uint32_t b;
    memcpy(&b, &gamma, sizeof b);
    s_gamma_bits = b;
}

float rsx_videoout_gamma_get(void)
{
    uint32_t b = s_gamma_bits;
    float g;
    memcpy(&g, &b, sizeof g);
    return g;
}

int rsx_videoout_gamma_mode(void)
{
    static int mode = -1;
    if (mode < 0) {
        const char* v = getenv("VIDEOOUT_GAMMA");
        int ok = 1;
        mode = rsx_vog_parse_mode(v, &ok);
        if (!ok)
            fprintf(stderr, "[videoout-gamma] VIDEOOUT_GAMMA=%s is not 0, 1 or inv: "
                            "using 1 (out = in^(1/gamma))\n", v);
    }
    return mode;
}

const char* rsx_videoout_gamma_mode_name(int mode)
{
#if !defined(_WIN32) || defined(RSX_VOG_NO_D3D12)
    /* Only the D3D12 backend has the present pass: say so, do not imply it. */
    if (mode != RSX_VOG_OFF) return "NOT applied (this build has no D3D12 present pass)";
#endif
    switch (mode) {
    case RSX_VOG_OFF: return "off (VIDEOOUT_GAMMA=0)";
    case RSX_VOG_INV: return "out = in^gamma (VIDEOOUT_GAMMA=inv)";
    default:          return "out = in^(1/gamma)";
    }
}

/* The PC brightness (settings store row "brightness", latched by the backend
 * at its render point): the exponent is divided by it. 1.0 = the PS3's
 * transfer, bit for bit (the division is skipped). */
static volatile uint32_t s_bright_bits = 0x3F800000u;   /* 1.0f */

void rsx_videoout_gamma_set_brightness(float b)
{
    if (!(b >= 0.25f && b <= 4.0f)) b = 1.0f;
    uint32_t u;
    memcpy(&u, &b, sizeof u);
    s_bright_bits = u;
}

float rsx_videoout_gamma_brightness(void)
{
    uint32_t u = s_bright_bits;
    float b;
    memcpy(&b, &u, sizeof b);
    return b;
}

float rsx_videoout_gamma_exponent_now(float* gamma_used)
{
    static int forced = -1;
    static float force = 1.0f;
    if (forced < 0) {
        const char* v = getenv("VIDEOOUT_GAMMA_FORCE");
        forced = 0;
        if (v && *v) {
            char* end = NULL;
            double d = strtod(v, &end);
            if (end != v && d > 0.0 && d < 16.0) {
                forced = 1; force = (float)d;
                fprintf(stderr, "[videoout-gamma] VIDEOOUT_GAMMA_FORCE=%g overrides the "
                                "title's gamma\n", d);
            } else
                fprintf(stderr, "[videoout-gamma] VIDEOOUT_GAMMA_FORCE=%s ignored: "
                                "expected a number in (0, 16)\n", v);
        }
    }
    float g = forced ? force : rsx_videoout_gamma_get();
    if (gamma_used) *gamma_used = g;
    const float e = rsx_vog_exponent(g, rsx_videoout_gamma_mode());
    const float b = rsx_videoout_gamma_brightness();
    return b == 1.0f ? e : e / b;
}

/* RSX_VOG_NO_D3D12: the state above only (the host unit test). */
#if defined(_WIN32) && !defined(RSX_VOG_NO_D3D12)

#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <windows.h>
#include <limits.h>
#include <d3d12.h>
#include <d3dcompiler.h>
/* This file calls D3DCompile, D3D12SerializeRootSignature and the IID_*
 * GUIDs itself; say so here rather than relying on rsx_d3d12_backend.c's
 * pragmas being linked in alongside it. */
#pragma comment(lib, "d3d12.lib")
#pragma comment(lib, "d3dcompiler.lib")
#pragma comment(lib, "dxguid.lib")

/* Full-screen triangle; the pixel shader reads the copy of the backbuffer at
 * its own pixel (Load: no filtering, no sampler) and applies the transfer to
 * RGB. saturate() keeps pow's domain [0,1]; pow(0, e) = 0 for e > 0. */
static const char s_vog_vs[] =
    "float4 main(uint id : SV_VertexID) : SV_Position {\n"
    "    float2 uv = float2((id << 1) & 2, id & 2);\n"
    "    return float4(uv * float2(2, -2) + float2(-1, 1), 0, 1);\n"
    "}\n";
static const char s_vog_ps[] =
    "Texture2D<float4> src : register(t0);\n"
    "cbuffer C : register(b0) { float e; };\n"
    "float4 main(float4 p : SV_Position) : SV_Target {\n"
    "    float4 c = src.Load(int3(p.xy, 0));\n"
    "    return float4(pow(saturate(c.rgb), e), c.a);\n"
    "}\n";

static struct {
    int                   failed;     /* set once, logged once: no silent skip */
    ID3D12RootSignature*  rs;
    ID3D12PipelineState*  pso;
    ID3D12DescriptorHeap* heap;       /* 1 SRV, shader-visible */
    ID3D12Resource*       tmp;        /* copy of the backbuffer */
    UINT                  tw, th;
    D3D12_RESOURCE_STATES tst;
    ID3D12Resource*       retired[4]; /* old copies, possibly still in flight */
    int                   nretired;
    uint32_t              last_e_bits;
    int                   logged;
} s_vog = { 0 };

static void vog_fail(const char* what, HRESULT hr)
{
    s_vog.failed = 1;
    fprintf(stderr, "[videoout-gamma] ERROR: %s failed (0x%08lX): the video-out gamma "
                    "is NOT applied from here on\n", what, (unsigned long)hr);
}

static int vog_init(ID3D12Device* dev)
{
    ID3DBlob *vs = NULL, *ps = NULL, *err = NULL, *sig = NULL;
    HRESULT hr = D3DCompile(s_vog_vs, sizeof s_vog_vs - 1, "vog_vs", NULL, NULL,
                            "main", "vs_5_0", 0, 0, &vs, &err);
    if (FAILED(hr)) {
        fprintf(stderr, "[videoout-gamma] VS: %s\n",
                err ? (const char*)err->lpVtbl->GetBufferPointer(err) : "?");
        if (err) err->lpVtbl->Release(err);
        vog_fail("D3DCompile(vs)", hr); return 0;
    }
    hr = D3DCompile(s_vog_ps, sizeof s_vog_ps - 1, "vog_ps", NULL, NULL,
                    "main", "ps_5_0", 0, 0, &ps, &err);
    if (FAILED(hr)) {
        fprintf(stderr, "[videoout-gamma] PS: %s\n",
                err ? (const char*)err->lpVtbl->GetBufferPointer(err) : "?");
        if (err) err->lpVtbl->Release(err);
        vs->lpVtbl->Release(vs);
        vog_fail("D3DCompile(ps)", hr); return 0;
    }

    D3D12_DESCRIPTOR_RANGE range = {0};
    range.RangeType = D3D12_DESCRIPTOR_RANGE_TYPE_SRV;
    range.NumDescriptors = 1;
    range.BaseShaderRegister = 0;
    range.OffsetInDescriptorsFromTableStart = 0;
    D3D12_ROOT_PARAMETER rp[2];
    memset(rp, 0, sizeof rp);
    rp[0].ParameterType = D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE;
    rp[0].DescriptorTable.NumDescriptorRanges = 1;
    rp[0].DescriptorTable.pDescriptorRanges = &range;
    rp[0].ShaderVisibility = D3D12_SHADER_VISIBILITY_PIXEL;
    rp[1].ParameterType = D3D12_ROOT_PARAMETER_TYPE_32BIT_CONSTANTS;
    rp[1].Constants.ShaderRegister = 0;
    rp[1].Constants.Num32BitValues = 1;
    rp[1].ShaderVisibility = D3D12_SHADER_VISIBILITY_PIXEL;
    D3D12_ROOT_SIGNATURE_DESC rd = {0};
    rd.NumParameters = 2;
    rd.pParameters = rp;
    rd.Flags = D3D12_ROOT_SIGNATURE_FLAG_NONE;
    hr = D3D12SerializeRootSignature(&rd, D3D_ROOT_SIGNATURE_VERSION_1, &sig, &err);
    if (FAILED(hr)) {
        if (err) err->lpVtbl->Release(err);
        vs->lpVtbl->Release(vs); ps->lpVtbl->Release(ps);
        vog_fail("D3D12SerializeRootSignature", hr); return 0;
    }
    hr = dev->lpVtbl->CreateRootSignature(dev, 0, sig->lpVtbl->GetBufferPointer(sig),
                                          sig->lpVtbl->GetBufferSize(sig),
                                          &IID_ID3D12RootSignature, (void**)&s_vog.rs);
    sig->lpVtbl->Release(sig);
    if (FAILED(hr)) {
        vs->lpVtbl->Release(vs); ps->lpVtbl->Release(ps);
        vog_fail("CreateRootSignature", hr); return 0;
    }

    D3D12_GRAPHICS_PIPELINE_STATE_DESC pd;
    memset(&pd, 0, sizeof pd);
    pd.pRootSignature = s_vog.rs;
    pd.VS.pShaderBytecode = vs->lpVtbl->GetBufferPointer(vs);
    pd.VS.BytecodeLength  = vs->lpVtbl->GetBufferSize(vs);
    pd.PS.pShaderBytecode = ps->lpVtbl->GetBufferPointer(ps);
    pd.PS.BytecodeLength  = ps->lpVtbl->GetBufferSize(ps);
    pd.RasterizerState.FillMode = D3D12_FILL_MODE_SOLID;
    pd.RasterizerState.CullMode = D3D12_CULL_MODE_NONE;
    pd.RasterizerState.DepthClipEnable = TRUE;
    pd.BlendState.RenderTarget[0].RenderTargetWriteMask = D3D12_COLOR_WRITE_ENABLE_ALL;
    pd.SampleMask = UINT_MAX;
    pd.PrimitiveTopologyType = D3D12_PRIMITIVE_TOPOLOGY_TYPE_TRIANGLE;
    pd.NumRenderTargets = 1;
    pd.RTVFormats[0] = DXGI_FORMAT_R8G8B8A8_UNORM;   /* the swap chain's format */
    pd.DSVFormat = DXGI_FORMAT_UNKNOWN;
    pd.SampleDesc.Count = 1;
    hr = dev->lpVtbl->CreateGraphicsPipelineState(dev, &pd, &IID_ID3D12PipelineState,
                                                  (void**)&s_vog.pso);
    vs->lpVtbl->Release(vs); ps->lpVtbl->Release(ps);
    if (FAILED(hr)) { vog_fail("CreateGraphicsPipelineState", hr); return 0; }

    D3D12_DESCRIPTOR_HEAP_DESC hd = {0};
    hd.Type = D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV;
    hd.NumDescriptors = 1;
    hd.Flags = D3D12_DESCRIPTOR_HEAP_FLAG_SHADER_VISIBLE;
    hr = dev->lpVtbl->CreateDescriptorHeap(dev, &hd, &IID_ID3D12DescriptorHeap,
                                           (void**)&s_vog.heap);
    if (FAILED(hr)) { vog_fail("CreateDescriptorHeap", hr); return 0; }
    return 1;
}

/* The backbuffer copy, w x h, with its SRV. A size change keeps the old copy
 * alive (a frame in flight may still read it) and makes a new one. */
static int vog_ensure_tmp(ID3D12Device* dev, UINT w, UINT h)
{
    if (s_vog.tmp && s_vog.tw == w && s_vog.th == h) return 1;
    if (s_vog.tmp) {
        if (s_vog.nretired >= (int)(sizeof s_vog.retired / sizeof s_vog.retired[0])) {
            vog_fail("backbuffer size changed too often", E_FAIL); return 0;
        }
        s_vog.retired[s_vog.nretired++] = s_vog.tmp;
        s_vog.tmp = NULL;
    }
    D3D12_HEAP_PROPERTIES hp = {0};
    hp.Type = D3D12_HEAP_TYPE_DEFAULT;
    D3D12_RESOURCE_DESC td = {0};
    td.Dimension = D3D12_RESOURCE_DIMENSION_TEXTURE2D;
    td.Width = w; td.Height = h;
    td.DepthOrArraySize = 1; td.MipLevels = 1;
    td.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
    td.SampleDesc.Count = 1;
    td.Layout = D3D12_TEXTURE_LAYOUT_UNKNOWN;
    HRESULT hr = dev->lpVtbl->CreateCommittedResource(dev, &hp, D3D12_HEAP_FLAG_NONE, &td,
                                                      D3D12_RESOURCE_STATE_COPY_DEST, NULL,
                                                      &IID_ID3D12Resource, (void**)&s_vog.tmp);
    if (FAILED(hr)) { s_vog.tmp = NULL; vog_fail("CreateCommittedResource(copy)", hr); return 0; }
    s_vog.tw = w; s_vog.th = h;
    s_vog.tst = D3D12_RESOURCE_STATE_COPY_DEST;

    D3D12_SHADER_RESOURCE_VIEW_DESC sd;
    memset(&sd, 0, sizeof sd);
    sd.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
    sd.ViewDimension = D3D12_SRV_DIMENSION_TEXTURE2D;
    sd.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
    sd.Texture2D.MipLevels = 1;
    D3D12_CPU_DESCRIPTOR_HANDLE ch;
    s_vog.heap->lpVtbl->GetCPUDescriptorHandleForHeapStart(s_vog.heap, &ch);
    dev->lpVtbl->CreateShaderResourceView(dev, s_vog.tmp, &sd, ch);
    return 1;
}

/* Called by the D3D12 backend once per PRESENTED frame, after every copy of
 * the backbuffer the title can read (display write-through, screen copy) and
 * before the dump readback and the Present. The backbuffer is in
 * RENDER_TARGET on entry and is left there; the command list's root
 * signature, PSO, descriptor heaps and render targets are changed. */
void rsx_videoout_gamma_d3d12(ID3D12Device* dev, ID3D12GraphicsCommandList* cl,
                              ID3D12Resource* bb, D3D12_CPU_DESCRIPTOR_HANDLE rtv,
                              UINT w, UINT h)
{
    float g = 1.0f;
    float e = rsx_videoout_gamma_exponent_now(&g);
    uint32_t eb;
    memcpy(&eb, &e, sizeof eb);
    if (!s_vog.logged || eb != s_vog.last_e_bits) {   /* first frame, then each change */
        const float pb = rsx_videoout_gamma_brightness();
        char bs[48] = "";
        if (pb != 1.0f) snprintf(bs, sizeof bs, ", PC brightness %.2f", (double)pb);
        fprintf(stderr, "[videoout-gamma] gamma %.6g -> exponent %.6g, %s%s%s\n",
                (double)g, (double)e, rsx_videoout_gamma_mode_name(rsx_videoout_gamma_mode()), bs,
                e == 1.0f ? " (identity: no pass)" : "");
        s_vog.last_e_bits = eb;
        s_vog.logged = 1;
    }
    if (e == 1.0f || s_vog.failed || !dev || !cl || !bb || !w || !h) return;
    if (!s_vog.pso && !vog_init(dev)) return;
    if (!vog_ensure_tmp(dev, w, h)) return;

    D3D12_RESOURCE_BARRIER b[2];
    memset(b, 0, sizeof b);
    b[0].Type = b[1].Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
    b[0].Transition.pResource   = bb;
    b[0].Transition.Subresource = D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES;
    b[0].Transition.StateBefore = D3D12_RESOURCE_STATE_RENDER_TARGET;
    b[0].Transition.StateAfter  = D3D12_RESOURCE_STATE_COPY_SOURCE;
    b[1].Transition.pResource   = s_vog.tmp;
    b[1].Transition.Subresource = D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES;
    b[1].Transition.StateBefore = s_vog.tst;
    b[1].Transition.StateAfter  = D3D12_RESOURCE_STATE_COPY_DEST;
    cl->lpVtbl->ResourceBarrier(cl, s_vog.tst == D3D12_RESOURCE_STATE_COPY_DEST ? 1 : 2, b);
    cl->lpVtbl->CopyResource(cl, s_vog.tmp, bb);
    b[0].Transition.StateBefore = D3D12_RESOURCE_STATE_COPY_SOURCE;
    b[0].Transition.StateAfter  = D3D12_RESOURCE_STATE_RENDER_TARGET;
    b[1].Transition.StateBefore = D3D12_RESOURCE_STATE_COPY_DEST;
    b[1].Transition.StateAfter  = D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE;
    cl->lpVtbl->ResourceBarrier(cl, 2, b);
    s_vog.tst = D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE;

    D3D12_GPU_DESCRIPTOR_HANDLE gh;
    s_vog.heap->lpVtbl->GetGPUDescriptorHandleForHeapStart(s_vog.heap, &gh);
    cl->lpVtbl->SetDescriptorHeaps(cl, 1, &s_vog.heap);
    cl->lpVtbl->SetGraphicsRootSignature(cl, s_vog.rs);
    cl->lpVtbl->SetPipelineState(cl, s_vog.pso);
    cl->lpVtbl->SetGraphicsRootDescriptorTable(cl, 0, gh);
    cl->lpVtbl->SetGraphicsRoot32BitConstants(cl, 1, 1, &e, 0);
    D3D12_VIEWPORT vp = { 0.0f, 0.0f, (float)w, (float)h, 0.0f, 1.0f };
    D3D12_RECT sc = { 0, 0, (LONG)w, (LONG)h };
    cl->lpVtbl->RSSetViewports(cl, 1, &vp);
    cl->lpVtbl->RSSetScissorRects(cl, 1, &sc);
    cl->lpVtbl->OMSetRenderTargets(cl, 1, &rtv, FALSE, NULL);
    cl->lpVtbl->IASetPrimitiveTopology(cl, D3D_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
    cl->lpVtbl->DrawInstanced(cl, 3, 1, 0, 0);
}

#endif /* _WIN32 && !RSX_VOG_NO_D3D12 */
