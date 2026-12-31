/*
 * ps3recomp - the game window's menu bar, window hotkeys, notice / FPS box
 * (see rsx_winmenu.h for the behaviour)
 *
 * The four popups are refilled every time one opens (WM_INITMENUPOPUP): the
 * slot labels read the save-state folder then (eleven small files), the key
 * texts come from cellPad's hotkey table, and nothing is cached that could go
 * stale. Each popup carries its kind in MENUINFO.dwMenuData, so the copies
 * the `menu` hotkey builds for its popup refill the same way.
 */
#include "rsx_winmenu.h"

#ifdef _WIN32

#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <windows.h>
#include <stdio.h>
#include <string.h>
#include <wchar.h>

#include "cellPad.h"                         /* cellPad_host_hotkey*, cellPad_host_input_hold */
#include "pad_hotkeys.h"                     /* HK_* action ids */
#include "../../runtime/savestate/ss_ui.h"   /* requests, slot labels, notices */
#include "ps3emu/play_issues.h"            /* F8: mark a problem moment */

#define WM_APP_WINMENU   (WM_APP + 0x2D16)   /* a notice is waiting (posted from any thread) */
#ifndef WM_DPICHANGED
#define WM_DPICHANGED    0x02E0
#endif
#define OSD_TIMER_ID     1

enum { MK_NONE = 0, MK_FILE, MK_SAVE, MK_LOAD, MK_VIEW };

static HMENU             s_bar;              /* the menu bar (attached or not) */
static HWND              s_hwnd;             /* the game window */
static rsx_winmenu_host  s_host;
static rsx_winmenu_hooks s_hooks;
static int               s_in_menu;          /* WM_ENTERMENULOOP depth */
static int               s_show_fps;         /* own FPS box on */
static double            s_fps = -1.0;

/* notice handed over from any thread */
static SRWLOCK           s_nlock = SRWLOCK_INIT;
static char              s_ntext[200];
static unsigned          s_nms;

/* the notice / FPS box */
static HWND              s_osd;
static HFONT             s_osd_font;
static UINT              s_osd_font_dpi;
static wchar_t           s_osd_text[260];
static char              s_osd_notice[200];
static ULONGLONG         s_osd_notice_until;

static UINT win_dpi(HWND h)
{
    typedef UINT (WINAPI *fn_t)(HWND);
    static fn_t f = (fn_t)(intptr_t)-1;
    if (f == (fn_t)(intptr_t)-1) {
        HMODULE u = GetModuleHandleA("user32.dll");
        f = u ? (fn_t)(void*)GetProcAddress(u, "GetDpiForWindow") : NULL;
    }
    UINT d = (f && h) ? f(h) : 0;
    return d >= 48 && d <= 960 ? d : 96;
}

static void to_wide(const char* s, wchar_t* w, int n)
{
    if (!MultiByteToWideChar(CP_UTF8, 0, s, -1, w, n) && n > 0) {
        int k = 0;                                    /* not UTF-8: bytes as Latin-1 */
        for (; s[k] && k + 1 < n; k++) w[k] = (unsigned char)s[k];
        w[k] = 0;
    }
}

/* ---------------------------------------------------------------------------
 * Menus
 * -----------------------------------------------------------------------*/
static void menu_kind_set(HMENU m, int kind)
{
    MENUINFO mi;
    memset(&mi, 0, sizeof mi);
    mi.cbSize = sizeof mi;
    mi.fMask = MIM_MENUDATA;
    mi.dwMenuData = (ULONG_PTR)kind;
    SetMenuInfo(m, &mi);
}

static int menu_kind(HMENU m)
{
    MENUINFO mi;
    memset(&mi, 0, sizeof mi);
    mi.cbSize = sizeof mi;
    mi.fMask = MIM_MENUDATA;
    return (m && GetMenuInfo(m, &mi)) ? (int)mi.dwMenuData : MK_NONE;
}

static void menu_clear(HMENU m)
{
    while (GetMenuItemCount(m) > 0) DeleteMenu(m, 0, MF_BYPOSITION);
}

/* "text" or "text<TAB>keys"; flags: MF_GRAYED, MF_CHECKED. */
static void menu_add(HMENU m, UINT flags, int id, const char* text, const char* keys)
{
    char t[256];
    if (keys && *keys) snprintf(t, sizeof t, "%s\t%s", text, keys);
    else snprintf(t, sizeof t, "%s", text);
    wchar_t w[256];
    to_wide(t, w, 256);
    AppendMenuW(m, MF_STRING | flags, (UINT_PTR)(RSX_WINMENU_ID_BASE + id), w);
}

static const char* hk_keys(int action, char* buf, int n)
{
    if (!cellPad_host_hotkey_text(action, buf, n)) buf[0] = 0;
    return buf;
}

static void fill_file(HMENU m)
{
    menu_clear(m);
    menu_add(m, 0, RSX_WINMENU_ID_OPEN_FOLDER - RSX_WINMENU_ID_BASE, "&Open Save State Folder", NULL);
    AppendMenuW(m, MF_SEPARATOR, 0, NULL);
    menu_add(m, 0, RSX_WINMENU_ID_EXIT - RSX_WINMENU_ID_BASE, "E&xit", "Alt+F4");
}

/* The menu text of a numbered slot: "Slot &3  -  today 14:03" (the label
 * from ss_ui, with the slot's digit as the mnemonic: 1..9, then 1&0). */
static void slot_text(const ss_slot_info* in, char* t, size_t n)
{
    char head[16];
    if (in->slot == 10) snprintf(head, sizeof head, "Slot 1&0");
    else snprintf(head, sizeof head, "Slot &%d", in->slot);
    const char* rest = in->label;
    while (*rest && *rest != ' ') rest++;           /* past "Slot" */
    if (*rest) rest++;
    while (*rest >= '0' && *rest <= '9') rest++;    /* past the number */
    snprintf(t, n, "%s%s", head, rest);
}

static void fill_slots(HMENU m, int save)
{
    char keys[40], t[200], why[160];
    /* the engine's rule (not before the game's first frame, not while a save
     * or load runs, save states off): everything greyed, the reason on top */
    const int avail = ss_ui_available(save ? SS_UI_OP_SAVE : SS_UI_OP_LOAD, why, sizeof why);
    const int busy = ss_ui_busy() || !avail;
    ss_slot_info in;
    menu_clear(m);
    if (!avail) {
        snprintf(t, sizeof t, "(%s)", why);
        menu_add(m, MF_GRAYED, 0, t, NULL);
        AppendMenuW(m, MF_SEPARATOR, 0, NULL);
    }
    ss_ui_slot_info(SS_UI_QUICK, &in);
    if (save) {
        menu_add(m, busy ? MF_GRAYED : 0, HK_QUICK_SAVE, "&Quick Save", hk_keys(HK_QUICK_SAVE, keys, sizeof keys));
    } else {
        const char* rest = in.label + strlen("Quick slot");
        snprintf(t, sizeof t, "Quick &Load%s", strncmp(in.label, "Quick slot", 10) ? "" : rest);
        menu_add(m, (busy || !in.used) ? MF_GRAYED : 0, HK_QUICK_LOAD, t, hk_keys(HK_QUICK_LOAD, keys, sizeof keys));
    }
    AppendMenuW(m, MF_SEPARATOR, 0, NULL);
    const int nslots = ss_ui_slot_count();
    for (int s = 1; s <= nslots; s++) {
        ss_ui_slot_info(s, &in);
        slot_text(&in, t, sizeof t);
        const int a = (save ? HK_SAVE_SLOT1 : HK_LOAD_SLOT1) + s - 1;
        menu_add(m, (busy || (!save && !in.used)) ? MF_GRAYED : 0, a, t, hk_keys(a, keys, sizeof keys));
    }
    if (!save) {   /* the undo point: the moment before the last load */
        AppendMenuW(m, MF_SEPARATOR, 0, NULL);
        ss_ui_slot_info(SS_UI_UNDO, &in);
        const size_t nl = strlen("Undo last load");
        snprintf(t, sizeof t, "&Undo Last Load%s", strncmp(in.label, "Undo last load", nl) ? "" : in.label + nl);
        menu_add(m, (busy || !in.used) ? MF_GRAYED : 0, HK_UNDO_LOAD, t, hk_keys(HK_UNDO_LOAD, keys, sizeof keys));
    }
}

static int fps_shown(void)
{
    if (s_hooks.get_show_fps && s_hooks.set_show_fps) return s_hooks.get_show_fps();
    return s_show_fps;
}

static void fill_view(HMENU m)
{
    char keys[40];
    menu_clear(m);
    const int fs = s_host.is_fullscreen ? s_host.is_fullscreen() : 0;
    menu_add(m, fs ? MF_CHECKED : 0, HK_FULLSCREEN, "&Fullscreen", hk_keys(HK_FULLSCREEN, keys, sizeof keys));
    menu_add(m, fps_shown() ? MF_CHECKED : 0, HK_SHOW_FPS, "Show F&PS", hk_keys(HK_SHOW_FPS, keys, sizeof keys));
    AppendMenuW(m, MF_SEPARATOR, 0, NULL);
    const char* ok = s_hooks.options_keys && *s_hooks.options_keys ? s_hooks.options_keys
                                                                    : hk_keys(HK_OPTIONS, keys, sizeof keys);
    menu_add(m, s_hooks.open_options ? 0 : MF_GRAYED, HK_OPTIONS, "&Options...", ok);
    menu_add(m, pi_active() ? 0 : MF_GRAYED, HK_MARK, "&Mark a Problem Here", hk_keys(HK_MARK, keys, sizeof keys));
}

static void fill(HMENU m)
{
    switch (menu_kind(m)) {
    case MK_FILE: fill_file(m); break;
    case MK_SAVE: fill_slots(m, 1); break;
    case MK_LOAD: fill_slots(m, 0); break;
    case MK_VIEW: fill_view(m); break;
    default: break;
    }
}

/* File / Save / Load / View popups appended to `bar` (a menu bar or a popup).
 * No '&' in these four names: Alt+letter never opens the bar (cellPad.c
 * swallows SC_KEYMENU), so an underlined letter would promise a key that does
 * nothing. Inside an open menu the items' letters do work. */
static int add_popups(HMENU bar)
{
    static const struct { int kind; const wchar_t* name; } p[] = {
        { MK_FILE, L"File" }, { MK_SAVE, L"Save" }, { MK_LOAD, L"Load" }, { MK_VIEW, L"View" } };
    for (int i = 0; i < 4; i++) {
        HMENU m = CreatePopupMenu();
        if (!m) return 0;
        menu_kind_set(m, p[i].kind);
        fill(m);
        if (!AppendMenuW(bar, MF_POPUP | MF_STRING, (UINT_PTR)m, p[i].name)) { DestroyMenu(m); return 0; }
    }
    return 1;
}

void* rsx_winmenu_create(void)
{
    if (s_bar) return s_bar;
    HMENU bar = CreateMenu();
    if (!bar) return NULL;
    if (!add_popups(bar)) { DestroyMenu(bar); return NULL; }
    s_bar = bar;
    return bar;
}

/* ---------------------------------------------------------------------------
 * The notice / FPS box
 * -----------------------------------------------------------------------*/
static LRESULT CALLBACK osd_proc(HWND h, UINT msg, WPARAM wp, LPARAM lp);
static void osd_update(void);

static int osd_make(void)
{
    if (s_osd) return 1;
    if (!s_hwnd) return 0;
    static int failed = 0;
    if (failed) return 0;
    WNDCLASSEXW wc;
    memset(&wc, 0, sizeof wc);
    wc.cbSize = sizeof wc;
    wc.lpfnWndProc = osd_proc;
    wc.hInstance = GetModuleHandleW(NULL);
    wc.hCursor = LoadCursor(NULL, IDC_ARROW);
    wc.lpszClassName = L"ps3recomp_osd";
    RegisterClassExW(&wc);
    s_osd = CreateWindowExW(WS_EX_LAYERED | WS_EX_TRANSPARENT | WS_EX_NOACTIVATE | WS_EX_TOOLWINDOW,
                            wc.lpszClassName, L"", WS_POPUP, 0, 0, 1, 1, s_hwnd, NULL, wc.hInstance, NULL);
    if (!s_osd) {
        failed = 1;
        printf("[winmenu] notice box unavailable (error %lu): notices go to the log only\n",
               (unsigned long)GetLastError());
        fflush(stdout);
        return 0;
    }
    SetLayeredWindowAttributes(s_osd, 0, 224, LWA_ALPHA);
    return 1;
}

static void osd_font(void)
{
    const UINT dpi = win_dpi(s_hwnd);
    if (s_osd_font && s_osd_font_dpi == dpi) return;
    if (s_osd_font) DeleteObject(s_osd_font);
    s_osd_font = CreateFontW(-MulDiv(15, (int)dpi, 96), 0, 0, 0, FW_SEMIBOLD, FALSE, FALSE, FALSE,
                             DEFAULT_CHARSET, OUT_DEFAULT_PRECIS, CLIP_DEFAULT_PRECIS, CLEARTYPE_QUALITY,
                             DEFAULT_PITCH | FF_SWISS, L"Segoe UI");
    s_osd_font_dpi = dpi;
}

static void osd_update(void)
{
    char t[260];
    t[0] = 0;
    const ULONGLONG now = GetTickCount64();
    const int fps_own = s_show_fps && !(s_hooks.get_show_fps && s_hooks.set_show_fps);
    if (fps_own) {
        if (s_fps >= 0.0) snprintf(t, sizeof t, "%.0f FPS", s_fps);
        else snprintf(t, sizeof t, "-- FPS");
    }
    if (s_osd_notice[0] && now < s_osd_notice_until) {
        size_t u = strlen(t);
        snprintf(t + u, sizeof t - u, "%s%s", u ? "\n" : "", s_osd_notice);
    } else {
        s_osd_notice[0] = 0;
    }
    if (!t[0] || !s_hwnd || IsIconic(s_hwnd)) {
        if (s_osd) { ShowWindow(s_osd, SW_HIDE); KillTimer(s_osd, OSD_TIMER_ID); }
        return;
    }
    if (!osd_make()) return;
    osd_font();
    to_wide(t, s_osd_text, 260);
    const UINT dpi = win_dpi(s_hwnd);
    const int pad = MulDiv(8, (int)dpi, 96), margin = MulDiv(12, (int)dpi, 96);
    HDC dc = GetDC(s_osd);
    HGDIOBJ old = SelectObject(dc, s_osd_font);
    RECT r = { 0, 0, 0, 0 };
    DrawTextW(dc, s_osd_text, -1, &r, DT_CALCRECT | DT_NOPREFIX | DT_LEFT);
    SelectObject(dc, old);
    ReleaseDC(s_osd, dc);
    const int w = r.right + 2 * pad, h = r.bottom + 2 * pad;
    int px = 0, py = 0, pw = 0, ph = 0;
    if (s_host.picture_rect) s_host.picture_rect(s_hwnd, &px, &py, &pw, &ph);
    POINT o = { px + margin, py + margin };
    ClientToScreen(s_hwnd, &o);
    SetWindowRgn(s_osd, CreateRoundRectRgn(0, 0, w + 1, h + 1, 2 * pad, 2 * pad), FALSE);
    SetWindowPos(s_osd, NULL, o.x, o.y, w, h, SWP_NOZORDER | SWP_NOACTIVATE | SWP_SHOWWINDOW);
    InvalidateRect(s_osd, NULL, TRUE);
    if (s_osd_notice[0]) {
        const ULONGLONG left = s_osd_notice_until - now;
        SetTimer(s_osd, OSD_TIMER_ID, (UINT)(left < 50 ? 50 : left + 20), NULL);
    } else {
        KillTimer(s_osd, OSD_TIMER_ID);
    }
}

static LRESULT CALLBACK osd_proc(HWND h, UINT msg, WPARAM wp, LPARAM lp)
{
    switch (msg) {
    case WM_NCHITTEST:    return HTTRANSPARENT;
    case WM_MOUSEACTIVATE: return MA_NOACTIVATE;
    case WM_ERASEBKGND:   return 1;
    case WM_TIMER:
        if (wp == OSD_TIMER_ID) { osd_update(); return 0; }
        break;
    case WM_PAINT: {
        PAINTSTRUCT ps;
        HDC dc = BeginPaint(h, &ps);
        RECT rc;
        GetClientRect(h, &rc);
        HBRUSH bg = CreateSolidBrush(RGB(16, 18, 24));
        FillRect(dc, &rc, bg);
        DeleteObject(bg);
        const int pad = MulDiv(8, (int)win_dpi(s_hwnd), 96);
        InflateRect(&rc, -pad, -pad);
        HGDIOBJ old = SelectObject(dc, s_osd_font);
        SetBkMode(dc, TRANSPARENT);
        SetTextColor(dc, RGB(240, 242, 246));
        DrawTextW(dc, s_osd_text, -1, &rc, DT_NOPREFIX | DT_LEFT);
        SelectObject(dc, old);
        EndPaint(h, &ps);
        return 0;
    }
    }
    return DefWindowProcW(h, msg, wp, lp);
}

static void osd_notice(const char* text, unsigned ms)
{
    snprintf(s_osd_notice, sizeof s_osd_notice, "%s", text);
    s_osd_notice_until = GetTickCount64() + (ms ? ms : 2500);
    osd_update();
}

/* ss_ui's notice sink: any thread. The latest notice wins. */
static void notice_sink(const char* text, unsigned ms, void* user)
{
    (void)user;
    AcquireSRWLockExclusive(&s_nlock);
    snprintf(s_ntext, sizeof s_ntext, "%s", text);
    s_nms = ms;
    ReleaseSRWLockExclusive(&s_nlock);
    HWND h = s_hwnd;
    if (h) PostMessageW(h, WM_APP_WINMENU, 0, 0);
}

static void notice_deliver(void)
{
    char t[200];
    unsigned ms;
    AcquireSRWLockShared(&s_nlock);
    snprintf(t, sizeof t, "%s", s_ntext);
    ms = s_nms;
    ReleaseSRWLockShared(&s_nlock);
    if (!t[0]) return;
    if (s_hooks.notice) s_hooks.notice(t, ms);
    else osd_notice(t, ms);
}

/* ---------------------------------------------------------------------------
 * Actions
 * -----------------------------------------------------------------------*/
static void open_folder(void)
{
    /* ss_ui_dir() comes from the ANSI file APIs (GetFullPathNameA): it is in
     * the ANSI code page, not UTF-8: a folder with an accented letter (byte
     * 0xE9 in cp1252) through to_wide would reach Explorer as U+FFFD and
     * open the wrong folder. */
    wchar_t dir[320], win[MAX_PATH], exe[MAX_PATH + 16], cmd[720];
    if (!MultiByteToWideChar(CP_ACP, 0, ss_ui_dir(), -1, dir, 320)) dir[0] = 0;
    if (!ss_ui_ensure_dir()) {
        char u8[640];
        if (!WideCharToMultiByte(CP_UTF8, 0, dir, -1, u8, (int)sizeof u8, NULL, NULL)) u8[0] = 0;
        ss_ui_notify(3000, "Cannot create the save-state folder %s", u8);
        return;
    }
    if (!dir[0]) return;
    UINT n = GetWindowsDirectoryW(win, MAX_PATH);
    if (!n || n >= MAX_PATH) return;
    swprintf(exe, MAX_PATH + 16, L"%ls\\explorer.exe", win);      /* not found via PATH */
    swprintf(cmd, 720, L"\"%ls\" \"%ls\"", exe, dir);
    STARTUPINFOW si;
    PROCESS_INFORMATION pi;
    memset(&si, 0, sizeof si);
    si.cb = sizeof si;
    if (CreateProcessW(exe, cmd, NULL, NULL, FALSE, 0, NULL, NULL, &si, &pi)) {
        CloseHandle(pi.hThread);
        CloseHandle(pi.hProcess);
    }
}

static void popup_menu(HWND h);

static void run_action(HWND h, int a)
{
    if (a >= HK_SAVE_SLOT1 && a < HK_SAVE_SLOT1 + HK_SLOTS) { ss_ui_request_save(a - HK_SAVE_SLOT1 + 1); return; }
    if (a >= HK_LOAD_SLOT1 && a < HK_LOAD_SLOT1 + HK_SLOTS) { ss_ui_request_load(a - HK_LOAD_SLOT1 + 1); return; }
    switch (a) {
    case HK_QUICK_SAVE: ss_ui_request_save(SS_UI_QUICK); break;
    case HK_QUICK_LOAD: ss_ui_request_load(SS_UI_QUICK); break;
    case HK_UNDO_LOAD:  ss_ui_request_undo(); break;
    case HK_FULLSCREEN: if (s_host.toggle_fullscreen) s_host.toggle_fullscreen(h); break;
    case HK_SHOW_FPS:
        if (s_hooks.get_show_fps && s_hooks.set_show_fps) s_hooks.set_show_fps(!s_hooks.get_show_fps());
        else { s_show_fps = !s_show_fps; osd_update(); }
        break;
    case HK_OPTIONS:
        if (s_hooks.open_options) s_hooks.open_options();
        else ss_ui_notify(2500, "Options are not available yet");
        break;
    case HK_MARK: {
        const int n = pi_mark();
        if (n) ss_ui_notify(2500, "Marked #%d in the issues log", n);
        else ss_ui_notify(3500, "The issues log is off (it runs when the game is started without arguments)");
        break;
    }
    case HK_MENU:
        if (GetMenu(h)) DefWindowProcA(h, WM_SYSCOMMAND, SC_KEYMENU, 0);   /* past cellPad's SC_KEYMENU filter */
        else popup_menu(h);
        break;
    default: break;
    }
}

static void run_command(HWND h, int id)
{
    if (id == RSX_WINMENU_ID_OPEN_FOLDER) open_folder();
    else if (id == RSX_WINMENU_ID_EXIT) PostMessageW(h, WM_CLOSE, 0, 0);
    else if (id > RSX_WINMENU_ID_BASE && id < RSX_WINMENU_ID_BASE + HK_COUNT) run_action(h, id - RSX_WINMENU_ID_BASE);
}

/* No menu bar (fullscreen, or menu_bar = 0): the same menus as a popup in
 * the picture's top-left corner. */
static void popup_menu(HWND h)
{
    HMENU pm = CreatePopupMenu();
    if (!pm) return;
    if (add_popups(pm)) {
        int px = 0, py = 0, pw = 0, ph = 0;
        if (s_host.picture_rect) s_host.picture_rect(h, &px, &py, &pw, &ph);
        POINT o = { px + 8, py + 8 };
        ClientToScreen(h, &o);
        SetForegroundWindow(h);
        int id = (int)TrackPopupMenuEx(pm, TPM_RETURNCMD | TPM_LEFTALIGN | TPM_TOPALIGN | TPM_RIGHTBUTTON,
                                       o.x, o.y, h, NULL);
        PostMessageW(h, WM_NULL, 0, 0);
        if (id) run_command(h, id);
    }
    DestroyMenu(pm);                                /* and its four popups */
}

/* ---------------------------------------------------------------------------
 * Window side
 * -----------------------------------------------------------------------*/
void rsx_winmenu_attach(void* hwnd, const rsx_winmenu_host* host, int show_fps)
{
    s_hwnd = (HWND)hwnd;
    if (host) s_host = *host;
    s_show_fps = show_fps ? 1 : 0;
    ss_ui_set_notice_sink(notice_sink, NULL);
    printf("[winmenu] %s; save states in %s (Save / Load menus; keys in input.ini [hotkeys])\n",
           GetMenu(s_hwnd) ? "menu bar on (display.ini menu_bar = 0 hides it)" : "no menu bar",
           ss_ui_dir());
    fflush(stdout);
    if (s_show_fps) osd_update();
}

void rsx_winmenu_set_hooks(const rsx_winmenu_hooks* h)
{
    if (h) s_hooks = *h;
    else memset(&s_hooks, 0, sizeof s_hooks);
    osd_update();
}

int rsx_winmenu_in_menu(void) { return s_in_menu > 0; }

int rsx_winmenu_osd_text(char* buf, int n)
{
    if (buf && n > 0) {
        buf[0] = 0;
        if (s_osd && IsWindowVisible(s_osd) &&
            !WideCharToMultiByte(CP_UTF8, 0, s_osd_text, -1, buf, n, NULL, NULL))
            buf[0] = 0;
    }
    return s_osd && IsWindowVisible(s_osd) ? 1 : 0;
}

void rsx_winmenu_set_fullscreen(void* hwnd, int on)
{
    HWND h = (HWND)hwnd;
    if (!h) return;
    if (on) {
        HMENU m = GetMenu(h);
        if (m) { s_bar = m; SetMenu(h, NULL); }
    } else if (s_bar && !GetMenu(h)) {
        SetMenu(h, s_bar);
    }
}

void rsx_winmenu_fps(double fps)
{
    s_fps = fps;
    if (s_show_fps && !(s_hooks.get_show_fps && s_hooks.set_show_fps)) osd_update();
}

int rsx_winmenu_message(void* hwnd, unsigned int msg, uintptr_t wp, intptr_t lp, intptr_t* result)
{
    HWND h = (HWND)hwnd;
    switch (msg) {
    case WM_KEYDOWN: case WM_SYSKEYDOWN: {
        const int a = cellPad_host_hotkey(msg, wp, lp);
        if (!a) return 0;
        if (!(a & HK_REPEAT)) run_action(h, a);
        *result = 0;
        return 1;
    }
    case WM_COMMAND:
        if (HIWORD(wp) == 0 && lp == 0 && LOWORD(wp) > RSX_WINMENU_ID_BASE &&
            LOWORD(wp) <= RSX_WINMENU_ID_EXIT) {
            run_command(h, (int)LOWORD(wp));
            *result = 0;
            return 1;
        }
        return 0;
    case WM_INITMENUPOPUP:
        if (menu_kind((HMENU)wp) == MK_NONE) return 0;   /* the system menu */
        fill((HMENU)wp);
        *result = 0;
        return 1;
    case WM_ENTERMENULOOP:
        /* The menu loop takes the keyboard, but the pad reads held keys
         * directly: hold game input. Not consumed -- the backend starts its
         * modal timer here, which keeps the frame clock (and the game) going
         * inside the loop. */
        if (s_in_menu++ == 0) cellPad_host_input_hold(1);
        return 0;
    case WM_EXITMENULOOP:
        if (s_in_menu > 0 && --s_in_menu == 0) cellPad_host_input_hold(0);
        return 0;
    case WM_APP_WINMENU:
        if (wp == 1) osd_update();                  /* re-place the box after a size / move */
        else notice_deliver();
        *result = 0;
        return 1;
    case WM_SIZE: case WM_MOVE: case WM_DPICHANGED:
        /* Not consumed: the backend lays the picture out on these. The box
         * follows the new picture rectangle afterwards (posted). */
        if ((s_osd && IsWindowVisible(s_osd)) ||
            (msg == WM_SIZE && wp != SIZE_MINIMIZED && (s_show_fps || s_osd_notice[0])))
            PostMessageW(h, WM_APP_WINMENU, 1, 0);
        return 0;
    case WM_DESTROY:
        ss_ui_set_notice_sink(NULL, NULL);
        if (s_in_menu) { s_in_menu = 0; cellPad_host_input_hold(0); }
        if (s_osd) { DestroyWindow(s_osd); s_osd = NULL; }
        if (s_osd_font) { DeleteObject(s_osd_font); s_osd_font = NULL; }
        s_osd_notice[0] = 0;                        /* nothing carries over to another window */
        s_fps = -1.0;
        if (s_bar && GetMenu(h) != s_bar) DestroyMenu(s_bar);   /* detached (fullscreen): ours to free */
        s_bar = NULL;
        s_hwnd = NULL;
        return 0;
    }
    return 0;
}

#else /* !_WIN32: no window menu */

void* rsx_winmenu_create(void) { return 0; }
void  rsx_winmenu_attach(void* hwnd, const rsx_winmenu_host* host, int show_fps)
{ (void)hwnd; (void)host; (void)show_fps; }
int   rsx_winmenu_message(void* hwnd, unsigned int msg, uintptr_t wp, intptr_t lp, intptr_t* result)
{ (void)hwnd; (void)msg; (void)wp; (void)lp; (void)result; return 0; }
void  rsx_winmenu_set_fullscreen(void* hwnd, int on) { (void)hwnd; (void)on; }
void  rsx_winmenu_fps(double fps) { (void)fps; }
void  rsx_winmenu_set_hooks(const rsx_winmenu_hooks* hooks) { (void)hooks; }
int   rsx_winmenu_in_menu(void) { return 0; }
int   rsx_winmenu_osd_text(char* buf, int n) { if (buf && n > 0) buf[0] = 0; return 0; }

#endif /* _WIN32 */
