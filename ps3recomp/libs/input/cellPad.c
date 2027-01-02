/*
 * ps3recomp - cellPad HLE implementation
 *
 * Reads real gamepad input from the host and translates to PS3 pad format.
 *
 * Backend selection:
 *   - Desktop Windows default: the host controller manager (pad_host.h, no
 *     extra dependencies): XInput pads plus DualShock 3/4, DualSense, Switch
 *     Pro and other HID gamepads over USB and Bluetooth, on all 7 ports, with
 *     hotplug. Xbox UWP uses the WinRT Gamepad publisher in xbox/pad_uwp.c.
 *   - Everywhere else / if PS3RECOMP_PAD_USE_SDL2 is defined: SDL2 GameController
 *
 * Define PS3RECOMP_PAD_USE_SDL2 to force SDL2 backend on Windows.
 */

#include <time.h>
#include "cellPad.h"
#include "pad_host.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <math.h>
#include "../../runtime/platform/win32_compat.h"   /* GetTickCount64 on POSIX */
#include "../../runtime/ppu/ppu_memory.h"   /* GUEST_PTR, vm_write*: guest EA -> host */
#include "ps3emu/options.h"                 /* options.ini input sections, live settings */
#include "../../runtime/savestate/ss_state.h"   /* field lists: this file's part of PAD_ */

/* ---------------------------------------------------------------------------
 * Backend selection
 * -----------------------------------------------------------------------*/

#if defined(PS3RECOMP_UWP)
  /* The C++ shell publishes Windows.Gaming.Input snapshots.  Do not let a
   * desktop SDL/XInput/HID choice pull those backends into AppContainer. */
  #define PAD_BACKEND_SDL2  0
  #define PAD_BACKEND_HOST  1
#elif defined(PS3RECOMP_PAD_USE_SDL2)
  #define PAD_BACKEND_SDL2  1
  #define PAD_BACKEND_HOST  0
#elif defined(_WIN32)
  #define PAD_BACKEND_SDL2  0
  #define PAD_BACKEND_HOST  1
#else
  #define PAD_BACKEND_SDL2  1
  #define PAD_BACKEND_HOST  0
#endif

#if PAD_BACKEND_HOST && defined(_WIN32)
  #ifndef WIN32_LEAN_AND_MEAN
    #define WIN32_LEAN_AND_MEAN
  #endif
  #include <windows.h>
#endif

#if PAD_BACKEND_SDL2
  #include <SDL2/SDL.h>
#endif

/* ---------------------------------------------------------------------------
 * Internal state
 * -----------------------------------------------------------------------*/

#define PAD_MAX_HOST_PORTS  CELL_PAD_MAX_PORT_NUM   /* all 7 PS3 ports */
/* Only desktop Win32 owns a window procedure, raw input, or GetAsyncKeyState.
 * UWP gets those inputs through Windows.Gaming.Input/CoreWindow instead. */
#if defined(_WIN32) && !defined(PS3RECOMP_UWP)
#define PAD_DESKTOP_WIN32 1
#else
#define PAD_DESKTOP_WIN32 0
#endif

typedef struct {
    int  connected;
    u16  buttons;           /* CELL_PAD_CTRL_* bitmask */
    u8   analog_lx;         /* 0-255, center=128 */
    u8   analog_ly;
    u8   analog_rx;
    u8   analog_ry;
    u8   trigger_l2;        /* 0-255 */
    u8   trigger_r2;        /* 0-255 */
    /* Pressure-sensitive face buttons (0-255) */
    u8   press_right;
    u8   press_left;
    u8   press_up;
    u8   press_down;
    u8   press_triangle;
    u8   press_circle;
    u8   press_cross;
    u8   press_square;
    u8   press_l1;
    u8   press_r1;
    /* SIXAXIS words (10-bit, 512 = zero), from a controller with motion
     * sensors; without one (has_motion 0) a port reads a pad lying still. */
    u16  sensor_x, sensor_y, sensor_z, sensor_g;
    u8   has_motion;
} PadHostState;

static int           s_pad_initialized = 0;
static u32           s_max_connect = 0;
static u32           s_port_setting[CELL_PAD_MAX_PORT_NUM];
static PadHostState  s_host_state[PAD_MAX_HOST_PORTS];
/* Per-port "a report has arrived since your last read" flag; see cellPadGetData. */
static int s_data_fresh[PAD_MAX_HOST_PORTS];
/* Per-port "what is plugged in changed" flag, set by the backend's poll and
 * reported once, as CELL_PAD_STATUS_ASSIGN_CHANGES, by whichever of
 * cellPadGetInfo2 / PeriphGetInfo runs next (as libpad does; cellPadGetInfo
 * consumes it without reporting it, see there). Exchanged, not read-then-
 * cleared: GetInfo2 can run on two guest threads at once. */
static volatile LONG s_assign_changed[PAD_MAX_HOST_PORTS];

static u32 pad_assign_change(u32 port)
{
    if (port >= PAD_MAX_HOST_PORTS || !s_assign_changed[port]) return 0;
    return InterlockedExchange(&s_assign_changed[port], 0) ? CELL_PAD_STATUS_ASSIGN_CHANGES : 0;
}

/* The system intercepting the controllers (cellPad_host_intercept), as a PS3
 * does while its XMB is open: s_icpt makes every port read neutral,
 * s_icpt_flag reports CELL_PAD_INFO_INTERCEPTED in system_info. Titles poll
 * the flag and pause themselves: inFamous 2's main loop (func_0018C2D8, every
 * iteration) reads GetInfo2's system_info bit 0 and on its rising edge sets
 * its game clock's slot-0 rate to 0 (all three time domains stop), on the
 * falling edge back to 1. Both are 0 unless something intercepts. */
static volatile LONG s_icpt, s_icpt_flag;
/* The title's last motor request per port, sent again when the intercept ends. */
static u8            s_act[CELL_PAD_MAX_PORT_NUM][2];
static int           s_act_set[CELL_PAD_MAX_PORT_NUM];

static u32 pad_system_info(void) { return s_icpt_flag ? (u32)CELL_PAD_INFO_INTERCEPTED : 0u; }

/* The system's own buttons (cellPad_host_set_system_hook): the PS / Guide /
 * Home button, and a held combination (menu_combo) that opens the options
 * menu where that button is taken by Steam or the Game Bar. The combination's
 * buttons are kept from the title from the moment they are all down until
 * all of them are up again. s_icpt_hold: buttons held when an intercept
 * ended (the Cross or Circle that closed a menu), kept from the title until
 * released. All of it is per port, applied as the snapshots are copied. */
static void (*volatile s_sys_hook)(int port, int what);
static volatile LONG s_combo_mask, s_combo_ms = 500;
static volatile LONG s_icpt_hold[CELL_PAD_MAX_PORT_NUM];

#if PAD_BACKEND_SDL2
static SDL_GameController* s_sdl_controllers[PAD_MAX_HOST_PORTS];
static int s_sdl_inited = 0;
#endif
/* pad_init_backend ran: the host side -- the controllers, the keyboard/mouse
 * table -- exists. Not the guest's init flag, which a save-state load
 * restores: a load of an initialised state into a session that never ran
 * cellPadInit makes the backend from it (engine design 6.1, rule (b)). */
static int s_pad_backend_up = 0;

/* ---------------------------------------------------------------------------
 * Host snapshot backend: pad_host.h
 *
 * Desktop pad_host_win.c owns XInput/HID controllers on threads of its own;
 * UWP pad_uwp.c owns the WinRT Gamepad snapshots.  Both keep the latest state
 * of each PS3 port in the same snapshot contract.  A poll here only copies
 * snapshots: a guest thread never calls into a driver or waits on a device.
 * -----------------------------------------------------------------------*/

#if PAD_BACKEND_HOST

/* What was on each port at the previous poll, for ASSIGN_CHANGES. assign_seq
 * catches an unplug + replug that both happen between two polls (a loading
 * screen that does not read the pad). s_was_valid = 0: the next poll is the
 * first since cellPadInit, which (as libpad, and RPCS3's connect event per
 * connected pad at Init) flags every port that has a controller. */
static struct { int connected, kind; u16 vid, pid; u32 aseq; } s_was[PAD_MAX_HOST_PORTS];
static volatile int s_was_valid;

/* Clear the buttons in mask from a port's state, pressures included. */
static void pad_host_drop(PadHostState* hs, u16 mask)
{
    hs->buttons &= (u16)~mask;
    if (mask & CELL_PAD_CTRL_RIGHT)    hs->press_right = 0;
    if (mask & CELL_PAD_CTRL_LEFT)     hs->press_left = 0;
    if (mask & CELL_PAD_CTRL_UP)       hs->press_up = 0;
    if (mask & CELL_PAD_CTRL_DOWN)     hs->press_down = 0;
    if (mask & CELL_PAD_CTRL_TRIANGLE) hs->press_triangle = 0;
    if (mask & CELL_PAD_CTRL_CIRCLE)   hs->press_circle = 0;
    if (mask & CELL_PAD_CTRL_CROSS)    hs->press_cross = 0;
    if (mask & CELL_PAD_CTRL_SQUARE)   hs->press_square = 0;
    if (mask & CELL_PAD_CTRL_L1)       hs->press_l1 = 0;
    if (mask & CELL_PAD_CTRL_R1)       hs->press_r1 = 0;
    if (mask & CELL_PAD_CTRL_L2)       hs->trigger_l2 = 0;
    if (mask & CELL_PAD_CTRL_R2)       hs->trigger_r2 = 0;
}

/* The system button's press, the menu combination's hold, and the buttons
 * kept from the title (see s_sys_hook). Guest threads; two may poll at once,
 * so the edges are taken with interlocked exchanges. */
static void pad_host_system_buttons(int i, const PadHostPortState* st, PadHostState* hs)
{
    static volatile LONG ps_prev[CELL_PAD_MAX_PORT_NUM], combo_on[CELL_PAD_MAX_PORT_NUM],
                         combo_fired[CELL_PAD_MAX_PORT_NUM];
    static ULONGLONG combo_t0[CELL_PAD_MAX_PORT_NUM];
    if (i < 0 || i >= CELL_PAD_MAX_PORT_NUM) return;
    void (*hook)(int, int) = s_sys_hook;
    if (st->ps) { if (!InterlockedExchange(&ps_prev[i], 1) && hook) hook(i, 1); }
    else if (ps_prev[i]) InterlockedExchange(&ps_prev[i], 0);
    const u16 cm = (u16)s_combo_mask;
    if (cm && hook && st->connected) {
        if ((st->buttons & cm) == cm) {
            if (!InterlockedExchange(&combo_on[i], 1)) {
                combo_t0[i] = GetTickCount64();
                InterlockedExchange(&combo_fired[i], 0);
            } else if (GetTickCount64() - combo_t0[i] >= (ULONGLONG)s_combo_ms &&
                       !InterlockedExchange(&combo_fired[i], 1)) {
                hook(i, 2);
            }
        }
        if (combo_on[i]) {
            if (!(st->buttons & cm)) InterlockedExchange(&combo_on[i], 0);   /* all up: over */
            else pad_host_drop(hs, cm);
        }
    }
    const LONG hold = s_icpt_hold[i];
    if (hold) {
        const LONG still = hold & (LONG)st->buttons;    /* released ones count again */
        if (still != hold) InterlockedCompareExchange(&s_icpt_hold[i], still, hold);
        if (still) pad_host_drop(hs, (u16)still);
    }
}

/* Player 1's controller on the game window: the window's notice box
 * (runtime/savestate/ss_ui.c, which also logs it), once the window is up and
 * whenever player 1's controller changes or goes -- so "the controller does
 * nothing" has an answer on screen (e.g. which pad the game reads when a
 * remapper adds a virtual one). A change has to hold for 300 ms: a port
 * handed from a virtual copy to the physical pad shows once. A build without
 * ss_ui.c (the cellPad tests) links the empty one below instead. */
void ss_ui_notify(unsigned ms, const char* fmt, ...);
void cellpad_ss_ui_notify_absent(unsigned ms, const char* fmt, ...);
void cellpad_ss_ui_notify_absent(unsigned ms, const char* fmt, ...) { (void)ms; (void)fmt; }
#if defined(_MSC_VER)
#  if defined(_M_IX86)
#    pragma comment(linker, "/alternatename:_ss_ui_notify=_cellpad_ss_ui_notify_absent")
#  else
#    pragma comment(linker, "/alternatename:ss_ui_notify=cellpad_ss_ui_notify_absent")
#  endif
#endif
static volatile LONG s_pad_window_up;         /* cellPad_host_window_created ran: notices are seen */

static void pad_player1_notice(const PadHostPortState* st)
{
    static volatile LONG busy;
    static u32 key_now, key_shown = 0xFFFFFFFFu;
    static unsigned long long since;
    static int had;
    if (InterlockedCompareExchange(&busy, 1, 0) != 0) return;   /* two guest threads polling */
    u32 key = st->connected ? st->assign_seq : 0;               /* assign_seq >= 1 while connected */
    unsigned long long now = GetTickCount64();
    if (key != key_now) { key_now = key; since = now; }
    else if (key != key_shown && now - since >= 300 && s_pad_window_up) {
        char what[96];
        int r = key ? padhost_port_describe(0, what, (int)sizeof what) : 0;
        if (r > 0) {
            ss_ui_notify(5000, "Controller: %s on player 1", what);
            had = 1;
            key_shown = key;
        } else if (r == 0) {
            if (had) ss_ui_notify(4000, "Player 1's controller disconnected");
            had = 0;
            key_shown = key;
        }                                                        /* r < 0: busy, next poll */
    }
    InterlockedExchange(&busy, 0);
}

static void pad_poll_host(void)
{
    int first = !s_was_valid;
    for (int i = 0; i < PAD_MAX_HOST_PORTS; i++) {
        PadHostPortState st;
        PadHostState* hs = &s_host_state[i];
        padhost_get(i, &st);                  /* neutral when nothing is there */
        if (i == 0) pad_player1_notice(&st);
        hs->connected = st.connected;
        hs->buttons   = st.buttons;           /* the PS button (st.ps) is the system's, not the title's */
        hs->analog_lx = st.lx;
        hs->analog_ly = st.ly;
        hs->analog_rx = st.rx;
        hs->analog_ry = st.ry;
        /* press[]: a DUALSHOCK 3's real pressure, a trigger's analog value,
         * 255 for any other button that is down */
        hs->trigger_l2     = st.press[PADHOST_PRESS_L2];
        hs->trigger_r2     = st.press[PADHOST_PRESS_R2];
        hs->press_right    = st.press[PADHOST_PRESS_RIGHT];
        hs->press_left     = st.press[PADHOST_PRESS_LEFT];
        hs->press_up       = st.press[PADHOST_PRESS_UP];
        hs->press_down     = st.press[PADHOST_PRESS_DOWN];
        hs->press_triangle = st.press[PADHOST_PRESS_TRIANGLE];
        hs->press_circle   = st.press[PADHOST_PRESS_CIRCLE];
        hs->press_cross    = st.press[PADHOST_PRESS_CROSS];
        hs->press_square   = st.press[PADHOST_PRESS_SQUARE];
        hs->press_l1       = st.press[PADHOST_PRESS_L1];
        hs->press_r1       = st.press[PADHOST_PRESS_R1];
        hs->has_motion = st.has_motion;
        hs->sensor_x   = st.sensor_x;
        hs->sensor_y   = st.sensor_y;
        hs->sensor_z   = st.sensor_z;
        hs->sensor_g   = st.sensor_g;
        pad_host_system_buttons(i, &st, hs);
        if (first || st.connected != s_was[i].connected || st.kind != s_was[i].kind ||
            st.vid != s_was[i].vid || st.pid != s_was[i].pid || st.assign_seq != s_was[i].aseq) {
            s_was[i].connected = st.connected;
            s_was[i].kind = st.kind;
            s_was[i].vid = st.vid;
            s_was[i].pid = st.pid;
            s_was[i].aseq = st.assign_seq;
            s_assign_changed[i] = first ? (st.connected != 0) : 1;
        }
    }
    s_was_valid = 1;
}

#if PAD_DESKTOP_WIN32
static void kbm_ensure(void);   /* keyboard/mouse part below: loads input.ini */
#endif

static void pad_init_backend(void)
{
#if defined(PS3RECOMP_UWP)
    if (s_pad_backend_up) return;
    InterlockedExchange(&s_pad_window_up, 1); /* the UWP shell has a CoreWindow */
#endif
    /* input.ini first: its [controller] section (backends, deadzone, ...)
     * applies before the first scan. Both are idempotent: an init after
     * cellPadEnd, or after a save-state load made them, opens nothing twice. */
#if PAD_DESKTOP_WIN32
    kbm_ensure();
#endif
    padhost_init();   /* opens the controllers present now, prints the list */
    s_was_valid = 0;  /* report the controllers present now once more */
    s_pad_backend_up = 1;
}

static void pad_shutdown_backend(void)
{
    /* Motors off. The manager keeps running (a title may cellPadInit again);
     * it shuts down at exit, and main.cpp's window-close path calls
     * padhost_shutdown() before its ExitProcess. */
    for (int i = 0; i < PAD_MAX_HOST_PORTS; i++)
        padhost_set_actuator(i, 0, 0);
}

#endif /* PAD_BACKEND_HOST */

/* ---------------------------------------------------------------------------
 * SDL2 backend
 * -----------------------------------------------------------------------*/

#if PAD_BACKEND_SDL2

static u8 pad_sdl_axis_to_u8(int raw)
{
    /* SDL axis: -32768..32767 -> 0..255 with center at 128 */
    int val = ((raw + 32768) * 255) / 65535;
    if (val < 0) val = 0;
    if (val > 255) val = 255;
    return (u8)val;
}

static u8 pad_sdl_trigger_to_u8(int raw)
{
    /* SDL trigger: 0..32767 -> 0..255 */
    int val = (raw * 255) / 32767;
    if (val < 0) val = 0;
    if (val > 255) val = 255;
    return (u8)val;
}

static void pad_poll_sdl2(void)
{
    SDL_GameControllerUpdate();

    for (int i = 0; i < PAD_MAX_HOST_PORTS; i++) {
        if (!s_sdl_controllers[i]) {
            /* Try to open newly connected controllers */
            if (SDL_IsGameController(i)) {
                s_sdl_controllers[i] = SDL_GameControllerOpen(i);
            }
        }

        SDL_GameController* gc = s_sdl_controllers[i];
        if (!gc || !SDL_GameControllerGetAttached(gc)) {
            s_host_state[i].connected = 0;
            if (gc) {
                SDL_GameControllerClose(gc);
                s_sdl_controllers[i] = NULL;
            }
            continue;
        }

        s_host_state[i].connected = 1;

        u16 btns = 0;
        if (SDL_GameControllerGetButton(gc, SDL_CONTROLLER_BUTTON_BACK))          btns |= CELL_PAD_CTRL_SELECT;
        if (SDL_GameControllerGetButton(gc, SDL_CONTROLLER_BUTTON_LEFTSTICK))     btns |= CELL_PAD_CTRL_L3;
        if (SDL_GameControllerGetButton(gc, SDL_CONTROLLER_BUTTON_RIGHTSTICK))    btns |= CELL_PAD_CTRL_R3;
        if (SDL_GameControllerGetButton(gc, SDL_CONTROLLER_BUTTON_START))         btns |= CELL_PAD_CTRL_START;
        if (SDL_GameControllerGetButton(gc, SDL_CONTROLLER_BUTTON_DPAD_UP))       btns |= CELL_PAD_CTRL_UP;
        if (SDL_GameControllerGetButton(gc, SDL_CONTROLLER_BUTTON_DPAD_RIGHT))    btns |= CELL_PAD_CTRL_RIGHT;
        if (SDL_GameControllerGetButton(gc, SDL_CONTROLLER_BUTTON_DPAD_DOWN))     btns |= CELL_PAD_CTRL_DOWN;
        if (SDL_GameControllerGetButton(gc, SDL_CONTROLLER_BUTTON_DPAD_LEFT))     btns |= CELL_PAD_CTRL_LEFT;
        if (SDL_GameControllerGetButton(gc, SDL_CONTROLLER_BUTTON_LEFTSHOULDER))  btns |= CELL_PAD_CTRL_L1;
        if (SDL_GameControllerGetButton(gc, SDL_CONTROLLER_BUTTON_RIGHTSHOULDER)) btns |= CELL_PAD_CTRL_R1;
        if (SDL_GameControllerGetButton(gc, SDL_CONTROLLER_BUTTON_Y))             btns |= CELL_PAD_CTRL_TRIANGLE;
        if (SDL_GameControllerGetButton(gc, SDL_CONTROLLER_BUTTON_B))             btns |= CELL_PAD_CTRL_CIRCLE;
        if (SDL_GameControllerGetButton(gc, SDL_CONTROLLER_BUTTON_A))             btns |= CELL_PAD_CTRL_CROSS;
        if (SDL_GameControllerGetButton(gc, SDL_CONTROLLER_BUTTON_X))             btns |= CELL_PAD_CTRL_SQUARE;

        /* Triggers via axis */
        int lt = SDL_GameControllerGetAxis(gc, SDL_CONTROLLER_AXIS_TRIGGERLEFT);
        int rt = SDL_GameControllerGetAxis(gc, SDL_CONTROLLER_AXIS_TRIGGERRIGHT);
        if (lt > 3000) btns |= CELL_PAD_CTRL_L2;
        if (rt > 3000) btns |= CELL_PAD_CTRL_R2;

        s_host_state[i].buttons = btns;

        /* Analog sticks */
        s_host_state[i].analog_lx = pad_sdl_axis_to_u8(SDL_GameControllerGetAxis(gc, SDL_CONTROLLER_AXIS_LEFTX));
        s_host_state[i].analog_ly = pad_sdl_axis_to_u8(SDL_GameControllerGetAxis(gc, SDL_CONTROLLER_AXIS_LEFTY));
        s_host_state[i].analog_rx = pad_sdl_axis_to_u8(SDL_GameControllerGetAxis(gc, SDL_CONTROLLER_AXIS_RIGHTX));
        s_host_state[i].analog_ry = pad_sdl_axis_to_u8(SDL_GameControllerGetAxis(gc, SDL_CONTROLLER_AXIS_RIGHTY));

        /* Triggers */
        s_host_state[i].trigger_l2 = pad_sdl_trigger_to_u8(lt);
        s_host_state[i].trigger_r2 = pad_sdl_trigger_to_u8(rt);

        /* Pressure: SDL has digital buttons, so 0 or 255 */
        s_host_state[i].press_up       = (btns & CELL_PAD_CTRL_UP)       ? 255 : 0;
        s_host_state[i].press_down     = (btns & CELL_PAD_CTRL_DOWN)     ? 255 : 0;
        s_host_state[i].press_left     = (btns & CELL_PAD_CTRL_LEFT)     ? 255 : 0;
        s_host_state[i].press_right    = (btns & CELL_PAD_CTRL_RIGHT)    ? 255 : 0;
        s_host_state[i].press_triangle = (btns & CELL_PAD_CTRL_TRIANGLE) ? 255 : 0;
        s_host_state[i].press_circle   = (btns & CELL_PAD_CTRL_CIRCLE)   ? 255 : 0;
        s_host_state[i].press_cross    = (btns & CELL_PAD_CTRL_CROSS)    ? 255 : 0;
        s_host_state[i].press_square   = (btns & CELL_PAD_CTRL_SQUARE)   ? 255 : 0;
        s_host_state[i].press_l1       = (btns & CELL_PAD_CTRL_L1)       ? 255 : 0;
        s_host_state[i].press_r1       = (btns & CELL_PAD_CTRL_R1)       ? 255 : 0;
    }
}

static void pad_init_backend(void)
{
    if (s_pad_backend_up) return;   /* open already (a load made it): not twice */
    s_pad_backend_up = 1;
    if (!s_sdl_inited) {
        if (SDL_WasInit(SDL_INIT_GAMECONTROLLER) == 0) {
            SDL_InitSubSystem(SDL_INIT_GAMECONTROLLER);
        }
        s_sdl_inited = 1;
    }
    memset(s_sdl_controllers, 0, sizeof(s_sdl_controllers));

    /* Open any controllers already connected */
    int num = SDL_NumJoysticks();
    for (int i = 0; i < num && i < PAD_MAX_HOST_PORTS; i++) {
        if (SDL_IsGameController(i)) {
            s_sdl_controllers[i] = SDL_GameControllerOpen(i);
        }
    }
}

static void pad_shutdown_backend(void)
{
    for (int i = 0; i < PAD_MAX_HOST_PORTS; i++) {
        if (s_sdl_controllers[i]) {
            SDL_GameControllerClose(s_sdl_controllers[i]);
            s_sdl_controllers[i] = NULL;
        }
    }
    s_pad_backend_up = 0;
}

#endif /* PAD_BACKEND_SDL2 */

/* ---------------------------------------------------------------------------
 * Keyboard + mouse (Windows), port 0
 *
 * Every DUALSHOCK 3 input can be driven from the keyboard and mouse. The
 * mapping (key table, input.ini parser, mouse filter, defaults) is the
 * OS-free pad_kbm.h; this part reads the host:
 *
 *   - keys and mouse buttons with GetAsyncKeyState at each pad report, and
 *     only while a window of THIS process is in the foreground, so typing in
 *     another application never drives the game. A press that starts and
 *     ends between two reports (a quick tap while the game polls the pad at
 *     14-30 fps) is latched by the window procedure (WM_KEYDOWN, mouse button
 *     down) and shows in the next report, so it is never lost. A key already
 *     held when the window gets the focus (the Tab of an Alt+Tab, the Enter
 *     that started the game) is ignored until it is released;
 *   - mouse motion and the wheel as raw input (WM_INPUT: relative counts,
 *     no pointer acceleration), registered only while the mouse is captured,
 *     and received by a message-only window on a small thread of its own:
 *     the game window's thread is the render thread, which drains the RSX
 *     FIFO for tens of milliseconds at a time, and motion pumped there would
 *     arrive in bursts and make the camera stutter. The counts are added up
 *     with interlocked adds; the next pad report drains them and turns them
 *     into right-stick deflection. (If that thread cannot be made, the game
 *     window receives the raw input instead.)
 *   - capture, release, clicks and key presses from the game window: the
 *     presenting backend's window procedure offers its messages to
 *     cellPad_host_window_message() first.
 *
 * Mouse capture: a click in the game window captures the mouse (cursor hidden
 * and clipped to the client area; that click is not passed to the game). Alt,
 * F10, Alt+Tab or any focus loss releases it; click again to re-capture.
 * Motion and mouse buttons only count while captured, so a mouse that merely
 * crosses the window never turns the camera.
 *
 * Port 0 without a controller: keyboard/mouse IS the pad, all released while
 * the game is not in the foreground -- the old keyboard fallback's contract
 * (it had arrows/Z/X/A/S/Q/W/1/2/Enter/Tab; the table is now configurable).
 * With a controller on port 0 (any kind pad_host.h drives) the two merge:
 * buttons OR together, and a stick the keyboard/mouse is deflecting overrides
 * the controller's stick for that report (merge_with_controller = 0: only
 * without a controller).
 * Scripted input (PAD_SCRIPT, PAD_STICK(S), PAD_FILE, PAD_AUTOPRESS, ...) is
 * applied afterwards in cellPadGetData, on top of this, exactly as before.
 *
 * Configuration: PAD_CONFIG=<file> (or "none"), otherwise the first of
 * .\input.ini and .\config\input.ini in the working directory (tools\run.ps1
 * runs from the project root) and input.ini next to the exe; then PAD_KBM=
 * "name=value|name=value" overrides. PAD_NO_KEYBOARD=1 turns keyboard AND
 * mouse off (as it always turned the keyboard fallback off), PAD_NO_MOUSE=1
 * the mouse only. The active table is printed once at startup. The same
 * file's [controller] section configures the physical controllers.
 *
 * Window hotkeys (pad_hotkeys.h): the same files' [hotkeys] section (save
 * states, fullscreen, ...). The window procedure asks cellPad_host_hotkey()
 * on each key press; a hotkey's keys are kept from the game until they are
 * released. cellPad_host_input_hold() makes the keyboard/mouse half of the
 * pad neutral while a window menu is open (the menu loop takes the keys, but
 * the pad reads held keys directly, so the arrows and Enter that navigate a
 * menu would otherwise move Cole); the keys still held when it ends stay
 * blocked until released, the focus-gain rule.
 * -----------------------------------------------------------------------*/
#if PAD_DESKTOP_WIN32
#include "pad_kbm.h"
#include "pad_hotkeys.h"

static int pad_host_window_focused(void)
{
    HWND fg = GetForegroundWindow();
    if (!fg) return 0;
    DWORD pid = 0;
    GetWindowThreadProcessId(fg, &pid);
    return pid == GetCurrentProcessId();
}

static KbmConfig     s_kbm;
static KbmRuntime    s_kbm_rt;                 /* pad-report side only */
static KbmArb        s_kbm_arb;                /* pad-report side only: which device has each stick */
static volatile LONG s_kbm_ready;              /* 0 not loaded, 1 loading, 2 ready */
static int           s_kbm_kb_on, s_kbm_mouse_on;
/* window / raw input thread -> pad report */
static volatile LONG s_kbm_mdx, s_kbm_mdy, s_kbm_wheel;
static volatile LONG s_kbm_captured;
static volatile LONG s_kbm_swallow;            /* 1 << VK: mouse buttons held since the capture */
static volatile LONG s_kbm_latch[8];           /* 256 bits by VK: pressed since the last report */
/* pad report only */
static LONG          s_kbm_block[8];           /* 256 bits by VK: held when the window got the focus */
static int           s_kbm_was_focused;
static unsigned char s_kbm_state[256];         /* this report's key state, by VK */
/* raw input receiver: the message-only window of the raw input thread, or
 * NULL (then the game window receives it) */
static HWND          s_kbm_sink;
/* whichever thread receives WM_INPUT (only one does) */
static int           s_kbm_abs_valid;
static LONG          s_kbm_abs_x, s_kbm_abs_y;
/* window thread only */
static HWND          s_kbm_hwnd;               /* the game window, while captured */
/* window hotkeys: written by kbm_load, then read-only */
static HkConfig      s_hk;
/* window thread -> pad report */
static volatile LONG s_kbm_hold;               /* cellPad_host_input_hold depth: input neutral */
static volatile LONG s_kbm_hold_gen;           /* bumped as a hold ends */
static volatile LONG s_kbm_hkblock[8];         /* 256 bits by VK: keys of a hotkey just used */
/* pad report only */
static LONG          s_kbm_hold_seen;          /* the s_kbm_hold_gen the last report saw */

#define KBM_WM_RAW    (WM_APP + 0x2B4D)        /* to the raw input thread: wParam 1 on, 0 off */
#define KBM_TIMER_ID  ((UINT_PTR)0x4B424D)     /* re-asserts the cursor clip while captured */

static double kbm_now_ms(void)
{
    static LARGE_INTEGER freq;
    LARGE_INTEGER c;
    if (!freq.QuadPart) QueryPerformanceFrequency(&freq);
    QueryPerformanceCounter(&c);
    return (double)c.QuadPart * 1000.0 / (double)freq.QuadPart;
}

static void kbm_warn(const void* ctx, const char* msg)
{
    printf("[cellPad] %s: %s\n", ctx ? (const char*)ctx : "input config", msg);
}

static const char* s_kbm_cfg_path;

static void kbm_host_warn(const char* msg)
{
    kbm_warn(s_kbm_cfg_path, msg);
}

static int kbm_read_file(const char* path, int* errs)
{
    static char text[65536];
    FILE* f = fopen(path, "rb");
    if (!f) return 0;
    size_t n = fread(text, 1, sizeof text - 1, f);
    fclose(f);
    const char* t = kbm_text_prepare(text, n);
    *errs += kbm_parse_text(&s_kbm, t, 0, kbm_warn, path);
    /* The [controller] section (and "controller..." names) belong to the
     * controller manager; pad_kbm.h skips them. */
    s_kbm_cfg_path = path;
    *errs += padhost_config_parse_text(t, 0, kbm_host_warn);
    /* ... and [hotkeys] (and "hotkey_*" names) to the window hotkeys. */
    *errs += hk_parse_text(&s_hk, t, 0, kbm_warn, path);
    return 1;
}

/* config\options.ini's input sections (include/ps3emu/options.h): over the
 * file, under PAD_KBM; nothing when there is no options.ini. kbm_load calls
 * it once after the file (PAD_CONFIG or the search), before PAD_KBM; inside
 * the PAD_NO_KEYBOARD block too, so its [controller] keys apply there. */
static void kbm_load_options_layer(int* errs, char* src, size_t srcn)
{
    const char* lt = opt_layer_text("input");
    if (!lt || !*lt) return;
    static char ltext[65536];
    snprintf(ltext, sizeof ltext, "%s", lt);
    *errs += kbm_parse_text(&s_kbm, ltext, 0, kbm_warn, "options.ini");
    s_kbm_cfg_path = "options.ini";
    *errs += padhost_config_parse_text(ltext, 0, kbm_host_warn);
    const size_t used = strlen(src);
    snprintf(src + used, srcn - used, " + options.ini");
}

static void kbm_load(void)
{
    kbm_config_defaults(&s_kbm);
    hk_config_defaults(&s_hk);
    /* PAD_NO_KEYBOARD still reads the file, for its [controller] section. */
    int kbm_off = getenv("PAD_NO_KEYBOARD") != NULL;
    char src[MAX_PATH + 32];
    int errs = 0;
    snprintf(src, sizeof src, "built-in defaults");
    const char* pc = getenv("PAD_CONFIG");
    if (pc && *pc) {
        if (strcmp(pc, "none") && strcmp(pc, "0")) {
            if (kbm_read_file(pc, &errs)) snprintf(src, sizeof src, "%s", pc);
            else printf("[cellPad] PAD_CONFIG=%s: cannot open it, using the defaults\n", pc);
        }
    } else {
        char exe_ini[MAX_PATH];
        DWORD n = GetModuleFileNameA(NULL, exe_ini, MAX_PATH);
        char* slash = (n && n < MAX_PATH) ? strrchr(exe_ini, '\\') : NULL;
        if (slash) snprintf(slash + 1, (size_t)(MAX_PATH - (slash + 1 - exe_ini)), "input.ini");
        else       exe_ini[0] = 0;
        const char* cand[3] = { "input.ini", "config\\input.ini", exe_ini };
        for (int i = 0; i < 3; i++) {
            if (!cand[i][0] || !kbm_read_file(cand[i], &errs)) continue;
            if (!GetFullPathNameA(cand[i], (DWORD)sizeof src, src, NULL))
                snprintf(src, sizeof src, "%s", cand[i]);
            break;
        }
    }
    /* Window hotkeys work with the keyboard bindings off too: they are the
     * window's keys, not the game's. PAD_KBM may carry "hotkey_*" items. */
    {
        const char* hv = getenv("PAD_KBM");
        if (hv && *hv) errs += hk_parse_text(&s_hk, hv, 1, kbm_warn, "PAD_KBM");
    }
    if (kbm_off) {
        kbm_load_options_layer(&errs, src, sizeof src);   /* its [controller] keys */
        s_kbm_kb_on = s_kbm_mouse_on = 0;
        s_kbm.capture = KBM_CAPTURE_OFF;
        printf("[cellPad] keyboard/mouse input off (PAD_NO_KEYBOARD)\n");
        hk_print(&s_hk, stdout, "[cellPad]");
        fflush(stdout);
        return;
    }
    kbm_load_options_layer(&errs, src, sizeof src);
    const char* ov = getenv("PAD_KBM");
    if (ov && *ov) {
        errs += kbm_parse_text(&s_kbm, ov, 1, kbm_warn, "PAD_KBM");
        size_t used = strlen(src);
        snprintf(src + used, sizeof src - used, " + PAD_KBM");
    }
    s_kbm_kb_on    = s_kbm.keyboard;
    s_kbm_mouse_on = s_kbm.mouse && !getenv("PAD_NO_MOUSE") && s_kbm.capture != KBM_CAPTURE_OFF;
    s_kbm.mouse    = s_kbm_mouse_on;
    if (!s_kbm_mouse_on) s_kbm.capture = KBM_CAPTURE_OFF;
    printf("[cellPad] keyboard/mouse -> pad port 0, bindings from %s%s:\n", src,
           errs ? " (bad lines skipped, see above)" : "");
    kbm_print_bindings(&s_kbm, stdout, "[cellPad]");
    hk_print(&s_hk, stdout, "[cellPad]");
    if (s_kbm_kb_on) hk_report_conflicts(&s_hk, &s_kbm, kbm_warn, "[hotkeys]");
    fflush(stdout);
}

/* A live change of an input.ini row of the settings store: the [controller]
 * keys go to the controller manager (live there, env keeps precedence), the
 * rest to the keyboard/mouse table. */
static void kbm_opt_changed(opt_id id, const char* old_v, const char* new_v, void* user)
{
    (void)old_v; (void)user;
    const opt_def* d = opt_def_of(id);
    if (!d || !d->home || strcmp(d->home, "input") || !new_v) return;
    int r = (d->section && !strcmp(d->section, "controller")) ? padhost_config_set(d->key, new_v)
                                                              : cellPad_kbm_set(d->key, new_v);
    printf("[cellPad] %s = %s%s\n", d->key, new_v, r > 0 ? "" : " (refused)"); fflush(stdout);
}

/* Load the configuration once, from whichever thread gets here first (the
 * window thread at window creation, or a guest thread's first pad poll). */
static void kbm_ensure(void)
{
    if (InterlockedCompareExchange(&s_kbm_ready, 2, 2) == 2) return;
    if (InterlockedCompareExchange(&s_kbm_ready, 1, 0) == 0) {
        kbm_load();
        opt_watch(-1, kbm_opt_changed, NULL, OPT_ON_SETTER);
        InterlockedExchange(&s_kbm_ready, 2);
        return;
    }
    while (InterlockedCompareExchange(&s_kbm_ready, 2, 2) != 2) Sleep(1);
}

static int kbm_is_mouse_button(int vk)
{
    return vk == VK_LBUTTON || vk == VK_RBUTTON || vk == VK_MBUTTON ||
           vk == VK_XBUTTON1 || vk == VK_XBUTTON2;
}

static LONG kbm_vk_bit(int vk) { return (LONG)(1UL << (vk & 31)); }

/* Window thread: a key or mouse button went down (not an auto-repeat). */
static void kbm_latch(int vk)
{
    if (vk > 0 && vk < 256) InterlockedOr(&s_kbm_latch[vk >> 5], kbm_vk_bit(vk));
}

/* One host key for this report. latch: the presses since the last report;
 * sysmod: Alt or a Windows key is held -- their combinations belong to the
 * desktop (Alt+Tab, Alt+F4, Win+D), so no other key reaches the game, or
 * Alt+Tab would open the map (Tab = SELECT) on its way out of the window;
 * entering: first report with the window in front. A key held at focus gain
 * or during an Alt/Win chord stays ignored until it is released (or pressed
 * anew), so letting go of Alt before Tab does not leak a Tab either. */
static int kbm_host_key(int vk, const LONG* latch, int sysmod, int entering)
{
    int held  = (GetAsyncKeyState(vk) & 0x8000) != 0;
    int fresh = (latch[vk >> 5] & kbm_vk_bit(vk)) != 0;
    if (kbm_is_mouse_button(vk)) {
        /* Mouse buttons count only while the mouse is captured, and not
         * while the button that captured it is still held. */
        if (!s_kbm_mouse_on || !s_kbm_captured) return 0;
        LONG bit = 1L << vk;
        if (s_kbm_swallow & bit) {
            if (held && !fresh) return 0;
            InterlockedAnd(&s_kbm_swallow, ~bit);
        }
        return held || fresh;
    }
    if (!s_kbm_kb_on) return 0;
    LONG* blk = &s_kbm_block[vk >> 5];
    LONG  bit = kbm_vk_bit(vk);
    if (sysmod && vk != VK_MENU && vk != VK_LMENU && vk != VK_RMENU &&
        vk != VK_LWIN && vk != VK_RWIN) {
        if (held) *blk |= bit;
        return 0;
    }
    if (entering && held && !fresh) *blk |= bit;
    if (*blk & bit) {
        if (held && !fresh) return 0;
        *blk &= ~bit;
    }
    return held || fresh;
}

/* Key state for pad_kbm.h: the table kbm_snapshot built for this report. */
static int kbm_key_down(void* ctx, int code)
{
    (void)ctx;
    return code > 0 && code < 256 && s_kbm_state[code];
}

/* Read every bound key once, at the start of a report. */
static void kbm_snapshot(int entering)
{
    LONG latch[8];
    unsigned char done[256];
    for (int i = 0; i < 8; i++) latch[i] = InterlockedExchange(&s_kbm_latch[i], 0);
    /* Keys of a hotkey the window just acted on: ignored until released. */
    for (int i = 0; i < 8; i++) s_kbm_block[i] |= InterlockedExchange(&s_kbm_hkblock[i], 0);
    int sysmod = ((GetAsyncKeyState(VK_MENU) | GetAsyncKeyState(VK_LWIN) |
                   GetAsyncKeyState(VK_RWIN)) & 0x8000) != 0;
    memset(done, 0, sizeof done);
    memset(s_kbm_state, 0, sizeof s_kbm_state);
    for (int t = 0; t < KBM_NUM_TARGETS; t++)
        for (int i = 0; i < s_kbm.nkeys[t]; i++) {
            int vk = s_kbm.keys[t][i];
            if (vk <= 0 || vk > 0xFE || done[vk]) continue;   /* wheel: pad_kbm.h's pulses */
            done[vk] = 1;
            s_kbm_state[vk] = (unsigned char)kbm_host_key(vk, latch, sysmod, entering);
        }
}

/* pad_poll_kbm's interlock, also taken by cellPad_kbm_set while it edits s_kbm. */
static volatile LONG s_kbm_busy;

static void pad_poll_kbm(void)
{
    kbm_ensure();
    if (!s_kbm_kb_on && !s_kbm_mouse_on) return;
    /* pad_poll_backend can run on two guest threads in the same tick; the
     * filter state is not shareable, so the loser skips (the winner writes
     * the same report). */
    if (InterlockedCompareExchange(&s_kbm_busy, 1, 0) != 0) return;

    LONG dx = InterlockedExchange(&s_kbm_mdx, 0);
    LONG dy = InterlockedExchange(&s_kbm_mdy, 0);
    LONG wh = InterlockedExchange(&s_kbm_wheel, 0);
    if (s_icpt) {
        /* The system has the controllers: nothing reaches the game, motion and
         * taps meanwhile are dropped, and the first report after it ends counts
         * as "entering" (kbm_host_key): a key still held then -- the one that
         * closed a menu -- stays ignored until it is released. */
        for (int i = 0; i < 8; i++) InterlockedExchange(&s_kbm_latch[i], 0);
        kbm_runtime_reset(&s_kbm_rt);
        s_kbm_was_focused = 0;
        InterlockedExchange(&s_kbm_busy, 0);
        return;
    }
    if (!s_kbm_captured) dx = dy = wh = 0;     /* a straggler added just after a release */
    PadHostState* hs = &s_host_state[0];
    int have_pad = hs->connected;              /* this sweep's controller on port 0 */
    /* A window menu open (cellPad_host_input_hold) counts as unfocused: no
     * keys, no mouse, latched taps dropped; its end is then a focus gain --
     * also after a menu no report saw open: the Enter or Space that picked
     * its item stays away from the game until it is released. */
    int focused  = pad_host_window_focused() && s_kbm_hold == 0;
    {
        const LONG g = s_kbm_hold_gen;
        if (g != s_kbm_hold_seen) { s_kbm_hold_seen = g; s_kbm_was_focused = 0; }
    }
    if (!focused || (have_pad && !s_kbm.merge)) {
        /* Release everything on focus loss, or a key held while alt-tabbing
         * would stay down forever; drop the taps latched meanwhile. */
        for (int i = 0; i < 8; i++) InterlockedExchange(&s_kbm_latch[i], 0);
        kbm_runtime_reset(&s_kbm_rt);
    }
    if (have_pad && !s_kbm.merge) {
        s_kbm_was_focused = focused;
        InterlockedExchange(&s_kbm_busy, 0);
        return;
    }

    KbmOut o;
    if (!focused) {
        memset(&o, 0, sizeof o);
    } else {
        kbm_snapshot(!s_kbm_was_focused);
        kbm_eval(&s_kbm, &s_kbm_rt, kbm_key_down, NULL, kbm_now_ms(), dx, dy, wh, &o);
    }
    s_kbm_was_focused = focused;

    u16 b = o.buttons;
    if (!have_pad) {
        kbm_arb_reset(&s_kbm_arb);             /* a controller that comes starts with the sticks */
        hs->connected = 1;
        hs->buttons   = b;
        hs->analog_lx = kbm_axis_u8(o.lx);
        hs->analog_ly = kbm_axis_u8(o.ly);
        hs->analog_rx = kbm_axis_u8(o.rx);
        hs->analog_ry = kbm_axis_u8(o.ry);
        hs->trigger_l2 = (u8)((b & CELL_PAD_CTRL_L2) ? 255 : 0);
        hs->trigger_r2 = (u8)((b & CELL_PAD_CTRL_R2) ? 255 : 0);
    } else {
        /* Each stick from the device used last (pad_kbm.h, kbm_arbitrate):
         * a resting or jittering mouse no longer takes the camera from a
         * controller player. */
        int use_l, use_r;
        kbm_arbitrate(&s_kbm, &s_kbm_arb, 1, hs->buttons, hs->analog_lx, hs->analog_ly, hs->analog_rx,
                      hs->analog_ry, &o, dx, dy, kbm_now_ms(), &use_l, &use_r);
        hs->buttons |= b;
        if (use_l) { hs->analog_lx = kbm_axis_u8(o.lx); hs->analog_ly = kbm_axis_u8(o.ly); }
        if (use_r == 1)      { hs->analog_rx = kbm_axis_u8(o.rx);  hs->analog_ry = kbm_axis_u8(o.ry); }
        else if (use_r == 2) { hs->analog_rx = kbm_axis_u8(o.krx); hs->analog_ry = kbm_axis_u8(o.kry); }
        if (b & CELL_PAD_CTRL_L2) hs->trigger_l2 = 255;
        if (b & CELL_PAD_CTRL_R2) hs->trigger_r2 = 255;
    }
    /* Pressure bytes (press mode): keys are all-or-nothing. Without a
     * controller they follow the keys; merged, a held key forces its byte
     * full and the controller's values stand otherwise. */
    {
        static const struct { u16 bit; size_t off; } pr[] = {
            { CELL_PAD_CTRL_UP,       offsetof(PadHostState, press_up) },
            { CELL_PAD_CTRL_DOWN,     offsetof(PadHostState, press_down) },
            { CELL_PAD_CTRL_LEFT,     offsetof(PadHostState, press_left) },
            { CELL_PAD_CTRL_RIGHT,    offsetof(PadHostState, press_right) },
            { CELL_PAD_CTRL_TRIANGLE, offsetof(PadHostState, press_triangle) },
            { CELL_PAD_CTRL_CIRCLE,   offsetof(PadHostState, press_circle) },
            { CELL_PAD_CTRL_CROSS,    offsetof(PadHostState, press_cross) },
            { CELL_PAD_CTRL_SQUARE,   offsetof(PadHostState, press_square) },
            { CELL_PAD_CTRL_L1,       offsetof(PadHostState, press_l1) },
            { CELL_PAD_CTRL_R1,       offsetof(PadHostState, press_r1) },
        };
        for (unsigned i = 0; i < sizeof pr / sizeof pr[0]; i++) {
            u8* p = (u8*)hs + pr[i].off;
            if (b & pr[i].bit) *p = 255;
            else if (!have_pad) *p = 0;
        }
    }

    { static int said = 0;
      if (!said && (b || o.l_active || o.r_active)) { said = 1;
          printf("[cellPad] keyboard/mouse input active on port 0 (%s)\n",
                 have_pad ? "merged with the controller" : "no controller");
          fflush(stdout); } }
    InterlockedExchange(&s_kbm_busy, 0);
}

int cellPad_kbm_set(const char* key, const char* value)
{
    if (!key || !value) return -1;
    kbm_ensure();
    char line[300], err[200];
    snprintf(line, sizeof line, "%s = %s", key, value);
    /* Wait out a report in progress (microseconds), then edit under the
     * interlock: the report reads the table only while it holds it. */
    while (InterlockedCompareExchange(&s_kbm_busy, 1, 0) != 0) Sleep(0);
    KbmConfig c = s_kbm;
    int r = kbm_parse_line(&c, line, err, sizeof err);
    if (r > 0) {
        /* not live: they start or stop the raw-input thread and the capture */
        c.keyboard = s_kbm.keyboard; c.mouse = s_kbm.mouse;
        c.capture = s_kbm.capture;   c.merge = s_kbm.merge;
        s_kbm = c;
    }
    InterlockedExchange(&s_kbm_busy, 0);
    if (r < 0) printf("[cellPad] %s: %s\n", key, err);
    return r > 0 ? 1 : -1;
}

int cellPad_kbm_unbind_key(int vk)
{
    kbm_ensure();
    int n = 0;
    while (InterlockedCompareExchange(&s_kbm_busy, 1, 0) != 0) Sleep(0);
    for (int t = 0; t < KBM_NUM_TARGETS; t++) {
        int k = 0;
        for (int j = 0; j < s_kbm.nkeys[t]; j++) {
            if (s_kbm.keys[t][j] == (uint16_t)vk) {
                char kn[24];
                printf("[cellPad] %s is the options menu's key: removed from %s\n",
                       kbm_key_name(vk, kn, sizeof kn), kbm_target_name(t));
                n++;
                continue;
            }
            s_kbm.keys[t][k++] = s_kbm.keys[t][j];
        }
        s_kbm.nkeys[t] = (uint8_t)k;
    }
    InterlockedExchange(&s_kbm_busy, 0);
    if (n) fflush(stdout);
    return n;
}

/* --- raw mouse input ----------------------------------------------------- */

/* One WM_INPUT: add its motion and wheel to the pad report's accumulators.
 * Runs on whichever thread receives raw input (the raw input thread, or the
 * game window's as a fallback). */
static void kbm_on_wm_input(LPARAM lp)
{
    RAWINPUT ri;
    UINT sz = sizeof ri;
    if (!s_kbm_captured) return;
    if (GetRawInputData((HRAWINPUT)lp, RID_INPUT, &ri, &sz, sizeof(RAWINPUTHEADER)) == (UINT)-1 ||
        ri.header.dwType != RIM_TYPEMOUSE) return;
    const RAWMOUSE* m = &ri.data.mouse;
    LONG dx = 0, dy = 0;
    if (m->usFlags & MOUSE_MOVE_ABSOLUTE) {
        /* Remote desktop, VMs, tablets: absolute 0..65535. */
        int virt = (m->usFlags & MOUSE_VIRTUAL_DESKTOP) != 0;
        int w = GetSystemMetrics(virt ? SM_CXVIRTUALSCREEN : SM_CXSCREEN);
        int h = GetSystemMetrics(virt ? SM_CYVIRTUALSCREEN : SM_CYSCREEN);
        LONG x = MulDiv(m->lLastX, w, 65535), y = MulDiv(m->lLastY, h, 65535);
        if (s_kbm_abs_valid) { dx = x - s_kbm_abs_x; dy = y - s_kbm_abs_y; }
        s_kbm_abs_x = x; s_kbm_abs_y = y; s_kbm_abs_valid = 1;
    } else {
        dx = m->lLastX;
        dy = m->lLastY;
    }
    if (dx) InterlockedExchangeAdd(&s_kbm_mdx, dx);
    if (dy) InterlockedExchangeAdd(&s_kbm_mdy, dy);
    if (m->usButtonFlags & RI_MOUSE_WHEEL)
        InterlockedExchangeAdd(&s_kbm_wheel, (LONG)(SHORT)m->usButtonData);
}

/* Register (on) or remove (off) raw mouse input for target h. Called on the
 * thread that owns h. With the raw input thread's message-only window the
 * input has to be a sink (that window is never in front); it is only
 * registered while the mouse is captured, i.e. while the game is in front. */
static int kbm_raw_register(HWND h, int on, DWORD sink)
{
    RAWINPUTDEVICE rid;
    rid.usUsagePage = 0x01;                    /* generic desktop */
    rid.usUsage     = 0x02;                    /* mouse */
    rid.dwFlags     = on ? sink : RIDEV_REMOVE;   /* legacy mouse messages kept */
    rid.hwndTarget  = on ? h : NULL;
    if (on) s_kbm_abs_valid = 0;
    if (RegisterRawInputDevices(&rid, 1, sizeof rid)) return 1;
    if (on) {
        static int said = 0;
        if (!said) { said = 1;
            printf("[cellPad] raw mouse input unavailable (error %lu): no mouse camera, "
                   "mouse buttons still work\n", (unsigned long)GetLastError());
            fflush(stdout); }
    }
    return 0;
}

static LRESULT CALLBACK kbm_sink_proc(HWND h, UINT msg, WPARAM wp, LPARAM lp)
{
    if (msg == WM_INPUT) {
        kbm_on_wm_input(lp);
        return DefWindowProcA(h, msg, wp, lp);  /* frees the raw input */
    }
    if (msg == KBM_WM_RAW) return kbm_raw_register(h, (int)wp, RIDEV_INPUTSINK);
    return DefWindowProcA(h, msg, wp, lp);
}

static DWORD WINAPI kbm_sink_thread(LPVOID ready)
{
    WNDCLASSEXA wc;
    memset(&wc, 0, sizeof wc);
    wc.cbSize        = sizeof wc;
    wc.lpfnWndProc   = kbm_sink_proc;
    wc.hInstance     = GetModuleHandleA(NULL);
    wc.lpszClassName = "ps3recomp_kbm_rawmouse";
    RegisterClassExA(&wc);
    s_kbm_sink = CreateWindowExA(0, wc.lpszClassName, "", 0, 0, 0, 0, 0, HWND_MESSAGE,
                                 NULL, wc.hInstance, NULL);
    SetEvent((HANDLE)ready);
    if (!s_kbm_sink) return 1;
    MSG m;
    while (GetMessageA(&m, NULL, 0, 0) > 0) DispatchMessageA(&m);
    return 0;
}

static void kbm_sink_start(void)
{
    HANDLE ready = CreateEventA(NULL, TRUE, FALSE, NULL);
    if (!ready) return;
    HANDLE t = CreateThread(NULL, 64 * 1024, kbm_sink_thread, ready, 0, NULL);
    if (t) {
        WaitForSingleObject(ready, 2000);
        CloseHandle(t);
    }
    CloseHandle(ready);
    if (!s_kbm_sink) {
        printf("[cellPad] raw input thread unavailable: the game window receives mouse motion\n");
        fflush(stdout);
    }
}

/* Mouse motion on (capture) or off (release). */
static void kbm_raw_mouse(HWND game, int on)
{
    if (s_kbm_sink) PostMessageA(s_kbm_sink, KBM_WM_RAW, (WPARAM)on, 0);
    else            kbm_raw_register(game, on, 0);   /* game window: foreground only */
}

/* --- window thread side -------------------------------------------------- */

static void kbm_clip_to_client(HWND h)
{
    RECT rc;
    POINT a, b;
    if (!GetClientRect(h, &rc)) return;
    a.x = rc.left;  a.y = rc.top;
    b.x = rc.right; b.y = rc.bottom;
    ClientToScreen(h, &a);
    ClientToScreen(h, &b);
    if (b.x <= a.x || b.y <= a.y) return;      /* minimised */
    rc.left = a.x; rc.top = a.y; rc.right = b.x; rc.bottom = b.y;
    ClipCursor(&rc);
}

static void kbm_log_capture(const char* what)
{
    static int n = 0;
    if (n++ < 40) { printf("[cellPad] mouse %s\n", what); fflush(stdout); }
}

static void kbm_capture(HWND h, int click_vk)
{
    static const int vks[] = { VK_LBUTTON, VK_RBUTTON, VK_MBUTTON, VK_XBUTTON1, VK_XBUTTON2 };
    if (s_kbm_captured) return;
    /* The click that captures is not a game input: every mouse button down
     * right now is ignored until it is released. */
    LONG held = click_vk ? 1L << click_vk : 0;
    for (unsigned i = 0; i < sizeof vks / sizeof vks[0]; i++)
        if (GetAsyncKeyState(vks[i]) & 0x8000) held |= 1L << vks[i];
    InterlockedExchange(&s_kbm_swallow, held);
    InterlockedExchange(&s_kbm_mdx, 0);
    InterlockedExchange(&s_kbm_mdy, 0);
    InterlockedExchange(&s_kbm_wheel, 0);
    s_kbm_hwnd = h;
    kbm_clip_to_client(h);
    SetCursor(NULL);
    /* Something else can reset the cursor clip while the game stays in front
     * (another program's ClipCursor, a display change): re-assert it, or the
     * hidden cursor wanders off the window and the next click lands in
     * another application. */
    SetTimer(h, KBM_TIMER_ID, 500, NULL);
    InterlockedExchange(&s_kbm_captured, 1);
    kbm_raw_mouse(h, 1);
    kbm_log_capture("captured (Alt or F10 releases it)");
}

static void kbm_release(void)
{
    if (!InterlockedExchange(&s_kbm_captured, 0)) return;
    kbm_raw_mouse(s_kbm_hwnd, 0);
    if (s_kbm_hwnd) KillTimer(s_kbm_hwnd, KBM_TIMER_ID);
    ClipCursor(NULL);
    SetCursor(LoadCursor(NULL, IDC_ARROW));
    InterlockedExchange(&s_kbm_mdx, 0);
    InterlockedExchange(&s_kbm_mdy, 0);
    InterlockedExchange(&s_kbm_wheel, 0);
    kbm_log_capture("released (click in the window to capture it again)");
}

void cellPad_host_window_created(void* hwnd)
{
    (void)hwnd;
    kbm_ensure();                      /* load + print the table at window creation */
#if PAD_BACKEND_HOST
    InterlockedExchange(&s_pad_window_up, 1);   /* the window's notice box exists (rsx_winmenu_attach ran) */
#endif
    if (s_kbm_mouse_on && !s_kbm_sink) {
        kbm_sink_start();
        /* mouse_capture = focus captures while the window is being created,
         * before that thread existed: move the registration over to it */
        if (s_kbm_sink && s_kbm_captured) PostMessageA(s_kbm_sink, KBM_WM_RAW, 1, 0);
    }
}

/* --- window hotkeys, input hold (window thread) ---------------------------- */

/* Keep a hotkey's key from the game until it is released; a press of it
 * latched but not reported yet (a modifier pressed just before) is dropped. */
static void kbm_hk_block(int vk)
{
    if (vk <= 0 || vk >= 256) return;
    InterlockedOr(&s_kbm_hkblock[vk >> 5], kbm_vk_bit(vk));
    InterlockedAnd(&s_kbm_latch[vk >> 5], ~kbm_vk_bit(vk));
}

int cellPad_host_hotkey(unsigned int msg, uintptr_t wp, intptr_t lp)
{
    if (msg != WM_KEYDOWN && msg != WM_SYSKEYDOWN) return 0;
    const int vk = (int)wp;
    if (vk <= 0 || vk > 0xFE) return 0;
    kbm_ensure();
    /* GetKeyState: the modifiers as of this message, not as of now. */
    int mods = ((GetKeyState(VK_SHIFT)   & 0x8000) ? HK_MOD_SHIFT : 0) |
               ((GetKeyState(VK_CONTROL) & 0x8000) ? HK_MOD_CTRL  : 0) |
               ((GetKeyState(VK_MENU)    & 0x8000) ? HK_MOD_ALT   : 0);
    if (msg == WM_SYSKEYDOWN && (lp & 0x20000000)) mods |= HK_MOD_ALT;   /* context code: Alt held */
    const int a = hk_match(&s_hk, vk, mods);
    if (a == HK_NONE) return 0;
    if (lp & 0x40000000) return a | HK_REPEAT;          /* auto-repeat: swallowed, not acted on */
    /* The pad reads held keys directly: keep this combination's keys from
     * the game until they are released (bound modifiers included). */
    kbm_hk_block(vk);
    if (mods & HK_MOD_SHIFT) { kbm_hk_block(VK_SHIFT); kbm_hk_block(VK_LSHIFT); kbm_hk_block(VK_RSHIFT); }
    if (mods & HK_MOD_CTRL)  { kbm_hk_block(VK_CONTROL); kbm_hk_block(VK_LCONTROL); kbm_hk_block(VK_RCONTROL); }
    return a;
}

int cellPad_host_hotkey_text(int action, char* buf, int n)
{
    if (!buf || n <= 0) return 0;
    kbm_ensure();
    hk_action_text(&s_hk, action, buf, (size_t)n);
    return buf[0] != 0;
}

void cellPad_host_input_hold(int on)
{
    if (on) {
        /* A menu needs the cursor: release a captured mouse (on this, the
         * window's thread). */
        if (InterlockedIncrement(&s_kbm_hold) == 1) kbm_release();
        return;
    }
    /* The next report is a focus gain. The generation goes first: a report
     * that reads the hold as over then also reads the new generation (in the
     * other order one could see neither the hold nor the new generation and
     * let the Enter that picked the item through as Cross). */
    InterlockedIncrement(&s_kbm_hold_gen);
    if (InterlockedDecrement(&s_kbm_hold) < 0) InterlockedExchange(&s_kbm_hold, 0);
}

int cellPad_host_input_held(void)
{
    return s_kbm_hold > 0;
}

int cellPad_host_window_message(void* hwnd_, unsigned int msg, uintptr_t wp, intptr_t lp,
                                intptr_t* result)
{
    HWND hwnd = (HWND)hwnd_;
    /* Alt or F10 alone would put the window into menu mode: a modal loop
     * inside DispatchMessage on the window thread, which here is the thread
     * that drains the RSX FIFO -- the game would freeze until the next key.
     * Alt+F4 is SC_CLOSE and is not affected. */
    if (msg == WM_SYSCOMMAND && (wp & 0xFFF0) == SC_KEYMENU) { *result = 0; return 1; }

    kbm_ensure();

    /* Latch key presses for the next pad report (see kbm_host_key). Only
     * WM_KEYDOWN: Alt combinations arrive as WM_SYSKEYDOWN and are not game
     * input. Bit 30 set = auto-repeat. */
    if (msg == WM_KEYDOWN) {
        if (s_kbm_kb_on && !(lp & 0x40000000)) {
            int vk = (int)wp;
            kbm_latch(vk);
            if (vk == VK_SHIFT)        /* the left/right key the bindings name */
                kbm_latch((int)MapVirtualKeyA((UINT)((lp >> 16) & 0xFF), MAPVK_VSC_TO_VK_EX));
            else if (vk == VK_CONTROL)
                kbm_latch((lp & 0x01000000) ? VK_RCONTROL : VK_LCONTROL);
        }
        return 0;
    }
    /* Release before the window goes away (close button, Alt+F4, shutdown):
     * the exit path is ExitProcess right after. */
    if (msg == WM_CLOSE || msg == WM_DESTROY) { kbm_release(); return 0; }

    if (!s_kbm_mouse_on) return 0;

    switch (msg) {
    case WM_INPUT:                      /* only without the raw input thread */
        if (!s_kbm_sink && GET_RAWINPUT_CODE_WPARAM(wp) == RIM_INPUT) kbm_on_wm_input((LPARAM)lp);
        return 0;                       /* DefWindowProc must still see WM_INPUT */

    case WM_TIMER:
        if (wp != KBM_TIMER_ID) return 0;
        if (s_kbm_captured) kbm_clip_to_client(hwnd);
        else KillTimer(hwnd, KBM_TIMER_ID);
        *result = 0;
        return 1;

    case WM_LBUTTONDOWN: case WM_RBUTTONDOWN: case WM_MBUTTONDOWN: case WM_XBUTTONDOWN: {
        int vk = msg == WM_LBUTTONDOWN ? VK_LBUTTON : msg == WM_RBUTTONDOWN ? VK_RBUTTON :
                 msg == WM_MBUTTONDOWN ? VK_MBUTTON :
                 (GET_XBUTTON_WPARAM(wp) == XBUTTON1 ? VK_XBUTTON1 : VK_XBUTTON2);
        if (!s_kbm_captured && !s_icpt && GetForegroundWindow() == hwnd) {   /* not while the system has the pad */
            kbm_capture(hwnd, vk);
            *result = (msg == WM_XBUTTONDOWN) ? TRUE : 0;
            return 1;
        }
        if (s_kbm_captured) kbm_latch(vk);
        return 0;
    }

    case WM_LBUTTONUP: case WM_RBUTTONUP: case WM_MBUTTONUP: case WM_XBUTTONUP: {
        /* The capturing click is over even if no pad report saw it end (the
         * game not polling the pad, e.g. on a loading screen): stop
         * swallowing it, or the next real click would be eaten too. */
        int vk = msg == WM_LBUTTONUP ? VK_LBUTTON : msg == WM_RBUTTONUP ? VK_RBUTTON :
                 msg == WM_MBUTTONUP ? VK_MBUTTON :
                 (GET_XBUTTON_WPARAM(wp) == XBUTTON1 ? VK_XBUTTON1 : VK_XBUTTON2);
        InterlockedAnd(&s_kbm_swallow, ~(1L << vk));
        return 0;
    }

    case WM_SETCURSOR:
        if (s_kbm_captured && LOWORD(lp) == HTCLIENT) { SetCursor(NULL); *result = TRUE; return 1; }
        return 0;

    case WM_ACTIVATE:
        if (LOWORD(wp) == WA_INACTIVE) kbm_release();
        else if (s_kbm.capture == KBM_CAPTURE_FOCUS && !HIWORD(wp) && !s_icpt) kbm_capture(hwnd, 0);
        return 0;

    case WM_ACTIVATEAPP:
        if (!wp) kbm_release();
        return 0;

    case WM_KILLFOCUS:
        kbm_release();
        return 0;

    case WM_SYSKEYDOWN:
        if (wp == VK_MENU || wp == VK_F10) kbm_release();
        return 0;                       /* DefWindowProc keeps Alt+F4 */

    case WM_SIZE:
        if (s_kbm_captured) kbm_clip_to_client(hwnd);
        else if (s_kbm.capture == KBM_CAPTURE_FOCUS && wp != SIZE_MINIMIZED && !s_icpt &&
                 GetForegroundWindow() == hwnd)
            kbm_capture(hwnd, 0);       /* restored from minimised */
        return 0;

    case WM_MOVE: case WM_DISPLAYCHANGE:
        if (s_kbm_captured) kbm_clip_to_client(hwnd);
        return 0;

    default:
        return 0;
    }
}

int cellPad_host_mouse_release(void)
{
    kbm_ensure();
    const int was = s_kbm_captured != 0;
    kbm_release();
    return was;
}

void cellPad_host_mouse_capture(void* hwnd)
{
    kbm_ensure();
    if (s_kbm_mouse_on && !s_kbm_captured && hwnd && GetForegroundWindow() == (HWND)hwnd)
        kbm_capture((HWND)hwnd, 0);
}
#else
int cellPad_kbm_set(const char* key, const char* value) { (void)key; (void)value; return -1; }
int cellPad_kbm_unbind_key(int vk) { (void)vk; return 0; }
int cellPad_host_mouse_release(void) { return 0; }
void cellPad_host_mouse_capture(void* hwnd) { (void)hwnd; }
#endif /* PAD_DESKTOP_WIN32 */

void cellPad_host_set_system_hook(void (*fn)(int port, int what)) { s_sys_hook = fn; }

void cellPad_host_set_menu_combo(unsigned buttons, unsigned hold_ms)
{
    InterlockedExchange(&s_combo_ms, (LONG)(hold_ms ? hold_ms : 500));
    InterlockedExchange(&s_combo_mask, (LONG)(buttons & 0xFFFF));
}

/* ---------------------------------------------------------------------------
 * Poll dispatcher
 * -----------------------------------------------------------------------*/

/* Re-poll the host at most every PAD_POLL_INTERVAL_MS; serve cached state in
 * between.
 *
 * XInputGetState is a driver call, and on a slot with nothing plugged in it is
 * an expensive one: measured at 97.6 us for a sweep of the 7 host ports on a
 * machine with no controller attached. cellPadGetData ran that sweep on EVERY
 * call, and a guest that polls the pad from a spin loop -- The Simpsons Arcade
 * Game does, in its input stage -- therefore spends its whole main thread
 * inside the input driver.
 *
 * 4 ms is 250 Hz, well above the 60 Hz a title can actually observe (and above
 * a real DualShock 3's own report rate), so no game can tell the difference,
 * including one sampling for button-press edges. (The Windows backend now
 * only copies snapshots that pad_host's own threads keep current, but the
 * cadence still sets how often a port has a new packet.) */
#define PAD_POLL_INTERVAL_MS 4

static unsigned long long pad_now_ms(void)
{
#ifdef _WIN32
    return (unsigned long long)GetTickCount64();
#else
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (unsigned long long)ts.tv_sec * 1000ull +
           (unsigned long long)ts.tv_nsec / 1000000ull;
#endif
}

static void pad_poll_backend(void)
{
    /* Benign race: two threads may poll in the same tick. That costs one extra
     * sweep, never a missed or stale-forever read. */
    static unsigned long long s_last_ms = 0;
    unsigned long long now = pad_now_ms();
    if (s_last_ms && now - s_last_ms < PAD_POLL_INTERVAL_MS) return;
    s_last_ms = now;
    /* A real pad streams reports at roughly this rate whether or not anything
     * changed, and libpad buffers them; a fresh sweep is a fresh report for
     * every port. cellPadGetData hands each one out exactly once. */
    for (int _i = 0; _i < PAD_MAX_HOST_PORTS; _i++) s_data_fresh[_i] = 1;

#if PAD_BACKEND_HOST
    pad_poll_host();
#elif PAD_BACKEND_SDL2
    pad_poll_sdl2();
#endif
#if PAD_DESKTOP_WIN32
    pad_poll_kbm();   /* port 0: IS the pad without a controller, merges with one */
#endif
}

/* ---------------------------------------------------------------------------
 * API implementations
 * -----------------------------------------------------------------------*/

s32 cellPadInit(u32 max_connect)
{
    printf("[cellPad] Init(max_connect=%u)\n", max_connect);

    if (s_pad_initialized)
        return CELL_PAD_ERROR_ALREADY_OPENED;

    /* The bound is the 127-slot pad table, not the 7 ports: larger requests
     * are accepted and clamped. Resistance: Fall of Man asks for 8; rejected,
     * the library stayed closed, every GetInfo failed and the title never
     * polled the pad -- stuck on "Press the START button". */
    if (max_connect == 0 || max_connect > 127)
        return CELL_PAD_ERROR_INVALID_PARAMETER;

    s_pad_initialized = 1;
    s_max_connect = max_connect > CELL_PAD_MAX_PORT_NUM ? CELL_PAD_MAX_PORT_NUM : max_connect;
    memset(s_port_setting, 0, sizeof(s_port_setting));
    memset(s_host_state, 0, sizeof(s_host_state));

    pad_init_backend();

    /* Do an initial poll to detect connected controllers */
    pad_poll_backend();

    return CELL_OK;
}

s32 cellPadEnd(void)
{
    printf("[cellPad] End()\n");

    if (!s_pad_initialized)
        return CELL_PAD_ERROR_NOT_OPENED;

    pad_shutdown_backend();

    s_pad_initialized = 0;
    s_max_connect = 0;
    return CELL_OK;
}

void cellPad_poll(void)
{
    if (s_pad_initialized) {
        pad_poll_backend();
    }
}

void cellPad_host_intercept(int on, int report_flag)
{
    static int ab = -1;   /* PAD_INTERCEPT_FLAG=0: neutral input, never the flag (A/B) */
    if (ab < 0) { const char* e = getenv("PAD_INTERCEPT_FLAG"); ab = (e && *e == '0') ? 0 : 1; }
    on = on ? 1 : 0;
    const int flag = on && report_flag && ab;
    if (on) {
        /* neutral first: by the time the title sees the flag, input is gone */
        InterlockedExchange(&s_icpt, 1);
        InterlockedExchange(&s_icpt_flag, flag);
#if PAD_BACKEND_HOST
        for (int i = 0; i < PAD_MAX_HOST_PORTS; i++) padhost_set_actuator(i, 0, 0);
#endif
    } else {
#if PAD_BACKEND_HOST
        /* a button still held -- the Cross or Circle that closed a menu --
         * stays away from the title until it is released */
        for (int i = 0; i < PAD_MAX_HOST_PORTS && i < CELL_PAD_MAX_PORT_NUM; i++) {
            PadHostPortState st;
            padhost_get(i, &st);
            InterlockedExchange(&s_icpt_hold[i], st.connected ? (LONG)st.buttons : 0);
        }
#endif
        InterlockedExchange(&s_icpt_flag, 0);
        InterlockedExchange(&s_icpt, 0);
#if PAD_BACKEND_HOST
        for (int i = 0; i < PAD_MAX_HOST_PORTS; i++)
            if (s_act_set[i]) padhost_set_actuator(i, s_act[i][0], s_act[i][1]);
#endif
    }
    printf("[cellPad] system intercept %s%s\n", on ? "ON: every port neutral" : "off",
           on ? (flag ? ", system_info = CELL_PAD_INFO_INTERCEPTED (the title may pause)"
                      : (ab ? ", flag not reported (pause_mode = off)" : ", flag not reported (PAD_INTERCEPT_FLAG=0)"))
              : "");
    fflush(stdout);
}

int cellPad_host_intercepted(void) { return (int)s_icpt; }

/* Every port while intercepted: what a pad lying still with nothing pressed
 * reports for the port's settings (the words the port's len covers). */
static void pad_neutral_data(CellPadData* d, u32 setting)
{
    d->button[CELL_PAD_BTN_OFFSET_DIGITAL1] = 0;
    d->button[CELL_PAD_BTN_OFFSET_DIGITAL2] = 0;
    d->button[CELL_PAD_BTN_OFFSET_ANALOG_RIGHT_X] = 0x80;
    d->button[CELL_PAD_BTN_OFFSET_ANALOG_RIGHT_Y] = 0x80;
    d->button[CELL_PAD_BTN_OFFSET_ANALOG_LEFT_X]  = 0x80;
    d->button[CELL_PAD_BTN_OFFSET_ANALOG_LEFT_Y]  = 0x80;
    if (setting & CELL_PAD_SETTING_PRESS_ON)
        for (int k = CELL_PAD_BTN_OFFSET_PRESS_RIGHT; k <= CELL_PAD_BTN_OFFSET_PRESS_R2; k++) d->button[k] = 0;
    if (setting & CELL_PAD_SETTING_SENSOR_ON) {
        d->button[CELL_PAD_BTN_OFFSET_SENSOR_X] = 512;
        d->button[CELL_PAD_BTN_OFFSET_SENSOR_Y] = 399;   /* gravity, as a pad without sensors */
        d->button[CELL_PAD_BTN_OFFSET_SENSOR_Z] = 512;
        d->button[CELL_PAD_BTN_OFFSET_SENSOR_G] = 512;
    }
}

/* HLE args are GUEST effective addresses; guest structs are BIG-ENDIAN. The
 * vm_write helpers from ppu_memory.h translate + byte-swap. (cellPad was
 * written for host pointers and was never actually invoked until its NIDs
 * were fixed.) These used to be redeclared here with a 64-bit address
 * parameter, which conflicts with the header now that it is included. */

s32 cellPadGetData(u32 port_no, CellPadData* data_guest)
{
    { static int _once = 0;
      if (!_once++) printf("[cellPad] GetData polling begins (port %u)\n", port_no); }
    if (!s_pad_initialized)
        return CELL_PAD_ERROR_NOT_OPENED;

    if (port_no >= s_max_connect || !data_guest)
        return CELL_PAD_ERROR_INVALID_PARAMETER;

    /* Build in a local host struct, then copy to guest memory big-endian. */
    CellPadData _d; CellPadData* data = &_d;
    memset(data, 0, sizeof(CellPadData));

    /* Poll fresh state */
    pad_poll_backend();

    /* YDKJ_INJECT_PAD: the game's wait loop polls the pad (cellPadSetActDirect /
     * GetData) -- if it's parked on a "press button" prompt after loading, no
     * host input means it waits forever. Inject a real button PULSE (CROSS+START+
     * CIRCLE) so it advances. Legit input simulation, not forged pixels. */
    /* NOTE: cache getenv() -- this runs on every poll from multiple threads, and the
     * uncached version crashed deterministically (varying fault address = race). Every
     * other probe in this tree uses the cached `static int x=-1` pattern; match it. */
    static int  s_inj   = -1;
    static u16  s_btn   = 0x0008u;   /* default START */
    static long s_delay = 3000;
    if (s_inj < 0) {
        s_inj = getenv("YDKJ_INJECT_PAD") ? 1 : 0;
        const char* be = getenv("YDKJ_PAD_BTN");   if (be) s_btn   = (u16)strtoul(be,0,0);
        const char* de = getenv("YDKJ_PAD_DELAY"); if (de) s_delay = strtol(de,0,0);
    }
    /* Gate on WALL-CLOCK, not poll count: the game polls the pad hundreds of thousands
     * of times inside an early wait loop, so any count-based delay fires during init
     * (crash: guest ctr=0x0005F8A0 r3=0 -- button handler on an unconstructed object).
     * YDKJ_PAD_DELAY is now SECONDS to wait before the first injected press. */
    if (s_inj && port_no < PAD_MAX_HOST_PORTS) {
        static long _pc = 0; _pc++;
        /* Cheap counter gate FIRST: clock() is a slow call and this poll loop is hammered
         * by the guest from multiple threads; sampling it every poll perturbs timing. Only
         * consult the clock once every 256 polls, and never after arming. */
        static int     s_armed = 0;
        static clock_t s_t0    = 0;
        if (!s_armed) {
            if ((_pc & 0xFF) == 0) {
                if (!s_t0) s_t0 = clock();
                else if ((double)(clock() - s_t0) / (double)CLOCKS_PER_SEC >= (double)s_delay) s_armed = 1;
            }
            goto skip_inject;
        }
        u16 btn = s_btn; long delay = 0;
        /* Delay past init, then a single clean pulse every ~180 calls (press 15, release 165). */
        if (_pc > delay) {
            long ph = (_pc - delay) % 180;
            if (ph < 15) s_host_state[port_no].buttons |= btn;
            else         s_host_state[port_no].buttons &= ~btn;
            s_host_state[port_no].connected = 1;
        }
    }
skip_inject: ;

    if (port_no >= PAD_MAX_HOST_PORTS || (!s_host_state[port_no].connected && port_no != 0)) {
        goto emit;   /* data stays zeroed -> len=0 */
    }
    /* port 0 is always a valid (virtual) pad; s_host_state[0] is neutral if no
     * physical device, which yields no-buttons-pressed data below. */

    {
    PadHostState* hs = &s_host_state[port_no];
    u32 setting = s_port_setting[port_no];

    /* Determine data length based on port settings */
    s32 len = CELL_PAD_LEN_CHANGE_DEFAULT;
    if (setting & CELL_PAD_SETTING_SENSOR_ON)
        len = CELL_PAD_LEN_CHANGE_SENSOR_ON;
    else if (setting & CELL_PAD_SETTING_PRESS_ON)
        len = CELL_PAD_LEN_CHANGE_PRESS_ON;

    data->len = len;
    /* button[0] is reserved and 0 on hardware; button[1] carries the pad mode
     * in its high nibble (0x7) and len/2 in its low one. GH3 drops any packet
     * whose button[0] is non-zero -- with len (8) there, every press was
     * received and thrown away, and "Press any button" never advanced. */
    data->button[0] = 0;
    data->button[1] = (u16)(0x70 | ((len / 2) & 0xF));

    /* Digital buttons. hs->buttons packs both halves into one 16-bit mask
     * (SELECT=bit0..LEFT=bit7 = DIGITAL1; L2=bit8..SQUARE=bit15 = DIGITAL2).
     * Split correctly — writing the whole value into DIGITAL1 with DIGITAL2=0
     * left every face button (cross/circle/triangle/square, L1/L2/R1/R2) dead.
     * (via sagemono, PR #42) */
    data->button[CELL_PAD_BTN_OFFSET_DIGITAL1] = (u16)(hs->buttons & 0xFF);
    data->button[CELL_PAD_BTN_OFFSET_DIGITAL2] = (u16)((hs->buttons >> 8) & 0xFF);

    /* PAD_AUTOPRESS: headless bring-up input -- pulse CROSS then START every few
     * seconds of polling so boot screens that wait for input advance without a
     * human at the pad. Env-gated test scaffolding, off by default. */
    { static int s_ap = -1; static unsigned s_apn = 0;
      if (s_ap < 0) s_ap = getenv("PAD_AUTOPRESS") ? 1 : 0;
      if (s_ap && port_no == 0) {
          unsigned ph = s_apn++ % 240;
          if (ph < 12)
              data->button[CELL_PAD_BTN_OFFSET_DIGITAL2] |= 0x40;   /* CROSS */
          else if (ph >= 120 && ph < 132)
              data->button[CELL_PAD_BTN_OFFSET_DIGITAL1] |= 0x08;   /* START */
      } }

    /* PAD_SCRIPT="<sec>:<mask>,<sec>:<mask>,..." -- press a NAMED button at a
     * given wall-clock second, each held ~250 ms. PAD_AUTOPRESS only pulses
     * CROSS and START, which is enough to clear a "press start" screen but not
     * to navigate a menu: You Don't Know Jack needs DOWN to move off its name
     * field before CROSS means anything. Masks are CELL_PAD_CTRL_* packed as
     * (DIGITAL2 << 8) | DIGITAL1: START 0x0008, UP 0x0010, DOWN 0x0040,
     * LEFT 0x0080, RIGHT 0x0020, CROSS 0x4000, CIRCLE 0x2000, TRIANGLE 0x1000.
     * Legit input simulation on the same footing as PAD_AUTOPRESS/PAD_STICK. */
    { static int s_sc = -1;
      static struct { double t; unsigned mask; } ev[32]; static int n_ev = 0;
      static unsigned long long t0 = 0;   /* not ULONGLONG: this builds on POSIX too */
      if (s_sc < 0) {
          s_sc = 0;
          const char* e = getenv("PAD_SCRIPT");
          if (e && *e) {
              s_sc = 1; t0 = GetTickCount64();
              const char* p = e;
              while (*p && n_ev < 32) {
                  double t = strtod(p, (char**)&p);
                  if (*p == ':') p++;
                  unsigned m = (unsigned)strtoul(p, (char**)&p, 0);
                  ev[n_ev].t = t; ev[n_ev].mask = m; n_ev++;
                  while (*p == ',' || *p == ' ') p++;
              }
              printf("[cellPad] PAD_SCRIPT: %d event(s)\n", n_ev);
          }
      }
      if (s_sc && port_no == 0) {
          double now = (double)(GetTickCount64() - t0) / 1000.0;
          /* Latch, do not window. A fixed time window is missed whenever the
           * title stops polling the pad for longer than the window (it does
           * exactly that on a loading screen), so the press silently never
           * happens. Fire on the first poll at or after the event time and
           * hold it for a fixed number of polls, which is what a real press
           * looks like regardless of poll rate. */
          static int fired[32], held[32];
          for (int i = 0; i < n_ev; i++) {
              if (!fired[i] && now >= ev[i].t) { fired[i] = 1; held[i] = 40; }
              if (held[i] > 0) {
                  held[i]--;
                  data->button[CELL_PAD_BTN_OFFSET_DIGITAL1] |= (u16)(ev[i].mask & 0xFF);
                  data->button[CELL_PAD_BTN_OFFSET_DIGITAL2] |= (u16)((ev[i].mask >> 8) & 0xFF);
                  static int said[32];
                  if (!said[i]) { said[i] = 1;
                      printf("[cellPad] PAD_SCRIPT t=%.1fs press 0x%04X\n", ev[i].t, ev[i].mask); }
              }
          }
      } }

    /* PAD_FILE=<path> -- closed-loop input. Each poll, if the file holds a
     * button mask (same encoding as PAD_SCRIPT), press it for a fixed number
     * of polls and empty the file. A driver outside the process can then look
     * at the log or a frame dump, decide which screen the title is on, and
     * write the next button -- which a fixed time schedule cannot do, because
     * a menu system with several screens wanders when driven blind.
     *
     *   echo 0x0008 > pad.txt    # START
     *   echo 0x4000 > pad.txt    # CROSS
     *   echo 0x0040 4 > pad.txt  # DOWN for 4 polls (menus auto-repeat a
     *                            # long hold; the default is 40)
     */
    { static int s_pf = -1; static char pf_path[512];
      static unsigned held_mask = 0; static int held_n = 0;
      if (s_pf < 0) { const char* e = getenv("PAD_FILE");
                      s_pf = (e && *e) ? 1 : 0;
                      if (s_pf) { strncpy(pf_path, e, sizeof pf_path - 1); pf_path[sizeof pf_path - 1] = 0; } }
      if (s_pf && port_no == 0) {
          if (held_n <= 0) {
              FILE* f = fopen(pf_path, "rb");
              if (f) {
                  char buf[64]; buf[0] = 0;
                  if (fgets(buf, sizeof buf, f)) {
                      char* rest;
                      unsigned m = (unsigned)strtoul(buf, &rest, 0);
                      int n = (int)strtol(rest, 0, 0);
                      if (m) { held_mask = m; held_n = n > 0 ? n : 40;
                               printf("[cellPad] PAD_FILE press 0x%04X\n", m); fflush(stdout); }
                  }
                  fclose(f);
                  if (held_n > 0) { FILE* w = fopen(pf_path, "wb"); if (w) fclose(w); }
              }
          }
          if (held_n > 0) { held_n--;
              data->button[CELL_PAD_BTN_OFFSET_DIGITAL1] |= (u16)(held_mask & 0xFF);
              data->button[CELL_PAD_BTN_OFFSET_DIGITAL2] |= (u16)((held_mask >> 8) & 0xFF); }
      } }

    /* Analog sticks */
    /* PAD_STICK="lx,ly,rx,ry" (0-255, 128 = centred): hold the analog sticks at
     * fixed positions. Rubber Ducky drives its camera from the sticks and never
     * moves on its own, so with no host pad the view is frozen wherever it
     * started -- which can leave the subject of the demo off-screen or too far
     * away to make out. Legit input simulation, same footing as YDKJ_INJECT_PAD. */
    { static int s_st = -1;
      static unsigned char s_v[4] = {128,128,128,128};
      /* Optional 5th/6th fields: the seconds the hold starts and ends, so the menus
       * before gameplay are not driven by it (PAD_STICK="128,0,128,128,300,320"). */
      static double s_from = 0, s_until = 1e30; static unsigned long long s_t0 = 0;
      if (!s_t0) s_t0 = GetTickCount64();
      if (s_st < 0) { const char* e = getenv("PAD_STICK");
        s_st = e ? 1 : 0;
        if (e) { int a=128,b=128,c=128,d=128;
                 sscanf(e, "%d,%d,%d,%d,%lf,%lf", &a,&b,&c,&d,&s_from,&s_until);
                 s_v[0]=(unsigned char)a; s_v[1]=(unsigned char)b;
                 s_v[2]=(unsigned char)c; s_v[3]=(unsigned char)d; } }
      if (s_st && (double)(GetTickCount64() - s_t0) / 1000.0 >= s_from && (double)(GetTickCount64() - s_t0) / 1000.0 < s_until) { hs->analog_lx = s_v[0]; hs->analog_ly = s_v[1];
                  hs->analog_rx = s_v[2]; hs->analog_ry = s_v[3];
                  hs->connected = 1; }
      /* PAD_STICKS="<from>-<until>:lx,ly,rx,ry|..." (";" also separates) -- timed stick holds
       * (seconds since the first poll, same clock as PAD_STICK), so one run can
       * answer a sequence of on-screen prompts ("look up", then "move"). */
      { static volatile int sn = -1; static struct { double a, b; unsigned char v[4]; } sg[16];
        /* Parsed once, by whichever polling thread gets here first; the others
         * see sn < 0 until the count is published (cellPadGetData runs on
         * several threads). */
        static volatile long s_parse = 0;
        if (sn < 0 && _InterlockedCompareExchange(&s_parse, 1, 0) == 0) {
          const char* e = getenv("PAD_STICKS"); int n = 0;
          while (e && *e && n < 16) { double a = 0, b = 0; int v0 = 128, v1 = 128, v2 = 128, v3 = 128;
            if (sscanf(e, "%lf-%lf:%d,%d,%d,%d", &a, &b, &v0, &v1, &v2, &v3) == 6) {
              sg[n].a = a; sg[n].b = b; sg[n].v[0] = (unsigned char)v0; sg[n].v[1] = (unsigned char)v1;
              sg[n].v[2] = (unsigned char)v2; sg[n].v[3] = (unsigned char)v3; n++; }
            e = strpbrk(e, ";|"); if (e) e++; }
          if (n) printf("[cellPad] PAD_STICKS: %d segment(s)\n", n);
          _ReadWriteBarrier();
          sn = n; }
        if (sn > 0) { double el = (double)(GetTickCount64() - s_t0) / 1000.0;
          /* PAD_STICKS_REPEAT="<start>,<period>": from <start> on, replay the
           * schedule's [start, start+period) window forever -- prompts appear at
           * run-dependent times, so a fixed schedule can miss one. */
          { static double rs = -1, rp = 0;
            if (rs < 0) { const char* e = getenv("PAD_STICKS_REPEAT"); rs = 1e30;
                          if (e && sscanf(e, "%lf,%lf", &rs, &rp) != 2) rs = 1e30; }
            if (rp > 0 && el >= rs) el = rs + fmod(el - rs, rp); }
          static int lastk = -2; int k = -1;
          for (int i = 0; i < sn; i++) if (el >= sg[i].a && el < sg[i].b) { k = i; break; }
          if (k >= 0) { hs->analog_lx = sg[k].v[0]; hs->analog_ly = sg[k].v[1];
                        hs->analog_rx = sg[k].v[2]; hs->analog_ry = sg[k].v[3]; hs->connected = 1; }
          if (k != lastk) { lastk = k;
            if (k >= 0) printf("[cellPad] PAD_STICKS t=%.1fs segment %d: l=(%u,%u) r=(%u,%u)\n", el, k,
                               sg[k].v[0], sg[k].v[1], sg[k].v[2], sg[k].v[3]);
            else printf("[cellPad] PAD_STICKS t=%.1fs centred\n", el);
            fflush(stdout); } } }
      /* PAD_SWEEP=<seconds per step>: walk the sticks through a fixed set of
       * deflections instead of holding one. Guessing a single stick position and
       * re-running costs ~5 minutes a try; a sweep answers "can input move the
       * camera anywhere useful" in one run, and the frame dumps say which step
       * paid off. Steps: centre, each left-stick direction, then each right. */
      { static int sw = -1; static clock_t t0 = 0;
        if (sw < 0) { const char* e = getenv("PAD_SWEEP");
                      sw = e ? atoi(e) : 0; if (sw < 0) sw = 0; }
        if (sw) {
            static const unsigned char steps[9][4] = {
                {128,128,128,128},
                {128,  0,128,128}, {128,255,128,128},
                {  0,128,128,128}, {255,128,128,128},
                {128,128,128,  0}, {128,128,128,255},
                {128,128,  0,128}, {128,128,255,128},
            };
            if (!t0) t0 = clock();
            long el = (long)((double)(clock() - t0) / (double)CLOCKS_PER_SEC);
            int k = (int)((el / (sw > 0 ? sw : 1)) % 9);
            hs->analog_lx = steps[k][0]; hs->analog_ly = steps[k][1];
            hs->analog_rx = steps[k][2]; hs->analog_ry = steps[k][3];
            hs->connected = 1;
            { static int lastk = -1;
              if (k != lastk) { lastk = k;
                fprintf(stderr, "[PADSWEEP] step %d: l=(%u,%u) r=(%u,%u)%c", k,
                        steps[k][0], steps[k][1], steps[k][2], steps[k][3], 10); } }
        } } }
    data->button[CELL_PAD_BTN_OFFSET_ANALOG_RIGHT_X] = hs->analog_rx;
    data->button[CELL_PAD_BTN_OFFSET_ANALOG_RIGHT_Y] = hs->analog_ry;
    data->button[CELL_PAD_BTN_OFFSET_ANALOG_LEFT_X]  = hs->analog_lx;
    data->button[CELL_PAD_BTN_OFFSET_ANALOG_LEFT_Y]  = hs->analog_ly;

    /* Pressure-sensitive buttons (only meaningful if PRESS_ON) */
    if (setting & CELL_PAD_SETTING_PRESS_ON) {
        data->button[CELL_PAD_BTN_OFFSET_PRESS_RIGHT]    = hs->press_right;
        data->button[CELL_PAD_BTN_OFFSET_PRESS_LEFT]     = hs->press_left;
        data->button[CELL_PAD_BTN_OFFSET_PRESS_UP]       = hs->press_up;
        data->button[CELL_PAD_BTN_OFFSET_PRESS_DOWN]     = hs->press_down;
        data->button[CELL_PAD_BTN_OFFSET_PRESS_TRIANGLE] = hs->press_triangle;
        data->button[CELL_PAD_BTN_OFFSET_PRESS_CIRCLE]   = hs->press_circle;
        data->button[CELL_PAD_BTN_OFFSET_PRESS_CROSS]    = hs->press_cross;
        data->button[CELL_PAD_BTN_OFFSET_PRESS_SQUARE]   = hs->press_square;
        data->button[CELL_PAD_BTN_OFFSET_PRESS_L1]       = hs->press_l1;
        data->button[CELL_PAD_BTN_OFFSET_PRESS_R1]       = hs->press_r1;
        data->button[CELL_PAD_BTN_OFFSET_PRESS_L2]       = hs->trigger_l2;
        data->button[CELL_PAD_BTN_OFFSET_PRESS_R2]       = hs->trigger_r2;
        /* A button whose digital bit is set reads full pressure. Injected
         * input (PAD_FILE/PAD_SCRIPT/PAD_AUTOPRESS, keyboard) only sets the
         * digital bits, and the host values above zeroed any pressure it had
         * written -- so a title keying its menus off the pressure words (GH3,
         * Tornado Outbreak's title screen) never saw the press. A button the
         * controller itself holds keeps the controller's value: a DUALSHOCK
         * 3's real pressure, an analog trigger's travel. */
        static const struct { u8 word; u8 bit; u8 off; } pm[] = {
            { CELL_PAD_BTN_OFFSET_DIGITAL1, 0x20, CELL_PAD_BTN_OFFSET_PRESS_RIGHT },
            { CELL_PAD_BTN_OFFSET_DIGITAL1, 0x80, CELL_PAD_BTN_OFFSET_PRESS_LEFT },
            { CELL_PAD_BTN_OFFSET_DIGITAL1, 0x10, CELL_PAD_BTN_OFFSET_PRESS_UP },
            { CELL_PAD_BTN_OFFSET_DIGITAL1, 0x40, CELL_PAD_BTN_OFFSET_PRESS_DOWN },
            { CELL_PAD_BTN_OFFSET_DIGITAL2, 0x10, CELL_PAD_BTN_OFFSET_PRESS_TRIANGLE },
            { CELL_PAD_BTN_OFFSET_DIGITAL2, 0x20, CELL_PAD_BTN_OFFSET_PRESS_CIRCLE },
            { CELL_PAD_BTN_OFFSET_DIGITAL2, 0x40, CELL_PAD_BTN_OFFSET_PRESS_CROSS },
            { CELL_PAD_BTN_OFFSET_DIGITAL2, 0x80, CELL_PAD_BTN_OFFSET_PRESS_SQUARE },
            { CELL_PAD_BTN_OFFSET_DIGITAL2, 0x04, CELL_PAD_BTN_OFFSET_PRESS_L1 },
            { CELL_PAD_BTN_OFFSET_DIGITAL2, 0x08, CELL_PAD_BTN_OFFSET_PRESS_R1 },
            { CELL_PAD_BTN_OFFSET_DIGITAL2, 0x01, CELL_PAD_BTN_OFFSET_PRESS_L2 },
            { CELL_PAD_BTN_OFFSET_DIGITAL2, 0x02, CELL_PAD_BTN_OFFSET_PRESS_R2 } };
        for (unsigned k = 0; k < sizeof pm / sizeof pm[0]; k++) {
            unsigned hbit = pm[k].word == CELL_PAD_BTN_OFFSET_DIGITAL1 ? pm[k].bit : (unsigned)pm[k].bit << 8;
            if ((data->button[pm[k].word] & pm[k].bit) && data->button[pm[k].off] < 255 &&
                (!(hs->buttons & hbit) || !data->button[pm[k].off]))
                data->button[pm[k].off] = 255;
        }
    }

    /* Sensor data (only meaningful if SENSOR_ON) */
    if (setting & CELL_PAD_SETTING_SENSOR_ON) {
        /* A controller's own motion sensors, in SIXAXIS units; without them
         * a pad lying still: accelerometer at rest (512 = 0 g), gravity on Y. */
        int m = hs->has_motion;
        data->button[CELL_PAD_BTN_OFFSET_SENSOR_X] = m ? hs->sensor_x : 512;
        data->button[CELL_PAD_BTN_OFFSET_SENSOR_Y] = m ? hs->sensor_y : 399; /* gravity */
        data->button[CELL_PAD_BTN_OFFSET_SENSOR_Z] = m ? hs->sensor_z : 512;
        data->button[CELL_PAD_BTN_OFFSET_SENSOR_G] = m ? hs->sensor_g : 512;
    }
    }  /* end connected block */

emit:
    /* The system has the controllers (cellPad_host_intercept): neutral, the
     * scripted input above included; the packet cadence is unchanged. */
    if (s_icpt && data->len > 0 && port_no < CELL_PAD_MAX_PORT_NUM)
        pad_neutral_data(data, s_port_setting[port_no]);
    /* A non-zero len means "here is a CHANGE packet" -- the constant is literally
     * named CELL_PAD_LEN_CHANGE_DEFAULT. Hardware reports len = 0 once the port
     * has nothing new, and titles DRAIN on that: The Simpsons Arcade Game's
     * input stage is
     *
     *     while (cellPadGetData(port, &d) == CELL_OK && d.len > 0) { ... }
     *
     * (func_0013CFA8, loop 0x13D648 -> 0x13D040). Reporting a change on every
     * call made that loop infinite: the main thread pegged one core inside
     * libpad and the title never got past its first rendered screen.
     *
     * So hand out one packet per host report and report len = 0 for any read
     * after that until the next one arrives (pad_poll_backend sets the flag when
     * it actually re-polls, every PAD_POLL_INTERVAL_MS). That is what the
     * hardware does: a pad streams reports at a fixed rate whether or not
     * anything changed, and libpad buffers them.
     *
     * Reporting only on CHANGE instead is wrong and was tried: a HELD button
     * produces exactly one packet, so a title that reads button[] only when
     * len > 0 sees the press for a single frame and then sees nothing. In this
     * game that came out as jump being the only control that seemed to work and
     * attack firing once.
     *
     * PAD_ALWAYS_CHANGE=1 restores the old always-a-packet behaviour. */
    {
        static int always = -1;
        if (always < 0) always = getenv("PAD_ALWAYS_CHANGE") ? 1 : 0;
        if (!always && port_no < PAD_MAX_HOST_PORTS && data->len) {
            if (!s_data_fresh[port_no]) data->len = 0;   /* nothing new: end the drain */
            else                        s_data_fresh[port_no] = 0;
        }
    }
    {
        unsigned int ea = (unsigned int)(uintptr_t)data_guest;
        vm_write32((unsigned long long)ea + 0, (unsigned int)data->len);   /* len (s32) */
        for (int _i = 0; _i < CELL_PAD_MAX_CODES; _i++)                    /* button[] u16 */
            vm_write16((unsigned long long)ea + 4 + (unsigned int)_i * 2, data->button[_i]);
    }
    return CELL_OK;
}

/* cellPadGetInfo (v1 API, NID 0x3AAAD464) — used by PSL1GHT's ioPadGetInfo.
 * Layout (RPCS3 cellPad.h CellPadInfo, all big-endian):
 *   +0x00 u32 max_connect        +0x04 u32 now_connect   +0x08 u32 system_info
 *   +0x0C u16 vendor_id[127]     +0x10A u16 product_id[127] +0x208 u8 status[127]
 *   (CELL_MAX_PADS / PSL1GHT MAX_PADS = 127 -- NOT 7; see below)
 * Leaving this unimplemented let the guest read stack garbage as pad state and
 * run off into the weeds before ever reaching gcm init. */
s32 cellPadGetInfo(CellPadInfo2* info)
{
    uint32_t gaddr = (uint32_t)(uintptr_t)info;
    if (!s_pad_initialized)
        return CELL_PAD_ERROR_NOT_OPENED;
    if (!gaddr)
        return CELL_PAD_ERROR_INVALID_PARAMETER;

    pad_poll_backend();

    /* Present a virtual pad on port 0 when nothing physical is attached, the
     * same as cellPadGetInfo2 does.
     *
     * The two entry points disagreed: GetInfo2 carried the fallback and GetInfo
     * did not, so which one a title imports decided whether it believed a
     * controller existed. The Orange Box's chooser imports GetInfo (v1) and
     * never GetInfo2, so it saw zero pads, opened "SIXAXIS wireless controller
     * not detected", took the auto-OK, and opened it again -- forever, before
     * it ever finished booting. Both entry points describe the same hardware
     * and have to answer the same way. */
    u32 connected = 0;
    for (u32 i = 0; i < s_max_connect && i < PAD_MAX_HOST_PORTS; i++)
        if (s_host_state[i].connected || i == 0) connected++;

    vm_write32(gaddr + 0x00, s_max_connect);
    vm_write32(gaddr + 0x04, connected);
    vm_write32(gaddr + 0x08, pad_system_info());       /* system_info: 0 unless intercepted */
    /* CellPadInfo (v1) sizes its arrays by CELL_MAX_PADS = 127, not by the 7
     * ports: vendor_id[127] @0x0C, product_id[127] @0x10A, status[127] @0x208.
     * Packed for 7 ports, status landed at 0x28 and GH3 -- which reads
     * info+0x208+port -- saw port 0 disconnected and never polled the pad. */
    for (u32 i = 0; i < CELL_PAD_MAX_PORT_NUM; i++) {
        int on = (i < s_max_connect && i < PAD_MAX_HOST_PORTS &&
                  (s_host_state[i].connected || i == 0));
        vm_write16(gaddr + 0x00C + i * 2, on ? 0x054C : 0);   /* vendor: Sony  */
        vm_write16(gaddr + 0x10A + i * 2, on ? 0x0268 : 0);   /* product: DS3  */
        /* CellPadInfo's status[] is CONNECTED / DISCONNECTED only: a title
         * written against it compares with CELL_PAD_STATUS_CONNECTED (1), and
         * 3 would read as "no controller". The pending ASSIGN_CHANGES is
         * consumed, not reported -- what RPCS3's cellPadGetInfo does. */
        if (i < s_max_connect) (void)pad_assign_change(i);
        vm_write8(gaddr + 0x208 + i, on ? CELL_PAD_STATUS_CONNECTED : CELL_PAD_STATUS_DISCONNECTED);
    }
    return CELL_OK;
}

s32 cellPadGetInfo2(CellPadInfo2* info_guest)
{
    if (!s_pad_initialized)
        return CELL_PAD_ERROR_NOT_OPENED;

    if (!info_guest)
        return CELL_PAD_ERROR_INVALID_PARAMETER;

    /* Poll to get latest connection state */
    pad_poll_backend();

    /* Build in a local host struct, then copy to guest memory big-endian. */
    CellPadInfo2 _in; CellPadInfo2* info = &_in;
    memset(info, 0, sizeof(CellPadInfo2));
    info->max_connect = s_max_connect;
    info->system_info = pad_system_info();   /* 0 unless the system intercepts */

    u32 connected = 0;
    for (u32 i = 0; i < s_max_connect && i < PAD_MAX_HOST_PORTS; i++) {
        /* Always present a virtual pad on port 0 (standard emulator behavior) so
         * boot flows that block until a controller is connected can proceed even
         * with no physical device attached. */
        if (s_host_state[i].connected || i == 0) {
            info->port_status[i]       = CELL_PAD_STATUS_CONNECTED | pad_assign_change(i);
            info->port_setting[i]      = s_port_setting[i];
            info->device_capability[i] = CELL_PAD_CAPABILITY_PS3_CONFORMITY
                                       | CELL_PAD_CAPABILITY_PRESS_MODE
                                       | CELL_PAD_CAPABILITY_SENSOR_MODE
                                       | CELL_PAD_CAPABILITY_HP_ANALOG_STICK
                                       | CELL_PAD_CAPABILITY_ACTUATOR;
            info->device_type[i]       = CELL_PAD_DEV_TYPE_STANDARD;
            connected++;
        } else {
            info->port_status[i] = CELL_PAD_STATUS_DISCONNECTED | pad_assign_change(i);
        }
    }
    info->now_connect = connected;

    /* copy to guest big-endian (CellPadInfo2 is all u32 fields) */
    {
        unsigned int ea = (unsigned int)(uintptr_t)info_guest;
        for (unsigned int _o = 0; _o < sizeof(CellPadInfo2); _o += 4)
            vm_write32((unsigned long long)ea + _o, *(u32*)((char*)info + _o));
    }
    return CELL_OK;
}

/* cellPadPeriphGetInfo -- the peripheral-class view of the pad ports (NID
 * 0x4CC9B68D). LBP polls this during boot; leaving it unresolved returned
 * CELL_OK with the caller's CellPadPeriphInfo left as uninitialised stack
 * garbage, so the game read junk port_status/pclass_type for all 7 ports.
 *
 * Layout (SDK cell/pad/pad_codes.h) -- all u32, so the whole struct marshals
 * big-endian in one sweep like cellPadGetInfo2:
 *   max_connect, now_connect, system_info,
 *   port_status[7], port_setting[7], device_capability[7],
 *   device_type[7], pclass_type[7], pclass_profile[7]
 * We report a standard DUALSHOCK-class pad (pclass_type STANDARD = 0, no
 * profile bits) mirroring the ports cellPadGetInfo2 already reports. */
s32 cellPadPeriphGetInfo(CellPadPeriphInfo* info_guest)
{
    if (!s_pad_initialized)
        return CELL_PAD_ERROR_NOT_OPENED;
    if (!info_guest)
        return CELL_PAD_ERROR_INVALID_PARAMETER;

    pad_poll_backend();

    CellPadPeriphInfo _in; CellPadPeriphInfo* info = &_in;
    memset(info, 0, sizeof(CellPadPeriphInfo));
    info->max_connect = s_max_connect;
    info->system_info = pad_system_info();

    u32 connected = 0;
    for (u32 i = 0; i < s_max_connect && i < CELL_PAD_MAX_PORT_NUM; i++) {
        /* Same virtual-pad-on-port-0 rule as cellPadGetInfo2, so both views of
         * the ports agree (a game that cross-checks them must see one truth). */
        if ((i < PAD_MAX_HOST_PORTS && s_host_state[i].connected) || i == 0) {
            info->port_status[i]       = CELL_PAD_STATUS_CONNECTED | pad_assign_change(i);
            info->port_setting[i]      = s_port_setting[i];
            info->device_capability[i] = CELL_PAD_CAPABILITY_PS3_CONFORMITY
                                       | CELL_PAD_CAPABILITY_PRESS_MODE
                                       | CELL_PAD_CAPABILITY_SENSOR_MODE
                                       | CELL_PAD_CAPABILITY_HP_ANALOG_STICK
                                       | CELL_PAD_CAPABILITY_ACTUATOR;
            info->device_type[i]       = CELL_PAD_DEV_TYPE_STANDARD;
            info->pclass_type[i]       = CELL_PAD_PCLASS_TYPE_STANDARD;
            info->pclass_profile[i]    = 0;
            connected++;
        } else {
            info->port_status[i] = CELL_PAD_STATUS_DISCONNECTED | pad_assign_change(i);
        }
    }
    info->now_connect = connected;

    { unsigned int ea = (unsigned int)(uintptr_t)info_guest;
      for (unsigned int _o = 0; _o < sizeof(CellPadPeriphInfo); _o += 4)
          vm_write32((unsigned long long)ea + _o, *(u32*)((char*)info + _o)); }

    { static int _n = 0;
      if (_n++ < 2)
          printf("[cellPad] PeriphGetInfo(max=%u now=%u) -> STANDARD class\n",
                 info->max_connect, connected); }
    return CELL_OK;
}

s32 cellPadSetPortSetting(u32 port_no, u32 port_setting)
{
    printf("[cellPad] SetPortSetting(port=%u, setting=0x%X)\n",
           port_no, port_setting);

    if (!s_pad_initialized)
        return CELL_PAD_ERROR_NOT_OPENED;

    if (port_no >= CELL_PAD_MAX_PORT_NUM)
        return CELL_PAD_ERROR_INVALID_PARAMETER;

    s_port_setting[port_no] = port_setting;
    return CELL_OK;
}

/* cellPadInfoPressMode (NID 0x0E2DFAAD) / cellPadSetPressMode (NID 0xF83F8182)
 *
 * Press mode makes the digital buttons report an analog 0..255 pressure in the
 * extended part of CellPadData. A DS3 supports it, and the virtual pad reported
 * by cellPadGetInfo/GetInfo2 already advertises CELL_PAD_CAPABILITY_PRESS_MODE,
 * so these have to agree with that claim rather than fall through to the
 * unresolved-NID path.
 *
 * Info returns 1 when the port supports press mode; Set toggles it, recorded in
 * the same s_port_setting word cellPadSetPortSetting uses so a title that reads
 * the setting back sees what it asked for. */
s32 cellPadInfoPressMode(u32 port_no)
{
    if (!s_pad_initialized)
        return CELL_PAD_ERROR_NOT_OPENED;
    if (port_no >= CELL_PAD_MAX_PORT_NUM)
        return CELL_PAD_ERROR_INVALID_PARAMETER;
    return 1;                                  /* supported */
}

s32 cellPadSetPressMode(u32 port_no, u32 mode)
{
    if (!s_pad_initialized)
        return CELL_PAD_ERROR_NOT_OPENED;
    if (port_no >= CELL_PAD_MAX_PORT_NUM)
        return CELL_PAD_ERROR_INVALID_PARAMETER;
    if (mode)
        s_port_setting[port_no] |= CELL_PAD_SETTING_PRESS_ON;
    else
        s_port_setting[port_no] &= ~(u32)CELL_PAD_SETTING_PRESS_ON;
    return CELL_OK;
}

s32 cellPadGetCapabilityInfo(u32 port_no, CellPadCapabilityInfo* info)
{
    if (!s_pad_initialized)
        return CELL_PAD_ERROR_NOT_OPENED;

    if (port_no >= CELL_PAD_MAX_PORT_NUM || !info)
        return CELL_PAD_ERROR_INVALID_PARAMETER;

    u32 info_ea = (u32)(uintptr_t)info;
    for (u32 i = 0; i < CELL_PAD_MAX_CODES; i++)
        vm_write32(info_ea + i * 4, 0);

    /* Report standard DualShock 3 capabilities */
    vm_write32(info_ea, CELL_PAD_CAPABILITY_PS3_CONFORMITY
                        | CELL_PAD_CAPABILITY_PRESS_MODE
                        | CELL_PAD_CAPABILITY_SENSOR_MODE
                        | CELL_PAD_CAPABILITY_HP_ANALOG_STICK
                        | CELL_PAD_CAPABILITY_ACTUATOR);

    return CELL_OK;
}

s32 cellPadSetActDirect(u32 port_no, CellPadActParam* param)
{
    if (!s_pad_initialized)
        return CELL_PAD_ERROR_NOT_OPENED;

    if (port_no >= CELL_PAD_MAX_PORT_NUM || !param)
        return CELL_PAD_ERROR_INVALID_PARAMETER;

    param = GUEST_PTR(param, CellPadActParam*);

#if PAD_BACKEND_HOST
    /* DS3 semantics: the small motor is on/off (0/1), the large one 0..255.
     * Never blocks: the controller's own thread writes the output report
     * (a port with no controller ignores it). While the system intercepts
     * the motors stay off; the request is kept and sent when it ends. */
    s_act[port_no][0] = param->motor[CELL_PAD_ACTUATOR_PARAM_SMALL];
    s_act[port_no][1] = param->motor[CELL_PAD_ACTUATOR_PARAM_LARGE];
    s_act_set[port_no] = 1;
    if (!s_icpt)
        padhost_set_actuator((int)port_no, param->motor[CELL_PAD_ACTUATOR_PARAM_SMALL],
                             param->motor[CELL_PAD_ACTUATOR_PARAM_LARGE]);
#endif

#if PAD_BACKEND_SDL2
    if (port_no < PAD_MAX_HOST_PORTS && s_sdl_controllers[port_no]) {
        SDL_GameControllerRumble(
            s_sdl_controllers[port_no],
            (Uint16)(param->motor[CELL_PAD_ACTUATOR_PARAM_LARGE] * 257),
            (Uint16)(param->motor[CELL_PAD_ACTUATOR_PARAM_SMALL] * 257),
            100 /* duration ms */
        );
    }
#endif

    return CELL_OK;
}

s32 cellPadClearBuf(u32 port_no)
{
    if (!s_pad_initialized)
        return CELL_PAD_ERROR_NOT_OPENED;

    if (port_no >= CELL_PAD_MAX_PORT_NUM)
        return CELL_PAD_ERROR_INVALID_PARAMETER;

    /* Nothing to clear in our implementation -- state is polled fresh */
    return CELL_OK;
}

/* ---------------------------------------------------------------------------
 * Save states: cellPad's part of the PAD_ section (runtime/savestate/
 * ss_state.h, engine design 6.2)
 *
 * The section is registered in cellKb.c, which writes this list next to the
 * keyboard's and the mouse's: this file only describes its part (no call
 * into the save-state engine), so the cellPad host test still links without
 * it. The guest-visible values: initialised, max_connect, every port's
 * setting word (CELL_PAD_SETTING_PRESS_ON / SENSOR_ON: the press and sensor
 * modes) and the title's last motor request per port (s_act, which a load
 * sends again, as the end of an intercept does). The rest is the host's and
 * a load keeps it (design 6.1, library rule (b)): the controllers and their
 * snapshots (s_host_state, s_was: the next poll rebuilds them), the
 * keyboard/mouse mapping, the window's capture and the hotkeys.
 * -----------------------------------------------------------------------*/
static const ss_field k_pad_ss_fields[] = {
    SS_FIELD(s_pad_initialized), SS_FIELD(s_max_connect), SS_FIELD(s_port_setting),
    SS_FIELD(s_act), SS_FIELD(s_act_set),
};
const ss_list cellPad_ss_list = SS_LIST("pad", k_pad_ss_fields);

/* A load (M4c; cellKb.c reads the image, ss_read_fields writes the list
 * above straight back). Teardown, every guest thread gone: the library's
 * boot state -- not initialised, no port settings, no motor request. The host
 * side stays: the controllers, the keyboard/mouse table, the capture, the
 * hotkeys. */
void cellPad_ss_teardown(void)
{
    s_pad_initialized = 0;
    s_max_connect = 0;
    memset(s_port_setting, 0, sizeof(s_port_setting));
    memset(s_act, 0, sizeof(s_act));
    memset(s_act_set, 0, sizeof(s_act_set));
}

/* After the "pad" record is back: the reports start over. The next poll is
 * a fresh report on every port and says once more what is plugged in now (a
 * state's controllers are not this session's); nothing pressed or moved
 * before the load reaches the loaded game -- the latched taps, the mouse
 * motion, the kbm filter and the stick arbitration go, and the first report
 * counts as a focus gain, so a key held across the load stays ignored until
 * it is released (the existing rule). The motors get the loaded state's
 * request (off where it made none) unless the window menu has the pads: the
 * end of that intercept sends it. 0, or -1 with why. */
int cellPad_ss_restore_done(char* why, size_t n)
{
    if (s_max_connect > CELL_PAD_MAX_PORT_NUM) {
        snprintf(why, n, "pad.s_max_connect: %u above the %d ports", s_max_connect, CELL_PAD_MAX_PORT_NUM);
        return -1;
    }
    for (int i = 0; i < PAD_MAX_HOST_PORTS; i++) {
        s_data_fresh[i] = 1;
        InterlockedExchange(&s_assign_changed[i], 0);
    }
#if PAD_BACKEND_HOST
    s_was_valid = 0;
#endif
#if PAD_DESKTOP_WIN32
    for (int i = 0; i < 8; i++) InterlockedExchange(&s_kbm_latch[i], 0);
    InterlockedExchange(&s_kbm_mdx, 0);
    InterlockedExchange(&s_kbm_mdy, 0);
    InterlockedExchange(&s_kbm_wheel, 0);
    s_kbm_was_focused = 0;
    kbm_runtime_reset(&s_kbm_rt);
    kbm_arb_reset(&s_kbm_arb);
#endif
#if PAD_BACKEND_HOST
    if (!s_icpt)
        for (int i = 0; i < PAD_MAX_HOST_PORTS; i++)
            padhost_set_actuator(i, s_act_set[i] ? s_act[i][0] : 0, s_act_set[i] ? s_act[i][1] : 0);
#endif
    return 0;
}

/* The world runs again: a loaded state that has the pad initialised, in a
 * session that never ran cellPadInit, gets the backend now (it may take a
 * moment to open the controllers; not inside the load's pause). */
void cellPad_ss_after_release(void)
{
    if (!s_pad_initialized || s_pad_backend_up) return;
    printf("[cellPad] save state: the loaded state has the pad initialised -- opening the controllers\n");
    fflush(stdout);
    pad_init_backend();
}

int cellPad_host_skip_requested(void)
{
    static uint64_t s_start_hold_ms = 0;
    uint32_t btns = s_host_state[0].buttons;
#if PAD_BACKEND_HOST
    {
        PadHostPortState st;
        if (padhost_get(0, &st))
            btns |= st.buttons;
    }
#endif
    const uint32_t combo = CELL_PAD_CTRL_L1 | CELL_PAD_CTRL_R1 | CELL_PAD_CTRL_START;
    if ((btns & combo) == combo)
        return 1;
    if (btns & CELL_PAD_CTRL_START) {
        uint64_t now_ms = 0;
#ifdef _WIN32
        now_ms = (uint64_t)GetTickCount64();
#else
        struct timespec ts;
        if (clock_gettime(CLOCK_MONOTONIC, &ts) == 0)
            now_ms = (uint64_t)ts.tv_sec * 1000ULL + (uint64_t)(ts.tv_nsec / 1000000L);
#endif
        if (s_start_hold_ms == 0) {
            s_start_hold_ms = now_ms ? now_ms : 1;
        } else if (now_ms >= s_start_hold_ms && (now_ms - s_start_hold_ms) >= 500ULL) {
            return 1;
        }
    } else {
        s_start_hold_ms = 0;
    }
    return 0;
}
