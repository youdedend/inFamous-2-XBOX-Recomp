/*
 * ps3recomp - the settings store (libs/system/options.c) and its
 * comment-preserving ini editor (libs/system/opt_ini.h). No game data: the
 * files are written by the test into %TEMP%; with a config folder argument it
 * also round-trips every commented key of the project's own display.ini and
 * input.ini (read only) and checks the real parsers agree.
 *
 * From external/ps3recomp (Windows; the store's file layer is Win32 here):
 *   clang-cl /nologo /W3 -D_CRT_SECURE_NO_WARNINGS -I include -I libs/system -I libs/video
 *     -I libs/input libs/system/tests/test_options_store.c libs/system/options.c /Fe:T/tos.exe
 *   T/tos.exe [<project>\config]
 * The suite starts itself again for the cases that need a fresh process
 * (OPTIONS_CONFIG=none, a new options.ini from the template, a UTF-16 file).
 *
 * Covers: in-place edits keep comments, columns, line endings and encodings;
 * section-scoped edits; the layers (default < display.ini/input.ini <
 * options.ini < env) and where each value came from; env locks (single and
 * multi variables) are refused and never saved; save on every change, and a
 * file set back to its values is byte-identical; reset goes to what the lower
 * layers give; presets apply / are detected / PS3 Original = defaults;
 * callbacks once per change (setter and render point), none on a no-op; late
 * registration; restart-pending; the system pause API; the layer text the
 * home parsers read (display_cfg.h, pad_kbm.h agree).
 */
#include "ps3emu/options.h"
#include "opt_ini.h"
#include "display_cfg.h"
#include "pad_kbm.h"

#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#ifdef _WIN32
#include <windows.h>
#include <process.h>
#endif

static int g_fail, g_checks;
#define CHECK(c) do { g_checks++; if (!(c)) { printf("FAIL %s:%d  %s\n", __FILE__, __LINE__, #c); g_fail++; } } while (0)
#define CHECK_STR(a, b) do { const char* _a = (a); const char* _b = (b); g_checks++; \
    if (!_a || strcmp(_a, _b)) { printf("FAIL %s:%d  %s = \"%s\", want \"%s\"\n", __FILE__, __LINE__, #a, \
                                        _a ? _a : "(null)", _b); g_fail++; } } while (0)
#define CHECK_EQ(a, b) do { long _a = (long)(a), _b = (long)(b); g_checks++; \
    if (_a != _b) { printf("FAIL %s:%d  %s = %ld, want %ld\n", __FILE__, __LINE__, #a, _a, _b); g_fail++; } } while (0)

/* ---------------------------------------------------------------- stubs: libs/input/cellPad.c */
static int g_icpt_on = -1, g_icpt_flag = -1, g_icpt_calls;
void cellPad_host_intercept(int on, int report_flag) { g_icpt_on = on; g_icpt_flag = report_flag; g_icpt_calls++; }
int  cellPad_host_intercepted(void) { return g_icpt_on == 1; }

/* ---------------------------------------------------------------- helpers */
static char g_dir[1024];

static void path_of(const char* name, char* out, size_t n) { snprintf(out, n, "%s\\%s", g_dir, name); }

static void write_bytes(const char* name, const void* b, size_t n)
{
    char p[1100];
    path_of(name, p, sizeof p);
    FILE* f = fopen(p, "wb");
    if (!f) { printf("cannot write %s\n", p); exit(2); }
    fwrite(b, 1, n, f);
    fclose(f);
}
static void write_text(const char* name, const char* t) { write_bytes(name, t, strlen(t)); }

static char* read_bytes(const char* path, size_t* n)
{
    FILE* f = fopen(path, "rb");
    if (!f) { *n = 0; return NULL; }
    fseek(f, 0, SEEK_END); long sz = ftell(f); fseek(f, 0, SEEK_SET);
    char* b = (char*)malloc((size_t)sz + 1);
    *n = fread(b, 1, (size_t)sz, f);
    b[*n] = 0;
    fclose(f);
    return b;
}
static char* read_file(const char* name)
{
    char p[1100]; size_t n;
    path_of(name, p, sizeof p);
    return read_bytes(p, &n);
}
static int file_exists(const char* name)
{
    char p[1100];
    path_of(name, p, sizeof p);
    FILE* f = fopen(p, "rb");
    if (f) fclose(f);
    return f != NULL;
}

/* lines that differ (line by line); show prints them */
static int diff_lines(const char* a, const char* b, int show)
{
    int d = 0, ln = 1;
    while (*a || *b) {
        const char* ea = a; while (*ea && *ea != '\n') ea++;
        const char* eb = b; while (*eb && *eb != '\n') eb++;
        if ((ea - a) != (eb - b) || memcmp(a, b, (size_t)(ea - a))) {
            d++;
            if (show) printf("    line %d:\n      - %.*s\n      + %.*s\n", ln, (int)(ea - a), a, (int)(eb - b), b);
        }
        a = *ea ? ea + 1 : ea; b = *eb ? eb + 1 : eb; ln++;
    }
    return d;
}

static void setenv_(const char* k, const char* v) { _putenv_s(k, v ? v : ""); }

static int run_child(const char* self, const char* mode)
{
    char cmd[1400];
    snprintf(cmd, sizeof cmd, "\"\"%s\" %s\"", self, mode);
    fflush(stdout);
    return system(cmd);
}

/* ---------------------------------------------------------------- part A: the ini editor */
static void test_ini(void)
{
    ini_buf o = {0}, o2 = {0};
    printf("A. ini editor\n");
    /* insertion lands inside its section */
    CHECK_EQ(ini_set("[a]\nx = 1\n\n[b]\ny = 2\n", "a", "z", "3", &o), INI_SET_APPENDED);
    CHECK_STR(o.p, "[a]\nx = 1\nz = 3\n\n[b]\ny = 2\n");
    /* section scope: the [graphics] line is someone else's */
    CHECK_EQ(ini_set("[graphics]\r\nfps_cap = 1\r\n[performance]\r\n# fps_cap = 0\r\n", "performance", "fps_cap", "60", &o),
             INI_SET_UNCOMMENTED);
    CHECK_STR(o.p, "[graphics]\r\nfps_cap = 1\r\n[performance]\r\nfps_cap = 60\r\n");
    /* without a section (display.ini / input.ini): the last active line anywhere */
    CHECK_EQ(ini_set("[x]\nk = 1\n[y]\nk = 2\n", NULL, "k", "3", &o), INI_SET_REPLACED);
    CHECK_STR(o.p, "[x]\nk = 1\n[y]\nk = 3\n");
    /* in place: the trailing comment keeps its column, CRLF stays */
    CHECK_EQ(ini_set("[mouse]\r\nmouse_sensitivity = 2.25   # my value\r\n", "mouse", "mouse_sensitivity", "1.5", &o),
             INI_SET_REPLACED);
    CHECK_STR(o.p, "[mouse]\r\nmouse_sensitivity = 1.5    # my value\r\n");
    CHECK_EQ(ini_reset(o.p, "mouse", "mouse_sensitivity", "1.0", &o2), 1);
    CHECK_STR(o2.p, "[mouse]\r\n# mouse_sensitivity = 1.0    # my value\r\n");
    /* same value: unchanged */
    CHECK_EQ(ini_set("a = 1\n", NULL, "a", "1", &o), INI_SET_UNCHANGED);
    /* a missing section is created at the end, with the file's line ending */
    CHECK_EQ(ini_set("[graphics]\r\nanisotropy = 16\r\n", "overlay", "menu_key", "F1", &o), INI_SET_APPENDED);
    CHECK_STR(o.p, "[graphics]\r\nanisotropy = 16\r\n\r\n[overlay]\r\nmenu_key = F1\r\n");
    CHECK_EQ(ini_set("", "graphics", "anisotropy", "16", &o), INI_SET_APPENDED);
    CHECK_STR(o.p, "[graphics]\nanisotropy = 16\n");
    /* names ignore case, '_', '-', blanks; prose comments are not keys */
    CHECK_EQ(ini_set("# Note: x = 1 here\n# set Mouse-Sensitivity=2\n# MOUSE_SENSITIVITY = 1.0\n", NULL,
                     "mouse_sensitivity", "3", &o), INI_SET_UNCOMMENTED);
    CHECK_STR(o.p, "# Note: x = 1 here\n# set Mouse-Sensitivity=2\nMOUSE_SENSITIVITY = 3\n");
    /* ini_get: last active line, aliases, section scope, line numbers */
    {
        char v[32];
        const char* t = "[mouse]\nsensitivity = 2\n[graphics]\nmouse_sensitivity = 9\n";
        CHECK_EQ(ini_get(t, "mouse", "mouse_sensitivity", "sensitivity", v, sizeof v), 2);
        CHECK_STR(v, "2");
        CHECK_EQ(ini_get(t, NULL, "mouse_sensitivity", "sensitivity", v, sizeof v), 4);
        CHECK_STR(v, "9");
        CHECK_EQ(ini_get(t, "display", "mouse_sensitivity", NULL, v, sizeof v), 0);
    }
    /* aliases: the active line ini_get reads is the one set (its name kept), and a
     * reset comments out every spelling -- else the old value came back next launch */
    {
        const char* t = "[performance]\r\nframe_limit = 30   # mine\r\n";
        CHECK_EQ(ini_set_a(t, "performance", "fps_cap", "frame_limit", "60", &o), INI_SET_REPLACED);
        CHECK_STR(o.p, "[performance]\r\nframe_limit = 60   # mine\r\n");
        CHECK_EQ(ini_reset_a(o.p, "performance", "fps_cap", "frame_limit", "0", &o2), 1);
        CHECK_STR(o2.p, "[performance]\r\n# frame_limit = 0    # mine\r\n");
        char v[16];
        CHECK_EQ(ini_get(o2.p, "performance", "fps_cap", "frame_limit", v, sizeof v), 0);
        CHECK_EQ(ini_reset_a("[p]\nfps_cap = 5\nframe_limit = 7\n", "p", "fps_cap", "frame_limit", "0", &o2), 2);
        CHECK_STR(o2.p, "[p]\n# fps_cap = 0\n# frame_limit = 0\n");
        CHECK_EQ(ini_set_a("[p]\n# frame_limit = 0\n", "p", "fps_cap", "frame_limit", "40", &o), INI_SET_UNCOMMENTED);
        CHECK_STR(o.p, "[p]\nframe_limit = 40\n");
        /* without aliases an alias line is not this key */
        CHECK_EQ(ini_set(t, "performance", "fps_cap", "60", &o), INI_SET_APPENDED);
        CHECK_STR(o.p, "[performance]\r\nframe_limit = 30   # mine\r\nfps_cap = 60\r\n");
    }
    /* encodings round-trip byte for byte */
    {
        ini_buf u = {0}, t = {0}, back = {0};
        const char* src = "# Caf\xC3\xA9 \xE2\x80\x94 comment \xF0\x9F\x98\x80\r\n[display]\r\n# aspect     = auto\r\n";
        for (int enc = INI_ENC_UTF8; enc <= INI_ENC_UTF16BE; enc++) {
            ini_text_encode(src, enc, &u);
            CHECK_EQ(ini_text_decode((const unsigned char*)u.p, u.n, &t), enc);
            CHECK_STR(t.p, src);
            ini_text_encode(t.p, enc, &back);
            CHECK(back.n == u.n && !memcmp(back.p, u.p, u.n));
        }
        ini_buf_free(&u); ini_buf_free(&t); ini_buf_free(&back);
    }
    ini_buf_free(&o); ini_buf_free(&o2);
}

/* every commented key of a shipped file: set, then reset, byte-identical */
static void test_shipped(const char* dir)
{
    char p[1100];
    printf("A2. the project's display.ini / input.ini (read only): %s\n", dir);
    const char* names[2] = { "display.ini", "input.ini" };
    int keys = 0;
    for (int f = 0; f < 2; f++) {
        size_t n;
        snprintf(p, sizeof p, "%s\\%s", dir, names[f]);
        char* raw = read_bytes(p, &n);
        if (!raw) { printf("  cannot read %s\n", p); CHECK(0); continue; }
        ini_buf t = {0}, o = {0}, o2 = {0};
        ini_text_decode((const unsigned char*)raw, n, &t);
        const char* end = t.p + strlen(t.p);
        for (const char* q = t.p; q < end; ) {
            size_t len, eol;
            const char* nx = ini_next_line(q, end, &len, &eol);
            ini_line L; ini_parse_line(q, len, &L);
            if (L.kind == INI_L_CKEY) {
                char key[64], dv[96];
                size_t kn = L.name_e - L.name_b; if (kn >= sizeof key) kn = sizeof key - 1;
                memcpy(key, q + L.name_b, kn); key[kn] = 0;
                size_t vn = L.val_e - L.val_b; if (vn >= sizeof dv) vn = sizeof dv - 1;
                memcpy(dv, q + L.val_b, vn); dv[vn] = 0;
                if (ini_set(t.p, NULL, key, "X", &o) == INI_SET_UNCOMMENTED) {
                    int d = diff_lines(t.p, o.p, 0);
                    if (d != 1) { printf("    %s: %d lines changed\n", key, d); CHECK(d == 1); }
                    if (f == 0) {   /* the real display.ini parser sees it */
                        static DisplayCfg c; static char b[32768];
                        memset(&c, 0, sizeof c);
                        snprintf(b, sizeof b, "%s", o.p);
                        dcfg_parse_text(&c, b, 0, NULL, NULL);
                        CHECK_STR(dcfg_get(&c, key), "X");
                    }
                    CHECK_EQ(ini_reset(o.p, NULL, key, dv, &o2), 1);
                    if (!(o2.n == strlen(t.p) && !memcmp(o2.p, t.p, o2.n))) {
                        printf("    %s: reset not byte-identical\n", key); diff_lines(t.p, o2.p, 1); CHECK(0);
                    }
                    keys++;
                }
            }
            q = nx;
        }
        /* input.ini: the real kbm parser reads an edit */
        if (f == 1) {
            CHECK_EQ(ini_set(t.p, NULL, "mouse_sensitivity", "1.5", &o), INI_SET_UNCOMMENTED);
            KbmConfig k; kbm_config_defaults(&k);
            CHECK_EQ(kbm_parse_text(&k, o.p, 0, NULL, NULL), 0);
            CHECK(fabs(k.mouse_sens - 1.5f) < 1e-6);
        }
        ini_buf_free(&t); ini_buf_free(&o); ini_buf_free(&o2);
        free(raw);
    }
    printf("    %d commented keys set and reset\n", keys);
    CHECK(keys >= 40);
}

/* ---------------------------------------------------------------- part B: the store */
static int g_set_calls, g_render_calls;
static char g_last_old[96], g_last_new[96];
static void on_set(opt_id id, const char* o, const char* n, void* u)
{
    (void)id; (void)u; g_set_calls++;
    snprintf(g_last_old, sizeof g_last_old, "%s", o); snprintf(g_last_new, sizeof g_last_new, "%s", n);
}
static void on_render(opt_id id, const char* o, const char* n, void* u)
{
    (void)id; (void)u; g_render_calls++;
    snprintf(g_last_old, sizeof g_last_old, "%s", o); snprintf(g_last_new, sizeof g_last_new, "%s", n);
}

static const char* kDisplayIni =
    "# test display.ini\r\n"
    "[display]\r\n"
    "# aspect = auto\r\n"
    "fullscreen = 0\r\n"
    "# window = auto\r\n"
    "monitor = 2\r\n"
    "show_fps = 1\r\n";
static const char* kInputIni =
    "[mouse]\r\n"
    "# mouse_sensitivity = 1.0\r\n"
    "mouse_invert_y = 1\r\n"
    "[controller]\r\n"
    "# deadzone = auto\r\n"
    "rumble = 50\r\n";
static const char* kOptionsIni =
    "# my options\r\n"
    "[performance]\r\n"
    "fps_cap = 60          # capped\r\n"
    "# vsync = 1\r\n"
    "[graphics]\r\n"
    "# anisotropy = game\r\n"
    "late_key = b\r\n"
    "[display]\r\n"
    "monitor = 1       ; back to the first\r\n"
    "[mouse]\r\n"
    "mouse_sensitivity = 2.5\r\n";

static const opt_def kLate = { "late_key", NULL, "options", "graphics", "Test", "Test", "Late", "",
    OPT_ENUM, OPT_LIVE, "a|b", "A|B", 0, 0, 0, "a", NULL, NULL, { NULL, NULL, NULL, NULL, NULL }, 0, "test", NULL };
static const opt_def kQ = { "test_q", NULL, "options", "graphics", "Test", "Test", "Quality", "",
    OPT_INT, OPT_FRAME, NULL, NULL, 0, 4, 1, "0", NULL, NULL, { "0", "1", "2", "3", "4" }, 0, "test", NULL };
/* the overlay's FPS counter row: an off / on enum whose home is display.ini's show_fps (the window menu's key) */
static const opt_def kFpsRow = { "fps_counter", "show_fps", "display", "overlay", "Frame", "Counter", "FPS", "",
    OPT_ENUM, OPT_LIVE, "off|on|detailed", NULL, 0, 0, 0, "off", NULL, "DISPLAY_CFG", { NULL, NULL, NULL, NULL, NULL },
    0, "test", NULL };
static const opt_def kBadDefault = { "bad_default", NULL, "options", "graphics", "Test", "Test", "Bad", "",
    OPT_INT, OPT_LIVE, NULL, NULL, 0, 4, 1, "9", NULL, NULL, { NULL, NULL, NULL, NULL, NULL }, 0, "test", NULL };

static void test_store(const char* self)
{
    char opath[1100], v[96];
    printf("B. the store: layers, env locks, saving, presets, callbacks\n");
    write_text("display.ini", kDisplayIni);
    write_text("input.ini", kInputIni);
    write_text("options.ini", kOptionsIni);
    write_text("options.ini.tmp", "junk left by a crash");      /* must not matter */
    char p[1100];
    path_of("display.ini", p, sizeof p); setenv_("DISPLAY_CONFIG", p);
    path_of("input.ini", p, sizeof p);   setenv_("PAD_CONFIG", p);
    path_of("options.ini", opath, sizeof opath); setenv_("OPTIONS_CONFIG", opath);
    setenv_("PRESENT_SYNC", "2");
    setenv_("DISPLAY_CFG", "window=1920x810|dpi_aware=1");
    setenv_("OPTIONS_CFG", "pause_mode=off");
    setenv_("PAD_DEADZONE", "");
    setenv_("TEX_ANISO", "16");   /* the game's CONTROL0 anisotropy switch: must not touch the row */

    /* layers and sources */
    const opt_id fps = opt_find("fps_cap"), vs = opt_find("vsync"), win = opt_find("window"),
                 mon = opt_find("monitor"), inv = opt_find("mouse_invert_y"), rum = opt_find("rumble"),
                 an = opt_find("anisotropy"), pm = opt_find("pause_mode"), fs = opt_find("fullscreen"),
                 ms = opt_find("sensitivity"), dz = opt_find("deadzone");
    CHECK(fps >= 0 && vs >= 0 && win >= 0 && mon >= 0 && inv >= 0 && rum >= 0 && an >= 0 && pm >= 0 && fs >= 0);
    CHECK(ms >= 0 && ms == opt_find("mouse_sensitivity") && ms == opt_find("Mouse-Sensitivity"));
    CHECK_EQ(opt_find("no_such_key"), -1);
    const char* where; int line;
    CHECK_EQ(opt_i(fps), 60);
    CHECK_EQ(opt_source(fps, &where, &line), OPT_SRC_FILE); CHECK_EQ(line, 3);
    CHECK_EQ(opt_i(vs), 2);   CHECK_EQ(opt_source(vs, &where, &line), OPT_SRC_ENV); CHECK_STR(where, "PRESENT_SYNC");
    opt_text(win, v, sizeof v); CHECK_STR(v, "1920x810");
    CHECK(opt_locked(win, &where)); CHECK_STR(where, "DISPLAY_CFG");
    opt_text(mon, v, sizeof v); CHECK_STR(v, "1");                        /* options.ini over display.ini */
    CHECK_EQ(opt_source(mon, &where, &line), OPT_SRC_FILE);
    CHECK_EQ(opt_i(inv), 1);  CHECK_EQ(opt_source(inv, &where, &line), OPT_SRC_HOME); CHECK_EQ(line, 3);
    CHECK_EQ(opt_i(rum), 50);
    CHECK(opt_f(ms) == 2.5);                                              /* options.ini [mouse] */
    CHECK_EQ(opt_i(an), 0);   CHECK(opt_is_default(an));   CHECK(!opt_locked(an, NULL));   /* TEX_ANISO is not its env */
    CHECK_EQ(opt_i(fs), 0);   CHECK(opt_is_default(fs));                  /* explicit default in display.ini */
    CHECK_EQ(opt_i(dz), -1);                                              /* "auto": the first extra word */
    CHECK_EQ(opt_i(pm), 1);   CHECK(opt_locked(pm, &where)); CHECK_STR(where, "OPTIONS_CFG");
    CHECK(!opt_locked(fps, NULL));

    /* the layers the home parsers read */
    {
        const char* ld = opt_layer_text("display");
        CHECK(strstr(ld, "monitor = 1") != NULL);
        CHECK(strstr(ld, "fps_cap") == NULL && strstr(ld, "mouse_sensitivity") == NULL);
        static DisplayCfg c; static char b[8192];
        memset(&c, 0, sizeof c);
        snprintf(b, sizeof b, "%s", kDisplayIni); dcfg_parse_text(&c, b, 0, NULL, NULL);
        CHECK_EQ(dcfg_parse_text(&c, ld, 0, NULL, NULL), 0);
        CHECK_STR(dcfg_get(&c, "monitor"), "1");
        CHECK_STR(dcfg_get(&c, "fullscreen"), "0");
        CHECK(dcfg_get(&c, "fpscap") == NULL);
        const char* li = opt_layer_text("input");
        CHECK(strstr(li, "mouse_sensitivity = 2.5") != NULL && strstr(li, "monitor") == NULL);
        KbmConfig k; kbm_config_defaults(&k);
        CHECK_EQ(kbm_parse_text(&k, li, 0, NULL, NULL), 0);
        CHECK(fabs(k.mouse_sens - 2.5f) < 1e-6);
        CHECK_STR(opt_layer_text("nothing"), "");
    }

    /* registration rules */
    CHECK_EQ(opt_register(&kBadDefault), -1);
    {
        opt_def dup = kLate; dup.key = "FPS-Cap";
        CHECK_EQ(opt_register(&dup), -1);
    }
    const opt_id late = opt_register(&kLate);                             /* resolves from options.ini */
    CHECK(late >= 0);
    opt_text(late, v, sizeof v); CHECK_STR(v, "b");
    CHECK_EQ(opt_source(late, &where, &line), OPT_SRC_FILE);
    const opt_id q = opt_register(&kQ);
    CHECK(q >= 0);
    /* an enum with off / on choices takes the bool words: display.ini "show_fps = 1" is fps_counter = on */
    {
        const opt_id fr = opt_register(&kFpsRow);
        CHECK(fr >= 0);
        opt_text(fr, v, sizeof v); CHECK_STR(v, "on");
        CHECK_EQ(opt_source(fr, &where, &line), OPT_SRC_HOME); CHECK_EQ(line, 7);
        CHECK(!opt_locked(fr, NULL));
        CHECK_EQ(opt_set(fr, "1"), OPT_SET_SAME);
        CHECK_EQ(opt_set(fr, "Yes"), OPT_SET_SAME);
        CHECK_EQ(opt_set(late, "1"), OPT_SET_REFUSED);                      /* a|b has no on / off */
        CHECK_EQ(opt_set(late, "true"), OPT_SET_REFUSED);
    }

    /* changes: saved at once, one line each, comments kept */
    CHECK(opt_watch(fps, on_set, NULL, OPT_ON_SETTER));
    CHECK(opt_watch(an, on_render, NULL, OPT_ON_RENDER));
    const unsigned g0 = opt_generation();
    CHECK_EQ(opt_set(fps, "30"), OPT_SET_CHANGED);
    CHECK_EQ(g_set_calls, 1); CHECK_STR(g_last_old, "60"); CHECK_STR(g_last_new, "30");
    CHECK(opt_generation() != g0);
    CHECK_EQ(opt_i(fps), 30);
    CHECK_EQ(opt_set(fps, "30.0"), OPT_SET_SAME);                         /* the same number */
    CHECK_EQ(g_set_calls, 1);
    CHECK_EQ(opt_set(fps, "abc"), OPT_SET_REFUSED);
    CHECK_EQ(opt_set(fps, "1001"), OPT_SET_REFUSED);
    CHECK_EQ(opt_set(opt_find("volume"), "12.5"), OPT_SET_REFUSED);       /* an INT row */
    CHECK_EQ(opt_set(fps, "37.5"), OPT_SET_CHANGED);                      /* fps_cap is FLOAT: half of 75 Hz */
    CHECK(fabs(opt_f(fps) - 37.5) < 1e-9);
    CHECK_EQ(opt_set(fps, "30"), OPT_SET_CHANGED);
    CHECK_EQ(g_set_calls, 3);
    {
        char* t = read_file("options.ini");
        CHECK(t && strstr(t, "fps_cap = 30          # capped\r\n") != NULL);
        CHECK_EQ(diff_lines(kOptionsIni, t, 1), 1);
        free(t);
    }
    CHECK_EQ(opt_set(vs, "0"), OPT_SET_REFUSED);                          /* env-locked */
    CHECK_EQ(opt_i(vs), 2);
    CHECK_EQ(opt_set(an, "16"), OPT_SET_CHANGED);
    CHECK_EQ(g_render_calls, 0);                                          /* queued for the render point */
    CHECK_EQ(opt_i(an), 4);
    opt_render_point();
    CHECK_EQ(g_render_calls, 1); CHECK_STR(g_last_old, "game"); CHECK_STR(g_last_new, "16");
    opt_render_point();
    CHECK_EQ(g_render_calls, 1);                                          /* once */
    CHECK_EQ(opt_set(an, "banana"), OPT_SET_REFUSED);
    {
        char* t = read_file("options.ini");
        CHECK(t && strstr(t, "\r\nanisotropy = 16\r\n") != NULL);
        CHECK_EQ(diff_lines(kOptionsIni, t, 0), 2);
        CHECK(strstr(t, "\r\nvsync") == NULL);                            /* a locked row is never written */
        free(t);
    }
    CHECK(!file_exists("options.ini.tmp"));                               /* replaced, not left behind */

    /* reset: what the layers below options.ini give */
    CHECK_EQ(opt_reset(fps), OPT_SET_CHANGED);
    CHECK_EQ(opt_i(fps), 0);
    CHECK_EQ(opt_reset(mon), OPT_SET_CHANGED);
    opt_text(mon, v, sizeof v); CHECK_STR(v, "2");                        /* display.ini's */
    {
        char* t = read_file("options.ini");
        CHECK(t && strstr(t, "\r\n# fps_cap = 0 ") != NULL && strstr(t, "# capped\r\n") != NULL);
        CHECK(t && strstr(t, "\r\n# monitor = primary ; back to the first\r\n") != NULL);
        CHECK(t && !ini_get(t, "performance", "fps_cap", NULL, v, sizeof v));
        free(t);
    }
    /* set back to the file's values: byte-identical */
    CHECK_EQ(opt_set(fps, "60"), OPT_SET_CHANGED);
    CHECK_EQ(opt_set(mon, "1"), OPT_SET_CHANGED);
    CHECK_EQ(opt_set(an, "game"), OPT_SET_CHANGED);
    {
        char* t = read_file("options.ini");
        CHECK(t && !strcmp(t, kOptionsIni));
        if (t && strcmp(t, kOptionsIni)) diff_lines(kOptionsIni, t, 1);
        free(t);
    }
    /* a value equal to the home file's needs no options.ini line */
    CHECK_EQ(opt_set(inv, "0"), OPT_SET_CHANGED);
    CHECK_EQ(opt_set(inv, "1"), OPT_SET_CHANGED);
    {
        char* t = read_file("options.ini");
        CHECK(t && !ini_get(t, "mouse", "mouse_invert_y", NULL, v, sizeof v));   /* no active line */
        free(t);
    }
    /* reset of a row that options.ini sets to its default: commented out */
    CHECK_EQ(opt_set(ms, "1.0"), OPT_SET_CHANGED);
    {
        char* t = read_file("options.ini");
        CHECK(t && strstr(t, "\r\n# mouse_sensitivity = 1.0\r\n") != NULL);
        free(t);
    }

    /* presets */
    CHECK_EQ(opt_preset_current(), OPT_PRESET_PS3);
    CHECK_EQ(opt_preset_apply(OPT_PRESET_HIGH), 5);       /* anisotropy 16, aa fast, sharpen 25, shadow soft, test_q 3 */
    CHECK_EQ(opt_preset_current(), OPT_PRESET_HIGH);
    CHECK_EQ(opt_i(an), 4); CHECK_EQ(opt_i(q), 3);
    {   /* the post-processing rows (rsx_postfx.h): off / 0 by default and in PS3 Original */
        const opt_id aa = opt_find("aa"), sh = opt_find("sharpening");
        CHECK(aa >= 0 && sh >= 0);
        CHECK_EQ(opt_i(aa), 1); CHECK_EQ(opt_i(sh), 25);
        CHECK(opt_find("anti_aliasing") == aa);
        CHECK_EQ(opt_set(sh, "101"), OPT_SET_REFUSED);
        CHECK_EQ(opt_set(aa, "high"), OPT_SET_REFUSED);
        const opt_def* d = opt_def_of(aa);
        CHECK(d && d->apply == OPT_FRAME && !strcmp(d->env, "GFX_AA") && !strcmp(d->dflt, "off"));
        d = opt_def_of(sh);
        CHECK(d && d->apply == OPT_FRAME && !strcmp(d->env, "GFX_SHARPEN") && !strcmp(d->dflt, "0"));
    }
    {   /* shadow filtering (rsx_fp_set_shadow_filter): a restart row, ps3 = the PS3 kernel (today's HLSL) */
        const opt_id sf = opt_find("shadow_filter");
        CHECK(sf >= 0 && opt_find("shadow_filtering") == sf && opt_find("shadow softness") == sf);
        CHECK_EQ(opt_i(sf), 1);                                            /* High: soft */
        const opt_def* d = opt_def_of(sf);
        CHECK(d && d->apply == OPT_RESTART && d->type == OPT_ENUM && !strcmp(d->env, "GFX_SHADOW_FILTER") &&
              !strcmp(d->dflt, "ps3") && !strcmp(d->values, "ps3|soft|softer") && !strcmp(d->labels, "PS3|Soft|Softer") &&
              !strcmp(d->tab, "Graphics") && !strcmp(d->group, "Shadows") && (d->flags & OPT_F_ENHANCEMENT) &&
              !strcmp(d->preset[OPT_PRESET_PS3], "ps3") && !strcmp(d->preset[OPT_PRESET_LOW], "ps3") &&
              !strcmp(d->preset[OPT_PRESET_MED], "ps3") && !strcmp(d->preset[OPT_PRESET_HIGH], "soft") &&
              !strcmp(d->preset[OPT_PRESET_ULTRA], "softer"));
        CHECK_EQ(opt_restart_pending_row(sf), 1);                         /* High changed it: next launch */
        CHECK_EQ(opt_set(sf, "blurry"), OPT_SET_REFUSED);
        CHECK_EQ(opt_set(sf, "1"), OPT_SET_REFUSED);                      /* the store's words only */
        CHECK_EQ(opt_set(sf, "Softer"), OPT_SET_CHANGED);
        char t[32];
        opt_text(sf, t, sizeof t);
        CHECK_STR(t, "softer");
        CHECK_EQ(opt_set(sf, "soft"), OPT_SET_CHANGED);                   /* back to High's value */
    }
    {   /* the window-sized present (rsx_upscale.h): restart rows, off / 0 = today's swap chain */
        const opt_id up = opt_find("upscale"), vr = opt_find("vrr");
        CHECK(up >= 0 && vr >= 0);
        CHECK(opt_find("upscaling") == up && opt_find("variable_refresh") == vr && opt_find("freesync") == vr);
        CHECK(opt_is_default(up) && opt_is_default(vr));
        CHECK_EQ(opt_i(up), 0); CHECK_EQ(opt_i(vr), 0);
        const opt_def* d = opt_def_of(up);
        CHECK(d && d->apply == OPT_RESTART && !strcmp(d->env, "GFX_UPSCALE") && !strcmp(d->dflt, "off") &&
              d->type == OPT_ENUM && !strcmp(d->values, "off|bilinear|bicubic|lanczos") &&
              d->preset[OPT_PRESET_PS3] && !strcmp(d->preset[OPT_PRESET_PS3], "off") && !d->preset[OPT_PRESET_HIGH] &&
              !strcmp(d->tab, "Graphics"));
        d = opt_def_of(vr);
        CHECK(d && d->apply == OPT_RESTART && !strcmp(d->env, "PRESENT_VRR") && !strcmp(d->dflt, "0") &&
              d->type == OPT_BOOL && !strcmp(d->tab, "Frame"));
        CHECK_EQ(opt_set(up, "sharp"), OPT_SET_REFUSED);
        CHECK_EQ(opt_set(up, "Lanczos"), OPT_SET_CHANGED);
        CHECK_EQ(opt_i(up), 3);
        char t[32];
        opt_text(up, t, sizeof t);
        CHECK_STR(t, "lanczos");
        CHECK_EQ(opt_restart_pending_row(up), 1);
        CHECK_EQ(opt_set(vr, "on"), OPT_SET_CHANGED);
        CHECK_EQ(opt_i(vr), 1);
        CHECK_EQ(opt_restart_pending_row(vr), 1);
        CHECK_EQ(opt_reset(up), OPT_SET_CHANGED);
        CHECK_EQ(opt_reset(vr), OPT_SET_CHANGED);
        CHECK(opt_is_default(up) && opt_is_default(vr) && !opt_restart_pending_row(up));
    }
    CHECK_EQ(opt_set(q, "2"), OPT_SET_CHANGED);
    CHECK_EQ(opt_preset_current(), -1);                                   /* custom */
    CHECK(opt_preset_apply(OPT_PRESET_PS3) > 0);
    CHECK_EQ(opt_preset_current(), OPT_PRESET_PS3);
    for (opt_id i = 0; i < opt_count(); i++) {                            /* PS3 Original == defaults */
        const opt_def* d = opt_def_of(i);
        if (!d->preset[OPT_PRESET_PS3]) continue;
        CHECK(opt_is_default(i));
        if (!opt_is_default(i)) printf("    %s is not at its default after PS3 Original\n", d->key);
    }
    opt_render_point();          /* since the last one: 16 -> game -> 16 -> game, one call */
    CHECK_EQ(g_render_calls, 2); CHECK_STR(g_last_old, "16"); CHECK_STR(g_last_new, "game");
    CHECK_EQ(opt_set(an, "4"), OPT_SET_CHANGED);
    CHECK_EQ(opt_set(an, "game"), OPT_SET_CHANGED);
    opt_render_point();          /* back where it was at the last render point: no call */
    CHECK_EQ(g_render_calls, 2);

    /* restart-pending */
    const opt_id tear = opt_find("tearing");
    CHECK_EQ(opt_restart_pending(), 0);
    CHECK_EQ(opt_set(tear, "on"), OPT_SET_CHANGED);
    CHECK_EQ(opt_restart_pending(), 1);
    CHECK_EQ(opt_set(tear, "0"), OPT_SET_CHANGED);
    CHECK_EQ(opt_restart_pending(), 0);

    /* every built-in row: its default parses, PS3 preset = default */
    for (opt_id i = 0; i < opt_count(); i++) {
        const opt_def* d = opt_def_of(i);
        CHECK(d && d->key && d->dflt && d->home && d->section && d->label);
    }

    /* the system pause API: pause_mode is locked to off here, so no flag */
    CHECK_EQ(options_intercepted(), 0);
    options_set_intercepted(1);
    CHECK_EQ(options_intercepted(), 1); CHECK_EQ(g_icpt_on, 1); CHECK_EQ(g_icpt_flag, 0);
    options_set_intercepted(1);
    CHECK_EQ(g_icpt_calls, 1);                                            /* no-op */
    options_set_intercepted(0);
    CHECK_EQ(options_intercepted(), 0); CHECK_EQ(g_icpt_on, 0); CHECK_EQ(g_icpt_calls, 2);

    /* fresh processes */
    printf("B2. a new options.ini from the template\n");
    path_of("new_options.ini", p, sizeof p);
    remove(p);
    setenv_("OPTIONS_CONFIG", p);
    CHECK_EQ(run_child(self, "--child-new"), 0);
    CHECK_EQ(run_child(self, "--child-readback"), 0);
    printf("B3. OPTIONS_CONFIG=none\n");
    setenv_("OPTIONS_CONFIG", "none");
    CHECK_EQ(run_child(self, "--child-none"), 0);
    printf("B4. a UTF-16 options.ini (PowerShell 5) stays UTF-16\n");
    {
        ini_buf u = {0};
        ini_text_encode("[performance]\r\n# fps_cap = 0\r\n# caf\xC3\xA9\r\n", INI_ENC_UTF16LE, &u);
        write_bytes("u16_options.ini", u.p, u.n);
        ini_buf_free(&u);
    }
    path_of("u16_options.ini", p, sizeof p);
    setenv_("OPTIONS_CONFIG", p);
    CHECK_EQ(run_child(self, "--child-utf16-edit"), 0);
    printf("B5. pause_mode = system reports the flag\n");
    setenv_("OPTIONS_CFG", "");
    setenv_("OPTIONS_CONFIG", "none");
    CHECK_EQ(run_child(self, "--child-pause"), 0);
    printf("B6. a key the user spelt with an alias: set and reset edit that line\n");
    write_text("alias_options.ini", "[performance]\r\nframe_limit = 30 # mine\r\n");
    path_of("alias_options.ini", p, sizeof p);
    setenv_("OPTIONS_CONFIG", p);
    CHECK_EQ(run_child(self, "--child-alias"), 0);
    CHECK_EQ(run_child(self, "--child-alias-readback"), 0);
    printf("B7. GFX_UPSCALE / PRESENT_VRR lock the rows in the store's grammar (what the menus show runs)\n");
    setenv_("OPTIONS_CONFIG", "none");
    setenv_("GFX_UPSCALE", "Bicubic");
    setenv_("PRESENT_VRR", "on");
    CHECK_EQ(run_child(self, "--child-p7-env"), 0);
    setenv_("GFX_UPSCALE", "sharp");          /* not a value: locked, the lower layer's value (off) runs and shows */
    setenv_("PRESENT_VRR", "2");
    CHECK_EQ(run_child(self, "--child-p7-bad"), 0);
    setenv_("GFX_UPSCALE", "");
    setenv_("PRESENT_VRR", "");
    printf("B8. GFX_SHADOW_FILTER locks the shadow_filter row in the store's grammar\n");
    setenv_("GFX_SHADOW_FILTER", "Soft");
    CHECK_EQ(run_child(self, "--child-p8a-env"), 0);
    setenv_("GFX_SHADOW_FILTER", "1");        /* not a value of the row: locked, the lower layer's ps3 runs and shows */
    CHECK_EQ(run_child(self, "--child-p8a-bad"), 0);
    setenv_("GFX_SHADOW_FILTER", "");
}

static int child(const char* mode)
{
    char v[96];
    const opt_id fps = opt_find("fps_cap");
    if (!strcmp(mode, "--child-new")) {
        int ex = 1;
        const char* p = opt_file_path(&ex);
        CHECK(!ex && p[0]);
        CHECK_EQ(opt_set(fps, "75"), OPT_SET_CHANGED);
        size_t n; char* t = read_bytes(p, &n);
        CHECK(t && strstr(t, "\r\nfps_cap = 75 ") != NULL);
        CHECK(t && strstr(t, "\r\n# vsync = 1 ") != NULL);
        CHECK(t && strstr(t, "\r\n[performance]\r\n") != NULL && strstr(t, "\r\n[display]\r\n") != NULL);
        CHECK(t && strstr(t, "\r\n# mouse_sensitivity = 1.0 ") != NULL);
        free(t);
        opt_file_path(&ex);
        CHECK(ex);
    } else if (!strcmp(mode, "--child-readback")) {
        CHECK_EQ(opt_i(fps), 75);
        const char* where; int line;
        CHECK_EQ(opt_source(fps, &where, &line), OPT_SRC_FILE);
        CHECK(opt_is_default(opt_find("vsync")) || opt_locked(opt_find("vsync"), NULL));
    } else if (!strcmp(mode, "--child-none")) {
        int ex = 1;
        CHECK_STR(opt_file_path(&ex), ""); CHECK(!ex);
        CHECK_EQ(opt_set(fps, "45"), OPT_SET_CHANGED);                    /* applies, not saved */
        CHECK_EQ(opt_i(fps), 45);
        CHECK_EQ(opt_save(), 0);
        CHECK_STR(opt_layer_text("display"), "");
    } else if (!strcmp(mode, "--child-pause")) {
        options_set_intercepted(1);
        CHECK_EQ(g_icpt_on, 1); CHECK_EQ(g_icpt_flag, 1);
        CHECK_EQ(opt_set(opt_find("pause_mode"), "off"), OPT_SET_CHANGED);
        options_set_intercepted(0);
        options_set_intercepted(1);
        CHECK_EQ(g_icpt_flag, 0);
    } else if (!strcmp(mode, "--child-alias")) {
        CHECK_EQ(opt_i(fps), 30);
        CHECK_EQ(opt_reset(fps), OPT_SET_CHANGED);
        CHECK_EQ(opt_i(fps), 0);
        size_t n; char* t = read_bytes(opt_file_path(NULL), &n);
        CHECK(t && !strcmp(t, "[performance]\r\n# frame_limit = 0  # mine\r\n"));   /* comment column kept */
        free(t);
        CHECK_EQ(opt_set(fps, "40"), OPT_SET_CHANGED);
        t = read_bytes(opt_file_path(NULL), &n);
        CHECK(t && !strcmp(t, "[performance]\r\nframe_limit = 40 # mine\r\n"));
        free(t);
        CHECK_EQ(opt_reset(fps), OPT_SET_CHANGED);
    } else if (!strcmp(mode, "--child-alias-readback")) {
        CHECK_EQ(opt_i(fps), 0);                                          /* the reset held */
        CHECK(opt_is_default(fps));
    } else if (!strcmp(mode, "--child-p7-env")) {
        const opt_id up = opt_find("upscale"), vr = opt_find("vrr");
        const char* env = NULL;
        CHECK(opt_locked(up, &env) && env && !strcmp(env, "GFX_UPSCALE"));
        CHECK_EQ(opt_i(up), 2);
        opt_text(up, v, sizeof v);
        CHECK_STR(v, "bicubic");
        CHECK(opt_locked(vr, &env) && env && !strcmp(env, "PRESENT_VRR"));
        CHECK_EQ(opt_i(vr), 1);
        CHECK_EQ(opt_set(up, "lanczos"), OPT_SET_REFUSED);                /* locked */
    } else if (!strcmp(mode, "--child-p8a-env")) {
        const opt_id sf = opt_find("shadow_filter");
        const char* env = NULL;
        CHECK(opt_locked(sf, &env) && env && !strcmp(env, "GFX_SHADOW_FILTER"));
        CHECK_EQ(opt_i(sf), 1);
        opt_text(sf, v, sizeof v);
        CHECK_STR(v, "soft");
        CHECK_EQ(opt_set(sf, "softer"), OPT_SET_REFUSED);                 /* locked */
        CHECK_EQ(opt_preset_apply(OPT_PRESET_ULTRA) >= 0, 1);
        CHECK_EQ(opt_i(sf), 1);                                           /* a preset cannot move a locked row */
    } else if (!strcmp(mode, "--child-p8a-bad")) {
        const opt_id sf = opt_find("shadow_filter");
        CHECK(opt_locked(sf, NULL));
        CHECK_EQ(opt_i(sf), 0);                                           /* ps3 runs and shows */
        opt_text(sf, v, sizeof v);
        CHECK_STR(v, "ps3");
    } else if (!strcmp(mode, "--child-p7-bad")) {
        const opt_id up = opt_find("upscale"), vr = opt_find("vrr");
        CHECK(opt_locked(up, NULL) && opt_locked(vr, NULL));
        CHECK_EQ(opt_i(up), 0);                                           /* the default runs and shows */
        CHECK_EQ(opt_i(vr), 0);
    }
    (void)v;
    printf("  child %s: %d checks, %d failures\n", mode, g_checks, g_fail);
    return g_fail ? 1 : 0;
}

/* B4 needs a UTF-16 file before a process loads it */
static int child_utf16_edit(void)
{
    const opt_id fps = opt_find("fps_cap");
    CHECK_EQ(opt_i(fps), 0);
    CHECK_EQ(opt_set(fps, "50"), OPT_SET_CHANGED);
    size_t n; char* t = read_bytes(opt_file_path(NULL), &n);
    CHECK(t && n > 2 && (unsigned char)t[0] == 0xFF && (unsigned char)t[1] == 0xFE);
    ini_buf d = {0};
    if (t) ini_text_decode((const unsigned char*)t, n, &d);
    CHECK_STR(d.p, "[performance]\r\nfps_cap = 50\r\n# caf\xC3\xA9\r\n");
    ini_buf_free(&d);
    free(t);
    printf("  child --child-utf16-edit: %d checks, %d failures\n", g_checks, g_fail);
    return g_fail ? 1 : 0;
}

int main(int argc, char** argv)
{
    const char* tmp = getenv("TEMP");
    snprintf(g_dir, sizeof g_dir, "%s\\ps3recomp_test_options", tmp ? tmp : ".");
    if (argc > 1 && !strcmp(argv[1], "--child-utf16-edit")) return child_utf16_edit();
    if (argc > 1 && !strncmp(argv[1], "--child-", 8)) return child(argv[1]);
#ifdef _WIN32
    CreateDirectoryA(g_dir, NULL);
#endif
    test_ini();
    if (argc > 1) test_shipped(argv[1]);
    test_store(argv[0]);
    printf("%s: %d checks, %d failures (children report their own)\n", g_fail ? "FAILED" : "PASSED", g_checks, g_fail);
    return g_fail ? 1 : 0;
}
