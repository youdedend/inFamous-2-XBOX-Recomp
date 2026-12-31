/*
 * ps3recomp - the PC post-processing passes (libs/video/rsx_postfx.c) on a real
 * D3D12 device (WARP), on synthetic images (no game data):
 *
 *   aa.flat        flat colour is unchanged (every pixel, exact)
 *   aa.edge        a hard, aliased (point-sampled) slanted edge gets smoother: the
 *                  largest step along the edge's rows falls, intermediate values
 *                  appear, and the error against the edge's exact coverage
 *                  (16x16 supersampled) falls; far from the edge nothing changes
 *   aa.vertical    the same for a near-vertical edge (the other direction)
 *   aa.text        one-pixel features (a checker) are left mostly alone: no
 *                  smearing beyond the sub-pixel blend's 3/4
 *   cas.zero       sharpen at 0 is the identity (random image, exact)
 *   cas.flat       flat colour unchanged at 100% (exact)
 *   cas.cpu        the shader equals rsx_pfx_cas_px (the CPU twin) within 1/255
 *   cas.ramp       a soft (3 px) step gets a steeper middle at 100%
 *   mask           with a scene and a finished frame (the scene plus "HUD"
 *                  pixels) every HUD pixel is the finished frame's, exactly, and
 *                  every other pixel the unmasked pass's; also for the sharpen
 *   chain          aa into a temporary, then the masked sharpen from it (the
 *                  backend's "both" plan) keeps the HUD exact
 *   pipelines      no pipeline exists before the first pass
 *
 * Windows only. From external/ps3recomp:
 *   clang-cl /nologo -I libs/video libs/video/tests/test_postfx_warp.c libs/video/rsx_postfx.c
 *     d3d12.lib dxgi.lib d3dcompiler.lib dxguid.lib /Fe:T/test_postfx_warp.exe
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
#include "rsx_postfx.h"
#pragma comment(lib, "d3d12.lib")
#pragma comment(lib, "dxgi.lib")
#pragma comment(lib, "dxguid.lib")

static int g_fail, g_pass;
#define CHECK(c, ...) do { if (c) g_pass++; else { g_fail++; printf("FAIL: "); printf(__VA_ARGS__); printf("\n"); } } while (0)

static ID3D12Device* dev; static ID3D12CommandQueue* q; static ID3D12CommandAllocator* al;
static ID3D12GraphicsCommandList* cl; static ID3D12Fence* fence; static UINT64 fv;
static const DXGI_FORMAT F8 = DXGI_FORMAT_R8G8B8A8_UNORM;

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
static ID3D12Resource* tex(unsigned w, unsigned h, D3D12_RESOURCE_FLAGS fl, D3D12_RESOURCE_STATES st)
{
    D3D12_HEAP_PROPERTIES hp = {0}; hp.Type = D3D12_HEAP_TYPE_DEFAULT;
    D3D12_RESOURCE_DESC td = {0};
    td.Dimension = D3D12_RESOURCE_DIMENSION_TEXTURE2D; td.Width = w; td.Height = h; td.DepthOrArraySize = 1;
    td.MipLevels = 1; td.Format = F8; td.SampleDesc.Count = 1; td.Flags = fl;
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
/* A texture holding these RGBA8 bytes, in PIXEL_SHADER_RESOURCE. */
static ID3D12Resource* upload(const uint8_t* src, unsigned w, unsigned h)
{
    ID3D12Resource* t = tex(w, h, D3D12_RESOURCE_FLAG_NONE, D3D12_RESOURCE_STATE_COPY_DEST);
    const UINT pitch = (w * 4u + 255u) & ~255u;
    ID3D12Resource* up = buf((UINT64)pitch * h, D3D12_HEAP_TYPE_UPLOAD, D3D12_RESOURCE_STATE_GENERIC_READ);
    uint8_t* m = NULL; D3D12_RANGE nr = {0, 0};
    up->lpVtbl->Map(up, 0, &nr, (void**)&m);
    for (unsigned y = 0; y < h; y++) memcpy(m + (size_t)y * pitch, src + (size_t)y * w * 4, (size_t)w * 4);
    up->lpVtbl->Unmap(up, 0, NULL);
    D3D12_TEXTURE_COPY_LOCATION d = {0}, s = {0};
    d.pResource = t; d.Type = D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX;
    s.pResource = up; s.Type = D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT;
    s.PlacedFootprint.Footprint.Format = F8; s.PlacedFootprint.Footprint.Width = w;
    s.PlacedFootprint.Footprint.Height = h; s.PlacedFootprint.Footprint.Depth = 1; s.PlacedFootprint.Footprint.RowPitch = pitch;
    cl->lpVtbl->CopyTextureRegion(cl, &d, 0, 0, 0, &s, NULL);
    barrier(t, D3D12_RESOURCE_STATE_COPY_DEST, D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE);
    run_list();
    up->lpVtbl->Release(up);
    return t;
}
static void readback(ID3D12Resource* t, unsigned w, unsigned h, D3D12_RESOURCE_STATES st, uint8_t* out)
{
    const UINT pitch = (w * 4u + 255u) & ~255u;
    ID3D12Resource* rb = buf((UINT64)pitch * h, D3D12_HEAP_TYPE_READBACK, D3D12_RESOURCE_STATE_COPY_DEST);
    barrier(t, st, D3D12_RESOURCE_STATE_COPY_SOURCE);
    D3D12_TEXTURE_COPY_LOCATION d = {0}, s = {0};
    d.pResource = rb; d.Type = D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT;
    d.PlacedFootprint.Footprint.Format = F8; d.PlacedFootprint.Footprint.Width = w;
    d.PlacedFootprint.Footprint.Height = h; d.PlacedFootprint.Footprint.Depth = 1; d.PlacedFootprint.Footprint.RowPitch = pitch;
    s.pResource = t; s.Type = D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX;
    cl->lpVtbl->CopyTextureRegion(cl, &d, 0, 0, 0, &s, NULL);
    barrier(t, D3D12_RESOURCE_STATE_COPY_SOURCE, st);
    run_list();
    uint8_t* m = NULL; D3D12_RANGE rr = {0, (SIZE_T)pitch * h};
    rb->lpVtbl->Map(rb, 0, &rr, (void**)&m);
    for (unsigned y = 0; y < h; y++) memcpy(out + (size_t)y * w * 4, m + (size_t)y * pitch, (size_t)w * 4);
    rb->lpVtbl->Unmap(rb, 0, NULL);
    rb->lpVtbl->Release(rb);
}
/* A render target and its RTV. */
static ID3D12DescriptorHeap* s_rtvh;
static ID3D12Resource* target(unsigned w, unsigned h, D3D12_CPU_DESCRIPTOR_HANDLE* rtv)
{
    ID3D12Resource* d = tex(w, h, D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET, D3D12_RESOURCE_STATE_RENDER_TARGET);
    s_rtvh->lpVtbl->GetCPUDescriptorHandleForHeapStart(s_rtvh, rtv);
    dev->lpVtbl->CreateRenderTargetView(dev, d, NULL, *rtv);
    return d;
}
/* One pass of `kind` over src (and the mask pair when scene / fin are given); returns the output bytes. */
static uint8_t* pass(int kind, const uint8_t* src, const uint8_t* scene, const uint8_t* fin, unsigned w, unsigned h,
                     float sharp)
{
    ID3D12Resource* s = upload(src, w, h);
    ID3D12Resource* sc = scene ? upload(scene, w, h) : NULL;
    ID3D12Resource* fi = fin ? upload(fin, w, h) : NULL;
    D3D12_CPU_DESCRIPTOR_HANDLE rtv;
    ID3D12Resource* d = target(w, h, &rtv);
    const int ok = rsx_pfx_pass(dev, cl, kind, s, sc, fi, F8, w, h, rtv, F8, sharp, 0);
    CHECK(ok, "pass %d ran (%ux%u)", kind, w, h);
    run_list();
    uint8_t* out = (uint8_t*)malloc((size_t)w * h * 4);
    readback(d, w, h, D3D12_RESOURCE_STATE_RENDER_TARGET, out);
    s->lpVtbl->Release(s); d->lpVtbl->Release(d);
    if (sc) sc->lpVtbl->Release(sc);
    if (fi) fi->lpVtbl->Release(fi);
    return out;
}
/* The backend's "both" plan: aa (unmasked) into a temporary, then the masked sharpen from it. */
static uint8_t* chain(const uint8_t* scene, const uint8_t* fin, unsigned w, unsigned h, float sharp)
{
    ID3D12Resource* sc = upload(scene, w, h);
    ID3D12Resource* fi = upload(fin, w, h);
    D3D12_CPU_DESCRIPTOR_HANDLE rtv;
    ID3D12Resource* t = target(w, h, &rtv);
    CHECK(rsx_pfx_pass(dev, cl, RSX_PFX_FXAA, sc, NULL, NULL, F8, w, h, rtv, F8, 0.0f, 0), "chain: aa ran");
    barrier(t, D3D12_RESOURCE_STATE_RENDER_TARGET, D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE);
    run_list();
    D3D12_CPU_DESCRIPTOR_HANDLE rtv2;
    ID3D12Resource* d = target(w, h, &rtv2);
    CHECK(rsx_pfx_pass(dev, cl, RSX_PFX_CAS, t, sc, fi, F8, w, h, rtv2, F8, sharp, 0), "chain: sharpen ran");
    run_list();
    uint8_t* out = (uint8_t*)malloc((size_t)w * h * 4);
    readback(d, w, h, D3D12_RESOURCE_STATE_RENDER_TARGET, out);
    sc->lpVtbl->Release(sc); fi->lpVtbl->Release(fi); t->lpVtbl->Release(t); d->lpVtbl->Release(d);
    return out;
}

static uint32_t rng = 12345u;
static uint8_t rnd8(void) { rng = rng * 1664525u + 1013904223u; return (uint8_t)(rng >> 24); }

/* A slanted edge: white above y = y0 + slope * x (slope = dy/dx), dark below; colour channels identical.
 * Point-sampled (aliased) at pixel centres, and its exact coverage from 16x16 sub-samples. */
static void edge_img(unsigned w, unsigned h, double y0, double slope, int vertical, uint8_t* pt, double* cov)
{
    for (unsigned y = 0; y < h; y++) for (unsigned x = 0; x < w; x++) {
        const double px = vertical ? y : x, py = vertical ? x : y;
        const int in = py + 0.5 < y0 + slope * (px + 0.5);
        int n = 0;
        for (int j = 0; j < 16; j++) for (int i = 0; i < 16; i++)
            if (py + (j + 0.5) / 16.0 < y0 + slope * (px + (i + 0.5) / 16.0)) n++;
        const uint8_t lo = 30, hi = 230;
        uint8_t* o = pt + ((size_t)y * w + x) * 4;
        o[0] = o[1] = o[2] = in ? hi : lo; o[3] = 255;
        cov[(size_t)y * w + x] = lo + (hi - lo) * (n / 256.0);
    }
}
/* Edge metrics over the band within 3 px of the edge: the largest step between neighbours ALONG the edge
 * (x for a near-horizontal edge), the count of in-between values, the mean error against the coverage. */
static void edge_metrics(const uint8_t* img, const double* cov, unsigned w, unsigned h, double y0, double slope,
                         int vertical, double* maxstep, int* mids, double* err)
{
    *maxstep = 0; *mids = 0; *err = 0;
    int n = 0;
    for (unsigned y = 1; y + 1 < h; y++) for (unsigned x = 1; x + 2 < w; x++) {
        const double px = vertical ? y : x, py = vertical ? x : y;
        if (fabs(py + 0.5 - (y0 + slope * (px + 0.5))) > 3.0) continue;
        const uint8_t a = img[((size_t)y * w + x) * 4];
        const uint8_t b = vertical ? img[((size_t)(y + 1) * w + x) * 4] : img[((size_t)y * w + x + 1) * 4];
        const double st = fabs((double)a - b);
        if (st > *maxstep) *maxstep = st;
        if (a > 35 && a < 225) (*mids)++;
        *err += fabs(a - cov[(size_t)y * w + x]);
        n++;
    }
    if (n) *err /= n;
}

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
    D3D12_DESCRIPTOR_HEAP_DESC hd = {0}; hd.Type = D3D12_DESCRIPTOR_HEAP_TYPE_RTV; hd.NumDescriptors = 1;
    dev->lpVtbl->CreateDescriptorHeap(dev, &hd, &IID_ID3D12DescriptorHeap, (void**)&s_rtvh);
    printf("WARP device\n");

    CHECK(rsx_pfx_pipelines() == 0, "pipelines: none before the first pass");

    const unsigned W = 160, H = 96;
    uint8_t* img = (uint8_t*)malloc((size_t)W * H * 4);
    double* cov = (double*)malloc(sizeof(double) * W * H);

    /* aa.flat / cas.flat */
    for (unsigned i = 0; i < W * H; i++) { img[i * 4] = 87; img[i * 4 + 1] = 140; img[i * 4 + 2] = 201; img[i * 4 + 3] = 255; }
    { uint8_t* o = pass(RSX_PFX_FXAA, img, NULL, NULL, W, H, 0); CHECK(!memcmp(o, img, (size_t)W * H * 4), "aa.flat exact"); free(o); }
    { uint8_t* o = pass(RSX_PFX_CAS, img, NULL, NULL, W, H, 1.0f); CHECK(!memcmp(o, img, (size_t)W * H * 4), "cas.flat exact at 100%%"); free(o); }
    CHECK(rsx_pfx_pipelines() == 2, "pipelines: one per pass kind used (%d)", rsx_pfx_pipelines());

    /* aa.edge (near-horizontal, slope 1/5) and aa.vertical (near-vertical, slope 1/7) */
    for (int v = 0; v < 2; v++) {
        const double y0 = v ? 50.0 : 30.0, slope = v ? 1.0 / 7.0 : 1.0 / 5.0;
        const unsigned w = v ? H : W, h = v ? W : H;   /* vertical: the image transposed */
        edge_img(w, h, y0, slope, v, img, cov);
        uint8_t* o = pass(RSX_PFX_FXAA, img, NULL, NULL, w, h, 0);
        double ms0, ms1, e0, e1; int m0, m1;
        edge_metrics(img, cov, w, h, y0, slope, v, &ms0, &m0, &e0);
        edge_metrics(o, cov, w, h, y0, slope, v, &ms1, &m1, &e1);
        printf("  aa.%s: largest step along the edge %.0f -> %.0f, in-between pixels %d -> %d, "
               "mean error vs coverage %.2f -> %.2f\n", v ? "vertical" : "edge", ms0, ms1, m0, m1, e0, e1);
        CHECK(ms1 < 0.6 * ms0, "aa.%s: the stair steps shrink (%.0f -> %.0f)", v ? "vertical" : "edge", ms0, ms1);
        CHECK(m1 > m0 + 20, "aa.%s: in-between values appear (%d -> %d)", v ? "vertical" : "edge", m0, m1);
        CHECK(e1 < 0.7 * e0, "aa.%s: closer to the exact coverage (%.2f -> %.2f)", v ? "vertical" : "edge", e0, e1);
        /* far from the edge: unchanged */
        unsigned far_bad = 0;
        for (unsigned y = 0; y < h; y++) for (unsigned x = 0; x < w; x++) {
            const double px = v ? y : x, py = v ? x : y;
            if (fabs(py + 0.5 - (y0 + slope * (px + 0.5))) < 3.0) continue;
            if (memcmp(o + ((size_t)y * w + x) * 4, img + ((size_t)y * w + x) * 4, 4)) far_bad++;
        }
        CHECK(far_bad == 0, "aa.%s: pixels 3+ px from the edge unchanged (%u differ)", v ? "vertical" : "edge", far_bad);
        free(o);
    }

    /* aa.text: one-pixel features (a checker, the worst case: the reason the HUD is masked) are blended,
     * never pushed outside the input's range (every output is a bilinear tap of the input) */
    {
        for (unsigned y = 0; y < H; y++) for (unsigned x = 0; x < W; x++) {
            uint8_t* p = img + ((size_t)y * W + x) * 4;
            p[0] = p[1] = p[2] = ((x ^ y) & 1) ? 220 : 40; p[3] = 255;
        }
        uint8_t* o = pass(RSX_PFX_FXAA, img, NULL, NULL, W, H, 0);
        double c0 = 0, c1 = 0;
        unsigned out_of_range = 0;
        for (unsigned y = 4; y + 4 < H; y++) for (unsigned x = 4; x + 4 < W; x++) {
            c0 += fabs((double)img[((size_t)y * W + x) * 4] - img[((size_t)y * W + x + 1) * 4]);
            c1 += fabs((double)o[((size_t)y * W + x) * 4] - o[((size_t)y * W + x + 1) * 4]);
            const uint8_t v = o[((size_t)y * W + x) * 4];
            if (v < 40 || v > 220) out_of_range++;
        }
        printf("  aa.text: a one-pixel checker keeps %.0f%% of its contrast (why the HUD is masked)\n", 100.0 * c1 / c0);
        CHECK(out_of_range == 0, "aa.text: outputs stay within the input's range (%u out)", out_of_range);
        free(o);
    }

    /* cas.zero / cas.cpu / cas.ramp */
    {
        for (unsigned i = 0; i < W * H * 4; i++) img[i] = rnd8();
        uint8_t* o = pass(RSX_PFX_CAS, img, NULL, NULL, W, H, 0.0f);
        int same = 1;
        for (unsigned i = 0; i < W * H; i++) if (memcmp(o + i * 4, img + i * 4, 4)) same = 0;
        CHECK(same, "cas.zero: sharpen 0 is the identity (exact)");
        free(o);
        /* a smooth random image (2x2 blocks blurred) against the CPU twin */
        for (unsigned y = 0; y < H; y++) for (unsigned x = 0; x < W; x++) for (unsigned c = 0; c < 3; c++)
            img[((size_t)y * W + x) * 4 + c] = (uint8_t)(64 + ((x * 7 + y * 3 + c * 50) % 128) / 2 + (rnd8() & 15));
        for (unsigned float_s = 0; float_s < 3; float_s++) {
            const float s = float_s == 0 ? 0.25f : float_s == 1 ? 0.6f : 1.0f;
            o = pass(RSX_PFX_CAS, img, NULL, NULL, W, H, s);
            int maxd = 0;
            for (unsigned y = 1; y + 1 < H; y++) for (unsigned x = 1; x + 1 < W; x++) for (unsigned c = 0; c < 3; c++) {
                const uint8_t* p = img + ((size_t)y * W + x) * 4 + c;
                const float want = rsx_pfx_cas_px(p[0] / 255.0f, p[-(int)W * 4] / 255.0f, p[W * 4] / 255.0f,
                                                   p[-4] / 255.0f, p[4] / 255.0f, s) * 255.0f;
                const int d = abs((int)o[((size_t)y * W + x) * 4 + c] - (int)floorf(want + 0.5f));
                if (d > maxd) maxd = d;
            }
            CHECK(maxd <= 1, "cas.cpu at %.0f%%: the shader equals the CPU twin within 1/255 (max %d)", s * 100.0f, maxd);
            free(o);
        }
        /* a soft (blurred) horizontal step from 60 to 190 over 3 px */
        for (unsigned y = 0; y < H; y++) for (unsigned x = 0; x < W; x++) {
            const double t = (x < 74) ? 0.0 : (x >= 77 ? 1.0 : (x - 74) / 3.0);
            uint8_t* p = img + ((size_t)y * W + x) * 4;
            p[0] = p[1] = p[2] = (uint8_t)(60 + 130 * (0.5 - 0.5 * cos(t * 3.14159265))); p[3] = 255;
        }
        o = pass(RSX_PFX_CAS, img, NULL, NULL, W, H, 1.0f);
        int s0 = 0, s1 = 0;
        for (unsigned x = 70; x < 90; x++) {
            const int a = abs((int)img[((size_t)40 * W + x + 1) * 4] - (int)img[((size_t)40 * W + x) * 4]);
            const int b = abs((int)o[((size_t)40 * W + x + 1) * 4] - (int)o[((size_t)40 * W + x) * 4]);
            if (a > s0) s0 = a;
            if (b > s1) s1 = b;
        }
        printf("  cas.ramp: steepest step %d -> %d\n", s0, s1);
        CHECK(s1 >= s0 + 8, "cas.ramp: the soft step's middle gets steeper at 100%% (%d -> %d)", s0, s1);
        free(o);
    }

    /* mask: a scene with an edge; the finished frame = the scene plus HUD pixels (a box, text-like strokes,
     * a half-transparent bar). Every HUD pixel must be the finished frame's; the rest the unmasked pass's. */
    {
        uint8_t* scene = (uint8_t*)malloc((size_t)W * H * 4);
        uint8_t* fin = (uint8_t*)malloc((size_t)W * H * 4);
        edge_img(W, H, 30.0, 0.2, 0, scene, cov);
        memcpy(fin, scene, (size_t)W * H * 4);
        unsigned nhud = 0;
        for (unsigned y = 0; y < H; y++) for (unsigned x = 0; x < W; x++) {
            uint8_t* p = fin + ((size_t)y * W + x) * 4;
            int hud = 0;
            if (x >= 10 && x < 40 && y >= 20 && y < 44) { p[0] = 250; p[1] = 210; p[2] = 40; hud = 1; }   /* a box over the edge */
            else if (y >= 70 && y < 80 && x >= 60 && x < 140 && ((x / 3 + y) % 4 == 0)) { p[0] = p[1] = p[2] = 255; hud = 1; }   /* strokes */
            else if (y >= 84 && y < 92) { p[0] = (uint8_t)(p[0] / 2); p[1] = (uint8_t)(p[1] / 2); p[2] = (uint8_t)(p[2] / 2 + 60); hud = 1; }   /* a translucent bar */
            if (hud) nhud++;
        }
        for (int k = 0; k < 2; k++) {
            const int kind = k ? RSX_PFX_CAS : RSX_PFX_FXAA;
            uint8_t* om = pass(kind, scene, scene, fin, W, H, 1.0f);
            uint8_t* ou = pass(kind, scene, NULL, NULL, W, H, 1.0f);
            unsigned hud_bad = 0, rest_bad = 0, hud_n = 0;
            for (unsigned i = 0; i < W * H; i++) {
                const int hud = memcmp(fin + i * 4, scene + i * 4, 3) != 0;
                if (hud) { hud_n++; if (memcmp(om + i * 4, fin + i * 4, 4)) hud_bad++; }
                else if (memcmp(om + i * 4, ou + i * 4, 3)) rest_bad++;
            }
            CHECK(hud_n > 1000 && hud_bad == 0, "mask.%s: %u HUD pixels, %u not the finished frame's",
                  k ? "cas" : "aa", hud_n, hud_bad);
            CHECK(rest_bad == 0, "mask.%s: the other pixels are the unmasked pass's (%u differ)", k ? "cas" : "aa", rest_bad);
            free(om); free(ou);
        }
        /* chain: aa then the masked sharpen */
        uint8_t* oc = chain(scene, fin, W, H, 0.5f);
        unsigned hud_bad = 0, changed = 0;
        for (unsigned i = 0; i < W * H; i++) {
            const int hud = memcmp(fin + i * 4, scene + i * 4, 3) != 0;
            if (hud && memcmp(oc + i * 4, fin + i * 4, 4)) hud_bad++;
            if (!hud && memcmp(oc + i * 4, scene + i * 4, 3)) changed++;
        }
        CHECK(hud_bad == 0 && changed > 50, "chain: HUD exact (%u differ), the scene's edge filtered (%u pixels)", hud_bad, changed);
        free(oc);
        (void)nhud;
        free(scene); free(fin);
    }

    printf("test_postfx_warp: %d passed, %d failed\n", g_pass, g_fail);
    return g_fail ? 1 : 0;
}
