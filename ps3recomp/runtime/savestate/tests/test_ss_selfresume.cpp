/*
 * Regression test for save states P0, per-thread SELF-RESUME in process:
 * runtime/savestate/ss_core.c (requests, eligibility at the S1/S2 entries,
 * thread roots, the longjmp, the restore, the counters) with
 * runtime/ppu/ppu_selfresume.cpp (the chain check, re-issue + continuations)
 * and runtime/ppu/ppu_resume.cpp, on the continuation proof-of-concept guest
 * of runtime/ppu/tests/test_cont_resume.cpp: two guest threads run a frame
 * barrier through an HLE call (main, whose chain goes through a vtable call
 * made from a tail fragment) and an inline `sc` (worker), 400000 rounds,
 * folding every result into two hashes.
 *
 * Each guest thread runs under a ROOT built the way the scaffold builds one
 * (ss_root_enter + switch (setjmp) + ss_root_resume), and its HLE / syscall
 * entries call SS_SAFEPOINT as ps3_hle_call / lv2_syscall do. A requester
 * asks both threads to resume again and again; each time a thread throws away
 * its whole host stack, comes back to its root, and continues from its guest
 * stack alone. The final hashes must still be the study's reference values
 * (main CBE47D7BB88F303D, worker 02AD1D424229760D, counter 400000).
 *
 * Modes (the default, "all", runs the first four in child processes):
 *   off        P0 not armed, SS_SAFEPOINT in place: the reference, no request
 *   on         armed; a requester asks both threads continuously: thousands
 *              of resumes, every one of the chain's frames rebuilt, no
 *              refusal, the context unchanged between park and root, the
 *              root's host frame never moving
 *   timer      armed with SS_SELFRESUME's own timer (1 ms): resumes happen
 *   neg        the check on captured entry contexts (resumable; no
 *              continuation; no return address; wrong root r1; a corrupted
 *              back chain; with real guest code, a stale saved LR), and every
 *              reason a requested thread at an S1/S2 entry must NOT resume
 *              (inside a callback, a trampoline pending, inside a libsre
 *              bridge, not on its root's context, not covered, refused, no
 *              return address) -- it stays requested; unarmed hooks inert
 *   on-legacy  (tools/test_ppu_cont.py, guest lifted with --legacy-indirect-lr,
 *              which stores neither LR before a bctrl nor sc_ra before an sc)
 *              the main thread's saved LR is stale: it must be REFUSED
 *              (stale-lr) every time and never resume; the worker's syscall
 *              has no return address (no-ra); the result is still the
 *              reference -- the plan's negative control
 *
 * Build and run from external/ps3recomp (the guest is hand-written unless
 * -DCONT_TEST_LIFTED, which tools/test_ppu_cont.py sets with its lift):
 *   clang-cl /nologo /std:c++20 /EHsc /O1 /w -D_CRT_SECURE_NO_WARNINGS
 *            runtime\savestate\tests\test_ss_selfresume.cpp
 *            runtime\savestate\tests\test_ss_selfresume_glue.c
 *            runtime\savestate\ss_core.c runtime\savestate\ss_state.c
 *            runtime\savestate\ss_ui.c /Fe:test_ss_selfresume.exe
 *   test_ss_selfresume.exe [scratch-dir]
 * Exit status 0 = pass.
 */
#define CONT_TEST_NO_MAIN 1
#include "../../ppu/tests/test_cont_resume.cpp"
#include "../../ppu/ppu_selfresume.cpp"
#include <setjmp.h>

extern "C" void ss_test_thread(unsigned tid, unsigned stack_lo, unsigned stack_hi, const char* name);

static const char* ref_line(char* b, size_t n)
{
    snprintf(b, n, "frame=%u main=%016llX worker=%016llX counter=%u", (unsigned)ITER,
             (unsigned long long)REF_MAIN, (unsigned long long)REF_WORKER, (unsigned)ITER);
    return b;
}

/* ---- the scaffold's shape: safepoint at the entries, roots -------------- */
static void sp_hook(ppu_context* ctx, int kind, uint32_t nid)
{
    SS_SAFEPOINT(ctx, kind == PPU_PARK_SC ? SS_AT_SC : SS_AT_HLE, nid, g_trampoline_fn != nullptr);
}

static jmp_buf g_jb[NT];
static std::atomic<int> g_root_entries[NT];

static void rooted_thread(int idx, uint32_t entry, uint32_t sp, uint64_t r3)
{
    t_idx = idx;
    ppu_context* ctx = &g_ctx[idx];
    memset(ctx, 0, sizeof *ctx);
    ctx->gpr[1] = sp; ctx->gpr[3] = r3; ctx->thread_id = (uint64_t)idx + 1; ctx->lr = 0;
    g_active_ctx = ctx;
    ss_root_enter(&g_jb[idx], ctx);
    switch (setjmp(g_jb[idx])) {
    case 0: {
        g_root_entries[idx]++;
        guest_fn f = lookup_fn(entry);
        if (!f) abort();
        f(ctx);
        drain(ctx);
        break; }
    case SS_ROOT_RESUME:
        g_trampoline_fn = 0;          /* the scaffold's thread-root reset */
        g_ppu_bridge_depth = 0;
        ss_root_resume();             /* returns when the entry function returns */
        break;
    default:
        abort();
    }
    ss_root_leave();
}

static void world_threads(void)
{
    ss_test_thread(1, MAIN_STACK_LO, MAIN_SP + 48, "main");
    ss_test_thread(2, WORKER_STACK_LO, WORKER_SP + 48, "worker");
}

static void print_stats(const char* tag, unsigned tid)
{
    ss_sr_stats s;
    ss_sr_get_stats(tid, &s);
    printf("[%s] tid=%u requests=%u resumed=%u roots=%u overdue=%u not-covered=%u no-ra=%u callback=%u"
           " trampoline=%u bridge=%u no-root=%u refused=%u (stale-lr=%u frame-shape=%u root-sp=%u)"
           " ctx-changed=%u host-sp-drift=%llu frames avg=%.2f max=%d lat-max=%.2fms\n",
           tag, tid, s.requests, s.resumes, s.roots, s.overdue, s.skip[SS_SR_NOT_COVERED],
           s.skip[SS_SR_NO_RA], s.skip[SS_SR_CALLBACK], s.skip[SS_SR_TRAMP], s.skip[SS_SR_BRIDGE],
           s.skip[SS_SR_NO_ROOT], s.skip[SS_SR_REFUSED], s.refused[PPU_RESUME_ERR_LINK],
           s.refused[PPU_RESUME_ERR_FRAME_SHAPE], s.refused[PPU_RESUME_ERR_ROOT], s.ctx_changed,
           s.host_sp_drift, s.frames_avg, s.frames_max, s.lat_max_ms);
    fflush(stdout);
}

/* ---- off / on / timer / on-legacy -------------------------------------- */
static int run_mode(const std::string& mode, const char* result_path)
{
    init_world();
    world_threads();
    std::atomic<bool> done{false};
    std::thread req;
    if (mode == "on" || mode == "on-legacy") {
        ss_sr_configure(0, ~0ull, 0.0, 3);          /* armed, no timer requests: we raise them */
        req = std::thread([&] {
            while (!done.load()) {
                ss_sr_request(1);
                ss_sr_request(2);
                const auto t = std::chrono::steady_clock::now();
                while (std::chrono::steady_clock::now() - t < std::chrono::microseconds(40)) {}
            }
        });
    } else if (mode == "timer") {
        ss_sr_configure(1, ~0ull, 0.0, 3);          /* SS_SELFRESUME=1 */
    }
    /* The scaffold's reservation breakers (ppu_resv_break_store / _line_range:
     * any other thread's store or SPU commit to a reserved line) write
     * reserve_addr in EVERY registered context, at any time. Not the thread's
     * own doing, so never "the context changed between park and root". (The
     * guest here takes no reservation, so the scribbles change nothing else.) */
    std::thread resv;
    if (mode == "on")
        resv = std::thread([&] {
            for (uint64_t n = 1; !done.load(); n++)
                for (int i = 0; i < NT; i++) {
                    ((volatile uint64_t*)&g_ctx[i].reserve_addr)[0] = 0x10000u + (n & 0xFFF0u);
                    ((volatile int*)&g_ctx[i].reserve_valid)[0] = (int)(n & 1);
                }
        });
    g_test_entry_hook = sp_hook;
    const auto t0 = std::chrono::steady_clock::now();
    std::thread th[NT];
    th[0] = std::thread(rooted_thread, 0, MAIN_ENTRY, (uint32_t)MAIN_SP, (uint64_t)OBJ);
    th[1] = std::thread(rooted_thread, 1, WORKER_ENTRY, (uint32_t)WORKER_SP, (uint64_t)0);
    for (auto& t : th) t.join();
    if (mode == "atroot-reuse") {
        /* The kernel hands an exited thread's tid to the next thread it creates
         * (in game: tid 24 "Splash movie Installation" exits, tid 24 "Game State
         * Thread" starts). Run the world again on NEW host threads with the same
         * tids, 64 KB deeper on their host stacks: each resumes once at its root,
         * and the host-frame drift check must compare a thread's resumes with its
         * own only -- not with the old thread's stack (it read ~1 MB in game). */
        g_frame = 0;
        g_arrived = 0;
        init_world();
        for (auto& e : g_root_entries) e = 0;
        auto deeper = [](int idx, uint32_t entry, uint32_t sp, uint64_t r3) {
            volatile char pad[65536];
            pad[0] = 1;
            pad[sizeof pad - 1] = pad[0];
            rooted_thread(idx, entry, sp, r3);
        };
        th[0] = std::thread(deeper, 0, MAIN_ENTRY, (uint32_t)MAIN_SP, (uint64_t)OBJ);
        th[1] = std::thread(deeper, 1, WORKER_ENTRY, (uint32_t)WORKER_SP, (uint64_t)0);
        for (auto& t : th) t.join();
    }
    done = true;
    if (req.joinable()) req.join();
    if (resv.joinable()) resv.join();
    const double ms = (double)std::chrono::duration_cast<std::chrono::milliseconds>(
                          std::chrono::steady_clock::now() - t0).count();
    finish(result_path);
    char line[200], want[200];
    snprintf(line, sizeof line, "frame=%u main=%016llX worker=%016llX counter=%u", g_frame,
             (unsigned long long)vm_read64(MAIN_HASH), (unsigned long long)vm_read64(WORKER_HASH),
             vm_read32(OBJ_COUNTER));
    CHECK(strcmp(line, ref_line(want, sizeof want)) == 0);
    print_stats(mode.c_str(), 1);
    print_stats(mode.c_str(), 2);
    ss_sr_stats m, w;
    ss_sr_get_stats(1, &m);
    ss_sr_get_stats(2, &w);
    printf("[%s] %.0f ms, %u resumes\n", mode.c_str(), ms, m.resumes + w.resumes);
    CHECK(g_root_entries[0] == 1 && g_root_entries[1] == 1);   /* the entries ran once */
    if (mode == "off") {
        CHECK(m.requests == 0 && m.resumes == 0 && w.requests == 0 && w.resumes == 0);
    } else if (mode == "atroot") {
        /* armed from the environment (orchestrate_sr): SS_SELFRESUME_ATROOT=1,
         * only the worker selected, the timer too slow to ever fire -- the one
         * request is the one raised as the worker entered its root, and it
         * resumes once, at its first eligible syscall */
        CHECK(g_ss_sr_on);
        CHECK(m.requests == 0 && m.resumes == 0);
        CHECK(w.requests == 1 && w.resumes == 1 && w.skip[SS_SR_REFUSED] == 0);
        CHECK(w.ctx_changed == 0 && w.roots == 1);
    } else if (mode == "atroot-reuse") {
        /* two threads with tid 2, one after the other: one root request and one
         * resume each, and no host-frame drift across them */
        CHECK(g_ss_sr_on);
        CHECK(m.requests == 0 && m.resumes == 0);
        CHECK(w.requests == 2 && w.resumes == 2 && w.skip[SS_SR_REFUSED] == 0);
        CHECK(w.ctx_changed == 0 && w.roots == 2);
        CHECK(w.host_sp_drift == 0);
    } else if (mode == "on-legacy") {
        /* A --legacy-indirect-lr lift stores neither LR before a bctrl nor
         * sc_ra before an sc: main's chain holds a stale saved LR (refused,
         * every time), the worker's syscall has no return address. Nothing
         * resumes, and the run is untouched. */
        CHECK(m.resumes == 0 && m.refused[PPU_RESUME_ERR_LINK] > 0);
        CHECK(w.resumes == 0 && w.skip[SS_SR_NO_RA] > 0);
    } else {
        const unsigned want_n = mode == "on" ? 200 : 2;
        CHECK(m.resumes >= want_n && w.resumes >= want_n);
        CHECK(m.skip[SS_SR_REFUSED] == 0 && w.skip[SS_SR_REFUSED] == 0);
        CHECK(m.skip[SS_SR_NOT_COVERED] == 0 && w.skip[SS_SR_NOT_COVERED] == 0);
        CHECK(m.ctx_changed == 0 && w.ctx_changed == 0);
        CHECK(m.host_sp_drift == 0 && w.host_sp_drift == 0);
        CHECK(m.frames_max == 3 && w.frames_max == 2);
        /* the run ended through the continuations: each entry "returned" once, from them */
        CHECK(m.roots == 1 && w.roots == 1);
    }
    printf("[%s] %s (%d failure%s)\n", mode.c_str(), g_fail ? "FAIL" : "pass", g_fail, g_fail == 1 ? "" : "s");
    fflush(stdout);
    return g_fail ? 1 : 0;
}

/* ---- neg ----------------------------------------------------------------- */
static void neg_safepoint_reasons(const ParkRec& m, const ParkRec& w, int* fail)
{
    /* tid 3: a root on main's stack range, entered with LR 0 and main's r1 */
    ppu_context rc;
    memset(&rc, 0, sizeof rc);
    rc.thread_id = 3; rc.gpr[1] = MAIN_SP; rc.lr = 0;
    static jmp_buf jb;
    volatile int resumed = 0;
    ss_root_enter(&jb, &rc);
    switch (setjmp(jb)) {
    case 0: break;
    case SS_ROOT_RESUME: resumed = 1; break;   /* must never happen here */
    default: abort();
    }
    if (!resumed) {
        ss_sr_request(3);
        rc = m.ctx; rc.thread_id = 3;
        ss_cb_enter();
        SS_SAFEPOINT(&rc, SS_AT_HLE, m.nid, 0);                /* inside a guest callback */
        ss_cb_leave();
        SS_SAFEPOINT(&rc, SS_AT_HLE, m.nid, 1);                /* a trampoline pending */
        ss_bridge_enter(1, 2, 3, 4);
        SS_SAFEPOINT(&rc, SS_AT_HLE, m.nid, 0);                /* inside a libsre bridge */
        ss_bridge_leave();
        ppu_context other = rc;
        SS_SAFEPOINT(&other, SS_AT_HLE, m.nid, 0);             /* not the root's context */
        rc.lr = 0x00010004;
        SS_SAFEPOINT(&rc, SS_AT_HLE, m.nid, 0);                /* no continuation */
        rc.lr = m.ctx.lr;
        rc.gpr[1] += 4;
        SS_SAFEPOINT(&rc, SS_AT_HLE, m.nid, 0);                /* refused: r1 misaligned */
        rc.gpr[1] -= 4;
        rc = w.ctx; rc.thread_id = 3; rc.sc_ra = 0;
        SS_SAFEPOINT(&rc, SS_AT_SC, w.nid, 0);                 /* no return address */
    }
    ss_sr_stats s;
    ss_sr_get_stats(3, &s);
    print_stats("neg", 3);
    int f = 0;
#define NCHECK(c) do { if (!(c)) { printf("FAIL line %d: %s\n", __LINE__, #c); f++; } } while (0)
    NCHECK(!resumed && s.resumes == 0 && s.requests == 1);
    NCHECK(s.skip[SS_SR_CALLBACK] == 1 && s.skip[SS_SR_TRAMP] == 1 && s.skip[SS_SR_BRIDGE] == 1);
    NCHECK(s.skip[SS_SR_NO_ROOT] == 1 && s.skip[SS_SR_NOT_COVERED] == 1 && s.skip[SS_SR_NO_RA] == 1);
    NCHECK(s.skip[SS_SR_REFUSED] == 1 && s.refused[PPU_RESUME_ERR_SP] == 1);
    NCHECK((g_ss_sr_mask & (1ull << 2)) != 0);                /* still requested */
    ss_root_leave();
    NCHECK((g_ss_sr_mask & (1ull << 2)) == 0);                /* a thread leaving drops its request */
#undef NCHECK
    *fail += f;
}

static void fake_cont(ppu_context*) { abort(); }   /* checked, never run */

static int neg_mode(void)
{
    init_world();
    world_threads();
    ss_test_thread(3, MAIN_STACK_LO, MAIN_SP + 48, "probe");
    /* Unarmed: the hooks are inert. */
    {
        ppu_context c;
        memset(&c, 0, sizeof c);
        c.thread_id = 3; c.gpr[1] = MAIN_SP;
        static jmp_buf jb;
        ss_root_enter(&jb, &c);                                /* no-op */
        ss_sr_request(3);                                      /* no-op */
        CHECK(g_ss_sr_mask == 0);
        SS_SAFEPOINT(&c, SS_AT_HLE, 1, 0);                     /* one test of two zero globals */
        ss_root_leave();
        ss_sr_stats s;
        ss_sr_get_stats(0, &s);
        CHECK(!g_ss_sr_on && s.requests == 0 && s.resumes == 0 && s.skip[SS_SR_NO_ROOT] == 0);
    }
    /* Both threads parked at their call ENTRIES (test_cont_resume's capture). */
    g_capture = true;
    std::thread th[NT];
    start_fresh(th);
    std::this_thread::sleep_for(std::chrono::milliseconds(10));
    request_snapshot();
    { std::unique_lock<std::mutex> lk(g_mx); g_captured_cv.wait(lk, [] { return g_captured; }); }
    const ParkRec m = g_park[0], w = g_park[1];
    CHECK(m.valid && w.valid && m.kind == PPU_PARK_HLE && w.kind == PPU_PARK_SC);
    ss_sr_configure(0, ~0ull, 0.0, 0);

    /* The check on its own. */
    const ss_sr_root rm = { 0, MAIN_SP, MAIN_STACK_LO, MAIN_SP + 48 };
    const ss_sr_root rw = { 0, WORKER_SP, WORKER_STACK_LO, WORKER_SP + 48 };
    int frames = 0;
    CHECK(sr_check(&m.ctx, SS_AT_HLE, m.nid, &rm, &frames) == SS_SR_OK && frames == 3);
    CHECK(sr_check(&w.ctx, SS_AT_SC, w.nid, &rw, &frames) == SS_SR_OK && frames == 2);
    ppu_context c = m.ctx;
    c.lr = 0x00010004;
    CHECK(sr_check(&c, SS_AT_HLE, m.nid, &rm, &frames) == SS_SR_NOT_COVERED);
    CHECK(seen_has(0x00010004u));                             /* reported once, then the fast path */
    CHECK(sr_check(&c, SS_AT_HLE, m.nid, &rm, &frames) == SS_SR_NOT_COVERED);
    c = w.ctx;
    c.sc_ra = 0;
    CHECK(sr_check(&c, SS_AT_SC, w.nid, &rw, &frames) == SS_SR_NO_RA);
    ss_sr_root bad = rm;
    bad.root_sp += 0x10;                                       /* LR 0 reached at the wrong r1 */
    CHECK(sr_check(&m.ctx, SS_AT_HLE, m.nid, &bad, &frames) == SS_SR_REFUSED_BASE + PPU_RESUME_ERR_ROOT);
    const uint32_t sp0 = (uint32_t)m.ctx.gpr[1];
    const uint64_t bc0 = vm_read64(sp0);
    vm_write64(sp0, bc0 + 0x10);                               /* a corrupted back chain */
    CHECK(sr_check(&m.ctx, SS_AT_HLE, m.nid, &rm, &frames) ==
          SS_SR_REFUSED_BASE + PPU_RESUME_ERR_FRAME_SHAPE);
    vm_write64(sp0, bc0);
    if (HAVE_CODE) {
        /* a STALE saved LR: the slot names the last bl's return site (into a leaf) */
        const ppu_cont_entry* stale = nullptr;
        for (int k = 0; k < s_nimg && !stale; k++)
            for (uint32_t i = 0; i < s_img[k].n; i++)
                if (s_img[k].t[i].call_kind == PPU_CONT_CALL_BL && s_img[k].t[i].callee == 0x00010200u &&
                    s_img[k].t[i].owner == 0x00010100u)
                    stale = &s_img[k].t[i];
        CHECK(stale != nullptr);
        if (stale) {
            const uint32_t slot = sp0 + 0x90 + 0x10;
            const uint64_t saved = vm_read64(slot);
            vm_write64(slot, stale->ra);
            CHECK(sr_check(&m.ctx, SS_AT_HLE, m.nid, &rm, &frames) ==
                  SS_SR_REFUSED_BASE + PPU_RESUME_ERR_LINK);
            vm_write64(slot, saved);
        }
    }
    CHECK(sr_check(&m.ctx, SS_AT_HLE, m.nid, &rm, &frames) == SS_SR_OK);   /* all restored */

    /* Only the parked syscall itself can follow an `sc`: an HLE park whose LR
     * does, or a SAVED LR that does, is stale (an `sc` pushes no frame). */
    c = m.ctx;
    c.lr = w.ctx.sc_ra;
    CHECK(sr_check(&c, SS_AT_HLE, m.nid, &rm, &frames) ==
          SS_SR_REFUSED_BASE + PPU_RESUME_ERR_CALL_MISMATCH);
    {
        const uint32_t slot = sp0 + 0x90 + 0x10;               /* frame 1's return address */
        const uint64_t saved = vm_read64(slot);
        vm_write64(slot, w.ctx.sc_ra);
        CHECK(sr_check(&m.ctx, SS_AT_HLE, m.nid, &rm, &frames) ==
              SS_SR_REFUSED_BASE + PPU_RESUME_ERR_CALL_MISMATCH);
        vm_write64(slot, saved);
    }
    CHECK(sr_check(&m.ctx, SS_AT_HLE, m.nid, &rm, &frames) == SS_SR_OK);

    /* A PARTIAL exit model (the lifter did not follow every path from that
     * return address) checks out against the stack, but a resume cannot trust
     * it: not resumable through it. Two frameless frames in front of main's
     * chain, their LR in a scratch word below r1; the same but partial. */
    static const ppu_cont_entry fake[] = {
        { 0x00FFFF10u, 0x00FFFE00u, fake_cont, 0, 0, -0x100, PPU_CONT_CALL_INDIRECT, PPU_CONT_EXIT_RETURNS, 0, 0 },
        { 0x00FFFF20u, 0x00FFFE00u, fake_cont, 0, 0, -0x100, PPU_CONT_CALL_INDIRECT, PPU_CONT_EXIT_RETURNS,
          PPU_CONT_F_PARTIAL, 0 } };
    CHECK(ppu_cont_register(fake, 2, (uint32_t)sizeof(ppu_cont_entry), PPU_CONT_ABI, "fake") == 1);
    vm_write64(sp0 - 0x100, m.ctx.lr);
    c = m.ctx;
    c.lr = 0x00FFFF10u;
    CHECK(sr_check(&c, SS_AT_HLE, m.nid, &rm, &frames) == SS_SR_OK && frames == 4);
    c.lr = 0x00FFFF20u;
    CHECK(sr_check(&c, SS_AT_HLE, m.nid, &rm, &frames) == SS_SR_NOT_COVERED);
    CHECK(seen_has(0x00FFFF20u));                              /* reported once */
    /* A chain whose first return address is covered but a deeper one is not:
     * the verdict is kept for that first return address for the next 63 asks
     * (a requested thread asks at every HLE call / syscall), then it is walked
     * again -- and now resumes. */
    c.lr = 0x00FFFF10u;
    vm_write64(sp0 - 0x100, 0x00010004u);                      /* no continuation */
    CHECK(sr_check(&c, SS_AT_HLE, m.nid, &rm, &frames) == SS_SR_NOT_COVERED);
    vm_write64(sp0 - 0x100, m.ctx.lr);                         /* covered again */
    {
        int nc = 0, ok_at = -1;
        for (int i = 0; i < 100 && ok_at < 0; i++) {
            const int r = sr_check(&c, SS_AT_HLE, m.nid, &rm, &frames);
            if (r == SS_SR_NOT_COVERED) nc++;
            else if (r == SS_SR_OK) ok_at = i;
        }
        CHECK(nc == 63 && ok_at == 63 && frames == 4);
    }
    CHECK(sr_check(&c, SS_AT_HLE, m.nid, &rm, &frames) == SS_SR_OK);   /* no memo after a resumable walk */

    /* The census's strict walk (sr_walk, ss_sr_ops.walk): sr_check's verdicts,
     * no side effects, every missing return address listed. */
    {
        ss_sr_walk_out o;
        sr_walk(&m.ctx, SS_AT_HLE, &rm, &o);
        CHECK(o.verdict == SS_SR_OK && o.frames == 3 && o.root == PPU_RESUME_ROOT_LR && o.nmiss == 0);
        sr_walk(&w.ctx, SS_AT_SC, &rw, &o);
        CHECK(o.verdict == SS_SR_OK && o.frames == 2 && o.root == PPU_RESUME_ROOT_LR);
        sr_walk(&w.ctx, SS_AT_SC, nullptr, &o);                /* no root record: ends at LR 0 */
        CHECK(o.verdict == SS_SR_OK && o.frames == 2);
        c = w.ctx;
        c.sc_ra = 0;
        sr_walk(&c, SS_AT_SC, &rw, &o);
        CHECK(o.verdict == SS_SR_NO_RA);
        c = m.ctx;
        c.lr = 0x00010008u;                                    /* never seen before */
        sr_walk(&c, SS_AT_HLE, &rm, &o);
        CHECK(o.verdict == SS_SR_NOT_COVERED && o.why == SS_SRW_MISSING && o.nmiss == 1 &&
              o.miss[0] == 0x00010008u && o.err_ra == 0x00010008u);
        CHECK(!seen_has(0x00010008u));                         /* nothing reported, nothing memoised */
        sr_walk(&m.ctx, SS_AT_HLE, &bad, &o);
        CHECK(o.verdict == SS_SR_REFUSED_BASE + PPU_RESUME_ERR_ROOT);
        c = m.ctx;
        c.lr = 0x00FFFF20u;                                    /* the partial exit model above */
        sr_walk(&c, SS_AT_HLE, &rm, &o);
        CHECK(o.verdict == SS_SR_NOT_COVERED && o.why == SS_SRW_PARTIAL && o.err_ra == 0x00FFFF20u);
    }

    /* The SPURS handler threads (libsre, census 2026-10-15): each parks in a
     * syscall (sys_event_queue_receive / sys_spu_thread_group_join) made by
     * its entry function itself, entered with LR 0 -- a chain of ONE frame
     * whose next return address is the root's 0. Before libsre was relifted
     * with the sc_ra stores that syscall had no return address (no-ra, the
     * critique's B1). Two entries in lifted shape: the equeue handler, whose
     * entry function returns (static 0x30-byte frame, LR slot at +0x40), and
     * the join handler, whose main loop never returns. */
    {
        enum : uint32_t { H_LO = 0x00C00000, H_ROOT_SP = 0x00C80000, H_SP = H_ROOT_SP - 0x30,
                          RA_EQ = 0x00FFFF44, RA_JOIN = 0x00FFFF64, RA_NONE = 0x00FFFF84 };
        static const ppu_cont_entry spurs[] = {
            { RA_EQ, 0x00FFFF30u, fake_cont, 0, 0x30, 0x40, PPU_CONT_CALL_SC, PPU_CONT_EXIT_RETURNS, 0, 0 },
            { RA_JOIN, 0x00FFFF50u, fake_cont, 0, 0x30, 0x40, PPU_CONT_CALL_SC, PPU_CONT_EXIT_NORETURN, 0, 0 } };
        CHECK(ppu_cont_register(spurs, 2, (uint32_t)sizeof(ppu_cont_entry), PPU_CONT_ABI, "spurs") == 1);
        vm_write32(RA_EQ - 4, 0x44000002u);                    /* the `sc` before each return address */
        vm_write32(RA_JOIN - 4, 0x44000002u);
        vm_write32(RA_NONE - 4, 0x44000002u);
        vm_write64(H_SP, H_ROOT_SP);                           /* back chain -> the root's r1 */
        vm_write64(H_SP + 0x40, 0);                            /* saved LR: the root's 0 */
        const ss_sr_root rh = { 0, H_ROOT_SP, H_LO, H_ROOT_SP + 0x100 };
        ppu_context h;
        memset(&h, 0, sizeof h);
        h.thread_id = 3; h.gpr[1] = H_SP; h.lr = 0; h.gpr[11] = 130;
        h.sc_ra = RA_EQ;
        ss_sr_walk_out o;
        sr_walk(&h, SS_AT_SC, &rh, &o);
        CHECK(o.verdict == SS_SR_OK && o.frames == 1 && o.root == PPU_RESUME_ROOT_LR);
        CHECK(sr_check(&h, SS_AT_SC, 130, &rh, &frames) == SS_SR_OK && frames == 1);   /* P0 agrees */
        ss_sr_root rbad = rh;
        rbad.root_sp += 0x10;
        sr_walk(&h, SS_AT_SC, &rbad, &o);
        CHECK(o.verdict == SS_SR_REFUSED_BASE + PPU_RESUME_ERR_ROOT);
        h.lr = RA_EQ;
        sr_walk(&h, SS_AT_HLE, &rh, &o);                       /* an HLE park whose LR follows an sc */
        CHECK(o.verdict == SS_SR_REFUSED_BASE + PPU_RESUME_ERR_CALL_MISMATCH);
        h.lr = 0;
        h.sc_ra = 0;                                           /* the unrelifted libsre */
        sr_walk(&h, SS_AT_SC, &rh, &o);
        CHECK(o.verdict == SS_SR_NO_RA);
        h.sc_ra = RA_JOIN; h.gpr[11] = 178;
        sr_walk(&h, SS_AT_SC, &rh, &o);
        CHECK(o.verdict == SS_SR_OK && o.frames == 1 && o.root == PPU_RESUME_ROOT_NORETURN);
        CHECK(sr_check(&h, SS_AT_SC, 178, &rh, &frames) == SS_SR_OK && frames == 1);
        h.sc_ra = RA_NONE;                                     /* a call site not in the list */
        sr_walk(&h, SS_AT_SC, &rh, &o);
        CHECK(o.verdict == SS_SR_NOT_COVERED && o.nmiss == 1 && o.miss[0] == RA_NONE);
        CHECK(!seen_has(RA_NONE));
    }

    /* Every reason a requested thread at an S1/S2 entry must not resume. */
    std::thread probe(neg_safepoint_reasons, std::cref(m), std::cref(w), &g_fail);
    probe.join();
    printf("[neg] %s (%d failure%s)\n", g_fail ? "FAIL" : "pass", g_fail, g_fail == 1 ? "" : "s");
    fflush(stdout);
    _exit(g_fail ? 1 : 0);                                     /* the captured threads stay parked */
}

static int orchestrate_sr(const std::string& dir)
{
    auto P = [&](const char* n) { return dir + "/" + n; };
    char want[200];
    ref_line(want, sizeof want);
    for (const char* mode : { "off", "on", "timer" }) {
        const std::string out = P((std::string("sr_") + mode + ".txt").c_str());
        remove(out.c_str());
        CHECK(spawn({ mode, out }) == 0);
        const std::string got = slurp(out);
        printf("[test] %s -> %s\n", mode, got.c_str());
        CHECK(got == want);
    }
    CHECK(spawn({ "neg" }) == 0);
    {
        /* SS_SELFRESUME_ATROOT, armed through the environment as in the game */
        auto setenv_ = [](const char* n, const char* v) {
#ifdef _WIN32
            _putenv_s(n, v);
#else
            if (*v) setenv(n, v, 1); else unsetenv(n);
#endif
        };
        setenv_("SS_SELFRESUME", "600000");
        setenv_("SS_SELFRESUME_START", "100000");
        setenv_("SS_SELFRESUME_TID", "2");
        setenv_("SS_SELFRESUME_ATROOT", "1");
        const std::string out = P("sr_atroot.txt");
        remove(out.c_str());
        CHECK(spawn({ "atroot", out }) == 0);
        const std::string out2 = P("sr_atroot_reuse.txt");
        remove(out2.c_str());
        CHECK(spawn({ "atroot-reuse", out2 }) == 0);
        const std::string got2 = slurp(out2);
        printf("[test] atroot-reuse -> %s\n", got2.c_str());
        CHECK(got2 == want);
        for (const char* n : { "SS_SELFRESUME", "SS_SELFRESUME_START", "SS_SELFRESUME_TID", "SS_SELFRESUME_ATROOT" })
            setenv_(n, "");
        const std::string got = slurp(out);
        printf("[test] atroot -> %s\n", got.c_str());
        CHECK(got == want);
    }
    printf("%s: self-resume (%d failure%s)\n", g_fail ? "FAIL" : "PASS", g_fail, g_fail == 1 ? "" : "s");
    return g_fail ? 1 : 0;
}

int main(int argc, char** argv)
{
    g_self = argv[0];
    vm_base = (uint8_t*)calloc(1, VM_SIZE);
    const std::string mode = argc > 1 ? argv[1] : "all";
    if (mode == "off" || mode == "on" || mode == "timer" || mode == "on-legacy" || mode == "atroot" ||
        mode == "atroot-reuse")
        return run_mode(mode, argc > 2 ? argv[2] : nullptr);
    if (mode == "neg") return neg_mode();
    const std::string dir = argc > 2 ? argv[2] : (mode == "all" ? "." : mode);
    return orchestrate_sr(dir);
}
