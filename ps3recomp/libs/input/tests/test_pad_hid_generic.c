/*
 * ps3recomp - tests for the generic HID gamepad driver (pad_hid_generic.c)
 *
 * Windows only (the driver is). From external/ps3recomp:
 *   clang-cl /nologo /std:c17 -D_CRT_SECURE_NO_WARNINGS -I include -I libs\input
 *            libs\input\tests\test_pad_hid_generic.c /Fe:test_pad_hid_generic.exe && test_pad_hid_generic.exe
 *
 * The driver source is included directly and its HidP layer (GenHidOps) is
 * swapped for a fake caps table, so classification, the default layout,
 * normalisation, report-ID routing and the map.VID:PID lines are tested
 * without a device; padhost_config_get / padhost_logf are stand-ins with the
 * pad host's documented behaviour. Covers: DS4-style and Xbox-DirectInput-
 * style layouts, signed / unsigned / broken / null-state axes, 8-, 4- and
 * 9-value hats, buttons and axes in different reports, HID d-pad and home
 * usages, a second X/Y pair, simulation pedals, the mapping-line syntax and
 * its errors, the logged mapping parsing back to itself, match() (XInput
 * paths, Xbox pads, non-gamepads, "ignore", Multi-axis only when mapped) and
 * open(); on Joystick-class devices, axes that rest at one end (wheel pedals,
 * a throttle) holding nothing down, and no Slider on a stick.
 */
#if defined(_WIN32)

#include "../pad_hid_generic.c"

#include <stdarg.h>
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
    do { g_checks++;                                                           \
         if (strcmp((got), (want))) { printf("FAIL %s:%d\n   got  \"%s\"\n   want \"%s\"\n", \
                                             __FILE__, __LINE__, (got), (want)); \
                                      g_fail++; } } while (0)

/* ---- the pad host's side ------------------------------------------------- */

/* padhost_config_get: keys compared ignoring case, spaces, '_', '-', '.',
 * with an optional controller(s)/gamepad(s) prefix, as pad_host_win.c does. */
static struct { char key[64]; char val[256]; } g_cfg[16];
static int g_ncfg;

static void host_key(const char* in, char* out, size_t n)
{
    char k[96];
    size_t o = 0;
    for (; *in && o + 1 < sizeof k; in++) {
        char c = *in;
        if (c == ' ' || c == '\t' || c == '_' || c == '-' || c == '.') continue;
        k[o++] = (char)tolower((unsigned char)c);
    }
    k[o] = 0;
    static const char* pre[] = { "controllers", "controller", "gamepads", "gamepad" };
    for (int i = 0; i < 4; i++) {
        size_t l = strlen(pre[i]);
        if (!strncmp(k, pre[i], l) && k[l]) { snprintf(out, n, "%s", k + l); return; }
    }
    snprintf(out, n, "%s", k);
}

static void cfg_set(const char* key, const char* val)
{
    snprintf(g_cfg[g_ncfg].key, sizeof g_cfg[g_ncfg].key, "%s", key);
    host_key(key, g_cfg[g_ncfg].key, sizeof g_cfg[g_ncfg].key);
    snprintf(g_cfg[g_ncfg].val, sizeof g_cfg[g_ncfg].val, "%s", val);
    g_ncfg++;
}

static void cfg_clear(void) { g_ncfg = 0; }

const char* padhost_config_get(const char* key)
{
    char k[64];
    host_key(key, k, sizeof k);
    for (int i = g_ncfg - 1; i >= 0; i--)
        if (!strcmp(g_cfg[i].key, k)) return g_cfg[i].val;
    return NULL;
}

static char g_last_log[1024];
void padhost_logf(const char* fmt, ...)
{
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(g_last_log, sizeof g_last_log, fmt, ap);
    va_end(ap);
    printf("[padhost] %s\n", g_last_log);
}

/* ---- fake HidP layer ----------------------------------------------------- */

static GenDesc g_desc;
static u32     g_raw[GEN_MAX_VALUES];
static u16     g_down[3][64];           /* per page: button, GD, consumer */
static int     g_ndown[3];
static int     g_describe_rc;

static int page_slot(u16 page) { return page == GEN_PAGE_BUTTON ? 0 : page == GEN_PAGE_GD ? 1 : 2; }

static int desc_has_ids(void)
{
    for (int i = 0; i < g_desc.nvalues; i++) if (g_desc.values[i].report_id) return 1;
    for (int i = 0; i < g_desc.nbr; i++) if (g_desc.br[i].report_id) return 1;
    return 0;
}

static int fake_describe(PadHostDevice* d, GenDesc* g, char* name, int cap)
{
    (void)d;
    *g = g_desc;
    snprintf(name, (size_t)cap, "Fake Pad");
    return g_describe_rc;
}

static int fake_get_value(PadHostDevice* d, const GenValue* v, const unsigned char* rep, int len, u32* raw)
{
    (void)d; (void)len;
    for (int i = 0; i < g_desc.nvalues; i++) {
        const GenValue* f = &g_desc.values[i];
        if (f->page != v->page || f->usage != v->usage || f->link != v->link || f->report_id != v->report_id) continue;
        if (desc_has_ids() && rep[0] != f->report_id) return 1;
        *raw = g_raw[i];
        return 0;
    }
    return -1;
}

static int fake_get_usages(PadHostDevice* d, u16 page, const unsigned char* rep, int len, u16* usages, int cap)
{
    (void)d; (void)len;
    int found = 0;
    for (int i = 0; i < g_desc.nbr; i++)
        if (g_desc.br[i].page == page && (!desc_has_ids() || g_desc.br[i].report_id == rep[0])) found = 1;
    if (!found) return -1;
    int s = page_slot(page), k = 0;
    for (int i = 0; i < g_ndown[s] && k < cap; i++) usages[k++] = g_down[s][i];
    return k;
}

static const GenHidOps fake_ops = { fake_describe, fake_get_value, fake_get_usages };

static void desc_reset(void)
{
    memset(&g_desc, 0, sizeof g_desc);
    memset(g_raw, 0, sizeof g_raw);
    memset(g_ndown, 0, sizeof g_ndown);
    g_describe_rc = 0;
}

static int add_value(u16 page, u16 usage, u8 rid, u8 bits, s32 lmin, s32 lmax, int has_null, u16 link)
{
    GenValue* v = &g_desc.values[g_desc.nvalues];
    v->page = page; v->usage = usage; v->report_id = rid; v->bits = bits;
    v->lmin = lmin; v->lmax = lmax; v->has_null = (u8)has_null; v->link = link;
    return g_desc.nvalues++;
}

static void add_buttons(u16 page, u16 umin, u16 umax, u8 rid)
{
    GenBtnRange* r = &g_desc.br[g_desc.nbr++];
    r->page = page; r->umin = umin; r->umax = umax; r->report_id = rid;
}

static void set_raw(u16 page, u16 usage, u32 raw)
{
    for (int i = 0; i < g_desc.nvalues; i++)
        if (g_desc.values[i].page == page && g_desc.values[i].usage == usage) { g_raw[i] = raw; return; }
}

static void press(u16 page, const u16* list, int n)
{
    int s = page_slot(page);
    g_ndown[s] = n;
    for (int i = 0; i < n; i++) g_down[s][i] = list[i];
}

static void dev_init(PadHostDevice* d, u16 vid, u16 pid)
{
    memset(d, 0, sizeof *d);
    d->vid = vid; d->pid = pid;
    d->usage_page = 1; d->usage = 5;
    d->in_len = 16;
    d->bus = PADHOST_BUS_USB;
    d->path = "\\\\?\\hid#vid_0001&pid_0002#7&123&0&0000#{4d1e55b2-f16f-11cf-88cb-001111000030}";
    d->port = -1;
}

static int parse_id(PadHostDevice* d, u8 rid, PadHostPortState* st)
{
    u8 rep[16];
    memset(rep, 0, sizeof rep);
    rep[0] = rid;
    return padhost_drv_generic.parse(d, rep, 4, st);   /* short: padded to in_len */
}

static void map_of(PadHostDevice* d, char* out, size_t n) { gen_map_str(&gen_priv(d)->map, out, n); }


/* ---- tests --------------------------------------------------------------- */

/* A DualShock 4 / DualSense in plain HID mode. */
static void make_ds4(void)
{
    desc_reset();
    add_value(GEN_PAGE_GD, 0x30, 0, 8, 0, 255, 0, 0);
    add_value(GEN_PAGE_GD, 0x31, 0, 8, 0, 255, 0, 0);
    add_value(GEN_PAGE_GD, 0x32, 0, 8, 0, 255, 0, 0);
    add_value(GEN_PAGE_GD, 0x35, 0, 8, 0, 255, 0, 0);
    add_value(GEN_PAGE_GD, 0x33, 0, 8, 0, 255, 0, 0);
    add_value(GEN_PAGE_GD, 0x34, 0, 8, 0, 255, 0, 0);
    add_value(GEN_PAGE_GD, 0x39, 0, 4, 0, 7, 1, 0);
    add_buttons(GEN_PAGE_BUTTON, 1, 14, 0);
}

static void test_ds4_layout(void)
{
    PadHostDevice d;
    PadHostPortState st;
    make_ds4();
    dev_init(&d, 0x054C, 0x05C4);
    CHECK_EQ(padhost_drv_generic.open(&d), 0);
    GenPriv* p = gen_priv(&d);
    CHECK_EQ(p->nslots, 6);
    CHECK_EQ(p->nhats, 1);
    CHECK_EQ(p->nbuttons, 14);
    CHECK_EQ(p->has_ids, 0);
    char m[640];
    map_of(&d, m, sizeof m);
    CHECK_STR(m, "Cross=b2 Circle=b3 Square=b1 Triangle=b4 L1=b5 R1=b6 L2=a3/b7 R2=a4/b8 L3=b11 R3=b12 "
                 "Start=b10 Select=b9 PS=b13 Dpad=h0 LX=a0 LY=a1 RX=a2 RY=a5");

    /* before any report: at rest */
    memset(&st, 0, sizeof st);
    set_raw(GEN_PAGE_GD, 0x30, 128); set_raw(GEN_PAGE_GD, 0x31, 127);
    set_raw(GEN_PAGE_GD, 0x32, 128); set_raw(GEN_PAGE_GD, 0x35, 128);
    set_raw(GEN_PAGE_GD, 0x33, 0);   set_raw(GEN_PAGE_GD, 0x34, 0);
    set_raw(GEN_PAGE_GD, 0x39, 8);              /* null: centred */
    press(GEN_PAGE_BUTTON, NULL, 0);
    CHECK_EQ(parse_id(&d, 0, &st), 1);
    CHECK_EQ(st.connected, 1);
    CHECK_EQ(st.kind, PADHOST_KIND_GENERIC);
    CHECK_EQ(st.vid, 0x054C);
    CHECK_EQ(st.buttons, 0);
    CHECK_EQ(st.lx, 128); CHECK_EQ(st.ly, 128); CHECK_EQ(st.rx, 128); CHECK_EQ(st.ry, 128);
    for (int i = 0; i < 12; i++) CHECK_EQ(st.press[i], 0);
    CHECK_EQ(st.has_motion, 0); CHECK_EQ(st.has_pressure, 0);
    CHECK_EQ(st.sensor_y, 399); CHECK_EQ(st.battery, 255);
    CHECK_EQ(st.seq, 0);                        /* the pad host's to bump */

    set_raw(GEN_PAGE_GD, 0x30, 0);   set_raw(GEN_PAGE_GD, 0x31, 255);
    set_raw(GEN_PAGE_GD, 0x32, 255); set_raw(GEN_PAGE_GD, 0x35, 0);
    set_raw(GEN_PAGE_GD, 0x33, 30);  set_raw(GEN_PAGE_GD, 0x34, 255);
    set_raw(GEN_PAGE_GD, 0x39, 1);              /* up-right */
    { u16 b[] = { 2, 13, 6 }; press(GEN_PAGE_BUTTON, b, 3); }
    parse_id(&d, 0, &st);
    CHECK_EQ(st.lx, 0); CHECK_EQ(st.ly, 255); CHECK_EQ(st.rx, 255); CHECK_EQ(st.ry, 0);
    CHECK_EQ(st.buttons, CELL_PAD_CTRL_CROSS | CELL_PAD_CTRL_R1 | CELL_PAD_CTRL_R2 |
                         CELL_PAD_CTRL_UP | CELL_PAD_CTRL_RIGHT);
    CHECK_EQ(st.ps, 1);
    CHECK_EQ(st.press[10], 30);                 /* L2 below the threshold: value, no bit */
    CHECK_EQ(st.press[11], 255);
    CHECK_EQ(st.press[6], 255);                 /* cross */
    CHECK_EQ(st.press[0], 255);                 /* right */
    CHECK_EQ(st.press[2], 255);                 /* up */
    CHECK_EQ(st.press[3], 0);

    set_raw(GEN_PAGE_GD, 0x33, 41);             /* just past it */
    set_raw(GEN_PAGE_GD, 0x39, 4);
    press(GEN_PAGE_BUTTON, NULL, 0);
    parse_id(&d, 0, &st);
    CHECK_EQ(st.buttons, CELL_PAD_CTRL_L2 | CELL_PAD_CTRL_R2 | CELL_PAD_CTRL_DOWN);
    CHECK_EQ(st.ps, 0);
    set_raw(GEN_PAGE_GD, 0x39, 7);
    parse_id(&d, 0, &st);
    CHECK_EQ(st.buttons & 0xF0, CELL_PAD_CTRL_UP | CELL_PAD_CTRL_LEFT);

    /* intermediate stick values */
    set_raw(GEN_PAGE_GD, 0x30, 64); set_raw(GEN_PAGE_GD, 0x31, 192);
    parse_id(&d, 0, &st);
    CHECK_EQ(st.lx, 64); CHECK_EQ(st.ly, 192);
    set_raw(GEN_PAGE_GD, 0x30, 126); set_raw(GEN_PAGE_GD, 0x31, 129);
    parse_id(&d, 0, &st);
    CHECK_EQ(st.lx, 126); CHECK_EQ(st.ly, 129);   /* identity off-centre */
    set_raw(GEN_PAGE_GD, 0x30, 127);
    parse_id(&d, 0, &st);
    CHECK_EQ(st.lx, 128);                       /* 127 and 128 are both the centre */
}

static void test_xbox_dinput_layout(void)
{
    PadHostDevice d;
    PadHostPortState st;
    desc_reset();
    add_value(GEN_PAGE_GD, 0x30, 0, 16, 0, 65535, 0, 0);
    add_value(GEN_PAGE_GD, 0x31, 0, 16, 0, 65535, 0, 0);
    add_value(GEN_PAGE_GD, 0x33, 0, 16, 0, 65535, 0, 0);
    add_value(GEN_PAGE_GD, 0x34, 0, 16, 0, 65535, 0, 0);
    add_value(GEN_PAGE_GD, 0x32, 0, 16, 0, 65535, 0, 0);
    add_value(GEN_PAGE_GD, 0x39, 0, 4, 1, 8, 1, 0);    /* 1..8, 0 = centred */
    add_buttons(GEN_PAGE_BUTTON, 1, 10, 0);
    dev_init(&d, 0x1234, 0x5678);
    CHECK_EQ(padhost_drv_generic.open(&d), 0);
    char m[640];
    map_of(&d, m, sizeof m);
    CHECK_STR(m, "Cross=b2 Circle=b3 Square=b1 Triangle=b4 L1=b5 R1=b6 L2=a2+/b7 R2=a2-/b8 "
                 "Start=b10 Select=b9 Dpad=h0 LX=a0 LY=a1 RX=a3 RY=a4");
    memset(&st, 0, sizeof st);
    set_raw(GEN_PAGE_GD, 0x30, 32767); set_raw(GEN_PAGE_GD, 0x31, 32768);
    set_raw(GEN_PAGE_GD, 0x33, 65535); set_raw(GEN_PAGE_GD, 0x34, 0);
    set_raw(GEN_PAGE_GD, 0x32, 65535);          /* LT fully: Z up */
    set_raw(GEN_PAGE_GD, 0x39, 0);
    parse_id(&d, 0, &st);
    CHECK_EQ(st.lx, 128); CHECK_EQ(st.ly, 128); CHECK_EQ(st.rx, 255); CHECK_EQ(st.ry, 0);
    CHECK_EQ(st.press[10], 255); CHECK_EQ(st.press[11], 0);
    CHECK_EQ(st.buttons, CELL_PAD_CTRL_L2);
    set_raw(GEN_PAGE_GD, 0x32, 0);              /* RT fully */
    set_raw(GEN_PAGE_GD, 0x39, 3);              /* 1..8: 3 = right */
    parse_id(&d, 0, &st);
    CHECK_EQ(st.press[10], 0); CHECK_EQ(st.press[11], 255);
    CHECK_EQ(st.buttons, CELL_PAD_CTRL_R2 | CELL_PAD_CTRL_RIGHT);
    set_raw(GEN_PAGE_GD, 0x32, 32767);          /* both released */
    parse_id(&d, 0, &st);
    CHECK_EQ(st.press[10], 0); CHECK_EQ(st.press[11], 0);
    set_raw(GEN_PAGE_GD, 0x32, 32767 + 16384);  /* LT half */
    parse_id(&d, 0, &st);
    CHECK(st.press[10] >= 126 && st.press[10] <= 129);
}

static void test_axis_normalisation(void)
{
    PadHostDevice d;
    PadHostPortState st;
    desc_reset();
    add_value(GEN_PAGE_GD, 0x30, 0, 16, -32768, 32767, 0, 0);   /* signed */
    add_value(GEN_PAGE_GD, 0x31, 0, 16, 0, -1, 0, 0);           /* 0xFFFF written without its sign byte */
    add_value(GEN_PAGE_GD, 0x32, 0, 8, 1, 255, 1, 0);           /* null state at 0 */
    add_value(GEN_PAGE_GD, 0x35, 0, 12, 0, 4095, 0, 0);
    add_value(GEN_PAGE_GD, 0x39, 0, 4, 0, 3, 1, 0);             /* 4-position hat */
    add_buttons(GEN_PAGE_BUTTON, 1, 4, 0);
    dev_init(&d, 1, 2);
    CHECK_EQ(padhost_drv_generic.open(&d), 0);
    memset(&st, 0, sizeof st);
    set_raw(GEN_PAGE_GD, 0x30, 0x8000);         /* -32768 */
    set_raw(GEN_PAGE_GD, 0x31, 0xFFFF);
    set_raw(GEN_PAGE_GD, 0x32, 0);              /* null */
    set_raw(GEN_PAGE_GD, 0x35, 2047);
    set_raw(GEN_PAGE_GD, 0x39, 1);              /* east */
    parse_id(&d, 0, &st);
    CHECK_EQ(st.lx, 0); CHECK_EQ(st.ly, 255); CHECK_EQ(st.rx, 128); CHECK_EQ(st.ry, 128);
    CHECK_EQ(st.buttons, CELL_PAD_CTRL_RIGHT);
    set_raw(GEN_PAGE_GD, 0x30, 0x7FFF);
    set_raw(GEN_PAGE_GD, 0x31, 0x8000);
    set_raw(GEN_PAGE_GD, 0x32, 255);
    set_raw(GEN_PAGE_GD, 0x35, 0);
    set_raw(GEN_PAGE_GD, 0x39, 2);              /* south */
    parse_id(&d, 0, &st);
    CHECK_EQ(st.lx, 255); CHECK_EQ(st.ly, 128); CHECK_EQ(st.rx, 255); CHECK_EQ(st.ry, 0);
    CHECK_EQ(st.buttons, CELL_PAD_CTRL_DOWN);
    set_raw(GEN_PAGE_GD, 0x30, 0xFFFF);         /* -1: centred */
    set_raw(GEN_PAGE_GD, 0x32, 1);
    set_raw(GEN_PAGE_GD, 0x35, 2048);
    set_raw(GEN_PAGE_GD, 0x39, 15);             /* null */
    parse_id(&d, 0, &st);
    CHECK_EQ(st.lx, 128); CHECK_EQ(st.rx, 0); CHECK_EQ(st.ry, 128);
    CHECK_EQ(st.buttons, 0);

    /* nine-value hat (0..8, 8 = centred, no null flag) */
    desc_reset();
    add_value(GEN_PAGE_GD, 0x30, 0, 8, 0, 255, 0, 0);
    add_value(GEN_PAGE_GD, 0x31, 0, 8, 0, 255, 0, 0);
    add_value(GEN_PAGE_GD, 0x39, 0, 4, 0, 8, 0, 0);
    add_buttons(GEN_PAGE_BUTTON, 1, 12, 0);
    dev_init(&d, 1, 3);
    padhost_drv_generic.open(&d);
    set_raw(GEN_PAGE_GD, 0x39, 8);
    parse_id(&d, 0, &st);
    CHECK_EQ(st.buttons & 0xF0, 0);
    set_raw(GEN_PAGE_GD, 0x39, 6);
    parse_id(&d, 0, &st);
    CHECK_EQ(st.buttons & 0xF0, CELL_PAD_CTRL_LEFT);

    /* helpers directly */
    GenValue v = { GEN_PAGE_GD, 0x30, 0, 0, 8, 0, -128, 127 };
    CHECK_EQ(gen_value_from_raw(&v, 0x80), -128);
    CHECK_EQ(gen_value_from_raw(&v, 0x7F), 127);
    CHECK_EQ(gen_value_from_raw(&v, 0xFF), -1);
    CHECK_EQ(gen_n_to_u8(0.0f), 128);
    CHECK_EQ(gen_n_to_u8(1.0f), 255);
    CHECK_EQ(gen_n_to_u8(-1.0f), 0);
    CHECK_EQ(gen_n_to_u8(0.5f), 192);
    CHECK_EQ(gen_n_to_u8(-0.5f), 64);
}

static void test_report_ids(void)
{
    PadHostDevice d;
    PadHostPortState st;
    desc_reset();
    add_value(GEN_PAGE_GD, 0x30, 1, 8, 0, 255, 0, 0);
    add_value(GEN_PAGE_GD, 0x31, 1, 8, 0, 255, 0, 0);
    add_value(GEN_PAGE_GD, 0x39, 1, 4, 0, 7, 1, 0);
    add_buttons(GEN_PAGE_BUTTON, 1, 8, 2);
    dev_init(&d, 2, 2);
    padhost_drv_generic.open(&d);
    CHECK_EQ(gen_priv(&d)->has_ids, 1);
    memset(&st, 0, sizeof st);
    set_raw(GEN_PAGE_GD, 0x30, 255); set_raw(GEN_PAGE_GD, 0x31, 128); set_raw(GEN_PAGE_GD, 0x39, 0);
    { u16 b[] = { 2 }; press(GEN_PAGE_BUTTON, b, 1); }
    CHECK_EQ(parse_id(&d, 1, &st), 1);
    CHECK_EQ(st.lx, 255);
    CHECK_EQ(st.buttons, CELL_PAD_CTRL_UP);     /* report 1 has no buttons: none yet */
    CHECK_EQ(parse_id(&d, 2, &st), 1);
    CHECK_EQ(st.lx, 255);                       /* kept from report 1 */
    CHECK_EQ(st.buttons, CELL_PAD_CTRL_UP | CELL_PAD_CTRL_CROSS);
    set_raw(GEN_PAGE_GD, 0x30, 0);
    CHECK_EQ(parse_id(&d, 1, &st), 1);
    CHECK_EQ(st.lx, 0);
    CHECK_EQ(st.buttons, CELL_PAD_CTRL_UP | CELL_PAD_CTRL_CROSS);   /* buttons kept */
    press(GEN_PAGE_BUTTON, NULL, 0);
    parse_id(&d, 2, &st);
    CHECK_EQ(st.buttons, CELL_PAD_CTRL_UP);     /* released */
    CHECK_EQ(parse_id(&d, 3, &st), 0);          /* a report we know nothing in */
}

static void test_special_usages(void)
{
    PadHostDevice d;
    PadHostPortState st;
    desc_reset();
    add_value(GEN_PAGE_GD, 0x30, 0, 8, 0, 255, 0, 0);
    add_value(GEN_PAGE_GD, 0x31, 0, 8, 0, 255, 0, 0);
    add_value(GEN_PAGE_GD, 0x30, 0, 8, 0, 255, 0, 2);   /* a second X/Y pair, another collection */
    add_value(GEN_PAGE_GD, 0x31, 0, 8, 0, 255, 0, 2);
    add_value(GEN_PAGE_SIM, 0xC5, 0, 8, 0, 255, 0, 0);  /* brake */
    add_value(GEN_PAGE_SIM, 0xC4, 0, 8, 0, 255, 0, 0);  /* accelerator */
    add_buttons(GEN_PAGE_BUTTON, 1, 8, 0);
    add_buttons(GEN_PAGE_GD, 0x90, 0x93, 0);
    add_buttons(GEN_PAGE_CONSUMER, 0x223, 0x224, 0);
    dev_init(&d, 3, 3);
    padhost_drv_generic.open(&d);
    GenPriv* p = gen_priv(&d);
    CHECK_EQ(p->dup_x, 9); CHECK_EQ(p->dup_y, 10);
    CHECK_EQ(p->brake, 11); CHECK_EQ(p->accel, 12);
    char m[640];
    map_of(&d, m, sizeof m);
    CHECK_STR(m, "Cross=b2 Circle=b3 Square=b1 Triangle=b4 L1=b5 R1=b6 L2=a11/b7 R2=a12/b8 PS=home "
                 "Up=dpad.up Down=dpad.down Left=dpad.left Right=dpad.right LX=a0 LY=a1 RX=a9 RY=a10");
    memset(&st, 0, sizeof st);
    for (int i = 0; i < 6; i++) g_raw[i] = 128;
    g_raw[2] = 255;                              /* second X */
    g_raw[4] = 0; g_raw[5] = 255;
    { u16 g[] = { 0x93, 0x90 }; press(GEN_PAGE_GD, g, 2); }
    { u16 c[] = { 0x223 }; press(GEN_PAGE_CONSUMER, c, 1); }
    parse_id(&d, 0, &st);
    CHECK_EQ(st.rx, 255);
    CHECK_EQ(st.press[11], 255); CHECK_EQ(st.press[10], 0);
    CHECK_EQ(st.buttons, CELL_PAD_CTRL_R2 | CELL_PAD_CTRL_UP | CELL_PAD_CTRL_LEFT);
    CHECK_EQ(st.ps, 1);
    press(GEN_PAGE_GD, NULL, 0);
    press(GEN_PAGE_CONSUMER, NULL, 0);
    parse_id(&d, 0, &st);
    CHECK_EQ(st.buttons, CELL_PAD_CTRL_R2);
    CHECK_EQ(st.ps, 0);
}

static void test_config(void)
{
    GenOverride o;
    char err[160];
    memset(&o, 0, sizeof o);
    int bad = gcfg_parse_device(&o, "Triangle=b1 Circle=b2 Cross=b3 Square=b4 RX=a3~ RY=a2, L2=b7/a4+ R2=a4- "
                                    "Up=h0.up Dpad=h1 PS=none Select=b9/home L1=b5/dpad.left", err, sizeof err);
    CHECK_EQ(bad, 0);
    CHECK(!o.ignore);
    CHECK(o.set[GT_TRIANGLE] && o.bind[GT_TRIANGLE].n == 1 && o.bind[GT_TRIANGLE].s[0].kind == GS_BUTTON &&
          o.bind[GT_TRIANGLE].s[0].index == 1);
    CHECK(o.bind[GT_RX].s[0].kind == GS_AXIS && o.bind[GT_RX].s[0].index == 3 && o.bind[GT_RX].s[0].mode == GA_INV);
    CHECK(o.bind[GT_RY].s[0].index == 2 && o.bind[GT_RY].s[0].mode == GA_FULL);
    CHECK_EQ(o.bind[GT_L2].n, 2);
    CHECK(o.bind[GT_L2].s[1].kind == GS_AXIS && o.bind[GT_L2].s[1].mode == GA_POS);
    CHECK(o.bind[GT_R2].s[0].kind == GS_AXIS && o.bind[GT_R2].s[0].index == 4 && o.bind[GT_R2].s[0].mode == GA_NEG);
    CHECK(o.bind[GT_UP].s[0].kind == GS_HAT && o.bind[GT_UP].s[0].index == 1);   /* Dpad=h1 came later */
    CHECK(o.bind[GT_LEFT].s[0].mode == GH_LEFT);
    CHECK(o.set[GT_PS] && o.bind[GT_PS].n == 0);
    CHECK(o.bind[GT_SELECT].n == 2 && o.bind[GT_SELECT].s[1].kind == GS_HOME);
    CHECK(o.bind[GT_L1].n == 2 && o.bind[GT_L1].s[1].kind == GS_DPADBTN && o.bind[GT_L1].s[1].mode == GH_LEFT);
    CHECK(!o.set[GT_START]);

    /* bad items are skipped, good ones kept; the first is described */
    memset(&o, 0, sizeof o);
    err[0] = 0;
    bad = gcfg_parse_device(&o, "Cross=b1 Foo=b2 LX=a0+ Dpad=b1 Square=h0 Circle=b0 Triangle=a16 junk", err, sizeof err);
    CHECK_EQ(bad, 7);
    CHECK_STR(err, "unknown target \"Foo\"");
    CHECK(o.set[GT_CROSS] && !o.set[GT_LX] && !o.set[GT_SQUARE] && !o.set[GT_CIRCLE] && !o.set[GT_TRIANGLE] && !o.set[GT_UP]);
    memset(&o, 0, sizeof o);
    bad = gcfg_parse_device(&o, "LX=a0+", err, sizeof err);
    CHECK_STR(err, "LX: source \"a0+\" does not fit this target");
    memset(&o, 0, sizeof o);
    CHECK_EQ(gcfg_parse_device(&o, " Ignore ", err, sizeof err), 0);
    CHECK(o.ignore);
    memset(&o, 0, sizeof o);
    CHECK_EQ(gcfg_parse_device(&o, "Dpad=none", err, sizeof err), 0);
    CHECK(o.set[GT_UP] && o.set[GT_DOWN] && o.bind[GT_UP].n == 0);

    /* sources, one at a time */
    GenSrc src;
    CHECK_EQ(gcfg_parse_src("b12", GT_CROSS, &src), 1);
    CHECK_EQ(gcfg_parse_src("B128", GT_CROSS, &src), 1);
    CHECK_EQ(gcfg_parse_src("b129", GT_CROSS, &src), 0);
    CHECK_EQ(gcfg_parse_src("a15", GT_LX, &src), 1);
    CHECK_EQ(gcfg_parse_src("a16", GT_LX, &src), 0);
    CHECK_EQ(gcfg_parse_src("a2+", GT_LX, &src), -1);
    CHECK_EQ(gcfg_parse_src("a2-", GT_R2, &src), 1);
    CHECK_EQ(src.mode, GA_NEG);
    CHECK_EQ(gcfg_parse_src("a2~", GT_LY, &src), 1);
    CHECK_EQ(gcfg_parse_src("h0.up", GT_LX, &src), -1);
    CHECK_EQ(gcfg_parse_src("h0.1", GT_CROSS, &src), 1);
    CHECK_EQ(src.mode, GH_UP);
    CHECK_EQ(gcfg_parse_src("h0.sideways", GT_CROSS, &src), 0);
    CHECK_EQ(gcfg_parse_src("h0", GT_DPAD, &src), 1);
    CHECK_EQ(gcfg_parse_src("h4", GT_DPAD, &src), 0);
    CHECK_EQ(gcfg_parse_src("x1", GT_CROSS, &src), 0);
    CHECK_EQ(gcfg_parse_src("none", GT_RX, &src), 1);
    CHECK_EQ(src.kind, GS_NONE);
    CHECK_EQ(gen_target_from_name("dpad_up"), GT_UP);
    CHECK_EQ(gen_target_from_name("Right X"), GT_RX);
    CHECK_EQ(gen_target_from_name("Jump"), -1);

    /* the line is found under map.VID:PID, or generic.VID:PID, however written */
    cfg_clear();
    cfg_set("Map.0079:0006", "Cross=b3");
    cfg_set("gamepad_generic.1234:abcd", "Cross=b4");
    CHECK(gen_cfg_line(0x0079, 0x0006) != NULL);
    CHECK(gen_cfg_line(0x1234, 0xABCD) != NULL);
    CHECK(gen_cfg_line(0x0079, 0x0007) == NULL);
    cfg_clear();
}

static void test_override_applied_and_roundtrip(void)
{
    PadHostDevice d;
    PadHostPortState st;
    /* round trip: the printed default mapping parses back to the same map */
    make_ds4();
    dev_init(&d, 0x0F0D, 0x00C1);
    cfg_clear();
    padhost_drv_generic.open(&d);
    CHECK(strstr(g_last_log, "map.0F0D:00C1 = Cross=b2 ") == g_last_log + 2);   /* logged as a config line */
    char m[640], err[160];
    map_of(&d, m, sizeof m);
    GenOverride o;
    memset(&o, 0, sizeof o);
    CHECK_EQ(gcfg_parse_device(&o, m, err, sizeof err), 0);
    GenMap back;
    memset(&back, 0, sizeof back);
    for (int t = 0; t < GT_COUNT; t++) if (o.set[t]) back.t[t] = o.bind[t];
    CHECK(!memcmp(&back, &gen_priv(&d)->map, sizeof back));

    /* a map line changes what open() builds */
    cfg_clear();
    cfg_set("map.0F0D:00C1", "Cross=b3 Circle=b2 LX=a0~ R2=a5+ Dpad=none");
    padhost_drv_generic.open(&d);
    CHECK_EQ(gen_priv(&d)->overridden, 1);
    memset(&st, 0, sizeof st);
    for (int i = 0; i < g_desc.nvalues; i++) g_raw[i] = 128;
    set_raw(GEN_PAGE_GD, 0x33, 0); set_raw(GEN_PAGE_GD, 0x34, 0);   /* triggers released */
    set_raw(GEN_PAGE_GD, 0x30, 255);
    set_raw(GEN_PAGE_GD, 0x35, 255);            /* Rz: still RY, and now R2 too */
    set_raw(GEN_PAGE_GD, 0x39, 0);
    { u16 b[] = { 3 }; press(GEN_PAGE_BUTTON, b, 1); }
    parse_id(&d, 0, &st);
    CHECK_EQ(st.lx, 0);                         /* inverted */
    CHECK_EQ(st.ry, 255);
    CHECK_EQ(st.buttons, CELL_PAD_CTRL_CROSS | CELL_PAD_CTRL_R2);   /* hat up ignored */
    CHECK_EQ(st.press[11], 255);

    /* a source the device lacks is reported, and reads as released */
    cfg_clear();
    cfg_set("map.0F0D:00C1", "Cross=b30 L2=a7");
    padhost_drv_generic.open(&d);
    press(GEN_PAGE_BUTTON, NULL, 0);
    parse_id(&d, 0, &st);
    CHECK_EQ(st.buttons & (CELL_PAD_CTRL_CROSS | CELL_PAD_CTRL_L2), 0);
    cfg_clear();
}

static void test_match_and_open(void)
{
    PadHostDevice d;
    cfg_clear();
    cfg_set("map.0810:0001", "ignore");
    cfg_set("generic.0810:0002", "Cross=b1, ignore");
    dev_init(&d, 0x0079, 0x0006);
    CHECK_EQ(padhost_drv_generic.match(&d), 1);
    d.usage = 4;
    CHECK_EQ(padhost_drv_generic.match(&d), 1);
    d.usage = 8;                                /* Multi-axis (a 3D mouse): only with a map line */
    CHECK_EQ(padhost_drv_generic.match(&d), 0);
    cfg_set("map.0079:0006", "LX=a0 LY=a1");
    CHECK_EQ(padhost_drv_generic.match(&d), 1);
    cfg_set("map.0079:0006", "ignore");
    CHECK_EQ(padhost_drv_generic.match(&d), 0);
    d.usage = 2;                                /* a mouse */
    CHECK_EQ(padhost_drv_generic.match(&d), 0);
    d.usage = 5; d.usage_page = 0x0C;           /* consumer control */
    CHECK_EQ(padhost_drv_generic.match(&d), 0);
    dev_init(&d, 0x045E, 0x02FD);               /* Xbox One S over Bluetooth */
    CHECK_EQ(padhost_drv_generic.match(&d), 0);
    d.usage = 4;                                /* a Microsoft joystick that is not an Xbox pad */
    CHECK_EQ(padhost_drv_generic.match(&d), 1);
    dev_init(&d, 0x046D, 0xC21D);
    d.path = "\\\\?\\HID#VID_046D&PID_C21D&IG_00#8&1f2a&0&0000#{4d1e55b2-f16f-11cf-88cb-001111000030}";
    CHECK_EQ(padhost_drv_generic.match(&d), 0); /* XInput-served */
    d.path = "\\\\?\\hid#vid_046d&pid_c21d&ig_00#x";
    CHECK_EQ(padhost_drv_generic.match(&d), 0);
    d.path = NULL;
    CHECK_EQ(padhost_drv_generic.match(&d), 1);
    dev_init(&d, 0x0810, 0x0001);
    CHECK_EQ(padhost_drv_generic.match(&d), 0); /* ignored in input.ini */
    dev_init(&d, 0x0810, 0x0002);
    CHECK_EQ(padhost_drv_generic.match(&d), 0);

    /* open() refuses what is not a gamepad */
    desc_reset();
    add_value(GEN_PAGE_GD, 0x30, 0, 8, 0, 255, 0, 0);
    add_value(GEN_PAGE_GD, 0x31, 0, 8, 0, 255, 0, 0);
    add_buttons(GEN_PAGE_BUTTON, 1, 1, 0);
    dev_init(&d, 9, 9);
    CHECK_EQ(padhost_drv_generic.open(&d), PADHOST_OPEN_DECLINED);   /* listed as not used, never retried */
    desc_reset();
    add_value(GEN_PAGE_GD, 0x39, 0, 4, 0, 7, 1, 0);     /* hat + buttons: an arcade stick */
    add_buttons(GEN_PAGE_BUTTON, 1, 8, 0);
    CHECK_EQ(padhost_drv_generic.open(&d), 0);
    g_describe_rc = -1;
    CHECK(padhost_drv_generic.open(&d) != 0);
    CHECK(padhost_drv_generic.open(&d) != PADHOST_OPEN_DECLINED);    /* unreadable: a failure, retried */
    g_describe_rc = 0;
    u8 out[64];
    CHECK_EQ(padhost_drv_generic.build_output(&d, 1, 255, 0, out, sizeof out), 0);   /* no rumble or LEDs */
    padhost_drv_generic.close(&d);
    CHECK_EQ(padhost_drv_generic.kind, PADHOST_KIND_GENERIC);
    /* the product name the host found is kept; the descriptor's is a fallback */
    desc_reset();
    add_value(GEN_PAGE_GD, 0x39, 0, 4, 0, 7, 1, 0);
    add_buttons(GEN_PAGE_BUTTON, 1, 8, 0);
    dev_init(&d, 9, 9);
    snprintf(d.name, sizeof d.name, "Arcade Stick");
    padhost_drv_generic.open(&d);
    CHECK_STR(d.name, "Arcade Stick");
    dev_init(&d, 9, 9);
    padhost_drv_generic.open(&d);
    CHECK_STR(d.name, "Fake Pad");
    cfg_clear();
}

/* Joystick-class devices: an axis counts once it has been seen at rest. */
static void test_rest_guard(void)
{
    PadHostDevice d;
    PadHostPortState st;
    char m[640];
    cfg_clear();

    /* A wheel with its pedals on Generic Desktop Y / Rz, released = maximum. */
    desc_reset();
    add_value(GEN_PAGE_GD, 0x30, 0, 16, 0, 65535, 0, 0);   /* wheel */
    add_value(GEN_PAGE_GD, 0x31, 0, 8, 0, 255, 0, 0);      /* accelerator */
    add_value(GEN_PAGE_GD, 0x35, 0, 8, 0, 255, 0, 0);      /* brake */
    add_value(GEN_PAGE_GD, 0x39, 0, 4, 0, 7, 1, 0);
    add_buttons(GEN_PAGE_BUTTON, 1, 12, 0);
    dev_init(&d, 0x046D, 0xC24F);
    d.usage = 4;
    CHECK_EQ(padhost_drv_generic.open(&d), 0);
    CHECK_EQ(gen_priv(&d)->rest_guard, 1);
    map_of(&d, m, sizeof m);
    CHECK_STR(m, "Cross=b2 Circle=b3 Square=b1 Triangle=b4 L1=b5 R1=b6 L2=b7 R2=b8 L3=b11 R3=b12 "
                 "Start=b10 Select=b9 Dpad=h0 LX=a0 LY=a1 RY=a5");
    set_raw(GEN_PAGE_GD, 0x30, 32768); set_raw(GEN_PAGE_GD, 0x31, 255); set_raw(GEN_PAGE_GD, 0x35, 255);
    set_raw(GEN_PAGE_GD, 0x39, 8);
    press(GEN_PAGE_BUTTON, NULL, 0);
    for (int i = 0; i < 3; i++) {
        CHECK_EQ(parse_id(&d, 0, &st), 1);
        CHECK_EQ(st.lx, 128); CHECK_EQ(st.ly, 128); CHECK_EQ(st.ry, 128);   /* pedals at rest: nothing held */
        CHECK_EQ(st.buttons, 0);
    }
    set_raw(GEN_PAGE_GD, 0x30, 0);              /* the wheel turns: live from the start */
    parse_id(&d, 0, &st);
    CHECK_EQ(st.lx, 0);
    set_raw(GEN_PAGE_GD, 0x31, 128);            /* a pedal pushed to the middle counts from then on */
    parse_id(&d, 0, &st);
    CHECK_EQ(st.ly, 128);
    set_raw(GEN_PAGE_GD, 0x31, 255);
    parse_id(&d, 0, &st);
    CHECK_EQ(st.ly, 255);
    CHECK_EQ(st.ry, 128);                       /* the brake still never has */

    /* The same pedals mapped as triggers, reversed (released = max = 0 % travel). */
    cfg_set("map.046D:C24F", "R2=a1~ L2=a5~ LY=none RY=none");
    dev_init(&d, 0x046D, 0xC24F);
    d.usage = 4;
    CHECK_EQ(padhost_drv_generic.open(&d), 0);
    set_raw(GEN_PAGE_GD, 0x31, 255); set_raw(GEN_PAGE_GD, 0x35, 255);
    parse_id(&d, 0, &st);
    CHECK_EQ(st.press[PADHOST_PRESS_L2], 0); CHECK_EQ(st.press[PADHOST_PRESS_R2], 0);
    set_raw(GEN_PAGE_GD, 0x31, 0);              /* floored */
    parse_id(&d, 0, &st);
    CHECK_EQ(st.press[PADHOST_PRESS_R2], 255);
    CHECK_EQ(st.buttons, CELL_PAD_CTRL_R2);
    cfg_clear();

    /* ... and a pedal that starts floored (held at plug-in) reads released until let go */
    cfg_set("map.046D:C24F", "R2=a1~ LY=none");
    dev_init(&d, 0x046D, 0xC24F);
    d.usage = 4;
    padhost_drv_generic.open(&d);
    set_raw(GEN_PAGE_GD, 0x31, 0);
    parse_id(&d, 0, &st);
    CHECK_EQ(st.press[PADHOST_PRESS_R2], 0);
    set_raw(GEN_PAGE_GD, 0x31, 250);
    parse_id(&d, 0, &st);
    set_raw(GEN_PAGE_GD, 0x31, 0);
    parse_id(&d, 0, &st);
    CHECK_EQ(st.press[PADHOST_PRESS_R2], 255);
    cfg_clear();

    /* A flight stick: X/Y, Rz twist, a Slider throttle -- the throttle feeds no stick. */
    desc_reset();
    add_value(GEN_PAGE_GD, 0x30, 0, 10, 0, 1023, 0, 0);
    add_value(GEN_PAGE_GD, 0x31, 0, 10, 0, 1023, 0, 0);
    add_value(GEN_PAGE_GD, 0x35, 0, 8, 0, 255, 0, 0);
    add_value(GEN_PAGE_GD, 0x36, 0, 8, 0, 255, 0, 0);
    add_value(GEN_PAGE_GD, 0x39, 0, 4, 0, 7, 1, 0);
    add_buttons(GEN_PAGE_BUTTON, 1, 12, 0);
    dev_init(&d, 0x044F, 0xB10A);
    d.usage = 4;
    CHECK_EQ(padhost_drv_generic.open(&d), 0);
    map_of(&d, m, sizeof m);
    CHECK_STR(m, "Cross=b2 Circle=b3 Square=b1 Triangle=b4 L1=b5 R1=b6 L2=b7 R2=b8 L3=b11 R3=b12 "
                 "Start=b10 Select=b9 Dpad=h0 LX=a0 LY=a1 RY=a5");
    set_raw(GEN_PAGE_GD, 0x30, 512); set_raw(GEN_PAGE_GD, 0x31, 511);
    set_raw(GEN_PAGE_GD, 0x35, 128); set_raw(GEN_PAGE_GD, 0x36, 255);   /* throttle at full */
    set_raw(GEN_PAGE_GD, 0x39, 8);
    parse_id(&d, 0, &st);
    CHECK_EQ(st.lx, 128); CHECK_EQ(st.ly, 128); CHECK_EQ(st.rx, 128); CHECK_EQ(st.ry, 128);

    /* A Joystick-class pad held over at plug-in: centre until it has been let go. */
    desc_reset();
    add_value(GEN_PAGE_GD, 0x30, 0, 8, 0, 255, 0, 0);
    add_value(GEN_PAGE_GD, 0x31, 0, 8, 0, 255, 0, 0);
    add_value(GEN_PAGE_GD, 0x32, 0, 8, 0, 255, 0, 0);
    add_value(GEN_PAGE_GD, 0x35, 0, 8, 0, 255, 0, 0);
    add_value(GEN_PAGE_GD, 0x39, 0, 4, 0, 7, 1, 0);
    add_buttons(GEN_PAGE_BUTTON, 1, 12, 0);
    dev_init(&d, 0x0079, 0x0006);
    d.usage = 4;
    padhost_drv_generic.open(&d);
    set_raw(GEN_PAGE_GD, 0x30, 0); set_raw(GEN_PAGE_GD, 0x31, 128);
    set_raw(GEN_PAGE_GD, 0x32, 128); set_raw(GEN_PAGE_GD, 0x35, 128);
    parse_id(&d, 0, &st);
    CHECK_EQ(st.lx, 128); CHECK_EQ(st.ly, 128);
    set_raw(GEN_PAGE_GD, 0x30, 128);
    parse_id(&d, 0, &st);
    set_raw(GEN_PAGE_GD, 0x30, 0);
    parse_id(&d, 0, &st);
    CHECK_EQ(st.lx, 0);
    /* a null (out of range) value counts as at rest */
    dev_init(&d, 0x0079, 0x0006);
    d.usage = 4;
    padhost_drv_generic.open(&d);
    set_raw(GEN_PAGE_GD, 0x30, 0);
    parse_id(&d, 0, &st);
    CHECK_EQ(st.lx, 128);
    gen_priv(&d)->rest[0] = 0;
    g_desc.values[0].lmin = 1;                  /* make 0 a null value for this device */
    gen_priv(&d)->desc.values[0].lmin = 1;
    parse_id(&d, 0, &st);
    set_raw(GEN_PAGE_GD, 0x30, 1);
    parse_id(&d, 0, &st);
    CHECK_EQ(st.lx, 0);
    /* the same pad as a Gamepad collection: no guard, a held stick reads at once */
    desc_reset();
    add_value(GEN_PAGE_GD, 0x30, 0, 8, 0, 255, 0, 0);
    add_value(GEN_PAGE_GD, 0x31, 0, 8, 0, 255, 0, 0);
    add_value(GEN_PAGE_GD, 0x39, 0, 4, 0, 7, 1, 0);
    add_buttons(GEN_PAGE_BUTTON, 1, 12, 0);
    dev_init(&d, 0x0079, 0x0006);
    padhost_drv_generic.open(&d);
    CHECK_EQ(gen_priv(&d)->rest_guard, 0);
    set_raw(GEN_PAGE_GD, 0x30, 0); set_raw(GEN_PAGE_GD, 0x31, 128);
    parse_id(&d, 0, &st);
    CHECK_EQ(st.lx, 0);
}

int main(void)
{
    s_gen_ops = &fake_ops;
    test_ds4_layout();
    test_xbox_dinput_layout();
    test_axis_normalisation();
    test_report_ids();
    test_special_usages();
    test_config();
    test_override_applied_and_roundtrip();
    test_match_and_open();
    test_rest_guard();
    printf("%s: %d checks, %d failed\n", g_fail ? "FAILED" : "OK", g_checks, g_fail);
    return g_fail ? 1 : 0;
}

#else

#include <stdio.h>
int main(void) { puts("test_pad_hid_generic: Windows only, skipped"); return 0; }

#endif
