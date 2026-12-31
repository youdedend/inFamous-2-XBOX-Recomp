/*
 * ps3recomp - the options overlay: the presenting backend's side
 * (libs/video/ovl.c; public entry points: include/ps3emu/overlay.h).
 *
 * The D3D12 backend calls, all on its window thread (the frame clock / RSX
 * walker thread):
 *   ovl_install          once, after the device exists: registers the
 *                        overlay's settings rows, the controller hook and the
 *                        menu key; creates nothing else
 *   ovl_wndproc          first thing in the window procedure (before cellPad):
 *                        F1, and every key / mouse message while the menu is
 *                        open; 1 = consumed (*result is the return value)
 *   ovl_note_present     right after the game's Present (FPS counter clock)
 *   ovl_backbuffer_*     only for the fallback host (no DirectComposition):
 *                        draws into the game's backbuffer after the frame
 *                        dump copy, before the PRESENT barrier
 *
 * Hosts. A: DirectComposition -- the overlay's own swap chain at the
 * window's client size, on its own queue and thread, composed by DWM above
 * the game's picture; the game's swap chain and its pixels are untouched.
 * B (fallback, or OVL_HOST=backbuffer): the same draw list squeezed into the
 * 1280x720 backbuffer; soft text, and it lands in RSX_CAP backbuffer images
 * while shown (never in CELLMARK_DUMP frames: the copy comes first).
 *
 * Environment: OVL_HOST=auto|dcomp|backbuffer (default auto), OVL_LOG=1
 * (every open / close / host step in the log).
 */
#ifndef PS3RECOMP_OVL_H
#define PS3RECOMP_OVL_H

#ifdef _WIN32
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <windows.h>
#include <d3d12.h>

#ifdef __cplusplus
extern "C" {
#endif

int  ovl_install(ID3D12Device* dev, HWND top);
int  ovl_wndproc(HWND h, UINT msg, WPARAM wp, LPARAM lp, LRESULT* result);
void ovl_note_present(void);
int  ovl_backbuffer_wanted(void);
void ovl_backbuffer_pass(ID3D12GraphicsCommandList* cl, D3D12_CPU_DESCRIPTOR_HANDLE rtv, UINT w, UINT h);
void ovl_shutdown(void);
/* tests: thread state (0 none, 2 running, -1 failed), host (1 composition, 2 backbuffer), DirectComposition
 * objects present, the composition surface's size */
void ovl_test_state(int* thread_state, int* host, int* composed, int* surface_w, int* surface_h);

#ifdef __cplusplus
}
#endif
#endif /* _WIN32 */
#endif /* PS3RECOMP_OVL_H */
