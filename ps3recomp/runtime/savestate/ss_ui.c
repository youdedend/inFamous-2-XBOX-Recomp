/*
 * ps3recomp - save states: the user-facing side (see ss_ui.h)
 *
 * One mailbox carries a request from the window to the coordinator:
 * g_ss_ui_pending = (op << 8) | (slot + 1), set with a compare-exchange from
 * 0, so a second request while one waits is refused ("busy") instead of
 * replacing it. ss_ui_service (ss_frame_tick, frame-clock thread) empties it
 * and calls the engine, or the stub while there is none. s_inflight holds the
 * request the engine accepted until ss_ui_complete.
 */
#include "ss_ui.h"
#include "../platform/win32_compat.h"   /* Interlocked*, Sleep off Windows */

#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#ifndef _WIN32
#  include <strings.h>
#  define _stricmp strcasecmp
#endif
#include <sys/stat.h>
#include "../platform/if2_host_stat.h"
#ifdef _WIN32
#  include <windows.h>
#  define SS_UI_SEP '\\'
#else
#  include <limits.h>
#  include <unistd.h>
#  define SS_UI_SEP '/'
#endif

volatile long g_ss_ui_pending = 0;

static volatile long   s_inflight;          /* seq the engine is working on; 0 none */
static volatile long   s_inflight_op, s_inflight_slot;
static volatile long   s_seq;
static ss_ui_engine_fn s_engine;
static void*           s_engine_user;
static ss_ui_notice_fn s_sink;
static void*           s_sink_user;
static ss_ui_avail_fn  s_avail;
static void*           s_avail_user;

/* Resolve a configuration path without using the desktop full-path API in
 * AppContainer.  UWP gets the process directory through uwp_getcwd and keeps
 * the same absolute-path result as the desktop branch. */
static void ss_ui_absolute_path(const char* path, char* out, size_t cap)
{
    if (!out || !cap) return;
    if (!path || !*path) { out[0] = 0; return; }
#if defined(PS3RECOMP_UWP)
    char cwd[1024];
    const int absolute = path[0] == '\\' || path[0] == '/' ||
        (path[0] && path[1] == ':' && (path[2] == '\\' || path[2] == '/'));
    if (!absolute && uwp_getcwd(cwd, sizeof cwd)) {
        const size_t n = strlen(cwd);
        const char* sep = n && (cwd[n - 1] == '\\' || cwd[n - 1] == '/') ? "" : "\\";
        snprintf(out, cap, "%s%s%s", cwd, sep, path);
    } else {
        snprintf(out, cap, "%s", path);
    }
#elif defined(_WIN32)
    if (!GetFullPathNameA(path, (DWORD)cap, out, NULL)) snprintf(out, cap, "%s", path);
#else
    char cwd[PATH_MAX];
    if (path[0] != '/' && getcwd(cwd, sizeof cwd)) snprintf(out, cap, "%s/%s", cwd, path);
    else snprintf(out, cap, "%s", path);
#endif
}

/* ---------------------------------------------------------------------------
 * savestates.ini
 * -----------------------------------------------------------------------*/
#define SS_CFG_MAX 48
static struct { char name[32]; char value[200]; } s_cfgv[SS_CFG_MAX];
static int           s_ncfg;
static char          s_cfg_file[300];
static volatile long s_cfg_state;           /* 0 unread, 1 reading, 2 ready */

/* One "name = value" (a line, or one '|' item): the name lower case without
 * blanks, the value trimmed, a '#' comment after a blank cut off. Later
 * lines replace earlier ones. */
static void cfg_put(const char* s, size_t n)
{
    while (n && (*s == ' ' || *s == '\t')) { s++; n--; }
    if (!n || *s == '#' || *s == ';' || *s == '[') return;
    const char* eq = (const char*)memchr(s, '=', n);
    if (!eq) return;
    char name[32];
    size_t k = 0;
    for (const char* q = s; q < eq && k + 1 < sizeof name; q++)
        if (*q != ' ' && *q != '\t') name[k++] = (char)((*q >= 'A' && *q <= 'Z') ? *q + 32 : *q);
    name[k] = 0;
    if (!k) return;
    const char* v = eq + 1;
    const char* e = s + n;
    while (v < e && (*v == ' ' || *v == '\t')) v++;
    for (const char* q = v; q < e; q++)                    /* "value   # comment" */
        if (*q == '#' && (q == v || q[-1] == ' ' || q[-1] == '\t')) { e = q; break; }
    while (e > v && (e[-1] == ' ' || e[-1] == '\t' || e[-1] == '\r')) e--;
    int i = 0;
    while (i < s_ncfg && strcmp(s_cfgv[i].name, name)) i++;
    if (i == s_ncfg) {
        if (s_ncfg >= SS_CFG_MAX) return;
        s_ncfg++;
    }
    snprintf(s_cfgv[i].name, sizeof s_cfgv[i].name, "%s", name);
    snprintf(s_cfgv[i].value, sizeof s_cfgv[i].value, "%.*s", (int)(e - v), v);
}

void ss_ui_cfg_parse(const char* text, int pipe_sep)
{
    if (!text) return;
    if ((unsigned char)text[0] == 0xEF && (unsigned char)text[1] == 0xBB && (unsigned char)text[2] == 0xBF) text += 3;
    while (*text) {
        const char* e = text;
        while (*e && *e != '\n' && !(pipe_sep && *e == '|')) e++;
        cfg_put(text, (size_t)(e - text));
        text = *e ? e + 1 : e;
    }
}

static int cfg_read_file(const char* path)
{
    FILE* f = path && *path ? fopen(path, "rb") : NULL;
    if (!f) return 0;
    char* buf = (char*)malloc(65536);
    size_t n = buf ? fread(buf, 1, 65535, f) : 0;
    fclose(f);
    if (!buf) return 0;
    buf[n] = 0;
    ss_ui_cfg_parse(buf, 0);
    free(buf);
    ss_ui_absolute_path(path, s_cfg_file, sizeof s_cfg_file);
    return 1;
}

static void cfg_load(void)
{
    if (InterlockedCompareExchange(&s_cfg_state, 2, 2) == 2) return;
    if (InterlockedCompareExchange(&s_cfg_state, 1, 0) != 0) {
        while (InterlockedCompareExchange(&s_cfg_state, 2, 2) != 2) Sleep(1);
        return;
    }
    const char* e = getenv("SAVESTATES_CONFIG");
    int found = e && *e ? cfg_read_file(e) : 0;
    if (!found) found = cfg_read_file("savestates.ini");
#if defined(_WIN32) && !defined(PS3RECOMP_UWP)
    if (!found) found = cfg_read_file("config\\savestates.ini");
    char exe[MAX_PATH + 40];
    DWORD n = GetModuleFileNameA(NULL, exe, MAX_PATH);
    char* sl = (n && n < MAX_PATH) ? strrchr(exe, '\\') : NULL;
    if (!found && sl) {                                   /* next to the exe */
        snprintf(sl + 1, sizeof exe - (size_t)(sl + 1 - exe), "savestates.ini");
        found = cfg_read_file(exe);
    }
    if (!found && sl) {                                   /* <exe dir>\..\config */
        *sl = 0;
        char* up = strrchr(exe, '\\');
        if (up) {
            snprintf(up + 1, sizeof exe - (size_t)(up + 1 - exe), "config\\savestates.ini");
            found = cfg_read_file(exe);
        }
    }
#elif defined(PS3RECOMP_UWP)
    if (!found) found = cfg_read_file("config\\savestates.ini");
#else
    if (!found) found = cfg_read_file("config/savestates.ini");
#endif
    const char* o = getenv("SAVESTATES_CFG");
    if (o && *o) ss_ui_cfg_parse(o, 1);
    InterlockedExchange(&s_cfg_state, 2);
}

const char* ss_ui_cfg(const char* name)
{
    cfg_load();
    for (int i = 0; name && i < s_ncfg; i++)
        if (!strcmp(s_cfgv[i].name, name)) return s_cfgv[i].value;
    return NULL;
}

int ss_ui_cfg_int(const char* name, int dflt)
{
    const char* v = ss_ui_cfg(name);
    if (!v || !*v) return dflt;
    if (!_stricmp(v, "on") || !_stricmp(v, "yes") || !_stricmp(v, "true")) return 1;
    if (!_stricmp(v, "off") || !_stricmp(v, "no") || !_stricmp(v, "false")) return 0;
    char* end;
    const long x = strtol(v, &end, 0);
    return end != v ? (int)x : dflt;
}

double ss_ui_cfg_num(const char* name, double dflt)
{
    const char* v = ss_ui_cfg(name);
    if (!v || !*v) return dflt;
    char* end;
    const double x = strtod(v, &end);
    return end != v ? x : dflt;
}

const char* ss_ui_cfg_file(void) { cfg_load(); return s_cfg_file; }

int ss_ui_slot_count(void)
{
    const int n = ss_ui_cfg_int("slots", SS_UI_SLOTS);
    return n < 1 ? 1 : n > SS_UI_SLOTS ? SS_UI_SLOTS : n;
}

/* ---------------------------------------------------------------------------
 * Notices
 * -----------------------------------------------------------------------*/
void ss_ui_set_notice_sink(ss_ui_notice_fn fn, void* user)
{
    s_sink_user = user;
    s_sink = fn;
}

void ss_ui_notify(unsigned ms, const char* fmt, ...)
{
    char text[200];
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(text, sizeof text, fmt, ap);
    va_end(ap);
    printf("[ss-ui] notice: %s\n", text);
    fflush(stdout);
    ss_ui_notice_fn fn = s_sink;
    if (fn) fn(text, ms ? ms : 2500, s_sink_user);
}

/* ---------------------------------------------------------------------------
 * The folder and the slot files
 * -----------------------------------------------------------------------*/
static char          s_dir[300];
static volatile long s_dir_state;           /* 0 unresolved, 1 resolving, 2 ready */

/* s_dir = d made absolute, without a trailing separator (s_dir_state 1). */
static void dir_resolve(const char* d)
{
    ss_ui_absolute_path(d, s_dir, sizeof s_dir);
    size_t n = strlen(s_dir);
    while (n > 1 && (s_dir[n - 1] == '\\' || s_dir[n - 1] == '/') && !(n == 3 && s_dir[1] == ':'))
        s_dir[--n] = 0;
}

const char* ss_ui_dir(void)
{
    if (InterlockedCompareExchange(&s_dir_state, 2, 2) == 2) return s_dir;
    if (InterlockedCompareExchange(&s_dir_state, 1, 0) == 0) {
        const char* e = getenv("SS_DIR");
        dir_resolve((e && *e) ? e : "savestates");
        InterlockedExchange(&s_dir_state, 2);
        return s_dir;
    }
    while (InterlockedCompareExchange(&s_dir_state, 2, 2) != 2) Sleep(1);
    return s_dir;
}

void ss_ui_set_dir(const char* dir)
{
    if (!dir || !*dir) return;
    for (;;) {                                      /* take it from unresolved or ready */
        if (InterlockedCompareExchange(&s_dir_state, 1, 0) == 0) break;
        if (InterlockedCompareExchange(&s_dir_state, 1, 2) == 2) break;
        Sleep(1);
    }
    dir_resolve(dir);
    InterlockedExchange(&s_dir_state, 2);
}

static int is_dir(const char* p)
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

int ss_ui_ensure_dir(void)
{
    const char* d = ss_ui_dir();
    if (is_dir(d)) return 1;
    char p[sizeof s_dir];
    snprintf(p, sizeof p, "%s", d);
    for (size_t i = 1; ; i++) {                     /* every prefix, parents first */
        const char c = p[i];
        if (c != '\\' && c != '/' && c != 0) continue;
        p[i] = 0;
        if (!(i == 2 && p[1] == ':') && !is_dir(p)) {
#if defined(_WIN32) && !defined(PS3RECOMP_UWP)
            CreateDirectoryA(p, NULL);
#else
            mkdir(p, 0777);
#endif
        }
        p[i] = c;
        if (!c) break;
    }
    return is_dir(d);
}

int ss_ui_slot_path(int slot, const char* ext, char* buf, unsigned n)
{
    if (slot < 0 || slot > SS_UI_UNDO || !buf || !n) return 0;
    int w = slot == SS_UI_QUICK ? snprintf(buf, n, "%s%cquick%s", ss_ui_dir(), SS_UI_SEP, ext ? ext : "")
          : slot == SS_UI_UNDO  ? snprintf(buf, n, "%s%cundo%s", ss_ui_dir(), SS_UI_SEP, ext ? ext : "")
                                : snprintf(buf, n, "%s%cslot%d%s", ss_ui_dir(), SS_UI_SEP, slot, ext ? ext : "");
    return w > 0 && (unsigned)w < n;
}

static int file_time(const char* path, long long* t)
{
#if defined(_WIN32) && !defined(PS3RECOMP_UWP)
    struct _stat64 st;
    if (_stat64(path, &st) != 0) return 0;
#else
    IF2_STAT_T st;
    if (IF2_STAT(path, &st) != 0) return 0;
#endif
    if (t) *t = (long long)st.st_mtime;
    return 1;
}

/* Copy s into d (cap bytes): control characters become spaces, cut on a
 * UTF-8 character boundary. */
static void copy_clean(char* d, size_t cap, const char* s)
{
    size_t k = 0;
    for (; *s && k + 1 < cap; s++) d[k++] = ((unsigned char)*s < 0x20 || *s == 0x7F) ? ' ' : *s;
    if (((unsigned char)*s & 0xC0) == 0x80) {       /* cut inside a character: drop its start */
        while (k > 0 && ((unsigned char)d[k - 1] & 0xC0) == 0x80) k--;
        if (k > 0 && ((unsigned char)d[k - 1] & 0x80)) k--;
    }
    d[k] = 0;
    while (k > 0 && d[k - 1] == ' ') d[--k] = 0;
}

int ss_ui_parse_meta(const char* text, ss_meta_fields* out)
{
    memset(out, 0, sizeof *out);
    if (!text) return 0;
    if ((unsigned char)text[0] == 0xEF && (unsigned char)text[1] == 0xBB && (unsigned char)text[2] == 0xBF)
        text += 3;
    int known = 0, junk = 0;
    for (const char* p = text; *p; ) {
        const char* e = p;
        while (*e && *e != '\n') e++;
        char line[256];
        size_t n = (size_t)(e - p);
        if (n >= sizeof line) n = sizeof line - 1;
        memcpy(line, p, n);
        line[n] = 0;
        p = *e ? e + 1 : e;
        char* s = line;
        while (*s == ' ' || *s == '\t' || *s == '\r') s++;
        size_t l = strlen(s);
        while (l && (s[l - 1] == ' ' || s[l - 1] == '\t' || s[l - 1] == '\r')) s[--l] = 0;
        if (!*s || *s == '#') continue;             /* '#' starts a comment only at the line start */
        char* eq = strchr(s, '=');
        if (!eq) { junk++; continue; }
        *eq = 0;
        char name[24];
        size_t k = 0;
        for (const char* q = s; *q && k + 1 < sizeof name; q++)
            if (*q != ' ' && *q != '\t' && *q != '_' && *q != '-') name[k++] = (char)((*q >= 'A' && *q <= 'Z') ? *q + 32 : *q);
        name[k] = 0;
        char* v = eq + 1;
        while (*v == ' ' || *v == '\t') v++;
        if (!strcmp(name, "format")) { out->format = atoi(v); known++; }
        else if (!strcmp(name, "time")) {
            char* end;
            long long t = strtoll(v, &end, 10);
            if (end != v && t > 0) out->time = t;
            known++;
        }
        else if (!strcmp(name, "note")) copy_clean(out->note, sizeof out->note, v);
        else if (!strcmp(name, "data")) { copy_clean(out->data, sizeof out->data, v); known++; }
        /* slot and anything newer: informational */
    }
    return junk == 0 || known > 0;
}

static long days_civil(int y, int m, int d)   /* y full year, m 1..12 (H. Hinnant) */
{
    y -= m <= 2;
    const long era = (y >= 0 ? y : y - 399) / 400;
    const unsigned yoe = (unsigned)(y - era * 400);
    const unsigned doy = (153u * (unsigned)(m + (m > 2 ? -3 : 9)) + 2u) / 5u + (unsigned)d - 1u;
    const unsigned doe = yoe * 365u + yoe / 4u - yoe / 100u + doy;
    return era * 146097L + (long)doe;
}

void ss_ui_format_when(int y, int mon, int mday, int hour, int min,
                       int now_y, int now_mon, int now_mday, char* buf, unsigned n)
{
    const long d = days_civil(now_y + 1900, now_mon + 1, now_mday) - days_civil(y + 1900, mon + 1, mday);
    if (d == 0)      snprintf(buf, n, "today %02d:%02d", hour, min);
    else if (d == 1) snprintf(buf, n, "yesterday %02d:%02d", hour, min);
    else             snprintf(buf, n, "%04d-%02d-%02d %02d:%02d", y + 1900, mon + 1, mday, hour, min);
}

void ss_ui_format_label(ss_slot_info* in)
{
    char raw[240], name[24];
    if (in->slot == SS_UI_QUICK) snprintf(name, sizeof name, "Quick slot");
    else if (in->slot == SS_UI_UNDO) snprintf(name, sizeof name, "Undo last load");
    else snprintf(name, sizeof name, "Slot %d", in->slot);
    const char* why = in->reason[0] ? in->reason : in->damaged ? "damaged" : NULL;
    const char* when = (in->time && in->when[0]) ? in->when : NULL;
    if (in->used) {
        if (!when) when = "saved";
        if (in->note[0]) snprintf(raw, sizeof raw, "%s  -  %s  -  %s", name, when, in->note);
        else snprintf(raw, sizeof raw, "%s  -  %s", name, when);
        if (in->tag[0]) {
            const size_t u = strlen(raw);
            snprintf(raw + u, sizeof raw - u, "  (%s)", in->tag);
        }
    } else if (why) {
        if (when) snprintf(raw, sizeof raw, "%s  -  %s  -  (%s)", name, when, why);
        else snprintf(raw, sizeof raw, "%s  -  (%s)", name, why);
    } else {
        snprintf(raw, sizeof raw, "%s  -  (%s)", name, in->slot == SS_UI_UNDO ? "nothing to undo" : "empty");
    }
    size_t k = 0;                                   /* '&' would underline the next letter */
    for (const char* s = raw; *s && k + 2 < sizeof in->label; s++) {
        if (*s == '\t') { in->label[k++] = ' '; continue; }
        if (*s == '&') in->label[k++] = '&';
        in->label[k++] = *s;
    }
    in->label[k] = 0;
}

static void local_tm(long long t, struct tm* out)
{
    time_t tt = (time_t)t;
#ifdef _WIN32
    if (localtime_s(out, &tt) != 0) memset(out, 0, sizeof *out);
#else
    if (!localtime_r(&tt, out)) memset(out, 0, sizeof *out);
#endif
}

static ss_ui_slot_reader_fn s_reader;
static void*                s_reader_user;

void ss_ui_set_slot_reader(ss_ui_slot_reader_fn fn, void* user)
{
    s_reader_user = user;
    s_reader = fn;
}

/* <dir>\slotN.meta into used / damaged / time / note. */
static void read_meta_file(ss_slot_info* in)
{
    char path[320];
    if (!ss_ui_slot_path(in->slot, ".meta", path, sizeof path)) return;
    FILE* f = fopen(path, "rb");
    if (!f) return;                                 /* nothing there */
    char text[4096];
    size_t n = fread(text, 1, sizeof text - 1, f);
    fclose(f);
    text[n] = 0;
    ss_meta_fields m;
    if (!ss_ui_parse_meta(text, &m)) in->damaged = 1;
    in->time = m.time;
    if (!in->time) file_time(path, &in->time);
    if (!in->damaged && m.data[0]) {
        /* a plain file name in the same folder, nothing else */
        if (strpbrk(m.data, "\\/:") || !strcmp(m.data, "..")) in->damaged = 1;
        else {
            char dp[400];
            snprintf(dp, sizeof dp, "%s%c%s", ss_ui_dir(), SS_UI_SEP, m.data);
            if (!file_time(dp, NULL)) in->damaged = 1;
        }
    }
    in->used = !in->damaged;
    snprintf(in->note, sizeof in->note, "%s", m.note);
}

int ss_ui_slot_info(int slot, ss_slot_info* in)
{
    memset(in, 0, sizeof *in);
    in->slot = slot;
    if (slot < 0 || slot > SS_UI_UNDO) { snprintf(in->label, sizeof in->label, "?"); return 0; }
    ss_ui_slot_reader_fn rd = s_reader;
    if (rd) {
        rd(slot, in, s_reader_user);
        in->slot = slot;
        in->used = in->used ? 1 : 0;
        in->note[sizeof in->note - 1] = 0;
        in->reason[sizeof in->reason - 1] = 0;
        in->tag[sizeof in->tag - 1] = 0;
    } else {
        read_meta_file(in);
    }
    if (in->used) in->reason[0] = 0;
    else {
        in->tag[0] = 0;
        if (in->damaged && !in->reason[0]) snprintf(in->reason, sizeof in->reason, "damaged");
    }
    if (in->time) {
        struct tm a, b;
        local_tm(in->time, &a);
        local_tm((long long)time(NULL), &b);
        ss_ui_format_when(a.tm_year, a.tm_mon, a.tm_mday, a.tm_hour, a.tm_min,
                          b.tm_year, b.tm_mon, b.tm_mday, in->when, sizeof in->when);
    } else {
        in->when[0] = 0;
    }
    ss_ui_format_label(in);
    return in->used;
}

int ss_ui_write_meta(int slot, long long t, const char* note, const char* data_name)
{
    char path[320], tmp[340];
    if (!ss_ui_ensure_dir() || !ss_ui_slot_path(slot, ".meta", path, sizeof path)) return 0;
    snprintf(tmp, sizeof tmp, "%s.tmp", path);
    FILE* f = fopen(tmp, "wb");
    if (!f) return 0;
    char nb[48] = "", db[64] = "";
    if (note) copy_clean(nb, sizeof nb, note);
    if (data_name) copy_clean(db, sizeof db, data_name);
    int ok = fprintf(f, "# ps3recomp save state: written by the save-state engine after the state\n"
                        "# file, read by the window menu (runtime/savestate/ss_ui.h)\n"
                        "format = 1\nslot = %d\ntime = %lld\n", slot, t > 0 ? t : (long long)time(NULL)) > 0;
    if (ok && nb[0]) ok = fprintf(f, "note = %s\n", nb) > 0;
    if (ok && db[0]) ok = fprintf(f, "data = %s\n", db) > 0;
    ok = (fclose(f) == 0) && ok;
    if (!ok) { remove(tmp); return 0; }
#if defined(_WIN32) && !defined(PS3RECOMP_UWP)
    if (!MoveFileExA(tmp, path, MOVEFILE_REPLACE_EXISTING | MOVEFILE_WRITE_THROUGH)) { DeleteFileA(tmp); return 0; }
#else
    if (rename(tmp, path) != 0) { remove(tmp); return 0; }
#endif
    return 1;
}

/* ---------------------------------------------------------------------------
 * Requests
 * -----------------------------------------------------------------------*/
static void slot_names(int slot, char* lower, char* upper, size_t n)
{
    if (slot == SS_UI_QUICK) { snprintf(lower, n, "the quick slot"); snprintf(upper, n, "The quick slot"); }
    else if (slot == SS_UI_UNDO) { snprintf(lower, n, "the undo point"); snprintf(upper, n, "The undo point"); }
    else { snprintf(lower, n, "slot %d", slot); snprintf(upper, n, "Slot %d", slot); }
}

int ss_ui_busy(void)
{
    return g_ss_ui_pending != 0 || s_inflight != 0;
}

void ss_ui_set_availability(ss_ui_avail_fn fn, void* user)
{
    s_avail_user = user;
    s_avail = fn;
}

int ss_ui_available(int op, char* why, unsigned why_n)
{
    if (why && why_n) why[0] = 0;
    ss_ui_avail_fn fn = s_avail;
    if (!fn) return 1;
    char b[160];
    b[0] = 0;
    const int ok = fn(op, b, sizeof b, s_avail_user) ? 1 : 0;
    if (!ok && why && why_n) snprintf(why, why_n, "%s", b[0] ? b : "not available now");
    return ok;
}

/* slot is 0..SS_UI_SLOTS, or SS_UI_UNDO for a load (ss_ui_request_undo) */
static int request(int op, int slot)
{
    if (slot < 0 || slot > SS_UI_UNDO || (slot == SS_UI_UNDO && op != SS_UI_OP_LOAD)) return SS_UI_BAD_SLOT;
    const int undo = slot == SS_UI_UNDO;
    char lo[24], up[24];
    slot_names(slot, lo, up, sizeof lo);
    /* The engine's own rule first (design 3.2): the game not running yet,
     * save states off, another save or load still working. */
    if (s_engine && s_avail) {
        char why[160];
        if (!ss_ui_available(op, why, sizeof why)) {
            if (op == SS_UI_OP_SAVE) ss_ui_notify(3000, "Cannot save now: %s", why);
            else if (undo)           ss_ui_notify(3000, "Cannot undo the last load now: %s", why);
            else                     ss_ui_notify(3000, "Cannot load now: %s", why);
            return SS_UI_UNAVAILABLE;
        }
    }
    /* Without an engine the stub answers every request ("not available
     * yet"), so it is not refused here for an empty slot. */
    if (op == SS_UI_OP_LOAD && s_engine) {
        ss_slot_info in;
        ss_ui_slot_info(slot, &in);
        if (!in.used) {
            if (in.damaged && !strcmp(in.reason, "damaged"))
                ss_ui_notify(3000, "%s cannot be loaded: its files are damaged", up);
            else if (in.reason[0]) ss_ui_notify(3000, "%s cannot be loaded: %s", up, in.reason);
            else if (undo)         ss_ui_notify(2500, "There is no load to undo");
            else                   ss_ui_notify(2500, "%s is empty", up);
            return SS_UI_EMPTY;
        }
    }
    const long code = ((long)op << 8) | (long)(slot + 1);
    if (s_inflight || InterlockedCompareExchange(&g_ss_ui_pending, code, 0) != 0) {
        ss_ui_notify(2500, "Busy: a save state is still in progress");
        return SS_UI_BUSY;
    }
    printf("[ss-ui] %s %s requested: queued for the save-state coordinator\n",
           op == SS_UI_OP_SAVE ? "save to" : "load of", lo);
    fflush(stdout);
    return SS_UI_QUEUED;
}

int ss_ui_request_save(int slot) { return request(SS_UI_OP_SAVE, slot == SS_UI_UNDO ? -1 : slot); }
int ss_ui_request_load(int slot) { return request(SS_UI_OP_LOAD, slot == SS_UI_UNDO ? -1 : slot); }
int ss_ui_request_undo(void)     { return request(SS_UI_OP_LOAD, SS_UI_UNDO); }

void ss_ui_set_engine(ss_ui_engine_fn fn, void* user)
{
    s_engine_user = user;
    s_engine = fn;
}

void ss_ui_service(unsigned flip_count)
{
    if (!g_ss_ui_pending) return;
    /* One at a time. A request from another thread can land in the mailbox
     * while the last one is being handed over (after the exchange below,
     * before s_inflight is set): it waits there until the engine is done
     * with the one in flight, instead of being started on top of it. */
    if (s_inflight) return;
    const long code = InterlockedExchange(&g_ss_ui_pending, 0);
    if (!code) return;
    ss_ui_request r;
    memset(&r, 0, sizeof r);
    r.op   = (int)(code >> 8);
    r.slot = (int)(code & 0xFF) - 1;
    r.seq  = (unsigned)InterlockedIncrement(&s_seq);
    r.flip = flip_count;
    ss_ui_slot_path(r.slot, ".meta", r.meta_path, sizeof r.meta_path);
    ss_ui_slot_path(r.slot, ".state", r.data_path, sizeof r.data_path);
    char lo[24], up[24];
    slot_names(r.slot, lo, up, sizeof lo);
    const int save = r.op == SS_UI_OP_SAVE;
    ss_ui_engine_fn eng = s_engine;
    if (!eng) {
        printf("[ss-ui] %s %s at flip %u: this build has no save-state engine yet (milestones M4-M7)"
               " -- nothing %s\n", save ? "save to" : "load of", lo, flip_count, save ? "saved" : "loaded");
        ss_ui_notify(3000, "Save states are not available yet");
        return;
    }
    InterlockedExchange(&s_inflight_op, r.op);
    InterlockedExchange(&s_inflight_slot, r.slot);
    InterlockedExchange(&s_inflight, (long)r.seq);
    const int undo = r.slot == SS_UI_UNDO;
    if (save)      ss_ui_notify(10000, "Saving to %s...", lo);
    else if (undo) ss_ui_notify(10000, "Undoing the last load...");
    else           ss_ui_notify(10000, "Loading %s...", lo);
    char why[160];
    why[0] = 0;
    if (eng(&r, why, sizeof why, s_engine_user) != SS_UI_ENGINE_STARTED) {
        if (InterlockedCompareExchange(&s_inflight, 0, (long)r.seq) == (long)r.seq) {
            if (save)      ss_ui_notify(4000, "Cannot save to %s: %s", lo, why[0] ? why : "refused");
            else if (undo) ss_ui_notify(4000, "Cannot undo the last load: %s", why[0] ? why : "refused");
            else           ss_ui_notify(4000, "Cannot load %s: %s", lo, why[0] ? why : "refused");
        }
    }
}

void ss_ui_complete(unsigned seq, int ok, const char* msg) { ss_ui_complete_ms(seq, ok, msg, 0); }

void ss_ui_complete_ms(unsigned seq, int ok, const char* msg, unsigned ms)
{
    const int op = (int)s_inflight_op, slot = (int)s_inflight_slot;
    if (InterlockedCompareExchange(&s_inflight, 0, (long)seq) != (long)seq) {
        printf("[ss-ui] completion of request %u, which is not the one in progress: ignored\n", seq);
        fflush(stdout);
        return;
    }
    char lo[24], up[24];
    slot_names(slot, lo, up, sizeof lo);
    const int undo = slot == SS_UI_UNDO;
    if (ok) {
        if (!ms) ms = 2500;
        if (msg && *msg)         ss_ui_notify(ms, "%s", msg);
        else if (op == SS_UI_OP_SAVE) ss_ui_notify(ms, "Saved to %s", lo);
        else if (undo)           ss_ui_notify(ms, "Undid the last load");
        else                     ss_ui_notify(ms, "Loaded %s", lo);
    } else {
        if (!ms) ms = 5000;
        const char* m = msg && *msg ? msg : "unknown error";
        if (op == SS_UI_OP_SAVE) ss_ui_notify(ms, "Save to %s failed: %s", lo, m);
        else if (undo)           ss_ui_notify(ms, "Undo of the last load failed: %s", m);
        else                     ss_ui_notify(ms, "Load of %s failed: %s", lo, m);
    }
}
