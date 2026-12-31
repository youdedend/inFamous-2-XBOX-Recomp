/*
 * Host test for runtime/diag/play_issues.c: synthetic frames, log lines, signals and marks go in, the
 * issues file comes out. No window, no GPU, no settings store (stubbed below), no writer thread (the
 * test pumps it with its own clock).
 *
 *   clang-cl /std:c17 -I<ps3recomp>/include tests/test_play_issues.c play_issues.c user32.lib
 */
#include "ps3emu/play_issues.h"
#include "ps3emu/options.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <ctype.h>

/* the module's test entry points */
int  pi__test_start(const char* path, const char* root, const char* profile, const char* user, const char* pc);
void pi__frame_at(const pi_frame_info* f, double t);
void pi__pump(double t);
int  pi__classify(const char* line);
void pi__log_text(const char* data, size_t n, double t);

/* ---- settings store stubs: two rows, one changed from its default */
static opt_def s_defs[2] = { { .key = "fps_cap" }, { .key = "texture_pack_dir" } };
static char s_val[2][72] = { "0", "C:\\Users\\alice\\packs" };
static unsigned s_gen = 1;
int opt_count(void) { return 2; }
const opt_def* opt_def_of(opt_id id) { return id >= 0 && id < 2 ? &s_defs[id] : NULL; }
int opt_is_default(opt_id id) { return id == 0 && !strcmp(s_val[0], "0"); }
int opt_text(opt_id id, char* buf, size_t n) { snprintf(buf, n, "%s", s_val[id]); return (int)strlen(buf); }
unsigned opt_generation(void) { return s_gen; }
opt_id opt_find(const char* key) { return strcmp(key, "fps_cap") ? -1 : 0; }
double opt_f(opt_id id) { return atof(s_val[id]); }
void options_set_intercepted(int on) { (void)on; }
int options_intercepted(void) { return 0; }

static int s_fail;
#define CHECK(c, ...) do { if (!(c)) { printf("FAIL %s:%d: ", __FILE__, __LINE__); printf(__VA_ARGS__); printf("\n"); s_fail++; } } while (0)

static double T;
static void frame(double iv, const pi_frame_info* extra)
{
    pi_frame_info f;
    if (extra) f = *extra; else memset(&f, 0, sizeof f);
    f.interval_ms = iv;
    if (!extra) { f.render_ms = 4; f.game_wait_ms = iv * 0.6; f.present_ms = 1; }
    T += iv;
    pi__frame_at(&f, T);
}
static void steady(double secs, double iv)
{
    for (double s = 0; s < secs * 1000.0; s += iv) frame(iv, NULL);
}

static char* slurp(const char* p)
{
    FILE* f = fopen(p, "rb");
    if (!f) return NULL;
    fseek(f, 0, SEEK_END); long n = ftell(f); fseek(f, 0, SEEK_SET);
    char* b = (char*)malloc((size_t)n + 1);
    if (fread(b, 1, (size_t)n, f) != (size_t)n) n = 0;
    b[n] = 0; fclose(f);
    return b;
}
static const char* line_with(const char* text, const char* a, const char* b)
{
    for (const char* l = text; l && *l; ) {
        const char* e = strchr(l, '\n');
        size_t n = e ? (size_t)(e - l) : strlen(l);
        char tmp[2048]; if (n >= sizeof tmp) n = sizeof tmp - 1;
        memcpy(tmp, l, n); tmp[n] = 0;
        if (strstr(tmp, a) && (!b || strstr(tmp, b))) return l;
        l = e ? e + 1 : NULL;
    }
    return NULL;
}
static int count_lines(const char* text, const char* a)
{
    int c = 0;
    for (const char* p = strstr(text, a); p; p = strstr(p + 1, a)) c++;
    return c;
}

int main(int argc, char** argv)
{
    char path[512];
    snprintf(path, sizeof path, "%s\\pi_test-issues.txt", argc > 1 ? argv[1] : ".");

    /* ---- classification, before anything is started */
    CHECK(pi__classify("[fs] open FAILED: x") == 2, "open FAILED is an error");
    CHECK(pi__classify("[d3d12] Device removed: 0x887A0005") == 2, "device removed");
    CHECK(pi__classify("[mfc] REJECTED malformed transfer") == 1, "rejected is a warning");
    CHECK(pi__classify("[SEMA] 12 waits satisfied, 3 timed out") == 0, "SEMA stats are benign");
    CHECK(pi__classify("[ss] census: 0 failed, 12 ok") == 0, "0 failed");
    CHECK(pi__classify("[gcm] flip ok error=0") == 0, "error=0");
    CHECK(pi__classify("[x] no error so far") == 0, "no error");
    CHECK(pi__classify("[x] error=0x80004005") == 2, "error=0x... is an error");
    CHECK(pi__classify("[x] 10 failed") == 2, "10 failed (not 0)");
    CHECK(pi__classify("[cellNetCtl] GetState() -> error NOT_INITIALIZED (offline mode)") == 0, "offline mode benign");
    CHECK(pi__classify("[gcm] fps_cap 60: flips paced to 16.667 ms") == 0, "plain line");

    CHECK(pi__test_start(path, "C:\\Game\\Root", "C:\\Users\\alice", "alice", "ALICE-PC"), "start");
    pi__pump(0);                                   /* the header */

    /* ---- 20 s steady at 25 ms, then one compile hitch */
    frame(0, NULL);                                /* the first present: no interval */
    steady(20, 25);
    pi_signal("PackLoaded");
    { pi_frame_info f; memset(&f, 0, sizeof f);
      f.render_ms = 95; f.compile_ms = 90; f.compiles = 3; f.game_wait_ms = 15; f.present_ms = 1;
      frame(120, &f); }
    steady(2, 25);
    pi__pump(T);

    /* ---- a burst: four 60 ms frames within a second, the game thread late */
    for (int i = 0; i < 4; i++) {
        pi_frame_info f; memset(&f, 0, sizeof f);
        f.render_ms = 4; f.game_wait_ms = 50; f.present_ms = 1;
        frame(60, &f);
        frame(25, NULL); frame(25, NULL);
    }
    steady(2, 25);

    /* ---- a freeze in none of the timed parts: the render thread's other work (or Windows) */
    { pi_frame_info f; memset(&f, 0, sizeof f); f.render_ms = 4; f.game_wait_ms = 15; frame(700, &f); }
    steady(2, 25);
    /* ---- texture streaming */
    { pi_frame_info f; memset(&f, 0, sizeof f); f.render_ms = 60; f.game_wait_ms = 15; f.present_ms = 1;
      f.tex_uploads = 40; f.tex_new = 30; f.tex_mb = 48; frame(90, &f); }
    steady(40, 25);                                /* past the first minute */
    pi__pump(T);

    /* ---- 30 s at 20 fps (under the 30 fps default target), then back */
    steady(30, 50);
    steady(25, 25);
    pi__pump(T);

    /* ---- log lines: classification, scrubbing, de-duplication */
    const char* log =
        "[fs] open FAILED: C:\\Game\\Root\\game\\disc\\missing.pak\r\n"
        "[x] wrote C:/Users/alice/AppData/x.txt: error 5\r\n"
        "[mfc] REJECTED malformed transfer: img=7 pc=0x1c cmd=0x40\r\n"
        "[mfc] REJECTED malformed transfer: img=9 pc=0x2c cmd=0x41\r\n"
        "[mfc] REJECTED malformed transfer: img=11 pc=0x3c cmd=0x42\r\n"
        "[SEMA] 1 waits satisfied, 1 timed out\r\n"
        "[pc] host ALICE-PC failed to resolve\r\n"
        "[part";                                    /* an unfinished line waits for its end */
    pi__log_text(log, strlen(log), T);
    pi__log_text("ial] warning: half\n", 19, T);
    pi_note("a note about C:\\Users\\alice\\Documents\\x");
    CHECK(pi_mark() == 1, "first mark");
    pi__pump(T);

    /* ---- frames stop: a stall after 3 s, a freeze warning after 15 s */
    const double last = T;
    pi__pump(last + 500);                          /* sees the last present */
    pi__pump(last + 4000);
    pi__pump(last + 16000);

    /* ---- a settings change */
    snprintf(s_val[0], sizeof s_val[0], "60"); s_gen++;
    pi__pump(last + 17000);
    pi_end("test done");

    char* out = slurp(path);
    CHECK(out != NULL, "read %s", path);
    if (!out) return 1;
    printf("%s\n", out);

    CHECK(strstr(out, "play session issues log") != NULL, "header");
    CHECK(line_with(out, "settings ", "texture_pack_dir=%USERPROFILE%\\packs") != NULL, "settings line, scrubbed");
    CHECK(line_with(out, "HITCH", "cause=shader-compile") != NULL, "compile hitch");
    CHECK(line_with(out, "HITCH", "shader compiles 3") != NULL, "compile count");
    CHECK(line_with(out, "HITCH", "PackLoaded") != NULL, "hitch context: last signal");
    CHECK(line_with(out, "STUTTER", "4 slow frames") != NULL, "one line for the burst");
    CHECK(line_with(out, "STUTTER", "cause=game") != NULL, "burst cause: game thread");
    CHECK(line_with(out, "FREEZE", "cause=record") != NULL, "freeze outside the timed parts");
    CHECK(line_with(out, "HITCH", "cause=texture") != NULL || line_with(out, "STUTTER", "cause=texture") != NULL ||
          line_with(out, "texture uploads 40", NULL) != NULL, "texture streaming");
    CHECK(line_with(out, "MINUTE", "1:") != NULL, "minute line");
    CHECK(line_with(out, "SLOW", "under the 30 fps target") != NULL, "slow stretch");
    CHECK(line_with(out, "LOG-ERR", ".\\game\\disc\\missing.pak") != NULL, "root path scrubbed");
    CHECK(line_with(out, "LOG-ERR", "%USERPROFILE%/AppData") != NULL || line_with(out, "LOG-ERR", "%USERPROFILE%") != NULL, "profile scrubbed");
    CHECK(count_lines(out, "REJECTED malformed") == 2, "one LOG line for three similar lines, plus the repeat count at END (%d)",
          count_lines(out, "REJECTED malformed"));
    CHECK(line_with(out, "x3", "REJECTED") != NULL, "repeat count");
    CHECK(strstr(out, "[SEMA]") == NULL, "benign line skipped");
    CHECK(line_with(out, "LOG", "<pc> failed") != NULL, "computer name scrubbed");
    CHECK(line_with(out, "LOG", "[partial] warning: half") != NULL, "a line split across reads");
    CHECK(line_with(out, "NOTE", "%USERPROFILE%\\Documents") != NULL, "note scrubbed");
    CHECK(line_with(out, "MARK", "#1") != NULL, "mark");
    CHECK(line_with(out, "STALL", "no new frame for") != NULL, "stall");
    CHECK(line_with(out, "STALL", "may have frozen") != NULL, "long stall");
    CHECK(line_with(out, "SETTING", "fps_cap: 0 -> 60") != NULL, "settings change");
    CHECK(line_with(out, "END", "test done") != NULL, "end");
    CHECK(line_with(out, "slow frames by cause", "shader compiles") != NULL, "summary causes");
    CHECK(line_with(out, "frames ", "average") != NULL, "summary frames");
    {
        char low[65536]; size_t i = 0;
        for (; out[i] && i < sizeof low - 1; i++) low[i] = (char)tolower((unsigned char)out[i]);
        low[i] = 0;
        CHECK(strstr(low, "alice") == NULL, "no user name anywhere");
    }
    free(out);
    printf(s_fail ? "%d FAILED\n" : "all passed\n", s_fail);
    return s_fail ? 1 : 0;
}
