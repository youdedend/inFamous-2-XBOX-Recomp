/*
 * ps3recomp - exact ZPASS reports and copy-on-sample on a real D3D12 device
 * (WARP): rsx_report.c + rsx_d3d12_report.c, the code rsx_d3d12_backend.c runs.
 *
 * A. inFamous 2's sun query (T3: func_000D066C / func_00131A80): an occluder
 *    fills the left half of a 64x64 target at depth 0.3; a 32x16 box at depth
 *    0.5 straddling it is drawn twice with colour and depth writes off -- once
 *    depth-tested (LESS), once with the depth test off -- each between
 *    CLEAR_REPORT_VALUE + ZPASS enable and GET_REPORT into the title's
 *    HOST_BUFFER records 0x14080 / 0x14090. Nothing reaches guest memory until
 *    the consumer draw reads the records; then one measurement writes both:
 *    the visible 16x16 = 256 samples and the whole 512, big-endian
 *    {u64 timer, u32 count, u32 0}, as the hardware's ZPASS counter would.
 * B. Copy-on-sample: a target is filled (0.5 red), copied with
 *    rsx_d3d12_snapshot_copy while it stays bound, and a full-screen pass
 *    writes copy + 0.125 into the same target (128/255 + 0.125 -> 160); then
 *    the same again, as RT_SELFSAMPLE=2 (the default) does for the next such
 *    draw -- the copy goes PIXEL_SHADER_RESOURCE -> COPY_DEST -> back and
 *    holds the first pass's result: every pixel 160/255 + 0.125 -> 192, with
 *    no read/write hazard (the debug layer, when installed, reports no error).
 *
 * C. REPORT_GPU (PF6): three lights in ONE list -- the box pair of A, a 32x8
 *    box half behind the occluder, and A's pair again with the tested query
 *    at RES_SCALE divisor 3 -- each into its own record pair, each consumer
 *    planned and composed (rsx_rgpu_compose) right there; nothing measured.
 *    The composed 4x2 textures, copied out, equal the CPU decoder's texels of
 *    the records the exact path then writes (rsx_report_sync: 256/512,
 *    192/256, 85/512). Composed again in a later list -- from the collected
 *    samples (no query of the row's segments in that list) and, after the
 *    delivery, from the written value -- the same texels. The pipeline is made as the game makes it: on its own
 *    thread (rsx_rgpu_prewarm), plan_ok saying no until it is ready.
 * D. (PF6 review) A row whose queries are not one run -- segment t, an
 *    unrelated query, t again -- composes the collect's sum (512), and a row
 *    with nothing pending composes memory's words.
 *
 * Windows only. From external/ps3recomp:
 *   clang-cl /nologo -I include -I libs/video libs/video/tests/test_report_d3d12.c
 *     libs/video/rsx_report.c libs/video/rsx_d3d12_report.c libs/video/rsx_texture_layout.c
 *     d3d12.lib dxgi.lib d3dcompiler.lib dxguid.lib /Fe:T/test_report_d3d12.exe
 */
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <windows.h>
#include <d3d12.h>
#include <d3d12sdklayers.h>
#include <dxgi1_4.h>
#include <d3dcompiler.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <stdint.h>
#include "rsx_report.h"
#include "rsx_d3d12_report.h"
#include "rsx_commands.h"         /* rsx_state (C: the consumer's texture unit) */
#include "rsx_texture_layout.h"   /* C: the CPU upload's decoder */

#define W 64u
#define H 64u
#define PITCH 256u   /* 64 * 4 */

/* ---- fakes: guest memory and the IO map (as in test_rsx_report.c) ---------- */
uint32_t ppu_hle_inject_base = 0x20000000u;
static uint8_t s_io[0x100000];                   /* IO 0.. at EA 0x40400000 */
static uint8_t* host(uint64_t ea)
{
    if (ea >= 0x40400000u && ea + 4 <= 0x40400000u + sizeof s_io) return s_io + (ea - 0x40400000u);
    return NULL;
}
uint32_t vm_read32(uint64_t a)
{
    const uint8_t* p = host(a);
    return p ? ((uint32_t)p[0] << 24) | ((uint32_t)p[1] << 16) | ((uint32_t)p[2] << 8) | p[3] : 0u;
}
void vm_write32(uint64_t a, uint32_t v)
{
    uint8_t* p = host(a);
    if (p) { p[0] = (uint8_t)(v >> 24); p[1] = (uint8_t)(v >> 16); p[2] = (uint8_t)(v >> 8); p[3] = (uint8_t)v; }
}
uint32_t cellGcmResolveIO(uint32_t io) { return io < sizeof s_io ? 0x40400000u + io : 0u; }
uint32_t cellGcmResolveLocated(int local, uint32_t off) { return local ? 0xC0000000u + off : cellGcmResolveIO(off); }

static int s_pass, s_fail;
#define CHECK(c, ...) do { if (c) s_pass++; else { s_fail++; printf("[FAIL] line %d: ", __LINE__); \
                           printf(__VA_ARGS__); printf("\n"); } } while (0)
static int die(const char* what, HRESULT hr) { printf("[FAIL] %s (0x%08lX)\n", what, (unsigned long)hr); return 1; }

static ID3D12Device* dev; static ID3D12CommandQueue* q; static ID3D12CommandAllocator* al;
static ID3D12GraphicsCommandList* cl; static ID3D12Fence* fence; static UINT64 fval;
static void run_and_wait(void)
{
    cl->lpVtbl->Close(cl);
    q->lpVtbl->ExecuteCommandLists(q, 1, (ID3D12CommandList**)&cl);
    q->lpVtbl->Signal(q, fence, ++fval);
    HANDLE ev = CreateEventA(NULL, FALSE, FALSE, NULL);
    fence->lpVtbl->SetEventOnCompletion(fence, fval, ev);
    WaitForSingleObject(ev, 20000);
    CloseHandle(ev);
    al->lpVtbl->Reset(al);
    cl->lpVtbl->Reset(cl, al, NULL);
}
/* The backend's measure: run what is recorded, wait, hand the counts over. */
static int s_measures;
static int measure(void* ud, uint32_t seg_hi)
{
    (void)ud; (void)seg_hi;
    s_measures++;
    rsx_zpass_resolve(cl);
    run_and_wait();
    rsx_zpass_collect();
    return 1;
}

/* C: the backend's draw_reads / plan_ok (the consumer samples unit 0; compose when the pipeline can) */
static int c_draw_reads(void* ud, const struct rsx_state* st, uint32_t* mask)
{
    (void)ud; (void)st;
    *mask = 1u;
    return 1;
}
static int c_plan_ok(void* ud, int unit, uint32_t ea, uint32_t fmt, uint32_t w, uint32_t h)
{
    (void)ud; (void)unit; (void)ea;
    return rsx_rgpu_ready(dev, fmt, w, h);
}
/* C: plan `id`'s composed texture, copied into the readback buffer at `off` (RowPitch 256). */
static void c_copy_out(ID3D12Resource* prb, uint32_t id, UINT64 off)
{
    uint32_t ea = 0, fmt = 0;
    ID3D12Resource* t = rsx_rgpu_texture(id, &ea, &fmt);
    if (!t) return;
    D3D12_RESOURCE_BARRIER b;
    memset(&b, 0, sizeof b);
    b.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION; b.Transition.pResource = t;
    b.Transition.Subresource = D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES;
    b.Transition.StateBefore = D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE;
    b.Transition.StateAfter = D3D12_RESOURCE_STATE_COPY_SOURCE;
    cl->lpVtbl->ResourceBarrier(cl, 1, &b);
    D3D12_TEXTURE_COPY_LOCATION s, d;
    memset(&s, 0, sizeof s); memset(&d, 0, sizeof d);
    s.pResource = t; s.Type = D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX;
    d.pResource = prb; d.Type = D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT;
    d.PlacedFootprint.Offset = off;
    d.PlacedFootprint.Footprint.Format = DXGI_FORMAT_R16G16_UNORM;
    d.PlacedFootprint.Footprint.Width = 4; d.PlacedFootprint.Footprint.Height = 2;
    d.PlacedFootprint.Footprint.Depth = 1; d.PlacedFootprint.Footprint.RowPitch = 256;
    cl->lpVtbl->CopyTextureRegion(cl, &d, 0, 0, 0, &s, NULL);
    b.Transition.StateBefore = D3D12_RESOURCE_STATE_COPY_SOURCE;
    b.Transition.StateAfter = D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE;
    cl->lpVtbl->ResourceBarrier(cl, 1, &b);
}

static ID3DBlob* compile(const char* src, const char* target)
{
    ID3DBlob *b = NULL, *err = NULL;
    if (FAILED(D3DCompile(src, strlen(src), NULL, NULL, NULL, "main", target, 0, 0, &b, &err))) {
        printf("shader: %s\n", err ? (const char*)err->lpVtbl->GetBufferPointer(err) : "?");
        return NULL;
    }
    return b;
}

static ID3D12PipelineState* pso(ID3D12RootSignature* rs, ID3DBlob* vs, ID3DBlob* ps,
                                int depth_test, int depth_write, UINT8 cmask)
{
    static const D3D12_INPUT_ELEMENT_DESC il[] = {
        {"POSITION", 0, DXGI_FORMAT_R32G32B32_FLOAT, 0, 0, D3D12_INPUT_CLASSIFICATION_PER_VERTEX_DATA, 0} };
    D3D12_GRAPHICS_PIPELINE_STATE_DESC d;
    memset(&d, 0, sizeof d);
    d.pRootSignature = rs;
    d.VS.pShaderBytecode = vs->lpVtbl->GetBufferPointer(vs); d.VS.BytecodeLength = vs->lpVtbl->GetBufferSize(vs);
    d.PS.pShaderBytecode = ps->lpVtbl->GetBufferPointer(ps); d.PS.BytecodeLength = ps->lpVtbl->GetBufferSize(ps);
    d.BlendState.RenderTarget[0].RenderTargetWriteMask = cmask;
    d.BlendState.RenderTarget[0].SrcBlend = D3D12_BLEND_ONE; d.BlendState.RenderTarget[0].DestBlend = D3D12_BLEND_ZERO;
    d.BlendState.RenderTarget[0].BlendOp = D3D12_BLEND_OP_ADD;
    d.BlendState.RenderTarget[0].SrcBlendAlpha = D3D12_BLEND_ONE; d.BlendState.RenderTarget[0].DestBlendAlpha = D3D12_BLEND_ZERO;
    d.BlendState.RenderTarget[0].BlendOpAlpha = D3D12_BLEND_OP_ADD;
    d.BlendState.RenderTarget[0].LogicOp = D3D12_LOGIC_OP_NOOP;
    d.SampleMask = 0xFFFFFFFFu;
    d.RasterizerState.FillMode = D3D12_FILL_MODE_SOLID; d.RasterizerState.CullMode = D3D12_CULL_MODE_NONE;
    d.RasterizerState.DepthClipEnable = TRUE;
    d.DepthStencilState.DepthEnable = depth_test ? TRUE : FALSE;
    d.DepthStencilState.DepthWriteMask = depth_write ? D3D12_DEPTH_WRITE_MASK_ALL : D3D12_DEPTH_WRITE_MASK_ZERO;
    d.DepthStencilState.DepthFunc = D3D12_COMPARISON_FUNC_LESS;
    d.InputLayout.pInputElementDescs = il; d.InputLayout.NumElements = 1;
    d.PrimitiveTopologyType = D3D12_PRIMITIVE_TOPOLOGY_TYPE_TRIANGLE;
    d.NumRenderTargets = 1; d.RTVFormats[0] = DXGI_FORMAT_R8G8B8A8_UNORM;
    d.DSVFormat = DXGI_FORMAT_D32_FLOAT;
    d.SampleDesc.Count = 1;
    ID3D12PipelineState* p = NULL;
    if (FAILED(dev->lpVtbl->CreateGraphicsPipelineState(dev, &d, &IID_ID3D12PipelineState, (void**)&p))) return NULL;
    return p;
}

/* A pixel-aligned quad [x0,x1) x [y0,y1) at depth z: 6 vertices. */
static void quad(float* v, float x0, float y0, float x1, float y1, float z)
{
    const float l = 2.0f * x0 / W - 1.0f, r = 2.0f * x1 / W - 1.0f;
    const float t = 1.0f - 2.0f * y0 / H, b = 1.0f - 2.0f * y1 / H;
    const float p[6][3] = { {l, t, z}, {r, t, z}, {l, b, z}, {l, b, z}, {r, t, z}, {r, b, z} };
    memcpy(v, p, sizeof p);
}

int main(void)
{
    HRESULT hr;
    ID3D12Debug* dbg = NULL; int debug_layer = 0;
    if (SUCCEEDED(D3D12GetDebugInterface(&IID_ID3D12Debug, (void**)&dbg)) && dbg) {
        dbg->lpVtbl->EnableDebugLayer(dbg); debug_layer = 1;
    }
    IDXGIFactory4* fac = NULL; IDXGIAdapter* warp = NULL;
    if (FAILED(hr = CreateDXGIFactory1(&IID_IDXGIFactory4, (void**)&fac))) return die("CreateDXGIFactory1", hr);
    if (FAILED(hr = fac->lpVtbl->EnumWarpAdapter(fac, &IID_IDXGIAdapter, (void**)&warp))) return die("EnumWarpAdapter", hr);
    if (FAILED(hr = D3D12CreateDevice((IUnknown*)warp, D3D_FEATURE_LEVEL_11_0, &IID_ID3D12Device, (void**)&dev)))
        return die("D3D12CreateDevice(WARP)", hr);
    ID3D12InfoQueue* iq = NULL;
    if (debug_layer) dev->lpVtbl->QueryInterface(dev, &IID_ID3D12InfoQueue, (void**)&iq);
    printf("WARP device, debug layer %s\n", iq ? "on" : "not installed");

    D3D12_COMMAND_QUEUE_DESC qd = {0}; qd.Type = D3D12_COMMAND_LIST_TYPE_DIRECT;
    if (FAILED(hr = dev->lpVtbl->CreateCommandQueue(dev, &qd, &IID_ID3D12CommandQueue, (void**)&q))) return die("queue", hr);
    if (FAILED(hr = dev->lpVtbl->CreateCommandAllocator(dev, D3D12_COMMAND_LIST_TYPE_DIRECT,
                                                        &IID_ID3D12CommandAllocator, (void**)&al))) return die("allocator", hr);
    if (FAILED(hr = dev->lpVtbl->CreateCommandList(dev, 0, D3D12_COMMAND_LIST_TYPE_DIRECT, al, NULL,
                                                   &IID_ID3D12GraphicsCommandList, (void**)&cl))) return die("list", hr);
    if (FAILED(hr = dev->lpVtbl->CreateFence(dev, 0, D3D12_FENCE_FLAG_NONE, &IID_ID3D12Fence, (void**)&fence)))
        return die("fence", hr);

    /* Resources: target, copy, depth, vertex buffer, readback. */
    D3D12_HEAP_PROPERTIES hdef = {0}, hup = {0}, hrb = {0};
    hdef.Type = D3D12_HEAP_TYPE_DEFAULT; hup.Type = D3D12_HEAP_TYPE_UPLOAD; hrb.Type = D3D12_HEAP_TYPE_READBACK;
    D3D12_RESOURCE_DESC td = {0};
    td.Dimension = D3D12_RESOURCE_DIMENSION_TEXTURE2D; td.Width = W; td.Height = H; td.DepthOrArraySize = 1;
    td.MipLevels = 1; td.Format = DXGI_FORMAT_R8G8B8A8_UNORM; td.SampleDesc.Count = 1;
    td.Flags = D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET;
    ID3D12Resource *rt = NULL, *snap = NULL, *ds = NULL, *vb = NULL, *rb = NULL;
    if (FAILED(hr = dev->lpVtbl->CreateCommittedResource(dev, &hdef, D3D12_HEAP_FLAG_NONE, &td,
            D3D12_RESOURCE_STATE_RENDER_TARGET, NULL, &IID_ID3D12Resource, (void**)&rt))) return die("target", hr);
    td.Flags = D3D12_RESOURCE_FLAG_NONE;      /* the copy: as rt_selfsample makes it */
    if (FAILED(hr = dev->lpVtbl->CreateCommittedResource(dev, &hdef, D3D12_HEAP_FLAG_NONE, &td,
            D3D12_RESOURCE_STATE_COPY_DEST, NULL, &IID_ID3D12Resource, (void**)&snap))) return die("copy", hr);
    D3D12_RESOURCE_STATES snap_st = D3D12_RESOURCE_STATE_COPY_DEST;
    td.Format = DXGI_FORMAT_D32_FLOAT; td.Flags = D3D12_RESOURCE_FLAG_ALLOW_DEPTH_STENCIL;
    D3D12_CLEAR_VALUE cv = {0}; cv.Format = DXGI_FORMAT_D32_FLOAT; cv.DepthStencil.Depth = 1.0f;
    if (FAILED(hr = dev->lpVtbl->CreateCommittedResource(dev, &hdef, D3D12_HEAP_FLAG_NONE, &td,
            D3D12_RESOURCE_STATE_DEPTH_WRITE, &cv, &IID_ID3D12Resource, (void**)&ds))) return die("depth", hr);
    D3D12_RESOURCE_DESC bd = {0};
    bd.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER; bd.Width = 4096; bd.Height = 1; bd.DepthOrArraySize = 1;
    bd.MipLevels = 1; bd.SampleDesc.Count = 1; bd.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
    if (FAILED(hr = dev->lpVtbl->CreateCommittedResource(dev, &hup, D3D12_HEAP_FLAG_NONE, &bd,
            D3D12_RESOURCE_STATE_GENERIC_READ, NULL, &IID_ID3D12Resource, (void**)&vb))) return die("vb", hr);
    bd.Width = (UINT64)PITCH * H;
    if (FAILED(hr = dev->lpVtbl->CreateCommittedResource(dev, &hrb, D3D12_HEAP_FLAG_NONE, &bd,
            D3D12_RESOURCE_STATE_COPY_DEST, NULL, &IID_ID3D12Resource, (void**)&rb))) return die("readback", hr);
    float* v = NULL; { D3D12_RANGE nr = {0, 0}; vb->lpVtbl->Map(vb, 0, &nr, (void**)&v); }
    quad(v + 0,  0.0f,  0.0f, 32.0f, 64.0f, 0.3f);   /* occluder: left half */
    quad(v + 18, 16.0f,  8.0f, 48.0f, 24.0f, 0.5f);  /* the box: 32x16, half behind it */
    quad(v + 36, 0.0f,  0.0f, 64.0f, 64.0f, 0.5f);   /* full screen */
    D3D12_VERTEX_BUFFER_VIEW vbv;
    vbv.BufferLocation = vb->lpVtbl->GetGPUVirtualAddress(vb); vbv.SizeInBytes = 4096; vbv.StrideInBytes = 12;

    D3D12_DESCRIPTOR_HEAP_DESC hd = {0};
    hd.Type = D3D12_DESCRIPTOR_HEAP_TYPE_RTV; hd.NumDescriptors = 1;
    ID3D12DescriptorHeap *rtvh = NULL, *dsvh = NULL, *srvh = NULL;
    dev->lpVtbl->CreateDescriptorHeap(dev, &hd, &IID_ID3D12DescriptorHeap, (void**)&rtvh);
    hd.Type = D3D12_DESCRIPTOR_HEAP_TYPE_DSV;
    dev->lpVtbl->CreateDescriptorHeap(dev, &hd, &IID_ID3D12DescriptorHeap, (void**)&dsvh);
    hd.Type = D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV; hd.Flags = D3D12_DESCRIPTOR_HEAP_FLAG_SHADER_VISIBLE;
    dev->lpVtbl->CreateDescriptorHeap(dev, &hd, &IID_ID3D12DescriptorHeap, (void**)&srvh);
    D3D12_CPU_DESCRIPTOR_HANDLE rtv, dsv, srv; D3D12_GPU_DESCRIPTOR_HANDLE srv_gpu;
    rtvh->lpVtbl->GetCPUDescriptorHandleForHeapStart(rtvh, &rtv);
    dsvh->lpVtbl->GetCPUDescriptorHandleForHeapStart(dsvh, &dsv);
    srvh->lpVtbl->GetCPUDescriptorHandleForHeapStart(srvh, &srv);
    srvh->lpVtbl->GetGPUDescriptorHandleForHeapStart(srvh, &srv_gpu);
    dev->lpVtbl->CreateRenderTargetView(dev, rt, NULL, rtv);
    dev->lpVtbl->CreateDepthStencilView(dev, ds, NULL, dsv);
    D3D12_SHADER_RESOURCE_VIEW_DESC sv = {0};
    sv.Format = DXGI_FORMAT_R8G8B8A8_UNORM; sv.ViewDimension = D3D12_SRV_DIMENSION_TEXTURE2D;
    sv.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING; sv.Texture2D.MipLevels = 1;
    dev->lpVtbl->CreateShaderResourceView(dev, snap, &sv, srv);

    /* Root signature: one SRV table (t0). */
    D3D12_DESCRIPTOR_RANGE range = {0};
    range.RangeType = D3D12_DESCRIPTOR_RANGE_TYPE_SRV; range.NumDescriptors = 1;
    D3D12_ROOT_PARAMETER rp = {0};
    rp.ParameterType = D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE;
    rp.DescriptorTable.NumDescriptorRanges = 1; rp.DescriptorTable.pDescriptorRanges = &range;
    rp.ShaderVisibility = D3D12_SHADER_VISIBILITY_PIXEL;
    D3D12_ROOT_SIGNATURE_DESC rsd = {0};
    rsd.NumParameters = 1; rsd.pParameters = &rp;
    rsd.Flags = D3D12_ROOT_SIGNATURE_FLAG_ALLOW_INPUT_ASSEMBLER_INPUT_LAYOUT;
    ID3DBlob *rsb = NULL, *rse = NULL; ID3D12RootSignature* rs = NULL;
    if (FAILED(hr = D3D12SerializeRootSignature(&rsd, D3D_ROOT_SIGNATURE_VERSION_1, &rsb, &rse))) return die("root sig", hr);
    if (FAILED(hr = dev->lpVtbl->CreateRootSignature(dev, 0, rsb->lpVtbl->GetBufferPointer(rsb), rsb->lpVtbl->GetBufferSize(rsb),
                                                     &IID_ID3D12RootSignature, (void**)&rs))) return die("root sig", hr);
    ID3DBlob* vs = compile("float4 main(float3 p : POSITION) : SV_Position { return float4(p, 1); }", "vs_5_0");
    ID3DBlob* psc = compile("float4 main() : SV_Target { return float4(0.5, 0, 0, 1); }", "ps_5_0");
    ID3DBlob* pss = compile("Texture2D t0 : register(t0);"
                            "float4 main(float4 pos : SV_Position) : SV_Target"
                            "{ return t0.Load(int3(pos.xy, 0)) + float4(0.125, 0, 0, 0); }", "ps_5_0");
    if (!vs || !psc || !pss) return die("shaders", E_FAIL);
    ID3D12PipelineState* p_occ = pso(rs, vs, psc, 1, 1, 0x0F);
    ID3D12PipelineState* p_qt  = pso(rs, vs, psc, 1, 0, 0x00);   /* colour and depth writes off */
    ID3D12PipelineState* p_qu  = pso(rs, vs, psc, 0, 0, 0x00);   /* ... and the depth test off */
    ID3D12PipelineState* p_fill = pso(rs, vs, psc, 0, 0, 0x0F);
    ID3D12PipelineState* p_samp = pso(rs, vs, pss, 0, 0, 0x0F);
    if (!p_occ || !p_qt || !p_qu || !p_fill || !p_samp) return die("pipelines", E_FAIL);

    /* ---- A. the title's query pair -------------------------------------- */
    _putenv("REPORT_LOG=4");
    rsx_report_reset();
    { rsx_report_backend be = { measure, NULL, NULL }; rsx_report_set_backend(&be); }
    CHECK(rsx_zpass_init(dev, 2048) == 1, "occlusion query heap");
    D3D12_VIEWPORT vp = {0, 0, (float)W, (float)H, 0.0f, 1.0f};
    D3D12_RECT sc = {0, 0, (LONG)W, (LONG)H};
    cl->lpVtbl->OMSetRenderTargets(cl, 1, &rtv, FALSE, &dsv);
    { const float c0[4] = {0, 0, 0, 1}; cl->lpVtbl->ClearRenderTargetView(cl, rtv, c0, 0, NULL); }
    cl->lpVtbl->ClearDepthStencilView(cl, dsv, D3D12_CLEAR_FLAG_DEPTH, 1.0f, 0, 0, NULL);
    cl->lpVtbl->RSSetViewports(cl, 1, &vp); cl->lpVtbl->RSSetScissorRects(cl, 1, &sc);
    cl->lpVtbl->SetGraphicsRootSignature(cl, rs);
    cl->lpVtbl->IASetPrimitiveTopology(cl, D3D_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
    cl->lpVtbl->IASetVertexBuffers(cl, 0, 1, &vbv);
    cl->lpVtbl->SetPipelineState(cl, p_occ);
    cl->lpVtbl->DrawInstanced(cl, 6, 1, 0, 0);                    /* the scene's depth */

    rsx_report_method(RSX_M_SET_CONTEXT_DMA_REPORT, RSX_DMA_HOST_BUFFER);
    for (int pass = 0; pass < 2; pass++) {                        /* func_00131A80(obj, pass) */
        rsx_report_method(RSX_M_CLEAR_REPORT_VALUE, 1);
        rsx_report_method(RSX_M_ZPASS_PIXEL_COUNT_ENABLE, 1);
        const int qi = rsx_zpass_begin(cl, rsx_report_draw_tag());
        cl->lpVtbl->SetPipelineState(cl, pass ? p_qu : p_qt);
        cl->lpVtbl->DrawInstanced(cl, 6, 1, 6, 0);
        rsx_zpass_end(cl, qi);
        CHECK(qi == pass, "query %d", qi);
        rsx_report_method(RSX_M_GET_REPORT, (1u << 24) | (0x14080u + 16u * (uint32_t)pass));
        rsx_report_method(RSX_M_ZPASS_PIXEL_COUNT_ENABLE, 0);
    }
    CHECK(rsx_report_pending() == 2 && vm_read32(0x40414088u) == 0 && s_measures == 0,
          "both reports pending, guest memory untouched");
    { const uint32_t ea = 0x40414080u, len = 32u;                 /* func_000E43AC's 4x2 Y16_X16 */
      rsx_report_begin_draw(&ea, &len, 1); }
    CHECK(s_measures == 1 && rsx_report_pending() == 0, "one measurement for both (%d)", s_measures);
    const uint32_t vis = vm_read32(0x40414088u), all = vm_read32(0x40414098u);
    CHECK(vis == 256u, "depth-tested box: %u samples, want 256 (16x16 in front of the occluder)", vis);
    CHECK(all == 512u, "untested box: %u samples, want 512 (32x16)", all);
    CHECK(vm_read32(0x4041408Cu) == 0u && vm_read32(0x4041409Cu) == 0u, "pad words 0");
    CHECK((vm_read32(0x40414080u) | vm_read32(0x40414084u)) != 0u, "timer written");
    printf("A: visible fraction %u/%u = %.3f\n", vis, all, all ? (double)vis / all : 0.0);

    /* ---- B. copy-on-sample ---------------------------------------------- */
    cl->lpVtbl->OMSetRenderTargets(cl, 1, &rtv, FALSE, &dsv);
    cl->lpVtbl->RSSetViewports(cl, 1, &vp); cl->lpVtbl->RSSetScissorRects(cl, 1, &sc);
    cl->lpVtbl->SetGraphicsRootSignature(cl, rs);
    cl->lpVtbl->IASetPrimitiveTopology(cl, D3D_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
    cl->lpVtbl->IASetVertexBuffers(cl, 0, 1, &vbv);
    { const float c0[4] = {0.25f, 0, 0, 1}; cl->lpVtbl->ClearRenderTargetView(cl, rtv, c0, 0, NULL); }
    cl->lpVtbl->SetPipelineState(cl, p_fill);
    cl->lpVtbl->DrawInstanced(cl, 6, 1, 12, 0);                   /* target := 0.5 red */
    rsx_d3d12_snapshot_copy(cl, snap, &snap_st, rt, D3D12_RESOURCE_STATE_RENDER_TARGET);
    CHECK(snap_st == D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE, "copy left in PIXEL_SHADER_RESOURCE");
    cl->lpVtbl->SetDescriptorHeaps(cl, 1, &srvh);
    cl->lpVtbl->SetGraphicsRootDescriptorTable(cl, 0, srv_gpu);
    cl->lpVtbl->SetPipelineState(cl, p_samp);
    cl->lpVtbl->DrawInstanced(cl, 6, 1, 12, 0);                   /* target := copy + 0.125 */
    rsx_d3d12_snapshot_copy(cl, snap, &snap_st, rt, D3D12_RESOURCE_STATE_RENDER_TARGET);
    CHECK(snap_st == D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE, "second copy left in PIXEL_SHADER_RESOURCE");
    cl->lpVtbl->DrawInstanced(cl, 6, 1, 12, 0);                   /* the next such draw: copy + 0.125 */
    { D3D12_RESOURCE_BARRIER b = {0};
      b.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION; b.Transition.pResource = rt;
      b.Transition.Subresource = D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES;
      b.Transition.StateBefore = D3D12_RESOURCE_STATE_RENDER_TARGET;
      b.Transition.StateAfter = D3D12_RESOURCE_STATE_COPY_SOURCE;
      cl->lpVtbl->ResourceBarrier(cl, 1, &b);
      D3D12_TEXTURE_COPY_LOCATION tl = {0}, bl = {0};
      tl.pResource = rt; tl.Type = D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX;
      bl.pResource = rb; bl.Type = D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT;
      bl.PlacedFootprint.Footprint.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
      bl.PlacedFootprint.Footprint.Width = W; bl.PlacedFootprint.Footprint.Height = H;
      bl.PlacedFootprint.Footprint.Depth = 1; bl.PlacedFootprint.Footprint.RowPitch = PITCH;
      cl->lpVtbl->CopyTextureRegion(cl, &bl, 0, 0, 0, &tl, NULL); }
    run_and_wait();
    if (FAILED(hr = dev->lpVtbl->GetDeviceRemovedReason(dev))) return die("device removed", hr);
    { uint8_t* out = NULL; D3D12_RANGE rr = {0, (SIZE_T)PITCH * H};
      rb->lpVtbl->Map(rb, 0, &rr, (void**)&out);
      unsigned bad = 0;
      for (unsigned y = 0; y < H; y++)
          for (unsigned x = 0; x < W; x++) {
              const uint8_t* p = out + y * PITCH + x * 4;
              if (abs((int)p[0] - 192) > 1 || p[1] || p[2] || p[3] != 255) {
                  if (bad++ < 4) printf("  (%u,%u) = %u %u %u %u\n", x, y, p[0], p[1], p[2], p[3]);
              }
          }
      printf("B: target after two copy + 0.125 passes = %u (want 192), %u pixels off\n", out[0], bad);
      CHECK(bad == 0, "copy-on-sample result");
      D3D12_RANGE wr = {0, 0}; rb->lpVtbl->Unmap(rb, 0, &wr); }

    /* ---- C. REPORT_GPU: the record texels composed on the GPU --------------- */
    _putenv("REPORT_GPU=1"); _putenv("REPORT_GPU_VERIFY=1");
    rsx_report_reset();
    { rsx_report_backend be;
      memset(&be, 0, sizeof be);
      be.measure = measure; be.draw_reads = c_draw_reads; be.plan_ok = c_plan_ok;
      rsx_report_set_backend(&be); }
    s_measures = 0;
    /* the pipeline as the game makes it: on its own thread at device init; plan_ok says no until it is ready */
    rsx_rgpu_prewarm(dev, 2048u);
    { int i = 0;
      while (i < 10000 && !rsx_rgpu_ready(dev, 0xF5u, 4u, 2u)) { Sleep(1); i++; }
      CHECK(rsx_rgpu_ready(dev, 0xF5u, 4u, 2u) == 1, "C: the prewarmed pipeline is ready (%d ms)", i); }
    ID3D12Resource* prb = NULL;
    bd.Width = 8u * 1024u;
    if (FAILED(hr = dev->lpVtbl->CreateCommittedResource(dev, &hrb, D3D12_HEAP_FLAG_NONE, &bd,
            D3D12_RESOURCE_STATE_COPY_DEST, NULL, &IID_ID3D12Resource, (void**)&prb))) return die("readback C", hr);
    quad(v + 54, 24.0f, 40.0f, 56.0f, 48.0f, 0.5f);   /* light 2's box: 32x8, x < 32 behind the occluder */
    rsx_rgpu_list_begin();
    cl->lpVtbl->OMSetRenderTargets(cl, 1, &rtv, FALSE, &dsv);
    cl->lpVtbl->ClearDepthStencilView(cl, dsv, D3D12_CLEAR_FLAG_DEPTH, 1.0f, 0, 0, NULL);
    cl->lpVtbl->RSSetViewports(cl, 1, &vp); cl->lpVtbl->RSSetScissorRects(cl, 1, &sc);
    cl->lpVtbl->SetGraphicsRootSignature(cl, rs);
    cl->lpVtbl->IASetPrimitiveTopology(cl, D3D_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
    cl->lpVtbl->IASetVertexBuffers(cl, 0, 1, &vbv);
    cl->lpVtbl->SetPipelineState(cl, p_occ);
    cl->lpVtbl->DrawInstanced(cl, 6, 1, 0, 0);                    /* the occluder's depth */
    rsx_report_method(RSX_M_SET_CONTEXT_DMA_REPORT, RSX_DMA_HOST_BUFFER);
    uint32_t ids[3] = {0, 0, 0};
    int planned = 0, composed = 0, again = 0;
    for (int L = 0; L < 3; L++) {
        const uint32_t io = 0x14100u + 0x20u * (uint32_t)L;      /* this light's record pair */
        for (int pass = 0; pass < 2; pass++) {
            rsx_report_method(RSX_M_CLEAR_REPORT_VALUE, 1);
            rsx_report_method(RSX_M_ZPASS_PIXEL_COUNT_ENABLE, 1);
            const int qi = rsx_zpass_begin(cl, rsx_report_draw_tag());
            if (L == 2 && pass == 0) rsx_zpass_set_div(qi, 3u);   /* RES_SCALE: rsx_rs_norm_count(256, 3) = 85 */
            cl->lpVtbl->SetGraphicsRootSignature(cl, rs);
            cl->lpVtbl->SetPipelineState(cl, pass ? p_qu : p_qt);
            cl->lpVtbl->DrawInstanced(cl, 6, 1, L == 1 ? 18 : 6, 0);
            rsx_zpass_end(cl, qi);
            rsx_report_method(RSX_M_GET_REPORT, (1u << 24) | (io + 16u * (uint32_t)pass));
            rsx_report_method(RSX_M_ZPASS_PIXEL_COUNT_ENABLE, 0);
        }
        rsx_state st;                                            /* the consumer: unit 0 = the 4x2 Y16_X16 pair */
        memset(&st, 0, sizeof st);
        st.textures[0].offset = io; st.textures[0].format = 0x0001F52Au; st.textures[0].control0 = 0x80078000u;
        st.textures[0].image_rect = (4u << 16) | 2u; st.textures[0].control3 = (1u << 20) | 16u;
        rsx_report_begin(&st);
        if (rsx_report_unit_plans(&ids[L]) == 1u) planned++;
        composed += rsx_rgpu_compose(cl, ids[L]) == 1;          /* the replay, before the consumer's draw */
        again += rsx_rgpu_compose(cl, ids[L]) == 0;              /* its next record: composed already */
    }
    CHECK(planned == 3 && composed == 3 && again == 3, "C: 3 consumers planned (%d), composed once each (%d, %d)",
          planned, composed, again);
    CHECK(s_measures == 0 && rsx_report_pending() == 6 && vm_read32(0x40414108u) == 0u,
          "C: nothing measured, 6 reports pending, memory untouched");
    for (int L = 0; L < 3; L++) c_copy_out(prb, ids[L], (UINT64)L * 1024u);
    rsx_rgpu_list_end(cl);
    rsx_zpass_resolve(cl);
    run_and_wait();
    rsx_zpass_collect();
    rsx_rgpu_collected();
    /* a later list: light 0 composed from the collected samples (no query of its segments here) */
    rsx_rgpu_list_begin();
    CHECK(rsx_rgpu_compose(cl, ids[0]) == 1, "C: composed again in a new list");
    c_copy_out(prb, ids[0], 3u * 1024u);
    rsx_rgpu_list_end(cl);
    run_and_wait();
    rsx_rgpu_collected();
    rsx_report_sync("reference");                                /* the exact path's records */
    CHECK(rsx_report_pending() == 0 && s_measures == 1, "C: delivered at the reference, one measurement (%d)", s_measures);
    /* after the delivery: light 1 composed from its written value */
    rsx_rgpu_list_begin();
    CHECK(rsx_rgpu_compose(cl, ids[1]) == 1, "C: composed after the delivery");
    c_copy_out(prb, ids[1], 4u * 1024u);
    rsx_rgpu_list_end(cl);
    run_and_wait();
    rsx_rgpu_collected();
    { static const uint32_t want[3][2] = { {256u, 512u}, {192u, 256u}, {85u, 512u} };
      const uint8_t* out = NULL;
      D3D12_RANGE rr = {0, 8u * 1024u};
      prb->lpVtbl->Map(prb, 0, &rr, (void**)&out);
      rsx_tex_layout tl;
      rsx_texture_layout_pitched(0xF5u, 4u, 2u, 16u, &tl);
      for (int k = 0; k < 5; k++) {
          const int L = k < 3 ? k : (k == 3 ? 0 : 1);
          const uint32_t ea = 0x40414100u + 0x20u * (uint32_t)L;
          uint8_t mem[32], texels[32];
          for (int i = 0; i < 32; i++) mem[i] = s_io[ea - 0x40400000u + (uint32_t)i];
          rsx_texture_decode(texels, 16u, mem, 4u, 2u, &tl, 0);  /* what the CPU upload would hold */
          const int same = !memcmp(out + k * 1024, texels, 16) && !memcmp(out + k * 1024 + 256, texels + 16, 16);
          CHECK(same, "C: copy %d (light %d): composed texels = the CPU decode of the delivered records", k, L);
          CHECK(vm_read32(ea + 8u) == want[L][0] && vm_read32(ea + 24u) == want[L][1],
                "C: light %d records %u / %u, want %u / %u", L, vm_read32(ea + 8u), vm_read32(ea + 24u),
                want[L][0], want[L][1]);
      }
      D3D12_RANGE wr = {0, 0}; prb->lpVtbl->Unmap(prb, 0, &wr); }
    { unsigned long long cmp = 0, bad = 0;
      rsx_report_verify_counts(&cmp, &bad);
      CHECK(cmp >= 6 && bad == 0, "C: REPORT_GPU_VERIFY compared %llu delivered values with the GPU's, %llu differ",
            cmp, bad); }
    printf("C: lights 256/512, 192/256, 85/512 composed on the GPU and delivered alike\n");

    /* ---- D. (review) a row whose queries are not one run -------------------
     * Segment t's box, an unrelated query (segment 1, long closed: its count
     * goes nowhere), segment t's box again -- the compose sums only t's two
     * queries (512), as the collect does; row 1, with nothing pending, holds
     * memory's words. */
    { const uint32_t io = 0x14180u, ea = 0x40400000u + io;
      vm_write32(ea + 16u, 0x01020304u); vm_write32(ea + 20u, 0x05060708u);
      vm_write32(ea + 24u, 0x0A0B0C0Du); vm_write32(ea + 28u, 0x11223344u);
      rsx_rgpu_list_begin();
      cl->lpVtbl->OMSetRenderTargets(cl, 1, &rtv, FALSE, &dsv);
      cl->lpVtbl->ClearDepthStencilView(cl, dsv, D3D12_CLEAR_FLAG_DEPTH, 1.0f, 0, 0, NULL);
      cl->lpVtbl->RSSetViewports(cl, 1, &vp); cl->lpVtbl->RSSetScissorRects(cl, 1, &sc);
      cl->lpVtbl->SetGraphicsRootSignature(cl, rs);
      cl->lpVtbl->IASetPrimitiveTopology(cl, D3D_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
      cl->lpVtbl->IASetVertexBuffers(cl, 0, 1, &vbv);
      cl->lpVtbl->SetPipelineState(cl, p_occ);
      cl->lpVtbl->DrawInstanced(cl, 6, 1, 0, 0);                  /* the occluder */
      rsx_report_method(RSX_M_CLEAR_REPORT_VALUE, 1);
      rsx_report_method(RSX_M_ZPASS_PIXEL_COUNT_ENABLE, 1);
      const uint32_t t = rsx_report_draw_tag();
      const uint32_t segs[3] = { t, 1u, t };
      for (int k = 0; k < 3; k++) {
          const int qi = rsx_zpass_begin(cl, segs[k]);
          cl->lpVtbl->SetPipelineState(cl, k == 1 ? p_qu : p_qt);
          cl->lpVtbl->DrawInstanced(cl, 6, 1, k == 1 ? 12 : 6, 0);  /* box / the full screen / box */
          rsx_zpass_end(cl, qi);
      }
      rsx_report_method(RSX_M_GET_REPORT, (1u << 24) | io);
      rsx_report_method(RSX_M_ZPASS_PIXEL_COUNT_ENABLE, 0);
      rsx_state st;
      memset(&st, 0, sizeof st);
      st.textures[0].offset = io; st.textures[0].format = 0x0001F52Au; st.textures[0].control0 = 0x80078000u;
      st.textures[0].image_rect = (4u << 16) | 2u; st.textures[0].control3 = (1u << 20) | 16u;
      rsx_report_begin(&st);
      uint32_t id = 0;
      CHECK(rsx_report_unit_plans(&id) == 1u && rsx_rgpu_compose(cl, id) == 1, "D: planned and composed");
      c_copy_out(prb, id, 5u * 1024u);
      rsx_rgpu_list_end(cl);
      rsx_zpass_resolve(cl);
      run_and_wait();
      rsx_zpass_collect();
      rsx_rgpu_collected();
      rsx_report_sync("reference");
      const uint8_t* out = NULL;
      D3D12_RANGE rr = {5u * 1024u, 6u * 1024u};
      prb->lpVtbl->Map(prb, 0, &rr, (void**)&out);
      rsx_tex_layout tl;
      rsx_texture_layout_pitched(0xF5u, 4u, 2u, 16u, &tl);
      uint8_t mem[32], texels[32];
      for (int i = 0; i < 32; i++) mem[i] = s_io[ea - 0x40400000u + (uint32_t)i];
      rsx_texture_decode(texels, 16u, mem, 4u, 2u, &tl, 0);
      const uint8_t* got = out + 5 * 1024;
      CHECK(!memcmp(got, texels, 16) && !memcmp(got + 256, texels + 16, 16),
            "D: composed texels = the CPU decode of the delivered record and memory's row");
      CHECK(vm_read32(ea + 8u) == 512u && vm_read32(ea + 16u) == 0x01020304u,
            "D: t's two queries summed: %u, want 512; the raw row kept", vm_read32(ea + 8u));
      D3D12_RANGE wr = {0, 0}; prb->lpVtbl->Unmap(prb, 0, &wr);
      printf("D: a row's queries out of one run: %u (512), composed alike\n", vm_read32(ea + 8u)); }

    if (iq) {
        const UINT64 n = iq->lpVtbl->GetNumStoredMessages(iq);
        unsigned errors = 0;
        for (UINT64 i = 0; i < n; i++) {
            SIZE_T len = 0; iq->lpVtbl->GetMessage(iq, i, NULL, &len);
            D3D12_MESSAGE* msg = (D3D12_MESSAGE*)malloc(len);
            if (msg && SUCCEEDED(iq->lpVtbl->GetMessage(iq, i, msg, &len)) &&
                msg->Severity <= D3D12_MESSAGE_SEVERITY_ERROR) {
                errors++; printf("  debug layer: %s\n", msg->pDescription);
            }
            free(msg);
        }
        CHECK(errors == 0, "debug layer errors: %u", errors);
    }
    printf("test_report_d3d12: %d passed, %d failed\n", s_pass, s_fail);
    return s_fail ? 1 : 0;
}
