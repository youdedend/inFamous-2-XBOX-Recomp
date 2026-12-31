/* test_rthread.c -- R1's render-thread hand-off (rsx_rthread.h) under stress, the backend's pattern:
 *   the producer fills a packet and one of two record buffers, kicks, then writes the next batch into the OTHER
 *   buffer while the job reads its own; it drains before it reads the job's results or touches the job's buffer.
 * Checks: every kick runs exactly one job; jobs never overlap; a job sees exactly the packet and records written
 * before its kick; its buffer does not change under it; the producer sees the job's results after the drain;
 * drains with nothing in flight return at once; stop joins and a new start works; a job that SendMessages to the
 * producer's window is answered inside the drain (run_window). Planted faults (-DRTT_MUTANT=1:
 * the drain does not wait; =2: the producer writes into the job's buffer; =3: the drain waits without a pump,
 * so the window test deadlocks and its watchdog fails it) must fail.
 *   clang-cl /nologo /O1 -I libs/video libs/video/tests/test_rthread.c
 */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#pragma comment(lib, "user32.lib")
#if RTT_MUTANT == 1
#define rtt_drain rtt_drain_real
#endif
#include "rsx_rthread.h"
#if RTT_MUTANT == 1
#undef rtt_drain
static void rtt_drain(RtThread* t) { (void)t; }   /* planted fault: returns at once */
#endif
#if RTT_MUTANT == 3
static void rtt_drain_wait(RtThread* t)   /* planted fault: the old drain, waiting without a pump */
{
    if (!t->th) return;
    while (InterlockedCompareExchange(&t->busy, 0, 0)) WaitForSingleObject(t->done, INFINITE);
}
#define rtt_drain rtt_drain_wait
#endif

#define NREC 512
typedef struct { unsigned seq; unsigned n; const unsigned* rec; } Packet;
static unsigned s_buf[2][NREC];
static Packet s_pk;
static volatile LONG s_in_job;
static unsigned long long s_result;       /* the job's output: the records' sum, plus seq */
static unsigned s_seen_seq;
static unsigned long long s_bad_overlap, s_bad_packet, s_bad_changed;
static unsigned s_rng = 12345;
static unsigned rnd(void) { s_rng = s_rng * 1103515245u + 12345u; return s_rng >> 8; }
static void spin(unsigned n) { for (volatile unsigned i = 0; i < n; i++) { } }

static unsigned long long sum(const unsigned* r, unsigned n)
{
    unsigned long long s = 0;
    for (unsigned i = 0; i < n; i++) s = s * 31u + r[i];
    return s;
}
static void job(void* arg)
{
    (void)arg;
    if (InterlockedIncrement(&s_in_job) != 1) s_bad_overlap++;
    const Packet p = s_pk;
    /* the records are a function of the seq: the job sees what was written before the kick */
    for (unsigned i = 0; i < p.n; i++) if (p.rec[i] != p.seq * 7919u + i) { s_bad_packet++; break; }
    const unsigned long long a = sum(p.rec, p.n);
    static unsigned jr = 777;                            /* the job's own random state */
    jr = jr * 1103515245u + 12345u;
    spin((jr >> 8) % 4000);                              /* the replay's time: the producer runs meanwhile */
    if (sum(p.rec, p.n) != a) s_bad_changed++;           /* nobody wrote the job's buffer */
    s_result = a + p.seq;
    s_seen_seq = p.seq;
    InterlockedDecrement(&s_in_job);
}
static int run(int rounds, int fault2)
{
    RtThread t; memset(&t, 0, sizeof t);
    if (!rtt_start(&t, job, NULL, L"test", THREAD_PRIORITY_NORMAL)) { printf("FAIL: no thread\n"); return 1; }
    int cur = 0, fails = 0;
    unsigned long long expect = 0; unsigned prev = 0; int have_prev = 0;
    for (int k = 1; k <= rounds; k++) {
        rtt_drain(&t);                                     /* render_frame's start */
        if (have_prev) {                                   /* the previous job's results */
            if (s_seen_seq != prev || s_result != expect) fails++;
        }
        unsigned* rec = s_buf[cur];
        const unsigned n = 1u + rnd() % NREC;
        for (unsigned i = 0; i < n; i++) rec[i] = (unsigned)k * 7919u + i;   /* the prepass's last writes */
        s_pk.seq = (unsigned)k; s_pk.n = n; s_pk.rec = rec;
        expect = sum(rec, n) + (unsigned)k; prev = (unsigned)k; have_prev = 1;
        rtt_kick(&t);
        cur ^= 1;                                          /* the next batch records into the other buffer */
        unsigned* nx = fault2 ? s_buf[cur ^ 1] : s_buf[cur];
        const unsigned m = rnd() % NREC;
        for (unsigned i = 0; i < m; i++) nx[i] = rnd();    /* the walker records meanwhile */
        if ((rnd() & 63u) == 0) rtt_drain(&t);             /* a readback / report measure: an extra drain */
        if ((rnd() & 1023u) == 0) { rtt_drain(&t); rtt_drain(&t); }   /* drains with nothing in flight */
    }
    rtt_drain(&t);
    if (s_seen_seq != prev || s_result != expect) fails++;
    const unsigned long long jobs = t.jobs;
    rtt_stop(&t);
    if (jobs != (unsigned long long)rounds) { printf("jobs %llu != kicks %d\n", jobs, rounds); fails++; }
    /* a new thread after a stop */
    if (!rtt_start(&t, job, NULL, L"test2", THREAD_PRIORITY_NORMAL)) fails++;
    s_pk.seq = 1; s_pk.n = 1; s_buf[0][0] = 7919u; s_pk.rec = s_buf[0];
    rtt_kick(&t); rtt_drain(&t);
    if (s_seen_seq != 1 || s_result != 7919ull + 1) fails++;
    rtt_stop(&t);
    printf("rounds %d: result mismatches %d, overlapping jobs %llu, stale packets %llu, buffers changed under a job %llu,"
           " drains that waited %llu\n", rounds, fails, s_bad_overlap, s_bad_packet, s_bad_changed, t.n_wait);
    return fails || s_bad_overlap || s_bad_packet || s_bad_changed;
}
/* The window test: the producer owns a window, and some jobs SendMessage to it and wait for the reply (a Present
 * that talks to the window thread). Every drain must still return, each message handled once, on the producer's
 * thread, inside the drain (never a posted message: one posted to the window before each kick stays queued). A
 * watchdog fails the test if a drain never returns (-DRTT_MUTANT=3: the drain only waits -- it must time out). */
static HWND s_win;
static DWORD s_main_tid;
static volatile LONG s_sent_handled, s_wrong_thread, s_posted_handled;
static unsigned s_send_every;
static LRESULT CALLBACK wproc(HWND h, UINT m, WPARAM w, LPARAM l)
{
    if (m == WM_APP + 1) { if (GetCurrentThreadId() != s_main_tid) s_wrong_thread++; s_sent_handled++; return 7; }
    if (m == WM_APP + 2) { s_posted_handled++; return 0; }
    return DefWindowProcW(h, m, w, l);
}
static volatile LONG s_send_bad;
static void send_job(void* arg)
{
    (void)arg;
    static unsigned k = 0;
    if (++k % s_send_every == 0) {
        if (SendMessageW(s_win, WM_APP + 1, 0, 0) != 7) s_send_bad++;
    } else spin(2000);
}
static DWORD WINAPI watchdog(LPVOID p)
{
    Sleep((DWORD)(uintptr_t)p);
    printf("FAIL: a drain did not return within %lu ms (the window test)\ntest_rthread: FAIL\n",
           (unsigned long)(uintptr_t)p);
    fflush(stdout);
    ExitProcess(3);
    return 0;
}
static int run_window(int rounds)
{
    s_main_tid = GetCurrentThreadId();
    WNDCLASSW wc; memset(&wc, 0, sizeof wc);
    wc.lpfnWndProc = wproc; wc.hInstance = GetModuleHandleW(NULL); wc.lpszClassName = L"rtt_test";
    RegisterClassW(&wc);
    s_win = CreateWindowExW(0, L"rtt_test", L"", 0, 0, 0, 0, 0, HWND_MESSAGE, NULL, wc.hInstance, NULL);
    if (!s_win) { printf("FAIL: no window\n"); return 1; }
    RtThread t; memset(&t, 0, sizeof t);
    if (!rtt_start(&t, send_job, NULL, L"test-window", THREAD_PRIORITY_NORMAL)) { printf("FAIL: no thread\n"); return 1; }
    HANDLE wd = CreateThread(NULL, 0, watchdog, (LPVOID)(uintptr_t)60000, 0, NULL);
    s_send_every = 25;
    int posted = 0;
    for (int k = 1; k <= rounds; k++) {
        if (PostMessageW(s_win, WM_APP + 2, 0, 0)) posted++;   /* input the drain must leave queued */
        rtt_kick(&t);
        rtt_drain(&t);
    }
    const unsigned long long jobs = t.jobs, pumped = t.n_pumped;
    rtt_stop(&t);
    TerminateThread(wd, 0); CloseHandle(wd);
    const LONG sent = s_sent_handled, posted_in_drain = s_posted_handled;
    MSG m; while (PeekMessageW(&m, NULL, 0, 0, PM_REMOVE)) DispatchMessageW(&m);   /* the producer's own pump */
    const int expect_sent = rounds / (int)s_send_every;
    const int fails = (jobs != (unsigned long long)rounds) + (sent != expect_sent) + (s_wrong_thread != 0) +
                      (s_send_bad != 0) + (posted_in_drain != 0) + (s_posted_handled != posted) + (pumped == 0);
    printf("window: rounds %d, jobs %llu, sent messages handled %ld of %d (wrong thread %ld, bad replies %ld), posted"
           " messages handled inside drains %ld (later %ld of %d), drains that pumped %llu\n", rounds, jobs, sent,
           expect_sent, s_wrong_thread, s_send_bad, posted_in_drain, s_posted_handled, posted, pumped);
    DestroyWindow(s_win);
    return fails;
}
int main(void)
{
#if RTT_MUTANT == 2
    const int f2 = 1;
#else
    const int f2 = 0;
#endif
    int bad = run(200000, f2);
    bad |= run_window(200);
    printf(bad ? "test_rthread: FAIL\n" : "test_rthread: all passed\n");
    return bad;
}
