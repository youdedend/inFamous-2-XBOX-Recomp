/*
 * ps3recomp - host game controllers -> PS3 pad ports
 *
 * The device manager behind cellPad on Windows: finds the physical controllers
 * (XInput slots and HID game controllers), gives each a PS3 pad port, runs one
 * reader thread per HID device and keeps the latest state of every port in a
 * snapshot that cellPadGetData can copy without ever touching a driver.
 *
 *   cellPad.c                    pad_host_win.c                 drivers
 *   ---------                    --------------                 -------
 *   padhost_get(port)  <-------  per-port snapshot  <--------   parse()      (reader thread)
 *   padhost_set_actuator ------> wanted motors ---- wake ---->  build_output (reader thread)
 *   padhost_generation <-------  port assignment changes
 *
 * Drivers (libs/input/pad_hid_*.c) translate one controller
 * family's reports into PadHostPortState, in PS3 conventions, and build its
 * output reports (rumble, lightbar, player LEDs). They never see threads,
 * handles or ports beyond what is passed in: every call into a driver for a
 * given device comes from that device's own thread, so priv[] needs no lock.
 *
 * Driver rules:
 *   - parse() gets the device's previous RAW state (neutral before the first
 *     report: sticks 128, sensors neutral, battery 255), so a report that
 *     carries only part of the state may update only that part. Report raw
 *     stick values: the manager applies the user's radial deadzone itself.
 *     It also fills connected/kind/bus/vid/pid/seq; the driver need not.
 *     Returns 1 = state updated, 0 = nothing (other report id, ...), -1 = a
 *     receiver with no controller behind it right now (the DS4 USB wireless
 *     adapter): its port is released until parse() returns 1 again.
 *   - padhost_dev_read() is for open() and close(); while the read loop runs
 *     it owns the input stream.
 *   - On Windows a HID read always returns in_len bytes: shorter reports are
 *     zero-padded to the longest input report, report id in rep[0].
 *   - build_output() returns one output report (rep[0] = report id) that the
 *     manager writes with padhost_dev_write(), or 0. port is 0..6, always a
 *     real port (a device without a port gets no output at all).
 *   - close() turns motors off and releases LEDs. It can run on the
 *     ExitProcess path with every other thread already gone: it must not wait
 *     for other threads, create threads or print.
 *
 * The non-Windows build gets stubs (nothing connected), so drivers that call
 * the helpers still link; cellPad keeps its SDL2 backend there.
 */

#ifndef PS3RECOMP_PAD_HOST_H
#define PS3RECOMP_PAD_HOST_H

#include "ps3emu/ps3types.h"

#ifdef __cplusplus
extern "C" {
#endif

#define PADHOST_MAX_PORTS 7

enum {
    PADHOST_KIND_NONE,
    PADHOST_KIND_XINPUT,
    PADHOST_KIND_DS3,
    PADHOST_KIND_DS4,
    PADHOST_KIND_DUALSENSE,
    PADHOST_KIND_SWITCH_PRO,
    PADHOST_KIND_GENERIC,
    PADHOST_KIND_COUNT
};

enum { PADHOST_BUS_USB, PADHOST_BUS_BT, PADHOST_BUS_OTHER };

/* press[] indices -- the order of the PS3 pressure words (button[8..19]). */
enum {
    PADHOST_PRESS_RIGHT, PADHOST_PRESS_LEFT, PADHOST_PRESS_UP, PADHOST_PRESS_DOWN,
    PADHOST_PRESS_TRIANGLE, PADHOST_PRESS_CIRCLE, PADHOST_PRESS_CROSS, PADHOST_PRESS_SQUARE,
    PADHOST_PRESS_L1, PADHOST_PRESS_R1, PADHOST_PRESS_L2, PADHOST_PRESS_R2,
    PADHOST_PRESS_COUNT
};

/* Sixaxis words of a pad lying still and flat -- the values cellPad has
 * always reported, and what a port without motion sensors reads. */
#define PADHOST_SENSOR_NEUTRAL_X 512
#define PADHOST_SENSOR_NEUTRAL_Y 399
#define PADHOST_SENSOR_NEUTRAL_Z 512
#define PADHOST_SENSOR_NEUTRAL_G 512

typedef struct {            /* one port's latest state, PS3 conventions */
    int connected, kind, bus; u16 vid, pid;
    u16 buttons;            /* CELL_PAD_CTRL_* packed (DIGITAL2<<8)|DIGITAL1, as cellPad.c's PadHostState */
    u8  ps;                 /* PS / Guide / Home pressed */
    u8  lx, ly, rx, ry;     /* 0..255, 128 centre, up = 0 */
    u8  press[12];          /* right,left,up,down,triangle,circle,cross,square,l1,r1,l2,r2: 0..255; analog triggers carry their value; buttons without pressure read 255 when down */
    u8  has_pressure, has_motion;
    u16 sensor_x, sensor_y, sensor_z, sensor_g;  /* PS3 SIXAXIS units, 10-bit, 512 = zero; neutral defaults when !has_motion */
    u8  battery;            /* 0..100, 255 = unknown */
    u32 seq;                /* bumps on every input report */
    u32 assign_seq;         /* manager-owned: bumps whenever the port is given to a device or
                             * released, so an unplug + replug between two reads still shows */
} PadHostPortState;

typedef struct PadHostDevice {   /* manager-owned; drivers keep private state in priv[] */
    void* handle; int bus; u16 vid, pid, version; u16 usage_page, usage;
    int in_len, out_len, feat_len;   /* HIDP_CAPS byte lengths incl. report id */
    void* preparsed;                 /* PHIDP_PREPARSED_DATA (NULL for a virtual device) */
    const char* path; int port;      /* assigned PS3 port, -1 none */
    unsigned char priv[2048];
    /* --- additions to the shared contract --- */
    char serial[64];      /* identity for getting the same port back on reconnect. The
                           * manager fills it from HidD_GetSerialNumberString (over
                           * Bluetooth that is the MAC); a driver may overwrite it in
                           * open(), e.g. with the MAC read from a feature report, so
                           * USB and Bluetooth connections of one pad count as one. */
    char name[64];        /* product string, for the log; a driver may overwrite it */
    int  out_refresh_ms;  /* set in open() if the device stops rumbling unless the
                           * output is repeated: build_output is re-sent this often
                           * while a motor runs. 0 = only on change. */
    int  out_set_report;  /* set in open() if the device ignores output reports on its
                           * interrupt pipe (a DUALSHOCK 3 under the stock HID driver):
                           * padhost_dev_write then sends them as SET_REPORT on the
                           * control pipe (IOCTL_HID_SET_OUTPUT_REPORT) only. */
    int  streams;         /* set by the driver (any time) while the device sends input
                           * reports continuously (DS4 / DualSense full reports, Switch
                           * 0x30), 0 when it reports only on change. Over Bluetooth the
                           * manager then takes a second without a report as a lost link:
                           * the port's input is released and the output re-sent. */
} PadHostDevice;

/* open() result for a device the driver matched but will not drive (a
 * DsHidMini pressure-only side collection, a HID "joystick" with too few
 * inputs): listed as not used and never re-opened while it stays plugged in.
 * Any other non-zero result is a failure, retried with a backoff. */
#define PADHOST_OPEN_DECLINED 2

typedef struct {
    const char* name; int kind;
    int  (*match)(const PadHostDevice* d);                         /* >0 = claim (highest wins), 0 = no */
    int  (*open)(PadHostDevice* d);                                /* handshake / mode switch / calibration; 0 ok,
                                                                    * PADHOST_OPEN_DECLINED, else failed */
    int  (*parse)(PadHostDevice* d, const unsigned char* rep, int len, PadHostPortState* st); /* 1 = st updated, 0 = no, -1 = receiver idle */
    int  (*build_output)(PadHostDevice* d, u8 small_motor, u8 large_motor, int port, unsigned char* out, int cap); /* bytes to write, 0 = none */
    void (*close)(PadHostDevice* d);                               /* motors off, LEDs released */
} PadHostDriver;

/* ---------------------------------------------------------------------------
 * Helpers for drivers. All usable inside open() (it runs on the device's own
 * thread before the read loop starts), parse(), build_output() and close().
 * -----------------------------------------------------------------------*/
int padhost_dev_read(PadHostDevice* d, unsigned char* buf, int cap, int timeout_ms);   /* bytes or -1 (error / timeout) */
int padhost_dev_write(PadHostDevice* d, const unsigned char* buf, int len);           /* output report, WriteFile then IOCTL_HID_SET_OUTPUT_REPORT fallback
                                                                                         * (only the latter with out_set_report); len or -1 */
int padhost_dev_get_feature(PadHostDevice* d, unsigned char* buf, int len);           /* buf[0] = report id; bytes or -1 */
int padhost_dev_set_feature(PadHostDevice* d, const unsigned char* buf, int len);     /* len or -1 */
unsigned padhost_crc32(unsigned seed, const unsigned char* p, int n);                 /* zlib crc32(): seed 0 to start, chainable */

/* Port identity for LEDs, so every family shows the same thing for a port:
 * PS4/PS5 lightbar colours (blue, red, green, pink, then orange, cyan, white),
 * and the PS3's own player-LED numbering on four LEDs (ports 4..6 light LED 4
 * plus LED 1/2/3). Mask bit 0 = LED 1. */
void     padhost_port_color(int port, u8* r, u8* g, u8* b);
unsigned padhost_port_led_mask(int port);

/* Neutral state: sticks 128, nothing pressed, neutral sensors, battery unknown. */
void padhost_state_neutral(PadHostPortState* st);

/* Verbose per-device logging (PAD_LOG=1). padhost_logf prints "[padhost] ..."
 * and is silent on the ExitProcess path. */
#if defined(__GNUC__) || defined(__clang__)
#define PADHOST_PRINTF(a, b) __attribute__((format(printf, a, b)))
#else
#define PADHOST_PRINTF(a, b)
#endif
int  padhost_log_enabled(void);
void padhost_logf(const char* fmt, ...) PADHOST_PRINTF(1, 2);

/* ---------------------------------------------------------------------------
 * Public API for cellPad.c
 * -----------------------------------------------------------------------*/
void padhost_init(void);        /* enumerate, start threads; returns once the controllers present now are open
                                 * and on their ports (at most ~2 s; a slower one arrives as a hotplug). Those
                                 * get ports by class, whichever opened first: XInput pads, then the
                                 * PlayStation / Nintendo drivers' pads, then other HID gamepads, then HID
                                 * joysticks / multi-axis devices -- so port 0 is a gamepad if there is one.
                                 * Virtual pads (a remapper's copy: ViGEm / SCP bus, Steam Input) come after
                                 * all of those, and with prefer_physical (default) one that duplicates a
                                 * physical pad gets no port at all while that pad is connected */
void padhost_shutdown(void);    /* motors off, LEDs released, threads joined, handles closed; idempotent,
                                 * safe from atexit and from the ExitProcess path. Registered with atexit by
                                 * padhost_init; a bare ExitProcess still gets HID motors off / LEDs released
                                 * from a TLS callback, but XInput is already shut down by then, so call this
                                 * before a direct ExitProcess to stop an Xbox pad's rumble too. */
int  padhost_get(int port, PadHostPortState* out);              /* lock-cheap snapshot, never blocks on I/O; returns connected */
void padhost_set_actuator(int port, u8 small_motor, u8 large_motor); /* non-blocking; small = on/off (0/1 from the guest), large = 0..255 */
unsigned padhost_generation(void);                              /* bumps on any port assignment change */
/* Who is on a port, for logs and notices: "DualSense (USB)", "Xbox controller (XInput)",
 * "virtual Xbox controller (ViGEm bus)". 1 = a controller is there, 0 = none,
 * -1 = the manager is busy right now (never waits: ask again on the next poll). */
int  padhost_port_describe(int port, char* buf, int n);

extern const PadHostDriver padhost_drv_ds3, padhost_drv_ds4, padhost_drv_dualsense,
                           padhost_drv_switchpro, padhost_drv_generic;

/* Extra drivers (tests, padprobe's raw dump). Before or after padhost_init;
 * at most 8. Built-in drivers are always registered. */
int padhost_register_driver(const PadHostDriver* drv);

/* The HID drivers linked in and registered (XInput is built in, not listed). */
int padhost_drivers(const PadHostDriver** out, int max);

/* ---------------------------------------------------------------------------
 * Configuration
 *
 * Environment (read by padhost_init, and they win over everything else):
 *   PAD_NO_HOST=1        no physical controllers at all (benchmark determinism)
 *   PAD_BACKENDS=list    xinput,ds3,ds4,dualsense,switchpro,generic | all | none;
 *                        "-name" removes one ("all,-generic")
 *   PAD_DEADZONE=pct     radial stick deadzone in percent, 0 = raw (default: 24 for
 *                        XInput pads, as XInput recommends; 8 for the others)
 *   PAD_FOCUS_ONLY=1     neutral input while no window of this process is foreground
 *   PAD_PREFER_PHYSICAL=0  keep virtual duplicates on ports (see prefer_physical)
 *   PAD_LOG=1            verbose per-device logging
 *   PAD_HOST="k=v|k=v"   any key below
 *
 * Keys (case, spaces, '_', '-' and '.' ignored; an optional "controller" /
 * "gamepad" / "pad" prefix is accepted, so "controller_deadzone" == "deadzone"):
 *   controllers=1/0  backends=list  deadzone=pct  deadzone_left=pct
 *   deadzone_right=pct  focus_only=0/1  rumble=pct (0 off, 100 default, max 200;
 *   a number is always a percentage, on/off/yes/no mean 100/0)
 *   trigger_threshold=pct (XInput L2/R2 digital bit, default ~12)
 *   log=0/1  readonly=0/1 (never write to a controller: no output or feature writes)
 *   motion=1/0 (0: motion sensors ignored, every port reads a pad lying still)
 *   prefer_physical=1/0 (1: a virtual pad -- DS4Windows / DualSenseX / BetterJoy /
 *   x360ce on the ViGEm bus, SCP, Steam Input -- that duplicates a physical
 *   PlayStation / Nintendo / HID pad gets no port while that pad is connected, and
 *   takes over if it goes; 0: virtual pads are ordinary pads, the old behaviour)
 * Keys beginning with ds3/ds4/dualsense/switchpro/switch/generic/xinput/map
 * are stored for the drivers: padhost_config_get() returns them.
 * ---------------------------------------------------------------------------*/

/* 1 = applied (or stored for a driver), 0 = not a controller key, -1 = bad value.
 * Callable before or after padhost_init; an environment variable for the same
 * setting keeps precedence. Backends/controllers changes after init take effect
 * immediately (devices of a disabled backend are closed, others re-probed). */
int padhost_config_set(const char* key, const char* value);

/* Stored value of a key (any key padhost_config_set accepted), or NULL. The
 * pointer stays valid until that key is set again. */
const char* padhost_config_get(const char* key);

/* "name = value" lines ('#'/';' comments). In a section whose name starts with
 * "controller" or "gamepad" ([controller], [gamepads], [Controller settings]
 * -- the sections pad_kbm.h leaves alone) every line is a controller key; elsewhere only
 * names starting with "controller" are taken and the rest is left to whoever
 * owns them (the keyboard/mouse table). env_style: '|' and ';' also end a line.
 * warn gets one message per bad line. Returns the number of bad lines. */
int padhost_config_parse_text(const char* text, int env_style, void (*warn)(const char* msg));

int padhost_backend_enabled(int kind);

/* ---------------------------------------------------------------------------
 * Introspection (padprobe, logs)
 * -----------------------------------------------------------------------*/
typedef struct {
    int  claimed;         /* 1 = driven by a driver / XInput, 0 = seen but not used */
    int  idle;            /* claimed receiver with no controller behind it */
    int  kind, bus, port; /* port -1 = none (unclaimed, or waiting for a free port) */
    u16  vid, pid, usage_page, usage;
    u8   battery;
    char driver[40];      /* driver name, or why it is not used */
    char name[64];
    char path[200];
    int  hidden;          /* claimed virtual duplicate kept off the ports (prefer_physical) */
    char virt[32];        /* a virtual pad: what made it ("ViGEm bus", "Steam Input", ...), else "" */
} PadHostDeviceInfo;

int  padhost_enum_devices(PadHostDeviceInfo* out, int max);   /* returns the count (may exceed max) */
void padhost_log_devices(const char* why);                     /* the device list, as printed at startup / hotplug */
const char* padhost_kind_name(int kind);
const char* padhost_bus_name(int bus);

/* ---------------------------------------------------------------------------
 * Virtual devices: a driver run end to end (open -> port -> parse -> output ->
 * close) on its own device thread, with reports and feature replies supplied
 * by the caller and output reports captured. For tests and for validating a
 * driver's Bluetooth path with synthesized reports. Need padhost_init first;
 * not affected by PAD_NO_HOST / PAD_BACKENDS. Not safe against a concurrent
 * detach of the same id.
 * -----------------------------------------------------------------------*/
int  padhost_virtual_attach(const PadHostDriver* drv, int bus, u16 vid, u16 pid,
                            const char* serial, int in_len, int out_len);   /* id > 0, or -1 (open failed) */
/* Queue features first, then attach, if the driver's open() reads them: */
int  padhost_virtual_prepare(const PadHostDriver* drv, int bus, u16 vid, u16 pid,
                             const char* serial, int in_len, int out_len);  /* id, device not started */
int  padhost_virtual_start(int id);                                         /* 0 ok, -1 open failed */
void padhost_virtual_set_feature(int id, const unsigned char* rep, int len);  /* reply for get_feature(rep[0]) */
int  padhost_virtual_feed(int id, const unsigned char* rep, int len);        /* returns once parsed; 0 ok */
int  padhost_virtual_last_output(int id, unsigned char* buf, int cap, int* count); /* last write's bytes; count = writes so far */
int  padhost_virtual_last_feature_set(int id, unsigned char* buf, int cap, int* count);
int  padhost_virtual_port(int id);
void padhost_virtual_detach(int id);   /* unplug: returns once the port is released */

#ifdef __cplusplus
}
#endif

#endif /* PS3RECOMP_PAD_HOST_H */
