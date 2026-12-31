/*
 * ps3recomp - tests for the save-state UI side (runtime/savestate/ss_ui.c)
 *
 * What the window menu and the hotkeys rely on, without a window and without
 * a guest: the request mailbox (one request at a time, refused while one
 * waits or runs, also when eight threads ask at once), the coordinator's
 * hand-over (the stub's "not available yet", and an engine that starts,
 * refuses, completes and fails; requests from another thread than the
 * coordinator never put a second request on the engine), the notices each
 * step shows, the slot
 * paths, the .meta reader and writer (BOM, CRLF, comments, junk, a missing
 * or misplaced data file, a missing time), the "when" texts across day,
 * month and year ends, the menu labels ('&' doubled, empty / damaged /
 * unloadable, a loadable slot's tag "(older build)", the undo point's
 * "Undo last load"), an engine's own slot reader, "Undo last load" (its
 * request, notices and refusals), and another folder.
 *
 *   test_ss_ui <scratch dir>     (created; its slot files are replaced)
 *
 * Build and run (Windows, from external/ps3recomp):
 *   clang-cl /std:c17 /O2 /MD -D_CRT_SECURE_NO_WARNINGS -I include
 *            runtime/savestate/tests/test_ss_ui.c runtime/savestate/ss_ui.c /Fe:test_ss_ui.exe
 *   test_ss_ui.exe %TEMP%\test_ss_ui
 */
#include "../ss_ui.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <windows.h>
#include <io.h>
#include <fcntl.h>

static int g_fail, g_checks;
#define CHECK(c, ...) do { g_checks++; if (!(c)) { g_fail++; printf("FAIL line %d: ", __LINE__); \
                           printf(__VA_ARGS__); printf("\n"); } } while (0)

/* --- notices --------------------------------------------------------------- */
static volatile LONG g_notices;
static char g_notice[256];
static unsigned g_notice_ms;
static void sink(const char* text, unsigned ms, void* user)
{
    (void)user;
    InterlockedIncrement(&g_notices);
    snprintf(g_notice, sizeof g_notice, "%s", text);
    g_notice_ms = ms;
}
static void notice_reset(void) { g_notices = 0; g_notice[0] = 0; g_notice_ms = 0; }

/* --- files ----------------------------------------------------------------- */
static char g_dir[300];

static void put_file(const char* name, const char* text)
{
    char p[400];
    snprintf(p, sizeof p, "%s\\%s", g_dir, name);
    FILE* f = fopen(p, "wb");
    if (f) { fputs(text, f); fclose(f); }
}

static void del_file(const char* name)
{
    char p[400];
    snprintf(p, sizeof p, "%s\\%s", g_dir, name);
    DeleteFileA(p);
}

static int ends_with(const char* s, const char* tail)
{
    size_t a = strlen(s), b = strlen(tail);
    return a >= b && !_stricmp(s + a - b, tail);
}

/* --- an engine --------------------------------------------------------------- */
static int g_eng_calls, g_eng_answer;
static ss_ui_request g_req;
static const char* g_eng_why;
static int engine(const ss_ui_request* r, char* why, unsigned why_n, void* user)
{
    (void)user;
    g_eng_calls++;
    g_req = *r;
    if (g_eng_answer != SS_UI_ENGINE_STARTED && g_eng_why) snprintf(why, why_n, "%s", g_eng_why);
    return g_eng_answer;
}

/* --- an engine's slot reader ------------------------------------------------- */
static int g_undo_there;
static int reader(int slot, ss_slot_info* in, void* user)
{
    (void)user;
    if (slot == 7) { in->used = 1; in->time = (long long)time(NULL); snprintf(in->note, sizeof in->note, "Flood Town"); }
    if (slot == 8) { in->time = (long long)time(NULL) - 3 * 86400; snprintf(in->reason, sizeof in->reason, "made by another build"); }
    if (slot == 9) { in->damaged = 1; }
    if (slot == 10) { in->used = 1; in->time = (long long)time(NULL); snprintf(in->tag, sizeof in->tag, "older build"); }
    if (slot == SS_UI_UNDO && g_undo_there) { in->used = 1; in->time = (long long)time(NULL); }
    return in->used;
}

/* --- eight threads at once -------------------------------------------------- */
static HANDLE g_go;
static volatile LONG g_queued, g_busy;
static DWORD WINAPI racer(LPVOID p)
{
    WaitForSingleObject(g_go, INFINITE);
    int r = ss_ui_request_save((int)(intptr_t)p);
    if (r == SS_UI_QUEUED) InterlockedIncrement(&g_queued);
    else if (r == SS_UI_BUSY) InterlockedIncrement(&g_busy);
    return 0;
}

static void test_when(void)
{
    char b[40];
    /* struct tm fields: year-1900, month 0-11 */
    ss_ui_format_when(126, 9, 20, 14, 3, 126, 9, 20, b, sizeof b);
    CHECK(!strcmp(b, "today 14:03"), "%s", b);
    ss_ui_format_when(126, 9, 19, 21, 40, 126, 9, 20, b, sizeof b);
    CHECK(!strcmp(b, "yesterday 21:40"), "%s", b);
    ss_ui_format_when(126, 9, 18, 9, 12, 126, 9, 20, b, sizeof b);
    CHECK(!strcmp(b, "2026-10-18 09:12"), "%s", b);
    ss_ui_format_when(126, 11, 31, 23, 59, 127, 0, 1, b, sizeof b);      /* across a year end */
    CHECK(!strcmp(b, "yesterday 23:59"), "%s", b);
    ss_ui_format_when(128, 1, 29, 0, 0, 128, 2, 1, b, sizeof b);         /* 2028-02-29 -> 03-01 */
    CHECK(!strcmp(b, "yesterday 00:00"), "%s", b);
    ss_ui_format_when(127, 1, 28, 8, 5, 127, 2, 1, b, sizeof b);         /* 2027 is no leap year */
    CHECK(!strcmp(b, "yesterday 08:05"), "%s", b);
    ss_ui_format_when(126, 9, 21, 8, 0, 126, 9, 20, b, sizeof b);        /* a clock set back: the date */
    CHECK(!strcmp(b, "2026-10-21 08:00"), "%s", b);
}

static void test_meta_parse(void)
{
    ss_meta_fields m;
    CHECK(ss_ui_parse_meta("format = 1\ntime = 1792512191\nnote = New Marais\ndata = slot3.state\n", &m) == 1, "plain");
    CHECK(m.format == 1 && m.time == 1792512191LL, "format %d time %lld", m.format, m.time);
    CHECK(!strcmp(m.note, "New Marais") && !strcmp(m.data, "slot3.state"), "note '%s' data '%s'", m.note, m.data);
    CHECK(ss_ui_parse_meta("\xEF\xBB\xBF# c\r\nTime=5\r\n  NOTE  =  a\tb  \r\n", &m) == 1, "BOM + CRLF");
    CHECK(m.time == 5 && !strcmp(m.note, "a b"), "time %lld note '%s'", m.time, m.note);
    CHECK(ss_ui_parse_meta("", &m) == 1, "empty counts (the engine writes the meta last)");
    CHECK(ss_ui_parse_meta("# only a comment\n", &m) == 1, "comments only");
    CHECK(ss_ui_parse_meta("garbage\nmore garbage\n", &m) == 0, "junk is not a meta");
    CHECK(ss_ui_parse_meta("\x01\x02\x03 binary", &m) == 0, "binary is not a meta");
    CHECK(ss_ui_parse_meta("time = -4\nslot = 3\n", &m) == 1 && m.time == 0, "a bad time is no time");
    /* a long UTF-8 note is cut on a character boundary */
    char t[300];
    snprintf(t, sizeof t, "note = %s\n", "\xC3\xA9\xC3\xA9\xC3\xA9\xC3\xA9\xC3\xA9\xC3\xA9\xC3\xA9\xC3\xA9\xC3\xA9\xC3\xA9"
                                        "\xC3\xA9\xC3\xA9\xC3\xA9\xC3\xA9\xC3\xA9\xC3\xA9\xC3\xA9\xC3\xA9\xC3\xA9\xC3\xA9"
                                        "\xC3\xA9\xC3\xA9\xC3\xA9\xC3\xA9\xC3\xA9");
    CHECK(ss_ui_parse_meta(t, &m) == 1, "utf-8 note");
    size_t n = strlen(m.note);
    CHECK(n < sizeof m.note && n % 2 == 0 && n > 0, "cut inside a character: %u bytes", (unsigned)n);
}

static void test_labels(void)
{
    ss_slot_info in;
    memset(&in, 0, sizeof in);
    in.slot = 3;
    ss_ui_format_label(&in);
    CHECK(!strcmp(in.label, "Slot 3  -  (empty)"), "%s", in.label);
    in.used = 1; in.time = 1; snprintf(in.when, sizeof in.when, "today 14:03");
    snprintf(in.note, sizeof in.note, "Cole & Zeke");
    ss_ui_format_label(&in);
    CHECK(!strcmp(in.label, "Slot 3  -  today 14:03  -  Cole && Zeke"), "%s", in.label);
    in.used = 0; snprintf(in.reason, sizeof in.reason, "made by another build");
    ss_ui_format_label(&in);
    CHECK(!strcmp(in.label, "Slot 3  -  today 14:03  -  (made by another build)"), "%s", in.label);
    in.reason[0] = 0; in.damaged = 1; in.time = 0;
    ss_ui_format_label(&in);
    CHECK(!strcmp(in.label, "Slot 3  -  (damaged)"), "%s", in.label);
    memset(&in, 0, sizeof in);
    in.slot = SS_UI_QUICK; in.used = 1;
    ss_ui_format_label(&in);
    CHECK(!strcmp(in.label, "Quick slot  -  saved"), "%s", in.label);
    /* M7b: another build's slot that loads carries its tag; a tag on a slot that cannot load is not shown */
    memset(&in, 0, sizeof in);
    in.slot = 4; in.used = 1; in.time = 1; snprintf(in.when, sizeof in.when, "today 14:03");
    snprintf(in.note, sizeof in.note, "Pier"); snprintf(in.tag, sizeof in.tag, "older build");
    ss_ui_format_label(&in);
    CHECK(!strcmp(in.label, "Slot 4  -  today 14:03  -  Pier  (older build)"), "%s", in.label);
    in.note[0] = 0;
    ss_ui_format_label(&in);
    CHECK(!strcmp(in.label, "Slot 4  -  today 14:03  (older build)"), "%s", in.label);
    in.used = 0; snprintf(in.reason, sizeof in.reason, "another build: layout changed");
    ss_ui_format_label(&in);
    CHECK(!strcmp(in.label, "Slot 4  -  today 14:03  -  (another build: layout changed)"), "%s", in.label);
    /* the undo point */
    memset(&in, 0, sizeof in);
    in.slot = SS_UI_UNDO;
    ss_ui_format_label(&in);
    CHECK(!strcmp(in.label, "Undo last load  -  (nothing to undo)"), "%s", in.label);
    in.used = 1; in.time = 1; snprintf(in.when, sizeof in.when, "today 09:15");
    ss_ui_format_label(&in);
    CHECK(!strcmp(in.label, "Undo last load  -  today 09:15"), "%s", in.label);
}

static void test_slots(void)
{
    char p[320];
    CHECK(ss_ui_ensure_dir() == 1, "folder %s", ss_ui_dir());
    CHECK(!_stricmp(ss_ui_dir(), g_dir), "dir %s, want %s", ss_ui_dir(), g_dir);
    CHECK(ss_ui_slot_path(3, ".meta", p, sizeof p) && ends_with(p, "\\slot3.meta"), "%s", p);
    CHECK(ss_ui_slot_path(10, ".state", p, sizeof p) && ends_with(p, "\\slot10.state"), "%s", p);
    CHECK(ss_ui_slot_path(SS_UI_QUICK, ".meta", p, sizeof p) && ends_with(p, "\\quick.meta"), "%s", p);
    CHECK(ss_ui_slot_path(SS_UI_UNDO, ".meta", p, sizeof p) && ends_with(p, "\\undo.meta"), "undo: %s", p);
    CHECK(!ss_ui_slot_path(SS_UI_UNDO + 1, ".meta", p, sizeof p), "slot 12");
    CHECK(!ss_ui_slot_path(-1, ".meta", p, sizeof p), "slot -1");
    CHECK(!ss_ui_slot_path(3, ".meta", p, 8), "a buffer too small");

    ss_slot_info in;
    for (int s = 0; s <= SS_UI_SLOTS; s++) {
        char nm[24];
        snprintf(nm, sizeof nm, s ? "slot%d.meta" : "quick.meta", s);
        del_file(nm);
        CHECK(ss_ui_slot_info(s, &in) == 0 && !in.used && !in.damaged, "slot %d empty", s);
    }
    ss_ui_slot_info(4, &in);
    CHECK(!strcmp(in.label, "Slot 4  -  (empty)"), "%s", in.label);
    ss_ui_slot_info(SS_UI_QUICK, &in);
    CHECK(!strcmp(in.label, "Quick slot  -  (empty)"), "%s", in.label);
    CHECK(ss_ui_slot_info(SS_UI_UNDO + 1, &in) == 0 && !strcmp(in.label, "?"), "bad slot");
    del_file("undo.meta");
    CHECK(ss_ui_slot_info(SS_UI_UNDO, &in) == 0 && !strcmp(in.label, "Undo last load  -  (nothing to undo)"), "%s",
          in.label);

    /* written by the engine: the data file named, not there yet -> damaged */
    const long long now = (long long)time(NULL);
    del_file("slot3.state");
    CHECK(ss_ui_write_meta(3, now, "New Marais & docks", "slot3.state") == 1, "write_meta");
    CHECK(ss_ui_slot_info(3, &in) == 0 && in.damaged && !strcmp(in.reason, "damaged"), "data missing");
    put_file("slot3.state", "x");
    CHECK(ss_ui_slot_info(3, &in) == 1 && !in.damaged && in.time == now, "used, time %lld", in.time);
    {
        struct tm lt;
        time_t tt = (time_t)now;
        localtime_s(&lt, &tt);
        char want[112];
        snprintf(want, sizeof want, "Slot 3  -  today %02d:%02d  -  New Marais && docks", lt.tm_hour, lt.tm_min);
        CHECK(!strcmp(in.label, want), "label '%s', want '%s'", in.label, want);
    }
    /* the .tmp of the atomic write is gone */
    snprintf(p, sizeof p, "%s\\slot3.meta.tmp", g_dir);
    CHECK(GetFileAttributesA(p) == INVALID_FILE_ATTRIBUTES, "no %s left", p);
    /* overwrite: the newer meta wins */
    CHECK(ss_ui_write_meta(3, now - 2 * 86400, NULL, NULL) == 1, "rewrite");
    CHECK(ss_ui_slot_info(3, &in) == 1 && in.time == now - 2 * 86400 && !in.note[0], "rewritten");
    CHECK(strchr(in.when, '-') != NULL, "two days ago is a date: %s", in.when);

    /* no time line: the file's own time */
    put_file("slot5.meta", "format = 1\n");
    CHECK(ss_ui_slot_info(5, &in) == 1 && in.time > now - 120 && strstr(in.when, "today"), "mtime: %s", in.when);
    /* junk: damaged; a data name that leaves the folder: damaged */
    put_file("slot6.meta", "this is not\na meta file\n");
    CHECK(ss_ui_slot_info(6, &in) == 0 && in.damaged, "junk");
    put_file("slot7.meta", "data = ..\\slot3.state\n");
    CHECK(ss_ui_slot_info(7, &in) == 0 && in.damaged, "traversal");
    put_file("slot8.meta", "data = sub/slot3.state\n");
    CHECK(ss_ui_slot_info(8, &in) == 0 && in.damaged, "subfolder");
    put_file("slot9.meta", "data = C:slot3.state\n");
    CHECK(ss_ui_slot_info(9, &in) == 0 && in.damaged, "drive");
    for (int s = 5; s <= 9; s++) { char nm[24]; snprintf(nm, sizeof nm, "slot%d.meta", s); del_file(nm); }
}

static void test_requests(void)
{
    ss_ui_set_notice_sink(sink, NULL);
    ss_ui_set_engine(NULL, NULL);
    notice_reset();

    /* no engine: queued, then the stub answers at the coordinator's step */
    CHECK(!ss_ui_busy() && g_ss_ui_pending == 0, "idle");
    CHECK(ss_ui_request_save(3) == SS_UI_QUEUED, "save 3");
    CHECK(g_ss_ui_pending == ((SS_UI_OP_SAVE << 8) | 4), "mailbox %ld", (long)g_ss_ui_pending);
    CHECK(ss_ui_busy(), "busy while queued");
    CHECK(g_notices == 0, "no notice at the click");
    CHECK(ss_ui_request_load(4) == SS_UI_BUSY, "second request refused");
    CHECK(strstr(g_notice, "Busy") != NULL, "notice '%s'", g_notice);
    CHECK(g_ss_ui_pending == ((SS_UI_OP_SAVE << 8) | 4), "the first request is kept");
    notice_reset();
    ss_ui_service(1234);
    CHECK(g_ss_ui_pending == 0 && !ss_ui_busy(), "taken");
    CHECK(!strcmp(g_notice, "Save states are not available yet"), "notice '%s'", g_notice);
    CHECK(g_notice_ms >= 2000, "shown %u ms", g_notice_ms);
    notice_reset();
    ss_ui_service(1235);
    CHECK(g_notices == 0, "nothing more to take");
    CHECK(ss_ui_request_save(-1) == SS_UI_BAD_SLOT && ss_ui_request_load(12) == SS_UI_BAD_SLOT, "bad slots");
    CHECK(ss_ui_request_load(SS_UI_UNDO) == SS_UI_BAD_SLOT && ss_ui_request_save(SS_UI_UNDO) == SS_UI_BAD_SLOT,
          "the undo point is not a slot to load or save by number");
    CHECK(g_ss_ui_pending == 0, "nothing queued by a bad slot");
    /* the stub takes a load of an empty slot too (it says "not available") */
    CHECK(ss_ui_request_load(10) == SS_UI_QUEUED, "stub load");
    ss_ui_service(1);
    CHECK(!strcmp(g_notice, "Save states are not available yet"), "notice '%s'", g_notice);

    /* eight threads at once: exactly one gets in */
    g_go = CreateEventA(NULL, TRUE, FALSE, NULL);
    HANDLE th[8];
    for (int i = 0; i < 8; i++) th[i] = CreateThread(NULL, 0, racer, (LPVOID)(intptr_t)(i + 1), 0, NULL);
    Sleep(20);
    SetEvent(g_go);
    WaitForMultipleObjects(8, th, TRUE, 5000);
    for (int i = 0; i < 8; i++) CloseHandle(th[i]);
    CloseHandle(g_go);
    CHECK(g_queued == 1 && g_busy == 7, "queued %ld busy %ld", (long)g_queued, (long)g_busy);
    ss_ui_service(2);
    CHECK(!ss_ui_busy(), "race drained");

    /* an engine */
    ss_ui_set_engine(engine, NULL);
    g_eng_answer = SS_UI_ENGINE_STARTED;
    notice_reset();
    CHECK(ss_ui_request_load(5) == SS_UI_EMPTY, "load of an empty slot");
    CHECK(!strcmp(g_notice, "Slot 5 is empty"), "notice '%s'", g_notice);
    CHECK(ss_ui_request_load(SS_UI_QUICK) == SS_UI_EMPTY && !strcmp(g_notice, "The quick slot is empty"),
          "notice '%s'", g_notice);
    CHECK(g_ss_ui_pending == 0, "nothing queued for an empty slot");
    put_file("slot6.meta", "garbage\n");
    CHECK(ss_ui_request_load(6) == SS_UI_EMPTY && strstr(g_notice, "damaged"), "notice '%s'", g_notice);
    del_file("slot6.meta");

    CHECK(ss_ui_request_save(2) == SS_UI_QUEUED, "save 2");
    ss_ui_service(777);
    CHECK(g_eng_calls == 1 && g_req.op == SS_UI_OP_SAVE && g_req.slot == 2 && g_req.flip == 777,
          "engine got op %d slot %d flip %u", g_req.op, g_req.slot, g_req.flip);
    CHECK(ends_with(g_req.meta_path, "\\slot2.meta") && ends_with(g_req.data_path, "\\slot2.state"),
          "paths %s %s", g_req.meta_path, g_req.data_path);
    CHECK(!strcmp(g_notice, "Saving to slot 2..."), "notice '%s'", g_notice);
    CHECK(ss_ui_busy() && g_ss_ui_pending == 0, "in flight");
    CHECK(ss_ui_request_save(4) == SS_UI_BUSY, "refused while the engine works");
    notice_reset();
    ss_ui_complete(g_req.seq + 1, 1, NULL);
    CHECK(ss_ui_busy() && g_notices == 0, "a stale completion is ignored");
    ss_ui_complete(g_req.seq, 1, NULL);
    CHECK(!ss_ui_busy() && !strcmp(g_notice, "Saved to slot 2"), "notice '%s'", g_notice);

    CHECK(ss_ui_request_load(3) == SS_UI_QUEUED, "load 3 (slot 3 holds a state)");
    ss_ui_service(778);
    CHECK(g_req.op == SS_UI_OP_LOAD && g_req.slot == 3 && !strcmp(g_notice, "Loading slot 3..."), "notice '%s'", g_notice);
    ss_ui_complete(g_req.seq, 0, "disk full");
    CHECK(!strcmp(g_notice, "Load of slot 3 failed: disk full"), "notice '%s'", g_notice);

    g_eng_answer = SS_UI_ENGINE_REFUSED;
    g_eng_why = "the game is saving its own progress";
    CHECK(ss_ui_request_save(SS_UI_QUICK) == SS_UI_QUEUED, "quick save");
    ss_ui_service(779);
    CHECK(!ss_ui_busy(), "a refusal frees the slot");
    CHECK(!strcmp(g_notice, "Cannot save to the quick slot: the game is saving its own progress"), "notice '%s'", g_notice);
    g_eng_why = NULL;
    CHECK(ss_ui_request_save(1) == SS_UI_QUEUED, "save 1");
    ss_ui_service(780);
    CHECK(!strcmp(g_notice, "Cannot save to slot 1: refused"), "notice '%s'", g_notice);

    /* an engine's own slot reader */
    ss_ui_set_slot_reader(reader, NULL);
    ss_slot_info in;
    CHECK(ss_ui_slot_info(7, &in) == 1 && strstr(in.label, "today") && strstr(in.label, "Flood Town"), "%s", in.label);
    CHECK(ss_ui_slot_info(8, &in) == 0 && strstr(in.label, "(made by another build)") && strchr(in.when, '-'),
          "%s", in.label);
    CHECK(ss_ui_slot_info(9, &in) == 0 && !strcmp(in.label, "Slot 9  -  (damaged)"), "%s", in.label);
    CHECK(ss_ui_slot_info(3, &in) == 0 && !strcmp(in.label, "Slot 3  -  (empty)"), "the reader replaces the .meta: %s", in.label);
    g_eng_answer = SS_UI_ENGINE_STARTED;
    CHECK(ss_ui_request_load(8) == SS_UI_EMPTY && !strcmp(g_notice, "Slot 8 cannot be loaded: made by another build"),
          "notice '%s'", g_notice);
    CHECK(ss_ui_request_load(7) == SS_UI_QUEUED, "load 7 via the reader");
    ss_ui_service(781);
    ss_ui_complete(g_req.seq, 1, NULL);
    CHECK(!strcmp(g_notice, "Loaded slot 7"), "notice '%s'", g_notice);
    /* M7b: a tagged slot loads; a longer notice when the engine asks for one */
    CHECK(ss_ui_slot_info(10, &in) == 1 && strstr(in.label, "(older build)"), "%s", in.label);
    CHECK(ss_ui_request_load(10) == SS_UI_QUEUED, "load 10 (older build)");
    ss_ui_service(782);
    ss_ui_complete_ms(g_req.seq, 1, "Loaded slot 10 -- a state made by another build", 8000);
    CHECK(!strcmp(g_notice, "Loaded slot 10 -- a state made by another build") && g_notice_ms == 8000,
          "notice '%s' %u ms", g_notice, g_notice_ms);
    /* Undo last load: nothing to undo, then the undo point there */
    g_undo_there = 0;
    notice_reset();
    CHECK(ss_ui_request_undo() == SS_UI_EMPTY && !strcmp(g_notice, "There is no load to undo"), "notice '%s'",
          g_notice);
    CHECK(g_ss_ui_pending == 0, "nothing queued");
    g_undo_there = 1;
    CHECK(ss_ui_request_undo() == SS_UI_QUEUED && g_ss_ui_pending == ((SS_UI_OP_LOAD << 8) | (SS_UI_UNDO + 1)),
          "undo queued: %ld", (long)g_ss_ui_pending);
    ss_ui_service(783);
    CHECK(g_req.op == SS_UI_OP_LOAD && g_req.slot == SS_UI_UNDO && ends_with(g_req.meta_path, "\\undo.meta"),
          "engine got op %d slot %d %s", g_req.op, g_req.slot, g_req.meta_path);
    CHECK(!strcmp(g_notice, "Undoing the last load..."), "notice '%s'", g_notice);
    ss_ui_complete(g_req.seq, 1, NULL);
    CHECK(!strcmp(g_notice, "Undid the last load") && g_notice_ms == 2500, "notice '%s'", g_notice);
    CHECK(ss_ui_request_undo() == SS_UI_QUEUED, "undo again");
    ss_ui_service(784);
    ss_ui_complete(g_req.seq, 0, "the game is busy");
    CHECK(!strcmp(g_notice, "Undo of the last load failed: the game is busy") && g_notice_ms == 5000,
          "notice '%s' %u", g_notice, g_notice_ms);
    g_eng_answer = SS_UI_ENGINE_REFUSED;
    g_eng_why = "a load is still in progress";
    CHECK(ss_ui_request_undo() == SS_UI_QUEUED, "undo, refused by the engine");
    ss_ui_service(785);
    CHECK(!strcmp(g_notice, "Cannot undo the last load: a load is still in progress"), "notice '%s'", g_notice);
    g_eng_why = NULL;
    g_eng_answer = SS_UI_ENGINE_STARTED;
    g_undo_there = 0;
    ss_ui_set_slot_reader(NULL, NULL);
    ss_ui_set_engine(NULL, NULL);

    /* the notice from another thread reaches the sink as is */
    notice_reset();
    ss_ui_notify(0, "%s %d", "hello", 5);
    CHECK(!strcmp(g_notice, "hello 5") && g_notice_ms == 2500, "notice '%s' %u", g_notice, g_notice_ms);
    ss_ui_set_notice_sink(NULL, NULL);
    ss_ui_notify(100, "nobody listens");
    CHECK(g_notices == 1, "no sink, no call");
}

/* --- the hand-over under real concurrency -------------------------------------
 * ss_ui.h allows requests from any thread. Here they come from another thread
 * than the coordinator, and the engine finishes each one later on a worker
 * thread: the engine must never be handed a request while one is in flight
 * (a request can land in the mailbox while the last one is being handed
 * over), and every request it started must complete. */
static volatile LONG g_r_active, g_r_overlap, g_r_started, g_r_done, g_r_todo, g_r_stop, g_r_queued;
static int race_engine(const ss_ui_request* r, char* why, unsigned n, void* user)
{
    (void)why; (void)n; (void)user;
    if (InterlockedIncrement(&g_r_active) > 1) InterlockedIncrement(&g_r_overlap);
    InterlockedIncrement(&g_r_started);
    while (InterlockedCompareExchange(&g_r_todo, (LONG)r->seq, 0) != 0) YieldProcessor();
    return SS_UI_ENGINE_STARTED;
}
static DWORD WINAPI race_worker(LPVOID p)
{
    (void)p;
    for (;;) {
        const LONG s = InterlockedExchange(&g_r_todo, 0);
        if (!s) { if (g_r_stop == 2) return 0; YieldProcessor(); continue; }
        for (volatile int i = 0; i < 500; i++) {}
        InterlockedDecrement(&g_r_active);
        InterlockedIncrement(&g_r_done);
        ss_ui_complete((unsigned)s, 1, NULL);
    }
}
static DWORD WINAPI race_requester(LPVOID p)
{
    (void)p;
    while (!g_r_stop) if (ss_ui_request_save(1 + (int)(g_r_queued % SS_UI_SLOTS)) == SS_UI_QUEUED)
        InterlockedIncrement(&g_r_queued);
    return 0;
}

static void test_handover_race(void)
{
    ss_ui_set_notice_sink(NULL, NULL);
    ss_ui_set_engine(race_engine, NULL);
    /* every request and notice is a log line: send them to NUL meanwhile */
    fflush(stdout);
    const int keep = _dup(1), nul = _open("NUL", _O_WRONLY);
    _dup2(nul, 1);
    _close(nul);
    HANDLE w = CreateThread(NULL, 0, race_worker, NULL, 0, NULL);
    HANDLE q = CreateThread(NULL, 0, race_requester, NULL, 0, NULL);
    const ULONGLONG end = GetTickCount64() + 600;
    while (GetTickCount64() < end) ss_ui_service(1);
    InterlockedExchange(&g_r_stop, 1);
    WaitForSingleObject(q, 5000);
    for (int i = 0; i < 100000 && ss_ui_busy(); i++) { ss_ui_service(1); YieldProcessor(); }   /* the last one */
    InterlockedExchange(&g_r_stop, 2);
    WaitForSingleObject(w, 5000);
    CloseHandle(q);
    CloseHandle(w);
    fflush(stdout);
    _dup2(keep, 1);
    _close(keep);
    printf("hand-over race: %ld queued, %ld started, %ld completed, %ld overlaps\n",
           (long)g_r_queued, (long)g_r_started, (long)g_r_done, (long)g_r_overlap);
    CHECK(g_r_overlap == 0, "the engine got a request while another was in flight (%ld times)", (long)g_r_overlap);
    CHECK(g_r_started == g_r_queued && g_r_done == g_r_started, "every queued request started and completed");
    CHECK(g_r_started > 100, "requests went through (%ld)", (long)g_r_started);
    CHECK(!ss_ui_busy(), "nothing left in flight");
    ss_ui_set_engine(NULL, NULL);
}

static void test_set_dir(void)
{
    char other[320], p[320];
    snprintf(other, sizeof other, "%s\\other", g_dir);
    ss_ui_set_dir(other);
    CHECK(!_stricmp(ss_ui_dir(), other), "dir %s", ss_ui_dir());
    CHECK(ss_ui_ensure_dir() == 1, "created %s", other);
    CHECK(ss_ui_slot_path(1, ".meta", p, sizeof p) && strstr(p, "\\other\\slot1.meta"), "%s", p);
    ss_slot_info in;
    CHECK(ss_ui_slot_info(3, &in) == 0, "slot 3 is not in the other folder");
    RemoveDirectoryA(other);
}

/* M5: savestates.ini, the engine's availability rule, a success notice of its own */
static int g_av_ok;
static int avail_fn(int op, char* why, unsigned n, void* user)
{
    (void)user;
    if (g_av_ok) return 1;
    snprintf(why, n, op == SS_UI_OP_SAVE ? "available once the game is running" : "a load is still in progress");
    return 0;
}

static void test_m5(void)
{
    /* the settings: comments, a comment after a value, case, blanks, the '|' override string */
    ss_ui_cfg_parse("# savestates.ini\r\n  Enabled = 1\r\ndir = my states   # where\r\nslots=4\r\n"
                    "compression = xpress\r\n#thumbnail = 0\r\nbroken line\r\ngive_up_s = 2.5\r\n", 0);
    ss_ui_cfg_parse("slots=6|thumbnail=off", 1);
    CHECK(ss_ui_cfg_int("enabled", 0) == 1 && !strcmp(ss_ui_cfg("dir"), "my states") &&
          !strcmp(ss_ui_cfg("compression"), "xpress"), "cfg: enabled %d dir '%s'", ss_ui_cfg_int("enabled", 0),
          ss_ui_cfg("dir") ? ss_ui_cfg("dir") : "(null)");
    CHECK(ss_ui_cfg_int("thumbnail", 1) == 0 && ss_ui_cfg_num("give_up_s", 3) == 2.5 && !ss_ui_cfg("missing") &&
          ss_ui_cfg_int("missing", 7) == 7, "cfg: thumbnail / give_up_s / missing");
    CHECK(ss_ui_slot_count() == 6, "slots %d (the override wins)", ss_ui_slot_count());
    ss_ui_cfg_parse("slots = 99", 0);
    CHECK(ss_ui_slot_count() == SS_UI_SLOTS, "slots clamped: %d", ss_ui_slot_count());
    ss_ui_cfg_parse("slots = 10", 0);

    /* availability: without a hook always; with one, requests are refused with its reason */
    char why[160];
    CHECK(ss_ui_available(SS_UI_OP_SAVE, why, sizeof why) == 1, "no hook: available");
    ss_ui_set_notice_sink(sink, NULL);
    ss_ui_set_engine(engine, NULL);
    ss_ui_set_availability(avail_fn, NULL);
    g_av_ok = 0;
    notice_reset();
    CHECK(!ss_ui_available(SS_UI_OP_SAVE, why, sizeof why) && !strcmp(why, "available once the game is running"),
          "why '%s'", why);
    CHECK(ss_ui_request_save(2) == SS_UI_UNAVAILABLE &&
          !strcmp(g_notice, "Cannot save now: available once the game is running") && !ss_ui_busy(),
          "refused save: '%s'", g_notice);
    CHECK(ss_ui_request_load(SS_UI_QUICK) == SS_UI_UNAVAILABLE &&
          !strcmp(g_notice, "Cannot load now: a load is still in progress"), "refused load: '%s'", g_notice);
    g_av_ok = 1;
    g_eng_answer = SS_UI_ENGINE_STARTED;
    CHECK(ss_ui_request_save(2) == SS_UI_QUEUED, "available: queued");
    ss_ui_service(900);
    ss_ui_complete(g_req.seq, 1, "Saved slot 2 (14:32)");
    CHECK(!strcmp(g_notice, "Saved slot 2 (14:32)") && !ss_ui_busy(), "the engine's own notice: '%s'", g_notice);
    ss_ui_set_availability(NULL, NULL);
    ss_ui_set_engine(NULL, NULL);
}

int main(int argc, char** argv)
{
    if (argc < 2) { printf("usage: test_ss_ui <scratch dir>\n"); return 2; }
    if (!GetFullPathNameA(argv[1], (DWORD)sizeof g_dir, g_dir, NULL)) return 2;
    size_t n = strlen(g_dir);
    while (n > 3 && (g_dir[n - 1] == '\\' || g_dir[n - 1] == '/')) g_dir[--n] = 0;
    char env[400];
    snprintf(env, sizeof env, "SS_DIR=%s\\", g_dir);          /* a trailing separator is dropped */
    _putenv(env);

    test_when();
    test_meta_parse();
    test_labels();
    test_slots();
    test_requests();
    test_handover_race();
    test_set_dir();
    test_m5();
    printf("%d checks, %d failed\n", g_checks, g_fail);
    return g_fail ? 1 : 0;
}
