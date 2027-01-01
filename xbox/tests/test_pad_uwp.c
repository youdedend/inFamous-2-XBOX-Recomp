#include "pad_uwp.h"
#include "pad_host.h"
#include "cellPad.h"

#include <stdio.h>
#include <string.h>

static int failures;
#define CHECK(condition, message) do { \
    const int if2_check_ok_ = !!(condition); \
    printf("%s %s\n", if2_check_ok_ ? "PASS" : "FAIL", message); \
    if (!if2_check_ok_) ++failures; \
} while (0)

static int vibration_port = -1;
static int vibration_small = -1;
static int vibration_large = -1;
static void on_vibration(int port, uint8_t small, uint8_t large)
{
    vibration_port = port;
    vibration_small = small;
    vibration_large = large;
}

int main(void)
{
    PadHostPortState state;
    PadUwpReading reading;
    memset(&reading, 0, sizeof reading);

    CHECK(padhost_get(0, &state) == 0 && !state.connected && state.lx == 128 && state.ly == 128,
          "UWP port starts neutral and disconnected");

    reading.connected = 1;
    reading.buttons = CELL_PAD_CTRL_CROSS | CELL_PAD_CTRL_L2;
    reading.lx = 200;
    reading.ly = 55;
    reading.rx = 128;
    reading.ry = 128;
    reading.left_trigger = 173;
    reading.right_trigger = 9;
    const unsigned generation_before = padhost_generation();
    pad_uwp_publish_readings(&reading, 1);
    CHECK(padhost_generation() != generation_before &&
          padhost_get(0, &state) == 1 && state.connected &&
          (state.buttons & CELL_PAD_CTRL_CROSS) && (state.buttons & CELL_PAD_CTRL_L2),
          "Gamepad reading publishes connected digital state");
    CHECK(state.lx == 200 && state.ly == 55 && state.press[PADHOST_PRESS_CROSS] == 255 &&
          state.press[PADHOST_PRESS_L2] == 173 && state.press[PADHOST_PRESS_R2] == 9,
          "axes and analog trigger pressure survive the bridge");
    const uint32_t first_assign = state.assign_seq;

    reading.buttons = CELL_PAD_CTRL_CIRCLE;
    reading.left_trigger = 0;
    pad_uwp_publish_readings(&reading, 1);
    padhost_get(0, &state);
    CHECK(state.assign_seq == first_assign && !(state.buttons & CELL_PAD_CTRL_CROSS) &&
          (state.buttons & CELL_PAD_CTRL_CIRCLE) && state.press[PADHOST_PRESS_L2] == 0,
          "ordinary report changes do not look like hotplug");

    pad_uwp_set_vibration_callback(on_vibration);
    padhost_set_actuator(0, 1, 201);
    CHECK(vibration_port == 0 && vibration_small == 1 && vibration_large == 201,
          "vibration callback is invoked outside the snapshot lock");

    pad_uwp_publish_readings(NULL, 0);
    CHECK(padhost_get(0, &state) == 0 && !state.connected && state.assign_seq != first_assign &&
          state.lx == 128 && state.press[PADHOST_PRESS_CROSS] == 0,
          "empty publication disconnects and neutralizes the port");

    reading.connected = 1;
    pad_uwp_publish_readings(&reading, 1);
    padhost_get(0, &state);
    CHECK(state.connected && state.assign_seq != first_assign,
          "reconnection gets a new assignment generation");

    /* A removed controller leaves a hole; a later controller must not be
     * compacted into the other port's assignment. */
    PadUwpReading pair[2] = { reading, reading };
    pair[0].connected = 1;
    pair[1].connected = 1;
    pad_uwp_publish_readings(pair, 2);
    PadHostPortState other;
    padhost_get(0, &state);
    padhost_get(1, &other);
    const uint32_t pair_assign0 = state.assign_seq;
    const uint32_t pair_assign1 = other.assign_seq;
    pair[0].connected = 0;
    pad_uwp_publish_readings(pair, 2);
    padhost_get(0, &state);
    padhost_get(1, &other);
    CHECK(!state.connected && state.assign_seq != pair_assign0 &&
          other.connected && other.assign_seq == pair_assign1,
          "a gap preserves the other controller's port assignment");
    pad_uwp_publish_readings(NULL, 0);

    /* Replacement between polls must be visible even though connected stays
     * true at this slot. */
    PadUwpReading replacement = reading;
    replacement.connected = 1;
    replacement.assign_seq = 10;
    pad_uwp_publish_readings(&replacement, 1);
    padhost_get(0, &state);
    const uint32_t before_replace = state.assign_seq;
    replacement.assign_seq = before_replace + 1;
    pad_uwp_publish_readings(&replacement, 1);
    padhost_get(0, &state);
    CHECK(state.connected && state.assign_seq == replacement.assign_seq &&
          state.assign_seq != before_replace,
          "an assignment generation detects replacement between polls");
    pad_uwp_publish_readings(NULL, 0);

    pad_uwp_set_vibration_callback(NULL);
    printf("pad_uwp: %s (%d failure(s))\n", failures ? "FAIL" : "OK", failures);
    return failures ? 1 : 0;
}
