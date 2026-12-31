/*
 * ps3recomp - internal resolution scaling: the D3D12 passes. See rsx_res_pass.h.
 */
#include "rsx_res_pass.h"
#include "rsx_upscale.h"

#ifdef _WIN32

#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <windows.h>
#include <limits.h>
#include <math.h>
#include <stdio.h>
#include <string.h>
#include <d3d12.h>
#include <d3dcompiler.h>
#pragma comment(lib, "d3d12.lib")
#pragma comment(lib, "d3dcompiler.lib")
#pragma comment(lib, "dxguid.lib")

/* ---- rsx_rs_blit ------------------------------------------------------------
 * A full-screen triangle; each destination pixel averages an nx x ny grid of
 * bilinear taps spread evenly over its footprint in the source (ratio = source
 * pixels per destination pixel). At an integer ratio k the taps sit on the k x k
 * source texel centres, so it is the exact box; at 1:1 the single tap is the
 * texel centre (the texel itself); growing (ratio < 1) is one bilinear tap. */
static const char s_rb_vs[] =
    "float4 main(uint id : SV_VertexID) : SV_Position {\n"
    "    float2 uv = float2((id << 1) & 2, id & 2);\n"
    "    return float4(uv * float2(2, -2) + float2(-1, 1), 0, 1);\n"
    "}\n";
static const char s_rb_ps[] =
    "Texture2D<float4> t : register(t0);\n"
    "SamplerState s : register(s0);\n"
    "cbuffer K : register(b0) { float2 src_size; float2 ratio; uint nx; uint ny; uint lin; float e; };\n"
    "float4 main(float4 p : SV_Position) : SV_Target {\n"
    "    float2 dp = floor(p.xy);\n"
    "    float4 acc = 0;\n"
    "    [loop] for (uint y = 0; y < ny; y++)\n"
    "    [loop] for (uint x = 0; x < nx; x++) {\n"
    "        float2 sp = (dp + (float2(x, y) + 0.5) / float2(nx, ny)) * ratio;\n"
    "        float4 c = t.SampleLevel(s, sp / src_size, 0);\n"
    "        if (lin) c.rgb = pow(saturate(c.rgb), 2.2);\n"
    "        acc += c;\n"
    "    }\n"
    "    acc /= (float)(nx * ny);\n"
    "    if (lin) acc.rgb = pow(saturate(acc.rgb), 1.0 / 2.2);\n"
    "    if (e != 1.0) acc.rgb = pow(saturate(acc.rgb), e);\n"
    "    return acc;\n"
    "}\n";

/* The kernel path (opts.filter, rsx_upscale.h): per axis the taps whose
 * centres lie within radius * scale of the destination pixel's centre in the
 * source, exact texels (Load, index clamped), weights K(d / scale) per axis,
 * their product normalised; optionally clamped to the min / max of the taps in
 * the kernel's main lobe (|d / scale| < 1 on both axes). rsx_up_sample is its
 * CPU twin. */
static const char s_rb_kps[] =
    "Texture2D<float4> t : register(t0);\n"
    "cbuffer K : register(b0) { float2 ratio; float2 scale; float2 support; int2 last;\n"
    "                           uint nx; uint ny; uint filt; uint lin; float e; uint antiring; };\n"
    "float kern(float x) {\n"
    "    x = abs(x);\n"
    "    if (filt == 1) return max(0.0, 1.0 - x);\n"
    "    if (filt == 2) return x < 1.0 ? (1.5 * x - 2.5) * x * x + 1.0\n"
    "                        : (x < 2.0 ? ((-0.5 * x + 2.5) * x - 4.0) * x + 2.0 : 0.0);\n"
    "    if (x < 1e-4) return 1.0;\n"
    "    if (x >= 2.0) return 0.0;\n"
    "    float a = 3.14159265 * x;\n"
    "    return 2.0 * sin(a) * sin(0.5 * a) / (a * a);\n"
    "}\n"
    "float4 main(float4 p : SV_Position) : SV_Target {\n"
    "    float2 c = (floor(p.xy) + 0.5) * ratio;\n"
    "    int2 j0 = int2(floor(c - 0.5 - support)) + 1;\n"
    "    float4 acc = 0, mn = 1e9, mx = -1e9;\n"
    "    float ws = 0;\n"
    "    float wx[16];\n"
    "    [loop] for (uint i = 0; i < nx; i++) wx[i] = kern(((float)(j0.x + (int)i) + 0.5 - c.x) / scale.x);\n"
    "    [loop] for (uint y = 0; y < ny; y++) {\n"
    "        int jy = j0.y + (int)y;\n"
    "        float dy = ((float)jy + 0.5 - c.y) / scale.y;\n"
    "        float wy = kern(dy);\n"
    "        [loop] for (uint x = 0; x < nx; x++) {\n"
    "            int jx = j0.x + (int)x;\n"
    "            float dx = ((float)jx + 0.5 - c.x) / scale.x;\n"
    "            float w = wy * wx[x];\n"
    "            float4 s = t.Load(int3(clamp(int2(jx, jy), int2(0, 0), last), 0));\n"
    "            if (lin) s.rgb = pow(saturate(s.rgb), 2.2);\n"
    "            acc += w * s;\n"
    "            ws += w;\n"
    "            if (abs(dx) < 1.0 && abs(dy) < 1.0) { mn = min(mn, s); mx = max(mx, s); }\n"
    "        }\n"
    "    }\n"
    "    float4 o = ws != 0.0 ? acc / ws : 0;\n"
    "    if (antiring) o = clamp(o, mn, mx);\n"
    "    if (lin) o.rgb = pow(saturate(o.rgb), 1.0 / 2.2);\n"
    "    if (e != 1.0) o.rgb = pow(saturate(o.rgb), e);\n"
    "    return saturate(o);\n"
    "}\n";

#define RB_PSO_MAX  8
#define RB_HEAP_N   64   /* a ring: <= a few blits per frame, every frame waits for the GPU */

static struct {
    int failed, kfailed;
    ID3D12RootSignature* rs;
    ID3DBlob* vs; ID3DBlob* ps; ID3DBlob* kps;
    struct { DXGI_FORMAT f; int k; ID3D12PipelineState* pso; } pso[RB_PSO_MAX];
    int npso;
    ID3D12DescriptorHeap* heap;
    UINT inc, next;
} s_rb;

static void rb_fail(const char* what, HRESULT hr)
{
    if (!s_rb.failed)
        fprintf(stderr, "[RSCALE] ERROR: present resample: %s failed (0x%08lX): the scaled "
                        "display surface is NOT presented from here on\n", what, (unsigned long)hr);
    s_rb.failed = 1;
}

static int rb_init(ID3D12Device* dev)
{
    ID3DBlob* err = NULL; ID3DBlob* sig = NULL;
    HRESULT hr = D3DCompile(s_rb_vs, sizeof s_rb_vs - 1, "rsx_rs_blit_vs", NULL, NULL, "main", "vs_5_0", 0, 0,
                            &s_rb.vs, &err);
    if (FAILED(hr)) { if (err) err->lpVtbl->Release(err); rb_fail("D3DCompile(vs)", hr); return 0; }
    hr = D3DCompile(s_rb_ps, sizeof s_rb_ps - 1, "rsx_rs_blit_ps", NULL, NULL, "main", "ps_5_0", 0, 0,
                    &s_rb.ps, &err);
    if (FAILED(hr)) {
        fprintf(stderr, "[RSCALE] blit PS: %s\n", err ? (const char*)err->lpVtbl->GetBufferPointer(err) : "?");
        if (err) err->lpVtbl->Release(err);
        rb_fail("D3DCompile(ps)", hr); return 0;
    }
    D3D12_DESCRIPTOR_RANGE range = {0};
    range.RangeType = D3D12_DESCRIPTOR_RANGE_TYPE_SRV;
    range.NumDescriptors = 1;
    D3D12_ROOT_PARAMETER rp[2];
    memset(rp, 0, sizeof rp);
    rp[0].ParameterType = D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE;
    rp[0].DescriptorTable.NumDescriptorRanges = 1;
    rp[0].DescriptorTable.pDescriptorRanges = &range;
    rp[0].ShaderVisibility = D3D12_SHADER_VISIBILITY_PIXEL;
    rp[1].ParameterType = D3D12_ROOT_PARAMETER_TYPE_32BIT_CONSTANTS;
    rp[1].Constants.Num32BitValues = 16;   /* the box / bilinear shader reads the first 8, the kernel one 14 */
    rp[1].ShaderVisibility = D3D12_SHADER_VISIBILITY_PIXEL;
    D3D12_STATIC_SAMPLER_DESC ss;
    memset(&ss, 0, sizeof ss);
    ss.Filter = D3D12_FILTER_MIN_MAG_MIP_LINEAR;
    ss.AddressU = ss.AddressV = ss.AddressW = D3D12_TEXTURE_ADDRESS_MODE_CLAMP;
    ss.MaxLOD = 0.0f;
    ss.ComparisonFunc = D3D12_COMPARISON_FUNC_NEVER;
    ss.ShaderVisibility = D3D12_SHADER_VISIBILITY_PIXEL;
    D3D12_ROOT_SIGNATURE_DESC rd = {0};
    rd.NumParameters = 2; rd.pParameters = rp;
    rd.NumStaticSamplers = 1; rd.pStaticSamplers = &ss;
    hr = D3D12SerializeRootSignature(&rd, D3D_ROOT_SIGNATURE_VERSION_1, &sig, &err);
    if (FAILED(hr)) { if (err) err->lpVtbl->Release(err); rb_fail("D3D12SerializeRootSignature", hr); return 0; }
    hr = dev->lpVtbl->CreateRootSignature(dev, 0, sig->lpVtbl->GetBufferPointer(sig), sig->lpVtbl->GetBufferSize(sig),
                                          &IID_ID3D12RootSignature, (void**)&s_rb.rs);
    sig->lpVtbl->Release(sig);
    if (FAILED(hr)) { rb_fail("CreateRootSignature", hr); return 0; }
    D3D12_DESCRIPTOR_HEAP_DESC hd = {0};
    hd.Type = D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV;
    hd.NumDescriptors = RB_HEAP_N;
    hd.Flags = D3D12_DESCRIPTOR_HEAP_FLAG_SHADER_VISIBLE;
    hr = dev->lpVtbl->CreateDescriptorHeap(dev, &hd, &IID_ID3D12DescriptorHeap, (void**)&s_rb.heap);
    if (FAILED(hr)) { rb_fail("CreateDescriptorHeap", hr); return 0; }
    s_rb.inc = dev->lpVtbl->GetDescriptorHandleIncrementSize(dev, D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV);
    return 1;
}

/* The kernel shader, compiled the first time a blit asks for a filter. A
 * failure is logged once and the caller's blit falls back to the resample
 * above (k = 0): the picture stays, unfiltered by the kernel. */
static int rb_kernel_ps(void)
{
    if (s_rb.kps) return 1;
    if (s_rb.kfailed) return 0;
    ID3DBlob* err = NULL;
    HRESULT hr = D3DCompile(s_rb_kps, sizeof s_rb_kps - 1, "rsx_rs_blit_kernel_ps", NULL, NULL, "main", "ps_5_0",
                            D3DCOMPILE_OPTIMIZATION_LEVEL3, 0, &s_rb.kps, &err);
    if (FAILED(hr) || !s_rb.kps) {
        fprintf(stderr, "[upscale] ERROR: the kernel shader did not compile (0x%08lX): %s -- the window pass uses its "
                        "plain resample\n", (unsigned long)hr, err ? (const char*)err->lpVtbl->GetBufferPointer(err) : "?");
        if (err) err->lpVtbl->Release(err);
        s_rb.kps = NULL;
        s_rb.kfailed = 1;
        return 0;
    }
    if (err) err->lpVtbl->Release(err);
    return 1;
}

static ID3D12PipelineState* rb_pso(ID3D12Device* dev, DXGI_FORMAT f, int k)
{
    for (int i = 0; i < s_rb.npso; i++) if (s_rb.pso[i].f == f && s_rb.pso[i].k == k) return s_rb.pso[i].pso;
    if (s_rb.npso >= RB_PSO_MAX) return NULL;
    ID3DBlob* ps = k ? s_rb.kps : s_rb.ps;
    if (!ps) return NULL;
    D3D12_GRAPHICS_PIPELINE_STATE_DESC pd;
    memset(&pd, 0, sizeof pd);
    pd.pRootSignature = s_rb.rs;
    pd.VS.pShaderBytecode = s_rb.vs->lpVtbl->GetBufferPointer(s_rb.vs);
    pd.VS.BytecodeLength  = s_rb.vs->lpVtbl->GetBufferSize(s_rb.vs);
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
    HRESULT hr = dev->lpVtbl->CreateGraphicsPipelineState(dev, &pd, &IID_ID3D12PipelineState, (void**)&p);
    if (FAILED(hr) || !p) {
        if (k) {   /* the kernel's pipeline: the plain resample stays */
            fprintf(stderr, "[upscale] ERROR: the kernel pipeline (0x%08lX): the window pass uses its plain resample\n",
                    (unsigned long)hr);
            s_rb.kfailed = 1;
            return NULL;
        }
        rb_fail("CreateGraphicsPipelineState", hr); return NULL;
    }
    s_rb.pso[s_rb.npso].f = f; s_rb.pso[s_rb.npso].k = k; s_rb.pso[s_rb.npso].pso = p; s_rb.npso++;
    return p;
}

int rsx_rs_blit(ID3D12Device* dev, ID3D12GraphicsCommandList* cl, ID3D12Resource* src, DXGI_FORMAT sfmt,
                unsigned sw, unsigned sh, D3D12_CPU_DESCRIPTOR_HANDLE rtv, DXGI_FORMAT dfmt,
                unsigned dw, unsigned dh, const rsx_rs_blit_opts* o)
{
    if (s_rb.failed || !dev || !cl || !src || !sw || !sh || !dw || !dh) return 0;
    if (!s_rb.rs && !rb_init(dev)) return 0;
    const int filt = o && o->filter >= RSX_UP_BILINEAR && o->filter <= RSX_UP_LANCZOS ? o->filter : 0;
    ID3D12PipelineState* pso = NULL;
    if (filt && !s_rb.kfailed && rb_kernel_ps()) pso = rb_pso(dev, dfmt, 1);
    const int kern = pso != NULL;
    if (!pso) pso = rb_pso(dev, dfmt, 0);
    if (!pso) return 0;
    const UINT slot = s_rb.next++ % RB_HEAP_N;
    D3D12_CPU_DESCRIPTOR_HANDLE ch; D3D12_GPU_DESCRIPTOR_HANDLE gh;
    s_rb.heap->lpVtbl->GetCPUDescriptorHandleForHeapStart(s_rb.heap, &ch);
    s_rb.heap->lpVtbl->GetGPUDescriptorHandleForHeapStart(s_rb.heap, &gh);
    ch.ptr += (SIZE_T)slot * s_rb.inc; gh.ptr += (UINT64)slot * s_rb.inc;
    D3D12_SHADER_RESOURCE_VIEW_DESC sd;
    memset(&sd, 0, sizeof sd);
    sd.Format = sfmt;
    sd.ViewDimension = D3D12_SRV_DIMENSION_TEXTURE2D;
    sd.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
    sd.Texture2D.MipLevels = 1;
    dev->lpVtbl->CreateShaderResourceView(dev, src, &sd, ch);

    const float rx = (float)sw / (float)dw, ry = (float)sh / (float)dh;
    unsigned nx = rx > 1.0f ? (unsigned)ceilf(rx - 1e-4f) : 1u, ny = ry > 1.0f ? (unsigned)ceilf(ry - 1e-4f) : 1u;
    if (nx > 8u) nx = 8u;
    if (ny > 8u) ny = 8u;
    const int same = sw == dw && sh == dh;
    struct { float sx, sy, rx, ry; UINT nx, ny, lin; float e; } k;
    k.sx = (float)sw; k.sy = (float)sh; k.rx = rx; k.ry = ry; k.nx = nx; k.ny = ny;
    k.lin = (o && o->linear_light && !same) ? 1u : 0u;   /* 1:1 is the texel itself */
    k.e = o ? o->gamma_e : 1.0f;
    if (!(k.e > 0.0f)) k.e = 1.0f;

    cl->lpVtbl->SetDescriptorHeaps(cl, 1, &s_rb.heap);
    cl->lpVtbl->SetGraphicsRootSignature(cl, s_rb.rs);
    cl->lpVtbl->SetPipelineState(cl, pso);
    cl->lpVtbl->SetGraphicsRootDescriptorTable(cl, 0, gh);
    if (kern) {   /* rsx_upscale.h's axes: the kernel shader's constants */
        const rsx_up_axis ax = rsx_up_axis_of(filt, sw, dw), ay = rsx_up_axis_of(filt, sh, dh);
        struct { float rx, ry, sx, sy, ux, uy; INT lx, ly; UINT nx, ny, f, lin; float e; UINT ar; } kk;
        kk.rx = (float)ax.ratio; kk.ry = (float)ay.ratio; kk.sx = (float)ax.scale; kk.sy = (float)ay.scale;
        kk.ux = (float)ax.support; kk.uy = (float)ay.support; kk.lx = (INT)sw - 1; kk.ly = (INT)sh - 1;
        kk.nx = (UINT)ax.taps; kk.ny = (UINT)ay.taps; kk.f = (UINT)filt;
        kk.lin = (UINT)rsx_up_linear(o->linear_light, sw, sh, dw, dh);
        kk.e = k.e; kk.ar = o->antiring ? 1u : 0u;
        cl->lpVtbl->SetGraphicsRoot32BitConstants(cl, 1, 14, &kk, 0);
    } else {
        cl->lpVtbl->SetGraphicsRoot32BitConstants(cl, 1, 8, &k, 0);
    }
    D3D12_VIEWPORT vp = { 0.0f, 0.0f, (float)dw, (float)dh, 0.0f, 1.0f };
    D3D12_RECT sc = { 0, 0, (LONG)dw, (LONG)dh };
    cl->lpVtbl->RSSetViewports(cl, 1, &vp);
    cl->lpVtbl->RSSetScissorRects(cl, 1, &sc);
    cl->lpVtbl->OMSetRenderTargets(cl, 1, &rtv, FALSE, NULL);
    cl->lpVtbl->IASetPrimitiveTopology(cl, D3D_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
    cl->lpVtbl->DrawInstanced(cl, 3, 1, 0, 0);
    return 1;
}

/* ---- rsx_rs_nearest_cs -------------------------------------------------------
 * dst[i] = src[floor((i + 0.5) * S / D)] in integers: (2i + 1) * S / (2D). */
static const char s_nc_cs[] =
    "Texture2D<float4> s : register(t0);\n"
    "RWTexture2D<float4> o : register(u0);\n"
    "cbuffer K : register(b0) { uint sw, sh, dw, dh; };\n"
    "[numthreads(8, 8, 1)]\n"
    "void main(uint3 id : SV_DispatchThreadID) {\n"
    "    if (id.x >= dw || id.y >= dh) return;\n"
    "    uint2 p = uint2(min((2u * id.x + 1u) * sw / (2u * dw), sw - 1u),\n"
    "                    min((2u * id.y + 1u) * sh / (2u * dh), sh - 1u));\n"
    "    o[id.xy] = s.Load(int3(p, 0));\n"
    "}\n";

static struct { int state; ID3D12RootSignature* rs; ID3D12PipelineState* pso; } s_nc;

static int nc_init(ID3D12Device* dev)
{
    if (s_nc.state) return s_nc.state > 0;
    s_nc.state = -1;
    ID3DBlob* cb = NULL; ID3DBlob* err = NULL; ID3DBlob* sig = NULL;
    HRESULT hr = D3DCompile(s_nc_cs, sizeof s_nc_cs - 1, "rsx_rs_nearest_cs", NULL, NULL, "main", "cs_5_0", 0, 0,
                            &cb, &err);
    if (FAILED(hr) || !cb) {
        fprintf(stderr, "[RSCALE] ERROR: nearest resample shader: %s\n",
                err ? (const char*)err->lpVtbl->GetBufferPointer(err) : "?");
        if (err) err->lpVtbl->Release(err);
        return 0;
    }
    D3D12_DESCRIPTOR_RANGE rg[2];
    memset(rg, 0, sizeof rg);
    rg[0].RangeType = D3D12_DESCRIPTOR_RANGE_TYPE_SRV; rg[0].NumDescriptors = 1;
    rg[1].RangeType = D3D12_DESCRIPTOR_RANGE_TYPE_UAV; rg[1].NumDescriptors = 1;
    rg[1].OffsetInDescriptorsFromTableStart = 1;
    D3D12_ROOT_PARAMETER rp[2];
    memset(rp, 0, sizeof rp);
    rp[0].ParameterType = D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE;
    rp[0].DescriptorTable.NumDescriptorRanges = 2; rp[0].DescriptorTable.pDescriptorRanges = rg;
    rp[0].ShaderVisibility = D3D12_SHADER_VISIBILITY_ALL;
    rp[1].ParameterType = D3D12_ROOT_PARAMETER_TYPE_32BIT_CONSTANTS;
    rp[1].Constants.Num32BitValues = 4;
    rp[1].ShaderVisibility = D3D12_SHADER_VISIBILITY_ALL;
    D3D12_ROOT_SIGNATURE_DESC rd = {0};
    rd.NumParameters = 2; rd.pParameters = rp;
    hr = D3D12SerializeRootSignature(&rd, D3D_ROOT_SIGNATURE_VERSION_1, &sig, &err);
    if (FAILED(hr) || !sig) { if (err) err->lpVtbl->Release(err); cb->lpVtbl->Release(cb); return 0; }
    hr = dev->lpVtbl->CreateRootSignature(dev, 0, sig->lpVtbl->GetBufferPointer(sig), sig->lpVtbl->GetBufferSize(sig),
                                          &IID_ID3D12RootSignature, (void**)&s_nc.rs);
    sig->lpVtbl->Release(sig);
    if (FAILED(hr) || !s_nc.rs) { cb->lpVtbl->Release(cb); return 0; }
    D3D12_COMPUTE_PIPELINE_STATE_DESC pd;
    memset(&pd, 0, sizeof pd);
    pd.pRootSignature = s_nc.rs;
    pd.CS.pShaderBytecode = cb->lpVtbl->GetBufferPointer(cb);
    pd.CS.BytecodeLength = cb->lpVtbl->GetBufferSize(cb);
    hr = dev->lpVtbl->CreateComputePipelineState(dev, &pd, &IID_ID3D12PipelineState, (void**)&s_nc.pso);
    cb->lpVtbl->Release(cb);
    if (FAILED(hr) || !s_nc.pso) { fprintf(stderr, "[RSCALE] ERROR: nearest resample PSO (0x%08lX)\n", (unsigned long)hr); return 0; }
    s_nc.state = 1;
    return 1;
}

int rsx_rs_nearest_cs(ID3D12Device* dev, ID3D12GraphicsCommandList* cl, ID3D12Resource* src, DXGI_FORMAT sfmt,
                      unsigned sw, unsigned sh, ID3D12Resource* dst, DXGI_FORMAT dfmt, unsigned dw, unsigned dh,
                      D3D12_CPU_DESCRIPTOR_HANDLE cpu, UINT inc, D3D12_GPU_DESCRIPTOR_HANDLE gpu)
{
    if (!dev || !cl || !src || !dst || !sw || !sh || !dw || !dh || !nc_init(dev)) {
        static int n = 0; if (n++ < 4) fprintf(stderr, "[RSCALE] nearest resample %ux%u -> %ux%u NOT run\n", sw, sh, dw, dh);
        return 0;
    }
    D3D12_SHADER_RESOURCE_VIEW_DESC sd;
    memset(&sd, 0, sizeof sd);
    sd.Format = sfmt;
    sd.ViewDimension = D3D12_SRV_DIMENSION_TEXTURE2D;
    sd.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
    sd.Texture2D.MipLevels = 1;
    dev->lpVtbl->CreateShaderResourceView(dev, src, &sd, cpu);
    D3D12_UNORDERED_ACCESS_VIEW_DESC ud;
    memset(&ud, 0, sizeof ud);
    ud.Format = dfmt;
    ud.ViewDimension = D3D12_UAV_DIMENSION_TEXTURE2D;
    cpu.ptr += inc;
    dev->lpVtbl->CreateUnorderedAccessView(dev, dst, NULL, &ud, cpu);
    const UINT k[4] = { sw, sh, dw, dh };
    cl->lpVtbl->SetComputeRootSignature(cl, s_nc.rs);
    cl->lpVtbl->SetPipelineState(cl, s_nc.pso);
    cl->lpVtbl->SetComputeRootDescriptorTable(cl, 0, gpu);
    cl->lpVtbl->SetComputeRoot32BitConstants(cl, 1, 4, k, 0);
    cl->lpVtbl->Dispatch(cl, (dw + 7u) / 8u, (dh + 7u) / 8u, 1);
    return 1;
}

#else
typedef int rsx_res_pass_unused;   /* not Windows: no D3D12 passes */
#endif /* _WIN32 */
