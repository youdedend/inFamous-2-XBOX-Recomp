/* cellPad host-manager adapter for Windows.Gaming.Input.Gamepad.
 * The WinRT objects stay in the C++ shell; this file only owns the C snapshot
 * and the small padhost API surface used by cellPad.c. */
#if defined(_WIN32) && defined(PS3RECOMP_UWP) && !defined(WINAPI_FAMILY)
#define WINAPI_FAMILY WINAPI_FAMILY_APP
#endif
#include "pad_uwp.h"
#include "../ps3recomp/libs/input/pad_host.h"
#include "../ps3recomp/libs/input/cellPad.h"

#include <string.h>

#if defined(_WIN32)
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <windows.h>
#if defined(PS3RECOMP_UWP) && \
    (!defined(WINAPI_FAMILY) || !defined(WINAPI_FAMILY_APP) || \
     WINAPI_FAMILY != WINAPI_FAMILY_APP)
#error "UWP gamepad snapshots require the App API family"
#endif
static SRWLOCK s_pad_uwp_lock = SRWLOCK_INIT;
#define PAD_UWP_LOCK() AcquireSRWLockExclusive(&s_pad_uwp_lock)
#define PAD_UWP_UNLOCK() ReleaseSRWLockExclusive(&s_pad_uwp_lock)
#else
#include <pthread.h>
static pthread_mutex_t s_pad_uwp_lock = PTHREAD_MUTEX_INITIALIZER;
#define PAD_UWP_LOCK() pthread_mutex_lock(&s_pad_uwp_lock)
#define PAD_UWP_UNLOCK() pthread_mutex_unlock(&s_pad_uwp_lock)
#endif

static PadHostPortState s_pad_uwp_state[PAD_UWP_MAX_PORTS];
static PadUwpVibrationFn s_pad_uwp_vibration;
static int s_pad_uwp_motors[PAD_UWP_MAX_PORTS][2];
static int s_pad_uwp_ready;
static unsigned s_pad_uwp_generation;

static void pad_uwp_neutral(PadHostPortState* st)
{
    memset(st, 0, sizeof *st);
    st->kind = PADHOST_KIND_XINPUT;
    st->bus = PADHOST_BUS_OTHER;
    st->lx = st->ly = st->rx = st->ry = 128;
    st->sensor_x = PADHOST_SENSOR_NEUTRAL_X;
    st->sensor_y = PADHOST_SENSOR_NEUTRAL_Y;
    st->sensor_z = PADHOST_SENSOR_NEUTRAL_Z;
    st->sensor_g = PADHOST_SENSOR_NEUTRAL_G;
    st->battery = 255;
}

static void pad_uwp_init_state(void)
{
    if (s_pad_uwp_ready) return;
    for (int i = 0; i < PAD_UWP_MAX_PORTS; ++i) pad_uwp_neutral(&s_pad_uwp_state[i]);
    s_pad_uwp_ready = 1;
}

/* Pressure words use the same order as PadHostPortState::press.  WinRT has
 * digital shoulder/face buttons and analog triggers, so manufacture the same
 * pressure view that the desktop XInput backend produces. */
static void pad_uwp_pressure(PadHostPortState* st, const PadUwpReading* r)
{
    static const struct { int index; uint16_t mask; } digital[] = {
        { PADHOST_PRESS_RIGHT, CELL_PAD_CTRL_RIGHT },
        { PADHOST_PRESS_LEFT, CELL_PAD_CTRL_LEFT },
        { PADHOST_PRESS_UP, CELL_PAD_CTRL_UP },
        { PADHOST_PRESS_DOWN, CELL_PAD_CTRL_DOWN },
        { PADHOST_PRESS_TRIANGLE, CELL_PAD_CTRL_TRIANGLE },
        { PADHOST_PRESS_CIRCLE, CELL_PAD_CTRL_CIRCLE },
        { PADHOST_PRESS_CROSS, CELL_PAD_CTRL_CROSS },
        { PADHOST_PRESS_SQUARE, CELL_PAD_CTRL_SQUARE },
        { PADHOST_PRESS_L1, CELL_PAD_CTRL_L1 },
        { PADHOST_PRESS_R1, CELL_PAD_CTRL_R1 },
    };
    memset(st->press, 0, sizeof st->press);
    for (size_t i = 0; i < sizeof digital / sizeof digital[0]; ++i)
        if (r->buttons & digital[i].mask) st->press[digital[i].index] = 255;
    st->press[PADHOST_PRESS_L2] = r->left_trigger;
    st->press[PADHOST_PRESS_R2] = r->right_trigger;
    if (r->buttons & CELL_PAD_CTRL_L2) st->buttons |= (uint16_t)CELL_PAD_CTRL_L2;
    else st->buttons &= (uint16_t)~CELL_PAD_CTRL_L2;
    if (r->buttons & CELL_PAD_CTRL_R2) st->buttons |= (uint16_t)CELL_PAD_CTRL_R2;
    else st->buttons &= (uint16_t)~CELL_PAD_CTRL_R2;
    st->has_pressure = 1;
}

void pad_uwp_publish_readings(const PadUwpReading* readings, uint32_t read_count)
{
    if (read_count > PAD_UWP_MAX_PORTS) read_count = PAD_UWP_MAX_PORTS;
    if (read_count && !readings) read_count = 0;
    PAD_UWP_LOCK();
    pad_uwp_init_state();
    int assignment_changed = 0;
    for (int i = 0; i < PAD_UWP_MAX_PORTS; ++i) {
        PadHostPortState next = s_pad_uwp_state[i];
        const int in_snapshot = (uint32_t)i < read_count;
        const int connected = in_snapshot && readings[i].connected;
        const int was_connected = next.connected != 0;
        const uint32_t reported_assign = in_snapshot ? readings[i].assign_seq : 0;
        const uint32_t old_assign = next.assign_seq;
        const int port_assignment_changed =
            connected != was_connected ||
            ((connected || was_connected) && reported_assign &&
             reported_assign != old_assign);
        if (port_assignment_changed) assignment_changed = 1;
        if (connected) {
            uint32_t assign = old_assign + (was_connected ? 0u : 1u);
            /* A new device can reuse a slot between two polls.  The bridge's
             * generation distinguishes that from an unchanged controller. */
            if (reported_assign && reported_assign != old_assign)
                assign = reported_assign;
            const uint32_t sequence = next.seq + 1;
            pad_uwp_neutral(&next);
            next.connected = 1;
            next.assign_seq = assign;
            next.seq = sequence;
            next.buttons = (uint16_t)readings[i].buttons;
            next.ps = readings[i].ps != 0;
            next.lx = readings[i].lx;
            next.ly = readings[i].ly;
            next.rx = readings[i].rx;
            next.ry = readings[i].ry;
            pad_uwp_pressure(&next, &readings[i]);
        } else {
            uint32_t assign = old_assign + (was_connected ? 1u : 0u);
            if (was_connected && reported_assign && reported_assign != old_assign)
                assign = reported_assign;
            const uint32_t sequence = next.seq + 1;
            pad_uwp_neutral(&next);
            next.assign_seq = assign;
            next.seq = sequence;
        }
        s_pad_uwp_state[i] = next;
    }
    if (assignment_changed) ++s_pad_uwp_generation;
    PAD_UWP_UNLOCK();
}

void pad_uwp_set_vibration_callback(PadUwpVibrationFn callback)
{
    PAD_UWP_LOCK();
    s_pad_uwp_vibration = callback;
    PAD_UWP_UNLOCK();
}

void padhost_init(void)
{
    PAD_UWP_LOCK();
    pad_uwp_init_state();
    PAD_UWP_UNLOCK();
}

void padhost_shutdown(void)
{
    /* The WinRT source is process-lifetime; do not close it from a guest
     * cellPadEnd call.  Motors are explicitly switched off below. */
    for (int i = 0; i < PAD_UWP_MAX_PORTS; ++i) padhost_set_actuator(i, 0, 0);
}

int padhost_get(int port, PadHostPortState* out)
{
    if (!out || port < 0 || port >= PAD_UWP_MAX_PORTS) return 0;
    PAD_UWP_LOCK();
    pad_uwp_init_state();
    *out = s_pad_uwp_state[port];
    const int connected = out->connected;
    PAD_UWP_UNLOCK();
    return connected;
}

unsigned padhost_generation(void)
{
    PAD_UWP_LOCK();
    const unsigned generation = s_pad_uwp_generation;
    PAD_UWP_UNLOCK();
    return generation;
}

void padhost_set_actuator(int port, u8 small_motor, u8 large_motor)
{
    if (port < 0 || port >= PAD_UWP_MAX_PORTS) return;
    PadUwpVibrationFn callback;
    PAD_UWP_LOCK();
    s_pad_uwp_motors[port][0] = small_motor != 0;
    s_pad_uwp_motors[port][1] = large_motor;
    callback = s_pad_uwp_vibration;
    PAD_UWP_UNLOCK();
    /* Never hold the snapshot lock while calling into WinRT. */
    if (callback) callback(port, (uint8_t)(small_motor != 0), large_motor);
}

int padhost_port_describe(int port, char* buf, int n)
{
    if (!buf || n <= 0 || port < 0 || port >= PAD_UWP_MAX_PORTS) return -1;
    PadHostPortState st;
    padhost_get(port, &st);
    if (!st.connected) return 0;
    const char* name = "Xbox Gamepad";
    if ((int)strlen(name) + 1 > n) return -1;
    strcpy(buf, name);
    return 1;
}

/* The desktop configuration parser is deliberately not part of the UWP
 * adapter.  These entry points keep cellPad's host-manager surface linkable;
 * the keyboard/mouse parser is excluded from UWP compilation. */
int padhost_config_set(const char* key, const char* value)
{
    (void)key; (void)value;
    return 0;
}

const char* padhost_config_get(const char* key)
{
    (void)key;
    return NULL;
}

int padhost_config_parse_text(const char* text, int env_style, void (*warn)(const char* msg))
{
    (void)text; (void)env_style; (void)warn;
    return 0;
}
