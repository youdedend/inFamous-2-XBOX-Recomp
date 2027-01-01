#ifndef IF2_GAMEPAD_BRIDGE_H
#define IF2_GAMEPAD_BRIDGE_H

#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

/* Poll the WinRT Gamepad source, publish snapshots to cellPad, and return the
 * same buttons for the shell's UI router.  deadzone is a percentage. */
uint32_t if2_uwp_poll_gamepads(float deadzone);
void if2_uwp_init_gamepad_bridge(void);
void if2_uwp_shutdown_gamepad_bridge(void);

#ifdef __cplusplus
}
#endif
#endif /* IF2_GAMEPAD_BRIDGE_H */
