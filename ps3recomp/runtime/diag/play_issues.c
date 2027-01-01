/*
 * ps3recomp - the play-session issues log (see include/ps3emu/play_issues.h)
 *
 * Three parties, one direction of data:
 *   render thread  pi_frame: frame statistics in memory only it touches (median of the last 16
 *                  intervals as the "normal" frame, typical cost of each part as slow averages, the
 *                  minute's and the session's 1-ms histograms). A frame that took too long joins a
 *                  burst (hitches within a second of each other are one line); a finished burst, a
 *                  minute, a slow stretch go into the queue.
 *   any thread     pi_signal / pi_note / pi_mark: into the signal ring or the queue.
 *   writer thread  every 2 s: formats and appends what the queue holds, reads what the log gained,
 *                  notices frames that stopped coming, samples CPU / memory / video memory once a
 *                  minute, notes settings changes. Lowest CPU and I/O priority, EcoQoS.
 * The queue and the signal ring share one SRW lock, held for a copy and never while formatting or
 * writing. The file is opened for appending only, so the crash filter can add its lines with one
 * WriteFile whatever the writer is doing.
 */
#include "ps3emu/play_issues.h"
#include "ps3emu/options.h"

#include <math.h>
#include <signal.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#ifdef _WIN32
#define WIN32_LEAN_AND_MEAN
#define COBJMACROS
#include <windows.h>
#include <dxgi1_4.h>
#include <intrin.h>
#include <psapi.h>
#pragma comment(lib, "dxguid.lib")

/* ------------------------------------------------------------------ state */

enum { C_COMPILE, C_PIPELINE, C_READBACK, C_GPU, C_PRESENT, C_GAME, C_RENDER, C_RECORD, C_N };
static const char* const k_cname[C_N] = {
    "shader compiles", "pipeline creation", "GPU readback", "GPU busy", "display (Present)",
    "game thread", "render thread", "render thread (other: draw commands, window messages, Windows)" };
static const char* const k_ckey[C_N] = {
    "shader-compile", "pipeline", "readback", "gpu", "present", "game", "render", "record" };

enum { R_BURST = 1, R_MINUTE, R_SLOW, R_NOTE, R_MARK, R_FIRST };
typedef struct {
    double t1, worst, base, c[C_N], tex_mb, sig_t;
    unsigned n, nst, nhi, nfr, compiles, pipelines, readbacks, tex_up, tex_new, targets;
    long sig;
    int bg, paused;
} pi_burst;
typedef struct {
    int kind;
    double t;
    union {
        pi_burst b;
        struct { int idx; unsigned frames, nst, nhi, nfr; double avg_fps, low1_fps, worst; } m;
        struct { double dur_s, avg_fps, min_fps, target; } s;
        struct { int n; long sig; double sig_t; } k;
    } u;
    char text[240];
} pi_rec;

#define PI_QN   256
#define PI_NSIG 32
#define PI_HB   251                 /* 1-ms buckets 0..249, then 250+ */
static SRWLOCK  s_lock = SRWLOCK_INIT;
static pi_rec   s_q[PI_QN];
static unsigned s_qh, s_qt, s_qdrop;
static struct { char name[32]; double t; } s_sig[PI_NSIG];
static volatile long s_sig_n;

static volatile long s_on;          /* started and not ended */
static HANDLE   s_fh = INVALID_HANDLE_VALUE, s_thread, s_wake, s_gpu_ev;
static char     s_path[MAX_PATH], s_build[96], s_log_path[MAX_PATH];
static LARGE_INTEGER s_qf, s_q0;
static volatile double s_last_present_ms;  /* render thread writes, the writer reads (8-byte aligned: atomic) */
static volatile long s_crashing;           /* the crash filter runs: take no lock that may never come free */
static volatile long s_ending, s_ended, s_marks;
static void (*s_mark_hook)(int, const char*);
static IDXGIAdapter* s_adapter;
static IDXGIAdapter3* s_adapter3;
static HMODULE  s_dbghelp;
static LPTOP_LEVEL_EXCEPTION_FILTER s_prev_filter;

/* render thread */
static struct {
    double ring[16]; unsigned nr;               /* the last intervals: their median is "normal" */
    double ema[C_N];                            /* typical per-frame cost of each part */
    int    warm;
    pi_burst b; double b_t0; int b_open;
    unsigned mh[PI_HB], sh[PI_HB];              /* this minute's / the session's histograms */
    unsigned mn, mst, mhi, mfr; double msum, mworst; int midx; double mt0;
    double wt0, wsum; unsigned wn, wpaused;     /* the 10-s window */
    int    slow; double slow_t0, slow_sum, slow_min, slow_target; unsigned slow_n;
    unsigned long long frames; double ssum, sworst;
    unsigned nst, nhi, nfr, nslow; double slow_s;
    double last_t;
} R;

/* writer thread */
static struct {
    HANDLE lf; LONG64 loff; char carry[4096]; size_t ncarry;
    struct { unsigned long long h; unsigned count; int level; char text[200]; double t; } tab[512];
    unsigned nuniq, nerr, nwarn, m_err, m_warn, hidden;
    int stall_lvl; double stall_seen;
    unsigned cause_n[C_N + 2];                  /* slow-frame bursts by cause (+ texture streaming, unexplained) */
    ULONG64 cpu_last, wall_last;
    double next_mem_note;
    unsigned gen; char (*snap)[72]; int nsnap;
    int header_done;
} W;

static char s_root[MAX_PATH], s_profile[MAX_PATH], s_user[64], s_pc[64];

static double now_ms(void)
{
    LARGE_INTEGER c; QueryPerformanceCounter(&c);
    return (double)(c.QuadPart - s_q0.QuadPart) * 1000.0 / (double)s_qf.QuadPart;
}

/* ------------------------------------------------------------------ queue */

static void q_push(const pi_rec* r)
{
    AcquireSRWLockExclusive(&s_lock);
    if (s_qt - s_qh < PI_QN) { s_q[s_qt % PI_QN] = *r; s_qt++; }
    else s_qdrop++;
    ReleaseSRWLockExclusive(&s_lock);
}

/* ------------------------------------------------------------------ text helpers */

/* append to out[n] at *k; a cut-off append leaves *k at the end of the buffer */
PI_PRINTF(4, 5) static void apf(char* out, size_t n, size_t* k, const char* fmt, ...)
{
    if (*k + 1 >= n) return;
    va_list a; va_start(a, fmt);
    const int w = vsnprintf(out + *k, n - *k, fmt, a);
    va_end(a);
    if (w < 0) return;
    *k = (*k + (size_t)w < n) ? *k + (size_t)w : n - 1;
}

static int ieq_path(char a, char b)
{
    if (a == '/') a = '\\';
    if (b == '/') b = '\\';
    if (a >= 'A' && a <= 'Z') a = (char)(a - 'A' + 'a');
    if (b >= 'A' && b <= 'Z') b = (char)(b - 'A' + 'a');
    return a == b;
}

/* Replace every `pat` (case-insensitive, / and \ alike) in s with rep, in place. */
static void replace_all(char* s, size_t cap, const char* pat, const char* rep)
{
    const size_t pl = strlen(pat), rl = strlen(rep);
    if (pl < 3) return;
    for (char* p = s; *p; ) {
        size_t i = 0;
        while (i < pl && p[i] && ieq_path(p[i], pat[i])) i++;
        if (i < pl) { p++; continue; }
        const size_t tail = strlen(p + pl);
        if ((size_t)(p - s) + rl + tail + 1 > cap) return;
        memmove(p + rl, p + pl, tail + 1);
        memcpy(p, rep, rl);
        p += rl;
    }
}

/* No user or computer name leaves the machine in this file. */
static void scrub(char* s, size_t cap)
{
    if (s_root[0])    replace_all(s, cap, s_root, ".");
    if (s_profile[0]) replace_all(s, cap, s_profile, "%USERPROFILE%");
    if (s_pc[0])      replace_all(s, cap, s_pc, "<pc>");      /* before the user name: "ALICE-PC" */
    if (s_user[0])    replace_all(s, cap, s_user, "<user>");
}

static void fmt_time(char* out, size_t n, double t_ms)
{
    if (t_ms < 0) t_ms = 0;
    const unsigned long long ds = (unsigned long long)(t_ms / 100.0);
    snprintf(out, n, "[%02llu:%02llu:%02llu.%llu]", ds / 36000ull, ds / 600ull % 60ull, ds / 10ull % 60ull, ds % 10ull);
}

/* the writer's output buffer: one WriteFile per pass */
static char   s_out[65536];
static size_t s_outn;
static void out_raw(const char* t, size_t n)
{
    if (s_outn + n > sizeof s_out) {
        DWORD wr; if (s_fh != INVALID_HANDLE_VALUE) WriteFile(s_fh, s_out, (DWORD)s_outn, &wr, NULL);
        s_outn = 0;
        if (n > sizeof s_out) n = sizeof s_out;
    }
    memcpy(s_out + s_outn, t, n); s_outn += n;
}
static void out_flush(void)
{
    if (s_outn && s_fh != INVALID_HANDLE_VALUE) { DWORD wr; WriteFile(s_fh, s_out, (DWORD)s_outn, &wr, NULL); }
    s_outn = 0;
}
PI_PRINTF(1, 2) static void outf(const char* fmt, ...)
{
    char b[1024];
    va_list a; va_start(a, fmt);
    int n = vsnprintf(b, sizeof b - 2, fmt, a);
    va_end(a);
    if (n < 0) return;
    if (n > (int)sizeof b - 3) n = (int)sizeof b - 3;
    b[n++] = '\r'; b[n++] = '\n';
    out_raw(b, (size_t)n);
}
/* "[hh:mm:ss.d] KIND    text" */
PI_PRINTF(3, 4) static void outl(double t, const char* kind, const char* fmt, ...)
{
    char ts[24], b[900];
    fmt_time(ts, sizeof ts, t);
    va_list a; va_start(a, fmt);
    vsnprintf(b, sizeof b, fmt, a);
    va_end(a);
    outf("%s %-7s %s", ts, kind, b);
}

/* ------------------------------------------------------------------ context */

static long sig_now(double* t)
{
    const long n = s_sig_n;
    if (!n) { *t = 0; return -1; }
    *t = s_sig[(n - 1) % PI_NSIG].t;
    return n - 1;
}

static void ctx_text(char* out, size_t n, long sig, double sig_t, double t, int bg, int paused)
{
    char name[32] = "";
    if (sig >= 0) {
        if (s_crashing ? TryAcquireSRWLockShared(&s_lock) : (AcquireSRWLockShared(&s_lock), 1)) {
            if (s_sig_n - sig <= PI_NSIG) memcpy(name, s_sig[sig % PI_NSIG].name, sizeof name);
            ReleaseSRWLockShared(&s_lock);
        }
        name[sizeof name - 1] = 0;
    }
    size_t k = 0;
    apf(out, n, &k, "%s", paused ? "game paused (menu open)" : "in game");
    if (bg && k < n) apf(out, n, &k, ", window in the background");
    if (name[0] && k < n) snprintf(out + k, n - k, "; last game event %s %.1f s before", name, (t - sig_t) / 1000.0);
}

static int window_is_ours(void)
{
#ifdef PS3RECOMP_UWP
    return 1;
#else
    HWND f = GetForegroundWindow();
    DWORD pid = 0;
    if (f) GetWindowThreadProcessId(f, &pid);
    return pid == GetCurrentProcessId();
#endif
}

/* ------------------------------------------------------------------ the render thread */

static double median16(const double* r, unsigned n)
{
    double a[16];
    memcpy(a, r, n * sizeof *a);
    for (unsigned i = 1; i < n; i++) {
        const double x = a[i]; unsigned j = i;
        while (j && a[j - 1] > x) { a[j] = a[j - 1]; j--; }
        a[j] = x;
    }
    return (n & 1) ? a[n / 2] : 0.5 * (a[n / 2 - 1] + a[n / 2]);
}

static double fps_target(void)
{
    static int env = -2; static opt_id id = -2;
    if (env == -2) { const char* e = getenv("FPS_CAP"); env = e ? atoi(e) : -1; }
    double v = env > 0 ? env : 0;
    if (env < 0) { if (id == -2) id = opt_find("fps_cap"); v = id >= 0 ? opt_f(id) : 0; }
    return v > 0 ? v : 30.0;              /* uncapped: the PS3's own 30 */
}

static int is_paused(void) { return options_intercepted(); }

static void burst_close(void)
{
    if (!R.b_open) return;
    pi_rec r; memset(&r, 0, sizeof r);
    r.kind = R_BURST; r.t = R.b_t0; r.u.b = R.b;
    q_push(&r);
    R.b_open = 0;
}

static void slow_close(void)
{
    if (!R.slow) return;
    pi_rec r; memset(&r, 0, sizeof r);
    r.kind = R_SLOW; r.t = R.slow_t0;
    r.u.s.dur_s = R.slow_sum / 1000.0;
    r.u.s.avg_fps = R.slow_sum > 0 ? R.slow_n * 1000.0 / R.slow_sum : 0;
    r.u.s.min_fps = R.slow_min; r.u.s.target = R.slow_target;
    q_push(&r);
    R.nslow++; R.slow_s += r.u.s.dur_s;
    R.slow = 0;
}

static unsigned hist_bucket(double ms) { return ms >= PI_HB - 1 ? PI_HB - 1 : (unsigned)ms; }

/* the frame time at or above which the slowest 1% of frames lie */
static double hist_p99(const unsigned* h, unsigned n)
{
    if (!n) return 0;
    unsigned want = n / 100 ? n / 100 : 1, acc = 0;
    for (int b = PI_HB - 1; b >= 0; b--) { acc += h[b]; if (acc >= want) return b + 1.0; }
    return 1.0;
}

static void minute_close(double t)
{
    if (!R.mn) { R.midx++; R.mt0 = t; return; }
    pi_rec r; memset(&r, 0, sizeof r);
    r.kind = R_MINUTE; r.t = t;
    r.u.m.idx = ++R.midx; r.u.m.frames = R.mn;
    r.u.m.avg_fps = R.msum > 0 ? R.mn * 1000.0 / R.msum : 0;
    const double p99 = hist_p99(R.mh, R.mn);
    r.u.m.low1_fps = p99 > 0 ? 1000.0 / p99 : 0;
    r.u.m.worst = R.mworst; r.u.m.nst = R.mst; r.u.m.nhi = R.mhi; r.u.m.nfr = R.mfr;
    q_push(&r);
    memset(R.mh, 0, sizeof R.mh);
    R.mn = R.mst = R.mhi = R.mfr = 0; R.msum = R.mworst = 0; R.mt0 = t;
}

void pi__frame_at(const pi_frame_info* f, double t);
void pi__frame_at(const pi_frame_info* f, double t)
{
    if (!s_on) return;
    const double iv = f->interval_ms;
    R.last_t = t;
    s_last_present_ms = t;
    if (!R.frames++) {
        pi_rec r; memset(&r, 0, sizeof r);
        r.kind = R_FIRST; r.t = t; q_push(&r);
        R.mt0 = R.wt0 = t;
        return;                                  /* no interval yet */
    }
    /* parts of this frame, beyond what each part usually costs */
    const double gpu = f->gpu_wait_ms, pres = f->present_ms, game = f->game_wait_ms;
    double rend = f->render_ms - f->compile_ms - f->pipeline_ms - f->gpu_wait_ms;
    if (rend < 0) rend = 0;
    double rec = iv - f->render_ms - game - pres - f->pace_ms - f->readback_ms;
    if (rec < 0) rec = 0;
    const double raw[C_N] = { f->compile_ms, f->pipeline_ms, f->readback_ms, gpu, pres, game, rend, rec };

    const double base = R.nr >= 4 ? median16(R.ring, R.nr) : iv;
    int kind = 0;
    if (R.warm >= 8 && iv >= 1.8 * base && iv - base >= 12.0)
        kind = iv >= 500.0 ? 3 : iv >= 100.0 ? 2 : 1;
    R.ring[R.nr < 16 ? R.nr++ : (R.frames % 16)] = iv;
    if (R.warm < 8) R.warm++;

    if (kind) {
        if (R.b_open && (t - R.b.t1 > 1000.0 || t - R.b_t0 > 5000.0)) burst_close();
        if (!R.b_open) {
            memset(&R.b, 0, sizeof R.b);
            R.b_open = 1; R.b_t0 = t - iv;
            R.b.base = base;
            R.b.sig = sig_now(&R.b.sig_t);
            R.b.bg = !window_is_ours();
            R.b.paused = is_paused();
        }
        pi_burst* b = &R.b;
        b->t1 = t; b->n++;
        if (iv > b->worst) b->worst = iv;
        if (kind == 1) b->nst++; else if (kind == 2) b->nhi++; else b->nfr++;
        for (int i = 0; i < C_N; i++) {
            const double typ = (i == C_COMPILE || i == C_PIPELINE || i == C_READBACK) ? 0 : R.ema[i];
            const double x = raw[i] - typ;
            if (x > 0) b->c[i] += x;
        }
        b->compiles += f->compiles; b->pipelines += f->pipelines; b->readbacks += f->readbacks;
        b->tex_up += f->tex_uploads; b->tex_new += f->tex_new; b->targets += f->new_targets;
        b->tex_mb += f->tex_mb;
        if (kind == 1) { R.mst++; R.nst++; } else if (kind == 2) { R.mhi++; R.nhi++; } else { R.mfr++; R.nfr++; }
    } else {
        for (int i = 0; i < C_N; i++) R.ema[i] += (raw[i] - R.ema[i]) * (1.0 / 16.0);
        if (R.b_open && t - R.b.t1 > 1000.0) burst_close();
    }

    /* the minute, the session */
    const unsigned hb = hist_bucket(iv);
    R.mh[hb]++; R.sh[hb]++;
    R.mn++; R.msum += iv; if (iv > R.mworst) R.mworst = iv;
    R.ssum += iv; if (iv > R.sworst) R.sworst = iv;
    if (t - R.mt0 >= 60000.0) minute_close(t);

    /* 10-s windows below the target */
    R.wn++; R.wsum += iv; R.wpaused += is_paused() ? 1u : 0u;
    if (t - R.wt0 >= 10000.0) {
        const double fps = R.wsum > 0 ? R.wn * 1000.0 / R.wsum : 0, tgt = fps_target();
        const int low = R.wpaused * 2 < R.wn && fps < 0.9 * tgt;
        if (low) {
            if (!R.slow) { R.slow = 1; R.slow_t0 = R.wt0; R.slow_sum = 0; R.slow_n = 0; R.slow_min = fps; R.slow_target = tgt; }
            R.slow_sum += R.wsum; R.slow_n += R.wn;
            if (fps < R.slow_min) R.slow_min = fps;
        } else slow_close();
        R.wt0 = t; R.wn = 0; R.wsum = 0; R.wpaused = 0;
    }
}

void pi_frame(const pi_frame_info* f)
{
    if (!s_on) return;
    pi__frame_at(f, now_ms());
}

/* ------------------------------------------------------------------ any thread */

void pi_signal(const char* name)
{
    if (!s_on || !name) return;
    const double t = now_ms();
    AcquireSRWLockExclusive(&s_lock);
    const long n = s_sig_n;
    snprintf(s_sig[n % PI_NSIG].name, sizeof s_sig[0].name, "%s", name);
    s_sig[n % PI_NSIG].t = t;
    s_sig_n = n + 1;
    ReleaseSRWLockExclusive(&s_lock);
}

void pi_note(const char* fmt, ...)
{
    if (!s_on) return;
    pi_rec r; memset(&r, 0, sizeof r);
    r.kind = R_NOTE; r.t = now_ms();
    va_list a; va_start(a, fmt);
    vsnprintf(r.text, sizeof r.text, fmt, a);
    va_end(a);
    q_push(&r);
    if (s_wake) SetEvent(s_wake);
}

static void shot_path(char* out, size_t n, int k)
{
    snprintf(out, n, "%s", s_path);
    char* e = strstr(out, "-issues.txt");
    if (!e) e = out + strlen(out);
    snprintf(e, n - (size_t)(e - out), "-mark%d.png", k);
}

void pi_set_mark_hook(void (*hook)(int, const char*)) { s_mark_hook = hook; }

int pi_mark(void)
{
    if (!s_on) return 0;
    const int k = (int)InterlockedIncrement(&s_marks);
    pi_rec r; memset(&r, 0, sizeof r);
    r.kind = R_MARK; r.t = now_ms();
    r.u.k.n = k; r.u.k.sig = sig_now(&r.u.k.sig_t);
    q_push(&r);
    if (s_mark_hook) {
        char p[MAX_PATH + 16];
        shot_path(p, sizeof p, k);
        s_mark_hook(k, p);
    }
    if (s_wake) SetEvent(s_wake);
    return k;
}

/* ------------------------------------------------------------------ the log */

static const char* const k_err[] = { "error", "fail", "fatal", "crash", "exception", "assert", "abort", "panic",
    "corrupt", "unhandled", "violation", "deadlock", "device removed", "device_removed", "out of memory", NULL };
static const char* const k_warn[] = { "warn", "unimplemented", "not implemented", "unsupported", "rejected",
    "refused", "timed out", "missing", "invalid", "mismatch", "cannot", "can't", "could not", "couldn't",
    "overflow", "underrun", "dropped", "not found", "stuck", NULL };
/* lines that match a word above and are known to be harmless */
static const char* const k_benign[] = { "[sema]", "[spu-pic]", "caches dropped", "prewarm done", "'unknown')",
    "(offline mode)", "ugc_message", "download_manifest", "[frametrace]", "[issues]", NULL };

/* the word at p (length n) counts: not "0 failed", "no error", "errors=0" */
static int word_counts(const char* line, const char* p, size_t n)
{
    if (p - line >= 2 && p[-1] == ' ' && p[-2] == '0' && (p - line == 2 || p[-3] < '0' || p[-3] > '9')) return 0;
    if (p - line >= 3 && !memcmp(p - 3, "no ", 3)) return 0;
    const char* e = p + n;
    while ((*e >= 'a' && *e <= 'z') || *e == '_') e++;
    if (*e == '=' || *e == ':') {
        e++;
        while (*e == ' ') e++;
        if (e[0] == '0' && !(e[1] >= '0' && e[1] <= '9') && e[1] != 'x') return 0;
    }
    return 1;
}

int pi__classify(const char* line);
int pi__classify(const char* line)
{
    char lo[320];
    size_t n = 0;
    for (; line[n] && n < sizeof lo - 1; n++) {
        char c = line[n];
        lo[n] = (c >= 'A' && c <= 'Z') ? (char)(c - 'A' + 'a') : c;
    }
    lo[n] = 0;
    for (int i = 0; k_benign[i]; i++) if (strstr(lo, k_benign[i])) return 0;
    for (int lvl = 2; lvl >= 1; lvl--) {
        const char* const* w = lvl == 2 ? k_err : k_warn;
        for (int i = 0; w[i]; i++)
            for (const char* p = strstr(lo, w[i]); p; p = strstr(p + 1, w[i]))
                if (word_counts(lo, p, strlen(w[i]))) return lvl;
    }
    return 0;
}

static unsigned long long norm_hash(const char* s)
{
    unsigned long long h = 1469598103934665603ull;
    int in_num = 0;
    for (; *s; s++) {
        char c = *s;
        const int digit = c >= '0' && c <= '9';
        const int hexl = (c >= 'a' && c <= 'f') || (c >= 'A' && c <= 'F');
        if (digit || (in_num && (hexl || c == 'x'))) { if (!in_num) { h = (h ^ '#') * 1099511628211ull; in_num = 1; } continue; }
        in_num = 0;
        h = (h ^ (unsigned char)c) * 1099511628211ull;
    }
    return h;
}

static void log_line(char* line, double t)
{
    const int lvl = pi__classify(line);
    if (!lvl) return;
    if (lvl == 2) { W.nerr++; W.m_err++; } else { W.nwarn++; W.m_warn++; }
    const unsigned long long h = norm_hash(line);
    unsigned i = (unsigned)(h % 512u);
    for (unsigned k = 0; k < 512; k++, i = (i + 1) % 512u) {
        if (W.tab[i].h == h && W.tab[i].count) { W.tab[i].count++; return; }
        if (!W.tab[i].count) break;
    }
    if (W.tab[i].count || W.nuniq >= 300) { W.hidden++; return; }
    W.nuniq++;
    W.tab[i].h = h; W.tab[i].count = 1; W.tab[i].level = lvl; W.tab[i].t = t;
    scrub(line, 1024);
    snprintf(W.tab[i].text, sizeof W.tab[i].text, "%s", line);
    outl(t, lvl == 2 ? "LOG-ERR" : "LOG", "%s", W.tab[i].text);
}

void pi__log_text(const char* data, size_t n, double t);
void pi__log_text(const char* data, size_t n, double t)
{
    for (size_t i = 0; i < n; i++) {
        const char c = data[i];
        if (c == '\n' || W.ncarry >= sizeof W.carry - 1) {
            W.carry[W.ncarry] = 0;
            if (W.ncarry && W.carry[W.ncarry - 1] == '\r') W.carry[W.ncarry - 1] = 0;
            char line[1024];
            snprintf(line, sizeof line, "%s", W.carry);
            log_line(line, t);
            W.ncarry = 0;
            if (c == '\n') continue;
        }
        W.carry[W.ncarry++] = c;
    }
}

static void log_poll(double t)
{
    if (!s_log_path[0]) return;
    if (!W.lf || W.lf == INVALID_HANDLE_VALUE) {
        W.lf = CreateFileA(s_log_path, GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE,
                           NULL, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, NULL);
        if (W.lf == INVALID_HANDLE_VALUE) return;
    }
    LARGE_INTEGER sz;
    if (!GetFileSizeEx(W.lf, &sz) || sz.QuadPart <= W.loff) return;
    static char buf[262144];
    LONG64 want = sz.QuadPart - W.loff;
    if (want > (LONG64)sizeof buf) {               /* more than 256 KB in 2 s: a log flood costs frames itself */
        outl(t, "WARN", "the log grew by %.1f MB in 2 s -- that much logging can cost frame rate by itself",
             (double)want / 1048576.0);
        W.loff = sz.QuadPart - (LONG64)sizeof buf;
        W.ncarry = 0;
        want = sizeof buf;
    }
    LARGE_INTEGER o; o.QuadPart = W.loff;
    SetFilePointerEx(W.lf, o, NULL, FILE_BEGIN);
    DWORD got = 0;
    if (!ReadFile(W.lf, buf, (DWORD)want, &got, NULL) || !got) return;
    W.loff += got;
    pi__log_text(buf, got, t);
}

/* ------------------------------------------------------------------ the header */

static void utf8_of(const WCHAR* w, char* out, int n)
{
    if (!WideCharToMultiByte(CP_UTF8, 0, w, -1, out, n, NULL, NULL)) out[0] = 0;
}

static void cpu_text(char* out, size_t n)
{
    int r[4]; char brand[49] = "";
    __cpuid(r, (int)0x80000000);
    if ((unsigned)r[0] >= 0x80000004u) {
        for (int i = 0; i < 3; i++) { __cpuid(r, (int)(0x80000002u + (unsigned)i)); memcpy(brand + 16 * i, r, 16); }
        brand[48] = 0;
    }
    char* b = brand; while (*b == ' ') b++;
    for (size_t k = strlen(b); k && b[k - 1] == ' '; k--) b[k - 1] = 0;
    unsigned cores = 0, effc = 0; int hybrid = 0, cls0 = -1;
    DWORD len = 0;
    GetLogicalProcessorInformationEx(RelationProcessorCore, NULL, &len);
    char* buf = len ? (char*)malloc(len) : NULL;
    if (buf && GetLogicalProcessorInformationEx(RelationProcessorCore, (PSYSTEM_LOGICAL_PROCESSOR_INFORMATION_EX)buf, &len)) {
        for (DWORD off = 0; off < len; ) {
            PSYSTEM_LOGICAL_PROCESSOR_INFORMATION_EX e = (PSYSTEM_LOGICAL_PROCESSOR_INFORMATION_EX)(buf + off);
            cores++;
            const int cls = e->Processor.EfficiencyClass;
            if (cls0 < 0) cls0 = cls; else if (cls != cls0) hybrid = 1;
            if (cls == 0) effc++;
            off += e->Size;
        }
    }
    free(buf);
#ifdef PS3RECOMP_UWP
    SYSTEM_INFO si_cpu;
    GetNativeSystemInfo(&si_cpu);
    const DWORD threads = si_cpu.dwNumberOfProcessors ? si_cpu.dwNumberOfProcessors : 1;
#else
    const DWORD threads = GetActiveProcessorCount(ALL_PROCESSOR_GROUPS);
#endif
    if (hybrid) snprintf(out, n, "%s (%u cores: %u performance + %u efficiency, %lu threads)", b[0] ? b : "unknown CPU",
                         cores, cores - effc, effc, (unsigned long)threads);
    else snprintf(out, n, "%s (%u cores, %lu threads)", b[0] ? b : "unknown CPU", cores, (unsigned long)threads);
}

static void os_text(char* out, size_t n)
{
    typedef LONG (WINAPI *rgv_fn)(PRTL_OSVERSIONINFOW);
    RTL_OSVERSIONINFOW v; memset(&v, 0, sizeof v); v.dwOSVersionInfoSize = sizeof v;
    rgv_fn f = (rgv_fn)(void*)GetProcAddress(GetModuleHandleW(L"ntdll.dll"), "RtlGetVersion");
    if (f && f(&v) == 0)
        snprintf(out, n, "Windows %s (%lu.%lu.%lu)", (v.dwMajorVersion == 10 && v.dwBuildNumber >= 22000) ? "11" :
                 v.dwMajorVersion == 10 ? "10" : "", (unsigned long)v.dwMajorVersion, (unsigned long)v.dwMinorVersion,
                 (unsigned long)v.dwBuildNumber);
    else snprintf(out, n, "Windows (version unknown)");
}

static void gpu_text(char* out, size_t n)
{
    if (!s_adapter) { snprintf(out, n, "unknown (the renderer did not report it)"); return; }
    DXGI_ADAPTER_DESC d; memset(&d, 0, sizeof d);
    char name[160];
    if (FAILED(IDXGIAdapter_GetDesc(s_adapter, &d))) { snprintf(out, n, "unknown"); return; }
    utf8_of(d.Description, name, sizeof name);
    LARGE_INTEGER umd; umd.QuadPart = 0;
    char drv[48] = "driver unknown";
    if (SUCCEEDED(IDXGIAdapter_CheckInterfaceSupport(s_adapter, &IID_IDXGIDevice, &umd)))
        snprintf(drv, sizeof drv, "driver %u.%u.%u.%u", (unsigned)HIWORD(umd.HighPart), (unsigned)LOWORD(umd.HighPart),
                 (unsigned)HIWORD(umd.LowPart), (unsigned)LOWORD(umd.LowPart));
    snprintf(out, n, "%s (%.1f GB video memory, %s)", name, (double)d.DedicatedVideoMemory / 1073741824.0, drv);
}

static void display_text(char* out, size_t n)
{
#ifdef PS3RECOMP_UWP
    snprintf(out, n, "CoreWindow (Xbox UWP)");
#else
    DEVMODEW dm; memset(&dm, 0, sizeof dm); dm.dmSize = sizeof dm;
    if (EnumDisplaySettingsW(NULL, ENUM_CURRENT_SETTINGS, &dm))
        snprintf(out, n, "%lux%lu at %lu Hz (the main monitor)", (unsigned long)dm.dmPelsWidth,
                 (unsigned long)dm.dmPelsHeight, (unsigned long)dm.dmDisplayFrequency);
    else snprintf(out, n, "unknown");
#endif
}

static void settings_lines(void)
{
    /* "settings  key=value, key=value, ..." in lines of about 100 columns */
    const int n = opt_count();
    char line[256]; size_t k = 0; int lines = 0;
    line[0] = 0;
    for (int i = 0; i < n; i++) {
        const opt_def* d = opt_def_of(i);
        if (!d || opt_is_default(i)) continue;
        char v[96]; opt_text(i, v, sizeof v);
        scrub(v, sizeof v);
        char item[200]; snprintf(item, sizeof item, "%s=%s", d->key, v);
        if (k && k + strlen(item) + 2 > 88) { outf("%-9s %s,", lines++ ? "" : "settings", line); k = 0; line[0] = 0; }
        apf(line, sizeof line, &k, "%s%s", k ? ", " : "", item);
    }
    if (k) outf("%-9s %s", lines++ ? "" : "settings", line);
    if (!lines) outf("settings  all at their defaults");
}

static void snap_settings(void)
{
    const int n = opt_count();
    if (!W.snap) { W.snap = (char (*)[72])calloc(256, sizeof *W.snap); if (!W.snap) return; }
    W.nsnap = n < 256 ? n : 256;
    for (int i = 0; i < W.nsnap; i++) opt_text(i, W.snap[i], sizeof W.snap[i]);
    W.gen = opt_generation();
}

static void write_header(void)
{
    char t[256];
    outf("inFamous 2 (ps3recomp) -- play session issues log");
    outf("To report a problem, send this file. Pressing F8 while playing marks the moment (\"something looked wrong here\").");
    outf("-------------------------------------------------------------------------------------------------");
    outf("build     %s", s_build[0] ? s_build : "unknown");
    SYSTEMTIME st; GetLocalTime(&st);
    outf("started   %04u-%02u-%02u %02u:%02u (local time)", st.wYear, st.wMonth, st.wDay, st.wHour, st.wMinute);
    cpu_text(t, sizeof t);     outf("cpu       %s", t);
    MEMORYSTATUSEX ms; ms.dwLength = sizeof ms;
    if (GlobalMemoryStatusEx(&ms))
        outf("memory    %.0f GB (%.1f GB free at start)", (double)ms.ullTotalPhys / 1073741824.0,
             (double)ms.ullAvailPhys / 1073741824.0);
    gpu_text(t, sizeof t);     outf("gpu       %s", t);
    os_text(t, sizeof t);      outf("os        %s", t);
    display_text(t, sizeof t); outf("display   %s", t);
    SYSTEM_POWER_STATUS ps;
    if (GetSystemPowerStatus(&ps) && ps.BatteryFlag != 128 && ps.BatteryFlag != 255)
        outf("power     %s", ps.ACLineStatus == 0 ? "ON BATTERY -- laptops slow down on battery" : "plugged in");
    settings_lines();
    snap_settings();
    outf("-------------------------------------------------------------------------------------------------");
    outf("Times are since the game started. STUTTER / HITCH / FREEZE: frames that took too long (under 0.1 s /");
    outf("under 0.5 s / longer), with what they spent the time on. SLOW: stretches under the frame-rate target.");
    outf("STALL: no new frame for seconds. MINUTE: each minute's frame rate. LOG: a problem line from the game's");
    outf("log. MARK: F8 was pressed. CRASH: the game crashed. END: the session's summary.");
    outf("-------------------------------------------------------------------------------------------------");
    W.header_done = 1;
}

/* ------------------------------------------------------------------ formatting the queue */

static int burst_cause(const pi_burst* b, char* out, size_t n)
{
    double excess = (b->worst - b->base) * (b->n ? 1.0 : 0.0);
    double tot = 0; for (int i = 0; i < C_N; i++) tot += b->c[i];
    if (excess < tot) excess = tot;
    int order[C_N]; for (int i = 0; i < C_N; i++) order[i] = i;
    for (int i = 1; i < C_N; i++) { int x = order[i], j = i; while (j && b->c[order[j - 1]] < b->c[x]) { order[j] = order[j - 1]; j--; } order[j] = x; }
    size_t k = 0; int shown = 0;
    out[0] = 0;
    for (int r = 0; r < C_N && shown < 3; r++) {
        const int i = order[r];
        if (b->c[i] < 4.0 || b->c[i] < 0.15 * excess) break;
        const unsigned cnt = i == C_COMPILE ? b->compiles : i == C_PIPELINE ? b->pipelines : i == C_READBACK ? b->readbacks : 0;
        if (cnt) apf(out, n, &k, "%s%s %u (%.0f ms)", shown ? ", " : "", k_cname[i], cnt, b->c[i]);
        else     apf(out, n, &k, "%s%s %.0f ms", shown ? ", " : "", k_cname[i], b->c[i]);
        shown++;
    }
    if ((b->tex_mb >= 4.0 || b->tex_new >= 4) && k < n)
        apf(out, n, &k, "%stexture uploads %u (%.1f MB, %u new)", shown ? ", " : "", b->tex_up, b->tex_mb, b->tex_new);
    if (b->targets && k < n) apf(out, n, &k, "%s%u new render targets", (shown || b->tex_mb >= 4.0) ? ", " : "", b->targets);
    /* the category the summary counts it under */
    const int top = order[0];
    /* uploads are not timed on their own (light trace): a render-thread frame that uploaded a lot is theirs */
    if (top == C_RENDER && (b->tex_mb >= 8.0 || b->tex_new >= 8) && b->c[top] >= 0.3 * excess) return C_N;
    if (b->c[top] >= 0.3 * excess && b->c[top] >= 4.0) return top;
    if (b->tex_mb >= 8.0 || b->tex_new >= 8) return C_N;           /* texture streaming */
    if (!shown && k < n) snprintf(out + k, n - k, "%snot in any measured part (Windows, another program, or the game's own threads)",
                                  k ? "; otherwise " : "");
    return C_N + 1;                                                /* unexplained */
}

static const char* cause_key(int c) { return c < C_N ? k_ckey[c] : c == C_N ? "texture" : "unexplained"; }
static const char* cause_name(int c) { return c < C_N ? k_cname[c] : c == C_N ? "texture streaming" : "unexplained"; }

static void sample_minute(char* out, size_t n)
{
    size_t k = 0;
    FILETIME c0, e0, kt, ut, now;
    GetSystemTimeAsFileTime(&now);
    if (GetProcessTimes(GetCurrentProcess(), &c0, &e0, &kt, &ut)) {
        const ULONG64 cpu = ((ULONG64)kt.dwHighDateTime << 32 | kt.dwLowDateTime) + ((ULONG64)ut.dwHighDateTime << 32 | ut.dwLowDateTime);
        const ULONG64 wall = (ULONG64)now.dwHighDateTime << 32 | now.dwLowDateTime;
        if (W.wall_last && wall > W.wall_last) {
#ifdef PS3RECOMP_UWP
            SYSTEM_INFO si_m;
            GetNativeSystemInfo(&si_m);
            const DWORD ncpus = si_m.dwNumberOfProcessors ? si_m.dwNumberOfProcessors : 1;
#else
            const DWORD ncpus = GetActiveProcessorCount(ALL_PROCESSOR_GROUPS);
#endif
            const double pct = 100.0 * (double)(cpu - W.cpu_last) / ((double)(wall - W.wall_last) * ncpus);
            apf(out, n, &k, " | cpu %.0f%%", pct);
        }
        W.cpu_last = cpu; W.wall_last = wall;
    }
    MEMORYSTATUSEX ms; ms.dwLength = sizeof ms;
    PROCESS_MEMORY_COUNTERS_EX pm; memset(&pm, 0, sizeof pm); pm.cb = sizeof pm;
    const int have_pm = K32GetProcessMemoryInfo(GetCurrentProcess(), (PROCESS_MEMORY_COUNTERS*)&pm, sizeof pm);
    if (GlobalMemoryStatusEx(&ms) && k < n) {
        apf(out, n, &k, " | ram %.1f GB used by the game, %.1f GB free",
                              have_pm ? (double)pm.PrivateUsage / 1073741824.0 : 0.0, (double)ms.ullAvailPhys / 1073741824.0);
        if (ms.ullAvailPhys < ms.ullTotalPhys / 12 && R.last_t >= W.next_mem_note) {
            W.next_mem_note = R.last_t + 600000.0;
            pi_note("low on system memory (%.1f of %.0f GB free): Windows may page the game out -- expect stutter",
                    (double)ms.ullAvailPhys / 1073741824.0, (double)ms.ullTotalPhys / 1073741824.0);
        }
    }
    if (s_adapter3 && k < n) {
        DXGI_QUERY_VIDEO_MEMORY_INFO vi;
        if (SUCCEEDED(IDXGIAdapter3_QueryVideoMemoryInfo(s_adapter3, 0, DXGI_MEMORY_SEGMENT_GROUP_LOCAL, &vi))) {
            apf(out, n, &k, " | vram %.1f of %.1f GB budget", (double)vi.CurrentUsage / 1073741824.0,
                                  (double)vi.Budget / 1073741824.0);
            if (vi.CurrentUsage > vi.Budget && R.last_t >= W.next_mem_note) {
                W.next_mem_note = R.last_t + 600000.0;
                pi_note("video memory over budget (%.1f of %.1f GB): textures get paged -- expect stutter; a lower "
                        "resolution scale or texture setting helps", (double)vi.CurrentUsage / 1073741824.0,
                        (double)vi.Budget / 1073741824.0);
            }
        }
    }
}

static void write_rec(const pi_rec* r)
{
    char ctx[200], cause[400];
    switch (r->kind) {
    case R_FIRST:
        outl(r->t, "INFO", "first frame on screen");
        break;
    case R_BURST: {
        const pi_burst* b = &r->u.b;
        const int c = burst_cause(b, cause, sizeof cause);
        W.cause_n[c]++;
        ctx_text(ctx, sizeof ctx, b->sig, b->sig_t, r->t, b->bg, b->paused);
        const char* kind = b->nfr ? "FREEZE" : b->nhi ? "HITCH" : "STUTTER";
        if (b->n == 1)
            outl(r->t, kind, "%.0f ms frame (normal %.0f ms) -- %s | %s {cause=%s worst=%.0f n=1 base=%.1f}",
                 b->worst, b->base, cause, ctx, cause_key(c), b->worst, b->base);
        else
            outl(r->t, kind, "%u slow frames in %.1f s, worst %.0f ms (normal %.0f ms) -- %s | %s {cause=%s worst=%.0f n=%u base=%.1f}",
                 b->n, (b->t1 - r->t) / 1000.0, b->worst, b->base, cause, ctx, cause_key(c), b->worst, b->n, b->base);
        break;
    }
    case R_MINUTE: {
        char smp[200]; smp[0] = 0;
        sample_minute(smp, sizeof smp);
        char lg[64] = "";
        if (W.m_err || W.m_warn) snprintf(lg, sizeof lg, " | log +%u errors +%u warnings", W.m_err, W.m_warn);
        W.m_err = W.m_warn = 0;
        outl(r->t, "MINUTE", "%d: %.1f fps, 1%% low %.1f, worst %.0f ms, %u stutters %u hitches %u freezes%s%s",
             r->u.m.idx, r->u.m.avg_fps, r->u.m.low1_fps, r->u.m.worst, r->u.m.nst, r->u.m.nhi, r->u.m.nfr, smp, lg);
        break;
    }
    case R_SLOW:
        outl(r->t, "SLOW", "%.0f s under the %.0f fps target: %.1f fps on average, %.1f at the lowest {dur=%.0f avg=%.1f target=%.0f}",
             r->u.s.dur_s, r->u.s.target, r->u.s.avg_fps, r->u.s.min_fps, r->u.s.dur_s, r->u.s.avg_fps, r->u.s.target);
        break;
    case R_NOTE: {
        char t[sizeof r->text];
        memcpy(t, r->text, sizeof t);
        scrub(t, sizeof t);
        outl(r->t, "NOTE", "%s", t);
        break;
    }
    case R_MARK: {
        char p[MAX_PATH + 16];
        shot_path(p, sizeof p, r->u.k.n);
        const char* b = strrchr(p, '\\');
        ctx_text(ctx, sizeof ctx, r->u.k.sig, r->u.k.sig_t, r->t, 0, 0);
        outl(r->t, "MARK", "#%d: F8 pressed%s%s | %s", r->u.k.n, s_mark_hook ? " -- screenshot " : "",
             s_mark_hook ? (b ? b + 1 : p) : "", ctx);
        break;
    }
    }
}

static void drain(void)
{
    static pi_rec batch[64];
    for (;;) {
        unsigned n = 0, drop;
        AcquireSRWLockExclusive(&s_lock);
        while (s_qh != s_qt && n < 64) batch[n++] = s_q[s_qh++ % PI_QN];
        drop = s_qdrop; s_qdrop = 0;
        ReleaseSRWLockExclusive(&s_lock);
        if (drop) outf("(%u entries were dropped: this log's writer fell behind)", drop);
        for (unsigned i = 0; i < n; i++) write_rec(&batch[i]);
        if (n < 64) break;
    }
}

static void stall_check(double t)
{
    const double last = s_last_present_ms;
    if (last <= 0) return;                         /* no frame yet: the boot */
    if (last != W.stall_seen) { W.stall_seen = last; W.stall_lvl = 0; return; }
    const double gap = t - last;
    char ctx[200];
    double st; const long sig = sig_now(&st);
    if (gap >= 15000.0 && W.stall_lvl < 2) {
        W.stall_lvl = 2;
        ctx_text(ctx, sizeof ctx, sig, st, t, !window_is_ours(), is_paused());
        outl(t, "STALL", "still no new frame after %.0f s -- the game may have frozen | %s {gap=%.0f}", gap / 1000.0, ctx, gap);
    } else if (gap >= 3000.0 && W.stall_lvl < 1) {
        W.stall_lvl = 1;
        ctx_text(ctx, sizeof ctx, sig, st, t, !window_is_ours(), is_paused());
        outl(t, "STALL", "no new frame for %.0f s so far | %s {gap=%.0f}", gap / 1000.0, ctx, gap);
    }
}

static void settings_check(double t)
{
    if (!W.snap || opt_generation() == W.gen) return;
    W.gen = opt_generation();
    const int n = opt_count() < 256 ? opt_count() : 256;
    for (int i = 0; i < n; i++) {
        char v[72]; opt_text(i, v, sizeof v);
        if (i < W.nsnap && !strcmp(v, W.snap[i])) continue;
        const opt_def* d = opt_def_of(i);
        char a[72], b[72];
        snprintf(a, sizeof a, "%s", i < W.nsnap ? W.snap[i] : "");
        snprintf(b, sizeof b, "%s", v);
        scrub(a, sizeof a); scrub(b, sizeof b);
        if (d) outl(t, "SETTING", "%s: %s -> %s", d->key, a, b);
        memcpy(W.snap[i], v, sizeof W.snap[i]);
    }
    if (n > W.nsnap) W.nsnap = n;
}

void pi__pump(double t);
void pi__pump(double t)
{
    if (!W.header_done) write_header();
    drain();
    log_poll(t);
    stall_check(t);
    settings_check(t);
    out_flush();
}

static DWORD WINAPI writer_main(LPVOID p)
{
    (void)p;
    /* lowest CPU, I/O and memory priority; efficiency cores (EcoQoS) where the CPU has them */
    SetThreadPriority(GetCurrentThread(), THREAD_MODE_BACKGROUND_BEGIN);
    {
        typedef BOOL (WINAPI *sti_fn)(HANDLE, int, LPVOID, DWORD);
        typedef HRESULT (WINAPI *std_fn)(HANDLE, PCWSTR);
        HMODULE k = GetModuleHandleW(L"kernel32.dll");
        sti_fn sti = (sti_fn)(void*)GetProcAddress(k, "SetThreadInformation");
        struct { ULONG version, control, state; } eco = { 1, 1, 1 };      /* THREAD_POWER_THROTTLING_EXECUTION_SPEED */
        if (sti) sti(GetCurrentThread(), 3 /* ThreadPowerThrottling */, &eco, sizeof eco);
        std_fn sd = (std_fn)(void*)GetProcAddress(k, "SetThreadDescription");
        if (sd) sd(GetCurrentThread(), L"play issues log");
    }
    WaitForSingleObject(s_gpu_ev, 8000);           /* the header names the GPU */
    while (!s_ending) {
        pi__pump(now_ms());
        WaitForSingleObject(s_wake, 2000);
    }
    pi__pump(now_ms());
    return 0;
}

/* ------------------------------------------------------------------ crashes */

static char s_cbuf[4096];
static void crash_write(const char* kind_text, const EXCEPTION_RECORD* er)
{
    if (s_fh == INVALID_HANDLE_VALUE) return;
    size_t k = 0;
    char ts[24]; fmt_time(ts, sizeof ts, now_ms());
    apf(s_cbuf, sizeof s_cbuf, &k, "%s CRASH   %s", ts, kind_text);
    if (er) {
        HMODULE m = NULL; WCHAR wn[MAX_PATH]; char mn[MAX_PATH] = "?";
        if (GetModuleHandleExW(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT,
                               (LPCWSTR)er->ExceptionAddress, &m) && GetModuleFileNameW(m, wn, MAX_PATH)) {
            const WCHAR* b = wcsrchr(wn, L'\\');
            utf8_of(b ? b + 1 : wn, mn, sizeof mn);
        }
        apf(s_cbuf, sizeof s_cbuf, &k, " (0x%08lX) at %s+0x%llX", (unsigned long)er->ExceptionCode, mn,
                              (unsigned long long)((ULONG_PTR)er->ExceptionAddress - (ULONG_PTR)m));
        if (er->ExceptionCode == EXCEPTION_ACCESS_VIOLATION && er->NumberParameters >= 2)
            apf(s_cbuf, sizeof s_cbuf, &k, ", %s 0x%llX",
                                  er->ExceptionInformation[0] == 1 ? "writing" : er->ExceptionInformation[0] == 8 ? "executing" : "reading",
                                  (unsigned long long)er->ExceptionInformation[1]);
    }
    apf(s_cbuf, sizeof s_cbuf, &k, ", thread %lu\r\n", (unsigned long)GetCurrentThreadId());
    char ctx[200]; double st; const long sig = sig_now(&st);
    ctx_text(ctx, sizeof ctx, sig, st, now_ms(), 0, 0);
    apf(s_cbuf, sizeof s_cbuf, &k, "             %s\r\n", ctx);
    DWORD wr; WriteFile(s_fh, s_cbuf, (DWORD)k, &wr, NULL);
}

static void crash_dump(EXCEPTION_POINTERS* ep)
{
    typedef BOOL (WINAPI *mdw_fn)(HANDLE, DWORD, HANDLE, int, void*, void*, void*);
    if (!s_dbghelp) return;
    mdw_fn mdw = (mdw_fn)(void*)GetProcAddress(s_dbghelp, "MiniDumpWriteDump");
    if (!mdw) return;
    char p[MAX_PATH + 16];
    snprintf(p, sizeof p, "%s", s_path);
    char* e = strstr(p, "-issues.txt"); if (!e) e = p + strlen(p);
    snprintf(e, sizeof p - (size_t)(e - p), "-crash.dmp");
    HANDLE f = CreateFileA(p, GENERIC_WRITE, 0, NULL, CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL, NULL);
    if (f == INVALID_HANDLE_VALUE) return;
    struct { DWORD tid; EXCEPTION_POINTERS* ep; BOOL client; } mei = { GetCurrentThreadId(), ep, FALSE };
    const int type = 0x00000000 /* Normal */ | 0x00001000 /* WithThreadInfo */ | 0x00000020 /* WithUnloadedModules */;
    const BOOL ok = mdw(GetCurrentProcess(), GetCurrentProcessId(), f, type, ep ? &mei : NULL, NULL, NULL);
    CloseHandle(f);
    const char* b = strrchr(p, '\\');
    size_t k = 0;
    apf(s_cbuf, sizeof s_cbuf, &k, "             %s %s\r\n", ok ? "minidump:" : "no minidump (write failed):", b ? b + 1 : p);
    DWORD wr; WriteFile(s_fh, s_cbuf, (DWORD)k, &wr, NULL);
}

static LONG WINAPI crash_filter(EXCEPTION_POINTERS* ep)
{
    static volatile long once;
    if (s_on && !InterlockedExchange(&once, 1)) {
        s_crashing = 1;
        crash_write("the game crashed:", ep ? ep->ExceptionRecord : NULL);
        crash_dump(ep);
    }
    return s_prev_filter ? s_prev_filter(ep) : EXCEPTION_CONTINUE_SEARCH;
}

static void on_abort(int sig)
{
    (void)sig;
    static volatile long once;
    if (s_on && !InterlockedExchange(&once, 1)) crash_write("the game stopped itself (abort)", NULL);
    signal(SIGABRT, SIG_DFL);
}

/* ------------------------------------------------------------------ start / end */

static void scrub_init(void)
{
    GetCurrentDirectoryA(sizeof s_root, s_root);
    const char* e;
    if ((e = getenv("USERPROFILE"))) snprintf(s_profile, sizeof s_profile, "%s", e);
    if ((e = getenv("USERNAME")))    snprintf(s_user, sizeof s_user, "%s", e);
    if ((e = getenv("COMPUTERNAME"))) snprintf(s_pc, sizeof s_pc, "%s", e);
}

static int open_file(const char* path)
{
    snprintf(s_path, sizeof s_path, "%s", path);
    HANDLE h = CreateFileA(path, GENERIC_WRITE, FILE_SHARE_READ, NULL, CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL, NULL);
    if (h == INVALID_HANDLE_VALUE) return 0;
    CloseHandle(h);
    s_fh = CreateFileA(path, FILE_APPEND_DATA | SYNCHRONIZE, FILE_SHARE_READ | FILE_SHARE_DELETE, NULL, OPEN_EXISTING,
                       FILE_ATTRIBUTE_NORMAL, NULL);
    return s_fh != INVALID_HANDLE_VALUE;
}

static void pi_atexit(void) { pi_end("the game exited"); }

int pi_start(const char* path, const char* build)
{
    if (s_on || s_ended || !path || !*path) return 0;
    QueryPerformanceFrequency(&s_qf); QueryPerformanceCounter(&s_q0);
    if (!open_file(path)) return 0;
    snprintf(s_build, sizeof s_build, "%s", build ? build : "");
    scrub_init();
    s_wake = CreateEventW(NULL, FALSE, FALSE, NULL);
    if (!s_gpu_ev) s_gpu_ev = CreateEventW(NULL, TRUE, s_adapter ? TRUE : FALSE, NULL);
    s_dbghelp = LoadLibraryExW(L"dbghelp.dll", NULL, LOAD_LIBRARY_SEARCH_SYSTEM32);
    s_on = 1;
    s_prev_filter = SetUnhandledExceptionFilter(crash_filter);
    signal(SIGABRT, on_abort);
    atexit(pi_atexit);
    s_thread = CreateThread(NULL, 64 * 1024, writer_main, NULL, STACK_SIZE_PARAM_IS_A_RESERVATION, NULL);
    fprintf(stderr, "[issues] play session problems -> %s\n", path);
    return 1;
}

int pi__test_start(const char* path, const char* root, const char* profile, const char* user, const char* pc);
int pi__test_start(const char* path, const char* root, const char* profile, const char* user, const char* pc)
{
    QueryPerformanceFrequency(&s_qf); QueryPerformanceCounter(&s_q0);
    if (!open_file(path)) return 0;
    snprintf(s_build, sizeof s_build, "test");
    snprintf(s_root, sizeof s_root, "%s", root); snprintf(s_profile, sizeof s_profile, "%s", profile);
    snprintf(s_user, sizeof s_user, "%s", user); snprintf(s_pc, sizeof s_pc, "%s", pc);
    s_on = 1;                                      /* no writer thread: the test pumps */
    return 1;
}

int pi_active(void) { return s_on != 0; }

void pi_set_log(const char* path)
{
    if (path) snprintf(s_log_path, sizeof s_log_path, "%s", path);
}

void pi_set_adapter(void* a)
{
    if (!a || s_adapter) return;
    IUnknown* u = (IUnknown*)a;
    if (FAILED(IUnknown_QueryInterface(u, &IID_IDXGIAdapter, (void**)&s_adapter))) { s_adapter = NULL; return; }
    if (FAILED(IUnknown_QueryInterface(u, &IID_IDXGIAdapter3, (void**)&s_adapter3))) s_adapter3 = NULL;
    if (!s_gpu_ev) s_gpu_ev = CreateEventW(NULL, TRUE, TRUE, NULL);
    else SetEvent(s_gpu_ev);
}

static void hms(char* out, size_t n, double ms)
{
    const unsigned long long s = (unsigned long long)(ms / 1000.0);
    if (s >= 3600) snprintf(out, n, "%llu h %02llu min", s / 3600, s / 60 % 60);
    else snprintf(out, n, "%llu min %02llu s", s / 60, s % 60);
}

void pi_end(const char* how)
{
    if (!s_on || InterlockedExchange(&s_ended, 1)) return;
    const double t = now_ms();
    burst_close();
    slow_close();
    s_ending = 1;
    if (s_thread) {                                /* the writer's last pass, then the summary here */
        SetEvent(s_wake);
        WaitForSingleObject(s_thread, 3000);
    }
    if (!W.header_done) write_header();
    drain();
    log_poll(t);
    char d[48]; hms(d, sizeof d, t);
    outl(t, "END", "%s, after %s", how ? how : "session ended", d);
    const unsigned long long fr = R.frames > 1 ? R.frames - 1 : 0;
    const double p99 = hist_p99(R.sh, (unsigned)(fr > 0xFFFFFFFFull ? 0xFFFFFFFFull : fr));
    outf("             frames %llu, average %.1f fps, 1%% low %.1f fps, worst frame %.0f ms", fr,
         R.ssum > 0 ? (double)fr * 1000.0 / R.ssum : 0.0, p99 > 0 ? 1000.0 / p99 : 0.0, R.sworst);
    outf("             stutters %u, hitches %u, freezes %u, slow stretches %u (%.0f s), marks %ld", R.nst, R.nhi, R.nfr,
         R.nslow, R.slow_s, s_marks);
    {
        char c[400]; size_t k = 0; c[0] = 0;
        for (int i = 0; i < C_N + 2; i++)
            if (W.cause_n[i]) apf(c, sizeof c, &k, "%s%s %u", k ? ", " : "", cause_name(i), W.cause_n[i]);
        if (k) outf("             slow frames by cause: %s", c);
    }
    outf("             log: %u error lines, %u warning lines (%u kinds%s)", W.nerr, W.nwarn, W.nuniq,
         W.hidden ? ", more not listed" : "");
    /* the most repeated log problems */
    for (int shown = 0; shown < 10; shown++) {
        int best = -1;
        for (int i = 0; i < 512; i++)
            if (W.tab[i].count > 1 && (best < 0 || W.tab[i].count > W.tab[best].count)) best = i;
        if (best < 0) break;
        outf("             x%-6u %s", W.tab[best].count, W.tab[best].text);
        W.tab[best].count = 1;
    }
    out_flush();
    s_on = 0;
    if (s_fh != INVALID_HANDLE_VALUE) { CloseHandle(s_fh); s_fh = INVALID_HANDLE_VALUE; }
}

#else  /* !_WIN32: not yet -- the hooks compile to nothing */
int  pi_start(const char* path, const char* build) { (void)path; (void)build; return 0; }
int  pi_active(void) { return 0; }
void pi_set_log(const char* path) { (void)path; }
void pi_set_adapter(void* a) { (void)a; }
void pi_frame(const pi_frame_info* f) { (void)f; }
void pi_signal(const char* name) { (void)name; }
void pi_note(const char* fmt, ...) { (void)fmt; }
int  pi_mark(void) { return 0; }
void pi_set_mark_hook(void (*hook)(int, const char*)) { (void)hook; }
void pi_end(const char* how) { (void)how; }
#endif
