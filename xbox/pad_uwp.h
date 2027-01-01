/* WinRT Gamepad -> cellPad's host-port contract.
 * This header is intentionally C and has no Windows/WinRT dependency. */
#ifndef IF2_PAD_UWP_H
#define IF2_PAD_UWP_H

#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

#define PAD_UWP_MAX_PORTS 7
#define PAD_UWP_PRESS_COUNT 12

/* buttons uses the CELL_PAD_CTRL_* bits.  Axes and triggers use the PS3
 * byte convention (128 centre, 0..255 range); the WinRT adapter performs the
 * conversion before calling publish. */
typedef struct PadUwpReading {
    uint32_t buttons;
    uint8_t connected;
    uint8_t ps;
    uint8_t lx, ly, rx, ry;
    uint8_t left_trigger, right_trigger;
    /* Nonzero only for the WinRT bridge's hotplug generation.  Zero retains
     * the legacy connection-transition behavior for other host publishers. */
    uint32_t assign_seq;
} PadUwpReading;

typedef void (*PadUwpVibrationFn)(int port, uint8_t small_motor, uint8_t large_motor);

/* Replace all seven port snapshots in one critical section.  read_count may
 * be smaller than seven; the remaining ports become disconnected. */
void pad_uwp_publish_readings(const PadUwpReading* readings, uint32_t read_count);
void pad_uwp_set_vibration_callback(PadUwpVibrationFn callback);

#ifdef __cplusplus
}
#endif
#endif /* IF2_PAD_UWP_H */
