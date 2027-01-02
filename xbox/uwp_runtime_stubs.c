/*
 * uwp_runtime_stubs.c -- minimal link-time stubs for desktop-excluded
 * overlay / Win32 menu / desktop HID symbols when building ps3recomp_runtime
 * with PS3RECOMP_UWP=ON.
 */
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

void rsx_winmenu_init(void* hwnd) { (void)hwnd; }
void rsx_winmenu_shutdown(void) {}
int  rsx_winmenu_handle_command(uint32_t cmd_id) { (void)cmd_id; return 0; }

void ps3_sampler_start(void) {}
void cellPad_host_window_created(void* hwnd) { (void)hwnd; }
void cellPad_host_hotkey(int id, void (*fn)(void*), void* user) {
    (void)id; (void)fn; (void)user;
}
const char* cellPad_host_hotkey_text(int id) { (void)id; return ""; }
void cellPad_host_input_hold(int on) { (void)on; }
int  cellPad_host_input_held(void) { return 0; }
int  cellPad_host_window_message(void* hwnd, unsigned msg, uintptr_t wp, intptr_t lp, intptr_t* out) {
    (void)hwnd; (void)msg; (void)wp; (void)lp; (void)out;
    return 0;
}
int  ovl_menu_env_now(void* e) { (void)e; return 0; }

#ifdef __cplusplus
}
#endif
