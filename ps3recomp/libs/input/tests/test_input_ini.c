/*
 * config/input.ini (patched) through all three of its readers, the way
 * cellPad.c's kbm_read_file feeds it: pad_kbm.h's kbm_parse_text
 * (keyboard/mouse), pad_host.h's padhost_config_parse_text (controllers) and
 * pad_hotkeys.h's hk_parse_text (window hotkeys, [hotkeys]). Once as shipped
 * (every setting commented out) and once with every documented
 * "# name = value" line of every section uncommented: every reader must
 * accept all of it, and each must leave the others' lines alone. Then the
 * uncommented controller values must read back through padhost_config_get as
 * documented, and the uncommented [hotkeys] lines must give exactly the
 * built-in hotkey defaults (the file documents them).
 *
 *   test_input_ini <path to input.ini>
 *
 * Build (Windows, from external/ps3recomp):
 *   clang-cl /std:c17 /O2 /MD -D_CRT_SECURE_NO_WARNINGS -I include -I libs/input
 *            libs/input/tests/test_input_ini.c libs/input/pad_host_win.c /Fe:test_input_ini.exe
 *   test_input_ini.exe ../../config/input.ini
 */
#include "pad_kbm.h"
#include "pad_hotkeys.h"
#include "pad_host.h"

#include <ctype.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static int g_fail, g_checks, g_warn;
#define CHECK(c, ...) do { g_checks++; if (!(c)) { g_fail++; printf("FAIL line %d: ", __LINE__); printf(__VA_ARGS__); printf("\n"); } } while (0)

static void kwarn(const void* ctx, const char* msg) { g_warn++; printf("  kbm warning (%s): %s\n", (const char*)ctx, msg); }
static void hwarn(const char* msg) { g_warn++; printf("  padhost warning: %s\n", msg); }

/* "# name = value ..." -> "name = value ..." for every documented setting line. */
static void uncomment(const char* in, char* out, size_t cap)
{
    size_t o = 0;
    const char* p = in;
    while (*p && o + 1 < cap) {
        const char* e = strchr(p, '\n');
        size_t n = e ? (size_t)(e - p + 1) : strlen(p);
        const char* s = p;
        if (s[0] == '#' && s[1] == ' ' && isalpha((unsigned char)s[2])) {
            const char* q = s + 2;
            while (*q && *q != '\n' && *q != '=' && *q != '#' && *q != '(' && *q != ',') q++;
            int setting = *q == '=';
            for (const char* r = s + 2; setting && r < q; r++)      /* a name: no spaces inside */
                if (*r == ' ' && r[1] != ' ' && r[1] != '=') setting = 0;
            if (setting) { s += 2; n -= 2; }
        }
        if (o + n >= cap) break;
        memcpy(out + o, s, n);
        o += n;
        p += (s - p) + n;
    }
    out[o] = 0;
}

static HkConfig g_hk;

static int run(const char* text, const char* what)
{
    KbmConfig c;
    kbm_config_defaults(&c);
    hk_config_defaults(&g_hk);
    g_warn = 0;
    int kbad = kbm_parse_text(&c, text, 0, kwarn, what);
    int hbad = padhost_config_parse_text(text, 0, hwarn);
    int xbad = hk_parse_text(&g_hk, text, 0, kwarn, what);
    printf("%s: keyboard parser %d bad line(s), controller parser %d bad line(s), hotkey parser %d bad line(s),"
           " %d warning(s)\n", what, kbad, hbad, xbad, g_warn);
    return kbad + hbad + xbad + g_warn;
}

/* g_hk == the built-in hotkey defaults, combination by combination. */
static int hk_is_default(void)
{
    HkConfig d;
    hk_config_defaults(&d);
    int same = 1;
    for (int a = HK_NONE + 1; a < HK_COUNT; a++) {
        if (g_hk.n[a] != d.n[a]) same = 0;
        for (int i = 0; i < g_hk.n[a] && i < d.n[a]; i++)
            if (g_hk.c[a][i].vk != d.c[a][i].vk || g_hk.c[a][i].mods != d.c[a][i].mods) same = 0;
        if (!same) {
            char nm[24], t1[40], t2[40];
            printf("  hotkey %s: file %s, default %s\n", hk_action_name(a, nm, sizeof nm),
                   hk_action_text(&g_hk, a, t1, sizeof t1), hk_action_text(&d, a, t2, sizeof t2));
            return 0;
        }
    }
    return 1;
}

int main(int argc, char** argv)
{
    if (argc < 2) { printf("usage: test_input_ini <input.ini>\n"); return 2; }
    FILE* f = fopen(argv[1], "rb");
    if (!f) { printf("cannot open %s\n", argv[1]); return 2; }
    static char raw[65536], text[65536];
    size_t n = fread(raw, 1, sizeof raw - 1, f);
    fclose(f);
    const char* t = kbm_text_prepare(raw, n);

    CHECK(run(t, "as shipped") == 0, "the shipped file parses cleanly");
    CHECK(padhost_config_get("switch_layout") == NULL, "nothing set while commented out");
    CHECK(hk_is_default(), "no hotkey set while commented out");

    uncomment(t, text, sizeof text);
    CHECK(strstr(text, "\nquick_save") != NULL, "the [hotkeys] lines were uncommented");
    CHECK(run(text, "everything uncommented") == 0, "every documented line is accepted by its reader");
    CHECK(hk_is_default(), "the documented [hotkeys] lines are the built-in defaults");

    const char* v;
    v = padhost_config_get("switch_layout");       CHECK(v && !strcmp(v, "position"), "switch_layout = %s", v ? v : "(null)");
    v = padhost_config_get("switch_home_led");     CHECK(v && !strcmp(v, "40"), "switch_home_led = %s", v ? v : "(null)");
    v = padhost_config_get("dualsense_lightbar");  CHECK(v && !strcmp(v, "port"), "dualsense_lightbar = %s", v ? v : "(null)");
    v = padhost_config_get("ds4_touchpad");        CHECK(v && !strcmp(v, "select"), "ds4_touchpad = %s", v ? v : "(null)");
    v = padhost_config_get("dualsense_vibration"); CHECK(v && !strcmp(v, "auto"), "dualsense_vibration = %s", v ? v : "(null)");
    v = padhost_config_get("map.0079:0006");
    CHECK(v && !strcmp(v, "Triangle=b1 Circle=b2 Cross=b3 Square=b4 RX=a3 RY=a2"), "map.0079:0006 = %s", v ? v : "(null)");
    v = padhost_config_get("map.0810:0001");       CHECK(v && !strcmp(v, "ignore"), "map.0810:0001 = %s", v ? v : "(null)");
    v = padhost_config_get("deadzone");            CHECK(v && !strcmp(v, "auto"), "deadzone = %s", v ? v : "(null)");
    v = padhost_config_get("deadzone_right");      CHECK(v && !strcmp(v, "auto"), "deadzone_right = %s", v ? v : "(null)");
    v = padhost_config_get("readonly");            CHECK(v && !strcmp(v, "0"), "readonly = %s", v ? v : "(null)");
    v = padhost_config_get("rumble");              CHECK(v && !strcmp(v, "100"), "rumble = %s", v ? v : "(null)");
    v = padhost_config_get("backends");            CHECK(v && !strcmp(v, "all"), "backends = %s", v ? v : "(null)");
    v = padhost_config_get("motion");              CHECK(v && !strcmp(v, "1"), "motion = %s", v ? v : "(null)");
    v = padhost_config_get("prefer_physical");     CHECK(v && !strcmp(v, "1"), "prefer_physical = %s", v ? v : "(null)");
    {
        /* the documented [options] arbitration lines are the keyboard parser's defaults */
        KbmConfig d, c;
        kbm_config_defaults(&d);
        kbm_config_defaults(&c);
        c.last_device_wins = -1; c.mouse_takeover = -1.0f;
        kbm_parse_text(&c, text, 0, kwarn, "uncommented");
        CHECK(c.last_device_wins == d.last_device_wins && c.mouse_takeover == d.mouse_takeover,
              "last_device_wins %d mouse_takeover %.1f", c.last_device_wins, c.mouse_takeover);
    }

    printf("%d checks, %d failed\n", g_checks, g_fail);
    return g_fail ? 1 : 0;
}
