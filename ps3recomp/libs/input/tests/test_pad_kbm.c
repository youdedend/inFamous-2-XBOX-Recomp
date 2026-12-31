/*
 * ps3recomp - self-contained tests for the keyboard/mouse pad mapping
 *
 *   cc -I libs/input -o /tmp/t libs/input/tests/test_pad_kbm.c -lm && /tmp/t
 *   clang-cl /nologo -I libs\input libs\input\tests\test_pad_kbm.c /Fe:t.exe && t.exe
 *
 * pad_kbm.h is header-only and OS-free, so there is nothing to link. Covers
 * the key/target name tables, the input.ini / PAD_KBM parser (and config
 * files with a UTF-8 BOM or in UTF-16, as PowerShell 5 writes), the default
 * table (every DUALSHOCK 3 input bound, no key on two inputs), the key ->
 * button/stick evaluation, wheel pulses, and the mouse-motion -> right-stick
 * conversion (speed mapping, saturation, return to centre, anti-deadzone,
 * invert, and that the camera input integrates to the distance moved however
 * the motion is chopped into reports), and kbm_arbitrate: which device drives
 * each stick when a controller is on port 0 too (a resting or jittering mouse
 * never moves the camera away from a controller player; hybrids still work).
 */
#include "pad_kbm.h"

#include <stdio.h>

static int g_fail = 0, g_checks = 0;

#define CHECK(cond)                                                            \
    do { g_checks++;                                                           \
         if (!(cond)) { printf("FAIL %s:%d  %s\n", __FILE__, __LINE__, #cond); \
                        g_fail++; } } while (0)

#define CHECK_EQ(got, want)                                                    \
    do { long _g = (long)(got), _w = (long)(want); g_checks++;                 \
         if (_g != _w) { printf("FAIL %s:%d  %s = %ld, want %ld\n",            \
                                __FILE__, __LINE__, #got, _g, _w);             \
                         g_fail++; } } while (0)

#define CHECK_NEAR(got, want, tol)                                             \
    do { double _g = (double)(got), _w = (double)(want); g_checks++;           \
         if (fabs(_g - _w) > (tol)) {                                          \
             printf("FAIL %s:%d  %s = %.4f, want %.4f +- %.4f\n",              \
                    __FILE__, __LINE__, #got, _g, _w, (double)(tol));          \
             g_fail++; } } while (0)

/* CELL_PAD_CTRL_* as cellPad.h defines them (not included: it pulls in the
 * guest type headers). Must agree with the target numbering in pad_kbm.h. */
#define CTRL_SELECT   (1 << 0)
#define CTRL_L3       (1 << 1)
#define CTRL_R3       (1 << 2)
#define CTRL_START    (1 << 3)
#define CTRL_UP       (1 << 4)
#define CTRL_RIGHT    (1 << 5)
#define CTRL_DOWN     (1 << 6)
#define CTRL_LEFT     (1 << 7)
#define CTRL_L2       (1 << 8)
#define CTRL_R2       (1 << 9)
#define CTRL_L1       (1 << 10)
#define CTRL_R1       (1 << 11)
#define CTRL_TRIANGLE (1 << 12)
#define CTRL_CIRCLE   (1 << 13)
#define CTRL_CROSS    (1 << 14)
#define CTRL_SQUARE   (1 << 15)

/* ---- fake host key state ---------------------------------------------- */

static int g_keys[0x200];

static int fake_down(void* ctx, int code)
{
    (void)ctx;
    return code >= 0 && code < 0x200 && g_keys[code];
}

static void keys_clear(void) { memset(g_keys, 0, sizeof g_keys); }

static void press(const char* name)
{
    int k = kbm_key_from_name(name);
    if (k < 0) { printf("FAIL press(%s): unknown key\n", name); g_fail++; return; }
    g_keys[k] = 1;
}

/* One report with no mouse motion. */
static KbmOut eval_keys(const KbmConfig* c, KbmRuntime* rt, double now)
{
    KbmOut o;
    kbm_eval(c, rt, fake_down, NULL, now, 0, 0, 0, &o);
    return o;
}

/* ---- name tables -------------------------------------------------------- */

static void test_key_names(void)
{
    CHECK_EQ(kbm_key_from_name("Space"), 0x20);
    CHECK_EQ(kbm_key_from_name("space"), 0x20);
    CHECK_EQ(kbm_key_from_name("SPACE"), 0x20);
    CHECK_EQ(kbm_key_from_name("Enter"), 0x0D);
    CHECK_EQ(kbm_key_from_name("Return"), 0x0D);
    CHECK_EQ(kbm_key_from_name("Esc"), 0x1B);
    CHECK_EQ(kbm_key_from_name("Escape"), 0x1B);
    CHECK_EQ(kbm_key_from_name("LShift"), 0xA0);
    CHECK_EQ(kbm_key_from_name("Left Shift"), 0xA0);
    CHECK_EQ(kbm_key_from_name("left_ctrl"), 0xA2);
    CHECK_EQ(kbm_key_from_name("LMB"), 0x01);
    CHECK_EQ(kbm_key_from_name("Mouse1"), 0x01);
    CHECK_EQ(kbm_key_from_name("RMB"), 0x02);
    CHECK_EQ(kbm_key_from_name("MMB"), 0x04);
    CHECK_EQ(kbm_key_from_name("mouse4"), 0x05);
    CHECK_EQ(kbm_key_from_name("Mouse5"), 0x06);
    CHECK_EQ(kbm_key_from_name("WheelUp"), KBM_KEY_WHEEL_UP);
    CHECK_EQ(kbm_key_from_name("Wheel Down"), KBM_KEY_WHEEL_DOWN);
    CHECK_EQ(kbm_key_from_name("a"), 'A');
    CHECK_EQ(kbm_key_from_name("Z"), 'Z');
    CHECK_EQ(kbm_key_from_name("7"), '7');
    CHECK_EQ(kbm_key_from_name("F1"), 0x70);
    CHECK_EQ(kbm_key_from_name("f12"), 0x7B);
    CHECK_EQ(kbm_key_from_name("F24"), 0x87);
    CHECK_EQ(kbm_key_from_name("F25"), -1);
    CHECK_EQ(kbm_key_from_name("F0"), -1);
    CHECK_EQ(kbm_key_from_name("Num5"), 0x65);
    CHECK_EQ(kbm_key_from_name("Numpad 0"), 0x60);
    CHECK_EQ(kbm_key_from_name("NumAdd"), 0x6B);
    CHECK_EQ(kbm_key_from_name("Page Up"), 0x21);
    CHECK_EQ(kbm_key_from_name("PgDn"), 0x22);
    CHECK_EQ(kbm_key_from_name("Up"), 0x26);
    CHECK_EQ(kbm_key_from_name("Semicolon"), 0xBA);
    CHECK_EQ(kbm_key_from_name("Comma"), 0xBC);
    CHECK_EQ(kbm_key_from_name("["), 0xDB);
    CHECK_EQ(kbm_key_from_name("\\"), 0xDC);
    CHECK_EQ(kbm_key_from_name("'"), 0xDE);
    CHECK_EQ(kbm_key_from_name("-"), 0xBD);
    CHECK_EQ(kbm_key_from_name("0x41"), 0x41);
    CHECK_EQ(kbm_key_from_name("0XBA"), 0xBA);
    CHECK_EQ(kbm_key_from_name("0x00"), -1);
    CHECK_EQ(kbm_key_from_name("0x1FF"), -1);
    CHECK_EQ(kbm_key_from_name("0x4G"), -1);
    CHECK_EQ(kbm_key_from_name("Foo"), -1);
    CHECK_EQ(kbm_key_from_name(""), -1);
    CHECK_EQ(kbm_key_from_name(","), -1);
    CHECK_EQ(kbm_key_from_name("Num"), -1);

    /* Every code prints as a name that parses back to the same code. */
    for (int code = 1; code <= 0xFE; code++) {
        char buf[32];
        const char* n = kbm_key_name(code, buf, sizeof buf);
        if (kbm_key_from_name(n) != code) {
            printf("FAIL round trip: code 0x%02X -> \"%s\" -> %d\n", (unsigned)code, n, kbm_key_from_name(n));
            g_fail++;
        }
        g_checks++;
    }
    {
        char buf[32];
        CHECK(!strcmp(kbm_key_name(KBM_KEY_WHEEL_UP, buf, sizeof buf), "WheelUp"));
        CHECK(!strcmp(kbm_key_name(0x20, buf, sizeof buf), "Space"));
        CHECK(!strcmp(kbm_key_name(0x65, buf, sizeof buf), "Num5"));
        CHECK(!strcmp(kbm_key_name(0x7B, buf, sizeof buf), "F12"));
    }
    CHECK(kbm_is_mouse_key(0x01) && kbm_is_mouse_key(0x06) && kbm_is_mouse_key(KBM_KEY_WHEEL_UP));
    CHECK(!kbm_is_mouse_key(0x20) && !kbm_is_mouse_key(0x03));
}

static void test_target_names(void)
{
    CHECK_EQ(kbm_target_from_name("Cross"), KBM_CROSS);
    CHECK_EQ(kbm_target_from_name("cross"), KBM_CROSS);
    CHECK_EQ(kbm_target_from_name("Triangle"), KBM_TRIANGLE);
    CHECK_EQ(kbm_target_from_name("L1"), KBM_L1);
    CHECK_EQ(kbm_target_from_name("r3"), KBM_R3);
    CHECK_EQ(kbm_target_from_name("Start"), KBM_START);
    CHECK_EQ(kbm_target_from_name("SELECT"), KBM_SELECT);
    CHECK_EQ(kbm_target_from_name("Up"), KBM_UP);
    CHECK_EQ(kbm_target_from_name("dpad_left"), KBM_LEFT);
    CHECK_EQ(kbm_target_from_name("LStickUp"), KBM_LS_UP);
    CHECK_EQ(kbm_target_from_name("left stick right"), KBM_LS_RIGHT);
    CHECK_EQ(kbm_target_from_name("MoveForward"), KBM_LS_UP);
    CHECK_EQ(kbm_target_from_name("RStickDown"), KBM_RS_DOWN);
    CHECK_EQ(kbm_target_from_name("LookLeft"), KBM_RS_LEFT);
    CHECK_EQ(kbm_target_from_name("Walk"), KBM_WALK);
    CHECK_EQ(kbm_target_from_name("X"), -1);          /* ambiguous: not a target name */
    CHECK_EQ(kbm_target_from_name("Bogus"), -1);
    for (int t = 0; t < KBM_NUM_TARGETS; t++)
        CHECK_EQ(kbm_target_from_name(kbm_target_name(t)), t);
    /* targets 0..15 are the CELL_PAD_CTRL_* bit numbers */
    CHECK_EQ(1 << KBM_SELECT, CTRL_SELECT);
    CHECK_EQ(1 << KBM_START, CTRL_START);
    CHECK_EQ(1 << KBM_LEFT, CTRL_LEFT);
    CHECK_EQ(1 << KBM_L2, CTRL_L2);
    CHECK_EQ(1 << KBM_R1, CTRL_R1);
    CHECK_EQ(1 << KBM_CROSS, CTRL_CROSS);
    CHECK_EQ(1 << KBM_SQUARE, CTRL_SQUARE);
}

/* ---- defaults --------------------------------------------------------- */

static int has_key(const KbmConfig* c, int t, const char* name)
{
    int k = kbm_key_from_name(name);
    for (int i = 0; i < c->nkeys[t]; i++) if (c->keys[t][i] == k) return 1;
    return 0;
}

static void test_defaults(void)
{
    KbmConfig c;
    kbm_config_defaults(&c);
    /* every DUALSHOCK 3 input (16 buttons + 8 stick directions) has a key */
    for (int t = 0; t < KBM_NUM_TARGETS; t++)
        if (!c.nkeys[t]) { printf("FAIL default: %s unbound\n", kbm_target_name(t)); g_fail++; }
    /* no key drives two inputs */
    for (int t = 0; t < KBM_NUM_TARGETS; t++)
        for (int i = 0; i < c.nkeys[t]; i++)
            for (int u = t; u < KBM_NUM_TARGETS; u++)
                for (int j = (u == t ? i + 1 : 0); j < c.nkeys[u]; j++)
                    if (c.keys[t][i] == c.keys[u][j]) {
                        printf("FAIL default: key 0x%X on %s and %s\n", (unsigned)c.keys[t][i],
                               kbm_target_name(t), kbm_target_name(u));
                        g_fail++;
                    }
    CHECK(has_key(&c, KBM_CROSS, "Space"));
    CHECK(has_key(&c, KBM_SQUARE, "F"));
    CHECK(has_key(&c, KBM_TRIANGLE, "E"));
    CHECK(has_key(&c, KBM_CIRCLE, "C"));
    CHECK(has_key(&c, KBM_L1, "RMB"));
    CHECK(has_key(&c, KBM_R1, "LMB"));
    CHECK(has_key(&c, KBM_L2, "Q"));
    CHECK(has_key(&c, KBM_R2, "R"));
    CHECK(has_key(&c, KBM_START, "Esc"));
    CHECK(has_key(&c, KBM_SELECT, "Tab"));
    CHECK(has_key(&c, KBM_UP, "Up") && has_key(&c, KBM_UP, "1") && has_key(&c, KBM_UP, "WheelUp"));
    CHECK(has_key(&c, KBM_DOWN, "WheelDown"));
    CHECK(has_key(&c, KBM_LS_UP, "W") && has_key(&c, KBM_LS_LEFT, "A"));
    CHECK(has_key(&c, KBM_LS_DOWN, "S") && has_key(&c, KBM_LS_RIGHT, "D"));
    CHECK(has_key(&c, KBM_RS_UP, "I") && has_key(&c, KBM_RS_LEFT, "J"));
    CHECK(has_key(&c, KBM_RS_DOWN, "K") && has_key(&c, KBM_RS_RIGHT, "L"));
    CHECK(has_key(&c, KBM_WALK, "LCtrl"));
    CHECK_NEAR(c.mouse_sens, 1.0, 1e-6);
    CHECK_EQ(c.invert_y, 0);
    CHECK_EQ(c.capture, KBM_CAPTURE_CLICK);
    CHECK_EQ(c.merge, 1);
    CHECK(c.keyboard && c.mouse);
}

/* ---- parser ------------------------------------------------------------ */

static int g_warns;
static char g_last_warn[300];
static void warn_cb(const void* ctx, const char* msg)
{
    (void)ctx;
    g_warns++;
    snprintf(g_last_warn, sizeof g_last_warn, "%s", msg);
}

static void test_parse_lines(void)
{
    KbmConfig c;
    char err[200];
    kbm_config_defaults(&c);

    CHECK_EQ(kbm_parse_line(&c, "Cross = J, K", err, sizeof err), 1);
    CHECK_EQ(c.nkeys[KBM_CROSS], 2);
    CHECK_EQ(c.keys[KBM_CROSS][0], 'J');
    CHECK_EQ(c.keys[KBM_CROSS][1], 'K');

    CHECK_EQ(kbm_parse_line(&c, "square=none", err, sizeof err), 1);
    CHECK_EQ(c.nkeys[KBM_SQUARE], 0);
    CHECK_EQ(kbm_parse_line(&c, "Triangle =", err, sizeof err), 1);
    CHECK_EQ(c.nkeys[KBM_TRIANGLE], 0);

    CHECK_EQ(kbm_parse_line(&c, "", err, sizeof err), 0);
    CHECK_EQ(kbm_parse_line(&c, "   ", err, sizeof err), 0);
    CHECK_EQ(kbm_parse_line(&c, "# Cross = Z", err, sizeof err), 0);
    CHECK_EQ(kbm_parse_line(&c, "  ; Cross = Z", err, sizeof err), 0);
    CHECK_EQ(kbm_parse_line(&c, "[bindings]", err, sizeof err), 0);
    CHECK_EQ(c.keys[KBM_CROSS][0], 'J');               /* comments did nothing */

    CHECK_EQ(kbm_parse_line(&c, "Triangle = E   ; interact", err, sizeof err), 1);
    CHECK_EQ(c.nkeys[KBM_TRIANGLE], 1);
    CHECK_EQ(c.keys[KBM_TRIANGLE][0], 'E');
    CHECK_EQ(kbm_parse_line(&c, "R2 = R # kinetic pulse", err, sizeof err), 1);
    CHECK_EQ(c.nkeys[KBM_R2], 1);

    /* a bad key leaves the target unchanged */
    CHECK_EQ(kbm_parse_line(&c, "Circle = V, Foo", err, sizeof err), -1);
    CHECK(strstr(err, "Foo") != NULL);
    CHECK(has_key(&c, KBM_CIRCLE, "C") && !has_key(&c, KBM_CIRCLE, "V"));
    CHECK_EQ(kbm_parse_line(&c, "R3 = A, B, C, D, E", err, sizeof err), -1);
    CHECK_EQ(kbm_parse_line(&c, "R3 = A, a, A", err, sizeof err), 1);   /* duplicates fold */
    CHECK_EQ(c.nkeys[KBM_R3], 1);
    CHECK_EQ(kbm_parse_line(&c, "L3 = Mouse4, WheelDown, Num 7, F11", err, sizeof err), 1);
    CHECK_EQ(c.nkeys[KBM_L3], 4);
    CHECK_EQ(c.keys[KBM_L3][1], KBM_KEY_WHEEL_DOWN);
    CHECK_EQ(c.keys[KBM_L3][2], 0x67);
    CHECK_EQ(kbm_parse_line(&c, "Look Left = Left Arrow", err, sizeof err), 1);
    CHECK_EQ(c.keys[KBM_RS_LEFT][0], 0x25);

    CHECK_EQ(kbm_parse_line(&c, "mouse_sensitivity = 2.5", err, sizeof err), 1);
    CHECK_NEAR(c.mouse_sens, 2.5, 1e-6);
    CHECK_EQ(kbm_parse_line(&c, "MouseSensitivity=abc", err, sizeof err), -1);
    CHECK_EQ(kbm_parse_line(&c, "mouse_sensitivity = 0", err, sizeof err), -1);
    CHECK_EQ(kbm_parse_line(&c, "mouse_sensitivity = 1.5x", err, sizeof err), -1);
    CHECK_NEAR(c.mouse_sens, 2.5, 1e-6);
    CHECK_EQ(kbm_parse_line(&c, "mouse_sensitivity_y = 0.5", err, sizeof err), 1);
    CHECK_NEAR(c.mouse_sens_y, 0.5, 1e-6);
    CHECK_EQ(kbm_parse_line(&c, "mouse_invert_y = yes", err, sizeof err), 1);
    CHECK_EQ(c.invert_y, 1);
    CHECK_EQ(kbm_parse_line(&c, "invert_y = off", err, sizeof err), 1);
    CHECK_EQ(c.invert_y, 0);
    CHECK_EQ(kbm_parse_line(&c, "invert_y = maybe", err, sizeof err), -1);
    CHECK_EQ(kbm_parse_line(&c, "mouse_smoothing_ms = 30", err, sizeof err), 1);
    CHECK_NEAR(c.smoothing_ms, 30, 1e-6);
    CHECK_EQ(kbm_parse_line(&c, "mouse_smoothing_ms = 900", err, sizeof err), -1);
    CHECK_EQ(kbm_parse_line(&c, "mouse_anti_deadzone = 0.3", err, sizeof err), 1);
    CHECK_NEAR(c.anti_deadzone, 0.3, 1e-6);
    CHECK_EQ(kbm_parse_line(&c, "mouse_anti_deadzone = 1.2", err, sizeof err), -1);
    CHECK_EQ(kbm_parse_line(&c, "mouse_curve = 0.7", err, sizeof err), 1);
    CHECK_NEAR(c.curve, 0.7, 1e-6);
    CHECK_EQ(kbm_parse_line(&c, "mouse_capture = focus", err, sizeof err), 1);
    CHECK_EQ(c.capture, KBM_CAPTURE_FOCUS);
    CHECK_EQ(kbm_parse_line(&c, "capture = off", err, sizeof err), 1);
    CHECK_EQ(c.capture, KBM_CAPTURE_OFF);
    CHECK_EQ(kbm_parse_line(&c, "capture = Click", err, sizeof err), 1);
    CHECK_EQ(c.capture, KBM_CAPTURE_CLICK);
    CHECK_EQ(kbm_parse_line(&c, "capture = sometimes", err, sizeof err), -1);
    CHECK_EQ(kbm_parse_line(&c, "walk_scale = 0.3", err, sizeof err), 1);
    CHECK_NEAR(c.walk_scale, 0.3, 1e-6);
    CHECK_EQ(kbm_parse_line(&c, "wheel_pulse_ms = 5", err, sizeof err), -1);
    CHECK_EQ(kbm_parse_line(&c, "wheel_pulse_ms = 150", err, sizeof err), 1);
    CHECK_EQ(kbm_parse_line(&c, "merge_with_controller = 0", err, sizeof err), 1);
    CHECK_EQ(c.merge, 0);
    CHECK_EQ(kbm_parse_line(&c, "keyboard = false", err, sizeof err), 1);
    CHECK_EQ(c.keyboard, 0);
    CHECK_EQ(kbm_parse_line(&c, "mouse = 1", err, sizeof err), 1);
    CHECK_EQ(c.mouse, 1);
    CHECK_EQ(kbm_parse_line(&c, "frobnicate = 1", err, sizeof err), -1);
    CHECK(strstr(err, "frobnicate") != NULL);
    CHECK_EQ(kbm_parse_line(&c, "no equals sign", err, sizeof err), -1);
}

static void test_parse_text(void)
{
    KbmConfig c;
    kbm_config_defaults(&c);
    g_warns = 0;
    const char* file =
        "# inFamous 2 input\r\n"
        "[bindings]\r\n"
        "Cross = Space, J\r\n"
        "Square = Bogus\r\n"
        "\r\n"
        "[mouse]\n"
        "mouse_sensitivity = 0.75\n"
        "mouse_invert_y = 1";              /* no trailing newline */
    CHECK_EQ(kbm_parse_text(&c, file, 0, warn_cb, NULL), 1);
    CHECK_EQ(g_warns, 1);
    CHECK(strstr(g_last_warn, "line 4") != NULL);
    CHECK(has_key(&c, KBM_CROSS, "J"));
    CHECK(has_key(&c, KBM_SQUARE, "F"));               /* bad line skipped */
    CHECK_NEAR(c.mouse_sens, 0.75, 1e-6);
    CHECK_EQ(c.invert_y, 1);

    /* env style: ';' and '|' separate items too */
    kbm_config_defaults(&c);
    g_warns = 0;
    CHECK_EQ(kbm_parse_text(&c, "mouse_sensitivity=2|Cross=J;Square=K,  L ", 1, warn_cb, NULL), 0);
    CHECK_EQ(g_warns, 0);
    CHECK_NEAR(c.mouse_sens, 2.0, 1e-6);
    CHECK(has_key(&c, KBM_CROSS, "J") && !has_key(&c, KBM_CROSS, "Space"));
    CHECK(has_key(&c, KBM_SQUARE, "K") && has_key(&c, KBM_SQUARE, "L"));
    CHECK_EQ(kbm_parse_text(&c, "bogus=1|walk_scale=0.25", 1, warn_cb, NULL), 1);
    CHECK(strstr(g_last_warn, "item 1") != NULL);
    CHECK_NEAR(c.walk_scale, 0.25, 1e-6);
    CHECK_EQ(kbm_parse_text(&c, "", 1, warn_cb, NULL), 0);
}

/* A config file as Notepad / VS Code (UTF-8 with BOM) or Windows PowerShell 5
 * ('>' / Out-File: UTF-16LE with BOM) may write it. */
static void test_text_prepare(void)
{
    static const char body[] = "Cross = J\r\nmouse_sensitivity = 2\r\n";
    char buf[256];
    size_t n = strlen(body);
    KbmConfig c;

    /* plain: unchanged */
    memcpy(buf, body, n);
    CHECK(!strcmp(kbm_text_prepare(buf, n), body));

    /* UTF-8 BOM: skipped, so the first line's name still parses */
    buf[0] = (char)0xEF; buf[1] = (char)0xBB; buf[2] = (char)0xBF;
    memcpy(buf + 3, body, n);
    kbm_config_defaults(&c);
    CHECK_EQ(kbm_parse_text(&c, kbm_text_prepare(buf, n + 3), 0, NULL, NULL), 0);
    CHECK(has_key(&c, KBM_CROSS, "J"));
    CHECK_NEAR(c.mouse_sens, 2.0, 1e-6);

    /* UTF-16LE and UTF-16BE with BOM: folded to 8-bit */
    for (int be = 0; be < 2; be++) {
        size_t k = 0;
        buf[k++] = (char)(be ? 0xFE : 0xFF);
        buf[k++] = (char)(be ? 0xFF : 0xFE);
        for (size_t i = 0; i < n; i++) {
            buf[k++] = be ? 0 : body[i];
            buf[k++] = be ? body[i] : 0;
        }
        kbm_config_defaults(&c);
        const char* t = kbm_text_prepare(buf, k);
        CHECK(!strcmp(t, body));
        CHECK_EQ(kbm_parse_text(&c, t, 0, NULL, NULL), 0);
        CHECK(has_key(&c, KBM_CROSS, "J"));
        CHECK_NEAR(c.mouse_sens, 2.0, 1e-6);
    }
    /* UTF-16 non-ASCII becomes '?', an odd trailing byte is dropped */
    {
        unsigned char u[] = { 0xFF, 0xFE, 'A', 0, 0xE9, 0x00, 0x3A, 0x26, 'B', 0, 'x' };
        memcpy(buf, u, sizeof u);
        CHECK(!strcmp(kbm_text_prepare(buf, sizeof u), "A??B"));
    }
    /* empty and BOM-only files */
    CHECK(!strcmp(kbm_text_prepare(buf, 0), ""));
    buf[0] = (char)0xFF; buf[1] = (char)0xFE;
    CHECK(!strcmp(kbm_text_prepare(buf, 2), ""));
}

/* ---- keys -> report ---------------------------------------------------- */

static void test_eval_keys(void)
{
    KbmConfig c;
    KbmRuntime rt;
    KbmOut o;
    kbm_config_defaults(&c);
    kbm_runtime_reset(&rt);
    double t = 1000.0;

    keys_clear();
    o = eval_keys(&c, &rt, t += 16);
    CHECK_EQ(o.buttons, 0);
    CHECK_EQ(kbm_axis_u8(o.lx), 128);
    CHECK_EQ(kbm_axis_u8(o.ly), 128);
    CHECK_EQ(kbm_axis_u8(o.rx), 128);
    CHECK_EQ(kbm_axis_u8(o.ry), 128);
    CHECK(!o.l_active && !o.r_active);

    static const struct { const char* key; int mask; } one[] = {
        {"Space", CTRL_CROSS}, {"Enter", CTRL_CROSS}, {"F", CTRL_SQUARE}, {"E", CTRL_TRIANGLE},
        {"C", CTRL_CIRCLE}, {"Backspace", CTRL_CIRCLE}, {"RMB", CTRL_L1}, {"LMB", CTRL_R1},
        {"Q", CTRL_L2}, {"Mouse4", CTRL_L2}, {"R", CTRL_R2}, {"Mouse5", CTRL_R2},
        {"LShift", CTRL_L3}, {"MMB", CTRL_R3}, {"G", CTRL_R3}, {"Esc", CTRL_START},
        {"P", CTRL_START}, {"Tab", CTRL_SELECT}, {"M", CTRL_SELECT},
        {"Up", CTRL_UP}, {"1", CTRL_UP}, {"Right", CTRL_RIGHT}, {"2", CTRL_RIGHT},
        {"Down", CTRL_DOWN}, {"3", CTRL_DOWN}, {"Left", CTRL_LEFT}, {"4", CTRL_LEFT},
    };
    for (unsigned i = 0; i < sizeof one / sizeof one[0]; i++) {
        keys_clear();
        press(one[i].key);
        o = eval_keys(&c, &rt, t += 16);
        if (o.buttons != one[i].mask) {
            printf("FAIL key %s -> buttons 0x%04X, want 0x%04X\n", one[i].key, (unsigned)o.buttons,
                   (unsigned)one[i].mask);
            g_fail++;
        }
        g_checks++;
        CHECK(!o.l_active && !o.r_active);
    }

    /* several at once */
    keys_clear(); press("Space"); press("RMB"); press("LMB");
    o = eval_keys(&c, &rt, t += 16);
    CHECK_EQ(o.buttons, CTRL_CROSS | CTRL_L1 | CTRL_R1);

    /* left stick: 8-way, full deflection; walk halves it */
    keys_clear(); press("W");
    o = eval_keys(&c, &rt, t += 16);
    CHECK_EQ(kbm_axis_u8(o.lx), 128);
    CHECK_EQ(kbm_axis_u8(o.ly), 0);                    /* up = 0 on the PS3 */
    CHECK(o.l_active);
    CHECK_EQ(o.buttons, 0);                            /* sticks are not buttons */
    keys_clear(); press("S"); press("D");
    o = eval_keys(&c, &rt, t += 16);
    CHECK_EQ(kbm_axis_u8(o.lx), 255);
    CHECK_EQ(kbm_axis_u8(o.ly), 255);
    keys_clear(); press("W"); press("A");
    o = eval_keys(&c, &rt, t += 16);
    CHECK_EQ(kbm_axis_u8(o.lx), 0);
    CHECK_EQ(kbm_axis_u8(o.ly), 0);
    keys_clear(); press("A"); press("D");             /* opposite keys cancel */
    o = eval_keys(&c, &rt, t += 16);
    CHECK_EQ(kbm_axis_u8(o.lx), 128);
    CHECK(!o.l_active);
    keys_clear(); press("W"); press("LCtrl");
    o = eval_keys(&c, &rt, t += 16);
    CHECK_EQ(kbm_axis_u8(o.ly), 64);                   /* walk_scale 0.5 */
    CHECK_EQ(o.buttons, 0);
    keys_clear(); press("LCtrl");                      /* walk alone: nothing */
    o = eval_keys(&c, &rt, t += 16);
    CHECK(!o.l_active);
    CHECK_EQ(o.buttons, 0);

    /* right stick from keys */
    keys_clear(); press("I");
    o = eval_keys(&c, &rt, t += 16);
    CHECK_EQ(kbm_axis_u8(o.ry), 0);
    CHECK(o.r_active);
    keys_clear(); press("L"); press("Num2");
    o = eval_keys(&c, &rt, t += 16);
    CHECK_EQ(kbm_axis_u8(o.rx), 255);
    CHECK_EQ(kbm_axis_u8(o.ry), 255);

    /* unbinding works */
    {
        char err[100];
        CHECK_EQ(kbm_parse_line(&c, "Cross = none", err, sizeof err), 1);
        keys_clear(); press("Space");
        o = eval_keys(&c, &rt, t += 16);
        CHECK_EQ(o.buttons, 0);
    }
}

static void test_axis_u8(void)
{
    CHECK_EQ(kbm_axis_u8(-1.0f), 0);
    CHECK_EQ(kbm_axis_u8(0.0f), 128);
    CHECK_EQ(kbm_axis_u8(1.0f), 255);
    CHECK_EQ(kbm_axis_u8(0.5f), 192);
    CHECK_EQ(kbm_axis_u8(-0.5f), 64);
    CHECK_EQ(kbm_axis_u8(2.0f), 255);
    CHECK_EQ(kbm_axis_u8(-2.0f), 0);
    CHECK_EQ(kbm_axis_u8(0.001f), 128);
}

/* ---- wheel ------------------------------------------------------------ */

static void test_wheel(void)
{
    KbmConfig c;
    KbmRuntime rt;
    KbmOut o;
    kbm_config_defaults(&c);                           /* WheelUp = d-pad Up, 100 ms */
    kbm_runtime_reset(&rt);
    keys_clear();

    /* two notches up in one report: two separate presses */
    double t = 0.0;
    kbm_eval(&c, &rt, fake_down, NULL, t, 0, 0, 2 * KBM_WHEEL_DELTA, &o);
    int presses = 0, prev = 0, down_ms = 0;
    if (o.buttons & CTRL_UP) { presses++; prev = 1; }
    for (int i = 1; i <= 100; i++) {                   /* 400 ms of 4 ms reports */
        t = i * 4.0;
        kbm_eval(&c, &rt, fake_down, NULL, t, 0, 0, 0, &o);
        int d = (o.buttons & CTRL_UP) != 0;
        if (d && !prev) presses++;
        down_ms += d ? 4 : 0;
        prev = d;
        CHECK(!(o.buttons & CTRL_DOWN));
    }
    CHECK_EQ(presses, 2);
    CHECK(down_ms >= 180 && down_ms <= 220);           /* 2 x 100 ms */
    CHECK(!prev);                                      /* released at the end */

    /* a smooth-scrolling wheel: fractions accumulate to one notch down */
    kbm_runtime_reset(&rt);
    presses = 0; prev = 0;
    for (int i = 0; i < 60; i++) {
        kbm_eval(&c, &rt, fake_down, NULL, i * 4.0, 0, 0, i < 4 ? -30 : 0, &o);
        int d = (o.buttons & CTRL_DOWN) != 0;
        if (d && !prev) presses++;
        prev = d;
    }
    CHECK_EQ(presses, 1);
}

/* ---- mouse -> right stick ---------------------------------------------- */

typedef struct { double integral_x, integral_y; int last_rx, last_ry; } Run;

/* Feed `n` reports `dt` ms apart with (dx, dy) counts each, then `tail`
 * reports of no motion. Integrates the stick deflection over time (s). */
static Run mouse_run(const KbmConfig* c, double dt, int n, long dx, long dy, int tail)
{
    KbmRuntime rt;
    KbmOut o;
    Run r = {0, 0, 128, 128};
    kbm_runtime_reset(&rt);
    keys_clear();
    double t = 5000.0;
    kbm_eval(c, &rt, fake_down, NULL, t, 0, 0, 0, &o);  /* prime */
    for (int i = 0; i < n + tail; i++) {
        t += dt;
        long mx = i < n ? dx : 0, my = i < n ? dy : 0;
        kbm_eval(c, &rt, fake_down, NULL, t, mx, my, 0, &o);
        r.integral_x += o.rx * dt / 1000.0;
        r.integral_y += o.ry * dt / 1000.0;
        r.last_rx = kbm_axis_u8(o.rx);
        r.last_ry = kbm_axis_u8(o.ry);
    }
    return r;
}

static void test_mouse_speed(void)
{
    KbmConfig c;
    kbm_config_defaults(&c);
    c.anti_deadzone = 0.0f;

    /* 1500 counts/s (24 per 16 ms report) at sensitivity 1 = full deflection */
    Run r = mouse_run(&c, 16.0, 10, 24, 0, 0);
    CHECK_EQ(r.last_rx, 255);
    CHECK_EQ(r.last_ry, 128);
    /* half the speed: half deflection */
    r = mouse_run(&c, 16.0, 10, 12, 0, 0);
    CHECK_NEAR(r.last_rx, 192, 1);
    /* sensitivity scales it */
    c.mouse_sens = 2.0f;
    r = mouse_run(&c, 16.0, 10, 6, 0, 0);
    CHECK_NEAR(r.last_rx, 192, 1);
    c.mouse_sens = 1.0f;
    /* left / up */
    r = mouse_run(&c, 16.0, 10, -12, 0, 0);
    CHECK_NEAR(r.last_rx, 64, 1);
    r = mouse_run(&c, 16.0, 10, 0, -12, 0);            /* mouse pushed away = look up */
    CHECK_NEAR(r.last_ry, 64, 1);
    CHECK_EQ(r.last_rx, 128);
    /* invert Y */
    c.invert_y = 1;
    r = mouse_run(&c, 16.0, 10, 0, -12, 0);
    CHECK_NEAR(r.last_ry, 192, 1);
    c.invert_y = 0;
    /* Y sensitivity multiplier */
    c.mouse_sens_y = 0.5f;
    r = mouse_run(&c, 16.0, 10, 0, 24, 0);
    CHECK_NEAR(r.last_ry, 192, 1);
    c.mouse_sens_y = 1.0f;
    /* report rate does not matter: 4 ms reports, same speed */
    r = mouse_run(&c, 4.0, 40, 3, 0, 0);
    CHECK_NEAR(r.last_rx, 192, 1);
    /* nor does a slow game poll (70 ms, longer than the window) */
    r = mouse_run(&c, 70.0, 5, 52, 0, 0);
    CHECK_NEAR(r.last_rx, 191, 2);
}

static void test_mouse_saturation(void)
{
    KbmConfig c;
    kbm_config_defaults(&c);
    Run r = mouse_run(&c, 16.0, 10, 100000, 0, 0);
    CHECK_EQ(r.last_rx, 255);
    r = mouse_run(&c, 16.0, 10, -100000, 0, 0);
    CHECK_EQ(r.last_rx, 0);
    /* diagonal: clamped to the unit circle, direction kept */
    r = mouse_run(&c, 16.0, 10, 5000, 5000, 0);
    CHECK_NEAR(r.last_rx, 218, 1);                     /* 128 + 128 * 0.707 */
    CHECK_NEAR(r.last_ry, 218, 1);
    {
        KbmRuntime rt;
        KbmOut o;
        kbm_runtime_reset(&rt);
        keys_clear();
        kbm_eval(&c, &rt, fake_down, NULL, 0.0, 0, 0, 0, &o);
        kbm_eval(&c, &rt, fake_down, NULL, 16.0, 9000, -9000, 0, &o);
        CHECK(o.rx * o.rx + o.ry * o.ry <= 1.0001f);
    }
    /* mouse + a right-stick key: summed, each axis clamped */
    {
        KbmRuntime rt;
        KbmOut o;
        kbm_runtime_reset(&rt);
        keys_clear();
        press("L");
        kbm_eval(&c, &rt, fake_down, NULL, 0.0, 0, 0, 0, &o);
        kbm_eval(&c, &rt, fake_down, NULL, 16.0, 500, 0, 0, &o);
        CHECK_EQ(kbm_axis_u8(o.rx), 255);
        keys_clear();
    }
}

static void test_mouse_stop(void)
{
    KbmConfig c;
    kbm_config_defaults(&c);                           /* 50 ms window */
    KbmRuntime rt;
    KbmOut o;
    kbm_runtime_reset(&rt);
    keys_clear();
    double t = 0.0;
    kbm_eval(&c, &rt, fake_down, NULL, t, 0, 0, 0, &o);
    for (int i = 0; i < 10; i++) { t += 16.0; kbm_eval(&c, &rt, fake_down, NULL, t, 20, 0, 0, &o); }
    CHECK(kbm_axis_u8(o.rx) > 200);
    double stop = t;
    int centred_at = -1;
    for (int i = 0; i < 20; i++) {
        t += 16.0;
        kbm_eval(&c, &rt, fake_down, NULL, t, 0, 0, 0, &o);
        if (centred_at < 0 && kbm_axis_u8(o.rx) == 128) centred_at = (int)(t - stop);
        if (centred_at >= 0) CHECK_EQ(kbm_axis_u8(o.rx), 128);   /* and stays there */
    }
    /* back to centre exactly one window after the last motion */
    CHECK(centred_at >= 50 && centred_at <= 50 + 16);
    CHECK(!o.r_active);
}

static void test_mouse_small_motion(void)
{
    KbmConfig c;
    kbm_config_defaults(&c);                           /* anti-deadzone 0.20 */
    KbmRuntime rt;
    KbmOut o;
    kbm_runtime_reset(&rt);
    keys_clear();
    kbm_eval(&c, &rt, fake_down, NULL, 0.0, 0, 0, 0, &o);
    kbm_eval(&c, &rt, fake_down, NULL, 16.0, 1, 0, 0, &o);      /* a single count */
    CHECK(kbm_axis_u8(o.rx) >= kbm_axis_u8(0.20f));             /* past the game's deadzone */
    CHECK(kbm_axis_u8(o.rx) <= kbm_axis_u8(0.21f));             /* but barely */
    CHECK(o.r_active);
    kbm_eval(&c, &rt, fake_down, NULL, 32.0, 0, -1, 0, &o);     /* up, a count */
    CHECK(o.ry < 0.0f);
    /* with no anti-deadzone a single count is a tiny deflection */
    c.anti_deadzone = 0.0f;
    kbm_runtime_reset(&rt);
    kbm_eval(&c, &rt, fake_down, NULL, 0.0, 0, 0, 0, &o);
    kbm_eval(&c, &rt, fake_down, NULL, 16.0, 1, 0, 0, &o);
    CHECK(o.rx > 0.0f && o.rx < 0.02f);
    /* curve < 1 lifts small deflections, keeps full ones */
    c.curve = 0.5f;
    kbm_runtime_reset(&rt);
    kbm_eval(&c, &rt, fake_down, NULL, 0.0, 0, 0, 0, &o);
    kbm_eval(&c, &rt, fake_down, NULL, 16.0, 1, 0, 0, &o);
    CHECK(o.rx > 0.1f);
    Run r = mouse_run(&c, 16.0, 10, 24, 0, 0);
    CHECK_EQ(r.last_rx, 255);
}

static void test_mouse_integral(void)
{
    /* With no anti-deadzone and below saturation, the stick deflection
     * integrated over time is distance / KBM_FULL_SPEED * sensitivity,
     * however the same 300 counts are chopped into reports. */
    KbmConfig c;
    kbm_config_defaults(&c);
    c.anti_deadzone = 0.0f;
    const double want = 300.0 / KBM_FULL_SPEED;       /* stick-seconds */
    Run a = mouse_run(&c, 16.0, 30, 10, 0, 10);        /* 300 counts over 480 ms */
    Run b = mouse_run(&c, 4.0, 100, 3, 0, 40);         /* 300 counts over 400 ms, 4 ms reports */
    Run d = mouse_run(&c, 16.0, 1, 30, 0, 10);         /* 30 counts in one burst */
    Run e = mouse_run(&c, 33.0, 10, 30, 0, 10);        /* 300 counts, 30 fps polling */
    CHECK_NEAR(a.integral_x, want, want * 0.03);
    CHECK_NEAR(b.integral_x, want, want * 0.03);
    CHECK_NEAR(d.integral_x, 30.0 / KBM_FULL_SPEED, 30.0 / KBM_FULL_SPEED * 0.03);
    CHECK_NEAR(e.integral_x, want, want * 0.03);
    CHECK_EQ(a.last_rx, 128);
    CHECK_EQ(b.last_rx, 128);
    CHECK_EQ(d.last_rx, 128);
    CHECK_EQ(e.last_rx, 128);
    /* a different window gives the same total turn */
    c.smoothing_ms = 120.0f;
    Run f = mouse_run(&c, 16.0, 30, 10, 0, 20);
    CHECK_NEAR(f.integral_x, want, want * 0.03);
    c.smoothing_ms = 0.0f;                             /* per-report speed */
    Run g = mouse_run(&c, 16.0, 30, 10, 0, 5);
    CHECK_NEAR(g.integral_x, want, want * 0.03);
    CHECK_EQ(g.last_rx, 128);
}

static void test_mouse_stale(void)
{
    /* motion accumulated across a long stall (the game stopped polling the
     * pad, e.g. a loading screen) must not come out as a long camera spin */
    KbmConfig c;
    kbm_config_defaults(&c);
    c.anti_deadzone = 0.0f;
    KbmRuntime rt;
    KbmOut o;
    kbm_runtime_reset(&rt);
    keys_clear();
    kbm_eval(&c, &rt, fake_down, NULL, 0.0, 0, 0, 0, &o);
    kbm_eval(&c, &rt, fake_down, NULL, 5000.0, 3000, 0, 0, &o);   /* 3000 counts over 5 s */
    CHECK(o.rx < 0.5f);
    double integral = o.rx * 16.0 / 1000.0;
    for (int i = 1; i < 10; i++) {
        kbm_eval(&c, &rt, fake_down, NULL, 5000.0 + i * 16.0, 0, 0, 0, &o);
        integral += o.rx * 16.0 / 1000.0;
    }
    CHECK(integral < 3000.0 / KBM_FULL_SPEED * 0.05);
    CHECK_EQ(kbm_axis_u8(o.rx), 128);
}

/* ---- controller vs keyboard/mouse on port 0 (kbm_arbitrate) ------------- */

typedef struct { int lx, ly, rx, ry, use_l, use_r; } Merged;

/* One report merged the way cellPad.c's pad_poll_kbm does it: the
 * controller's buttons and sticks (pb, plx..pry), then this report's
 * keyboard/mouse with mdx/mdy mouse counts. */
static Merged arb_step(const KbmConfig* c, KbmRuntime* rt, KbmArb* a, double now, long mdx, long mdy,
                       uint16_t pb, uint8_t plx, uint8_t ply, uint8_t prx, uint8_t pry)
{
    KbmOut o;
    kbm_eval(c, rt, fake_down, NULL, now, mdx, mdy, 0, &o);
    Merged m = { plx, ply, prx, pry, 0, 0 };
    kbm_arbitrate(c, a, 1, pb, plx, ply, prx, pry, &o, mdx, mdy, now, &m.use_l, &m.use_r);
    if (m.use_l) { m.lx = kbm_axis_u8(o.lx); m.ly = kbm_axis_u8(o.ly); }
    if (m.use_r == 1)      { m.rx = kbm_axis_u8(o.rx);  m.ry = kbm_axis_u8(o.ry); }
    else if (m.use_r == 2) { m.rx = kbm_axis_u8(o.krx); m.ry = kbm_axis_u8(o.kry); }
    return m;
}

/* A resting mouse's sensor noise: +1 / -1 count on alternate reports, every
 * third report (or every report with `every` = 1); counts are `amp`. */
static long jitter(int i, int every, int amp)
{
    if (i % every) return 0;
    return ((i / every) & 1) ? -amp : amp;
}

/* Over n 16 ms reports from *t, with the controller's right stick at
 * (prx, 128): how many reports the camera was not the controller's stick. */
static int arb_jitter_run(const KbmConfig* c, KbmRuntime* rt, KbmArb* a, double* t, int n, int every,
                          int amp, uint8_t prx)
{
    int stolen = 0;
    for (int i = 0; i < n; i++) {
        Merged m = arb_step(c, rt, a, *t += 16.0, jitter(i, every, amp), jitter(i + 1, every, amp), 0,
                            128, 128, prx, 128);
        if (m.rx != prx || m.ry != 128) stolen++;
    }
    return stolen;
}

static void test_arbitration(void)
{
    KbmConfig c;
    KbmRuntime rt;
    KbmArb a;
    Merged m;
    double t = 1000.0;
    kbm_config_defaults(&c);
    CHECK_EQ(c.last_device_wins, 1);
    CHECK_NEAR(c.mouse_takeover, 40.0, 1e-6);
    keys_clear();

    /* 1. A controller player, the mouse lying on the desk with sensor noise
     * (one count every 3rd report, and one every report): the camera is the
     * controller's, stick at rest or held right. The old merge (last_device_wins
     * = 0) let every noisy report through at the 0.20 anti-deadzone. */
    kbm_runtime_reset(&rt); kbm_arb_reset(&a);
    CHECK_EQ(arb_jitter_run(&c, &rt, &a, &t, 125, 3, 1, 128), 0);    /* 2 s, stick at rest */
    CHECK_EQ(arb_jitter_run(&c, &rt, &a, &t, 125, 3, 1, 255), 0);    /* stick held right */
    CHECK_EQ(arb_jitter_run(&c, &rt, &a, &t, 125, 1, 1, 128), 0);    /* noise on every report */
    CHECK_EQ(arb_jitter_run(&c, &rt, &a, &t, 125, 1, 2, 200), 0);    /* 2 counts every report */
    CHECK_EQ(arb_jitter_run(&c, &rt, &a, &t, 125, 1, 6, 128), 0);    /* shaking in place */
    {
        /* a slow drift one way (2 counts per report, ~4 mm/s at 800 DPI) is
         * motion: it takes the camera within a second */
        int took = -1;
        for (int i = 0; i < 60 && took < 0; i++)
            if (arb_step(&c, &rt, &a, t += 16.0, 2, 0, 0, 128, 128, 128, 128).use_r == 1) took = i;
        CHECK(took > 10 && took < 60);
        for (int i = 0; i < 6; i++) arb_step(&c, &rt, &a, t += 16.0, 0, 0, CTRL_CROSS * (i == 5), 128, 128, 128, 128);
    }
    {
        KbmConfig old = c;
        old.last_device_wins = 0;
        KbmRuntime rt2; KbmArb a2; double t2 = 1000.0;
        kbm_runtime_reset(&rt2); kbm_arb_reset(&a2);
        int stolen = arb_jitter_run(&old, &rt2, &a2, &t2, 125, 3, 1, 128);
        CHECK(stolen > 30);                                           /* the bug: ~every noisy report */
        printf("arbitration: resting-mouse noise moved the camera in %d of 125 reports with "
               "last_device_wins = 0, 0 with the default\n", stolen);
    }

    /* 2. The mouse really moved (10 counts per report = 625 counts/s): it
     * takes the camera within ~5 reports (40 counts, leaky), the camera then
     * follows it, and the controller's resting stick does not fight it. */
    kbm_runtime_reset(&rt); kbm_arb_reset(&a);
    for (int i = 0; i < 3; i++) arb_step(&c, &rt, &a, t += 16.0, 0, 0, 0, 128, 128, 128, 128);
    int took = -1;
    for (int i = 0; i < 12; i++) {
        m = arb_step(&c, &rt, &a, t += 16.0, 10, 0, 0, 128, 128, 128, 128);
        if (took < 0 && m.use_r == 1) took = i;
    }
    CHECK(took >= 3 && took <= 5);
    CHECK(m.rx > 128 + 20);
    /* the mouse stops: once its smoothing has run out the camera is centred
     * (the controller's resting stick) -- the mouse keeps ownership, so its
     * own noise now nudges it, as it would without a controller */
    for (int i = 0; i < 6; i++) m = arb_step(&c, &rt, &a, t += 16.0, 0, 0, 0, 128, 128, 128, 128);
    CHECK_EQ(m.rx, 128);
    m = arb_step(&c, &rt, &a, t += 16.0, 1, 0, 0, 128, 128, 128, 128);
    CHECK_EQ(m.use_r, 1);

    /* 3. Back to the controller: its right stick leaving rest takes the camera
     * at once; the mouse noise after that changes nothing. */
    m = arb_step(&c, &rt, &a, t += 16.0, 1, 0, 0, 128, 128, 40, 128);
    CHECK_EQ(m.use_r, 0);
    CHECK_EQ(m.rx, 40);
    CHECK_EQ(arb_jitter_run(&c, &rt, &a, &t, 60, 2, 1, 128), 0);

    /* 4. ... or a button press (any controller button) does. */
    for (int i = 0; i < 8; i++) arb_step(&c, &rt, &a, t += 16.0, 10, 0, 0, 128, 128, 128, 128);
    m = arb_step(&c, &rt, &a, t += 16.0, 1, 0, 0, 128, 128, 128, 128);
    CHECK_EQ(m.use_r, 1);                                        /* the mouse had it */
    m = arb_step(&c, &rt, &a, t += 16.0, 0, 0, CTRL_CROSS, 128, 128, 128, 128);
    CHECK_EQ(m.use_r, 0);
    m = arb_step(&c, &rt, &a, t += 16.0, 1, 0, CTRL_CROSS, 128, 128, 128, 128);   /* held: not a new press */
    CHECK_EQ(m.use_r, 0);
    CHECK_EQ(m.rx, 128);

    /* 5. Hybrid: the controller's stick held right while the mouse is swept
     * left: the mouse wins while it moves, the stick as soon as it stops. */
    kbm_runtime_reset(&rt); kbm_arb_reset(&a);
    for (int i = 0; i < 3; i++) arb_step(&c, &rt, &a, t += 16.0, 0, 0, 0, 128, 128, 255, 128);
    int mouse_reports = 0;
    for (int i = 0; i < 15; i++) {
        m = arb_step(&c, &rt, &a, t += 16.0, -12, 0, 0, 128, 128, 255, 128);
        if (m.use_r == 1 && m.rx < 128) mouse_reports++;
    }
    CHECK(mouse_reports >= 10);
    m = arb_step(&c, &rt, &a, t += 16.0, 0, 0, 0, 128, 128, 255, 128);
    CHECK_EQ(m.use_r, 0);
    CHECK_EQ(m.rx, 255);

    /* 6. A mouse button (LMB = R1, RMB = L1) gives the camera to the mouse at
     * once: aiming with the mouse while holding a controller. */
    for (int i = 0; i < 6; i++) m = arb_step(&c, &rt, &a, t += 16.0, 0, 0, 0, 128, 128, 128, 128);
    g_keys[0x02] = 1;                                            /* RMB */
    m = arb_step(&c, &rt, &a, t += 16.0, 1, 0, 0, 128, 128, 128, 128);
    CHECK_EQ(m.use_r, 1);
    CHECK(m.rx > 128);
    keys_clear();

    /* 7. Camera keys: a press takes the camera like the mouse; keys held when
     * the controller takes it back still turn it while its stick rests, and
     * without the mouse's noise. */
    m = arb_step(&c, &rt, &a, t += 16.0, 0, 0, CTRL_CIRCLE, 128, 128, 128, 128);   /* controller's */
    press("L");
    m = arb_step(&c, &rt, &a, t += 16.0, 0, 0, 0, 128, 128, 128, 128);
    CHECK_EQ(m.use_r, 1);
    CHECK_EQ(m.rx, 255);
    m = arb_step(&c, &rt, &a, t += 16.0, 1, 0, CTRL_SQUARE, 128, 128, 128, 128);   /* controller button */
    CHECK_EQ(m.use_r, 2);
    CHECK_EQ(m.rx, 255);
    m = arb_step(&c, &rt, &a, t += 16.0, 0, 0, 0, 128, 128, 60, 128);              /* its stick out */
    CHECK_EQ(m.use_r, 0);
    CHECK_EQ(m.rx, 60);
    keys_clear();

    /* 8. Keyboard vs left stick: the last one used wins; held keys still move
     * while the controller's stick rests. */
    kbm_runtime_reset(&rt); kbm_arb_reset(&a);
    m = arb_step(&c, &rt, &a, t += 16.0, 0, 0, 0, 128, 128, 128, 128);
    press("W");
    m = arb_step(&c, &rt, &a, t += 16.0, 0, 0, 0, 128, 128, 128, 128);
    CHECK_EQ(m.use_l, 1);
    CHECK_EQ(m.ly, 0);
    m = arb_step(&c, &rt, &a, t += 16.0, 0, 0, 0, 0, 128, 128, 128);                /* stick left, W held */
    CHECK_EQ(m.use_l, 0);
    CHECK_EQ(m.lx, 0);
    CHECK_EQ(m.ly, 128);
    m = arb_step(&c, &rt, &a, t += 16.0, 0, 0, 0, 128, 128, 128, 128);              /* stick back, W held */
    CHECK_EQ(m.use_l, 1);
    CHECK_EQ(m.ly, 0);
    m = arb_step(&c, &rt, &a, t += 16.0, 0, 0, 0, 0, 128, 128, 128);                /* stick out again */
    CHECK_EQ(m.use_l, 0);
    keys_clear();
    m = arb_step(&c, &rt, &a, t += 16.0, 0, 0, 0, 0, 128, 128, 128);
    press("D");
    m = arb_step(&c, &rt, &a, t += 16.0, 0, 0, 0, 0, 128, 128, 128);                /* D pressed last */
    CHECK_EQ(m.use_l, 1);
    CHECK_EQ(m.lx, 255);
    keys_clear();

    /* 9. A controller appearing while the mouse is noisy starts with both sticks. */
    kbm_runtime_reset(&rt); kbm_arb_reset(&a);
    CHECK_EQ(arb_jitter_run(&c, &rt, &a, &t, 40, 1, 2, 128), 0);

    /* 10. Switches: mouse_takeover = 0 lets any motion take the camera (the
     * old behaviour for the mouse); last_device_wins = 0 is the old merge for
     * both sticks; no controller = no arbitration at all. */
    {
        KbmConfig z = c;
        z.mouse_takeover = 0.0f;
        kbm_runtime_reset(&rt); kbm_arb_reset(&a);
        m = arb_step(&z, &rt, &a, t += 16.0, 0, 0, 0, 128, 128, 255, 128);
        m = arb_step(&z, &rt, &a, t += 16.0, 1, 0, 0, 128, 128, 255, 128);
        CHECK_EQ(m.use_r, 1);
        z = c;
        z.last_device_wins = 0;
        kbm_runtime_reset(&rt); kbm_arb_reset(&a);
        press("W");
        m = arb_step(&z, &rt, &a, t += 16.0, 0, 0, 0, 0, 128, 128, 128);
        CHECK_EQ(m.use_l, 1);                                    /* keys override the stick */
        keys_clear();
        KbmOut o;
        int ul = -1, ur = -1;
        kbm_eval(&c, &rt, fake_down, NULL, t += 16.0, 5, 0, 0, &o);
        kbm_arbitrate(&c, &a, 0, 0, 128, 128, 128, 128, &o, 5, 0, t, &ul, &ur);
        CHECK_EQ(ur, 1);
        CHECK_EQ(a.started, 0);
    }

    /* 11. The settings parse. */
    char err[64];
    KbmConfig p;
    kbm_config_defaults(&p);
    CHECK_EQ(kbm_parse_line(&p, "last_device_wins = 0", err, sizeof err), 1);
    CHECK_EQ(p.last_device_wins, 0);
    CHECK_EQ(kbm_parse_line(&p, "mouse_takeover = 120", err, sizeof err), 1);
    CHECK_NEAR(p.mouse_takeover, 120.0, 1e-6);
    CHECK_EQ(kbm_parse_line(&p, "mouse_takeover = -3", err, sizeof err), -1);

    /* 12. The threshold is hand motion: at mouse_sensitivity 0.5 (a 1600 DPI
     * mouse turned down) it takes twice the counts. */
    {
        KbmConfig h = c;
        int t1 = -1, t2 = -1;
        kbm_runtime_reset(&rt); kbm_arb_reset(&a);
        arb_step(&h, &rt, &a, t += 16.0, 0, 0, 0, 128, 128, 128, 128);
        for (int i = 0; i < 40 && t1 < 0; i++)
            if (arb_step(&h, &rt, &a, t += 16.0, 8, 0, 0, 128, 128, 128, 128).use_r == 1) t1 = i;
        h.mouse_sens = 0.5f;
        kbm_runtime_reset(&rt); kbm_arb_reset(&a);
        arb_step(&h, &rt, &a, t += 16.0, 0, 0, 0, 128, 128, 128, 128);
        for (int i = 0; i < 40 && t2 < 0; i++)
            if (arb_step(&h, &rt, &a, t += 16.0, 8, 0, 0, 128, 128, 128, 128).use_r == 1) t2 = i;
        CHECK(t1 >= 4 && t1 <= 5);
        CHECK(t2 >= 2 * t1 - 1 && t2 <= 2 * t1 + 3);
    }
}

static void test_print(void)
{
    KbmConfig c;
    kbm_config_defaults(&c);
    FILE* f = tmpfile();
    if (!f) { printf("note: tmpfile() unavailable, print test skipped\n"); return; }
    kbm_print_bindings(&c, f, "[t]");
    char ln[400], all[8000];
    all[0] = 0;
    rewind(f);
    while (fgets(ln, sizeof ln, f)) strncat(all, ln, sizeof all - strlen(all) - 1);
    fclose(f);
    CHECK(strstr(all, "Cross") && strstr(all, "Space, Enter"));
    CHECK(strstr(all, "LStickUp") && strstr(all, "WheelUp"));
    CHECK(strstr(all, "sensitivity 1.00") != NULL);
    CHECK(strstr(all, "note:") == NULL);               /* defaults: no key on two inputs */
    CHECK(strstr(all, "each stick follows the device used last") != NULL);
    char err[64];
    kbm_parse_line(&c, "Square = Space", err, sizeof err);
    f = tmpfile();
    if (!f) return;
    kbm_print_bindings(&c, f, "[t]");
    all[0] = 0;
    rewind(f);
    while (fgets(ln, sizeof ln, f)) strncat(all, ln, sizeof all - strlen(all) - 1);
    fclose(f);
    CHECK(strstr(all, "note: key Space drives") != NULL);
}

int main(void)
{
    test_key_names();
    test_target_names();
    test_defaults();
    test_parse_lines();
    test_parse_text();
    test_text_prepare();
    test_eval_keys();
    test_axis_u8();
    test_wheel();
    test_mouse_speed();
    test_mouse_saturation();
    test_mouse_stop();
    test_mouse_small_motion();
    test_mouse_integral();
    test_mouse_stale();
    test_arbitration();
    test_print();
    printf("%s: %d checks, %d failure(s)\n", g_fail ? "FAILED" : "OK", g_checks, g_fail);
    return g_fail ? 1 : 0;
}
