/*
 * ps3recomp - generic HID gamepads / joysticks for the pad host (pad_host.h)
 *
 * Everything with a Generic Desktop Joystick / Gamepad top-level collection
 * that no specific driver (DS3, DS4, DualSense, Switch Pro) claims and that
 * XInput does not serve: the DirectInput-class pads -- cheap USB pads, arcade
 * sticks, flight sticks, retro adapters. A Multi-axis collection (3D mice and
 * the like) only with a map.VID:PID line. Read entirely through
 * the HID report descriptor (HidP_GetValueCaps / HidP_GetButtonCaps, then
 * HidP_GetUsageValue / HidP_GetUsages per report), so it needs nothing
 * device-specific. No rumble: HID force feedback (PID) is not supported.
 *
 * Axes are named by usage, the way DirectInput numbers them:
 *   a0 X   a1 Y   a2 Z   a3 Rx   a4 Ry   a5 Rz   a6 Slider   a7 Dial   a8 Wheel
 *   a9+    anything further in descriptor order: a second X/Y/..., and the
 *          Simulation page's Rudder, Throttle, Accelerator, Brake, Steering.
 * Buttons are bN with N the HID button usage, 1-based: the number Windows'
 * "Game Controllers" panel shows. Hats are h0, h1, ... in descriptor order.
 *
 * Default layout (the common DirectInput convention; a DS4 or DualSense in
 * plain HID mode comes out exactly right with it):
 *   left stick X/Y; right stick Z/Rz with Rx/Ry as analog L2/R2, or Rx/Ry
 *   when Z/Rz are absent (then a lone Z is a shared trigger axis: above the
 *   middle L2, below it R2, as Xbox pads report under DirectInput); a second
 *   X/Y pair as the right stick when nothing else is; Brake/Accelerator as
 *   L2/R2 if no axis feeds them yet; hat 0 = d-pad; a Slider or Dial (a
 *   throttle wheel: it stays where it is left) never feeds a stick;
 *   b1 Square b2 Cross b3 Circle b4 Triangle (left/bottom/right/top),
 *   b5 L1 b6 R1 b7 L2 b8 R2, b9 Select b10 Start, b11 L3 b12 R3, b13 PS.
 *
 * Every axis is normalised from its own logical range: raw bits are sign-
 * extended when the logical minimum is negative, a Logical Maximum that came
 * out below the minimum (0xFFFF written without a sign byte reads as -1, a
 * common descriptor bug) is taken as the unsigned range of the field, and a
 * value outside the range (the null state) is "at rest". Sticks are reported
 * raw (the pad host applies the deadzone), except that a stick within one
 * 8-bit step of the middle of its range reads exactly 128, so a pad resting
 * at 127 or 128 of 0..255 is centred.
 *
 * On a Joystick / Multi-axis device (not a Gamepad collection) an axis only
 * counts once it has been seen where its use rests: a stick or a half-axis
 * near the middle, a trigger near its released end. Until then it reads at
 * rest. A wheel's pedals resting at one end of Y / Rz, or a flight stick's
 * throttle, would otherwise hold a stick or trigger down for good -- on port
 * 0, merged with the keyboard, a player walking backwards with nothing
 * touched.
 *
 * Per-device mapping: one line per device in input.ini's [gamepad] section
 * (the pad host's controller settings; PAD_HOST="map.VID:PID=..." works too):
 *
 *   [gamepad]
 *   map.0079:0006 = Triangle=b1 Circle=b2 Cross=b3 Square=b4 RX=a3 RY=a2
 *   map.0810:0001 = ignore
 *
 * VID:PID in hex. The value is Target=Source items separated by spaces or
 * commas; targets not named keep the default layout, Target=none unbinds
 * one, and "ignore" leaves the device to other programs.
 *   Targets  Cross Circle Square Triangle L1 R1 L2 R2 L3 R3 Start Select PS
 *            Up Down Left Right, Dpad (all four from one hat), LX LY RX RY
 *   Sources  bN       button N
 *            aN       axis N: a stick target uses its whole range, a button
 *                     or trigger reads min = released .. max = fully pressed
 *            aN~      the same axis reversed
 *            aN+ aN-  the half above / below the middle (buttons and
 *                     triggers: a stick or a shared trigger axis as buttons)
 *            hN.up hN.down hN.left hN.right   hat N's directions; Dpad=hN
 *            home, dpad.up/.down/.left/.right  HID System Menu / AC Home
 *                     and Generic Desktop d-pad buttons
 *   Several sources for one target: L2=b7/a3 (the strongest wins).
 * When a pad is opened its active line is logged in this syntax, ready to be
 * copied into input.ini and edited.
 */
#if defined(_WIN32)

#include "pad_host.h"
#include "cellPad.h"

#include <ctype.h>
#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#ifndef WIN32_LEAN_AND_MEAN
  #define WIN32_LEAN_AND_MEAN
#endif
#include <windows.h>
#include <hidsdi.h>
#pragma comment(lib, "hid.lib")

/* ---------------------------------------------------------------------------
 * Targets and sources
 * -----------------------------------------------------------------------*/

/* 0..15 are the CELL_PAD_CTRL_* bit numbers (SELECT = bit 0 .. SQUARE = 15),
 * the same numbering pad_kbm.h uses for its targets. */
enum {
    GT_SELECT = 0, GT_L3, GT_R3, GT_START, GT_UP, GT_RIGHT, GT_DOWN, GT_LEFT,
    GT_L2, GT_R2, GT_L1, GT_R1, GT_TRIANGLE, GT_CIRCLE, GT_CROSS, GT_SQUARE,
    GT_PS, GT_LX, GT_LY, GT_RX, GT_RY,
    GT_COUNT,
    GT_DPAD = 100               /* parser only: Up/Right/Down/Left of one hat */
};

enum { GS_NONE = 0, GS_BUTTON, GS_AXIS, GS_HAT, GS_DPADBTN, GS_HOME };
enum { GA_FULL = 0, GA_INV, GA_POS, GA_NEG };          /* axis use */
enum { GH_UP = 1, GH_RIGHT = 2, GH_DOWN = 4, GH_LEFT = 8 };

typedef struct { u8 kind, index, mode; } GenSrc;      /* index: button 1..128 / axis slot / hat */
#define GEN_MAX_SRC 4
typedef struct { u8 n; GenSrc s[GEN_MAX_SRC]; } GenBind;
typedef struct { GenBind t[GT_COUNT]; } GenMap;

/* An axis or button feeding a digital target counts as pressed from here
 * (0..255): 16 %, between XInput's trigger threshold and a stick's drift. */
#define GEN_DIGITAL_THRESHOLD 40

static const struct { const char* name; int t; } gen_target_names[] = {
    /* first entry per target is the printed name */
    {"Cross", GT_CROSS}, {"Circle", GT_CIRCLE}, {"Square", GT_SQUARE},
    {"Triangle", GT_TRIANGLE}, {"L1", GT_L1}, {"R1", GT_R1}, {"L2", GT_L2},
    {"R2", GT_R2}, {"L3", GT_L3}, {"R3", GT_R3}, {"Start", GT_START},
    {"Select", GT_SELECT}, {"PS", GT_PS}, {"Up", GT_UP}, {"Down", GT_DOWN},
    {"Left", GT_LEFT}, {"Right", GT_RIGHT}, {"LX", GT_LX}, {"LY", GT_LY},
    {"RX", GT_RX}, {"RY", GT_RY}, {"Dpad", GT_DPAD},
    /* aliases */
    {"Home", GT_PS}, {"Guide", GT_PS}, {"Share", GT_SELECT}, {"Back", GT_SELECT},
    {"Options", GT_START}, {"DpadUp", GT_UP}, {"DpadDown", GT_DOWN},
    {"DpadLeft", GT_LEFT}, {"DpadRight", GT_RIGHT}, {"LeftX", GT_LX},
    {"LeftY", GT_LY}, {"RightX", GT_RX}, {"RightY", GT_RY}, {"LStickX", GT_LX},
    {"LStickY", GT_LY}, {"RStickX", GT_RX}, {"RStickY", GT_RY},
};

/* ---------------------------------------------------------------------------
 * Mapping lines (map.VID:PID)
 * -----------------------------------------------------------------------*/

typedef struct {
    u8 ignore;
    u8 set[GT_COUNT];           /* 1 = this target replaced by bind[] */
    GenBind bind[GT_COUNT];
} GenOverride;

/* Compare ignoring case, spaces, '_' and '-' (as pad_kbm.h does). */
static void gcfg_norm(const char* s, char* out, size_t n)
{
    size_t k = 0;
    for (; *s && k + 1 < n; s++) {
        if (*s == ' ' || *s == '\t' || *s == '_' || *s == '-') continue;
        out[k++] = (char)tolower((unsigned char)*s);
    }
    out[k] = 0;
}

static int gen_target_from_name(const char* name)
{
    char a[32], b[32];
    gcfg_norm(name, a, sizeof a);
    for (size_t i = 0; i < sizeof gen_target_names / sizeof gen_target_names[0]; i++) {
        gcfg_norm(gen_target_names[i].name, b, sizeof b);
        if (!strcmp(a, b)) return gen_target_names[i].t;
    }
    return -1;
}

static const char* gen_target_name(int t)
{
    for (size_t i = 0; i < sizeof gen_target_names / sizeof gen_target_names[0]; i++)
        if (gen_target_names[i].t == t) return gen_target_names[i].name;
    return "?";
}

static int gen_is_stick(int t) { return t >= GT_LX && t <= GT_RY; }

static int gcfg_hat_dir(const char* s)
{
    char n[16];
    gcfg_norm(s, n, sizeof n);
    if (!strcmp(n, "up") || !strcmp(n, "u") || !strcmp(n, "n") || !strcmp(n, "1")) return GH_UP;
    if (!strcmp(n, "right") || !strcmp(n, "r") || !strcmp(n, "e") || !strcmp(n, "2")) return GH_RIGHT;
    if (!strcmp(n, "down") || !strcmp(n, "d") || !strcmp(n, "s") || !strcmp(n, "4")) return GH_DOWN;
    if (!strcmp(n, "left") || !strcmp(n, "l") || !strcmp(n, "w") || !strcmp(n, "8")) return GH_LEFT;
    return 0;
}

/* One source for target t. Returns 1 ok (*out filled; kind GS_NONE = "none"),
 * 0 = syntax error, -1 = not allowed for this target. For the Dpad target the
 * only source is a bare hat (hN), returned with mode 0. */
static int gcfg_parse_src(const char* s, int t, GenSrc* out)
{
    char n[32];
    gcfg_norm(s, n, sizeof n);
    memset(out, 0, sizeof *out);
    if (!strcmp(n, "none")) return 1;
    if (!strcmp(n, "home")) {
        out->kind = GS_HOME;
        return (t == GT_DPAD || gen_is_stick(t)) ? -1 : 1;
    }
    if (!strncmp(n, "dpad.", 5)) {
        int dir = gcfg_hat_dir(n + 5);
        if (!dir) return 0;
        out->kind = GS_DPADBTN; out->mode = (u8)dir;
        return (t == GT_DPAD || gen_is_stick(t)) ? -1 : 1;
    }
    if (n[0] != 'a' && n[0] != 'b' && n[0] != 'h') return 0;
    if (!isdigit((unsigned char)n[1])) return 0;
    char* end;
    long idx = strtol(n + 1, &end, 10);
    if (n[0] == 'b') {
        if (*end || idx < 1 || idx > 128) return 0;
        out->kind = GS_BUTTON; out->index = (u8)idx;
        return (t == GT_DPAD || gen_is_stick(t)) ? -1 : 1;
    }
    if (n[0] == 'a') {
        if (idx < 0 || idx > 15) return 0;
        out->kind = GS_AXIS; out->index = (u8)idx; out->mode = GA_FULL;
        if (*end == '~')      { out->mode = GA_INV; end++; }
        else if (*end == '+') { out->mode = GA_POS; end++; }
        /* '-' is dropped by gcfg_norm, so read the suffix from the original */
        else if (!*end) {
            const char* o = s + strlen(s);
            while (o > s && (o[-1] == ' ' || o[-1] == '\t')) o--;
            if (o > s && o[-1] == '-') out->mode = GA_NEG;
        }
        if (*end) return 0;
        if (t == GT_DPAD) return -1;
        if (gen_is_stick(t) && out->mode != GA_FULL && out->mode != GA_INV) return -1;
        return 1;
    }
    /* hat */
    if (idx < 0 || idx > 3) return 0;
    out->kind = GS_HAT; out->index = (u8)idx;
    if (!*end) return t == GT_DPAD ? 1 : -1;
    if (*end != '.') return 0;
    int dir = gcfg_hat_dir(end + 1);
    if (!dir) return 0;
    out->mode = (u8)dir;
    return (t == GT_DPAD || gen_is_stick(t)) ? -1 : 1;
}

/* A mapping line's value: "Target=Source[/Source...]" items separated by
 * spaces or commas, or "ignore". Applies the good items to *o; returns the
 * number of bad ones, the first described in err. */
static int gcfg_parse_device(GenOverride* o, const char* value, char* err, size_t errn)
{
    char buf[512];
    snprintf(buf, sizeof buf, "%s", value);
    int bad = 0;
    char* p = buf;
    while (*p) {
        while (*p == ' ' || *p == '\t' || *p == ',') p++;
        if (!*p) break;
        char* tok = p;
        while (*p && *p != ' ' && *p != '\t' && *p != ',') p++;
        if (*p) *p++ = 0;

        char* eq = strchr(tok, '=');
        if (!eq) {
            char n[16];
            gcfg_norm(tok, n, sizeof n);
            if (!strcmp(n, "ignore")) { o->ignore = 1; continue; }
            if (!bad++) snprintf(err, errn, "expected Target=Source, got \"%s\"", tok);
            continue;
        }
        *eq = 0;
        int t = gen_target_from_name(tok);
        if (t < 0) {
            if (!bad++) snprintf(err, errn, "unknown target \"%s\"", tok);
            continue;
        }
        GenBind b;
        memset(&b, 0, sizeof b);
        int ok = 1, dpad_hat = -1;
        char* sp = eq + 1;
        for (;;) {
            char* slash = strchr(sp, '/');
            if (slash) *slash = 0;
            GenSrc s;
            int r = gcfg_parse_src(sp, t, &s);
            if (r <= 0) {
                if (!bad++) snprintf(err, errn, r ? "%s: source \"%s\" does not fit this target"
                                                  : "%s: bad source \"%s\"", tok, sp);
                ok = 0;
                break;
            }
            if (t == GT_DPAD) {
                if (s.kind == GS_HAT) dpad_hat = s.index;
            } else if (s.kind != GS_NONE && b.n < GEN_MAX_SRC) {
                b.s[b.n++] = s;
            }
            if (!slash) break;
            sp = slash + 1;
        }
        if (!ok) continue;
        if (t == GT_DPAD) {
            static const struct { int t; u8 dir; } dp[4] = {
                {GT_UP, GH_UP}, {GT_RIGHT, GH_RIGHT}, {GT_DOWN, GH_DOWN}, {GT_LEFT, GH_LEFT} };
            for (int k = 0; k < 4; k++) {
                GenBind* d = &o->bind[dp[k].t];
                memset(d, 0, sizeof *d);
                if (dpad_hat >= 0) {
                    d->n = 1;
                    d->s[0].kind = GS_HAT; d->s[0].index = (u8)dpad_hat; d->s[0].mode = dp[k].dir;
                }
                o->set[dp[k].t] = 1;
            }
        } else {
            o->bind[t] = b;
            o->set[t] = 1;
        }
    }
    return bad;
}

/* The device's mapping line, or NULL. The pad host stores [gamepad] keys
 * that start with "map" (or "generic") for the drivers; its key compare
 * ignores case, spaces, '_', '-' and '.'. */
static const char* gen_cfg_line(u16 vid, u16 pid)
{
    char k[32];
    snprintf(k, sizeof k, "map.%04X:%04X", vid, pid);
    const char* v = padhost_config_get(k);
    if (!v) {
        snprintf(k, sizeof k, "generic.%04X:%04X", vid, pid);
        v = padhost_config_get(k);
    }
    return v;
}

/* ---------------------------------------------------------------------------
 * Device description (from the report descriptor) and the HidP layer
 * -----------------------------------------------------------------------*/

#define GEN_MAX_VALUES   20     /* axes + hats */
#define GEN_MAX_AXES     16     /* axis slots a0..a15 */
#define GEN_MAX_HATS     4
#define GEN_MAX_BRANGES  16
#define GEN_MAX_BUTTONS  128
#define GEN_NAMED_AXES   9      /* a0..a8 have fixed usages */

#define GEN_PAGE_GD      0x01
#define GEN_PAGE_SIM     0x02
#define GEN_PAGE_BUTTON  0x09
#define GEN_PAGE_CONSUMER 0x0C
#define GEN_GD_HAT       0x39
#define GEN_GD_MENU      0x85   /* System Main Menu */
#define GEN_GD_DPAD_UP   0x90   /* .. 0x93: D-pad Up, Down, Right, Left */
#define GEN_CONS_AC_HOME 0x223

typedef struct {
    u16 page, usage, link;
    u8  report_id, bits, has_null;
    s32 lmin, lmax;
    u8  count;                  /* > 1: a value array (Report Count above the usages
                                 * listed, the last usage repeated); its first field is read */
} GenValue;                     /* one axis or hat */

typedef struct { u16 page, umin, umax, link; u8 report_id; } GenBtnRange;

typedef struct {
    int nvalues;
    GenValue values[GEN_MAX_VALUES];
    int nbr;
    GenBtnRange br[GEN_MAX_BRANGES];
} GenDesc;

/* The HidP calls, behind a table so the tests can run the driver on a fake
 * descriptor. */
typedef struct {
    /* fill *g (and a product name if the device has none yet); 0 = ok */
    int (*describe)(PadHostDevice* d, GenDesc* g, char* name, int name_cap);
    /* 0 = *raw read, 1 = not in this report, -1 = error */
    int (*get_value)(PadHostDevice* d, const GenValue* v, const unsigned char* rep, int len, u32* raw);
    /* usages of this page that are down (count >= 0), or -1 = none in this report */
    int (*get_usages)(PadHostDevice* d, u16 page, const unsigned char* rep, int len, u16* usages, int cap);
} GenHidOps;

static int gen_value_wanted(u16 page, u16 usage)
{
    if (page == GEN_PAGE_GD) return usage >= 0x30 && usage <= GEN_GD_HAT;
    if (page == GEN_PAGE_SIM)
        return usage == 0xBA || usage == 0xBB || usage == 0xC4 || usage == 0xC5 || usage == 0xC8;
    return 0;
}

static int gen_button_wanted(u16 page, u16 umin, u16 umax)
{
    if (page == GEN_PAGE_BUTTON) return 1;
    if (page == GEN_PAGE_GD)
        return (umin <= GEN_GD_MENU && umax >= GEN_GD_MENU) ||
               (umin <= GEN_GD_DPAD_UP + 3 && umax >= GEN_GD_DPAD_UP);
    if (page == GEN_PAGE_CONSUMER) return umin <= GEN_CONS_AC_HOME && umax >= GEN_CONS_AC_HOME;
    return 0;
}

static int gen_win_describe(PadHostDevice* d, GenDesc* g, char* name, int name_cap)
{
    PHIDP_PREPARSED_DATA pp = (PHIDP_PREPARSED_DATA)d->preparsed;
    HIDP_CAPS caps;
    memset(g, 0, sizeof *g);
    if (!pp || HidP_GetCaps(pp, &caps) != HIDP_STATUS_SUCCESS) return -1;

    HIDP_VALUE_CAPS vc[64];
    USHORT nv = caps.NumberInputValueCaps > 64 ? 64 : caps.NumberInputValueCaps;
    if (nv && HidP_GetValueCaps(HidP_Input, vc, &nv, pp) != HIDP_STATUS_SUCCESS) nv = 0;
    for (USHORT i = 0; i < nv; i++) {
        const HIDP_VALUE_CAPS* c = &vc[i];
        if (!c->IsAbsolute) continue;                          /* a trackball / mouse-like axis */
        unsigned lo = c->IsRange ? c->Range.UsageMin : c->NotRange.Usage;
        unsigned hi = c->IsRange ? c->Range.UsageMax : c->NotRange.Usage;
        for (unsigned u = lo; u <= hi && g->nvalues < GEN_MAX_VALUES; u++) {
            if (!gen_value_wanted(c->UsagePage, (u16)u)) continue;
            GenValue* v = &g->values[g->nvalues++];
            v->page = c->UsagePage; v->usage = (u16)u; v->link = c->LinkCollection;
            v->report_id = c->ReportID; v->bits = (u8)c->BitSize; v->has_null = c->HasNull ? 1 : 0;
            v->count = (u8)(!c->IsRange && c->ReportCount > 1 ? (c->ReportCount > 255 ? 255 : c->ReportCount) : 1);
            v->lmin = c->LogicalMin; v->lmax = c->LogicalMax;
        }
    }

    HIDP_BUTTON_CAPS bc[64];
    USHORT nb = caps.NumberInputButtonCaps > 64 ? 64 : caps.NumberInputButtonCaps;
    if (nb && HidP_GetButtonCaps(HidP_Input, bc, &nb, pp) != HIDP_STATUS_SUCCESS) nb = 0;
    for (USHORT i = 0; i < nb && g->nbr < GEN_MAX_BRANGES; i++) {
        const HIDP_BUTTON_CAPS* c = &bc[i];
        u16 lo = c->IsRange ? c->Range.UsageMin : c->NotRange.Usage;
        u16 hi = c->IsRange ? c->Range.UsageMax : c->NotRange.Usage;
        if (!gen_button_wanted(c->UsagePage, lo, hi)) continue;
        GenBtnRange* r = &g->br[g->nbr++];
        r->page = c->UsagePage; r->umin = lo; r->umax = hi;
        r->link = c->LinkCollection; r->report_id = c->ReportID;
    }

    name[0] = 0;
    WCHAR w[128];
    if (!d->name[0] && d->handle && d->handle != INVALID_HANDLE_VALUE &&
        HidD_GetProductString((HANDLE)d->handle, w, sizeof w)) {
        w[127] = 0;
        if (!WideCharToMultiByte(CP_UTF8, 0, w, -1, name, name_cap, NULL, NULL)) name[0] = 0;
    }
    return 0;
}

static int gen_win_get_value(PadHostDevice* d, const GenValue* v, const unsigned char* rep, int len, u32* raw)
{
    ULONG x = 0;
    NTSTATUS s;
    if (v->count > 1) {
        /* A value array comes back packed, field after field, LSB first;
         * the first field is the axis. */
        unsigned char buf[256];
        USHORT n = (USHORT)(((unsigned)v->bits * v->count + 7) / 8);
        if (!v->bits || v->bits > 32 || n > sizeof buf) return -1;
        memset(buf, 0, sizeof buf);
        s = HidP_GetUsageValueArray(HidP_Input, v->page, v->link, v->usage, (PCHAR)buf, n,
                                    (PHIDP_PREPARSED_DATA)d->preparsed, (PCHAR)(uintptr_t)rep, (ULONG)len);
        if (s == HIDP_STATUS_SUCCESS)
            for (unsigned b = 0; b < v->bits; b++)
                if (buf[b >> 3] & (1u << (b & 7))) x |= 1ul << b;
    } else {
        s = HidP_GetUsageValue(HidP_Input, v->page, v->link, v->usage, &x,
                               (PHIDP_PREPARSED_DATA)d->preparsed, (PCHAR)(uintptr_t)rep, (ULONG)len);
    }
    if (s == HIDP_STATUS_SUCCESS) { *raw = (u32)x; return 0; }
    if (s == HIDP_STATUS_INCOMPATIBLE_REPORT_ID) return 1;
    return -1;
}

static int gen_win_get_usages(PadHostDevice* d, u16 page, const unsigned char* rep, int len, u16* usages, int cap)
{
    USAGE list[256];
    ULONG n = 256;
    NTSTATUS s = HidP_GetUsages(HidP_Input, page, 0, list, &n,
                                (PHIDP_PREPARSED_DATA)d->preparsed, (PCHAR)(uintptr_t)rep, (ULONG)len);
    if (s != HIDP_STATUS_SUCCESS) return -1;
    int k = 0;
    for (ULONG i = 0; i < n && k < cap; i++) usages[k++] = list[i];
    return k;
}

static const GenHidOps gen_win_ops = { gen_win_describe, gen_win_get_value, gen_win_get_usages };
static const GenHidOps* s_gen_ops = &gen_win_ops;

/* ---------------------------------------------------------------------------
 * Per-device state
 * -----------------------------------------------------------------------*/

#define GEN_SP_UP    GH_UP      /* Generic Desktop d-pad buttons, same bits as a hat */
#define GEN_SP_RIGHT GH_RIGHT
#define GEN_SP_DOWN  GH_DOWN
#define GEN_SP_LEFT  GH_LEFT
#define GEN_SP_HOME  0x10

typedef struct {
    GenDesc desc;
    s8   slot_val[GEN_MAX_AXES];        /* axis slot -> desc.values index, -1 = none */
    s8   hat_val[GEN_MAX_HATS];         /* hat n -> desc.values index */
    s8   dup_x, dup_y;                  /* slots of a second X / Y */
    s8   brake, accel;                  /* slots of Simulation Brake / Accelerator */
    u8   nslots, nhats;
    u8   nbuttons;                      /* highest Button-page usage */
    u8   has_ids;                       /* reports carry a report ID byte */
    u8   overridden;
    u8   rest_guard;                    /* a Joystick / Multi-axis device: see the header */
    u8   rest[GEN_MAX_VALUES];          /* GEN_REST_*: where each value has been seen */
    GenMap map;
    /* latest raw state */
    s32  val[GEN_MAX_VALUES];
    u8   val_ok[GEN_MAX_VALUES];
    u32  btn[GEN_MAX_BUTTONS / 32];     /* bit n-1 = button n */
    u8   special;                       /* GEN_SP_* */
    char name[64];
} GenPriv;

#ifdef __cplusplus
static_assert(sizeof(GenPriv) <= sizeof(((PadHostDevice*)0)->priv), "GenPriv too big");
#else
_Static_assert(sizeof(GenPriv) <= sizeof(((PadHostDevice*)0)->priv), "GenPriv too big");
#endif

static GenPriv* gen_priv(PadHostDevice* d) { return (GenPriv*)(void*)d->priv; }

#define GEN_REST_MID 1                  /* within a quarter of the middle */
#define GEN_REST_MIN 2                  /* in the lowest quarter */
#define GEN_REST_MAX 4                  /* in the highest quarter */

static const char* gen_axis_usage_name(const GenValue* v)
{
    static const char* gd[] = { "X", "Y", "Z", "Rx", "Ry", "Rz", "Slider", "Dial", "Wheel" };
    if (v->page == GEN_PAGE_GD && v->usage >= 0x30 && v->usage <= 0x38) return gd[v->usage - 0x30];
    if (v->page == GEN_PAGE_SIM) {
        if (v->usage == 0xBA) return "Rudder";
        if (v->usage == 0xBB) return "Throttle";
        if (v->usage == 0xC4) return "Accelerator";
        if (v->usage == 0xC5) return "Brake";
        if (v->usage == 0xC8) return "Steering";
    }
    return "?";
}

/* Axis slots (a0..a8 by usage, the rest in order), hats, button count. */
static void gen_classify(GenPriv* p)
{
    memset(p->slot_val, -1, sizeof p->slot_val);
    memset(p->hat_val, -1, sizeof p->hat_val);
    p->dup_x = p->dup_y = p->brake = p->accel = -1;
    p->nhats = 0;
    int next_extra = GEN_NAMED_AXES;
    for (int i = 0; i < p->desc.nvalues; i++) {
        const GenValue* v = &p->desc.values[i];
        if (v->report_id) p->has_ids = 1;
        if (v->page == GEN_PAGE_GD && v->usage == GEN_GD_HAT) {
            if (p->nhats < GEN_MAX_HATS) p->hat_val[p->nhats++] = (s8)i;
            continue;
        }
        int slot = -1;
        if (v->page == GEN_PAGE_GD && v->usage <= 0x38 && p->slot_val[v->usage - 0x30] < 0)
            slot = v->usage - 0x30;
        else if (next_extra < GEN_MAX_AXES)
            slot = next_extra++;
        if (slot < 0) continue;
        p->slot_val[slot] = (s8)i;
        if (slot >= GEN_NAMED_AXES) {
            if (v->page == GEN_PAGE_GD && v->usage == 0x30 && p->dup_x < 0) p->dup_x = (s8)slot;
            if (v->page == GEN_PAGE_GD && v->usage == 0x31 && p->dup_y < 0) p->dup_y = (s8)slot;
            if (v->page == GEN_PAGE_SIM && v->usage == 0xC5 && p->brake < 0) p->brake = (s8)slot;
            if (v->page == GEN_PAGE_SIM && v->usage == 0xC4 && p->accel < 0) p->accel = (s8)slot;
        }
    }
    p->nslots = 0;
    for (int s = 0; s < GEN_MAX_AXES; s++) if (p->slot_val[s] >= 0) p->nslots++;
    p->nbuttons = 0;
    for (int i = 0; i < p->desc.nbr; i++) {
        const GenBtnRange* r = &p->desc.br[i];
        if (r->report_id) p->has_ids = 1;
        if (r->page == GEN_PAGE_BUTTON) {
            unsigned hi = r->umax > GEN_MAX_BUTTONS ? GEN_MAX_BUTTONS : r->umax;
            if (hi > p->nbuttons) p->nbuttons = (u8)hi;
        }
    }
}

static void gen_bind_add(GenMap* m, int t, u8 kind, u8 index, u8 mode)
{
    GenBind* b = &m->t[t];
    if (b->n >= GEN_MAX_SRC) return;
    b->s[b->n].kind = kind; b->s[b->n].index = index; b->s[b->n].mode = mode;
    b->n++;
}

static int gen_bind_has_axis(const GenMap* m, int t)
{
    for (int i = 0; i < m->t[t].n; i++) if (m->t[t].s[i].kind == GS_AXIS) return 1;
    return 0;
}

static int gen_has_button_usage(const GenPriv* p, u16 page, u16 usage)
{
    for (int i = 0; i < p->desc.nbr; i++) {
        const GenBtnRange* r = &p->desc.br[i];
        if (r->page == page && usage >= r->umin && usage <= r->umax) return 1;
    }
    return 0;
}

static void gen_default_map(const GenPriv* p, GenMap* m)
{
    memset(m, 0, sizeof *m);
#define HAS(s) (p->slot_val[s] >= 0)
    if (HAS(0)) gen_bind_add(m, GT_LX, GS_AXIS, 0, GA_FULL);
    if (HAS(1)) gen_bind_add(m, GT_LY, GS_AXIS, 1, GA_FULL);
    if (HAS(2) && HAS(5)) {
        gen_bind_add(m, GT_RX, GS_AXIS, 2, GA_FULL);
        gen_bind_add(m, GT_RY, GS_AXIS, 5, GA_FULL);
        if (HAS(3)) gen_bind_add(m, GT_L2, GS_AXIS, 3, GA_FULL);
        if (HAS(4)) gen_bind_add(m, GT_R2, GS_AXIS, 4, GA_FULL);
    } else if (HAS(3) && HAS(4)) {
        gen_bind_add(m, GT_RX, GS_AXIS, 3, GA_FULL);
        gen_bind_add(m, GT_RY, GS_AXIS, 4, GA_FULL);
        if (HAS(2)) {
            gen_bind_add(m, GT_L2, GS_AXIS, 2, GA_POS);
            gen_bind_add(m, GT_R2, GS_AXIS, 2, GA_NEG);
        }
    } else if (HAS(2) || HAS(5)) {
        /* one of Z / Rz, maybe with one of Rx / Ry (never a Slider: a throttle
         * stays where it is left, and the camera would spin) */
        static const int rx_pref[] = { 2, 3 }, ry_pref[] = { 5, 4 };
        int rx = -1, ry = -1;
        for (int i = 0; i < 2 && rx < 0; i++) if (HAS(rx_pref[i])) rx = rx_pref[i];
        for (int i = 0; i < 2 && ry < 0; i++) if (HAS(ry_pref[i]) && ry_pref[i] != rx) ry = ry_pref[i];
        if (rx >= 0) gen_bind_add(m, GT_RX, GS_AXIS, (u8)rx, GA_FULL);
        if (ry >= 0) gen_bind_add(m, GT_RY, GS_AXIS, (u8)ry, GA_FULL);
    } else if (p->dup_x >= 0 && p->dup_y >= 0) {
        gen_bind_add(m, GT_RX, GS_AXIS, (u8)p->dup_x, GA_FULL);
        gen_bind_add(m, GT_RY, GS_AXIS, (u8)p->dup_y, GA_FULL);
    }
#undef HAS
    if (!gen_bind_has_axis(m, GT_L2) && p->brake >= 0) gen_bind_add(m, GT_L2, GS_AXIS, (u8)p->brake, GA_FULL);
    if (!gen_bind_has_axis(m, GT_R2) && p->accel >= 0) gen_bind_add(m, GT_R2, GS_AXIS, (u8)p->accel, GA_FULL);

    static const struct { int t; u8 dir; u16 gd_usage; } dp[4] = {
        {GT_UP, GH_UP, GEN_GD_DPAD_UP}, {GT_RIGHT, GH_RIGHT, GEN_GD_DPAD_UP + 2},
        {GT_DOWN, GH_DOWN, GEN_GD_DPAD_UP + 1}, {GT_LEFT, GH_LEFT, GEN_GD_DPAD_UP + 3} };
    for (int k = 0; k < 4; k++) {
        if (p->nhats > 0) gen_bind_add(m, dp[k].t, GS_HAT, 0, dp[k].dir);
        if (gen_has_button_usage(p, GEN_PAGE_GD, dp[k].gd_usage)) gen_bind_add(m, dp[k].t, GS_DPADBTN, 0, dp[k].dir);
    }

    static const u8 order[13] = { GT_SQUARE, GT_CROSS, GT_CIRCLE, GT_TRIANGLE, GT_L1, GT_R1,
                                  GT_L2, GT_R2, GT_SELECT, GT_START, GT_L3, GT_R3, GT_PS };
    for (int i = 0; i < 13 && i < p->nbuttons; i++) gen_bind_add(m, order[i], GS_BUTTON, (u8)(i + 1), 0);
    if (gen_has_button_usage(p, GEN_PAGE_GD, GEN_GD_MENU) || gen_has_button_usage(p, GEN_PAGE_CONSUMER, GEN_CONS_AC_HOME))
        gen_bind_add(m, GT_PS, GS_HOME, 0, 0);
}

/* ---------------------------------------------------------------------------
 * Normalisation and evaluation
 * -----------------------------------------------------------------------*/

static s32 gen_value_from_raw(const GenValue* v, u32 raw)
{
    if (v->lmin < 0 && v->bits > 0 && v->bits < 32 && (raw & (1u << (v->bits - 1))))
        raw |= ~((1u << v->bits) - 1u);
    return (s32)raw;
}

static void gen_range(const GenValue* v, s32* lo, s32* hi)
{
    *lo = v->lmin;
    *hi = v->lmax;
    if (*hi <= *lo) {           /* see the header comment: take the field's unsigned range */
        *lo = 0;
        *hi = (v->bits >= 1 && v->bits <= 30) ? (s32)((1u << v->bits) - 1u) : 0x3FFFFFFF;
    }
}

/* The value of desc.values[vi], -1..+1 about the middle of its range (0 when
 * no report has carried it yet or it is in its null state). */
static float gen_centered(const GenPriv* p, int vi)
{
    if (vi < 0 || !p->val_ok[vi]) return 0.0f;
    s32 lo, hi;
    gen_range(&p->desc.values[vi], &lo, &hi);
    s32 x = p->val[vi];
    if (x < lo || x > hi) return 0.0f;
    double half = ((double)hi - (double)lo) / 2.0;
    double dv = (double)x - ((double)lo + half);
    if (fabs(dv) <= half / 128.0) return 0.0f;      /* centre snap */
    double n = dv / half;
    return (float)(n < -1.0 ? -1.0 : n > 1.0 ? 1.0 : n);
}

/* 0..1 from the minimum to the maximum (0 when unknown / null). */
static float gen_full(const GenPriv* p, int vi, int inverted)
{
    if (vi < 0 || !p->val_ok[vi]) return 0.0f;
    s32 lo, hi;
    gen_range(&p->desc.values[vi], &lo, &hi);
    s32 x = p->val[vi];
    if (x < lo || x > hi) return 0.0f;
    double f = ((double)x - (double)lo) / ((double)hi - (double)lo);
    return (float)(inverted ? 1.0 - f : f);
}

/* -1..1 -> 0..255, centre 128 (-1 -> 0, +1 -> 255) */
static u8 gen_n_to_u8(float n)
{
    float f = n >= 0.0f ? 128.0f + floorf(n * 127.0f + 0.5f)
                        : 128.0f - floorf(-n * 128.0f + 0.5f);
    int v = (int)f;
    return (u8)(v < 0 ? 0 : v > 255 ? 255 : v);
}

/* 0..1 -> 0..255 */
static int gen_u8_level(float f)
{
    float r = floorf(f * 255.0f + 0.5f);
    int v = (int)r;
    return v < 0 ? 0 : v > 255 ? 255 : v;
}

/* Hat n as GH_* bits. Eight positions clockwise from north; a four-position
 * hat counts in 90-degree steps; a nine-value hat (0..8) whose last value is
 * "centred" is accepted as well. */
static int gen_hat_bits(const GenPriv* p, int n)
{
    static const u8 dir8[8] = { GH_UP, GH_UP | GH_RIGHT, GH_RIGHT, GH_DOWN | GH_RIGHT,
                                GH_DOWN, GH_DOWN | GH_LEFT, GH_LEFT, GH_UP | GH_LEFT };
    if (n < 0 || n >= p->nhats) return 0;
    int vi = p->hat_val[n];
    if (vi < 0 || !p->val_ok[vi]) return 0;
    const GenValue* v = &p->desc.values[vi];
    s32 lo = v->lmin, hi = v->lmax, x = p->val[vi];
    if (hi < lo) { lo = 0; hi = v->bits >= 1 && v->bits <= 8 ? (1 << v->bits) - 1 : 7; }
    if (x < lo || x > hi) return 0;
    int count = hi - lo + 1, idx = x - lo;
    if (count == 4) return dir8[idx * 2];
    if (count == 8 || count == 9) return idx < 8 ? dir8[idx] : 0;
    return 0;
}

static int gen_button(const GenPriv* p, int n)
{
    if (n < 1 || n > GEN_MAX_BUTTONS) return 0;
    return (p->btn[(n - 1) >> 5] >> ((n - 1) & 31)) & 1;
}

static int gen_src_level(const GenPriv* p, const GenSrc* s)
{
    switch (s->kind) {
    case GS_BUTTON:  return gen_button(p, s->index) ? 255 : 0;
    case GS_HAT:     return (gen_hat_bits(p, s->index) & s->mode) ? 255 : 0;
    case GS_DPADBTN: return (p->special & s->mode) ? 255 : 0;
    case GS_HOME:    return (p->special & GEN_SP_HOME) ? 255 : 0;
    case GS_AXIS: {
        int vi = s->index < GEN_MAX_AXES ? p->slot_val[s->index] : -1;
        if (vi < 0 || !p->val_ok[vi]) return 0;
        if (p->rest_guard) {
            u8 need = s->mode == GA_FULL ? GEN_REST_MIN : s->mode == GA_INV ? GEN_REST_MAX : GEN_REST_MID;
            if (!(p->rest[vi] & need)) return 0;
        }
        if (s->mode == GA_FULL) return gen_u8_level(gen_full(p, vi, 0));
        if (s->mode == GA_INV)  return gen_u8_level(gen_full(p, vi, 1));
        float n = gen_centered(p, vi);
        if (s->mode == GA_POS) return n > 0.0f ? gen_u8_level(n) : 0;
        return n < 0.0f ? gen_u8_level(-n) : 0;                 /* GA_NEG */
    }
    default:
        return 0;
    }
}

static float gen_src_stick(const GenPriv* p, const GenSrc* s)
{
    if (s->kind != GS_AXIS || s->index >= GEN_MAX_AXES) return 0.0f;
    int vi = p->slot_val[s->index];
    if (p->rest_guard && vi >= 0 && !(p->rest[vi] & GEN_REST_MID)) return 0.0f;
    float n = gen_centered(p, vi);
    return s->mode == GA_INV ? -n : n;
}

static void gen_eval(const GenPriv* p, PadHostPortState* st)
{
    int lvl[GT_PS + 1];
    u16 buttons = 0;
    for (int t = 0; t <= GT_PS; t++) {
        int best = 0;
        for (int k = 0; k < p->map.t[t].n; k++) {
            int v = gen_src_level(p, &p->map.t[t].s[k]);
            if (v > best) best = v;
        }
        lvl[t] = best;
        if (t < 16 && best >= GEN_DIGITAL_THRESHOLD) buttons |= (u16)(1u << t);
    }
    u8 stick[4];
    for (int t = GT_LX; t <= GT_RY; t++) {
        float best = 0.0f;
        for (int k = 0; k < p->map.t[t].n; k++) {
            float n = gen_src_stick(p, &p->map.t[t].s[k]);
            if (fabsf(n) > fabsf(best)) best = n;
        }
        stick[t - GT_LX] = gen_n_to_u8(best);
    }
    st->buttons = buttons;
    st->ps = lvl[GT_PS] >= GEN_DIGITAL_THRESHOLD ? 1 : 0;
    st->lx = stick[0]; st->ly = stick[1]; st->rx = stick[2]; st->ry = stick[3];
    static const u8 press_target[PADHOST_PRESS_COUNT] = {
        GT_RIGHT, GT_LEFT, GT_UP, GT_DOWN, GT_TRIANGLE, GT_CIRCLE,
        GT_CROSS, GT_SQUARE, GT_L1, GT_R1, GT_L2, GT_R2 };
    for (int i = 0; i < PADHOST_PRESS_COUNT; i++) st->press[i] = (u8)lvl[press_target[i]];
}

/* ---------------------------------------------------------------------------
 * The log: the device, and its active mapping written as an input.ini line.
 * -----------------------------------------------------------------------*/

static void gen_src_str(const GenSrc* s, char* out, size_t n)
{
    static const char* dirs[9] = { "", "up", "right", "", "down", "", "", "", "left" };
    static const char* amode[4] = { "", "~", "+", "-" };
    switch (s->kind) {
    case GS_BUTTON:  snprintf(out, n, "b%u", s->index); break;
    case GS_AXIS:    snprintf(out, n, "a%u%s", s->index, amode[s->mode & 3]); break;
    case GS_HAT:     snprintf(out, n, "h%u.%s", s->index, s->mode <= 8 ? dirs[s->mode] : "?"); break;
    case GS_DPADBTN: snprintf(out, n, "dpad.%s", s->mode <= 8 ? dirs[s->mode] : "?"); break;
    case GS_HOME:    snprintf(out, n, "home"); break;
    default:         snprintf(out, n, "none"); break;
    }
}

static void gen_map_str(const GenMap* m, char* out, size_t n)
{
    static const int order[] = { GT_CROSS, GT_CIRCLE, GT_SQUARE, GT_TRIANGLE, GT_L1, GT_R1, GT_L2, GT_R2,
                                 GT_L3, GT_R3, GT_START, GT_SELECT, GT_PS, GT_UP, GT_DOWN, GT_LEFT, GT_RIGHT,
                                 GT_LX, GT_LY, GT_RX, GT_RY };
    out[0] = 0;
    /* a plain hat d-pad prints as Dpad=hN */
    int dpad_hat = -1;
    {
        const GenBind *u = &m->t[GT_UP], *r = &m->t[GT_RIGHT], *d = &m->t[GT_DOWN], *l = &m->t[GT_LEFT];
        if (u->n == 1 && r->n == 1 && d->n == 1 && l->n == 1 && u->s[0].kind == GS_HAT &&
            r->s[0].kind == GS_HAT && d->s[0].kind == GS_HAT && l->s[0].kind == GS_HAT &&
            u->s[0].index == r->s[0].index && u->s[0].index == d->s[0].index && u->s[0].index == l->s[0].index &&
            u->s[0].mode == GH_UP && r->s[0].mode == GH_RIGHT && d->s[0].mode == GH_DOWN && l->s[0].mode == GH_LEFT)
            dpad_hat = u->s[0].index;
    }
    for (size_t i = 0; i < sizeof order / sizeof order[0]; i++) {
        int t = order[i];
        if (dpad_hat >= 0 && (t == GT_UP || t == GT_DOWN || t == GT_LEFT || t == GT_RIGHT)) {
            if (t == GT_UP) {
                size_t used = strlen(out);
                snprintf(out + used, n - used, "%sDpad=h%d", used ? " " : "", dpad_hat);
            }
            continue;
        }
        const GenBind* b = &m->t[t];
        if (!b->n) continue;
        size_t used = strlen(out);
        snprintf(out + used, n - used, "%s%s=", used ? " " : "", gen_target_name(t));
        for (int k = 0; k < b->n; k++) {
            char s[24];
            gen_src_str(&b->s[k], s, sizeof s);
            used = strlen(out);
            snprintf(out + used, n - used, "%s%s", k ? "/" : "", s);
        }
    }
}

static void gen_log(const PadHostDevice* d, const GenPriv* p, const char* note)
{
    char axes[256];
    axes[0] = 0;
    for (int s = 0; s < GEN_MAX_AXES; s++) {
        int vi = p->slot_val[s];
        if (vi < 0) continue;
        const GenValue* v = &p->desc.values[vi];
        s32 lo, hi;
        gen_range(v, &lo, &hi);
        size_t used = strlen(axes);
        snprintf(axes + used, sizeof axes - used, "%sa%d=%s(%ld..%ld)", used ? " " : "", s,
                 gen_axis_usage_name(v), (long)lo, (long)hi);
    }
    int hid_extra = gen_has_button_usage(p, GEN_PAGE_GD, GEN_GD_DPAD_UP) ||
                    gen_has_button_usage(p, GEN_PAGE_GD, GEN_GD_MENU) ||
                    gen_has_button_usage(p, GEN_PAGE_CONSUMER, GEN_CONS_AC_HOME);
    const char* nm = d->name[0] ? d->name : p->name[0] ? p->name : "HID gamepad";
    padhost_logf("generic %04X:%04X \"%s\": %s%s%d hat(s), %d button(s)%s", d->vid, d->pid, nm,
                 axes, axes[0] ? ", " : "", p->nhats, p->nbuttons, hid_extra ? " + HID d-pad/home usages" : "");
    char map[640];
    gen_map_str(&p->map, map, sizeof map);
    padhost_logf("  map.%04X:%04X = %s%s", d->vid, d->pid, map, note);
}

/* ---------------------------------------------------------------------------
 * Driver
 * -----------------------------------------------------------------------*/

/* XInput devices carry "IG_" in their HID path (wired, wireless receiver and
 * Bluetooth via xinputhid alike); the pad host reads those through XInput. */
static int gen_path_is_xinput(const char* path)
{
    if (!path) return 0;
    for (const char* s = path; s[0] && s[1] && s[2]; s++)
        if ((s[0] == 'I' || s[0] == 'i') && (s[1] == 'G' || s[1] == 'g') && s[2] == '_') return 1;
    return 0;
}

static int gen_match(const PadHostDevice* d)
{
    if (d->usage_page != GEN_PAGE_GD) return 0;
    if (d->usage != 0x04 && d->usage != 0x05 && d->usage != 0x08) return 0;
    if (gen_path_is_xinput(d->path)) return 0;
    if (d->vid == 0x045E && d->usage == 0x05) return 0;     /* Xbox pads: XInput's */
    const char* line = gen_cfg_line(d->vid, d->pid);
    if (line) {
        GenOverride o;
        char err[8];
        memset(&o, 0, sizeof o);
        gcfg_parse_device(&o, line, err, sizeof err);
        if (o.ignore) return 0;
    }
    /* Multi-axis: 3D mice, motion platforms, button boxes -- not a pad
     * unless the user maps it. */
    if (d->usage == 0x08 && !line) return 0;
    return 1;           /* lowest claim: any specific driver wins */
}

static int gen_open(PadHostDevice* d)
{
    GenPriv* p = gen_priv(d);
    memset(p, 0, sizeof *p);
    if (s_gen_ops->describe(d, &p->desc, p->name, (int)sizeof p->name) != 0) {
        padhost_logf("generic %04X:%04X: cannot read its report descriptor", d->vid, d->pid);
        return -1;
    }
    if (!d->name[0] && p->name[0]) snprintf(d->name, sizeof d->name, "%s", p->name);
    gen_classify(p);
    if (p->nbuttons < 2 || (p->nslots < 2 && p->nhats == 0)) {
        padhost_logf("generic %04X:%04X \"%s\": %d axes, %d hat(s), %d button(s): not a usable gamepad",
                     d->vid, d->pid, d->name, p->nslots, p->nhats, p->nbuttons);
        return PADHOST_OPEN_DECLINED;
    }
    p->rest_guard = d->usage != 0x05;
    gen_default_map(p, &p->map);

    const char* note = "";
    const char* line = gen_cfg_line(d->vid, d->pid);
    if (line) {
        GenOverride o;
        char err[160];
        memset(&o, 0, sizeof o);
        err[0] = 0;
        int bad = gcfg_parse_device(&o, line, err, sizeof err);
        if (bad)
            padhost_logf("map.%04X:%04X: %s%s", d->vid, d->pid, err,
                         bad > 1 ? " (and more; those items skipped)" : " (item skipped)");
        for (int t = 0; t < GT_COUNT; t++)
            if (o.set[t]) p->map.t[t] = o.bind[t];
        p->overridden = 1;
        note = "  (from the config)";
        for (int t = 0; t < GT_COUNT; t++)
            for (int k = 0; k < p->map.t[t].n; k++) {
                const GenSrc* s = &p->map.t[t].s[k];
                int missing = (s->kind == GS_AXIS && p->slot_val[s->index] < 0) ||
                              (s->kind == GS_HAT && s->index >= p->nhats) ||
                              (s->kind == GS_BUTTON && s->index > p->nbuttons);
                if (missing) {
                    char ss[24];
                    gen_src_str(s, ss, sizeof ss);
                    padhost_logf("map.%04X:%04X: %s=%s, which this device does not have",
                                 d->vid, d->pid, gen_target_name(t), ss);
                }
            }
    }
    gen_log(d, p, note);
    return 0;
}

static int gen_parse(PadHostDevice* d, const unsigned char* rep, int len, PadHostPortState* st)
{
    GenPriv* p = gen_priv(d);
    unsigned char tmp[1024];
    if (len <= 0) return 0;
    /* HidP wants the whole report as the descriptor sizes it */
    if (d->in_len > len && d->in_len <= (int)sizeof tmp) {
        memcpy(tmp, rep, (size_t)len);
        memset(tmp + len, 0, (size_t)(d->in_len - len));
        rep = tmp;
        len = d->in_len;
    }
    u8 rid = p->has_ids ? rep[0] : 0;
    int touched = 0;

    for (int i = 0; i < p->desc.nvalues; i++) {
        const GenValue* v = &p->desc.values[i];
        if (v->report_id != rid) continue;
        u32 raw;
        if (s_gen_ops->get_value(d, v, rep, len, &raw) != 0) continue;
        p->val[i] = gen_value_from_raw(v, raw);
        p->val_ok[i] = 1;
        touched = 1;
        if (p->rest_guard && p->rest[i] != (GEN_REST_MID | GEN_REST_MIN | GEN_REST_MAX)) {
            s32 lo, hi, x = p->val[i];
            gen_range(v, &lo, &hi);
            if (x < lo || x > hi) {
                p->rest[i] = GEN_REST_MID | GEN_REST_MIN | GEN_REST_MAX;     /* null state: at rest */
            } else {
                double f = ((double)x - (double)lo) / ((double)hi - (double)lo);
                if (f >= 0.375 && f <= 0.625) p->rest[i] |= GEN_REST_MID;
                if (f <= 0.25) p->rest[i] |= GEN_REST_MIN;
                if (f >= 0.75) p->rest[i] |= GEN_REST_MAX;
            }
        }
    }

    /* Buttons of a page are cleared and re-set from each report that carries
     * that page, so buttons in another report keep their state. */
    static const u16 pages[3] = { GEN_PAGE_BUTTON, GEN_PAGE_GD, GEN_PAGE_CONSUMER };
    for (int pi = 0; pi < 3; pi++) {
        int in_report = 0;
        for (int i = 0; i < p->desc.nbr; i++) {
            const GenBtnRange* r = &p->desc.br[i];
            if (r->page != pages[pi] || r->report_id != rid) continue;
            in_report = 1;
            if (pages[pi] == GEN_PAGE_BUTTON) {
                for (unsigned u = r->umin ? r->umin : 1; u <= r->umax && u <= GEN_MAX_BUTTONS; u++)
                    p->btn[(u - 1) >> 5] &= ~(1u << ((u - 1) & 31));
            } else if (pages[pi] == GEN_PAGE_GD) {
                if (r->umin <= GEN_GD_DPAD_UP + 3 && r->umax >= GEN_GD_DPAD_UP)
                    p->special &= (u8)~(GEN_SP_UP | GEN_SP_RIGHT | GEN_SP_DOWN | GEN_SP_LEFT);
                if (r->umin <= GEN_GD_MENU && r->umax >= GEN_GD_MENU) p->special &= (u8)~GEN_SP_HOME;
            } else {
                p->special &= (u8)~GEN_SP_HOME;
            }
        }
        if (!in_report) continue;
        u16 us[GEN_MAX_BUTTONS + 16];
        int n = s_gen_ops->get_usages(d, pages[pi], rep, len, us, (int)(sizeof us / sizeof us[0]));
        touched = 1;
        for (int i = 0; i < n; i++) {
            u16 u = us[i];
            if (pages[pi] == GEN_PAGE_BUTTON) {
                if (u >= 1 && u <= GEN_MAX_BUTTONS) p->btn[(u - 1) >> 5] |= 1u << ((u - 1) & 31);
            } else if (pages[pi] == GEN_PAGE_GD) {
                if (u == GEN_GD_DPAD_UP)          p->special |= GEN_SP_UP;
                else if (u == GEN_GD_DPAD_UP + 1) p->special |= GEN_SP_DOWN;
                else if (u == GEN_GD_DPAD_UP + 2) p->special |= GEN_SP_RIGHT;
                else if (u == GEN_GD_DPAD_UP + 3) p->special |= GEN_SP_LEFT;
                else if (u == GEN_GD_MENU)        p->special |= GEN_SP_HOME;
            } else if (u == GEN_CONS_AC_HOME) {
                p->special |= GEN_SP_HOME;
            }
        }
    }
    if (!touched) return 0;

    gen_eval(p, st);
    st->connected = 1;
    st->kind = PADHOST_KIND_GENERIC;
    st->bus = d->bus;
    st->vid = d->vid;
    st->pid = d->pid;
    st->has_pressure = 0;
    st->has_motion = 0;
    st->sensor_x = PADHOST_SENSOR_NEUTRAL_X; st->sensor_y = PADHOST_SENSOR_NEUTRAL_Y;
    st->sensor_z = PADHOST_SENSOR_NEUTRAL_Z; st->sensor_g = PADHOST_SENSOR_NEUTRAL_G;
    st->battery = 255;
    return 1;
}

/* No rumble or LEDs over plain HID: nothing to send, nothing to release. */
static int gen_build_output(PadHostDevice* d, u8 small_motor, u8 large_motor, int port,
                            unsigned char* out, int cap)
{
    (void)d; (void)small_motor; (void)large_motor; (void)port; (void)out; (void)cap;
    return 0;
}

static void gen_close(PadHostDevice* d) { (void)d; }

const PadHostDriver padhost_drv_generic = {
    "generic HID", PADHOST_KIND_GENERIC,
    gen_match, gen_open, gen_parse, gen_build_output, gen_close,
};

#else  /* HID access is Windows-only here (the SDL2 backend serves other hosts) */
typedef int pad_hid_generic_windows_only;   /* ISO C: a translation unit declares something */
#endif /* _WIN32 */
