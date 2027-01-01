#if defined(_WIN32) && defined(PS3RECOMP_UWP) && !defined(WINAPI_FAMILY)
#define WINAPI_FAMILY WINAPI_FAMILY_APP
#endif
#include "if2_gamepad_bridge.h"
#include "if2_gamepad_math.h"

#include <winrt/Windows.Foundation.Collections.h>
#include <winrt/Windows.Gaming.Input.h>

#include <algorithm>
#include <array>
#include <cmath>
#include <cstdint>
#include <mutex>
#include <optional>
#include <vector>

#include "../ps3recomp/libs/input/cellPad.h"
#include "pad_uwp.h"
#include "ui/ui_model.h"

namespace {

using winrt::Windows::Gaming::Input::Gamepad;
using winrt::Windows::Gaming::Input::GamepadButtons;
using winrt::Windows::Gaming::Input::GamepadReading;
using winrt::Windows::Gaming::Input::GamepadVibration;
using winrt::Windows::Foundation::IInspectable;

using if2_gamepad_math::AxisToPs3;
using if2_gamepad_math::TriggerToByte;

uint32_t ToPs3Buttons(uint32_t buttons)
{
    uint32_t result = 0;
    const auto has = [&](GamepadButtons button) {
        return (buttons & (uint32_t)button) != 0;
    };
    if (has(GamepadButtons::A)) result |= CELL_PAD_CTRL_CROSS;
    if (has(GamepadButtons::B)) result |= CELL_PAD_CTRL_CIRCLE;
    if (has(GamepadButtons::X)) result |= CELL_PAD_CTRL_SQUARE;
    if (has(GamepadButtons::Y)) result |= CELL_PAD_CTRL_TRIANGLE;
    if (has(GamepadButtons::View)) result |= CELL_PAD_CTRL_SELECT;
    if (has(GamepadButtons::Menu)) result |= CELL_PAD_CTRL_START;
    if (has(GamepadButtons::LeftShoulder)) result |= CELL_PAD_CTRL_L1;
    if (has(GamepadButtons::RightShoulder)) result |= CELL_PAD_CTRL_R1;
    if (has(GamepadButtons::LeftThumbstick)) result |= CELL_PAD_CTRL_L3;
    if (has(GamepadButtons::RightThumbstick)) result |= CELL_PAD_CTRL_R3;
    if (has(GamepadButtons::DPadUp)) result |= CELL_PAD_CTRL_UP;
    if (has(GamepadButtons::DPadDown)) result |= CELL_PAD_CTRL_DOWN;
    if (has(GamepadButtons::DPadLeft)) result |= CELL_PAD_CTRL_LEFT;
    if (has(GamepadButtons::DPadRight)) result |= CELL_PAD_CTRL_RIGHT;
    return result;
}

uint32_t ToUiButtons(uint32_t buttons, float deadzone, const GamepadReading& reading)
{
    uint32_t result = 0;
    const auto has = [&](GamepadButtons button) {
        return (buttons & (uint32_t)button) != 0;
    };
    if (has(GamepadButtons::A)) result |= xbox::ui::kBtnA;
    if (has(GamepadButtons::B)) result |= xbox::ui::kBtnB;
    if (has(GamepadButtons::X)) result |= xbox::ui::kBtnX;
    if (has(GamepadButtons::Y)) result |= xbox::ui::kBtnY;
    if (has(GamepadButtons::View)) result |= xbox::ui::kBtnView;
    if (has(GamepadButtons::Menu)) result |= xbox::ui::kBtnMenu;
    if (has(GamepadButtons::LeftShoulder)) result |= xbox::ui::kBtnLB;
    if (has(GamepadButtons::RightShoulder)) result |= xbox::ui::kBtnRB;
    if (has(GamepadButtons::DPadUp)) result |= xbox::ui::kBtnUp;
    if (has(GamepadButtons::DPadDown)) result |= xbox::ui::kBtnDown;
    if (has(GamepadButtons::DPadLeft)) result |= xbox::ui::kBtnLeft;
    if (has(GamepadButtons::DPadRight)) result |= xbox::ui::kBtnRight;
    result |= xbox::ui::StickToMask((float)reading.LeftThumbstickX,
                                    (float)reading.LeftThumbstickY, deadzone);
    result |= xbox::ui::StickToMask((float)reading.RightThumbstickX,
                                    (float)reading.RightThumbstickY, deadzone);
    return result;
}

/* Gamepad::Gamepads() is an enumeration API, not a per-frame polling API.
 * Keep the objects in an event-maintained cache; only GetCurrentReading is
 * called for each cached object.  The control mutex also makes initialization
 * and teardown mutually exclusive when the shell and a guest thread overlap. */
using PadSlot = std::optional<Gamepad>;
using PadSlots = std::array<PadSlot, PAD_UWP_MAX_PORTS>;
using PadAssignments = std::array<uint32_t, PAD_UWP_MAX_PORTS>;
struct PadSnapshot {
    PadSlots slots;
    PadAssignments assignments;
};

std::mutex g_pad_control_mutex;
std::mutex g_pad_mutex;
/* A slot is a PS3 port, not a position in a compacted enumeration.  Keeping
 * empty slots preserves assignments when a controller is removed. */
PadSlots g_pads;
PadAssignments g_pad_assign_seq{};
winrt::event_token g_pad_added{};
winrt::event_token g_pad_removed{};
bool g_cache_started = false;
bool g_cache_accepting = false;

void bump_gamepad_assignment_locked(size_t slot)
{
    const uint32_t next = g_pad_assign_seq[slot] + 1;
    g_pad_assign_seq[slot] = next ? next : 1;
}

void reset_gamepad_slots_locked()
{
    for (size_t i = 0; i < g_pads.size(); ++i) {
        if (g_pads[i]) {
            g_pads[i].reset();
            bump_gamepad_assignment_locked(i);
        }
    }
}

int find_gamepad_locked(Gamepad const& pad)
{
    for (size_t i = 0; i < g_pads.size(); ++i)
        if (g_pads[i] && *g_pads[i] == pad) return (int)i;
    return -1;
}

int first_empty_gamepad_locked()
{
    for (size_t i = 0; i < g_pads.size(); ++i)
        if (!g_pads[i]) return (int)i;
    return -1;
}

PadSnapshot cached_pad_snapshot()
{
    std::lock_guard<std::mutex> lock(g_pad_mutex);
    PadSnapshot snapshot;
    snapshot.slots = g_pads;
    snapshot.assignments = g_pad_assign_seq;
    return snapshot;
}

void ensure_gamepad_cache()
{
    std::lock_guard<std::mutex> control(g_pad_control_mutex);
    {
        std::lock_guard<std::mutex> lock(g_pad_mutex);
        if (g_cache_started) return;
        g_cache_started = true;
        g_cache_accepting = true;
    }

    winrt::event_token added{};
    winrt::event_token removed{};
    bool have_added = false;
    bool have_removed = false;
    try {
        added = Gamepad::GamepadAdded([](IInspectable const&, Gamepad const& pad) {
            std::lock_guard<std::mutex> lock(g_pad_mutex);
            if (!g_cache_accepting || find_gamepad_locked(pad) >= 0) return;
            const int slot = first_empty_gamepad_locked();
            if (slot >= 0) {
                g_pads[(size_t)slot] = pad;
                bump_gamepad_assignment_locked((size_t)slot);
            }
        });
        have_added = true;
        removed = Gamepad::GamepadRemoved([](IInspectable const&, Gamepad const& pad) {
            std::lock_guard<std::mutex> lock(g_pad_mutex);
            if (!g_cache_accepting) return;
            const int slot = find_gamepad_locked(pad);
            if (slot >= 0) {
                g_pads[(size_t)slot].reset();
                bump_gamepad_assignment_locked((size_t)slot);
            }
        });
        have_removed = true;

        const auto initial = Gamepad::Gamepads();
        std::vector<Gamepad> initial_pads;
        for (uint32_t i = 0; i < initial.Size(); ++i)
            initial_pads.push_back(initial.GetAt(i));
        std::lock_guard<std::mutex> lock(g_pad_mutex);
        if (!g_cache_accepting) return;
        for (auto const& pad : initial_pads) {
            if (find_gamepad_locked(pad) < 0) {
                const int slot = first_empty_gamepad_locked();
                if (slot >= 0) {
                    g_pads[(size_t)slot] = pad;
                    bump_gamepad_assignment_locked((size_t)slot);
                }
            }
        }
        g_pad_added = added;
        g_pad_removed = removed;
    } catch (...) {
        /* Registration can fail after only one event was installed.  Revoke
         * exactly what was installed and allow a later poll to retry. */
        try { if (have_added) Gamepad::GamepadAdded(added); } catch (...) {}
        try { if (have_removed) Gamepad::GamepadRemoved(removed); } catch (...) {}
        std::lock_guard<std::mutex> lock(g_pad_mutex);
        g_cache_started = false;
        g_cache_accepting = false;
        reset_gamepad_slots_locked();
        g_pad_added = {};
        g_pad_removed = {};
    }
}

void shutdown_gamepad_cache()
{
    std::lock_guard<std::mutex> control(g_pad_control_mutex);
    winrt::event_token added{};
    winrt::event_token removed{};
    {
        std::lock_guard<std::mutex> lock(g_pad_mutex);
        added = g_pad_added;
        removed = g_pad_removed;
        g_cache_accepting = false;
        g_cache_started = false;
        reset_gamepad_slots_locked();
        g_pad_added = {};
        g_pad_removed = {};
    }
    try { if (added) Gamepad::GamepadAdded(added); } catch (...) {}
    try { if (removed) Gamepad::GamepadRemoved(removed); } catch (...) {}
}

void Vibration(int port, uint8_t small_motor, uint8_t large_motor)
{
    try {
        const auto snapshot = cached_pad_snapshot();
        const auto& pads = snapshot.slots;
        if ((uint32_t)port >= pads.size() || !pads[(size_t)port]) return;
        GamepadVibration vibration{};
        vibration.LeftMotor = (double)small_motor / 255.0;
        vibration.RightMotor = (double)large_motor / 255.0;
        pads[(size_t)port]->Vibration(vibration);
    } catch (...) {
        /* A disconnect during vibration is an input hotplug, not a fatal
         * guest-thread error.  The next poll publishes the disconnected pad. */
    }
}

} // namespace

extern "C" void if2_uwp_init_gamepad_bridge(void)
{
    pad_uwp_set_vibration_callback(Vibration);
    ensure_gamepad_cache();
}

extern "C" void if2_uwp_shutdown_gamepad_bridge(void)
{
    pad_uwp_set_vibration_callback(nullptr);
    shutdown_gamepad_cache();
    pad_uwp_publish_readings(nullptr, 0);
}

extern "C" uint32_t if2_uwp_poll_gamepads(float deadzone)
{
    ensure_gamepad_cache();
    PadUwpReading readings[PAD_UWP_MAX_PORTS]{};
    uint32_t ui = 0;
    try {
        const auto snapshot = cached_pad_snapshot();
        const auto& pads = snapshot.slots;
        const uint32_t count = (uint32_t)pads.size();
        for (uint32_t i = 0; i < count; ++i) {
            readings[i].assign_seq = snapshot.assignments[i];
            if (!pads[i]) continue;
            const GamepadReading reading = pads[i]->GetCurrentReading();
            const uint32_t buttons = (uint32_t)reading.Buttons;
            readings[i].connected = 1;
            readings[i].buttons = ToPs3Buttons(buttons);
            readings[i].lx = AxisToPs3(reading.LeftThumbstickX, false);
            readings[i].ly = AxisToPs3(reading.LeftThumbstickY, true);
            readings[i].rx = AxisToPs3(reading.RightThumbstickX, false);
            readings[i].ry = AxisToPs3(reading.RightThumbstickY, true);
            readings[i].left_trigger = TriggerToByte(reading.LeftTrigger);
            readings[i].right_trigger = TriggerToByte(reading.RightTrigger);
            /* Match the desktop backend's small digital-trigger threshold;
             * the analog pressure bytes above remain unthresholded. */
            if (reading.LeftTrigger > 0.12) readings[i].buttons |= CELL_PAD_CTRL_L2;
            if (reading.RightTrigger > 0.12) readings[i].buttons |= CELL_PAD_CTRL_R2;
            ui |= ToUiButtons(buttons, deadzone, reading);
        }
        pad_uwp_publish_readings(readings, count);
    } catch (...) {
        /* Do not leave the last controller held if reading fails. */
        pad_uwp_publish_readings(nullptr, 0);
    }
    return ui;
}
