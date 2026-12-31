/*
 * ps3recomp - the in-game options overlay: host, thread, input routing.
 * Public API: include/ps3emu/overlay.h; the backend's side: libs/video/ovl.h;
 * the menu itself: libs/video/ovl_menu.c; drawing: ovl_draw.h / ovl_gpu.h /
 * ovl_font_gdi.h; the composition attachment: ovl_dcomp.cpp.
 *
 * Threads.
 *   - The window thread (= frame clock = RSX walker) owns the open / closed
 *     state: F1, the PS-button hook's posted message and ovl_open_options all
 *     end in ovl_set_open on it, which releases or re-captures the mouse
 *     (cellPad), starts / ends the system intercept (the PS3 XMB pause,
 *     options_set_intercepted) and wakes the overlay thread. Its window
 *     procedure only forwards keys and mouse messages into a queue while the
 *     menu is open.
 *   - The overlay thread (started the first time anything is shown) owns
 *     everything else: the menu state, the controller polling for
 *     navigation, the glyph atlas (built by a short-lived worker), its own
 *     D3D12 queue, the composition swap chain and the DirectComposition
 *     objects (created when something is to be shown, released when nothing
 *     is). It never waits for the window thread, so the window thread may
 *     wait for it (screen-grab hiding).
 *   - Guest threads only call the PS-button hook, which posts a message.
 *
 * Input while open: keys and mouse go to the menu, not to cellPad (no game
 * key is latched, a click does not capture the mouse); F11 and the Alt
 * combinations (Alt+Enter, Alt+F4) still reach the window. The game itself
 * sees neutral pads (cellPad intercept), its motors are off, keys held when
 * the menu closes stay ignored until released (cellPad), and so do pad
 * buttons held then.
 */
#ifdef _WIN32

#include "ovl.h"
#include "ovl_gpu.h"
#include "ovl_menu.h"
#include "pad_host.h"
#include "cellPad.h"
#include "ps3emu/options.h"
#include "ps3emu/overlay.h"

#include <dxgi1_4.h>
#include <shellapi.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#pragma comment(lib, "shell32.lib")   /* ShellExecuteW: "Open the settings folder" */
#pragma comment(lib, "ole32.lib")

#define WM_APP_OVL       (WM_APP + 0x2D20)
enum { OVL_CMD_OPEN = 1, OVL_CMD_CLOSE, OVL_CMD_TOGGLE, OVL_CMD_PAD };

/* ovl_dcomp.cpp */
extern int   ovl_dcomp_available(void);
extern void* ovl_dcomp_attach(void* top, void* swapchain, long* hr_out);
extern void  ovl_dcomp_release(void* d);
extern void  ovl_dcomp_wait_composed(void* d);

/* rsx_d3d12_backend.c */
extern char g_rsx_title_base[128];

/* ---------------------------------------------------------------- state */

typedef enum { EV_KEY = 1, EV_MOVE, EV_BUTTON, EV_WHEEL, EV_LEAVE } ev_type;
typedef struct { int type, a, b, c, d; } ovl_ev;

static int            s_installed;
static HWND           s_top;
static DWORD          s_wnd_tid;
static ID3D12Device*  s_dev;
static UINT           s_capture_msg;
static int            s_log;

static volatile LONG  s_open;              /* written by the window thread */
static int            s_was_captured;      /* window thread */
static int            s_mouse_tracked;     /* window thread: TrackMouseEvent armed */

static volatile LONG  s_thread_state;      /* 0 none, 1 starting, 2 running, -1 failed */
static HANDLE         s_thread, s_wake;
static CRITICAL_SECTION s_qlock;
static ovl_ev         s_q[512];
static int            s_qh, s_qt;

static volatile LONG  s_capture_hold, s_hidden_seq;
static HANDLE         s_hidden_evt;

static SRWLOCK        s_notice_lock = SRWLOCK_INIT;
static char           s_notice[200];
static volatile LONG  s_notice_seq;
static unsigned       s_notice_ms;

static volatile LONG64 s_pres_t[256];
static volatile LONG  s_pres_n;

static volatile LONG  s_host;              /* 0 not chosen, 1 composition, 2 backbuffer */

/* the fallback host's published draw list (the window thread records it) */
static SRWLOCK        s_bb_lock = SRWLOCK_INIT;
static ovl_list       s_bb_list;
static volatile LONG  s_bb_visible;
static ovl_gpu        s_gpu_bb;
static int            s_gpu_bb_ok;

static opt_id s_row_fps = -1, s_row_fps_pos = -1, s_row_scale = -1, s_row_combo = -1, s_row_pause = -1;

static void ovl_logf(const char* fmt, ...)
{
    char b[512];
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(b, sizeof b, fmt, ap);
    va_end(ap);
    printf("[ovl] %s\n", b);
    fflush(stdout);
}

static double now_s(void)
{
    static LARGE_INTEGER f;
    LARGE_INTEGER c;
    if (!f.QuadPart) QueryPerformanceFrequency(&f);
    QueryPerformanceCounter(&c);
    return (double)c.QuadPart / (double)f.QuadPart;
}

static int in_front(void)
{
    HWND f = GetForegroundWindow();
    if (!f) return 0;
    if (f == s_top) return 1;
    DWORD pid = 0;
    GetWindowThreadProcessId(f, &pid);
    return pid == GetCurrentProcessId();
}

static void push_ev(int type, int a, int b, int c, int d)
{
    EnterCriticalSection(&s_qlock);
    int nt = (s_qt + 1) % (int)(sizeof s_q / sizeof s_q[0]);
    if (nt != s_qh) {
        ovl_ev* e = &s_q[s_qt];
        e->type = type; e->a = a; e->b = b; e->c = c; e->d = d;
        s_qt = nt;
    }
    LeaveCriticalSection(&s_qlock);
    if (s_wake) SetEvent(s_wake);
}

static int pop_ev(ovl_ev* e)
{
    int got = 0;
    EnterCriticalSection(&s_qlock);
    if (s_qh != s_qt) { *e = s_q[s_qh]; s_qh = (s_qh + 1) % (int)(sizeof s_q / sizeof s_q[0]); got = 1; }
    LeaveCriticalSection(&s_qlock);
    return got;
}

/* ---------------------------------------------------------------- settings rows */

#define OVL_NOPRESET { NULL, NULL, NULL, NULL, NULL }
static const opt_def s_rows[] = {
    /* home display.ini: its show_fps key (the window menu's View > Show FPS, rsx_winmenu.h) is this row */
    { "fps_counter", "show_fps", "display", "overlay", "Frame", "Counter", "FPS counter",
      "A small box in the picture's corner with the frames presented per second; Detailed adds the average and "
      "the longest frame time of the last second. Drawn over the picture by the overlay, never into the game's "
      "frames. While it shows, the desktop composes the window, which can rule out tearing and variable refresh.",
      OPT_ENUM, OPT_LIVE, "off|on|detailed", "Off|On|Detailed", 0, 0, 0, "off", "FPS_COUNTER", "DISPLAY_CFG",
      OVL_NOPRESET, OPT_F_ENHANCEMENT, "overlay", NULL },
    { "fps_counter_corner", NULL, "options", "overlay", "Frame", "Counter", "Counter position",
      "Which corner of the picture the FPS counter sits in.",
      OPT_ENUM, OPT_LIVE, "top-left|top-right|bottom-left|bottom-right", "Top left|Top right|Bottom left|Bottom right",
      0, 0, 0, "top-left", NULL, NULL, OVL_NOPRESET, 0, "overlay", NULL },
    { "menu_pad_combo", NULL, "options", "overlay", "System", "Menu", "Controller shortcut",
      "The PS / Guide / Home button opens this menu. Steam or the Xbox Game Bar may take that button, so holding "
      "both sticks pressed (L3 + R3) for half a second opens it too; while both are held they do not reach the game.",
      OPT_ENUM, OPT_LIVE, "l3+r3|none", "Hold L3 + R3|None", 0, 0, 0, "l3+r3", NULL, NULL, OVL_NOPRESET, 0,
      "overlay", NULL },
    { "ui_scale", "menu_scale", "options", "overlay", "System", "Menu", "Menu size",
      "Auto follows the window's height and the monitor's scaling; a percentage scales that.",
      OPT_INT, OPT_LIVE, "auto", NULL, 50, 300, 5, "auto", NULL, NULL, OVL_NOPRESET, 0, "overlay", NULL },
};

static int osd_mode(void)   { return s_row_fps >= 0 ? opt_i(s_row_fps) : 0; }      /* 0 off 1 on 2 detailed */
static float user_scale(void)
{
    const double v = s_row_scale >= 0 ? opt_f(s_row_scale) : -1;
    return v > 0 ? (float)(v / 100.0) : 1.0f;
}
static int pause_reported(void)
{
    const char* e = getenv("PAD_INTERCEPT_FLAG");
    if (e && *e == '0') return 0;
    return s_row_pause < 0 || opt_i(s_row_pause) == 0;
}

static void apply_combo(void)
{
    const int k = s_row_combo >= 0 ? opt_i(s_row_combo) : 0;
    cellPad_host_set_menu_combo(k == 0 ? (CELL_PAD_CTRL_L3 | CELL_PAD_CTRL_R3) : 0, 500);
}

static int start_thread(void);

static void rows_changed(opt_id id, const char* old_v, const char* new_v, void* user)
{
    (void)old_v; (void)new_v; (void)user;
    if (id == s_row_combo) apply_combo();
    if (id == s_row_fps && osd_mode()) start_thread();
    if (s_wake) SetEvent(s_wake);
}

/* ---------------------------------------------------------------- the overlay thread */

typedef struct {
    ID3D12CommandQueue*        q;
    ID3D12CommandAllocator*    al;
    ID3D12GraphicsCommandList* cl;
    ID3D12Fence*               fence;
    HANDLE                     fev;
    UINT64                     fval;
    IDXGISwapChain3*           sc;
    HANDLE                     waitable;
    ID3D12DescriptorHeap*      rtv_heap;
    UINT                       rtv_inc;
    int                        sc_w, sc_h;
    void*                      dcomp;
    int                        presented;       /* a frame of the current content was presented */
    ovl_gpu                    gpu;
} host_a;

static host_a     A;
static ovl_menu   s_menu;
static ovl_font*  s_font;                       /* the atlas in use */
static ovl_font* volatile s_font_ready;
static volatile LONG s_font_busy;
static ovl_list   s_list;

static DWORD WINAPI atlas_worker(LPVOID p)
{
    const float s = (float)(uintptr_t)p / 1000.0f;
    ovl_font* F = (ovl_font*)calloc(1, sizeof *F);
    int faces[OVL_NFACE][2];
    ovl_menu_faces(s, faces);
    if (F && !ovl_font_build(F, "Segoe UI", (const int (*)[2])faces, OVL_NFACE, s)) { ovl_font_free(F); free(F); F = NULL; }
    if (F) {
        static int said;
        if (!said++ || s_log)
            ovl_logf("glyph atlas: %s, %dx%d, scale %.2f, built in %.1f ms (worker thread)", F->family, F->w, F->h, s, F->build_ms);
        if (strcmp(F->family, "Segoe UI")) ovl_logf("Segoe UI is not installed: GDI substituted %s", F->family);
    } else ovl_logf("glyph atlas: build failed (scale %.2f)", s);
    InterlockedExchangePointer((PVOID volatile*)&s_font_ready, F);
    InterlockedExchange(&s_font_busy, 0);
    SetEvent(s_wake);
    return 0;
}

static void want_atlas(float s)
{
    if (s_font && fabsf(s_font->scale - s) < 0.001f) return;
    if (s_font_ready || InterlockedCompareExchange(&s_font_busy, 1, 0) != 0) return;
    HANDLE t = CreateThread(NULL, 0, atlas_worker, (LPVOID)(uintptr_t)(s * 1000.0f + 0.5f), 0, NULL);
    if (t) CloseHandle(t);
    else InterlockedExchange(&s_font_busy, 0);
}

static void a_wait_idle(void)
{
    if (!A.fence) return;
    if (A.fence->lpVtbl->GetCompletedValue(A.fence) < A.fval) {
        A.fence->lpVtbl->SetEventOnCompletion(A.fence, A.fval, A.fev);
        WaitForSingleObject(A.fev, 2000);
    }
}

static int a_init_queue(void)
{
    ID3D12Device* dev = s_dev;
    D3D12_COMMAND_QUEUE_DESC qd;
    memset(&qd, 0, sizeof qd);
    qd.Type = D3D12_COMMAND_LIST_TYPE_DIRECT;
    if (FAILED(dev->lpVtbl->CreateCommandQueue(dev, &qd, &IID_ID3D12CommandQueue, (void**)&A.q)) ||
        FAILED(dev->lpVtbl->CreateCommandAllocator(dev, D3D12_COMMAND_LIST_TYPE_DIRECT, &IID_ID3D12CommandAllocator, (void**)&A.al)) ||
        FAILED(dev->lpVtbl->CreateCommandList(dev, 0, D3D12_COMMAND_LIST_TYPE_DIRECT, A.al, NULL,
                                              &IID_ID3D12GraphicsCommandList, (void**)&A.cl)) ||
        FAILED(dev->lpVtbl->CreateFence(dev, 0, D3D12_FENCE_FLAG_NONE, &IID_ID3D12Fence, (void**)&A.fence)) ||
        !(A.fev = CreateEventA(NULL, FALSE, FALSE, NULL)))
        return 0;
    A.cl->lpVtbl->Close(A.cl);
    D3D12_DESCRIPTOR_HEAP_DESC hd = { D3D12_DESCRIPTOR_HEAP_TYPE_RTV, 2, D3D12_DESCRIPTOR_HEAP_FLAG_NONE, 0 };
    if (FAILED(dev->lpVtbl->CreateDescriptorHeap(dev, &hd, &IID_ID3D12DescriptorHeap, (void**)&A.rtv_heap))) return 0;
    A.rtv_inc = dev->lpVtbl->GetDescriptorHandleIncrementSize(dev, D3D12_DESCRIPTOR_HEAP_TYPE_RTV);
    return 1;
}

static void a_make_rtvs(void)
{
    D3D12_CPU_DESCRIPTOR_HANDLE h;
    A.rtv_heap->lpVtbl->GetCPUDescriptorHandleForHeapStart(A.rtv_heap, &h);
    for (UINT i = 0; i < 2; i++) {
        ID3D12Resource* b = NULL;
        if (SUCCEEDED(A.sc->lpVtbl->GetBuffer(A.sc, i, &IID_ID3D12Resource, (void**)&b)) && b) {
            D3D12_CPU_DESCRIPTOR_HANDLE hi = h;
            hi.ptr += i * A.rtv_inc;
            s_dev->lpVtbl->CreateRenderTargetView(s_dev, b, NULL, hi);
            b->lpVtbl->Release(b);
        }
    }
}

/* The composition swap chain (FRAME_LATENCY_WAITABLE_OBJECT: every
 * ResizeBuffers has to repeat the flag). */
static int a_init_chain(int w, int h)
{
    IDXGIFactory2* fac = NULL;
    if (FAILED(CreateDXGIFactory1(&IID_IDXGIFactory2, (void**)&fac))) return 0;
    DXGI_SWAP_CHAIN_DESC1 d;
    memset(&d, 0, sizeof d);
    d.Width = (UINT)w; d.Height = (UINT)h;
    d.Format = DXGI_FORMAT_B8G8R8A8_UNORM;
    d.SampleDesc.Count = 1;
    d.BufferUsage = DXGI_USAGE_RENDER_TARGET_OUTPUT;
    d.BufferCount = 2;
    d.SwapEffect = DXGI_SWAP_EFFECT_FLIP_SEQUENTIAL;
    d.Scaling = DXGI_SCALING_STRETCH;
    d.AlphaMode = DXGI_ALPHA_MODE_PREMULTIPLIED;
    d.Flags = DXGI_SWAP_CHAIN_FLAG_FRAME_LATENCY_WAITABLE_OBJECT;
    IDXGISwapChain1* sc1 = NULL;
    HRESULT hr = fac->lpVtbl->CreateSwapChainForComposition(fac, (IUnknown*)A.q, &d, NULL, &sc1);
    fac->lpVtbl->Release(fac);
    if (FAILED(hr)) { ovl_logf("composition swap chain failed 0x%08lX", (unsigned long)hr); return 0; }
    hr = sc1->lpVtbl->QueryInterface(sc1, &IID_IDXGISwapChain3, (void**)&A.sc);
    sc1->lpVtbl->Release(sc1);
    if (FAILED(hr)) return 0;
    A.sc->lpVtbl->SetMaximumFrameLatency(A.sc, 1);
    A.waitable = A.sc->lpVtbl->GetFrameLatencyWaitableObject(A.sc);
    A.sc_w = w; A.sc_h = h;
    a_make_rtvs();
    return 1;
}

static int a_resize(int w, int h)
{
    if (w <= 0 || h <= 0) return 0;                  /* minimised: ResizeBuffers(0x0) is E_INVALIDARG */
    if (w == A.sc_w && h == A.sc_h) return 1;
    a_wait_idle();
    HRESULT hr = A.sc->lpVtbl->ResizeBuffers(A.sc, 2, (UINT)w, (UINT)h, DXGI_FORMAT_B8G8R8A8_UNORM,
                                             DXGI_SWAP_CHAIN_FLAG_FRAME_LATENCY_WAITABLE_OBJECT);
    if (FAILED(hr)) { ovl_logf("ResizeBuffers %dx%d failed 0x%08lX", w, h, (unsigned long)hr); return 0; }
    A.sc_w = w; A.sc_h = h;
    a_make_rtvs();
    A.presented = 0;
    if (s_log) ovl_logf("overlay surface %dx%d", w, h);
    return 1;
}

static void a_present(const ovl_list* L)
{
    if (A.waitable) WaitForSingleObject(A.waitable, 100);
    a_wait_idle();
    const UINT idx = A.sc->lpVtbl->GetCurrentBackBufferIndex(A.sc);
    ID3D12Resource* bb = NULL;
    if (FAILED(A.sc->lpVtbl->GetBuffer(A.sc, idx, &IID_ID3D12Resource, (void**)&bb)) || !bb) return;
    A.al->lpVtbl->Reset(A.al);
    A.cl->lpVtbl->Reset(A.cl, A.al, NULL);
    D3D12_RESOURCE_BARRIER br;
    memset(&br, 0, sizeof br);
    br.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
    br.Transition.pResource = bb;
    br.Transition.Subresource = D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES;
    br.Transition.StateBefore = D3D12_RESOURCE_STATE_PRESENT;
    br.Transition.StateAfter = D3D12_RESOURCE_STATE_RENDER_TARGET;
    A.cl->lpVtbl->ResourceBarrier(A.cl, 1, &br);
    D3D12_CPU_DESCRIPTOR_HANDLE rtv;
    A.rtv_heap->lpVtbl->GetCPUDescriptorHandleForHeapStart(A.rtv_heap, &rtv);
    rtv.ptr += idx * A.rtv_inc;
    const float clr[4] = { 0, 0, 0, 0 };
    A.cl->lpVtbl->ClearRenderTargetView(A.cl, rtv, clr, 0, NULL);
    ovl_gpu_record(&A.gpu, A.cl, L, rtv, 0, 0, (float)L->W, (float)L->H);
    br.Transition.StateBefore = D3D12_RESOURCE_STATE_RENDER_TARGET;
    br.Transition.StateAfter = D3D12_RESOURCE_STATE_PRESENT;
    A.cl->lpVtbl->ResourceBarrier(A.cl, 1, &br);
    A.cl->lpVtbl->Close(A.cl);
    A.q->lpVtbl->ExecuteCommandLists(A.q, 1, (ID3D12CommandList**)&A.cl);
    A.q->lpVtbl->Signal(A.q, A.fence, ++A.fval);
    bb->lpVtbl->Release(bb);
    HRESULT hr = A.sc->lpVtbl->Present(A.sc, 1, 0);
    if (FAILED(hr)) { static int said; if (said++ < 3) ovl_logf("overlay Present failed 0x%08lX", (unsigned long)hr); }
    A.presented = 1;
}

static void a_detach(void)
{
    if (!A.dcomp) return;
    ovl_dcomp_release(A.dcomp);
    A.dcomp = NULL;
    if (s_log) ovl_logf("composition detached (nothing above the game's picture)");
}

static int a_attach(void)
{
    if (A.dcomp) return 1;
    long hr = 0;
    A.dcomp = ovl_dcomp_attach(s_top, A.sc, &hr);
    if (!A.dcomp) { ovl_logf("DirectComposition attach failed 0x%08lX", (unsigned long)hr); return 0; }
    if (s_log) ovl_logf("composition attached");
    return 1;
}

/* The picture's rectangle in the client area (the view child, or all of it). */
static void picture_rect(RECT* r, int cw, int ch)
{
    SetRect(r, 0, 0, cw, ch);
    HWND v = FindWindowExA(s_top, NULL, "ps3recomp_d3d12_view", NULL);
    if (v) {
        RECT wr;
        if (GetWindowRect(v, &wr)) {
            POINT a = { wr.left, wr.top }, b = { wr.right, wr.bottom };
            ScreenToClient(s_top, &a);
            ScreenToClient(s_top, &b);
            if (b.x > a.x && b.y > a.y) SetRect(r, a.x, a.y, b.x, b.y);
        }
    }
}

static UINT window_dpi(void)
{
    typedef UINT (WINAPI *fn_t)(HWND);
    static fn_t f = (fn_t)(intptr_t)-1;
    if (f == (fn_t)(intptr_t)-1) {
        HMODULE u = GetModuleHandleA("user32.dll");
        f = u ? (fn_t)(void*)GetProcAddress(u, "GetDpiForWindow") : NULL;
    }
    UINT d = f ? f(s_top) : 96;
    return d ? d : 96;
}

static BOOL CALLBACK env_mon(HMONITOR mon, HDC dc, LPRECT r, LPARAM lp)
{
    (void)dc; (void)r;
    ovl_menu_env* e = (ovl_menu_env*)lp;
    MONITORINFO mi;
    mi.cbSize = sizeof mi;
    if (e->nmon < 8 && GetMonitorInfoA(mon, &mi)) {
        e->mon[e->nmon].w = mi.rcMonitor.right - mi.rcMonitor.left;
        e->mon[e->nmon].h = mi.rcMonitor.bottom - mi.rcMonitor.top;
        e->mon[e->nmon].primary = (mi.dwFlags & MONITORINFOF_PRIMARY) != 0;
        e->nmon++;
    }
    return TRUE;
}

static void fill_env_ex(ovl_menu_env* e, int pad_kind, int with_adapter);
static void fill_env(ovl_menu_env* e, int pad_kind) { fill_env_ex(e, pad_kind, 1); }

/* ovl_menu.h: for another front end of the menu model (the adapter's name needs the device: left out) */
int ovl_menu_env_now(ovl_menu_env* e)
{
    if (!e) return 0;
    if (!s_installed || !s_top) { memset(e, 0, sizeof *e); return 0; }
    fill_env_ex(e, 0, 0);
    return 1;
}

static void fill_env_ex(ovl_menu_env* e, int pad_kind, int with_adapter)
{
    static char adapter[96];
    static int have_adapter;
    if (with_adapter && !have_adapter && s_dev) {
        have_adapter = 1;
        LUID luid;
        s_dev->lpVtbl->GetAdapterLuid(s_dev, &luid);    /* the C binding returns structs through a pointer */
        IDXGIFactory4* f4 = NULL;
        if (SUCCEEDED(CreateDXGIFactory1(&IID_IDXGIFactory4, (void**)&f4)) && f4) {
            IDXGIAdapter1* ad = NULL;
            if (SUCCEEDED(f4->lpVtbl->EnumAdapterByLuid(f4, luid, &IID_IDXGIAdapter1, (void**)&ad)) && ad) {
                DXGI_ADAPTER_DESC1 dd;
                if (SUCCEEDED(ad->lpVtbl->GetDesc1(ad, &dd)))
                    WideCharToMultiByte(CP_UTF8, 0, dd.Description, -1, adapter, (int)sizeof adapter, NULL, NULL);
                ad->lpVtbl->Release(ad);
            }
            f4->lpVtbl->Release(f4);
        }
    }
    memset(e, 0, sizeof *e);
    if (with_adapter) snprintf(e->adapter, sizeof e->adapter, "%s", adapter);
    snprintf(e->title, sizeof e->title, "%s", g_rsx_title_base[0] ? g_rsx_title_base : "ps3recomp");
    snprintf(e->host, sizeof e->host, "%s", s_host == 1 ? "DirectComposition (its own swap chain, composed by the desktop)"
                                         : "the game's backbuffer (fallback)");
    snprintf(e->build, sizeof e->build, "%s %s", __DATE__, __TIME__);
    HMONITOR mon = MonitorFromWindow(s_top, MONITOR_DEFAULTTONEAREST);
    MONITORINFOEXA mi;
    memset(&mi, 0, sizeof mi);
    mi.cbSize = sizeof mi;
    if (GetMonitorInfoA(mon, (MONITORINFO*)&mi)) {
        e->work_w = mi.rcWork.right - mi.rcWork.left;
        e->work_h = mi.rcWork.bottom - mi.rcWork.top;
        DEVMODEA dm;
        memset(&dm, 0, sizeof dm);
        dm.dmSize = sizeof dm;
        if (EnumDisplaySettingsA(mi.szDevice, ENUM_CURRENT_SETTINGS, &dm) && dm.dmDisplayFrequency > 1)
            e->refresh_hz = dm.dmDisplayFrequency;
    }
    EnumDisplayMonitors(NULL, NULL, env_mon, (LPARAM)e);
    e->pad_kind = pad_kind;
    e->paused = pause_reported();
}

/* ---- controller navigation (overlay thread, while open) */

typedef struct {
    u16  prev;
    int  dir_prev;          /* -1 none, else the held direction nav */
    double dir_next;        /* next repeat */
    int  big_prev;
    double big_next;
    int  kind;
    int  ps_prev;
    int  armed;             /* prev state taken at open */
} pad_nav_t;
static pad_nav_t s_pn;

static int pad_poll_nav(double t, ovl_nav* out, int max)
{
    PadHostPortState st;
    u16 btn = 0;
    int ps = 0, dir = -1, any = 0;
    int best = 0;
    for (int i = 0; i < PADHOST_MAX_PORTS; i++) {
        if (!padhost_get(i, &st) || !st.connected) continue;
        any = 1;
        btn |= st.buttons;
        ps |= st.ps;
        const int dx = (int)st.lx - 128, dy = (int)st.ly - 128;
        const int mag = dx * dx + dy * dy;
        if (mag > best) {
            best = mag;
            if (mag > 64 * 64) dir = abs(dx) > abs(dy) ? (dx < 0 ? OVL_NAV_LEFT : OVL_NAV_RIGHT) : (dy < 0 ? OVL_NAV_UP : OVL_NAV_DOWN);
        }
        if (st.buttons) s_pn.kind = st.kind;
        else if (!s_pn.kind) s_pn.kind = st.kind;
    }
    if (!any) { s_pn.prev = 0; s_pn.dir_prev = -1; s_pn.ps_prev = 0; return 0; }
    if (btn & CELL_PAD_CTRL_UP) dir = OVL_NAV_UP;
    else if (btn & CELL_PAD_CTRL_DOWN) dir = OVL_NAV_DOWN;
    else if (btn & CELL_PAD_CTRL_LEFT) dir = OVL_NAV_LEFT;
    else if (btn & CELL_PAD_CTRL_RIGHT) dir = OVL_NAV_RIGHT;
    if (!s_pn.armed) {                         /* what is held at open does not count */
        s_pn.armed = 1; s_pn.prev = btn; s_pn.ps_prev = ps; s_pn.dir_prev = dir; s_pn.dir_next = t + 1e9;
        s_pn.big_prev = (btn & (CELL_PAD_CTRL_L2 | CELL_PAD_CTRL_R2)) != 0; s_pn.big_next = t + 1e9;
        return 0;
    }
    int n = 0;
    const u16 down = (u16)(btn & ~s_pn.prev);
    s_pn.prev = btn;
    if (ps && !s_pn.ps_prev && n < max) out[n++] = OVL_NAV_CLOSE;
    s_pn.ps_prev = ps;
    if ((down & CELL_PAD_CTRL_CROSS) && n < max)    out[n++] = OVL_NAV_ACCEPT;
    if ((down & CELL_PAD_CTRL_CIRCLE) && n < max)   out[n++] = OVL_NAV_BACK;
    if ((down & CELL_PAD_CTRL_SQUARE) && n < max)   out[n++] = OVL_NAV_RESET;
    if ((down & CELL_PAD_CTRL_TRIANGLE) && n < max) out[n++] = OVL_NAV_QUIT;
    if ((down & CELL_PAD_CTRL_L1) && n < max)       out[n++] = OVL_NAV_TAB_PREV;
    if ((down & CELL_PAD_CTRL_R1) && n < max)       out[n++] = OVL_NAV_TAB_NEXT;
    if ((down & CELL_PAD_CTRL_START) && n < max)    out[n++] = OVL_NAV_CLOSE;
    /* directions and L2 / R2 (coarse), with repeat after 350 ms, then every 80 ms */
    if (dir != s_pn.dir_prev) {
        s_pn.dir_prev = dir;
        if (dir >= 0 && n < max) { out[n++] = (ovl_nav)dir; s_pn.dir_next = t + 0.35; }
    } else if (dir >= 0 && t >= s_pn.dir_next && n < max) {
        out[n++] = (ovl_nav)dir;
        s_pn.dir_next = t + 0.08;
    }
    const int big = (btn & CELL_PAD_CTRL_L2) ? OVL_NAV_LEFT_BIG : (btn & CELL_PAD_CTRL_R2) ? OVL_NAV_RIGHT_BIG : -1;
    if (big != s_pn.big_prev) {
        s_pn.big_prev = big;
        if (big >= 0 && n < max) { out[n++] = (ovl_nav)big; s_pn.big_next = t + 0.35; }
    } else if (big >= 0 && t >= s_pn.big_next && n < max) {
        out[n++] = (ovl_nav)big;
        s_pn.big_next = t + 0.08;
    }
    return n;
}

static void post_cmd(int cmd, int arg)
{
    if (s_top) PostMessageA(s_top, WM_APP_OVL, (WPARAM)cmd, (LPARAM)arg);
}

static DWORD WINAPI open_folder_thread(LPVOID p)
{
    (void)p;
    int ex = 0;
    const char* path = opt_file_path(&ex);
    char dir[1024];
    if (path && path[0]) snprintf(dir, sizeof dir, "%s", path);
    else GetFullPathNameA("config", sizeof dir, dir, NULL);
    char* slash = strrchr(dir, '\\');
    if (slash && path && path[0]) *slash = 0;
    wchar_t w[1024];
    MultiByteToWideChar(CP_UTF8, 0, dir, -1, w, 1024);
    HRESULT ci = CoInitializeEx(NULL, COINIT_APARTMENTTHREADED);
    ShellExecuteW(NULL, L"open", w, NULL, NULL, SW_SHOWNORMAL);
    if (SUCCEEDED(ci)) CoUninitialize();
    return 0;
}

static void handle_act(int act)
{
    if (act == OVL_ACT_CLOSE) post_cmd(OVL_CMD_CLOSE, 0);
    else if (act == OVL_ACT_QUIT) {
        /* the same as the window's close button: the main loop lets a save finish, then ends the process */
        ovl_logf("quit from the options menu");
        post_cmd(OVL_CMD_CLOSE, 0);
        if (s_top) PostMessageW(s_top, WM_CLOSE, 0, 0);
    } else if (act == OVL_ACT_OPEN_FOLDER) {
        HANDLE t = CreateThread(NULL, 0, open_folder_thread, NULL, 0, NULL);
        if (t) CloseHandle(t);
    }
}

static ovl_nav key_nav(int vk, int shift, int ctrl, int* ok)
{
    *ok = 1;
    switch (vk) {
    case VK_UP:     return OVL_NAV_UP;
    case VK_DOWN:   return OVL_NAV_DOWN;
    case VK_LEFT:   return shift ? OVL_NAV_LEFT_BIG : OVL_NAV_LEFT;
    case VK_RIGHT:  return shift ? OVL_NAV_RIGHT_BIG : OVL_NAV_RIGHT;
    case VK_RETURN: case VK_SPACE: return OVL_NAV_ACCEPT;
    case VK_ESCAPE: case VK_BACK:  return OVL_NAV_BACK;
    case VK_TAB:    return shift ? OVL_NAV_TAB_PREV : OVL_NAV_TAB_NEXT;
    case 'Q':       return ctrl ? OVL_NAV_QUIT : OVL_NAV_TAB_PREV;
    case 'E':       return OVL_NAV_TAB_NEXT;
    case VK_PRIOR:  return ctrl ? OVL_NAV_TAB_PREV : OVL_NAV_PAGE_UP;
    case VK_NEXT:   return ctrl ? OVL_NAV_TAB_NEXT : OVL_NAV_PAGE_DOWN;
    case VK_HOME:   return OVL_NAV_HOME;
    case VK_END:    return OVL_NAV_END;
    case 'R': case VK_DELETE: return OVL_NAV_RESET;
    default: *ok = 0; return OVL_NAV_UP;
    }
}

/* the canvas origin in client coordinates (fallback host: the picture) */
static int s_canvas_x, s_canvas_y;

static void handle_events(double t)
{
    ovl_ev e;
    while (pop_ev(&e)) {
        if (!s_open) continue;
        int act = OVL_ACT_NONE;
        s_menu.now = t;
        switch (e.type) {
        case EV_KEY: {
            int ok;
            const ovl_nav nv = key_nav(e.a, e.c & 1, e.c & 2, &ok);
            if (!ok) break;
            if (e.b && (nv == OVL_NAV_ACCEPT || nv == OVL_NAV_BACK || nv == OVL_NAV_RESET || nv == OVL_NAV_QUIT))
                break;                                                                          /* no auto-repeat */
            act = ovl_menu_nav(&s_menu, nv, 0);
            break;
        }
        case EV_MOVE:   act = ovl_menu_mouse_move(&s_menu, e.a - s_canvas_x, e.b - s_canvas_y); break;
        case EV_BUTTON: act = ovl_menu_mouse_button(&s_menu, e.c, e.d, e.a - s_canvas_x, e.b - s_canvas_y); break;
        case EV_WHEEL:  act = ovl_menu_mouse_wheel(&s_menu, e.c, e.a - s_canvas_x, e.b - s_canvas_y); break;
        case EV_LEAVE:  ovl_menu_mouse_leave(&s_menu); break;
        }
        handle_act(act);
    }
}

/* FPS counter text from the presents of the last second; 1 when it changed. */
static int osd_text(double t, int mode, char* l1, size_t n1, char* l2, size_t n2)
{
    static LARGE_INTEGER f;
    if (!f.QuadPart) QueryPerformanceFrequency(&f);
    LARGE_INTEGER c;
    QueryPerformanceCounter(&c);
    (void)t;
    const LONG n = s_pres_n;
    int cnt = 0;
    LONG64 prev = 0, maxgap = 0, first = 0, last = 0;
    for (int k = 0; k < 255 && k < n; k++) {
        const LONG64 ts = s_pres_t[(n - k) & 255];
        if (!ts || c.QuadPart - ts > f.QuadPart) break;
        if (!last) last = ts;
        if (prev && prev - ts > maxgap) maxgap = prev - ts;
        prev = ts;
        first = ts;
        cnt++;
    }
    char a[64], b[96];
    if (cnt >= 2) {
        const double span = (double)(last - first) / (double)f.QuadPart;
        const double fps = (cnt - 1) / (span > 1e-6 ? span : 1e-6);
        snprintf(a, sizeof a, "%.0f FPS", fps);
        snprintf(b, sizeof b, "%.1f ms avg \xC2\xB7 %.1f ms max", 1000.0 / fps, (double)maxgap * 1000.0 / (double)f.QuadPart);
    } else {
        snprintf(a, sizeof a, "-- FPS");
        snprintf(b, sizeof b, "no frames presented");
    }
    if (mode < 2) b[0] = 0;
    const int changed = strcmp(a, l1) || strcmp(b, l2);
    snprintf(l1, n1, "%s", a);
    snprintf(l2, n2, "%s", b);
    return changed;
}

static DWORD WINAPI ovl_thread(LPVOID unused)
{
    (void)unused;
    /* choose the host */
    const char* hv = getenv("OVL_HOST");
    int want_bb = hv && (!strcmp(hv, "backbuffer") || !strcmp(hv, "b"));
    if (!a_init_queue()) { ovl_logf("D3D12 queue for the overlay failed: no overlay"); InterlockedExchange(&s_thread_state, -1); post_cmd(OVL_CMD_CLOSE, 0); return 1; }
    int host = 0;
    if (!want_bb && ovl_dcomp_available()) {
        RECT rc;
        GetClientRect(s_top, &rc);
        int w = rc.right > 0 ? rc.right : 64, h = rc.bottom > 0 ? rc.bottom : 64;
        if (a_init_chain(w, h) && ovl_gpu_init(&A.gpu, s_dev, DXGI_FORMAT_B8G8R8A8_UNORM)) host = 1;
        else ovl_logf("composition host unavailable: falling back to the backbuffer");
    } else if (!want_bb) ovl_logf("dcomp.dll not available: falling back to the backbuffer");
    if (!host) {
        if (ovl_gpu_init(&s_gpu_bb, s_dev, DXGI_FORMAT_R8G8B8A8_UNORM)) { host = 2; s_gpu_bb_ok = 1; }
    }
    if (!host) { ovl_logf("overlay renderer failed: no overlay"); InterlockedExchange(&s_thread_state, -1); post_cmd(OVL_CMD_CLOSE, 0); return 1; }
    InterlockedExchange(&s_host, host);
    ovl_logf("host: %s (thread %lu)", host == 1 ? "DirectComposition over the game window" : "the game's backbuffer (fallback)",
             (unsigned long)GetCurrentThreadId());
    InterlockedExchange(&s_thread_state, 2);

    int open_seen = 0, dirty = 1, last_w = 0, last_h = 0, last_cx = -1, last_cy = -1, last_osd = -1;
    unsigned last_gen = 0;
    LONG notice_seen = 0;
    double notice_t0 = 0, notice_until = 0, osd_next = 0, wake_at = 0;
    char notice[200] = "", o1[64] = "", o2[96] = "";
    LONG pres_at_hide = 0;
    int bb_hidden_ok = 1;          /* the backbuffer host: no frame with the overlay on screen any more */
    for (;;) {
        DWORD timeout = INFINITE;
        const double t0 = now_s();
        if (s_open) timeout = 8;
        else if (notice_until > t0) timeout = 30;
        else if (osd_mode()) timeout = osd_next > t0 ? (DWORD)((osd_next - t0) * 1000) + 1 : 1;
        if (wake_at > t0) { DWORD w2 = (DWORD)((wake_at - t0) * 1000) + 1; if (w2 < timeout) timeout = w2; }
        if (s_capture_hold && s_host == 2 && !bb_hidden_ok) timeout = 5;
        WaitForSingleObject(s_wake, timeout);
        /* the state as it is now, after the wait: a close that woke this wait must be seen in this pass
         * (read before the wait, it showed only at the next wake -- with nothing else to show, never) */
        const int open = s_open != 0;
        const int osd = osd_mode();
        const double t = now_s();
        s_menu.now = t;

        /* a new glyph atlas */
        ovl_font* nf = (ovl_font*)InterlockedExchangePointer((PVOID volatile*)&s_font_ready, NULL);
        if (nf) {
            int ok;
            if (host == 1) { a_wait_idle(); ok = ovl_gpu_set_atlas(&A.gpu, nf, A.q); }
            else {
                AcquireSRWLockExclusive(&s_bb_lock);
                ok = ovl_gpu_set_atlas(&s_gpu_bb, nf, A.q);
                s_bb_list.nv = 0;
                s_bb_list.ncmd = 1;
                s_bb_list.cmd[0].count = 0;
                ReleaseSRWLockExclusive(&s_bb_lock);
            }
            if (ok) { if (s_font) { ovl_font_free(s_font); free(s_font); } s_font = nf; dirty = 1; }
            else { ovl_font_free(nf); free(nf); }
        }

        /* open / close */
        if (open != open_seen) {
            open_seen = open;
            dirty = 1;
            if (open) {
                memset(&s_pn, 0, sizeof s_pn);
                s_pn.dir_prev = -1; s_pn.big_prev = -1;
                fill_env(&s_menu.env, 0);
                ovl_menu_opened(&s_menu);
            } else {
                ovl_menu_mouse_leave(&s_menu);
                /* input that arrived after the close */
                ovl_ev e;
                while (pop_ev(&e)) { }
            }
        }
        if (open) {
            handle_events(t);
            ovl_nav nv[8];
            if (in_front()) {
                const int n = pad_poll_nav(t, nv, 8);
                for (int i = 0; i < n; i++) {
                    if (s_pn.kind != s_menu.env.pad_kind) s_menu.env.pad_kind = s_pn.kind;
                    handle_act(ovl_menu_nav(&s_menu, nv[i], 1));
                }
            } else s_pn.armed = 0;      /* coming back: what is held then does not count */
            if (s_menu.dirty) dirty = 1;
            if (wake_at > 0 && t >= wake_at - 0.001) dirty = 1;   /* a tooltip's delay or a message's end passed */
            const double nw = ovl_menu_next_wake(&s_menu);
            wake_at = nw > t ? nw : 0;
            if (s_menu.env.paused != pause_reported()) { s_menu.env.paused = pause_reported(); dirty = 1; }
        }
        if (opt_generation() != last_gen) { last_gen = opt_generation(); dirty = 1; }

        /* notices */
        if (s_notice_seq != notice_seen) {
            notice_seen = s_notice_seq;
            AcquireSRWLockShared(&s_notice_lock);
            snprintf(notice, sizeof notice, "%s", s_notice);
            const unsigned ms = s_notice_ms;
            ReleaseSRWLockShared(&s_notice_lock);
            notice_t0 = t;
            notice_until = t + (ms ? ms : 2500) / 1000.0;
            dirty = 1;
        }
        const int notice_on = notice_until > t && notice[0];
        if (notice_until > 0 && !notice_on) { notice_until = 0; dirty = 1; }

        /* FPS counter */
        if (osd != last_osd) { last_osd = osd; dirty = 1; o1[0] = o2[0] = 0; }
        if (osd && t >= osd_next) {
            if (osd_text(t, osd, o1, sizeof o1, o2, sizeof o2)) dirty = 1;
            osd_next = t + 0.25;
        }

        int visible = open || osd || notice_on;
        const int hold = s_capture_hold != 0;
        if (hold) visible = 0;

        /* geometry */
        RECT rc;
        GetClientRect(s_top, &rc);
        const int cw = rc.right, ch = rc.bottom;
        const int minimised = IsIconic(s_top) || cw <= 0 || ch <= 0;
        RECT pic;
        picture_rect(&pic, cw > 0 ? cw : 1, ch > 0 ? ch : 1);
        if (cw != last_w || ch != last_h) { last_w = cw; last_h = ch; dirty = 1; }

        if (host == 1) {
            s_canvas_x = 0; s_canvas_y = 0;
            if (!visible || minimised) {
                if (!visible) a_detach();       /* nothing above the game */
                A.presented = A.presented && visible;
            } else {
                const float sc = ovl_menu_scale(cw, ch, window_dpi(), user_scale());
                want_atlas(sc);
                if (s_font && (dirty || !A.dcomp) && a_resize(cw, ch)) {
                    ovl_begin(&s_list, cw, ch, s_font);
                    const float s = s_font->scale;
                    if (open) ovl_menu_draw(&s_menu, &s_list, s);
                    if (osd) {
                        const float r4[4] = { (float)pic.left, (float)pic.top, (float)pic.right, (float)pic.bottom };
                        ovl_draw_osd(&s_list, s, s_row_fps_pos >= 0 ? opt_i(s_row_fps_pos) : 0, r4, o1, o2);
                    }
                    if (notice_on) {
                        const double left = notice_until - t;
                        float al = left < 0.3 ? (float)(left / 0.3) : 1.0f;
                        if (t - notice_t0 < 0.12) al *= (float)((t - notice_t0) / 0.12);
                        ovl_draw_notice(&s_list, s, notice, al < 0 ? 0 : al);
                    }
                    a_present(&s_list);
                    if (!A.dcomp) a_attach();
                    dirty = notice_on;           /* the fade keeps drawing */
                }
            }
            if (hold) {
                if (A.dcomp) a_detach();
                InterlockedIncrement(&s_hidden_seq);
                SetEvent(s_hidden_evt);
            }
        } else {
            /* fallback: the list is drawn by the window thread into the backbuffer; its canvas is the picture */
            const int pw = pic.right - pic.left, ph = pic.bottom - pic.top;
            s_canvas_x = pic.left; s_canvas_y = pic.top;
            if (pic.left != last_cx || pic.top != last_cy) { last_cx = pic.left; last_cy = pic.top; dirty = 1; }
            if (!visible || minimised || pw <= 0 || ph <= 0) {
                if (s_bb_visible) { InterlockedExchange(&s_bb_visible, 0); pres_at_hide = s_pres_n; }
                if (!bb_hidden_ok && s_pres_n - pres_at_hide >= 2) bb_hidden_ok = 1;   /* two frames without it */
            } else {
                const float sc = ovl_menu_scale(pw, ph, window_dpi(), user_scale());
                want_atlas(sc);
                if (s_font && dirty) {
                    ovl_begin(&s_list, pw, ph, s_font);
                    const float s = s_font->scale;
                    if (open) ovl_menu_draw(&s_menu, &s_list, s);
                    if (osd) ovl_draw_osd(&s_list, s, s_row_fps_pos >= 0 ? opt_i(s_row_fps_pos) : 0, NULL, o1, o2);
                    if (notice_on) ovl_draw_notice(&s_list, s, notice, 1.0f);
                    AcquireSRWLockExclusive(&s_bb_lock);
                    ovl_list tmp = s_bb_list;                /* swap buffers: no copy */
                    s_bb_list = s_list;
                    s_list = tmp;
                    ReleaseSRWLockExclusive(&s_bb_lock);
                    InterlockedExchange(&s_bb_visible, 1);
                    bb_hidden_ok = 0;
                    dirty = notice_on;
                }
            }
            if (hold && bb_hidden_ok) { InterlockedIncrement(&s_hidden_seq); SetEvent(s_hidden_evt); }
        }
    }
    return 0;
}

static int start_thread(void)
{
    LONG st = InterlockedCompareExchange(&s_thread_state, 1, 0);
    if (st == 2) return 1;
    if (st == -1) return 0;
    if (st == 1) {                       /* another caller is starting it */
        for (int i = 0; i < 2000 && s_thread_state == 1; i++) Sleep(1);
        return s_thread_state == 2 || s_thread_state == 1;
    }
    s_thread = CreateThread(NULL, 0, ovl_thread, NULL, 0, NULL);
    if (!s_thread) { InterlockedExchange(&s_thread_state, -1); ovl_logf("could not start the overlay thread"); return 0; }
    return 1;
}

/* ---------------------------------------------------------------- open / close (window thread) */

static void ovl_set_open(int on)
{
    on = on ? 1 : 0;
    if (on == (int)s_open) return;
    if (on) {
        if (!start_thread()) return;
        s_was_captured = cellPad_host_mouse_release();
        options_set_intercepted(1);
        InterlockedExchange(&s_open, 1);
        s_mouse_tracked = 0;
        ovl_logf("options menu open (%s)", pause_reported() ? "the game is told the system has the controller: it pauses"
                                                            : "pause off: the game keeps running");
    } else {
        InterlockedExchange(&s_open, 0);
        if (GetCapture() == s_top) ReleaseCapture();
        options_set_intercepted(0);
        if (s_was_captured) cellPad_host_mouse_capture(s_top);
        s_was_captured = 0;
        opt_save();
        ovl_logf("options menu closed");
    }
    if (s_wake) SetEvent(s_wake);
}

/* cellPad hook, on a guest thread: the PS button (1) or the menu combination (2). */
static void sys_hook(int port, int what)
{
    (void)port;
    if (s_open || !in_front()) return;    /* open: the overlay thread reads the pad itself */
    post_cmd(OVL_CMD_PAD, what);
}

static int mods_down(void)
{
    return (GetKeyState(VK_CONTROL) & 0x8000) || (GetKeyState(VK_SHIFT) & 0x8000) || (GetKeyState(VK_MENU) & 0x8000) ||
           (GetKeyState(VK_LWIN) & 0x8000) || (GetKeyState(VK_RWIN) & 0x8000);
}

int ovl_wndproc(HWND h, UINT msg, WPARAM wp, LPARAM lp, LRESULT* result)
{
    if (!s_installed) return 0;
    if (s_capture_msg && msg == s_capture_msg) {
        /* a grabber in another process (tools\kbm_inject.ps1): 1 hide and wait, 0 show again */
        if (wp) *result = ovl_capture_begin(s_host == 2 ? 0 : 1000);
        else { ovl_capture_end(); *result = 0; }
        return 1;
    }
    switch (msg) {
    case WM_APP_OVL:
        switch ((int)wp) {
        case OVL_CMD_OPEN:   ovl_set_open(1); break;
        case OVL_CMD_CLOSE:  ovl_set_open(0); break;
        case OVL_CMD_TOGGLE: ovl_set_open(!s_open); break;
        case OVL_CMD_PAD:
            if (!s_open && in_front()) {
                if (s_log || lp == 2) ovl_logf("controller %s", lp == 2 ? "shortcut held (L3 + R3)" : "PS / Guide / Home button");
                ovl_set_open(1);
            }
            break;
        }
        *result = 0;
        return 1;
    case WM_KEYDOWN: case WM_SYSKEYDOWN: {
        const int vk = (int)wp, rep = (lp & 0x40000000) != 0;
        if (msg == WM_KEYDOWN && vk == VK_F1 && !mods_down()) {   /* exactly F1: Ctrl+F1 etc. are other keys' */
            if (!rep) ovl_set_open(!s_open);
            *result = 0;
            return 1;
        }
        if (!s_open || msg == WM_SYSKEYDOWN || vk == VK_F11) return 0;   /* Alt+Enter, Alt+F4, F11: the window's */
        const int m = ((GetKeyState(VK_SHIFT) & 0x8000) ? 1 : 0) | ((GetKeyState(VK_CONTROL) & 0x8000) ? 2 : 0);
        push_ev(EV_KEY, vk, rep, m, 0);
        *result = 0;
        return 1;
    }
    case WM_KEYUP: case WM_CHAR: case WM_DEADCHAR:
        if (!s_open) return 0;
        if (msg == WM_KEYUP && wp == VK_F11) return 0;
        *result = 0;
        return 1;
    case WM_MOUSEMOVE:
        if (!s_open) return 0;
        if (!s_mouse_tracked) {
            TRACKMOUSEEVENT tme = { sizeof tme, TME_LEAVE, h, 0 };
            s_mouse_tracked = TrackMouseEvent(&tme) ? 1 : 0;
        }
        push_ev(EV_MOVE, (short)LOWORD(lp), (short)HIWORD(lp), 0, 0);
        *result = 0;
        return 1;
    case WM_MOUSELEAVE:
        s_mouse_tracked = 0;
        if (!s_open) return 0;
        push_ev(EV_LEAVE, 0, 0, 0, 0);
        *result = 0;
        return 1;
    case WM_LBUTTONDOWN: case WM_LBUTTONUP: case WM_RBUTTONDOWN: case WM_RBUTTONUP:
    case WM_MBUTTONDOWN: case WM_MBUTTONUP: case WM_XBUTTONDOWN: case WM_XBUTTONUP:
    case WM_LBUTTONDBLCLK: case WM_RBUTTONDBLCLK: {
        if (!s_open) return 0;
        const int down = msg == WM_LBUTTONDOWN || msg == WM_RBUTTONDOWN || msg == WM_LBUTTONDBLCLK ||
                         msg == WM_RBUTTONDBLCLK || msg == WM_MBUTTONDOWN || msg == WM_XBUTTONDOWN;
        const int btn = (msg == WM_LBUTTONDOWN || msg == WM_LBUTTONUP || msg == WM_LBUTTONDBLCLK) ? 0
                      : (msg == WM_RBUTTONDOWN || msg == WM_RBUTTONUP || msg == WM_RBUTTONDBLCLK) ? 1 : 2;
        if (btn <= 1) {
            if (down && btn == 0) SetCapture(h);                 /* slider drags past the edge */
            if (!down && btn == 0 && GetCapture() == h) ReleaseCapture();
            push_ev(EV_BUTTON, (short)LOWORD(lp), (short)HIWORD(lp), btn, down);
        }
        *result = (msg == WM_XBUTTONDOWN || msg == WM_XBUTTONUP) ? TRUE : 0;
        return 1;
    }
    case WM_MOUSEWHEEL: {
        if (!s_open) return 0;
        POINT p = { (short)LOWORD(lp), (short)HIWORD(lp) };
        ScreenToClient(h, &p);
        push_ev(EV_WHEEL, p.x, p.y, (short)HIWORD(wp), 0);
        *result = 0;
        return 1;
    }
    case WM_SETCURSOR:
        if (s_open && LOWORD(lp) == HTCLIENT) { SetCursor(LoadCursor(NULL, IDC_ARROW)); *result = TRUE; return 1; }
        return 0;
    case WM_SIZE: case WM_DPICHANGED: case WM_DISPLAYCHANGE: case WM_MOVE:
        if (s_wake) SetEvent(s_wake);
        return 0;
    }
    return 0;
}

/* ---------------------------------------------------------------- the backend's hooks */

void ovl_note_present(void)
{
    LARGE_INTEGER t;
    QueryPerformanceCounter(&t);
    const LONG n = InterlockedIncrement(&s_pres_n);
    InterlockedExchange64(&s_pres_t[n & 255], t.QuadPart);
}

int ovl_backbuffer_wanted(void) { return s_host == 2 && s_bb_visible && s_gpu_bb_ok; }

void ovl_backbuffer_pass(ID3D12GraphicsCommandList* cl, D3D12_CPU_DESCRIPTOR_HANDLE rtv, UINT w, UINT h)
{
    if (!ovl_backbuffer_wanted()) return;
    AcquireSRWLockShared(&s_bb_lock);
    if (s_bb_list.nv) ovl_gpu_record(&s_gpu_bb, cl, &s_bb_list, rtv, 0, 0, (float)w, (float)h);
    ReleaseSRWLockShared(&s_bb_lock);
}

int ovl_install(ID3D12Device* dev, HWND top)
{
    if (s_installed || !top) return 0;
    s_dev = dev;
    s_top = top;
    s_wnd_tid = GetCurrentThreadId();
    { const char* e = getenv("OVL_LOG"); s_log = e && *e && *e != '0'; }
    InitializeCriticalSection(&s_qlock);
    s_wake = CreateEventA(NULL, FALSE, FALSE, NULL);
    s_hidden_evt = CreateEventA(NULL, FALSE, FALSE, NULL);
    s_capture_msg = RegisterWindowMessageA(OVL_CAPTURE_MESSAGE);
    ovl_menu_init(&s_menu);
    for (unsigned i = 0; i < sizeof s_rows / sizeof s_rows[0]; i++) opt_register(&s_rows[i]);
    s_row_fps = opt_find("fps_counter");
    s_row_fps_pos = opt_find("fps_counter_corner");
    s_row_scale = opt_find("ui_scale");
    s_row_combo = opt_find("menu_pad_combo");
    s_row_pause = opt_find("pause_mode");
    opt_id ids[] = { s_row_fps, s_row_fps_pos, s_row_scale, s_row_combo };
    for (unsigned i = 0; i < sizeof ids / sizeof ids[0]; i++)
        if (ids[i] >= 0) opt_watch(ids[i], rows_changed, NULL, OPT_ON_SETTER);
    cellPad_kbm_unbind_key(VK_F1);           /* the menu's key is never a game key */
    cellPad_host_set_system_hook(sys_hook);
    apply_combo();
    s_installed = 1;
    printf("[ovl] options menu: F1, the PS / Guide / Home button%s, or View > Options (nothing is created until "
           "it first shows)\n", (s_row_combo >= 0 && opt_i(s_row_combo) == 0) ? ", or L3 + R3 held" : "");
    fflush(stdout);
    if (osd_mode()) start_thread();          /* the FPS counter from the start */
    return 1;
}

/* Tests (libs/video/tests/test_ovl_host.c): the host's state as other threads see it. */
void ovl_test_state(int* thread_state, int* host, int* composed, int* surface_w, int* surface_h)
{
    if (thread_state) *thread_state = (int)s_thread_state;
    if (host) *host = (int)s_host;
    if (composed) *composed = A.dcomp != NULL;
    if (surface_w) *surface_w = A.sc_w;
    if (surface_h) *surface_h = A.sc_h;
}

void ovl_shutdown(void)
{
    /* The process ends with ExitProcess right after; only stop showing. */
    if (A.dcomp) { ovl_dcomp_release(A.dcomp); A.dcomp = NULL; }
}

/* ---------------------------------------------------------------- public API */

static void post_or_call(int cmd)
{
    if (!s_installed) return;
    if (GetCurrentThreadId() == s_wnd_tid) {
        if (cmd == OVL_CMD_OPEN) ovl_set_open(1);
        else if (cmd == OVL_CMD_CLOSE) ovl_set_open(0);
        else ovl_set_open(!s_open);
    } else post_cmd(cmd, 0);
}

void ovl_open_options(void)   { post_or_call(OVL_CMD_OPEN); }
void ovl_toggle_options(void) { post_or_call(OVL_CMD_TOGGLE); }
int  ovl_options_open(void)   { return s_open != 0; }

int  ovl_get_show_fps(void)   { return osd_mode() != 0; }
void ovl_set_show_fps(int on)
{
    if (s_row_fps < 0) return;
    opt_set(s_row_fps, on ? "on" : "off");
}

void ovl_notice(const char* utf8, unsigned ms)
{
    if (!s_installed || !utf8) return;
    AcquireSRWLockExclusive(&s_notice_lock);
    snprintf(s_notice, sizeof s_notice, "%s", utf8);
    s_notice_ms = ms;
    ReleaseSRWLockExclusive(&s_notice_lock);
    InterlockedIncrement(&s_notice_seq);
    start_thread();
    if (s_wake) SetEvent(s_wake);
}

static void dwm_flush(void)
{
    typedef HRESULT (WINAPI *fn_t)(void);
    static fn_t f = (fn_t)(intptr_t)-1;
    if (f == (fn_t)(intptr_t)-1) {
        HMODULE d = LoadLibraryA("dwmapi.dll");
        f = d ? (fn_t)(void*)GetProcAddress(d, "DwmFlush") : NULL;
    }
    if (f) f();
}

int ovl_capture_begin(unsigned timeout_ms)
{
    if (!s_installed) return 0;
    InterlockedIncrement(&s_capture_hold);
    if (s_thread_state != 2) return 0;                 /* never shown: nothing to hide */
    const LONG seq0 = s_hidden_seq;
    SetEvent(s_wake);
    const DWORD t0 = GetTickCount();
    int hidden = 0;
    while (timeout_ms && GetTickCount() - t0 < timeout_ms) {
        WaitForSingleObject(s_hidden_evt, 20);
        if (s_hidden_seq != seq0) { hidden = 1; break; }
    }
    if (hidden && s_host == 1) { dwm_flush(); dwm_flush(); }   /* the desktop has recomposed without it */
    return hidden;
}

void ovl_capture_end(void)
{
    if (!s_installed) return;
    if (InterlockedDecrement(&s_capture_hold) < 0) InterlockedExchange(&s_capture_hold, 0);
    if (s_wake) SetEvent(s_wake);
}

#else /* !_WIN32 */

#include "ps3emu/overlay.h"
void ovl_open_options(void) {}
void ovl_toggle_options(void) {}
int  ovl_options_open(void) { return 0; }
int  ovl_get_show_fps(void) { return 0; }
void ovl_set_show_fps(int on) { (void)on; }
void ovl_notice(const char* utf8, unsigned ms) { (void)utf8; (void)ms; }
int  ovl_capture_begin(unsigned timeout_ms) { (void)timeout_ms; return 0; }
void ovl_capture_end(void) {}

#endif /* _WIN32 */
