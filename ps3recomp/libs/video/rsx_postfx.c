/*
 * ps3recomp - PC post-processing: the D3D12 passes (anti-aliasing "Fast" and
 * the contrast-adaptive sharpen). See rsx_postfx.h. Written for this project;
 * no shader code is vendored.
 *
 * One root signature (3 SRVs: the source, the scene copy, the finished
 * frame; 8 root constants; a linear / clamp static sampler) and one pixel
 * shader compiled per (filter, mask) on first use, so nothing exists until a
 * setting asks for a pass. A full-screen triangle per pass.
 */
#include "rsx_postfx.h"

#ifdef _WIN32

#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <windows.h>
#include <limits.h>
#include <stdio.h>
#include <string.h>
#include <d3d12.h>
#include <d3dcompiler.h>
#pragma comment(lib, "d3d12.lib")
#pragma comment(lib, "d3dcompiler.lib")
#pragma comment(lib, "dxguid.lib")

static const char s_pfx_vs[] =
    "float4 main(uint id : SV_VertexID) : SV_Position {\n"
    "    float2 uv = float2((id << 1) & 2, id & 2);\n"
    "    return float4(uv * float2(2, -2) + float2(-1, 1), 0, 1);\n"
    "}\n";

/* PFX_KIND 1: the anti-aliasing "Fast" (FXAA-class).
 *   1. luma of the centre and its 4 neighbours; a pixel whose local contrast
 *      is below max(1/16, 1/8 of the brightest) is not an edge: kept as is;
 *   2. the 4 corners: a sub-pixel factor from how far the centre is from its
 *      neighbourhood's weighted mean (smoothstep, squared, at most 3/4);
 *   3. the edge's direction from the second differences across rows
 *      (horizontal edge) and across columns (vertical edge), and its side:
 *      the neighbour across it with the larger step;
 *   4. starting on the boundary between the centre and that neighbour, walk
 *      both ways along the edge with bilinear taps (each the mean of the pair
 *      straddling it) until the pair's luma leaves the start's by a quarter of
 *      the step: the edge's ends (up to 10 taps a side, 23.5 px);
 *   5. the nearer end, if the luma turns there the way the centre lies, gives
 *      the coverage of a straight edge: blend across it by 1/2 - d / length;
 *      the larger of that and the sub-pixel factor is the offset of one
 *      bilinear tap across the edge.
 * PFX_KIND 2: the sharpen (CAS-like): rsx_pfx_cas_px in rsx_postfx.h, per channel.
 * PFX_MASK 1: keep the finished frame's pixel where it differs from the scene. */
static const char s_pfx_ps[] =
    "Texture2D<float4> t_src   : register(t0);\n"
    "Texture2D<float4> t_scene : register(t1);\n"
    "Texture2D<float4> t_final : register(t2);\n"
    "SamplerState s_lin : register(s0);\n"
    "cbuffer K : register(b0) { float2 rcp_size; float sharp; uint flags; int2 size; int2 pad_; };\n"
    "float4 ld(int2 p) { return t_src.Load(int3(clamp(p, int2(0, 0), size - 1), 0)); }\n"
    "float luma(float3 c) { return dot(c, float3(0.299, 0.587, 0.114)); }\n"
    "float luma_at(float2 uv) { return luma(t_src.SampleLevel(s_lin, uv, 0).rgb); }\n"
    "#if PFX_KIND == 1\n"
    "static const float k_step[10] = { 1.0, 1.0, 1.0, 1.0, 1.5, 2.0, 2.0, 2.0, 4.0, 8.0 };\n"
    "float3 filter(int2 p, float2 uv) {\n"
    "    const float3 cM = ld(p).rgb;\n"
    "    const float lM = luma(cM);\n"
    "    const float lN = luma(ld(p + int2(0, -1)).rgb), lS = luma(ld(p + int2(0, 1)).rgb);\n"
    "    const float lW = luma(ld(p + int2(-1, 0)).rgb), lE = luma(ld(p + int2(1, 0)).rgb);\n"
    "    const float lo = min(lM, min(min(lN, lS), min(lW, lE)));\n"
    "    const float hi = max(lM, max(max(lN, lS), max(lW, lE)));\n"
    "    const float range = hi - lo;\n"
    "    if (range < max(1.0 / 16.0, hi * (1.0 / 8.0))) return cM;\n"
    "    const float lNW = luma(ld(p + int2(-1, -1)).rgb), lNE = luma(ld(p + int2(1, -1)).rgb);\n"
    "    const float lSW = luma(ld(p + int2(-1, 1)).rgb), lSE = luma(ld(p + int2(1, 1)).rgb);\n"
    "    float sub = saturate(abs((2.0 * (lN + lS + lW + lE) + (lNW + lNE + lSW + lSE)) / 12.0 - lM) / range);\n"
    "    sub = sub * sub * (3.0 - 2.0 * sub);\n"
    "    const float sub_blend = sub * sub * 0.75;\n"
    "    const float eh = abs(lNW + lSW - 2.0 * lW) + 2.0 * abs(lN + lS - 2.0 * lM) + abs(lNE + lSE - 2.0 * lE);\n"
    "    const float ev = abs(lNW + lNE - 2.0 * lN) + 2.0 * abs(lW + lE - 2.0 * lM) + abs(lSW + lSE - 2.0 * lS);\n"
    "    const bool horz = eh >= ev;\n"
    "    const float l1 = horz ? lN : lW, l2 = horz ? lS : lE;\n"
    "    const float g1 = abs(l1 - lM), g2 = abs(l2 - lM);\n"
    "    const float g_end = 0.25 * max(g1, g2);\n"
    "    float across = horz ? rcp_size.y : rcp_size.x;\n"
    "    float l_pair = 0.5 * (l2 + lM);\n"
    "    if (g1 >= g2) { across = -across; l_pair = 0.5 * (l1 + lM); }\n"
    "    float2 uv0 = uv, along = float2(0.0, rcp_size.y);\n"
    "    if (horz) { uv0.y += 0.5 * across; along = float2(rcp_size.x, 0.0); }\n"
    "    else uv0.x += 0.5 * across;\n"
    "    float2 ua = uv0 - along, ub = uv0 + along;\n"
    "    float ea = luma_at(ua) - l_pair, eb = luma_at(ub) - l_pair;\n"
    "    bool da = abs(ea) >= g_end, db = abs(eb) >= g_end;\n"
    "    [loop] for (int i = 1; i < 10 && !(da && db); i++) {\n"
    "        if (!da) { ua -= along * k_step[i]; ea = luma_at(ua) - l_pair; da = abs(ea) >= g_end; }\n"
    "        if (!db) { ub += along * k_step[i]; eb = luma_at(ub) - l_pair; db = abs(eb) >= g_end; }\n"
    "    }\n"
    "    const float dist_a = horz ? uv.x - ua.x : uv.y - ua.y;\n"
    "    const float dist_b = horz ? ub.x - uv.x : ub.y - uv.y;\n"
    "    const bool a_near = dist_a < dist_b;\n"
    "    const bool turns = ((a_near ? ea : eb) < 0.0) != (lM < l_pair);\n"
    "    const float edge_blend = turns ? 0.5 - min(dist_a, dist_b) / (dist_a + dist_b) : 0.0;\n"
    "    const float blend = max(edge_blend, sub_blend);\n"
    "    float2 uvf = uv;\n"
    "    if (horz) uvf.y += blend * across; else uvf.x += blend * across;\n"
    "    return t_src.SampleLevel(s_lin, uvf, 0).rgb;\n"
    "}\n"
    "#else\n"
    "float3 filter(int2 p, float2 uv) {\n"
    "    const float3 c = ld(p).rgb;\n"
    "    const float3 n = ld(p + int2(0, -1)).rgb, s = ld(p + int2(0, 1)).rgb;\n"
    "    const float3 w = ld(p + int2(-1, 0)).rgb, e = ld(p + int2(1, 0)).rgb;\n"
    "    const float3 mn = min(min(min(n, s), min(w, e)), c);\n"
    "    const float3 mx = max(max(max(n, s), max(w, e)), c);\n"
    "    const float3 amt = sqrt(saturate(min(mn, 1.0 - mx) / max(mx, 1.0 / 65536.0)));\n"
    "    const float3 wt = -amt * (saturate(sharp) * 0.2);\n"
    "    return saturate((c + wt * (n + s + w + e)) / (1.0 + 4.0 * wt));\n"
    "}\n"
    "#endif\n"
    "float4 main(float4 pos : SV_Position) : SV_Target {\n"
    "    const int2 p = int2(pos.xy);\n"
    "    const float2 uv = (float2(p) + 0.5) * rcp_size;\n"
    "#if PFX_MASK\n"
    "    const float4 f = t_final.Load(int3(p, 0));\n"
    "    if (any(f.rgb != t_scene.Load(int3(p, 0)).rgb))\n"
    "        return (flags & 1u) ? float4(lerp(f.rgb, float3(1.0, 0.0, 1.0), 0.5), f.a) : f;\n"
    "    return float4(filter(p, uv), f.a);\n"
    "#else\n"
    "    return float4(filter(p, uv), ld(p).a);\n"
    "#endif\n"
    "}\n";

#define PFX_PSO_MAX 8
#define PFX_HEAP_N  96   /* a ring of 3-descriptor tables: a frame uses <= 2 passes and waits for the GPU */

static struct {
    int failed;
    int artlog;          /* RSX_RES_ARTLOG=1: an [RSARTIFACT] line per pipeline */
    ID3D12RootSignature* rs;
    ID3DBlob* vs;
    ID3DBlob* ps[2][2];  /* [kind - 1][mask] */
    struct { int kind, mask; DXGI_FORMAT f; ID3D12PipelineState* pso; } pso[PFX_PSO_MAX];
    int npso;
    ID3D12DescriptorHeap* heap;
    UINT inc, next;
} s_pfx_gpu;

static void pfx_fail(const char* what, HRESULT hr)
{
    if (!s_pfx_gpu.failed)
        fprintf(stderr, "[postfx] ERROR: %s failed (0x%08lX): anti-aliasing / sharpening are NOT applied from "
                        "here on\n", what, (unsigned long)hr);
    s_pfx_gpu.failed = 1;
}

static int pfx_init(ID3D12Device* dev)
{
    const char* a = getenv("RSX_RES_ARTLOG");
    s_pfx_gpu.artlog = a && *a == '1';
    ID3DBlob* err = NULL; ID3DBlob* sig = NULL;
    HRESULT hr = D3DCompile(s_pfx_vs, sizeof s_pfx_vs - 1, "rsx_pfx_vs", NULL, NULL, "main", "vs_5_0", 0, 0,
                            &s_pfx_gpu.vs, &err);
    if (FAILED(hr)) { if (err) err->lpVtbl->Release(err); pfx_fail("D3DCompile(vs)", hr); return 0; }
    D3D12_DESCRIPTOR_RANGE range;
    memset(&range, 0, sizeof range);
    range.RangeType = D3D12_DESCRIPTOR_RANGE_TYPE_SRV;
    range.NumDescriptors = 3;
    D3D12_ROOT_PARAMETER rp[2];
    memset(rp, 0, sizeof rp);
    rp[0].ParameterType = D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE;
    rp[0].DescriptorTable.NumDescriptorRanges = 1;
    rp[0].DescriptorTable.pDescriptorRanges = &range;
    rp[0].ShaderVisibility = D3D12_SHADER_VISIBILITY_PIXEL;
    rp[1].ParameterType = D3D12_ROOT_PARAMETER_TYPE_32BIT_CONSTANTS;
    rp[1].Constants.Num32BitValues = 8;
    rp[1].ShaderVisibility = D3D12_SHADER_VISIBILITY_PIXEL;
    D3D12_STATIC_SAMPLER_DESC ss;
    memset(&ss, 0, sizeof ss);
    ss.Filter = D3D12_FILTER_MIN_MAG_MIP_LINEAR;
    ss.AddressU = ss.AddressV = ss.AddressW = D3D12_TEXTURE_ADDRESS_MODE_CLAMP;
    ss.MaxLOD = 0.0f;
    ss.ComparisonFunc = D3D12_COMPARISON_FUNC_NEVER;
    ss.ShaderVisibility = D3D12_SHADER_VISIBILITY_PIXEL;
    D3D12_ROOT_SIGNATURE_DESC rd;
    memset(&rd, 0, sizeof rd);
    rd.NumParameters = 2; rd.pParameters = rp;
    rd.NumStaticSamplers = 1; rd.pStaticSamplers = &ss;
    hr = D3D12SerializeRootSignature(&rd, D3D_ROOT_SIGNATURE_VERSION_1, &sig, &err);
    if (FAILED(hr)) { if (err) err->lpVtbl->Release(err); pfx_fail("D3D12SerializeRootSignature", hr); return 0; }
    hr = dev->lpVtbl->CreateRootSignature(dev, 0, sig->lpVtbl->GetBufferPointer(sig), sig->lpVtbl->GetBufferSize(sig),
                                          &IID_ID3D12RootSignature, (void**)&s_pfx_gpu.rs);
    sig->lpVtbl->Release(sig);
    if (FAILED(hr)) { pfx_fail("CreateRootSignature", hr); return 0; }
    D3D12_DESCRIPTOR_HEAP_DESC hd;
    memset(&hd, 0, sizeof hd);
    hd.Type = D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV;
    hd.NumDescriptors = PFX_HEAP_N;
    hd.Flags = D3D12_DESCRIPTOR_HEAP_FLAG_SHADER_VISIBLE;
    hr = dev->lpVtbl->CreateDescriptorHeap(dev, &hd, &IID_ID3D12DescriptorHeap, (void**)&s_pfx_gpu.heap);
    if (FAILED(hr)) { pfx_fail("CreateDescriptorHeap", hr); return 0; }
    s_pfx_gpu.inc = dev->lpVtbl->GetDescriptorHandleIncrementSize(dev, D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV);
    return 1;
}

static ID3DBlob* pfx_ps(int kind, int mask)
{
    ID3DBlob** slot = &s_pfx_gpu.ps[kind - 1][mask ? 1 : 0];
    if (*slot) return *slot;
    char k[4], m[4];
    snprintf(k, sizeof k, "%d", kind);
    snprintf(m, sizeof m, "%d", mask ? 1 : 0);
    const D3D_SHADER_MACRO defs[] = { { "PFX_KIND", k }, { "PFX_MASK", m }, { NULL, NULL } };
    ID3DBlob* err = NULL;
    const HRESULT hr = D3DCompile(s_pfx_ps, sizeof s_pfx_ps - 1, kind == RSX_PFX_FXAA ? "rsx_pfx_aa" : "rsx_pfx_sharpen",
                                  defs, NULL, "main", "ps_5_0", D3DCOMPILE_OPTIMIZATION_LEVEL3, 0, slot, &err);
    if (FAILED(hr)) {
        fprintf(stderr, "[postfx] pixel shader %d/%d: %s\n", kind, mask,
                err ? (const char*)err->lpVtbl->GetBufferPointer(err) : "?");
        if (err) err->lpVtbl->Release(err);
        *slot = NULL;
        pfx_fail("D3DCompile(ps)", hr);
        return NULL;
    }
    if (err) err->lpVtbl->Release(err);
    return *slot;
}

static ID3D12PipelineState* pfx_pso(ID3D12Device* dev, int kind, int mask, DXGI_FORMAT f)
{
    for (int i = 0; i < s_pfx_gpu.npso; i++)
        if (s_pfx_gpu.pso[i].kind == kind && s_pfx_gpu.pso[i].mask == mask && s_pfx_gpu.pso[i].f == f)
            return s_pfx_gpu.pso[i].pso;
    if (s_pfx_gpu.npso >= PFX_PSO_MAX) return NULL;
    ID3DBlob* ps = pfx_ps(kind, mask);
    if (!ps) return NULL;
    D3D12_GRAPHICS_PIPELINE_STATE_DESC pd;
    memset(&pd, 0, sizeof pd);
    pd.pRootSignature = s_pfx_gpu.rs;
    pd.VS.pShaderBytecode = s_pfx_gpu.vs->lpVtbl->GetBufferPointer(s_pfx_gpu.vs);
    pd.VS.BytecodeLength  = s_pfx_gpu.vs->lpVtbl->GetBufferSize(s_pfx_gpu.vs);
    pd.PS.pShaderBytecode = ps->lpVtbl->GetBufferPointer(ps);
    pd.PS.BytecodeLength  = ps->lpVtbl->GetBufferSize(ps);
    pd.RasterizerState.FillMode = D3D12_FILL_MODE_SOLID;
    pd.RasterizerState.CullMode = D3D12_CULL_MODE_NONE;
    pd.RasterizerState.DepthClipEnable = TRUE;
    pd.BlendState.RenderTarget[0].RenderTargetWriteMask = D3D12_COLOR_WRITE_ENABLE_ALL;
    pd.SampleMask = UINT_MAX;
    pd.PrimitiveTopologyType = D3D12_PRIMITIVE_TOPOLOGY_TYPE_TRIANGLE;
    pd.NumRenderTargets = 1;
    pd.RTVFormats[0] = f;
    pd.DSVFormat = DXGI_FORMAT_UNKNOWN;
    pd.SampleDesc.Count = 1;
    ID3D12PipelineState* p = NULL;
    const HRESULT hr = dev->lpVtbl->CreateGraphicsPipelineState(dev, &pd, &IID_ID3D12PipelineState, (void**)&p);
    if (FAILED(hr) || !p) { pfx_fail("CreateGraphicsPipelineState", hr); return NULL; }
    s_pfx_gpu.pso[s_pfx_gpu.npso].kind = kind; s_pfx_gpu.pso[s_pfx_gpu.npso].mask = mask;
    s_pfx_gpu.pso[s_pfx_gpu.npso].f = f; s_pfx_gpu.pso[s_pfx_gpu.npso].pso = p;
    s_pfx_gpu.npso++;
    fprintf(stderr, "[postfx] pipeline %s%s for format %u (%u-byte pixel shader)\n",
            kind == RSX_PFX_FXAA ? "anti-aliasing" : "sharpen", mask ? " + HUD mask" : "", (unsigned)f,
            (unsigned)ps->lpVtbl->GetBufferSize(ps));
    if (s_pfx_gpu.artlog)
        fprintf(stderr, "[RSARTIFACT] postfx-pso kind=%d mask=%d fmt=%u ps=%u\n", kind, mask, (unsigned)f,
                (unsigned)ps->lpVtbl->GetBufferSize(ps));
    return p;
}

int rsx_pfx_pipelines(void) { return s_pfx_gpu.npso; }
int rsx_pfx_failed(void) { return s_pfx_gpu.failed; }

int rsx_pfx_pass(ID3D12Device* dev, ID3D12GraphicsCommandList* cl, int kind, ID3D12Resource* src,
                 ID3D12Resource* scene, ID3D12Resource* final_, DXGI_FORMAT fmt, unsigned w, unsigned h,
                 D3D12_CPU_DESCRIPTOR_HANDLE rtv, DXGI_FORMAT dfmt, float sharpen, int maskvis)
{
    if (s_pfx_gpu.failed || !dev || !cl || !src || !w || !h || (kind != RSX_PFX_FXAA && kind != RSX_PFX_CAS))
        return 0;
    if (!s_pfx_gpu.rs && !pfx_init(dev)) return 0;
    const int mask = scene && final_;
    ID3D12PipelineState* pso = pfx_pso(dev, kind, mask, dfmt);
    if (!pso) return 0;
    const UINT slot = (s_pfx_gpu.next++ % (PFX_HEAP_N / 3)) * 3;
    D3D12_CPU_DESCRIPTOR_HANDLE ch; D3D12_GPU_DESCRIPTOR_HANDLE gh;
    s_pfx_gpu.heap->lpVtbl->GetCPUDescriptorHandleForHeapStart(s_pfx_gpu.heap, &ch);
    s_pfx_gpu.heap->lpVtbl->GetGPUDescriptorHandleForHeapStart(s_pfx_gpu.heap, &gh);
    ch.ptr += (SIZE_T)slot * s_pfx_gpu.inc; gh.ptr += (UINT64)slot * s_pfx_gpu.inc;
    D3D12_SHADER_RESOURCE_VIEW_DESC sd;
    memset(&sd, 0, sizeof sd);
    sd.Format = fmt;
    sd.ViewDimension = D3D12_SRV_DIMENSION_TEXTURE2D;
    sd.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
    sd.Texture2D.MipLevels = 1;
    ID3D12Resource* views[3] = { src, mask ? scene : NULL, mask ? final_ : NULL };   /* NULL: a null view */
    for (int i = 0; i < 3; i++) {
        D3D12_CPU_DESCRIPTOR_HANDLE c = ch;
        c.ptr += (SIZE_T)i * s_pfx_gpu.inc;
        dev->lpVtbl->CreateShaderResourceView(dev, views[i], &sd, c);
    }
    struct { float rx, ry, sharp; UINT flags; INT w, h, p0, p1; } k;
    k.rx = 1.0f / (float)w; k.ry = 1.0f / (float)h;
    k.sharp = sharpen < 0.0f ? 0.0f : (sharpen > 1.0f ? 1.0f : sharpen);
    k.flags = maskvis ? 1u : 0u;
    k.w = (INT)w; k.h = (INT)h; k.p0 = k.p1 = 0;

    cl->lpVtbl->SetDescriptorHeaps(cl, 1, &s_pfx_gpu.heap);
    cl->lpVtbl->SetGraphicsRootSignature(cl, s_pfx_gpu.rs);
    cl->lpVtbl->SetPipelineState(cl, pso);
    cl->lpVtbl->SetGraphicsRootDescriptorTable(cl, 0, gh);
    cl->lpVtbl->SetGraphicsRoot32BitConstants(cl, 1, 8, &k, 0);
    D3D12_VIEWPORT vp = { 0.0f, 0.0f, (float)w, (float)h, 0.0f, 1.0f };
    D3D12_RECT sc = { 0, 0, (LONG)w, (LONG)h };
    cl->lpVtbl->RSSetViewports(cl, 1, &vp);
    cl->lpVtbl->RSSetScissorRects(cl, 1, &sc);
    cl->lpVtbl->OMSetRenderTargets(cl, 1, &rtv, FALSE, NULL);
    cl->lpVtbl->IASetPrimitiveTopology(cl, D3D_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
    cl->lpVtbl->DrawInstanced(cl, 3, 1, 0, 0);
    return 1;
}

#else
typedef int rsx_postfx_unused;   /* not Windows: no D3D12 passes */
#endif /* _WIN32 */
