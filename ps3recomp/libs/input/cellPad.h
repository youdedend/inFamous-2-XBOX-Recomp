/*
 * ps3recomp - cellPad HLE
 *
 * Gamepad input: initialization, reading button/analog state.
 * Backend: pad_host.h on Windows (XInput and HID controllers), SDL2
 * GameController elsewhere.
 */

#ifndef PS3RECOMP_CELL_PAD_H
#define PS3RECOMP_CELL_PAD_H

#include "ps3emu/ps3types.h"
#include "ps3emu/error_codes.h"

#ifdef __cplusplus
extern "C" {
#endif

/* ---------------------------------------------------------------------------
 * Constants
 * -----------------------------------------------------------------------*/

#define CELL_PAD_MAX_PORT_NUM       7
#define CELL_PAD_MAX_CODES          64
#define CELL_MAX_PADS               CELL_PAD_MAX_PORT_NUM

/* Button bitmask constants (digital buttons, in button[2] low word) */
#define CELL_PAD_CTRL_SELECT        (1 << 0)
#define CELL_PAD_CTRL_L3            (1 << 1)
#define CELL_PAD_CTRL_R3            (1 << 2)
#define CELL_PAD_CTRL_START         (1 << 3)
#define CELL_PAD_CTRL_UP            (1 << 4)
#define CELL_PAD_CTRL_RIGHT         (1 << 5)
#define CELL_PAD_CTRL_DOWN          (1 << 6)
#define CELL_PAD_CTRL_LEFT          (1 << 7)
#define CELL_PAD_CTRL_L2            (1 << 8)
#define CELL_PAD_CTRL_R2            (1 << 9)
#define CELL_PAD_CTRL_L1            (1 << 10)
#define CELL_PAD_CTRL_R1            (1 << 11)
#define CELL_PAD_CTRL_TRIANGLE      (1 << 12)
#define CELL_PAD_CTRL_CIRCLE        (1 << 13)
#define CELL_PAD_CTRL_CROSS         (1 << 14)
#define CELL_PAD_CTRL_SQUARE        (1 << 15)

/* PS button (in button[3] high byte) */
#define CELL_PAD_CTRL_PS            (1 << 0)

/* Port setting flags */
#define CELL_PAD_SETTING_PRESS_ON       (1 << 1)
#define CELL_PAD_SETTING_SENSOR_ON      (1 << 2)
#define CELL_PAD_SETTING_PRESS_OFF      0
#define CELL_PAD_SETTING_SENSOR_OFF     0

/* system_info flags (cellPadGetInfo / GetInfo2 / PeriphGetInfo) */
#define CELL_PAD_INFO_INTERCEPTED       (1 << 0)   /* the system (XMB) has the controllers */

/* Port status flags */
#define CELL_PAD_STATUS_DISCONNECTED    0
#define CELL_PAD_STATUS_CONNECTED       1
#define CELL_PAD_STATUS_ASSIGN_CHANGES  2

/* Device type */
#define CELL_PAD_DEV_TYPE_STANDARD      0
#define CELL_PAD_DEV_TYPE_BD_REMOCON    4
#define CELL_PAD_DEV_TYPE_LDD           5

/* Device capability flags */
#define CELL_PAD_CAPABILITY_PS3_CONFORMITY  (1 << 0)
#define CELL_PAD_CAPABILITY_PRESS_MODE      (1 << 1)
#define CELL_PAD_CAPABILITY_SENSOR_MODE     (1 << 2)
#define CELL_PAD_CAPABILITY_HP_ANALOG_STICK (1 << 3)
#define CELL_PAD_CAPABILITY_ACTUATOR        (1 << 4)

/* Standard data lengths */
#define CELL_PAD_LEN_NO_CHANGE          0
#define CELL_PAD_LEN_CHANGE_DEFAULT     8
#define CELL_PAD_LEN_CHANGE_PRESS_ON    24
#define CELL_PAD_LEN_CHANGE_SENSOR_ON   28

/* Pressure-sensitive button offsets in button[] array */
#define CELL_PAD_BTN_OFFSET_DIGITAL1    2
#define CELL_PAD_BTN_OFFSET_DIGITAL2    3
#define CELL_PAD_BTN_OFFSET_ANALOG_RIGHT_X  4
#define CELL_PAD_BTN_OFFSET_ANALOG_RIGHT_Y  5
#define CELL_PAD_BTN_OFFSET_ANALOG_LEFT_X   6
#define CELL_PAD_BTN_OFFSET_ANALOG_LEFT_Y   7
#define CELL_PAD_BTN_OFFSET_PRESS_RIGHT     8
#define CELL_PAD_BTN_OFFSET_PRESS_LEFT      9
#define CELL_PAD_BTN_OFFSET_PRESS_UP        10
#define CELL_PAD_BTN_OFFSET_PRESS_DOWN      11
#define CELL_PAD_BTN_OFFSET_PRESS_TRIANGLE  12
#define CELL_PAD_BTN_OFFSET_PRESS_CIRCLE    13
#define CELL_PAD_BTN_OFFSET_PRESS_CROSS     14
#define CELL_PAD_BTN_OFFSET_PRESS_SQUARE    15
#define CELL_PAD_BTN_OFFSET_PRESS_L1        16
#define CELL_PAD_BTN_OFFSET_PRESS_R1        17
#define CELL_PAD_BTN_OFFSET_PRESS_L2        18
#define CELL_PAD_BTN_OFFSET_PRESS_R2        19
#define CELL_PAD_BTN_OFFSET_SENSOR_X        20
#define CELL_PAD_BTN_OFFSET_SENSOR_Y        21
#define CELL_PAD_BTN_OFFSET_SENSOR_Z        22
#define CELL_PAD_BTN_OFFSET_SENSOR_G        23

/* Actuator (rumble) parameters */
#define CELL_PAD_ACTUATOR_MAX           2
#define CELL_PAD_ACTUATOR_PARAM_SMALL   0
#define CELL_PAD_ACTUATOR_PARAM_LARGE   1

/* ---------------------------------------------------------------------------
 * Structures
 * -----------------------------------------------------------------------*/

/*
 * CellPadData -- returned by cellPadGetData.
 *
 * Layout of the button[] array (each element is u16):
 *   [0] = data length (number of valid entries following)
 *   [1] = reserved
 *   [2] = digital buttons bitmask (CELL_PAD_CTRL_*)
 *   [3] = digital buttons bitmask continued (PS button, etc.)
 *   [4] = right analog stick X (0-255, center=128)
 *   [5] = right analog stick Y (0-255, center=128)
 *   [6] = left  analog stick X (0-255, center=128)
 *   [7] = left  analog stick Y (0-255, center=128)
 *   [8..19] = pressure-sensitive button values (0-255 each)
 *   [20..23] = sensor data (accel X, Y, Z, gyro)
 */
typedef struct CellPadData {
    s32 len;                          /* number of valid button entries */
    u16 button[CELL_PAD_MAX_CODES];   /* button/analog/sensor data */
} CellPadData;

/* Per-port info returned by cellPadGetInfo2 */
typedef struct CellPadInfo2 {
    u32 max_connect;
    u32 now_connect;
    u32 system_info;
    u32 port_status[CELL_PAD_MAX_PORT_NUM];
    u32 port_setting[CELL_PAD_MAX_PORT_NUM];
    u32 device_capability[CELL_PAD_MAX_PORT_NUM];
    u32 device_type[CELL_PAD_MAX_PORT_NUM];
} CellPadInfo2;

/* Peripheral-class view of the ports (cellPadPeriphGetInfo). Extends the
 * CellPadInfo2 field set with the peripheral class (guitar/drums/DJ/...);
 * a normal DUALSHOCK reports pclass_type STANDARD with no profile bits.
 * Layout must match SDK cell/pad/pad_codes.h -- all u32. */
typedef struct CellPadPeriphInfo {
    u32 max_connect;
    u32 now_connect;
    u32 system_info;
    u32 port_status[CELL_PAD_MAX_PORT_NUM];
    u32 port_setting[CELL_PAD_MAX_PORT_NUM];
    u32 device_capability[CELL_PAD_MAX_PORT_NUM];
    u32 device_type[CELL_PAD_MAX_PORT_NUM];
    u32 pclass_type[CELL_PAD_MAX_PORT_NUM];
    u32 pclass_profile[CELL_PAD_MAX_PORT_NUM];
} CellPadPeriphInfo;

/* Peripheral class types (SDK pad_codes.h) */
#define CELL_PAD_PCLASS_TYPE_STANDARD   0

/* Capability info for a specific port */
typedef struct CellPadCapabilityInfo {
    u32 info[CELL_PAD_MAX_CODES];
} CellPadCapabilityInfo;

/* Actuator (vibration) parameter */
typedef struct CellPadActParam {
    u8 motor[CELL_PAD_ACTUATOR_MAX];
} CellPadActParam;

/* ---------------------------------------------------------------------------
 * Functions
 * -----------------------------------------------------------------------*/

/* NID: 0x1CF98800 */
s32 cellPadInit(u32 max_connect);

/* NID: 0x4D9B75D5 */
s32 cellPadEnd(void);

/* NID: 0x8B72CBA1 */
s32 cellPadGetData(u32 port_no, CellPadData* data);

/* NID: 0x8B8013DA */
s32 cellPadGetInfo2(CellPadInfo2* info);
s32 cellPadPeriphGetInfo(CellPadPeriphInfo* info);

/* NID: 0xA703A51D */
s32 cellPadSetPortSetting(u32 port_no, u32 port_setting);
s32 cellPadInfoPressMode(u32 port_no);
s32 cellPadSetPressMode(u32 port_no, u32 mode);

/* NID: 0x578E3C98 */
s32 cellPadGetCapabilityInfo(u32 port_no, CellPadCapabilityInfo* info);

/* NID: 0xBE5C3E81 */
s32 cellPadSetActDirect(u32 port_no, CellPadActParam* param);

/* NID: 0x3733EA3C */
s32 cellPadClearBuf(u32 port_no);

/* Internal: call once per frame to update pad state from host input */
void cellPad_poll(void);

/* Internal: the system intercepts the controllers (options_set_intercepted in
 * include/ps3emu/options.h is the public entry). While on, every port reads
 * neutral -- no buttons, centred sticks, zero pressures, a pad lying still,
 * still connected -- the keyboard/mouse and scripted input included, taps and
 * mouse motion meanwhile are dropped, the motors are off, and a click or the
 * focus does not capture the mouse (a menu needs the cursor); report_flag also
 * sets CELL_PAD_INFO_INTERCEPTED in system_info (PAD_INTERCEPT_FLAG=0 never
 * does: the A/B switch). Off: keys still held stay ignored until released,
 * and the last motor request of each port is sent again. Any thread. */
void cellPad_host_intercept(int on, int report_flag);
int  cellPad_host_intercepted(void);

/* Internal: one live keyboard/mouse setting ("mouse_sensitivity", "1.5"), the
 * input.ini syntax; bindings included. keyboard / mouse / mouse_capture /
 * merge_with_controller are not live (restart). 1 = applied, -1 = bad value. */
int  cellPad_kbm_set(const char* key, const char* value);

/* Internal: the options menu's key is not a game key: removes it (a VK
 * code) from every keyboard binding, logged. Returns how many it was bound to. */
int  cellPad_kbm_unbind_key(int vk);

/* Internal: the system's buttons for an options menu. fn(port, what) runs on
 * the polling (guest) thread: what = 1 the PS / Guide / Home button went
 * down, 2 the menu combination (buttons, CELL_PAD_CTRL_* bits; 0 = none) has
 * been held hold_ms. While the combination is down its buttons are kept from
 * the title. Keep fn short: post, do not wait. */
void cellPad_host_set_system_hook(void (*fn)(int port, int what));
void cellPad_host_set_menu_combo(unsigned buttons, unsigned hold_ms);

/* Internal (window thread): the mouse released for a menu -- the cursor shows
 * and is free; returns 1 if it was captured -- and captured again after it
 * (only while the window is in front; a held button is swallowed as on a
 * capturing click). */
int  cellPad_host_mouse_release(void);
void cellPad_host_mouse_capture(void* hwnd);

#if defined(_WIN32) && !defined(PS3RECOMP_UWP)
/* Internal: keyboard + mouse input (cellPad.c, mapping in pad_kbm.h).
 * The presenting backend calls cellPad_host_window_created() once its window
 * exists (loads the bindings and starts the raw mouse input thread; call it
 * on the window's own thread) and offers every message to
 * cellPad_host_window_message() first: non-zero means it was consumed and
 * *result is the window procedure's return value. Handles capture on click,
 * release on Alt/F10/focus loss/close, the hidden and clipped cursor, key
 * press latching, and keeps Alt/F10 from entering menu mode.
 * The arguments are HWND, UINT, WPARAM, LPARAM and LRESULT*. */
void cellPad_host_window_created(void* hwnd);
int  cellPad_host_window_message(void* hwnd, unsigned int msg, uintptr_t wp, intptr_t lp,
                                 intptr_t* result);

/* Window hotkeys (input.ini [hotkeys], ids in pad_hotkeys.h). For a
 * WM_KEYDOWN / WM_SYSKEYDOWN: the HK_* action its key and modifiers are
 * bound to, or'ed with HK_REPEAT for an auto-repeat, or 0. A match (not a
 * repeat) also keeps its keys from the game until they are released. Call it
 * before cellPad_host_window_message and do not pass a matched message on. */
int  cellPad_host_hotkey(unsigned int msg, uintptr_t wp, intptr_t lp);
/* An action's first key combination as text ("Shift+F1"); 0 and "" when
 * it has none. For menu labels. */
int  cellPad_host_hotkey_text(int action, char* buf, int n);
/* Keyboard/mouse game input neutral while a window menu is open (nested
 * on/off; on releases a captured mouse). Keys still held at the last off are
 * ignored until released. Physical controllers are not affected. Window
 * thread. */
void cellPad_host_input_hold(int on);
int  cellPad_host_input_held(void);
#endif

/* Returns 1 when port 0 requests an instant cutscene/Bink skip:
 * either L1+R1+START pressed together, or START held continuously for >= 500ms. */
int  cellPad_host_skip_requested(void);

#ifdef __cplusplus
}
#endif

#endif /* PS3RECOMP_CELL_PAD_H */
