/*
 * ps3recomp - the options overlay's menu: model, layout, drawing and
 * navigation (libs/video/ovl_menu.c). OS-free apart from the GDI font types;
 * it reads and writes settings only through include/ps3emu/options.h, and
 * knows the world only through ovl_menu_env, so a test can drive it with no
 * window and no GPU (libs/video/tests/test_ovl_menu.c).
 *
 * Tabs and rows come from the store's table (opt_def tab / group / label /
 * tip / type / values): a row registered by any module shows up in its tab
 * with no change here; rows nobody registered (render scale, AA, texture
 * packs before their engines land) simply are not there. The fixed tabs are
 * Display, Graphics, Frame, Controls, Audio, System; another tab name gets a
 * tab of its own after them.
 *
 * All coordinates are canvas pixels (the overlay's surface: the window's
 * client area, or the picture for the backbuffer host); s is the UI scale.
 * The host owns time (seconds), input routing and the draw list's GPU side.
 */
#ifndef PS3RECOMP_OVL_MENU_H
#define PS3RECOMP_OVL_MENU_H

#include "ovl_draw.h"
#include "ps3emu/options.h"

#ifdef __cplusplus
extern "C" {
#endif

/* Faces of the atlas, in this order (ovl_menu_faces gives their sizes). */
enum { OVL_F_BODY, OVL_F_SMALL, OVL_F_HEAD, OVL_F_TITLE, OVL_F_BODYB, OVL_F_TINY, OVL_F_OSD, OVL_NFACE };
void ovl_menu_faces(float s, int faces[OVL_NFACE][2]);

/* UI scale for a canvas: max(h/1080, 0.8, 0.8*dpi/96) * user (1 = auto),
 * rounded to 0.05 (one atlas per step). */
float ovl_menu_scale(int canvas_w, int canvas_h, unsigned dpi, float user);

typedef struct {
    double refresh_hz;             /* the window's monitor (0 = unknown) */
    int    work_w, work_h;         /* that monitor's work area, for the window size choices */
    int    nmon;
    struct { int w, h, primary; } mon[8];
    int    pad_kind;               /* the pad that navigated last (pad_host.h PADHOST_KIND_*), 0 none */
    int    paused;                 /* the game was told the system has the pad (flag on) */
    char   title[96];              /* "inFamous 2 (ps3recomp)" */
    char   host[96];               /* "DirectComposition ..." / "the game's backbuffer (fallback)" */
    char   adapter[96];            /* the GPU */
    char   build[48];
} ovl_menu_env;

typedef enum {
    OVL_NAV_UP, OVL_NAV_DOWN, OVL_NAV_LEFT, OVL_NAV_RIGHT, OVL_NAV_LEFT_BIG, OVL_NAV_RIGHT_BIG,
    OVL_NAV_ACCEPT, OVL_NAV_BACK, OVL_NAV_TAB_PREV, OVL_NAV_TAB_NEXT, OVL_NAV_RESET,
    OVL_NAV_HOME, OVL_NAV_END, OVL_NAV_PAGE_UP, OVL_NAV_PAGE_DOWN, OVL_NAV_CLOSE,
    OVL_NAV_QUIT                   /* Triangle / Y, Ctrl+Q: quit the game (pressed twice) */
} ovl_nav;

/* What the host has to do after an input. */
enum { OVL_ACT_NONE = 0, OVL_ACT_CLOSE, OVL_ACT_OPEN_FOLDER, OVL_ACT_QUIT };

enum { OVL_IT_GROUP, OVL_IT_SETTING, OVL_IT_PRESET, OVL_IT_ACTION, OVL_IT_INFO };
enum { OVL_ACTION_RESET_ALL = 1, OVL_ACTION_OPEN_FOLDER, OVL_ACTION_QUIT };

#define OVL_MAXTAB   10
#define OVL_MAXITEM  96
#define OVL_MAXCHOICE 48

typedef struct {
    int    kind;
    opt_id id;                     /* OVL_IT_SETTING */
    int    action;                 /* OVL_IT_ACTION */
    char   label[96];
    char   info[200];              /* OVL_IT_INFO: its value */
    /* layout of the last frame (canvas pixels, scrolled) */
    float  x0, y0, x1, y1;
    float  cx0, cx1;               /* the control */
    float  bx0, bx1;               /* the badges after the label */
    int    ui;                     /* widget: OVL_UI_* (ovl_menu.c) */
} ovl_item;

typedef struct ovl_menu {
    ovl_menu_env env;
    double now;                    /* seconds, set by the host */
    float  s;                      /* UI scale of the font in use */
    int    W, H;
    /* tabs */
    int    ntab, tab;
    char   tabs[OVL_MAXTAB][24];
    int    focus[OVL_MAXTAB];
    float  scroll[OVL_MAXTAB];
    /* the current tab's items */
    ovl_item items[OVL_MAXITEM];
    int    nitems;
    int    rows_seen;              /* opt_count() when the items were built */
    /* layout */
    float  px, py, pw, ph;
    float  lx0, lx1, ly0, ly1;     /* the list viewport */
    float  ix0, ix1;               /* the info pane (ix1 <= ix0: hidden) */
    float  tab_x0[OVL_MAXTAB], tab_x1[OVL_MAXTAB], tab_y0, tab_y1;
    float  close_cx, close_cy, close_r;
    float  content_h;
    /* the choice list (dropdown) */
    int    dd_open, dd_item, dd_sel, dd_first, dd_n, dd_vis;
    char   dd_val[OVL_MAXCHOICE][48], dd_lab[OVL_MAXCHOICE][80];
    float  dd_x0, dd_y0, dd_x1, dd_y1, dd_ih;
    /* mouse */
    int    mx, my, mouse_in, drag_item, hover_item, hover_badge;
    double hover_since;
    int    input_pad;              /* the last navigation came from a controller (button hints) */
    /* footer message */
    char   msg[200];
    unsigned msg_col;
    double msg_until;
    double confirm_until;          /* "reset all" / "quit": the second press before this */
    int    confirm_what;           /* which: OVL_ACTION_RESET_ALL or OVL_ACTION_QUIT */
    int    dirty;                  /* something changed: draw again */
} ovl_menu;

void ovl_menu_init(ovl_menu* m);
/* The menu was opened: keep the tab, re-check the rows. */
void ovl_menu_opened(ovl_menu* m);
/* Lay out and draw the open menu into L (canvas L->W x L->H, font L->font
 * at scale s). */
void ovl_menu_draw(ovl_menu* m, ovl_list* L, float s);

int  ovl_menu_nav(ovl_menu* m, ovl_nav nav, int from_pad);       /* OVL_ACT_* */
int  ovl_menu_mouse_move(ovl_menu* m, int x, int y);
int  ovl_menu_mouse_button(ovl_menu* m, int button, int down, int x, int y);  /* 0 left, 1 right */
int  ovl_menu_mouse_wheel(ovl_menu* m, int delta, int x, int y);              /* +120 = away */
void ovl_menu_mouse_leave(ovl_menu* m);
/* A tooltip or a message expires at this time (0: nothing pending). */
double ovl_menu_next_wake(const ovl_menu* m);

/* Small boxes the host draws without the menu: the FPS counter and notices. */
void ovl_draw_osd(ovl_list* L, float s, int corner, const float rect[4], const char* line1, const char* line2);
void ovl_draw_notice(ovl_list* L, float s, const char* text, float alpha);

/* Tests: the label of the value a row shows, and the current tab's name. */
void ovl_menu_value_text(ovl_menu* m, opt_id id, char* out, size_t n);
const char* ovl_menu_tab_name(const ovl_menu* m);

/* Another front end of this model: a title's own menu, drawn by the game (the inFamous 2 port's
 * src/if2_menu.cpp puts these rows in the game's own Options screen). It walks the same tabs and rows
 * (m->tabs / m->ntab, and m->items after ovl_menu_select_tab), offers the same choices and slider stops
 * with the same labels, and changes values through the same setters (an env-locked row is refused, a
 * RESTART row noted; m->msg says so), so both front ends read and write the store alike and a change
 * made in one shows in the other.
 *   ovl_menu_row_positions: the positions row id takes, in order -- a selector's or a toggle's choices,
 *     a slider's stops (its word stop, then lo..hi by the step, thinned to fit max; the current value is
 *     always one of them), the presets for OVL_ROW_PRESET -- with their labels (UTF-8); *cur = the
 *     current one (-1: none, a preset row on "custom"). 0 = no such row.
 *   ovl_menu_row_choose: set position pos of that list (the same max): OPT_SET_CHANGED, OPT_SET_SAME,
 *     or OPT_SET_REFUSED (env-locked, or no such position). */
#define OVL_ROW_PRESET (-2)
void ovl_menu_select_tab(ovl_menu* m, int tab);
int  ovl_menu_row_positions(ovl_menu* m, opt_id id, char (*lab)[80], int max, int* cur);
int  ovl_menu_row_choose(ovl_menu* m, opt_id id, int pos, int max);
/* The overlay host's (ovl.c) view of the window now -- its monitor's refresh rate and work area, every
 * monitor, the title -- for such a front end's choices (frame rate, window size, monitor). Any thread.
 * 0 before the overlay is installed (e is then zeroed). Not in ovl_menu.c: the host defines it. */
int  ovl_menu_env_now(ovl_menu_env* e);

#ifdef __cplusplus
}
#endif
#endif /* PS3RECOMP_OVL_MENU_H */
