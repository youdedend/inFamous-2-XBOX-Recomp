/*
 * End-to-end test of the Sony drivers through the real pad host manager
 * (pad_host_win.c) on virtual devices: open() on the device thread with
 * feature replies, port assignment, parse -> padhost_get snapshot, actuator ->
 * build_output -> captured write, receiver idle/active, unplug -> close(),
 * and a Bluetooth pad that goes silent without disconnecting.
 *
 * Physical controllers are off (PAD_NO_HOST=1 and controllers=0 before
 * padhost_init), so the DualSense plugged into this machine is never opened
 * and nothing is written to real hardware.
 *
 *   clang-cl /std:c17 /O2 /MD -I include -I libs/input -I libs/system libs/input/tests/test_sony_virtual.c
 *            libs/input/pad_host_win.c libs/input/pad_hid_sony.c /Fe:test_sony_virtual.exe
 */
#ifndef _CRT_SECURE_NO_WARNINGS
#define _CRT_SECURE_NO_WARNINGS
#endif
#include "pad_host.h"
#include "cellPad.h"
#include <windows.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "sony_vectors.h"

static int g_fail, g_checks;
#define CHECK(cond) do { g_checks++; if (!(cond)) { g_fail++; \
    printf("  FAIL %s:%d: %s\n", __FILE__, __LINE__, #cond); } } while (0)
#define CHECK_EQ(a, b) do { long _a = (long)(a), _b = (long)(b); g_checks++; if (_a != _b) { g_fail++; \
    printf("  FAIL %s:%d: %s == %ld, expected %ld\n", __FILE__, __LINE__, #a, _a, _b); } } while (0)

static unsigned crc_le(const u8* p) { return p[0] | (p[1] << 8) | (p[2] << 16) | ((unsigned)p[3] << 24); }
static int bt_crc_ok(u8 seed, const u8* rep, int n)
{
    return padhost_crc32(padhost_crc32(0, &seed, 1), rep, n - 4) == crc_le(rep + n - 4);
}

/* Wait until the device has written more than `after` output reports. */
static int wait_output(int id, int after, u8* buf, int cap, int* count)
{
    ULONGLONG end = GetTickCount64() + 2000;
    int n = 0;
    do {
        n = padhost_virtual_last_output(id, buf, cap, count);
        if (*count > after) return n;
        Sleep(2);
    } while (GetTickCount64() < end);
    return n;
}

static void test_dualsense_bt(void)
{
    printf("DualSense over Bluetooth, end to end\n");
    int id = padhost_virtual_prepare(&padhost_drv_dualsense, PADHOST_BUS_BT, 0x054C, 0x0CE6, "7c66ef38edbd", 78, 78);
    CHECK(id > 0);
    padhost_virtual_set_feature(id, vec_ds5_bt_cal, 41);
    padhost_virtual_set_feature(id, vec_ds5_bt_fw_0200, 64);
    padhost_virtual_set_feature(id, vec_ds5_bt_pair, 20);
    CHECK_EQ(padhost_virtual_start(id), 0);
    int port = padhost_virtual_port(id);
    CHECK(port >= 0);

    /* open() wrote the lightbar reset (seq 0); the manager then sends the port's LEDs. */
    u8 out[600]; int count = 0;
    int n = wait_output(id, 1, out, (int)sizeof out, &count);
    CHECK(count >= 2);
    CHECK_EQ(n, 78);
    CHECK_EQ(out[0], 0x31); CHECK_EQ(out[2], 0x10);
    CHECK(bt_crc_ok(0xA2, out, 78));
    {
        u8 r, g, b; padhost_port_color(port, &r, &g, &b);
        CHECK_EQ(out[3 + 44], r); CHECK_EQ(out[3 + 45], g); CHECK_EQ(out[3 + 46], b);
        CHECK_EQ(out[3 + 1], 0x14);
        CHECK_EQ(out[3 + 0], 0x03);                    /* fw 2.00: v1 compatible vibration */
    }

    /* Simple report first (padded like Windows), then the full one. */
    u8 rep[78]; memset(rep, 0, sizeof rep);
    rep[0] = 0x01; rep[1] = 0x80; rep[2] = 0x80; rep[3] = 0x80; rep[4] = 0x80;
    rep[5] = 0x08 | 0x20; rep[6] = 0x20; rep[7] = 0x00;  /* cross, options */
    CHECK_EQ(padhost_virtual_feed(id, rep, 78), 0);
    PadHostPortState st;
    CHECK_EQ(padhost_get(port, &st), 1);
    CHECK_EQ(st.kind, PADHOST_KIND_DUALSENSE); CHECK_EQ(st.bus, PADHOST_BUS_BT);
    CHECK_EQ(st.buttons, CELL_PAD_CTRL_CROSS | CELL_PAD_CTRL_START);
    CHECK_EQ(st.has_motion, 0);

    CHECK_EQ(padhost_virtual_feed(id, vec_ds5_bt_in, 78), 0);
    CHECK_EQ(padhost_get(port, &st), 1);
    CHECK_EQ(st.buttons, CELL_PAD_CTRL_TRIANGLE | CELL_PAD_CTRL_DOWN | CELL_PAD_CTRL_LEFT |
                         CELL_PAD_CTRL_SELECT | CELL_PAD_CTRL_L3);
    CHECK_EQ(st.has_motion, 1);
    CHECK_EQ(st.sensor_x, 624); CHECK_EQ(st.sensor_g, 344);
    CHECK_EQ(st.battery, 35);
    CHECK_EQ(st.press[PADHOST_PRESS_L2], 0x33);

    /* Rumble from the guest: small on/off, large 0..255. */
    padhost_set_actuator(port, 1, 0x80);
    n = wait_output(id, count, out, (int)sizeof out, &count);
    CHECK_EQ(n, 78);
    CHECK(bt_crc_ok(0xA2, out, 78));
    CHECK_EQ(out[3 + 2], 255); CHECK_EQ(out[3 + 3], 0x80);
    padhost_set_actuator(port, 0, 0);
    n = wait_output(id, count, out, (int)sizeof out, &count);
    CHECK_EQ(out[3 + 2], 0); CHECK_EQ(out[3 + 3], 0);

    padhost_virtual_detach(id);                        /* close(): RELEASE_LEDS, motors off */
    padhost_virtual_last_output(id, out, (int)sizeof out, &count);
    CHECK_EQ(padhost_get(port, &st), 0);
}

/* A Bluetooth pad that stops reporting without a disconnect (battery dead,
 * out of range): after a second its input is released (still connected) and
 * its output re-sent, which makes the stack notice a dead link; the next
 * report brings the input back. */
static void test_bt_silence(void)
{
    printf("DualSense over Bluetooth going silent\n");
    int id = padhost_virtual_prepare(&padhost_drv_dualsense, PADHOST_BUS_BT, 0x054C, 0x0CE6, "7c66ef38edbe", 78, 78);
    CHECK(id > 0);
    padhost_virtual_set_feature(id, vec_ds5_bt_cal, 41);
    padhost_virtual_set_feature(id, vec_ds5_bt_fw_0200, 64);
    padhost_virtual_set_feature(id, vec_ds5_bt_pair, 20);
    CHECK_EQ(padhost_virtual_start(id), 0);
    int port = padhost_virtual_port(id);
    CHECK(port >= 0);
    u8 rep[78];
    memcpy(rep, vec_ds5_bt_in, 78);                  /* a full 0x31 report, buttons held */
    CHECK_EQ(padhost_virtual_feed(id, rep, 78), 0);
    PadHostPortState st;
    padhost_get(port, &st);
    CHECK(st.buttons != 0);
    u8 out[600]; int outs0 = 0, outs = 0;
    padhost_virtual_last_output(id, out, (int)sizeof out, &outs0);
    Sleep(600);
    padhost_get(port, &st);
    CHECK(st.buttons != 0);                          /* 0.6 s: still the last state */
    Sleep(1000);
    padhost_get(port, &st);
    padhost_virtual_last_output(id, out, (int)sizeof out, &outs);
    CHECK_EQ(st.connected, 1);
    CHECK_EQ(st.buttons, 0); CHECK_EQ(st.lx, 128); CHECK_EQ(st.ry, 128);
    CHECK_EQ(st.press[PADHOST_PRESS_L2], 0); CHECK_EQ(st.has_motion, 0);
    CHECK(outs > outs0);                              /* the output was written again */
    CHECK(bt_crc_ok(0xA2, out, 78));
    CHECK_EQ(padhost_virtual_feed(id, rep, 78), 0); /* reports again */
    padhost_get(port, &st);
    CHECK(st.buttons != 0 && st.has_motion == 1);
    padhost_virtual_detach(id);
}

static void test_ds4_receiver(void)
{
    printf("DS4 USB wireless adapter: idle -> port released, controller -> calibration + port\n");
    u8 cal[37] = { 0x02 };
    const short calv[17] = { 0, 0, 0,  8000, 8000, 8000, -8000, -8000, -8000,  500, 500,
                             8192, -8192, 8192, -8192, 8192, -8192 };
    for (int i = 0; i < 17; i++) { cal[1 + 2 * i] = (u8)calv[i]; cal[2 + 2 * i] = (u8)((u16)calv[i] >> 8); }
    int id = padhost_virtual_prepare(&padhost_drv_ds4, PADHOST_BUS_USB, 0x054C, 0x0BA0, "adapter", 64, 32);
    padhost_virtual_set_feature(id, cal, 37);
    CHECK_EQ(padhost_virtual_start(id), 0);
    u8 rep[64] = { 0x01, 0x80, 0x80, 0x80, 0x80, 0x08 };
    rep[1 + 30] = 0x04;                                /* no controller */
    padhost_virtual_feed(id, rep, 64);
    CHECK_EQ(padhost_virtual_port(id), -1);
    rep[1 + 30] = 0x00;
    rep[1 + 4] = 0x28;                                 /* cross */
    rep[1 + 20] = 0x00; rep[1 + 21] = 0x20;            /* accel y +1 g */
    padhost_virtual_feed(id, rep, 64);
    int port = padhost_virtual_port(id);
    CHECK(port >= 0);
    PadHostPortState st;
    CHECK_EQ(padhost_get(port, &st), 1);
    CHECK_EQ(st.kind, PADHOST_KIND_DS4);
    CHECK_EQ(st.buttons, CELL_PAD_CTRL_CROSS);
    CHECK_EQ(st.sensor_y, 399);
    rep[1 + 30] = 0x04;
    padhost_virtual_feed(id, rep, 64);
    CHECK_EQ(padhost_virtual_port(id), -1);
    /* A controller behind the receiver again, on the same port: its lightbar
     * is set again (the manager resends LEDs on every binding, not only when
     * the port number differs). */
    {
        u8 out[1024];
        int before = 0, after = 0;
        padhost_virtual_last_output(id, out, (int)sizeof out, &before);
        rep[1 + 30] = 0x00;
        padhost_virtual_feed(id, rep, 64);
        CHECK_EQ(padhost_virtual_port(id), port);
        int n = wait_output(id, before, out, (int)sizeof out, &after);
        CHECK(after > before);
        CHECK(n > 0 && out[0] == 0x05);
    }
    padhost_virtual_detach(id);
}

static void test_ds4_bt(void)
{
    printf("DS4 over Bluetooth (547-byte reports), end to end\n");
    u8 f02[37] = { 0x02 };
    int id = padhost_virtual_prepare(&padhost_drv_ds4, PADHOST_BUS_BT, 0x054C, 0x05C4, "a4:ae:12:34:56:78", 547, 547);
    padhost_virtual_set_feature(id, vec_ds4_bt_cal, 41);
    padhost_virtual_set_feature(id, f02, 37);
    CHECK_EQ(padhost_virtual_start(id), 0);
    int port = padhost_virtual_port(id);
    CHECK(port >= 0);
    u8 rep[547]; memset(rep, 0, sizeof rep); memcpy(rep, vec_ds4_bt_in, 78);
    padhost_virtual_feed(id, rep, 547);
    PadHostPortState st;
    CHECK_EQ(padhost_get(port, &st), 1);
    CHECK_EQ(st.sensor_y, 399); CHECK_EQ(st.sensor_g, 648); CHECK_EQ(st.battery, 85);
    CHECK_EQ(st.ps, 1);
    u8 out[1024]; int count = 0;
    padhost_set_actuator(port, 0, 0xFF);
    int n = wait_output(id, 0, out, (int)sizeof out, &count);
    for (int tries = 0; tries < 50 && out[7] != 0xFF; tries++) n = wait_output(id, count, out, (int)sizeof out, &count);
    CHECK(n == 547 || n == 78);
    CHECK_EQ(out[0], 0x11); CHECK_EQ(out[1], 0xC4);
    CHECK_EQ(out[7], 0xFF);
    CHECK(bt_crc_ok(0xA2, out, 78));
    padhost_set_actuator(port, 0, 0);
    padhost_virtual_detach(id);
}

static void test_ds3(void)
{
    printf("DS3 via SIXAXIS.SYS / DsHidMini SXS, and the GPJ pressure collection\n");
    u8 r[49]; memset(r, 0, sizeof r);
    r[0] = 0x01; r[2] = 0x08; r[3] = 0x40; r[6] = 0x10; r[7] = 0x20; r[8] = 0x30; r[9] = 0x40;
    r[24] = 0xE5; r[30] = 0xEF;
    const unsigned s[4] = { 0x0201, 0x01FE, 0x0190, 0x01FF };   /* sixaxis.sys form, little-endian */
    for (int i = 0; i < 4; i++) { r[41 + 2 * i] = (u8)s[i]; r[42 + 2 * i] = (u8)(s[i] >> 8); }
    u8 f0[50]; f0[0] = 0x00; f0[1] = 0x00; f0[2] = 0x3F; memcpy(f0 + 3, r + 2, 47);
    int id = padhost_virtual_prepare(&padhost_drv_ds3, PADHOST_BUS_USB, 0x054C, 0x0268, "ds3", 13, 49);
    padhost_virtual_set_feature(id, f0, 50);
    CHECK_EQ(padhost_virtual_start(id), 0);
    int port = padhost_virtual_port(id);
    CHECK(port >= 0);
    u8 j[13] = { 0 };
    padhost_virtual_feed(id, j, 13);
    PadHostPortState st;
    CHECK_EQ(padhost_get(port, &st), 1);
    CHECK_EQ(st.kind, PADHOST_KIND_DS3);
    CHECK_EQ(st.buttons, CELL_PAD_CTRL_START | CELL_PAD_CTRL_CROSS);
    CHECK_EQ(st.has_pressure, 1); CHECK_EQ(st.press[PADHOST_PRESS_CROSS], 0xE5);
    CHECK_EQ(st.has_motion, 1);
    CHECK_EQ(st.sensor_x, 0x201); CHECK_EQ(st.sensor_z, 0x1FE); CHECK_EQ(st.sensor_y, 0x190); CHECK_EQ(st.sensor_g, 0x1FF);
    CHECK_EQ(st.battery, 100);
    u8 out[64]; int count = 0;
    int n = wait_output(id, 0, out, (int)sizeof out, &count);
    CHECK_EQ(n, 49);
    CHECK_EQ(out[0], 0x00); CHECK_EQ(out[1], 0x02);
    CHECK_EQ(out[3 + 10], (padhost_port_led_mask(port) & 0x0F) << 1);
    padhost_virtual_detach(id);

    int g = padhost_virtual_prepare(&padhost_drv_ds3, PADHOST_BUS_USB, 0x054C, 0x0268, "gpj2", 9, 0);
    CHECK_EQ(padhost_virtual_start(g), -1);           /* refused: never a port */
}

int main(void)
{
    setvbuf(stdout, NULL, _IONBF, 0);
    _putenv("PAD_NO_HOST=1");
    CHECK_EQ(padhost_config_set("controllers", "0"), 1);
    CHECK_EQ(padhost_config_set("deadzone", "0"), 1);
    padhost_init();
    test_dualsense_bt();
    test_bt_silence();
    test_ds4_receiver();
    test_ds4_bt();
    test_ds3();
    padhost_shutdown();
    printf("\n%d checks, %d failed\n", g_checks, g_fail);
    return g_fail ? 1 : 0;
}
