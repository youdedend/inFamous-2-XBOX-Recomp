/* rsx_rthread.h -- R1's render thread: one job in flight, handed over by one producer (the FIFO walker) and drained
 * by it (rsx_d3d12_backend.c RENDER_THREAD; tests/test_rthread.c).
 *
 * The producer writes the job's inputs, then rtt_kick: SetEvent publishes every write before it to the thread,
 * which runs fn(arg) once per kick. rtt_drain returns only when no job is in flight; the thread's writes made in
 * fn are visible to the producer after it (the thread's interlocked release of `busy`, the producer's interlocked
 * read). The producer never kicks while a job is in flight (it drains first). rtt_stop drains, stops and joins. No
 * job runs after rtt_stop; a thread that cannot be made leaves rtt_start returning 0 (the caller runs the job
 * itself). Windows only.
 *
 * `done` is an auto-reset event the thread sets after every job, after it released `busy`; the drain waits on it
 * only while `busy` reads 1 and re-reads `busy` after every wake. A late SetEvent of the previous job (the producer
 * saw busy 0, kicked, and the thread's SetEvent came after) is one spurious wake of the next drain, never a missed
 * one: every release of `busy` is followed by a SetEvent.
 *
 * The producer owns the game window. A Present on the thread may, in some DXGI modes (an exclusive-fullscreen or
 * mode change -- the backend uses neither), send a message to the window's thread and wait for it; a drain that
 * only waited would then never return. So a drain that has waited RTT_PUMP_MS with the job still in flight waits
 * with MsgWaitForMultipleObjectsEx and dispatches SENT messages only (PeekMessage PM_QS_SENDMESSAGE): no posted
 * message -- input, hotkeys, menu commands, the modal timer that ticks the frame clock -- is taken from the queue,
 * so nothing re-enters the frame loop from inside a drain. A normal drain (a replay and its Present end within a
 * few ms) dispatches nothing, as before; `n_pumped` counts the drains that reached the pumping wait. */
#ifndef RSX_RTHREAD_H
#define RSX_RTHREAD_H
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <windows.h>
#ifndef RTT_PUMP_MS
#define RTT_PUMP_MS 50
#endif

typedef struct {
    HANDLE th, go, done;
    volatile LONG busy, stop;
    void (*fn)(void* arg);
    void* arg;
    volatile double busy_s;        /* seconds in fn (the thread's own count; never reset: read and diffed) */
    volatile unsigned long long jobs;   /* jobs run (the thread's) */
    unsigned long long n_wait;     /* drains that found a job in flight (the producer's) */
    double wait_s;                 /* seconds the producer waited in those */
    unsigned long long n_pumped;   /* drains that waited RTT_PUMP_MS and pumped sent messages */
    LARGE_INTEGER qf;
} RtThread;

static double rtt_now(const RtThread* t)
{
    LARGE_INTEGER c; QueryPerformanceCounter(&c);
    return (double)c.QuadPart / (double)t->qf.QuadPart;
}
static DWORD WINAPI rtt_main(LPVOID p)
{
    RtThread* t = (RtThread*)p;
    for (;;) {
        WaitForSingleObject(t->go, INFINITE);
        if (InterlockedCompareExchange(&t->stop, 0, 0)) break;
        const double t0 = rtt_now(t);
        t->fn(t->arg);
        t->busy_s = t->busy_s + (rtt_now(t) - t0);   /* aligned 8-byte stores: the producer reads whole values */
        t->jobs = t->jobs + 1;
        InterlockedExchange(&t->busy, 0);   /* release: fn's writes before it */
        SetEvent(t->done);                  /* after the release (auto-reset: a late one is one spurious wake) */
    }
    return 0;
}
/* 1 when the thread runs (or already ran); 0: the caller runs its jobs itself */
static int rtt_start(RtThread* t, void (*fn)(void*), void* arg, const wchar_t* name, int prio)
{
    if (t->th) return 1;
    QueryPerformanceFrequency(&t->qf);
    t->fn = fn; t->arg = arg; t->busy = 0; t->stop = 0;
    t->go = CreateEventA(NULL, FALSE, FALSE, NULL);
    t->done = CreateEventA(NULL, FALSE, FALSE, NULL);   /* auto-reset */
    if (t->go && t->done) t->th = CreateThread(NULL, 0, rtt_main, t, 0, NULL);
    if (!t->th) {
        if (t->go) CloseHandle(t->go);
        if (t->done) CloseHandle(t->done);
        t->go = t->done = NULL;
        return 0;
    }
    SetThreadPriority(t->th, prio);
    {   typedef HRESULT (WINAPI *SetDesc)(HANDLE, PCWSTR);
        SetDesc sd = (SetDesc)(void*)GetProcAddress(GetModuleHandleA("kernel32.dll"), "SetThreadDescription");
        if (sd && name) sd(t->th, name); }
    return 1;
}
static int rtt_busy(RtThread* t) { return t->th && InterlockedCompareExchange(&t->busy, 0, 0) != 0; }
/* The producer: no job in flight when this returns. A short spin first (a replay ends within ~1-2 ms), then the
 * event; past RTT_PUMP_MS, the event or a sent message (dispatched here, see above). */
static void rtt_drain(RtThread* t)
{
    if (!t->th || !InterlockedCompareExchange(&t->busy, 0, 0)) return;
    const double t0 = rtt_now(t);
    for (int i = 0; i < 4000 && InterlockedCompareExchange(&t->busy, 0, 0); i++) YieldProcessor();
    int pumped = 0;
    while (InterlockedCompareExchange(&t->busy, 0, 0)) {
        if (!pumped) {
            const double left_ms = RTT_PUMP_MS - 1e3 * (rtt_now(t) - t0);
            if (left_ms > 0.0) { WaitForSingleObject(t->done, (DWORD)left_ms + 1u); continue; }
            pumped = 1; t->n_pumped++;
        }
#ifdef PS3RECOMP_UWP
        WaitForSingleObject(t->done, INFINITE);
#else
        const DWORD r = MsgWaitForMultipleObjectsEx(1, &t->done, INFINITE, QS_SENDMESSAGE, MWMO_INPUTAVAILABLE);
        if (r == WAIT_OBJECT_0 + 1) { MSG m; PeekMessageW(&m, NULL, 0, 0, PM_NOREMOVE | PM_QS_SENDMESSAGE); }
#endif
    }
    t->n_wait++; t->wait_s += rtt_now(t) - t0;
}
/* The producer, with no job in flight (drained): run fn(arg) on the thread. */
static void rtt_kick(RtThread* t)
{
    if (InterlockedCompareExchange(&t->busy, 0, 0)) rtt_drain(t);   /* (never: the caller drained) */
    InterlockedExchange(&t->busy, 1);
    SetEvent(t->go);                                                  /* publishes the inputs */
}
static void rtt_stop(RtThread* t)
{
    if (!t->th) return;
    rtt_drain(t);
    InterlockedExchange(&t->stop, 1);
    SetEvent(t->go);
    WaitForSingleObject(t->th, 5000);
    CloseHandle(t->th); CloseHandle(t->go); CloseHandle(t->done);
    t->th = t->go = t->done = NULL;
}
#endif /* RSX_RTHREAD_H */
