/*
 * ps3recomp - display configuration (display.ini): parser and window geometry
 *
 * OS-free and header-only, like libs/input/pad_kbm.h, so the unit test
 * (libs/video/tests/test_display_cfg.c) needs nothing else. The D3D12
 * backend owns the store (rsx_display.h is its API); a title reads its own
 * keys from the same file through rsx_display_cfg_get().
 *
 * The file is "name = value" lines; text after '#' or ';' is a comment,
 * "[section]" lines are ignored, names ignore case, spaces, '_' and '-'.
 * An override string (DISPLAY_CFG="aspect=21:9|fullscreen=1") uses '|' (or
 * ';') between items. The store keeps raw values: whoever uses a key parses
 * it with the helpers below and reports a bad value itself.
 */
#ifndef PS3RECOMP_DISPLAY_CFG_H
#define PS3RECOMP_DISPLAY_CFG_H

#include <ctype.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define DCFG_MAX     32
#define DCFG_KEYLEN  32
#define DCFG_VALLEN  96

typedef struct {
    int  n;
    char key[DCFG_MAX][DCFG_KEYLEN];   /* normalised (dcfg_norm) */
    char val[DCFG_MAX][DCFG_VALLEN];   /* trimmed, as written */
} DisplayCfg;

typedef void (*dcfg_warn_fn)(const void* ctx, const char* msg);

/* "Full_Screen" == "fullscreen" == "full-screen". */
static inline void dcfg_norm(const char* s, char* out, size_t n)
{
    size_t k = 0;
    for (; *s && k + 1 < n; s++) {
        if (*s == ' ' || *s == '\t' || *s == '_' || *s == '-') continue;
        out[k++] = (char)tolower((unsigned char)*s);
    }
    out[k] = 0;
}

static inline char* dcfg_trim(char* s)
{
    while (*s == ' ' || *s == '\t' || *s == '\r' || *s == '\n') s++;
    char* e = s + strlen(s);
    while (e > s && (e[-1] == ' ' || e[-1] == '\t' || e[-1] == '\r' || e[-1] == '\n')) e--;
    *e = 0;
    return s;
}

static inline const char* dcfg_get(const DisplayCfg* c, const char* key)
{
    char k[DCFG_KEYLEN];
    dcfg_norm(key, k, sizeof k);
    for (int i = 0; i < c->n; i++)
        if (!strcmp(c->key[i], k)) return c->val[i];
    return NULL;
}

/* Set (or replace) a key. Returns 0 when the store is full. */
static inline int dcfg_set(DisplayCfg* c, const char* key, const char* val)
{
    char k[DCFG_KEYLEN];
    dcfg_norm(key, k, sizeof k);
    if (!k[0]) return 0;
    int i = 0;
    while (i < c->n && strcmp(c->key[i], k)) i++;
    if (i == c->n) {
        if (c->n == DCFG_MAX) return 0;
        c->n++;
        snprintf(c->key[i], DCFG_KEYLEN, "%s", k);
    }
    snprintf(c->val[i], DCFG_VALLEN, "%s", val ? val : "");
    return 1;
}

/* Raw file bytes (buf[0..n), buf[n] writable) -> text, in place: a UTF-8 BOM
 * is skipped and UTF-16 with a BOM (PowerShell 5's '>' / Out-File) is folded
 * to 8-bit (non-ASCII -> '?'). Same rules as input.ini. */
static inline char* dcfg_text_prepare(char* buf, size_t n)
{
    const unsigned char* u = (const unsigned char*)buf;
    buf[n] = 0;
    if (n >= 3 && u[0] == 0xEF && u[1] == 0xBB && u[2] == 0xBF) return buf + 3;
    if (n >= 2 && ((u[0] == 0xFF && u[1] == 0xFE) || (u[0] == 0xFE && u[1] == 0xFF))) {
        int le = u[0] == 0xFF;
        size_t o = 0;
        for (size_t i = 2; i + 1 < n; i += 2) {
            unsigned ch = le ? (unsigned)(u[i] | (u[i + 1] << 8)) : (unsigned)((u[i] << 8) | u[i + 1]);
            if (!ch) break;
            buf[o++] = (char)(ch < 0x80 ? ch : '?');
        }
        buf[o] = 0;
    }
    return buf;
}

/* One line: 1 = set a key, 0 = blank/comment/section, -1 = malformed. */
static inline int dcfg_parse_line(DisplayCfg* c, const char* line, char* err, size_t errn)
{
    char buf[256];
    snprintf(buf, sizeof buf, "%s", line);
    for (char* p = buf; *p; p++)
        if (*p == '#' || *p == ';') { *p = 0; break; }
    char* s = dcfg_trim(buf);
    if (!*s || *s == '[') return 0;
    char* eq = strchr(s, '=');
    if (!eq) { snprintf(err, errn, "expected 'name = value': \"%s\"", s); return -1; }
    *eq = 0;
    char* name = dcfg_trim(s);
    char* val  = dcfg_trim(eq + 1);
    if (!*name) { snprintf(err, errn, "missing name before '='"); return -1; }
    if (!dcfg_set(c, name, val)) { snprintf(err, errn, "too many settings (max %d)", DCFG_MAX); return -1; }
    return 1;
}

/* A whole file, or an override string (env_style: items also end at '|'
 * or ';'). Bad lines are reported and skipped; returns how many. */
static inline int dcfg_parse_text(DisplayCfg* c, const char* text, int env_style,
                                  dcfg_warn_fn warn, const void* ctx)
{
    int errors = 0, lineno = 0;
    const char* p = text;
    while (p && *p) {
        const char* e = p;
        while (*e && *e != '\n' && !(env_style && (*e == ';' || *e == '|'))) e++;
        char line[256];
        size_t n = (size_t)(e - p);
        if (n >= sizeof line) n = sizeof line - 1;
        memcpy(line, p, n);
        line[n] = 0;
        lineno++;
        char err[160];
        if (dcfg_parse_line(c, line, err, sizeof err) < 0) {
            errors++;
            if (warn) {
                char msg[200];
                snprintf(msg, sizeof msg, "%s %d: %s", env_style ? "item" : "line", lineno, err);
                warn(ctx, msg);
            }
        }
        p = *e ? e + 1 : e;
    }
    return errors;
}

/* 1/0 for on/off words; -1 if it is neither. */
static inline int dcfg_parse_bool(const char* v)
{
    char n[16];
    if (!v) return -1;
    dcfg_norm(v, n, sizeof n);
    if (!strcmp(n, "1") || !strcmp(n, "true") || !strcmp(n, "yes") || !strcmp(n, "on"))   return 1;
    if (!strcmp(n, "0") || !strcmp(n, "false") || !strcmp(n, "no") || !strcmp(n, "off")) return 0;
    return -1;
}

#define DCFG_ASPECT_AUTO   0.0
#define DCFG_ASPECT_OFF   (-1.0)
#define DCFG_ASPECT_BAD   (-2.0)

/* An aspect ratio: "auto", "off" (also "native", "stock"), "W:H" or "W/H" or
 * "WxH" (e.g. 64:27, 21:9, 2560x1080), or a plain number (2.37). Returns the
 * ratio, DCFG_ASPECT_AUTO, DCFG_ASPECT_OFF, or DCFG_ASPECT_BAD (also for
 * ratios outside 0.5..8). "21:9" is the marketing name of 64:27-class panels
 * and is taken literally (2.333); use 64:27 for a 2560x1080 monitor. */
static inline double dcfg_parse_aspect(const char* v)
{
    char n[48];
    if (!v) return DCFG_ASPECT_BAD;
    dcfg_norm(v, n, sizeof n);
    if (!n[0] || !strcmp(n, "auto")) return DCFG_ASPECT_AUTO;
    if (!strcmp(n, "off") || !strcmp(n, "native") || !strcmp(n, "stock") || !strcmp(n, "none"))
        return DCFG_ASPECT_OFF;
    char* end;
    double a = strtod(n, &end);
    if (end == n) return DCFG_ASPECT_BAD;
    if (*end == ':' || *end == '/' || *end == 'x') {
        const char* q = end + 1;
        double b = strtod(q, &end);
        if (end == q || *end || !(b > 0.0)) return DCFG_ASPECT_BAD;
        a = a / b;
    } else if (*end) {
        return DCFG_ASPECT_BAD;
    }
    if (!(a >= 0.5 && a <= 8.0)) return DCFG_ASPECT_BAD;
    return a;
}

#define DCFG_SIZE_AUTO   0
#define DCFG_SIZE_MAX    1
#define DCFG_SIZE_EXACT  2
#define DCFG_SIZE_BAD   (-1)

/* A window client size: "auto", "max" (largest that fits the work area) or
 * "WxH" (W,H in 64..16384). */
static inline int dcfg_parse_size(const char* v, int* w, int* h)
{
    char n[48];
    if (!v) return DCFG_SIZE_AUTO;      /* not configured: auto */
    dcfg_norm(v, n, sizeof n);
    if (!n[0] || !strcmp(n, "auto")) return DCFG_SIZE_AUTO;
    if (!strcmp(n, "max") || !strcmp(n, "maximum") || !strcmp(n, "fit")) return DCFG_SIZE_MAX;
    char* end;
    long a = strtol(n, &end, 10);
    if (end == n || (*end != 'x' && *end != '*')) return DCFG_SIZE_BAD;
    const char* q = end + 1;
    long b = strtol(q, &end, 10);
    if (end == q || *end) return DCFG_SIZE_BAD;
    if (a < 64 || b < 64 || a > 16384 || b > 16384) return DCFG_SIZE_BAD;
    *w = (int)a;
    *h = (int)b;
    return DCFG_SIZE_EXACT;
}

/* The largest rectangle of aspect a (width/height) centred in cw x ch: the
 * part of the client area the image covers, the rest being bars. Within one
 * pixel of the full width or height counts as full (rounding of W' = H*a
 * must not leave a 1-pixel bar on a monitor of exactly that aspect). */
static inline void dcfg_fit_rect(int cw, int ch, double a, int* x, int* y, int* w, int* h)
{
    int rw = cw, rh = ch;
    if (cw > 0 && ch > 0 && a > 0.0) {
        double wa = (double)ch * a;
        if (wa <= (double)cw) { rw = (int)(wa + 0.5); rh = ch; }
        else                  { rw = cw; rh = (int)((double)cw / a + 0.5); }
        if (rw > cw - 2 && rw < cw + 2) rw = cw;
        if (rh > ch - 2 && rh < ch + 2) rh = ch;
        if (rw > cw) rw = cw;
        if (rh > ch) rh = ch;
        if (rw < 1) rw = 1;
        if (rh < 1) rh = 1;
    }
    *x = (cw - rw) / 2;
    *y = (ch - rh) / 2;
    *w = rw;
    *h = rh;
}

/* Default windowed client size for content of aspect a: base_h * scale
 * pixels high (the guest image's height at the monitor's DPI scale), as
 * wide as the aspect asks, shrunk proportionally until it fits avail_w x
 * avail_h (the work area minus the window frame). */
static inline void dcfg_default_client(double a, int base_h, double scale, int avail_w, int avail_h,
                                       int* w, int* h)
{
    if (!(a > 0.0)) a = 16.0 / 9.0;
    if (!(scale > 0.0)) scale = 1.0;
    double hh = (double)base_h * scale;
    double ww = hh * a;
    if (avail_w > 0 && ww > (double)avail_w) { ww = (double)avail_w; hh = ww / a; }
    if (avail_h > 0 && hh > (double)avail_h) { hh = (double)avail_h; ww = hh * a; }
    *w = (int)(ww + 0.5);
    *h = (int)(hh + 0.5);
    if (*w < 64) *w = 64;
    if (*h < 64) *h = 64;
}

#endif /* PS3RECOMP_DISPLAY_CFG_H */
