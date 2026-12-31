/*
 * ps3recomp - the game window's menu bar and window hotkeys (Windows)
 *
 *   File   Open Save State Folder | Exit (Alt+F4)
 *   Save   Quick Save (F5) | Slot 1 .. Slot 10, each with its time (Ctrl+F1..F10)
 *   Load   Quick Load (F9) | Slot 1 .. Slot 10, empty slots greyed
 *          (Ctrl+Shift+F1..F10) | Undo Last Load: the moment before the last
 *          load, greyed with nothing to undo (Ctrl+Z)
 *   View   Fullscreen (F11) | Show FPS | Options... (greyed until an overlay
 *          plugs in, rsx_winmenu_set_hooks)
 * The keys are the defaults; input.ini [hotkeys] changes them and the menu
 * shows whatever is bound.
 *
 * A native Win32 menu on the backend's top-level window. Save / load go to
 * runtime/savestate/ss_ui.h, which only QUEUES them for the save-state
 * coordinator (the frame clock's ss_frame_tick): nothing runs in the window
 * procedure. The keys are the input.ini [hotkeys] table (pad_hotkeys.h,
 * owned by cellPad.c); they work without the menu bar too.
 *
 * Window. The window is created with the menu (the client area -- and so
 * the picture -- keeps the size it had without one: the backend adds the
 * menu's height to the frame), the bar is taken off in borderless fullscreen
 * and put back when it ends. display.ini menu_bar = 0 (env RSX_MENU=0): no
 * bar; the hotkeys stay.
 * Keyboard. Alt alone, Alt+letter and F10 do not open the menu (cellPad.c
 * swallows SC_KEYMENU: they are play keys / release the mouse); a click on
 * the bar does, and so does the `menu` hotkey if one is bound (in fullscreen
 * it opens the same menus as a popup in the picture's corner).
 * Game input while a menu is open: none from the keyboard and mouse
 * (cellPad_host_input_hold); the game keeps running (the backend's modal
 * timer drives the frame clock inside the menu loop).
 * Notices ("Saved to slot 3", "Save states are not available yet") and the
 * FPS counter: a small click-through box in the picture's top-left corner --
 * an owned, layered, never-activated popup window drawn with GDI. Chosen over
 * the window title (hidden in borderless fullscreen, rewritten every second
 * with the FPS) and over text drawn by the renderer (no font pipeline yet; it
 * would also land in the frame). It is not part of the game's frame
 * (CELLMARK_DUMP, RSX_CAP and a PrintWindow of the game window never contain
 * it), but a grab of the screen (kbm_inject / checkpoint "shot") does while it
 * shows: only after a save / load request, or with Show FPS on. It shows in
 * borderless fullscreen too. An overlay can take both over
 * (rsx_winmenu_hooks).
 *
 * In the window procedure, call rsx_winmenu_message before
 * cellPad_host_window_message (a hotkey must not be latched as game input);
 * an overlay that owns the keyboard while it is open goes before both.
 * Everything here runs on the window's thread, which is the frame clock / RSX
 * walker thread (rsx_winmenu_fps is called from the present, on it too).
 * Notices may come from any thread: ss_ui_notify posts them to the window.
 */
#ifndef PS3RECOMP_RSX_WINMENU_H
#define PS3RECOMP_RSX_WINMENU_H

#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

/* What the presenting backend provides. HWNDs travel as void*. */
typedef struct rsx_winmenu_host {
    void (*toggle_fullscreen)(void* hwnd);
    int  (*is_fullscreen)(void);
    /* The picture's rectangle in the window's client coordinates. */
    void (*picture_rect)(void* hwnd, int* x, int* y, int* w, int* h);
} rsx_winmenu_host;

/* What an overlay (the options menu) plugs in later; NULL members keep the
 * menu's own behaviour. Called on the window thread.
 * The overlay's own window-procedure hook runs before rsx_winmenu_message,
 * so a key it takes there must match its modifiers exactly: an "F1 with any
 * modifiers" test would eat Ctrl+F1 (save to slot 1) and Ctrl+Shift+F1
 * (load slot 1). Simplest: bind it as the `options` hotkey (input.ini
 * [hotkeys] options = F1) and let open_options be called from here. */
typedef struct rsx_winmenu_hooks {
    void        (*open_options)(void);             /* View > Options...; NULL: greyed */
    const char*   options_keys;                    /* its key for the menu text ("F1"), or NULL */
    int         (*get_show_fps)(void);             /* both set: the overlay draws the FPS */
    void        (*set_show_fps)(int on);
    void        (*notice)(const char* text, unsigned ms);   /* set: the overlay shows notices */
} rsx_winmenu_hooks;

/* The menu bar for CreateWindowEx (an HMENU), or NULL if it cannot be made. */
void* rsx_winmenu_create(void);
/* After the window exists (the menu passed to it or not): hotkey actions,
 * notices, the FPS box. show_fps: display.ini show_fps. */
void  rsx_winmenu_attach(void* hwnd, const rsx_winmenu_host* host, int show_fps);
/* Window procedure hook: non-zero = consumed, *result is the return value. */
int   rsx_winmenu_message(void* hwnd, unsigned int msg, uintptr_t wp, intptr_t lp, intptr_t* result);
/* Borderless fullscreen on (bar off) / off (bar back): the backend calls it
 * after changing the style and before restoring the window placement. */
void  rsx_winmenu_set_fullscreen(void* hwnd, int on);
/* Presented frames per second, about once a second. */
void  rsx_winmenu_fps(double fps);
void  rsx_winmenu_set_hooks(const rsx_winmenu_hooks* hooks);
int   rsx_winmenu_in_menu(void);                   /* a menu loop is running */
/* The notice / FPS box: 1 while it shows, its text (UTF-8) in buf. For tests
 * and diagnostics. */
int   rsx_winmenu_osd_text(char* buf, int n);

/* Command ids: RSX_WINMENU_ID_BASE + HK_* (pad_hotkeys.h) for the actions,
 * and these two. */
#define RSX_WINMENU_ID_BASE        0x5300
#define RSX_WINMENU_ID_OPEN_FOLDER (RSX_WINMENU_ID_BASE + 0x40)
#define RSX_WINMENU_ID_EXIT        (RSX_WINMENU_ID_BASE + 0x41)

#ifdef __cplusplus
}
#endif

#endif /* PS3RECOMP_RSX_WINMENU_H */
