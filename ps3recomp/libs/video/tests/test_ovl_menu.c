/*
 * ps3recomp - the options overlay's menu (libs/video/ovl_menu.c) on the
 * settings store (libs/system/options.c): layout at many window sizes and
 * DPIs, the tabs and rows the store's table gives, keyboard / controller
 * navigation, every widget's value changes (selector, choice list, slider,
 * toggle), env-locked rows, reset, reset-all confirmation, presets, mouse hit
 * tests and drags. No window, no GPU, no game data: the store runs with
 * OPTIONS_CONFIG / DISPLAY_CONFIG / PAD_CONFIG = none and two env locks.
 *
 * Windows (the glyph atlas is GDI's). From external/ps3recomp:
 *   clang-cl /nologo /W3 -D_CRT_SECURE_NO_WARNINGS -I include -I libs/system -I libs/video -I libs/input
 *     libs/video/tests/test_ovl_menu.c libs/video/ovl_menu.c libs/system/options.c gdi32.lib user32.lib
 *     /Fe:T/tom.exe
 *   T/tom.exe
 */
#include "ovl_menu.h"
#include "pad_host.h"

#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <windows.h>

/* options.c's system pause calls into cellPad: not part of this test */
void cellPad_host_intercept(int on, int report_flag) { (void)on; (void)report_flag; }
int  cellPad_host_intercepted(void) { return 0; }

static int g_fail, g_checks;
#define CHECK(c) do { g_checks++; if (!(c)) { printf("FAIL %s:%d  %s\n", __FILE__, __LINE__, #c); g_fail++; } } while (0)
#define CHECK_STR(a, b) do { g_checks++; if (strcmp((a), (b))) { printf("FAIL %s:%d  \"%s\" != \"%s\"\n", __FILE__, __LINE__, (a), (b)); g_fail++; } } while (0)

static ovl_font g_font[4];
static float g_font_s[4];
static int g_nfont;

static const ovl_font* font_for(float s)
{
    for (int i = 0; i < g_nfont; i++) if (fabsf(g_font_s[i] - s) < 0.001f) return &g_font[i];
    if (g_nfont == 4) { ovl_font_free(&g_font[0]); memmove(g_font, g_font + 1, 3 * sizeof g_font[0]);
                        memmove(g_font_s, g_font_s + 1, 3 * sizeof g_font_s[0]); g_nfont = 3; }
    int faces[OVL_NFACE][2];
    ovl_menu_faces(s, faces);
    ovl_font* F = &g_font[g_nfont];
    if (!ovl_font_build(F, "Segoe UI", (const int (*)[2])faces, OVL_NFACE, s)) { printf("font build failed\n"); exit(2); }
    g_font_s[g_nfont++] = s;
    return F;
}

static ovl_list g_L;

static void draw(ovl_menu* m, int W, int H, unsigned dpi)
{
    const float s = ovl_menu_scale(W, H, dpi, 1.0f);
    ovl_begin(&g_L, W, H, font_for(s));
    ovl_menu_draw(m, &g_L, s);
}

static int text_of(ovl_menu* m, const char* key, char* out, size_t n)
{
    opt_id id = opt_find(key);
    if (id < 0) { out[0] = 0; return 0; }
    opt_text(id, out, n);
    return 1;
}

static int find_item(ovl_menu* m, const char* key)
{
    opt_id id = opt_find(key);
    for (int i = 0; i < m->nitems; i++) if (m->items[i].kind == OVL_IT_SETTING && m->items[i].id == id) return i;
    return -1;
}

static void go_tab(ovl_menu* m, const char* name)
{
    for (int k = 0; k < 12 && strcmp(ovl_menu_tab_name(m), name); k++) ovl_menu_nav(m, OVL_NAV_TAB_NEXT, 0);
    draw(m, 1707, 720, 96);
}

static void focus_item(ovl_menu* m, const char* key)
{
    int want = find_item(m, key);
    for (int k = 0; k < 64 && want >= 0 && m->focus[m->tab] != want; k++) ovl_menu_nav(m, OVL_NAV_DOWN, 0);
    draw(m, 1707, 720, 96);
}

int main(void)
{
    _putenv("OPTIONS_CONFIG=none");
    _putenv("DISPLAY_CONFIG=none");
    _putenv("PAD_CONFIG=none");
    _putenv("PRESENT_SYNC=1");          /* locks vsync (ENV) */
    _putenv("IF2_ASPECT=off");          /* a title row's own variable */
    static const opt_def title_rows[] = {
        { "aspect", NULL, "display", "display", "Display", "Screen", "Aspect ratio (field of view)", "tip",
          OPT_TEXT, OPT_RESTART, NULL, NULL, 0, 0, 0, "auto", "IF2_ASPECT", "DISPLAY_CFG",
          { NULL, NULL, NULL, NULL, NULL }, OPT_F_ENHANCEMENT, "if2", NULL },
        { "detail", "detail_distance", "options", "graphics", "Graphics", "Detail", "Detail distance", "tip",
          OPT_FLOAT, OPT_LIVE, NULL, NULL, 0.5, 2.0, 0.05, "1.0", "IF2_DETAIL", NULL,
          { "1.0", "0.75", "1.0", "1.0", "1.25" }, OPT_F_ENHANCEMENT, "if2", NULL },
        { "fps_counter", NULL, "options", "overlay", "Frame", "Counter", "FPS counter", "tip",
          OPT_ENUM, OPT_LIVE, "off|on|detailed", "Off|On|Detailed", 0, 0, 0, "off", NULL, NULL,
          { NULL, NULL, NULL, NULL, NULL }, OPT_F_ENHANCEMENT, "overlay", NULL },
        { "secret", NULL, "options", "x", "Frame", "Counter", "Hidden row", "tip",
          OPT_BOOL, OPT_LIVE, NULL, NULL, 0, 0, 0, "0", NULL, NULL, { NULL, NULL, NULL, NULL, NULL },
          OPT_F_HIDDEN, "test", NULL },
        { "mystery", NULL, "options", "x", "Experiments", "Lab", "A sibling's row", "tip",
          OPT_BOOL, OPT_LIVE, NULL, NULL, 0, 0, 0, "0", NULL, NULL, { NULL, NULL, NULL, NULL, NULL }, 0, "test", NULL },
    };
    for (unsigned i = 0; i < sizeof title_rows / sizeof title_rows[0]; i++) CHECK(opt_register(&title_rows[i]) >= 0);

    /* ---- the scale rule and the faces */
    CHECK(fabsf(ovl_menu_scale(1280, 720, 96, 1) - 0.80f) < 1e-4f);
    CHECK(fabsf(ovl_menu_scale(2560, 1080, 96, 1) - 1.00f) < 1e-4f);
    CHECK(fabsf(ovl_menu_scale(3840, 2160, 96, 1) - 2.00f) < 1e-4f);
    CHECK(fabsf(ovl_menu_scale(1707, 720, 144, 1) - 1.20f) < 1e-4f);
    CHECK(fabsf(ovl_menu_scale(2560, 1080, 96, 1.25f) - 1.25f) < 1e-4f);
    {
        int faces[OVL_NFACE][2];
        ovl_menu_faces(0.5f, faces);
        for (int i = 0; i < OVL_NFACE; i++) CHECK(faces[i][0] >= 11);
    }

    ovl_menu m;
    ovl_menu_init(&m);
    m.env.refresh_hz = 75;
    m.env.work_w = 2560; m.env.work_h = 1400;
    m.env.nmon = 1; m.env.mon[0].w = 2560; m.env.mon[0].h = 1080; m.env.mon[0].primary = 1;
    m.env.paused = 1;
    snprintf(m.env.title, sizeof m.env.title, "inFamous 2 (ps3recomp)");
    ovl_menu_opened(&m);
    draw(&m, 1707, 720, 96);

    /* ---- tabs: the six fixed ones, then a sibling's own tab */
    CHECK(m.ntab == 7);
    CHECK_STR(m.tabs[0], "Display");  CHECK_STR(m.tabs[1], "Graphics"); CHECK_STR(m.tabs[2], "Frame");
    CHECK_STR(m.tabs[3], "Controls"); CHECK_STR(m.tabs[4], "Audio");    CHECK_STR(m.tabs[5], "System");
    CHECK_STR(m.tabs[6], "Experiments");

    /* ---- layout at many sizes: the panel inside the canvas, every vertex inside it, faces >= 11 px */
    {
        static const int sz[][3] = { {1280, 720, 96}, {1707, 720, 96}, {2560, 1080, 96}, {3440, 1440, 96},
                                     {5120, 1440, 96}, {1024, 768, 96}, {3840, 2160, 192}, {1707, 720, 144},
                                     {1920, 1080, 120}, {800, 600, 96} };
        for (unsigned k = 0; k < sizeof sz / sizeof sz[0]; k++) {
            for (int t = 0; t < m.ntab; t++) {
                m.tab = t;
                ovl_menu_opened(&m);
                draw(&m, sz[k][0], sz[k][1], (unsigned)sz[k][2]);
                CHECK(!g_L.oom && g_L.nv > 0);
                CHECK(m.px >= 0 && m.py >= 0 && m.px + m.pw <= sz[k][0] && m.py + m.ph <= sz[k][1]);
                int out = 0;
                for (unsigned v = 0; v < g_L.nv; v++) {
                    const ovl_vtx* x = &g_L.v[v];
                    if ((int)x->mode != OVL_M_TEXT) continue;   /* shapes may pad 1 px for AA */
                    if (x->x < -0.5f || x->y < -0.5f || x->x > sz[k][0] + 0.5f || x->y > sz[k][1] + 0.5f) out++;
                }
                CHECK(out == 0);
                /* every text quad of a row stays inside the panel */
                int outside = 0;
                for (unsigned v = 0; v < g_L.nv; v++) {
                    const ovl_vtx* x = &g_L.v[v];
                    if ((int)x->mode != OVL_M_TEXT) continue;
                    if (x->x < m.px - 1 || x->x > m.px + m.pw + 1 || x->y < m.py - 1 || x->y > m.py + m.ph + 1) outside++;
                }
                CHECK(outside == 0);
                /* rows: the label ends before the control starts */
                for (int i = 0; i < m.nitems; i++) {
                    const ovl_item* it = &m.items[i];
                    if (it->kind != OVL_IT_SETTING) continue;
                    CHECK(it->cx0 > it->x0 && it->cx1 <= it->x1 && it->cx1 > it->cx0 + 60);
                    /* ... and so do its badges (ENV + RESTART on the env-locked aspect row) */
                    if (it->y1 >= m.ly0 && it->y0 <= m.ly1 && it->bx1 > it->cx0) {
                        printf("FAIL badges reach the control: %s %ux%u: bx1 %.0f > cx0 %.0f\n",
                               it->label, sz[k][0], sz[k][1], it->bx1, it->cx0);
                        g_fail++;
                    }
                    g_checks++;
                }
            }
            CHECK(g_L.font->face[OVL_F_TINY].px >= 11);
        }
    }

    /* ---- Display: hidden rows are absent, the env-locked aspect row is greyed and refuses */
    m.tab = 0; ovl_menu_opened(&m); draw(&m, 1707, 720, 96);
    CHECK(find_item(&m, "fullscreen") >= 0 && find_item(&m, "aspect") >= 0 && find_item(&m, "window") >= 0);
    CHECK(find_item(&m, "secret") < 0);
    {
        char before[64], after[64];
        text_of(&m, "aspect", before, sizeof before);
        focus_item(&m, "aspect");
        ovl_menu_nav(&m, OVL_NAV_RIGHT, 0);
        text_of(&m, "aspect", after, sizeof after);
        CHECK_STR(before, after);
        CHECK(strstr(m.msg, "IF2_ASPECT") != NULL);
        char vt[96];
        ovl_menu_value_text(&m, opt_find("aspect"), vt, sizeof vt);
        CHECK_STR(vt, "16:9 (PS3)");
    }
    /* window mode: a selector Windowed / Borderless fullscreen */
    {
        char vt[96];
        ovl_menu_value_text(&m, opt_find("fullscreen"), vt, sizeof vt);
        CHECK_STR(vt, "Windowed");
        focus_item(&m, "fullscreen");
        ovl_menu_nav(&m, OVL_NAV_RIGHT, 0);
        ovl_menu_value_text(&m, opt_find("fullscreen"), vt, sizeof vt);
        CHECK_STR(vt, "Borderless fullscreen");
        ovl_menu_nav(&m, OVL_NAV_RESET, 0);
        ovl_menu_value_text(&m, opt_find("fullscreen"), vt, sizeof vt);
        CHECK_STR(vt, "Windowed");
    }
    /* window size choices come from the work area */
    {
        focus_item(&m, "window");
        ovl_menu_nav(&m, OVL_NAV_ACCEPT, 0);           /* opens the choice list */
        CHECK(m.dd_open);
        int has_2560 = 0, has_3440 = 0;
        for (int i = 0; i < m.dd_n; i++) {
            if (!strcmp(m.dd_val[i], "2560x1080")) has_2560 = 1;
            if (!strcmp(m.dd_val[i], "3440x1440")) has_3440 = 1;
        }
        CHECK(has_2560 && !has_3440);
        CHECK_STR(m.dd_val[m.dd_sel], "auto");
        ovl_menu_nav(&m, OVL_NAV_DOWN, 0);
        ovl_menu_nav(&m, OVL_NAV_DOWN, 0);
        ovl_menu_nav(&m, OVL_NAV_ACCEPT, 0);
        CHECK(!m.dd_open);
        char v[64];
        text_of(&m, "window", v, sizeof v);
        CHECK_STR(v, "1280x720");
        ovl_menu_nav(&m, OVL_NAV_ACCEPT, 0);           /* open, then Back cancels */
        ovl_menu_nav(&m, OVL_NAV_DOWN, 0);
        CHECK(ovl_menu_nav(&m, OVL_NAV_BACK, 0) == OVL_ACT_NONE && !m.dd_open);
        text_of(&m, "window", v, sizeof v);
        CHECK_STR(v, "1280x720");
        opt_reset(opt_find("window"));
    }

    /* ---- Frame: the fps limit's choices for a 75 Hz monitor, vsync locked by PRESENT_SYNC */
    go_tab(&m, "Frame");
    CHECK(find_item(&m, "fps_cap") >= 0 && find_item(&m, "vsync") >= 0 && find_item(&m, "fps_counter") >= 0);
    {
        focus_item(&m, "fps_cap");
        const char* want[] = { "30", "37.5", "60", "72", "75", "120", "144", "0" };   /* 72: the VRR cap */
        for (int i = 0; i < 8; i++) {
            ovl_menu_nav(&m, OVL_NAV_RIGHT, 0);
            char v[32];
            text_of(&m, "fps_cap", v, sizeof v);
            CHECK_STR(v, want[i]);
        }
        opt_set(opt_find("fps_cap"), "37.5");
        char vt[96];
        ovl_menu_value_text(&m, opt_find("fps_cap"), vt, sizeof vt);
        CHECK_STR(vt, "37.5 fps (half of 75 Hz)");
        CHECK(fabs(opt_f(opt_find("fps_cap")) - 37.5) < 1e-9);
        opt_set(opt_find("fps_cap"), "75");
        ovl_menu_value_text(&m, opt_find("fps_cap"), vt, sizeof vt);
        CHECK_STR(vt, "75 fps (the monitor's refresh)");
        opt_set(opt_find("fps_cap"), "72");
        ovl_menu_value_text(&m, opt_find("fps_cap"), vt, sizeof vt);
        CHECK_STR(vt, "72 fps (variable refresh: just under 75 Hz)");
        opt_set(opt_find("fps_cap"), "50");              /* not a listed choice: shown and kept */
        ovl_menu_value_text(&m, opt_find("fps_cap"), vt, sizeof vt);
        CHECK_STR(vt, "50 fps");
        opt_reset(opt_find("fps_cap"));
        ovl_menu_value_text(&m, opt_find("fps_cap"), vt, sizeof vt);
        CHECK_STR(vt, "Off (unlimited)");
    }
    {
        const char* env = NULL;
        CHECK(opt_locked(opt_find("vsync"), &env) && env && !strcmp(env, "PRESENT_SYNC"));
        focus_item(&m, "vsync");
        ovl_menu_nav(&m, OVL_NAV_LEFT, 0);
        CHECK(opt_i(opt_find("vsync")) == 1);
        CHECK(strstr(m.msg, "PRESENT_SYNC") != NULL);
        ovl_menu_nav(&m, OVL_NAV_ACCEPT, 0);
        CHECK(!m.dd_open);                               /* a locked row opens no list */
    }
    /* the toggle: tearing (restart class) */
    {
        focus_item(&m, "tearing");
        ovl_menu_nav(&m, OVL_NAV_ACCEPT, 0);
        CHECK(opt_i(opt_find("tearing")) == 1);
        CHECK(opt_restart_pending_row(opt_find("tearing")) == 1);
        CHECK(opt_restart_pending() >= 1);
        ovl_menu_nav(&m, OVL_NAV_ACCEPT, 0);
        CHECK(opt_i(opt_find("tearing")) == 0 && !opt_restart_pending_row(opt_find("tearing")));
    }

    /* ---- Graphics: preset row first, slider steps, presets */
    go_tab(&m, "Graphics");
    CHECK(m.items[1].kind == OVL_IT_PRESET);
    CHECK(find_item(&m, "brightness") >= 0 && find_item(&m, "anisotropy") >= 0 && find_item(&m, "detail") >= 0);
    {   /* Shadow filtering: its own group, after Textures; three choices */
        const int si = find_item(&m, "shadow_filter");
        CHECK(si > find_item(&m, "anisotropy"));
        CHECK(si > 0 && m.items[si - 1].kind == OVL_IT_GROUP);
        char lab[8][80];
        int cur = -1;
        CHECK(ovl_menu_row_positions(&m, opt_find("shadow_filter"), lab, 8, &cur) == 3 && cur == 0);
        CHECK_STR(lab[0], "PS3"); CHECK_STR(lab[1], "Soft"); CHECK_STR(lab[2], "Softer");
    }
    {
        focus_item(&m, "brightness");
        ovl_menu_nav(&m, OVL_NAV_RIGHT, 0);
        CHECK(fabs(opt_f(opt_find("brightness")) - 1.05) < 1e-9);
        ovl_menu_nav(&m, OVL_NAV_RIGHT_BIG, 0);
        CHECK(fabs(opt_f(opt_find("brightness")) - 1.30) < 1e-9);
        char vt[32];
        ovl_menu_value_text(&m, opt_find("brightness"), vt, sizeof vt);
        CHECK_STR(vt, "1.30");
        for (int i = 0; i < 60; i++) ovl_menu_nav(&m, OVL_NAV_LEFT, 0);
        CHECK(fabs(opt_f(opt_find("brightness")) - 0.5) < 1e-9);       /* clamped at the slider's end */
        ovl_menu_nav(&m, OVL_NAV_RESET, 0);
        CHECK(opt_is_default(opt_find("brightness")));
    }
    {
        CHECK(opt_preset_current() == OPT_PRESET_PS3);
        int k = 0;
        while (m.focus[m.tab] != 1 && k++ < 40) ovl_menu_nav(&m, OVL_NAV_UP, 0);
        ovl_menu_nav(&m, OVL_NAV_ACCEPT, 0);             /* the preset list */
        CHECK(m.dd_open && m.dd_n == OPT_NPRESETS);
        ovl_menu_nav(&m, OVL_NAV_END, 0);
        ovl_menu_nav(&m, OVL_NAV_ACCEPT, 0);
        CHECK(opt_preset_current() == OPT_PRESET_ULTRA);
        char v[32];
        text_of(&m, "anisotropy", v, sizeof v); CHECK_STR(v, "16");
        text_of(&m, "detail", v, sizeof v);     CHECK_STR(v, "1.25");
        text_of(&m, "shadow_filter", v, sizeof v); CHECK_STR(v, "softer");   /* Ultra: Softer (a restart row) */
        CHECK(opt_restart_pending_row(opt_find("shadow_filter")) == 1);
        focus_item(&m, "anisotropy");
        ovl_menu_nav(&m, OVL_NAV_LEFT, 0);               /* 8x: no preset has that */
        CHECK(opt_preset_current() == -1);
        draw(&m, 1707, 720, 96);
        k = 0;
        while (m.focus[m.tab] != 1 && k++ < 40) ovl_menu_nav(&m, OVL_NAV_UP, 0);
        ovl_menu_nav(&m, OVL_NAV_RESET, 0);              /* reset on the preset row: PS3 Original */
        CHECK(opt_preset_current() == OPT_PRESET_PS3);
        CHECK(opt_is_default(opt_find("anisotropy")) && opt_is_default(opt_find("detail")));
    }

    /* ---- Controls: the deadzone slider has an Auto stop left of 0 */
    go_tab(&m, "Controls");
    {
        focus_item(&m, "deadzone");
        char vt[32];
        ovl_menu_value_text(&m, opt_find("deadzone"), vt, sizeof vt);
        CHECK_STR(vt, "Auto");
        ovl_menu_nav(&m, OVL_NAV_RIGHT, 0);
        CHECK(fabs(opt_f(opt_find("deadzone")) - 0.0) < 1e-9);
        ovl_menu_nav(&m, OVL_NAV_RIGHT, 0);
        CHECK(fabs(opt_f(opt_find("deadzone")) - 1.0) < 1e-9);
        ovl_menu_value_text(&m, opt_find("deadzone"), vt, sizeof vt);
        CHECK_STR(vt, "1%");
        ovl_menu_nav(&m, OVL_NAV_LEFT, 0);
        ovl_menu_nav(&m, OVL_NAV_LEFT, 0);
        ovl_menu_value_text(&m, opt_find("deadzone"), vt, sizeof vt);
        CHECK_STR(vt, "Auto");
        /* mouse: a drag along the slider */
        draw(&m, 1707, 720, 96);
        const int i = find_item(&m, "mouse_sensitivity");
        CHECK(i >= 0);
        if (i >= 0) {
            ovl_item* it = &m.items[i];
            const int cy = (int)((it->y0 + it->y1) / 2);
            ovl_menu_mouse_move(&m, (int)it->cx0, cy);
            ovl_menu_mouse_button(&m, 0, 1, (int)it->cx0, cy);
            CHECK(fabs(opt_f(opt_find("mouse_sensitivity")) - 0.1) < 1e-6);
            ovl_menu_mouse_move(&m, (int)it->cx1, cy);           /* past the track's end */
            CHECK(fabs(opt_f(opt_find("mouse_sensitivity")) - 5.0) < 1e-6);
            ovl_menu_mouse_button(&m, 0, 0, (int)it->cx1, cy);
            ovl_menu_mouse_move(&m, (int)it->cx0 + 2, cy);       /* released: no more drag */
            CHECK(fabs(opt_f(opt_find("mouse_sensitivity")) - 5.0) < 1e-6);
            ovl_menu_mouse_button(&m, 1, 1, (int)it->x0 + 20, cy);   /* right click: default */
            CHECK(opt_is_default(opt_find("mouse_sensitivity")));
        }
        /* a click on a toggle */
        draw(&m, 1707, 720, 96);
        const int t = find_item(&m, "mouse_invert_y");
        if (t >= 0) {
            ovl_item* it = &m.items[t];
            const int cy = (int)((it->y0 + it->y1) / 2);
            ovl_menu_mouse_button(&m, 0, 1, (int)it->cx1 - 10, cy);
            CHECK(opt_i(opt_find("mouse_invert_y")) == 1);
            ovl_menu_mouse_button(&m, 0, 0, (int)it->cx1 - 10, cy);
            ovl_menu_mouse_button(&m, 0, 1, (int)it->x0 + 20, cy);   /* on the label: focus only */
            CHECK(opt_i(opt_find("mouse_invert_y")) == 1);
            opt_reset(opt_find("mouse_invert_y"));
        }
    }

    /* ---- Audio */
    go_tab(&m, "Audio");
    CHECK(find_item(&m, "volume") >= 0 && find_item(&m, "mute_unfocused") >= 0);
    focus_item(&m, "volume");
    ovl_menu_nav(&m, OVL_NAV_LEFT, 0);
    CHECK(opt_i(opt_find("volume")) == 95);
    ovl_menu_nav(&m, OVL_NAV_RESET, 0);
    CHECK(opt_i(opt_find("volume")) == 100);

    /* ---- System: reset everything needs a second press */
    go_tab(&m, "System");
    {
        int act = -1;
        for (int i = 0; i < m.nitems; i++) if (m.items[i].kind == OVL_IT_ACTION && m.items[i].action == OVL_ACTION_RESET_ALL) act = i;
        CHECK(act >= 0);
        int info = 0;
        for (int i = 0; i < m.nitems; i++) info += m.items[i].kind == OVL_IT_INFO;
        CHECK(info >= 4);
        opt_set(opt_find("brightness"), "1.4");
        opt_set(opt_find("rumble"), "50");
        while (m.focus[m.tab] != act) ovl_menu_nav(&m, OVL_NAV_DOWN, 0);
        m.now = 10.0;
        ovl_menu_nav(&m, OVL_NAV_ACCEPT, 0);
        CHECK(!opt_is_default(opt_find("brightness")));      /* first press only arms it */
        m.now = 11.0;
        ovl_menu_nav(&m, OVL_NAV_ACCEPT, 0);
        CHECK(opt_is_default(opt_find("brightness")) && opt_is_default(opt_find("rumble")));
        CHECK(opt_i(opt_find("vsync")) == 1);                  /* env-locked: untouched */
        m.now = 20.0;
        opt_set(opt_find("brightness"), "1.4");
        ovl_menu_nav(&m, OVL_NAV_ACCEPT, 0);
        m.now = 30.0;                                          /* too late: arms again, nothing reset */
        ovl_menu_nav(&m, OVL_NAV_ACCEPT, 0);
        CHECK(!opt_is_default(opt_find("brightness")));
        opt_reset(opt_find("brightness"));
        for (int i = 0; i < m.nitems; i++)
            if (m.items[i].kind == OVL_IT_ACTION && m.items[i].action == OVL_ACTION_OPEN_FOLDER) {
                while (m.focus[m.tab] != i) ovl_menu_nav(&m, OVL_NAV_DOWN, 0);
                CHECK(ovl_menu_nav(&m, OVL_NAV_ACCEPT, 0) == OVL_ACT_OPEN_FOLDER);
            }
    }

    /* ---- tabs wrap, Back / close, the close button, clicks outside, tab clicks */
    {
        go_tab(&m, "Display");
        ovl_menu_nav(&m, OVL_NAV_TAB_PREV, 1);
        CHECK_STR(ovl_menu_tab_name(&m), "Experiments");
        CHECK(m.input_pad == 1);
        ovl_menu_nav(&m, OVL_NAV_TAB_NEXT, 0);
        CHECK_STR(ovl_menu_tab_name(&m), "Display");
        CHECK(ovl_menu_nav(&m, OVL_NAV_BACK, 0) == OVL_ACT_CLOSE);
        CHECK(ovl_menu_nav(&m, OVL_NAV_CLOSE, 1) == OVL_ACT_CLOSE);
        draw(&m, 2560, 1080, 96);
        CHECK(ovl_menu_mouse_button(&m, 0, 1, (int)m.close_cx, (int)m.close_cy) == OVL_ACT_CLOSE);
        CHECK(ovl_menu_mouse_button(&m, 0, 1, 2, 2) == OVL_ACT_CLOSE);           /* outside the panel */
        const int tx = (int)((m.tab_x0[2] + m.tab_x1[2]) / 2), ty = (int)((m.tab_y0 + m.tab_y1) / 2);
        CHECK(ovl_menu_mouse_button(&m, 0, 1, tx, ty) == OVL_ACT_NONE);
        CHECK_STR(ovl_menu_tab_name(&m), "Frame");
    }

    /* ---- focus wraps and skips headers; hover moves focus */
    {
        go_tab(&m, "Controls");
        const int first = m.focus[m.tab];
        CHECK(m.items[first].kind == OVL_IT_SETTING);
        ovl_menu_nav(&m, OVL_NAV_UP, 0);
        CHECK(m.focus[m.tab] != first && m.items[m.focus[m.tab]].kind == OVL_IT_SETTING);
        ovl_menu_nav(&m, OVL_NAV_DOWN, 0);
        CHECK(m.focus[m.tab] == first);
        draw(&m, 1707, 720, 96);
        int j = -1;
        for (int i = m.nitems - 1; i >= 0; i--) if (m.items[i].kind == OVL_IT_SETTING && m.items[i].y1 < m.ly1) { j = i; break; }
        CHECK(j >= 0);
        if (j >= 0) {
            ovl_menu_mouse_move(&m, (int)m.items[j].x0 + 30, (int)((m.items[j].y0 + m.items[j].y1) / 2));
            CHECK(m.focus[m.tab] == j);
        }
        /* a long list scrolls: Ctrl-End equivalent keeps the focus visible */
        ovl_menu_nav(&m, OVL_NAV_END, 0);
        draw(&m, 1280, 720, 96);
        const ovl_item* it = &m.items[m.focus[m.tab]];
        CHECK(it->y0 >= m.ly0 - 1 && it->y1 <= m.ly1 + 1);
    }

    /* ---- quit: the System tab's button, or Triangle / Y / Ctrl+Q on any tab -- two presses within 4 s */
    {
        go_tab(&m, "System");
        int q = -1, first = -1, ra = -1;
        for (int i = 0; i < m.nitems; i++) {
            if (m.items[i].kind == OVL_IT_ACTION && m.items[i].action == OVL_ACTION_QUIT) q = i;
            if (m.items[i].kind == OVL_IT_ACTION && m.items[i].action == OVL_ACTION_RESET_ALL) ra = i;
            if (first < 0 && m.items[i].kind != OVL_IT_GROUP && m.items[i].kind != OVL_IT_INFO) first = i;
        }
        CHECK(q >= 0 && ra >= 0);
        CHECK(first != q);                                     /* never the row the tab opens on */
        for (int k = 0; k < 64 && m.focus[m.tab] != q; k++) ovl_menu_nav(&m, OVL_NAV_DOWN, 0);
        m.now = 100.0;
        CHECK(ovl_menu_nav(&m, OVL_NAV_ACCEPT, 0) == OVL_ACT_NONE);       /* the first press only arms it */
        draw(&m, 1707, 720, 96);
        m.now = 101.0;
        CHECK(ovl_menu_nav(&m, OVL_NAV_ACCEPT, 0) == OVL_ACT_QUIT);
        go_tab(&m, "Display");
        m.now = 110.0;
        CHECK(ovl_menu_nav(&m, OVL_NAV_QUIT, 1) == OVL_ACT_NONE);
        m.now = 115.0;                                         /* too late: arms again */
        CHECK(ovl_menu_nav(&m, OVL_NAV_QUIT, 1) == OVL_ACT_NONE);
        m.now = 116.0;
        CHECK(ovl_menu_nav(&m, OVL_NAV_QUIT, 1) == OVL_ACT_QUIT);
        go_tab(&m, "System");                                  /* an armed reset-all is not half a quit */
        for (int k = 0; k < 64 && m.focus[m.tab] != ra; k++) ovl_menu_nav(&m, OVL_NAV_UP, 0);
        m.now = 120.0;
        ovl_menu_nav(&m, OVL_NAV_ACCEPT, 0);
        m.now = 121.0;
        CHECK(ovl_menu_nav(&m, OVL_NAV_QUIT, 1) == OVL_ACT_NONE);
        m.now = 122.0;
        CHECK(ovl_menu_nav(&m, OVL_NAV_ACCEPT, 0) == OVL_ACT_NONE);       /* nor the other way round */
    }

    /* ---- another front end (ovl_menu_row_positions / _choose / select_tab): the same choices, stops,
     *      labels and setters as the overlay's own widgets */
    {
        char lab[64][80];
        int cur = -2;
        ovl_menu_select_tab(&m, 0);
        CHECK(m.tab == 0 && find_item(&m, "fullscreen") >= 0);
        ovl_menu_select_tab(&m, 99);                           /* no such tab: unchanged */
        CHECK(m.tab == 0);
        const opt_id fs = opt_find("fullscreen"), af = opt_find("anisotropy"), vol = opt_find("volume"),
                     dz = opt_find("deadzone"), vs = opt_find("vsync"), det = opt_find("detail");
        /* a toggle with a hint's labels */
        CHECK(ovl_menu_row_positions(&m, fs, lab, 64, &cur) == 2);
        CHECK(cur == 0);
        CHECK_STR(lab[0], "Windowed"); CHECK_STR(lab[1], "Borderless fullscreen");
        /* a selector */
        CHECK(ovl_menu_row_positions(&m, af, lab, 64, &cur) == 5);
        CHECK(cur == 0);
        CHECK_STR(lab[0], "Game (PS3)"); CHECK_STR(lab[4], "16x");
        CHECK(ovl_menu_row_choose(&m, af, 4, 64) == OPT_SET_CHANGED);
        char vt[96];
        ovl_menu_value_text(&m, af, vt, sizeof vt);
        CHECK_STR(vt, "16x");
        CHECK(ovl_menu_row_positions(&m, af, lab, 64, &cur) == 5 && cur == 4);
        CHECK(ovl_menu_row_choose(&m, af, 4, 64) == OPT_SET_SAME);
        CHECK(ovl_menu_row_choose(&m, af, 5, 64) == OPT_SET_REFUSED);
        CHECK(ovl_menu_row_choose(&m, af, -1, 64) == OPT_SET_REFUSED);
        CHECK(ovl_menu_row_choose(&m, af, 0, 64) == OPT_SET_CHANGED);
        /* a slider: 0..100 by 5, the hint's format */
        CHECK(ovl_menu_row_positions(&m, vol, lab, 64, &cur) == 21);
        CHECK(cur == 20);
        CHECK_STR(lab[0], "0%"); CHECK_STR(lab[20], "100%");
        CHECK(ovl_menu_row_choose(&m, vol, 15, 64) == OPT_SET_CHANGED);
        CHECK(fabs(opt_f(vol) - 75.0) < 1e-9);
        ovl_menu_value_text(&m, vol, vt, sizeof vt);
        CHECK_STR(vt, "75%");
        /* off a stop (a hand-edited value): a position of its own, in order */
        CHECK(opt_set(vol, "37") == OPT_SET_CHANGED);
        CHECK(ovl_menu_row_positions(&m, vol, lab, 64, &cur) == 22);
        CHECK(cur == 8);
        CHECK_STR(lab[7], "35%"); CHECK_STR(lab[8], "37%"); CHECK_STR(lab[9], "40%");
        CHECK(ovl_menu_row_choose(&m, vol, 9, 64) == OPT_SET_CHANGED);
        CHECK(fabs(opt_f(vol) - 40.0) < 1e-9);
        CHECK(opt_reset(vol) == OPT_SET_CHANGED);
        /* the word stop ("auto") first, then 0..40 */
        CHECK(ovl_menu_row_positions(&m, dz, lab, 64, &cur) == 42);
        CHECK(cur == 0);
        CHECK_STR(lab[0], "Auto"); CHECK_STR(lab[1], "0%"); CHECK_STR(lab[41], "40%");
        CHECK(ovl_menu_row_choose(&m, dz, 11, 64) == OPT_SET_CHANGED);
        CHECK(fabs(opt_f(dz) - 10.0) < 1e-9);
        /* thinned to fit: the word stop, the ends and the current value stay */
        const int nt = ovl_menu_row_positions(&m, dz, lab, 16, &cur);
        CHECK(nt > 8 && nt <= 16);
        CHECK_STR(lab[0], "Auto"); CHECK_STR(lab[1], "0%"); CHECK_STR(lab[nt - 1], "40%");
        CHECK(cur > 0 && !strcmp(lab[cur], "10%"));
        CHECK(ovl_menu_row_choose(&m, dz, 0, 16) == OPT_SET_CHANGED);
        CHECK(opt_f(dz) < 0);
        /* the title's float slider keeps its format */
        CHECK(ovl_menu_row_positions(&m, det, lab, 64, &cur) == 31);
        CHECK(cur == 10);
        CHECK_STR(lab[10], "1.00\xC3\x97");
        /* env-locked: refused, and the menu says why; its positions still show */
        CHECK(ovl_menu_row_positions(&m, vs, lab, 64, &cur) == 5 && cur == 1);
        m.msg[0] = 0;
        CHECK(ovl_menu_row_choose(&m, vs, 0, 64) == OPT_SET_REFUSED);
        CHECK(strstr(m.msg, "PRESENT_SYNC") != NULL);
        CHECK(opt_i(vs) == 1);
        /* a RESTART row is noted */
        const opt_id pr = opt_find("present");
        m.msg[0] = 0;
        CHECK(ovl_menu_row_positions(&m, pr, lab, 64, &cur) == 2 && cur == 0);
        CHECK(ovl_menu_row_choose(&m, pr, 1, 64) == OPT_SET_CHANGED);
        CHECK(strstr(m.msg, "restart") != NULL);
        CHECK(opt_reset(pr) == OPT_SET_CHANGED);
        /* presets */
        CHECK(ovl_menu_row_positions(&m, OVL_ROW_PRESET, lab, 64, &cur) == OPT_NPRESETS);
        CHECK_STR(lab[0], "PS3 Original"); CHECK_STR(lab[4], "Ultra");
        CHECK(ovl_menu_row_choose(&m, OVL_ROW_PRESET, 4, 64) == OPT_SET_CHANGED);
        CHECK(opt_preset_current() == 4);
        CHECK(ovl_menu_row_positions(&m, OVL_ROW_PRESET, lab, 64, &cur) == OPT_NPRESETS && cur == 4);
        ovl_menu_value_text(&m, af, vt, sizeof vt);
        CHECK_STR(vt, "16x");                                  /* the overlay shows what the preset set */
        CHECK(ovl_menu_row_choose(&m, OVL_ROW_PRESET, 0, 64) == OPT_SET_CHANGED);
        /* no such row */
        CHECK(ovl_menu_row_positions(&m, 9999, lab, 64, &cur) == 0 && cur == -1);
        CHECK(ovl_menu_row_choose(&m, 9999, 0, 64) == OPT_SET_REFUSED);
        ovl_menu_opened(&m);
    }

    /* ---- OSD and notice helpers draw inside the canvas */
    {
        ovl_begin(&g_L, 1707, 720, font_for(0.8f));
        const float r4[4] = { 213, 0, 1493, 720 };
        ovl_draw_osd(&g_L, 0.8f, 1, r4, "75 FPS", "13.3 ms avg");
        ovl_draw_notice(&g_L, 0.8f, "Saved to slot 3", 1.0f);
        CHECK(g_L.nv > 0);
        for (unsigned v = 0; v < g_L.nv; v++) CHECK(g_L.v[v].x >= 0 && g_L.v[v].x <= 1707);
    }

    printf("%s: %d checks, %d failures\n", g_fail ? "FAILED" : "PASSED", g_checks, g_fail);
    return g_fail ? 1 : 0;
}
