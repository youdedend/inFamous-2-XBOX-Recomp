/*
 * Unit tests for libs/input/pad_hid_sony.c with synthesized reports.
 *
 * The pad_host.h helpers are mocked here: feature reports come from a
 * per-test table, writes and SET_FEATUREs are captured, the CRC is a plain
 * table zlib CRC-32. Expected output reports and the Bluetooth input /
 * feature reports with CRCs come from sony_vectors.py (Python zlib, an
 * independent implementation), in sony_vectors.h.
 *
 * Every (pad, bus, report type): DS4 USB full, BT simple, BT full (+bad CRC),
 * USB adapter; DualSense USB full, BT simple, BT full (+bad CRC), Edge; DS3
 * raw, SXS (feature poll + fallback), SDF, GPJ; every output report.
 *
 * Build and run (Windows, from external/ps3recomp):
 *   py -I libs/input/tests/sony_vectors.py libs/input/tests/sony_vectors.h   (only if the vectors change)
 *   clang-cl /std:c17 /O2 /MD -I include -I libs/input -I libs/system
 *            libs/input/tests/test_pad_hid_sony.c libs/input/pad_hid_sony.c /Fe:test_pad_hid_sony.exe
 */
#define _CRT_SECURE_NO_WARNINGS
#include "pad_host.h"
#include "cellPad.h"
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "sony_vectors.h"

/* ---------------------------------------------------------------- mock core */

typedef struct { u8 id; int len; u8 data[600]; int fail; } MockFeature;
static MockFeature g_feat[16];
static int g_nfeat;
static int g_get_calls[256];
static u8  g_last_write[2048]; static int g_last_write_len, g_writes;
static u8  g_last_setf[2048];  static int g_last_setf_len, g_setfs;
static int g_set_feature_fails;
static const char* g_cfg_keys[16]; static const char* g_cfg_vals[16]; static int g_ncfg;
static int g_log_lines;

static void mock_reset(void)
{
    memset(g_feat, 0, sizeof g_feat); g_nfeat = 0;
    memset(g_get_calls, 0, sizeof g_get_calls);
    g_last_write_len = g_writes = 0; g_last_setf_len = g_setfs = 0;
    g_set_feature_fails = 0; g_ncfg = 0;
}
static void mock_feature(const u8* data, int len, int fail_first)
{
    MockFeature* f = &g_feat[g_nfeat++];
    f->id = data[0]; f->len = len; memcpy(f->data, data, (size_t)len); f->fail = fail_first;
}
static void mock_cfg(const char* k, const char* v) { g_cfg_keys[g_ncfg] = k; g_cfg_vals[g_ncfg] = v; g_ncfg++; }

int padhost_dev_read(PadHostDevice* d, unsigned char* buf, int cap, int timeout_ms) { return -1; }
int padhost_dev_write(PadHostDevice* d, const unsigned char* buf, int len)
{
    memcpy(g_last_write, buf, (size_t)len); g_last_write_len = len; g_writes++;
    return len;
}
int padhost_dev_get_feature(PadHostDevice* d, unsigned char* buf, int len)
{
    g_get_calls[buf[0]]++;
    for (int i = 0; i < g_nfeat; i++) {
        MockFeature* f = &g_feat[i];
        if (f->id != buf[0]) continue;
        if (f->fail > 0) { f->fail--; return -1; }
        if (len < f->len) return -1;
        memset(buf, 0, (size_t)len);
        memcpy(buf, f->data, (size_t)f->len);
        return len;
    }
    return -1;
}
int padhost_dev_set_feature(PadHostDevice* d, const unsigned char* buf, int len)
{
    if (g_set_feature_fails) return -1;
    memcpy(g_last_setf, buf, (size_t)len); g_last_setf_len = len; g_setfs++;
    return len;
}
unsigned padhost_crc32(unsigned seed, const unsigned char* p, int n)
{
    static unsigned t[256]; static int init;
    if (!init) {
        for (unsigned i = 0; i < 256; i++) { unsigned c = i;
            for (int k = 0; k < 8; k++) c = (c & 1) ? 0xEDB88320u ^ (c >> 1) : c >> 1;
            t[i] = c; }
        init = 1;
    }
    unsigned c = ~seed;
    while (n-- > 0) c = t[(c ^ *p++) & 0xFF] ^ (c >> 8);
    return ~c;
}
void padhost_port_color(int port, u8* r, u8* g, u8* b)
{
    static const u8 rgb[7][3] = { {0x00,0x00,0x40}, {0x40,0x00,0x00}, {0x00,0x40,0x00}, {0x20,0x00,0x20},
                                  {0x40,0x10,0x00}, {0x00,0x20,0x20}, {0x20,0x20,0x20} };
    *r = rgb[port][0]; *g = rgb[port][1]; *b = rgb[port][2];
}
unsigned padhost_port_led_mask(int port)
{
    static const unsigned m[7] = { 0x1, 0x2, 0x4, 0x8, 0x9, 0xA, 0xC };
    return m[port];
}
void padhost_state_neutral(PadHostPortState* st)
{
    memset(st, 0, sizeof *st);
    st->lx = st->ly = st->rx = st->ry = 128;
    st->sensor_x = PADHOST_SENSOR_NEUTRAL_X; st->sensor_y = PADHOST_SENSOR_NEUTRAL_Y;
    st->sensor_z = PADHOST_SENSOR_NEUTRAL_Z; st->sensor_g = PADHOST_SENSOR_NEUTRAL_G;
    st->battery = 255;
}
int padhost_log_enabled(void) { return getenv("SONY_TEST_VERBOSE") != NULL; }
void padhost_logf(const char* fmt, ...)
{
    g_log_lines++;
    if (!getenv("SONY_TEST_VERBOSE")) return;
    va_list ap; va_start(ap, fmt);
    printf("    [padhost] "); vprintf(fmt, ap);
    va_end(ap);
}
const char* padhost_config_get(const char* key)
{
    for (int i = 0; i < g_ncfg; i++) if (!strcmp(g_cfg_keys[i], key)) return g_cfg_vals[i];
    return NULL;
}

/* ---------------------------------------------------------------- harness */

static int g_fail, g_checks;
#define CHECK(cond) do { g_checks++; if (!(cond)) { g_fail++; \
    printf("  FAIL %s:%d: %s\n", __FILE__, __LINE__, #cond); } } while (0)
#define CHECK_EQ(a, b) do { long _a = (long)(a), _b = (long)(b); g_checks++; if (_a != _b) { g_fail++; \
    printf("  FAIL %s:%d: %s == %ld, expected %ld\n", __FILE__, __LINE__, #a, _a, _b); } } while (0)

static int same_bytes(const u8* a, const u8* b, int n, const char* what)
{
    for (int i = 0; i < n; i++)
        if (a[i] != b[i]) { printf("  %s differs at byte %d: %02X vs expected %02X\n", what, i, a[i], b[i]); return 0; }
    return 1;
}
static int zero_from(const u8* a, int from, int to)
{
    for (int i = from; i < to; i++) if (a[i]) return 0;
    return 1;
}

static PadHostDevice* new_dev(u16 pid, int bus, int in_len, int out_len, int feat_len)
{
    static PadHostDevice d;
    memset(&d, 0, sizeof d);
    d.vid = 0x054C; d.pid = pid; d.bus = bus;
    d.usage_page = 0x01; d.usage = 0x05;
    d.in_len = in_len; d.out_len = out_len; d.feat_len = feat_len;
    d.port = -1;
    d.path = "mock";
    return &d;
}

static void fresh(PadHostPortState* st) { padhost_state_neutral(st); }

/* --------------------------------------------------------------- the tests */

static void test_crc(void)
{
    printf("crc32 check value\n");
    CHECK_EQ(padhost_crc32(0, (const u8*)"123456789", 9), VEC_CRC_CHECK);
}

static void test_match(void)
{
    printf("match()\n");
    PadHostDevice* d;
    d = new_dev(0x05C4, PADHOST_BUS_USB, 64, 32, 64);  CHECK(padhost_drv_ds4.match(d) > 0);
    d = new_dev(0x09CC, PADHOST_BUS_BT, 547, 547, 547); CHECK(padhost_drv_ds4.match(d) > 0);
    d = new_dev(0x0BA0, PADHOST_BUS_USB, 64, 32, 64);  CHECK(padhost_drv_ds4.match(d) > 0);
    d = new_dev(0x0CE6, PADHOST_BUS_USB, 64, 48, 64);  CHECK(padhost_drv_dualsense.match(d) > 0);
    CHECK_EQ(padhost_drv_ds4.match(d), 0); CHECK_EQ(padhost_drv_ds3.match(d), 0);
    d = new_dev(0x0DF2, PADHOST_BUS_BT, 78, 78, 78);   CHECK(padhost_drv_dualsense.match(d) > 0);
    d = new_dev(0x0268, PADHOST_BUS_USB, 49, 49, 49);  CHECK(padhost_drv_ds3.match(d) > 0);
    d = new_dev(0x0268, PADHOST_BUS_USB, 13, 49, 50);  CHECK(padhost_drv_ds3.match(d) > 0);   /* SXS */
    d = new_dev(0x0268, PADHOST_BUS_USB, 37, 0, 0);    CHECK(padhost_drv_ds3.match(d) > 0);   /* SDF */
    d = new_dev(0x0268, PADHOST_BUS_USB, 15, 0, 0);    CHECK_EQ(padhost_drv_ds3.match(d), 0); /* unknown: generic's */
    d = new_dev(0x0CE6, PADHOST_BUS_USB, 64, 48, 64);  d->vid = 0x045E; CHECK_EQ(padhost_drv_dualsense.match(d), 0);
    d = new_dev(0x0CE6, PADHOST_BUS_USB, 64, 48, 64);  d->usage_page = 0x0C; CHECK_EQ(padhost_drv_dualsense.match(d), 0);
}

/* DS4 over USB: 0x02 calibration in the USB order with an accel bias. */
static void test_ds4_usb(void)
{
    printf("DS4 USB: open (calibration 0x02, MAC 0x12), full report, output 0x05\n");
    mock_reset();
    u8 cal[37] = { 0x02 };
    const short calv[17] = { 5, 0, 0,  9000, -9000, 9000, -9000, 9000, -9000,  540, 540,
                             8300, -8100, 8192, -8192, 8192, -8192 };
    for (int i = 0; i < 17; i++) { cal[1 + 2 * i] = (u8)calv[i]; cal[2 + 2 * i] = (u8)((u16)calv[i] >> 8); }
    mock_feature(cal, 37, 1);                          /* first read fails: retried */
    const u8 pair[16] = { 0x12, 0x11, 0x22, 0x33, 0x44, 0x55, 0x66 };
    mock_feature(pair, 16, 0);
    PadHostDevice* d = new_dev(0x09CC, PADHOST_BUS_USB, 64, 32, 64);
    CHECK_EQ(padhost_drv_ds4.open(d), 0);
    CHECK_EQ(g_get_calls[0x02], 2);
    CHECK(!strcmp(d->serial, "665544332211"));
    CHECK_EQ(g_writes, 0);

    u8 rep[64] = { 0x01 };
    u8* c = rep + 1;
    c[0] = 0; c[1] = 255; c[2] = 128; c[3] = 1;
    c[4] = 0x10 | 0x80 | 0x07;            /* square, triangle, hat up-left */
    c[5] = 0x02 | 0x04 | 0x10 | 0x40;     /* R1, L2, Share, L3 */
    c[6] = 0x00;
    c[7] = 0x7F; c[8] = 0x00;
    /* gyro yaw 1010 counts * 1080/18000 = 60.6 deg/s -> 512 - 82.82 = 429.18 */
    c[14] = (u8)(1010 & 0xFF); c[15] = (u8)(1010 >> 8);
    /* accel x 8300 = +1 g with bias 100 -> 399; y 0 -> 512; z -8192 = -1 g -> 625 */
    c[18] = (u8)(8300 & 0xFF); c[19] = (u8)(8300 >> 8);
    c[22] = 0x00; c[23] = 0xE0;
    c[29] = 0x10 | 0x04;                  /* cable, level 4 -> 45 % */
    PadHostPortState st; fresh(&st);
    CHECK_EQ(padhost_drv_ds4.parse(d, rep, 64, &st), 1);
    CHECK_EQ(st.buttons, CELL_PAD_CTRL_SQUARE | CELL_PAD_CTRL_TRIANGLE | CELL_PAD_CTRL_UP | CELL_PAD_CTRL_LEFT |
                         CELL_PAD_CTRL_R1 | CELL_PAD_CTRL_L2 | CELL_PAD_CTRL_SELECT | CELL_PAD_CTRL_L3);
    CHECK_EQ(st.ps, 0);
    CHECK_EQ(st.lx, 0); CHECK_EQ(st.ly, 255); CHECK_EQ(st.rx, 128); CHECK_EQ(st.ry, 1);
    CHECK_EQ(st.press[PADHOST_PRESS_L2], 0x7F); CHECK_EQ(st.press[PADHOST_PRESS_R2], 0);
    CHECK_EQ(st.press[PADHOST_PRESS_SQUARE], 255); CHECK_EQ(st.press[PADHOST_PRESS_CROSS], 0);
    CHECK_EQ(st.press[PADHOST_PRESS_UP], 255); CHECK_EQ(st.press[PADHOST_PRESS_R1], 255);
    CHECK_EQ(st.has_pressure, 0); CHECK_EQ(st.has_motion, 1);
    CHECK_EQ(st.sensor_x, 399); CHECK_EQ(st.sensor_y, 512); CHECK_EQ(st.sensor_z, 625);
    CHECK_EQ(st.sensor_g, 429);
    CHECK_EQ(st.battery, 45);

    u8 out[64]; memset(out, 0xEE, sizeof out);
    int n = padhost_drv_ds4.build_output(d, 1, 0x80, 0, out, (int)sizeof out);
    CHECK_EQ(n, 32);
    CHECK(same_bytes(out, vec_ds4_usb_out_p0, 32, "DS4 USB output"));

    padhost_drv_ds4.close(d);
    CHECK_EQ(g_writes, 1);
    CHECK_EQ(g_last_write[4], 0); CHECK_EQ(g_last_write[5], 0);   /* motors off */
}

static void test_ds4_bt(void)
{
    printf("DS4 Bluetooth: open (0x05 + CRC, 0x02 switch), simple 0x01, full 0x11 (+bad CRC), output 0x11\n");
    mock_reset();
    mock_feature(vec_ds4_bt_cal, 41, 0);
    u8 f02[37] = { 0x02 };
    mock_feature(f02, 37, 0);
    PadHostDevice* d = new_dev(0x05C4, PADHOST_BUS_BT, 547, 547, 547);
    strcpy(d->serial, "A4:AE:12:34:56:78");
    CHECK_EQ(padhost_drv_ds4.open(d), 0);
    CHECK_EQ(g_get_calls[0x05], 1);
    CHECK_EQ(g_get_calls[0x02], 1);                   /* the switch to 0x11 */
    CHECK(!strcmp(d->serial, "a4ae12345678"));

    /* Simple report, padded to 547 like Windows does. */
    u8 rep[547]; memset(rep, 0, sizeof rep);
    rep[0] = 0x01; rep[1] = 0x80; rep[2] = 0x00; rep[3] = 0xFF; rep[4] = 0x80;
    rep[5] = 0x40 | 0x04;                              /* circle, hat down */
    rep[6] = 0x20;                                     /* Options */
    rep[7] = 0x01;                                     /* PS */
    rep[8] = 0x10; rep[9] = 0x20;
    PadHostPortState st; fresh(&st);
    st.sensor_x = 600;                                 /* previous motion survives */
    CHECK_EQ(padhost_drv_ds4.parse(d, rep, 547, &st), 1);
    CHECK_EQ(st.buttons, CELL_PAD_CTRL_CIRCLE | CELL_PAD_CTRL_DOWN | CELL_PAD_CTRL_START);
    CHECK_EQ(st.ps, 1);
    CHECK_EQ(st.ly, 0x00); CHECK_EQ(st.rx, 0xFF);
    CHECK_EQ(st.press[PADHOST_PRESS_L2], 0x10); CHECK_EQ(st.press[PADHOST_PRESS_R2], 0x20);
    CHECK_EQ(st.sensor_x, 600); CHECK_EQ(st.battery, 255);

    /* Simple reports keep coming: the switch request is repeated. */
    for (int i = 0; i < 250; i++) padhost_drv_ds4.parse(d, rep, 547, &st);
    CHECK_EQ(g_get_calls[0x02], 2);

    /* Full report with the reference CRC. */
    memset(rep, 0, sizeof rep);
    memcpy(rep, vec_ds4_bt_in, 78);
    fresh(&st);
    CHECK_EQ(padhost_drv_ds4.parse(d, rep, 547, &st), 1);
    CHECK_EQ(st.buttons, CELL_PAD_CTRL_CROSS | CELL_PAD_CTRL_RIGHT | CELL_PAD_CTRL_L1 | CELL_PAD_CTRL_R2 |
                         CELL_PAD_CTRL_START | CELL_PAD_CTRL_R3 | CELL_PAD_CTRL_SELECT);
    CHECK_EQ(st.ps, 1);
    CHECK_EQ(st.lx, 0x10); CHECK_EQ(st.ly, 0xF0); CHECK_EQ(st.rx, 0x80); CHECK_EQ(st.ry, 0x7F);
    CHECK_EQ(st.press[PADHOST_PRESS_R2], 0xC8);
    CHECK_EQ(st.sensor_x, 512); CHECK_EQ(st.sensor_y, 399); CHECK_EQ(st.sensor_z, 512);
    CHECK_EQ(st.sensor_g, 648);                        /* -1600 / 16 = -100 deg/s -> 512 + 136.67 */
    CHECK_EQ(st.battery, 85);
    for (int i = 0; i < 300; i++) padhost_drv_ds4.parse(d, rep, 547, &st);
    CHECK_EQ(g_get_calls[0x02], 2);                    /* no more switch requests once full */

    /* One flipped bit: dropped, state untouched. */
    rep[10] ^= 0x01;
    PadHostPortState st2 = st;
    CHECK_EQ(padhost_drv_ds4.parse(d, rep, 547, &st2), 0);
    CHECK(!memcmp(&st, &st2, sizeof st));

    /* Output 0x11: 78-byte report padded to the declared 547. */
    u8 out[600]; memset(out, 0xEE, sizeof out);
    int n = padhost_drv_ds4.build_output(d, 0, 0xFF, 1, out, (int)sizeof out);
    CHECK_EQ(n, 547);
    CHECK(same_bytes(out, vec_ds4_bt_out_p1, 78, "DS4 BT output"));
    CHECK(zero_from(out, 78, 547));
    /* A buffer too small for the padding still gets the report itself. */
    n = padhost_drv_ds4.build_output(d, 0, 0xFF, 1, out, 100);
    CHECK_EQ(n, 78);
    CHECK(same_bytes(out, vec_ds4_bt_out_p1, 78, "DS4 BT output (short buffer)"));
}

static void test_ds4_bt_bad_calibration(void)
{
    printf("DS4 Bluetooth: calibration with a bad CRC -> retried, then nominal scales\n");
    mock_reset();
    u8 bad[41]; memcpy(bad, vec_ds4_bt_cal, 41); bad[40] ^= 0x80;
    mock_feature(bad, 41, 0);
    PadHostDevice* d = new_dev(0x05C4, PADHOST_BUS_BT, 547, 547, 547);
    CHECK_EQ(padhost_drv_ds4.open(d), 0);
    CHECK_EQ(g_get_calls[0x05], 3);
    u8 rep[547]; memset(rep, 0, sizeof rep); memcpy(rep, vec_ds4_bt_in, 78);
    PadHostPortState st; fresh(&st);
    CHECK_EQ(padhost_drv_ds4.parse(d, rep, 547, &st), 1);
    /* nominal: 8192 counts = 1 g (4/32767 per count -> 1.00003 g), gyro raw/16 */
    CHECK_EQ(st.sensor_y, 398);
    CHECK_EQ(st.sensor_g, 648);
}

static void test_ds4_dongle(void)
{
    printf("DS4 USB adapter: no controller -> receiver idle (-1); controller -> calibration, input\n");
    mock_reset();
    u8 cal[37] = { 0x02 };
    const short calv[17] = { 0, 0, 0,  8000, 8000, 8000, -8000, -8000, -8000,  500, 500,
                             8192, -8192, 8192, -8192, 8192, -8192 };   /* BT order behind the adapter */
    for (int i = 0; i < 17; i++) { cal[1 + 2 * i] = (u8)calv[i]; cal[2 + 2 * i] = (u8)((u16)calv[i] >> 8); }
    mock_feature(cal, 37, 0);
    PadHostDevice* d = new_dev(0x0BA0, PADHOST_BUS_USB, 64, 32, 64);
    CHECK_EQ(padhost_drv_ds4.open(d), 0);
    CHECK_EQ(g_get_calls[0x02], 0);                   /* not until a pad is there */
    u8 rep[64] = { 0x01 };
    rep[1 + 30] = 0x04;                               /* status1: no controller */
    rep[1 + 4] = 0x28;                                /* cross, hat released: must not show */
    PadHostPortState st; fresh(&st);
    CHECK_EQ(padhost_drv_ds4.parse(d, rep, 64, &st), -1);   /* receiver idle */
    CHECK_EQ(st.buttons, 0);
    rep[1 + 30] = 0x00;
    rep[1 + 14] = (u8)(-1600 & 0xFF); rep[1 + 15] = (u8)((-1600 >> 8) & 0xFF);   /* gyro yaw */
    rep[1 + 20] = 0x00; rep[1 + 21] = 0x20;                                       /* accel y 8192 */
    fresh(&st);
    CHECK_EQ(padhost_drv_ds4.parse(d, rep, 64, &st), 1);
    CHECK_EQ(g_get_calls[0x02], 1);
    CHECK_EQ(st.buttons, CELL_PAD_CTRL_CROSS);
    CHECK_EQ(st.sensor_y, 399); CHECK_EQ(st.sensor_g, 648);
}

static void test_ds5_usb(void)
{
    printf("DualSense USB: open (0x09 MAC, 0x05, 0x20 -> v2), reset report, full 0x01, output 0x02\n");
    mock_reset();
    /* The real pad's USB feature reports (no CRC over USB). */
    static const u8 cal[41] = { 0x05, 0xFE, 0xFF, 0x00, 0x00, 0x00, 0x00, 0xB0, 0x22, 0x54, 0xDD, 0x7F, 0x22,
        0x8A, 0xDD, 0x81, 0x22, 0x7D, 0xDD, 0x1C, 0x02, 0x1C, 0x02, 0x0A, 0x20, 0xFE, 0xDF, 0x64, 0x1F, 0x62,
        0xDF, 0x01, 0x20, 0xE7, 0xDF, 0x0C, 0x00, 0x00, 0x00, 0x00, 0x00 };
    u8 fw[64] = { 0x20 };
    fw[24] = 0x14; fw[25] = 0x04; fw[28] = 0x2A; fw[30] = 0x10; fw[31] = 0x01; fw[44] = 0x30; fw[45] = 0x06;
    mock_feature(cal, 41, 0);
    mock_feature(fw, 64, 0);
    mock_feature(vec_ds5_bt_pair, 20, 0);
    PadHostDevice* d = new_dev(0x0CE6, PADHOST_BUS_USB, 64, 48, 64);
    CHECK_EQ(padhost_drv_dualsense.open(d), 0);
    CHECK(!strcmp(d->serial, "7c66ef38edbd"));
    CHECK_EQ(g_writes, 1);
    CHECK_EQ(g_last_write_len, 48);
    CHECK(same_bytes(g_last_write, vec_ds5_usb_reset, 48, "DualSense USB reset"));

    /* The first input report the real pad sent (hwtest/rawprobe), then edits. */
    u8 rep[64] = {
        0x01, 0x83, 0x80, 0x83, 0x83, 0x00, 0x00, 0x8B, 0x08, 0x00, 0x00, 0x00, 0x5F, 0x2A, 0xB3, 0xBD,
        0x01, 0x00, 0xFF, 0xFF, 0xFC, 0xFF, 0x52, 0xFF, 0x28, 0x1F, 0xDF, 0x04, 0x9C, 0x8A, 0x7C, 0x93,
        0x14, 0x80, 0x00, 0x00, 0x00, 0x80, 0x00, 0x00, 0x00, 0x00, 0x09, 0x09, 0x00, 0x00, 0x00, 0x00,
        0x00, 0xF5, 0xA4, 0x7C, 0x93, 0x29, 0x08, 0x00, 0x0C, 0xD1, 0x05, 0x90, 0x76, 0x10, 0xAE, 0x19 };
    PadHostPortState st; fresh(&st);
    CHECK_EQ(padhost_drv_dualsense.parse(d, rep, 64, &st), 1);
    CHECK_EQ(st.buttons, 0); CHECK_EQ(st.ps, 0);
    CHECK_EQ(st.lx, 0x83); CHECK_EQ(st.ly, 0x80);
    /* accel y 7976: (7976 + 157) * 2 / 16386 = 0.9927 g -> 399.8; x -174: (-174 - 4) * 2 / 16396 = -0.0217 g -> 514.5;
     * z 1247 -> (1247 + 12) * 2 / 16410 = 0.1534 g -> 494.7; gyro yaw -1 -> 512.08 */
    CHECK_EQ(st.sensor_y, 399); CHECK_EQ(st.sensor_x, 514); CHECK_EQ(st.sensor_z, 494);
    CHECK_EQ(st.sensor_g, 512);
    CHECK_EQ(st.battery, 100);                          /* 0x29: full */

    rep[8] = 0x20 | 0x00;                                /* cross + hat up */
    rep[9] = 0x01 | 0x02 | 0x08 | 0x20 | 0x80;           /* L1 R1 R2 Options R3 */
    rep[10] = 0x01 | 0x02 | 0x04;                        /* PS, touchpad, mute (unmapped) */
    rep[5] = 0x00; rep[6] = 0xFF;
    rep[53] = 0x07;                                      /* discharging, level 7 */
    fresh(&st);
    CHECK_EQ(padhost_drv_dualsense.parse(d, rep, 64, &st), 1);
    CHECK_EQ(st.buttons, CELL_PAD_CTRL_CROSS | CELL_PAD_CTRL_UP | CELL_PAD_CTRL_L1 | CELL_PAD_CTRL_R1 |
                         CELL_PAD_CTRL_R2 | CELL_PAD_CTRL_START | CELL_PAD_CTRL_R3 | CELL_PAD_CTRL_SELECT);
    CHECK_EQ(st.ps, 1);
    CHECK_EQ(st.press[PADHOST_PRESS_R2], 0xFF); CHECK_EQ(st.press[PADHOST_PRESS_CROSS], 255);
    CHECK_EQ(st.battery, 75);

    u8 out[64]; memset(out, 0xEE, sizeof out);
    int n = padhost_drv_dualsense.build_output(d, 1, 0x20, 2, out, (int)sizeof out);
    CHECK_EQ(n, 48);
    CHECK(same_bytes(out, vec_ds5_usb_out_p2_v2, 48, "DualSense USB output"));

    padhost_drv_dualsense.close(d);
    CHECK_EQ(g_last_write[0], 0x02);
    CHECK_EQ(g_last_write[1 + 1], 0x08);                 /* RELEASE_LEDS */
    CHECK_EQ(g_last_write[1 + 2], 0); CHECK_EQ(g_last_write[1 + 3], 0);
}

static void test_ds5_bt(void)
{
    printf("DualSense Bluetooth: open (CRC'd features, old fw -> v1), reset 0x31, simple 0x01, full 0x31, output\n");
    mock_reset();
    mock_feature(vec_ds5_bt_cal, 41, 1);                 /* one failed read, retried */
    mock_feature(vec_ds5_bt_fw_0200, 64, 0);
    mock_feature(vec_ds5_bt_pair, 20, 0);
    PadHostDevice* d = new_dev(0x0CE6, PADHOST_BUS_BT, 78, 78, 78);
    CHECK_EQ(padhost_drv_dualsense.open(d), 0);
    CHECK_EQ(g_get_calls[0x05], 2);
    CHECK_EQ(g_writes, 1);
    CHECK_EQ(g_last_write_len, 78);
    CHECK(same_bytes(g_last_write, vec_ds5_bt_reset_seq0, 78, "DualSense BT reset"));

    u8 rep[78]; memset(rep, 0, sizeof rep);
    rep[0] = 0x01; rep[1] = 0x81; rep[2] = 0x7F; rep[3] = 0x81; rep[4] = 0x7F;
    rep[5] = 0x10 | 0x08; rep[6] = 0x00; rep[7] = 0x02; rep[8] = 0x00; rep[9] = 0x00;   /* square, touchpad */
    PadHostPortState st; fresh(&st);
    CHECK_EQ(padhost_drv_dualsense.parse(d, rep, 78, &st), 1);
    CHECK_EQ(st.buttons, CELL_PAD_CTRL_SQUARE | CELL_PAD_CTRL_SELECT);
    CHECK_EQ(st.has_motion, 0);

    memcpy(rep, vec_ds5_bt_in, 78);
    fresh(&st);
    CHECK_EQ(padhost_drv_dualsense.parse(d, rep, 78, &st), 1);
    CHECK_EQ(st.buttons, CELL_PAD_CTRL_TRIANGLE | CELL_PAD_CTRL_DOWN | CELL_PAD_CTRL_LEFT |
                         CELL_PAD_CTRL_SELECT | CELL_PAD_CTRL_L3);
    CHECK_EQ(st.lx, 0x00); CHECK_EQ(st.ly, 0xFF); CHECK_EQ(st.rx, 0x40); CHECK_EQ(st.ry, 0xC0);
    CHECK_EQ(st.press[PADHOST_PRESS_L2], 0x33);
    /* accel x -8192: (-8192 - 4) * 2 / 16396 = -0.99976 g -> 624.97; gyro yaw 2000 * 1080/17653 = 122.36 deg/s -> 344.77 */
    CHECK_EQ(st.sensor_x, 624); CHECK_EQ(st.sensor_g, 344);
    CHECK_EQ(st.battery, 35);

    rep[20] ^= 0x40;
    PadHostPortState st2 = st;
    CHECK_EQ(padhost_drv_dualsense.parse(d, rep, 78, &st2), 0);
    CHECK(!memcmp(&st, &st2, sizeof st));

    u8 out[100];
    int n = padhost_drv_dualsense.build_output(d, 0, 0x99, 3, out, (int)sizeof out);
    CHECK_EQ(n, 78);
    CHECK(same_bytes(out, vec_ds5_bt_out_p3_v1_seq1, 78, "DualSense BT output"));
    /* sequence advances, CRC still valid */
    n = padhost_drv_dualsense.build_output(d, 0, 0x99, 3, out, (int)sizeof out);
    CHECK_EQ(out[1], 0x20);
    {
        u8 seed = 0xA2;
        unsigned crc = padhost_crc32(padhost_crc32(0, &seed, 1), out, 74);
        CHECK_EQ(crc, out[74] | (out[75] << 8) | (out[76] << 16) | ((unsigned)out[77] << 24));
    }
}

static void test_ds5_edge_config(void)
{
    printf("DualSense Edge + config: paddles, touchpad -> start, mute -> ps, lightbar off, player LEDs off\n");
    mock_reset();
    mock_cfg("dualsense_edge_left_paddle", "l3");
    mock_cfg("dualsense_edge_right_paddle", "cross+r1");
    mock_cfg("dualsense_touchpad", "start");
    mock_cfg("dualsense_mute", "ps");
    mock_cfg("dualsense_lightbar", "off");
    mock_cfg("dualsense_player_leds", "off");
    PadHostDevice* d = new_dev(0x0DF2, PADHOST_BUS_USB, 64, 48, 64);
    CHECK_EQ(padhost_drv_dualsense.open(d), 0);       /* no feature replies at all: still opens */
    CHECK(!strcmp(d->name, "DualSense Edge"));
    u8 rep[64] = { 0x01, 0x80, 0x80, 0x80, 0x80 };
    rep[8] = 0x08;
    rep[10] = 0x40 | 0x80 | 0x02 | 0x04;
    PadHostPortState st; fresh(&st);
    CHECK_EQ(padhost_drv_dualsense.parse(d, rep, 64, &st), 1);
    CHECK_EQ(st.buttons, CELL_PAD_CTRL_L3 | CELL_PAD_CTRL_CROSS | CELL_PAD_CTRL_R1 | CELL_PAD_CTRL_START);
    CHECK_EQ(st.ps, 1);
    CHECK_EQ(st.press[PADHOST_PRESS_CROSS], 255);
    u8 out[64];
    int n = padhost_drv_dualsense.build_output(d, 0, 0, 1, out, (int)sizeof out);
    CHECK_EQ(n, 48);
    CHECK_EQ(out[1 + 0], 0x02);                        /* Edge: v2 only */
    CHECK_EQ(out[1 + 38], 0x04);
    CHECK_EQ(out[1 + 43], 0); CHECK_EQ(out[1 + 44], 0); CHECK_EQ(out[1 + 45], 0); CHECK_EQ(out[1 + 46], 0);
    /* Every port gets its own player pattern and colour. */
    mock_reset();
    d = new_dev(0x0CE6, PADHOST_BUS_USB, 64, 48, 64);
    padhost_drv_dualsense.open(d);
    static const u8 pl[7] = { 0x04, 0x0A, 0x15, 0x1B, 0x1F, 0x17, 0x1D };
    for (int port = 0; port < 7; port++) {
        u8 r, g, b; padhost_port_color(port, &r, &g, &b);
        padhost_drv_dualsense.build_output(d, 0, 0, port, out, (int)sizeof out);
        CHECK_EQ(out[1 + 43], pl[port]);
        CHECK_EQ(out[1 + 44], r); CHECK_EQ(out[1 + 45], g); CHECK_EQ(out[1 + 46], b);
        CHECK_EQ(out[1 + 0], 0x03); CHECK_EQ(out[1 + 38], 0x04);   /* no fw info: v1 + v2 */
    }
}

/* A raw DS3 report 0x01. */
static void ds3_raw(u8* r, int big_endian_sensors)
{
    memset(r, 0, 49);
    r[0] = 0x01;
    r[2] = 0x01 | 0x08 | 0x10;          /* SELECT START UP */
    r[3] = 0x04 | 0x40;                 /* L1 CROSS */
    r[4] = 0x01;                        /* PS */
    r[6] = 0x20; r[7] = 0x00; r[8] = 0xFF; r[9] = 0x81;
    r[14] = 0xC0;                       /* up pressure */
    r[20] = 0x55;                       /* L1 */
    r[24] = 0xFF;                       /* cross */
    r[25] = 0x07;                       /* square (light touch, no bit) */
    r[30] = 0x03;                       /* battery level 3 -> 50 % */
    const unsigned s[4] = { 0x01F0, 0x0200, 0x018F, 0x01FA };   /* x, "z", "y", gyro */
    for (int i = 0; i < 4; i++) {
        if (big_endian_sensors) { r[41 + 2 * i] = (u8)(s[i] >> 8); r[42 + 2 * i] = (u8)s[i]; }
        else                    { r[41 + 2 * i] = (u8)s[i]; r[42 + 2 * i] = (u8)(s[i] >> 8); }
    }
}

static void check_ds3_state(const PadHostPortState* st, int sixaxis_sys)
{
    CHECK_EQ(st->buttons, CELL_PAD_CTRL_SELECT | CELL_PAD_CTRL_START | CELL_PAD_CTRL_UP |
                          CELL_PAD_CTRL_L1 | CELL_PAD_CTRL_CROSS);
    CHECK_EQ(st->ps, 1);
    CHECK_EQ(st->lx, 0x20); CHECK_EQ(st->ly, 0x00); CHECK_EQ(st->rx, 0xFF); CHECK_EQ(st->ry, 0x81);
    CHECK_EQ(st->press[PADHOST_PRESS_UP], 0xC0); CHECK_EQ(st->press[PADHOST_PRESS_L1], 0x55);
    CHECK_EQ(st->press[PADHOST_PRESS_CROSS], 0xFF); CHECK_EQ(st->press[PADHOST_PRESS_SQUARE], 0x07);
    CHECK_EQ(st->press[PADHOST_PRESS_DOWN], 0);
    CHECK_EQ(st->has_pressure, 1); CHECK_EQ(st->has_motion, 1);
    CHECK_EQ(st->battery, 50);
    /* raw: x mirrored (1024 - 0x1F0 = 528), y = word 45, z = word 43, gyro as is;
     * sixaxis.sys form: all four as delivered */
    CHECK_EQ(st->sensor_x, sixaxis_sys ? 0x1F0 : 528);
    CHECK_EQ(st->sensor_y, 0x18F); CHECK_EQ(st->sensor_z, 0x200); CHECK_EQ(st->sensor_g, 0x1FA);
}

static void test_ds3_native(void)
{
    printf("DS3 raw HID: open (0xF2 + 0xF4 42 0C 00 00), report 0x01, 0xFF report dropped, output 0x01\n");
    mock_reset();
    u8 f2[18] = { 0xF2, 0xFF, 0xFF, 0x00, 0x00, 0x1E, 0x3D, 0x4C, 0x5B, 0x6A };
    mock_feature(f2, 18, 0);
    PadHostDevice* d = new_dev(0x0268, PADHOST_BUS_USB, 49, 49, 49);
    d->usage = 0x04;
    CHECK_EQ(padhost_drv_ds3.match(d), 100);
    CHECK_EQ(padhost_drv_ds3.open(d), 0);
    CHECK_EQ(g_get_calls[0xF2], 1);
    CHECK_EQ(g_setfs, 1);
    CHECK_EQ(g_last_setf_len, 5);
    { static const u8 en[5] = { 0xF4, 0x42, 0x0C, 0x00, 0x00 }; CHECK(same_bytes(g_last_setf, en, 5, "0xF4 enable")); }
    CHECK(!strcmp(d->serial, "001e3d4c5b6a"));
    CHECK_EQ(d->out_set_report, 1);                    /* report 0x01 must go out as SET_REPORT */
    u8 r[49]; ds3_raw(r, 1);
    PadHostPortState st; fresh(&st);
    CHECK_EQ(padhost_drv_ds3.parse(d, r, 49, &st), 1);
    check_ds3_state(&st, 0);
    r[30] = 0xEE; fresh(&st); padhost_drv_ds3.parse(d, r, 49, &st); CHECK_EQ(st.battery, 100);
    r[1] = 0xFF;
    CHECK_EQ(padhost_drv_ds3.parse(d, r, 49, &st), 0);

    u8 out[64]; memset(out, 0xEE, sizeof out);
    int n = padhost_drv_ds3.build_output(d, 1, 0x40, 4, out, (int)sizeof out);
    CHECK_EQ(n, 49);
    CHECK(same_bytes(out, vec_ds3_out_p4, 36, "DS3 output"));
    CHECK(zero_from(out, 36, 49));

    /* SET_FEATURE rejected at 5 bytes: retried padded to the feature length. */
    mock_reset();
    g_set_feature_fails = 1;
    d = new_dev(0x0268, PADHOST_BUS_USB, 49, 49, 49);
    CHECK_EQ(padhost_drv_ds3.open(d), 0);
}

static void test_ds3_sxs(void)
{
    printf("DS3 SIXAXIS.SYS / SXS: feature 0 poll (LE sensors), fallback 12-byte report, output with 02 00 00\n");
    mock_reset();
    u8 f0[50]; u8 r[49]; ds3_raw(r, 0);
    f0[0] = 0x00; f0[1] = 0x00; f0[2] = 0x3F;
    memcpy(f0 + 3, r + 2, 47);
    mock_feature(f0, 50, 0);
    PadHostDevice* d = new_dev(0x0268, PADHOST_BUS_USB, 13, 49, 50);
    CHECK_EQ(padhost_drv_ds3.open(d), 0);
    CHECK_EQ(g_setfs, 0);                              /* the driver stack enables the pad */
    CHECK_EQ(d->out_set_report, 0);                    /* sixaxis.sys / DsHidMini take WriteFile */
    u8 rep[13] = { 0x00 };
    PadHostPortState st; fresh(&st);
    CHECK_EQ(padhost_drv_ds3.parse(d, rep, 13, &st), 1);
    CHECK_EQ(g_get_calls[0x00], 1);
    check_ds3_state(&st, 1);
    /* no input report at all (manager poll on timeout) */
    fresh(&st);
    CHECK_EQ(padhost_drv_ds3.parse(d, NULL, 0, &st), 1);
    check_ds3_state(&st, 1);

    u8 out[64]; memset(out, 0xEE, sizeof out);
    int n = padhost_drv_ds3.build_output(d, 0, 0xFF, 6, out, (int)sizeof out);
    CHECK_EQ(n, 49);
    CHECK(same_bytes(out, vec_ds3_sxs_out_p6, 39, "DS3 SXS output"));
    CHECK(zero_from(out, 39, 49));

    /* Feature 0 unavailable: the 12-byte joystick report still drives the pad. */
    mock_reset();
    d = new_dev(0x0268, PADHOST_BUS_USB, 13, 49, 50);
    padhost_drv_ds3.open(d);
    u8 j[13] = { 0x00,
                 0x04 | 0x40,          /* cross, L1 */
                 0x01 | 0x10,          /* start, PS */
                 0x00, 0x06,           /* hat left */
                 0x10, 0x20, 0x30, 0x40,
                 0xFF - 0x00, 0xFF - 0xE0, 0xFF - 0x11, 0xFF - 0x22 };
    fresh(&st);
    CHECK_EQ(padhost_drv_ds3.parse(d, j, 13, &st), 1);
    CHECK_EQ(st.buttons, CELL_PAD_CTRL_CROSS | CELL_PAD_CTRL_L1 | CELL_PAD_CTRL_START | CELL_PAD_CTRL_LEFT);
    CHECK_EQ(st.ps, 1);
    CHECK_EQ(st.lx, 0x10); CHECK_EQ(st.ry, 0x40);
    CHECK_EQ(st.press[PADHOST_PRESS_CROSS], 0xE0); CHECK_EQ(st.press[PADHOST_PRESS_L2], 0x11);
    CHECK_EQ(st.press[PADHOST_PRESS_R2], 0x22); CHECK_EQ(st.press[PADHOST_PRESS_L1], 255);
}

static void test_ds3_dshm(void)
{
    printf("DS3 DsHidMini SDF / GPJ: buttons, pressure, digital-only mode, GPJ pressure collection refused\n");
    mock_reset();
    PadHostDevice* d = new_dev(0x0268, PADHOST_BUS_USB, 37, 0, 0);
    CHECK_EQ(padhost_drv_ds3.open(d), 0);
    u8 r[37]; memset(r, 0, sizeof r);
    r[0] = 0x01; r[1] = 0x11; r[2] = 0x22; r[3] = 0x33; r[4] = 0x44;
    r[5] = 0x02 | 0x40;                 /* hat right, cross */
    r[6] = 0x08 | 0x40;                 /* start, L1 */
    r[7] = 0x01;                        /* PS */
    r[8] = 0x00; r[9] = 0x90;           /* L2 0, R2 0x90 (no R2 bit: pressure-only mode) */
    r[11] = 0xA0;                       /* right pressure */
    r[14] = 0x66;                       /* L1 */
    r[17] = 0x50;                       /* circle pressure only */
    r[18] = 0xF0;                       /* cross */
    PadHostPortState st; fresh(&st);
    CHECK_EQ(padhost_drv_ds3.parse(d, r, 37, &st), 1);
    CHECK_EQ(st.buttons, CELL_PAD_CTRL_RIGHT | CELL_PAD_CTRL_CROSS | CELL_PAD_CTRL_START | CELL_PAD_CTRL_L1 |
                         CELL_PAD_CTRL_CIRCLE | CELL_PAD_CTRL_R2);
    CHECK_EQ(st.ps, 1);
    CHECK_EQ(st.lx, 0x11); CHECK_EQ(st.ry, 0x44);
    CHECK_EQ(st.press[PADHOST_PRESS_RIGHT], 0xA0); CHECK_EQ(st.press[PADHOST_PRESS_L1], 0x66);
    CHECK_EQ(st.press[PADHOST_PRESS_CIRCLE], 0x50); CHECK_EQ(st.press[PADHOST_PRESS_CROSS], 0xF0);
    CHECK_EQ(st.press[PADHOST_PRESS_R2], 0x90); CHECK_EQ(st.press[PADHOST_PRESS_SQUARE], 0);
    CHECK_EQ(st.has_pressure, 1); CHECK_EQ(st.has_motion, 0);
    /* digital-only mode: bits, no pressure bytes -> 255 */
    memset(r + 8, 0, 12);
    r[5] = 0x08 | 0x80;                 /* hat none, square */
    fresh(&st);
    padhost_drv_ds3.parse(d, r, 37, &st);
    CHECK_EQ(st.press[PADHOST_PRESS_SQUARE], 255); CHECK_EQ(st.press[PADHOST_PRESS_L1], 255);
    CHECK_EQ(st.press[PADHOST_PRESS_CROSS], 0);
    u8 out[64];
    CHECK_EQ(padhost_drv_ds3.build_output(d, 1, 255, 0, out, (int)sizeof out), 0);   /* DsHidMini owns output */

    d = new_dev(0x0268, PADHOST_BUS_USB, 12, 0, 0);
    CHECK_EQ(padhost_drv_ds3.open(d), 0);
    u8 g[12] = { 0x01, 0x80, 0x80, 0x80, 0x80, 0x08 | 0x20, 0x10 | 0x80, 0x00, 0xFE, 0x00, 0x00, 0x77 };
    fresh(&st);
    CHECK_EQ(padhost_drv_ds3.parse(d, g, 12, &st), 1);
    CHECK_EQ(st.buttons, CELL_PAD_CTRL_CIRCLE | CELL_PAD_CTRL_L2 | CELL_PAD_CTRL_R1);
    CHECK_EQ(st.press[PADHOST_PRESS_L2], 0xFE); CHECK_EQ(st.press[PADHOST_PRESS_R1], 0x77);
    CHECK_EQ(st.press[PADHOST_PRESS_CIRCLE], 255);

    d = new_dev(0x0268, PADHOST_BUS_USB, 9, 0, 0);
    CHECK(padhost_drv_ds3.match(d) > 0);
    CHECK(padhost_drv_ds3.open(d) != 0);
}

static void test_ds3_sensor_format_latch(void)
{
    printf("DS3 sensor word format: BE raw vs LE processed, latched once unambiguous\n");
    mock_reset();
    PadHostDevice* d = new_dev(0x0268, PADHOST_BUS_USB, 49, 49, 49);
    padhost_drv_ds3.open(d);
    u8 r[49]; ds3_raw(r, 0);              /* LE words on the raw collection (a filter driver that swaps) */
    PadHostPortState st; fresh(&st);
    padhost_drv_ds3.parse(d, r, 49, &st);
    CHECK_EQ(st.sensor_y, 0x18F); CHECK_EQ(st.sensor_x, 0x1F0);
    /* a later ambiguous report (all words < 4 in the low byte) keeps the latched format */
    for (int i = 0; i < 4; i++) { r[41 + 2 * i] = 0x02; r[42 + 2 * i] = 0x02; }
    fresh(&st);
    padhost_drv_ds3.parse(d, r, 49, &st);
    CHECK_EQ(st.sensor_y, 0x202);
    /* all-zero sensor words: motion not running, neutral kept */
    memset(r + 41, 0, 8);
    fresh(&st);
    padhost_drv_ds3.parse(d, r, 49, &st);
    CHECK_EQ(st.has_motion, 0); CHECK_EQ(st.sensor_y, PADHOST_SENSOR_NEUTRAL_Y);
}

static void test_short_reports(void)
{
    printf("short / foreign reports are ignored\n");
    mock_reset();
    PadHostDevice* d = new_dev(0x0CE6, PADHOST_BUS_USB, 64, 48, 64);
    padhost_drv_dualsense.open(d);
    u8 rep[64] = { 0x05 };
    PadHostPortState st; fresh(&st);
    CHECK_EQ(padhost_drv_dualsense.parse(d, rep, 64, &st), 0);
    CHECK_EQ(padhost_drv_dualsense.parse(d, rep, 5, &st), 0);
    CHECK_EQ(padhost_drv_dualsense.parse(d, NULL, 0, &st), 0);
    d = new_dev(0x05C4, PADHOST_BUS_USB, 64, 32, 64);
    padhost_drv_ds4.open(d);
    CHECK_EQ(padhost_drv_ds4.parse(d, rep, 64, &st), 0);
    rep[0] = 0x11;                          /* BT report id on a USB pad, but too short for 0x11 */
    CHECK_EQ(padhost_drv_ds4.parse(d, rep, 40, &st), 0);
    /* output with a tiny buffer: nothing */
    u8 out[8];
    CHECK_EQ(padhost_drv_ds4.build_output(d, 0, 0, 0, out, (int)sizeof out), 0);
}

int main(void)
{
    test_crc();
    test_match();
    test_ds4_usb();
    test_ds4_bt();
    test_ds4_bt_bad_calibration();
    test_ds4_dongle();
    test_ds5_usb();
    test_ds5_bt();
    test_ds5_edge_config();
    test_ds3_native();
    test_ds3_sxs();
    test_ds3_dshm();
    test_ds3_sensor_format_latch();
    test_short_reports();
    printf("\n%d checks, %d failed (%d driver log lines)\n", g_checks, g_fail, g_log_lines);
    return g_fail ? 1 : 0;
}
