/*
 * cellPad.c (patched) on top of the real pad host (pad_host_win.c) and the
 * real drivers, driven through the guest-facing API exactly as a title calls
 * it: cellPadInit / SetPortSetting / GetInfo / GetInfo2 / PeriphGetInfo /
 * GetData / SetActDirect / End, with guest structures in a fake guest memory
 * (big-endian, through ppu_memory.h's vm_write*).
 *
 * Controllers are virtual devices (padhost_virtual_*): a DualSense on USB and
 * a DUALSHOCK 3 on its raw HID layout, fed synthesized input reports, their
 * output reports captured. PAD_NO_HOST=1 keeps every physical controller out
 * (the real DualSense on this machine is never opened), PAD_NO_KEYBOARD=1
 * keeps the keyboard out; PAD_CONFIG points at a test input.ini whose
 * [controller] section must reach the pad host (deadzone 0, touchpad =
 * START) while the keyboard parser skips it. Also: the system intercept (a
 * PS3 XMB / the options menu: INTERCEPTED flag, neutral ports, motors held
 * and replayed, buttons held at its end kept until released) and the
 * system's buttons (the PS button and the held L3 + R3 reach the menu's hook,
 * not the title). The window's notice box
 * (ss_ui_notify, runtime/savestate/ss_ui.c in the game) is replaced by a
 * recorder: once the window is up, player 1's controller is announced.
 *
 * Build and run (Windows, from external/ps3recomp):
 *   clang-cl /std:c17 /O2 /MD -D_CRT_SECURE_NO_WARNINGS -I include -I libs/input -I libs/system -I runtime/ppu
 *            libs/input/tests/test_cellpad_host.c libs/input/cellPad.c libs/input/pad_host_win.c
 *            libs/input/pad_hid_*.c libs/system/options.c /Fe:test_cellpad_host.exe
 * (libs/system/options.c: the settings store cellPad reads input.ini's
 * options.ini layer from; OPTIONS_CONFIG=none here.)
 */
#include "cellPad.h"
#include "pad_host.h"
#include "ppu_memory.h"

#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <windows.h>

s32 cellPadGetInfo(CellPadInfo2* info);   /* v1 entry point, not in cellPad.h */

/* --- what the runtime provides to ppu_memory.h's inline writers ---------- */
uint8_t* vm_base;
int      g_resv_store_active;
uint32_t g_ww_lo, g_ww_hi;
void ppu_resv_break_store(uint64_t ea) { (void)ea; }
int  spu_coh_is_reserved(uint32_t addr) { (void)addr; return 0; }
void spu_lockline_lock(void) {}
void spu_lockline_unlock(void) {}
void spu_coh_notify_write(uint32_t addr) { (void)addr; }
void spu_coh_ppu_atomic_note(uint32_t addr) { (void)addr; }
void ps3_ww_report_inline(uint32_t addr, uint64_t val, int width) { (void)addr; (void)val; (void)width; }

/* --- the window's notice box (ss_ui.c in the game): recorded ------------- */
static char g_notices[4096];
void ss_ui_notify(unsigned ms, const char* fmt, ...)
{
    char t[200];
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(t, sizeof t, fmt, ap);
    va_end(ap);
    printf("[ss-ui] notice (%u ms): %s\n", ms, t);
    size_t l = strlen(g_notices);
    snprintf(g_notices + l, sizeof g_notices - l, "%s\n", t);
}

static int g_fail, g_checks;
#define CHECK(c, ...) do { g_checks++; if (!(c)) { g_fail++; fprintf(stderr, "FAIL line %d: ", __LINE__); \
                           fprintf(stderr, __VA_ARGS__); fprintf(stderr, "\n"); } } while (0)

#define G_DATA   0x1000u
#define G_INFO2  0x2000u
#define G_ACT    0x3000u
#define G_INFO1  0x4000u
#define G_PERIPH 0x5000u

static unsigned be16(uint32_t a) { return (unsigned)(vm_base[a] << 8 | vm_base[a + 1]); }
static unsigned be32(uint32_t a) { return (unsigned)vm_base[a] << 24 | (unsigned)vm_base[a + 1] << 16 | (unsigned)vm_base[a + 2] << 8 | vm_base[a + 3]; }

typedef struct { int len; unsigned b[CELL_PAD_MAX_CODES]; } Data;

static Data get_data(u32 port)
{
    Data d;
    memset(vm_base + G_DATA, 0xEE, 4 + 2 * CELL_PAD_MAX_CODES);
    s32 rc = cellPadGetData(port, (CellPadData*)(uintptr_t)G_DATA);
    if (rc != 0) fprintf(stderr, "GetData(%u) = %d\n", port, rc);
    d.len = (int)be32(G_DATA);
    for (int i = 0; i < CELL_PAD_MAX_CODES; i++) d.b[i] = be16(G_DATA + 4 + 2u * (unsigned)i);
    return d;
}

static unsigned info2_status(int port) { return be32(G_INFO2 + 12 + 4u * (unsigned)port); }

static void info2(void)
{
    memset(vm_base + G_INFO2, 0xEE, sizeof(CellPadInfo2));
    CHECK(cellPadGetInfo2((CellPadInfo2*)(uintptr_t)G_INFO2) == 0, "GetInfo2");
}

/* GetTickCount64 granularity is ~15.6 ms: wait past the 4 ms poll gate. */
static void next_report(void) { Sleep(40); }


/* cellPad_host_set_system_hook: what reached it (polling thread) */
static volatile int g_hook_n, g_hook_port[8], g_hook_what[8];
static void sys_hook_rec(int port, int what)
{
    const int k = g_hook_n;
    if (k < 8) { g_hook_port[k] = port; g_hook_what[k] = what; }
    g_hook_n = k + 1;
}

/* Buttons held when an intercept ends are kept from the title until released:
 * release everything on both pads, then press the same again. */
static void release_and_press(int ds5, const unsigned char* rep, int ds3, const unsigned char* ds3_rep)
{
    unsigned char up[64], d3[49];
    memcpy(up, rep, sizeof up);
    up[8] = 0x08; up[9] = 0;                                     /* hat released, no buttons */
    memcpy(d3, ds3_rep, sizeof d3);
    d3[3] = 0; d3[24] = 0;
    g_checks++;
    if (padhost_virtual_feed(ds5, up, 64) || padhost_virtual_feed(ds3, d3, 49)) { g_fail++; fputs("FAIL: feed released\n", stderr); }
    next_report();
    get_data(0); get_data(1);
    g_checks++;
    if (padhost_virtual_feed(ds5, rep, 64) || padhost_virtual_feed(ds3, ds3_rep, 49)) { g_fail++; fputs("FAIL: feed pressed\n", stderr); }
    next_report();
}

static int last_out(int id, unsigned char* buf, int* count)
{
    memset(buf, 0, 1024);
    return padhost_virtual_last_output(id, buf, 1024, count);
}

int main(void)
{
    /* stdout -> file, so the log lines can be checked; echoed at the end. */
    char outpath[MAX_PATH], inipath[MAX_PATH];
    GetFullPathNameA("test_cellpad_host.stdout.txt", MAX_PATH, outpath, NULL);
    GetFullPathNameA("test_cellpad_host.ini", MAX_PATH, inipath, NULL);
    {
        FILE* f = fopen(inipath, "wb");
        fputs("# test input.ini\r\n[bindings]\r\nCross = Space\r\n\r\n[controller]\r\n"
              "deadzone = 0\r\ndualsense_touchpad = start   # touchpad click = START\r\n"
              "bogus_setting = 1\r\n\r\n[options]\r\nmerge_with_controller = 1\r\n", f);
        fclose(f);
    }
    char env[MAX_PATH + 16];
    snprintf(env, sizeof env, "PAD_CONFIG=%s", inipath);
    _putenv(env);
    _putenv("PAD_NO_HOST=1");
    _putenv("PAD_NO_KEYBOARD=1");
    _putenv("OPTIONS_CONFIG=none");     /* the settings store: no options.ini */
    _putenv("DISPLAY_CONFIG=none");
    if (!freopen(outpath, "w", stdout)) { fprintf(stderr, "freopen failed\n"); return 2; }

    vm_base = (uint8_t*)calloc(1, 0x10000);

    /* ---- init, no controller: port 0 is the virtual pad ---------------- */
    CHECK(cellPadInit(2) == 0, "cellPadInit");
    CHECK(cellPadSetPortSetting(0, CELL_PAD_SETTING_PRESS_ON | CELL_PAD_SETTING_SENSOR_ON) == 0, "SetPortSetting 0");
    CHECK(cellPadSetPortSetting(1, CELL_PAD_SETTING_PRESS_ON | CELL_PAD_SETTING_SENSOR_ON) == 0, "SetPortSetting 1");
    next_report();
    info2();
    CHECK(be32(G_INFO2 + 0) == 2, "max_connect %u", be32(G_INFO2));
    CHECK(be32(G_INFO2 + 4) == 1, "now_connect %u", be32(G_INFO2 + 4));
    CHECK(info2_status(0) == CELL_PAD_STATUS_CONNECTED, "virtual port 0 status %u", info2_status(0));
    CHECK(info2_status(1) == CELL_PAD_STATUS_DISCONNECTED, "port 1 status %u", info2_status(1));
    cellPad_host_window_created(NULL);     /* the game window is up: notices are seen */

    Data d = get_data(0);
    CHECK(d.len == CELL_PAD_LEN_CHANGE_SENSOR_ON, "len %d", d.len);
    CHECK(d.b[0] == 0 && d.b[1] == (0x70 | 14), "button[0..1] %X %X", d.b[0], d.b[1]);
    CHECK(d.b[2] == 0 && d.b[3] == 0, "no buttons %X %X", d.b[2], d.b[3]);
    CHECK(d.b[4] == 128 && d.b[5] == 128 && d.b[6] == 128 && d.b[7] == 128, "sticks centred");
    CHECK(d.b[20] == 512 && d.b[21] == 399 && d.b[22] == 512 && d.b[23] == 512,
          "neutral sensors %u %u %u %u", d.b[20], d.b[21], d.b[22], d.b[23]);
    d = get_data(0);
    CHECK(d.len == 0, "second read of the same report: len %d (one packet per report)", d.len);
    d = get_data(1);
    CHECK(d.len == 0, "empty port 1: len %d", d.len);

    /* ---- a DualSense on USB arrives: port 0 ---------------------------- */
    int ds5 = padhost_virtual_attach(&padhost_drv_dualsense, PADHOST_BUS_USB, 0x054C, 0x0CE6, "", 64, 48);
    CHECK(ds5 > 0, "attach DualSense");
    CHECK(padhost_virtual_port(ds5) == 0, "DualSense port %d", padhost_virtual_port(ds5));
    Sleep(60);
    unsigned char out[1024];
    int count = 0, n = last_out(ds5, out, &count);
    CHECK(count >= 2, "reset + LED reports, %d writes", count);
    CHECK(n == 48 && out[0] == 0x02, "USB output report 0x02 (%d bytes, id %02X)", n, out[0]);
    CHECK(out[1 + 1] == 0x14, "lightbar + player LED enable %02X", out[2]);
    CHECK(out[1 + 43] == 0x04, "player LED for port 0: %02X", out[44]);
    CHECK(out[1 + 44] == 0x00 && out[1 + 45] == 0x00 && out[1 + 46] == 0x40, "port 0 blue %02X%02X%02X",
          out[45], out[46], out[47]);

    unsigned char rep[64];
    memset(rep, 0, sizeof rep);
    rep[0] = 0x01;
    rep[1] = 10; rep[2] = 250; rep[3] = 200; rep[4] = 60;   /* lx ly rx ry */
    rep[5] = 100; rep[6] = 0;                               /* L2 / R2 analog */
    rep[8] = 0x08 | 0x20;                                   /* hat released, CROSS */
    rep[9] = 0x04;                                          /* L2 digital */
    rep[10] = 0x02;                                         /* touchpad click */
    rep[24] = 0x00; rep[25] = 0x20;                         /* accel y = +8192 (1 g) */
    rep[26] = 0x00; rep[27] = 0xF0;                         /* accel z = -4096 */
    rep[53] = 0x05;                                         /* battery 55 % */
    CHECK(padhost_virtual_feed(ds5, rep, 64) == 0, "feed");
    next_report();

    info2();
    CHECK(info2_status(0) == (CELL_PAD_STATUS_CONNECTED | CELL_PAD_STATUS_ASSIGN_CHANGES),
          "port 0 after the DualSense arrived: %u", info2_status(0));
    info2();
    CHECK(info2_status(0) == CELL_PAD_STATUS_CONNECTED, "ASSIGN_CHANGES reported once: %u", info2_status(0));

    d = get_data(0);
    CHECK(d.len == CELL_PAD_LEN_CHANGE_SENSOR_ON, "len %d", d.len);
    CHECK(d.b[2] == CELL_PAD_CTRL_START, "DIGITAL1 %X (touchpad -> START from input.ini)", d.b[2]);
    CHECK(d.b[3] == ((CELL_PAD_CTRL_CROSS | CELL_PAD_CTRL_L2) >> 8), "DIGITAL2 %X", d.b[3]);
    CHECK(d.b[6] == 10 && d.b[7] == 250 && d.b[4] == 200 && d.b[5] == 60,
          "raw sticks with deadzone 0 from input.ini: l=(%u,%u) r=(%u,%u)", d.b[6], d.b[7], d.b[4], d.b[5]);
    CHECK(d.b[CELL_PAD_BTN_OFFSET_PRESS_CROSS] == 255, "cross pressure %u", d.b[CELL_PAD_BTN_OFFSET_PRESS_CROSS]);
    CHECK(d.b[CELL_PAD_BTN_OFFSET_PRESS_L2] == 100, "L2 keeps its analog travel: %u", d.b[CELL_PAD_BTN_OFFSET_PRESS_L2]);
    CHECK(d.b[CELL_PAD_BTN_OFFSET_PRESS_R2] == 0, "R2 %u", d.b[CELL_PAD_BTN_OFFSET_PRESS_R2]);
    CHECK(d.b[CELL_PAD_BTN_OFFSET_PRESS_SQUARE] == 0, "square %u", d.b[CELL_PAD_BTN_OFFSET_PRESS_SQUARE]);
    CHECK(d.b[20] == 512 && (d.b[21] == 398 || d.b[21] == 399) && d.b[22] == 568 && d.b[23] == 512,
          "DualSense motion %u %u %u %u", d.b[20], d.b[21], d.b[22], d.b[23]);
    {
        PadHostPortState st;
        CHECK(padhost_get(0, &st) && st.kind == PADHOST_KIND_DUALSENSE && st.battery == 55,
              "snapshot kind %d battery %u", st.kind, st.battery);
    }
    /* motion = 0 (input.ini [controller] / PAD_HOST): the pad reads as lying still */
    CHECK(padhost_config_set("motion", "0") == 1, "motion=0 accepted");
    CHECK(padhost_virtual_feed(ds5, rep, 64) == 0, "feed");
    next_report();
    d = get_data(0);
    CHECK(d.b[20] == 512 && d.b[21] == 399 && d.b[22] == 512 && d.b[23] == 512,
          "motion off: neutral sensors %u %u %u %u", d.b[20], d.b[21], d.b[22], d.b[23]);
    CHECK(padhost_config_set("motion", "1") == 1, "motion=1 accepted");
    CHECK(padhost_virtual_feed(ds5, rep, 64) == 0, "feed");
    next_report();
    d = get_data(0);
    CHECK(d.b[22] == 568, "motion back on: z %u", d.b[22]);

    /* ---- the window's notice says who is player 1 (once it held 300 ms) -- */
    for (int i = 0; i < 12; i++) { next_report(); get_data(0); }
    CHECK(strstr(g_notices, "Controller: DualSense (USB) on player 1\n") == g_notices,
          "player-1 notice, and no other before it: \"%s\"", g_notices);
    for (int i = 0; i < 4; i++) { next_report(); get_data(0); }
    CHECK(strstr(g_notices + 1, "Controller:") == NULL, "said once: \"%s\"", g_notices);
    {
        char who[96];
        CHECK(padhost_port_describe(0, who, (int)sizeof who) == 1 && !strcmp(who, "DualSense (USB)"),
              "padhost_port_describe(0) = %s", who);
        CHECK(padhost_port_describe(5, who, (int)sizeof who) == 0 && !who[0], "an empty port");
    }

    /* ---- rumble ---------------------------------------------------------- */
    vm_base[G_ACT + CELL_PAD_ACTUATOR_PARAM_SMALL] = 1;
    vm_base[G_ACT + CELL_PAD_ACTUATOR_PARAM_LARGE] = 200;
    CHECK(cellPadSetActDirect(0, (CellPadActParam*)(uintptr_t)G_ACT) == 0, "SetActDirect");
    Sleep(60);
    n = last_out(ds5, out, &count);
    CHECK(out[0] == 0x02 && out[1 + 2] == 255 && out[1 + 3] == 200, "DualSense motors weak %u strong %u",
          out[3], out[4]);
    CHECK((out[1] & 0x02) && out[1 + 43] == 0x04, "haptics select + player LED kept (%02X %02X)", out[1], out[44]);
    {
        int before = count;
        CHECK(cellPadSetActDirect(0, (CellPadActParam*)(uintptr_t)G_ACT) == 0, "SetActDirect again");
        Sleep(40);
        last_out(ds5, out, &count);
        CHECK(count == before, "unchanged motors are not re-sent (%d -> %d)", before, count);
    }
    vm_base[G_ACT + CELL_PAD_ACTUATOR_PARAM_SMALL] = 0;
    vm_base[G_ACT + CELL_PAD_ACTUATOR_PARAM_LARGE] = 0;
    cellPadSetActDirect(0, (CellPadActParam*)(uintptr_t)G_ACT);
    Sleep(40);
    last_out(ds5, out, &count);
    CHECK(out[1 + 2] == 0 && out[1 + 3] == 0, "motors off %u %u", out[3], out[4]);
    CHECK(cellPadSetActDirect(1, (CellPadActParam*)(uintptr_t)G_ACT) == 0, "SetActDirect on an empty port is OK");

    /* ---- a DUALSHOCK 3 (raw HID) on port 1: real pressure, sensors ------- */
    unsigned char ds3_rep[49];              /* its report (the intercept test below feeds it again) */
    int ds3 = padhost_virtual_attach(&padhost_drv_ds3, PADHOST_BUS_USB, 0x054C, 0x0268, "", 49, 49);
    CHECK(ds3 > 0, "attach DS3");
    CHECK(padhost_virtual_port(ds3) == 1, "DS3 port %d", padhost_virtual_port(ds3));
    {
        unsigned char r[49];
        memset(r, 0, sizeof r);
        r[0] = 0x01;
        r[3] = 0x40 | 0x10;                 /* CROSS + TRIANGLE */
        r[6] = r[7] = r[8] = r[9] = 128;
        r[24] = 0x40;                       /* cross pressure 64 */
        r[22] = 0;                          /* triangle: bit set, pressure 0 */
        r[30] = 3;                          /* battery 50 % */
        r[41] = 600 >> 8; r[42] = 600 & 0xFF;   /* x (mirrored: 1024 - 600 = 424) */
        r[43] = 512 >> 8; r[44] = 512 & 0xFF;   /* z */
        r[45] = 399 >> 8; r[46] = 399 & 0xFF;   /* y */
        r[47] = 520 >> 8; r[48] = 520 & 0xFF;   /* g */
        CHECK(padhost_virtual_feed(ds3, r, 49) == 0, "feed DS3");
        memcpy(ds3_rep, r, sizeof ds3_rep);
    }
    next_report();
    info2();
    CHECK(be32(G_INFO2 + 4) == 2, "now_connect %u", be32(G_INFO2 + 4));
    CHECK(info2_status(0) == CELL_PAD_STATUS_CONNECTED, "port 0 unchanged: %u", info2_status(0));
    CHECK(info2_status(1) == (CELL_PAD_STATUS_CONNECTED | CELL_PAD_STATUS_ASSIGN_CHANGES), "port 1 %u", info2_status(1));
    CHECK(be32(G_INFO2 + 96 + 4) == CELL_PAD_DEV_TYPE_STANDARD, "device type");
    d = get_data(1);
    CHECK(d.len == CELL_PAD_LEN_CHANGE_SENSOR_ON, "port 1 len %d", d.len);
    CHECK(d.b[3] == 0x50 && d.b[2] == 0, "DS3 buttons %X %X", d.b[2], d.b[3]);
    CHECK(d.b[CELL_PAD_BTN_OFFSET_PRESS_CROSS] == 0x40, "DS3 real cross pressure %u", d.b[CELL_PAD_BTN_OFFSET_PRESS_CROSS]);
    CHECK(d.b[CELL_PAD_BTN_OFFSET_PRESS_TRIANGLE] == 255, "pressed with no pressure reading -> 255: %u",
          d.b[CELL_PAD_BTN_OFFSET_PRESS_TRIANGLE]);
    CHECK(d.b[20] == 424 && d.b[21] == 399 && d.b[22] == 512 && d.b[23] == 520,
          "DS3 sensors %u %u %u %u", d.b[20], d.b[21], d.b[22], d.b[23]);
    vm_base[G_ACT + CELL_PAD_ACTUATOR_PARAM_SMALL] = 1;
    vm_base[G_ACT + CELL_PAD_ACTUATOR_PARAM_LARGE] = 0;
    cellPadSetActDirect(1, (CellPadActParam*)(uintptr_t)G_ACT);
    Sleep(60);
    n = last_out(ds3, out, &count);
    CHECK(n == 49 && out[0] == 0x01 && out[3] == 1 && out[5] == 0 && out[10] == 0x04,
          "DS3 output: weak %u strong %u LEDs %02X (port 1 = LED 2)", out[3], out[5], out[10]);

    /* ---- the system intercepts the controllers (a PS3's XMB; the settings
     * store's options_set_intercepted): system_info = INTERCEPTED in all three
     * info calls, every port neutral and still connected, motors off; a motor
     * request meanwhile is kept and sent when it ends ----------------------- */
    {
        CHECK(padhost_virtual_feed(ds5, rep, 64) == 0, "feed");          /* CROSS + L2 + sticks held */
        vm_base[G_ACT + CELL_PAD_ACTUATOR_PARAM_SMALL] = 1;
        vm_base[G_ACT + CELL_PAD_ACTUATOR_PARAM_LARGE] = 180;
        cellPadSetActDirect(0, (CellPadActParam*)(uintptr_t)G_ACT);
        Sleep(60);
        last_out(ds5, out, &count);
        CHECK(out[1 + 2] == 255 && out[1 + 3] == 180, "rumbling before %u %u", out[3], out[4]);
        info2();
        CHECK(be32(G_INFO2 + 8) == 0, "system_info 0 before: %u", be32(G_INFO2 + 8));

        cellPad_host_intercept(1, 1);
        CHECK(cellPad_host_intercepted(), "intercepted");
        Sleep(60);
        last_out(ds5, out, &count);
        CHECK(out[1 + 2] == 0 && out[1 + 3] == 0, "intercepted: motors off %u %u", out[3], out[4]);
        next_report();
        info2();
        CHECK(be32(G_INFO2 + 8) == CELL_PAD_INFO_INTERCEPTED, "GetInfo2 system_info %u", be32(G_INFO2 + 8));
        CHECK((info2_status(0) & CELL_PAD_STATUS_CONNECTED) && (info2_status(1) & CELL_PAD_STATUS_CONNECTED),
              "still connected: %u %u", info2_status(0), info2_status(1));
        memset(vm_base + G_INFO1, 0xEE, 0x210);
        CHECK(cellPadGetInfo((CellPadInfo2*)(uintptr_t)G_INFO1) == 0, "GetInfo");
        CHECK(be32(G_INFO1 + 8) == CELL_PAD_INFO_INTERCEPTED, "GetInfo (v1) system_info %u", be32(G_INFO1 + 8));
        memset(vm_base + G_PERIPH, 0xEE, sizeof(CellPadPeriphInfo));
        CHECK(cellPadPeriphGetInfo((CellPadPeriphInfo*)(uintptr_t)G_PERIPH) == 0, "PeriphGetInfo");
        CHECK(be32(G_PERIPH + 8) == CELL_PAD_INFO_INTERCEPTED, "PeriphGetInfo system_info %u", be32(G_PERIPH + 8));
        for (u32 port = 0; port < 2; port++) {
            d = get_data(port);
            CHECK(d.len == CELL_PAD_LEN_CHANGE_SENSOR_ON, "port %u intercepted: len %d (packets go on)", port, d.len);
            CHECK(d.b[2] == 0 && d.b[3] == 0, "port %u: no buttons %X %X", port, d.b[2], d.b[3]);
            CHECK(d.b[4] == 128 && d.b[5] == 128 && d.b[6] == 128 && d.b[7] == 128, "port %u: sticks centred", port);
            int pz = 1;
            for (int k = CELL_PAD_BTN_OFFSET_PRESS_RIGHT; k <= CELL_PAD_BTN_OFFSET_PRESS_R2; k++) pz &= d.b[k] == 0;
            CHECK(pz, "port %u: no pressure", port);
            CHECK(d.b[20] == 512 && d.b[21] == 399 && d.b[22] == 512 && d.b[23] == 512, "port %u: lying still", port);
        }
        vm_base[G_ACT + CELL_PAD_ACTUATOR_PARAM_SMALL] = 0;           /* the title asks meanwhile */
        vm_base[G_ACT + CELL_PAD_ACTUATOR_PARAM_LARGE] = 90;
        cellPadSetActDirect(0, (CellPadActParam*)(uintptr_t)G_ACT);
        Sleep(60);
        last_out(ds5, out, &count);
        CHECK(out[1 + 2] == 0 && out[1 + 3] == 0, "intercepted: the request is held %u %u", out[3], out[4]);

        cellPad_host_intercept(0, 0);
        CHECK(!cellPad_host_intercepted(), "released");
        Sleep(60);
        last_out(ds5, out, &count);
        CHECK(out[1 + 2] == 0 && out[1 + 3] == 90, "released: the last request is sent %u %u", out[3], out[4]);
        CHECK(padhost_virtual_feed(ds5, rep, 64) == 0, "feed");
        next_report();
        info2();
        CHECK(be32(G_INFO2 + 8) == 0, "system_info 0 after: %u", be32(G_INFO2 + 8));
        /* buttons still held when it ends (the Cross that closed a menu) stay away from the title until
         * they are released, on every port; the sticks are back at once */
        d = get_data(0);
        CHECK(d.b[3] == 0 && d.b[6] == 10, "held at the end: kept until released: %X l.x %u", d.b[3], d.b[6]);
        d = get_data(1);
        CHECK(d.b[3] == 0, "DS3 held at the end: kept until released: %X", d.b[3]);
        release_and_press(ds5, rep, ds3, ds3_rep);
        d = get_data(0);
        CHECK(d.b[3] == ((CELL_PAD_CTRL_CROSS | CELL_PAD_CTRL_L2) >> 8) && d.b[6] == 10,
              "input back after a release: %X l.x %u", d.b[3], d.b[6]);

        /* pause_mode = off: neutral input, no flag (the game keeps running) */
        cellPad_host_intercept(1, 0);
        next_report();
        info2();
        CHECK(be32(G_INFO2 + 8) == 0, "no flag reported: %u", be32(G_INFO2 + 8));
        d = get_data(0);
        CHECK(d.b[3] == 0 && d.b[6] == 128, "but neutral: %X %u", d.b[3], d.b[6]);
        cellPad_host_intercept(0, 0);
        release_and_press(ds5, rep, ds3, ds3_rep);                       /* held again at its end */
        vm_base[G_ACT + CELL_PAD_ACTUATOR_PARAM_SMALL] = 0;
        vm_base[G_ACT + CELL_PAD_ACTUATOR_PARAM_LARGE] = 0;
        cellPadSetActDirect(0, (CellPadActParam*)(uintptr_t)G_ACT);
    }

    /* ---- the system's buttons (an options menu's): the PS button and the menu combination held
     * (L3 + R3) call the hook on the polling thread, once per press / hold; while the whole
     * combination is down its buttons are kept from the title, a lone L3 is the title's ------------ */
    {
        unsigned char r2[64];
        memcpy(r2, rep, sizeof r2);
        r2[8] = 0x08; r2[9] = 0; r2[10] = 0;                              /* nothing pressed */
        g_hook_n = 0;
        cellPad_host_set_system_hook(sys_hook_rec);
        cellPad_host_set_menu_combo(CELL_PAD_CTRL_L3 | CELL_PAD_CTRL_R3, 200);
        CHECK(padhost_virtual_feed(ds5, r2, 64) == 0, "feed");
        next_report(); get_data(0);
        CHECK(g_hook_n == 0, "no hook at rest: %d", g_hook_n);
        r2[10] = 0x01;                                                    /* PS */
        CHECK(padhost_virtual_feed(ds5, r2, 64) == 0, "feed PS");
        next_report(); d = get_data(0); get_data(0);
        CHECK(g_hook_n == 1 && g_hook_port[0] == 0 && g_hook_what[0] == 1, "PS: hook %d (port %d what %d)",
              g_hook_n, g_hook_port[0], g_hook_what[0]);
        CHECK(d.b[2] == 0 && d.b[3] == 0, "PS is not the title's: %X %X", d.b[2], d.b[3]);
        r2[10] = 0;
        CHECK(padhost_virtual_feed(ds5, r2, 64) == 0, "feed PS up");
        next_report(); get_data(0);
        r2[9] = 0x40;                                                     /* L3 alone */
        CHECK(padhost_virtual_feed(ds5, r2, 64) == 0, "feed L3");
        next_report(); d = get_data(0);
        CHECK((d.b[2] & CELL_PAD_CTRL_L3) != 0, "a lone L3 is the title's: %X", d.b[2]);
        r2[9] = 0x40 | 0x80;                                              /* L3 + R3 */
        CHECK(padhost_virtual_feed(ds5, r2, 64) == 0, "feed L3+R3");
        next_report(); d = get_data(0);
        CHECK((d.b[2] & (CELL_PAD_CTRL_L3 | CELL_PAD_CTRL_R3)) == 0 && g_hook_n == 1,
              "L3+R3 down: kept from the title %X, no hook before the hold %d", d.b[2], g_hook_n);
        Sleep(250); d = get_data(0); get_data(0);
        CHECK(g_hook_n == 2 && g_hook_what[1] == 2 && (d.b[2] & (CELL_PAD_CTRL_L3 | CELL_PAD_CTRL_R3)) == 0,
              "held 200 ms: hook %d what %d, still kept %X", g_hook_n, g_hook_what[1], d.b[2]);
        r2[9] = 0x40;                                                     /* R3 up, L3 still down */
        CHECK(padhost_virtual_feed(ds5, r2, 64) == 0, "feed R3 up");
        next_report(); d = get_data(0);
        CHECK((d.b[2] & CELL_PAD_CTRL_L3) == 0, "kept until all are up: %X", d.b[2]);
        r2[9] = 0;
        CHECK(padhost_virtual_feed(ds5, r2, 64) == 0, "feed all up");
        next_report(); get_data(0);
        r2[9] = 0x40;
        CHECK(padhost_virtual_feed(ds5, r2, 64) == 0, "feed L3 again");
        next_report(); d = get_data(0);
        CHECK((d.b[2] & CELL_PAD_CTRL_L3) != 0 && g_hook_n == 2, "L3 the title's again: %X (hooks %d)", d.b[2], g_hook_n);
        cellPad_host_set_menu_combo(0, 500);
        cellPad_host_set_system_hook(NULL);
        CHECK(padhost_virtual_feed(ds5, rep, 64) == 0, "feed");
        next_report(); get_data(0);
    }

    /* GetInfo (v1): CELL_MAX_PADS-sized arrays, DS3 ids, status bytes */
    memset(vm_base + G_INFO1, 0xEE, 0x210);
    CHECK(cellPadGetInfo((CellPadInfo2*)(uintptr_t)G_INFO1) == 0, "GetInfo");
    CHECK(be32(G_INFO1 + 4) == 2, "v1 now_connect %u", be32(G_INFO1 + 4));
    CHECK(be16(G_INFO1 + 0x0C + 2) == 0x054C && be16(G_INFO1 + 0x10A + 2) == 0x0268, "v1 port 1 ids");
    CHECK(vm_base[G_INFO1 + 0x208] == 1 && vm_base[G_INFO1 + 0x209] == 1, "v1 status %u %u",
          vm_base[G_INFO1 + 0x208], vm_base[G_INFO1 + 0x209]);

    /* ---- the DualSense leaves: port 0 is the virtual pad again ----------- */
    padhost_virtual_detach(ds5);
    next_report();
    memset(vm_base + G_PERIPH, 0xEE, sizeof(CellPadPeriphInfo));
    CHECK(cellPadPeriphGetInfo((CellPadPeriphInfo*)(uintptr_t)G_PERIPH) == 0, "PeriphGetInfo");
    CHECK(be32(G_PERIPH + 12) == (CELL_PAD_STATUS_CONNECTED | CELL_PAD_STATUS_ASSIGN_CHANGES),
          "periph port 0 after unplug: %u", be32(G_PERIPH + 12));
    CHECK(be32(G_PERIPH + 16) == CELL_PAD_STATUS_CONNECTED, "periph port 1: %u", be32(G_PERIPH + 16));
    d = get_data(0);
    CHECK(d.len == CELL_PAD_LEN_CHANGE_SENSOR_ON && d.b[2] == 0 && d.b[3] == 0, "virtual pad: len %d buttons %X %X",
          d.len, d.b[2], d.b[3]);
    CHECK(d.b[4] == 128 && d.b[5] == 128 && d.b[6] == 128 && d.b[7] == 128, "virtual pad sticks centred");
    CHECK(d.b[20] == 512 && d.b[21] == 399 && d.b[22] == 512 && d.b[23] == 512, "virtual pad sensors neutral again");
    d = get_data(1);
    CHECK(d.len == CELL_PAD_LEN_CHANGE_SENSOR_ON && d.b[3] == 0x50, "DS3 unaffected: len %d %X", d.len, d.b[3]);

    /* ---- it comes back: lowest free port, and one ASSIGN_CHANGES --------- */
    int ds5b = padhost_virtual_attach(&padhost_drv_dualsense, PADHOST_BUS_USB, 0x054C, 0x0CE6, "", 64, 48);
    CHECK(padhost_virtual_port(ds5b) == 0, "DualSense back on port %d", padhost_virtual_port(ds5b));
    next_report();
    info2();
    CHECK(info2_status(0) == (CELL_PAD_STATUS_CONNECTED | CELL_PAD_STATUS_ASSIGN_CHANGES), "port 0 %u", info2_status(0));

    /* ---- cellPadEnd stops the motors, keeps the manager ------------------- */
    vm_base[G_ACT + CELL_PAD_ACTUATOR_PARAM_SMALL] = 1;
    vm_base[G_ACT + CELL_PAD_ACTUATOR_PARAM_LARGE] = 255;
    cellPadSetActDirect(1, (CellPadActParam*)(uintptr_t)G_ACT);
    Sleep(40);
    last_out(ds3, out, &count);
    CHECK(out[3] == 1 && out[5] == 255, "DS3 rumbling %u %u", out[3], out[5]);
    CHECK(cellPadEnd() == 0, "cellPadEnd");
    Sleep(60);
    last_out(ds3, out, &count);
    CHECK(out[3] == 0 && out[5] == 0, "cellPadEnd: DS3 motors off %u %u", out[3], out[5]);
    CHECK(cellPadGetData(0, (CellPadData*)(uintptr_t)G_DATA) == CELL_PAD_ERROR_NOT_OPENED, "closed");
    CHECK(cellPadInit(2) == 0, "cellPadInit again");
    next_report();
    info2();
    CHECK(be32(G_INFO2 + 4) == 2 && info2_status(1) == (CELL_PAD_STATUS_CONNECTED | CELL_PAD_STATUS_ASSIGN_CHANGES),
          "controllers kept across End/Init, reported once more after the new Init: %u", info2_status(1));
    info2();
    CHECK(info2_status(1) == CELL_PAD_STATUS_CONNECTED, "then plain CONNECTED: %u", info2_status(1));

    /* v1 GetInfo never reports ASSIGN_CHANGES (CellPadInfo.status is 0/1), but consumes it */
    {
        int id = padhost_virtual_attach(&padhost_drv_dualsense, PADHOST_BUS_USB, 0x054C, 0x0CE6, "V1", 64, 48);
        int p = padhost_virtual_port(id);
        CHECK(p == 2, "third pad on port %d", p);
        cellPadEnd();
        CHECK(cellPadInit(3) == 0, "cellPadInit(3)");
        next_report();
        memset(vm_base + G_INFO1, 0xEE, 0x210);
        CHECK(cellPadGetInfo((CellPadInfo2*)(uintptr_t)G_INFO1) == 0, "GetInfo");
        CHECK(vm_base[G_INFO1 + 0x208] == 1 && vm_base[G_INFO1 + 0x209] == 1 && vm_base[G_INFO1 + 0x20A] == 1,
              "v1 status after Init with pads: %u %u %u (never 3)", vm_base[G_INFO1 + 0x208], vm_base[G_INFO1 + 0x209],
              vm_base[G_INFO1 + 0x20A]);
        info2();
        CHECK(info2_status(2) == CELL_PAD_STATUS_CONNECTED, "consumed by GetInfo: %u", info2_status(2));

        /* unplug + replug with no cellPad call in between still reports ASSIGN_CHANGES */
        padhost_virtual_detach(id);
        id = padhost_virtual_attach(&padhost_drv_dualsense, PADHOST_BUS_USB, 0x054C, 0x0CE6, "V2", 64, 48);
        CHECK(padhost_virtual_port(id) == 2, "replugged on port %d", padhost_virtual_port(id));
        next_report();
        info2();
        CHECK(info2_status(2) == (CELL_PAD_STATUS_CONNECTED | CELL_PAD_STATUS_ASSIGN_CHANGES),
              "replug between polls reported: %u", info2_status(2));
        info2();
        CHECK(info2_status(2) == CELL_PAD_STATUS_CONNECTED, "once: %u", info2_status(2));
        padhost_virtual_detach(id);
    }

    /* ---- shutdown: close() runs (DualSense releases its LEDs) ------------ */
    padhost_shutdown();
    {
        PadHostPortState st;
        CHECK(!padhost_get(0, &st) && !padhost_get(1, &st), "no ports after shutdown");
    }

    /* ---- the log --------------------------------------------------------- */
    fflush(stdout);
    freopen("CONOUT$", "w", stdout);
    FILE* f = fopen(outpath, "rb");
    static char logbuf[1 << 20];
    size_t ln = f ? fread(logbuf, 1, sizeof logbuf - 1, f) : 0;
    if (f) fclose(f);
    logbuf[ln] = 0;
    fputs(logbuf, stderr);
    CHECK(strstr(logbuf, "[padhost] controllers (startup)") != NULL, "startup device list printed");
    CHECK(strstr(logbuf, "[padhost] controllers (hotplug)") != NULL, "hotplug device list printed");
    CHECK(strstr(logbuf, "unknown controller setting \"bogus_setting\"") != NULL, "bad [controller] line reported");
    CHECK(strstr(logbuf, "unknown name") == NULL, "the keyboard parser skipped the [controller] section");
    CHECK(strstr(logbuf, "keyboard/mouse input off (PAD_NO_KEYBOARD)") != NULL, "PAD_NO_KEYBOARD honoured");
    CHECK(strstr(logbuf, "[padhost] Controller: none on player 1 (port 0)") != NULL, "startup list: no controller");
    CHECK(strstr(logbuf, "[padhost] Controller: DualSense (USB) on player 1") != NULL, "hotplug list: player 1");
    CHECK(strstr(logbuf, "[ss-ui] notice (5000 ms): Controller: DualSense (USB) on player 1") != NULL, "notice logged");

    fprintf(stderr, "\ntest_cellpad_host: %d checks, %d failed\n", g_checks, g_fail);
    return g_fail ? 1 : 0;
}
