/*
 * ps3recomp - the settings store. API, layers and threading rules:
 * include/ps3emu/options.h. The ini editor is libs/system/opt_ini.h.
 *
 * Every built-in default below is today's behaviour, so a run with no
 * options.ini and no new environment variable takes exactly the old code
 * paths; each consumer keeps its old environment parse first (FPS_CAP,
 * PRESENT_SYNC, PRESENT_TEARING) and reads the store only when that variable
 * is not set.
 *
 * Test scaffolding (off unless set): OPTIONS_TEST_FILE=<path>. At each render
 * point (at most every 100 ms) the file, when it exists, is read and deleted;
 * each line "key = value" is an opt_set, "reset = key" an opt_reset and
 * "intercept = 1|0" options_set_intercepted -- a closed loop for scripted runs
 * (write the file after READY), the way PAD_FILE drives the pad.
 */
#include "ps3emu/options.h"
#include "opt_ini.h"
#include "../video/display_cfg.h"      /* window / monitor validators (header-only) */
#include "../../runtime/platform/if2_host_stat.h"

#ifdef _WIN32
#  ifndef WIN32_LEAN_AND_MEAN
#    define WIN32_LEAN_AND_MEAN
#  endif
#  include <windows.h>
#else
#  include "../../runtime/platform/win32_compat.h"
#  include <sys/stat.h>
#  include <unistd.h>
#endif
#include <math.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#ifdef _WIN32
#  define OPT_SEP "\\"
#else
#  define OPT_SEP "/"
#endif

#define OPT_MAX      256
#define OPT_VALLEN   96
#define OPT_MAXWATCH 128

typedef struct {
    const opt_def*  d;
    char            val[OPT_VALLEN];       /* current, canonical */
    char            start[OPT_VALLEN];     /* at registration: restart-pending check */
    char            home_val[OPT_VALLEN];  /* from display.ini / input.ini ("" = none) */
    int             home_line;
    char            file_val[OPT_VALLEN];  /* from options.ini ("" = none) */
    int             file_line;
    opt_source_kind src;
    const char*     lock;                  /* env variable that set it */
    volatile LONG64 bits;                  /* the number, as double bits */
    volatile LONG   gen;
    int             dirty;                 /* changed at run time: options.ini needs it */
    int             rpend;                 /* OPT_ON_RENDER callbacks pending */
    char            rold[OPT_VALLEN];      /* value at the last render point */
} opt_slot;

typedef struct { opt_id id; opt_fn fn; void* user; int where; } opt_watcher;

static opt_slot      s_slot[OPT_MAX];
static volatile LONG s_n;
static volatile LONG s_generation;
static volatile LONG s_state;              /* 0 not loaded, 1 loading, 2 ready */
static SRWLOCK       s_lock = SRWLOCK_INIT;
static opt_watcher   s_watch[OPT_MAXWATCH];
static volatile LONG s_nwatch;
static volatile LONG s_rpend_any;
static int           s_batch, s_batch_dirty;

static ini_buf s_txt_display, s_txt_input, s_txt_opts;   /* decoded (UTF-8) file texts */
static ini_buf s_layer_display, s_layer_input;
static int     s_opts_enc = INI_ENC_UTF8;
static int     s_opts_exists;
static char    s_opts_path[1024];          /* "" = OPTIONS_CONFIG=none: nothing saved */
static char    s_display_path[1024], s_input_path[1024];

static void opt_logf(const char* fmt, ...);

/* ---------------------------------------------------------------- platform */

static double d_from_bits(LONG64 b) { double d; memcpy(&d, &b, sizeof d); return d; }
static LONG64 bits_from_d(double d) { LONG64 b; memcpy(&b, &d, sizeof b); return b; }

static int file_read_all(const char* path, ini_buf* raw)
{
    FILE* f = fopen(path, "rb");
    if (!f) return 0;
    ini_buf_clear(raw);
    char tmp[8192];
    size_t n;
    while ((n = fread(tmp, 1, sizeof tmp, f)) > 0) ini_buf_put(raw, tmp, n);
    fclose(f);
    return 1;
}

static int path_is_dir(const char* p)
{
#if defined(_WIN32) && !defined(PS3RECOMP_UWP)
    DWORD a = GetFileAttributesA(p);
    return a != INVALID_FILE_ATTRIBUTES && (a & FILE_ATTRIBUTE_DIRECTORY);
#elif defined(PS3RECOMP_UWP)
    IF2_STAT_T st;
    return IF2_STAT(p, &st) == 0 && S_ISDIR(st.st_mode);
#else
    IF2_STAT_T st;
    return IF2_STAT(p, &st) == 0 && S_ISDIR(st.st_mode);
#endif
}

static void full_path(const char* p, char* out, size_t n)
{
#if defined(PS3RECOMP_UWP)
    char cwd[1024];
    const int absolute = p && (p[0] == '\\' || p[0] == '/' ||
        (p[0] && p[1] == ':' && (p[2] == '\\' || p[2] == '/')));
    if (p && !absolute && uwp_getcwd(cwd, sizeof cwd)) {
        const size_t len = strlen(cwd);
        const char* sep = len && (cwd[len - 1] == '\\' || cwd[len - 1] == '/') ? "" : "\\";
        snprintf(out, n, "%s%s%s", cwd, sep, p);
    } else {
        snprintf(out, n, "%s", p ? p : "");
    }
#elif defined(_WIN32)
    if (!GetFullPathNameA(p, (DWORD)n, out, NULL)) snprintf(out, n, "%s", p);
#else
    snprintf(out, n, "%s", p);
#endif
}

/* name next to the exe, or "" */
static void exe_dir_file(const char* name, char* out, size_t n)
{
    out[0] = 0;
#if defined(_WIN32) && !defined(PS3RECOMP_UWP)
    char exe[MAX_PATH];
    DWORD k = GetModuleFileNameA(NULL, exe, MAX_PATH);
    char* slash = (k && k < MAX_PATH) ? strrchr(exe, '\\') : NULL;
    if (slash) { slash[1] = 0; snprintf(out, n, "%s%s", exe, name); }
#else
    (void)name; (void)n;
#endif
}

/* The discovery every config file of this project uses: <env> (none/0: no
 * file), else .\<name>, .\config\<name>, <name> next to the exe. Returns 1
 * and the path when a file was read into raw; 0 otherwise (*off = 1 when the
 * variable said none). */
static int find_and_read(const char* env, const char* name, char* path, size_t pn, ini_buf* raw, int* off)
{
    *off = 0;
    path[0] = 0;
    const char* e = getenv(env);
    if (e && *e) {
        if (!strcmp(e, "none") || !strcmp(e, "0")) { *off = 1; return 0; }
        full_path(e, path, pn);
        return file_read_all(e, raw);
    }
    char cfg[512], ex[1024];
    snprintf(cfg, sizeof cfg, "config" OPT_SEP "%s", name);
    exe_dir_file(name, ex, sizeof ex);
    const char* cand[3] = { name, cfg, ex };
    for (int i = 0; i < 3; i++) {
        if (!cand[i][0] || !file_read_all(cand[i], raw)) continue;
        full_path(cand[i], path, pn);
        return 1;
    }
    return 0;
}

/* Write all of text in the file's encoding: <path>.tmp, then an atomic replace. */
static int file_replace(const char* path, const char* text, int enc)
{
    ini_buf bytes = {0};
    ini_text_encode(text, enc, &bytes);
    char tmp[1100];
    snprintf(tmp, sizeof tmp, "%s.tmp", path);
    FILE* f = fopen(tmp, "wb");
    if (!f) { ini_buf_free(&bytes); return 0; }
    size_t w = fwrite(bytes.p, 1, bytes.n, f);
    int ok = (w == bytes.n) && fflush(f) == 0;
    ok = (fclose(f) == 0) && ok;
    ini_buf_free(&bytes);
    if (!ok) { remove(tmp); return 0; }
#if defined(_WIN32) && !defined(PS3RECOMP_UWP)
    if (!MoveFileExA(tmp, path, MOVEFILE_REPLACE_EXISTING | MOVEFILE_WRITE_THROUGH)) { remove(tmp); return 0; }
#else
    if (rename(tmp, path) != 0) { remove(tmp); return 0; }
#endif
    return 1;
}

static unsigned long long now_ms(void) { return (unsigned long long)GetTickCount64(); }

/* ---------------------------------------------------------------- values */

/* index of v in a '|' list (normalised compare), -1 if absent; the list's
 * spelling of it into canon */
static int list_index(const char* list, const char* v, char* canon, size_t cn)
{
    char want[64];
    ini_norm(v, strlen(v), want, sizeof want);
    int idx = 0;
    for (const char* p = list; p && *p; idx++) {
        const char* e = strchr(p, '|');
        size_t n = e ? (size_t)(e - p) : strlen(p);
        char w[64];
        ini_norm(p, n, w, sizeof w);
        if (w[0] && !strcmp(w, want)) {
            if (canon) { if (n >= cn) n = cn - 1; memcpy(canon, p, n); canon[n] = 0; }
            return idx;
        }
        if (!e) break;
        p = e + 1;
    }
    return -1;
}

static void trim_copy(const char* v, char* out, size_t n)
{
    while (*v == ' ' || *v == '\t') v++;
    size_t k = strlen(v);
    while (k && (v[k - 1] == ' ' || v[k - 1] == '\t' || v[k - 1] == '\r' || v[k - 1] == '\n')) k--;
    if (k >= n) k = n - 1;
    memcpy(out, v, k);
    out[k] = 0;
}

/* Validate v for d: 1 with *num and the canonical text, 0 if it is not a value of d. */
static int parse_value(const opt_def* d, const char* v, double* num, char* canon, size_t cn)
{
    char t[OPT_VALLEN], n[64];
    if (!v) return 0;
    trim_copy(v, t, sizeof t);
    ini_norm(t, strlen(t), n, sizeof n);
    switch (d->type) {
    case OPT_BOOL:
        if (!strcmp(n, "1") || !strcmp(n, "on") || !strcmp(n, "true") || !strcmp(n, "yes")) {
            *num = 1; snprintf(canon, cn, "1"); return 1; }
        if (!strcmp(n, "0") || !strcmp(n, "off") || !strcmp(n, "false") || !strcmp(n, "no")) {
            *num = 0; snprintf(canon, cn, "0"); return 1; }
        return 0;
    case OPT_INT: case OPT_FLOAT: {
        int k = d->values ? list_index(d->values, t, canon, cn) : -1;
        if (k >= 0) { *num = -(double)(k + 1); return 1; }
        char* end;
        double x = strtod(t, &end);
        if (end == t || *end || x != x || x < d->lo || x > d->hi) return 0;
        if (d->type == OPT_INT && x != floor(x)) return 0;
        *num = x;
        snprintf(canon, cn, "%s", t);
        return 1;
    }
    case OPT_ENUM: {
        int k = list_index(d->values, t, canon, cn);
        if (k < 0) {   /* an enum with "on" / "off" choices takes the bool words too (display.ini show_fps = 1) */
            const char* w = (!strcmp(n, "1") || !strcmp(n, "true") || !strcmp(n, "yes")) ? "on"
                          : (!strcmp(n, "0") || !strcmp(n, "false") || !strcmp(n, "no")) ? "off" : NULL;
            if (w) k = list_index(d->values, w, canon, cn);
        }
        if (k < 0) return 0;
        *num = k;
        return 1;
    }
    default:
        if (d->check && !d->check(t)) return 0;
        *num = 0;
        snprintf(canon, cn, "%s", t);
        return 1;
    }
}

/* Two values of d the same? (numbers by value, text by normalised spelling) */
static int same_value(const opt_def* d, const char* a, const char* b)
{
    double x, y;
    char ca[OPT_VALLEN], cb[OPT_VALLEN];
    if (parse_value(d, a, &x, ca, sizeof ca) && parse_value(d, b, &y, cb, sizeof cb)) {
        if (d->type == OPT_TEXT) {
            char na[96], nb[96];
            ini_norm(ca, strlen(ca), na, sizeof na);
            ini_norm(cb, strlen(cb), nb, sizeof nb);
            return !strcmp(na, nb);
        }
        return x == y;
    }
    return !strcmp(a, b);
}

/* "k=v|k=v" (also ';'): the value given for key (or an alias), last one wins */
static int multi_get(const char* text, const char* key, const char* alias, char* out, size_t n)
{
    char want[64];
    ini_norm(key, strlen(key), want, sizeof want);
    int found = 0;
    for (const char* p = text; p && *p; ) {
        const char* e = p;
        while (*e && *e != '|' && *e != ';') e++;
        const char* eq = (const char*)memchr(p, '=', (size_t)(e - p));
        if (eq) {
            char nm[64];
            ini_norm(p, (size_t)(eq - p), nm, sizeof nm);
            if (ini_name_is(nm, want, alias)) {
                size_t vn = (size_t)(e - eq - 1);
                char tmp[OPT_VALLEN];
                if (vn >= sizeof tmp) vn = sizeof tmp - 1;
                memcpy(tmp, eq + 1, vn); tmp[vn] = 0;
                trim_copy(tmp, out, n);
                found = 1;
            }
        }
        p = *e ? e + 1 : e;
    }
    return found;
}

static int home_is(const opt_def* d, const char* h) { return d->home && !strcmp(d->home, h); }

/* Resolve a row's value from the layers (store lock held or not yet shared). */
static void resolve(opt_slot* s)
{
    const opt_def* d = s->d;
    char canon[OPT_VALLEN], buf[OPT_VALLEN];
    double num = 0;
    if (!parse_value(d, d->dflt, &num, canon, sizeof canon)) { snprintf(canon, sizeof canon, "%s", d->dflt); num = 0; }
    snprintf(s->val, sizeof s->val, "%s", canon);
    s->src = OPT_SRC_DEFAULT;
    s->lock = NULL;
    s->home_val[0] = s->file_val[0] = 0;
    s->home_line = s->file_line = 0;

    const ini_buf* home = home_is(d, "display") ? &s_txt_display : home_is(d, "input") ? &s_txt_input : NULL;
    if (home && home->p && home->n) {
        int ln = ini_get(home->p, NULL, d->key, d->alias, buf, sizeof buf);
        if (ln) {
            if (parse_value(d, buf, &num, canon, sizeof canon)) {
                snprintf(s->val, sizeof s->val, "%s", canon);
                snprintf(s->home_val, sizeof s->home_val, "%s", canon);
                s->home_line = ln;
                s->src = OPT_SRC_HOME;
            } else {
                opt_logf("%s:%d: %s = %s is not one of this row's values: its own parser decides what it "
                         "means, the store keeps the default", home_is(d, "display") ? "display.ini" : "input.ini",
                         ln, d->key, buf);
            }
        }
    }
    if (s_txt_opts.p && s_txt_opts.n) {
        int ln = ini_get(s_txt_opts.p, d->section, d->key, d->alias, buf, sizeof buf);
        if (ln) {
            if (parse_value(d, buf, &num, canon, sizeof canon)) {
                snprintf(s->val, sizeof s->val, "%s", canon);
                snprintf(s->file_val, sizeof s->file_val, "%s", canon);
                s->file_line = ln;
                s->src = OPT_SRC_FILE;
            } else {
                opt_logf("options.ini:%d: %s = %s is not a value of this setting: ignored", ln, d->key, buf);
            }
        }
    }
    const char* envs[3] = { d->env_multi, "OPTIONS_CFG", d->env };
    for (int k = 0; k < 3; k++) {
        const char* name = envs[k];
        const char* ev = name ? getenv(name) : NULL;
        if (!ev || !*ev) continue;
        int got = 0;
        if (k < 2) got = multi_get(ev, d->key, d->alias, buf, sizeof buf);
        else { trim_copy(ev, buf, sizeof buf); got = 1; }
        if (!got) continue;
        s->lock = name;
        s->src = OPT_SRC_ENV;
        if (parse_value(d, buf, &num, canon, sizeof canon)) snprintf(s->val, sizeof s->val, "%s", canon);
        else opt_logf("%s: %s = %s is not a value of this setting; it is locked by %s anyway "
                      "(its own module reads the variable)", name, d->key, buf, name);
    }
    double x;
    char c2[OPT_VALLEN];
    if (!parse_value(d, s->val, &x, c2, sizeof c2)) x = 0;
    InterlockedExchange64(&s->bits, bits_from_d(x));
    snprintf(s->start, sizeof s->start, "%s", s->val);
    snprintf(s->rold, sizeof s->rold, "%s", s->val);
}

/* ---------------------------------------------------------------- built-in rows */

static int chk_window(const char* v) { int w, h; return dcfg_parse_size(v, &w, &h) != DCFG_SIZE_BAD; }
static int chk_monitor(const char* v)
{
    char n[24];
    dcfg_norm(v, n, sizeof n);
    if (!strcmp(n, "primary") || !strcmp(n, "auto") || !strcmp(n, "cursor") || !strcmp(n, "mouse")) return 1;
    char* end;
    long k = strtol(n, &end, 10);
    return end != n && !*end && k >= 1 && k <= 16;
}

#define NOPRESET { NULL, NULL, NULL, NULL, NULL }

/* The toolkit's rows. Defaults = today's code paths (see each consumer). */
static const opt_def s_builtin[] = {
    /* display.ini: the presenting backend (rsx_d3d12_backend.c) */
    { "fullscreen", NULL, "display", "display", "Display", "Window", "Borderless fullscreen",
      "Covers the monitor the window is on; the desktop resolution does not change. F11 / Alt+Enter toggle it.",
      OPT_BOOL, OPT_LIVE, NULL, "Off|On", 0, 0, 0, "0", "RSX_FULLSCREEN", "DISPLAY_CFG", NOPRESET, 0,
      "rsx-d3d12", NULL },
    { "window", NULL, "display", "display", "Display", "Window", "Window size",
      "auto: 720 pixels high at 100% Windows scaling, as wide as the picture; max: as large as fits; WxH.",
      OPT_TEXT, OPT_LIVE, NULL, NULL, 0, 0, 0, "auto", "RSX_WINDOW", "DISPLAY_CFG", NOPRESET, 0,
      "rsx-d3d12", chk_window },
    { "monitor", NULL, "display", "display", "Display", "Window", "Monitor",
      "primary, cursor (the one under the mouse) or a number (the [display] monitor N lines). "
      "aspect = auto takes this monitor's shape at the next launch.",
      OPT_TEXT, OPT_LIVE, NULL, NULL, 0, 0, 0, "primary", "RSX_MONITOR", "DISPLAY_CFG", NOPRESET, 0,
      "rsx-d3d12", chk_monitor },
    { "present", NULL, "display", "display", "Display", "Window", "Picture scaling",
      "fit: the picture keeps its shape with black bars; stretch: fills the window (troubleshooting).",
      OPT_ENUM, OPT_RESTART, "fit|stretch", "Fit|Stretch", 0, 0, 0, "fit", NULL, "DISPLAY_CFG", NOPRESET,
      OPT_F_ADVANCED, "rsx-d3d12", NULL },
    { "dpi_aware", NULL, "display", "display", "Display", "Window", "Per-monitor DPI awareness",
      "Real pixels on scaled monitors; 0 lets Windows scale the window (troubleshooting).",
      OPT_BOOL, OPT_RESTART, NULL, "Off|On", 0, 0, 0, "1", NULL, "DISPLAY_CFG", NOPRESET,
      OPT_F_ADVANCED, "rsx-d3d12", NULL },
    /* the window menu (libs/video/rsx_winmenu.c, where present) */
    { "menu_bar", NULL, "display", "display", "Display", "Window", "Menu bar",
      "File / Save / Load / View above the picture (the picture keeps its size; borderless fullscreen hides it). "
      "Off: no bar; the window hotkeys still work.",
      OPT_BOOL, OPT_RESTART, NULL, "Off|On", 0, 0, 0, "1", "RSX_MENU", "DISPLAY_CFG", NOPRESET, 0,
      "rsx-winmenu", NULL },

    /* graphics (options.ini only) */
    { "brightness", NULL, "options", "graphics", "Graphics", "Picture", "Brightness (PC)",
      "A PC brightness on top of the game's own (its Options menu sets the PS3 video-out gamma): "
      "out = in^(exponent / brightness). 1.00 = the PS3 picture. Also in CELLMARK frame dumps.",
      OPT_FLOAT, OPT_FRAME, NULL, NULL, 0.5, 2.0, 0.01, "1.0", "VIDEOOUT_BRIGHTNESS", NULL, NOPRESET,
      OPT_F_ENHANCEMENT, "rsx-videoout-gamma", NULL },
    /* the presenting backend's post passes (rsx_postfx.h): latched at the render point, so a change applies from
     * the next frame; at off / 0 nothing is created and no pass runs (the PS3 picture) */
    { "aa", "anti_aliasing|antialiasing", "options", "graphics", "Graphics", "Picture", "Anti-aliasing",
      "Smooths the jagged edges of the 3D picture; the HUD, text and menus stay as they are. Off = the PS3 picture "
      "(the game has no anti-aliasing). Fast: one edge-smoothing pass at the internal resolution, little GPU time; "
      "it also softens fine texture detail a little (Sharpening offsets that).",
      OPT_ENUM, OPT_FRAME, "off|fast", "Off (PS3)|Fast", 0, 0, 0, "off", "GFX_AA", NULL,
      { "off", "off", "fast", "fast", "fast" }, OPT_F_ENHANCEMENT, "rsx-d3d12", NULL },
    { "sharpen", "sharpening", "options", "graphics", "Graphics", "Picture", "Sharpening",
      "Sharpens the 3D picture after the anti-aliasing; the HUD, text and menus stay as they are. Contrast-adaptive: "
      "soft detail gains contrast, strong edges and flat areas are left alone. 0 = the PS3 picture (no pass).",
      OPT_INT, OPT_FRAME, NULL, NULL, 0, 100, 5, "0", "GFX_SHARPEN", NULL,
      { "0", "0", "0", "25", "25" }, OPT_F_ENHANCEMENT, "rsx-d3d12", NULL },
    /* env TEX_AF, not TEX_ANISO: that one (rsx_d3d12_backend.c) switches the game's own CONTROL0
     * anisotropy off (TEX_ANISO=0), a fidelity A/B with another meaning */
    { "anisotropy", "anisotropic_filtering|af", "options", "graphics", "Graphics", "Textures",
      "Anisotropic filtering",
      "game: what the game asks for per texture (the PS3 picture). 2x-16x: at least that much on every "
      "trilinear-filtered texture the game samples with mipmaps.",
      OPT_ENUM, OPT_FRAME, "game|2|4|8|16", "Game (PS3)|2x|4x|8x|16x", 0, 0, 0, "game", "TEX_AF", NULL,
      { "game", "game", "4", "16", "16" }, OPT_F_ENHANCEMENT, "rsx-d3d12", NULL },
    /* shadow-map filtering (libs/video/rsx_fp_decompiler.c rsx_ztexs): the backend reads it once, before the first
     * decompile -- the kernel is part of the shadow programs' HLSL, so ps3 keeps every program's text, its
     * shader-cache entry and its pipelines exactly as they were */
    { "shadow_filter", "shadow_filtering|shadow_softness", "options", "graphics", "Graphics", "Shadows",
      "Shadow filtering",
      "How shadow edges are smoothed. PS3: the console's own filter, one 2x2 comparison per sample (hard, "
      "stair-stepped edges up close). Soft: 3x3 shadow-map texels per sample; Softer: 5x5. The same shadows with "
      "smoother edges at any internal resolution; the game's own soft-shadow scenes keep theirs. Little GPU time.",
      OPT_ENUM, OPT_RESTART, "ps3|soft|softer", "PS3|Soft|Softer", 0, 0, 0, "ps3", "GFX_SHADOW_FILTER", NULL,
      { "ps3", "ps3", "ps3", "soft", "softer" }, OPT_F_ENHANCEMENT, "rsx-d3d12", NULL },
    /* the backend reads it once at start (rs_cfg): the window-sized swap chain and the surface pool are
     * set up for it there. The env RES_SCALE wins (and also takes 1, the plumbing test mode). */
    { "render_scale", "resolution_scale|res_scale", "options", "graphics", "Graphics", "Resolution",
      "Internal resolution",
      "Renders the 3D picture at 2, 3 or 4 times the PS3's 1280x720 and scales it to the window: sharper "
      "edges, finer textures and shadows. The game's own blur, glow and particle buffers, its lighting "
      "buffers and the frame the SPUs read stay at the PS3's size. PS3 = 1280x720, the original picture. "
      "Costs GPU time and video memory (4x: 5120x2880).",
      OPT_ENUM, OPT_RESTART, "ps3|2|3|4", "PS3 (1280x720)|2x (2560x1440)|3x (3840x2160)|4x (5120x2880)",
      0, 0, 0, "ps3", "RES_SCALE", NULL, { "ps3", NULL, NULL, NULL, NULL }, OPT_F_ENHANCEMENT, "rsx-d3d12", NULL },
    /* the window-sized present (libs/video/rsx_upscale.h): read once at start, where the swap chain is made (its
     * size, the window pass); off = today's 1280x720 swap chain stretched by Windows, nothing else created */
    { "upscale", "upscaling|upscale_filter", "options", "graphics", "Graphics", "Resolution", "Upscaling",
      "How the picture is scaled to the window. Off / Windows (PS3): the 1280x720 picture, stretched by Windows (the "
      "original path). The others give it the window's own size and scale it with our filter: Bilinear is what "
      "Windows does; Bicubic (Catmull-Rom) and Lanczos-2 are sharper, their halos clamped. With Internal resolution "
      "2x-4x it picks the downscale filter (Off: the box average).",
      OPT_ENUM, OPT_RESTART, "off|bilinear|bicubic|lanczos",
      "Off / Windows (PS3)|Bilinear (window-sized)|Bicubic (Catmull-Rom)|Lanczos-2", 0, 0, 0, "off", "GFX_UPSCALE",
      NULL, { "off", NULL, NULL, NULL, NULL }, OPT_F_ENHANCEMENT, "rsx-d3d12", NULL },
    { "texture_packs", NULL, "options", "graphics", "Graphics", "Textures", "Texture packs",
      "Replace the game's textures with the image files in gamedata\\textures\\packs\\<title id> (one folder per "
      "pack; tools\\texpack makes and upscales them). Off = the PS3's own textures.",
      OPT_BOOL, OPT_LIVE, NULL, "Off|On", 0, 0, 0, "0", "TEXPACK", NULL, NOPRESET, OPT_F_ENHANCEMENT,
      "rsx-texpack", NULL },
    { "texture_dump", NULL, "options", "graphics", "Graphics", "Textures", "Dump textures (for pack makers)",
      "Write every texture the game shows, once, as PNG into gamedata\\textures\\dump\\<title id>, with an index of "
      "where each was seen. Costs a little time while new textures appear.",
      OPT_BOOL, OPT_LIVE, NULL, "Off|On", 0, 0, 0, "0", "TEXDUMP", NULL, NOPRESET, OPT_F_ADVANCED,
      "rsx-texpack", NULL },

    /* performance */
    { "fps_cap", "frame_limit", "options", "performance", "Frame", "Frame rate", "Frame rate limit",
      "At most this many game frames a second (0 = unlimited; fractions such as 37.5 are fine). Paces the "
      "game's own flip, so its frame time stays even. With vsync on, the display's refresh rate is the limit "
      "anyway; half of it (37.5 on a 75 Hz display) gives an even cadence when the full rate is out of reach.",
      OPT_FLOAT, OPT_LIVE, NULL, NULL, 0, 1000, 1, "0", "FPS_CAP", NULL, NOPRESET, 0, "cellGcmSys", NULL },
    { "vsync", "present_sync", "options", "performance", "Frame", "Frame rate", "Vertical sync",
      "1 = every refresh (no tearing), 0 = off (tearing only with tearing = 1), 2-4 = every 2nd-4th refresh.",
      OPT_INT, OPT_FRAME, NULL, NULL, 0, 4, 1, "1", "PRESENT_SYNC", NULL, NOPRESET, 0, "rsx-d3d12", NULL },
    /* the vrr row's record of the rows switching it on changed (rsx_vrr_record: "key=old>new,..."), so switching
     * it off -- in this session or a later one -- restores exactly those that still hold VRR's values */
    { "vrr_restore", NULL, "options", "performance", "Frame", "Frame rate", "Variable refresh: rows to restore",
      "Kept by Variable refresh (not a setting): the rows switching it on changed, with their earlier values.",
      OPT_TEXT, OPT_LIVE, NULL, NULL, 0, 0, 0, "", NULL, NULL, NOPRESET, OPT_F_HIDDEN, "rsx-d3d12", NULL },
    /* the backend (rsx_d3d12_backend.c, rsx_upscale.h): the swap chain at start; a change from a menu also sets
     * vsync, tearing, fps_cap, frame_pacing and (at the PS3 resolution) upscale (rsx_vrr_plan), so those rows show
     * what runs, and switching it off puts back the ones it changed (vrr_restore) */
    { "vrr", "variable_refresh|gsync|freesync", "options", "performance", "Frame", "Frame rate",
      "Variable refresh (G-Sync / FreeSync)",
      "For a G-Sync / FreeSync monitor: it refreshes when a frame is ready, so rates inside its range look smooth "
      "instead of juddering. Window-sized, tearing-capable picture at the next launch (Bilinear when Upscaling is "
      "off); now sets Vertical sync off, tearing on, the limit just under the refresh (72 at 75 Hz), even pacing "
      "off and, at the PS3 resolution, Upscaling Bilinear; Off puts back what it changed. Needs borderless "
      "fullscreen (F11) and G-Sync / FreeSync on in the driver and the monitor; below the monitor's range frames "
      "tear.",
      OPT_BOOL, OPT_RESTART, NULL, "Off|On", 0, 0, 0, "0", "PRESENT_VRR", NULL, { "0", NULL, NULL, NULL, NULL },
      OPT_F_ENHANCEMENT, "rsx-d3d12", NULL },
    { "tearing", "present_tearing", "options", "performance", "Frame", "Frame rate",
      "Allow tearing (vsync off)",
      "Creates the swap chain tearing-capable, so vsync = 0 presents at once (VRR / uncapped; Variable refresh "
      "does this too). Restart.",
      OPT_BOOL, OPT_RESTART, NULL, "Off|On", 0, 0, 0, "0", "PRESENT_TEARING", NULL, NOPRESET,
      OPT_F_ADVANCED, "rsx-d3d12", NULL },
    { "frame_pacing", NULL, "options", "performance", "Frame", "Frame rate", "Even frame pacing",
      "Locks each game frame to a whole number of display refreshes, so every frame stays on screen equally "
      "long (no judder on a fixed-refresh monitor). Auto picks the steadiest rate the scene holds, never locking "
      "below 30 fps: every refresh or every 2nd on a 60 or 75 Hz display (60 / 30, 75 / 37.5 fps), up to every "
      "3rd on 120 Hz and faster, and steps as the load changes. Off = frames as fast as they come (higher average, "
      "uneven).",
      OPT_ENUM, OPT_RESTART, "off|auto|auto:30", "Off|Auto (steadiest rate)|Auto, at least 30 fps", 0, 0, 0,
      "off", "FRAME_LIMIT", NULL, NOPRESET, 0, "cellGcmSys", NULL },

    /* the title reads it once, before its frame clock starts (ps3_host_placement_configure, lv2_register.c);
     * HOST_PLACEMENT=auto|off|0-3 overrides it as a debug knob */
    { "cpu_placement", "host_placement", "options", "performance", "Frame", "CPU", "CPU core placement",
      "Auto: on a CPU with 6 or more cores that have SMT (Ryzen 5 / 7, Core i5-12400...) or with 6 or more P-cores "
      "(Intel 12th-14th gen, Core Ultra), the renderer and the busiest SPU threads get physical cores of their own "
      "(P-cores) -- up to ~13% more fps in the heaviest views; on other CPUs it stays off. Off: Windows places every thread. Try Off if the game stutters "
      "or the sound crackles while other programs keep the CPU busy (recording, compiling). Restart.",
      OPT_ENUM, OPT_RESTART, "auto|off", "Auto|Off", 0, 0, 0, "auto", NULL, NULL, NOPRESET, OPT_F_ADVANCED, "lv2",
      NULL },
    /* GL1: a title that moves SPU jobs to the GPU (inFamous 2: src/if2_glight.cpp, the lighting and SSAO jobs;
     * libs/video/rsx_d3d12_glight.c) reads it once at boot */
    { "gpu_lighting", "glight", "options", "performance", "Frame", "CPU", "Lighting on the graphics card",
      "On: the game's lighting and ambient-occlusion work, which the PS3 ran on its SPUs, runs on the graphics card "
      "instead of the CPU -- the same picture, with much more CPU time left for the rest of the game (the biggest "
      "gain on 4- and 6-core CPUs). Off: the PS3's SPU code on the CPU, as before. Restart.",
      OPT_BOOL, OPT_RESTART, NULL, "Off|On", 0, 0, 0, "1", "GLIGHT", NULL, NOPRESET, 0, "rsx-d3d12", NULL },
    { "native_geometry", "eg", "options", "performance", "Frame", "CPU", "Native geometry processing",
      "On: the game's geometry work done on the PS3's SPUs by Sony's Edge Geometry library (vertex decompression, "
      "skinning, triangle culling) runs as native PC code -- the same result, bit for bit, in less CPU time (most "
      "noticeable on 4-core CPUs). "
      "Off: the PS3's SPU code, as before. Restart.",
      OPT_BOOL, OPT_RESTART, NULL, "Off|On", 0, 0, 0, "1", "EG_NATIVE", NULL, NOPRESET, 0, "rsx-d3d12", NULL },

    /* system */
    { "pause_mode", NULL, "options", "system", "System", "Menu", "Pause while the menu is open",
      "system: as with a PS3's XMB, the game is told the system has the controller and pauses itself. "
      "off: the game keeps running and gets no input.",
      OPT_ENUM, OPT_LIVE, "system|off", "Pause (PS3 XMB)|Keep running", 0, 0, 0, "system", "PAUSE_MODE", NULL,
      NOPRESET, 0, "options", NULL },

    /* audio: the host mixer (libs/audio/cellAudio.c), after the ports are summed */
    { "volume", "master_volume", "options", "audio", "Audio", "Output", "Master volume",
      "The whole game's sound, in percent. 100 = as the game mixes it (the PS3's output); music, effects and "
      "dialogue have their own sliders in the game's Options.",
      OPT_INT, OPT_LIVE, NULL, NULL, 0, 100, 5, "100", "AUDIO_VOLUME", NULL, NOPRESET, OPT_F_ENHANCEMENT,
      "cellAudio", NULL },
    { "mute_unfocused", "mute_in_background", "options", "audio", "Audio", "Output", "Mute in the background",
      "On: silent while another window is in front (the game keeps running unless it is paused).",
      OPT_BOOL, OPT_LIVE, NULL, "Off|On", 0, 0, 0, "0", "AUDIO_MUTE_UNFOCUSED", NULL, NOPRESET, OPT_F_ENHANCEMENT,
      "cellAudio", NULL },

    /* input.ini [mouse]: cellPad.c (pad_kbm.h) */
    { "mouse_sensitivity", "sensitivity", "input", "mouse", "Controls", "Mouse", "Mouse sensitivity",
      "1.0 = full stick deflection at 1500 counts per second.",
      OPT_FLOAT, OPT_LIVE, NULL, NULL, 0.001, 100.0, 0.05, "1.0", NULL, "PAD_KBM", NOPRESET, 0, "cellPad", NULL },
    { "mouse_sensitivity_y", "sensitivity_y", "input", "mouse", "Controls", "Mouse", "Vertical sensitivity",
      "Multiplier on the vertical axis.",
      OPT_FLOAT, OPT_LIVE, NULL, NULL, 0.001, 100.0, 0.05, "1.0", NULL, "PAD_KBM", NOPRESET, 0, "cellPad", NULL },
    { "mouse_invert_y", "invert_y", "input", "mouse", "Controls", "Mouse", "Invert mouse Y",
      "On: moving the mouse forward looks down.",
      OPT_BOOL, OPT_LIVE, NULL, "Off|On", 0, 0, 0, "0", NULL, "PAD_KBM", NOPRESET, 0, "cellPad", NULL },

    /* input.ini [controller]: pad_host_win.c through padhost_config_set */
    { "deadzone", "stick_deadzone|controller_deadzone", "input", "controller", "Controls", "Controller",
      "Stick deadzone (both)",
      "Radial deadzone in percent; auto = 24 for Xbox pads, 8 for the others; 0 = raw.",
      OPT_FLOAT, OPT_LIVE, "auto|default", NULL, 0, 90, 1, "auto", "PAD_DEADZONE", "PAD_HOST", NOPRESET, 0,
      "pad-host", NULL },
    { "deadzone_left", "left_deadzone|controller_deadzone_left", "input", "controller", "Controls", "Controller",
      "Left stick deadzone", "Percent, or auto.",
      OPT_FLOAT, OPT_LIVE, "auto|default", NULL, 0, 90, 1, "auto", NULL, "PAD_HOST", NOPRESET, 0, "pad-host", NULL },
    { "deadzone_right", "right_deadzone|controller_deadzone_right", "input", "controller", "Controls", "Controller",
      "Right stick deadzone", "Percent, or auto. The right stick is the camera.",
      OPT_FLOAT, OPT_LIVE, "auto|default", NULL, 0, 90, 1, "auto", NULL, "PAD_HOST", NOPRESET, 0, "pad-host", NULL },
    { "rumble", "vibration|controller_rumble", "input", "controller", "Controls", "Controller", "Vibration",
      "Strength in percent: 0 = off, 100 = as the game asks, up to 200.",
      OPT_INT, OPT_LIVE, "off|on", NULL, 0, 200, 5, "100", NULL, "PAD_HOST", NOPRESET, 0, "pad-host", NULL },
};

/* ---------------------------------------------------------------- load */

static int keep_display(const char* sec) { return !strcmp(sec, "display"); }
static int keep_input(const char* sec)
{
    return !strcmp(sec, "bindings") || !strcmp(sec, "mouse") || !strcmp(sec, "options") ||
           !strcmp(sec, "keyboard") || !strncmp(sec, "controller", 10) || !strncmp(sec, "gamepad", 7);
}

static opt_id register_locked(const opt_def* d);

static int has_active_key(const char* text)
{
    const char* end = text ? text + strlen(text) : NULL;
    for (const char* p = text; p && p < end; ) {
        size_t len, eol;
        const char* nx = ini_next_line(p, end, &len, &eol);
        ini_line L;
        ini_parse_line(p, len, &L);
        if (L.kind == INI_L_KEY) return 1;
        p = nx;
    }
    return 0;
}

static void load(void)
{
    ini_buf raw = {0};
    int off = 0;
    ini_buf_clear(&s_txt_display); ini_buf_clear(&s_txt_input); ini_buf_clear(&s_txt_opts);
    ini_buf_clear(&s_layer_display); ini_buf_clear(&s_layer_input);
    if (find_and_read("DISPLAY_CONFIG", "display.ini", s_display_path, sizeof s_display_path, &raw, &off))
        ini_text_decode((const unsigned char*)raw.p, raw.n, &s_txt_display);
    if (find_and_read("PAD_CONFIG", "input.ini", s_input_path, sizeof s_input_path, &raw, &off))
        ini_text_decode((const unsigned char*)raw.p, raw.n, &s_txt_input);
    s_opts_exists = find_and_read("OPTIONS_CONFIG", "options.ini", s_opts_path, sizeof s_opts_path, &raw, &off);
    if (s_opts_exists) {
        s_opts_enc = ini_text_decode((const unsigned char*)raw.p, raw.n, &s_txt_opts);
    } else if (!off && !s_opts_path[0]) {
        /* not found: where the first save creates it */
        if (path_is_dir("config")) full_path("config" OPT_SEP "options.ini", s_opts_path, sizeof s_opts_path);
        else {
            char ex[1024];
            exe_dir_file("options.ini", ex, sizeof ex);
            snprintf(s_opts_path, sizeof s_opts_path, "%s", ex[0] ? ex : "options.ini");
        }
    }
    ini_buf_free(&raw);
    ini_section_lines(s_txt_opts.p, keep_display, &s_layer_display);
    ini_section_lines(s_txt_opts.p, keep_input, &s_layer_input);
    /* a layer with no active "key = value" line is no layer: the home parsers
     * then log exactly what they did before options.ini existed */
    if (!has_active_key(s_layer_display.p)) ini_buf_clear(&s_layer_display);
    if (!has_active_key(s_layer_input.p))   ini_buf_clear(&s_layer_input);
    for (unsigned i = 0; i < sizeof s_builtin / sizeof s_builtin[0]; i++) register_locked(&s_builtin[i]);
}

static void ensure(void)
{
    if (InterlockedCompareExchange(&s_state, 2, 2) == 2) return;
    if (InterlockedCompareExchange(&s_state, 1, 0) == 0) {
        AcquireSRWLockExclusive(&s_lock);
        load();
        ReleaseSRWLockExclusive(&s_lock);
        InterlockedExchange(&s_state, 2);
        return;
    }
    while (InterlockedCompareExchange(&s_state, 2, 2) != 2) Sleep(1);
}

static void opt_logf(const char* fmt, ...)
{
    char b[600];
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(b, sizeof b, fmt, ap);
    va_end(ap);
    fprintf(stderr, "[options] %s%c", b, 10);
    fflush(stderr);
}

/* ---------------------------------------------------------------- registry */

static int find_locked(const char* key)
{
    char a[64], b[64];
    ini_norm(key, strlen(key), a, sizeof a);
    const int n = (int)s_n;
    for (int i = 0; i < n; i++) {
        ini_norm(s_slot[i].d->key, strlen(s_slot[i].d->key), b, sizeof b);
        if (!strcmp(a, b) || ini_name_is(a, b, s_slot[i].d->alias)) return i;
    }
    return -1;
}

static opt_id register_locked(const opt_def* d)
{
    if (!d || !d->key || !d->dflt || (int)s_n >= OPT_MAX) return -1;
    if (find_locked(d->key) >= 0) return -1;
    double x;
    char c[OPT_VALLEN];
    if (!parse_value(d, d->dflt, &x, c, sizeof c)) {
        opt_logf("row %s: its default \"%s\" is not one of its own values: not registered", d->key, d->dflt);
        return -1;
    }
    opt_slot* s = &s_slot[s_n];
    memset(s, 0, sizeof *s);
    s->d = d;
    resolve(s);
    _ReadWriteBarrier();
    return (opt_id)InterlockedIncrement(&s_n) - 1;
}

opt_id opt_register(const opt_def* d)
{
    ensure();
    AcquireSRWLockExclusive(&s_lock);
    opt_id id = register_locked(d);
    ReleaseSRWLockExclusive(&s_lock);
    return id;
}

opt_id opt_find(const char* key)
{
    if (!key) return -1;
    ensure();
    AcquireSRWLockShared(&s_lock);
    int i = find_locked(key);
    ReleaseSRWLockShared(&s_lock);
    return i;
}

int opt_count(void) { ensure(); return (int)s_n; }

static int valid(opt_id id) { return id >= 0 && id < (int)s_n; }

const opt_def* opt_def_of(opt_id id) { ensure(); return valid(id) ? s_slot[id].d : NULL; }

/* ---------------------------------------------------------------- getters */

double opt_f(opt_id id)
{
    if (!valid(id)) return 0.0;
    return d_from_bits(s_slot[id].bits);      /* an aligned 64-bit load: atomic on x64 / arm64 */
}

int opt_i(opt_id id)
{
    double x = opt_f(id);
    return (int)(x < 0 ? x - 0.5 : x + 0.5);
}

int opt_text(opt_id id, char* buf, size_t n)
{
    if (!valid(id) || !buf || !n) return 0;
    AcquireSRWLockShared(&s_lock);
    int k = snprintf(buf, n, "%s", s_slot[id].val);
    ReleaseSRWLockShared(&s_lock);
    return k;
}

unsigned opt_generation(void) { return (unsigned)s_generation; }
unsigned opt_gen(opt_id id)   { return valid(id) ? (unsigned)s_slot[id].gen : 0u; }

int opt_is_default(opt_id id)
{
    if (!valid(id)) return 1;
    AcquireSRWLockShared(&s_lock);
    int r = same_value(s_slot[id].d, s_slot[id].val, s_slot[id].d->dflt);
    ReleaseSRWLockShared(&s_lock);
    return r;
}

int opt_locked(opt_id id, const char** env_name)
{
    if (!valid(id)) return 0;
    const char* l = s_slot[id].lock;
    if (env_name) *env_name = l;
    return l != NULL;
}

opt_source_kind opt_source(opt_id id, const char** where, int* line)
{
    if (where) *where = "";
    if (line) *line = 0;
    if (!valid(id)) return OPT_SRC_DEFAULT;
    const opt_slot* s = &s_slot[id];
    switch (s->src) {
    case OPT_SRC_HOME:
        if (where) *where = home_is(s->d, "display") ? s_display_path : s_input_path;
        if (line) *line = s->home_line;
        break;
    case OPT_SRC_FILE:
        if (where) *where = s_opts_path;
        if (line) *line = s->file_line;
        break;
    case OPT_SRC_ENV:
        if (where) *where = s->lock ? s->lock : "";
        break;
    default: break;
    }
    return s->src;
}

const char* opt_file_path(int* exists)
{
    ensure();
    if (exists) *exists = s_opts_exists;
    return s_opts_path;
}

const char* opt_layer_text(const char* home)
{
    ensure();
    if (home && !strcmp(home, "display")) return s_layer_display.p ? s_layer_display.p : "";
    if (home && !strcmp(home, "input"))   return s_layer_input.p ? s_layer_input.p : "";
    return "";
}

/* ---------------------------------------------------------------- watchers */

int opt_watch(opt_id id, opt_fn fn, void* user, int where)
{
    ensure();
    if (!fn) return 0;
    AcquireSRWLockExclusive(&s_lock);
    int ok = 0;
    if ((int)s_nwatch < OPT_MAXWATCH) {
        opt_watcher* w = &s_watch[s_nwatch];
        w->id = id; w->fn = fn; w->user = user; w->where = where;
        _ReadWriteBarrier();
        InterlockedIncrement(&s_nwatch);
        ok = 1;
    }
    ReleaseSRWLockExclusive(&s_lock);
    return ok;
}

static int has_render_watch(opt_id id)
{
    const int n = (int)s_nwatch;
    for (int i = 0; i < n; i++)
        if (s_watch[i].where == OPT_ON_RENDER && (s_watch[i].id == id || s_watch[i].id < 0)) return 1;
    return 0;
}

static void call_watchers(opt_id id, const char* old_v, const char* new_v, int where)
{
    const int n = (int)s_nwatch;
    for (int i = 0; i < n; i++)
        if (s_watch[i].where == where && (s_watch[i].id == id || s_watch[i].id < 0))
            s_watch[i].fn(id, old_v, new_v, s_watch[i].user);
}

/* ---------------------------------------------------------------- changes */

/* to_lower: reset (the value the layers below options.ini give). */
static int set_impl(opt_id id, const char* v, int to_lower)
{
    ensure();
    if (!valid(id)) return OPT_SET_REFUSED;
    opt_slot* s = &s_slot[id];
    char canon[OPT_VALLEN], old[OPT_VALLEN], nv[OPT_VALLEN];
    double num;
    AcquireSRWLockExclusive(&s_lock);
    if (s->lock) { ReleaseSRWLockExclusive(&s_lock); return OPT_SET_REFUSED; }
    if (to_lower) v = s->home_val[0] ? s->home_val : s->d->dflt;
    if (!parse_value(s->d, v, &num, canon, sizeof canon)) { ReleaseSRWLockExclusive(&s_lock); return OPT_SET_REFUSED; }
    if (same_value(s->d, s->val, canon) && !(to_lower && s->src == OPT_SRC_FILE)) {
        ReleaseSRWLockExclusive(&s_lock);
        return OPT_SET_SAME;
    }
    const int changed = !same_value(s->d, s->val, canon);
    snprintf(old, sizeof old, "%s", s->val);
    snprintf(s->val, sizeof s->val, "%s", canon);
    snprintf(nv, sizeof nv, "%s", canon);
    s->src = OPT_SRC_MENU;
    s->dirty = 1;
    if (changed) {
        InterlockedExchange64(&s->bits, bits_from_d(num));
        InterlockedIncrement(&s->gen);
        InterlockedIncrement(&s_generation);
        if (has_render_watch(id)) { s->rpend = 1; InterlockedExchange(&s_rpend_any, 1); }
    }
    const int defer = s_batch > 0;
    if (defer) s_batch_dirty = 1;
    ReleaseSRWLockExclusive(&s_lock);
    if (changed) {
        call_watchers(id, old, nv, OPT_ON_SETTER);
        opt_logf("%s = %s (was %s%s)", s->d->key, nv, old, to_lower ? "; reset" : "");   /* one line per change */
    }
    if (!defer) opt_save();
    return changed ? OPT_SET_CHANGED : OPT_SET_SAME;
}

int opt_set(opt_id id, const char* v) { return set_impl(id, v, 0); }
int opt_reset(opt_id id)              { return set_impl(id, NULL, 1); }

void opt_batch(int begin)
{
    ensure();
    AcquireSRWLockExclusive(&s_lock);
    int save = 0;
    if (begin) s_batch++;
    else if (s_batch > 0 && --s_batch == 0) { save = s_batch_dirty; s_batch_dirty = 0; }
    ReleaseSRWLockExclusive(&s_lock);
    if (save) opt_save();
}

int opt_preset_apply(int preset)
{
    if (preset < 0 || preset >= OPT_NPRESETS) return 0;
    ensure();
    int changed = 0;
    opt_batch(1);
    for (opt_id i = 0; i < (int)s_n; i++) {
        const char* v = s_slot[i].d->preset[preset];
        if (v && set_impl(i, v, 0) == OPT_SET_CHANGED) changed++;
    }
    opt_batch(0);
    return changed;
}

int opt_preset_current(void)
{
    ensure();
    for (int p = 0; p < OPT_NPRESETS; p++) {
        int all = 1;
        AcquireSRWLockShared(&s_lock);
        for (int i = 0; i < (int)s_n && all; i++) {
            const char* v = s_slot[i].d->preset[p];
            if (v && !same_value(s_slot[i].d, v, s_slot[i].val)) all = 0;
        }
        ReleaseSRWLockShared(&s_lock);
        if (all) return p;
    }
    return -1;
}

int opt_restart_pending(void)
{
    ensure();
    int n = 0;
    AcquireSRWLockShared(&s_lock);
    for (int i = 0; i < (int)s_n; i++)
        if (s_slot[i].d->apply == OPT_RESTART && !same_value(s_slot[i].d, s_slot[i].val, s_slot[i].start)) n++;
    ReleaseSRWLockShared(&s_lock);
    return n;
}

int opt_restart_pending_row(opt_id id)
{
    if (!valid(id)) return 0;
    AcquireSRWLockShared(&s_lock);
    const int r = s_slot[id].d->apply == OPT_RESTART && !same_value(s_slot[id].d, s_slot[id].val, s_slot[id].start);
    ReleaseSRWLockShared(&s_lock);
    return r;
}

/* ---------------------------------------------------------------- saving */

static const char* apply_word(opt_apply a)
{
    switch (a) {
    case OPT_LIVE: return "live";
    case OPT_FRAME: return "next frame";
    case OPT_RELOAD: return "next frame, reloads";
    default: return "restart";
    }
}

/* A new options.ini: every row as its commented default, by section. */
static void template_text(ini_buf* out)
{
#ifdef _WIN32
    const char* nl = "\r\n";
#else
    const char* nl = "\n";
#endif
    ini_buf_clear(out);
    static const char* const head[] = {
        "# Options (ps3recomp) -- written by the game when a setting changes; you can edit it too.",
        "#",
        "# Read after config\\display.ini and config\\input.ini (their keys can be set here as",
        "# well: the [display], [bindings], [mouse], [options] and [controller] sections) and",
        "# before the environment: a variable that sets a key (FPS_CAP, IF2_ASPECT, DISPLAY_CFG,",
        "# OPTIONS_CFG=\"k=v|k=v\", ...) wins and locks it. OPTIONS_CONFIG=<file> uses another file,",
        "# OPTIONS_CONFIG=none none (tools\\run.ps1 test runs: -Options reads this one).",
        "#",
        "# Every line below is commented out and shows the BUILT-IN DEFAULT (the PS3 picture",
        "# and today's behaviour). A changed setting is uncommented; set back, it is commented",
        "# out again. Text after '#' or ';' is a comment. When a change applies is noted per key.",
    };
    for (unsigned i = 0; i < sizeof head / sizeof head[0]; i++) { ini_buf_puts(out, head[i]); ini_buf_puts(out, nl); }
    const char* done[32];
    int nd = 0;
    for (int i = 0; i < (int)s_n; i++) {
        const char* sec = s_slot[i].d->section ? s_slot[i].d->section : "options";
        int seen = 0;
        for (int k = 0; k < nd; k++) if (!strcmp(done[k], sec)) seen = 1;
        if (seen || nd >= 32) continue;
        done[nd++] = sec;
        ini_buf_puts(out, nl);
        ini_buf_puts(out, "["); ini_buf_puts(out, sec); ini_buf_puts(out, "]"); ini_buf_puts(out, nl);
        for (int j = i; j < (int)s_n; j++) {
            const opt_def* d = s_slot[j].d;
            if (strcmp(d->section ? d->section : "options", sec) || (d->flags & OPT_F_HIDDEN)) continue;
            char line[400];
            int w = snprintf(line, sizeof line, "# %s = %s", d->key, d->dflt);
            while (w < 34 && w < (int)sizeof line - 1) line[w++] = ' ';
            line[w] = 0;
            ini_buf_puts(out, line);
            snprintf(line, sizeof line, " # %s (%s)", d->label ? d->label : d->key, apply_word(d->apply));
            ini_buf_puts(out, line);
            ini_buf_puts(out, nl);
        }
    }
}

int opt_save(void)
{
    ensure();
    static int said_ro = 0;
    AcquireSRWLockExclusive(&s_lock);
    int any = 0;
    for (int i = 0; i < (int)s_n; i++) any |= s_slot[i].dirty;
    if (!any) { ReleaseSRWLockExclusive(&s_lock); return 0; }
    if (!s_opts_path[0]) {
        for (int i = 0; i < (int)s_n; i++) s_slot[i].dirty = 0;
        ReleaseSRWLockExclusive(&s_lock);
        if (!said_ro++) opt_logf("OPTIONS_CONFIG=none: changes apply to this run only, nothing is saved");
        return 0;
    }
    ini_buf cur = {0}, nxt = {0};
    if (s_opts_exists) ini_buf_puts(&cur, s_txt_opts.p ? s_txt_opts.p : "");
    else template_text(&cur);
    for (int i = 0; i < (int)s_n; i++) {
        opt_slot* s = &s_slot[i];
        if (!s->dirty) continue;
        const opt_def* d = s->d;
        const char* below = s->home_val[0] ? s->home_val : d->dflt;
        /* aliases too: the line resolve() read may spell the key another way */
        if (same_value(d, s->val, below)) ini_reset_a(cur.p, d->section, d->key, d->alias, d->dflt, &nxt);
        else                              ini_set_a(cur.p, d->section, d->key, d->alias, s->val, &nxt);
        ini_buf t = cur; cur = nxt; nxt = t;
    }
    int ok = file_replace(s_opts_path, cur.p, s_opts_enc);
    if (ok) {
        for (int i = 0; i < (int)s_n; i++) s_slot[i].dirty = 0;
        ini_buf_clear(&s_txt_opts);
        ini_buf_puts(&s_txt_opts, cur.p);
        s_opts_exists = 1;
    }
    ini_buf_free(&cur); ini_buf_free(&nxt);
    ReleaseSRWLockExclusive(&s_lock);
    if (!ok) opt_logf("could not write %s: the change applies to this run only", s_opts_path);
    return ok ? 1 : -1;
}

/* ---------------------------------------------------------------- render point */

static void test_file_poll(void);

void opt_render_point(void)
{
    static int first = 1;
    if (first) { first = 0; opt_log_summary(); }
    if (InterlockedCompareExchange(&s_rpend_any, 0, 0)) {
        InterlockedExchange(&s_rpend_any, 0);
        for (opt_id i = 0; i < (int)s_n; i++) {
            char old[OPT_VALLEN], nv[OPT_VALLEN];
            AcquireSRWLockExclusive(&s_lock);
            int p = s_slot[i].rpend;
            if (p) {
                s_slot[i].rpend = 0;
                snprintf(old, sizeof old, "%s", s_slot[i].rold);
                snprintf(nv, sizeof nv, "%s", s_slot[i].val);
                snprintf(s_slot[i].rold, sizeof s_slot[i].rold, "%s", nv);
                if (same_value(s_slot[i].d, old, nv)) p = 0;   /* changed and back: nothing to apply */
            }
            ReleaseSRWLockExclusive(&s_lock);
            if (p) call_watchers(i, old, nv, OPT_ON_RENDER);
        }
    }
    test_file_poll();
}

/* ---------------------------------------------------------------- summary */

void opt_log_summary(void)
{
    static volatile LONG done = 0;
    ensure();
    if (InterlockedExchange(&done, 1)) return;
    if (!s_opts_path[0]) opt_logf("OPTIONS_CONFIG=none: no options.ini (changes are not saved)");
    else opt_logf("options.ini: %s%s", s_opts_path, s_opts_exists ? "" : " (not there yet: written on the first change)");
    char line[2048];
    int k = snprintf(line, sizeof line, "non-default:");
    int n = 0;
    AcquireSRWLockShared(&s_lock);
    for (int i = 0; i < (int)s_n; i++) {
        const opt_slot* s = &s_slot[i];
        if (same_value(s->d, s->val, s->d->dflt)) continue;
        char where[160];
        switch (s->src) {
        case OPT_SRC_HOME: snprintf(where, sizeof where, "%s:%d", home_is(s->d, "display") ? "display.ini" : "input.ini",
                                    s->home_line); break;
        case OPT_SRC_FILE: snprintf(where, sizeof where, "options.ini:%d", s->file_line); break;
        case OPT_SRC_ENV:  snprintf(where, sizeof where, "env %s", s->lock ? s->lock : "?"); break;
        default:           snprintf(where, sizeof where, "set"); break;
        }
        if (k < (int)sizeof line - 200) k += snprintf(line + k, sizeof line - (size_t)k, " %s=%s (%s)", s->d->key, s->val, where);
        n++;
    }
    int locked = 0;
    for (int i = 0; i < (int)s_n; i++) locked += s_slot[i].lock != NULL;
    const int rows = (int)s_n;
    ReleaseSRWLockShared(&s_lock);
    if (n) opt_logf("%s", line);
    else   opt_logf("every setting at its built-in default (%d rows%s)", rows, locked ? ", some locked by env" : "");
}

/* ---------------------------------------------------------------- system pause */

/* libs/input/cellPad.c */
extern void cellPad_host_intercept(int on, int report_flag);
extern int  cellPad_host_intercepted(void);

static volatile LONG s_intercepted;

void options_set_intercepted(int on)
{
    ensure();
    on = on ? 1 : 0;
    if (InterlockedExchange(&s_intercepted, on) == on) return;
    static opt_id pm = -2;
    if (pm == -2) pm = opt_find("pause_mode");
    const int flag = on && (pm < 0 || opt_i(pm) == 0);    /* 0 = system */
    cellPad_host_intercept(on, flag);
}

int options_intercepted(void) { return (int)s_intercepted; }

/* ---------------------------------------------------------------- OPTIONS_TEST_FILE */

static void test_file_poll(void)
{
    static int on = -1;
    static char path[1024];
    static unsigned long long next;
    if (on < 0) {
        const char* e = getenv("OPTIONS_TEST_FILE");
        on = (e && *e) ? 1 : 0;
        if (on) { snprintf(path, sizeof path, "%s", e); opt_logf("OPTIONS_TEST_FILE=%s (test scaffolding)", e); }
    }
    if (!on) return;
    const unsigned long long t = now_ms();
    if (t < next) return;
    next = t + 100;
    ini_buf raw = {0}, txt = {0};
    if (!file_read_all(path, &raw)) return;
    remove(path);
    ini_text_decode((const unsigned char*)raw.p, raw.n, &txt);
    ini_buf_free(&raw);
    for (const char* p = txt.p; p && *p; ) {
        const char* e = p;
        while (*e && *e != '\n' && *e != '|') e++;
        char item[200], key[64], val[OPT_VALLEN];
        size_t n = (size_t)(e - p);
        if (n >= sizeof item) n = sizeof item - 1;
        memcpy(item, p, n); item[n] = 0;
        p = *e ? e + 1 : e;
        char* eq = strchr(item, '=');
        if (!eq) continue;
        *eq = 0;
        trim_copy(item, key, sizeof key);
        trim_copy(eq + 1, val, sizeof val);
        if (!strcmp(key, "intercept")) {
            options_set_intercepted(atoi(val));
            opt_logf("test: intercept = %d", atoi(val));
            continue;
        }
        if (!strcmp(key, "reset")) {
            const opt_id id = opt_find(val);
            const int r = opt_reset(id);
            char now[OPT_VALLEN] = "";
            opt_text(id, now, sizeof now);
            opt_logf("test: reset %s -> %s (%s)", val, now, r == OPT_SET_CHANGED ? "changed" : r ? "same" : "refused");
            continue;
        }
        const opt_id id = opt_find(key);
        const int r = id >= 0 ? opt_set(id, val) : OPT_SET_REFUSED;
        opt_logf("test: %s = %s (%s)", key, val,
                 id < 0 ? "no such setting" : r == OPT_SET_CHANGED ? "changed" : r == OPT_SET_SAME ? "same" : "refused");
    }
    ini_buf_free(&txt);
}
