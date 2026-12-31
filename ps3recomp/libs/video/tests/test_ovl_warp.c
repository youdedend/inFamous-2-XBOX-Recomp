/*
 * ps3recomp - the options overlay's renderer (libs/video/ovl_gpu.h) on the
 * D3D12 WARP adapter: no GPU and no game data needed.
 *
 * Checks:
 *   - text is copied 1:1 from the GDI atlas: white text on a transparent
 *     target gives, at every pixel of every glyph quad, exactly the atlas
 *     coverage (premultiplied: R = G = B = A = coverage, within one level) --
 *     no filtering, so it is as crisp as GDI's own text at any size;
 *   - the same string at the same integer position gives the same pixels on
 *     targets of different sizes;
 *   - small faces (UI scale 0.8) are the supersampled ones: fractional
 *     advances, the ink spanning its advance (no hinting gap after an 'm'),
 *     every glyph still at an integer pixel and copied 1:1;
 *   - a filled rounded rectangle's inside is the premultiplied colour, its
 *     corner pixel is partial (anti-aliased), outside it is untouched;
 *   - the whole menu renders (every tab) at 1280x720, 1707x720 (64:27),
 *     2560x1080 and 3840x2160, over a procedural backdrop; with an output
 *     folder argument each is written as a BMP for inspection.
 *
 * Windows. From external/ps3recomp:
 *   clang-cl /nologo /W3 -D_CRT_SECURE_NO_WARNINGS -I include -I libs/system -I libs/video -I libs/input
 *     libs/video/tests/test_ovl_warp.c libs/video/ovl_menu.c libs/system/options.c
 *     d3d12.lib dxgi.lib d3dcompiler.lib dxguid.lib gdi32.lib user32.lib /Fe:T/tow.exe
 *   T/tow.exe [<folder for the BMPs>]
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
#include "ovl_gpu.h"
#include "ovl_menu.h"

void cellPad_host_intercept(int on, int report_flag) { (void)on; (void)report_flag; }
int  cellPad_host_intercepted(void) { return 0; }

static int g_fail, g_checks;
#define CHECK(c) do { g_checks++; if (!(c)) { printf("FAIL %s:%d  %s\n", __FILE__, __LINE__, #c); g_fail++; } } while (0)

typedef struct {
    ID3D12Device* dev;
    ID3D12CommandQueue* q;
    ID3D12CommandAllocator* al;
    ID3D12GraphicsCommandList* cl;
    ID3D12Fence* fe;
    HANDLE ev;
    UINT64 fv;
} ctx_t;
static ctx_t C;

static int init(void)
{
    IDXGIFactory4* fac = NULL; IDXGIAdapter* warp = NULL;
    if (FAILED(CreateDXGIFactory1(&IID_IDXGIFactory4, (void**)&fac))) return 0;
    if (FAILED(fac->lpVtbl->EnumWarpAdapter(fac, &IID_IDXGIAdapter, (void**)&warp))) return 0;
    if (FAILED(D3D12CreateDevice((IUnknown*)warp, D3D_FEATURE_LEVEL_11_0, &IID_ID3D12Device, (void**)&C.dev))) return 0;
    D3D12_COMMAND_QUEUE_DESC qd = {0};
    qd.Type = D3D12_COMMAND_LIST_TYPE_DIRECT;
    C.dev->lpVtbl->CreateCommandQueue(C.dev, &qd, &IID_ID3D12CommandQueue, (void**)&C.q);
    C.dev->lpVtbl->CreateCommandAllocator(C.dev, D3D12_COMMAND_LIST_TYPE_DIRECT, &IID_ID3D12CommandAllocator, (void**)&C.al);
    C.dev->lpVtbl->CreateCommandList(C.dev, 0, D3D12_COMMAND_LIST_TYPE_DIRECT, C.al, NULL, &IID_ID3D12GraphicsCommandList, (void**)&C.cl);
    C.cl->lpVtbl->Close(C.cl);
    C.dev->lpVtbl->CreateFence(C.dev, 0, D3D12_FENCE_FLAG_NONE, &IID_ID3D12Fence, (void**)&C.fe);
    C.ev = CreateEventA(NULL, FALSE, FALSE, NULL);
    return C.q && C.cl && C.fe;
}

static void run_and_wait(void)
{
    C.cl->lpVtbl->Close(C.cl);
    C.q->lpVtbl->ExecuteCommandLists(C.q, 1, (ID3D12CommandList**)&C.cl);
    C.q->lpVtbl->Signal(C.q, C.fe, ++C.fv);
    if (C.fe->lpVtbl->GetCompletedValue(C.fe) < C.fv) { C.fe->lpVtbl->SetEventOnCompletion(C.fe, C.fv, C.ev); WaitForSingleObject(C.ev, 60000); }
}

/* Render list L (after an optional backdrop list) into a W x H RGBA8 target cleared to clr; returns the pixels (malloc). */
static unsigned char* render(ovl_gpu* G, const ovl_list* bg, const ovl_list* L, int W, int H, const float clr[4])
{
    D3D12_HEAP_PROPERTIES hpd = { D3D12_HEAP_TYPE_DEFAULT }, hpr = { D3D12_HEAP_TYPE_READBACK };
    D3D12_RESOURCE_DESC td; memset(&td, 0, sizeof td);
    td.Dimension = D3D12_RESOURCE_DIMENSION_TEXTURE2D; td.Width = (UINT64)W; td.Height = (UINT)H; td.DepthOrArraySize = 1;
    td.MipLevels = 1; td.Format = DXGI_FORMAT_R8G8B8A8_UNORM; td.SampleDesc.Count = 1; td.Flags = D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET;
    ID3D12Resource* rt = NULL; ID3D12Resource* rb = NULL; ID3D12DescriptorHeap* rh = NULL;
    D3D12_CLEAR_VALUE cv; memset(&cv, 0, sizeof cv); cv.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
    memcpy(cv.Color, clr, sizeof cv.Color);
    if (FAILED(C.dev->lpVtbl->CreateCommittedResource(C.dev, &hpd, D3D12_HEAP_FLAG_NONE, &td, D3D12_RESOURCE_STATE_RENDER_TARGET,
                                                      &cv, &IID_ID3D12Resource, (void**)&rt))) return NULL;
    D3D12_DESCRIPTOR_HEAP_DESC rhd = { D3D12_DESCRIPTOR_HEAP_TYPE_RTV, 1 };
    C.dev->lpVtbl->CreateDescriptorHeap(C.dev, &rhd, &IID_ID3D12DescriptorHeap, (void**)&rh);
    D3D12_CPU_DESCRIPTOR_HANDLE rtv; rh->lpVtbl->GetCPUDescriptorHandleForHeapStart(rh, &rtv);
    C.dev->lpVtbl->CreateRenderTargetView(C.dev, rt, NULL, rtv);
    const UINT pitch = (UINT)((W * 4 + 255) & ~255);
    D3D12_RESOURCE_DESC bd; memset(&bd, 0, sizeof bd);
    bd.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER; bd.Width = (UINT64)pitch * H; bd.Height = 1; bd.DepthOrArraySize = 1;
    bd.MipLevels = 1; bd.SampleDesc.Count = 1; bd.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
    C.dev->lpVtbl->CreateCommittedResource(C.dev, &hpr, D3D12_HEAP_FLAG_NONE, &bd, D3D12_RESOURCE_STATE_COPY_DEST, NULL,
                                           &IID_ID3D12Resource, (void**)&rb);
    /* the backdrop and the list share the renderer's vertex buffer: two submissions */
    C.al->lpVtbl->Reset(C.al);
    C.cl->lpVtbl->Reset(C.cl, C.al, NULL);
    C.cl->lpVtbl->ClearRenderTargetView(C.cl, rtv, clr, 0, NULL);
    if (bg) { ovl_gpu_record(G, C.cl, bg, rtv, 0, 0, (float)W, (float)H); run_and_wait(); C.al->lpVtbl->Reset(C.al); C.cl->lpVtbl->Reset(C.cl, C.al, NULL); }
    ovl_gpu_record(G, C.cl, L, rtv, 0, 0, (float)W, (float)H);
    D3D12_RESOURCE_BARRIER br; memset(&br, 0, sizeof br);
    br.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION; br.Transition.pResource = rt;
    br.Transition.Subresource = D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES;
    br.Transition.StateBefore = D3D12_RESOURCE_STATE_RENDER_TARGET; br.Transition.StateAfter = D3D12_RESOURCE_STATE_COPY_SOURCE;
    C.cl->lpVtbl->ResourceBarrier(C.cl, 1, &br);
    D3D12_TEXTURE_COPY_LOCATION dst, src; memset(&dst, 0, sizeof dst); memset(&src, 0, sizeof src);
    dst.pResource = rb; dst.Type = D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT;
    dst.PlacedFootprint.Footprint.Format = DXGI_FORMAT_R8G8B8A8_UNORM; dst.PlacedFootprint.Footprint.Width = (UINT)W;
    dst.PlacedFootprint.Footprint.Height = (UINT)H; dst.PlacedFootprint.Footprint.Depth = 1; dst.PlacedFootprint.Footprint.RowPitch = pitch;
    src.pResource = rt; src.Type = D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX;
    C.cl->lpVtbl->CopyTextureRegion(C.cl, &dst, 0, 0, 0, &src, NULL);
    run_and_wait();
    unsigned char* out = (unsigned char*)malloc((size_t)W * H * 4);
    unsigned char* m = NULL;
    rb->lpVtbl->Map(rb, 0, NULL, (void**)&m);
    for (int y = 0; y < H; y++) memcpy(out + (size_t)y * W * 4, m + (size_t)y * pitch, (size_t)W * 4);
    rb->lpVtbl->Unmap(rb, 0, NULL);
    rb->lpVtbl->Release(rb); rt->lpVtbl->Release(rt); rh->lpVtbl->Release(rh);
    return out;
}

static void write_bmp(const char* path, const unsigned char* px, int W, int H)
{
    FILE* f = fopen(path, "wb");
    if (!f) return;
    const unsigned rowb = (unsigned)((W * 3 + 3) & ~3);
    unsigned char hdr[54] = { 'B', 'M' };
    *(unsigned*)(hdr + 2) = 54 + rowb * H; *(unsigned*)(hdr + 10) = 54; *(unsigned*)(hdr + 14) = 40;
    *(int*)(hdr + 18) = W; *(int*)(hdr + 22) = H; *(unsigned short*)(hdr + 26) = 1; *(unsigned short*)(hdr + 28) = 24;
    *(unsigned*)(hdr + 34) = rowb * H;
    fwrite(hdr, 1, 54, f);
    unsigned char* line = (unsigned char*)calloc(rowb, 1);
    for (int y = H - 1; y >= 0; y--) {
        const unsigned char* s = px + (size_t)y * W * 4;
        for (int x = 0; x < W; x++) { line[x * 3] = s[x * 4 + 2]; line[x * 3 + 1] = s[x * 4 + 1]; line[x * 3 + 2] = s[x * 4]; }
        fwrite(line, 1, rowb, f);
    }
    free(line);
    fclose(f);
}

/* a procedural stand-in for a game frame: dusk sky, skyline, a lamp */
static void backdrop(ovl_list* L, int W, int H)
{
    ovl_rect_v(L, 0, 0, (float)W, H * 0.62f, ovl_col(0x2B3A67, 1), ovl_col(0xE38A4B, 1), 0);
    ovl_rect_v(L, 0, H * 0.62f, (float)W, (float)H, ovl_col(0x1E2230, 1), ovl_col(0x0B0D12, 1), 0);
    unsigned seed = 12345;
    for (int i = 0; i < 60; i++) {
        seed = seed * 1103515245u + 12345u; float x = (float)(seed % (unsigned)W);
        seed = seed * 1103515245u + 12345u; float h = H * 0.12f + (float)(seed % (unsigned)(H * 0.3f));
        float w = (float)(W / 40 + (int)(seed % (unsigned)(W / 25)));
        ovl_rect(L, x, H * 0.62f - h, x + w, H * 0.70f, ovl_col(0x151824, 1), 0);
    }
    ovl_circle(L, W * 0.81f, H * 0.25f, H * 0.03f, ovl_col(0xFFFFFF, 1), 0);
}

int main(int argc, char** argv)
{
    const char* outdir = argc > 1 ? argv[1] : NULL;
    _putenv("OPTIONS_CONFIG=none"); _putenv("DISPLAY_CONFIG=none"); _putenv("PAD_CONFIG=none");
    _putenv("PRESENT_SYNC=1");                        /* an ENV-locked row to show */
    if (!init()) { printf("FAIL: no WARP device\n"); return 1; }
    ovl_gpu G;
    if (!ovl_gpu_init(&G, C.dev, DXGI_FORMAT_R8G8B8A8_UNORM)) { printf("FAIL: renderer init\n"); return 1; }

    /* ---- 1:1 text */
    ovl_font F;
    int faces[OVL_NFACE][2];
    ovl_menu_faces(1.0f, faces);
    CHECK(ovl_font_build(&F, "Segoe UI", (const int (*)[2])faces, OVL_NFACE, 1.0f));
    CHECK(ovl_gpu_set_atlas(&G, &F, C.q));
    const float clr0[4] = { 0, 0, 0, 0 };
    {
        static const int sizes[2][2] = { { 320, 64 }, { 777, 300 } };
        unsigned char* first = NULL;
        for (int k = 0; k < 2; k++) {
            ovl_list L = {0};
            ovl_begin(&L, sizes[k][0], sizes[k][1], &F);
            ovl_text(&L, OVL_F_BODY, 7.3f, 40.6f, "Hg|Wy 0.75 fps", ovl_col(0xFFFFFF, 1));
            unsigned char* px = render(&G, NULL, &L, sizes[k][0], sizes[k][1], clr0);
            CHECK(px != NULL);
            if (!px) break;
            int bad = 0, covered = 0;
            for (unsigned v = 0; v < L.nv; v += 6) {
                const ovl_vtx* q = &L.v[v];       /* vertex 0: top-left */
                const ovl_vtx* q4 = &L.v[v + 4];  /* x1 */
                const ovl_vtx* q2 = &L.v[v + 2];  /* y1 */
                const int x0 = (int)q->x, y0 = (int)q->y, w = (int)(q4->x - q->x), h = (int)(q2->y - q->y);
                CHECK(q->x == floorf(q->x) && q->y == floorf(q->y));      /* integer pixel positions */
                for (int y = 0; y < h; y++)
                    for (int x = 0; x < w; x++) {
                        const int cov = F.pix[(size_t)((int)q->v + y) * F.w + (int)q->u + x];
                        const unsigned char* p = px + ((size_t)(y0 + y) * sizes[k][0] + (x0 + x)) * 4;
                        if (abs(p[0] - cov) > 1 || abs(p[3] - cov) > 1) bad++;
                        covered += cov > 0;
                    }
            }
            CHECK(bad == 0);
            CHECK(covered > 100);
            if (k == 0) {
                first = (unsigned char*)malloc(320 * 64 * 4);
                memcpy(first, px, 320 * 64 * 4);
            } else {
                int diff = 0;
                for (int y = 0; y < 64; y++)
                    for (int x = 0; x < 320; x++)
                        diff += memcmp(first + ((size_t)y * 320 + x) * 4, px + ((size_t)y * 777 + x) * 4, 4) != 0;
                CHECK(diff == 0);
            }
            free(px);
            ovl_list_free(&L);
        }
        free(first);
    }
    /* ---- small faces (UI scale 0.8: a 1707x720 window): rasterised 4x and box-filtered, fractional
     * advances, each glyph still at an integer pixel and drawn 1:1 from the atlas */
    {
        ovl_font Fm;
        int fm[OVL_NFACE][2];
        ovl_menu_faces(0.8f, fm);
        CHECK(ovl_font_build(&Fm, "Segoe UI", (const int (*)[2])fm, OVL_NFACE, 0.8f));
        CHECK(Fm.face[OVL_F_BODY].ss == 4 && Fm.face[OVL_F_TINY].ss == 4 && Fm.face[OVL_F_TITLE].ss == 1);
        const ovl_glyph* gm = &Fm.face[OVL_F_BODY].g[ovl_font_index('m')];
        CHECK(gm->present && gm->adv > 11.0f && gm->adv < 15.5f);
        /* the ink spans its advance as designed: GDI's 15 px hinting leaves 2 px after Segoe UI's 'm' */
        if (!strcmp(Fm.family, "Segoe UI")) CHECK(gm->adv - (float)(gm->ox + gm->w) < 1.5f);
        CHECK(fabsf(ovl_font_measure(&Fm, OVL_F_BODY, "mmmm") - 4.0f * gm->adv) < 0.01f);
        CHECK(ovl_gpu_set_atlas(&G, &Fm, C.q));
        ovl_list L = {0};
        ovl_begin(&L, 320, 64, &Fm);
        const float adv = ovl_text(&L, OVL_F_BODY, 5.4f, 40.2f, "many games 0.75 fps", ovl_col(0xFFFFFF, 1));
        CHECK(adv == ceilf(ovl_font_measure(&Fm, OVL_F_BODY, "many games 0.75 fps") - 0.01f));
        unsigned char* px = render(&G, NULL, &L, 320, 64, clr0);
        CHECK(px != NULL);
        int bad = 0, covered = 0;
        for (unsigned v = 0; px && v < L.nv; v += 6) {
            const ovl_vtx* q = &L.v[v];
            const int x0 = (int)q->x, y0 = (int)q->y, w = (int)(L.v[v + 4].x - q->x), h = (int)(L.v[v + 2].y - q->y);
            CHECK(q->x == floorf(q->x) && q->y == floorf(q->y));
            for (int y = 0; y < h; y++)
                for (int x = 0; x < w; x++) {
                    const int cov = Fm.pix[(size_t)((int)q->v + y) * Fm.w + (int)q->u + x];
                    const unsigned char* p = px + ((size_t)(y0 + y) * 320 + (x0 + x)) * 4;
                    if (abs(p[0] - cov) > 1 || abs(p[3] - cov) > 1) bad++;
                    covered += cov > 0;
                }
        }
        CHECK(bad == 0 && covered > 100);
        free(px);
        ovl_list_free(&L);
        ovl_font_free(&Fm);
        CHECK(ovl_gpu_set_atlas(&G, &F, C.q));
    }
    /* ---- rounded rectangle: inside, corner, outside */
    {
        ovl_list L = {0};
        ovl_begin(&L, 200, 120, &F);
        ovl_rect(&L, 50, 30, 150, 90, ovl_col(0x336699, 0.5f), 12);
        unsigned char* px = render(&G, NULL, &L, 200, 120, clr0);
        const unsigned char* in = px + ((size_t)60 * 200 + 100) * 4;
        CHECK(abs(in[0] - 26) <= 1 && abs(in[1] - 51) <= 1 && abs(in[2] - 77) <= 1 && abs(in[3] - 128) <= 1);
        const unsigned char* corner = px + ((size_t)31 * 200 + 51) * 4;
        CHECK(corner[3] < 100);
        const unsigned char* edge = px + ((size_t)60 * 200 + 50) * 4;    /* integer edges stay crisp */
        const unsigned char* beside = px + ((size_t)60 * 200 + 49) * 4;
        CHECK(abs(edge[3] - 128) <= 1 && beside[3] == 0);
        const unsigned char* arc = px + ((size_t)33 * 200 + 53) * 4;     /* on the corner's arc: partial */
        CHECK(arc[3] > 0 && arc[3] < 127);
        const unsigned char* out = px + ((size_t)10 * 200 + 10) * 4;
        CHECK(out[0] == 0 && out[3] == 0);
        free(px);
        ovl_list_free(&L);
    }
    ovl_font_free(&F);

    /* ---- the whole menu, every tab, at several window sizes */
    {
        static const int sz[][3] = { { 1280, 720, 96 }, { 1707, 720, 96 }, { 2560, 1080, 96 }, { 3840, 2160, 96 } };
        ovl_menu m;
        ovl_menu_init(&m);
        m.env.refresh_hz = 75; m.env.work_w = 2560; m.env.work_h = 1040; m.env.nmon = 1;
        m.env.mon[0].w = 2560; m.env.mon[0].h = 1080; m.env.mon[0].primary = 1; m.env.paused = 1;
        snprintf(m.env.title, sizeof m.env.title, "inFamous 2 (ps3recomp)");
        snprintf(m.env.host, sizeof m.env.host, "WARP test");
        ovl_menu_opened(&m);
        const float clr[4] = { 0, 0, 0, 1 };
        for (unsigned k = 0; k < sizeof sz / sizeof sz[0]; k++) {
            const float s = ovl_menu_scale(sz[k][0], sz[k][1], (unsigned)sz[k][2], 1.0f);
            ovl_font Fs;
            ovl_menu_faces(s, faces);
            CHECK(ovl_font_build(&Fs, "Segoe UI", (const int (*)[2])faces, OVL_NFACE, s));
            CHECK(ovl_gpu_set_atlas(&G, &Fs, C.q));
            for (int t = 0; t < m.ntab; t++) {
                m.tab = t;
                ovl_menu_opened(&m);
                ovl_list bg = {0}, L = {0};
                ovl_begin(&bg, sz[k][0], sz[k][1], &Fs);
                backdrop(&bg, sz[k][0], sz[k][1]);
                ovl_begin(&L, sz[k][0], sz[k][1], &Fs);
                ovl_menu_draw(&m, &L, s);
                const float r4[4] = { 0, 0, (float)sz[k][0], (float)sz[k][1] };
                ovl_draw_osd(&L, s, 0, r4, "75 FPS", "13.3 ms avg \xC2\xB7 15.1 ms max");
                unsigned char* px = render(&G, &bg, &L, sz[k][0], sz[k][1], clr);
                CHECK(px != NULL && G.atlas != NULL);
                if (px && outdir && (t == 0 || t == 1 || t == 2 || (k == 1))) {
                    char path[600];
                    snprintf(path, sizeof path, "%s\\warp_%dx%d_%s.bmp", outdir, sz[k][0], sz[k][1], m.tabs[t]);
                    write_bmp(path, px, sz[k][0], sz[k][1]);
                }
                /* the panel is drawn: its centre is not the backdrop any more */
                if (px) {
                    const unsigned char* c = px + ((size_t)(sz[k][1] / 2) * sz[k][0] + sz[k][0] / 2) * 4;
                    CHECK(c[0] < 60 && c[1] < 60 && c[2] < 70);
                }
                free(px);
                ovl_list_free(&bg); ovl_list_free(&L);
            }
            ovl_font_free(&Fs);
        }
    }
    ovl_gpu_release(&G);
    printf("%s: %d checks, %d failures\n", g_fail ? "FAILED" : "PASSED", g_checks, g_fail);
    return g_fail ? 1 : 0;
}
