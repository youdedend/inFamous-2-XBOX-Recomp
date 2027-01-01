/*
 * ps3recomp - D3D12 RSX Backend
 *
 * Translates RSX GPU commands to Direct3D 12 rendering.
 * Implements the rsx_backend callback interface.
 *
 * Architecture:
 *   rsx_commands.c (state tracking) → rsx_backend callbacks → this file
 *                                                               ↓
 *                                                         D3D12 device
 *                                                         swap chain
 *                                                         command lists
 *                                                         pipeline states
 *
 * Current scope (Phase 1):
 *   - Device/swap chain creation
 *   - Clear to RSX clear color
 *   - Present with vsync
 *   - Basic triangle rendering (vertex position + color)
 *
 * Future phases:
 *   - Texture upload and sampling
 *   - RSX vertex/fragment program → HLSL translation
 *   - Framebuffer resolve and display buffer management
 *   - Depth/stencil buffer creation
 */

#ifndef PS3RECOMP_RSX_D3D12_BACKEND_H
#define PS3RECOMP_RSX_D3D12_BACKEND_H

#include "rsx_commands.h"

#ifdef __cplusplus
extern "C" {
#endif

/* Initialize the D3D12 backend.
 * Creates a Win32 window, D3D12 device, swap chain, and registers
 * as the active rsx_backend.
 * Returns 0 on success, -1 on failure. */
int rsx_d3d12_backend_init(u32 width, u32 height, const char* title);

/* UWP: hand the shell's CoreWindow (an IUnknown pointer) to the backend.
 * The shell calls this on its UI thread before starting the frame clock. */
void rsx_d3d12_backend_set_core_window(void* core_window);
/* Ask the frame clock to stop after XboxShell receives a CoreWindow close. */
void rsx_d3d12_backend_request_quit(void);

/* Shut down the D3D12 backend and release all resources. */
void rsx_d3d12_backend_shutdown(void);

/* Process Win32 messages. Returns 0 normally, -1 if window closed. */
int rsx_d3d12_backend_pump_messages(void);

/* Force a present (useful for debugging). */
void rsx_d3d12_backend_present(void);

/* While the window is in a modal loop (a border or the title bar being
 * dragged, the system menu open) DispatchMessage does not return to the
 * caller of rsx_d3d12_backend_pump_messages; `tick` is then called from a
 * window timer (about every 10 ms) inside that loop, on the same thread, so
 * the host's frame clock can keep running. It must not pump messages
 * itself. NULL (the default): the game pauses until the loop ends. Window
 * size, aspect and fullscreen settings: rsx_display.h. */
void rsx_d3d12_backend_set_modal_tick(void (*tick)(void));

/* Save states (runtime/savestate/ss_core.h, ss_host_ops.gpu_idle): with the
 * guest stopped and the FIFO drained, deliver the pending reports, execute
 * the recorded batch without presenting and wait for the GPU, so the guest
 * memory a capture reads holds every GPU result. Call on the frame-clock
 * (walker) thread. Returns 1 if it did, 0 with no device. */
int rsx_d3d12_backend_ss_quiesce(void);

/* Save states (M4c, a LOAD's teardown; ss_host_ops.gpu_reset): with every
 * guest thread gone and the GPU idle, drop the renderer's caches derived from
 * guest memory (offscreen-RT and zeta pools, texture and vertex caches, the
 * display redirect, the present gate's reference); keep the device, queues,
 * swap chain, heaps and the shader / PSO caches. Frame-clock thread. Returns
 * 1 if it ran, 0 with no device. */
int rsx_d3d12_backend_ss_reset(void);
/* 1 while the window runs a modal loop (a drag, a menu). */
int rsx_d3d12_backend_in_modal(void);
/* Save-state thumbnails (M5): at the next presented frame, read it back (as
 * the player sees it), box-downscale it to max_w wide at its aspect and call
 * cb(rgba, w, h, stride, user) on the frame-clock thread. 1 = armed (a
 * second call replaces the first), 0 = no device. Call on the frame-clock
 * thread. */
int rsx_d3d12_backend_grab_frame(int max_w, void (*cb)(const unsigned char* rgba, int w, int h, int stride,
                                                       void* user), void* user);

#ifdef __cplusplus
}
#endif
#endif
