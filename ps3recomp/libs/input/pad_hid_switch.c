/*
 * ps3recomp - Nintendo Switch Pro Controller for the pad host (pad_host.h)
 *
 * 057E:2009 over USB and Bluetooth, and the third-party pads that present
 * themselves as one ("Switch mode" on 8BitDo, PowerA, Hori, ...). Protocol
 * per dekuNukem's Nintendo_Switch_Reverse_Engineering notes, SDL's
 * SDL_hidapi_switch.c and Linux's hid-nintendo.c:
 *
 *   USB only, first: output 0x80 <cmd> -- 0x01 status, 0x02 handshake,
 *   0x03 3 Mbit link, 0x02 again, then 0x04 "no timeout" (stay a plain USB
 *   HID device instead of falling back to waiting for a console). Each is
 *   answered by input 0x81 <cmd>, except 0x04.
 *
 *   Both buses: output 0x01 = [0x01, packet counter (low 4 bits, one counter
 *   per controller for every 0x01/0x10 packet), 8 bytes rumble, subcommand,
 *   arguments], answered by input 0x21 = [0x21, timer, battery, 9 bytes of
 *   input state, vibrator byte, ACK (0x80 | data type), subcommand, data].
 *   Output 0x10 = [0x10, counter, 8 bytes rumble]: rumble only.
 *
 * Bring-up: device info (0x02), SPI flash reads (0x10) of the factory and
 * user stick calibration (0x603D, 0x8010) and IMU calibration (0x6020,
 * 0x8026), vibration on (0x48), IMU on (0x40), full report mode 0x30 (0x03),
 * player lights = port (0x30), HOME ring on (0x38). Every step is best
 * effort: clones often ignore some of them, and a pad that answers nothing at
 * all is still read through its plain 0x3F report.
 *
 * Input 0x30 (USB and Bluetooth alike, ~8 ms / 15 ms): bytes 3-5 buttons,
 * 6-11 the two sticks as 12-bit pairs, 13-48 three IMU samples (accel XYZ,
 * gyro XYZ, int16 LE). Input 0x3F (the pad's power-on mode, sent on change):
 * 2 button bytes, a hat, 4 x u16 sticks centred on 0x8000 (HID orientation,
 * down = larger). 0x21 replies carry the 0x30 input bytes too.
 *
 * Face buttons go by POSITION by default -- B (bottom) = Cross, A (right) =
 * Circle, Y (left) = Square, X (top) = Triangle -- so the game's "press X to
 * jump" is the same thumb movement as on a DUALSHOCK. switch_layout = label
 * (input.ini [gamepad], or PAD_HOST="switch_layout=label") maps by printed
 * letter instead, as an Xbox pad's letters sit: A = Cross, B = Circle,
 * X = Square, Y = Triangle. ZL/ZR = L2/R2 (digital, full pressure), L/R =
 * L1/R1, Minus = SELECT, Plus = START, Capture = SELECT too, HOME = PS.
 * switch_home_led = 0..100 sets the HOME ring (default 40, 0 = off).
 */
#if defined(_WIN32)

#include "pad_host.h"
#include "cellPad.h"

#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#ifndef WIN32_LEAN_AND_MEAN
  #define WIN32_LEAN_AND_MEAN
#endif
#include <windows.h>

/* ---------------------------------------------------------------------------
 * Protocol constants
 * -----------------------------------------------------------------------*/

#define SW_VID_NINTENDO   0x057E
#define SW_PID_PRO        0x2009

#define SW_OUT_SUBCMD     0x01
#define SW_OUT_RUMBLE     0x10
#define SW_OUT_USB        0x80
#define SW_IN_REPLY       0x21
#define SW_IN_FULL        0x30
#define SW_IN_SIMPLE      0x3F
#define SW_IN_USB_REPLY   0x81

#define SW_USB_STATUS     0x01
#define SW_USB_HANDSHAKE  0x02
#define SW_USB_HIGHSPEED  0x03
#define SW_USB_NO_TIMEOUT 0x04

#define SW_SUB_DEVICE_INFO   0x02
#define SW_SUB_INPUT_MODE    0x03
#define SW_SUB_SPI_READ      0x10
#define SW_SUB_PLAYER_LIGHTS 0x30
#define SW_SUB_HOME_LIGHT    0x38
#define SW_SUB_IMU           0x40
#define SW_SUB_VIBRATION     0x48

#define SW_SPI_FACTORY_STICKS 0x603D    /* 2 x 9 bytes: left, right */
#define SW_SPI_USER_STICKS    0x8010    /* B2 A1 + 9 bytes left @+2, B2 A1 + 9 bytes right @+0x0B */
#define SW_SPI_FACTORY_IMU    0x6020    /* 24 bytes */
#define SW_SPI_USER_IMU       0x8026    /* B2 A1 + 24 bytes */

#define SW_OUT_MAX        128
#define SW_IN_MAX         512

/* Write pacing, from SDL: written to faster than every 30 ms a Bluetooth pad
 * can drop the link (and over USB the motors miss commands), and a running
 * rumble dies out unless re-sent about every 50 ms. The refresh asked of the
 * pad host is 40 ms because its timer runs on the 15.6 ms system tick. */
#define SW_MIN_GAP_MS         30
#define SW_RUMBLE_REFRESH_MS  40

/* Defaults for a stick whose calibration is missing or implausible. */
#define SW_STICK_CENTER   2048
#define SW_STICK_EXTENT   1400

static const u8 sw_neutral_rumble[8] = { 0x00, 0x01, 0x40, 0x40, 0x00, 0x01, 0x40, 0x40 };

/* ---------------------------------------------------------------------------
 * State
 * -----------------------------------------------------------------------*/

typedef struct { s16 center, below, above; } SwAxisCal;     /* 12-bit raw; extents from centre */

typedef struct {
    SwAxisCal stick[2][2];          /* [left, right][x, y] */
    float acc_off[3], acc_k[3];     /* G = (raw - off) * k */
    float gyro_off[3], gyro_k[3];   /* deg/s = (raw - off) * k */
    u8    usb, labels;
    u8    imu_on, mode_set, vib_on;
    u8    unresponsive, fails;
    u8    counter;                  /* packet counter, 0..15 */
    int   sent_port;                /* port shown on the player lights; SW_PORT_UNSENT before any */
    unsigned long long last_write;  /* ms of the last output packet */
    s32   simple_min[4], simple_max[4];     /* 0x3F stick extents seen, about 0x8000 */
    u16   sensor[4];
    u8    has_motion;
    u8    battery;
    u8    fw_major, fw_minor, dev_type;
    char  cal_src[48];
} SwPriv;

#define SW_PORT_UNSENT (-100)

#ifdef __cplusplus
static_assert(sizeof(SwPriv) <= sizeof(((PadHostDevice*)0)->priv), "SwPriv too big");
#else
_Static_assert(sizeof(SwPriv) <= sizeof(((PadHostDevice*)0)->priv), "SwPriv too big");
#endif

static SwPriv* sw_priv(PadHostDevice* d) { return (SwPriv*)(void*)d->priv; }

static unsigned long long sw_clock_default(void) { return (unsigned long long)GetTickCount64(); }
static void sw_sleep_default(unsigned ms) { Sleep(ms); }
static unsigned long long (*s_sw_clock)(void) = sw_clock_default;  /* tests substitute these */
static void (*s_sw_sleep)(unsigned ms) = sw_sleep_default;

/* ---------------------------------------------------------------------------
 * Output packets
 * -----------------------------------------------------------------------*/

/* Amplitude 0..1 -> the 7-bit HD rumble amplitude code (0..100): the
 * piecewise-logarithmic scale of the HD rumble amplitude table, as CTCaer's
 * jc_toolkit encodes it (code 100 = amplitude 1.0, the safe maximum). */
static int sw_amp_code(float a)
{
    if (!(a > 0.0f)) return 0;
    if (a > 1.0f) a = 1.0f;
    float e;
    if (a > 0.23f)       e = log2f(a * 8.7f) * 32.0f;
    else if (a > 0.12f)  e = log2f(a * 17.0f) * 16.0f;
    else                 e = 16.0f + 4.0f * log2f(a / 0.112f);
    float r = floorf(e + 0.5f);
    int c = (int)r;
    return c < 1 ? 1 : c > 100 ? 100 : c;
}

/* One actuator's 4 bytes at the neutral frequencies (high band 320 Hz,
 * low band 160 Hz) with the given band amplitudes. Both codes 0 gives the
 * neutral pattern 00 01 40 40. */
static void sw_encode_rumble(u8 out[4], float hi_amp, float lo_amp)
{
    const int hf = 0x0100;          /* 320 Hz: (code 0xA0 - 0x60) * 4 */
    const int lf = 0x40;            /* 160 Hz: code 0x80 - 0x40 */
    int eh = sw_amp_code(hi_amp), el = sw_amp_code(lo_amp);
    out[0] = (u8)(hf & 0xFF);
    out[1] = (u8)((eh * 2) | ((hf >> 8) & 0x01));
    out[2] = (u8)(lf | ((el & 1) << 7));
    out[3] = (u8)(0x40 + el / 2);
}

/* PS3 motors -> both actuators: the large (0..255) drives the low band, the
 * small one (on/off) the high band, the way SDL feeds low/high frequency
 * rumble to this pad. */
static void sw_rumble_bytes(u8 out[8], u8 small_motor, u8 large_motor)
{
    float lo = (float)large_motor / 255.0f;
    float hi = small_motor ? 0.6f : 0.0f;
    sw_encode_rumble(out, hi, lo);
    memcpy(out + 4, out, 4);
}

static void sw_pkt_subcmd(u8* out, int n, u8 counter, const u8 rumble[8], u8 sub, const u8* args, int nargs)
{
    memset(out, 0, (size_t)n);
    out[0] = SW_OUT_SUBCMD;
    out[1] = (u8)(counter & 0x0F);
    memcpy(out + 2, rumble, 8);
    out[10] = sub;
    if (nargs > 0 && 11 + nargs <= n) memcpy(out + 11, args, (size_t)nargs);
}

static void sw_pkt_rumble(u8* out, int n, u8 counter, const u8 rumble[8])
{
    memset(out, 0, (size_t)n);
    out[0] = SW_OUT_RUMBLE;
    out[1] = (u8)(counter & 0x0F);
    memcpy(out + 2, rumble, 8);
}

/* Player lights for a PS3 port, numbered as a DUALSHOCK 3 shows it (the pad
 * host's mask: ports 1-4 one light each, 5-7 the fourth light plus light
 * 1-3). Subcommand 0x30's low nibble = lights on, high nibble = flashing. */
static u8 sw_port_lights(int port)
{
    return (u8)(padhost_port_led_mask(port) & 0x0F);
}

/* HOME ring at a steady intensity (0..15); 0 = off. */
static void sw_home_light_args(u8 args[4], int intensity)
{
    if (intensity < 0) intensity = 0;
    if (intensity > 15) intensity = 15;
    args[0] = 0x01;                         /* no mini cycles, 8 ms base */
    args[1] = (u8)(intensity << 4);         /* start intensity, repeat forever */
    args[2] = (u8)(intensity << 4);         /* first cycle intensity */
    args[3] = 0x00;
}

static int sw_out_len(const PadHostDevice* d, const SwPriv* p)
{
    int n = d->out_len > 0 ? d->out_len : (p->usb ? 64 : 49);
    return n > SW_OUT_MAX ? SW_OUT_MAX : n;
}

static int sw_in_cap(const PadHostDevice* d)
{
    return (d->in_len > 0 && d->in_len <= SW_IN_MAX) ? d->in_len : SW_IN_MAX;
}

/* ---------------------------------------------------------------------------
 * Commands with replies (open() only: the reader thread is not running yet)
 * -----------------------------------------------------------------------*/

static int sw_write(PadHostDevice* d, SwPriv* p, const u8* out, int n)
{
    p->last_write = s_sw_clock();
    return padhost_dev_write(d, out, n);
}

/* Read until a report satisfying want() arrives or timeout_ms passes. */
static int sw_wait(PadHostDevice* d, u8* in, int cap, int timeout_ms,
                   int (*want)(const u8* in, int len, int arg), int arg)
{
    unsigned long long deadline = s_sw_clock() + (unsigned long long)timeout_ms;
    for (;;) {
        unsigned long long now = s_sw_clock();
        if (now >= deadline) return -1;
        int got = padhost_dev_read(d, in, cap, (int)(deadline - now));
        if (got <= 0) return -1;
        if (want(in, got, arg)) return got;
    }
}

static int sw_want_usb_reply(const u8* in, int len, int cmd)
{
    return len >= 2 && in[0] == SW_IN_USB_REPLY && in[1] == (u8)cmd;
}

static int sw_want_subcmd_reply(const u8* in, int len, int sub)
{
    return len >= 15 && in[0] == SW_IN_REPLY && in[14] == (u8)sub;
}

static int sw_usb_cmd(PadHostDevice* d, SwPriv* p, u8 cmd, int wait_reply)
{
    u8 out[SW_OUT_MAX], in[SW_IN_MAX];
    int n = sw_out_len(d, p);
    memset(out, 0, sizeof out);
    out[0] = SW_OUT_USB;
    out[1] = cmd;
    if (sw_write(d, p, out, n) < 0) return -1;
    if (!wait_reply) return 0;
    return sw_wait(d, in, sw_in_cap(d), 100, sw_want_usb_reply, cmd) > 0 ? 0 : -1;
}

/* Send a subcommand and wait for its acknowledged 0x21 reply (copied to
 * reply, which must hold the input report length). The reply paces the next
 * write, as in SDL. Three tries, one once the pad has ignored two
 * subcommands in a row (a clone that does not speak this part of the
 * protocol should not stall bring-up for seconds). */
static int sw_subcmd(PadHostDevice* d, SwPriv* p, u8 sub, const u8* args, int nargs, u8* reply)
{
    u8 out[SW_OUT_MAX];
    u8 in[SW_IN_MAX];
    int n = sw_out_len(d, p), cap = sw_in_cap(d);
    int tries = p->unresponsive ? 1 : 3;
    for (int t = 0; t < tries; t++) {
        sw_pkt_subcmd(out, n, p->counter, sw_neutral_rumble, sub, args, nargs);
        p->counter = (u8)((p->counter + 1) & 0x0F);
        if (sw_write(d, p, out, n) < 0) return -1;
        int got = sw_wait(d, in, cap, p->usb ? 100 : 150, sw_want_subcmd_reply, sub);
        if (got > 0 && (in[13] & 0x80)) {
            if (reply) { memset(reply, 0, (size_t)cap); memcpy(reply, in, (size_t)got); }
            p->fails = 0;
            return 0;
        }
    }
    if (++p->fails >= 2) p->unresponsive = 1;
    return -1;
}

static int sw_spi_read(PadHostDevice* d, SwPriv* p, u32 addr, int len, u8* out)
{
    u8 args[5] = { (u8)addr, (u8)(addr >> 8), (u8)(addr >> 16), (u8)(addr >> 24), (u8)len };
    u8 r[SW_IN_MAX];
    if (len < 1 || len > 0x1D) return -1;
    if (sw_subcmd(d, p, SW_SUB_SPI_READ, args, 5, r) != 0) return -1;
    u32 got = (u32)r[15] | ((u32)r[16] << 8) | ((u32)r[17] << 16) | ((u32)r[18] << 24);
    if (got != addr || r[19] != (u8)len) return -1;
    memcpy(out, r + 20, (size_t)len);
    return 0;
}

/* ---------------------------------------------------------------------------
 * Calibration
 * -----------------------------------------------------------------------*/

/* Nine bytes = six 12-bit values, packed little-endian in pairs. */
static void sw_unpack12(const u8* c, u16 v[6])
{
    for (int i = 0; i < 3; i++) {
        const u8* q = c + i * 3;
        v[i * 2]     = (u16)(q[0] | ((q[1] & 0x0F) << 8));
        v[i * 2 + 1] = (u16)((q[1] >> 4) | (q[2] << 4));
    }
}

static int sw_axis_cal_ok(const SwAxisCal* a)
{
    return a->center >= 1024 && a->center <= 3072 &&
           a->below >= 512 && a->below <= 2047 && a->above >= 512 && a->above <= 2047;
}

/* The two sticks store their values in different orders:
 *   left:  X above, Y above, X centre, Y centre, X below, Y below
 *   right: X centre, Y centre, X below, Y below, X above, Y above
 * Returns 1 when the stick's values are plausible (and stores them). */
static int sw_decode_stick(SwPriv* p, int stick, const u8* c9)
{
    u16 v[6];
    SwAxisCal a[2];
    sw_unpack12(c9, v);
    for (int ax = 0; ax < 2; ax++) {
        if (stick == 0) { a[ax].above = (s16)v[ax]; a[ax].center = (s16)v[2 + ax]; a[ax].below = (s16)v[4 + ax]; }
        else            { a[ax].center = (s16)v[ax]; a[ax].below = (s16)v[2 + ax]; a[ax].above = (s16)v[4 + ax]; }
        if (!sw_axis_cal_ok(&a[ax])) return 0;
    }
    p->stick[stick][0] = a[0];
    p->stick[stick][1] = a[1];
    return 1;
}

static void sw_default_cal(SwPriv* p)
{
    for (int s = 0; s < 2; s++)
        for (int ax = 0; ax < 2; ax++) {
            p->stick[s][ax].center = SW_STICK_CENTER;
            p->stick[s][ax].below = p->stick[s][ax].above = SW_STICK_EXTENT;
        }
    for (int i = 0; i < 3; i++) {
        p->acc_off[i] = 0.0f;  p->acc_k[i] = 4.0f / 16384.0f;     /* +-8 G: 4096 per G */
        p->gyro_off[i] = 0.0f; p->gyro_k[i] = 936.0f / 13371.0f;  /* +-2000 deg/s */
    }
}

static s16 sw_le16(const u8* b) { return (s16)(u16)(b[0] | (b[1] << 8)); }

/* 24 bytes: accel origin XYZ, accel sensitivity XYZ, gyro origin XYZ, gyro
 * sensitivity XYZ (int16 LE; nominal sensitivities 16384 and 13371). Applied
 * as Linux hid-nintendo does: divide by (sensitivity - origin). */
static int sw_decode_imu(SwPriv* p, const u8* c)
{
    float ao[3], as[3], go[3], gs[3];
    for (int i = 0; i < 3; i++) {
        ao[i] = sw_le16(c + i * 2);      as[i] = sw_le16(c + 6 + i * 2);
        go[i] = sw_le16(c + 12 + i * 2); gs[i] = sw_le16(c + 18 + i * 2);
        if (fabsf(ao[i]) > 2000.0f || as[i] < 12000.0f || as[i] > 20000.0f) return 0;
        if (fabsf(go[i]) > 2000.0f || gs[i] < 10000.0f || gs[i] > 17000.0f) return 0;
    }
    for (int i = 0; i < 3; i++) {
        p->acc_off[i] = ao[i];  p->acc_k[i] = 4.0f / (as[i] - ao[i]);
        p->gyro_off[i] = go[i]; p->gyro_k[i] = 936.0f / (gs[i] - go[i]);
    }
    return 1;
}

static void sw_load_calibration(PadHostDevice* d, SwPriv* p)
{
    u8 f[0x12], u[0x16], imu[0x1A];
    const char* src[2] = { "default", "default" };
    if (sw_spi_read(d, p, SW_SPI_FACTORY_STICKS, 0x12, f) == 0) {
        if (sw_decode_stick(p, 0, f))     src[0] = "factory";
        if (sw_decode_stick(p, 1, f + 9)) src[1] = "factory";
    }
    if (sw_spi_read(d, p, SW_SPI_USER_STICKS, 0x16, u) == 0) {
        if (u[0] == 0xB2 && u[1] == 0xA1 && sw_decode_stick(p, 0, u + 2))       src[0] = "user";
        if (u[0x0B] == 0xB2 && u[0x0C] == 0xA1 && sw_decode_stick(p, 1, u + 0x0D)) src[1] = "user";
    }
    const char* isrc = "default";
    if (sw_spi_read(d, p, SW_SPI_FACTORY_IMU, 0x18, imu) == 0 && sw_decode_imu(p, imu)) isrc = "factory";
    if (sw_spi_read(d, p, SW_SPI_USER_IMU, 0x1A, imu) == 0 && imu[0] == 0xB2 && imu[1] == 0xA1 &&
        sw_decode_imu(p, imu + 2)) isrc = "user";
    snprintf(p->cal_src, sizeof p->cal_src, "sticks %s/%s, IMU %s", src[0], src[1], isrc);
}

/* ---------------------------------------------------------------------------
 * Input
 * -----------------------------------------------------------------------*/

enum {
    SWB_A = 1 << 0, SWB_B = 1 << 1, SWB_X = 1 << 2, SWB_Y = 1 << 3,
    SWB_L = 1 << 4, SWB_R = 1 << 5, SWB_ZL = 1 << 6, SWB_ZR = 1 << 7,
    SWB_MINUS = 1 << 8, SWB_PLUS = 1 << 9, SWB_LS = 1 << 10, SWB_RS = 1 << 11,
    SWB_HOME = 1 << 12, SWB_CAPTURE = 1 << 13,
    SWB_UP = 1 << 14, SWB_DOWN = 1 << 15, SWB_LEFT = 1 << 16, SWB_RIGHT = 1 << 17,
};

/* -1..1 -> 0..255, centre 128 */
static u8 sw_n_to_u8(float n)
{
    if (n > 1.0f) n = 1.0f;
    if (n < -1.0f) n = -1.0f;
    float f = n >= 0.0f ? 128.0f + floorf(n * 127.0f + 0.5f)
                        : 128.0f - floorf(-n * 128.0f + 0.5f);
    int v = (int)f;
    return (u8)(v < 0 ? 0 : v > 255 ? 255 : v);
}

/* 12-bit raw -> PS3 0..255 through the calibration. invert: the Switch's Y
 * grows upward, the PS3's downward. */
static u8 sw_stick_u8(const SwAxisCal* c, int raw, int invert)
{
    int dv = raw - c->center;
    float n = dv >= 0 ? (float)dv / (float)c->above : (float)dv / (float)c->below;
    return sw_n_to_u8(invert ? -n : n);
}

static u16 sw_clamp10(float v)
{
    float f = floorf(v + 0.5f);
    int i = (int)f;
    return (u16)(i < 0 ? 0 : i > 1023 ? 1023 : i);
}

/* Three IMU samples (36 bytes at report offset 13), averaged, to SIXAXIS
 * units. The Switch IMU axes are X forward, Y left, Z up; turned into the
 * PlayStation convention (X right, Y up, Z toward the player) the way SDL
 * does, then to DUALSHOCK 3 counts the way RPCS3 converts a DS4: accel
 * 512 - 113 per G, gyro (yaw) 512 - 123 per 90 deg/s. A pad lying flat reads
 * x 512, y 399, z 512, g 512. */
static int sw_parse_imu(SwPriv* p, const u8* imu)
{
    float acc[3] = { 0, 0, 0 }, gyr[3] = { 0, 0, 0 };
    int nonzero = 0;
    for (int s = 0; s < 3; s++)
        for (int i = 0; i < 3; i++) {
            s16 a = sw_le16(imu + s * 12 + i * 2), g = sw_le16(imu + s * 12 + 6 + i * 2);
            nonzero |= a | g;
            acc[i] += ((float)a - p->acc_off[i]) * p->acc_k[i];
            gyr[i] += ((float)g - p->gyro_off[i]) * p->gyro_k[i];
        }
    if (!nonzero) return 0;         /* a clone without an IMU */
    for (int i = 0; i < 3; i++) { acc[i] /= 3.0f; gyr[i] /= 3.0f; }
    p->sensor[0] = sw_clamp10(512.0f + 113.0f * acc[1]);
    p->sensor[1] = sw_clamp10(512.0f - 113.0f * acc[2]);
    p->sensor[2] = sw_clamp10(512.0f + 113.0f * acc[0]);
    p->sensor[3] = sw_clamp10(512.0f - gyr[2] * (123.0f / 90.0f));
    return 1;
}

/* Battery nibble: level 0/2/4/6/8 in bits 7-5, bit 4 charging. */
static u8 sw_battery_pct(u8 b)
{
    if (b == 0) return 255;         /* clones that leave it zero */
    int level = (b >> 5) & 7;
    return (u8)(level >= 4 ? 100 : level * 25);
}

static void sw_fill_state(PadHostDevice* d, SwPriv* p, u32 sb, const u8 sticks[4], PadHostPortState* st)
{
    u16 b = 0;
    if (p->labels) {
        if (sb & SWB_A) b |= CELL_PAD_CTRL_CROSS;
        if (sb & SWB_B) b |= CELL_PAD_CTRL_CIRCLE;
        if (sb & SWB_X) b |= CELL_PAD_CTRL_SQUARE;
        if (sb & SWB_Y) b |= CELL_PAD_CTRL_TRIANGLE;
    } else {
        if (sb & SWB_B) b |= CELL_PAD_CTRL_CROSS;
        if (sb & SWB_A) b |= CELL_PAD_CTRL_CIRCLE;
        if (sb & SWB_Y) b |= CELL_PAD_CTRL_SQUARE;
        if (sb & SWB_X) b |= CELL_PAD_CTRL_TRIANGLE;
    }
    if (sb & SWB_L)  b |= CELL_PAD_CTRL_L1;
    if (sb & SWB_R)  b |= CELL_PAD_CTRL_R1;
    if (sb & SWB_ZL) b |= CELL_PAD_CTRL_L2;
    if (sb & SWB_ZR) b |= CELL_PAD_CTRL_R2;
    if (sb & (SWB_MINUS | SWB_CAPTURE)) b |= CELL_PAD_CTRL_SELECT;
    if (sb & SWB_PLUS) b |= CELL_PAD_CTRL_START;
    if (sb & SWB_LS) b |= CELL_PAD_CTRL_L3;
    if (sb & SWB_RS) b |= CELL_PAD_CTRL_R3;
    if (sb & SWB_UP)    b |= CELL_PAD_CTRL_UP;
    if (sb & SWB_DOWN)  b |= CELL_PAD_CTRL_DOWN;
    if (sb & SWB_LEFT)  b |= CELL_PAD_CTRL_LEFT;
    if (sb & SWB_RIGHT) b |= CELL_PAD_CTRL_RIGHT;

    st->connected = 1;
    st->kind = PADHOST_KIND_SWITCH_PRO;
    st->bus = d->bus;
    st->vid = d->vid;
    st->pid = d->pid;
    st->buttons = b;
    st->ps = (sb & SWB_HOME) ? 1 : 0;
    st->lx = sticks[0]; st->ly = sticks[1]; st->rx = sticks[2]; st->ry = sticks[3];
    static const u16 press_bit[12] = {
        CELL_PAD_CTRL_RIGHT, CELL_PAD_CTRL_LEFT, CELL_PAD_CTRL_UP, CELL_PAD_CTRL_DOWN,
        CELL_PAD_CTRL_TRIANGLE, CELL_PAD_CTRL_CIRCLE, CELL_PAD_CTRL_CROSS, CELL_PAD_CTRL_SQUARE,
        CELL_PAD_CTRL_L1, CELL_PAD_CTRL_R1, CELL_PAD_CTRL_L2, CELL_PAD_CTRL_R2 };
    for (int i = 0; i < 12; i++) st->press[i] = (b & press_bit[i]) ? 255 : 0;
    st->has_pressure = 0;
    st->has_motion = p->has_motion;
    if (p->has_motion) {
        st->sensor_x = p->sensor[0]; st->sensor_y = p->sensor[1];
        st->sensor_z = p->sensor[2]; st->sensor_g = p->sensor[3];
    } else {
        st->sensor_x = PADHOST_SENSOR_NEUTRAL_X; st->sensor_y = PADHOST_SENSOR_NEUTRAL_Y;
        st->sensor_z = PADHOST_SENSOR_NEUTRAL_Z; st->sensor_g = PADHOST_SENSOR_NEUTRAL_G;
    }
    st->battery = p->battery;
}

/* Bytes 2..11 of 0x30 / 0x21: battery, buttons, sticks. */
static void sw_parse_standard(PadHostDevice* d, SwPriv* p, const u8* rep, PadHostPortState* st)
{
    u8 r = rep[3], s = rep[4], l = rep[5];
    u32 sb = 0;
    if (r & 0x01) sb |= SWB_Y;      if (r & 0x02) sb |= SWB_X;
    if (r & 0x04) sb |= SWB_B;      if (r & 0x08) sb |= SWB_A;
    if (r & 0x40) sb |= SWB_R;      if (r & 0x80) sb |= SWB_ZR;
    if (s & 0x01) sb |= SWB_MINUS;  if (s & 0x02) sb |= SWB_PLUS;
    if (s & 0x04) sb |= SWB_RS;     if (s & 0x08) sb |= SWB_LS;
    if (s & 0x10) sb |= SWB_HOME;   if (s & 0x20) sb |= SWB_CAPTURE;
    if (l & 0x01) sb |= SWB_DOWN;   if (l & 0x02) sb |= SWB_UP;
    if (l & 0x04) sb |= SWB_RIGHT;  if (l & 0x08) sb |= SWB_LEFT;
    if (l & 0x40) sb |= SWB_L;      if (l & 0x80) sb |= SWB_ZL;

    int lx = rep[6] | ((rep[7] & 0x0F) << 8), ly = (rep[7] >> 4) | (rep[8] << 4);
    int rx = rep[9] | ((rep[10] & 0x0F) << 8), ry = (rep[10] >> 4) | (rep[11] << 4);
    u8 sticks[4] = {
        sw_stick_u8(&p->stick[0][0], lx, 0), sw_stick_u8(&p->stick[0][1], ly, 1),
        sw_stick_u8(&p->stick[1][0], rx, 0), sw_stick_u8(&p->stick[1][1], ry, 1) };
    p->battery = sw_battery_pct(rep[2]);
    sw_fill_state(d, p, sb, sticks, st);
}

/* The 0x3F sticks have no calibration: their range is learned. Start at
 * half the u16 span about 0x8000 (so a stick reaches full deflection
 * straight away) and widen to whatever the stick is seen to reach, as SDL
 * does for this report. */
static u8 sw_simple_axis(SwPriv* p, int i, u16 raw, int invert)
{
    s32 dv = (s32)raw - 0x8000;
    if (dv > p->simple_max[i]) p->simple_max[i] = dv;
    if (dv < p->simple_min[i]) p->simple_min[i] = dv;
    float n = dv >= 0 ? (float)dv / (float)p->simple_max[i] : (float)dv / (float)-p->simple_min[i];
    if (dv == 0) n = 0.0f;
    return sw_n_to_u8(invert ? -n : n);
}

static void sw_parse_simple(PadHostDevice* d, SwPriv* p, const u8* rep, PadHostPortState* st)
{
    static const u32 hat[8] = { SWB_UP, SWB_UP | SWB_RIGHT, SWB_RIGHT, SWB_DOWN | SWB_RIGHT,
                                SWB_DOWN, SWB_DOWN | SWB_LEFT, SWB_LEFT, SWB_UP | SWB_LEFT };
    u8 b0 = rep[1], b1 = rep[2];
    u32 sb = 0;
    if (b0 & 0x01) sb |= SWB_B;     if (b0 & 0x02) sb |= SWB_A;
    if (b0 & 0x04) sb |= SWB_Y;     if (b0 & 0x08) sb |= SWB_X;
    if (b0 & 0x10) sb |= SWB_L;     if (b0 & 0x20) sb |= SWB_R;
    if (b0 & 0x40) sb |= SWB_ZL;    if (b0 & 0x80) sb |= SWB_ZR;
    if (b1 & 0x01) sb |= SWB_MINUS; if (b1 & 0x02) sb |= SWB_PLUS;
    if (b1 & 0x04) sb |= SWB_LS;    if (b1 & 0x08) sb |= SWB_RS;
    if (b1 & 0x10) sb |= SWB_HOME;  if (b1 & 0x20) sb |= SWB_CAPTURE;
    if (rep[3] < 8) sb |= hat[rep[3]];
    u8 sticks[4];
    for (int i = 0; i < 4; i++)
        sticks[i] = sw_simple_axis(p, i, (u16)(rep[4 + i * 2] | (rep[5 + i * 2] << 8)), 0);
    sw_fill_state(d, p, sb, sticks, st);
}

/* ---------------------------------------------------------------------------
 * Driver
 * -----------------------------------------------------------------------*/

static int sw_match(const PadHostDevice* d)
{
    if (d->vid != SW_VID_NINTENDO || d->pid != SW_PID_PRO) return 0;
    if (d->usage_page && !(d->usage_page == 0x01 && (d->usage == 0x04 || d->usage == 0x05))) return 0;
    return 100;
}

static int sw_cfg_labels(void)
{
    const char* v = padhost_config_get("switch_layout");
    if (!v) return 0;
    while (*v == ' ' || *v == '\t') v++;
    char c = (char)(v[0] | 0x20);
    return c == 'l' || c == 'x';    /* "label(s)", "letter(s)", "xbox" */
}

static int sw_cfg_home_light(void)
{
    const char* v = padhost_config_get("switch_home_led");
    int pct = v ? atoi(v) : 40;
    if (pct <= 0) return 0;
    if (pct > 100) pct = 100;
    return (pct * 15 + 99) / 100;
}

static int sw_open(PadHostDevice* d)
{
    SwPriv* p = sw_priv(d);
    memset(p, 0, sizeof *p);
    p->sent_port = SW_PORT_UNSENT;
    p->battery = 255;
    for (int i = 0; i < 4; i++) { p->simple_max[i] = 0x4000; p->simple_min[i] = -0x4000; }
    p->labels = (u8)sw_cfg_labels();
    sw_default_cal(p);

    /* The USB handshake doubles as the bus test when the host could not tell:
     * a Bluetooth pad never answers 0x80 commands. */
    if (d->bus == PADHOST_BUS_USB) p->usb = 1;
    else if (d->bus == PADHOST_BUS_OTHER) p->usb = sw_usb_cmd(d, p, SW_USB_STATUS, 1) == 0;
    if (p->usb) {
        if (d->bus == PADHOST_BUS_USB) sw_usb_cmd(d, p, SW_USB_STATUS, 1);
        /* Clones (8BitDo M30/SF30 Pro) ignore some of these and work anyway. */
        sw_usb_cmd(d, p, SW_USB_HANDSHAKE, 1);
        sw_usb_cmd(d, p, SW_USB_HIGHSPEED, 1);
        sw_usb_cmd(d, p, SW_USB_HANDSHAKE, 1);
        sw_usb_cmd(d, p, SW_USB_NO_TIMEOUT, 0);
    }

    u8 r[SW_IN_MAX];
    if (sw_subcmd(d, p, SW_SUB_DEVICE_INFO, NULL, 0, r) == 0) {
        p->fw_major = r[15]; p->fw_minor = r[16]; p->dev_type = r[17];
        /* The Bluetooth address (big-endian at 19..24) is the pad's identity
         * on both buses -- over USB every Pro Controller has the same serial
         * string -- so it keeps its port across a USB <-> Bluetooth switch. */
        const u8* m = r + 19;
        if (m[0] | m[1] | m[2] | m[3] | m[4] | m[5])
            snprintf(d->serial, sizeof d->serial, "%02x%02x%02x%02x%02x%02x", m[0], m[1], m[2], m[3], m[4], m[5]);
    }
    sw_load_calibration(d, p);

    u8 on = 1, mode = SW_IN_FULL;
    p->vib_on = sw_subcmd(d, p, SW_SUB_VIBRATION, &on, 1, NULL) == 0;
    p->imu_on = sw_subcmd(d, p, SW_SUB_IMU, &on, 1, NULL) == 0;
    p->mode_set = sw_subcmd(d, p, SW_SUB_INPUT_MODE, &mode, 1, NULL) == 0;

    /* The port comes after open(); until then the lights are off rather than
     * the pad's "searching" sweep, and the first build_output() sets them. */
    u8 lights = sw_port_lights(d->port);
    if (sw_subcmd(d, p, SW_SUB_PLAYER_LIGHTS, &lights, 1, NULL) == 0) p->sent_port = d->port;
    u8 home[4];
    sw_home_light_args(home, sw_cfg_home_light());
    sw_subcmd(d, p, SW_SUB_HOME_LIGHT, home, 4, NULL);
    d->out_refresh_ms = SW_RUMBLE_REFRESH_MS;

    char fw[32];
    if (p->fw_major || p->fw_minor) snprintf(fw, sizeof fw, "firmware %X.%02X", p->fw_major, p->fw_minor);
    else snprintf(fw, sizeof fw, "no device info");
    padhost_logf("switch pro %04X:%04X %s: %s, %s, %s, rumble %s, face buttons by %s",
                 d->vid, d->pid, p->usb ? "USB" : "Bluetooth", fw, p->cal_src,
                 p->mode_set ? "full reports (0x30)" : "simple reports (0x3F) only",
                 p->vib_on ? "on" : "unconfirmed", p->labels ? "label" : "position");
    return 0;
}

static int sw_parse(PadHostDevice* d, const unsigned char* rep, int len, PadHostPortState* st)
{
    SwPriv* p = sw_priv(d);
    if (len < 1) return 0;
    switch (rep[0]) {
    case SW_IN_FULL:
        if (len < 13) return 0;
        if (len >= 49) p->has_motion = (u8)(p->imu_on && sw_parse_imu(p, rep + 13));
        sw_parse_standard(d, p, rep, st);
        d->streams = 1;             /* 0x30 comes every 8 / 15 ms */
        return 1;
    case SW_IN_REPLY:
        if (len < 13) return 0;
        sw_parse_standard(d, p, rep, st);
        return 1;
    case SW_IN_SIMPLE:
        if (len < 12) return 0;
        sw_parse_simple(d, p, rep, st);
        d->streams = 0;             /* 0x3F is sent on change only */
        return 1;
    default:
        return 0;   /* 0x81 handshake replies, NFC/IR modes */
    }
}

/* The pad host calls this when the port or the motors changed, and every
 * out_refresh_ms while a motor runs; each call that returns a packet gets it
 * written. The player lights go out (in an 0x01 packet that carries the
 * rumble too) when the port changed, else an 0x10 rumble packet. A motor
 * change that comes within SW_MIN_GAP_MS of the previous packet is skipped:
 * the motors are running, so the next refresh, at most out_refresh_ms away,
 * sends the values current then. A stop is never skipped. */
static int sw_build_output(PadHostDevice* d, u8 small_motor, u8 large_motor, int port,
                           unsigned char* out, int cap)
{
    SwPriv* p = sw_priv(d);
    int n = sw_out_len(d, p);
    if (n > cap) n = cap;
    if (n < 12) return 0;
    unsigned long long now = s_sw_clock();
    int lights_due = port != p->sent_port;
    int stop = !small_motor && !large_motor;
    if (!lights_due && !stop && p->last_write && now - p->last_write < SW_MIN_GAP_MS) return 0;

    u8 rum[8];
    sw_rumble_bytes(rum, small_motor, large_motor);
    if (lights_due) {
        u8 lights = sw_port_lights(port);
        sw_pkt_subcmd(out, n, p->counter, rum, SW_SUB_PLAYER_LIGHTS, &lights, 1);
        p->sent_port = port;
    } else {
        sw_pkt_rumble(out, n, p->counter, rum);
    }
    p->counter = (u8)((p->counter + 1) & 0x0F);
    p->last_write = now;
    return n;
}

/* Motors off, HOME ring and player lights off, and back to the simple 0x3F
 * report other programs expect. Writes only (the pad host may be on its
 * ExitProcess path), paced so a Bluetooth pad takes all four. */
static void sw_close(PadHostDevice* d)
{
    SwPriv* p = sw_priv(d);
    u8 out[SW_OUT_MAX];
    int n = sw_out_len(d, p);
    unsigned gap = p->usb ? 8 : SW_MIN_GAP_MS;

    sw_pkt_rumble(out, n, p->counter, sw_neutral_rumble);
    p->counter = (u8)((p->counter + 1) & 0x0F);
    sw_write(d, p, out, n);

    u8 home[4];
    sw_home_light_args(home, 0);
    s_sw_sleep(gap);
    sw_pkt_subcmd(out, n, p->counter, sw_neutral_rumble, SW_SUB_HOME_LIGHT, home, 4);
    p->counter = (u8)((p->counter + 1) & 0x0F);
    sw_write(d, p, out, n);

    u8 lights = 0;
    s_sw_sleep(gap);
    sw_pkt_subcmd(out, n, p->counter, sw_neutral_rumble, SW_SUB_PLAYER_LIGHTS, &lights, 1);
    p->counter = (u8)((p->counter + 1) & 0x0F);
    sw_write(d, p, out, n);

    if (p->mode_set) {
        u8 mode = SW_IN_SIMPLE;
        s_sw_sleep(gap);
        sw_pkt_subcmd(out, n, p->counter, sw_neutral_rumble, SW_SUB_INPUT_MODE, &mode, 1);
        p->counter = (u8)((p->counter + 1) & 0x0F);
        sw_write(d, p, out, n);
    }
}

const PadHostDriver padhost_drv_switchpro = {
    "Switch Pro", PADHOST_KIND_SWITCH_PRO,
    sw_match, sw_open, sw_parse, sw_build_output, sw_close,
};

#else  /* HID access is Windows-only here (the SDL2 backend serves other hosts) */
typedef int pad_hid_switch_windows_only;   /* ISO C: a translation unit declares something */
#endif /* _WIN32 */
