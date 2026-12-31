/*
 * test_pad_host - the device manager without hardware
 *
 * Stub drivers run end to end on virtual devices (open on the device thread,
 * port assignment, parse -> snapshot, actuator -> build_output -> write,
 * close on unplug/shutdown), plus the pieces that need no device at all:
 * config parsing, deadzone, XInput mapping, CRC; and the startup port ranking,
 * the retry backoff, query-remove, declined opens and XInput hotplug on a fake
 * XInput; virtual duplicates (prefer_physical: a remapper's virtual pad next to
 * the physical one it copies) on a four-slot fake XInput and stub pads. The
 * physical side is off (controllers=0, or XInput-only with a fake XInput), so
 * a pad plugged into the machine changes nothing.
 *
 * Includes pad_host_win.c to reach its static helpers.
 *
 * Build and run (Windows, from external/ps3recomp):
 *   clang-cl /std:c17 /O2 /MD -D_CRT_SECURE_NO_WARNINGS -I include -I libs/input
 *            libs/input/tests/test_pad_host.c /Fe:test_pad_host.exe
 *   test_pad_host.exe [--hw]     (--hw: the exit paths with a real pad, reads only)
 */

#include "../pad_host_win.c"

#include <stdio.h>

static int s_pass, s_fail;
#define CHECK(cond, ...) do {                                                        \
        if (cond) s_pass++;                                                          \
        else { s_fail++; printf("FAIL %s:%d: %s -- ", __FILE__, __LINE__, #cond);    \
               printf(__VA_ARGS__); printf("\n"); fflush(stdout); }                  \
    } while (0)

/* ---------------------------------------------------------------------------
 * Stub driver
 *
 * input report 0x01: [1..2] buttons LE, [3] ps, [4..7] lx ly rx ry, [8] battery,
 *                    [9] bit0 has_motion, bit1 has_pressure, [10..17] sensors LE x y z g,
 *                    [18..29] press[]
 * input report 0x02: [1] battery only (partial update)
 * input report 0x03: "no controller behind this receiver" (parse returns -1)
 * feature 0x12 (read in open): [1] 0xEE = fail the open, [2] != 0 -> serial "mac-XX",
 *                              [3] out_refresh_ms
 * open() also sets feature [0x13, 0x01] (mode switch).
 * output: 05 small large port; close: 05 00 00 FF
 * -----------------------------------------------------------------------*/

static volatile LONG s_open_calls, s_close_calls;
static unsigned char s_close_out[4];
static char s_marker[MAX_PATH];
static DWORD s_main_tid;

static int stub_match(const PadHostDevice* d) { (void)d; return 0; }

static int stub_open(PadHostDevice* d)
{
    InterlockedIncrement(&s_open_calls);
    unsigned char f[8] = { 0x12 };
    int n = padhost_dev_get_feature(d, f, (int)sizeof f);
    if (n > 1 && f[1] == 0xEE) return -5;
    if (n > 2 && f[2]) snprintf(d->serial, sizeof d->serial, "mac-%02x", f[2]);
    if (n > 3) d->out_refresh_ms = f[3];
    unsigned char mode[2] = { 0x13, 0x01 };
    padhost_dev_set_feature(d, mode, 2);
    return 0;
}

static int stub_parse(PadHostDevice* d, const unsigned char* rep, int len, PadHostPortState* st)
{
    (void)d;
    if (len < 2) return 0;
    if (rep[0] == 0x02) { st->battery = rep[1]; return 1; }
    if (rep[0] == 0x03) return -1;
    if (rep[0] != 0x01 || len < 30) return 0;
    st->buttons = (u16)(rep[1] | rep[2] << 8);
    st->ps = rep[3];
    st->lx = rep[4]; st->ly = rep[5]; st->rx = rep[6]; st->ry = rep[7];
    st->battery = rep[8];
    st->has_motion = rep[9] & 1;
    st->has_pressure = (rep[9] >> 1) & 1;
    st->sensor_x = (u16)(rep[10] | rep[11] << 8);
    st->sensor_y = (u16)(rep[12] | rep[13] << 8);
    st->sensor_z = (u16)(rep[14] | rep[15] << 8);
    st->sensor_g = (u16)(rep[16] | rep[17] << 8);
    memcpy(st->press, rep + 18, 12);
    return 1;
}

static int stub_build(PadHostDevice* d, u8 small, u8 large, int port, unsigned char* out, int cap)
{
    (void)d;
    if (cap < 4) return 0;
    out[0] = 0x05; out[1] = small; out[2] = large; out[3] = (u8)port;
    return 4;
}

static void stub_close(PadHostDevice* d)
{
    InterlockedIncrement(&s_close_calls);
    unsigned char o[4] = { 0x05, 0, 0, 0xFF };
    padhost_dev_write(d, o, 4);
    memcpy(s_close_out, o, 4);
    if (s_marker[0]) {
        /* Win32 only: on the ExitProcess path the CRT may be unusable. */
        HANDLE h = CreateFileA(s_marker, GENERIC_WRITE, 0, NULL, CREATE_ALWAYS, 0, NULL);
        if (h != INVALID_HANDLE_VALUE) {
            const char* what = GetCurrentThreadId() == s_main_tid ? "close:caller" : "close:device";
            DWORD w;
            WriteFile(h, what, (DWORD)strlen(what), &w, NULL);
            CloseHandle(h);
        }
    }
}

static const PadHostDriver stub_drv = { "stub", PADHOST_KIND_GENERIC, stub_match, stub_open, stub_parse, stub_build, stub_close };

/* ---------------------------------------------------------------------------
 * helpers
 * -----------------------------------------------------------------------*/

static int attach(const char* serial, int refresh_ms, int mac)
{
    int id = padhost_virtual_prepare(&stub_drv, PADHOST_BUS_BT, 0x1234, 0x5678, serial, 64, 64);
    if (id < 0) return -1;
    unsigned char f[4] = { 0x12, 0, (unsigned char)mac, (unsigned char)refresh_ms };
    padhost_virtual_set_feature(id, f, 4);
    return padhost_virtual_start(id) == 0 ? id : -1;
}

static void report(unsigned char* r, u16 buttons, u8 lx, u8 ly, u8 rx, u8 ry, u8 batt)
{
    memset(r, 0, 64);
    r[0] = 0x01; r[1] = (u8)buttons; r[2] = (u8)(buttons >> 8);
    r[4] = lx; r[5] = ly; r[6] = rx; r[7] = ry; r[8] = batt;
}

static int outputs(int id, unsigned char* last)
{
    int count = 0;
    padhost_virtual_last_output(id, last, 4, &count);
    return count;
}

/* Wait until the device's output count reaches n (or timeout). */
static int wait_outputs(int id, int n, int ms, unsigned char* last)
{
    ULONGLONG end = GetTickCount64() + (ULONGLONG)ms;
    int c;
    while ((c = outputs(id, last)) < n && GetTickCount64() < end) Sleep(1);
    return c;
}

static int connected_ports(void)
{
    int n = 0;
    PadHostPortState st;
    for (int p = 0; p < PADHOST_MAX_PORTS; p++) n += padhost_get(p, &st);
    return n;
}

static void warn_collect(const char* m) { printf("    (warning as expected) %s\n", m); }

/* ---------------------------------------------------------------------------
 * tests
 * -----------------------------------------------------------------------*/

static void test_pure(void)
{
    printf("-- pure helpers\n");
    const unsigned char* v = (const unsigned char*)"123456789";
    CHECK(padhost_crc32(0, v, 9) == 0xCBF43926u, "crc %08X", padhost_crc32(0, v, 9));
    CHECK(padhost_crc32(padhost_crc32(0, v, 4), v + 4, 5) == 0xCBF43926u, "chained");
    CHECK(padhost_port_led_mask(0) == 1 && padhost_port_led_mask(3) == 8 && padhost_port_led_mask(4) == 9 &&
          padhost_port_led_mask(6) == 0xC && padhost_port_led_mask(7) == 0, "led masks");
    u8 r, g, b;
    padhost_port_color(0, &r, &g, &b);
    CHECK(r == 0 && g == 0 && b > 0, "port 0 is blue");
    padhost_port_color(1, &r, &g, &b);
    CHECK(r > 0 && g == 0 && b == 0, "port 1 is red");

    /* XInput axis: centre exact, extremes reach 0/255, Y inverted (up = 0) */
    CHECK(ph_xaxis(0, 0) == 128 && ph_xaxis(0, 1) == 128, "centre %u %u", ph_xaxis(0, 0), ph_xaxis(0, 1));
    CHECK(ph_xaxis(32767, 0) == 255 && ph_xaxis(-32768, 0) == 0, "x extremes");
    CHECK(ph_xaxis(32767, 1) == 0 && ph_xaxis(-32768, 1) == 255, "y extremes (up = 0)");
    CHECK(ph_xaxis(100, 0) == 128 && ph_xaxis(-100, 1) == 128, "near centre stays 128");

    XINPUT_GAMEPAD gp;
    memset(&gp, 0, sizeof gp);
    gp.wButtons = XINPUT_GAMEPAD_A | XINPUT_GAMEPAD_START | XINPUT_GAMEPAD_DPAD_LEFT | 0x0400;
    gp.bLeftTrigger = 200; gp.bRightTrigger = 10;
    gp.sThumbLY = 32767;
    PadHostPortState st;
    padhost_state_neutral(&st);
    ph_xinput_state(&gp, &st);
    CHECK(st.buttons == (0x4000 | 0x0008 | 0x0080 | 0x0100), "xinput buttons %04X", st.buttons);
    CHECK(st.ps == 1, "guide -> ps");
    CHECK(st.press[PADHOST_PRESS_L2] == 200 && st.press[PADHOST_PRESS_R2] == 10, "trigger pressure");
    CHECK(st.press[PADHOST_PRESS_CROSS] == 255 && st.press[PADHOST_PRESS_LEFT] == 255 &&
          st.press[PADHOST_PRESS_SQUARE] == 0, "digital pressure");
    CHECK(st.ly == 0 && st.lx == 128, "stick up %u,%u", st.lx, st.ly);

    /* radial deadzone, 8 % */
    u8 x = 133, y = 128;
    ph_deadzone(&x, &y, 80);
    CHECK(x == 128 && y == 128, "inside -> centre (%u,%u)", x, y);
    x = 200; y = 128;
    ph_deadzone(&x, &y, 80);
    CHECK(x == 195 && y == 128, "rescaled (%u,%u)", x, y);
    x = 255; y = 0;
    ph_deadzone(&x, &y, 80);
    CHECK(x == 255 && y == 0, "corner kept (%u,%u)", x, y);
    x = 0; y = 128;
    ph_deadzone(&x, &y, 80);
    CHECK(x == 0 && y == 128, "full left (%u,%u)", x, y);
    x = 133; y = 120;
    ph_deadzone(&x, &y, 0);
    CHECK(x == 133 && y == 120, "0 = raw");
}

static void test_config(void)
{
    printf("-- config\n");
    CHECK(padhost_config_set("backends", "all,-generic") == 1, "backends set");
    CHECK(padhost_backend_enabled(PADHOST_KIND_DS4) && !padhost_backend_enabled(PADHOST_KIND_GENERIC) &&
          padhost_backend_enabled(PADHOST_KIND_XINPUT), "all,-generic");
    CHECK(padhost_config_set("PAD-Backends", "ds4 dualsense") == 1, "list");
    CHECK(padhost_backend_enabled(PADHOST_KIND_DS4) && padhost_backend_enabled(PADHOST_KIND_DUALSENSE) &&
          !padhost_backend_enabled(PADHOST_KIND_XINPUT), "ds4,dualsense");
    CHECK(padhost_config_set("controller_backends", "-xinput") == 1, "leading minus = all but");
    CHECK(!padhost_backend_enabled(PADHOST_KIND_XINPUT) && padhost_backend_enabled(PADHOST_KIND_SWITCH_PRO), "-xinput");
    CHECK(padhost_config_set("backends", "ds4,bogus") == -1, "bad backend rejected");
    CHECK(padhost_config_set("backends", "none") == 1 && !padhost_backend_enabled(PADHOST_KIND_DS4), "none");
    CHECK(padhost_config_set("backends", "all") == 1, "all");
    CHECK(padhost_config_set("controllers", "0") == 1, "controllers off");
    CHECK(!padhost_backend_enabled(PADHOST_KIND_DS4), "controllers=0 disables every backend");

    CHECK(padhost_config_set("deadzone", "abc") == -1, "bad deadzone");
    CHECK(padhost_config_set("Controller Deadzone", "95") == -1, "deadzone range");
    CHECK(padhost_config_set("controller.deadzone", "12.5%") == 1 && s_cfg.dz_left == 125 && s_cfg.dz_right == 125, "deadzone %%");
    CHECK(padhost_config_set("deadzone_right", "3") == 1 && s_cfg.dz_left == 125 && s_cfg.dz_right == 30, "right only");
    CHECK(padhost_config_set("rumble", "off") == 1 && s_cfg.rumble_pct == 0, "rumble off");
    CHECK(padhost_config_set("rumble", "150") == 1 && s_cfg.rumble_pct == 150, "rumble pct");
    CHECK(padhost_config_set("rumble", "on") == 1 && s_cfg.rumble_pct == 100, "rumble on");
    CHECK(padhost_config_set("trigger_threshold", "50") == 1 && s_cfg.trig_thresh == 128, "trigger threshold");
    CHECK(padhost_config_set("trigger_threshold", "12") == 1 && s_cfg.trig_thresh == 31, "trigger threshold 12");
    CHECK(padhost_config_set("mouse_sensitivity", "2") == 0, "keyboard/mouse keys are not ours");
    CHECK(padhost_config_set("Cross", "Space") == 0, "bindings are not ours");
    CHECK(padhost_config_set("generic_map_054c_0ce6", "a0=lx") == 1, "driver key stored");
    const char* gv = padhost_config_get("Controller.Generic-Map 054C 0CE6");
    CHECK(gv && !strcmp(gv, "a0=lx"), "driver key lookup: %s", gv ? gv : "(null)");
    CHECK(padhost_config_get("nothing_here") == NULL, "unset key");
    CHECK(s_cfg.prefer_physical == 1, "prefer_physical defaults to 1");
    CHECK(padhost_config_set("prefer_physical", "0") == 1 && s_cfg.prefer_physical == 0, "prefer_physical=0");
    CHECK(padhost_config_set("Controller Physical-First", "yes") == 1 && s_cfg.prefer_physical == 1, "alias");
    CHECK(padhost_config_set("prefer_physical", "maybe") == -1 && s_cfg.prefer_physical == 1, "bad value rejected");

    const char* ini =
        "# input.ini\n"
        "Cross = Space            ; keyboard binding, not ours\n"
        "controller_focus_only = 1\n"
        "[Controller]\n"
        "deadzone = 10   # percent\n"
        "rumble = 75\n"
        "bogus = 1\n"
        "backends = all\n"
        "[keyboard]\n"
        "Square = A\n"
        "mouse_sensitivity = 2\n";
    int bad = padhost_config_parse_text(ini, 0, warn_collect);
    CHECK(bad == 1, "one bad line (bogus), got %d", bad);
    CHECK(s_cfg.dz_left == 100 && s_cfg.dz_right == 100 && s_cfg.rumble_pct == 75 && s_cfg.focus_only == 1,
          "ini applied: dz %ld/%ld rumble %ld focus %ld", s_cfg.dz_left, s_cfg.dz_right, s_cfg.rumble_pct, s_cfg.focus_only);
    bad = padhost_config_parse_text("deadzone=4|rumble=100|focus_only=0", 1, warn_collect);
    CHECK(bad == 0 && s_cfg.dz_left == 100 && s_cfg.rumble_pct == 75 && s_cfg.focus_only == 1,
          "outside a section only controller* names are ours (bad %d dz %ld)", bad, s_cfg.dz_left);
    bad = padhost_config_parse_text("[gamepad]|deadzone=4|rumble=100|focus_only=0", 1, warn_collect);
    CHECK(bad == 0 && s_cfg.dz_left == 40 && s_cfg.rumble_pct == 100 && s_cfg.focus_only == 0, "env-style section");
    /* the documented defaults (config/input.ini [controller] section), uncommented */
    const char* defaults =
        "[controller]\n"
        "controllers       = 1\n"
        "backends          = all\n"
        "deadzone          = 8\n"
        "deadzone_left     = 8\n"
        "deadzone_right    = 8\n"
        "rumble            = 100\n"
        "trigger_threshold = 12\n"
        "focus_only        = 0\n"
        "prefer_physical   = 1\n"
        "log               = 0\n";
    bad = padhost_config_parse_text(defaults, 0, warn_collect);
    CHECK(bad == 0 && s_cfg.enabled == 1 && s_cfg.backends == PH_BACKENDS_ALL && s_cfg.dz_left == 80 &&
          s_cfg.dz_right == 80 && s_cfg.rumble_pct == 100 && s_cfg.trig_thresh == 31 && !s_cfg.focus_only && !s_cfg.log &&
          s_cfg.prefer_physical == 1,
          "documented defaults parse (bad %d)", bad);
    padhost_config_set("controllers", "0");
    padhost_config_set("deadzone", "0");
    padhost_config_set("trigger_threshold", "12");
}

static void test_ports(void)
{
    printf("-- ports, hotplug, snapshots\n");
    unsigned g0 = padhost_generation();
    CHECK(connected_ports() == 0, "nothing connected");

    int a = attach("A", 0, 0);
    CHECK(a > 0 && padhost_virtual_port(a) == 0, "A on port 0 (%d)", padhost_virtual_port(a));
    CHECK(padhost_generation() != g0, "generation bumped");
    PadHostPortState st;
    CHECK(padhost_get(0, &st) == 1 && st.kind == PADHOST_KIND_GENERIC && st.bus == PADHOST_BUS_BT &&
          st.vid == 0x1234 && st.pid == 0x5678, "snapshot identity");
    CHECK(st.lx == 128 && st.ry == 128 && st.sensor_x == 512 && st.sensor_y == 399 && st.sensor_g == 512 &&
          st.battery == 255 && st.buttons == 0, "neutral until the first report");
    unsigned char last[4];
    int c = wait_outputs(a, 1, 500, last);
    CHECK(c == 1 && last[0] == 5 && last[3] == 0, "LED output for port 0 on assignment (count %d port %u)", c, last[3]);
    unsigned char fs[4];
    int fc = 0;
    padhost_virtual_last_feature_set(a, fs, 4, &fc);
    CHECK(fc == 1 && fs[0] == 0x13 && fs[1] == 1, "open() set its feature");

    unsigned char r[64];
    u32 seq0 = st.seq;
    report(r, 0x4008, 133, 128, 255, 0, 80);
    r[3] = 1;
    CHECK(padhost_virtual_feed(a, r, 30) == 0, "feed");
    padhost_get(0, &st);
    CHECK(st.buttons == 0x4008 && st.ps == 1 && st.lx == 133 && st.rx == 255 && st.ry == 0 && st.battery == 80,
          "published (deadzone 0): btn %04X lx %u rx %u ry %u bat %u", st.buttons, st.lx, st.rx, st.ry, st.battery);
    CHECK(st.seq == seq0 + 1, "seq +1 per report (%u -> %u)", seq0, st.seq);
    CHECK(st.sensor_x == 512 && st.sensor_y == 399, "no motion -> neutral sensors");

    r[9] = 3;   /* motion + pressure */
    r[10] = 0x34; r[11] = 0x02; r[12] = 0x80; r[13] = 0x01; r[14] = 0x00; r[15] = 0x02; r[16] = 0xF0; r[17] = 0x01;
    r[18] = 7; r[29] = 99;
    padhost_virtual_feed(a, r, 64);
    padhost_get(0, &st);
    CHECK(st.has_motion && st.sensor_x == 0x234 && st.sensor_y == 0x180 && st.sensor_z == 0x200 && st.sensor_g == 0x1F0,
          "motion passes through");
    CHECK(st.has_pressure && st.press[0] == 7 && st.press[11] == 99, "pressure passes through");
    unsigned char p2[2] = { 0x02, 42 };
    padhost_virtual_feed(a, p2, 2);
    padhost_get(0, &st);
    CHECK(st.battery == 42 && st.buttons == 0x4008 && st.sensor_x == 0x234, "partial report keeps the rest");

    padhost_config_set("deadzone", "8");
    report(r, 0, 133, 128, 255, 0, 80);
    padhost_virtual_feed(a, r, 64);
    padhost_get(0, &st);
    CHECK(st.lx == 128 && st.ly == 128 && st.rx == 255 && st.ry == 0, "deadzone 8 %%: (%u,%u) (%u,%u)", st.lx, st.ly, st.rx, st.ry);
    padhost_config_set("deadzone", "0");

    /* focus-only: this console process is not the foreground window owner */
    report(r, 0x0010, 20, 128, 128, 128, 80);
    padhost_virtual_feed(a, r, 64);
    padhost_config_set("focus_only", "1");
    padhost_get(0, &st);
    CHECK(st.connected && st.buttons == 0 && st.lx == 128 && st.battery == 80, "focus-only: neutral but connected");
    padhost_config_set("focus_only", "0");
    padhost_get(0, &st);
    CHECK(st.buttons == 0x0010 && st.lx == 20, "focus-only off");

    int b = attach("B", 0, 0), cc = attach("C", 0, 0);
    CHECK(padhost_virtual_port(b) == 1 && padhost_virtual_port(cc) == 2, "B 1, C 2");
    CHECK(connected_ports() == 3, "three connected");

    unsigned g1 = padhost_generation();
    padhost_virtual_detach(a);
    CHECK(padhost_get(0, &st) == 0 && st.lx == 128 && st.buttons == 0, "A unplugged: port 0 empty and neutral");
    CHECK(padhost_generation() != g1, "generation bumped on unplug");
    CHECK(padhost_virtual_port(b) == 1 && padhost_virtual_port(cc) == 2, "others keep their ports");

    int d = attach("D", 0, 0);
    CHECK(padhost_virtual_port(d) == 0, "new device takes the lowest free port (%d)", padhost_virtual_port(d));
    int a2 = attach("A", 0, 0);
    CHECK(padhost_virtual_port(a2) == 3, "A back, old port taken -> lowest free (%d)", padhost_virtual_port(a2));

    padhost_virtual_detach(b);
    padhost_virtual_detach(cc);
    int c2 = attach("C", 0, 0);
    CHECK(padhost_virtual_port(c2) == 2, "C back -> its old port 2 although 1 is free (%d)", padhost_virtual_port(c2));
    int b2 = attach("B", 0, 0);
    CHECK(padhost_virtual_port(b2) == 1, "B back -> 1 (%d)", padhost_virtual_port(b2));

    /* the same pad on another bus: identity from the serial the driver sets */
    int e = attach(NULL, 0, 0x77), f = attach(NULL, 0, 0), g = attach(NULL, 0, 0);
    CHECK(padhost_virtual_port(e) == 4 && padhost_virtual_port(f) == 5 && padhost_virtual_port(g) == 6, "4 5 6");
    CHECK(connected_ports() == 7, "all seven ports");
    int h = attach("H", 0, 0);
    CHECK(h > 0 && padhost_virtual_port(h) == -1, "8th device waits (%d)", padhost_virtual_port(h));
    CHECK(connected_ports() == 7, "still seven");
    unsigned g2 = padhost_generation();
    padhost_virtual_detach(c2);
    CHECK(padhost_virtual_port(h) == 2, "the waiting device takes the freed port (%d)", padhost_virtual_port(h));
    CHECK(padhost_generation() - g2 >= 2, "unbind + bind both counted");
    c = wait_outputs(h, 1, 500, last);
    CHECK(c >= 1 && last[3] == 2, "LEDs for the port it got (%u)", last[3]);

    padhost_virtual_detach(e);
    int e2 = attach(NULL, 0, 0x77);
    CHECK(padhost_virtual_port(e2) == 4, "identity from driver-set serial: old port 4 back (%d)", padhost_virtual_port(e2));

    /* a failed open takes no port */
    unsigned g3 = padhost_generation();
    int bad = padhost_virtual_prepare(&stub_drv, PADHOST_BUS_USB, 1, 2, "X", 64, 64);
    unsigned char fail[2] = { 0x12, 0xEE };
    padhost_virtual_set_feature(bad, fail, 2);
    CHECK(padhost_virtual_start(bad) == -1, "open failure reported");
    CHECK(padhost_generation() == g3, "no port change for a failed open");

    int ids[] = { a2, b2, d, e2, f, g, h };
    for (unsigned i = 0; i < sizeof ids / sizeof ids[0]; i++) padhost_virtual_detach(ids[i]);
    CHECK(connected_ports() == 0, "all unplugged");
}

static void test_outputs(void)
{
    printf("-- actuators\n");
    unsigned char last[4];
    int a = attach("R", 0, 0);
    int p = padhost_virtual_port(a);
    CHECK(p == 0, "port 0");
    int c = wait_outputs(a, 1, 500, last);
    padhost_set_actuator(p, 1, 200);
    c = wait_outputs(a, 2, 500, last);
    CHECK(c == 2 && last[1] == 1 && last[2] == 200 && last[3] == 0, "rumble sent (%d: %u %u)", c, last[1], last[2]);
    padhost_set_actuator(p, 1, 200);
    padhost_set_actuator(p, 1, 200);
    Sleep(150);
    CHECK(outputs(a, last) == 2, "unchanged values send nothing");
    padhost_set_actuator(p, 7, 10);                 /* any non-zero small = on */
    padhost_set_actuator(p, 1, 20);                 /* within PH_OUT_MIN_MS of each other */
    Sleep(60);
    c = outputs(a, last);
    CHECK(c >= 3 && c <= 4 && last[1] == 1 && last[2] == 20, "rate-limited, last value wins (%d: %u %u)", c, last[1], last[2]);
    padhost_config_set("rumble", "50");
    padhost_set_actuator(p, 0, 200);
    c = wait_outputs(a, c + 1, 500, last);
    CHECK(last[1] == 0 && last[2] == 100, "rumble=50 halves the large motor (%u)", last[2]);
    padhost_config_set("rumble", "0");
    padhost_set_actuator(p, 1, 255);
    Sleep(150);
    outputs(a, last);
    CHECK(last[1] == 0 && last[2] == 0, "rumble=0: motors stay off (%u %u)", last[1], last[2]);
    padhost_config_set("rumble", "100");
    padhost_set_actuator(p, 0, 0);
    Sleep(50);
    padhost_virtual_detach(a);

    /* periodic refresh for devices that stop rumbling on their own */
    a = attach("S", 30, 0);
    p = padhost_virtual_port(a);
    wait_outputs(a, 1, 500, last);
    padhost_set_actuator(p, 0, 90);
    int c0 = wait_outputs(a, 2, 500, last);
    Sleep(320);
    int c1 = outputs(a, last);
    CHECK(c1 - c0 >= 6 && c1 - c0 <= 13, "refresh every 30 ms while running (%d in 320 ms)", c1 - c0);
    padhost_set_actuator(p, 0, 0);
    Sleep(60);
    c0 = outputs(a, last);
    Sleep(200);
    c1 = outputs(a, last);
    CHECK(c1 == c0 && last[2] == 0, "no refresh once stopped (%d -> %d)", c0, c1);
    padhost_virtual_detach(a);
}

static void test_receiver(void)
{
    printf("-- receiver with no controller behind it\n");
    int a = attach("RCV", 0, 0);
    CHECK(padhost_virtual_port(a) == 0, "receiver on port 0");
    unsigned g = padhost_generation();
    unsigned char idle[2] = { 0x03, 0 };
    padhost_virtual_feed(a, idle, 2);
    PadHostPortState st;
    CHECK(padhost_get(0, &st) == 0 && padhost_virtual_port(a) == -1, "idle receiver releases its port");
    CHECK(padhost_generation() != g, "generation bumped");
    int b = attach("PAD", 0, 0);
    CHECK(padhost_virtual_port(b) == 0, "another pad takes port 0 (%d)", padhost_virtual_port(b));
    padhost_virtual_detach(b);
    int c = attach("PAD2", 0, 0);
    CHECK(padhost_virtual_port(c) == 0, "an idle receiver does not grab a freed port (%d)", padhost_virtual_port(c));
    unsigned char r[64];
    report(r, 0x0040, 128, 128, 128, 128, 90);
    padhost_virtual_feed(a, r, 64);
    CHECK(padhost_virtual_port(a) == 1, "controller back through the receiver -> lowest free port (%d)", padhost_virtual_port(a));
    CHECK(padhost_get(1, &st) == 1 && st.buttons == 0x0040, "and its report is published");
    padhost_virtual_feed(a, idle, 2);
    padhost_virtual_feed(a, idle, 2);
    CHECK(padhost_get(1, &st) == 0, "idle again");
    padhost_virtual_detach(a);
    padhost_virtual_detach(c);
    CHECK(connected_ports() == 0, "all unplugged");
}

/* A "HID" device whose handle is the client end of a message-mode named pipe:
 * the real overlapped ReadFile / WriteFile / CancelIoEx paths of the device
 * thread, with reports written and output read through the server end. */
static int pipe_read_msg(HANDLE srv, unsigned char* buf, int cap, int timeout_ms)
{
    ULONGLONG end = GetTickCount64() + (ULONGLONG)timeout_ms;
    for (;;) {
        DWORD avail = 0;
        if (PeekNamedPipe(srv, NULL, 0, NULL, &avail, NULL) && avail) {
            DWORD r = 0;
            ReadFile(srv, buf, (DWORD)cap, &r, NULL);
            return (int)r;
        }
        if (GetTickCount64() > end) return -1;
        Sleep(1);
    }
}

static PhDev* pipe_device(const char* pipename, HANDLE* srv_out, const char* fake_path)
{
    HANDLE srv = CreateNamedPipeA(pipename, PIPE_ACCESS_DUPLEX, PIPE_TYPE_MESSAGE | PIPE_READMODE_MESSAGE | PIPE_WAIT,
                                  1, 4096, 4096, 0, NULL);
    HANDLE cli = CreateFileA(pipename, GENERIC_READ | GENERIC_WRITE, 0, NULL, OPEN_EXISTING, FILE_FLAG_OVERLAPPED, NULL);
    if (srv == INVALID_HANDLE_VALUE || cli == INVALID_HANDLE_VALUE) return NULL;
    DWORD mode = PIPE_READMODE_MESSAGE;
    SetNamedPipeHandleState(cli, &mode, NULL, NULL);
    PhDev* d = ph_dev_new(&stub_drv, 64);
    d->pub.handle = cli;
    d->can_write = 1;
    d->pub.bus = PADHOST_BUS_USB; d->pub.vid = 0x1234; d->pub.pid = 0x9999;
    d->pub.usage_page = 1; d->pub.usage = 5;
    d->pub.in_len = 64; d->pub.out_len = 4; d->pub.feat_len = 8;
    snprintf(d->pathbuf, sizeof d->pathbuf, "%s", fake_path);
    snprintf(d->pub.name, sizeof d->pub.name, "pipe pad");
    AcquireSRWLockExclusive(&s_lock);
    ph_dev_add(d);
    ReleaseSRWLockExclusive(&s_lock);
    ph_dev_start(d);
    *srv_out = srv;
    return d;
}

static int wait_state(int port, int connected, int ms)
{
    PadHostPortState st;
    ULONGLONG end = GetTickCount64() + (ULONGLONG)ms;
    while (padhost_get(port, &st) != connected && GetTickCount64() < end) Sleep(1);
    return padhost_get(port, &st) == connected;
}

static void test_pipe_hid(void)
{
    printf("-- overlapped I/O, removal by rescan, read errors (named-pipe device)\n");
    /* HID scanning on (so a rescan can notice the fake interface is missing),
     * but no XInput and no drivers linked here: real pads only show as unclaimed. */
    padhost_config_set("backends", "all,-xinput");
    padhost_config_set("controllers", "1");
    Sleep(300);
    CHECK(connected_ports() == 0, "real pads stay unclaimed in this test");

    HANDLE srv;
    PhDev* d = pipe_device("\\\\.\\pipe\\padhost_test_a", &srv,
                           "\\\\?\\hid#vid_1234&pid_9999#padhost-test-a#{4d1e55b2-f16f-11cf-88cb-001111000030}");
    CHECK(d != NULL, "pipe device");
    if (!d) return;
    CHECK(wait_state(0, 1, 1000), "pipe device on port 0");
    unsigned char m[64];
    int n = pipe_read_msg(srv, m, sizeof m, 1000);
    CHECK(n == 4 && m[0] == 5 && m[1] == 0 && m[2] == 0 && m[3] == 0, "LED output written through WriteFile (%d)", n);

    unsigned char r[64];
    report(r, 0x2000, 10, 20, 30, 40, 66);
    DWORD w;
    WriteFile(srv, r, 64, &w, NULL);
    PadHostPortState st;
    ULONGLONG end = GetTickCount64() + 1000;
    while (padhost_get(0, &st) && st.buttons != 0x2000 && GetTickCount64() < end) Sleep(1);
    CHECK(st.buttons == 0x2000 && st.lx == 10 && st.ry == 40 && st.battery == 66, "report read through overlapped ReadFile");

    padhost_set_actuator(0, 1, 77);
    n = pipe_read_msg(srv, m, sizeof m, 1000);
    CHECK(n == 4 && m[1] == 1 && m[2] == 77, "rumble output (%d: %u %u)", n, m[1], m[2]);

    unsigned g = padhost_generation();
    SetEvent(s_ev_rescan);                         /* its "interface" is not in the HID list */
    CHECK(wait_state(0, 0, 2000), "a rescan that no longer finds the interface releases the port");
    n = pipe_read_msg(srv, m, sizeof m, 1000);
    CHECK(n == 4 && m[1] == 0 && m[2] == 0 && m[3] == 0xFF, "close() turned the motors off on removal (%d)", n);
    CHECK(padhost_generation() != g, "generation bumped");
    CloseHandle(srv);

    /* read error: the other end goes away */
    PhDev* e = pipe_device("\\\\.\\pipe\\padhost_test_b", &srv,
                           "\\\\?\\hid#vid_1234&pid_9999#padhost-test-b#{4d1e55b2-f16f-11cf-88cb-001111000030}");
    CHECK(e != NULL && wait_state(0, 1, 1000), "second pipe device on port 0");
    pipe_read_msg(srv, m, sizeof m, 1000);         /* its LED output */
    LONG closes = s_close_calls;
    CloseHandle(srv);
    CHECK(wait_state(0, 0, 2000), "read error (broken pipe) = disconnect");
    CHECK(s_close_calls == closes, "no close() on a device that is gone");

    padhost_config_set("controllers", "0");
    padhost_config_set("backends", "all");
    Sleep(200);
}

/* out_set_report: a device that ignores interrupt-pipe output (a DS3 under the
 * stock HID driver) gets its reports as SET_REPORT only -- WriteFile, which
 * would "succeed" into the void, is never tried. A pipe has no HID ioctls, so
 * the control-pipe write fails and nothing may arrive through WriteFile. */
static void test_out_set_report(void)
{
    printf("-- out_set_report: output reports on the control pipe only\n");
    const char* name = "\\\\.\\pipe\\padhost_test_c";
    HANDLE srv = CreateNamedPipeA(name, PIPE_ACCESS_DUPLEX, PIPE_TYPE_MESSAGE | PIPE_READMODE_MESSAGE | PIPE_WAIT,
                                  1, 4096, 4096, 0, NULL);
    HANDLE cli = CreateFileA(name, GENERIC_READ | GENERIC_WRITE, 0, NULL, OPEN_EXISTING, FILE_FLAG_OVERLAPPED, NULL);
    CHECK(srv != INVALID_HANDLE_VALUE && cli != INVALID_HANDLE_VALUE, "pipe");
    if (srv == INVALID_HANDLE_VALUE || cli == INVALID_HANDLE_VALUE) return;
    PhDev* d = ph_dev_new(&stub_drv, 64);
    d->pub.handle = cli;
    d->can_write = 1;
    d->pub.out_len = 4;
    unsigned char out[4] = { 5, 1, 2, 3 }, m[64];
    d->pub.out_set_report = 1;
    CHECK(padhost_dev_write(&d->pub, out, 4) < 0, "SET_OUTPUT_REPORT is the only path (and a pipe refuses it)");
    CHECK(pipe_read_msg(srv, m, sizeof m, 200) < 0, "nothing went out through WriteFile");
    d->pub.out_set_report = 0;
    CHECK(padhost_dev_write(&d->pub, out, 4) == 4, "without the flag: WriteFile");
    CHECK(pipe_read_msg(srv, m, sizeof m, 500) == 4 && m[0] == 5 && m[3] == 3, "report arrived through WriteFile");
    ph_dev_free(d);                                /* closes the client end */
    CloseHandle(srv);
}

/* ---------------------------------------------------------------------------
 * Review fixes: config values, per-kind deadzone, startup ranking and the
 * port-0 note, the retry backoff, query-remove, declined opens
 * -----------------------------------------------------------------------*/

static int decl_open(PadHostDevice* d) { (void)d; return PADHOST_OPEN_DECLINED; }
static const PadHostDriver decl_drv = { "decline", PADHOST_KIND_GENERIC, stub_match, decl_open, stub_parse, stub_build, stub_close };
static const PadHostDriver stub_ds_drv = { "stub-ds", PADHOST_KIND_DUALSENSE, stub_match, stub_open, stub_parse, stub_build, stub_close };

static int vprep(const PadHostDriver* drv, const char* serial, u16 usage)
{
    int id = padhost_virtual_prepare(drv, PADHOST_BUS_USB, drv == &stub_ds_drv ? 0x054C : 0x044F,
                                     drv == &stub_ds_drv ? 0x0CE6 : 0xB10A, serial, 64, 64);
    if (id < 0) return -1;
    PhDev* d = ph_virt_get(id);
    if (d) d->pub.usage = usage;
    return padhost_virtual_start(id) == 0 ? id : -1;
}

static PhKnown ph_known_copy(const char* path, int* found)
{
    PhKnown k;
    memset(&k, 0, sizeof k);
    AcquireSRWLockShared(&s_lock);
    PhKnown* f = ph_known_find(path);
    if (f) k = *f;
    ReleaseSRWLockShared(&s_lock);
    *found = f != NULL;
    return k;
}

static void known_drop(const char* needle)
{
    AcquireSRWLockExclusive(&s_lock);
    int w = 0;
    for (int i = 0; i < s_nknown; i++)
        if (!strstr(s_known[i].path, needle)) s_known[w++] = s_known[i];
    s_nknown = w;
    ReleaseSRWLockExclusive(&s_lock);
}

static PhDev* pipe_device_drv(const PadHostDriver* drv, const char* pipename, HANDLE* srv_out, const char* fake_path)
{
    HANDLE srv = CreateNamedPipeA(pipename, PIPE_ACCESS_DUPLEX, PIPE_TYPE_MESSAGE | PIPE_READMODE_MESSAGE | PIPE_WAIT,
                                  1, 4096, 4096, 0, NULL);
    HANDLE cli = CreateFileA(pipename, GENERIC_READ | GENERIC_WRITE, 0, NULL, OPEN_EXISTING, FILE_FLAG_OVERLAPPED, NULL);
    if (srv == INVALID_HANDLE_VALUE || cli == INVALID_HANDLE_VALUE) return NULL;
    DWORD mode = PIPE_READMODE_MESSAGE;
    SetNamedPipeHandleState(cli, &mode, NULL, NULL);
    PhDev* d = ph_dev_new(drv, 64);
    d->pub.handle = cli;
    d->can_write = 1;
    d->pub.bus = PADHOST_BUS_USB; d->pub.vid = 0x1234; d->pub.pid = 0x9999;
    d->pub.usage_page = 1; d->pub.usage = 5;
    d->pub.in_len = 64; d->pub.out_len = 4; d->pub.feat_len = 8;
    snprintf(d->pathbuf, sizeof d->pathbuf, "%s", fake_path);
    snprintf(d->pub.name, sizeof d->pub.name, "pipe pad");
    AcquireSRWLockExclusive(&s_lock);
    ph_dev_add(d);
    ReleaseSRWLockExclusive(&s_lock);
    ph_watch_handle(d);                             /* a pipe has no device node: stays unregistered */
    ph_dev_start(d);
    *srv_out = srv;
    return d;
}

/* A fake XInput (slot 0 only), for the backend-off path. */
static XINPUT_VIBRATION s_fx_vib;
static int s_fx_sets, s_fx_present = 1;
static DWORD WINAPI fx_get(DWORD i, XINPUT_STATE* st)
{
    if (i != 0 || !s_fx_present) return ERROR_DEVICE_NOT_CONNECTED;
    memset(st, 0, sizeof *st);
    st->dwPacketNumber = 1;
    return ERROR_SUCCESS;
}
static DWORD WINAPI fx_set(DWORD i, XINPUT_VIBRATION* v)
{
    if (i == 0) { s_fx_vib = *v; s_fx_sets++; }
    return ERROR_SUCCESS;
}

static void test_review_fixes(void)
{
    printf("-- review fixes\n");

    /* XInput turned off at run time: a rumbling pad is stopped before its
     * slot is released (nothing would stop it later). The manager is not
     * told (no reconfig), so no real XInput thread starts. */
    {
        PFN_XGetState og = s_x.get;
        PFN_XSetState os = s_x.set;
        PFN_XGetBattery ob = s_x.batt;
        PFN_XGetCapsEx oc = s_x.caps_ex;
        LONG oe = s_cfg.enabled, obk = s_cfg.backends;
        s_x.get = fx_get; s_x.set = fx_set; s_x.batt = NULL; s_x.caps_ex = NULL;
        InterlockedExchange(&s_cfg.enabled, 1);
        InterlockedExchange(&s_cfg.backends, 1L << PADHOST_KIND_XINPUT);
        InterlockedExchange(&s_x.probe_now, 1);
        ph_xinput_poll(GetTickCount64());
        int xp = s_x.slot[0].port;
        CHECK(s_x.slot[0].connected && xp == 0, "fake XInput pad on port %d", xp);
        /* unplugged and plugged in again: the port is freed, and the pad gets it back
         * (the freed port used to go straight back to the slot that was leaving) */
        unsigned gen = padhost_generation();
        s_fx_present = 0;
        ph_xinput_poll(GetTickCount64());
        PadHostPortState xs;
        CHECK(!s_x.slot[0].connected && s_x.slot[0].port < 0 && !padhost_get(0, &xs) && ph_port_free(0),
              "unplugged XInput pad: port 0 free (slot port %d, xslot %d)", s_x.slot[0].port, s_port[0].xslot);
        CHECK(padhost_generation() != gen, "generation bumped");
        s_fx_present = 1;
        InterlockedExchange(&s_x.probe_now, 1);
        ph_xinput_poll(GetTickCount64());
        CHECK(s_x.slot[0].connected && s_x.slot[0].port == 0 && padhost_get(0, &xs) && xs.kind == PADHOST_KIND_XINPUT,
              "plugged in again: port %d", s_x.slot[0].port);
        padhost_set_actuator(xp, 1, 200);
        ph_xinput_poll(GetTickCount64());
        CHECK(s_fx_vib.wLeftMotorSpeed == 200 * 257 && s_fx_vib.wRightMotorSpeed == 0xFFFF, "rumbling (%u %u)",
              s_fx_vib.wLeftMotorSpeed, s_fx_vib.wRightMotorSpeed);
        int sets = s_fx_sets;
        InterlockedExchange(&s_cfg.backends, 0);
        ph_xinput_poll(GetTickCount64());
        CHECK(!s_x.slot[0].connected && s_fx_sets == sets + 1 && !s_fx_vib.wLeftMotorSpeed && !s_fx_vib.wRightMotorSpeed,
              "backend off: motors stopped, then the slot released (%d set(s))", s_fx_sets - sets);
        CHECK(wait_state(0, 0, 100), "port 0 free again");
        InterlockedExchange(&s_cfg.backends, obk);
        InterlockedExchange(&s_cfg.enabled, oe);
        s_x.get = og; s_x.set = os; s_x.batt = ob; s_x.caps_ex = oc;
    }

    /* rumble: a number is a percentage, only the words mean on/off */
    CHECK(padhost_config_set("rumble", "1") == 1 && s_cfg.rumble_pct == 1, "rumble=1 is 1 %% (%ld)", s_cfg.rumble_pct);
    CHECK(padhost_config_set("rumble", "yes") == 1 && s_cfg.rumble_pct == 100, "rumble=yes");
    CHECK(padhost_config_set("rumble", "0") == 1 && s_cfg.rumble_pct == 0, "rumble=0");
    CHECK(padhost_config_set("rumble", "true") == 1 && s_cfg.rumble_pct == 100, "rumble=true");

    /* a section is ours when its name starts with controller / gamepad (pad_kbm.h's test) */
    int bad = padhost_config_parse_text("[Controller settings]\nrumble = 40\n[keyboard]\nrumble = 90\n", 0, warn_collect);
    CHECK(bad == 0 && s_cfg.rumble_pct == 40, "[Controller settings] is ours (bad %d, rumble %ld)", bad, s_cfg.rumble_pct);
    bad = padhost_config_parse_text("[Gamepads]\nrumble = 60\n", 0, warn_collect);
    CHECK(bad == 0 && s_cfg.rumble_pct == 60, "[Gamepads]");
    bad = padhost_config_parse_text("[pads]\nrumble = 70\n", 0, warn_collect);
    CHECK(bad == 0 && s_cfg.rumble_pct == 60, "[pads] is not");
    padhost_config_set("rumble", "100");

    /* deadzone: auto = by kind, XInput 24 %, the rest 8 % */
    CHECK(padhost_config_set("deadzone", "auto") == 1 && s_cfg.dz_left == PH_DZ_KIND && s_cfg.dz_right == PH_DZ_KIND,
          "deadzone=auto");
    {
        PadHostPortState raw, st;
        padhost_state_neutral(&raw);
        raw.lx = 128 + 20; raw.rx = 128 + 20;           /* ~16 % */
        AcquireSRWLockExclusive(&s_snap_lock);
        s_snap_owner[6] = 424242;
        ReleaseSRWLockExclusive(&s_snap_lock);
        ph_publish(6, 424242, &raw, PADHOST_KIND_XINPUT, PADHOST_BUS_OTHER, 0x045E, 0x02EA);
        padhost_get(6, &st);
        CHECK(st.lx == 128 && st.rx == 128, "XInput: 16 %% is inside 24 %% (%u %u)", st.lx, st.rx);
        raw.lx = 128 + 40;                               /* ~31 % */
        ph_publish(6, 424242, &raw, PADHOST_KIND_XINPUT, PADHOST_BUS_OTHER, 0x045E, 0x02EA);
        padhost_get(6, &st);
        CHECK(st.lx > 128 && st.lx < 128 + 20, "XInput: 31 %% -> rescaled from 24 %% (%u)", st.lx);
        raw.lx = 128 + 20;
        ph_publish(6, 424242, &raw, PADHOST_KIND_DUALSENSE, PADHOST_BUS_USB, 0x054C, 0x0CE6);
        padhost_get(6, &st);
        CHECK(st.lx > 128 && st.rx > 128, "DualSense: 16 %% is outside 8 %% (%u %u)", st.lx, st.rx);
        padhost_config_set("deadzone_right", "30");
        ph_publish(6, 424242, &raw, PADHOST_KIND_DUALSENSE, PADHOST_BUS_USB, 0x054C, 0x0CE6);
        padhost_get(6, &st);
        CHECK(st.lx > 128 && st.rx == 128, "deadzone_right=30 for every kind, left still by kind (%u %u)", st.lx, st.rx);
        padhost_config_set("deadzone", "8");
        ph_publish(6, 424242, &raw, PADHOST_KIND_XINPUT, PADHOST_BUS_OTHER, 0x045E, 0x02EA);
        padhost_get(6, &st);
        CHECK(st.lx > 128 && st.rx > 128, "deadzone=8: XInput too (%u %u)", st.lx, st.rx);
        ph_snap_set(6, 0, 0, PADHOST_KIND_NONE, PADHOST_BUS_OTHER, 0, 0);
        padhost_config_set("deadzone", "0");
    }

    /* startup: devices opened while the hold is on get ports by rank, not by
     * the order they opened in -- a joystick opened first still ends up last */
    InterlockedExchange(&s_hold_ports, 1);
    int j = vprep(&stub_drv, "joy", 0x04);
    int g = vprep(&stub_drv, "pad", 0x05);
    int s = vprep(&stub_ds_drv, "ds", 0x05);
    CHECK(j > 0 && g > 0 && s > 0, "three devices");
    CHECK(padhost_virtual_port(j) < 0 && padhost_virtual_port(g) < 0 && padhost_virtual_port(s) < 0,
          "held: no ports yet (%d %d %d)", padhost_virtual_port(j), padhost_virtual_port(g), padhost_virtual_port(s));
    unsigned gen = padhost_generation();
    ph_release_held_ports();
    CHECK(!s_hold_ports, "hold released");
    CHECK(padhost_virtual_port(s) == 0 && padhost_virtual_port(g) == 1 && padhost_virtual_port(j) == 2,
          "by rank: DualSense 0, HID gamepad 1, joystick 2 (%d %d %d)", padhost_virtual_port(s),
          padhost_virtual_port(g), padhost_virtual_port(j));
    CHECK(padhost_generation() != gen, "generation bumped");
    padhost_virtual_detach(j);
    padhost_virtual_detach(g);
    padhost_virtual_detach(s);
    CHECK(wait_state(0, 0, 1000) && wait_state(1, 0, 1000) && wait_state(2, 0, 1000), "all released");

    /* after startup: a joystick that came first keeps port 0, and the gamepad
     * that arrives later is told why it is not player 1 */
    j = vprep(&stub_drv, "joy2", 0x04);
    s = vprep(&stub_ds_drv, "ds2", 0x05);
    CHECK(padhost_virtual_port(j) == 0 && padhost_virtual_port(s) == 1, "hotplug order kept (%d %d)",
          padhost_virtual_port(j), padhost_virtual_port(s));
    {
        char note[400] = "";
        AcquireSRWLockExclusive(&s_lock);
        int has = ph_port0_note(1, 0, note, sizeof note);
        int none = ph_port0_note(1, 2, note + 399, 1);     /* another joystick: no note */
        int zero = ph_port0_note(0, 0, note + 399, 1);
        ReleaseSRWLockExclusive(&s_lock);
        CHECK(has && strstr(note, "map.044F:B10A = ignore") != NULL, "note: %s", note);
        CHECK(!none && !zero, "no note for a joystick, or for port 0");
    }
    padhost_virtual_detach(j);
    padhost_virtual_detach(s);
    wait_state(0, 0, 1000);
    wait_state(1, 0, 1000);

    /* the retry backoff: 5 quick ones, then a game controller another program
     * holds every 30 s; repeats do not reprint the list */
    {
        const char* kp = "\\\\?\\hid#padhost-test-noaccess";
        for (int i = 1; i <= 7; i++) {
            InterlockedExchange(&s_list_dirty, 0);
            ULONGLONG now = GetTickCount64();
            ph_known_note(kp, KN_NOACCESS, "in use (exclusive)", PADHOST_BUS_USB, 0x054C, 0x09CC, 1, 5, "DS4",
                          ERROR_SHARING_VIOLATION);
            int found;
            PhKnown k = ph_known_copy(kp, &found);
            CHECK(found && k.tries == i, "try %d: %d", i, k.tries);
            if (i <= 5) CHECK(k.retry_at > now && k.retry_at <= now + 10050, "try %d: quick retry", i);
            else        CHECK(k.retry_at >= now + 29000 && k.retry_at <= now + 30050, "try %d: every 30 s (%llu)",
                              i, k.retry_at - now);
            CHECK(s_list_dirty == (i == 1), "try %d: list reprinted only the first time (%ld)", i, s_list_dirty);
        }
        const char* np = "\\\\?\\hid#padhost-test-notready";
        for (int i = 1; i <= 6; i++)
            ph_known_note(np, KN_NOACCESS, "not ready", PADHOST_BUS_OTHER, 0, 0, 0, 0, NULL, 5);
        int found;
        PhKnown k = ph_known_copy(np, &found);
        CHECK(found && k.retry_at == 0, "an unknown collection stops being retried");
        const char* fp = "\\\\?\\hid#padhost-test-failed";
        for (int i = 1; i <= 6; i++)
            ph_known_note(fp, KN_FAILED, "open failed", PADHOST_BUS_USB, 0x1234, 0x9999, 1, 5, "x", 31);
        k = ph_known_copy(fp, &found);
        CHECK(found && k.retry_at == 0, "a failing device waits for a replug");
        known_drop("padhost-test-");
    }

    /* query-remove: the device lets go (motors off, port freed, handle closed)
     * before the callback returns, and its path is left alone for a while */
    {
        HANDLE srv;
        const char* qp = "\\\\?\\hid#vid_1234&pid_9999#padhost-test-q#{4d1e55b2-f16f-11cf-88cb-001111000030}";
        PhDev* q = pipe_device_drv(&stub_drv, "\\\\.\\pipe\\padhost_test_q", &srv, qp);
        CHECK(q != NULL && wait_state(0, 1, 1000), "pipe device on port 0");
        unsigned char m[64];
        pipe_read_msg(srv, m, sizeof m, 1000);          /* its LED output */
        padhost_set_actuator(0, 1, 90);
        int n = pipe_read_msg(srv, m, sizeof m, 1000);
        CHECK(n == 4 && m[1] == 1 && m[2] == 90, "rumbling");
        /* s_lock held shared: the device thread lets go of the handle before it
         * needs the lock to finish, and the reaper cannot free q meanwhile */
        AcquireSRWLockShared(&s_lock);
        ULONGLONG t0 = GetTickCount64();
        DWORD r = ph_cm_handle_callback(NULL, q, CM_NOTIFY_ACTION_DEVICEQUERYREMOVE, NULL, 0);
        ULONGLONG took = GetTickCount64() - t0;
        int closed = q->pub.handle == NULL;
        ReleaseSRWLockShared(&s_lock);
        CHECK(r == ERROR_SUCCESS && took < 1000, "callback returns promptly (%llu ms), never vetoes", took);
        CHECK(closed, "the handle is closed when the callback returns");
        n = pipe_read_msg(srv, m, sizeof m, 500);
        CHECK(n == 4 && m[1] == 0 && m[2] == 0 && m[3] == 0xFF, "close(): motors off first (%d)", n);
        DWORD avail = 0;
        BOOL peek = PeekNamedPipe(srv, NULL, 0, NULL, &avail, NULL);
        CHECK(!peek && GetLastError() == ERROR_BROKEN_PIPE, "handle closed when the callback returned");
        CHECK(wait_state(0, 0, 1000), "port released");
        int found = 0;
        PhKnown k;
        ULONGLONG end = GetTickCount64() + 2000;
        do { k = ph_known_copy(qp, &found); if (!found) Sleep(5); } while (!found && GetTickCount64() < end);
        CHECK(found && k.status == KN_NOACCESS && !strcmp(k.why, "being removed") &&
              k.retry_at > t0 + 1500 && k.retry_at <= GetTickCount64() + PH_QREMOVE_HOLD_MS,
              "held off for %d ms (found %d, why %s)", PH_QREMOVE_HOLD_MS, found, k.why);
        CloseHandle(srv);
        known_drop("padhost-test-");
        /* QUERYREMOVEFAILED (someone else vetoed): only a rescan request */
        CHECK(ph_cm_handle_callback(NULL, NULL, CM_NOTIFY_ACTION_DEVICEQUERYREMOVEFAILED, NULL, 0) == ERROR_SUCCESS,
              "query-remove-failed");
    }

    /* a driver that declines a device: listed as not used, never retried */
    {
        HANDLE srv;
        const char* dp = "\\\\?\\hid#vid_1234&pid_9999#padhost-test-decl#{4d1e55b2-f16f-11cf-88cb-001111000030}";
        PhDev* q = pipe_device_drv(&decl_drv, "\\\\.\\pipe\\padhost_test_decl", &srv, dp);
        CHECK(q != NULL, "declining pipe device");
        int found = 0;
        PhKnown k;
        ULONGLONG end = GetTickCount64() + 2000;
        do { k = ph_known_copy(dp, &found); if (!found) Sleep(5); } while (!found && GetTickCount64() < end);
        CHECK(found && k.status == KN_UNCLAIMED && k.retry_at == 0 && !strcmp(k.why, "declined by decline"),
              "declined: %s, retry %llu", k.why, k.retry_at);
        CHECK(connected_ports() == 0, "no port");
        CloseHandle(srv);
        known_drop("padhost-test-");
    }
}

/* ---------------------------------------------------------------------------
 * Virtual duplicates (prefer_physical)
 *
 * A fake XInput with four slots: s_vx says which are plugged in, their
 * VID/PID (XInputGetCapabilitiesEx) and what their device tree would say
 * (s_x.classify stands in for ph_xusb_map's LED match); stub HID pads, some
 * marked as on a virtual bus (d->vsrc, which ph_probe sets from the device's
 * ancestry). HID scanning stays off (backends = xinput, and XInput is the
 * fake): nothing on this machine is opened. Ports' remembered owners are
 * cleared between the cases, so each starts like a fresh session.
 * -----------------------------------------------------------------------*/
static struct { int present, vsrc; u16 vid, pid; } s_vx[PH_XSLOTS];
static DWORD WINAPI vx_get(DWORD i, XINPUT_STATE* st)
{
    if (i >= PH_XSLOTS || !s_vx[i].present) return ERROR_DEVICE_NOT_CONNECTED;
    memset(st, 0, sizeof *st);
    st->dwPacketNumber = 1;
    return ERROR_SUCCESS;
}
static DWORD WINAPI vx_set(DWORD i, XINPUT_VIBRATION* v) { (void)i; (void)v; return ERROR_SUCCESS; }
static DWORD WINAPI vx_caps(DWORD a, DWORD i, DWORD b, PhXCapsEx* c)
{
    (void)a; (void)b;
    if (i >= PH_XSLOTS || !s_vx[i].present) return ERROR_DEVICE_NOT_CONNECTED;
    memset(c, 0, sizeof *c);
    c->vid = s_vx[i].vid; c->pid = s_vx[i].pid;
    return ERROR_SUCCESS;
}
static int vx_classify(int slot, u16 vid, u16 pid, int* known)
{
    (void)vid; (void)pid;
    *known = 1;
    return s_vx[slot].vsrc;
}
static void vx_plug(int slot, int vsrc, u16 vid, u16 pid)
{
    s_vx[slot].present = 1; s_vx[slot].vsrc = vsrc; s_vx[slot].vid = vid; s_vx[slot].pid = pid;
    InterlockedExchange(&s_x.probe_now, 1);
    ph_xinput_poll(GetTickCount64());
}
static void vx_unplug(int slot)
{
    s_vx[slot].present = 0;
    InterlockedExchange(&s_x.probe_now, 1);
    ph_xinput_poll(GetTickCount64());
}
static const PadHostDriver stub_ds4_drv = { "stub-ds4", PADHOST_KIND_DS4, stub_match, stub_open, stub_parse, stub_build, stub_close };
/* A stub pad; vsrc != 0: on a remapper's virtual bus. */
static int vdev(const PadHostDriver* drv, u16 vid, u16 pid, const char* serial, int vsrc)
{
    int id = padhost_virtual_prepare(drv, PADHOST_BUS_USB, vid, pid, serial, 64, 64);
    if (id < 0) return -1;
    PhDev* d = ph_virt_get(id);
    if (d) d->vsrc = vsrc;
    return padhost_virtual_start(id) == 0 ? id : -1;
}
static int dev_hidden(int id)
{
    PhDev* d = ph_virt_get(id);
    return d ? (int)d->hidden : -1;
}
static void ports_forget(void)
{
    AcquireSRWLockExclusive(&s_lock);
    for (int p = 0; p < PADHOST_MAX_PORTS; p++) s_port[p].last_ident[0] = 0;
    ReleaseSRWLockExclusive(&s_lock);
}
static void dup_reeval(void)
{
    AcquireSRWLockExclusive(&s_lock);
    ph_dup_reeval();
    ReleaseSRWLockExclusive(&s_lock);
}
#define WAIT_FOR(cond, ms) do { ULONGLONG e_ = GetTickCount64() + (ms); \
                                while (!(cond) && GetTickCount64() < e_) Sleep(1); } while (0)

static void test_virtual_dups(void)
{
    printf("-- virtual duplicates (prefer_physical)\n");

    /* The ancestry rules, on a test PC's real chains (DS4Windows 3.3.3 on
     * ViGEmBus; _evidence/pnp_chains.txt), lower case as ph_vsrc_of passes them. */
    CHECK(ph_vsrc_step(0, "usb\\vid_045e&pid_028e\\01", "usb\\vid_045e&pid_028e", "xusb22") == -1,
          "the virtual X360's XUSB device itself: undecided");
    CHECK(ph_vsrc_step(1, "root\\system\\0001", "nefarius\\vigembus\\gen1", "vigembus") == PH_VSRC_VIGEM,
          "its parent, the ViGEm bus");
    CHECK(ph_vsrc_step(1, "root\\system\\0001", "", "vigembus") == PH_VSRC_VIGEM, "the ViGEm bus by its service");
    CHECK(ph_vsrc_step(1, "root\\scpvbus\\0000", "root\\scpvbus", "scpvbus") == PH_VSRC_SCP, "SCP's bus");
    CHECK(ph_vsrc_step(0, "hid\\vid_28de&pid_11ff&ig_00\\1&2&0&0000", "hid\\vid_28de&pid_11ff&ig_00", "") ==
          PH_VSRC_STEAM, "Steam's virtual gamepad ids");
    CHECK(ph_vsrc_step(0, "hid\\vid_054c&pid_0ce6&mi_03\\a&21a1713&0&0000",
                       "hid\\vid_054c&pid_0ce6&rev_0100&mi_03|hid\\vid_054c&pid_0ce6&mi_03", "") == -1 &&
          ph_vsrc_step(1, "usb\\vid_054c&pid_0ce6&mi_03\\9&10db2f99&0&0003", "usb\\vid_054c&pid_0ce6&mi_03",
                       "hidusb") == -1 &&
          ph_vsrc_step(2, "usb\\vid_054c&pid_0ce6\\8&6c00884&0&11", "usb\\vid_054c&pid_0ce6", "usbccgp") == -1 &&
          ph_vsrc_step(3, "usb\\root_hub30\\7&360c8ead&0&0", "usb\\root_hub30", "usbhub3") == PH_VSRC_NONE,
          "the DualSense on USB: physical at its root hub");
    CHECK(ph_vsrc_step(2, "bthenum\\{00001124-0000-1000-8000-00805f9b34fb}_vid&0002054c_pid&0ce6\\8&1", "", "hidbth") ==
          PH_VSRC_NONE && ph_vsrc_step(2, "bthledevice\\{00001812}\\8&2", "", "") == PH_VSRC_NONE,
          "a Bluetooth radio: physical");
    CHECK(ph_vsrc_step(0, "root\\vid_1234&pid_bead\\0000", "root\\vid_1234&pid_bead", "vjoy") == -1 &&
          ph_vsrc_step(1, "htree\\root\\0", "", "") == PH_VSRC_NONE,
          "a root-enumerated device itself (vJoy) is not a remapper's copy");
    CHECK(ph_vsrc_step(2, "root\\system\\0003", "some\\virtualbus", "vbus") == PH_VSRC_SOFTBUS,
          "a pad below a software bus");
    CHECK(ph_led_slot(6) == 0 && ph_led_slot(7) == 1 && ph_led_slot(9) == 3 && ph_led_slot(2) == 0 &&
          ph_led_slot(5) == 3 && ph_led_slot(0) == -1 && ph_led_slot(1) == -1 && ph_led_slot(10) == -1 &&
          ph_led_slot(14) == -1, "XUSB LED state -> XInput player slot");

    PFN_XGetState og = s_x.get;
    PFN_XSetState os = s_x.set;
    PFN_XGetBattery ob = s_x.batt;
    PFN_XGetCapsEx oc = s_x.caps_ex;
    LONG oe = s_cfg.enabled, obk = s_cfg.backends;
    s_x.get = vx_get; s_x.set = vx_set; s_x.batt = NULL; s_x.caps_ex = vx_caps; s_x.classify = vx_classify;
    InterlockedExchange(&s_cfg.enabled, 1);
    InterlockedExchange(&s_cfg.backends, 1L << PADHOST_KIND_XINPUT);
    InterlockedExchange(&s_cfg.prefer_physical, 1);
    memset(s_vx, 0, sizeof s_vx);
    ports_forget();
    char who[96];
    PadHostDeviceInfo info[16];

    /* 1. Startup with DS4Windows running (a test PC on 2026-10-20): its virtual
     * Xbox 360 pad on XInput next to the DualSense it reads. The copy used to
     * take port 0 (XInput pads first); now the DualSense is player 1 and the
     * copy is hidden. */
    InterlockedExchange(&s_hold_virtual, 1);       /* padhost_init's first scan */
    InterlockedExchange(&s_hold_ports, 1);
    vx_plug(0, PH_VSRC_VIGEM, 0x045E, 0x028E);
    CHECK(s_x.slot[0].connected && s_x.slot[0].vsrc == PH_VSRC_VIGEM && s_x.slot[0].port < 0,
          "the virtual pad waits for the physical ones (port %d)", s_x.slot[0].port);
    int ds = vdev(&stub_ds_drv, 0x054C, 0x0CE6, "ds-a", 0);
    ph_release_held_ports();
    CHECK(!s_hold_virtual && !s_hold_ports, "holds released");
    CHECK(padhost_virtual_port(ds) == 0, "DualSense on port 0 (%d)", padhost_virtual_port(ds));
    CHECK(s_x.slot[0].hidden && s_x.slot[0].port < 0, "the ViGEm copy hidden (hidden %d port %d)",
          s_x.slot[0].hidden, s_x.slot[0].port);
    CHECK(connected_ports() == 1, "one controller, one port (%d)", connected_ports());
    CHECK(padhost_port_describe(0, who, (int)sizeof who) == 1 && strstr(who, "stub-ds") && strstr(who, "(USB)") &&
          !strstr(who, "virtual Xbox"), "player 1: %s", who);
    {
        int n = padhost_enum_devices(info, 16), seen = 0;
        for (int i = 0; i < n && i < 16; i++)
            if (!strcmp(info[i].path, "xinput#0")) {
                seen = 1;
                CHECK(info[i].hidden && info[i].port < 0 && !strcmp(info[i].virt, "ViGEm bus"),
                      "listed as hidden, virtual \"%s\"", info[i].virt);
            }
        CHECK(seen, "the hidden copy is still listed");
    }

    /* 2. DS4Windows stops: its pad goes, nothing moves. */
    unsigned gen = padhost_generation();
    vx_unplug(0);
    CHECK(!s_x.slot[0].connected && padhost_virtual_port(ds) == 0 && padhost_generation() == gen,
          "copy gone, DualSense still port 0, no port change");

    /* 3. DS4Windows started while the game runs: hidden at once. */
    vx_plug(0, PH_VSRC_VIGEM, 0x045E, 0x028E);
    CHECK(s_x.slot[0].connected && s_x.slot[0].hidden && s_x.slot[0].port < 0 && padhost_virtual_port(ds) == 0 &&
          padhost_generation() == gen, "a copy that arrives later: hidden, no port change (port %d)", s_x.slot[0].port);

    /* 4. The DualSense unplugged (or hidden by HidHide) while DS4Windows still
     * feeds its copy: the copy takes over port 0. */
    padhost_virtual_detach(ds);
    CHECK(s_x.slot[0].port == 0 && !s_x.slot[0].hidden, "standby copy takes port 0 (port %d hidden %d)",
          s_x.slot[0].port, s_x.slot[0].hidden);
    CHECK(padhost_port_describe(0, who, (int)sizeof who) == 1 && !strcmp(who, "virtual Xbox controller (ViGEm bus)"),
          "player 1: %s", who);

    /* 5. Replugged: DS4Windows' copy is on port 0 already (it can be quicker
     * than our open); the DualSense opens on port 1, then takes port 0 over. */
    ds = vdev(&stub_ds_drv, 0x054C, 0x0CE6, "ds-a", 0);
    WAIT_FOR(padhost_virtual_port(ds) == 0 && s_x.slot[0].hidden, 1000);
    CHECK(padhost_virtual_port(ds) == 0 && s_x.slot[0].hidden && s_x.slot[0].port < 0,
          "replug: DualSense back on port 0 (%d), copy hidden (%d)", padhost_virtual_port(ds), s_x.slot[0].hidden);
    CHECK(wait_state(1, 0, 500) && connected_ports() == 1, "port 1 empty again");

    /* 6. prefer_physical switched at run time. */
    InterlockedExchange(&s_cfg.prefer_physical, 0);
    dup_reeval();
    CHECK(!s_x.slot[0].hidden && s_x.slot[0].port == 1 && padhost_virtual_port(ds) == 0,
          "prefer_physical=0: the copy is an ordinary pad (port %d)", s_x.slot[0].port);
    InterlockedExchange(&s_cfg.prefer_physical, 1);
    dup_reeval();
    CHECK(s_x.slot[0].hidden && s_x.slot[0].port < 0 && ph_port_free(1), "prefer_physical=1 again: hidden");
    vx_unplug(0);
    padhost_virtual_detach(ds);
    CHECK(connected_ports() == 0, "clean");
    ports_forget();

    /* 7. A real Xbox pad next to a DualSense: not on any virtual bus, so both
     * keep a port -- and DS4Windows' copy of the DualSense is still hidden. */
    InterlockedExchange(&s_hold_virtual, 1);
    InterlockedExchange(&s_hold_ports, 1);
    vx_plug(0, PH_VSRC_NONE, 0x045E, 0x0B12);
    ds = vdev(&stub_ds_drv, 0x054C, 0x0CE6, "ds-b", 0);
    ph_release_held_ports();
    CHECK(s_x.slot[0].port == 0 && !s_x.slot[0].hidden && padhost_virtual_port(ds) == 1,
          "Xbox port 0 (XInput first, %d), DualSense port 1 (%d)", s_x.slot[0].port, padhost_virtual_port(ds));
    CHECK(padhost_port_describe(0, who, (int)sizeof who) == 1 && strstr(who, "Xbox controller (XInput") == who,
          "player 1: %s", who);
    vx_plug(1, PH_VSRC_VIGEM, 0x045E, 0x028E);
    CHECK(s_x.slot[1].hidden && s_x.slot[1].port < 0 && s_x.slot[0].port == 0 && padhost_virtual_port(ds) == 1,
          "DS4Windows' copy of the DualSense hidden; the two real pads keep 0 and 1");
    CHECK(connected_ports() == 2, "two controllers, two ports");
    vx_unplug(1);
    vx_unplug(0);
    padhost_virtual_detach(ds);
    CHECK(connected_ports() == 0, "clean");
    ports_forget();

    /* 8. Steam Input: Valve's virtual pads (28DE), which may copy an Xbox pad
     * as well as a PlayStation one. */
    vx_plug(0, PH_VSRC_NONE, 0x045E, 0x0B12);
    vx_plug(1, PH_VSRC_NONE, 0x28DE, 0x11FF);          /* the VID alone says Steam */
    CHECK(s_x.slot[0].port == 0 && s_x.slot[1].vsrc == PH_VSRC_STEAM && s_x.slot[1].hidden && s_x.slot[1].port < 0,
          "Steam's copy of the Xbox pad hidden (vsrc %d hidden %d port %d)", s_x.slot[1].vsrc, s_x.slot[1].hidden,
          s_x.slot[1].port);
    ds = vdev(&stub_ds_drv, 0x054C, 0x0CE6, "ds-c", 0);
    WAIT_FOR(padhost_virtual_port(ds) == 1, 1000);
    vx_plug(2, PH_VSRC_NONE, 0x28DE, 0x11FF);
    CHECK(padhost_virtual_port(ds) == 1 && s_x.slot[2].hidden && s_x.slot[2].port < 0,
          "Steam's copy of the DualSense hidden too");
    vx_plug(3, PH_VSRC_NONE, 0x28DE, 0x11FF);
    CHECK(!s_x.slot[3].hidden && s_x.slot[3].port == 2,
          "a third Steam pad, with nothing left to copy, is an ordinary pad (port %d)", s_x.slot[3].port);
    CHECK(connected_ports() == 3, "three ports (%d)", connected_ports());
    for (int i = 3; i >= 0; i--) vx_unplug(i);
    padhost_virtual_detach(ds);
    CHECK(connected_ports() == 0, "clean");
    ports_forget();

    /* 9. DS4Windows' DUALSHOCK 4 output mode: the copy is a HID pad on the
     * ViGEm bus that our own DS4 driver opens. */
    ds = vdev(&stub_ds_drv, 0x054C, 0x0CE6, "ds-d", 0);
    WAIT_FOR(padhost_virtual_port(ds) == 0, 1000);
    int v4 = vdev(&stub_ds4_drv, 0x054C, 0x05C4, "vds4", PH_VSRC_VIGEM);
    WAIT_FOR(dev_hidden(v4) == 1, 1000);
    CHECK(v4 > 0 && dev_hidden(v4) == 1 && padhost_virtual_port(v4) < 0 && padhost_virtual_port(ds) == 0,
          "virtual DS4 hidden (hidden %d port %d)", dev_hidden(v4), padhost_virtual_port(v4));
    padhost_virtual_detach(ds);
    WAIT_FOR(padhost_virtual_port(v4) == 0, 1000);
    CHECK(padhost_virtual_port(v4) == 0 && dev_hidden(v4) == 0, "and takes over when the DualSense goes (%d)",
          padhost_virtual_port(v4));
    CHECK(padhost_port_describe(0, who, (int)sizeof who) == 1 && strstr(who, "virtual ") == who && strstr(who, "ViGEm"),
          "player 1: %s", who);
    padhost_virtual_detach(v4);
    CHECK(connected_ports() == 0, "clean");
    ports_forget();

    /* 10. Two DualSenses, one copy (the other pad's copy hidden from us, or
     * DS4Windows mapping one pad only): one hidden, the rest are pads. */
    int da = vdev(&stub_ds_drv, 0x054C, 0x0CE6, "ds-e", 0);
    int db = vdev(&stub_ds_drv, 0x054C, 0x0CE6, "ds-f", 0);
    WAIT_FOR(padhost_virtual_port(da) >= 0 && padhost_virtual_port(db) >= 0, 1000);
    vx_plug(0, PH_VSRC_VIGEM, 0x045E, 0x028E);
    vx_plug(1, PH_VSRC_VIGEM, 0x045E, 0x028E);
    vx_plug(2, PH_VSRC_VIGEM, 0x045E, 0x028E);
    CHECK(s_x.slot[0].hidden && s_x.slot[1].hidden && !s_x.slot[2].hidden && s_x.slot[2].port == 2,
          "as many copies hidden as there are physical pads (%d %d %d, port %d)", s_x.slot[0].hidden,
          s_x.slot[1].hidden, s_x.slot[2].hidden, s_x.slot[2].port);
    padhost_virtual_detach(db);
    CHECK(!s_x.slot[1].hidden && s_x.slot[1].port == 1 && s_x.slot[0].hidden,
          "one physical pad left: one copy takes the port it freed (port %d)", s_x.slot[1].port);
    for (int i = 2; i >= 0; i--) vx_unplug(i);
    padhost_virtual_detach(da);
    CHECK(connected_ports() == 0, "clean");
    ports_forget();

    /* 11. prefer_physical = 0 from the start: exactly the old order (padhost_init
     * holds nothing back for it) -- the copy is player 1. */
    InterlockedExchange(&s_cfg.prefer_physical, 0);
    InterlockedExchange(&s_hold_virtual, s_cfg.prefer_physical ? 1 : 0);
    InterlockedExchange(&s_hold_ports, 1);
    vx_plug(0, PH_VSRC_VIGEM, 0x045E, 0x028E);
    CHECK(s_x.slot[0].port == 0, "prefer_physical=0: the copy gets port 0 at connect (%d)", s_x.slot[0].port);
    ds = vdev(&stub_ds_drv, 0x054C, 0x0CE6, "ds-g", 0);
    ph_release_held_ports();
    CHECK(s_x.slot[0].port == 0 && !s_x.slot[0].hidden && padhost_virtual_port(ds) == 1,
          "old order: XInput copy 0, DualSense 1 (%d %d)", s_x.slot[0].port, padhost_virtual_port(ds));
    vx_unplug(0);
    padhost_virtual_detach(ds);
    CHECK(connected_ports() == 0, "clean");
    ports_forget();

    InterlockedExchange(&s_cfg.prefer_physical, 1);
    InterlockedExchange(&s_cfg.backends, obk);
    InterlockedExchange(&s_cfg.enabled, oe);
    s_x.get = og; s_x.set = os; s_x.batt = ob; s_x.caps_ex = oc; s_x.classify = NULL;
}

static volatile LONG s_stop_reader, s_torn, s_reads;
static int s_reader_port;

static DWORD WINAPI reader(LPVOID unused)
{
    (void)unused;
    PadHostPortState st;
    while (!s_stop_reader) {
        if (padhost_get(s_reader_port, &st)) {
            if (!(st.lx == st.ly && st.ly == st.rx && st.rx == st.ry && st.press[0] == st.lx)) InterlockedIncrement(&s_torn);
            InterlockedIncrement(&s_reads);
        }
    }
    return 0;
}

static void test_concurrency(void)
{
    printf("-- snapshot consistency under load\n");
    int a = attach("T", 0, 0);
    s_reader_port = padhost_virtual_port(a);
    unsigned char r[64];
    report(r, 0, 0, 0, 0, 0, 50);
    padhost_virtual_feed(a, r, 64);
    HANDLE th[3];
    for (int i = 0; i < 3; i++) th[i] = CreateThread(NULL, 0, reader, NULL, 0, NULL);
    for (int k = 0; k < 3000; k++) {
        u8 v = (u8)(k * 7);
        report(r, (u16)k, v, v, v, v, 50);
        r[18] = v;
        padhost_virtual_feed(a, r, 64);
    }
    InterlockedExchange(&s_stop_reader, 1);
    WaitForMultipleObjects(3, th, TRUE, 5000);
    for (int i = 0; i < 3; i++) CloseHandle(th[i]);
    CHECK(s_torn == 0, "%ld torn snapshots in %ld reads", s_torn, s_reads);
    printf("    %ld snapshot reads by 3 threads during 3000 reports\n", s_reads);

    LARGE_INTEGER f, t0, t1;
    PadHostPortState st;
    QueryPerformanceFrequency(&f);
    QueryPerformanceCounter(&t0);
    for (int i = 0; i < 1000000; i++) padhost_get(s_reader_port, &st);
    QueryPerformanceCounter(&t1);
    double ns = (double)(t1.QuadPart - t0.QuadPart) * 1e9 / (double)f.QuadPart / 1e6;
    printf("    padhost_get: %.1f ns per call\n", ns);
    CHECK(ns < 2000, "padhost_get is cheap (%.1f ns)", ns);
    padhost_virtual_detach(a);
}

static void test_shutdown(void)
{
    printf("-- shutdown and re-init\n");
    unsigned char last[4];
    int a = attach("Z", 0, 0);
    int p = padhost_virtual_port(a);
    wait_outputs(a, 1, 500, last);
    padhost_set_actuator(p, 1, 128);
    wait_outputs(a, 2, 500, last);
    LONG closes = s_close_calls;
    padhost_shutdown();
    CHECK(s_close_calls == closes + 1, "close() ran on shutdown");
    CHECK(s_close_out[0] == 5 && s_close_out[1] == 0 && s_close_out[2] == 0 && s_close_out[3] == 0xFF, "motors off");
    PadHostPortState st;
    CHECK(padhost_get(p, &st) == 0, "nothing connected after shutdown");
    padhost_set_actuator(p, 1, 1);           /* harmless after shutdown */
    padhost_shutdown();                       /* idempotent */
    padhost_init();
    int b = attach("Z", 0, 0);
    CHECK(b > 0 && padhost_virtual_port(b) == 0, "works again after re-init");
    padhost_virtual_detach(b);
}

/* ---------------------------------------------------------------------------
 * child processes: exit paths and environment precedence
 * -----------------------------------------------------------------------*/

static int child_exit(const char* marker, const char* mode)
{
    snprintf(s_marker, sizeof s_marker, "%s", marker);
    s_main_tid = GetCurrentThreadId();
    padhost_config_set("controllers", "0");
    padhost_init();
    int a = attach("X", 0, 0);
    unsigned char last[4];
    padhost_set_actuator(padhost_virtual_port(a), 1, 255);
    wait_outputs(a, 2, 1000, last);
    if (!strcmp(mode, "exitprocess")) ExitProcess(0);       /* the window close button's path */
    exit(0);                                                /* atexit path */
}

/* --hw: a driver for the real DualSense that only READS (feature 0x20, the
 * firmware info) and never writes: close() reads the feature again and records
 * which thread it ran on and what it got, so the exit paths are checked with a
 * real HID handle whose reader thread was killed mid-read. */
static int  run_child(const char* args, const char* env_block, DWORD* code);
static void read_marker(const char* path, char* out, int n);
static volatile LONG s_hw_reports;
static int hw_match(const PadHostDevice* d) { return d->vid == 0x054C && d->pid == 0x0CE6 ? 1000 : 0; }
static int hw_open(PadHostDevice* d)
{
    unsigned char f[64] = { 0x20 };
    return padhost_dev_get_feature(d, f, 64) == 64 ? 0 : -1;
}
static int hw_parse(PadHostDevice* d, const unsigned char* rep, int len, PadHostPortState* st)
{
    (void)d; (void)rep; (void)len; (void)st;
    InterlockedIncrement(&s_hw_reports);
    return 1;
}
static int hw_build(PadHostDevice* d, u8 s, u8 l, int port, unsigned char* out, int cap)
{
    (void)d; (void)s; (void)l; (void)port; (void)out; (void)cap;
    return 0;                      /* never an output report */
}
static void hw_close(PadHostDevice* d)
{
    unsigned char f[64] = { 0x20 };
    int n = padhost_dev_get_feature(d, f, 64);
    HANDLE h = CreateFileA(s_marker, GENERIC_WRITE, 0, NULL, CREATE_ALWAYS, 0, NULL);
    if (h != INVALID_HANDLE_VALUE) {
        char what[64];
        DWORD w;
        snprintf(what, sizeof what, "%s:%d", GetCurrentThreadId() == s_main_tid ? "close:caller" : "close:device", n);
        WriteFile(h, what, (DWORD)strlen(what), &w, NULL);
        CloseHandle(h);
    }
}
static const PadHostDriver hw_drv = { "hw-readonly", PADHOST_KIND_GENERIC, hw_match, hw_open, hw_parse, hw_build, hw_close };

static int child_hw(const char* marker, const char* mode)
{
    snprintf(s_marker, sizeof s_marker, "%s", marker);
    s_main_tid = GetCurrentThreadId();
    padhost_config_set("backends", "generic");     /* no XInput, only drivers of kind generic: ours */
    padhost_register_driver(&hw_drv);
    padhost_init();
    PadHostPortState st;
    ULONGLONG end = GetTickCount64() + 3000;
    while ((!padhost_get(0, &st) || s_hw_reports < 20) && GetTickCount64() < end) Sleep(5);
    if (!padhost_get(0, &st)) return 4;
    if (!strcmp(mode, "exitprocess")) ExitProcess(0);
    exit(0);
}

static void test_hw(void)
{
    printf("-- exit paths with the real DualSense (read-only driver)\n");
    char marker[MAX_PATH], got[64], args[MAX_PATH + 64];
    GetTempPathA(MAX_PATH, marker);
    strncat(marker, "padhost_hw_marker.txt", MAX_PATH - strlen(marker) - 1);
    const char* modes[2] = { "exitprocess", "exit" };
    const char* want[2] = { "close:caller:64", "close:device:64" };
    for (int i = 0; i < 2; i++) {
        DWORD code = 0;
        DeleteFileA(marker);
        snprintf(args, sizeof args, "--hw-child \"%s\" %s", marker, modes[i]);
        int r = run_child(args, NULL, &code);
        read_marker(marker, got, sizeof got);
        if (code == 4) { printf("    no DualSense on port 0: skipped\n"); return; }
        CHECK(r == 0 && !strcmp(got, want[i]), "%s: close() did HID I/O (%s, want %s)", modes[i], got, want[i]);
    }
    DeleteFileA(marker);
}

static int child_env(void)
{
    /* PAD_DEADZONE=0, PAD_PREFER_PHYSICAL=0 and PAD_HOST="rumble=50|backends=ds4" set by the parent */
    padhost_config_set("controllers", "0");
    int ok = 1;
    ok &= padhost_config_set("deadzone", "50") == 1;         /* accepted ... */
    ok &= s_cfg.dz_left == 0;                                /* ... but the environment wins */
    ok &= s_cfg.rumble_pct == 50;
    ok &= padhost_config_parse_text("[controller]\nrumble=100\n", 0, NULL) == 0 && s_cfg.rumble_pct == 50;
    ok &= (s_cfg.backends & (1L << PADHOST_KIND_DS4)) && !(s_cfg.backends & (1L << PADHOST_KIND_XINPUT));
    ok &= padhost_config_set("prefer_physical", "1") == 1 && s_cfg.prefer_physical == 0;
    printf("child env: dz %ld rumble %ld backends %lx prefer_physical %ld -> %s\n", s_cfg.dz_left, s_cfg.rumble_pct,
           s_cfg.backends, s_cfg.prefer_physical, ok ? "ok" : "WRONG");
    return ok ? 0 : 3;
}

static int run_child(const char* args, const char* env_block, DWORD* code)
{
    char exe[MAX_PATH], cmd[MAX_PATH * 2];
    GetModuleFileNameA(NULL, exe, MAX_PATH);
    snprintf(cmd, sizeof cmd, "\"%s\" %s", exe, args);
    STARTUPINFOA si;
    PROCESS_INFORMATION pi;
    memset(&si, 0, sizeof si);
    si.cb = sizeof si;
    if (!CreateProcessA(NULL, cmd, NULL, NULL, FALSE, 0, (LPVOID)(uintptr_t)env_block, NULL, &si, &pi)) return -1;
    DWORD w = WaitForSingleObject(pi.hProcess, 15000);
    GetExitCodeProcess(pi.hProcess, code);
    CloseHandle(pi.hProcess);
    CloseHandle(pi.hThread);
    return w == WAIT_OBJECT_0 ? 0 : -1;
}

static void read_marker(const char* path, char* out, int n)
{
    out[0] = 0;
    HANDLE h = CreateFileA(path, GENERIC_READ, FILE_SHARE_READ, NULL, OPEN_EXISTING, 0, NULL);
    if (h == INVALID_HANDLE_VALUE) return;
    DWORD r = 0;
    ReadFile(h, out, (DWORD)n - 1, &r, NULL);
    out[r] = 0;
    CloseHandle(h);
}

static void test_children(void)
{
    printf("-- exit paths (child processes)\n");
    char marker[MAX_PATH], got[64], args[MAX_PATH + 64];
    GetTempPathA(MAX_PATH, marker);
    strncat(marker, "padhost_exit_marker.txt", MAX_PATH - strlen(marker) - 1);
    DWORD code = 0;

    DeleteFileA(marker);
    snprintf(args, sizeof args, "--exit-child \"%s\" exitprocess", marker);
    int r = run_child(args, NULL, &code);
    read_marker(marker, got, sizeof got);
    CHECK(r == 0 && !strcmp(got, "close:caller"), "ExitProcess with a rumbling pad: close() from the TLS callback (%s)", got);

    DeleteFileA(marker);
    snprintf(args, sizeof args, "--exit-child \"%s\" exit", marker);
    r = run_child(args, NULL, &code);
    read_marker(marker, got, sizeof got);
    CHECK(r == 0 && !strcmp(got, "close:device"), "exit(): atexit shutdown, close() on the device thread (%s)", got);
    DeleteFileA(marker);

    /* environment block for the precedence test */
    char env[4096];
    size_t o = 0;
    const char* add[] = { "PAD_DEADZONE=0", "PAD_HOST=rumble=50|backends=ds4", "PAD_PREFER_PHYSICAL=0" };
    LPCH cur = GetEnvironmentStringsA();
    for (LPCH s = cur; *s; s += strlen(s) + 1) {
        if (!_strnicmp(s, "PAD_", 4)) continue;
        size_t l = strlen(s) + 1;
        if (o + l + 200 > sizeof env) break;
        memcpy(env + o, s, l);
        o += l;
    }
    FreeEnvironmentStringsA(cur);
    for (unsigned i = 0; i < sizeof add / sizeof add[0]; i++) { size_t l = strlen(add[i]) + 1; memcpy(env + o, add[i], l); o += l; }
    env[o] = 0;
    r = run_child("--env-child", env, &code);
    CHECK(r == 0 && code == 0, "environment beats input.ini / config_set (exit %lu)", (unsigned long)code);
}

int main(int argc, char** argv)
{
    if (argc >= 4 && !strcmp(argv[1], "--exit-child")) return child_exit(argv[2], argv[3]);
    if (argc >= 2 && !strcmp(argv[1], "--env-child")) return child_env();
    if (argc >= 4 && !strcmp(argv[1], "--hw-child")) return child_hw(argv[2], argv[3]);
    int hw = argc >= 2 && !strcmp(argv[1], "--hw");
    setvbuf(stdout, NULL, _IONBF, 0);
    s_main_tid = GetCurrentThreadId();

    test_pure();
    test_config();                         /* leaves controllers=0: no physical device is touched */
    padhost_init();
    test_ports();
    test_outputs();
    test_receiver();
    test_pipe_hid();
    test_out_set_report();
    test_review_fixes();
    test_virtual_dups();
    test_concurrency();
    test_shutdown();
    padhost_shutdown();
    test_children();
    if (hw) test_hw();

    printf("\n%d passed, %d failed\n", s_pass, s_fail);
    return s_fail ? 1 : 0;
}
