/*
 * ps3recomp - the RES_SCALE passes (libs/video/rsx_res_pass.c) on a real D3D12
 * device (WARP), against the pure rules of rsx_res_scale.h:
 *
 *   pick.x2 / pick.x3   rsx_rs_nearest_cs shrinking a host surface to the guest
 *                       size returns exactly src[rsx_rs_pick(i), rsx_rs_pick(j)]
 *                       for every guest pixel (the NV3089 readback's resolve:
 *                       exact texels, never an average), RGBA8 and RGBA16F
 *   up.x2               growing (the DB_SNAP spread / seed upscale) returns
 *                       src[rsx_rs_guest_of(i), rsx_rs_guest_of(j)]
 *   blit.1to1           rsx_rs_blit at 1:1 is the texel itself (any filter state)
 *   blit.box2 / box3    an integer shrink is the k x k box mean (gamma space:
 *                       within 1/255 of the exact mean; WARP filters a tap on a
 *                       texel centre to that texel)
 *   blit.gamma          the video-out exponent applied after the resample
 *   up.twin.*           the window pass's kernels (opts.filter: bilinear, Catmull-Rom,
 *                       Lanczos-2; rsx_upscale.h) against their CPU twin rsx_up_sample,
 *                       with and without the anti-ringing clamp: upscale 2.0 x 1.5
 *                       (1280x720 -> 2560x1080), 1.333 x 1 (-> 1707x720), downsample
 *                       2 x 1.333 and 1.5 x 2 in linear light (RES_SCALE x2 / x3 ->
 *                       2560x1080), 1:1 (exact): every channel within 1/255
 *   up.flat             a flat colour stays exact through every kernel
 *   up.ring             a hard step: Lanczos-2 unclamped over- and undershoots, clamped
 *                       stays inside the step's two levels (no halo)
 *   up.gamma            the video-out exponent after a kernel
 *
 * Windows only. From external/ps3recomp:
 *   clang-cl /nologo -I libs/video libs/video/tests/test_res_pass_warp.c libs/video/rsx_res_pass.c
 *     d3d12.lib dxgi.lib d3dcompiler.lib dxguid.lib /Fe:T/test_res_pass_warp.exe
 */
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <windows.h>
#include <d3d12.h>
#include <dxgi1_4.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <stdint.h>
#include <math.h>
#include "rsx_res_scale.h"
#include "rsx_res_pass.h"
#include "rsx_upscale.h"
#pragma comment(lib, "d3d12.lib")
#pragma comment(lib, "dxgi.lib")
#pragma comment(lib, "dxguid.lib")

static int g_fail, g_pass;
#define CHECK(c, ...) do { if (c) g_pass++; else { g_fail++; printf("FAIL: "); printf(__VA_ARGS__); printf("\n"); } } while (0)

static ID3D12Device* dev; static ID3D12CommandQueue* q; static ID3D12CommandAllocator* al;
static ID3D12GraphicsCommandList* cl; static ID3D12Fence* fence; static UINT64 fv;

static void run_list(void)
{
    cl->lpVtbl->Close(cl);
    ID3D12CommandList* l[] = { (ID3D12CommandList*)cl };
    q->lpVtbl->ExecuteCommandLists(q, 1, l);
    q->lpVtbl->Signal(q, fence, ++fv);
    HANDLE e = CreateEventA(NULL, FALSE, FALSE, NULL);
    fence->lpVtbl->SetEventOnCompletion(fence, fv, e);
    WaitForSingleObject(e, INFINITE); CloseHandle(e);
    al->lpVtbl->Reset(al);
    cl->lpVtbl->Reset(cl, al, NULL);
}

static ID3D12Resource* tex(unsigned w, unsigned h, DXGI_FORMAT f, D3D12_RESOURCE_FLAGS fl, D3D12_RESOURCE_STATES st)
{
    D3D12_HEAP_PROPERTIES hp = {0}; hp.Type = D3D12_HEAP_TYPE_DEFAULT;
    D3D12_RESOURCE_DESC td = {0};
    td.Dimension = D3D12_RESOURCE_DIMENSION_TEXTURE2D; td.Width = w; td.Height = h; td.DepthOrArraySize = 1;
    td.MipLevels = 1; td.Format = f; td.SampleDesc.Count = 1; td.Flags = fl;
    ID3D12Resource* r = NULL;
    dev->lpVtbl->CreateCommittedResource(dev, &hp, D3D12_HEAP_FLAG_NONE, &td, st, NULL, &IID_ID3D12Resource, (void**)&r);
    return r;
}
static ID3D12Resource* buf(UINT64 n, D3D12_HEAP_TYPE t, D3D12_RESOURCE_STATES st)
{
    D3D12_HEAP_PROPERTIES hp = {0}; hp.Type = t;
    D3D12_RESOURCE_DESC bd = {0};
    bd.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER; bd.Width = n; bd.Height = 1; bd.DepthOrArraySize = 1;
    bd.MipLevels = 1; bd.SampleDesc.Count = 1; bd.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
    ID3D12Resource* r = NULL;
    dev->lpVtbl->CreateCommittedResource(dev, &hp, D3D12_HEAP_FLAG_NONE, &bd, st, NULL, &IID_ID3D12Resource, (void**)&r);
    return r;
}
static void barrier(ID3D12Resource* r, D3D12_RESOURCE_STATES a, D3D12_RESOURCE_STATES b)
{
    D3D12_RESOURCE_BARRIER t = {0};
    t.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION; t.Transition.pResource = r;
    t.Transition.Subresource = D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES;
    t.Transition.StateBefore = a; t.Transition.StateAfter = b;
    cl->lpVtbl->ResourceBarrier(cl, 1, &t);
}
/* Upload bytes (bpp bytes/texel) into a texture in COPY_DEST, leaves it in `after`. */
static void upload(ID3D12Resource* t, unsigned w, unsigned h, unsigned bpp, DXGI_FORMAT f, const uint8_t* src,
                   D3D12_RESOURCE_STATES after)
{
    const UINT pitch = (w * bpp + 255u) & ~255u;
    ID3D12Resource* up = buf((UINT64)pitch * h, D3D12_HEAP_TYPE_UPLOAD, D3D12_RESOURCE_STATE_GENERIC_READ);
    uint8_t* m = NULL; D3D12_RANGE nr = {0, 0};
    up->lpVtbl->Map(up, 0, &nr, (void**)&m);
    for (unsigned y = 0; y < h; y++) memcpy(m + (size_t)y * pitch, src + (size_t)y * w * bpp, (size_t)w * bpp);
    up->lpVtbl->Unmap(up, 0, NULL);
    D3D12_TEXTURE_COPY_LOCATION d = {0}, s = {0};
    d.pResource = t; d.Type = D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX;
    s.pResource = up; s.Type = D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT;
    s.PlacedFootprint.Footprint.Format = f; s.PlacedFootprint.Footprint.Width = w;
    s.PlacedFootprint.Footprint.Height = h; s.PlacedFootprint.Footprint.Depth = 1; s.PlacedFootprint.Footprint.RowPitch = pitch;
    cl->lpVtbl->CopyTextureRegion(cl, &d, 0, 0, 0, &s, NULL);
    barrier(t, D3D12_RESOURCE_STATE_COPY_DEST, after);
    run_list();
    up->lpVtbl->Release(up);
}
/* Read a texture (in state `st`) back into out (tight rows). */
static void readback(ID3D12Resource* t, unsigned w, unsigned h, unsigned bpp, DXGI_FORMAT f, D3D12_RESOURCE_STATES st,
                     uint8_t* out)
{
    const UINT pitch = (w * bpp + 255u) & ~255u;
    ID3D12Resource* rb = buf((UINT64)pitch * h, D3D12_HEAP_TYPE_READBACK, D3D12_RESOURCE_STATE_COPY_DEST);
    barrier(t, st, D3D12_RESOURCE_STATE_COPY_SOURCE);
    D3D12_TEXTURE_COPY_LOCATION d = {0}, s = {0};
    d.pResource = rb; d.Type = D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT;
    d.PlacedFootprint.Footprint.Format = f; d.PlacedFootprint.Footprint.Width = w;
    d.PlacedFootprint.Footprint.Height = h; d.PlacedFootprint.Footprint.Depth = 1; d.PlacedFootprint.Footprint.RowPitch = pitch;
    s.pResource = t; s.Type = D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX;
    cl->lpVtbl->CopyTextureRegion(cl, &d, 0, 0, 0, &s, NULL);
    barrier(t, D3D12_RESOURCE_STATE_COPY_SOURCE, st);
    run_list();
    uint8_t* m = NULL; D3D12_RANGE rr = {0, (SIZE_T)pitch * h};
    rb->lpVtbl->Map(rb, 0, &rr, (void**)&m);
    for (unsigned y = 0; y < h; y++) memcpy(out + (size_t)y * w * bpp, m + (size_t)y * pitch, (size_t)w * bpp);
    rb->lpVtbl->Unmap(rb, 0, NULL);
    rb->lpVtbl->Release(rb);
}

static ID3D12DescriptorHeap* s_heap;
/* The nearest CS from src (sw x sh) to a new dst (dw x dh); returns dst's bytes. */
static uint8_t* nearest(const uint8_t* sbytes, unsigned sw, unsigned sh, unsigned dw, unsigned dh, unsigned bpp, DXGI_FORMAT f)
{
    ID3D12Resource* s = tex(sw, sh, f, D3D12_RESOURCE_FLAG_NONE, D3D12_RESOURCE_STATE_COPY_DEST);
    ID3D12Resource* d = tex(dw, dh, f, D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS, D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
    upload(s, sw, sh, bpp, f, sbytes, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
    cl->lpVtbl->SetDescriptorHeaps(cl, 1, &s_heap);
    D3D12_CPU_DESCRIPTOR_HANDLE c; D3D12_GPU_DESCRIPTOR_HANDLE g;
    s_heap->lpVtbl->GetCPUDescriptorHandleForHeapStart(s_heap, &c);
    s_heap->lpVtbl->GetGPUDescriptorHandleForHeapStart(s_heap, &g);
    const int ok = rsx_rs_nearest_cs(dev, cl, s, f, sw, sh, d, f, dw, dh, c,
                                     dev->lpVtbl->GetDescriptorHandleIncrementSize(dev, D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV), g);
    CHECK(ok, "nearest_cs ran %ux%u -> %ux%u", sw, sh, dw, dh);
    run_list();
    uint8_t* out = (uint8_t*)malloc((size_t)dw * dh * bpp);
    readback(d, dw, dh, bpp, f, D3D12_RESOURCE_STATE_UNORDERED_ACCESS, out);
    s->lpVtbl->Release(s); d->lpVtbl->Release(d);
    return out;
}
/* rsx_rs_blit from src (sw x sh RGBA8) to a new dw x dh RGBA8 target; returns its bytes. filter / antiring:
 * rsx_rs_blit_opts' kernel (0 = the plain resample). */
static uint8_t* blitk(const uint8_t* sbytes, unsigned sw, unsigned sh, unsigned dw, unsigned dh, int lin, float e,
                      int filter, int antiring)
{
    const DXGI_FORMAT f = DXGI_FORMAT_R8G8B8A8_UNORM;
    ID3D12Resource* s = tex(sw, sh, f, D3D12_RESOURCE_FLAG_NONE, D3D12_RESOURCE_STATE_COPY_DEST);
    ID3D12Resource* d = tex(dw, dh, f, D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET, D3D12_RESOURCE_STATE_RENDER_TARGET);
    upload(s, sw, sh, 4, f, sbytes, D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE);
    ID3D12DescriptorHeap* rh = NULL;
    D3D12_DESCRIPTOR_HEAP_DESC hd = {0}; hd.Type = D3D12_DESCRIPTOR_HEAP_TYPE_RTV; hd.NumDescriptors = 1;
    dev->lpVtbl->CreateDescriptorHeap(dev, &hd, &IID_ID3D12DescriptorHeap, (void**)&rh);
    D3D12_CPU_DESCRIPTOR_HANDLE rtv; rh->lpVtbl->GetCPUDescriptorHandleForHeapStart(rh, &rtv);
    dev->lpVtbl->CreateRenderTargetView(dev, d, NULL, rtv);
    rsx_rs_blit_opts o; memset(&o, 0, sizeof o); o.linear_light = lin; o.gamma_e = e;
    o.filter = filter; o.antiring = antiring;
    const int ok = rsx_rs_blit(dev, cl, s, f, sw, sh, rtv, f, dw, dh, &o);
    CHECK(ok, "blit ran %ux%u -> %ux%u", sw, sh, dw, dh);
    run_list();
    uint8_t* out = (uint8_t*)malloc((size_t)dw * dh * 4);
    readback(d, dw, dh, 4, f, D3D12_RESOURCE_STATE_RENDER_TARGET, out);
    s->lpVtbl->Release(s); d->lpVtbl->Release(d); rh->lpVtbl->Release(rh);
    return out;
}
static uint8_t* blit(const uint8_t* sbytes, unsigned sw, unsigned sh, unsigned dw, unsigned dh, int lin, float e)
{
    return blitk(sbytes, sw, sh, dw, dh, lin, e, 0, 0);
}
/* The CPU twin's bytes for the same blit. */
static uint8_t* twin(const uint8_t* sbytes, unsigned sw, unsigned sh, unsigned dw, unsigned dh, int lin, float e,
                     int filter, int antiring)
{
    float* fs = (float*)malloc((size_t)sw * sh * 16);
    for (size_t i = 0; i < (size_t)sw * sh * 4; i++) fs[i] = sbytes[i] / 255.0f;
    uint8_t* out = (uint8_t*)malloc((size_t)dw * dh * 4);
    const int l = rsx_up_linear(lin, sw, sh, dw, dh);
    for (unsigned y = 0; y < dh; y++)
        for (unsigned x = 0; x < dw; x++) {
            float o[4];
            rsx_up_sample(fs, sw, sh, filter, dw, dh, x, y, l, antiring, e, o);
            for (int c = 0; c < 4; c++) out[((size_t)y * dw + x) * 4 + c] = (uint8_t)floor(o[c] * 255.0f + 0.5f);
        }
    free(fs);
    return out;
}

static const char* fn_name(int f) { return f == 1 ? "bilinear" : f == 2 ? "bicubic" : f == 3 ? "lanczos" : "plain"; }
static uint32_t rng = 12345u;
static uint8_t rnd8(void) { rng = rng * 1664525u + 1013904223u; return (uint8_t)(rng >> 24); }

int main(void)
{
    HRESULT hr;
    IDXGIFactory4* fac = NULL; IDXGIAdapter* warp = NULL;
    if (FAILED(hr = CreateDXGIFactory1(&IID_IDXGIFactory4, (void**)&fac)) ||
        FAILED(hr = fac->lpVtbl->EnumWarpAdapter(fac, &IID_IDXGIAdapter, (void**)&warp)) ||
        FAILED(hr = D3D12CreateDevice((IUnknown*)warp, D3D_FEATURE_LEVEL_11_0, &IID_ID3D12Device, (void**)&dev))) {
        printf("no WARP device (0x%08lX)\n", (unsigned long)hr); return 2; }
    D3D12_COMMAND_QUEUE_DESC qd = {0}; qd.Type = D3D12_COMMAND_LIST_TYPE_DIRECT;
    dev->lpVtbl->CreateCommandQueue(dev, &qd, &IID_ID3D12CommandQueue, (void**)&q);
    dev->lpVtbl->CreateCommandAllocator(dev, D3D12_COMMAND_LIST_TYPE_DIRECT, &IID_ID3D12CommandAllocator, (void**)&al);
    dev->lpVtbl->CreateCommandList(dev, 0, D3D12_COMMAND_LIST_TYPE_DIRECT, al, NULL, &IID_ID3D12GraphicsCommandList, (void**)&cl);
    dev->lpVtbl->CreateFence(dev, 0, D3D12_FENCE_FLAG_NONE, &IID_ID3D12Fence, (void**)&fence);
    D3D12_DESCRIPTOR_HEAP_DESC hd = {0};
    hd.Type = D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV; hd.NumDescriptors = 2; hd.Flags = D3D12_DESCRIPTOR_HEAP_FLAG_SHADER_VISIBLE;
    dev->lpVtbl->CreateDescriptorHeap(dev, &hd, &IID_ID3D12DescriptorHeap, (void**)&s_heap);
    printf("WARP device\n");

    /* pick at x2 and x3 (RGBA8), a 160x90 guest surface; every texel unique-ish */
    for (unsigned k = 2; k <= 3; k++) {
        const unsigned gw = 160, gh = 90, sw = gw * k, sh = gh * k;
        uint8_t* s = (uint8_t*)malloc((size_t)sw * sh * 4);
        for (unsigned i = 0; i < sw * sh * 4; i++) s[i] = rnd8();
        uint8_t* d = nearest(s, sw, sh, gw, gh, 4, DXGI_FORMAT_R8G8B8A8_UNORM);
        unsigned bad = 0;
        for (unsigned y = 0; y < gh; y++) for (unsigned x = 0; x < gw; x++) {
            const unsigned px = rsx_rs_pick(x, gw, sw), py = rsx_rs_pick(y, gh, sh);
            if (memcmp(d + ((size_t)y * gw + x) * 4, s + ((size_t)py * sw + px) * 4, 4)) bad++;
        }
        CHECK(bad == 0, "pick.x%u RGBA8: %u of %u guest pixels differ from src[pick]", k, bad, gw * gh);
        free(s); free(d);
    }
    /* pick at x2, RGBA16F (bytes compared: a float load/store is exact) */
    {
        const unsigned gw = 64, gh = 36, sw = 128, sh = 72;
        uint16_t* s = (uint16_t*)malloc((size_t)sw * sh * 8);
        for (unsigned i = 0; i < sw * sh * 4; i++) s[i] = (uint16_t)(0x3C00u + (rnd8() << 1));   /* finite halves */
        uint8_t* d = nearest((const uint8_t*)s, sw, sh, gw, gh, 8, DXGI_FORMAT_R16G16B16A16_FLOAT);
        unsigned bad = 0;
        for (unsigned y = 0; y < gh; y++) for (unsigned x = 0; x < gw; x++) {
            const unsigned px = rsx_rs_pick(x, gw, sw), py = rsx_rs_pick(y, gh, sh);
            if (memcmp(d + ((size_t)y * gw + x) * 8, (const uint8_t*)s + ((size_t)py * sw + px) * 8, 8)) bad++;
        }
        CHECK(bad == 0, "pick.x2 RGBA16F: %u differ", bad);
        free(s); free(d);
    }
    /* up x2: guest 160x90 -> 320x180 nearest */
    {
        const unsigned gw = 160, gh = 90, dw = 320, dh = 180;
        uint8_t* s = (uint8_t*)malloc((size_t)gw * gh * 4);
        for (unsigned i = 0; i < gw * gh * 4; i++) s[i] = rnd8();
        uint8_t* d = nearest(s, gw, gh, dw, dh, 4, DXGI_FORMAT_R8G8B8A8_UNORM);
        unsigned bad = 0;
        for (unsigned y = 0; y < dh; y++) for (unsigned x = 0; x < dw; x++) {
            const unsigned gx = rsx_rs_guest_of(x, gw, dw), gy = rsx_rs_guest_of(y, gh, dh);
            if (memcmp(d + ((size_t)y * dw + x) * 4, s + ((size_t)gy * gw + gx) * 4, 4)) bad++;
        }
        CHECK(bad == 0, "up.x2: %u differ from src[guest_of]", bad);
        free(s); free(d);
    }
    /* blit 1:1 (with linear light requested: 1:1 ignores it) */
    {
        const unsigned w = 96, h = 54;
        uint8_t* s = (uint8_t*)malloc((size_t)w * h * 4);
        for (unsigned i = 0; i < w * h * 4; i++) s[i] = rnd8();
        uint8_t* d = blit(s, w, h, w, h, 1, 1.0f);
        CHECK(!memcmp(s, d, (size_t)w * h * 4), "blit.1to1 exact");
        free(s); free(d);
    }
    /* blit box x2 / x3, gamma space */
    for (unsigned k = 2; k <= 3; k++) {
        const unsigned dw = 64, dh = 36, sw = dw * k, sh = dh * k;
        uint8_t* s = (uint8_t*)malloc((size_t)sw * sh * 4);
        for (unsigned i = 0; i < sw * sh * 4; i++) s[i] = rnd8();
        uint8_t* d = blit(s, sw, sh, dw, dh, 0, 1.0f);
        unsigned bad = 0, maxd = 0;
        for (unsigned y = 0; y < dh; y++) for (unsigned x = 0; x < dw; x++) for (unsigned c = 0; c < 4; c++) {
            double sum = 0;
            for (unsigned j = 0; j < k; j++) for (unsigned i = 0; i < k; i++)
                sum += s[(((size_t)(y * k + j)) * sw + x * k + i) * 4 + c];
            const double want = sum / (k * k);
            const unsigned got = d[((size_t)y * dw + x) * 4 + c];
            const unsigned dd = (unsigned)fabs(got - want + 0.0);
            if (fabs(got - want) > 1.0) bad++;
            if (dd > maxd) maxd = dd;
        }
        CHECK(bad == 0, "blit.box%u: %u channel values more than 1/255 off the box mean (max %u)", k, bad, maxd);
        free(s); free(d);
    }
    /* blit with the video-out exponent: a flat 128 grey at e = 1/1.2 */
    {
        const unsigned w = 32, h = 18;
        const float e = 1.0f / 1.2f;
        uint8_t* s2 = (uint8_t*)malloc((size_t)w * 2 * h * 2 * 4);
        for (unsigned i = 0; i < w * 2 * h * 2; i++) { s2[i * 4] = s2[i * 4 + 1] = s2[i * 4 + 2] = 128; s2[i * 4 + 3] = 255; }
        uint8_t* d = blit(s2, w * 2, h * 2, w, h, 0, e);
        const int want = (int)floor(pow(128.0 / 255.0, e) * 255.0 + 0.5);
        CHECK(abs((int)d[0] - want) <= 1 && d[3] == 255, "blit.gamma: %u want %d (alpha %u)", d[0], want, d[3]);
        free(s2); free(d);
    }
    /* ---- the window pass's kernels (rsx_upscale.h) against the CPU twin */
    {
        static const struct { unsigned sw, sh, dw, dh; int lin; const char* what; } c[] = {
            { 64, 36, 128, 54, 1, "upscale 2.0x1.5 (1280x720 -> 2560x1080)" },
            { 48, 27, 64, 27, 1, "upscale 1.333x1 (1280x720 -> 1707x720)" },
            { 128, 72, 64, 54, 1, "downsample 2x1.333 linear light (x2 -> 2560x1080)" },
            { 96, 54, 64, 27, 1, "downsample 1.5x2 linear light (x3 -> 2560x1080)" },
            { 37, 21, 37, 21, 1, "1:1" },
        };
        static const char* fn[4] = { "", "bilinear", "bicubic", "lanczos" };
        for (unsigned k = 0; k < sizeof c / sizeof c[0]; k++) {
            uint8_t* s = (uint8_t*)malloc((size_t)c[k].sw * c[k].sh * 4);
            for (unsigned i = 0; i < c[k].sw * c[k].sh * 4; i++) s[i] = rnd8();
            for (int f = RSX_UP_BILINEAR; f <= RSX_UP_LANCZOS; f++)
                for (int ar = 0; ar < 2; ar++) {
                    uint8_t* g = blitk(s, c[k].sw, c[k].sh, c[k].dw, c[k].dh, c[k].lin, 1.0f, f, ar);
                    uint8_t* t = twin(s, c[k].sw, c[k].sh, c[k].dw, c[k].dh, c[k].lin, 1.0f, f, ar);
                    unsigned bad = 0, maxd = 0;
                    for (size_t i = 0; i < (size_t)c[k].dw * c[k].dh * 4; i++) {
                        const unsigned dd = (unsigned)abs((int)g[i] - (int)t[i]);
                        if (dd > 1) bad++;
                        if (dd > maxd) maxd = dd;
                    }
                    const int one = c[k].sw == c[k].dw && c[k].sh == c[k].dh;
                    if (one) CHECK(!memcmp(g, s, (size_t)c[k].dw * c[k].dh * 4), "up.twin %s %s%s: 1:1 not exact", fn[f],
                                   c[k].what, ar ? " clamped" : "");
                    CHECK(bad == 0, "up.twin %s %s%s: %u channel values more than 1/255 off the CPU twin (max %u)", fn[f],
                          c[k].what, ar ? " clamped" : "", bad, maxd);
                    printf("  up.twin %-8s %-50s %s max |gpu - cpu| %u/255\n", fn[f], c[k].what,
                           ar ? "clamped  " : "unclamped", maxd);
                    free(g); free(t);
                }
            free(s);
        }
    }
    /* flat colour through every kernel, up and down */
    for (int f = RSX_UP_BILINEAR; f <= RSX_UP_LANCZOS; f++) {
        uint8_t* s = (uint8_t*)malloc(96 * 54 * 4);
        for (unsigned i = 0; i < 96 * 54; i++) { s[i * 4] = 77; s[i * 4 + 1] = 140; s[i * 4 + 2] = 201; s[i * 4 + 3] = 255; }
        uint8_t* a = blitk(s, 96, 54, 160, 81, 1, 1.0f, f, 1);
        uint8_t* b = blitk(s, 96, 54, 64, 27, 1, 1.0f, f, 1);
        unsigned bad = 0;
        for (unsigned i = 0; i < 160 * 81; i++) bad += abs(a[i * 4] - 77) > 1 || abs(a[i * 4 + 1] - 140) > 1 || abs(a[i * 4 + 2] - 201) > 1;
        for (unsigned i = 0; i < 64 * 27; i++) bad += abs(b[i * 4] - 77) > 1 || abs(b[i * 4 + 1] - 140) > 1 || abs(b[i * 4 + 2] - 201) > 1;
        CHECK(bad == 0, "up.flat %s: %u pixels moved", fn_name(f), bad);
        free(s); free(a); free(b);
    }
    /* a hard step 26 | 230 (HUD text on a dark scene), upscaled 2.0 x 1.5 */
    {
        const unsigned sw = 32, sh = 8, dw = 64, dh = 12;
        uint8_t* s = (uint8_t*)malloc((size_t)sw * sh * 4);
        for (unsigned y = 0; y < sh; y++) for (unsigned x = 0; x < sw; x++) {
            const uint8_t v = (x == 8 || x >= 20) ? 230 : 26;
            uint8_t* p = s + ((size_t)y * sw + x) * 4; p[0] = p[1] = p[2] = v; p[3] = 255; }
        uint8_t* u = blitk(s, sw, sh, dw, dh, 1, 1.0f, RSX_UP_LANCZOS, 0);
        uint8_t* k = blitk(s, sw, sh, dw, dh, 1, 1.0f, RSX_UP_LANCZOS, 1);
        int umin = 255, umax = 0, kmin = 255, kmax = 0;
        for (unsigned i = 0; i < dw * dh; i++) {
            if (u[i * 4] < umin) umin = u[i * 4];
            if (u[i * 4] > umax) umax = u[i * 4];
            if (k[i * 4] < kmin) kmin = k[i * 4];
            if (k[i * 4] > kmax) kmax = k[i * 4];
        }
        CHECK(umin < 26 && umax > 230, "up.ring: unclamped Lanczos-2 should ring (%d..%d)", umin, umax);
        CHECK(kmin >= 26 && kmax <= 230, "up.ring: clamped Lanczos-2 leaves 26..230 (%d..%d)", kmin, kmax);
        printf("  up.ring lanczos on a 26 | 230 step: unclamped %d..%d, clamped %d..%d\n", umin, umax, kmin, kmax);
        free(s); free(u); free(k);
    }
    /* the video-out exponent after a kernel (the scaled display surface at RES_SCALE) */
    {
        uint8_t* s = (uint8_t*)malloc(64 * 36 * 4);
        for (unsigned i = 0; i < 64 * 36; i++) { s[i * 4] = s[i * 4 + 1] = s[i * 4 + 2] = 128; s[i * 4 + 3] = 255; }
        const float e = 1.0f / 1.2f;
        uint8_t* d = blitk(s, 64, 36, 32, 27, 1, e, RSX_UP_BICUBIC, 1);
        const int want = (int)floor(pow(128.0 / 255.0, e) * 255.0 + 0.5);
        CHECK(abs((int)d[0] - want) <= 1, "up.gamma: %u want %d", d[0], want);
        free(s); free(d);
    }
    printf("test_res_pass_warp: %d passed, %d failed\n", g_pass, g_fail);
    return g_fail ? 1 : 0;
}
