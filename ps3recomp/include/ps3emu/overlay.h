/*
 * ps3recomp - the in-game options overlay: public entry points
 * (libs/video/ovl.c; the presenting backend's side is libs/video/ovl.h).
 *
 * The overlay is a menu drawn over the game window -- tabs of settings from
 * the settings store (include/ps3emu/options.h), sliders, toggles, choice
 * lists, tooltips, RESTART / ENV badges, controller hints -- plus an optional
 * FPS counter and short notices. It is opened with F1 (no modifier), the PS /
 * Guide / Home button, holding L3+R3 for half a second (menu_pad_combo), or
 * ovl_open_options(). While it is open the game gets no pad, keyboard or mouse
 * input, the mouse is free, the motors are off, and the game is paused the
 * way a PS3's XMB pauses it (options_set_intercepted; pause_mode = off keeps
 * it running). F11 / Alt+Enter keep working.
 *
 * Nothing of it exists until it is first shown: no thread, no swap chain, no
 * DirectComposition objects (a run that never opens it draws exactly what it
 * drew before).
 *
 * Window menu bar (libs/video/rsx_winmenu.h, where present): plug these in as
 *   rsx_winmenu_hooks h = { ovl_open_options, "F1", ovl_get_show_fps,
 *                           ovl_set_show_fps, ovl_notice };
 *   rsx_winmenu_set_hooks(&h);
 *
 * Screen grabs. The overlay is composed by DWM, so a grab of the SCREEN
 * (tools\kbm_inject.ps1 "shot", the checkpoint READY / AutoSnap screenshots)
 * would contain it; frame dumps (CELLMARK_DUMP, RSX_CAP) never do. A grabber
 * in this process brackets its grab with ovl_capture_begin / _end; one in
 * another process sends the window the registered message
 * OVL_CAPTURE_MESSAGE (wParam 1 = hide and wait, 0 = show again; the reply is
 * 1 when something was hidden) -- kbm_inject.ps1 does, unless -WithOverlay.
 */
#ifndef PS3EMU_OVERLAY_H
#define PS3EMU_OVERLAY_H

#ifdef __cplusplus
extern "C" {
#endif

#define OVL_CAPTURE_MESSAGE "ps3recomp_overlay_capture"

/* Open the options menu (any thread; the menu bar's View > Options...). */
void ovl_open_options(void);
/* Open or close it (any thread). */
void ovl_toggle_options(void);
/* 1 while the menu is open. */
int  ovl_options_open(void);

/* The FPS counter (the store's fps_counter row; saved like any setting). */
int  ovl_get_show_fps(void);
void ovl_set_show_fps(int on);

/* A short notice ("Saved to slot 3"), shown for ms milliseconds. Any thread. */
void ovl_notice(const char* utf8, unsigned ms);

/* Hide everything the overlay shows, and wait (at most timeout_ms) until the
 * desktop no longer shows it; returns 1 if something was hidden. Pairs with
 * ovl_capture_end, which shows it again. Any thread except the overlay's own;
 * nests. */
int  ovl_capture_begin(unsigned timeout_ms);
void ovl_capture_end(void);

#ifdef __cplusplus
}
#endif
#endif /* PS3EMU_OVERLAY_H */
