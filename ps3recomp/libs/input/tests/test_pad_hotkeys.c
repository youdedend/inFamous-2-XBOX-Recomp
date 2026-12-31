/*
 * ps3recomp - self-contained tests for the window hotkeys (pad_hotkeys.h)
 *
 *   cc -I libs/input -o /tmp/t libs/input/tests/test_pad_hotkeys.c -lm && /tmp/t
 *   clang-cl /nologo -I libs\input libs\input\tests\test_pad_hotkeys.c /Fe:t.exe && t.exe
 *
 * pad_hotkeys.h's parser is header-only and OS-free on top of pad_kbm.h, so
 * there is nothing to link. Covers the defaults (and that none of their keys
 * is a game binding, nor F1 / F10 / F12 / an Alt combination), exact
 * matching with modifiers, the [hotkeys] section and the "hotkey_" prefix
 * elsewhere (PAD_KBM style), slot groups (F-keys, the number row, the
 * numpad), moving a combination between actions, every refusal, the text the
 * menu shows, the startup table, and that pad_kbm.h's parser and this one
 * each leave the other's lines alone in one file.
 */
#include "pad_kbm.h"
#include "pad_hotkeys.h"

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

#define CHECK_STR(got, want)                                                   \
    do { const char* _g = (got); const char* _w = (want); g_checks++;          \
         if (strcmp(_g, _w)) { printf("FAIL %s:%d  %s = \"%s\", want \"%s\"\n",\
                                      __FILE__, __LINE__, #got, _g, _w);       \
                               g_fail++; } } while (0)

#define VK_F(n)  (0x6F + (n))
#define SH HK_MOD_SHIFT
#define CT HK_MOD_CTRL
#define AL HK_MOD_ALT

static int g_warns;
static char g_last_warn[400];
static void warn(const void* ctx, const char* msg)
{
    (void)ctx;
    g_warns++;
    snprintf(g_last_warn, sizeof g_last_warn, "%s", msg);
}

static int parse(HkConfig* c, const char* text, int env)
{
    g_warns = 0;
    g_last_warn[0] = 0;
    return hk_parse_text(c, text, env, warn, "test");
}

static const char* text_of(const HkConfig* c, int a)
{
    static char buf[4][40];
    static int k;
    k = (k + 1) & 3;
    return hk_action_text(c, a, buf[k], sizeof buf[k]);
}

static void test_defaults(void)
{
    HkConfig c;
    hk_config_defaults(&c);
    CHECK_EQ(hk_match(&c, VK_F(5), 0), HK_QUICK_SAVE);
    CHECK_EQ(hk_match(&c, VK_F(9), 0), HK_QUICK_LOAD);
    CHECK_EQ(hk_match(&c, VK_F(11), 0), HK_FULLSCREEN);
    for (int s = 1; s <= HK_SLOTS; s++) {
        CHECK_EQ(hk_match(&c, VK_F(s), CT), HK_SAVE_SLOT1 + s - 1);
        CHECK_EQ(hk_match(&c, VK_F(s), CT | SH), HK_LOAD_SLOT1 + s - 1);
        CHECK_EQ(hk_match(&c, VK_F(s), SH), HK_NONE);   /* Shift is L3: never a default */
    }
    /* left alone: F1 (options overlay), F10 (mouse release), F12, plain F2-F4/F6-F7 */
    static const int free_keys[] = { 1, 2, 3, 4, 6, 7, 10, 12 };
    for (int i = 0; i < KBM_COUNT(free_keys); i++) CHECK_EQ(hk_match(&c, VK_F(free_keys[i]), 0), HK_NONE);
    /* no Alt combination at all */
    for (int a = HK_NONE + 1; a < HK_COUNT; a++)
        for (int i = 0; i < c.n[a]; i++) CHECK(!(c.c[a][i].mods & AL));
    CHECK_EQ(c.n[HK_SHOW_FPS], 0);
    CHECK_EQ(c.n[HK_OPTIONS], 0);
    CHECK_EQ(c.n[HK_MENU], 0);
    CHECK_EQ(hk_match(&c, VK_F(8), 0), HK_MARK);              /* F8: mark a problem moment */
    CHECK_EQ(hk_match(&c, 'Z', CT | SH), HK_UNDO_LOAD);        /* Ctrl+Shift+Z: undo last load (M7b) */
    CHECK_EQ(hk_match(&c, 'Z', CT), HK_NONE);                  /* (a load takes two modifiers) */
    CHECK_EQ(hk_match(&c, 'Z', 0), HK_NONE);
    CHECK_EQ(hk_match(&c, VK_F(8), CT), HK_SAVE_SLOT1 + 7);   /* Ctrl+F8 is still slot 8 */
    /* exact: an extra modifier is another combination */
    CHECK_EQ(hk_match(&c, VK_F(5), SH), HK_NONE);
    CHECK_EQ(hk_match(&c, VK_F(5), CT), HK_SAVE_SLOT1 + 4);   /* slot 5, not the quick save */
    CHECK_EQ(hk_match(&c, VK_F(9), AL), HK_NONE);
    CHECK_EQ(hk_match(&c, VK_F(3), CT | AL), HK_NONE);
    CHECK_EQ(hk_match(&c, VK_F(3), CT | SH | AL), HK_NONE);
    CHECK_EQ(hk_match(&c, 'S', 0), HK_NONE);

    /* none of the default keys drives the game in the default bindings */
    KbmConfig k;
    kbm_config_defaults(&k);
    CHECK_EQ(hk_report_conflicts(&c, &k, warn, "test"), 0);

    /* what the menu shows */
    CHECK_STR(text_of(&c, HK_QUICK_SAVE), "F5");
    CHECK_STR(text_of(&c, HK_QUICK_LOAD), "F9");
    CHECK_STR(text_of(&c, HK_SAVE_SLOT1 + 2), "Ctrl+F3");
    CHECK_STR(text_of(&c, HK_LOAD_SLOT1 + 9), "Ctrl+Shift+F10");
    CHECK_STR(text_of(&c, HK_FULLSCREEN), "F11");
    CHECK_STR(text_of(&c, HK_SHOW_FPS), "");
    CHECK_STR(text_of(&c, HK_NONE), "");
    CHECK_STR(text_of(&c, HK_COUNT), "");

    /* the startup table: groups collapse to one cell */
    FILE* f = tmpfile();
    if (f) {
        hk_print(&c, f, "[t]");
        char all[2048];
        rewind(f);
        size_t n = fread(all, 1, sizeof all - 1, f);
        all[n] = 0;
        fclose(f);
        CHECK(strstr(all, "save slots 1-10 = Ctrl+F1..Ctrl+F10") != NULL);
        CHECK(strstr(all, "load slots 1-10 = Ctrl+Shift+F1..Ctrl+Shift+F10") != NULL);
        CHECK(strstr(all, "quick_save = F5") != NULL);
        CHECK(strstr(all, "show_fps = none") != NULL);
        CHECK(strstr(all, "save_slot_3") == NULL);
    }
}

static void test_names(void)
{
    char b[32];
    CHECK_STR(hk_action_name(HK_SAVE_SLOT1, b, sizeof b), "save_slot_1");
    CHECK_STR(hk_action_name(HK_LOAD_SLOT1 + 9, b, sizeof b), "load_slot_10");
    CHECK_STR(hk_action_name(HK_MENU, b, sizeof b), "menu");
    CHECK_STR(hk_action_name(HK_MARK, b, sizeof b), "mark");
    CHECK_STR(hk_action_name(HK_UNDO_LOAD, b, sizeof b), "undo_load");
    CHECK_EQ(hk_action_from_name("undoload"), HK_UNDO_LOAD);
    CHECK_EQ(hk_action_from_name("undolastload"), HK_UNDO_LOAD);
    CHECK_EQ(hk_action_from_name("quicksave"), HK_QUICK_SAVE);
    CHECK_EQ(hk_action_from_name("saveslot10"), HK_SAVE_SLOT1 + 9);
    CHECK_EQ(hk_action_from_name("loadslot1"), HK_LOAD_SLOT1);
    CHECK_EQ(hk_action_from_name("saveslot0"), -1);
    CHECK_EQ(hk_action_from_name("saveslot11"), -1);
    CHECK_EQ(hk_action_from_name("saveslot"), -1);
    CHECK_EQ(hk_action_from_name("saveslot3x"), -1);
    CHECK_EQ(hk_action_from_name("saveslots"), HK_GROUP_SAVE);
    CHECK_EQ(hk_action_from_name("fps"), HK_SHOW_FPS);

    HkCombo k;
    char e[160];
    CHECK_EQ(hk_parse_combo("Ctrl+Shift+F1", &k, e, sizeof e), 1);
    CHECK_EQ(k.vk, VK_F(1));
    CHECK_EQ(k.mods, CT | SH);
    CHECK_STR(hk_combo_text(&k, b, sizeof b), "Ctrl+Shift+F1");
    CHECK_EQ(hk_parse_combo(" shift + ctrl + alt + num5 ", &k, e, sizeof e), 1);
    CHECK_EQ(k.vk, 0x65);
    CHECK_STR(hk_combo_text(&k, b, sizeof b), "Ctrl+Alt+Shift+Num5");    /* Windows' order */
    CHECK_EQ(hk_parse_combo("LCtrl+F2", &k, e, sizeof e), 1);            /* a side-specific name is the modifier */
    CHECK_EQ(k.mods, CT);
    CHECK_EQ(hk_parse_combo("0x74", &k, e, sizeof e), 1);                /* raw virtual-key code */
    CHECK_EQ(k.vk, VK_F(5));
}

static void test_refusals(void)
{
    static const char* const bad[] = {
        "", "Ctrl+", "+F1", "Ctrl++F1", "Bogus", "Ctrl+Bogus", "F1+Ctrl", "A+B",
        "Shift", "Ctrl+Alt", "LMB", "Ctrl+WheelUp", "Mouse4", "0x5B", "0x5C",
        "Alt+F4", "Alt+Enter", "Ctrl+Alt+Enter", "Alt+Tab", "Alt+Esc", "Alt+Space", "Ctrl+Esc",
    };
    for (int i = 0; i < KBM_COUNT(bad); i++) {
        HkCombo k;
        char e[160] = "";
        int r = hk_parse_combo(bad[i], &k, e, sizeof e);
        if (r != -1) printf("  accepted \"%s\"\n", bad[i]);
        CHECK_EQ(r, -1);
        CHECK(e[0] != 0);
    }
    /* refused lines keep the old value and count as bad lines */
    HkConfig c;
    hk_config_defaults(&c);
    CHECK_EQ(parse(&c, "[hotkeys]\nquick_save = Alt+F4\n", 0), 1);
    CHECK(strstr(g_last_warn, "Alt+F4 closes the window") != NULL);
    CHECK_EQ(hk_match(&c, VK_F(5), 0), HK_QUICK_SAVE);
    CHECK_EQ(parse(&c, "[hotkeys]\nquick_save = F6, F7, F8\n", 0), 1);    /* more than two */
    CHECK_EQ(parse(&c, "[hotkeys]\nteleport = F6\n", 0), 1);              /* unknown name */
    CHECK(strstr(g_last_warn, "unknown hotkey") != NULL);
    CHECK_EQ(parse(&c, "[hotkeys]\nquick_save F6\n", 0), 1);              /* no '=' in the section */
    CHECK_EQ(parse(&c, "[hotkeys]\nsave_slots = F20\n", 0), 1);           /* F20..F29 does not exist */
    CHECK_EQ(parse(&c, "[hotkeys]\nsave_slots = A\n", 0), 1);             /* not a run */
    CHECK_EQ(parse(&c, "[hotkeys]\nload_slots = 2\n", 0), 1);             /* 2..0 is only nine keys */
    CHECK_EQ(parse(&c, "[hotkeys]\nsave_slot_11 = F6\n", 0), 1);
    CHECK_EQ(hk_match(&c, VK_F(6), 0), HK_NONE);
    /* nothing above changed the defaults */
    HkConfig d;
    hk_config_defaults(&d);
    for (int a = HK_NONE + 1; a < HK_COUNT; a++) {
        CHECK_EQ(c.n[a], d.n[a]);
        for (int i = 0; i < c.n[a] && i < d.n[a]; i++) {
            CHECK_EQ(c.c[a][i].vk, d.c[a][i].vk);
            CHECK_EQ(c.c[a][i].mods, d.c[a][i].mods);
        }
    }
}

static void test_parse(void)
{
    HkConfig c;
    hk_config_defaults(&c);
    const char* file =
        "# comment\n"
        "[bindings]\n"
        "Cross = Space            # not ours\n"
        "quick_save = F2          # outside [hotkeys] without the prefix: not ours either\n"
        "hotkey_show_fps = F8     # the prefix works anywhere\n"
        "\n"
        "[Hotkeys]                # case and spaces do not matter\n"
        "Quick Save  = F6, Ctrl+S ; two combinations\n"
        "quick-load  = none\n"
        "save_slots  = Ctrl+Alt+1\n"
        "load_slots  = Num1\n"
        "load_slot_3 = Ctrl+L\n"
        "menu        = Ctrl+M\n"
        "options     = F1\n"
        "[controller]\n"
        "deadzone = 0\n"
        "save_slot_1 = F12        # a hotkey name outside the section: ignored\n";
    CHECK_EQ(parse(&c, file, 0), 0);
    CHECK_EQ(hk_match(&c, VK_F(2), 0), HK_NONE);
    CHECK_EQ(hk_match(&c, VK_F(12), 0), HK_NONE);
    CHECK_EQ(hk_match(&c, VK_F(8), 0), HK_SHOW_FPS);
    CHECK_EQ(hk_match(&c, VK_F(6), 0), HK_QUICK_SAVE);
    CHECK_EQ(hk_match(&c, 'S', CT), HK_QUICK_SAVE);
    CHECK_EQ(hk_match(&c, VK_F(5), 0), HK_NONE);           /* replaced */
    CHECK_EQ(c.n[HK_QUICK_LOAD], 0);
    CHECK_EQ(hk_match(&c, VK_F(9), 0), HK_NONE);
    /* number-row group: 1..9 then 0 */
    for (int s = 1; s <= 9; s++) CHECK_EQ(hk_match(&c, '0' + s, CT | AL), HK_SAVE_SLOT1 + s - 1);
    CHECK_EQ(hk_match(&c, '0', CT | AL), HK_SAVE_SLOT1 + 9);
    CHECK_EQ(hk_match(&c, VK_F(1), CT), HK_NONE);          /* the old group is gone */
    /* numpad group, with slot 3 given its own key afterwards */
    CHECK_EQ(hk_match(&c, 0x61, 0), HK_LOAD_SLOT1);        /* Num1 */
    CHECK_EQ(hk_match(&c, 0x60, 0), HK_LOAD_SLOT1 + 9);    /* Num0 */
    CHECK_EQ(hk_match(&c, 'L', CT), HK_LOAD_SLOT1 + 2);
    CHECK_EQ(hk_match(&c, 0x63, 0), HK_NONE);              /* Num3 was replaced */
    CHECK_EQ(hk_match(&c, 'M', CT), HK_MENU);
    CHECK_EQ(hk_match(&c, VK_F(1), 0), HK_OPTIONS);
    CHECK_STR(text_of(&c, HK_QUICK_SAVE), "F6");            /* the first combination */

    /* PAD_KBM style: items end at '|' or ';' and need the prefix */
    hk_config_defaults(&c);
    CHECK_EQ(parse(&c, "mouse_sensitivity=1.5|hotkey_quick_save=F7;hotkeys_quick_load=Shift+F7|quick_load=F2", 1), 0);
    CHECK_EQ(hk_match(&c, VK_F(7), 0), HK_QUICK_SAVE);
    CHECK_EQ(hk_match(&c, VK_F(7), SH), HK_QUICK_LOAD);
    CHECK_EQ(hk_match(&c, VK_F(2), 0), HK_NONE);
    CHECK_EQ(parse(&c, "hotkey_bogus=F7", 1), 1);

    /* a combination given to another action moves, with a note (not an error) */
    hk_config_defaults(&c);
    CHECK_EQ(parse(&c, "[hotkeys]\nshow_fps = F5\n", 0), 0);
    CHECK_EQ(g_warns, 1);
    CHECK(strstr(g_last_warn, "F5 moves from quick_save to show_fps") != NULL);
    CHECK_EQ(hk_match(&c, VK_F(5), 0), HK_SHOW_FPS);
    CHECK_EQ(c.n[HK_QUICK_SAVE], 0);
    /* and out of a group */
    hk_config_defaults(&c);
    CHECK_EQ(parse(&c, "[hotkeys]\nfullscreen = Ctrl+F4\n", 0), 0);
    CHECK_EQ(hk_match(&c, VK_F(4), CT), HK_FULLSCREEN);
    CHECK_EQ(c.n[HK_SAVE_SLOT1 + 3], 0);
    CHECK_EQ(c.n[HK_FULLSCREEN], 1);                        /* F11 went: a line sets the whole list */
    /* duplicates inside one line count once */
    hk_config_defaults(&c);
    CHECK_EQ(parse(&c, "[hotkeys]\nquick_save = F6, f6\n", 0), 0);
    CHECK_EQ(c.n[HK_QUICK_SAVE], 1);

    /* a game binding on a hotkey's key is reported */
    KbmConfig k;
    kbm_config_defaults(&k);
    hk_config_defaults(&c);
    CHECK_EQ(parse(&c, "[hotkeys]\nsave_slots = Ctrl+1\n", 0), 0);
    g_warns = 0;
    CHECK_EQ(hk_report_conflicts(&c, &k, warn, "test"), 4);   /* 1..4 are the D-pad */
    CHECK(strstr(g_last_warn, "the game sees that key too") != NULL);
}

/* One file, both readers: each takes its own lines and leaves the other's. */
static void test_shared_file(void)
{
    const char* file =
        "[bindings]\n"
        "Cross = Enter\n"
        "hotkey_quick_save = F6\n"
        "[hotkeys]\n"
        "quick_save = F7, F6\n"
        "save_slots = Ctrl+1\n"
        "menu = none\n"
        "[mouse]\n"
        "mouse_sensitivity = 2.0\n";
    KbmConfig k;
    kbm_config_defaults(&k);
    g_warns = 0;
    CHECK_EQ(kbm_parse_text(&k, file, 0, warn, "test"), 0);
    CHECK_EQ(g_warns, 0);
    CHECK_EQ(k.nkeys[KBM_CROSS], 1);
    CHECK_EQ(k.keys[KBM_CROSS][0], 0x0D);
    CHECK(k.mouse_sens > 1.99 && k.mouse_sens < 2.01);
    HkConfig c;
    hk_config_defaults(&c);
    CHECK_EQ(parse(&c, file, 0), 0);
    CHECK_EQ(hk_match(&c, VK_F(7), 0), HK_QUICK_SAVE);
    CHECK_EQ(hk_match(&c, VK_F(6), 0), HK_QUICK_SAVE);
    CHECK_EQ(hk_match(&c, '1', CT), HK_SAVE_SLOT1);
    CHECK_EQ(hk_match(&c, 0x0D, 0), HK_NONE);
    /* PAD_KBM with both kinds of items */
    kbm_config_defaults(&k);
    CHECK_EQ(kbm_parse_text(&k, "Cross=Enter|hotkey_quick_save=F6|mouse_sensitivity=3", 1, warn, "env"), 0);
    CHECK(k.mouse_sens > 2.99 && k.mouse_sens < 3.01);
}

int main(void)
{
    test_defaults();
    test_names();
    test_refusals();
    test_parse();
    test_shared_file();
    printf("%d checks, %d failed\n", g_checks, g_fail);
    return g_fail ? 1 : 0;
}
