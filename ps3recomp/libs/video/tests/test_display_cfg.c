/*
 * ps3recomp - self-contained tests for the display.ini parser and the window
 * geometry helpers (libs/video/display_cfg.h)
 *
 *   cc -I libs/video -o /tmp/t libs/video/tests/test_display_cfg.c && /tmp/t
 *   clang-cl /nologo -I libs\video libs\video\tests\test_display_cfg.c /Fe:t.exe && t.exe
 *
 * display_cfg.h is header-only and OS-free. Covers the file / override
 * parser (comments, sections, name normalisation, a UTF-8 BOM, UTF-16 as
 * PowerShell 5 writes it, bad lines), the aspect, size and switch parsers,
 * the letter/pillarbox rectangle (including W' = round(720 * 64/27) shown on
 * a 2560x1080 monitor without a 1-pixel bar) and the default window size.
 */
#include "display_cfg.h"

#include <math.h>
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

#define CHECK_NEAR(got, want, eps)                                             \
    do { double _g = (got), _w = (want); g_checks++;                           \
         if (fabs(_g - _w) > (eps)) { printf("FAIL %s:%d  %s = %.6f, want %.6f\n", \
                                __FILE__, __LINE__, #got, _g, _w);             \
                         g_fail++; } } while (0)

#define CHECK_STR(got, want)                                                   \
    do { const char* _g = (got); g_checks++;                                   \
         if (!_g || strcmp(_g, (want))) { printf("FAIL %s:%d  %s = \"%s\", want \"%s\"\n", \
                                __FILE__, __LINE__, #got, _g ? _g : "(null)", (want)); \
                         g_fail++; } } while (0)

static int g_warns = 0;
static void count_warn(const void* ctx, const char* msg) { (void)ctx; (void)msg; g_warns++; }

static void test_parse_file(void)
{
    DisplayCfg c;
    memset(&c, 0, sizeof c);
    const char* text =
        "# display.ini\n"
        "[display]\n"
        "Aspect     = 64:27      # the monitor\n"
        "full_screen = 1 ; comment\r\n"
        "  window = 1707x720\n"
        "\n"
        "this line is bad\n"
        "hud=16:9\n";
    g_warns = 0;
    CHECK_EQ(dcfg_parse_text(&c, text, 0, count_warn, NULL), 1);
    CHECK_EQ(g_warns, 1);
    CHECK_STR(dcfg_get(&c, "aspect"), "64:27");
    CHECK_STR(dcfg_get(&c, "FullScreen"), "1");
    CHECK_STR(dcfg_get(&c, "window"), "1707x720");
    CHECK_STR(dcfg_get(&c, "hud"), "16:9");
    CHECK(dcfg_get(&c, "lod") == NULL);

    /* override string: '|' and ';' separate items, later wins */
    CHECK_EQ(dcfg_parse_text(&c, "aspect=21:9|lod=0;fullscreen = 0", 1, count_warn, NULL), 0);
    CHECK_STR(dcfg_get(&c, "aspect"), "21:9");
    CHECK_STR(dcfg_get(&c, "lod"), "0");
    CHECK_STR(dcfg_get(&c, "fullscreen"), "0");
    CHECK_EQ(c.n, 5);

    /* set/replace */
    CHECK(dcfg_set(&c, "Window", "max"));
    CHECK_STR(dcfg_get(&c, "window"), "max");
    CHECK_EQ(c.n, 5);
}

static void test_encodings(void)
{
    /* UTF-8 BOM */
    {
        char buf[64] = "\xEF\xBB\xBF" "aspect = 32:9\n";
        DisplayCfg c;
        memset(&c, 0, sizeof c);
        dcfg_parse_text(&c, dcfg_text_prepare(buf, strlen(buf)), 0, NULL, NULL);
        CHECK_STR(dcfg_get(&c, "aspect"), "32:9");
    }
    /* UTF-16 LE with BOM (PowerShell 5 '>') */
    {
        const char* s = "fullscreen=1\r\nwindow=max\r\n";
        char buf[128];
        size_t n = 0;
        buf[n++] = (char)0xFF; buf[n++] = (char)0xFE;
        for (const char* p = s; *p; p++) { buf[n++] = *p; buf[n++] = 0; }
        DisplayCfg c;
        memset(&c, 0, sizeof c);
        dcfg_parse_text(&c, dcfg_text_prepare(buf, n), 0, NULL, NULL);
        CHECK_STR(dcfg_get(&c, "fullscreen"), "1");
        CHECK_STR(dcfg_get(&c, "window"), "max");
    }
}

static void test_values(void)
{
    CHECK_NEAR(dcfg_parse_aspect("64:27"), 64.0 / 27.0, 1e-9);
    CHECK_NEAR(dcfg_parse_aspect("21:9"), 21.0 / 9.0, 1e-9);
    CHECK_NEAR(dcfg_parse_aspect("43:18"), 43.0 / 18.0, 1e-9);
    CHECK_NEAR(dcfg_parse_aspect("32 : 9"), 32.0 / 9.0, 1e-9);
    CHECK_NEAR(dcfg_parse_aspect("16/10"), 1.6, 1e-9);
    CHECK_NEAR(dcfg_parse_aspect("2560x1080"), 2560.0 / 1080.0, 1e-9);
    CHECK_NEAR(dcfg_parse_aspect("2.37"), 2.37, 1e-9);
    CHECK_NEAR(dcfg_parse_aspect("AUTO"), DCFG_ASPECT_AUTO, 0);
    CHECK_NEAR(dcfg_parse_aspect(""), DCFG_ASPECT_AUTO, 0);
    CHECK_NEAR(dcfg_parse_aspect("off"), DCFG_ASPECT_OFF, 0);
    CHECK_NEAR(dcfg_parse_aspect("native"), DCFG_ASPECT_OFF, 0);
    CHECK_NEAR(dcfg_parse_aspect("wide"), DCFG_ASPECT_BAD, 0);
    CHECK_NEAR(dcfg_parse_aspect("16:0"), DCFG_ASPECT_BAD, 0);
    CHECK_NEAR(dcfg_parse_aspect("16:9x"), DCFG_ASPECT_BAD, 0);
    CHECK_NEAR(dcfg_parse_aspect("12"), DCFG_ASPECT_BAD, 0);
    CHECK_NEAR(dcfg_parse_aspect(NULL), DCFG_ASPECT_BAD, 0);

    int w = 0, h = 0;
    CHECK_EQ(dcfg_parse_size("auto", &w, &h), DCFG_SIZE_AUTO);
    CHECK_EQ(dcfg_parse_size("Max", &w, &h), DCFG_SIZE_MAX);
    CHECK_EQ(dcfg_parse_size("2560x1080", &w, &h), DCFG_SIZE_EXACT);
    CHECK_EQ(w, 2560); CHECK_EQ(h, 1080);
    CHECK_EQ(dcfg_parse_size("2560 x 1080", &w, &h), DCFG_SIZE_EXACT);
    CHECK_EQ(dcfg_parse_size("10x10", &w, &h), DCFG_SIZE_BAD);
    CHECK_EQ(dcfg_parse_size("1707", &w, &h), DCFG_SIZE_BAD);
    CHECK_EQ(dcfg_parse_size("big", &w, &h), DCFG_SIZE_BAD);

    CHECK_EQ(dcfg_parse_bool("1"), 1);
    CHECK_EQ(dcfg_parse_bool("On"), 1);
    CHECK_EQ(dcfg_parse_bool("false"), 0);
    CHECK_EQ(dcfg_parse_bool("2"), -1);
    CHECK_EQ(dcfg_parse_bool(NULL), -1);
}

static void test_fit(void)
{
    int x, y, w, h;
    /* 16:9 image in a 16:9 client: the whole client (the stock path) */
    dcfg_fit_rect(1280, 720, 1280.0 / 720.0, &x, &y, &w, &h);
    CHECK_EQ(x, 0); CHECK_EQ(y, 0); CHECK_EQ(w, 1280); CHECK_EQ(h, 720);
    /* W' = 1707 (64:27 rounded) fullscreen on 2560x1080: no 1-pixel bar */
    dcfg_fit_rect(2560, 1080, 1707.0 / 720.0, &x, &y, &w, &h);
    CHECK_EQ(x, 0); CHECK_EQ(y, 0); CHECK_EQ(w, 2560); CHECK_EQ(h, 1080);
    /* 16:9 image on 2560x1080: pillarbox 1920 wide */
    dcfg_fit_rect(2560, 1080, 16.0 / 9.0, &x, &y, &w, &h);
    CHECK_EQ(w, 1920); CHECK_EQ(h, 1080); CHECK_EQ(x, 320); CHECK_EQ(y, 0);
    /* 64:27 image in a 1920x1080 (16:9) window: letterbox */
    dcfg_fit_rect(1920, 1080, 64.0 / 27.0, &x, &y, &w, &h);
    CHECK_EQ(w, 1920); CHECK_EQ(h, 810); CHECK_EQ(x, 0); CHECK_EQ(y, 135);
    /* degenerate input keeps the client */
    dcfg_fit_rect(800, 600, 0.0, &x, &y, &w, &h);
    CHECK_EQ(w, 800); CHECK_EQ(h, 600);
}

static void test_default_client(void)
{
    int w, h;
    /* 64:27 at 100%: guest height, 1707 wide */
    dcfg_default_client(1707.0 / 720.0, 720, 1.0, 2544, 993, &w, &h);
    CHECK_EQ(w, 1707); CHECK_EQ(h, 720);
    /* 150% scale on a 1920x1080 laptop panel: shrunk to the work area */
    dcfg_default_client(16.0 / 9.0, 720, 1.5, 1904, 1001, &w, &h);
    CHECK_EQ(h, 1001); CHECK_EQ(w, 1780);
    /* 32:9 on a 2560-wide work area: width-limited */
    dcfg_default_client(32.0 / 9.0, 720, 1.0, 2544, 1385, &w, &h);
    CHECK_EQ(w, 2544); CHECK_EQ(h, 716);
}

int main(void)
{
    test_parse_file();
    test_encodings();
    test_values();
    test_fit();
    test_default_client();
    printf("%s: %d checks, %d failed\n", g_fail ? "FAIL" : "OK", g_checks, g_fail);
    return g_fail ? 1 : 0;
}
