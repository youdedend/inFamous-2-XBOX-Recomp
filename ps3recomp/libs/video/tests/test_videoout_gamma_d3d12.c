/*
 * ps3recomp - the video-out gamma present pass on a real D3D12 device.
 *
 * Runs rsx_videoout_gamma_d3d12() (libs/video/rsx_videoout_gamma.c) on a
 * 256x4 R8G8B8A8 render target holding every 8-bit code (R = x, G = 255 - x,
 * B = x, A = 255 - x), reads it back and compares it with the reference
 * transfer rsx_vog_apply8: RGB within one code of round(255*(v/255)^e) (the
 * shader computes pow in fp32; the reference in double), alpha untouched,
 * every row identical. Uses the WARP adapter, so no GPU is needed.
 *
 * Windows only. From external/ps3recomp:
 *   clang-cl /nologo -I include -I libs/video libs/video/tests/test_videoout_gamma_d3d12.c
 *     libs/video/rsx_videoout_gamma.c d3d12.lib dxgi.lib d3dcompiler.lib dxguid.lib /Fe:T/tvgd.exe
 *   set VIDEOOUT_GAMMA_FORCE=1.2 && T/tvgd.exe      (also 0.8; with VIDEOOUT_GAMMA=inv)
 * Without VIDEOOUT_GAMMA_FORCE it uses gamma 1.0 and checks the pass is a
 * no-op (identity: no draw).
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
#include "rsx_videoout_gamma.h"

void rsx_videoout_gamma_d3d12(ID3D12Device*, ID3D12GraphicsCommandList*, ID3D12Resource*,
                              D3D12_CPU_DESCRIPTOR_HANDLE, UINT, UINT);

#define W 256u
#define H 4u
#define PITCH 1024u   /* 256 * 4, already 256-aligned */

static int fail(const char* what, HRESULT hr)
{
    printf("[FAIL] %s (0x%08lX)\n", what, (unsigned long)hr);
    return 1;
}

int main(void)
{
    IDXGIFactory4* fac = NULL; IDXGIAdapter* warp = NULL; ID3D12Device* dev = NULL;
    HRESULT hr = CreateDXGIFactory1(&IID_IDXGIFactory4, (void**)&fac);
    if (FAILED(hr)) return fail("CreateDXGIFactory1", hr);
    hr = fac->lpVtbl->EnumWarpAdapter(fac, &IID_IDXGIAdapter, (void**)&warp);
    if (FAILED(hr)) return fail("EnumWarpAdapter", hr);
    hr = D3D12CreateDevice((IUnknown*)warp, D3D_FEATURE_LEVEL_11_0, &IID_ID3D12Device, (void**)&dev);
    if (FAILED(hr)) return fail("D3D12CreateDevice(WARP)", hr);

    D3D12_COMMAND_QUEUE_DESC qd = {0};
    qd.Type = D3D12_COMMAND_LIST_TYPE_DIRECT;
    ID3D12CommandQueue* q = NULL; ID3D12CommandAllocator* al = NULL; ID3D12GraphicsCommandList* cl = NULL;
    ID3D12Fence* fence = NULL;
    if (FAILED(hr = dev->lpVtbl->CreateCommandQueue(dev, &qd, &IID_ID3D12CommandQueue, (void**)&q)))
        return fail("CreateCommandQueue", hr);
    if (FAILED(hr = dev->lpVtbl->CreateCommandAllocator(dev, D3D12_COMMAND_LIST_TYPE_DIRECT,
                                                        &IID_ID3D12CommandAllocator, (void**)&al)))
        return fail("CreateCommandAllocator", hr);
    if (FAILED(hr = dev->lpVtbl->CreateCommandList(dev, 0, D3D12_COMMAND_LIST_TYPE_DIRECT, al, NULL,
                                                   &IID_ID3D12GraphicsCommandList, (void**)&cl)))
        return fail("CreateCommandList", hr);
    if (FAILED(hr = dev->lpVtbl->CreateFence(dev, 0, D3D12_FENCE_FLAG_NONE, &IID_ID3D12Fence, (void**)&fence)))
        return fail("CreateFence", hr);

    /* The "backbuffer": a render target, plus an upload and a readback buffer. */
    D3D12_HEAP_PROPERTIES hdef = {0}, hup = {0}, hrb = {0};
    hdef.Type = D3D12_HEAP_TYPE_DEFAULT; hup.Type = D3D12_HEAP_TYPE_UPLOAD; hrb.Type = D3D12_HEAP_TYPE_READBACK;
    D3D12_RESOURCE_DESC td = {0};
    td.Dimension = D3D12_RESOURCE_DIMENSION_TEXTURE2D; td.Width = W; td.Height = H;
    td.DepthOrArraySize = 1; td.MipLevels = 1; td.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
    td.SampleDesc.Count = 1; td.Flags = D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET;
    D3D12_RESOURCE_DESC bd = {0};
    bd.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER; bd.Width = (UINT64)PITCH * H; bd.Height = 1;
    bd.DepthOrArraySize = 1; bd.MipLevels = 1; bd.SampleDesc.Count = 1; bd.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
    ID3D12Resource *rt = NULL, *up = NULL, *rb = NULL;
    if (FAILED(hr = dev->lpVtbl->CreateCommittedResource(dev, &hdef, D3D12_HEAP_FLAG_NONE, &td,
            D3D12_RESOURCE_STATE_COPY_DEST, NULL, &IID_ID3D12Resource, (void**)&rt)))
        return fail("render target", hr);
    if (FAILED(hr = dev->lpVtbl->CreateCommittedResource(dev, &hup, D3D12_HEAP_FLAG_NONE, &bd,
            D3D12_RESOURCE_STATE_GENERIC_READ, NULL, &IID_ID3D12Resource, (void**)&up)))
        return fail("upload buffer", hr);
    if (FAILED(hr = dev->lpVtbl->CreateCommittedResource(dev, &hrb, D3D12_HEAP_FLAG_NONE, &bd,
            D3D12_RESOURCE_STATE_COPY_DEST, NULL, &IID_ID3D12Resource, (void**)&rb)))
        return fail("readback buffer", hr);
    uint8_t src[PITCH * H];
    for (unsigned y = 0; y < H; y++)
        for (unsigned x = 0; x < W; x++) {
            uint8_t* p = src + y * PITCH + x * 4;
            p[0] = (uint8_t)x; p[1] = (uint8_t)(255 - x); p[2] = (uint8_t)x; p[3] = (uint8_t)(255 - x);
        }
    { void* m = NULL; D3D12_RANGE nr = {0, 0};
      up->lpVtbl->Map(up, 0, &nr, &m); memcpy(m, src, sizeof src); up->lpVtbl->Unmap(up, 0, NULL); }

    D3D12_DESCRIPTOR_HEAP_DESC rhd = {0};
    rhd.Type = D3D12_DESCRIPTOR_HEAP_TYPE_RTV; rhd.NumDescriptors = 1;
    ID3D12DescriptorHeap* rh = NULL;
    if (FAILED(hr = dev->lpVtbl->CreateDescriptorHeap(dev, &rhd, &IID_ID3D12DescriptorHeap, (void**)&rh)))
        return fail("RTV heap", hr);
    D3D12_CPU_DESCRIPTOR_HANDLE rtv;
    rh->lpVtbl->GetCPUDescriptorHandleForHeapStart(rh, &rtv);
    dev->lpVtbl->CreateRenderTargetView(dev, rt, NULL, rtv);

    D3D12_TEXTURE_COPY_LOCATION tl = {0}, bl = {0};
    tl.pResource = rt; tl.Type = D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX; tl.SubresourceIndex = 0;
    bl.Type = D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT;
    bl.PlacedFootprint.Footprint.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
    bl.PlacedFootprint.Footprint.Width = W; bl.PlacedFootprint.Footprint.Height = H;
    bl.PlacedFootprint.Footprint.Depth = 1; bl.PlacedFootprint.Footprint.RowPitch = PITCH;
    bl.pResource = up;
    cl->lpVtbl->CopyTextureRegion(cl, &tl, 0, 0, 0, &bl, NULL);
    D3D12_RESOURCE_BARRIER b = {0};
    b.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION; b.Transition.pResource = rt;
    b.Transition.Subresource = D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES;
    b.Transition.StateBefore = D3D12_RESOURCE_STATE_COPY_DEST;
    b.Transition.StateAfter = D3D12_RESOURCE_STATE_RENDER_TARGET;
    cl->lpVtbl->ResourceBarrier(cl, 1, &b);

    /* The pass under test: RENDER_TARGET in, RENDER_TARGET out. */
    rsx_videoout_gamma_d3d12(dev, cl, rt, rtv, W, H);

    b.Transition.StateBefore = D3D12_RESOURCE_STATE_RENDER_TARGET;
    b.Transition.StateAfter = D3D12_RESOURCE_STATE_COPY_SOURCE;
    cl->lpVtbl->ResourceBarrier(cl, 1, &b);
    bl.pResource = rb;
    cl->lpVtbl->CopyTextureRegion(cl, &bl, 0, 0, 0, &tl, NULL);
    cl->lpVtbl->Close(cl);
    q->lpVtbl->ExecuteCommandLists(q, 1, (ID3D12CommandList**)&cl);
    q->lpVtbl->Signal(q, fence, 1);
    { HANDLE ev = CreateEventA(NULL, FALSE, FALSE, NULL);
      fence->lpVtbl->SetEventOnCompletion(fence, 1, ev); WaitForSingleObject(ev, 10000); CloseHandle(ev); }
    if (FAILED(hr = dev->lpVtbl->GetDeviceRemovedReason(dev))) return fail("device removed", hr);

    uint8_t* out = NULL; D3D12_RANGE rr = {0, (SIZE_T)PITCH * H};
    rb->lpVtbl->Map(rb, 0, &rr, (void**)&out);
    float g = 0.0f;
    const float e = rsx_videoout_gamma_exponent_now(&g);
    unsigned exact = 0, off1 = 0, bad = 0, alpha_bad = 0, rows_bad = 0;
    for (unsigned x = 0; x < W; x++) {
        const uint8_t* p = out + x * 4;
        const uint8_t want[3] = { rsx_vog_apply8((uint8_t)x, e), rsx_vog_apply8((uint8_t)(255 - x), e),
                                  rsx_vog_apply8((uint8_t)x, e) };
        for (int c = 0; c < 3; c++) {
            int d = abs((int)p[c] - (int)want[c]);
            if (d == 0) exact++; else if (d == 1) off1++; else {
                if (bad++ < 8) printf("  x=%u ch%d: got %u want %u\n", x, c, p[c], want[c]);
            }
        }
        if (p[3] != (uint8_t)(255 - x)) alpha_bad++;
        for (unsigned y = 1; y < H; y++) if (memcmp(p, out + y * PITCH + x * 4, 4)) rows_bad++;
    }
    rb->lpVtbl->Unmap(rb, 0, NULL);
    printf("gamma %g exponent %g: %u exact, %u off by one, %u worse; alpha changed %u; rows differ %u\n",
           (double)g, (double)e, exact, off1, bad, alpha_bad, rows_bad);
    int ok = bad == 0 && alpha_bad == 0 && rows_bad == 0 && off1 <= W * 3 / 32;
    printf("test_videoout_gamma_d3d12: %s\n", ok ? "PASS" : "FAIL");
    return ok ? 0 : 1;
}
