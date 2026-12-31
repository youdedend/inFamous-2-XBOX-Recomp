/*
 * ps3recomp - the game window's menu bar (rsx_winmenu.c) on a real Win32
 * window, with the real hotkey table and keyboard filter (cellPad.c) and the
 * real save-state UI side (ss_ui.c). The window procedure below calls them in
 * the backend's order (rsx_d3d12_backend.c d3d12_wndproc): rsx_winmenu_message,
 * then cellPad_host_window_message, then its own modal-loop timer -- the
 * backend's frame-clock tick inside menu loops -- then DefWindowProc.
 *
 * Covers: the four menus and their items (labels from slot files, key texts,
 * greyed empty slots, busy greying, the Options hook), the client area keeping
 * its size with the bar (one row), the bar off in "fullscreen" and back
 * after with the same client size, menu commands and hotkeys queuing requests
 * (exact modifiers, auto-repeat swallowed) and never running them, the stub's
 * notice reaching the notice box (also from another thread), the FPS box, Exit,
 * input hold on menu-loop enter/exit, the system menu left alone, the menu
 * freed with the window (attached or not). Alt, F10, Alt+letter and direct
 * SC_KEYMENU never start a menu loop.
 * --menuloop also runs a real menu loop (the `menu` hotkey): keyboard/mouse
 * input is held while it runs, the modal timer keeps ticking inside it (the
 * game would keep running), and it ends cleanly. It enters a menu loop on this
 * thread, so it is opt-in: run it while no other program is being driven with
 * synthetic input.
 *
 * The window is never activated and sits outside every monitor; no input is
 * synthesized system-wide (messages go to this window only). PAD_NO_HOST and
 * PAD_NO_MOUSE keep controllers and the raw-mouse thread out.
 *
 *   test_winmenu <scratch dir> [--menuloop]
 *
 * Build and run (Windows, from external/ps3recomp):
 *   clang-cl /std:c17 /O2 /MD -D_CRT_SECURE_NO_WARNINGS -I include -I libs/input -I libs/system
 *            -I runtime/ppu -I libs/video libs/video/tests/test_winmenu.c libs/video/rsx_winmenu.c
 *            runtime/savestate/ss_ui.c libs/input/cellPad.c libs/input/pad_host_win.c
 *            libs/input/pad_hid_*.c libs/system/options.c runtime/diag/play_issues.c
 *            user32.lib gdi32.lib /Fe:test_winmenu.exe
 *   test_winmenu.exe %TEMP%\test_winmenu
 */
#include "rsx_winmenu.h"
#include "cellPad.h"
#include "pad_hotkeys.h"
#include "../../runtime/savestate/ss_ui.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <windows.h>

#pragma comment(lib, "user32.lib")
#pragma comment(lib, "gdi32.lib")

/* --- what the runtime provides to ppu_memory.h's inline writers (cellPad.c) */
uint8_t* vm_base;
int      g_resv_store_active;
uint32_t g_ww_lo, g_ww_hi;
void ppu_resv_break_store(uint64_t ea) { (void)ea; }
int  spu_coh_is_reserved(uint32_t addr) { (void)addr; return 0; }
void spu_lockline_lock(void) {}
void spu_lockline_unlock(void) {}
void spu_coh_notify_write(uint32_t addr) { (void)addr; }
void spu_coh_ppu_atomic_note(uint32_t addr) { (void)addr; }
void ps3_ww_report_inline(uint32_t addr, uint64_t val, int width) { (void)addr; (void)val; (void)width; }

static int g_fail, g_checks;
#define CHECK(c, ...) do { g_checks++; if (!(c)) { g_fail++; printf("FAIL line %d: ", __LINE__); \
                           printf(__VA_ARGS__); printf("\n"); } } while (0)

#define CW 1280
#define CH 720
#define MODAL_TIMER 0x44495350u
#define WATCHDOG    0x57444F47u

static const DWORD k_style = WS_OVERLAPPEDWINDOW | WS_CLIPCHILDREN;
static const DWORD k_exstyle = WS_EX_NOACTIVATE | WS_EX_TOOLWINDOW;
static int g_offx, g_offy;                     /* outside every monitor */

/* --- the window procedure (the backend's order) --------------------------- */
static int g_keymenu, g_enter, g_exit, g_ticks, g_close, g_held_in_loop, g_inmenu_in_loop, g_end_after;
static LRESULT CALLBACK wndproc(HWND h, UINT msg, WPARAM wp, LPARAM lp)
{
    if (msg == WM_SYSCOMMAND && (wp & 0xFFF0) == SC_KEYMENU) g_keymenu++;
    intptr_t r = 0;
    if (rsx_winmenu_message(h, msg, (uintptr_t)wp, (intptr_t)lp, &r)) return (LRESULT)r;
    if (cellPad_host_window_message(h, msg, (uintptr_t)wp, (intptr_t)lp, &r)) return (LRESULT)r;
    switch (msg) {
    case WM_CLOSE: g_close++; return 0;        /* the backend quits; the test keeps the window */
    case WM_ENTERMENULOOP:
        g_enter++;
        SetTimer(h, MODAL_TIMER, USER_TIMER_MINIMUM, NULL);
        SetTimer(h, WATCHDOG, 3000, NULL);
        break;
    case WM_EXITMENULOOP:
        g_exit++;
        KillTimer(h, MODAL_TIMER);
        KillTimer(h, WATCHDOG);
        break;
    case WM_TIMER:
        if (wp == MODAL_TIMER) {               /* the frame clock's tick inside the loop */
            g_ticks++;
            if (cellPad_host_input_held()) g_held_in_loop++;
            if (rsx_winmenu_in_menu()) g_inmenu_in_loop++;
            if (g_end_after && g_ticks >= g_end_after) EndMenu();
            return 0;
        }
        if (wp == WATCHDOG) { printf("watchdog: ending a menu loop\n"); EndMenu(); return 0; }
        break;
    }
    return DefWindowProcW(h, msg, wp, lp);
}

/* --- the host: fullscreen as the backend does it, off screen ------------- */
static int  g_fs;
static RECT g_saved_rc;
static LONG g_saved_style;
static void host_toggle(void* hwnd)
{
    HWND h = (HWND)hwnd;
    if (!g_fs) {
        GetWindowRect(h, &g_saved_rc);
        g_saved_style = GetWindowLongW(h, GWL_STYLE);
        SetWindowLongW(h, GWL_STYLE, (g_saved_style & ~(LONG)WS_OVERLAPPEDWINDOW) | (LONG)WS_POPUP);
        g_fs = 1;
        rsx_winmenu_set_fullscreen(h, 1);
        SetWindowPos(h, NULL, g_offx, g_offy, 2560, 1080, SWP_NOZORDER | SWP_NOACTIVATE | SWP_FRAMECHANGED);
    } else {
        g_fs = 0;
        SetWindowLongW(h, GWL_STYLE, g_saved_style);
        rsx_winmenu_set_fullscreen(h, 0);
        SetWindowPos(h, NULL, g_saved_rc.left, g_saved_rc.top, g_saved_rc.right - g_saved_rc.left,
                     g_saved_rc.bottom - g_saved_rc.top, SWP_NOZORDER | SWP_NOACTIVATE | SWP_FRAMECHANGED);
    }
}
static int  host_is_fs(void) { return g_fs; }
static void host_rect(void* hwnd, int* x, int* y, int* w, int* hh)
{
    RECT rc;
    GetClientRect((HWND)hwnd, &rc);
    *x = 0; *y = 0; *w = rc.right; *hh = rc.bottom;
}
static const rsx_winmenu_host k_host = { host_toggle, host_is_fs, host_rect };

/* --- the options overlay's hooks ----------------------------------------- */
static int g_opened, g_ovl_fps;
static void ovl_open(void) { g_opened++; }
static int  ovl_get_fps(void) { return g_ovl_fps; }
static void ovl_set_fps(int on) { g_ovl_fps = on; }

/* --- helpers ----------------------------------------------------------------- */
static void pump(int ms)
{
    ULONGLONG end = GetTickCount64() + (ULONGLONG)ms;
    do {
        MSG m;
        while (PeekMessageW(&m, NULL, 0, 0, PM_REMOVE)) { TranslateMessage(&m); DispatchMessageW(&m); }
        Sleep(1);
    } while (GetTickCount64() < end);
}

static HWND make_window(HMENU bar)
{
    RECT r = { 0, 0, CW, CH };
    AdjustWindowRectEx(&r, k_style, bar != NULL, k_exstyle);
    HWND h = CreateWindowExW(k_exstyle, L"test_winmenu", L"test_winmenu", k_style, g_offx, g_offy,
                             r.right - r.left, r.bottom - r.top, NULL, bar, GetModuleHandleW(NULL), NULL);
    if (h) ShowWindow(h, SW_SHOWNOACTIVATE);
    return h;
}

static void client(HWND h, int* w, int* hh)
{
    RECT rc;
    GetClientRect(h, &rc);
    *w = rc.right;
    *hh = rc.bottom;
}

/* Item text (UTF-8) and state of a popup's item, after a WM_INITMENUPOPUP. */
static const char* item(HMENU m, int pos, UINT* state)
{
    static char out[4][300];
    static int k;
    k = (k + 1) & 3;
    wchar_t w[300];
    w[0] = 0;
    GetMenuStringW(m, (UINT)pos, w, 300, MF_BYPOSITION);
    WideCharToMultiByte(CP_UTF8, 0, w, -1, out[k], 300, NULL, NULL);
    if (state) *state = GetMenuState(m, (UINT)pos, MF_BYPOSITION);
    return out[k];
}

static HMENU open_popup(HWND h, int index)
{
    HMENU sub = GetSubMenu(GetMenu(h), index);
    SendMessageW(h, WM_INITMENUPOPUP, (WPARAM)sub, MAKELPARAM(index, FALSE));
    return sub;
}

static void set_mods(int ctrl, int shift, int alt)
{
    BYTE ks[256];
    GetKeyboardState(ks);
    ks[VK_CONTROL] = ks[VK_LCONTROL] = ctrl ? 0x80 : 0;
    ks[VK_SHIFT] = ks[VK_LSHIFT] = shift ? 0x80 : 0;
    ks[VK_MENU] = ks[VK_LMENU] = alt ? 0x80 : 0;
    SetKeyboardState(ks);
}

static LPARAM key_lp(int vk, int alt, int repeat, int up)
{
    UINT sc = MapVirtualKeyW((UINT)vk, MAPVK_VK_TO_VSC);
    LPARAM lp = 1 | ((LPARAM)sc << 16);
    if (alt) lp |= 1 << 29;
    if (repeat || up) lp |= 1 << 30;
    if (up) lp |= (LPARAM)1 << 31;
    return lp;
}

static void key(HWND h, int vk, int ctrl, int shift, int alt, int repeat)
{
    set_mods(ctrl, shift, alt);
    const UINT down = (alt || vk == VK_F10) ? WM_SYSKEYDOWN : WM_KEYDOWN;
    SendMessageW(h, down, (WPARAM)vk, key_lp(vk, alt, repeat, 0));
    SendMessageW(h, down == WM_SYSKEYDOWN ? WM_SYSKEYUP : WM_KEYUP, (WPARAM)vk, key_lp(vk, alt, 0, 1));
    set_mods(0, 0, 0);
}

/* This process's notice box (a running game has one of its own). */
static HWND find_osd(void)
{
    HWND w = NULL;
    while ((w = FindWindowExW(NULL, w, L"ps3recomp_osd", NULL)) != NULL) {
        DWORD pid = 0;
        GetWindowThreadProcessId(w, &pid);
        if (pid == GetCurrentProcessId()) return w;
    }
    return NULL;
}

static long take(void)                         /* the queued request, then the stub's step */
{
    const long code = g_ss_ui_pending;
    ss_ui_service(1);
    return code;
}
#define REQ(op, slot) (((long)(op) << 8) | (long)((slot) + 1))

/* Alt alone, F10 alone, Alt+S (with the WM_SYSCHAR TranslateMessage makes)
 * and SC_KEYMENU sent directly, through the window procedure: SC_KEYMENU
 * arrives, no menu loop starts, nothing is queued. A loop started by mistake
 * ends by itself (g_end_after), so this cannot hang. */
static void no_menu_from_keys(HWND h, const char* what)
{
    g_keymenu = g_enter = g_exit = g_ticks = 0;
    g_end_after = 6;
    key(h, VK_MENU, 0, 0, 1, 0);
    key(h, VK_F10, 0, 0, 0, 0);
    set_mods(0, 0, 1);
    SendMessageW(h, WM_SYSKEYDOWN, 'S', key_lp('S', 1, 0, 0));
    SendMessageW(h, WM_SYSCHAR, 's', key_lp('S', 1, 0, 0));
    SendMessageW(h, WM_SYSKEYUP, 'S', key_lp('S', 1, 0, 1));
    set_mods(0, 0, 0);
    SendMessageW(h, WM_SYSCOMMAND, SC_KEYMENU, 0);
    SendMessageW(h, WM_SYSCOMMAND, SC_KEYMENU, 'l');
    pump(30);
    printf("Alt / F10 / Alt+S / SC_KEYMENU (%s): %d SC_KEYMENU, %d menu loops\n", what, g_keymenu, g_enter);
    CHECK(g_keymenu >= 2, "%s: SC_KEYMENU reached the window %d times", what, g_keymenu);
    CHECK(g_enter == 0, "%s: but no menu loop started (%d)", what, g_enter);
    CHECK(g_ss_ui_pending == 0, "%s: and nothing was queued", what);
    g_end_after = 0;
    g_enter = g_exit = g_ticks = 0;
}

static DWORD WINAPI notice_thread(LPVOID p)
{
    (void)p;
    ss_ui_notify(4000, "from another thread");
    return 0;
}

int main(int argc, char** argv)
{
    if (argc < 2) { printf("usage: test_winmenu <scratch dir> [--menuloop]\n"); return 2; }
    const int menuloop = argc > 2 && !strcmp(argv[2], "--menuloop");
    char dir[300], ini[400], env[500];
    if (!GetFullPathNameA(argv[1], (DWORD)sizeof dir, dir, NULL)) return 2;
    CreateDirectoryA(dir, NULL);
    snprintf(env, sizeof env, "SS_DIR=%s\\states", dir);
    _putenv(env);
    snprintf(ini, sizeof ini, "%s\\input.ini", dir);
    {
        FILE* f = fopen(ini, "wb");
        if (!f) { printf("cannot write %s\n", ini); return 2; }
        fputs("[hotkeys]\noptions = F8\nmenu = Ctrl+M\n", f);
        fclose(f);
    }
    snprintf(env, sizeof env, "PAD_CONFIG=%s", ini);
    _putenv(env);
    _putenv("PAD_NO_HOST=1");
    _putenv("PAD_NO_MOUSE=1");

    g_offx = GetSystemMetrics(SM_XVIRTUALSCREEN) + GetSystemMetrics(SM_CXVIRTUALSCREEN) + 2000;
    g_offy = GetSystemMetrics(SM_YVIRTUALSCREEN) + 100;
    HWND fg0 = GetForegroundWindow();

    /* a slot with a state in it: slot 3 */
    CHECK(ss_ui_ensure_dir(), "save-state folder %s", ss_ui_dir());
    {
        char p[400];
        for (int s = 0; s <= SS_UI_UNDO; s++) {
            if (ss_ui_slot_path(s, ".meta", p, sizeof p)) DeleteFileA(p);
        }
        ss_ui_slot_path(3, ".state", p, sizeof p);
        FILE* f = fopen(p, "wb");
        if (f) { fputs("x", f); fclose(f); }
    }
    const long long now = (long long)time(NULL);
    CHECK(ss_ui_write_meta(3, now, "Pier", "slot3.state"), "write slot 3");
    char today[64];
    {
        struct tm lt;
        time_t tt = (time_t)now;
        localtime_s(&lt, &tt);
        snprintf(today, sizeof today, "today %02d:%02d", lt.tm_hour, lt.tm_min);
    }

    WNDCLASSEXW wc;
    memset(&wc, 0, sizeof wc);
    wc.cbSize = sizeof wc;
    wc.lpfnWndProc = wndproc;
    wc.hInstance = GetModuleHandleW(NULL);
    wc.hCursor = LoadCursor(NULL, IDC_ARROW);
    wc.hbrBackground = (HBRUSH)GetStockObject(BLACK_BRUSH);
    wc.lpszClassName = L"test_winmenu";
    RegisterClassExW(&wc);

    /* ---- the bar, the window, the client size ------------------------------ */
    HMENU bar = (HMENU)rsx_winmenu_create();
    CHECK(bar != NULL, "rsx_winmenu_create");
    CHECK(rsx_winmenu_create() == bar, "one bar");
    CHECK(GetMenuItemCount(bar) == 4, "%d menus", GetMenuItemCount(bar));
    {
        static const char* const names[4] = { "File", "Save", "Load", "View" };
        for (int i = 0; i < 4; i++) {
            const char* t = item(bar, i, NULL);
            CHECK(!strcmp(t, names[i]), "menu %d is '%s'", i, t);
        }
    }
    HWND h = make_window(bar);
    CHECK(h != NULL, "window (error %lu)", (unsigned long)GetLastError());
    if (!h) return 1;
    rsx_winmenu_attach(h, &k_host, 0);
    int w, hh;
    client(h, &w, &hh);
    CHECK(w == CW && hh == CH, "client %dx%d with the bar, want %dx%d", w, hh, CW, CH);
    CHECK(GetMenu(h) == bar, "the bar is on the window");
    {
        RECT a, b;
        CHECK(GetMenuItemRect(h, bar, 0, &a) && GetMenuItemRect(h, bar, 3, &b) && a.top == b.top,
              "the bar is one row (the frame was sized for one)");
        MENUBARINFO mbi;
        memset(&mbi, 0, sizeof mbi);
        mbi.cbSize = sizeof mbi;
        if (GetMenuBarInfo(h, OBJID_MENU, 0, &mbi))
            printf("menu bar: %ld px high at %d px client width\n", mbi.rcBar.bottom - mbi.rcBar.top, CW);
    }

    /* ---- the menus ---------------------------------------------------------- */
    UINT st;
    HMENU m = open_popup(h, 0);
    CHECK(GetMenuItemCount(m) == 3, "File: %d items", GetMenuItemCount(m));
    CHECK(!strcmp(item(m, 0, &st), "&Open Save State Folder") && !(st & MF_GRAYED), "'%s'", item(m, 0, NULL));
    CHECK(!strcmp(item(m, 2, &st), "E&xit\tAlt+F4"), "'%s'", item(m, 2, NULL));

    m = open_popup(h, 1);
    CHECK(GetMenuItemCount(m) == 12, "Save: %d items", GetMenuItemCount(m));
    CHECK(!strcmp(item(m, 0, &st), "&Quick Save\tF5") && !(st & MF_GRAYED), "'%s'", item(m, 0, NULL));
    CHECK(GetMenuState(m, 1, MF_BYPOSITION) & MF_SEPARATOR, "separator");
    CHECK(!strcmp(item(m, 2, &st), "Slot &1  -  (empty)\tCtrl+F1") && !(st & MF_GRAYED), "'%s'", item(m, 2, NULL));
    {
        char want[160];
        snprintf(want, sizeof want, "Slot &3  -  %s  -  Pier\tCtrl+F3", today);
        CHECK(!strcmp(item(m, 4, &st), want), "'%s', want '%s'", item(m, 4, NULL), want);
    }
    CHECK(!strcmp(item(m, 11, &st), "Slot 1&0  -  (empty)\tCtrl+F10") && !(st & MF_GRAYED), "'%s'", item(m, 11, NULL));

    m = open_popup(h, 2);
    CHECK(GetMenuItemCount(m) == 14, "Load: %d items", GetMenuItemCount(m));
    /* M7b: Undo Last Load at the end, after a separator; greyed with nothing to undo */
    CHECK(GetMenuState(m, 12, MF_BYPOSITION) & MF_SEPARATOR, "separator before Undo");
    CHECK(!strcmp(item(m, 13, &st), "&Undo Last Load  -  (nothing to undo)\tCtrl+Shift+Z") && (st & MF_GRAYED), "'%s' %x",
          item(m, 13, NULL), st);
    CHECK(!strcmp(item(m, 0, &st), "Quick &Load  -  (empty)\tF9") && (st & MF_GRAYED), "'%s' %x", item(m, 0, NULL), st);
    CHECK((GetMenuState(m, 2, MF_BYPOSITION) & MF_GRAYED), "empty slot 1 greyed");
    {
        char want[160];
        snprintf(want, sizeof want, "Slot &3  -  %s  -  Pier\tCtrl+Shift+F3", today);
        CHECK(!strcmp(item(m, 4, &st), want) && !(st & MF_GRAYED), "'%s', want '%s'", item(m, 4, NULL), want);
    }
    CHECK((GetMenuState(m, 5, MF_BYPOSITION) & MF_GRAYED), "empty slot 4 greyed");

    m = open_popup(h, 3);
    CHECK(GetMenuItemCount(m) == 5, "View: %d items", GetMenuItemCount(m));
    CHECK(!strcmp(item(m, 0, &st), "&Fullscreen\tF11") && !(st & MF_CHECKED), "'%s'", item(m, 0, NULL));
    CHECK(!strcmp(item(m, 1, &st), "Show F&PS") && !(st & MF_CHECKED), "'%s'", item(m, 1, NULL));
    CHECK(!strcmp(item(m, 3, &st), "&Options...\tF8") && (st & MF_GRAYED), "'%s' greyed until a hook", item(m, 3, NULL));
    /* F8 moved to options by this test's input.ini; no issues log in this process */
    CHECK(!strcmp(item(m, 4, &st), "&Mark a Problem Here") && (st & MF_GRAYED), "'%s' greyed: no issues log", item(m, 4, NULL));

    {   /* the system menu is not ours */
        intptr_t r = 0;
        CHECK(rsx_winmenu_message(h, WM_INITMENUPOPUP, (uintptr_t)GetSystemMenu(h, FALSE), 0, &r) == 0,
              "system menu passed on");
    }

    /* ---- menu commands queue, never run ------------------------------------- */
    SendMessageW(h, WM_COMMAND, MAKEWPARAM(RSX_WINMENU_ID_BASE + HK_SAVE_SLOT1 + 1, 0), 0);
    CHECK(g_ss_ui_pending == REQ(SS_UI_OP_SAVE, 2), "Save > Slot 2 queued: %ld", (long)g_ss_ui_pending);
    m = open_popup(h, 1);
    CHECK((GetMenuState(m, 3, MF_BYPOSITION) & MF_GRAYED) && (GetMenuState(m, 0, MF_BYPOSITION) & MF_GRAYED),
          "greyed while a request waits");
    m = open_popup(h, 2);
    CHECK((GetMenuState(m, 4, MF_BYPOSITION) & MF_GRAYED), "Load greyed too while busy");
    ss_ui_service(10);
    CHECK(g_ss_ui_pending == 0, "taken by the coordinator step");
    pump(30);
    {
        char t[200];
        CHECK(rsx_winmenu_osd_text(t, sizeof t) && !strcmp(t, "Save states are not available yet"),
              "notice box '%s'", t);
        HWND osd = find_osd();
        CHECK(osd && GetWindow(osd, GW_OWNER) == h, "the box is owned by the game window");
        LONG_PTR ex = osd ? GetWindowLongPtrW(osd, GWL_EXSTYLE) : 0;
        CHECK((ex & WS_EX_TRANSPARENT) && (ex & WS_EX_NOACTIVATE) && (ex & WS_EX_LAYERED), "click-through, never active");
        RECT orc, crc;
        POINT o = { 0, 0 };
        GetWindowRect(osd, &orc);
        ClientToScreen(h, &o);
        GetClientRect(h, &crc);
        CHECK(orc.left > o.x && orc.top > o.y && orc.right < o.x + crc.right && orc.bottom < o.y + crc.bottom,
              "inside the picture");
    }
    m = open_popup(h, 1);
    CHECK(!(GetMenuState(m, 3, MF_BYPOSITION) & MF_GRAYED), "enabled again");
    SendMessageW(h, WM_COMMAND, MAKEWPARAM(RSX_WINMENU_ID_BASE + HK_LOAD_SLOT1 + 2, 0), 0);
    CHECK(take() == REQ(SS_UI_OP_LOAD, 3), "Load > Slot 3");
    SendMessageW(h, WM_COMMAND, MAKEWPARAM(RSX_WINMENU_ID_BASE + HK_QUICK_SAVE, 0), 0);
    CHECK(take() == REQ(SS_UI_OP_SAVE, SS_UI_QUICK), "Quick Save");
    SendMessageW(h, WM_COMMAND, MAKEWPARAM(RSX_WINMENU_ID_EXIT, 0), 0);
    pump(20);
    CHECK(g_close == 1, "Exit closes the window (WM_CLOSE %d)", g_close);
    CHECK(g_ss_ui_pending == 0, "nothing else queued");

    /* ---- hotkeys --------------------------------------------------------------- */
    key(h, VK_F5, 0, 0, 0, 0);
    CHECK(take() == REQ(SS_UI_OP_SAVE, SS_UI_QUICK), "F5 quick save");
    key(h, VK_F9, 0, 0, 0, 0);
    CHECK(take() == REQ(SS_UI_OP_LOAD, SS_UI_QUICK), "F9 quick load");
    key(h, VK_F5, 0, 0, 0, 1);
    CHECK(g_ss_ui_pending == 0, "an auto-repeat is swallowed, not acted on");
    key(h, VK_F3, 1, 0, 0, 0);
    CHECK(take() == REQ(SS_UI_OP_SAVE, 3), "Ctrl+F3 save slot 3");
    key(h, VK_F4, 1, 1, 0, 0);
    CHECK(take() == REQ(SS_UI_OP_LOAD, 4), "Ctrl+Shift+F4 load slot 4");
    key(h, VK_F10, 1, 0, 0, 0);
    CHECK(take() == REQ(SS_UI_OP_SAVE, 10), "Ctrl+F10 (a system key) save slot 10");
    key(h, VK_F10, 1, 1, 0, 0);
    CHECK(take() == REQ(SS_UI_OP_LOAD, 10), "Ctrl+Shift+F10 load slot 10");
    /* M7b: Undo Last Load (Ctrl+Shift+Z and the menu) -- with an undo point there */
    {
        char p[400];
        ss_ui_slot_path(SS_UI_UNDO, ".state", p, sizeof p);
        FILE* f = fopen(p, "wb");
        if (f) { fputs("x", f); fclose(f); }
        CHECK(ss_ui_write_meta(SS_UI_UNDO, now, "Pier", "undo.state"), "write the undo point");
        HMENU lm = open_popup(h, 2);
        char want[160];
        snprintf(want, sizeof want, "&Undo Last Load  -  %s  -  Pier\tCtrl+Shift+Z", today);
        CHECK(!strcmp(item(lm, 13, &st), want) && !(st & MF_GRAYED), "'%s', want '%s'", item(lm, 13, NULL), want);
    }
    key(h, 'Z', 1, 1, 0, 0);
    CHECK(take() == REQ(SS_UI_OP_LOAD, SS_UI_UNDO), "Ctrl+Shift+Z undo last load");
    key(h, 'Z', 1, 0, 0, 0);
    CHECK(g_ss_ui_pending == 0, "Ctrl+Z alone is not the undo key (a load takes two modifiers)");
    SendMessageW(h, WM_COMMAND, MAKEWPARAM(RSX_WINMENU_ID_BASE + HK_UNDO_LOAD, 0), 0);
    CHECK(take() == REQ(SS_UI_OP_LOAD, SS_UI_UNDO), "Load > Undo Last Load");
    key(h, 'Z', 0, 0, 0, 0);
    CHECK(g_ss_ui_pending == 0, "a plain Z is not the undo key");
    key(h, VK_F3, 0, 1, 0, 0);
    key(h, VK_F3, 0, 0, 0, 0);
    key(h, VK_F3, 1, 0, 1, 0);
    CHECK(g_ss_ui_pending == 0, "Shift+F3, F3, Ctrl+Alt+F3: nothing (exact combinations)");
    {
        RECT before;
        GetWindowRect(h, &before);
        key(h, VK_F11, 0, 0, 0, 0);
        client(h, &w, &hh);
        CHECK(g_fs && GetMenu(h) == NULL && w == 2560 && hh == 1080, "F11: fullscreen, no bar, client %dx%d", w, hh);
        m = GetSubMenu(bar, 3);
        SendMessageW(h, WM_INITMENUPOPUP, (WPARAM)m, MAKELPARAM(3, FALSE));
        CHECK(GetMenuState(m, 0, MF_BYPOSITION) & MF_CHECKED, "Fullscreen checked");
        SendMessageW(h, WM_COMMAND, MAKEWPARAM(RSX_WINMENU_ID_BASE + HK_FULLSCREEN, 0), 0);
        client(h, &w, &hh);
        CHECK(!g_fs && GetMenu(h) == bar && w == CW && hh == CH, "View > Fullscreen: back, bar back, client %dx%d", w, hh);
        RECT after;
        GetWindowRect(h, &after);
        CHECK(EqualRect(&before, &after), "the same window rectangle");
    }

    /* ---- Alt, F10, Alt+letter: no menu loop ------------------------------------ */
    {   /* the filter itself: every keyboard activation of the bar is consumed */
        intptr_t r = 1;
        CHECK(cellPad_host_window_message(h, WM_SYSCOMMAND, SC_KEYMENU, 0, &r) == 1 && r == 0, "SC_KEYMENU consumed");
        CHECK(cellPad_host_window_message(h, WM_SYSCOMMAND, SC_KEYMENU, 's', &r) == 1, "SC_KEYMENU 's' consumed");
        CHECK(cellPad_host_window_message(h, WM_SYSCOMMAND, SC_KEYMENU | 3, 0, &r) == 1, "low bits ignored");
        CHECK(cellPad_host_window_message(h, WM_SYSCOMMAND, SC_MOUSEMENU, 0, &r) == 0, "a click on the bar is not");
        CHECK(cellPad_host_window_message(h, WM_SYSCOMMAND, SC_CLOSE, 0, &r) == 0, "Alt+F4 (SC_CLOSE) is not");
    }
    no_menu_from_keys(h, "inactive window");

    /* ---- input hold around a menu loop (the messages alone) ------------------- */
    CHECK(!cellPad_host_input_held() && !rsx_winmenu_in_menu(), "not held");
    SendMessageW(h, WM_ENTERMENULOOP, FALSE, 0);
    CHECK(cellPad_host_input_held() && rsx_winmenu_in_menu(), "held while a menu is open");
    SendMessageW(h, WM_EXITMENULOOP, FALSE, 0);
    CHECK(!cellPad_host_input_held() && !rsx_winmenu_in_menu(), "released after");
    g_enter = g_exit = 0;

    /* ---- the FPS box, notices from another thread ------------------------------ */
    {
        char t[200];
        Sleep(10);
        pump(10);
        /* let the stub's notice run out first */
        for (int i = 0; i < 400 && rsx_winmenu_osd_text(t, sizeof t); i++) pump(10);
        CHECK(!rsx_winmenu_osd_text(t, sizeof t), "the notice went away");
        SendMessageW(h, WM_COMMAND, MAKEWPARAM(RSX_WINMENU_ID_BASE + HK_SHOW_FPS, 0), 0);
        CHECK(rsx_winmenu_osd_text(t, sizeof t) && !strcmp(t, "-- FPS"), "box '%s'", t);
        rsx_winmenu_fps(59.6);
        CHECK(rsx_winmenu_osd_text(t, sizeof t) && !strcmp(t, "60 FPS"), "box '%s'", t);
        m = open_popup(h, 3);
        CHECK(GetMenuState(m, 1, MF_BYPOSITION) & MF_CHECKED, "Show FPS checked");
        HANDLE th = CreateThread(NULL, 0, notice_thread, NULL, 0, NULL);
        WaitForSingleObject(th, 2000);
        CloseHandle(th);
        pump(30);
        CHECK(rsx_winmenu_osd_text(t, sizeof t) && !strcmp(t, "60 FPS\nfrom another thread"), "box '%s'", t);
        SendMessageW(h, WM_COMMAND, MAKEWPARAM(RSX_WINMENU_ID_BASE + HK_SHOW_FPS, 0), 0);
        CHECK(rsx_winmenu_osd_text(t, sizeof t) && !strcmp(t, "from another thread"), "box '%s'", t);
        key(h, VK_F8, 0, 0, 0, 0);                /* options = F8 (test input.ini), no overlay yet */
        pump(30);
        CHECK(rsx_winmenu_osd_text(t, sizeof t) && !strcmp(t, "Options are not available yet"), "box '%s'", t);
    }

    /* ---- the options overlay plugs in ------------------------------------------ */
    {
        rsx_winmenu_hooks hk;
        memset(&hk, 0, sizeof hk);
        hk.open_options = ovl_open;
        hk.options_keys = "F1";
        hk.get_show_fps = ovl_get_fps;
        hk.set_show_fps = ovl_set_fps;
        rsx_winmenu_set_hooks(&hk);
        m = open_popup(h, 3);
        CHECK(!strcmp(item(m, 3, &st), "&Options...\tF1") && !(st & MF_GRAYED), "'%s' enabled", item(m, 3, NULL));
        SendMessageW(h, WM_COMMAND, MAKEWPARAM(RSX_WINMENU_ID_BASE + HK_OPTIONS, 0), 0);
        key(h, VK_F8, 0, 0, 0, 0);
        CHECK(g_opened == 2, "the hook opened the overlay %d times", g_opened);
        SendMessageW(h, WM_COMMAND, MAKEWPARAM(RSX_WINMENU_ID_BASE + HK_SHOW_FPS, 0), 0);
        CHECK(g_ovl_fps == 1, "Show FPS goes to the overlay");
        m = open_popup(h, 3);
        CHECK(GetMenuState(m, 1, MF_BYPOSITION) & MF_CHECKED, "checked from the overlay's state");
        rsx_winmenu_set_hooks(NULL);
        m = open_popup(h, 3);
        CHECK(GetMenuState(m, 3, MF_BYPOSITION) & MF_GRAYED, "greyed again without the hook");
    }

    /* ---- a real menu loop (opt-in) ------------------------------------------- */
    if (menuloop) {
        /* A keyboard menu needs its window to be the thread's active window,
         * as the game's is whenever it gets keys. In a background process
         * this does not bring it to the front (checked below). */
        SetActiveWindow(h);
        CHECK(GetActiveWindow() == h, "active in its thread");
        no_menu_from_keys(h, "active window");    /* now a loop COULD start: the filter stops it */
        g_enter = g_exit = g_ticks = g_held_in_loop = g_inmenu_in_loop = 0;
        g_end_after = 6;
        key(h, 'M', 1, 0, 0, 0);                  /* menu = Ctrl+M: opens the bar from the keyboard */
        pump(50);
        printf("menu loop: %d enter, %d exit, %d modal ticks inside, held in %d, in-menu in %d\n",
               g_enter, g_exit, g_ticks, g_held_in_loop, g_inmenu_in_loop);
        CHECK(g_enter == 1 && g_exit == 1, "one menu loop, ended (%d/%d)", g_enter, g_exit);
        CHECK(g_ticks >= 6, "the modal timer ticked inside it: the frame clock keeps running (%d)", g_ticks);
        CHECK(g_held_in_loop == g_ticks && g_inmenu_in_loop == g_ticks, "input held throughout");
        CHECK(!cellPad_host_input_held() && !rsx_winmenu_in_menu(), "released after the loop");
        g_end_after = 0;
    } else {
        printf("menu loop: skipped (pass --menuloop)\n");
    }
    CHECK(GetForegroundWindow() != h, "the test window never came to the front");
    CHECK(GetForegroundWindow() == fg0 || fg0 == NULL, "the foreground window did not change");

    /* ---- the bar is freed with the window, attached or not ---------------------- */
    key(h, VK_F11, 0, 0, 0, 0);
    CHECK(g_fs && GetMenu(h) == NULL && IsMenu(bar), "detached in fullscreen");
    DestroyWindow(h);
    pump(10);
    CHECK(!IsMenu(bar), "a detached bar is freed by WM_DESTROY");
    g_fs = 0;
    HMENU bar2 = (HMENU)rsx_winmenu_create();
    CHECK(bar2 != NULL, "a new bar after the window went");
    HWND h2 = make_window(bar2);
    rsx_winmenu_attach(h2, &k_host, 1);           /* show_fps = 1 at startup */
    {
        char t[200];
        CHECK(rsx_winmenu_osd_text(t, sizeof t) && !strcmp(t, "-- FPS"), "show_fps at startup: '%s'", t);
    }
    DestroyWindow(h2);
    pump(10);
    CHECK(!IsMenu(bar2), "an attached bar goes with its window");
    CHECK(find_osd() == NULL, "the notice box went with it");

    /* ---- no bar at all (menu_bar = 0): fullscreen never adds one --------------- */
    HWND h3 = make_window(NULL);
    rsx_winmenu_attach(h3, &k_host, 0);
    client(h3, &w, &hh);
    CHECK(w == CW && hh == CH && GetMenu(h3) == NULL, "no bar: client %dx%d", w, hh);
    key(h3, VK_F11, 0, 0, 0, 0);
    key(h3, VK_F11, 0, 0, 0, 0);
    client(h3, &w, &hh);
    CHECK(GetMenu(h3) == NULL && w == CW && hh == CH, "still no bar after fullscreen and back");
    key(h3, VK_F5, 0, 0, 0, 0);
    CHECK(take() == REQ(SS_UI_OP_SAVE, SS_UI_QUICK), "hotkeys work without the bar");
    DestroyWindow(h3);
    pump(10);

    printf("%d checks, %d failed\n", g_checks, g_fail);
    return g_fail ? 1 : 0;
}
