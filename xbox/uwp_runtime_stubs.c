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

#ifdef __cplusplus
}
#endif
