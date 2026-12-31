/*
 * test_ss_roundtrip -- save states M4c: the in-process load end to end, on
 * synthetic guest threads over the REAL kernel objects and thread table (the
 * world of ss_test_world.inc), with guest main and an SPU host thread:
 *
 *   rt  ROUND TRIPS while the world runs: guest main (tid 1, on the host
 *       thread that plays the process's main thread) and a consumer pass
 *       values through a semaphore and an event queue; two threads hand off
 *       through an lwmutex and two lwconds; a third sleeps in short usleeps;
 *       an SPU host thread counts in guest memory. A SELFTEST is taken again
 *       and again (capture A, discard every thread -- main to its root and
 *       the load gate, the SPU to its discard root --, restore, verify,
 *       recreate, release). Every one must load, its fidelity check find
 *       every section equal, and the computation end exactly as an
 *       uninterrupted run does (the results are worked out here, in C).
 *   ab  SAVE A, RUN TO B, LOAD A: main and a second thread take turns through
 *       a word in guest memory, polling with usleep; a sleeper and the SPU
 *       count. A is saved and held; the world runs on to B; A is loaded
 *       (verified). Compared: the fidelity check (the state right after the
 *       restore is A's: every section equal); the progress at B is past A's
 *       and the iterations between them run twice (main's host-side count);
 *       and the results at the end are an uninterrupted run's. Only guest
 *       memory and the thread table carry state here (no kernel object whose
 *       restore is not written yet), so the load is exact.
 *   kobj SAVE A, CHANGE EVERY KERNEL OBJECT, LOAD A (KOBJ / KMEM's teardown
 *       and restore): at A a semaphore holds 2, an event queue 3 events with
 *       its ring's head moved on, a port is connected, an event flag holds
 *       0x5, one lwmutex is taken and another free (and lwmutex / lwcond
 *       registry entries wrap round the end of their tables), and a thread
 *       waits in sys_lwcond_wait (registered as a waiter). Between A and B all of that
 *       changes -- values, events, the lwmutex holders, the waiter woken and
 *       gone -- and new objects appear: a semaphore, a queue, an lwmutex
 *       taken at a new address, an lwcond, a thread, and the ones a save
 *       refuses (a running lv2 timer, a sys_mutex held, a sys_cond). After
 *       the load (verified: every section equal): A's values, A's events in
 *       order, A's holders, the new objects gone (the timer's thread
 *       stopped), the allocators where A left them (the lwcond id, the stack
 *       bump), and the waiter resumes in its exact wait: one signal (which
 *       only reaches a registered waiter) ends it with the value then given.
 * The default runs all three, each in a child process.
 *
 * Build and run from external/ps3recomp (the ppu_sysprx.cpp line first: it
 * compiles against the lifter's generated header, the project's
 * generated/ppu/ppu_recomp.h):
 *   clang-cl /nologo /c /O1 /w /EHsc -std:c++20 -D_CRT_SECURE_NO_WARNINGS -Iinclude
 *            -I../../generated/ppu -Iruntime/ppu -Iruntime/syscalls runtime/ppu/ppu_sysprx.cpp
 *   clang-cl /nologo /O1 /w /EHsc -std:c++20 -D_CRT_SECURE_NO_WARNINGS -Iinclude
 *            runtime/savestate/tests/test_ss_roundtrip.cpp ppu_sysprx.obj
 *            runtime/syscalls/sys_ppu_thread.c runtime/syscalls/sys_semaphore.c
 *            runtime/syscalls/sys_mutex.c runtime/syscalls/sys_cond.c runtime/syscalls/sys_timer.c
 *            runtime/syscalls/sys_event.c runtime/savestate/ss_core.c runtime/savestate/ss_state.c
 *            runtime/savestate/ss_ui.c /Fe:test_ss_roundtrip.exe && test_ss_roundtrip.exe
 * Exit status 0 = pass.
 */
#include "ss_test_world.inc"
#include <setjmp.h>

/* ---------------- guest memory ---------------- */
enum : uint32_t {
    PARAM = DATA + 0x0000,          /* sem, port, queue, N, N2, N3, LWM, CF, CE */
    H_MAIN = DATA + 0x0100, H_CONS = DATA + 0x0108, H_LW = DATA + 0x0110, SLEEPS = DATA + 0x0118,
    PROG = DATA + 0x0120, TURN = DATA + 0x0128, X = DATA + 0x0130, Y = DATA + 0x0138,
    FLAG = DATA + 0x0140, VAL = DATA + 0x0148, SPU_CNT = DATA + 0x0150, SPU_DONE = DATA + 0x0158,
    EVTBUF = DATA + 0x0200, LWM_EA = DATA + 0x0300, CF_EA = DATA + 0x0340, CE_EA = DATA + 0x0380,
    /* kobj */
    STAGE = DATA + 0x0160, WREADY = DATA + 0x0168, FLAG2 = DATA + 0x0170, VAL2 = DATA + 0x0178, X2 = DATA + 0x0180,
    LWM1_EA = DATA + 0x03C0, LWM3_EA = DATA + 0x0400, LWM5_EA = DATA + 0x0440, CB_EA = DATA + 0x0480,
    CC_EA = DATA + 0x04C0, EVTBUF2 = DATA + 0x0600,
    /* five lwmutexes whose registry hash is the last slot but three (0xFFFC), so the fifth wraps round to
     * slot 0; five lwconds the same in theirs (0xFFC) -- 0x10000 / 0x1000 apart, same hash */
    WRAP_LWM = 0x008142BCu, WRAP_LWC = 0x008602BCu,
};
static uint64_t PRMV(int i) { return vm_read64(PARAM + 8u * (uint32_t)i); }
enum { P_SEM, P_PORT, P_QUEUE, P_N, P_N2, P_N3, P_NAB };
static const uint64_t FNV = 0x100000001B3ull;
static const HleFn *F_LOCK, *F_UNLOCK, *F_WAIT, *F_SIGNAL;

/* ---------------- the bodies ---------------- */
enum : uint32_t {
    B_PROD = G_BODY, B_CONS = G_BODY + 0x1000, B_LWCONS = G_BODY + 0x2000, B_LWPROD = G_BODY + 0x3000,
    B_SLEEP = G_BODY + 0x4000, B_PING = G_BODY + 0x5000, B_PONG = G_BODY + 0x6000,
    B_IDLE = G_BODY + 0x7000, B_LWWAIT = G_BODY + 0x8000,
};
/* rt, guest main: for i < N: sem_wait; h = h*31 + i + 1; send(i, h); usleep(500) */
static void body_prod(ppu_context* ctx, uint32_t ra)
{
    switch (ra) {
    case 0: break; case B_PROD + 0x10: goto L1; case B_PROD + 0x20: goto L2; case B_PROD + 0x30: goto L3;
    default: abort();
    }
    frame_push(ctx);
    R(30) = 0; R(29) = 0;
    while (R(30) < PRMV(P_N)) {
        R(3) = PRMV(P_SEM); R(4) = 0;
        SC(SYS_SEMAPHORE_WAIT, B_PROD + 0x10);
L1:
        R(29) = R(29) * 31 + R(30) + 1;
        vm_write64(PROG, R(30) + 1);
        R(3) = PRMV(P_PORT); R(4) = R(30); R(5) = R(29); R(6) = 0;
        SC(SYS_EVENT_PORT_SEND, B_PROD + 0x20);
L2:
        R(3) = 500;
        SC(SYS_TIMER_USLEEP, B_PROD + 0x30);
L3:
        R(30)++;
    }
    vm_write64(H_MAIN, R(29));
    frame_pop(ctx);
}
/* rt, consumer: for i < N: receive (i, h) in r5, r6; fold; sem_post */
static void body_cons(ppu_context* ctx, uint32_t ra)
{
    switch (ra) { case 0: break; case B_CONS + 0x10: goto L1; case B_CONS + 0x20: goto L2; default: abort(); }
    frame_push(ctx);
    R(30) = 0; R(29) = 0;
    while (R(30) < PRMV(P_N)) {
        R(3) = PRMV(P_QUEUE); R(4) = EVTBUF; R(5) = 0;
        SC(SYS_EVENT_QUEUE_RECEIVE, B_CONS + 0x10);
L1:
        R(29) = (R(29) ^ R(5)) * FNV + R(6);
        R(3) = PRMV(P_SEM); R(4) = 1;
        SC(SYS_SEMAPHORE_POST, B_CONS + 0x20);
L2:
        R(30)++;
    }
    vm_write64(H_CONS, R(29));
    frame_pop(ctx);
}
/* rt, the lwcond hand-off: the consumer takes VAL when FLAG is 1 ... */
static void body_lwcons(ppu_context* ctx, uint32_t ra)
{
    switch (ra) {
    case 0: break; case B_LWCONS + 0x10: goto L1; case B_LWCONS + 0x20: goto L2; case B_LWCONS + 0x30: goto L3;
    case B_LWCONS + 0x40: goto L4; default: abort();
    }
    frame_push(ctx);
    R(30) = 0; R(29) = 0;
    while (R(30) < PRMV(P_N2)) {
        R(3) = LWM_EA; R(4) = 0;
        HLE(F_LOCK, B_LWCONS + 0x10);
L1:
        while (vm_read32(FLAG) != 1) {
            R(3) = CF_EA; R(4) = 0;
            HLE(F_WAIT, B_LWCONS + 0x20);
L2:         ;
        }
        R(29) = R(29) * 131 + vm_read32(VAL);
        vm_write32(FLAG, 0);
        R(3) = CE_EA;
        HLE(F_SIGNAL, B_LWCONS + 0x30);
L3:
        R(3) = LWM_EA;
        HLE(F_UNLOCK, B_LWCONS + 0x40);
L4:
        R(30)++;
    }
    vm_write64(H_LW, R(29));
    frame_pop(ctx);
}
/* ... the producer puts i*7+1 there when FLAG is 0 */
static void body_lwprod(ppu_context* ctx, uint32_t ra)
{
    switch (ra) {
    case 0: break; case B_LWPROD + 0x10: goto L1; case B_LWPROD + 0x20: goto L2; case B_LWPROD + 0x30: goto L3;
    case B_LWPROD + 0x40: goto L4; default: abort();
    }
    frame_push(ctx);
    R(30) = 0;
    while (R(30) < PRMV(P_N2)) {
        R(3) = LWM_EA; R(4) = 0;
        HLE(F_LOCK, B_LWPROD + 0x10);
L1:
        while (vm_read32(FLAG) != 0) {
            R(3) = CE_EA; R(4) = 0;
            HLE(F_WAIT, B_LWPROD + 0x20);
L2:         ;
        }
        vm_write32(VAL, (uint32_t)(R(30) * 7 + 1));
        vm_write32(FLAG, 1);
        R(3) = CF_EA;
        HLE(F_SIGNAL, B_LWPROD + 0x30);
L3:
        R(3) = LWM_EA;
        HLE(F_UNLOCK, B_LWPROD + 0x40);
L4:
        R(30)++;
    }
    frame_pop(ctx);
}
/* the sleeper: N3 x usleep(700) */
static void body_sleep(ppu_context* ctx, uint32_t ra)
{
    switch (ra) { case 0: break; case B_SLEEP + 0x10: goto L1; default: abort(); }
    frame_push(ctx);
    R(30) = 0;
    while (R(30) < PRMV(P_N3)) {
        R(3) = 700;
        SC(SYS_TIMER_USLEEP, B_SLEEP + 0x10);
L1:
        R(30)++;
        vm_write64(SLEEPS, R(30));
    }
    frame_pop(ctx);
}
/* ab, guest main: for i < NAB: wait for TURN 0 (usleep polling); X = X*31 + i + 1; TURN = 1 */
static volatile LONG g_ping_iters;                    /* host-side: survives a load (the rewind shows) */
static void body_ping(ppu_context* ctx, uint32_t ra)
{
    switch (ra) { case 0: break; case B_PING + 0x10: goto L1; default: abort(); }
    frame_push(ctx);
    R(30) = 0;
    while (R(30) < PRMV(P_NAB)) {
        while (vm_read64(TURN) != 0) {
            R(3) = 300;
            SC(SYS_TIMER_USLEEP, B_PING + 0x10);
L1:         ;
        }
        vm_write64(X, vm_read64(X) * 31 + R(30) + 1);
        InterlockedIncrement(&g_ping_iters);
        R(30)++;
        vm_write64(PROG, R(30));
        vm_write64(TURN, 1);
    }
    frame_pop(ctx);
}
/* ab: for i < NAB: wait for TURN 1; Y = (Y ^ X) * FNV + i; TURN = 0 */
static void body_pong(ppu_context* ctx, uint32_t ra)
{
    switch (ra) { case 0: break; case B_PONG + 0x10: goto L1; default: abort(); }
    frame_push(ctx);
    R(30) = 0;
    while (R(30) < PRMV(P_NAB)) {
        while (vm_read64(TURN) != 1) {
            R(3) = 300;
            SC(SYS_TIMER_USLEEP, B_PONG + 0x10);
L1:         ;
        }
        vm_write64(Y, (vm_read64(Y) ^ vm_read64(X)) * FNV + R(30));
        R(30)++;
        vm_write64(TURN, 0);
    }
    frame_pop(ctx);
}
/* kobj, guest main: idle (usleep polling) until STAGE is 1 */
static void body_idle(ppu_context* ctx, uint32_t ra)
{
    switch (ra) { case 0: break; case B_IDLE + 0x10: goto L1; default: abort(); }
    frame_push(ctx);
    while (vm_read64(STAGE) != 1) {
        R(3) = 300;
        SC(SYS_TIMER_USLEEP, B_IDLE + 0x10);
L1:     ;
    }
    frame_pop(ctx);
}
/* kobj, the waiter: lock; WREADY; wait on the lwcond until FLAG2 is 1; X2 = VAL2; FLAG2 = 0; unlock */
static void body_lwwait(ppu_context* ctx, uint32_t ra)
{
    switch (ra) {
    case 0: break; case B_LWWAIT + 0x10: goto L1; case B_LWWAIT + 0x20: goto L2; case B_LWWAIT + 0x30: goto L3;
    default: abort();
    }
    frame_push(ctx);
    R(3) = LWM_EA; R(4) = 0;
    HLE(F_LOCK, B_LWWAIT + 0x10);
L1:
    vm_write32(WREADY, 1);
    while (vm_read32(FLAG2) != 1) {
        R(3) = CF_EA; R(4) = 0;
        HLE(F_WAIT, B_LWWAIT + 0x20);
L2:     ;
    }
    vm_write32(X2, vm_read32(VAL2));
    vm_write32(FLAG2, 0);
    R(3) = LWM_EA;
    HLE(F_UNLOCK, B_LWWAIT + 0x30);
L3:
    frame_pop(ctx);
}

static void bodies_register(void)
{
    entry_add(B_CONS, [](ppu_context* c) { body_cons(c, 0); });
    entry_add(B_LWCONS, [](ppu_context* c) { body_lwcons(c, 0); });
    entry_add(B_LWPROD, [](ppu_context* c) { body_lwprod(c, 0); });
    entry_add(B_SLEEP, [](ppu_context* c) { body_sleep(c, 0); });
    entry_add(B_PONG, [](ppu_context* c) { body_pong(c, 0); });
    ct_add(B_PROD + 0x10, B_PROD, cont_at<body_prod, B_PROD + 0x10>, G_SC, 0);
    ct_add(B_PROD + 0x20, B_PROD, cont_at<body_prod, B_PROD + 0x20>, G_SC, 0);
    ct_add(B_PROD + 0x30, B_PROD, cont_at<body_prod, B_PROD + 0x30>, G_SC, 0);
    ct_add(B_CONS + 0x10, B_CONS, cont_at<body_cons, B_CONS + 0x10>, G_SC, 0);
    ct_add(B_CONS + 0x20, B_CONS, cont_at<body_cons, B_CONS + 0x20>, G_SC, 0);
    ct_add(B_LWCONS + 0x10, B_LWCONS, cont_at<body_lwcons, B_LWCONS + 0x10>, G_HLE, 0);
    ct_add(B_LWCONS + 0x20, B_LWCONS, cont_at<body_lwcons, B_LWCONS + 0x20>, G_HLE, 0);
    ct_add(B_LWCONS + 0x30, B_LWCONS, cont_at<body_lwcons, B_LWCONS + 0x30>, G_HLE, 0);
    ct_add(B_LWCONS + 0x40, B_LWCONS, cont_at<body_lwcons, B_LWCONS + 0x40>, G_HLE, 0);
    ct_add(B_LWPROD + 0x10, B_LWPROD, cont_at<body_lwprod, B_LWPROD + 0x10>, G_HLE, 0);
    ct_add(B_LWPROD + 0x20, B_LWPROD, cont_at<body_lwprod, B_LWPROD + 0x20>, G_HLE, 0);
    ct_add(B_LWPROD + 0x30, B_LWPROD, cont_at<body_lwprod, B_LWPROD + 0x30>, G_HLE, 0);
    ct_add(B_LWPROD + 0x40, B_LWPROD, cont_at<body_lwprod, B_LWPROD + 0x40>, G_HLE, 0);
    ct_add(B_SLEEP + 0x10, B_SLEEP, cont_at<body_sleep, B_SLEEP + 0x10>, G_SC, 0);
    ct_add(B_PING + 0x10, B_PING, cont_at<body_ping, B_PING + 0x10>, G_SC, 0);
    ct_add(B_PONG + 0x10, B_PONG, cont_at<body_pong, B_PONG + 0x10>, G_SC, 0);
    entry_add(B_LWWAIT, [](ppu_context* c) { body_lwwait(c, 0); });
    ct_add(B_IDLE + 0x10, B_IDLE, cont_at<body_idle, B_IDLE + 0x10>, G_SC, 0);
    ct_add(B_LWWAIT + 0x10, B_LWWAIT, cont_at<body_lwwait, B_LWWAIT + 0x10>, G_HLE, 0);
    ct_add(B_LWWAIT + 0x20, B_LWWAIT, cont_at<body_lwwait, B_LWWAIT + 0x20>, G_HLE, 0);
    ct_add(B_LWWAIT + 0x30, B_LWWAIT, cont_at<body_lwwait, B_LWWAIT + 0x30>, G_HLE, 0);
}

/* ---------------- guest main: the process's main thread (ppu_loader.cpp's root) ---------------- */
static ppu_context g_main_ctx;
static jmp_buf g_main_root;
static void (*g_main_body)(ppu_context*, uint32_t);
static volatile LONG g_main_discards;
static unsigned __stdcall main_proc(void*)
{
    ppu_thread_register_main();
    memset(&g_main_ctx, 0, sizeof g_main_ctx);
    g_main_ctx.thread_id = 1;
    g_main_ctx.gpr[1] = MAIN_SP;
    g_ppu_main_ctx = &g_main_ctx;
    set_ppu_ops(GetCurrentThreadId());
    g_active_ctx = &g_main_ctx;
    ss_root_enter(&g_main_root, &g_main_ctx);
    switch (setjmp(g_main_root)) {
    case 0:
        g_main_body(&g_main_ctx, 0);
        drain(&g_main_ctx);
        break;
    case SS_ROOT_DISCARD:                 /* a load: wait at the gate, resume from the image's record */
        InterlockedIncrement(&g_main_discards);
        g_trampoline_fn = 0;
        g_ppu_bridge_depth = 0;
        g_active_ctx = &g_main_ctx;
        ss_root_load_run(1);
        break;
    default:
        abort();                          /* (P0 is not armed here) */
    }
    ss_root_leave();
    ss_transition_begin(SS_TR_PPU_THREAD);
    g_ppu_threads[0].state = PPU_THREAD_STATE_FINISHED;
    ss_transition_end(SS_TR_PPU_THREAD);
    return 0;
}

/* ---------------- an SPU host thread (lv2_register.c's shape) ---------------- */
struct FakeSpu { uint32_t id; };
static FakeSpu g_spu = { 0x2000 };
static volatile LONG g_spu_threads;
static void spu_describe(const void* c, ss_spu_desc* d)
{
    memset(d, 0, sizeof *d);
    d->spu_id = ((const FakeSpu*)c)->id;
    d->pc = vm_read32(SPU_CNT) & 0x3FFFC;
    d->image_id = 7;
}
static void spu_force(int) {}
static const ss_spu_ops k_spu_ops = { spu_describe, spu_force };
static uint32_t g_spu_n;
static unsigned __stdcall spu_proc(void* resumed)
{
    InterlockedIncrement(&g_spu_threads);
    ss_spu_thread_begin(&g_spu, g_spu.id, 0x1000, SS_SPU_LIFTED, &k_spu_ops);
    ss_transition_end(SS_TR_SPU_THREAD);
    jmp_buf discard;
    if (setjmp(discard) == SS_ROOT_DISCARD) return 0;    /* (ss_core unregistered it) */
    ss_spu_set_root(&discard);
    if (resumed) ss_load_gate_wait();
    for (;;) {
        const uint32_t n = vm_read32(SPU_CNT);
        if (n >= g_spu_n) break;
        vm_write32(SPU_CNT, n + 1);                        /* its work: a count in guest memory */
        const uint64_t t = ps3_qpc_us();
        while (ps3_qpc_us() - t < 200) YieldProcessor();
        if (SS_SPU_PENDING()) ss_spu_park_point(&g_spu, SS_SPU_AT_HOP);
    }
    ss_spu_set_root(NULL);
    ss_transition_begin(SS_TR_SPU_THREAD);
    vm_write32(SPU_DONE, 1);
    ss_spu_thread_end();
    ss_transition_end(SS_TR_SPU_THREAD);
    return 0;
}
static void spu_start(int resumed)
{
    ss_transition_begin(SS_TR_SPU_THREAD);                /* until it registers */
    HANDLE h = (HANDLE)_beginthreadex(NULL, 0, spu_proc, (void*)(intptr_t)resumed, 0, NULL);
    if (h) CloseHandle(h);
}
/* RECREATE (ss_set_spu_recreate): the SPU the restored guest memory says runs */
static int spu_recreate(char* why, size_t n)
{
    (void)why; (void)n;
    if (vm_read32(SPU_DONE)) return 0;
    spu_start(1);
    return 1;
}

/* ---------------- the modes ---------------- */
static int wait_until(uint64_t (*pred)(void), unsigned ms)
{
    const uint64_t end = now_ms() + ms;
    while (!pred()) { if (now_ms() > end) return 0; Sleep(2); }
    return 1;
}
static int g_tids[8], g_nt;
static uint64_t all_done(void)
{
    for (int i = 0; i < g_nt; i++) if (thread_state((unsigned)g_tids[i]) != PPU_THREAD_STATE_FINISHED) return 0;
    return g_ppu_threads[0].state == PPU_THREAD_STATE_FINISHED && vm_read32(SPU_DONE);
}
static void join_all(void) { for (int i = 0; i < g_nt; i++) hsc(sys_ppu_thread_join, (uint64_t)g_tids[i], 0); }
static uint64_t sleeps_expected(void) { return PRMV(P_N3); }

static int mode_rt(void)
{
    const uint64_t N = 3000, N2 = 100000, N3 = 3000;    /* (about 3 s each) */
    g_spu_n = 15000;
    vm_write64(PARAM + 8 * P_N, N); vm_write64(PARAM + 8 * P_N2, N2); vm_write64(PARAM + 8 * P_N3, N3);
    vm_write64(PARAM + 8 * P_SEM, mk(sys_semaphore_create, ATTR, 1, 1));
    const uint32_t q = mk(sys_event_queue_create, ATTR, 0x77, 64);
    vm_write32(ID_OUT, 0);
    hsc(sys_event_port_create, ID_OUT, 1, 0x5254ull);
    const uint32_t port = vm_read32(ID_OUT);
    CHECK(hsc(sys_event_port_connect_local, port, q) == 0, "connect");
    vm_write64(PARAM + 8 * P_PORT, port); vm_write64(PARAM + 8 * P_QUEUE, q);
    hhle(hle_by_name("sys_lwmutex_create"), LWM_EA, 0);
    hhle(hle_by_name("sys_lwcond_create"), CF_EA, LWM_EA);
    hhle(hle_by_name("sys_lwcond_create"), CE_EA, LWM_EA);

    g_main_body = body_prod;
    HANDLE hm = (HANDLE)_beginthreadex(NULL, 0, main_proc, NULL, 0, NULL);
    Sleep(20);
    g_tids[g_nt++] = (int)spawn(B_CONS, 0, "consumer");
    g_tids[g_nt++] = (int)spawn(B_LWCONS, 0, "lw consumer");
    g_tids[g_nt++] = (int)spawn(B_LWPROD, 0, "lw producer");
    g_tids[g_nt++] = (int)spawn(B_SLEEP, 0, "sleeper");
    spu_start(0);

    int loads = 0, refused = 0, bad = 0;
    unsigned spu_rec = 0;
    double pmax = 0, psum = 0;
    while (!all_done() && vm_read64(PROG) + 40 < N) {
        ss_request_result o;
        memset(&o, 0, sizeof o);
        const int r = request(SS_P_SELFTEST, SS_RQ_VERIFY, nullptr, 2.0, &o);
        if (r == 0) {
            loads++;
            spu_rec += o.spu_recreated;
            psum += o.pause_ms;
            if (o.pause_ms > pmax) pmax = o.pause_ms;
            CHECK(o.verified && o.verify_differ == 0, "round trip %d: fidelity check: %u of %u sections differ",
                  loads, o.verify_differ, o.verify_compared);
            if (!o.verified || o.verify_differ) bad++;
        } else {
            refused++;
            CHECK(r == SS_REASON_THREAD_BUSY || r == SS_REASON_TRANSITION,
                  "round trip refused for an unexpected reason %d (%s): %s", r, ss_reason_name(r), o.why);
        }
        Sleep(30);
    }
    printf("[rt] %d round trips loaded (%d refused), pause avg %.1f ms max %.1f ms; main discarded %ld time(s),"
           " the SPU recreated %u time(s)\n", loads, refused, loads ? psum / loads : 0.0, pmax, g_main_discards,
           spu_rec);
    CHECK(wait_until(all_done, 30000), "the world did not finish (main %d, SPU done %u)",
          g_ppu_threads[0].state, vm_read32(SPU_DONE));
    WaitForSingleObject(hm, 5000);
    uint64_t hm1 = 0, hc = 0, hl = 0;
    for (uint64_t i = 0; i < N; i++) { hm1 = hm1 * 31 + i + 1; hc = (hc ^ i) * FNV + hm1; }
    for (uint64_t i = 0; i < N2; i++) hl = hl * 131 + (i * 7 + 1);
    CHECK(vm_read64(H_MAIN) == hm1, "main's hash 0x%llX, not 0x%llX", (unsigned long long)vm_read64(H_MAIN),
          (unsigned long long)hm1);
    CHECK(vm_read64(H_CONS) == hc, "the consumer's hash 0x%llX, not 0x%llX", (unsigned long long)vm_read64(H_CONS),
          (unsigned long long)hc);
    CHECK(vm_read64(H_LW) == hl, "the lwcond hash 0x%llX, not 0x%llX", (unsigned long long)vm_read64(H_LW),
          (unsigned long long)hl);
    CHECK(vm_read64(SLEEPS) == sleeps_expected(), "%llu sleeps, not %llu", (unsigned long long)vm_read64(SLEEPS),
          (unsigned long long)sleeps_expected());
    CHECK(vm_read32(SPU_CNT) == g_spu_n, "the SPU counted %u, not %u", vm_read32(SPU_CNT), g_spu_n);
    CHECK(loads >= 10, "only %d round trips loaded", loads);
    CHECK(g_main_discards == loads, "main was discarded %ld times for %d loads", g_main_discards, loads);
    CHECK(spu_rec >= 1 && (long)spu_rec + 1 == g_spu_threads, "the SPU recreated %u times, %ld host threads",
          spu_rec, g_spu_threads);
    join_all();
    printf("[rt] results: main 0x%016llX consumer 0x%016llX lwcond 0x%016llX sleeps %llu spu %u -- %s\n",
           (unsigned long long)vm_read64(H_MAIN), (unsigned long long)vm_read64(H_CONS),
           (unsigned long long)vm_read64(H_LW), (unsigned long long)vm_read64(SLEEPS), vm_read32(SPU_CNT),
           g_fail ? "WRONG" : "as an uninterrupted run");
    return g_fail;
}

static uint64_t g_prog_cap;                           /* PROG at the last stop's capture hook */
static void on_capture_ab(void* u) { on_capture(u); g_prog_cap = vm_read64(PROG); }
static uint64_t g_wait_prog;
static uint64_t prog_reached(void) { return vm_read64(PROG) >= g_wait_prog; }

static int mode_ab(void)
{
    const uint64_t NAB = 1500, N3 = 1500;
    g_spu_n = 8000;
    vm_write64(PARAM + 8 * P_NAB, NAB); vm_write64(PARAM + 8 * P_N3, N3);
    g_ss_on_capture = on_capture_ab;
    g_main_body = body_ping;
    HANDLE hm = (HANDLE)_beginthreadex(NULL, 0, main_proc, NULL, 0, NULL);
    Sleep(20);
    g_tids[g_nt++] = (int)spawn(B_PONG, 0, "pong");
    g_tids[g_nt++] = (int)spawn(B_SLEEP, 0, "sleeper");
    spu_start(0);

    /* A: saved and held at a quarter of the way */
    g_wait_prog = NAB / 4;
    CHECK(wait_until(prog_reached, 20000), "no progress to A");
    ss_request_result o;
    memset(&o, 0, sizeof o);
    int r = request(SS_P_SAVE, SS_RQ_HOLD, nullptr, 5.0, &o);
    CHECK(r == 0 && ss_image_held(), "SAVE A: %d (%s) %s", r, ss_reason_name(r), o.why);
    const uint64_t prog_a = g_prog_cap;
    /* B: half way */
    g_wait_prog = NAB / 2;
    CHECK(wait_until(prog_reached, 20000), "no progress to B");
    memset(&o, 0, sizeof o);
    r = request(SS_P_LOAD, SS_RQ_VERIFY, ss_image_held(), 5.0, &o);
    const uint64_t prog_b = g_prog_cap;
    CHECK(r == 0, "LOAD A: %d (%s) %s", r, ss_reason_name(r), o.why);
    CHECK(o.verified && o.verify_compared > 0 && o.verify_differ == 0,
          "LOAD A: fidelity check %s, %u of %u sections differ", o.verified ? "ran" : "did not run",
          o.verify_differ, o.verify_compared);
    CHECK(o.ppu_recreated >= 2 && g_main_discards == 1, "LOAD A: %u PPU threads recreated, main discarded %ld",
          o.ppu_recreated, g_main_discards);
    CHECK(prog_b > prog_a, "B (%llu) is not past A (%llu)", (unsigned long long)prog_b, (unsigned long long)prog_a);
    printf("[ab] A saved at iteration %llu, loaded at B = %llu: pause %.1f ms (discard %.1f, teardown %.1f,"
           " restore %.1f, verify %.1f, recreate %.1f); %u PPU + %u SPU thread(s) recreated, %u sections equal\n",
           (unsigned long long)prog_a, (unsigned long long)prog_b, o.pause_ms, o.discard_ms, o.teardown_ms,
           o.restore_ms, o.verify_ms, o.recreate_ms, o.ppu_recreated, o.spu_recreated, o.verify_compared);
    CHECK(wait_until(all_done, 30000), "the world did not finish after the load (main %d)", g_ppu_threads[0].state);
    WaitForSingleObject(hm, 5000);
    uint64_t x = 0, y = 0;
    for (uint64_t i = 0; i < NAB; i++) { x = x * 31 + i + 1; y = (y ^ x) * FNV + i; }
    CHECK(vm_read64(X) == x && vm_read64(Y) == y, "X 0x%llX Y 0x%llX, not 0x%llX 0x%llX",
          (unsigned long long)vm_read64(X), (unsigned long long)vm_read64(Y), (unsigned long long)x,
          (unsigned long long)y);
    CHECK(vm_read64(SLEEPS) == N3, "%llu sleeps, not %llu", (unsigned long long)vm_read64(SLEEPS),
          (unsigned long long)N3);
    CHECK(vm_read32(SPU_CNT) == g_spu_n, "the SPU counted %u, not %u", vm_read32(SPU_CNT), g_spu_n);
    /* main ran every iteration once, and those between A and B twice */
    const long again = (long)g_ping_iters - (long)NAB;
    CHECK(again >= (long)(prog_b - prog_a) - 1 && again <= (long)(prog_b - prog_a) + 1,
          "main ran %ld iterations, %ld more than %llu; B - A = %llu", (long)g_ping_iters, again,
          (unsigned long long)NAB, (unsigned long long)(prog_b - prog_a));
    join_all();
    printf("[ab] results: X 0x%016llX Y 0x%016llX sleeps %llu spu %u; main ran %ld iterations (%ld again: B - A"
           " = %llu) -- %s\n", (unsigned long long)vm_read64(X), (unsigned long long)vm_read64(Y),
           (unsigned long long)vm_read64(SLEEPS), vm_read32(SPU_CNT), (long)g_ping_iters, again,
           (unsigned long long)(prog_b - prog_a), g_fail ? "WRONG" : "as an uninterrupted run");
    return g_fail;
}

/* ---------------- kobj: every kernel object changed between A and B ---------------- */
extern "C" {
int64_t sys_event_queue_tryreceive(ppu_context*);
int64_t sys_timer_create(ppu_context*);  int64_t sys_timer_connect_event_queue(ppu_context*);
int64_t sys_timer_start(ppu_context*);   int64_t sys_timer_stop(ppu_context*);
}
static const int64_t K_ESRCH = (int64_t)(int32_t)CELL_ESRCH;
/* an HLE call as guest thread `tid` (a second "host" holder for the lwmutexes) */
static uint64_t hhle_as(unsigned tid, const HleFn* f, uint64_t a0 = 0, uint64_t a1 = 0)
{
    ppu_context c;
    memset(&c, 0, sizeof c);
    c.thread_id = tid;
    c.gpr[3] = a0; c.gpr[4] = a1;
    f->fn(&c);
    return c.gpr[3];
}
static int64_t sem_value(uint32_t sem)
{
    vm_write32(ID_OUT, 0xDEADu);
    const int64_t r = hsc(sys_semaphore_get_value, sem, ID_OUT);
    return r ? r : (int64_t)(int32_t)vm_read32(ID_OUT);
}
/* events taken from queue q (up to 8, into EVTBUF2): how many, or the error */
static int64_t take_events(uint32_t q, int32_t max)
{
    vm_write32(ID_OUT, 0);
    const int64_t r = hsc(sys_event_queue_tryreceive, q, EVTBUF2, (uint64_t)max, ID_OUT);
    return r ? r : (int64_t)vm_read32(ID_OUT);
}
static unsigned g_wtid, g_t2;
static uint64_t waiter_ready(void) { return vm_read32(WREADY); }
static uint64_t waiter_done(void) { return thread_state(g_wtid) == PPU_THREAD_STATE_FINISHED; }
static uint64_t t2_done(void) { return thread_state(g_t2) == PPU_THREAD_STATE_FINISHED; }

static int mode_kobj(void)
{
    const HleFn* F_CREATE = hle_by_name("sys_lwmutex_create");
    const HleFn* F_TRY = hle_by_name("sys_lwmutex_trylock");
    const HleFn* F_CCREATE = hle_by_name("sys_lwcond_create");
    vm_write32(SPU_DONE, 1);                              /* (no SPU in this mode: nothing to recreate) */
    g_main_body = body_idle;
    HANDLE hm = (HANDLE)_beginthreadex(NULL, 0, main_proc, NULL, 0, NULL);
    Sleep(20);

    /* ---- A ---- */
    const uint32_t sem = mk(sys_semaphore_create, ATTR, 1, 5);
    hsc(sys_semaphore_post, sem, 1);                                       /* value 2 */
    const uint32_t q = mk(sys_event_queue_create, ATTR, 0x99, 8);
    vm_write32(ID_OUT, 0);
    hsc(sys_event_port_create, ID_OUT, 1, 0x4B4Full);
    const uint32_t port = vm_read32(ID_OUT);
    CHECK(hsc(sys_event_port_connect_local, port, q) == 0, "connect");
    for (uint64_t i = 0; i < 5; i++) hsc(sys_event_port_send, port, 100 + i, 200 + i, 300 + i);
    CHECK(take_events(q, 2) == 2, "two events taken at A");               /* head 2, count 3 */
    const uint32_t flag = mk(sys_event_flag_create, ATTR, 0x5);
    hhle(F_CREATE, LWM1_EA, 0);
    CHECK(hhle(F_LOCK, LWM1_EA, 0) == 0, "M1 taken at A");                /* held by tid 80 */
    hhle(F_CREATE, LWM_EA, 0);                                             /* the waiter's mutex */
    hhle(F_CREATE, LWM3_EA, 0);                                            /* free at A */
    hhle(F_CCREATE, CF_EA, LWM_EA);
    const uint32_t lwc_id_a = vm_read32(CF_EA + 4);
    /* registry entries that wrap round the end of the table (the capture's order must put each back
     * in its slot, or the capture after the load lists them differently): the odd ones taken */
    for (uint32_t i = 0; i < 5; i++) {
        hhle(F_CREATE, WRAP_LWM + 0x10000u * i, 0);
        if (i & 1) CHECK(hhle(F_LOCK, WRAP_LWM + 0x10000u * i, 0) == 0, "wrap lwmutex %u taken", i);
        hhle(F_SIGNAL, WRAP_LWC + 0x1000u * i);                           /* (a registry entry, no waiter) */
    }
    g_wtid = spawn(B_LWWAIT, 0, "lwcond waiter");
    CHECK(wait_until(waiter_ready, 5000), "the waiter did not start");
    Sleep(60);                                                             /* (into its lwcond wait) */
    const vm_stack_alloc stacks_a = g_vm_stack_alloc;
    seen_clear();
    ss_request_result o;
    memset(&o, 0, sizeof o);
    int r = request(SS_P_SAVE, SS_RQ_HOLD, nullptr, 5.0, &o);
    CHECK(r == 0 && ss_image_held(), "SAVE A: %d (%s) %s", r, ss_reason_name(r), o.why);
    CHECK(g_seen[g_wtid].valid && g_seen[g_wtid].at == SS_IN_WAIT && g_seen[g_wtid].num == SS_W_LWCOND,
          "the waiter is not parked in its lwcond wait at A (at %d, kind %u)", g_seen[g_wtid].at, g_seen[g_wtid].num);

    /* ---- B: every one of them changed, and new ones ---- */
    hsc(sys_semaphore_post, sem, 3);                                       /* value 5 */
    const uint32_t sem2 = mk(sys_semaphore_create, ATTR, 0, 3);
    CHECK(take_events(q, 8) == 3, "A's three events at B");
    hsc(sys_event_port_send, port, 900, 901, 902);
    const uint32_t q2 = mk(sys_event_queue_create, ATTR, 0x9A, 4);
    hsc(sys_event_flag_set, flag, 0xF0);
    hhle(F_UNLOCK, LWM1_EA);                                               /* M1 free */
    CHECK(hhle(F_LOCK, LWM3_EA, 0) == 0, "M3 taken at B");                /* M3 held */
    hhle(F_CREATE, LWM5_EA, 0);
    CHECK(hhle(F_LOCK, LWM5_EA, 0) == 0, "M5 taken at B");                /* a new registry slot, taken */
    hhle(F_CCREATE, CB_EA, LWM3_EA);                                       /* the lwcond id moves on */
    vm_write32(VAL2, 7);
    vm_write32(FLAG2, 1);
    hhle(F_SIGNAL, CF_EA);                                                 /* the waiter ends */
    CHECK(wait_until(waiter_done, 5000), "the waiter did not finish at B");
    CHECK(vm_read32(X2) == 7, "X2 %u at B, not 7", vm_read32(X2));
    vm_write64(PARAM + 8 * P_N3, 3);
    g_t2 = spawn(B_SLEEP, 0, "B's thread");                               /* a thread (and a stack) more */
    CHECK(wait_until(t2_done, 5000), "B's thread did not finish");
    const uint32_t tm = mk(sys_timer_create);
    hsc(sys_timer_connect_event_queue, tm, q2, 1, 2);
    CHECK(hsc(sys_timer_start, tm, 0, 1000) == 0, "the timer did not start");
    const uint32_t mx = mk(sys_mutex_create, ATTR);
    CHECK(hsc(sys_mutex_lock, mx, 0) == 0, "the sys_mutex not taken");
    const uint32_t cx = mk(sys_cond_create, mx, ATTR);
    Sleep(20);
    CHECK(g_vm_stack_alloc.next_addr != stacks_a.next_addr, "B's thread took no stack");

    /* ---- LOAD A ---- */
    memset(&o, 0, sizeof o);
    r = request(SS_P_LOAD, SS_RQ_VERIFY, ss_image_held(), 5.0, &o);
    CHECK(r == 0, "LOAD A: %d (%s) %s", r, ss_reason_name(r), o.why);
    CHECK(o.verified && o.verify_compared > 0 && o.verify_differ == 0,
          "LOAD A: fidelity check %s, %u of %u sections differ", o.verified ? "ran" : "did not run",
          o.verify_differ, o.verify_compared);
    printf("[kobj] loaded A: pause %.1f ms (teardown %.1f, restore %.1f, verify %.1f); %u PPU thread(s) recreated,"
           " %u sections equal\n", o.pause_ms, o.teardown_ms, o.restore_ms, o.verify_ms, o.ppu_recreated,
           o.verify_compared);

    /* A's values */
    CHECK(sem_value(sem) == 2, "semaphore %u holds %lld, not A's 2", sem, (long long)sem_value(sem));
    CHECK(sem_value(sem2) == K_ESRCH, "B's semaphore %u is still there (%lld)", sem2, (long long)sem_value(sem2));
    const int64_t ne = take_events(q, 8);
    CHECK(ne == 3, "queue %u hands out %lld event(s), not A's 3", q, (long long)ne);
    for (uint32_t i = 0; i < 3 && ne == 3; i++) {
        const uint32_t b = EVTBUF2 + 32u * i;
        CHECK(vm_read64(b) == 0x4B4Full && vm_read64(b + 8) == 102 + i && vm_read64(b + 16) == 202 + i &&
              vm_read64(b + 24) == 302 + i, "event %u: %llX %llu %llu %llu", i, (unsigned long long)vm_read64(b),
              (unsigned long long)vm_read64(b + 8), (unsigned long long)vm_read64(b + 16),
              (unsigned long long)vm_read64(b + 24));
    }
    CHECK(take_events(q2, 8) == K_ESRCH, "B's queue %u is still there", q2);
    vm_write64(ID_OUT, 0);
    CHECK(hsc(sys_event_flag_get, flag, ID_OUT) == 0 && vm_read64(ID_OUT) == 0x5, "the event flag holds 0x%llX",
          (unsigned long long)vm_read64(ID_OUT));
    /* A's lwmutex holders: M1 taken (by tid 80), M3 free; M5 (B's) gone with its slot */
    CHECK(hhle_as(81, F_TRY, LWM1_EA) != 0, "M1 is free after the load");
    CHECK(hhle_as(81, F_TRY, LWM3_EA) == 0, "M3 is still taken after the load");
    CHECK(hhle_as(81, F_TRY, LWM5_EA) == 0, "M5's slot kept B's count");
    hhle_as(81, F_UNLOCK, LWM3_EA);
    hhle_as(81, F_UNLOCK, LWM5_EA);
    for (uint32_t i = 0; i < 5; i++) {
        const uint64_t t = hhle_as(81, F_TRY, WRAP_LWM + 0x10000u * i);
        CHECK((t != 0) == ((i & 1) != 0), "wrap lwmutex %u: %s after the load", i, t ? "taken" : "free");
        if (!t) hhle_as(81, F_UNLOCK, WRAP_LWM + 0x10000u * i);
    }
    /* the allocators where A left them */
    hhle(F_CCREATE, CC_EA, LWM3_EA);
    CHECK(vm_read32(CC_EA + 4) == lwc_id_a + 1, "lwcond id 0x%X, not A's next 0x%X", vm_read32(CC_EA + 4),
          lwc_id_a + 1);
    CHECK(g_vm_stack_alloc.next_addr == stacks_a.next_addr, "the stack bump 0x%X, not A's 0x%X",
          g_vm_stack_alloc.next_addr, stacks_a.next_addr);
    CHECK(thread_state(g_t2) == PPU_THREAD_STATE_FREE, "B's thread's slot is %d", thread_state(g_t2));
    /* what a save refuses is gone: the timer (its thread stopped), the sys_mutex, the sys_cond */
    CHECK(hsc(sys_timer_stop, tm) == K_ESRCH, "the timer %u is still there", tm);
    CHECK(hsc(sys_mutex_lock, mx, 1000) == K_ESRCH, "the sys_mutex %u is still there", mx);
    CHECK(hsc(sys_cond_signal, cx) == K_ESRCH, "the sys_cond %u is still there", cx);

    /* the waiter is back in its wait, registered: one signal ends it */
    CHECK(thread_state(g_wtid) == PPU_THREAD_STATE_RUNNING, "the waiter's slot is %d", thread_state(g_wtid));
    vm_write32(VAL2, 9);
    vm_write32(FLAG2, 1);
    hhle(F_SIGNAL, CF_EA);
    CHECK(wait_until(waiter_done, 5000), "the waiter did not resume and finish (its registration lost?)");
    CHECK(vm_read32(X2) == 9, "X2 %u, not 9", vm_read32(X2));
    vm_write64(STAGE, 1);
    WaitForSingleObject(hm, 5000);
    CHECK(g_ppu_threads[0].state == PPU_THREAD_STATE_FINISHED, "main did not finish");
    hsc(sys_ppu_thread_join, g_wtid, 0);
    printf("[kobj] results: semaphore 2, A's 3 events, flag 0x5, M1 taken, M3 free, B's objects gone, the waiter"
           " resumed and got 9 -- %s\n", g_fail ? "WRONG" : "as at A");
    return g_fail;
}

int main(int argc, char** argv)
{
    setvbuf(stdout, NULL, _IONBF, 0);
    const char* mode = argc > 1 ? argv[1] : "all";
    if (!strcmp(mode, "all")) {
        int f = 0;
        for (const char* m : { "rt", "ab", "kobj" }) {
            const intptr_t rc = _spawnl(_P_WAIT, argv[0], argv[0], m, NULL);
            printf("[test] %s -> exit %d\n", m, (int)rc);
            f += rc != 0;
        }
        printf("%s: in-process load round trips and A-B (%d mode(s) failed)\n", f ? "FAIL" : "PASS", f);
        return f ? 1 : 0;
    }
    _putenv_s("PS3_LWCOND_SAFETY_MS", "0");
    bodies_register();
    entry_add(B_PROD, [](ppu_context* c) { body_prod(c, 0); });
    entry_add(B_PING, [](ppu_context* c) { body_ping(c, 0); });
    world_start();
    F_LOCK = hle_by_name("sys_lwmutex_lock");  F_UNLOCK = hle_by_name("sys_lwmutex_unlock");
    F_WAIT = hle_by_name("sys_lwcond_wait");   F_SIGNAL = hle_by_name("sys_lwcond_signal");
    ss_set_spu_recreate(spu_recreate);
    Sleep(50);
    const int f = !strcmp(mode, "rt") ? mode_rt() : !strcmp(mode, "ab") ? mode_ab() :
                  !strcmp(mode, "kobj") ? mode_kobj() : 1;
    world_stop();
    printf("%s: %s (%d failure%s)\n", f ? "FAIL" : "PASS", mode, g_fail, g_fail == 1 ? "" : "s");
    fflush(stdout);
    _exit(f ? 1 : 0);
}
