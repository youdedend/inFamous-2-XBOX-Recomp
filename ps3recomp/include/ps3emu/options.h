/*
 * ps3recomp - the settings store (libs/system/options.c)
 *
 * One table of settings. A row (opt_def) says what a setting is: its ini key,
 * type and range or choices, built-in default, the environment variable that
 * overrides it, its preset values, and when a change takes effect. The store
 * keeps one value per row, read lock-free by the code that uses it, and writes
 * menu changes to a comment-preserving config\options.ini.
 *
 * Layers, lowest priority first:
 *   1. the built-in default        -- ALWAYS today's behaviour: no options.ini
 *                                     and no env = exactly the old code paths
 *   2. the row's home file         -- config\display.ini or config\input.ini
 *                                     (git-tracked, read as before, never
 *                                     written by the store)
 *   3. config\options.ini          -- the menu's file (git-ignored). Found as
 *                                     OPTIONS_CONFIG=<file> (OPTIONS_CONFIG=none:
 *                                     no file, nothing saved), else the first of
 *                                     .\options.ini, .\config\options.ini and
 *                                     options.ini next to the exe; created on the
 *                                     first save in .\config\ when that folder
 *                                     exists (else next to the exe)
 *   4. the environment             -- the row's own variable (FPS_CAP, ...) or a
 *                                     multi-setting one (DISPLAY_CFG, PAD_KBM,
 *                                     PAD_HOST, OPTIONS_CFG="k=v|k=v"). A setting
 *                                     set this way is LOCKED: opt_set refuses it
 *                                     and it is never saved.
 * The home parsers (display.ini: rsx_d3d12_backend.c, input.ini: cellPad.c)
 * read options.ini's [display] / input sections between their file and their
 * env overrides (opt_layer_text), so every consumer sees the same value; keys
 * the store has no row for pass through unchanged.
 *
 * Saving: every opt_set saves at once (tmp file + atomic replace), because the
 * window-close path ends in ExitProcess. A value equal to what the lower
 * layers give goes back to its commented "# key = default" line; nothing else
 * in the file changes (comments, order, line endings, encoding are kept).
 *
 * Threads: getters are lock-free (one 64-bit slot per row) and may be called
 * from any thread, also on hot paths -- poll opt_generation() to re-read only
 * after a change. opt_set / opt_reset / presets may be called from any thread;
 * OPT_ON_SETTER callbacks run on the setter's thread, OPT_ON_RENDER callbacks
 * on the render (window) thread inside opt_render_point(), which the presenting
 * backend calls right after the game's Present -- never mid-frame. Live
 * renderer state (vsync, anisotropy, brightness) is latched there.
 *
 * Unit test: libs/system/tests/test_options_store.c (no game data).
 */
#ifndef PS3EMU_OPTIONS_H
#define PS3EMU_OPTIONS_H

#include <stddef.h>

#ifdef __cplusplus
extern "C" {
#endif

typedef enum { OPT_BOOL, OPT_INT, OPT_FLOAT, OPT_ENUM, OPT_TEXT } opt_type;

/* When a change takes effect. */
typedef enum {
    OPT_LIVE,       /* at once (the next read of the value)                     */
    OPT_FRAME,      /* at the next frame boundary (latched at opt_render_point)  */
    OPT_RELOAD,     /* at the next frame boundary, with a cache flush (a hitch)  */
    OPT_RESTART     /* at the next launch                                        */
} opt_apply;

enum { OPT_PRESET_PS3 = 0, OPT_PRESET_LOW, OPT_PRESET_MED, OPT_PRESET_HIGH, OPT_PRESET_ULTRA,
       OPT_NPRESETS };

enum {
    OPT_F_ENHANCEMENT  = 1,    /* beyond the PS3's output                    */
    OPT_F_EXPERIMENTAL = 2,
    OPT_F_ADVANCED     = 4,    /* troubleshooting rows                       */
    OPT_F_HIDDEN       = 8     /* not shown by a menu                        */
};

/* Where the current value came from. */
typedef enum {
    OPT_SRC_DEFAULT = 0,       /* built-in default                           */
    OPT_SRC_HOME,              /* display.ini / input.ini                    */
    OPT_SRC_FILE,              /* options.ini                                */
    OPT_SRC_MENU,              /* opt_set at run time                        */
    OPT_SRC_ENV                /* environment: locked                        */
} opt_source_kind;

typedef struct opt_def {
    const char* key;        /* ini spelling, unique (names compare ignoring case, ' ', '_', '-') */
    const char* alias;      /* other accepted spellings, '|' separated, or NULL */
    const char* home;       /* "display" | "input" | "options": the shipped file that may hold it */
    const char* section;    /* its options.ini section ("display", "mouse", "graphics", ...) */
    const char* tab;        /* UI: tab, group, label, help text */
    const char* group;
    const char* label;
    const char* tip;
    opt_type    type;
    opt_apply   apply;
    const char* values;     /* OPT_ENUM: "game|2|4|8|16"; OPT_INT/FLOAT: extra words ("auto") */
    const char* labels;     /* OPT_ENUM: the matching UI text, '|' separated */
    double      lo, hi, step;
    const char* dflt;       /* built-in default = today's behaviour */
    const char* env;        /* single-setting env variable, or NULL */
    const char* env_multi;  /* "k=v|k=v" env variable that may also set it (DISPLAY_CFG, ...) */
    const char* preset[OPT_NPRESETS];   /* NULL: the preset leaves it alone */
    unsigned    flags;      /* OPT_F_* */
    const char* owner;      /* module that implements it (logs / UI) */
    int       (*check)(const char* v);  /* OPT_TEXT validator (1 = ok), or NULL */
} opt_def;

typedef int opt_id;          /* -1 = no such setting */

/* Registration. Any time, any thread; a row registered after the files were
 * read resolves its value at once. The toolkit's own rows (frame limit,
 * vsync, display, input, ...) are built in. Returns the id, or -1 (duplicate
 * key, table full, or a default its own row rejects). */
opt_id   opt_register(const opt_def* d);
opt_id   opt_find(const char* key);                 /* by key or alias */
int      opt_count(void);
const opt_def* opt_def_of(opt_id id);

/* Values (lock-free). opt_i/opt_f: bool 0/1, enum index, number; a number
 * row's extra word k ("auto") reads as -(k+1). */
int      opt_i(opt_id id);
double   opt_f(opt_id id);
int      opt_text(opt_id id, char* buf, size_t n);  /* canonical ini text; returns its length */
unsigned opt_generation(void);                      /* bumps on every change of any row */
unsigned opt_gen(opt_id id);                        /* bumps on every change of this row */
int      opt_is_default(opt_id id);                 /* value == built-in default */

/* Changes (any thread). opt_set: OPT_SET_REFUSED for a bad value or an
 * env-locked row, OPT_SET_SAME, or OPT_SET_CHANGED (callbacks ran, saved). */
enum { OPT_SET_REFUSED = 0, OPT_SET_SAME = 1, OPT_SET_CHANGED = 2 };
int      opt_set(opt_id id, const char* v);
int      opt_reset(opt_id id);                      /* back to what the lower layers give */
int      opt_locked(opt_id id, const char** env_name);
opt_source_kind opt_source(opt_id id, const char** where, int* line);
int      opt_preset_apply(int preset);              /* returns the rows changed; saves once */
int      opt_preset_current(void);                  /* OPT_PRESET_*, or -1 = custom */
int      opt_restart_pending(void);                 /* RESTART rows whose value != their startup value */
int      opt_restart_pending_row(opt_id id);        /* this row is one of them */
int      opt_save(void);                            /* 1 written, 0 nothing to write, -1 error */
void     opt_batch(int begin);                      /* 1: defer saving; 0: end, save once */

/* Change notification. where = OPT_ON_SETTER: called on the setter's thread
 * after the value changed; OPT_ON_RENDER: queued, run by opt_render_point().
 * id -1 = every row. old_v / new_v: the value before / after (for
 * OPT_ON_RENDER: at the previous render point / now). */
typedef void (*opt_fn)(opt_id id, const char* old_v, const char* new_v, void* user);
enum { OPT_ON_SETTER = 0, OPT_ON_RENDER = 1 };
int      opt_watch(opt_id id, opt_fn fn, void* user, int where);
void     opt_render_point(void);

/* For the home parsers: the options.ini lines of the sections that belong to
 * `home` ("display": [display]; "input": [bindings] [mouse] [options]
 * [keyboard] [controller...] [gamepad...]), section headers included, as
 * UTF-8 text the existing parsers read. "" when there is no file. The
 * pointer stays valid for the process. */
const char* opt_layer_text(const char* home);

/* The options.ini in use ("" = none, saving disabled) and whether it exists. */
const char* opt_file_path(int* exists);

/* One "[options] ..." summary: the file and every row that is not at its
 * built-in default, with where its value came from. Printed once (later calls
 * return at once); also from the first opt_render_point. */
void     opt_log_summary(void);

/* PS3-style system pause: while on, the pad reports CELL_PAD_INFO_INTERCEPTED
 * in cellPadGetInfo/GetInfo2/PeriphGetInfo (system_info bit 0, what a PS3
 * reports while its system menu owns the controllers) and every port reads
 * neutral (no buttons, centred sticks, still sensors; still connected).
 * Titles that poll the flag pause themselves (inFamous 2 freezes its game
 * clock). Any thread. pause_mode = off (or PAD_INTERCEPT_FLAG=0) keeps the
 * neutral input but never sets the flag: the game keeps running. */
void     options_set_intercepted(int on);
int      options_intercepted(void);

#ifdef __cplusplus
}
#endif
#endif /* PS3EMU_OPTIONS_H */
