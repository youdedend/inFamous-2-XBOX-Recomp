/*
 * ps3recomp - texture packs on a real D3D12 device (WARP): the runtime's
 * loader, copy queue, fences, views and sampler LOD shift
 * (rsx_texpack_rt.h), the code rsx_d3d12_backend.c runs. Synthetic files only.
 *
 * A. Upload: a 64x64 RGBA8 DDS with 7 levels (each level one known colour)
 *    and a BC1 DDS go through tp_load -> the loader's COPY queue (texture
 *    created COMMON, no barriers); the direct queue then copies every
 *    subresource out (implicit promotion of a decayed COMMON texture): the
 *    texels / blocks are bit-identical to the file.
 * B. PNG + generated mips: a 32x32 PNG becomes a 6-level chain whose level 1
 *    is the gamma-space box filter of level 0. The scan's VRAM estimate of a
 *    PNG (from its IHDR) and of a DDS (its size).
 * C. LOD with a 4x replacement (s = 2) of a 16x16 original, drawn through a
 *    view with tp_view_levels and a sampler from tp_samp_shift / tp_samp_lod
 *    (as samp_write builds it), point-sampled:
 *      - 1:1 screen footprint of the ORIGINAL (16x16 target): level 2 -- the
 *        replacement level that has the original's size;
 *      - magnified (64x64 target): level 0, the new detail;
 *      - guest max LOD 0 (pinned) on a 4x4 target: level 2, never coarser;
 *      - guest min LOD 1 on the 16x16 target: level 3;
 *      - a non-mip guest filter on a 4x4 target: level 2 (minify = mip,
 *        levels [0, s]); with minify = guest: level 0;
 *      - a one-level guest with a mip filter, 1x1 target: level 2 (the view
 *        ends at glv + s levels: never past the guest's coarsest level).
 * D. Lifetimes: a released replacement survives until the direct-queue fence
 *    value of its batch and its copy fence have both passed.
 * E. A finished upload becomes usable only once its copy fence has passed;
 *    one that finishes after packs were switched off is released, not kept.
 * H. The render-thread path a slot takes (tp_rt_identify -> tp_rt_bind ->
 *    loader -> copy fence -> bound), against a pack index made by
 *    tp_apply_snapshot: a full-hash hit loads and binds; a texture whose mip
 *    tail differs matches by its level-0 hash; a pack file naming another
 *    size is refused; a one-colour texture, a UN texture and bytes an RSX
 *    copy wrote are never replaced; a 3D / border format word keeps the
 *    original; content changing at a key marks it dynamic (no dump) but it is
 *    still looked up (critique M1); a new load is asked for only if it fits
 *    the VRAM budget beside the resident replacements and the loads in
 *    flight (one file bigger than the whole budget loads alone).
 * G. VRAM budget: least recently bound first, never one bound in the last two
 *    frames, until the use is under 90% of the budget; under the budget,
 *    stale ones go when a held-back load needs the room (G2), and when the
 *    replacement views run low (G3: a long session of small replacements).
 * F. TEXPACK_VERIFY: an identity DDS (the guest's DXT1 blocks, every level)
 *    of a synthetic guest texture is reported identical; with one guest
 *    byte changed, it differs; a PNG of the CPU decode of level 0 is
 *    identical at level 0.
 * Runs with the D3D12 debug layer and GPU-based validation when the Graphics
 * Tools are installed: any error message (a state the copy / direct queue
 * did not promote, a released resource still referenced) fails the test.
 *
 * Windows only. From external/ps3recomp:
 *   clang-cl /nologo /O1 -I include -I libs/video libs/video/tests/test_texpack_d3d12.c
 *     libs/video/rsx_texture_layout.c d3d12.lib dxgi.lib d3dcompiler.lib dxguid.lib
 *     /Fe:T/test_texpack_d3d12.exe
 */
#include "rsx_texpack_rt.h"
#include <d3dcompiler.h>
#include <stdio.h>
#pragma comment(lib, "d3d12.lib")
#pragma comment(lib, "dxgi.lib")
#pragma comment(lib, "d3dcompiler.lib")
#pragma comment(lib, "dxguid.lib")

/* what the runtime links against in the game */
const char* ppu_vfs_root = ".";
uint8_t* vm_base;                    /* guest memory: test F points it at a synthetic texture */
const char* cellGame_get_title_id(void) { return "TEST00000"; }

static int g_fail, g_pass;
static uint32_t g_seed = 777u;
static void fill(uint8_t* p, size_t n) { for (size_t i = 0; i < n; i++) { g_seed = g_seed * 1664525u + 1013904223u; p[i] = (uint8_t)(g_seed >> 16); } }
#define CHECK(c) do { if (c) g_pass++; else { g_fail++; printf("FAIL %s:%d  %s\n", __FILE__, __LINE__, #c); } } while (0)

static ID3D12Device* D; static ID3D12CommandQueue* Q; static ID3D12CommandAllocator* A; static ID3D12GraphicsCommandList* L;
static ID3D12Fence* F; static uint64_t FV; static HANDLE EV;

static void submit_wait(void)
{
    L->lpVtbl->Close(L);
    ID3D12CommandList* ls[1] = { (ID3D12CommandList*)L };
    Q->lpVtbl->ExecuteCommandLists(Q, 1, ls);
    Q->lpVtbl->Signal(Q, F, ++FV);
    if (F->lpVtbl->GetCompletedValue(F) < FV) { F->lpVtbl->SetEventOnCompletion(F, FV, EV); WaitForSingleObject(EV, 10000); }
    A->lpVtbl->Reset(A);
    L->lpVtbl->Reset(L, A, NULL);
}

static ID3D12Resource* buffer(uint64_t n, D3D12_HEAP_TYPE t, D3D12_RESOURCE_STATES st)
{
    D3D12_HEAP_PROPERTIES hp; memset(&hp, 0, sizeof hp); hp.Type = t;
    D3D12_RESOURCE_DESC bd; memset(&bd, 0, sizeof bd);
    bd.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER; bd.Width = n; bd.Height = 1; bd.DepthOrArraySize = 1; bd.MipLevels = 1;
    bd.SampleDesc.Count = 1; bd.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
    ID3D12Resource* r = NULL;
    D->lpVtbl->CreateCommittedResource(D, &hp, D3D12_HEAP_FLAG_NONE, &bd, st, NULL, &IID_ID3D12Resource, (void**)&r);
    return r;
}

/* copy subresource `sub` of a COMMON texture out on the direct queue */
static uint8_t* read_sub(ID3D12Resource* tex, UINT sub, uint32_t* rb, uint32_t* rows, uint32_t* pitch)
{
    D3D12_RESOURCE_DESC td; tex->lpVtbl->GetDesc(tex, &td);
    D3D12_PLACED_SUBRESOURCE_FOOTPRINT fp; UINT nr; UINT64 rs, total;
    D->lpVtbl->GetCopyableFootprints(D, &td, sub, 1, 0, &fp, &nr, &rs, &total);
    ID3D12Resource* rbk = buffer(total, D3D12_HEAP_TYPE_READBACK, D3D12_RESOURCE_STATE_COPY_DEST);
    D3D12_TEXTURE_COPY_LOCATION dst, src; memset(&dst, 0, sizeof dst); memset(&src, 0, sizeof src);
    dst.pResource = rbk; dst.Type = D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT; dst.PlacedFootprint = fp;
    src.pResource = tex; src.Type = D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX; src.SubresourceIndex = sub;
    L->lpVtbl->CopyTextureRegion(L, &dst, 0, 0, 0, &src, NULL);
    submit_wait();
    uint8_t* m = NULL; D3D12_RANGE r = {0, (SIZE_T)total};
    rbk->lpVtbl->Map(rbk, 0, &r, (void**)&m);
    uint8_t* out = (uint8_t*)malloc((size_t)total);
    memcpy(out, m, (size_t)total);
    D3D12_RANGE w = {0, 0}; rbk->lpVtbl->Unmap(rbk, 0, &w);
    rbk->lpVtbl->Release(rbk);
    *rb = (uint32_t)rs; *rows = nr; *pitch = fp.Footprint.RowPitch;
    return out;
}

static const uint8_t LEVEL_RGBA[8][4] = { {255, 0, 0, 255}, {0, 255, 0, 255}, {0, 0, 255, 255}, {255, 255, 0, 255},
                                          {255, 0, 255, 255}, {0, 255, 255, 255}, {128, 128, 128, 255}, {255, 255, 255, 255} };

static int write_file(const wchar_t* p, const void* d, size_t n) { return tp_write_atomic(p, d, n, 1) < 0 ? -1 : 0; }

/* a DDS whose level k is LEVEL_RGBA[k] */
static uint8_t* level_dds(uint32_t w, uint32_t lv, size_t* n)
{
    uint8_t hd[148]; const size_t hn = tp_dds_header(hd, TP_DXGI_R8G8B8A8_UNORM, w, w, lv, 0);
    size_t tot = hn;
    for (uint32_t m = 0; m < lv; m++) { const uint32_t s = (w >> m) ? (w >> m) : 1; tot += (size_t)s * s * 4; }
    uint8_t* f = (uint8_t*)malloc(tot); memcpy(f, hd, hn);
    size_t at = hn;
    for (uint32_t m = 0; m < lv; m++) { const uint32_t s = (w >> m) ? (w >> m) : 1;
        for (uint32_t i = 0; i < s * s; i++) memcpy(f + at + i * 4, LEVEL_RGBA[m], 4); at += (size_t)s * s * 4; }
    *n = tot;
    return f;
}

/* ---------------------------------------------------------------------------
 * a point-sampled full-screen draw into a WxW RGBA8 target; returns texel (0,0)
 * -----------------------------------------------------------------------*/
static ID3D12RootSignature* RS; static ID3D12PipelineState* PSO;
static ID3D12DescriptorHeap *SRVH, *SMPH, *RTVH;
static const char* HLSL =
    "struct V { float4 p : SV_Position; float2 uv : TEXCOORD0; };\n"
    "V vs(uint id : SV_VertexID) { V o; float2 t = float2((id << 1) & 2, id & 2); o.uv = t; o.p = float4(t * float2(2, -2) + float2(-1, 1), 0, 1); return o; }\n"
    "Texture2D tx : register(t0); SamplerState sm : register(s0);\n"
    "float4 ps(V i) : SV_Target { return tx.Sample(sm, i.uv); }\n";

static int pipe_init(void)
{
    D3D12_DESCRIPTOR_RANGE rg[2]; memset(rg, 0, sizeof rg);
    rg[0].RangeType = D3D12_DESCRIPTOR_RANGE_TYPE_SRV; rg[0].NumDescriptors = 1;
    rg[1].RangeType = D3D12_DESCRIPTOR_RANGE_TYPE_SAMPLER; rg[1].NumDescriptors = 1;
    D3D12_ROOT_PARAMETER rp[2]; memset(rp, 0, sizeof rp);
    for (int i = 0; i < 2; i++) { rp[i].ParameterType = D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE; rp[i].DescriptorTable.NumDescriptorRanges = 1;
                                  rp[i].DescriptorTable.pDescriptorRanges = &rg[i]; rp[i].ShaderVisibility = D3D12_SHADER_VISIBILITY_PIXEL; }
    D3D12_ROOT_SIGNATURE_DESC rd; memset(&rd, 0, sizeof rd); rd.NumParameters = 2; rd.pParameters = rp;
    ID3DBlob *sig = NULL, *err = NULL;
    if (FAILED(D3D12SerializeRootSignature(&rd, D3D_ROOT_SIGNATURE_VERSION_1, &sig, &err))) return -1;
    D->lpVtbl->CreateRootSignature(D, 0, sig->lpVtbl->GetBufferPointer(sig), sig->lpVtbl->GetBufferSize(sig), &IID_ID3D12RootSignature, (void**)&RS);
    ID3DBlob *vsb = NULL, *psb = NULL;
    if (FAILED(D3DCompile(HLSL, strlen(HLSL), "t", NULL, NULL, "vs", "vs_5_0", 0, 0, &vsb, &err)) ||
        FAILED(D3DCompile(HLSL, strlen(HLSL), "t", NULL, NULL, "ps", "ps_5_0", 0, 0, &psb, &err))) {
        printf("shader: %s\n", err ? (const char*)err->lpVtbl->GetBufferPointer(err) : "?"); return -1; }
    D3D12_GRAPHICS_PIPELINE_STATE_DESC pd; memset(&pd, 0, sizeof pd);
    pd.pRootSignature = RS;
    pd.VS.pShaderBytecode = vsb->lpVtbl->GetBufferPointer(vsb); pd.VS.BytecodeLength = vsb->lpVtbl->GetBufferSize(vsb);
    pd.PS.pShaderBytecode = psb->lpVtbl->GetBufferPointer(psb); pd.PS.BytecodeLength = psb->lpVtbl->GetBufferSize(psb);
    pd.BlendState.RenderTarget[0].RenderTargetWriteMask = 0xF;
    pd.SampleMask = 0xFFFFFFFFu;
    pd.RasterizerState.FillMode = D3D12_FILL_MODE_SOLID; pd.RasterizerState.CullMode = D3D12_CULL_MODE_NONE;
    pd.PrimitiveTopologyType = D3D12_PRIMITIVE_TOPOLOGY_TYPE_TRIANGLE;
    pd.NumRenderTargets = 1; pd.RTVFormats[0] = DXGI_FORMAT_R8G8B8A8_UNORM; pd.SampleDesc.Count = 1;
    if (FAILED(D->lpVtbl->CreateGraphicsPipelineState(D, &pd, &IID_ID3D12PipelineState, (void**)&PSO))) return -1;
    D3D12_DESCRIPTOR_HEAP_DESC hd; memset(&hd, 0, sizeof hd);
    hd.Type = D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV; hd.NumDescriptors = 1; hd.Flags = D3D12_DESCRIPTOR_HEAP_FLAG_SHADER_VISIBLE;
    D->lpVtbl->CreateDescriptorHeap(D, &hd, &IID_ID3D12DescriptorHeap, (void**)&SRVH);
    hd.Type = D3D12_DESCRIPTOR_HEAP_TYPE_SAMPLER;
    D->lpVtbl->CreateDescriptorHeap(D, &hd, &IID_ID3D12DescriptorHeap, (void**)&SMPH);
    hd.Type = D3D12_DESCRIPTOR_HEAP_TYPE_RTV; hd.Flags = D3D12_DESCRIPTOR_HEAP_FLAG_NONE;
    D->lpVtbl->CreateDescriptorHeap(D, &hd, &IID_ID3D12DescriptorHeap, (void**)&RTVH);
    return 0;
}

/* the sampler samp_write builds for `code` (point filters here) */
static void sampler_for(uint64_t code, D3D12_SAMPLER_DESC* sd)
{
    memset(sd, 0, sizeof *sd);
    sd->Filter = (D3D12_FILTER)(((code & 1u) ? 0x10 : 0) | ((code & 2u) ? 0x4 : 0) | ((code & 4u) ? 0x1 : 0));
    sd->AddressU = sd->AddressV = sd->AddressW = D3D12_TEXTURE_ADDRESS_MODE_CLAMP;
    sd->MaxAnisotropy = 1; sd->ComparisonFunc = D3D12_COMPARISON_FUNC_NEVER;
    sd->MinLOD = 0.0f; sd->MaxLOD = (code & 8u) ? D3D12_FLOAT32_MAX : 0.0f;
    if ((code & 8u) && ((code >> 53) & 1u)) {
        sd->MinLOD = (float)((code >> 26) & 0xFFFu) / 256.0f;
        const uint32_t mx = (uint32_t)(code >> 38) & 0xFFFu;
        sd->MaxLOD = mx == 0xFFFu ? D3D12_FLOAT32_MAX : (float)mx / 256.0f;
    }
    float lo, hi; int pm;
    if ((code & TP_SAMP_SHIFTED) && tp_samp_lod(code, &lo, &hi, &pm)) {
        if (pm) sd->Filter = (D3D12_FILTER)(sd->Filter | 0x1);
        sd->MinLOD = lo; sd->MaxLOD = hi;
    }
}

/* draw with the replacement view (mapping identity, `levels` levels) */
static int draw_level(tp_rep* r, uint32_t levels, uint64_t code, uint32_t W)
{
    D3D12_HEAP_PROPERTIES hp; memset(&hp, 0, sizeof hp); hp.Type = D3D12_HEAP_TYPE_DEFAULT;
    D3D12_RESOURCE_DESC td; memset(&td, 0, sizeof td);
    td.Dimension = D3D12_RESOURCE_DIMENSION_TEXTURE2D; td.Width = W; td.Height = W; td.DepthOrArraySize = 1; td.MipLevels = 1;
    td.Format = DXGI_FORMAT_R8G8B8A8_UNORM; td.SampleDesc.Count = 1; td.Flags = D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET;
    ID3D12Resource* rt = NULL;
    D->lpVtbl->CreateCommittedResource(D, &hp, D3D12_HEAP_FLAG_NONE, &td, D3D12_RESOURCE_STATE_RENDER_TARGET, NULL, &IID_ID3D12Resource, (void**)&rt);
    D3D12_CPU_DESCRIPTOR_HANDLE rtv; RTVH->lpVtbl->GetCPUDescriptorHandleForHeapStart(RTVH, &rtv);
    D->lpVtbl->CreateRenderTargetView(D, rt, NULL, rtv);
    /* the replacement's view, built by the runtime, copied as the backend's tc_copy_desc does */
    const SIZE_T v = tp_rt_rep_view(r, D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING, 0, levels);
    D3D12_CPU_DESCRIPTOR_HANDLE dst, src; SRVH->lpVtbl->GetCPUDescriptorHandleForHeapStart(SRVH, &dst); src.ptr = v;
    D->lpVtbl->CopyDescriptorsSimple(D, 1, dst, src, D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV);
    D3D12_SAMPLER_DESC sd; sampler_for(code, &sd);
    D3D12_CPU_DESCRIPTOR_HANDLE sh; SMPH->lpVtbl->GetCPUDescriptorHandleForHeapStart(SMPH, &sh);
    D->lpVtbl->CreateSampler(D, &sd, sh);
    ID3D12DescriptorHeap* hs[2] = { SRVH, SMPH };
    L->lpVtbl->SetDescriptorHeaps(L, 2, hs);
    L->lpVtbl->SetGraphicsRootSignature(L, RS);
    D3D12_GPU_DESCRIPTOR_HANDLE g0, g1;
    SRVH->lpVtbl->GetGPUDescriptorHandleForHeapStart(SRVH, &g0); SMPH->lpVtbl->GetGPUDescriptorHandleForHeapStart(SMPH, &g1);
    L->lpVtbl->SetGraphicsRootDescriptorTable(L, 0, g0); L->lpVtbl->SetGraphicsRootDescriptorTable(L, 1, g1);
    L->lpVtbl->SetPipelineState(L, PSO);
    D3D12_VIEWPORT vp = {0, 0, (float)W, (float)W, 0, 1}; D3D12_RECT sc = {0, 0, (LONG)W, (LONG)W};
    L->lpVtbl->RSSetViewports(L, 1, &vp); L->lpVtbl->RSSetScissorRects(L, 1, &sc);
    L->lpVtbl->OMSetRenderTargets(L, 1, &rtv, FALSE, NULL);
    L->lpVtbl->IASetPrimitiveTopology(L, D3D_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
    L->lpVtbl->DrawInstanced(L, 3, 1, 0, 0);
    D3D12_RESOURCE_BARRIER b; memset(&b, 0, sizeof b);
    b.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION; b.Transition.pResource = rt; b.Transition.Subresource = 0;
    b.Transition.StateBefore = D3D12_RESOURCE_STATE_RENDER_TARGET; b.Transition.StateAfter = D3D12_RESOURCE_STATE_COPY_SOURCE;
    L->lpVtbl->ResourceBarrier(L, 1, &b);
    submit_wait();
    uint32_t rb, rows, pitch;
    uint8_t* px = read_sub(rt, 0, &rb, &rows, &pitch);
    int lvl = -1;
    for (int k = 0; k < 8; k++) if (!memcmp(px, LEVEL_RGBA[k], 4)) lvl = k;
    free(px);
    rt->lpVtbl->Release(rt);
    return lvl;
}

int main(void)
{
    _putenv("TEXPACK_VERIFY=1");      /* test F (tp_cfg_verify reads it once) */
    int debug_layer = 0, gbv = 0;
    { ID3D12Debug* dbg = NULL;
      if (SUCCEEDED(D3D12GetDebugInterface(&IID_ID3D12Debug, (void**)&dbg)) && dbg) {
          dbg->lpVtbl->EnableDebugLayer(dbg); debug_layer = 1;
          ID3D12Debug1* d1 = NULL;
          if (SUCCEEDED(dbg->lpVtbl->QueryInterface(dbg, &IID_ID3D12Debug1, (void**)&d1)) && d1) {
              d1->lpVtbl->SetEnableGPUBasedValidation(d1, TRUE); gbv = 1; d1->lpVtbl->Release(d1);
          }
      } }
    IDXGIFactory4* fac = NULL;
    if (FAILED(CreateDXGIFactory1(&IID_IDXGIFactory4, (void**)&fac))) { printf("no DXGI\n"); return 1; }
    IDXGIAdapter* warp = NULL;
    fac->lpVtbl->EnumWarpAdapter(fac, &IID_IDXGIAdapter, (void**)&warp);
    if (FAILED(D3D12CreateDevice((IUnknown*)warp, D3D_FEATURE_LEVEL_11_0, &IID_ID3D12Device, (void**)&D))) { printf("no WARP device\n"); return 1; }
    ID3D12InfoQueue* iq = NULL;
    if (debug_layer) D->lpVtbl->QueryInterface(D, &IID_ID3D12InfoQueue, (void**)&iq);
    printf("WARP device, debug layer %s%s\n", iq ? "on" : "not installed", iq && gbv ? " + GPU-based validation" : "");
    D3D12_COMMAND_QUEUE_DESC qd; memset(&qd, 0, sizeof qd); qd.Type = D3D12_COMMAND_LIST_TYPE_DIRECT;
    D->lpVtbl->CreateCommandQueue(D, &qd, &IID_ID3D12CommandQueue, (void**)&Q);
    D->lpVtbl->CreateCommandAllocator(D, D3D12_COMMAND_LIST_TYPE_DIRECT, &IID_ID3D12CommandAllocator, (void**)&A);
    D->lpVtbl->CreateCommandList(D, 0, D3D12_COMMAND_LIST_TYPE_DIRECT, A, NULL, &IID_ID3D12GraphicsCommandList, (void**)&L);
    D->lpVtbl->CreateFence(D, 0, D3D12_FENCE_FLAG_NONE, &IID_ID3D12Fence, (void**)&F);
    EV = CreateEventW(NULL, FALSE, FALSE, NULL);
    /* the runtime's device objects, as tp_rt_activate makes them */
    InitializeSRWLock(&s_tp.lk); InitializeConditionVariable(&s_tp.cv);
    s_tp.dev = D; s_tp.dq = Q;
    CHECK(tp_rt_device_init() == 0);
    tp_copier C; CHECK(tp_copier_init(&C) == 0);
    wchar_t dir[600]; GetTempPathW(600, dir); wcscat(dir, L"tp_d3d12_test"); tp_mkdirs(dir);

    /* A. RGBA8 DDS with 7 levels -> copy queue -> direct-queue readback */
    wchar_t p1[700]; swprintf(p1, 700, L"%ls\\a.dds", dir);
    size_t n1; uint8_t* f1 = level_dds(64, 7, &n1); CHECK(write_file(p1, f1, n1) == 0);
    tp_req q; memset(&q, 0, sizeof q); q.path = p1; q.kind = TP_KIND_DDS; q.cls = TP_CLS_BC3; q.ow = 16; q.oh = 16;
    tp_res r1; tp_load(&C, &q, &r1);
    if (!r1.ok) printf("load: %s\n", r1.err);
    CHECK(r1.ok && r1.w == 64 && r1.h == 64 && r1.levels == 7 && r1.s == 2 && r1.dxgi == TP_DXGI_R8G8B8A8_UNORM);
    CHECK(r1.ok && tp_wait_fence(s_tp.cfence, r1.cval, C.ev, "test") == 0);
    if (r1.ok) {
        int same = 1;
        for (UINT m = 0; m < 7; m++) {
            uint32_t rb, rows, pitch; uint8_t* px = read_sub(r1.res, m, &rb, &rows, &pitch);
            const uint32_t s = 64u >> m;
            for (uint32_t y = 0; y < s; y++) for (uint32_t x = 0; x < s; x++) same &= !memcmp(px + (size_t)y * pitch + x * 4, LEVEL_RGBA[m], 4);
            free(px);
        }
        CHECK(same);
    }
    /* BC1: the blocks are the file's */
    { uint8_t hd[148]; const size_t hn = tp_dds_header(hd, TP_DXGI_BC1_UNORM, 32, 32, 1, 0);
      const size_t n = hn + 8 * 8 * 8; uint8_t* f = (uint8_t*)malloc(n); memcpy(f, hd, hn);
      for (size_t i = hn; i < n; i++) f[i] = (uint8_t)(i * 37u + 11u);
      wchar_t p[700]; swprintf(p, 700, L"%ls\\b.dds", dir); write_file(p, f, n);
      tp_req qb = q; qb.path = p; qb.cls = TP_CLS_BC1; qb.ow = 32; qb.oh = 32;
      tp_res rb; tp_load(&C, &qb, &rb);
      CHECK(rb.ok && rb.levels == 1 && rb.s == 0 && rb.dxgi == TP_DXGI_BC1_UNORM);
      if (rb.ok) {
          tp_wait_fence(s_tp.cfence, rb.cval, C.ev, "test");
          uint32_t rbb, rows, pitch; uint8_t* px = read_sub(rb.res, 0, &rbb, &rows, &pitch);
          int same = rows == 8;
          for (uint32_t y = 0; y < 8 && same; y++) same = !memcmp(px + (size_t)y * pitch, f + hn + y * 64, 64);
          CHECK(same); free(px); rb.res->lpVtbl->Release(rb.res);
      }
      free(f); }
    /* B. PNG: generated gamma-space mips */
    { uint8_t bgra[32 * 32 * 4]; for (int i = 0; i < 32 * 32 * 4; i++) bgra[i] = (uint8_t)(i * 13 + (i >> 7));
      size_t pn = 0; uint8_t* png = tp_png_encode(&GUID_WICPixelFormat32bppBGRA, 32, 32, 128, bgra, &pn);
      wchar_t p[700]; swprintf(p, 700, L"%ls\\c.png", dir); write_file(p, png, pn);
      /* the budget gate's scan-time estimate: RGBA8 + mips from the IHDR; a DDS's file size; 0 = unknown */
      CHECK(tp_file_vram_estimate(p, TP_KIND_PNG, pn) == 32ull * 32u * 4u / 3u * 4u);
      CHECK(tp_file_vram_estimate(p1, TP_KIND_DDS, 1234) == 1234);
      CHECK(tp_file_vram_estimate(L"no\\such\\file.png", TP_KIND_PNG, 99) == 0);
      tp_req qc = q; qc.path = p; qc.kind = TP_KIND_PNG; qc.cls = TP_CLS_RGBA8; qc.ow = 16; qc.oh = 16;
      tp_res rc; tp_load(&C, &qc, &rc);
      CHECK(rc.ok && rc.levels == 6 && rc.s == 1);
      if (rc.ok) {
          tp_wait_fence(s_tp.cfence, rc.cval, C.ev, "test");
          uint8_t rgba[32 * 32 * 4], l1[16 * 16 * 4];
          for (int i = 0; i < 32 * 32; i++) { rgba[i * 4] = bgra[i * 4 + 2]; rgba[i * 4 + 1] = bgra[i * 4 + 1]; rgba[i * 4 + 2] = bgra[i * 4]; rgba[i * 4 + 3] = bgra[i * 4 + 3]; }
          tp_mip_down8(rgba, 32, 32, 4, l1, 0);
          uint32_t rbb, rows, pitch; uint8_t* px = read_sub(rc.res, 1, &rbb, &rows, &pitch);
          int same = 1; for (int y = 0; y < 16; y++) same &= !memcmp(px + (size_t)y * pitch, l1 + y * 64, 64);
          CHECK(same); free(px); rc.res->lpVtbl->Release(rc.res);
      }
      free(png); }

    /* C. LOD semantics through the runtime's view and the shifted sampler codes */
    CHECK(pipe_init() == 0);
    tp_entry e1; memset(&e1, 0, sizeof e1); e1.version = 1;
    tp_rep rep; memset(&rep, 0, sizeof rep); rep.e = &e1; rep.desc = -1;
    rep.res = r1.res; rep.dxgi = r1.dxgi; rep.w = 64; rep.h = 64; rep.levels = 7; rep.faces = 1; rep.s = 2;
    const uint64_t mip_point = 8u;                           /* NEAREST_MIPMAP_NEAREST: mips on, all point */
    const uint32_t glv = 5;                                  /* the 16x16 original's levels */
    const uint32_t vl = tp_view_levels(7, glv, 2);
    CHECK(vl == 7);
    int lv;
    lv = draw_level(&rep, vl, tp_samp_shift(mip_point, 2, 1), 16); printf("16x16 target, plain mip filter: level %d\n", lv); CHECK(lv == 2);
    lv = draw_level(&rep, vl, tp_samp_shift(mip_point, 2, 1), 64); printf("64x64 target: level %d\n", lv); CHECK(lv == 0);
    { const uint64_t pinned = mip_point | (1ull << 53) | (0ull << 26) | (0ull << 38);    /* guest max LOD 0 */
      lv = draw_level(&rep, vl, tp_samp_shift(pinned, 2, 1), 4); printf("4x4 target, guest max LOD 0: level %d\n", lv); CHECK(lv == 2);
      lv = draw_level(&rep, vl, pinned, 4); printf("  (unshifted code: level %d)\n", lv); CHECK(lv == 0); }
    { const uint64_t min1 = mip_point | (1ull << 53) | (256ull << 26) | (0xFFFull << 38);   /* guest min LOD 1 */
      lv = draw_level(&rep, vl, tp_samp_shift(min1, 2, 1), 16); printf("16x16 target, guest min LOD 1: level %d\n", lv); CHECK(lv == 3); }
    { const uint64_t nomip = 0u;                                                    /* NEAREST, no mips */
      lv = draw_level(&rep, vl, tp_samp_shift(nomip, 2, 1), 4); printf("4x4 target, non-mip guest, minify=mip: level %d\n", lv); CHECK(lv == 2);
      lv = draw_level(&rep, vl, tp_samp_shift(nomip, 2, 0), 4); printf("4x4 target, non-mip guest, minify=guest: level %d\n", lv); CHECK(lv == 0); }
    { const uint32_t v1 = tp_view_levels(7, 1, 2);                                  /* a one-level guest */
      CHECK(v1 == 3);
      lv = draw_level(&rep, v1, tp_samp_shift(mip_point, 2, 1), 1); printf("1x1 target, one-level guest: level %d\n", lv); CHECK(lv == 2); }

    /* D. lifetimes: released only after both fences pass */
    { s_tp.dval = 0;
      Q->lpVtbl->Signal(Q, s_tp.dfence, ++s_tp.dval);          /* the batch's value */
      /* hold the queue: a value the direct queue has not reached */
      ID3D12Fence* gate = NULL; D->lpVtbl->CreateFence(D, 0, D3D12_FENCE_FLAG_NONE, &IID_ID3D12Fence, (void**)&gate);
      Q->lpVtbl->Wait(Q, gate, 1);
      Q->lpVtbl->Signal(Q, s_tp.dfence, ++s_tp.dval);
      ID3D12Resource* t = buffer(256, D3D12_HEAP_TYPE_DEFAULT, D3D12_RESOURCE_STATE_COMMON);
      t->lpVtbl->AddRef(t);                                    /* our probe reference */
      tp_release_later(t, 0);                                  /* tagged with dval 2: not yet reached */
      tp_release_drain();
      CHECK(s_tp.nrel == 1);
      gate->lpVtbl->Signal(gate, 1);                           /* let the queue go */
      while (s_tp.dfence->lpVtbl->GetCompletedValue(s_tp.dfence) < 2) Sleep(1);
      tp_release_drain();
      CHECK(s_tp.nrel == 0);
      CHECK(t->lpVtbl->Release(t) == 0);                       /* the runtime's reference was the other one */
      /* a copy fence not yet reached keeps it too */
      ID3D12Resource* t2 = buffer(256, D3D12_HEAP_TYPE_DEFAULT, D3D12_RESOURCE_STATE_COMMON);
      t2->lpVtbl->AddRef(t2);
      tp_release_later(t2, s_tp.cfence->lpVtbl->GetCompletedValue(s_tp.cfence) + 100);
      tp_release_drain(); CHECK(s_tp.nrel == 1);
      s_tp.rel[0].cval = 0; tp_release_drain(); CHECK(s_tp.nrel == 0);
      CHECK(t2->lpVtbl->Release(t2) == 0);
      gate->lpVtbl->Release(gate); }

    /* E. an upload is taken only once its copy fence has passed */
    { s_tp.packs = 1;
      tp_entry e2; memset(&e2, 0, sizeof e2); e2.version = 3; e2.path = (wchar_t*)L"x";
      tp_rep r2; memset(&r2, 0, sizeof r2); r2.e = &e2; r2.desc = -1; r2.inflight = 1;
      ID3D12Resource* t = buffer(256, D3D12_HEAP_TYPE_DEFAULT, D3D12_RESOURCE_STATE_COMMON);
      tp_res x; memset(&x, 0, sizeof x); x.rep = &r2; x.version = 3; x.ok = 1; x.res = t; x.w = 4; x.h = 4; x.levels = 1; x.faces = 1;
      x.cval = s_tp.cfence->lpVtbl->GetCompletedValue(s_tp.cfence) + 1000;
      tp_push((void**)&s_tp.res, &s_tp.nres, &s_tp.capres, &x, sizeof x);
      tp_take_results(1);
      CHECK(r2.res == NULL && r2.inflight == 1 && s_tp.narr == 1);
      s_tp.arr[0].cval = 0;
      tp_take_results(2);
      CHECK(r2.res == t && r2.inflight == 0 && s_tp.narr == 0 && s_tp.nlive == 1);
      /* a stale version (file changed while loading) is released, not used */
      ID3D12Resource* t3 = buffer(256, D3D12_HEAP_TYPE_DEFAULT, D3D12_RESOURCE_STATE_COMMON);
      tp_res y = x; y.res = t3; y.version = 2; y.cval = 0; r2.inflight = 1;
      tp_push((void**)&s_tp.res, &s_tp.nres, &s_tp.capres, &y, sizeof y);
      tp_take_results(3);
      CHECK(r2.res == t && s_tp.nrel >= 1);
      tp_rep_drop(&r2);
      CHECK(r2.res == NULL && s_tp.nlive == 0);
      /* packs switched off while it loaded: released, not attached */
      ID3D12Resource* t4 = buffer(256, D3D12_HEAP_TYPE_DEFAULT, D3D12_RESOURCE_STATE_COMMON);
      tp_res z = x; z.res = t4; z.version = 3; z.cval = 0; r2.inflight = 1;
      s_tp.packs = 0;
      tp_push((void**)&s_tp.res, &s_tp.nres, &s_tp.capres, &z, sizeof z);
      const int nrel0 = s_tp.nrel;
      tp_take_results(4);
      CHECK(r2.res == NULL && r2.inflight == 0 && s_tp.nrel == nrel0 + 1 && s_tp.nlive == 0);
      s_tp.packs = 1; }

    /* G. eviction order and the two-frame protection */
    { tp_entry ge[4]; tp_rep gr[4]; memset(ge, 0, sizeof ge); memset(gr, 0, sizeof gr);
      const uint64_t lf[4] = { 50, 10, 99, 98 };              /* last frame bound; now = 100 */
      s_tp.nlive = 0; s_tp.vram_used = 0; s_tp.frame = 100;
      for (int i = 0; i < 4; i++) {
          ge[i].path = (wchar_t*)L"g"; gr[i].e = &ge[i]; gr[i].desc = -1;
          gr[i].res = buffer(256, D3D12_HEAP_TYPE_DEFAULT, D3D12_RESOURCE_STATE_COMMON);
          gr[i].bytes = 100u << 20; gr[i].last_frame = lf[i]; gr[i].last_bound = (uint32_t)lf[i] * 10u;
          tp_rep* rp = &gr[i]; tp_push((void**)&s_tp.live, &s_tp.nlive, &s_tp.caplive, &rp, sizeof rp);
          s_tp.vram_used += gr[i].bytes; }
      s_tp.vram_budget = 300ull << 20;                          /* 400 MB used: down to 270 MB */
      tp_evict(0);
      CHECK(gr[1].res == NULL && gr[0].res == NULL && gr[2].res && gr[3].res && s_tp.nlive == 2);
      s_tp.vram_budget = 64ull << 20;                           /* still over, but the rest is recent */
      tp_evict(0);
      CHECK(gr[2].res && gr[3].res && s_tp.nlive == 2);
      s_tp.frame = 101;                                         /* frame 98 is now old enough, 99 not */
      tp_evict(0);
      CHECK(gr[3].res == NULL && gr[2].res && s_tp.nlive == 1);
      tp_rep_drop(&gr[2]);
      s_tp.rel[0].dval = 0; for (int i = 0; i < s_tp.nrel; i++) s_tp.rel[i].dval = 0, s_tp.rel[i].cval = 0;
      tp_release_drain(); CHECK(s_tp.nrel == 0 && s_tp.nlive == 0); }

    /* G2. a held-back load makes room: stale replacements go even under the budget */
    { tp_entry ge[2]; tp_rep gr[2]; memset(ge, 0, sizeof ge); memset(gr, 0, sizeof gr);
      const uint64_t lf[2] = { 150, 199 };                      /* one stale, one bound just now; now = 200 */
      s_tp.nlive = 0; s_tp.vram_used = 0; s_tp.vram_pending = 0; s_tp.evict_want = 0; s_tp.frame = 200;
      for (int i = 0; i < 2; i++) {
          ge[i].path = (wchar_t*)L"g"; gr[i].e = &ge[i]; gr[i].desc = -1;
          gr[i].res = buffer(256, D3D12_HEAP_TYPE_DEFAULT, D3D12_RESOURCE_STATE_COMMON);
          gr[i].bytes = 100u << 20; gr[i].last_frame = lf[i]; gr[i].last_bound = (uint32_t)lf[i] * 10u;
          tp_rep* rp = &gr[i]; tp_push((void**)&s_tp.live, &s_tp.nlive, &s_tp.caplive, &rp, sizeof rp);
          s_tp.vram_used += gr[i].bytes; }
      s_tp.vram_budget = 300ull << 20;                          /* 200 MB used: under the budget */
      tp_evict(0); CHECK(gr[0].res && gr[1].res && s_tp.nlive == 2);       /* nothing asked for: nothing goes */
      s_tp.evict_want = 150ull << 20;                           /* a 150 MB load was held back */
      tp_evict(0); CHECK(gr[0].res == NULL && gr[1].res && s_tp.nlive == 1 && s_tp.evict_want == 0);
      s_tp.evict_want = 250ull << 20;                           /* more than stale ones can free: the recent one stays */
      tp_evict(0); CHECK(gr[1].res && s_tp.nlive == 1);
      tp_rep_drop(&gr[1]);
      for (int i = 0; i < s_tp.nrel; i++) s_tp.rel[i].dval = 0, s_tp.rel[i].cval = 0;
      tp_release_drain(); CHECK(s_tp.nrel == 0 && s_tp.nlive == 0); }

    /* G3. replacement views nearly all taken: stale replacements go even far under the VRAM
     *     budget (else every texture seen after that keeps its original), recent ones stay */
    { static int keep_free[TP_DESC_BLOCKS]; const int keep_n = s_tp.ndesc_free;
      memcpy(keep_free, s_tp.desc_free, sizeof keep_free);
      tp_entry ge[3]; tp_rep gr[3]; memset(ge, 0, sizeof ge); memset(gr, 0, sizeof gr);
      const uint64_t lf[3] = { 250, 260, 299 };                 /* two stale, one bound just now; now = 300 */
      s_tp.nlive = 0; s_tp.vram_used = 0; s_tp.vram_pending = 0; s_tp.evict_want = 0; s_tp.frame = 300;
      const uint64_t b0 = s_tp.vram_budget; s_tp.vram_budget = 1ull << 30;
      for (int i = 0; i < 3; i++) {
          ge[i].path = (wchar_t*)L"g"; gr[i].e = &ge[i]; gr[i].desc = s_tp.desc_free[--s_tp.ndesc_free];
          gr[i].res = buffer(256, D3D12_HEAP_TYPE_DEFAULT, D3D12_RESOURCE_STATE_COMMON);
          gr[i].bytes = 1u << 20; gr[i].last_frame = lf[i]; gr[i].last_bound = (uint32_t)lf[i] * 10u;
          tp_rep* rp = &gr[i]; tp_push((void**)&s_tp.live, &s_tp.nlive, &s_tp.caplive, &rp, sizeof rp);
          s_tp.vram_used += gr[i].bytes; }
      tp_evict(0); CHECK(gr[0].res && gr[1].res && gr[2].res && s_tp.nlive == 3);   /* views to spare: none go */
      s_tp.ndesc_free = TP_DESC_LOW - 1;                        /* the rest taken by other replacements */
      { tp_rep v; memset(&v, 0, sizeof v); v.e = &ge[0]; v.desc = -1; v.res = gr[2].res;
        const int nf = s_tp.ndesc_free; s_tp.ndesc_free = 0;      /* none left: the original, said once */
        CHECK(tp_rt_rep_view(&v, D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING, 0, 1) == 0 && v.desc == -1);
        s_tp.ndesc_free = nf; }
      tp_evict(0);
      CHECK(gr[0].res == NULL && gr[1].res == NULL && gr[2].res && s_tp.nlive == 1 && s_tp.ndesc_free == TP_DESC_LOW + 1);
      tp_rep_drop(&gr[2]);
      for (int i = 0; i < s_tp.nrel; i++) s_tp.rel[i].dval = 0, s_tp.rel[i].cval = 0;
      tp_release_drain(); CHECK(s_tp.nrel == 0 && s_tp.nlive == 0);
      memcpy(s_tp.desc_free, keep_free, sizeof keep_free); s_tp.ndesc_free = keep_n; s_tp.vram_budget = b0; }

    /* F. TEXPACK_VERIFY against a synthetic guest DXT1 64x64 with 7 levels */
    { static uint8_t guest[0x10000]; vm_base = guest;
      const uint32_t off = 0x100;
      const tp_desc gd = { 0x86u /* DXT1, swizzle bit clear: packed */, 64, 64, 7, 0, 0 };
      tp_layout GL; CHECK(tp_layout_of(&gd, &GL) == 0 && GL.contiguous);
      fill(guest + off, (size_t)GL.guest_span);
      /* identity DDS: header + the blocks of every level */
      uint8_t* f = (uint8_t*)malloc(148 + (size_t)GL.guest_span); size_t at = tp_dds_header(f, TP_DXGI_BC1_UNORM, 64, 64, 7, 0);
      memcpy(f + at, guest + off, (size_t)GL.guest_span); at += (size_t)GL.guest_span;
      wchar_t pf[700]; swprintf(pf, 700, L"%ls\\f.dds", dir); CHECK(write_file(pf, f, at) == 0); free(f);
      tp_req qf; memset(&qf, 0, sizeof qf); qf.path = pf; qf.kind = TP_KIND_DDS; qf.cls = TP_CLS_BC1; qf.ow = 64; qf.oh = 64;
      qf.d = gd; qf.off = off;
      const LONG s0 = s_tp_ver_same, d0 = s_tp_ver_diff;
      tp_res rf; tp_load(&C, &qf, &rf);
      CHECK(rf.ok && s_tp_ver_same == s0 + 1 && s_tp_ver_diff == d0);
      if (rf.ok) { tp_wait_fence(s_tp.cfence, rf.cval, C.ev, "test"); rf.res->lpVtbl->Release(rf.res); }
      guest[off + GL.lv[3].offset + 2] ^= 0x10u;               /* one byte of level 3 */
      tp_load(&C, &qf, &rf);
      CHECK(rf.ok && s_tp_ver_same == s0 + 1 && s_tp_ver_diff == d0 + 1);
      if (rf.ok) { tp_wait_fence(s_tp.cfence, rf.cval, C.ev, "test"); rf.res->lpVtbl->Release(rf.res); }
      /* PNG of level 0's CPU decode (as the dump writes it): identical at level 0 */
      uint8_t* rgba = (uint8_t*)malloc(64 * 64 * 4); tp_bc_decode(rgba, 64 * 4, guest + off, 64, 64, 1);
      for (int i = 0; i < 64 * 64; i++) { const uint8_t t = rgba[i * 4]; rgba[i * 4] = rgba[i * 4 + 2]; rgba[i * 4 + 2] = t; }
      size_t pn = 0; uint8_t* png = tp_png_encode(&GUID_WICPixelFormat32bppBGRA, 64, 64, 64 * 4, rgba, &pn); free(rgba);
      wchar_t pp[700]; swprintf(pp, 700, L"%ls\\f.png", dir); CHECK(png && write_file(pp, png, pn) == 0); free(png);
      tp_req qp = qf; qp.path = pp; qp.kind = TP_KIND_PNG;
      tp_load(&C, &qp, &rf);
      CHECK(rf.ok && s_tp_ver_same == s0 + 2 && s_tp_ver_diff == d0 + 1);
      if (rf.ok) { tp_wait_fence(s_tp.cfence, rf.cval, C.ev, "test"); rf.res->lpVtbl->Release(rf.res); }
      vm_base = NULL; }

    /* H. slot -> index -> loader -> bind */
    { static uint8_t g2[0x40000]; vm_base = g2; g_tp_on = 1;
      const uint32_t oA = 0x1000, oB = 0x9000, oU = 0x11000, oN = 0x19000, oR = 0x21000;
      const tp_desc dA = { 0x86u, 64, 64, 7, 0, 0 };
      tp_layout LA; tp_layout_of(&dA, &LA);
      fill(g2 + oA, (size_t)LA.guest_span);
      memcpy(g2 + oB, g2 + oA, (size_t)LA.guest_span); g2[oB + LA.lv[4].offset] ^= 0x5Au;   /* other mip tail */
      memset(g2 + oU, 0, (size_t)LA.guest_span);                                          /* one colour */
      memcpy(g2 + oN, g2 + oA, (size_t)LA.guest_span);                                    /* the UN binding */
      memcpy(g2 + oR, g2 + oA, (size_t)LA.guest_span);                                    /* RSX-written */
      uint64_t hA = 0, h0A = 0, hB = 0, h0B = 0;
      tp_hashes(&LA, g2 + oA, &hA, &h0A); tp_hashes(&LA, g2 + oB, &hB, &h0B);
      CHECK(hA != hB && h0A == h0B);
      /* the pack: A's identity DDS under A's name (B is not in it: found by level 0), and a file
       * with the uniform texture's hash but a bad size */
      uint8_t* f = (uint8_t*)malloc(148 + (size_t)LA.guest_span); size_t at = tp_dds_header(f, TP_DXGI_BC1_UNORM, 64, 64, 7, 0);
      memcpy(f + at, g2 + oA, (size_t)LA.guest_span); at += (size_t)LA.guest_span;
      char nm[160]; tp_make_name(nm, sizeof nm, &dA, hA, ".dds");
      wchar_t pa[700], wn[200]; tp_widen(nm, wn, 200); swprintf(pa, 700, L"%ls\\%ls", dir, wn);
      CHECK(write_file(pa, f, at) == 0); free(f);
      uint64_t hU = 0; { tp_layout LU; tp_layout_of(&dA, &LU); tp_hashes(&LU, g2 + oU, &hU, NULL); }
      tp_srec* recs = (tp_srec*)calloc(2, sizeof *recs);
      CHECK(tp_parse_name(nm, &recs[0].ni) == 0);
      recs[0].path = _wcsdup(pa); recs[0].pkey = tp_path_key(pa); recs[0].h0 = h0A; recs[0].prio = 1; recs[0].mtime = 1;
      recs[0].size = at;
      { char bn[160]; const tp_desc dbad = { 0x86u, 32, 32, 6, 0, 0 }; tp_make_name(bn, sizeof bn, &dbad, hU, ".png");
        CHECK(tp_parse_name(bn, &recs[1].ni) == 0); recs[1].path = _wcsdup(L"nowhere\\bad.png"); recs[1].pkey = 77; recs[1].prio = 1; }
      s_tp.packs = 1; s_tp.dump = 0; s_tp.l0 = 1; s_tp.frame = 5000; s_tp.dead = 0;
      tp_apply_snapshot(recs, 2);
      CHECK(s_tp.npack_files == 2 && s_tp.has_h0);
      /* A: hit, request, load, take, bind */
      tp_slot sA; memset(&sA, 0, sizeof sA);
      tp_rt_identify(&sA, 1, &dA, g2 + oA, oA, 0, 0, 100, s_tp.frame, 1);
      CHECK((sA.flags & TP_F_HASHED) && sA.hash == hA && sA.rep != NULL);
      const uint32_t fw2d = 0x00020028u | 0x86u;            /* dimension 2, border bit set */
      tp_rep* rb = tp_rt_bind(&sA, &dA, g2 + oA, oA, fw2d, 100, s_tp.frame);
      CHECK(rb == NULL && sA.rep && sA.rep->inflight && s_tp.nreq == 1);   /* the original until it is loaded */
      if (s_tp.nreq == 1) {
          tp_req q = s_tp.req[--s_tp.nreq]; tp_res rr; tp_load(&C, &q, &rr); free(q.path);
          CHECK(rr.ok && rr.s == 0 && rr.levels == 7);
          if (rr.ok) tp_wait_fence(s_tp.cfence, rr.cval, C.ev, "test");
          tp_push((void**)&s_tp.res, &s_tp.nres, &s_tp.capres, &rr, sizeof rr);
          tp_take_results(101);
      }
      rb = tp_rt_bind(&sA, &dA, g2 + oA, oA, fw2d, 101, s_tp.frame);
      CHECK(rb != NULL && rb->res != NULL && rb->w == 64 && rb->levels == 7);
      CHECK(tp_rt_bind(&sA, &dA, g2 + oA, oA, (fw2d & ~0xF0u) | 0x30u, 101, s_tp.frame) == NULL);  /* 3D */
      CHECK(tp_rt_bind(&sA, &dA, g2 + oA, oA, fw2d & ~0x8u, 101, s_tp.frame) == NULL);            /* border */
      /* B: level-0 match, same replacement */
      tp_slot sB; memset(&sB, 0, sizeof sB);
      const uint32_t h0hits = s_tp.st_hit0;
      tp_rt_identify(&sB, 1, &dA, g2 + oB, oB, 0, 0, 102, s_tp.frame, 1);
      CHECK(sB.rep == sA.rep && s_tp.st_hit0 == h0hits + 1);
      /* uniform: never replaced, though the index names its hash (with a wrong size, refused anyway) */
      tp_slot sU; memset(&sU, 0, sizeof sU);
      tp_rt_identify(&sU, 1, &dA, g2 + oU, oU, 0, 0, 102, s_tp.frame, 1);
      CHECK((sU.flags & TP_F_UNIFORM) && (sU.flags & TP_F_NOREPLACE) && sU.rep == NULL);
      /* UN: the same bytes as A, never replaced */
      tp_slot sN; memset(&sN, 0, sizeof sN); const tp_desc dN = { 0x86u | 0x40u, 64, 64, 7, 0, 0 };
      tp_rt_identify(&sN, 1, &dN, g2 + oN, oN, 0, 0, 102, s_tp.frame, 1);
      CHECK((sN.flags & TP_F_NOREPLACE) && sN.rep == NULL);
      /* written by an RSX copy just now: never replaced */
      tp_rt_note_rsx_write(oR + 16, 64);
      tp_slot sR; memset(&sR, 0, sizeof sR);
      tp_rt_identify(&sR, 1, &dA, g2 + oR, oR, 0, 0, 103, s_tp.frame, 1);
      CHECK((sR.flags & TP_F_RSXMADE) && sR.rep == NULL);
      /* changing content at one key: dynamic after the second change, still looked up */
      tp_slot sD; memset(&sD, 0, sizeof sD); static uint8_t dyn[0x8000];
      memcpy(dyn, g2 + oB, (size_t)LA.guest_span);
      tp_rt_identify(&sD, 1, &dA, dyn, 0x30000, 0, 0, 104, s_tp.frame, 1);
      dyn[100] ^= 1; tp_rt_identify(&sD, 0, &dA, dyn, 0x30000, 0, 0, 105, s_tp.frame + 1, 1);
      CHECK(!(sD.flags & TP_F_DYNAMIC));
      memcpy(dyn, g2 + oA, (size_t)LA.guest_span); tp_rt_identify(&sD, 0, &dA, dyn, 0x30000, 0, 0, 106, s_tp.frame + 2, 1);
      CHECK((sD.flags & TP_F_DYNAMIC) && (sD.flags & TP_F_NODUMP) && sD.rep == sA.rep);
      /* packs off: nothing is bound */
      s_tp.packs = 0; CHECK(tp_rt_bind(&sA, &dA, g2 + oA, oA, fw2d, 107, s_tp.frame) == NULL); s_tp.packs = 1;
      tp_rep_drop(sA.rep);
      /* the VRAM budget: no new load while the resident ones and the loads in flight fill it */
      { const uint64_t b0 = s_tp.vram_budget, u0 = s_tp.vram_used;
        s_tp.vram_budget = 1u << 20; s_tp.vram_used = 1u << 20;
        const uint32_t held = s_tp.st_held;
        CHECK(tp_rt_bind(&sA, &dA, g2 + oA, oA, fw2d, 108, s_tp.frame) == NULL);
        CHECK(!sA.rep->inflight && s_tp.nreq == 0 && s_tp.st_held == held + 1);
        /* it must fit: room for less than the file (a DDS: its size) is not enough ... */
        s_tp.vram_budget = 1000u + at - 1u; s_tp.vram_used = 1000u;
        CHECK(tp_rt_bind(&sA, &dA, g2 + oA, oA, fw2d, 109, s_tp.frame) == NULL);
        CHECK(!sA.rep->inflight && s_tp.nreq == 0 && s_tp.st_held == held + 2);
        /* ... room for exactly it is */
        s_tp.vram_budget = 1000u + at;
        CHECK(tp_rt_bind(&sA, &dA, g2 + oA, oA, fw2d, 110, s_tp.frame) == NULL);
        CHECK(sA.rep->inflight && s_tp.nreq == 1 && s_tp.vram_pending == at && at > 148);
        if (s_tp.nreq == 1) { tp_req qq = s_tp.req[--s_tp.nreq]; free(qq.path); }
        s_tp.vram_pending = 0; sA.rep->pend = 0; sA.rep->inflight = 0;
        /* one file bigger than the whole budget loads when nothing else is resident or loading */
        s_tp.vram_budget = 16; s_tp.vram_used = 0;
        CHECK(tp_rt_bind(&sA, &dA, g2 + oA, oA, fw2d, 111, s_tp.frame) == NULL && sA.rep->inflight && s_tp.nreq == 1);
        if (s_tp.nreq == 1) { tp_req qq = s_tp.req[--s_tp.nreq]; free(qq.path); }
        s_tp.vram_pending = 0; sA.rep->pend = 0; sA.rep->inflight = 0;
        s_tp.vram_budget = b0; s_tp.vram_used = u0; }
      for (int i = 0; i < s_tp.nrel; i++) s_tp.rel[i].dval = 0, s_tp.rel[i].cval = 0;
      tp_release_drain();
      vm_base = NULL; g_tp_on = 0; }

    /* I. live setters called BEFORE the backend's tp_rt_startup (a settings store applying its
     *    saved values at launch) still apply at the first batch; "no change" stays no change.
     *    (TEXPACK / TEXDUMP unset here; the thread handle stand-in keeps tp_rt_start_threads
     *    from starting the real loader / dump threads.) */
    { s_tp.packs = 0; s_tp.dump = 0; s_tp.dead = 0; s_tp.ab = 0; s_tp.started = 0; g_tp_on = 0;
      s_tp.set_packs = s_tp.set_dump = s_tp.set_vram = s_tp.set_reload = 0;
      rsx_texpack_set_packs(1); rsx_texpack_set_vram_mb(300);
      CHECK(g_tp_on == 2);
      tp_rt_startup(D, Q);
      CHECK(g_tp_on == 2 && s_tp.packs == 0 && s_tp.set_packs == 2 && s_tp.set_vram == 301 && s_tp.set_dump == 0);
      s_tp.th_loader = (HANDLE)(uintptr_t)1;
      tp_rt_batch_begin(1, 0, 0);
      CHECK(g_tp_on == 1 && s_tp.packs == 1 && s_tp.dump == 0 && s_tp.vram_budget == (300ull << 20));
      CHECK(s_tp.set_packs == 0 && s_tp.set_vram == 0 && s_tp.set_dump == 0);
      tp_rt_batch_begin(2, 1, 0);                                 /* nothing pending: nothing changes */
      CHECK(s_tp.packs == 1 && s_tp.vram_budget == (300ull << 20));
      rsx_texpack_set_packs(0); tp_rt_batch_begin(3, 2, 0);
      CHECK(s_tp.packs == 0 && g_tp_on == 1);
      s_tp.th_loader = NULL; g_tp_on = 0; }

    if (iq) {
        const UINT64 n = iq->lpVtbl->GetNumStoredMessages(iq);
        unsigned errors = 0;
        for (UINT64 i = 0; i < n; i++) {
            SIZE_T len = 0; iq->lpVtbl->GetMessage(iq, i, NULL, &len);
            D3D12_MESSAGE* msg = (D3D12_MESSAGE*)malloc(len);
            if (msg && SUCCEEDED(iq->lpVtbl->GetMessage(iq, i, msg, &len)) && msg->Severity <= D3D12_MESSAGE_SEVERITY_ERROR) {
                errors++; printf("  debug layer: %s\n", msg->pDescription);
            }
            free(msg);
        }
        printf("debug layer: %llu messages, %u errors\n", (unsigned long long)n, errors);
        CHECK(errors == 0);
    }
    printf("test_texpack_d3d12: %d passed, %d failed\n", g_pass, g_fail);
    return g_fail ? 1 : 0;
}
