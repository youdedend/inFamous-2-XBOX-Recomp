/*
 * ps3recomp - PF3 TEX_WW_RSX (rsx_tex_cache.h): pages the RSX's own copies
 * write are left dirty, on a real write-watched arena, without a GPU.
 *
 * A "texture" slot over 32 pages is tracked and validated every round the way
 * vp_upload_tex_slot does (clean by the write watch, else re-hashed). Frames of
 * 5 rounds: an "RSX copy" rewrites the span once a frame and notes it
 * (tc_wt_rsx_write), and other writes land between rounds on one page of it.
 * Checked: no clean validation ever holds bytes that differ from the ones
 * hashed (the cache's invariant: every write after a read is seen), with the
 * rule on and off; with the rule on the copied pages stop being reset (no fault
 * per copy) while the copies go on, and are reset again once they stop.
 * Single-threaded: the other writes land between rounds. A write by another
 * thread racing the harvest (between GetWriteWatch and ResetWriteWatch) is
 * caught because the harvest marks the page's slots dirty before it resets it;
 * the PF3 review's probe (pf3/review/ww_race2.c, a writer thread, 300k rounds,
 * the rule on and off) missed none after a quiescent point.
 *
 * TX1 (TEX_FENCE): a writer THREAD released by a fence (inFamous 2's water job,
 * released by the frame's SET_REFERENCE) rewrites a texture whose draws came
 * before the fence, before their batch is validated. With the rule the batch is
 * judged by the fence's harvest (tc_wt_fence_harvest / tc_wt_fence_current):
 * every bind holds the bytes at the fence; without it (a harvest at the
 * replay) every bind of the frames where the write lands first holds the new
 * bytes. Either way the next batch (draws after the fence) sees the write: no
 * write is missed. Some frames the writer goes before the fence instead (a
 * write the draws are unordered with): the fence's harvest sees it.
 * The capture case: the texture is also written before the fence, after it was
 * last read (inFamous 2's water map in a frame whose only water draws are in
 * its last batch; or a page the hot rule leaves dirty after a loading screen),
 * so the replay must read it again -- after the writer the fence released. The
 * backend copies such a slot's bytes at the fence (tex_fence_capture) and the
 * replay reads the copy: every bind holds the bytes at the fence; reading the
 * guest memory instead, every one holds the later write.
 * The watched case: a large slot written before the fence is not copied; the
 * fence's harvest reset its pages, so at the replay tc_wt_written_now must say
 * whether something wrote it since -- and when nothing did, the guest memory
 * must hold the bytes at the fence.
 * The fence's state (TX1 review): the helpers the backend calls (tc_fz_open,
 * tc_fz_judge, tc_fz_mark, tc_fz_active, tc_fz_protected, tc_fz_forget). A
 * fence that lapses -- a record after it, or a harvest since -- takes its
 * marks with it (the replay reads no copy of it); a slot the fence copied,
 * watches or hashed is not the eviction victim while its batch's prepass runs
 * unless nothing else is free (lru_pick: the backend's tc_alloc_slot choice);
 * a hot slot (left dirty by every harvest) over the copy cap, reset at the
 * fence (tc_wt_reset_span), is watched like any other.
 *
 * From external/ps3recomp:
 *   clang-cl /nologo /O1 -I libs/video libs/video/tests/test_tex_cache_rsx.c /Fe:T/test_tex_cache_rsx.exe
 */
#include "rsx_tex_cache.h"

static int s_fail;
#define CHECK(c, ...) do { if (!(c)) { s_fail++; printf("FAIL %s:%d: ", __FILE__, __LINE__); printf(__VA_ARGS__); printf("\n"); } } while (0)

typedef struct { uint32_t off, len, vround; uint64_t hash; } slot_t;

/* one scenario; returns the resets of the span's pages counted over the copy frames */
static uint32_t scenario(int rule_on, uint32_t frames_copying, uint32_t frames_after)
{
    _putenv(rule_on ? "TEX_WW_RSX=1" : "TEX_WW_RSX=0");
    const SIZE_T G = (SIZE_T)256 << 20;
    uint8_t* a = (uint8_t*)VirtualAlloc(NULL, G, MEM_RESERVE | MEM_WRITE_WATCH, PAGE_READWRITE);
    CHECK(a != NULL, "reserve");
    if (!a) return 0;
    VirtualAlloc(a, G, MEM_COMMIT, PAGE_READWRITE);
    memset(&s_tcw, 0, sizeof s_tcw);
    CHECK(tc_wt_init(a, 1) == 1, "tc_wt_init: write watch on the arena");
    CHECK(rule_on ? s_tcw.rsx_round != NULL : s_tcw.rsx_round == NULL, "TEX_WW_RSX switch");
    slot_t t = { 0x01000000u, 32u * 4096u, 0, 0 };
    tc_wt_track(t.off, t.len);
    t.hash = tc_hash64(a + t.off, t.len); t.vround = s_tcw.round;
    uint32_t stale = 0, clean = 0, rehash = 0, resets_copying = 0, reported_late = 0, seed = 12345u;
    const uint32_t p0 = t.off >> TC_PAGE_SHIFT;
    for (uint32_t f = 0; f < frames_copying + frames_after; f++) {
        for (uint32_t k = 0; k < 5; k++) {
            const uint32_t res0 = s_tcw.resets, dt0 = s_tcw.dirty_tracked;
            const uint32_t r = tc_wt_round_begin();
            if (f < frames_copying) resets_copying += s_tcw.resets - res0;
            if (f >= frames_copying + 15 && k == 4) reported_late += s_tcw.dirty_tracked - dt0;
            /* validate (vp_upload_tex_slot's write-watch path) */
            if (!tc_wt_dirty_since(t.off, t.len, t.vround)) {
                clean++;
                if (tc_hash64(a + t.off, t.len) != t.hash) stale++;
            } else {
                rehash++;
                t.hash = tc_hash64(a + t.off, t.len); t.vround = r;
            }
            /* between rounds: the RSX copy once a frame, other writers now and then */
            if (k == 1 && f < frames_copying) {
                memset(a + t.off, (int)(f & 0xFF), t.len);
                tc_wt_rsx_write(t.off, t.len);
            }
            seed = seed * 1103515245u + 12345u;
            if ((seed >> 16) % 7u == 0) a[t.off + ((seed >> 8) % t.len)] ^= 0x5A;
        }
    }
    CHECK(stale == 0, "rule %d: %u clean validations held stale bytes", rule_on, stale);
    /* 75+ rounds after the last copy (past TC_RSX_ROUNDS and a 64-round re-arm): only the other writer's pages */
    CHECK(reported_late <= 2u * (frames_after - 15u), "rule %d: %u pages still reported after the copies stopped",
          rule_on, reported_late);
    printf("rule %s: %u clean, %u re-hashed, %u stale; resets of tracked pages while copying %u; pages reported in"
           " rounds 75+ after the copies stopped %u\n", rule_on ? "on " : "off", clean, rehash, stale,
           resets_copying, reported_late);
    (void)p0;
    VirtualFree(s_tcw.gen, 0, MEM_RELEASE); free(s_tcw.hits);
    memset(&s_tcw, 0, sizeof s_tcw);
    VirtualFree(a, 0, MEM_RELEASE);
    return resets_copying;
}

/* TX1: the fence case with a real writer thread. Returns the binds of records
 * before the fence that did not hold the bytes at the fence; *missed counts
 * binds after it (the next batch) that did not hold the bytes then. */
typedef struct { uint8_t* a; uint32_t off, len; HANDLE go, done; volatile LONG stop; volatile LONG val; } fz_writer;
static DWORD WINAPI fz_writer_main(LPVOID p)
{
    fz_writer* w = (fz_writer*)p;
    for (;;) {
        WaitForSingleObject(w->go, INFINITE);
        if (w->stop) return 0;
        memset(w->a + w->off, (int)(w->val & 0xFF), w->len);   /* the job's PUTs */
        SetEvent(w->done);
    }
}
static uint32_t fence_scenario(int rule_on, uint32_t frames, uint32_t* missed)
{
    const SIZE_T G = (SIZE_T)256 << 20;
    uint8_t* a = (uint8_t*)VirtualAlloc(NULL, G, MEM_RESERVE | MEM_WRITE_WATCH, PAGE_READWRITE);
    CHECK(a != NULL, "reserve");
    if (!a) return 0;
    VirtualAlloc(a, G, MEM_COMMIT, PAGE_READWRITE);
    memset(&s_tcw, 0, sizeof s_tcw);
    CHECK(tc_wt_init(a, 1) == 1, "tc_wt_init: write watch on the arena");
    /* two 64x64 Y16_X16 maps with their mip chains, as the water job's */
    slot_t t = { 0x02000000u + 0x900u, 21840u, 0, 0 };
    tc_wt_track(t.off, t.len);
    t.hash = tc_hash64(a + t.off, t.len); t.vround = s_tcw.round;
    fz_writer w = { a, t.off, t.len, CreateEventA(NULL, FALSE, FALSE, NULL), CreateEventA(NULL, FALSE, FALSE, NULL), 0, 0 };
    HANDLE th = CreateThread(NULL, 0, fz_writer_main, &w, 0, NULL);
    uint32_t differ = 0, miss = 0, seed = 777u;
    for (uint32_t f = 0; f < frames; f++) {
        seed = seed * 1103515245u + 12345u;
        const int before = (seed >> 16) % 5u == 0;     /* this frame the writer goes before the fence */
        /* the draws are recorded (nothing to do); an unordered write may land now */
        if (before) { w.val = (LONG)(f * 2u + 1u); SetEvent(w.go); WaitForSingleObject(w.done, INFINITE); }
        /* the fence: the backend's tex_fence_hook with records pending */
        uint32_t fz = 0;
        if (rule_on) fz = tc_wt_fence_harvest();
        const uint64_t at_fence = tc_hash64(a + t.off, t.len);
        /* the fence is visible: the writer it releases rewrites the texture before the replay */
        if (!before) { w.val = (LONG)(f * 2u + 2u); SetEvent(w.go); WaitForSingleObject(w.done, INFINITE); }
        /* the replay of the batch before the fence (tc_round_ensure, then vp_upload_tex_slot) */
        if (!(rule_on && tc_wt_fence_current(fz))) tc_wt_round_begin();
        if (tc_wt_dirty_since(t.off, t.len, t.vround)) {
            const uint64_t h = tc_hash64(a + t.off, t.len);
            if (h != t.hash) { t.hash = h; }
            t.vround = s_tcw.round;
        }
        if (t.hash != at_fence) differ++;
        /* the next batch: the draws after the fence */
        tc_wt_round_begin();
        if (tc_wt_dirty_since(t.off, t.len, t.vround)) {
            t.hash = tc_hash64(a + t.off, t.len); t.vround = s_tcw.round;
        }
        if (t.hash != tc_hash64(a + t.off, t.len)) miss++;
    }
    w.stop = 1; SetEvent(w.go); WaitForSingleObject(th, INFINITE);
    CloseHandle(th); CloseHandle(w.go); CloseHandle(w.done);
    VirtualFree(s_tcw.gen, 0, MEM_RELEASE); free(s_tcw.hits);
    memset(&s_tcw, 0, sizeof s_tcw);
    VirtualFree(a, 0, MEM_RELEASE);
    *missed = miss;
    return differ;
}

/* TX1, the capture case: a write before the fence (the slot was last read in
 * the previous frame) and one after it, every frame; every 40 frames `warm`
 * rounds that each see a write (a loading screen: the page goes hot).
 * capture = the backend's tex_fence_capture. Returns the binds before the
 * fence not holding its bytes; *copies counts the fences that copied. */
static uint32_t fence_capture_scenario(int capture, uint32_t frames, uint32_t warm, uint32_t* copies)
{
    const SIZE_T G = (SIZE_T)256 << 20;
    uint8_t* a = (uint8_t*)VirtualAlloc(NULL, G, MEM_RESERVE | MEM_WRITE_WATCH, PAGE_READWRITE);
    CHECK(a != NULL, "reserve");
    if (!a) return 0;
    VirtualAlloc(a, G, MEM_COMMIT, PAGE_READWRITE);
    memset(&s_tcw, 0, sizeof s_tcw);
    CHECK(tc_wt_init(a, 1) == 1, "tc_wt_init: write watch on the arena");
    slot_t t = { 0x03000000u + 0x900u, 21840u, 0, 0 };
    tc_wt_track(t.off, t.len);
    t.hash = tc_hash64(a + t.off, t.len); t.vround = s_tcw.round;
    static uint8_t cap[21840];
    fz_writer w = { a, t.off, t.len, CreateEventA(NULL, FALSE, FALSE, NULL), CreateEventA(NULL, FALSE, FALSE, NULL), 0, 0 };
    HANDLE th = CreateThread(NULL, 0, fz_writer_main, &w, 0, NULL);
    uint32_t differ = 0, ncap = 0, v = 1;
    for (uint32_t f = 0; f < frames; f++) {
        if (f % 40u == 0)                        /* a loading screen: a write before every round's harvest */
            for (uint32_t k = 0; k < warm; k++) {
                w.val = (LONG)v++; SetEvent(w.go); WaitForSingleObject(w.done, INFINITE);
                tc_wt_round_begin();
            }
        /* this frame's map, written before the fence (after the slot was last read) */
        w.val = (LONG)v++; SetEvent(w.go); WaitForSingleObject(w.done, INFINITE);
        const uint32_t fz = tc_wt_fence_harvest();
        const uint64_t at_fence = tc_hash64(a + t.off, t.len);
        int copied = 0;
        if (capture && tc_wt_dirty_since(t.off, t.len, t.vround) && !tc_wt_span_rsx(t.off, t.len)) {
            memcpy(cap, a + t.off, t.len); copied = 1; ncap++;
        }
        /* the fence is visible: the writer rewrites the texture before the replay */
        w.val = (LONG)v++; SetEvent(w.go); WaitForSingleObject(w.done, INFINITE);
        /* the replay, judged by the fence's harvest; a copied slot is read from the copy */
        CHECK(tc_wt_fence_current(fz), "no harvest may run between the fence and its batch's replay");
        if (tc_wt_dirty_since(t.off, t.len, t.vround)) {
            t.hash = tc_hash64(copied ? cap : a + t.off, t.len); t.vround = s_tcw.round;
        }
        if (t.hash != at_fence) differ++;
        /* the next batch sees the write after the fence */
        tc_wt_round_begin();
        if (tc_wt_dirty_since(t.off, t.len, t.vround)) { t.hash = tc_hash64(a + t.off, t.len); t.vround = s_tcw.round; }
        CHECK(t.hash == tc_hash64(a + t.off, t.len), "capture case: the next batch missed a write (frame %u)", f);
    }
    w.stop = 1; SetEvent(w.go); WaitForSingleObject(th, INFINITE);
    CloseHandle(th); CloseHandle(w.go); CloseHandle(w.done);
    VirtualFree(s_tcw.gen, 0, MEM_RELEASE); free(s_tcw.hits);
    memset(&s_tcw, 0, sizeof s_tcw);
    VirtualFree(a, 0, MEM_RELEASE);
    *copies = ncap;
    return differ;
}

/* TX1, the watched case: a 1 MB slot written before every fence, after it in
 * every other frame (a writer thread). Returns the frames tc_wt_written_now
 * got wrong; *exact counts the frames with no write after the fence whose
 * guest memory held the bytes at the fence. */
static uint32_t fence_watch_scenario(uint32_t frames, uint32_t* exact)
{
    const SIZE_T G = (SIZE_T)256 << 20;
    uint8_t* a = (uint8_t*)VirtualAlloc(NULL, G, MEM_RESERVE | MEM_WRITE_WATCH, PAGE_READWRITE);
    CHECK(a != NULL, "reserve");
    if (!a) return frames;
    VirtualAlloc(a, G, MEM_COMMIT, PAGE_READWRITE);
    memset(&s_tcw, 0, sizeof s_tcw);
    CHECK(tc_wt_init(a, 1) == 1, "tc_wt_init: write watch on the arena");
    slot_t t = { 0x04000000u, 1u << 20, 0, 0 };
    tc_wt_track(t.off, t.len);
    t.hash = tc_hash64(a + t.off, t.len); t.vround = s_tcw.round;
    fz_writer w = { a, t.off, t.len, CreateEventA(NULL, FALSE, FALSE, NULL), CreateEventA(NULL, FALSE, FALSE, NULL), 0, 0 };
    HANDLE th = CreateThread(NULL, 0, fz_writer_main, &w, 0, NULL);
    uint32_t wrong = 0, ok = 0, v = 1;
    for (uint32_t f = 0; f < frames; f++) {
        w.val = (LONG)v++; SetEvent(w.go); WaitForSingleObject(w.done, INFINITE);   /* before the fence */
        const uint32_t fz = tc_wt_fence_harvest();
        const uint64_t at_fence = tc_hash64(a + t.off, t.len);
        CHECK(tc_wt_dirty_since(t.off, t.len, t.vround) && !tc_wt_span_hot(t.off, t.len), "watched: stale, not hot");
        const int after = (f & 1u) != 0;
        if (after) { w.val = (LONG)v++; SetEvent(w.go); WaitForSingleObject(w.done, INFINITE); }
        CHECK(tc_wt_fence_current(fz), "no harvest between the fence and the replay");
        const int seen = tc_wt_written_now(t.off, t.len);              /* the replay's question */
        if (seen != after) wrong++;
        if (!after && tc_hash64(a + t.off, t.len) == at_fence) ok++;
        t.hash = tc_hash64(a + t.off, t.len); t.vround = s_tcw.round;  /* the replay reads the memory */
        tc_wt_round_begin();                                            /* the next batch */
        if (tc_wt_dirty_since(t.off, t.len, t.vround)) { t.hash = tc_hash64(a + t.off, t.len); t.vround = s_tcw.round; }
        tc_wt_round_begin(); tc_wt_round_begin();                       /* the frame's other batches: no write */
    }
    w.stop = 1; SetEvent(w.go); WaitForSingleObject(th, INFINITE);
    CloseHandle(th); CloseHandle(w.go); CloseHandle(w.done);
    VirtualFree(s_tcw.gen, 0, MEM_RELEASE); free(s_tcw.hits);
    memset(&s_tcw, 0, sizeof s_tcw);
    VirtualFree(a, 0, MEM_RELEASE);
    *exact = ok;
    return wrong;
}

/* TX1 review: the fence's state. */
static tc_fence s_fz;
/* tc_alloc_slot's victim (rsx_d3d12_backend.c): not bound this batch; a slot
 * the fence keeps only if nothing else is free (*kept_taken: counted there). */
static int lru_pick(const uint32_t* use_batch, int n, uint32_t batch, int* kept_taken)
{
    int lru = -1, kept = -1;
    *kept_taken = 0;
    for (int i = 0; i < n; i++) {
        if (use_batch[i] == batch) continue;
        if (tc_fz_protected(&s_fz, (uint32_t)i, batch)) {
            if (kept < 0 || use_batch[i] < use_batch[kept]) kept = i;
            continue;
        }
        if (lru < 0 || use_batch[i] < use_batch[lru]) lru = i;
    }
    if (lru < 0 && kept >= 0) { *kept_taken = 1; return kept; }
    return lru;
}
static void fence_state_scenario(void)
{
    const SIZE_T G = (SIZE_T)256 << 20;
    uint8_t* a = (uint8_t*)VirtualAlloc(NULL, G, MEM_RESERVE | MEM_WRITE_WATCH, PAGE_READWRITE);
    CHECK(a != NULL, "reserve");
    if (!a) return;
    VirtualAlloc(a, G, MEM_COMMIT, PAGE_READWRITE);
    memset(&s_tcw, 0, sizeof s_tcw);
    CHECK(tc_wt_init(a, 1) == 1, "tc_wt_init: write watch on the arena");
    memset(&s_fz, 0, sizeof s_fz);
    /* a fence with batch 5's 3 records pending: slot 1 copied, 2 watched, 3 hashed, 4 looked at (clean) */
    tc_fz_open(&s_fz, 5, 3);
    CHECK(tc_fz_mark(&s_fz, 1) && tc_fz_mark(&s_fz, 2) && tc_fz_mark(&s_fz, 3) && tc_fz_mark(&s_fz, 4), "mark");
    CHECK(!tc_fz_mark(&s_fz, 1), "a slot is marked once a fence");
    s_fz.capo[1] = 1; s_fz.watch[2] = TC_FZ_WATCH; s_fz.watch[3] = TC_FZ_HASH;
    CHECK(tc_fz_protected(&s_fz, 1, 5) && tc_fz_protected(&s_fz, 2, 5) && tc_fz_protected(&s_fz, 3, 5),
          "the fence's copy, watch and hash keep their slots in batch 5's prepass");
    CHECK(!tc_fz_protected(&s_fz, 4, 5) && !tc_fz_protected(&s_fz, 0, 5), "nothing kept for a clean or unmarked slot");
    CHECK(!tc_fz_protected(&s_fz, 1, 6), "kept only in the fenced batch");
    /* the eviction victim: slots 0-7, 6 and 7 bound in batch 5; least recent first: 1, 2, 3, 0, 4, 5 */
    { uint32_t ub[8] = { 3, 0, 1, 2, 4, 4, 5, 5 };
      int taken = 0, v = lru_pick(ub, 8, 5, &taken);
      CHECK(v == 0 && !taken, "the least recent slot the fence does not keep (%d, kept taken %d)", v, taken);
      uint32_t full[8] = { 5, 0, 1, 2, 5, 5, 5, 5 };
      v = lru_pick(full, 8, 5, &taken);
      CHECK(v == 1 && taken, "nothing else free: the least recent kept slot, counted (%d, %d)", v, taken); }
    CHECK(!tc_fz_active(&s_fz, 1, 5), "no copy is read before the batch is judged");
    CHECK(tc_fz_judge(&s_fz, 5, 3) == 1, "every record precedes the fence, no harvest since: it holds batch 5");
    CHECK(tc_fz_active(&s_fz, 1, 5) && tc_fz_active(&s_fz, 2, 5) && tc_fz_active(&s_fz, 3, 5), "batch 5 reads them");
    CHECK(!tc_fz_active(&s_fz, 1, 6), "batch 6 does not");
    CHECK(tc_fz_judge(&s_fz, 6, 1) == 0, "batch 6 has no fence");
    tc_fz_forget(&s_fz, 1);
    CHECK(!tc_fz_protected(&s_fz, 1, 5) && !s_fz.capo[1], "a slot given to another texture loses the copy");
    /* a lapse: a record after the fence (the batch began a round after all) */
    tc_fz_open(&s_fz, 7, 3);
    CHECK(!tc_fz_active(&s_fz, 2, 5), "a new fence ends the last one's");
    tc_fz_mark(&s_fz, 1); s_fz.capo[1] = 1;
    CHECK(tc_fz_judge(&s_fz, 7, 4) == -1, "a record after the fence: lapsed");
    CHECK(!tc_fz_active(&s_fz, 1, 7) && !tc_fz_protected(&s_fz, 1, 7), "a lapsed fence's copy is neither read nor kept");
    /* a lapse: a harvest between the fence and the replay */
    tc_fz_open(&s_fz, 9, 2);
    tc_fz_mark(&s_fz, 2); s_fz.watch[2] = TC_FZ_WATCH;
    tc_wt_round_begin();
    CHECK(tc_fz_judge(&s_fz, 9, 2) == -1, "a harvest since the fence: lapsed");
    CHECK(!tc_fz_active(&s_fz, 2, 9) && !tc_fz_protected(&s_fz, 2, 9), "a lapsed fence's watch is neither asked nor kept");
    /* marks do not carry from one fence to the next */
    tc_fz_open(&s_fz, 11, 1); tc_fz_mark(&s_fz, 3); s_fz.capo[3] = 1;
    tc_fz_open(&s_fz, 12, 1);
    CHECK(!tc_fz_protected(&s_fz, 3, 12), "an earlier fence's copy is not kept for the next");
    CHECK(tc_fz_judge(&s_fz, 12, 1) == 1 && !tc_fz_active(&s_fz, 3, 12), "nor read");
    s_fz.id = 0xFFFFFFFFu;
    tc_fz_open(&s_fz, 13, 1);
    CHECK(s_fz.id == 1u && s_fz.chk[100] != s_fz.id, "the serial skips 0 (never an unmarked slot's)");
    /* a hot slot over the copy cap (300 KB): reset at the fence, then watched */
    { slot_t t = { 0x05000000u, 300u << 10, 0, 0 };
      tc_wt_track(t.off, t.len);
      for (int k = 0; k < 6; k++) { memset(a + t.off, k, t.len); tc_wt_round_begin(); }   /* a loading screen */
      memset(a + t.off, 0x40, t.len);                                                     /* before the fence */
      tc_fz_open(&s_fz, 15, 1);
      t.vround = s_tcw.round;
      CHECK(tc_wt_span_hot(t.off, t.len), "hot after the loading rounds");
      CHECK(tc_wt_written_now(t.off, t.len), "a hot page stays dirty: its write watch cannot tell");
      tc_wt_reset_span(t.off, t.len);
      CHECK(!tc_wt_written_now(t.off, t.len), "reset at the fence: nothing written since");
      a[t.off + (200u << 10)] = 0x41;                                                     /* after the fence */
      CHECK(tc_wt_written_now(t.off, t.len), "a write after the fence is seen at the replay");
      CHECK(tc_fz_judge(&s_fz, 15, 1) == 1, "the reset is not a harvest: the fence holds");
      tc_wt_round_begin();
      CHECK(tc_wt_dirty_since(t.off, t.len, t.vround), "the next batch's harvest still reports the write"); }
    VirtualFree(s_tcw.gen, 0, MEM_RELEASE); free(s_tcw.hits);
    memset(&s_tcw, 0, sizeof s_tcw);
    VirtualFree(a, 0, MEM_RELEASE);
    printf("fence state: lapse, eviction, serial and hot-slot checks done\n");
}

int main(void)
{
    const uint32_t off_resets = scenario(0, 40, 30);
    const uint32_t on_resets = scenario(1, 40, 30);
    /* with the rule on, the copied pages are reset only in the first frame (before the first note is seen) */
    CHECK(on_resets < off_resets / 4, "rule on: %u resets while copying vs %u with it off", on_resets, off_resets);
    /* TX1: the fence */
    { const uint32_t frames = 400u;
      uint32_t miss_on = 0, miss_off = 0;
      const uint32_t d_on = fence_scenario(1, frames, &miss_on);
      const uint32_t d_off = fence_scenario(0, frames, &miss_off);
      printf("fence: %u frames, binds before the fence not holding its bytes: %u with TEX_FENCE, %u without;"
             " binds after it missing a write: %u / %u\n", frames, d_on, d_off, miss_on, miss_off);
      CHECK(d_on == 0, "TEX_FENCE: %u binds before the fence held bytes written after it", d_on);
      CHECK(d_off > frames / 2, "the old rule should take the write after the fence (%u of %u)", d_off, frames);
      CHECK(miss_on == 0 && miss_off == 0, "a write missed by the next batch: %u / %u", miss_on, miss_off); }
    /* TX1: written both before and after the fence (normal pages, then hot ones) */
    for (uint32_t warm = 0; warm <= 6u; warm += 6u) {
      const uint32_t frames = 200u;
      uint32_t c_on = 0, c_off = 0;
      const uint32_t d_on = fence_capture_scenario(1, frames, warm, &c_on);
      const uint32_t d_off = fence_capture_scenario(0, frames, warm, &c_off);
      printf("fence, written before and after it (%s): %u frames, %u copies at the fence; binds before the fence"
             " not holding its bytes: %u with the copy, %u reading the guest memory\n",
             warm ? "hot after loading rounds" : "normal pages", frames, c_on, d_on, d_off);
      CHECK(c_on == frames, "every fence should copy the written slot (%u of %u)", c_on, frames);
      CHECK(d_on == 0, "capture: %u binds before the fence held bytes written after it", d_on);
      CHECK(d_off == frames, "reading the guest memory, every bind should hold the later write (%u of %u)", d_off, frames); }
    /* TX1: a large slot watched instead of copied */
    { const uint32_t frames = 200u;
      uint32_t exact = 0;
      const uint32_t wrong = fence_watch_scenario(frames, &exact);
      printf("fence, watched: %u frames (a write after the fence in every other one): tc_wt_written_now wrong %u;"
             " frames with none where the memory held the bytes at the fence %u of %u\n", frames, wrong, exact,
             frames / 2u);
      CHECK(wrong == 0, "watched: tc_wt_written_now was wrong in %u frames", wrong);
      CHECK(exact == frames / 2u, "watched: %u of %u frames without a later write held the bytes at the fence",
            exact, frames / 2u); }
    fence_state_scenario();                       /* TX1 review: the fence's state helpers */
    printf("%s (%d failures)\n", s_fail ? "FAILED" : "all passed", s_fail);
    return s_fail ? 1 : 0;
}
