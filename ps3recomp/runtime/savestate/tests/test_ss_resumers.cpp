/*
 * test_ss_resumers -- save states M4c: every S3 park kind a load resumes,
 * against an uninterrupted reference, on the REAL kernel objects (the world
 * of ss_test_world.inc: sys_semaphore / sys_event / sys_mutex / sys_cond /
 * sys_timer / sys_ppu_thread, ppu_sysprx.cpp's lwmutex / lwcond / spinlock /
 * net HLE, the save-state core and the PPU resume path).
 *
 * Each scenario runs twice. A guest thread W makes one blocking call (a few
 * set it up first: an lwmutex taken twice before an lwcond wait); a producer
 * on the host satisfies it. The REFERENCE runs that as is. The LOAD run takes
 * a SELFTEST while W is blocked -- a round trip: capture, discard every guest
 * thread (W longjmps to its root from inside the wait), restore, verify,
 * recreate W in resume mode from its park record, release -- and the
 * producer acts only after it. W's results (r3, the registers and memory the
 * call writes, the object's state after) must equal the reference's, the
 * stop must have seen W parked in the scenario's kind, the fidelity check
 * must find every section equal, and W must have been recreated.
 *
 *   SEM, SEM timed     re-issue (the waiter count undone before the park)
 *   EQUEUE             re-issue; the event arrives in r4..r7 and in memory
 *   EFLAG              re-issue; the pattern into result_addr, AND|CLEAR
 *   JOIN               re-issue, the target itself resumed from a usleep
 *   USLEEP, SLEEP      the remaining time (not the whole sleep again)
 *   LWMUTEX            re-issue (the NID S2 recorded)
 *   LWCOND             the exact rule (critique B2): no early return -- W
 *                      stays blocked until the real signal -- and owner and
 *                      recursion (2) back as they were
 *   LWCOND_REACQ       woken, parked re-taking its mutex: owner back, r3 0
 *   LWCOND_REACQ tmo   a timed-out wait parked re-taking the mutex: r3 is
 *                      still ETIMEDOUT
 *   SPINLOCK, NET      re-issue
 * MUTEX and COND are not resumable through a load in this build (a save
 * refuses while a sys_mutex / sys_cond exists, and a load refuses a thread in
 * sys_cond_wait: its waiter record is on the host stack the discard throws
 * away), so they are checked one level down: W parks in a census stop, the
 * stop's park record is checked against the call's entry (the audit: no
 * argument register written before the park), and the record's resume --
 * the re-issue, or COND's resumer -- runs on a fresh host thread and must
 * give the reference's result; and a SELFTEST with W in sys_cond_wait is
 * refused (not-resumable).
 * SPU_JOIN (lv2_register.c) is not linked here; the game's round trips park
 * two threads in it at every stop.
 *
 * Build and run from external/ps3recomp (the ppu_sysprx.cpp line first: it
 * compiles against the lifter's generated header, the project's
 * generated/ppu/ppu_recomp.h):
 *   clang-cl /nologo /c /O1 /w /EHsc -std:c++20 -D_CRT_SECURE_NO_WARNINGS -Iinclude
 *            -I../../generated/ppu -Iruntime/ppu -Iruntime/syscalls runtime/ppu/ppu_sysprx.cpp
 *   clang-cl /nologo /O1 /w /EHsc -std:c++20 -D_CRT_SECURE_NO_WARNINGS -Iinclude
 *            runtime/savestate/tests/test_ss_resumers.cpp ppu_sysprx.obj
 *            runtime/syscalls/sys_ppu_thread.c runtime/syscalls/sys_semaphore.c
 *            runtime/syscalls/sys_mutex.c runtime/syscalls/sys_cond.c runtime/syscalls/sys_timer.c
 *            runtime/syscalls/sys_event.c runtime/savestate/ss_core.c runtime/savestate/ss_state.c
 *            runtime/savestate/ss_ui.c /Fe:test_ss_resumers.exe && test_ss_resumers.exe
 * (the .c files compile as C: clang-cl picks the language by extension).
 * Exit status 0 = pass.
 */
#include "ss_test_world.inc"

/* ---------------- the scenarios' guest memory ---------------- */
enum { NSCN = 16 };
static uint32_t PRM(uint32_t k, int i) { return DATA + 0x1000u + 0x40u * k + 8u * (uint32_t)i; }
static uint32_t RES(uint32_t k, int i) { return DATA + 0x3000u + 0x80u * k + 8u * (uint32_t)i; }
static uint32_t LWM(uint32_t k) { return DATA + 0x5000u + 0x40u * k; }
static uint32_t LWC(uint32_t k) { return DATA + 0x5800u + 0x40u * k; }
static uint32_t SPIN(uint32_t k) { return DATA + 0x6000u + 0x40u * k; }
static uint32_t EVT(uint32_t k) { return DATA + 0x6400u + 0x40u * k; }
static uint32_t FRES(uint32_t k) { return DATA + 0x6800u + 0x40u * k; }
enum { RS_R3 = 0, RS_O1, RS_O2, RS_O3, RS_O4, RS_T0, RS_T1, RS_N, RS_V, RS_X };   /* RES slots */
#define K ((uint32_t)R(31))
#define P(i) vm_read64(PRM(K, i))
#define PUT(i, v) vm_write64(RES(K, i), (uint64_t)(v))

static const HleFn *F_LOCK, *F_UNLOCK, *F_LWC_WAIT, *F_LWC_SIGNAL, *F_LWM_CREATE, *F_LWC_CREATE,
                   *F_SPIN_INIT, *F_SPIN_LOCK, *F_SPIN_UNLOCK, *F_NET_POLL;

/* ---------------- the bodies (guest functions; r31 = the scenario) ---------------- */
enum : uint32_t {
    B_SC1 = G_BODY, B_LWM = G_BODY + 0x1000, B_LWC = G_BODY + 0x2000, B_SPIN = G_BODY + 0x3000,
    B_NET = G_BODY + 0x4000, B_MUTEX = G_BODY + 0x5000, B_COND = G_BODY + 0x6000, B_JOINT = G_BODY + 0x7000,
};

/* one syscall: p0 = its number, p1..p5 = r3..r7; r3..r7 after it to RES */
static void body_sc1(ppu_context* ctx, uint32_t ra)
{
    switch (ra) { case 0: break; case B_SC1 + 0x10: goto L1; default: abort(); }
    frame_push(ctx);
    R(31) = R(3);
    PUT(RS_T0, now_ms());
    R(3) = P(1); R(4) = P(2); R(5) = P(3); R(6) = P(4); R(7) = P(5);
    SC(P(0), B_SC1 + 0x10);
L1:
    PUT(RS_T1, now_ms());
    PUT(RS_R3, R(3)); PUT(RS_O1, R(4)); PUT(RS_O2, R(5)); PUT(RS_O3, R(6)); PUT(RS_O4, R(7));
    frame_pop(ctx);
}
/* lwmutex_lock(LWM, p1 timeout); owner and recursion; unlock */
static void body_lwm(ppu_context* ctx, uint32_t ra)
{
    switch (ra) { case 0: break; case B_LWM + 0x10: goto L1; case B_LWM + 0x20: goto L2; default: abort(); }
    frame_push(ctx);
    R(31) = R(3);
    R(3) = LWM(K); R(4) = P(1);
    HLE(F_LOCK, B_LWM + 0x10);
L1:
    PUT(RS_R3, R(3)); PUT(RS_O1, vm_read32(LWM(K) + 0x00)); PUT(RS_O2, vm_read32(LWM(K) + 0x0C));
    R(3) = LWM(K);
    HLE(F_UNLOCK, B_LWM + 0x20);
L2:
    PUT(RS_O3, R(3));
    frame_pop(ctx);
}
/* lock, lock (recursion 2), lwcond_wait(LWC, p1 timeout); owner and
 * recursion after it; unlock twice */
static void body_lwc(ppu_context* ctx, uint32_t ra)
{
    switch (ra) {
    case 0: break; case B_LWC + 0x10: goto L1; case B_LWC + 0x20: goto L2; case B_LWC + 0x30: goto L3;
    case B_LWC + 0x40: goto L4; case B_LWC + 0x50: goto L5; default: abort();
    }
    frame_push(ctx);
    R(31) = R(3);
    R(3) = LWM(K); R(4) = 0;
    HLE(F_LOCK, B_LWC + 0x10);
L1:
    R(3) = LWM(K); R(4) = 0;
    HLE(F_LOCK, B_LWC + 0x20);
L2:
    PUT(RS_T0, now_ms());
    R(3) = LWC(K); R(4) = P(1);
    HLE(F_LWC_WAIT, B_LWC + 0x30);
L3:
    PUT(RS_T1, now_ms());
    PUT(RS_R3, R(3)); PUT(RS_O1, vm_read32(LWM(K) + 0x00)); PUT(RS_O2, vm_read32(LWM(K) + 0x0C));
    R(3) = LWM(K);
    HLE(F_UNLOCK, B_LWC + 0x40);
L4:
    R(3) = LWM(K);
    HLE(F_UNLOCK, B_LWC + 0x50);
L5:
    PUT(RS_O3, vm_read32(LWM(K) + 0x00));
    frame_pop(ctx);
}
/* spinlock_lock(SPIN); the word; unlock */
static void body_spin(ppu_context* ctx, uint32_t ra)
{
    switch (ra) { case 0: break; case B_SPIN + 0x10: goto L1; case B_SPIN + 0x20: goto L2; default: abort(); }
    frame_push(ctx);
    R(31) = R(3);
    R(3) = SPIN(K);
    HLE(F_SPIN_LOCK, B_SPIN + 0x10);
L1:
    PUT(RS_O1, vm_read32(SPIN(K)) != 0);
    R(3) = SPIN(K);
    HLE(F_SPIN_UNLOCK, B_SPIN + 0x20);
L2:
    PUT(RS_R3, 0);
    frame_pop(ctx);
}
/* 20 x poll(no fds, 50 ms): the results summed, the count */
static void body_net(ppu_context* ctx, uint32_t ra)
{
    switch (ra) { case 0: break; case B_NET + 0x10: goto L1; default: abort(); }
    frame_push(ctx);
    R(31) = R(3); R(30) = 0; R(29) = 0;
    while (R(30) < 20) {
        R(3) = 0; R(4) = 0; R(5) = 50;
        HLE(F_NET_POLL, B_NET + 0x10);
L1:
        R(29) += R(3);
        R(30)++;
    }
    PUT(RS_R3, R(29)); PUT(RS_N, R(30));
    frame_pop(ctx);
}
/* sys_mutex_lock(p1); r3; unlock: r3 (0 only if it owned the mutex) */
static void body_mutex(ppu_context* ctx, uint32_t ra)
{
    switch (ra) { case 0: break; case B_MUTEX + 0x10: goto L1; case B_MUTEX + 0x20: goto L2; default: abort(); }
    frame_push(ctx);
    R(31) = R(3);
    R(3) = P(1); R(4) = 0;
    SC(SYS_MUTEX_LOCK, B_MUTEX + 0x10);
L1:
    PUT(RS_R3, R(3));
    R(3) = P(1);
    SC(SYS_MUTEX_UNLOCK, B_MUTEX + 0x20);
L2:
    PUT(RS_O1, R(3));
    frame_pop(ctx);
}
/* sys_mutex_lock(p1); sys_cond_wait(p2); r3; unlock: r3 */
static void body_cond(ppu_context* ctx, uint32_t ra)
{
    switch (ra) {
    case 0: break; case B_COND + 0x10: goto L1; case B_COND + 0x20: goto L2; case B_COND + 0x30: goto L3;
    default: abort();
    }
    frame_push(ctx);
    R(31) = R(3);
    R(3) = P(1); R(4) = 0;
    SC(SYS_MUTEX_LOCK, B_COND + 0x10);
L1:
    R(3) = P(2); R(4) = 0;
    SC(SYS_COND_WAIT, B_COND + 0x20);
L2:
    PUT(RS_R3, R(3));
    R(3) = P(1);
    SC(SYS_MUTEX_UNLOCK, B_COND + 0x30);
L3:
    PUT(RS_O1, R(3));
    frame_pop(ctx);
}
/* the JOIN target: usleep(p1), then return 0x77 (its exit status) */
static void body_joint(ppu_context* ctx, uint32_t ra)
{
    switch (ra) { case 0: break; case B_JOINT + 0x10: goto L1; default: abort(); }
    frame_push(ctx);
    R(31) = R(3);
    R(3) = P(1);
    SC(SYS_TIMER_USLEEP, B_JOINT + 0x10);
L1:
    frame_pop(ctx);
    R(3) = 0x77;
}

static void bodies_register(void)
{
    entry_add(B_SC1, [](ppu_context* c) { body_sc1(c, 0); });
    entry_add(B_LWM, [](ppu_context* c) { body_lwm(c, 0); });
    entry_add(B_LWC, [](ppu_context* c) { body_lwc(c, 0); });
    entry_add(B_SPIN, [](ppu_context* c) { body_spin(c, 0); });
    entry_add(B_NET, [](ppu_context* c) { body_net(c, 0); });
    entry_add(B_MUTEX, [](ppu_context* c) { body_mutex(c, 0); });
    entry_add(B_COND, [](ppu_context* c) { body_cond(c, 0); });
    entry_add(B_JOINT, [](ppu_context* c) { body_joint(c, 0); });
    ct_add(B_SC1 + 0x10, B_SC1, cont_at<body_sc1, B_SC1 + 0x10>, G_SC, 0);
    ct_add(B_LWM + 0x10, B_LWM, cont_at<body_lwm, B_LWM + 0x10>, G_HLE, 0);
    ct_add(B_LWM + 0x20, B_LWM, cont_at<body_lwm, B_LWM + 0x20>, G_HLE, 0);
    ct_add(B_LWC + 0x10, B_LWC, cont_at<body_lwc, B_LWC + 0x10>, G_HLE, 0);
    ct_add(B_LWC + 0x20, B_LWC, cont_at<body_lwc, B_LWC + 0x20>, G_HLE, 0);
    ct_add(B_LWC + 0x30, B_LWC, cont_at<body_lwc, B_LWC + 0x30>, G_HLE, 0);
    ct_add(B_LWC + 0x40, B_LWC, cont_at<body_lwc, B_LWC + 0x40>, G_HLE, 0);
    ct_add(B_LWC + 0x50, B_LWC, cont_at<body_lwc, B_LWC + 0x50>, G_HLE, 0);
    ct_add(B_SPIN + 0x10, B_SPIN, cont_at<body_spin, B_SPIN + 0x10>, G_HLE, 0);
    ct_add(B_SPIN + 0x20, B_SPIN, cont_at<body_spin, B_SPIN + 0x20>, G_HLE, 0);
    ct_add(B_NET + 0x10, B_NET, cont_at<body_net, B_NET + 0x10>, G_HLE, 0);
    ct_add(B_MUTEX + 0x10, B_MUTEX, cont_at<body_mutex, B_MUTEX + 0x10>, G_SC, 0);
    ct_add(B_MUTEX + 0x20, B_MUTEX, cont_at<body_mutex, B_MUTEX + 0x20>, G_SC, 0);
    ct_add(B_COND + 0x10, B_COND, cont_at<body_cond, B_COND + 0x10>, G_SC, 0);
    ct_add(B_COND + 0x20, B_COND, cont_at<body_cond, B_COND + 0x20>, G_SC, 0);
    ct_add(B_COND + 0x30, B_COND, cont_at<body_cond, B_COND + 0x30>, G_SC, 0);
    ct_add(B_JOINT + 0x10, B_JOINT, cont_at<body_joint, B_JOINT + 0x10>, G_SC, 0);
}

/* ---------------- one scenario, twice ---------------- */
static const char* g_scn;
static int g_k;                                      /* the RES / PRM slot of the run in progress */
static uint64_t res(int i) { return vm_read64(RES((uint32_t)g_k, i)); }
static void prm(int i, uint64_t v) { vm_write64(PRM((uint32_t)g_k, i), v); }
static void res_clear(void) { memset(vm_base + RES((uint32_t)g_k, 0), 0, 0x80); }

/* The round trip, with W (and the JOIN target) blocked: a SELFTEST, verified.
 * Checks that it loaded, every section equal, and the park kinds seen. */
static void round_trip(unsigned w, int kind, unsigned w2 = 0, int kind2 = 0)
{
    seen_clear();
    ss_request_result o;
    memset(&o, 0, sizeof o);
    const int r = request(SS_P_SELFTEST, SS_RQ_VERIFY, nullptr, 5.0, &o);
    CHECK(r == 0, "%s: the round trip was refused (%d %s: %s)", g_scn, r, ss_reason_name(r), o.why);
    if (r) return;
    CHECK(o.verified && o.verify_compared > 0 && o.verify_differ == 0,
          "%s: fidelity check %s (%u of %u sections differ)", g_scn, o.verified ? "ran" : "did not run",
          o.verify_differ, o.verify_compared);
    CHECK(o.ppu_recreated >= (w2 ? 2u : 1u), "%s: %u PPU threads recreated", g_scn, o.ppu_recreated);
    CHECK(g_seen[w].valid && g_seen[w].at == SS_IN_WAIT && (int)g_seen[w].num == kind,
          "%s: W parked at=%d num=%u, not in a %s wait", g_scn, g_seen[w].at, g_seen[w].num, ss_wait_name(kind));
    if (w2)
        CHECK(g_seen[w2].valid && g_seen[w2].at == SS_IN_WAIT && (int)g_seen[w2].num == kind2,
              "%s: tid %u parked at=%d num=%u, not in a %s wait", g_scn, w2, g_seen[w2].at, g_seen[w2].num,
              ss_wait_name(kind2));
    printf("  [%s] round trip: pause %.1f ms (discard %.1f, restore %.1f, verify %.1f, recreate %.1f),"
           " %u PPU thread(s) recreated, %u sections equal\n", g_scn, o.pause_ms, o.discard_ms, o.restore_ms,
           o.verify_ms, o.recreate_ms, o.ppu_recreated, o.verify_compared);
}

typedef struct { uint64_t v[RS_X]; } Outcome;
static Outcome outcome(void) { Outcome o; for (int i = 0; i < RS_X; i++) o.v[i] = res(i); return o; }
static void same(const Outcome& a, const Outcome& b, const int* slots, int n)
{
    for (int i = 0; i < n; i++)
        CHECK(a.v[slots[i]] == b.v[slots[i]], "%s: result slot %d: 0x%llX in the reference, 0x%llX after the round trip",
              g_scn, slots[i], (unsigned long long)a.v[slots[i]], (unsigned long long)b.v[slots[i]]);
}

/* SEM: wait on a semaphore at 0; posted. SEM timed: a 250 ms timeout, never posted. */
static Outcome scn_sem(int load, int timed)
{
    const uint32_t s = mk(sys_semaphore_create, ATTR, 0, 4);
    res_clear();
    prm(0, SYS_SEMAPHORE_WAIT); prm(1, s); prm(2, timed ? 250000 : 0);
    const unsigned w = spawn(B_SC1, (uint64_t)g_k, "W sem");
    Sleep(80);
    if (load) round_trip(w, SS_W_SEM);
    if (!timed) { Sleep(30); CHECK(hsc(sys_semaphore_post, s, 1) == 0, "%s: post", g_scn); }
    CHECK(finish(w, 3000), "%s: W did not finish", g_scn);
    vm_write32(ID_OUT, 0xFFFF);
    hsc(sys_semaphore_get_value, s, ID_OUT);
    vm_write64(RES((uint32_t)g_k, RS_V), vm_read32(ID_OUT));        /* the value after */
    return outcome();
}
/* EQUEUE: receive on a queue, a port connected; sent after. */
static Outcome scn_equeue(int load)
{
    const uint32_t q = mk(sys_event_queue_create, ATTR, 0x1234, 16);
    vm_write32(ID_OUT, 0);
    hsc(sys_event_port_create, ID_OUT, 1 /* local */, 0x50525444ull);
    const uint32_t port = vm_read32(ID_OUT);
    CHECK(hsc(sys_event_port_connect_local, port, q) == 0, "%s: connect", g_scn);
    res_clear();
    memset(vm_base + EVT((uint32_t)g_k), 0, 32);
    prm(0, SYS_EVENT_QUEUE_RECEIVE); prm(1, q); prm(2, EVT((uint32_t)g_k)); prm(3, 0);
    const unsigned w = spawn(B_SC1, (uint64_t)g_k, "W equeue");
    Sleep(80);
    if (load) round_trip(w, SS_W_EQUEUE);
    Sleep(30);
    CHECK(hsc(sys_event_port_send, port, 0x11, 0x22, 0x33) == 0, "%s: send", g_scn);
    CHECK(finish(w, 3000), "%s: W did not finish", g_scn);
    vm_write64(RES((uint32_t)g_k, RS_N), vm_read64(EVT((uint32_t)g_k) + 8));   /* the event in memory: data1 */
    return outcome();
}
/* EFLAG: wait for bit 0x4 (AND | CLEAR); 0x14 set after: result 0x14, 0x10 left. */
static Outcome scn_eflag(int load)
{
    const uint32_t f = mk(sys_event_flag_create, ATTR, 0);
    res_clear();
    vm_write64(FRES((uint32_t)g_k), 0);
    prm(0, SYS_EVENT_FLAG_WAIT); prm(1, f); prm(2, 0x4); prm(3, 0x01 | 0x10); prm(4, FRES((uint32_t)g_k)); prm(5, 0);
    const unsigned w = spawn(B_SC1, (uint64_t)g_k, "W eflag");
    Sleep(80);
    if (load) round_trip(w, SS_W_EFLAG);
    Sleep(30);
    CHECK(hsc(sys_event_flag_set, f, 0x14) == 0, "%s: set", g_scn);
    CHECK(finish(w, 3000), "%s: W did not finish", g_scn);
    vm_write64(RES((uint32_t)g_k, RS_N), vm_read64(FRES((uint32_t)g_k)));
    vm_write64(FRES((uint32_t)g_k), 0xFFFF);
    hsc(sys_event_flag_get, f, FRES((uint32_t)g_k));
    vm_write64(RES((uint32_t)g_k, RS_V), vm_read64(FRES((uint32_t)g_k)));   /* the pattern after */
    return outcome();
}
/* USLEEP 500 ms (round trip at 250 ms) / SLEEP 1 s (at 500 ms): the elapsed
 * time is the sleep plus the pause -- not a second whole sleep from the load. */
static Outcome scn_sleep(int load, int secs)
{
    res_clear();
    if (secs) { prm(0, SYS_TIMER_SLEEP); prm(1, 1); }
    else      { prm(0, SYS_TIMER_USLEEP); prm(1, 500000); }
    const unsigned w = spawn(B_SC1, (uint64_t)g_k, secs ? "W sleep" : "W usleep");
    Sleep(secs ? 500 : 250);
    double pause = 0;
    if (load) {
        round_trip(w, secs ? SS_W_SLEEP : SS_W_USLEEP);
        ss_request_result o;
        ss_last_request(&o);
        pause = o.stopped_ms;
    }
    CHECK(finish(w, 4000), "%s: W did not finish", g_scn);
    const double el = (double)(res(RS_T1) - res(RS_T0)), want = secs ? 1000.0 : 500.0;
    printf("  [%s] %s: slept %.0f ms (the sleep %.0f ms, the pause %.0f ms)\n", g_scn, load ? "round trip" : "reference",
           el, want, pause);
    CHECK(el >= want - 5 && el <= want + pause + 120, "%s: slept %.0f ms for a %.0f ms sleep (pause %.0f ms)",
          g_scn, el, want, pause);
    return outcome();
}
/* JOIN: the target sleeps 300 ms and returns 0x77; W joins it. */
static Outcome scn_join(int load)
{
    res_clear();
    const uint32_t kt = (uint32_t)g_k + 1;               /* the target's own parameter slot */
    vm_write64(PRM(kt, 1), 300000);
    const unsigned t = spawn(B_JOINT, kt, "T joined");
    prm(0, SYS_PPU_THREAD_JOIN); prm(1, t); prm(2, FRES((uint32_t)g_k));
    vm_write64(FRES((uint32_t)g_k), 0);
    const unsigned w = spawn(B_SC1, (uint64_t)g_k, "W join");
    Sleep(100);
    if (load) round_trip(w, SS_W_JOIN, t, SS_W_USLEEP);
    CHECK(finish(w, 3000), "%s: W did not finish", g_scn);
    vm_write64(RES((uint32_t)g_k, RS_N), vm_read64(FRES((uint32_t)g_k)));   /* the exit status joined */
    return outcome();
}
/* LWMUTEX: the producer holds it; W blocks; released after. */
static Outcome scn_lwmutex(int load)
{
    hhle(F_LWM_CREATE, LWM((uint32_t)g_k), 0);
    CHECK(hhle(F_LOCK, LWM((uint32_t)g_k), 0) == 0, "%s: the producer's lock", g_scn);
    res_clear();
    prm(1, 0);
    const unsigned w = spawn(B_LWM, (uint64_t)g_k, "W lwmutex");
    Sleep(80);
    if (load) round_trip(w, SS_W_LWMUTEX);
    Sleep(30);
    hhle(F_UNLOCK, LWM((uint32_t)g_k));
    CHECK(finish(w, 3000), "%s: W did not finish", g_scn);
    vm_write64(RES((uint32_t)g_k, RS_O1), res(RS_O1) == w);   /* the owner: W itself (1) */
    return outcome();
}
/* LWCOND, three ways (mode): 0 W waits for a signal (the round trip in the
 * wait; then 150 ms must pass with W still blocked -- no spurious return --
 * before the producer signals); 1 W was signalled while the producer holds
 * the mutex, so it is parked re-taking it (REACQ); 2 a 100 ms timed wait
 * timed out while the producer holds the mutex (REACQ, the result ETIMEDOUT). */
static Outcome scn_lwcond(int load, int mode)
{
    const uint32_t m = LWM((uint32_t)g_k), c = LWC((uint32_t)g_k);
    hhle(F_LWM_CREATE, m, 0);
    hhle(F_LWC_CREATE, c, m);
    res_clear();
    prm(1, mode == 2 ? 100000 : 0);
    const unsigned w = spawn(B_LWC, (uint64_t)g_k, "W lwcond");
    Sleep(80);                                            /* W waits; the mutex released */
    if (mode == 1) {
        CHECK(hhle(F_LOCK, m, 0) == 0, "%s: the producer's lock", g_scn);
        hhle(F_LWC_SIGNAL, c);
        Sleep(80);                                        /* W woke, blocked re-taking the mutex */
    } else if (mode == 2) {
        CHECK(hhle(F_LOCK, m, 0) == 0, "%s: the producer's lock", g_scn);
        Sleep(250);                                       /* W timed out, blocked re-taking it */
    }
    if (load) round_trip(w, mode == 0 ? SS_W_LWCOND : SS_W_LWCOND_REACQ);
    if (mode == 0) {
        Sleep(150);
        CHECK(thread_state(w) == PPU_THREAD_STATE_RUNNING && res(RS_T1) == 0,
              "%s: W returned from its wait with no signal (state %d)", g_scn, thread_state(w));
        CHECK(hhle(F_LOCK, m, 0) == 0, "%s: the producer's lock", g_scn);
        hhle(F_LWC_SIGNAL, c);
    }
    hhle(F_UNLOCK, m);
    CHECK(finish(w, 3000), "%s: W did not finish", g_scn);
    vm_write64(RES((uint32_t)g_k, RS_O1), res(RS_O1) == w);   /* the owner: W itself (1) */
    return outcome();
}
/* SPINLOCK: held by the producer; W spins (and parks); released after. */
static Outcome scn_spin(int load)
{
    const uint32_t s = SPIN((uint32_t)g_k);
    hhle(F_SPIN_INIT, s);
    hhle(F_SPIN_LOCK, s);
    res_clear();
    const unsigned w = spawn(B_SPIN, (uint64_t)g_k, "W spinlock");
    Sleep(80);
    if (load) round_trip(w, SS_W_SPINLOCK);
    Sleep(30);
    hhle(F_SPIN_UNLOCK, s);
    CHECK(finish(w, 3000), "%s: W did not finish", g_scn);
    return outcome();
}
/* NET: 20 idle polls of 50 ms. */
static Outcome scn_net(int load)
{
    res_clear();
    const unsigned w = spawn(B_NET, (uint64_t)g_k, "W net");
    Sleep(300);
    if (load) round_trip(w, SS_W_NET);
    CHECK(finish(w, 4000), "%s: W did not finish", g_scn);
    return outcome();
}

static void run(const char* name, int k, Outcome (*f)(int), const int* slots, int n)
{
    g_scn = name;
    g_k = k;
    const Outcome ref = f(0);
    g_k = k + 1;
    const Outcome got = f(1);
    same(ref, got, slots, n);
    printf("[%s] r3 0x%llX / 0x%llX (reference / round trip)\n", name, (unsigned long long)ref.v[RS_R3],
           (unsigned long long)got.v[RS_R3]);
}

/* ---------------- MUTEX and COND, one level down ---------------- */
/* Run a census stop with W blocked and return W's park record. */
static SeenPark park_in_census(unsigned w)
{
    seen_clear();
    ss_request_result o;
    const int r = request(SS_P_CENSUS, 0, nullptr, 3.0, &o);
    CHECK(r == 0, "%s: census refused (%d: %s)", g_scn, r, o.why);
    return g_seen[w];
}
/* The park record's resume on a fresh host thread (what a recreated thread
 * runs after the gate, ss_root_load_run -> run_wait), from W's own root. */
struct ResumeArgs { SeenPark p; };
static unsigned __stdcall resume_proc(void* a)
{
    ResumeArgs* r = (ResumeArgs*)a;
    ppu_context c = r->p.ctx;
    g_active_ctx = &c;
    sr_run_wait(&c, (int)r->p.num, r->p.obj, &r->p.rec, &r->p.root);
    return 0;
}
static void resume_record(const SeenPark& p, void (*while_blocked)(void))
{
    ResumeArgs a;
    a.p = p;
    HANDLE h = (HANDLE)_beginthreadex(NULL, 0, resume_proc, &a, 0, NULL);
    Sleep(80);
    if (while_blocked) while_blocked();
    CHECK(WaitForSingleObject(h, 3000) == WAIT_OBJECT_0, "%s: the resumed call did not return", g_scn);
    CloseHandle(h);
}
static uint32_t g_mx, g_cv;
static void unlock_mx(void) { hsc(sys_mutex_unlock, g_mx); }
static void signal_cv(void) { hsc(sys_mutex_lock, g_mx, 0); hsc(sys_cond_signal, g_cv); hsc(sys_mutex_unlock, g_mx); }

static void level_b(void)
{
    /* MUTEX: re-issue. W blocks in sys_mutex_lock behind the producer. */
    g_scn = "MUTEX"; g_k = 14;
    g_mx = mk(sys_mutex_create, ATTR);
    CHECK(hsc(sys_mutex_lock, g_mx, 0) == 0, "MUTEX: the producer's lock");
    res_clear();
    prm(1, g_mx);
    unsigned w = spawn(B_MUTEX, (uint64_t)g_k, "W mutex");
    Sleep(80);
    SeenPark p = park_in_census(w);
    CHECK(p.valid && p.at == SS_IN_WAIT && p.num == SS_W_MUTEX, "MUTEX: parked at=%d num=%u", p.at, p.num);
    CHECK(p.rec.nid_or_sc == SYS_MUTEX_LOCK && p.ctx.gpr[11] == SYS_MUTEX_LOCK && p.ctx.gpr[3] == g_mx &&
          p.ctx.gpr[4] == 0 && p.ctx.sc_ra == G_SC_RA,
          "MUTEX: the park is not the call's entry (r11 %llu, r3 0x%llX, r4 0x%llX, payload %u)",
          (unsigned long long)p.ctx.gpr[11], (unsigned long long)p.ctx.gpr[3], (unsigned long long)p.ctx.gpr[4],
          p.rec.nid_or_sc);
    unlock_mx();
    CHECK(finish(w, 3000), "MUTEX: W did not finish");
    const Outcome ref = outcome();
    res_clear();
    CHECK(hsc(sys_mutex_lock, g_mx, 0) == 0, "MUTEX: the producer's lock");
    resume_record(p, unlock_mx);
    const Outcome got = outcome();
    { static const int s[] = { RS_R3, RS_O1 }; same(ref, got, s, 2); }
    CHECK(ref.v[RS_R3] == 0 && ref.v[RS_O1] == 0, "MUTEX: reference lock 0x%llX unlock 0x%llX",
          (unsigned long long)ref.v[RS_R3], (unsigned long long)ref.v[RS_O1]);
    printf("[MUTEX] park record = the call's entry; its re-issue returns what the call returned\n");

    /* COND: the resumer (a spurious wakeup with the mutex taken back); a
     * load refuses a thread parked here. */
    g_scn = "COND"; g_k = 15;
    g_cv = mk(sys_cond_create, g_mx, ATTR);
    res_clear();
    prm(1, g_mx); prm(2, g_cv);
    w = spawn(B_COND, (uint64_t)g_k, "W cond");
    Sleep(80);
    seen_clear();
    ss_request_result o;
    const int r = request(SS_P_SELFTEST, SS_RQ_VERIFY, nullptr, 0.3, &o);
    CHECK(r == SS_REASON_NOT_RESUMABLE, "COND: a selftest with W in sys_cond_wait ended %d (%s), not"
          " not-resumable", r, o.why);
    p = g_seen[w];
    CHECK(p.valid && p.at == SS_IN_WAIT && p.num == SS_W_COND && p.rec.a == g_mx && p.rec.b == 1 &&
          p.rec.nid_or_sc == SYS_COND_WAIT, "COND: park at=%d num=%u payload {%u, %u, %u}", p.at, p.num,
          p.rec.nid_or_sc, p.rec.a, p.rec.b);
    signal_cv();
    CHECK(finish(w, 3000), "COND: W did not finish");
    const Outcome cref = outcome();
    res_clear();
    resume_record(p, nullptr);                            /* (the resumer needs no signal) */
    const Outcome cgot = outcome();
    { static const int s[] = { RS_R3, RS_O1 }; same(cref, cgot, s, 2); }
    CHECK(cref.v[RS_R3] == 0 && cref.v[RS_O1] == 0, "COND: reference wait 0x%llX unlock 0x%llX",
          (unsigned long long)cref.v[RS_R3], (unsigned long long)cref.v[RS_O1]);
    printf("[COND] a load refuses it; its resumer takes the mutex back and returns CELL_OK, as the wait did\n");
}

int main(int argc, char** argv)
{
    (void)argc; (void)argv;
    setvbuf(stdout, NULL, _IONBF, 0);
    _putenv_s("PS3_LWCOND_SAFETY_MS", "0");      /* lwcond waits wait for their signal (no 500 ms escape) */
    bodies_register();
    world_start();
    F_LOCK = hle_by_name("sys_lwmutex_lock");     F_UNLOCK = hle_by_name("sys_lwmutex_unlock");
    F_LWC_WAIT = hle_by_name("sys_lwcond_wait");  F_LWC_SIGNAL = hle_by_name("sys_lwcond_signal");
    F_LWM_CREATE = hle_by_name("sys_lwmutex_create"); F_LWC_CREATE = hle_by_name("sys_lwcond_create");
    F_SPIN_INIT = hle_by_name("sys_spinlock_initialize"); F_SPIN_LOCK = hle_by_name("sys_spinlock_lock");
    F_SPIN_UNLOCK = hle_by_name("sys_spinlock_unlock"); F_NET_POLL = hle_by_name("sys_net_bnet_poll");
    Sleep(50);                                    /* (the clock has flipped: not "booting") */

    static const int R3[] = { RS_R3 };
    static const int SEMS[] = { RS_R3, RS_V };
    static const int EVS[] = { RS_R3, RS_O1, RS_O2, RS_O3, RS_O4, RS_N };
    static const int FLG[] = { RS_R3, RS_N, RS_V };
    static const int JN[] = { RS_R3, RS_N };
    static const int LW[] = { RS_R3, RS_O1, RS_O2, RS_O3 };
    static const int SP[] = { RS_R3, RS_O1 };
    static const int NT[] = { RS_R3, RS_N };
    run("SEM", 0, [](int l) { return scn_sem(l, 0); }, SEMS, 2);
    run("SEM timed", 2, [](int l) { return scn_sem(l, 1); }, SEMS, 2);
    run("EQUEUE", 4, scn_equeue, EVS, 6);
    run("EFLAG", 6, scn_eflag, FLG, 3);
    run("USLEEP", 8, [](int l) { return scn_sleep(l, 0); }, R3, 1);
    run("SLEEP", 10, [](int l) { return scn_sleep(l, 1); }, R3, 1);
    run("JOIN", 12, scn_join, JN, 2);                 /* (slots 12-15: W, target; 14-17 below reuse) */
    run("LWMUTEX", 0, scn_lwmutex, LW, 3);
    run("LWCOND", 2, [](int l) { return scn_lwcond(l, 0); }, LW, 4);
    run("LWCOND_REACQ", 4, [](int l) { return scn_lwcond(l, 1); }, LW, 4);
    run("LWCOND_REACQ timed out", 6, [](int l) { return scn_lwcond(l, 2); }, LW, 4);
    run("SPINLOCK", 8, scn_spin, SP, 2);
    run("NET", 10, scn_net, NT, 2);
    level_b();
    world_stop();
    printf("%s: S3 resumers (%d failure%s)\n", g_fail ? "FAIL" : "PASS", g_fail, g_fail == 1 ? "" : "s");
    fflush(stdout);
    _exit(g_fail ? 1 : 0);                        /* (threads of the runtime still wait: no static teardown) */
}
