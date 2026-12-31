/*
 * ps3recomp - Sony controllers on the host: DualShock 3, DualShock 4, DualSense
 *
 * Three pad_host.h drivers (padhost_drv_ds3, padhost_drv_ds4,
 * padhost_drv_dualsense). Each turns its family's HID input reports into a
 * PadHostPortState in PS3 conventions and builds the family's output report
 * (rumble, lightbar colour, player LEDs). There is no Win32 in this file: all
 * device I/O goes through the padhost_dev_* helpers, so it compiles on every
 * platform (pad_host.h stubs them out where there is no HID manager).
 *
 * Where the protocol facts come from (each cross-checked against a second
 * source where one exists):
 *   Linux drivers/hid/hid-playstation.c  DS4 / DualSense report layouts, IMU
 *       calibration, output report flags, Bluetooth CRC seeds, battery, the
 *       DS4 wireless adapter's connection bit, DualSense player LED patterns.
 *   Linux drivers/hid/hid-sony.c  DS3 report 0x01 layout, battery, the
 *       GET_REPORT 0xF2 "operational" trick, output report 0x01, LED table.
 *   SDL src/joystick/hidapi/SDL_hidapi_ps4.c / _ps5.c  the simple Bluetooth
 *       report (10 bytes) and switching to the full one.
 *   RPCS3 rpcs3/Input/{ds3,ds4,dualsense}_pad_handler.cpp, Emu/Io/pad_types.h
 *       the conversion to SIXAXIS units (MOTION_ONE_G = 113, gyro 123/90),
 *       its sign conventions, and the DS3 layout under Sony's Windows driver.
 *   DsHidMini driver/DsHid.c, HID.FeatureReport.c, HID.Reports.c, driver/HID/,
 *       docs/MOTION.md  how the DS3 is exposed on Windows (see the DS3 part).
 *
 * Configuration (padhost_config_get: PAD_HOST="k=v|..." or input.ini's
 * [controller] section; case does not matter). A button list is names joined
 * by '+' (select l3 r3 start up right down left l2 r2 l1 r1 triangle circle
 * cross square ps none) or a CELL_PAD_CTRL mask like PAD_SCRIPT's ("0x4000").
 *   ds4_touchpad / dualsense_touchpad   touchpad click presses (default select)
 *   dualsense_mute                      mic-mute button presses (default none)
 *   dualsense_edge_left_paddle / _right_paddle / _left_fn / _right_fn
 *                                       DualSense Edge back buttons (default none)
 *   ds4_lightbar / dualsense_lightbar   port (default: the port's colour), off, RRGGBB
 *   dualsense_player_leds               port (default) or off
 *   dualsense_vibration                 auto (default: v2 on Edge / update >= 0x0224, both
 *                                       from 0x0215, else v1), v1, v2 or both
 * Deadzones, rumble strength and read-only mode belong to the manager.
 */

#include "pad_host.h"
#include "cellPad.h"     /* CELL_PAD_CTRL_* */

#include <stddef.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define SONY_VID 0x054C

/* ---------------------------------------------------------------------------
 * Shared helpers
 * -----------------------------------------------------------------------*/

static int sony_s16le(const u8* p) { return (int)(int16_t)(u16)(p[0] | (p[1] << 8)); }
static unsigned sony_u16le(const u8* p) { return (unsigned)(p[0] | (p[1] << 8)); }
static unsigned sony_u32le(const u8* p)
{
    return (unsigned)p[0] | ((unsigned)p[1] << 8) | ((unsigned)p[2] << 16) | ((unsigned)p[3] << 24);
}
static void sony_put_u32le(u8* p, unsigned v)
{
    p[0] = (u8)v; p[1] = (u8)(v >> 8); p[2] = (u8)(v >> 16); p[3] = (u8)(v >> 24);
}

/* RPCS3 Clamp0To1023: clamp, then truncate. */
static u16 sony_clamp1023(float v)
{
    if (!(v > 0.0f)) return 0;
    if (v > 1023.0f) return 1023;
    return (u16)v;
}

/* Bluetooth reports of the DS4 and the DualSense end in a CRC-32 (zlib
 * polynomial) taken over one "seed" byte -- the BT HID transaction header the
 * pad saw: 0xA1 input, 0xA2 output, 0xA3 feature -- followed by the report
 * from its id up to the CRC field. */
static unsigned sony_bt_crc(u8 seed, const u8* p, int n)
{
    return padhost_crc32(padhost_crc32(0, &seed, 1), p, n);
}

/* n = whole report length, CRC included (stored little-endian at the end). */
static int sony_bt_crc_ok(u8 seed, const u8* rep, int n)
{
    return n >= 5 && sony_bt_crc(seed, rep, n - 4) == sony_u32le(rep + n - 4);
}

/* Buffer size for a GET_FEATURE: Windows wants at least the collection's
 * longest feature report. */
static int sony_feat_len(const PadHostDevice* d, int want, int cap)
{
    int n = d->feat_len > want ? d->feat_len : want;
    return n > cap ? cap : n;
}

/* Output report size: the report's own size, raised to the collection's
 * declared output length (Windows writes exactly that many bytes) when the
 * caller's buffer allows. */
static int sony_out_len(const PadHostDevice* d, int natural, int cap)
{
    int n = d->out_len > natural ? d->out_len : natural;
    return n <= cap ? n : (natural <= cap ? natural : 0);
}

/* Bluetooth framing, decided from the collection's longest input report: a
 * USB DS4/DualSense declares 64 bytes, Bluetooth declares more (DS4 547,
 * DualSense 78). The bus the manager detected only breaks a tie. */
static int sony_detect_bt(const PadHostDevice* d, int usb_in_len)
{
    if (d->in_len > usb_in_len) return 1;
    if (d->in_len == usb_in_len) return 0;
    return d->bus == PADHOST_BUS_BT;
}

/* Hat switch (0 = up, clockwise, >= 8 released) -> PS3 d-pad bits. */
static u16 sony_hat_to_dpad(unsigned hat)
{
    static const u16 m[8] = {
        CELL_PAD_CTRL_UP, CELL_PAD_CTRL_UP | CELL_PAD_CTRL_RIGHT, CELL_PAD_CTRL_RIGHT,
        CELL_PAD_CTRL_DOWN | CELL_PAD_CTRL_RIGHT, CELL_PAD_CTRL_DOWN,
        CELL_PAD_CTRL_DOWN | CELL_PAD_CTRL_LEFT, CELL_PAD_CTRL_LEFT,
        CELL_PAD_CTRL_UP | CELL_PAD_CTRL_LEFT };
    return hat < 8 ? m[hat] : 0;
}

/* Config values are compared without regard to case. */
static int sony_is(const char* v, const char* word)
{
    if (!v) return 0;
    for (; *v && *word; v++, word++) {
        char c = *v;
        if (c >= 'A' && c <= 'Z') c = (char)(c - 'A' + 'a');
        if (c != *word) return 0;
    }
    return !*v && !*word;
}

/* A button mapping target: CELL_PAD_CTRL_* bits, plus this bit for PS. */
#define SONY_MAP_PS 0x10000u

/* "select", "start+cross", "ps", "none", or a number ("0x4000", CELL_PAD_CTRL
 * mask, (DIGITAL2 << 8) | DIGITAL1 like PAD_SCRIPT). Unknown words -> dflt. */
static unsigned sony_parse_buttons(const char* s, unsigned dflt)
{
    static const struct { const char* name; unsigned bit; } names[] = {
        { "select", CELL_PAD_CTRL_SELECT }, { "l3", CELL_PAD_CTRL_L3 }, { "r3", CELL_PAD_CTRL_R3 },
        { "start", CELL_PAD_CTRL_START }, { "up", CELL_PAD_CTRL_UP }, { "right", CELL_PAD_CTRL_RIGHT },
        { "down", CELL_PAD_CTRL_DOWN }, { "left", CELL_PAD_CTRL_LEFT }, { "l2", CELL_PAD_CTRL_L2 },
        { "r2", CELL_PAD_CTRL_R2 }, { "l1", CELL_PAD_CTRL_L1 }, { "r1", CELL_PAD_CTRL_R1 },
        { "triangle", CELL_PAD_CTRL_TRIANGLE }, { "circle", CELL_PAD_CTRL_CIRCLE },
        { "cross", CELL_PAD_CTRL_CROSS }, { "square", CELL_PAD_CTRL_SQUARE },
        { "ps", SONY_MAP_PS }, { "none", 0 }, { "off", 0 },
    };
    if (!s) return dflt;
    unsigned mask = 0;
    while (*s) {
        while (*s == ' ' || *s == '+' || *s == ',' || *s == '|') s++;
        if (!*s) break;
        char w[16]; int n = 0;
        while (*s && *s != ' ' && *s != '+' && *s != ',' && *s != '|') {
            char c = *s++;
            if (n < (int)sizeof w - 1) w[n++] = (char)((c >= 'A' && c <= 'Z') ? c - 'A' + 'a' : c);
        }
        w[n] = 0;
        if (w[0] >= '0' && w[0] <= '9') {
            char* end; unsigned long v = strtoul(w, &end, 0);
            if (*end) return dflt;
            mask |= (unsigned)v & (0xFFFFu | SONY_MAP_PS);
            continue;
        }
        unsigned k = 0;
        while (k < sizeof names / sizeof names[0] && strcmp(names[k].name, w)) k++;
        if (k == sizeof names / sizeof names[0]) return dflt;
        mask |= names[k].bit;
    }
    return mask;
}

static unsigned sony_cfg_buttons(const char* key, unsigned dflt)
{
    const char* v = padhost_config_get(key);
    unsigned m = sony_parse_buttons(v, dflt);
    if (v && m == dflt && sony_parse_buttons(v, dflt ^ 1u) != m)
        padhost_logf("%s=\"%s\": not a button list, using the default\n", key, v);
    return m;
}

/* Lightbar setting: "port" (default: the port's colour), "off", or "RRGGBB". */
enum { SONY_LIGHT_PORT, SONY_LIGHT_OFF, SONY_LIGHT_FIXED };
static int sony_cfg_light(const char* key, u8 rgb[3])
{
    const char* v = padhost_config_get(key);
    if (!v || !*v || sony_is(v, "port") || sony_is(v, "on") || sony_is(v, "1")) return SONY_LIGHT_PORT;
    if (sony_is(v, "off") || sony_is(v, "0") || sony_is(v, "none")) return SONY_LIGHT_OFF;
    const char* h = v[0] == '#' ? v + 1 : v;
    char* end; unsigned long c = strtoul(h, &end, 16);
    if (strlen(h) == 6 && !*end) {
        rgb[0] = (u8)(c >> 16); rgb[1] = (u8)(c >> 8); rgb[2] = (u8)c;
        return SONY_LIGHT_FIXED;
    }
    padhost_logf("%s=\"%s\": expected port, off or RRGGBB\n", key, v);
    return SONY_LIGHT_PORT;
}

static void sony_light_rgb(int mode, const u8 fixed[3], int port, u8* r, u8* g, u8* b)
{
    if (mode == SONY_LIGHT_FIXED) { *r = fixed[0]; *g = fixed[1]; *b = fixed[2]; return; }
    *r = *g = *b = 0;
    if (mode == SONY_LIGHT_PORT && port >= 0) padhost_port_color(port, r, g, b);
}

/* Pressure words for a pad without pressure-sensitive buttons: full pressure
 * while the digital bit is down, the analog triggers carry their value. */
static void sony_digital_press(PadHostPortState* st, u8 l2, u8 r2)
{
    static const struct { u16 bit; u8 idx; } m[] = {
        { CELL_PAD_CTRL_RIGHT, PADHOST_PRESS_RIGHT }, { CELL_PAD_CTRL_LEFT, PADHOST_PRESS_LEFT },
        { CELL_PAD_CTRL_UP, PADHOST_PRESS_UP }, { CELL_PAD_CTRL_DOWN, PADHOST_PRESS_DOWN },
        { CELL_PAD_CTRL_TRIANGLE, PADHOST_PRESS_TRIANGLE }, { CELL_PAD_CTRL_CIRCLE, PADHOST_PRESS_CIRCLE },
        { CELL_PAD_CTRL_CROSS, PADHOST_PRESS_CROSS }, { CELL_PAD_CTRL_SQUARE, PADHOST_PRESS_SQUARE },
        { CELL_PAD_CTRL_L1, PADHOST_PRESS_L1 }, { CELL_PAD_CTRL_R1, PADHOST_PRESS_R1 },
    };
    for (unsigned i = 0; i < sizeof m / sizeof m[0]; i++)
        st->press[m[i].idx] = (st->buttons & m[i].bit) ? 255 : 0;
    st->press[PADHOST_PRESS_L2] = l2;
    st->press[PADHOST_PRESS_R2] = r2;
    st->has_pressure = 0;
}

/* OR an extra mapped button (touchpad click, mute, Edge paddles) in. */
static void sony_apply_map(PadHostPortState* st, unsigned map)
{
    st->buttons |= (u16)(map & 0xFFFFu);
    if (map & SONY_MAP_PS) st->ps = 1;
}

/* The DS4 / DualSense button bytes: [0] hat + face, [1] shoulders, sticks,
 * Share/Create (SELECT), Options (START), [2] PS, touchpad click (+ DualSense
 * mute and Edge buttons, handled by the caller). */
static void sony_ds45_buttons(const u8* b, unsigned touch_map, PadHostPortState* st)
{
    u16 v = sony_hat_to_dpad(b[0] & 0x0F);
    if (b[0] & 0x10) v |= CELL_PAD_CTRL_SQUARE;
    if (b[0] & 0x20) v |= CELL_PAD_CTRL_CROSS;
    if (b[0] & 0x40) v |= CELL_PAD_CTRL_CIRCLE;
    if (b[0] & 0x80) v |= CELL_PAD_CTRL_TRIANGLE;
    if (b[1] & 0x01) v |= CELL_PAD_CTRL_L1;
    if (b[1] & 0x02) v |= CELL_PAD_CTRL_R1;
    if (b[1] & 0x04) v |= CELL_PAD_CTRL_L2;
    if (b[1] & 0x08) v |= CELL_PAD_CTRL_R2;
    if (b[1] & 0x10) v |= CELL_PAD_CTRL_SELECT;     /* Share / Create */
    if (b[1] & 0x20) v |= CELL_PAD_CTRL_START;      /* Options */
    if (b[1] & 0x40) v |= CELL_PAD_CTRL_L3;
    if (b[1] & 0x80) v |= CELL_PAD_CTRL_R3;
    st->buttons = v;
    st->ps = (u8)(b[2] & 0x01);
    if (b[2] & 0x02) sony_apply_map(st, touch_map);
}

/* "aa:bb:..": the pad's Bluetooth address, most significant byte first, as 12
 * lowercase hex digits -- the same text for a USB connection (read from a
 * feature report) and a Bluetooth one (the serial string Windows reports), so
 * the manager gives a pad its port back when it switches bus. */
static void sony_mac_serial(PadHostDevice* d, const u8* lsb_first)
{
    static const char hx[] = "0123456789abcdef";
    int nz = 0;
    for (int i = 0; i < 6; i++) nz |= lsb_first[i];
    if (!nz) return;
    for (int i = 0; i < 6; i++) {
        d->serial[i * 2]     = hx[lsb_first[5 - i] >> 4];
        d->serial[i * 2 + 1] = hx[lsb_first[5 - i] & 15];
    }
    d->serial[12] = 0;
}

static void sony_normalize_serial(PadHostDevice* d)
{
    char t[13]; int n = 0;
    for (const char* s = d->serial; *s && n <= 12; s++) {
        char c = *s;
        if (c == ':' || c == '-' || c == ' ') continue;
        if (c >= 'A' && c <= 'F') c = (char)(c - 'A' + 'a');
        if (!((c >= '0' && c <= '9') || (c >= 'a' && c <= 'f'))) return;
        t[n++] = c;
    }
    if (n != 12) return;
    t[12] = 0;
    memcpy(d->serial, t, 13);
}

/* ---------------------------------------------------------------------------
 * IMU calibration (DS4 and DualSense) and the conversion to SIXAXIS units
 *
 * Both pads report gyro (pitch, yaw, roll) and accelerometer (x, y, z) as
 * signed 16-bit counts and keep per-unit calibration in a feature report
 * (DS4: 0x02 over USB, 0x05 over Bluetooth; DualSense: 0x05). Layout, after
 * the report id, little-endian s16:
 *   1 pitch bias, 3 yaw bias, 5 roll bias,
 *   7..17 the six gyro plus/minus readings (order below), 19/21 gyro speed
 *   plus/minus (deg/s the plus/minus readings stand for), 23..33 accel
 *   x+/x-/y+/y-/z+/z- (counts at +1 g / -1 g).
 * The six gyro readings are pitch+, pitch-, yaw+, yaw-, roll+, roll- on a
 * DualSense and a DS4 over USB, but pitch+, yaw+, roll+, pitch-, yaw-, roll- on
 * a DS4 over Bluetooth or behind the wireless adapter (and on some licensed
 * wired pads). Like RPCS3 the order is told apart by sign: in the first, the
 * second reading is a minus one (< 0).
 *
 * Applied as Linux hid-playstation does: deg/s = raw * speed_2x / (|plus -
 * bias| + |minus - bias|) -- the gyro bias is NOT subtracted (the pad already
 * removes it; on the DualSense here the gyro reads 0..2 counts at rest, not the
 * stored bias) -- and g = (raw - (plus - range/2)) * 2 / range with range =
 * plus - minus. A zero/insane denominator falls back to Linux's uncalibrated
 * scale (raw / 16 deg/s, raw / 8192 g), per axis.
 *
 * SIXAXIS units (RPCS3 ds4/dualsense_pad_handler.cpp get_extended_info and
 * pad_types.h): accel word = -a[g] * MOTION_ONE_G(113) + 512 for x, y, z (so a
 * pad lying flat reads y = 399, pad_types.h's DEFAULT_MOTION_Y), gyro word =
 * -yaw[deg/s] * 123 / 90 + 512 (the DS3 gyro's 123 counts per 90 deg/s); the
 * PS3 has only the yaw gyro. Clamped to 0..1023 and truncated, as RPCS3's
 * Clamp0To1023. RPCS3 gets there through its own fixed-point calibration
 * (DS4/DUALSENSE_ACC_RES_PER_G 8192, GYRO_RES_PER_DEG_S 86); the physical
 * units in between make the constants unnecessary here.
 * -----------------------------------------------------------------------*/

typedef struct { float bias, scale; } SonyAxis;   /* physical = (raw - bias) * scale */
typedef struct {
    SonyAxis gyro[3];   /* deg/s: pitch, yaw, roll */
    SonyAxis acc[3];    /* g: x, y, z */
    int      ok;        /* 1 = from the pad's calibration report */
} SonyImuCal;

#define SONY_MOTION_ONE_G   113.0f          /* RPCS3 pad_types.h MOTION_ONE_G */
#define SONY_GYRO_PER_DEG_S (123.0f / 90.0f) /* RPCS3: "The ds3 resolution is 123/90 deg/sec" */

static void sony_cal_default(SonyImuCal* c)
{
    for (int i = 0; i < 3; i++) {
        c->gyro[i].bias = 0.0f; c->gyro[i].scale = 2048.0f / 32767.0f;
        c->acc[i].bias  = 0.0f; c->acc[i].scale  = 4.0f / 32767.0f;
    }
    c->ok = 0;
}

static int sony_iabs(int v) { return v < 0 ? -v : v; }

/* buf = the calibration feature report, report id in buf[0], >= 35 bytes.
 * Returns the number of axes that had to fall back (0 = all good). */
static int sony_cal_parse(const u8* buf, SonyImuCal* c)
{
    int bias[3] = { sony_s16le(buf + 1), sony_s16le(buf + 3), sony_s16le(buf + 5) };
    int plus[3], minus[3];
    if (sony_s16le(buf + 9) < 0) {             /* pitch+, pitch-, yaw+, yaw-, roll+, roll- */
        for (int i = 0; i < 3; i++) { plus[i] = sony_s16le(buf + 7 + 4 * i); minus[i] = sony_s16le(buf + 9 + 4 * i); }
    } else {                                   /* pitch+, yaw+, roll+, pitch-, yaw-, roll- */
        for (int i = 0; i < 3; i++) { plus[i] = sony_s16le(buf + 7 + 2 * i); minus[i] = sony_s16le(buf + 13 + 2 * i); }
    }
    int speed_2x = sony_s16le(buf + 19) + sony_s16le(buf + 21);
    int bad = 0;
    sony_cal_default(c);
    for (int i = 0; i < 3; i++) {
        int den = sony_iabs(plus[i] - bias[i]) + sony_iabs(minus[i] - bias[i]);
        float s = den ? (float)speed_2x / (float)den : 0.0f;
        /* Real pads: ~0.06 deg/s per count (DS4 and DualSense, +-2000 deg/s). */
        if (s > 0.005f && s < 1.0f) c->gyro[i].scale = s;
        else bad++;
    }
    for (int i = 0; i < 3; i++) {
        int p = sony_s16le(buf + 23 + 4 * i), m = sony_s16le(buf + 25 + 4 * i);
        int range = p - m;
        /* Real pads: ~8192 counts per g, so range ~16384. */
        if (range > 2000 && range < 65536) {
            c->acc[i].bias  = (float)(p - range / 2);
            c->acc[i].scale = 2.0f / (float)range;
        } else bad++;
    }
    c->ok = bad < 6;
    return bad;
}

/* g[3] gyro pitch/yaw/roll, a[3] accel x/y/z, raw counts. */
static void sony_motion_to_ps3(const SonyImuCal* c, const int g[3], const int a[3], PadHostPortState* st)
{
    float ax = ((float)a[0] - c->acc[0].bias) * c->acc[0].scale;
    float ay = ((float)a[1] - c->acc[1].bias) * c->acc[1].scale;
    float az = ((float)a[2] - c->acc[2].bias) * c->acc[2].scale;
    float yaw = ((float)g[1] - c->gyro[1].bias) * c->gyro[1].scale;
    st->sensor_x = sony_clamp1023(-ax * SONY_MOTION_ONE_G + 512.0f);
    st->sensor_y = sony_clamp1023(-ay * SONY_MOTION_ONE_G + 512.0f);
    st->sensor_z = sony_clamp1023(-az * SONY_MOTION_ONE_G + 512.0f);
    st->sensor_g = sony_clamp1023(-yaw * SONY_GYRO_PER_DEG_S + 512.0f);
    st->has_motion = 1;
}

static void sony_log_cal(const char* who, const SonyImuCal* c, int bad)
{
    if (!c->ok) { padhost_logf("%s: no IMU calibration, motion uses nominal scales\n", who); return; }
    if (bad) padhost_logf("%s: IMU calibration had %d bad axis value(s), nominal scale used for those\n", who, bad);
    if (padhost_log_enabled())
        padhost_logf("%s: gyro %.4f/%.4f/%.4f deg/s per count, accel 1g = %.0f/%.0f/%.0f counts (bias %.0f/%.0f/%.0f)\n",
                     who, (double)c->gyro[0].scale, (double)c->gyro[1].scale, (double)c->gyro[2].scale,
                     (double)(1.0f / c->acc[0].scale), (double)(1.0f / c->acc[1].scale), (double)(1.0f / c->acc[2].scale),
                     (double)c->acc[0].bias, (double)c->acc[1].bias, (double)c->acc[2].bias);
}

/* Shared state layout checks: priv[] is a byte array in the manager's struct. */
#define SONY_PRIV(T, d) ((T*)(void*)(d)->priv)
#define SONY_PRIV_FITS(T) \
    _Static_assert(sizeof(T) <= sizeof(((PadHostDevice*)0)->priv), #T " does not fit priv[]"); \
    _Static_assert(offsetof(PadHostDevice, priv) % _Alignof(T) == 0, #T " misaligned in priv[]")

/* ===========================================================================
 * DualShock 4  (054C:05C4 v1, 054C:09CC v2, 054C:0BA0 USB wireless adapter)
 *
 * Input: USB report 0x01 (64 bytes) = id + common block. Bluetooth starts in
 * a simple 0x01 report (10 bytes: sticks, buttons, triggers -- no motion, no
 * battery) and sends the full 0x11 report (78 bytes = id, 2 bytes, common
 * block, touch, CRC-32 seed 0xA1) once the host has read feature report 0x02
 * ("in Bluetooth mode feature report 0x02 also changes the state of the
 * controller, so that it sends input reports of type 0x11" -- hid-sony; RPCS3
 * does the same) or written an output report (SDL). On Windows a Bluetooth DS4
 * declares 547-byte input reports (its longest, 0x19), so every report reads
 * as 547 bytes, zero padded.
 * Common block: 0 lx, 1 ly, 2 rx, 3 ry, 4..6 buttons, 7 l2, 8 r2, 9 timestamp,
 * 11 temperature, 12 gyro[3], 18 accel[3], 29 status0 (battery level low
 * nibble, cable bit 4), 30 status1 (adapter: bit 2 = no controller).
 * Output: USB 0x05 (32 bytes), Bluetooth 0x11 (78 bytes, CRC seed 0xA2):
 * flags 0x07 (motors, lightbar, blink), right/weak motor, left/strong motor,
 * R, G, B, blink on, blink off.
 * =========================================================================*/

typedef struct {
    int bt;              /* Bluetooth framing */
    int dongle;          /* 054C:0BA0 */
    int dongle_pad;      /* adapter: -1 unknown, 0 no controller, 1 controller */
    int full_seen;       /* a full report arrived (0x11 / USB 0x01) */
    int simple_n;        /* simple BT reports since the last switch attempt */
    int switch_tries;
    int crc_bad;
    unsigned touch_map;
    int light; u8 light_rgb[3];
    SonyImuCal cal;
} Ds4Priv;
SONY_PRIV_FITS(Ds4Priv);

static int ds4_match(const PadHostDevice* d)
{
    if (d->vid != SONY_VID) return 0;
    if (d->pid != 0x05C4 && d->pid != 0x09CC && d->pid != 0x0BA0) return 0;
    if (d->usage_page && d->usage_page != 0x01) return 0;
    if (d->usage && d->usage != 0x04 && d->usage != 0x05) return 0;
    return 100;
}

static int ds4_read_calibration(PadHostDevice* d, Ds4Priv* p)
{
    u8 buf[1024];
    const u8 id = p->bt ? 0x05 : 0x02;
    const int len = p->bt ? 41 : 37;
    for (int tries = 0; tries < 3; tries++) {
        memset(buf, 0, sizeof buf);
        buf[0] = id;
        int n = padhost_dev_get_feature(d, buf, sony_feat_len(d, len, (int)sizeof buf));
        if (n < len || buf[0] != id) continue;
        if (p->bt && !sony_bt_crc_ok(0xA3, buf, len)) continue;
        int bad = sony_cal_parse(buf, &p->cal);
        sony_log_cal("DS4", &p->cal, bad);
        return p->cal.ok;
    }
    sony_cal_default(&p->cal);
    sony_log_cal("DS4", &p->cal, 6);
    return 0;
}

/* Bluetooth: GET_REPORT 0x02 turns on the full 0x11 report. */
static void ds4_request_full_reports(PadHostDevice* d)
{
    u8 buf[1024];
    memset(buf, 0, sizeof buf);
    buf[0] = 0x02;
    padhost_dev_get_feature(d, buf, sony_feat_len(d, 37, (int)sizeof buf));
}

static int ds4_open(PadHostDevice* d)
{
    Ds4Priv* p = SONY_PRIV(Ds4Priv, d);
    memset(p, 0, sizeof *p);
    p->dongle = d->pid == 0x0BA0;
    p->bt = p->dongle ? 0 : sony_detect_bt(d, 64);
    p->dongle_pad = -1;
    sony_cal_default(&p->cal);
    p->touch_map = sony_cfg_buttons("ds4_touchpad", CELL_PAD_CTRL_SELECT);
    p->light = sony_cfg_light("ds4_lightbar", p->light_rgb);

    if (!p->dongle) ds4_read_calibration(d, p);   /* the adapter: once a pad shows up */
    if (p->bt) {
        ds4_request_full_reports(d);
        sony_normalize_serial(d);
    } else if (!p->dongle) {
        u8 buf[1024];                              /* 0x12: pairing info, MAC at 1..6 */
        memset(buf, 0, sizeof buf);
        buf[0] = 0x12;
        if (padhost_dev_get_feature(d, buf, sony_feat_len(d, 16, (int)sizeof buf)) >= 16 && buf[0] == 0x12)
            sony_mac_serial(d, buf + 1);
    }
    snprintf(d->name, sizeof d->name, "%s", p->dongle ? "DUALSHOCK 4 USB Wireless Adaptor"
             : d->pid == 0x09CC ? "DUALSHOCK 4 (v2)" : "DUALSHOCK 4");
    padhost_logf("DS4 %04X %s: %s\n", d->pid, p->dongle ? "USB adapter" : p->bt ? "Bluetooth" : "USB",
                 p->cal.ok ? "IMU calibration read" : p->dongle ? "calibration when a pad connects" : "uncalibrated");
    return 0;
}

static void ds4_battery(u8 status0, PadHostPortState* st)
{
    unsigned lvl = status0 & 0x0F;
    if (status0 & 0x10) {             /* cable: charging */
        if (lvl < 10) st->battery = (u8)(lvl * 10 + 5);
        else if (lvl == 10 || lvl == 11) st->battery = 100;    /* 11 = full */
        else st->battery = 255;                                 /* 14/15: error */
    } else {
        st->battery = (u8)(lvl < 10 ? lvl * 10 + 5 : 100);
    }
}

/* Simple report: id, lx, ly, rx, ry, buttons[3], l2, r2. Motion and battery
 * are not in it and keep their last values. */
static void ds45_parse_simple(const u8* r, unsigned touch_map, PadHostPortState* st)
{
    st->lx = r[1]; st->ly = r[2]; st->rx = r[3]; st->ry = r[4];
    sony_ds45_buttons(r + 5, touch_map, st);
    sony_digital_press(st, r[8], r[9]);
}

static int ds4_parse(PadHostDevice* d, const unsigned char* rep, int len, PadHostPortState* st)
{
    Ds4Priv* p = SONY_PRIV(Ds4Priv, d);
    const u8* c;
    if (!rep || len < 10) return 0;
    if (rep[0] == 0x11 && len >= 78) {
        if (!sony_bt_crc_ok(0xA1, rep, 78)) {
            if (p->crc_bad++ % 1000 == 0) padhost_logf("DS4: dropped Bluetooth report with bad CRC (%d)\n", p->crc_bad);
            return 0;
        }
        if (!p->bt) p->bt = 1;
        c = rep + 3;
    } else if (rep[0] == 0x01 && !p->bt && len >= 64) {
        c = rep + 1;
    } else if (rep[0] == 0x01) {
        /* Bluetooth simple report. Keep asking for the full one now and then
         * (a pad that was already connected may have ignored the request in
         * open()); 250 reports is about 1-2 s. */
        ds45_parse_simple(rep, p->touch_map, st);
        d->streams = 0;
        if (!p->full_seen && ++p->simple_n >= 250 && p->switch_tries < 5) {
            p->simple_n = 0; p->switch_tries++;
            ds4_request_full_reports(d);
        }
        return 1;
    } else {
        return 0;
    }

    if (p->dongle) {
        int pad = !(c[30] & 0x04);
        if (pad != p->dongle_pad) {
            p->dongle_pad = pad;
            if (pad) ds4_read_calibration(d, p);   /* a different pad may have been paired */
        }
        if (!pad) return -1;          /* receiver idle: the manager releases the port */
    }

    if (!p->full_seen) {
        p->full_seen = 1;
        if (p->bt && padhost_log_enabled()) padhost_logf("DS4: full Bluetooth reports (0x11) active\n");
    }
    d->streams = 1;                   /* full reports come every few ms, idle or not */
    st->lx = c[0]; st->ly = c[1]; st->rx = c[2]; st->ry = c[3];
    sony_ds45_buttons(c + 4, p->touch_map, st);
    sony_digital_press(st, c[7], c[8]);
    {
        int g[3], a[3];
        for (int i = 0; i < 3; i++) { g[i] = sony_s16le(c + 12 + 2 * i); a[i] = sony_s16le(c + 18 + 2 * i); }
        sony_motion_to_ps3(&p->cal, g, a, st);
    }
    ds4_battery(c[29], st);
    return 1;
}

static int ds4_build(PadHostDevice* d, u8 small_motor, u8 large_motor, int port, unsigned char* out,
                     int cap, int closing)
{
    Ds4Priv* p = SONY_PRIV(Ds4Priv, d);
    const int natural = p->bt ? 78 : 32;
    int n = sony_out_len(d, natural, cap);
    if (!n) return 0;
    memset(out, 0, (size_t)n);
    u8* e;                                     /* the common block */
    if (p->bt) {
        out[0] = 0x11;
        out[1] = 0xC4;     /* HID 0x80 | CRC 0x40 | report every 4 ms (hid-playstation, RPCS3, SDL) */
        e = out + 3;
    } else {
        out[0] = 0x05;
        e = out + 1;
    }
    e[0] = 0x07;           /* valid: motors 0x01, lightbar 0x02, blink 0x04 (0/0 = steady) */
    e[3] = small_motor ? 255 : 0;                /* right, weak motor (the DS3's on/off one) */
    e[4] = large_motor;                          /* left, strong motor */
    if (closing) { e[5] = 0x00; e[6] = 0x00; e[7] = 0x40; }   /* back to the PS4's player-1 blue */
    else sony_light_rgb(p->light, p->light_rgb, port, &e[5], &e[6], &e[7]);
    if (p->bt) sony_put_u32le(out + 74, sony_bt_crc(0xA2, out, 74));
    return n;
}

static int ds4_build_output(PadHostDevice* d, u8 small_motor, u8 large_motor, int port, unsigned char* out, int cap)
{
    return ds4_build(d, small_motor, large_motor, port, out, cap, 0);
}

static void ds4_close(PadHostDevice* d)
{
    u8 out[1024];
    int n = ds4_build(d, 0, 0, d->port, out, (int)sizeof out, 1);
    if (n > 0) padhost_dev_write(d, out, n);
}

const PadHostDriver padhost_drv_ds4 = {
    "ds4", PADHOST_KIND_DS4, ds4_match, ds4_open, ds4_parse, ds4_build_output, ds4_close
};

/* ===========================================================================
 * DualSense (054C:0CE6) and DualSense Edge (054C:0DF2)
 *
 * Input: USB report 0x01 (64 bytes) = id + body; Bluetooth 0x31 (78 bytes) =
 * id, a sequence/tag byte, body, CRC-32 seed 0xA1. Over Bluetooth the pad
 * starts with the same 10-byte simple 0x01 report as a DS4 and switches to
 * 0x31 once the host reads a feature report (RPCS3 reads 0x09, Linux reads
 * 0x09/0x05/0x20 at probe) or sends an output report (SDL); open() does both.
 * Body: 0 lx, 1 ly, 2 rx, 3 ry, 4 l2, 5 r2, 6 seq, 7..10 buttons, 15 gyro[3],
 * 21 accel[3], 27 sensor timestamp, 32 touch points, 52 status (battery level
 * low nibble, charge state high nibble). buttons[2]: 0x01 PS, 0x02 touchpad,
 * 0x04 mute; Edge: 0x10/0x20 Fn left/right, 0x40/0x80 left/right back paddle.
 * Feature reports (all read-only here): 0x05 IMU calibration (41), 0x09
 * pairing info (20, MAC at 1..6 LSB first), 0x20 firmware info (64:
 * hw_version u32 @24, fw_version u32 @28, update_version u16 @44). Over
 * Bluetooth each ends in a CRC-32 (seed 0xA3); over USB those bytes are 0.
 *
 * Output: USB 0x02 = id + 47-byte common block (Windows declares 48 bytes);
 * Bluetooth 0x31 (78 bytes) = id, seq_tag (sequence << 4), tag 0x10, common
 * block, CRC-32 seed 0xA2 at 74. Common block (hid-playstation):
 *   0 valid_flag0: 0x01 COMPATIBLE_VIBRATION, 0x02 HAPTICS_SELECT
 *   1 valid_flag1: 0x04 LIGHTBAR_CONTROL_ENABLE, 0x08 RELEASE_LEDS,
 *                  0x10 PLAYER_INDICATOR_CONTROL_ENABLE
 *   2 motor_right (weak), 3 motor_left (strong)
 *   38 valid_flag2: 0x02 LIGHTBAR_SETUP_CONTROL_ENABLE, 0x04 COMPATIBLE_VIBRATION2
 *   41 lightbar_setup (0x02 = LIGHT_OUT), 42 led_brightness, 43 player_leds,
 *   44 red, 45 green, 46 blue
 * "Compatible vibration" makes the haptic actuators behave like DS4 rumble
 * motors. Newer firmware and every Edge need the v2 flag for it (the v1
 * emulation is weak there); older firmware only knows v1. Where "newer"
 * starts, the references disagree: Linux switches at update_version 0x0215
 * (its DS_FEATURE_VERSION(2, 21)), SDL at 0x0224 ("2.24"). In between both
 * flags are set, as RPCS3 always does, so either reading gets rumble.
 * Over Bluetooth the pad runs a start-up lightbar animation and ignores
 * lightbar colours until a LIGHTBAR_SETUP LIGHT_OUT report has been sent
 * (dualsense_reset_leds in hid-playstation); open() sends it on both buses.
 * =========================================================================*/

enum { DS5_VIB_AUTO, DS5_VIB_V1, DS5_VIB_V2, DS5_VIB_BOTH };

typedef struct {
    int bt;
    int edge;
    int full_seen;
    int simple_n, switch_tries;
    int crc_bad;
    int vib;              /* DS5_VIB_V1 / V2 / BOTH, resolved in open() */
    int player_leds;      /* 1 = show the port, 0 = off */
    int light; u8 light_rgb[3];
    unsigned touch_map, mute_map, paddle_map[2], fn_map[2];
    u8  out_seq;          /* Bluetooth output sequence, 0..15 */
    unsigned fw_version, hw_version, update_version;
    SonyImuCal cal;
} Ds5Priv;
SONY_PRIV_FITS(Ds5Priv);

/* Player LEDs for ports 1..7: the PS5's own patterns for players 1-5 (as
 * hid-playstation), then RPCS3's for 6 and 7. Bit 0 = leftmost LED. */
static const u8 ds5_player_led[7] = { 0x04, 0x0A, 0x15, 0x1B, 0x1F, 0x17, 0x1D };

static int ds5_match(const PadHostDevice* d)
{
    if (d->vid != SONY_VID || (d->pid != 0x0CE6 && d->pid != 0x0DF2)) return 0;
    if (d->usage_page && d->usage_page != 0x01) return 0;
    if (d->usage && d->usage != 0x04 && d->usage != 0x05) return 0;
    return 100;
}

/* GET_FEATURE that checks the id and, over Bluetooth, the CRC (hid-playstation
 * checks it for 0x05 and 0x20, not for the pairing info); 3 tries. */
static int ds5_get_feature(PadHostDevice* d, const Ds5Priv* p, u8 id, int len, u8* buf, int cap, int crc)
{
    for (int tries = 0; tries < 3; tries++) {
        memset(buf, 0, (size_t)cap);
        buf[0] = id;
        int n = padhost_dev_get_feature(d, buf, sony_feat_len(d, len, cap));
        if (n < len || buf[0] != id) continue;
        if (crc && p->bt && !sony_bt_crc_ok(0xA3, buf, len)) continue;
        return 1;
    }
    return 0;
}

static int ds5_build(PadHostDevice* d, u8 small_motor, u8 large_motor, int port, unsigned char* out,
                     int cap, int mode);
enum { DS5_OUT_NORMAL, DS5_OUT_RESET_LEDS, DS5_OUT_CLOSE };

static int ds5_open(PadHostDevice* d)
{
    Ds5Priv* p = SONY_PRIV(Ds5Priv, d);
    u8 buf[1024];
    memset(p, 0, sizeof *p);
    p->bt = sony_detect_bt(d, 64);
    p->edge = d->pid == 0x0DF2;
    sony_cal_default(&p->cal);

    p->touch_map = sony_cfg_buttons("dualsense_touchpad", CELL_PAD_CTRL_SELECT);
    p->mute_map  = sony_cfg_buttons("dualsense_mute", 0);
    p->paddle_map[0] = sony_cfg_buttons("dualsense_edge_left_paddle", 0);
    p->paddle_map[1] = sony_cfg_buttons("dualsense_edge_right_paddle", 0);
    p->fn_map[0] = sony_cfg_buttons("dualsense_edge_left_fn", 0);
    p->fn_map[1] = sony_cfg_buttons("dualsense_edge_right_fn", 0);
    p->light = sony_cfg_light("dualsense_lightbar", p->light_rgb);
    {
        const char* v = padhost_config_get("dualsense_player_leds");
        p->player_leds = !(sony_is(v, "off") || sony_is(v, "0") || sony_is(v, "none"));
    }

    /* Pairing info first: it is also what switches a Bluetooth pad to 0x31. */
    if (ds5_get_feature(d, p, 0x09, 20, buf, (int)sizeof buf, 0)) sony_mac_serial(d, buf + 1);
    else if (p->bt) sony_normalize_serial(d);

    int bad = 6;
    if (ds5_get_feature(d, p, 0x05, 41, buf, (int)sizeof buf, 1)) bad = sony_cal_parse(buf, &p->cal);
    else sony_cal_default(&p->cal);

    int have_fw = ds5_get_feature(d, p, 0x20, 64, buf, (int)sizeof buf, 1);
    if (have_fw) {
        p->hw_version = sony_u32le(buf + 24);
        p->fw_version = sony_u32le(buf + 28);
        p->update_version = sony_u16le(buf + 44);
    }
    {
        const char* v = padhost_config_get("dualsense_vibration");
        p->vib = DS5_VIB_AUTO;
        if (sony_is(v, "v1")) p->vib = DS5_VIB_V1;
        else if (sony_is(v, "v2")) p->vib = DS5_VIB_V2;
        else if (sony_is(v, "both")) p->vib = DS5_VIB_BOTH;
        else if (v && !sony_is(v, "auto")) padhost_logf("dualsense_vibration=\"%s\": expected auto, v1, v2 or both\n", v);
        if (p->vib == DS5_VIB_AUTO) {
            if (p->edge) p->vib = DS5_VIB_V2;
            else if (have_fw) p->vib = p->update_version >= 0x0224 ? DS5_VIB_V2 :
                                       p->update_version >= 0x0215 ? DS5_VIB_BOTH : DS5_VIB_V1;
            else p->vib = DS5_VIB_BOTH;          /* RPCS3 always sets both */
        }
    }

    snprintf(d->name, sizeof d->name, "%s", p->edge ? "DualSense Edge" : "DualSense");
    padhost_logf("%s %s: firmware %08X (update %X.%02X, hw %08X), vibration %s\n",
                 d->name, p->bt ? "Bluetooth" : "USB", p->fw_version, p->update_version >> 8,
                 p->update_version & 0xFF, p->hw_version,
                 p->vib == DS5_VIB_V2 ? "v2" : p->vib == DS5_VIB_V1 ? "v1" : "v1+v2");
    sony_log_cal(d->name, &p->cal, bad);

    /* Release the start-up lightbar animation; on Bluetooth this also turns on
     * the full report. A failed write (read-only mode) is not an error. */
    {
        int n = ds5_build(d, 0, 0, -1, buf, (int)sizeof buf, DS5_OUT_RESET_LEDS);
        if (n > 0) padhost_dev_write(d, buf, n);
    }
    return 0;
}

static void ds5_battery(u8 status, PadHostPortState* st)
{
    unsigned lvl = status & 0x0F, chg = status >> 4;
    unsigned pct = lvl * 10 + 5;
    if (pct > 100) pct = 100;
    switch (chg) {
    case 0x0: case 0x1: st->battery = (u8)pct; break;   /* discharging / charging */
    case 0x2: st->battery = 100; break;                 /* full */
    default: st->battery = 255; break;                  /* 0xA/0xB not charging (temperature, voltage), 0xF error */
    }
}

static int ds5_parse(PadHostDevice* d, const unsigned char* rep, int len, PadHostPortState* st)
{
    Ds5Priv* p = SONY_PRIV(Ds5Priv, d);
    const u8* b;
    if (!rep || len < 10) return 0;
    if (rep[0] == 0x31 && len >= 78) {
        if (!sony_bt_crc_ok(0xA1, rep, 78)) {
            if (p->crc_bad++ % 1000 == 0) padhost_logf("DualSense: dropped Bluetooth report with bad CRC (%d)\n", p->crc_bad);
            return 0;
        }
        p->bt = 1;
        b = rep + 2;
    } else if (rep[0] == 0x01 && !p->bt && len >= 64) {
        b = rep + 1;
    } else if (rep[0] == 0x01) {
        ds45_parse_simple(rep, p->touch_map, st);
        d->streams = 0;
        if (!p->full_seen && ++p->simple_n >= 250 && p->switch_tries < 5) {
            u8 buf[1024];
            p->simple_n = 0; p->switch_tries++;
            /* Reading the calibration report switches it (and refreshes it). */
            if (ds5_get_feature(d, p, 0x05, 41, buf, (int)sizeof buf, 1) && !p->cal.ok) sony_cal_parse(buf, &p->cal);
        }
        return 1;
    } else {
        return 0;
    }

    if (!p->full_seen) {
        p->full_seen = 1;
        if (p->bt && padhost_log_enabled()) padhost_logf("DualSense: full Bluetooth reports (0x31) active\n");
    }
    d->streams = 1;
    st->lx = b[0]; st->ly = b[1]; st->rx = b[2]; st->ry = b[3];
    sony_ds45_buttons(b + 7, p->touch_map, st);
    if (b[9] & 0x04) sony_apply_map(st, p->mute_map);
    if (p->edge) {
        if (b[9] & 0x10) sony_apply_map(st, p->fn_map[0]);
        if (b[9] & 0x20) sony_apply_map(st, p->fn_map[1]);
        if (b[9] & 0x40) sony_apply_map(st, p->paddle_map[0]);
        if (b[9] & 0x80) sony_apply_map(st, p->paddle_map[1]);
    }
    sony_digital_press(st, b[4], b[5]);
    {
        int g[3], a[3];
        for (int i = 0; i < 3; i++) { g[i] = sony_s16le(b + 15 + 2 * i); a[i] = sony_s16le(b + 21 + 2 * i); }
        sony_motion_to_ps3(&p->cal, g, a, st);
    }
    ds5_battery(b[52], st);
    return 1;
}

static int ds5_build(PadHostDevice* d, u8 small_motor, u8 large_motor, int port, unsigned char* out,
                     int cap, int mode)
{
    Ds5Priv* p = SONY_PRIV(Ds5Priv, d);
    const int natural = p->bt ? 78 : 48;
    int n = sony_out_len(d, natural, cap);
    if (!n) return 0;
    memset(out, 0, (size_t)n);
    u8* c;
    if (p->bt) {
        out[0] = 0x31;
        out[1] = (u8)(p->out_seq << 4);          /* seq_tag: sequence number, tag 0 */
        p->out_seq = (u8)((p->out_seq + 1) & 15);
        out[2] = 0x10;                           /* DS_OUTPUT_TAG */
        c = out + 3;
    } else {
        out[0] = 0x02;
        c = out + 1;
    }
    if (mode == DS5_OUT_RESET_LEDS) {
        c[38] = 0x02;                            /* LIGHTBAR_SETUP_CONTROL_ENABLE */
        c[41] = 0x02;                            /* LIGHT_OUT: end the start-up animation */
    } else {
        c[0] = 0x02;                             /* HAPTICS_SELECT */
        if (p->vib != DS5_VIB_V2) c[0] |= 0x01;  /* COMPATIBLE_VIBRATION */
        if (p->vib != DS5_VIB_V1) c[38] |= 0x04; /* COMPATIBLE_VIBRATION2 */
        c[2] = small_motor ? 255 : 0;            /* right, weak motor */
        c[3] = large_motor;                      /* left, strong motor */
        if (mode == DS5_OUT_CLOSE) {
            c[1] = 0x08;                         /* RELEASE_LEDS: back to the pad's own */
        } else {
            c[1] = 0x04 | 0x10;                  /* lightbar + player indicator */
            c[43] = (u8)(p->player_leds && port >= 0 && port < 7 ? ds5_player_led[port] : 0);
            sony_light_rgb(p->light, p->light_rgb, port, &c[44], &c[45], &c[46]);
        }
    }
    if (p->bt) sony_put_u32le(out + 74, sony_bt_crc(0xA2, out, 74));
    return n;
}

static int ds5_build_output(PadHostDevice* d, u8 small_motor, u8 large_motor, int port, unsigned char* out, int cap)
{
    return ds5_build(d, small_motor, large_motor, port, out, cap, DS5_OUT_NORMAL);
}

static void ds5_close(PadHostDevice* d)
{
    u8 out[1024];
    int n = ds5_build(d, 0, 0, d->port, out, (int)sizeof out, DS5_OUT_CLOSE);
    if (n > 0) padhost_dev_write(d, out, n);
}

const PadHostDriver padhost_drv_dualsense = {
    "dualsense", PADHOST_KIND_DUALSENSE, ds5_match, ds5_open, ds5_parse, ds5_build_output, ds5_close
};

/* ===========================================================================
 * DualShock 3 / SIXAXIS (054C:0268)
 *
 * The DS3's own report 0x01 (49 bytes with the id; hid-sony, DsHidMini
 * Ds3Types.h DS3_RAW_INPUT_REPORT, RPCS3 ds3_input_report agree):
 *   2 SELECT L3 R3 START UP RIGHT DOWN LEFT (bits 0..7, the PS3's DIGITAL1)
 *   3 L2 R2 L1 R1 TRIANGLE CIRCLE CROSS SQUARE (the PS3's DIGITAL2), 4 PS
 *   6 lx, 7 ly, 8 rx, 9 ry (up = 0, as on the PS3)
 *   14..25 pressure: up right down left l2 r2 l1 r1 triangle circle cross square
 *   30 battery: 0..5 level, 0xEE charging, 0xEF full
 *   41 accel x, 43 accel "z", 45 accel "y", 47 gyro: 10-bit, big-endian
 * The PS3 is the DS3's host, so it is already in PS3 units. As RPCS3 does for
 * a raw device, sensor_x = 1024 - x (the PS3 mirrors x), sensor_y = word 45,
 * sensor_z = word 43, sensor_g = word 47 (a pad lying flat reads ~399 at 45).
 * Output report 0x01: rumble (padding, right duration, right on/off, left
 * duration, left force), 4 padding, LED bitmap (LED 1 = 0x02 .. LED 4 = 0x10),
 * four 5-byte LED timing blocks, a fifth unused one (hid-sony).
 *
 * How the DS3 reaches a Windows program -- it is not usable with no driver:
 *  - Stock Windows HID driver (no extra driver installed): the collection is
 *    the raw one (input 0x01, 49 bytes). The pad stays silent until it is
 *    switched to "operational": hid-sony does GET_REPORT 0xF2, the PS3 sends
 *    SET_REPORT 0xF4 42 0C 00 00; open() tries both and ignores failures.
 *    Output report 0x01 works only over the control endpoint ("the Sixaxis
 *    does not handle HID Output Reports on the Interrupt EP" -- hid-sony), so
 *    rumble/LEDs need padhost_dev_write's SET_OUTPUT_REPORT path.
 *  - Sony's sixaxis.sys (installed with PlayStation Now) and DsHidMini in SXS
 *    mode (which emulates it; RPCS3's recommended setup): a joystick
 *    collection without report ids -- input 12 bytes (13 with the id byte),
 *    output 48 (49), feature 49 (50). The full state is the feature report 0:
 *    byte 0 id 0, 1 = 0x00, 2 = 0x3F, then the raw report's bytes 2..48 at
 *    3..49 -- i.e. the raw layout one byte later (RPCS3 DS3_HID_OFFSET 1;
 *    DsHidMini DSHM_GetFeature), with the sensor words little-endian and
 *    already in PS3 form (RPCS3: "Official Sony Windows DS3 driver seems to do
 *    the same modification of this value as the ps3"). It is polled on every
 *    input report. Output: id 0, then 0x02 0x00 0x00, then raw output bytes
 *    1.. (RPCS3 ds3_output_report on _WIN32; DsHidMini copies the write from
 *    its 4th byte on). Rumble, LEDs, pressure and motion all work.
 *  - DsHidMini SDF mode: one gamepad collection, report 0x01 of 37 bytes
 *    (DsHid.c DS3_RAW_TO_SDF_HID_INPUT_REPORT): 1..4 sticks, 5 hat + face
 *    buttons, 6 SELECT L3 R3 START L2 R2 L1 R1, 7 PS + d-pad buttons, 8 l2,
 *    9 r2, 10..19 pressure up right down left l1 r1 triangle circle cross
 *    square (in DsHidMini's "analogue" pressure mode; "digital" leaves them 0
 *    and then only the bits count). Pressure works; no motion, and the LEDs
 *    / rumble belong to DsHidMini (charging animation, force feedback), so no
 *    output here.
 *  - DsHidMini GPJ mode: two collections. 0x01 (12 bytes) = SDF's first 8
 *    bytes + l2 r2 l1 r1 pressure; 0x02 (9 bytes, the "joystick") = d-pad and
 *    face pressure. The first is driven as a pad (shoulder pressure only); the
 *    second is claimed and refused in open() so it never becomes a port.
 *  - DsHidMini CGP / XInput / DS4Windows modes: not claimed here (generic HID,
 *    XInput, or an emulated DS4 with an artificial VID/PID).
 * =========================================================================*/

enum { DS3_NONE, DS3_NATIVE, DS3_SXS, DS3_SDF, DS3_GPJ1, DS3_GPJ2 };
enum { DS3_SENS_UNKNOWN, DS3_SENS_RAW_BE, DS3_SENS_PS3_LE };

typedef struct {
    int layout;
    int sens;            /* sensor word format, latched once unambiguous */
    int bogus;           /* dropped reports */
    int feat_fail;       /* SXS: consecutive failed feature polls */
} Ds3Priv;
SONY_PRIV_FITS(Ds3Priv);

static int ds3_layout_of(const PadHostDevice* d)
{
    if (d->vid != SONY_VID || d->pid != 0x0268) return DS3_NONE;
    switch (d->in_len) {
    case 0:  return DS3_NATIVE;           /* lengths unknown: assume the raw device */
    case 49: case 50: return DS3_NATIVE;
    case 13: return DS3_SXS;
    case 37: return DS3_SDF;
    case 12: return DS3_GPJ1;
    case 9:  return DS3_GPJ2;
    default: return DS3_NONE;             /* something else: leave it to the generic driver */
    }
}

static const char* ds3_layout_name(int l)
{
    switch (l) {
    case DS3_NATIVE: return "raw HID";
    case DS3_SXS:    return "SIXAXIS.SYS / DsHidMini SXS";
    case DS3_SDF:    return "DsHidMini SDF";
    case DS3_GPJ1:   return "DsHidMini GPJ";
    case DS3_GPJ2:   return "DsHidMini GPJ pressure collection";
    default:         return "?";
    }
}

static int ds3_match(const PadHostDevice* d)
{
    return ds3_layout_of(d) != DS3_NONE ? 100 : 0;
}

static int ds3_open(PadHostDevice* d)
{
    Ds3Priv* p = SONY_PRIV(Ds3Priv, d);
    memset(p, 0, sizeof *p);
    p->layout = ds3_layout_of(d);
    if (p->layout == DS3_GPJ2) {
        padhost_logf("DS3 (DsHidMini GPJ): ignoring the pressure-only collection; SDF or SXS mode gives full pressure\n");
        return PADHOST_OPEN_DECLINED;
    }
    if (p->layout == DS3_NATIVE) {
        u8 buf[1024];
        static const u8 enable[5] = { 0xF4, 0x42, 0x0C, 0x00, 0x00 };
        d->out_set_report = 1;               /* report 0x01 only works as a SET_REPORT */
        memset(buf, 0, sizeof buf);
        buf[0] = 0xF2;                       /* GET_REPORT 0xF2: "operational" (hid-sony) */
        int got = padhost_dev_get_feature(d, buf, sony_feat_len(d, 18, (int)sizeof buf));
        if (got >= 10 && buf[0] == 0xF2) {
            /* 0xF2 carries the pad's Bluetooth address at 4..9, MSB first. */
            u8 mac[6];
            for (int i = 0; i < 6; i++) mac[i] = buf[9 - i];
            sony_mac_serial(d, mac);
        }
        int set = padhost_dev_set_feature(d, enable, 5);
        if (set < 0 && d->feat_len > 5) {
            memset(buf, 0, sizeof buf);
            memcpy(buf, enable, 5);
            set = padhost_dev_set_feature(d, buf, sony_feat_len(d, 5, (int)sizeof buf));
        }
        if (got < 0 && set < 0)
            padhost_logf("DS3: could not switch the pad to operational mode; it may stay silent "
                         "(install DsHidMini and pick SXS or SDF mode)\n");
    } else if (d->bus == PADHOST_BUS_BT) {
        sony_normalize_serial(d);
    }
    p->sens = p->layout == DS3_SXS ? DS3_SENS_UNKNOWN : DS3_SENS_RAW_BE;
    snprintf(d->name, sizeof d->name, "DUALSHOCK 3 (%s)", ds3_layout_name(p->layout));
    padhost_logf("DS3 via %s: pressure %s, motion %s, rumble/LEDs %s\n", ds3_layout_name(p->layout),
                 p->layout == DS3_GPJ1 ? "L1/R1/L2/R2 only" : "yes",
                 p->layout == DS3_NATIVE || p->layout == DS3_SXS ? "yes" : "no",
                 p->layout == DS3_NATIVE || p->layout == DS3_SXS ? "yes" : "no (driver owns them)");
    return 0;
}

static void ds3_battery(u8 v, PadHostPortState* st)
{
    static const u8 cap[6] = { 0, 1, 25, 50, 75, 100 };   /* hid-sony sixaxis_battery_capacity */
    st->battery = v >= 0xEE ? 100 : cap[v <= 5 ? v : 5];
}

/* Sensor words at r[41..48]. BE (the pad's own) or LE (sixaxis.sys form): a
 * 10-bit value read the wrong way round is > 1023 unless its low byte is < 4,
 * so a report where exactly one reading fits all four words settles it. */
static void ds3_sensors(Ds3Priv* p, const u8* r, PadHostPortState* st)
{
    unsigned be[4], le[4];
    int be_ok = 1, le_ok = 1, zero = 1;
    for (int i = 0; i < 4; i++) {
        be[i] = ((unsigned)r[41 + 2 * i] << 8) | r[42 + 2 * i];
        le[i] = r[41 + 2 * i] | ((unsigned)r[42 + 2 * i] << 8);
        if (be[i] > 1023) be_ok = 0;
        if (le[i] > 1023) le_ok = 0;
        if (be[i]) zero = 0;
    }
    if (zero) return;                     /* sensors not running: keep neutral */
    int fmt = p->sens;
    if (be_ok != le_ok) {
        fmt = be_ok ? DS3_SENS_RAW_BE : DS3_SENS_PS3_LE;
        if (fmt != p->sens && p->sens != DS3_SENS_UNKNOWN)
            padhost_logf("DS3: sensor words are %s\n", fmt == DS3_SENS_RAW_BE ? "big-endian (raw)" : "little-endian (driver-processed)");
        p->sens = fmt;
    }
    if (fmt == DS3_SENS_UNKNOWN) fmt = DS3_SENS_PS3_LE;
    if (fmt == DS3_SENS_RAW_BE) {
        int x = 1024 - (int)be[0];
        st->sensor_x = (u16)(x < 0 ? 0 : x > 1023 ? 1023 : x);
        st->sensor_z = (u16)be[1];
        st->sensor_y = (u16)be[2];
        st->sensor_g = (u16)be[3];
    } else {
        st->sensor_x = (u16)(le[0] > 1023 ? 1023 : le[0]);
        st->sensor_z = (u16)(le[1] > 1023 ? 1023 : le[1]);
        st->sensor_y = (u16)(le[2] > 1023 ? 1023 : le[2]);
        st->sensor_g = (u16)(le[3] > 1023 ? 1023 : le[3]);
    }
    st->has_motion = 1;
}

/* r = the raw layout (r[0] report id 0x01, or 0 in the SXS feature copy). */
static void ds3_parse_raw(Ds3Priv* p, const u8* r, PadHostPortState* st)
{
    st->buttons = (u16)(r[2] | (r[3] << 8));
    st->ps = (u8)(r[4] & 0x01);
    st->lx = r[6]; st->ly = r[7]; st->rx = r[8]; st->ry = r[9];
    st->press[PADHOST_PRESS_UP]       = r[14];
    st->press[PADHOST_PRESS_RIGHT]    = r[15];
    st->press[PADHOST_PRESS_DOWN]     = r[16];
    st->press[PADHOST_PRESS_LEFT]     = r[17];
    st->press[PADHOST_PRESS_L2]       = r[18];
    st->press[PADHOST_PRESS_R2]       = r[19];
    st->press[PADHOST_PRESS_L1]       = r[20];
    st->press[PADHOST_PRESS_R1]       = r[21];
    st->press[PADHOST_PRESS_TRIANGLE] = r[22];
    st->press[PADHOST_PRESS_CIRCLE]   = r[23];
    st->press[PADHOST_PRESS_CROSS]    = r[24];
    st->press[PADHOST_PRESS_SQUARE]   = r[25];
    st->has_pressure = 1;
    ds3_battery(r[30], st);
    ds3_sensors(p, r, st);
}

/* SDF / GPJ report 0x01 bytes 1..7 (DsHid.c). */
static void ds3_parse_dshm_buttons(const u8* r, PadHostPortState* st)
{
    u16 v = sony_hat_to_dpad(r[5] & 0x0F);
    if (r[5] & 0x10) v |= CELL_PAD_CTRL_TRIANGLE;
    if (r[5] & 0x20) v |= CELL_PAD_CTRL_CIRCLE;
    if (r[5] & 0x40) v |= CELL_PAD_CTRL_CROSS;
    if (r[5] & 0x80) v |= CELL_PAD_CTRL_SQUARE;
    v |= (u16)(r[6] & 0x0F);                         /* SELECT L3 R3 START */
    if (r[6] & 0x10) v |= CELL_PAD_CTRL_L2;
    if (r[6] & 0x20) v |= CELL_PAD_CTRL_R2;
    if (r[6] & 0x40) v |= CELL_PAD_CTRL_L1;
    if (r[6] & 0x80) v |= CELL_PAD_CTRL_R1;
    if (r[7] & 0x02) v |= CELL_PAD_CTRL_UP;          /* individual d-pad buttons, if enabled */
    if (r[7] & 0x04) v |= CELL_PAD_CTRL_RIGHT;
    if (r[7] & 0x08) v |= CELL_PAD_CTRL_DOWN;
    if (r[7] & 0x10) v |= CELL_PAD_CTRL_LEFT;
    st->buttons = v;
    st->ps = (u8)(r[7] & 0x01);
    st->lx = r[1]; st->ly = r[2]; st->rx = r[3]; st->ry = r[4];
}

/* DsHidMini's pressure exposure setting decides what SDF carries: digital
 * bits only (pressure bytes stay 0), pressure only (face / d-pad bits stay
 * 0), or both. So: the pressure byte if there is one, else full pressure from
 * the bit; and a firm press seen only as pressure sets the bit. */
static void ds3_press(PadHostPortState* st, int idx, u16 bit, u8 v)
{
    if (v >= 0x30) st->buttons |= bit;
    st->press[idx] = v ? v : (st->buttons & bit) ? 255 : 0;
}

/* The 12-byte SXS joystick report, used only when the feature report 0 poll
 * fails (DsHid.c DS3_RAW_TO_SIXAXIS_HID_INPUT_REPORT; rep[0] = id 0). */
static void ds3_parse_sxs_input(const u8* rep, PadHostPortState* st)
{
    const u8* r = rep + 1;
    u16 v = sony_hat_to_dpad(r[3] & 0x0F);
    if (r[0] & 0x01) v |= CELL_PAD_CTRL_TRIANGLE;
    if (r[0] & 0x02) v |= CELL_PAD_CTRL_CIRCLE;
    if (r[0] & 0x04) v |= CELL_PAD_CTRL_CROSS;
    if (r[0] & 0x08) v |= CELL_PAD_CTRL_SQUARE;
    if (r[0] & 0x10) v |= CELL_PAD_CTRL_L2;
    if (r[0] & 0x20) v |= CELL_PAD_CTRL_R2;
    if (r[0] & 0x40) v |= CELL_PAD_CTRL_L1;
    if (r[0] & 0x80) v |= CELL_PAD_CTRL_R1;
    if (r[1] & 0x01) v |= CELL_PAD_CTRL_START;
    if (r[1] & 0x02) v |= CELL_PAD_CTRL_SELECT;
    if (r[1] & 0x04) v |= CELL_PAD_CTRL_L3;
    if (r[1] & 0x08) v |= CELL_PAD_CTRL_R3;
    st->buttons = v;
    st->ps = (u8)((r[1] >> 4) & 1);
    st->lx = r[4]; st->ly = r[5]; st->rx = r[6]; st->ry = r[7];
    sony_digital_press(st, (u8)(0xFF - r[10]), (u8)(0xFF - r[11]));
    st->press[PADHOST_PRESS_CIRCLE] = (u8)(0xFF - r[8]);
    st->press[PADHOST_PRESS_CROSS]  = (u8)(0xFF - r[9]);
}

static int ds3_parse(PadHostDevice* d, const unsigned char* rep, int len, PadHostPortState* st)
{
    Ds3Priv* p = SONY_PRIV(Ds3Priv, d);
    switch (p->layout) {
    case DS3_NATIVE:
        if (!rep || len < 49 || rep[0] != 0x01) return 0;
        /* "the Sixaxis occasionally sends a report with the second byte 0xff
         * and the rest zeroed" -- hid-sony; not the pad's state. */
        if (rep[1] == 0xFF) { p->bogus++; return 0; }
        ds3_parse_raw(p, rep, st);
        return 1;
    case DS3_SXS: {
        /* rep == NULL: a poll with no input report (read timeout). */
        u8 buf[1024];
        memset(buf, 0, sizeof buf);
        buf[0] = 0x00;
        int n = padhost_dev_get_feature(d, buf, sony_feat_len(d, 50, (int)sizeof buf));
        if (n >= 50 && buf[0] == 0x00) {
            p->feat_fail = 0;
            ds3_parse_raw(p, buf + 1, st);
            return 1;
        }
        if (p->feat_fail++ == 0) padhost_logf("DS3 (SXS): feature report 0 failed, buttons/sticks only\n");
        if (!rep || len < 13 || rep[0] != 0x00) return 0;
        ds3_parse_sxs_input(rep, st);
        return 1;
    }
    case DS3_SDF:
    case DS3_GPJ1: {
        if (!rep || rep[0] != 0x01 || len < (p->layout == DS3_SDF ? 20 : 12)) return 0;
        ds3_parse_dshm_buttons(rep, st);
        if (p->layout == DS3_SDF) {
            ds3_press(st, PADHOST_PRESS_UP,       CELL_PAD_CTRL_UP,       rep[10]);
            ds3_press(st, PADHOST_PRESS_RIGHT,    CELL_PAD_CTRL_RIGHT,    rep[11]);
            ds3_press(st, PADHOST_PRESS_DOWN,     CELL_PAD_CTRL_DOWN,     rep[12]);
            ds3_press(st, PADHOST_PRESS_LEFT,     CELL_PAD_CTRL_LEFT,     rep[13]);
            ds3_press(st, PADHOST_PRESS_L1,       CELL_PAD_CTRL_L1,       rep[14]);
            ds3_press(st, PADHOST_PRESS_R1,       CELL_PAD_CTRL_R1,       rep[15]);
            ds3_press(st, PADHOST_PRESS_TRIANGLE, CELL_PAD_CTRL_TRIANGLE, rep[16]);
            ds3_press(st, PADHOST_PRESS_CIRCLE,   CELL_PAD_CTRL_CIRCLE,   rep[17]);
            ds3_press(st, PADHOST_PRESS_CROSS,    CELL_PAD_CTRL_CROSS,    rep[18]);
            ds3_press(st, PADHOST_PRESS_SQUARE,   CELL_PAD_CTRL_SQUARE,   rep[19]);
            ds3_press(st, PADHOST_PRESS_L2,       CELL_PAD_CTRL_L2,       rep[8]);
            ds3_press(st, PADHOST_PRESS_R2,       CELL_PAD_CTRL_R2,       rep[9]);
        } else {
            sony_digital_press(st, rep[8], rep[9]);
            st->press[PADHOST_PRESS_L1] = rep[10];
            st->press[PADHOST_PRESS_R1] = rep[11];
        }
        st->has_pressure = 1;
        return 1;
    }
    default:
        return 0;
    }
}

static int ds3_build(PadHostDevice* d, u8 small_motor, u8 large_motor, int port, unsigned char* out, int cap)
{
    Ds3Priv* p = SONY_PRIV(Ds3Priv, d);
    if (p->layout != DS3_NATIVE && p->layout != DS3_SXS) return 0;
    const int lead = p->layout == DS3_SXS ? 3 : 0;   /* SXS: id 0, then 02 00 00 */
    int n = sony_out_len(d, 36 + lead, cap);
    if (!n) return 0;
    memset(out, 0, (size_t)n);
    if (p->layout == DS3_SXS) { out[0] = 0x00; out[1] = 0x02; }
    else out[0] = 0x01;
    u8* r = out + lead;               /* r[k] = byte k of the raw output report 0x01 */
    r[2] = 0xFF;                      /* right (weak) motor: duration forever, */
    r[3] = small_motor ? 1 : 0;       /*   on/off only */
    r[4] = 0xFF;                      /* left (strong) motor: duration forever, */
    r[5] = large_motor;               /*   force 0..255 */
    r[10] = (u8)(port >= 0 ? (padhost_port_led_mask(port) & 0x0F) << 1 : 0);
    for (int i = 0; i < 4; i++) {     /* LED timing: always on (hid-sony default_report) */
        u8* l = r + 11 + 5 * i;
        l[0] = 0xFF; l[1] = 0x27; l[2] = 0x10; l[3] = 0x00; l[4] = 0x32;
    }
    return n;
}

static int ds3_build_output(PadHostDevice* d, u8 small_motor, u8 large_motor, int port, unsigned char* out, int cap)
{
    return ds3_build(d, small_motor, large_motor, port, out, cap);
}

static void ds3_close(PadHostDevice* d)
{
    u8 out[1024];
    int n = ds3_build(d, 0, 0, d->port, out, (int)sizeof out);   /* motors off, port LED kept */
    if (n > 0) padhost_dev_write(d, out, n);
}

const PadHostDriver padhost_drv_ds3 = {
    "ds3", PADHOST_KIND_DS3, ds3_match, ds3_open, ds3_parse, ds3_build_output, ds3_close
};
