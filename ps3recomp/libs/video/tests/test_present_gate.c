/*
 * ps3recomp - tests for the frame-boundary present decision
 * (libs/video/rsx_present_gate.h, used by rsx_d3d12_backend.c's display-clear
 * present).
 *
 *   cc -I libs/video -o /tmp/t libs/video/tests/test_present_gate.c && /tmp/t
 *   clang-cl /nologo -I libs\video libs\video\tests\test_present_gate.c /Fe:t.exe && t.exe
 *
 * A small model of the backend: draws accumulate into a batch, the guest
 * flips, and each display clear asks the gate whether to present the batch
 * (a present empties it). Scenarios:
 *  - inFamous 2's continue: a 7517-draw title menu, then a full-screen movie
 *    of ~15 draws a frame. The old gate presents once every ~126 guest frames,
 *    each batch just over 7517/4 = 1879 draws (the logs' [fps] lines show
 *    draws=1885..1898 at 0.13-0.25 fps); the adaptive gate presents every
 *    frame after one merged pair.
 *  - a lighter view after a heavy one (2000 vs 9700 draws): the old gate
 *    shows merged pairs forever, the adaptive one after one pair.
 *  - DeferredShading's pattern (display clears inside a flip interval with a
 *    1-2 draw intermediate): identical decisions in both modes.
 *  - a title that never flips; flips with no display clear in between; the
 *    reference growing back as soon as heavy frames return.
 *  - a flip count that runs ahead of the drain (flips fired at call time,
 *    landing anywhere relative to the display clears, in bursts): no
 *    intermediate-only batch is ever presented, in either mode, and a light
 *    view after a heavy one still recovers to single-frame presents.
 *  - a held batch consumed by another present path: its hold history is
 *    dropped, not applied to the next batch.
 *  - stream-ordered flips (rsx_pgate_decide_ordered): the city-to-water turn
 *    of inFamous 2's camera (8600 -> 2150 records a frame and back, the
 *    "doubled frame every 2.52 s"), a lighter view, the movie after the menu:
 *    every frame presented on its own, never a merged pair; DeferredShading's
 *    clears present the same sizes (one clear earlier than the size rule: the
 *    whole frame, HUD included); a never-flipping title presents every clear;
 *    the backend's check (rsx_pgate_decide_counted): a flip counted at call
 *    time puts the decisions back on the size rule until a present, and so does
 *    a save-state load for one decision.
 */
#include "rsx_present_gate.h"

#include <stdio.h>
#include <string.h>

static int g_fail = 0, g_checks = 0;

#define CHECK(cond)                                                            \
    do { g_checks++;                                                           \
         if (!(cond)) { printf("FAIL %s:%d  %s\n", __FILE__, __LINE__, #cond); \
                        g_fail++; } } while (0)

#define CHECK_EQ(got, want)                                                    \
    do { long _g = (long)(got), _w = (long)(want); g_checks++;                 \
         if (_g != _w) { printf("FAIL %s:%d  %s = %ld, want %ld\n",            \
                                __FILE__, __LINE__, #got, _g, _w);             \
                         g_fail++; } } while (0)

/* The backend, reduced to what the gate sees. */
typedef struct {
    rsx_pgate g;
    int adapt;
    int ordered;           /* PRESENT_ORDERED */
    unsigned unord, snap;  /* the call-time flip count, and its value at the last present */
    unsigned batch;        /* records accumulated since the last present */
    unsigned fc;           /* guest flip count */
    unsigned presents;
    unsigned last_size;    /* batch size of the last present */
    unsigned min_size, max_size;
    unsigned rebased, halved;
} sim;

static void sim_init(sim* s, int adapt)
{
    memset(s, 0, sizeof *s);
    s->adapt = adapt;
    s->min_size = ~0u;
}
static void sim_draws(sim* s, unsigned n) { s->batch += n; }
static void sim_flip(sim* s) { s->fc++; }
static void sim_flip_calltime(sim* s) { s->unord++; s->fc++; }   /* counted at call time */
/* A display clear with display draws in the batch: returns 1 if it presented. */
static int sim_clear(sim* s)
{
    int rc = RSX_PGATE_REF_KEPT;
    if (rsx_pgate_decide_counted(&s->g, s->batch, s->fc, s->unord, &s->snap, s->adapt, s->ordered,
                                 &rc, NULL) != RSX_PGATE_PRESENT)
        return 0;
    if (rc == RSX_PGATE_REF_REBASED) s->rebased++;
    if (rc == RSX_PGATE_REF_HALVED) s->halved++;
    s->presents++;
    s->last_size = s->batch;
    if (s->batch < s->min_size) s->min_size = s->batch;
    if (s->batch > s->max_size) s->max_size = s->batch;
    s->batch = 0;
    return 1;
}
static void sim_reset_stats(sim* s)
{
    s->presents = 0; s->min_size = ~0u; s->max_size = 0; s->rebased = s->halved = 0;
}
/* One guest frame the way inFamous 2 orders it: the display clear that starts
 * the frame (the backend's boundary), the frame's draws, then the flip. */
static int sim_frame(sim* s, unsigned draws)
{
    int p = sim_clear(s);
    sim_draws(s, draws);
    sim_flip(s);
    return p;
}

/* The title menu (7517 draws a frame), then the 70 s city-intro movie:
 * 2087 movie frames, 13..18 draws each. */
static void test_movie_after_menu(void)
{
    static const unsigned movie[6] = { 15, 13, 17, 16, 18, 14 };
    for (int adapt = 0; adapt <= 1; adapt++) {
        sim s; sim_init(&s, adapt);
        for (int i = 0; i < 600; i++) sim_frame(&s, 7500 + (unsigned)(i % 18));
        CHECK_EQ(s.g.ref, 7517);
        sim_reset_stats(&s);
        sim_frame(&s, movie[0]);          /* presents the last menu frame */
        CHECK_EQ(s.last_size, 7500 + 599 % 18);
        sim_reset_stats(&s);
        for (int i = 1; i < 2087; i++) sim_frame(&s, movie[i % 6]);
        if (!adapt) {
            /* once per ~126 frames, each batch just over 7517/4 = 1879 */
            CHECK(s.presents >= 15 && s.presents <= 17);
            CHECK(s.min_size >= 1879 && s.max_size < 1879 + 18);
            CHECK_EQ(s.rebased, 0);
            printf("  old gate:      %u presents over 2086 movie frames (%.2f fps at 29.97), batches %u..%u draws\n",
                   s.presents, s.presents * 29.97 / 2086.0, s.min_size, s.max_size);
        } else {
            /* one merged pair, then every frame */
            CHECK_EQ(s.presents, 2086 - 1);
            CHECK_EQ(s.rebased, 1);
            CHECK(s.max_size <= 2 * 18 && s.min_size >= 13);
            CHECK(s.g.ref <= 18);
            printf("  adaptive gate: %u presents over 2086 movie frames (%.2f fps at 29.97), batches %u..%u draws\n",
                   s.presents, s.presents * 29.97 / 2086.0, s.min_size, s.max_size);
        }
        /* the world comes back: heavy frames raise the reference at once and
         * every frame presents on its own again */
        sim_reset_stats(&s);
        for (int i = 0; i < 100; i++) sim_frame(&s, 2400 + (unsigned)(i % 50));
        CHECK(s.presents >= 99);
        CHECK(s.g.ref >= 2400);
    }
}

/* A lighter view (2000 draws) after the heaviest one (9700). */
static void test_lighter_view(void)
{
    for (int adapt = 0; adapt <= 1; adapt++) {
        sim s; sim_init(&s, adapt);
        for (int i = 0; i < 50; i++) sim_frame(&s, 9700);
        sim_reset_stats(&s);
        sim_frame(&s, 2000);              /* presents the last heavy frame */
        sim_reset_stats(&s);
        for (int i = 0; i < 300; i++) sim_frame(&s, 2000);
        if (!adapt) {
            CHECK_EQ(s.presents, 150);    /* merged pairs: half the frame rate */
            CHECK_EQ(s.min_size, 4000);
        } else {
            CHECK_EQ(s.presents, 299);    /* one merged pair, then single frames */
            CHECK_EQ(s.halved, 1);
            CHECK_EQ(s.max_size, 4000);
            CHECK_EQ(s.min_size, 2000);
        }
    }
}

/* DeferredShading: two display clears per flip -- the frame's own (after the
 * flip) and the HUD pass's, whose batch holds only the 2 HUD draws -- in both
 * orders. Every intermediate is held and every present is a whole frame, in
 * both modes, with identical decisions. */
static void test_deferred_shading(void)
{
    for (int order = 0; order <= 1; order++) {
        sim a, b; sim_init(&a, 0); sim_init(&b, 1);
        sim* both[2] = { &a, &b };
        unsigned decisions[2][4096]; unsigned nd[2] = { 0, 0 };
        for (int k = 0; k < 2; k++) {
            sim* s = both[k];
            for (int f = 0; f < 1010; f++) {
                if (f == 10) { sim_reset_stats(s); nd[k] = 0; }   /* past the first flip */
                if (order == 0) {
                    decisions[k][nd[k]++] = (unsigned)sim_clear(s);   /* clear 0x0 */
                    sim_draws(s, 146);
                    decisions[k][nd[k]++] = (unsigned)sim_clear(s);   /* clear 0x440000 (HUD) */
                    sim_draws(s, 2);
                } else {
                    sim_draws(s, 2);                                   /* HUD first */
                    decisions[k][nd[k]++] = (unsigned)sim_clear(s);
                    sim_draws(s, 146);
                    decisions[k][nd[k]++] = (unsigned)sim_clear(s);
                }
                sim_flip(s);
            }
        }
        CHECK_EQ(nd[0], nd[1]);
        CHECK(memcmp(decisions[0], decisions[1], nd[0] * sizeof(unsigned)) == 0);
        CHECK(a.presents >= 999 && a.presents <= 1000);
        CHECK(b.presents >= 999 && b.presents <= 1000);
        CHECK(b.min_size >= 146);         /* no 1-2 draw intermediate was ever shown */
        CHECK_EQ(b.rebased, 0);
        CHECK_EQ(b.halved, 0);
    }
}

/* A title that never flips presents at every display clear in both modes. */
static void test_never_flips(void)
{
    for (int adapt = 0; adapt <= 1; adapt++) {
        sim s; sim_init(&s, adapt);
        for (int i = 0; i < 100; i++) { sim_draws(&s, i & 1 ? 1000 : 3); CHECK_EQ(sim_clear(&s), 1); }
        CHECK_EQ(s.presents, 100);
    }
}

/* Two flips between display clears with full frames in the batch (a title
 * that does not clear its display every frame): presented, reference kept. */
static void test_two_flips_full_frames(void)
{
    sim s; sim_init(&s, 1);
    for (int i = 0; i < 20; i++) sim_frame(&s, 800);
    const unsigned ref = s.g.ref;
    sim_reset_stats(&s);
    for (int i = 0; i < 50; i++) {
        sim_draws(&s, 800); sim_flip(&s);
        sim_draws(&s, 800); sim_flip(&s);
        CHECK_EQ(sim_clear(&s), 1);
    }
    CHECK_EQ(s.presents, 50);
    CHECK_EQ(s.g.ref, ref);               /* per-flip size 800, not 1600 */
    CHECK_EQ(s.halved + s.rebased, 0);
}

/* The old gate let a merged batch raise the reference: a stall that piled up
 * four 1000-draw frames made "a full frame" 4000, and every later 700-draw
 * frame was held for a second one. The adaptive gate records 1000 per flip. */
static void test_merged_batch_does_not_inflate(void)
{
    for (int adapt = 0; adapt <= 1; adapt++) {
        sim s; sim_init(&s, adapt);
        for (int i = 0; i < 20; i++) sim_frame(&s, 1000);
        for (int i = 0; i < 3; i++) { sim_draws(&s, 1000); sim_flip(&s); }
        sim_clear(&s);
        CHECK_EQ(s.g.ref, adapt ? 1000 : 4000);   /* 3 frames + the last unpresented one */
        sim_reset_stats(&s);
        for (int i = 0; i < 100; i++) sim_frame(&s, 700);
        if (adapt) CHECK(s.presents >= 99);
        else       CHECK_EQ(s.presents, 49);
    }
}

/* Deterministic LCG for the racing-flip scenarios. */
static unsigned g_rng = 12345u;
static unsigned rnd(unsigned n) { g_rng = g_rng * 1103515245u + 12345u; return (g_rng >> 16) % n; }

/* Flips counted ahead of the drain: per drained frame 0, 1 or 2 flips (one on
 * average), each landing before, between or after the frame's display clears. */
static unsigned racing_flips(unsigned slot_of[2])
{
    const unsigned r = rnd(4), n = r == 0 ? 0u : r == 3 ? 2u : 1u;
    for (unsigned i = 0; i < n; i++) slot_of[i] = rnd(3);
    return n;
}

/* DeferredShading's HUD-first order (2-draw HUD, display clear, 146-draw
 * frame, display clear) with a racing flip count. The old gate never presents
 * the 2-draw intermediate on its own; neither may the adaptive one -- a rule
 * keyed on "two flips since the last present" would, because here two flips
 * can land while the batch holds only the HUD. */
static void test_racing_flips_deferred(void)
{
    for (int adapt = 0; adapt <= 1; adapt++) {
        sim s; sim_init(&s, adapt);
        g_rng = 777u;
        for (int f = 0; f < 4000; f++) {
            if (f == 20) sim_reset_stats(&s);
            unsigned slot[2] = { 9, 9 };
            const unsigned n = racing_flips(slot);
            for (unsigned i = 0; i < n; i++) if (slot[i] == 0) sim_flip(&s);
            sim_draws(&s, 2);
            sim_clear(&s);
            for (unsigned i = 0; i < n; i++) if (slot[i] == 1) sim_flip(&s);
            sim_draws(&s, 146);
            sim_clear(&s);
            for (unsigned i = 0; i < n; i++) if (slot[i] == 2) sim_flip(&s);
        }
        CHECK(s.min_size >= 146);         /* no 1-2 draw intermediate was ever shown */
        CHECK(s.g.ref >= 4u * 3u);        /* the HUD stays under a quarter of the reference */
        /* The old gate's reference is inflated by the batches a zero-flip frame
         * merges (~890), so most single frames are held for a second one; the
         * adaptive gate presents most frames on their own. */
        if (adapt) CHECK(s.presents >= 2800);
        printf("  racing flips, deferred (%s): %u presents over 3980 frames, batches %u..%u, ref %u, halved %u\n",
               adapt ? "adaptive" : "old gate", s.presents, s.min_size, s.max_size, s.g.ref, s.halved);
    }
}

/* A racing flip count, single display clear per frame: the movie after the
 * menu. The adaptive gate still re-bases and presents nearly every frame. */
static void test_racing_flips_movie(void)
{
    sim s; sim_init(&s, 1);
    g_rng = 4242u;
    for (int i = 0; i < 600; i++) sim_frame(&s, 7500 + (unsigned)(i % 18));
    sim_reset_stats(&s);
    unsigned frames = 0;
    for (int f = 0; f < 2000; f++) {
        unsigned slot[2] = { 9, 9 };
        const unsigned n = racing_flips(slot);
        for (unsigned i = 0; i < n; i++) if (slot[i] == 0) sim_flip(&s);
        sim_clear(&s);
        for (unsigned i = 0; i < n; i++) if (slot[i] != 0) sim_flip(&s);
        sim_draws(&s, 15);
        frames++;
    }
    CHECK(s.rebased >= 1);
    CHECK(s.max_size <= 7517u + 15u * 4u);   /* only the first present holds the menu frame */
    CHECK(s.presents * 10u >= frames * 6u);  /* >= 6 presents per 10 frames (a zero-flip frame
                                              * merges into the next by design), not 1 per 126 */
    printf("  racing flips, movie: %u presents over %u frames, rebased %u, ref %u\n",
           s.presents, frames, s.rebased, s.g.ref);
}

/* A batch held as an intermediate, then presented by another path (the batch
 * empties without this gate deciding): the next batch is a new one, so its
 * first small clear is held, not taken for a merged present. */
static void test_consumed_elsewhere(void)
{
    sim s; sim_init(&s, 1);
    for (int i = 0; i < 20; i++) sim_frame(&s, 1000);
    CHECK_EQ(sim_clear(&s), 1);           /* the last full frame */
    sim_flip(&s);
    sim_draws(&s, 100);                   /* the next frame's intermediate */
    CHECK_EQ(sim_clear(&s), 0);           /* held (100 < 1000/4) */
    s.batch = 0;                          /* another present path took it */
    sim_flip(&s);
    sim_draws(&s, 50);
    CHECK_EQ(sim_clear(&s), 0);           /* still held: a fresh batch's first small clear */
    CHECK_EQ(s.rebased, 0);
    CHECK_EQ(s.g.ref, 1000);
}

/* ---- stream-ordered flips ------------------------------------------------ */

/* inFamous 2's camera under a steady scripted pan: per frame 2000..8600
 * records and back every 189 frames (a 2.52 s turn at 75 fps), five turns.
 * The size rule shows one merged pair per heavy-to-light turn (the batch
 * holding a whole frame plus the next one's first part); stream-ordered flips
 * present every frame on its own. */
static unsigned turn_draws(int i)
{
    const int k = i % 189, h = k < 95 ? k : 189 - k;      /* 0..94..0 */
    return 2000u + (unsigned)(h * h) * 6600u / (94u * 94u);
}
static void test_ordered_city_turn(void)
{
    for (int ordered = 0; ordered <= 1; ordered++) {
        sim s; sim_init(&s, 1); s.ordered = ordered;
        for (int i = 0; i < 189; i++) sim_frame(&s, turn_draws(i + 95));   /* start heavy */
        sim_reset_stats(&s);
        unsigned merged = 0;
        for (int i = 0; i < 5 * 189; i++) {
            const unsigned before = s.presents;
            const unsigned want = turn_draws(i + 95 + 189 - 1);   /* the frame this clear ends */
            sim_frame(&s, turn_draws(i + 95 + 189));
            if (s.presents != before && s.last_size > want) merged++;
        }
        if (!ordered) {
            CHECK(merged >= 5);                        /* at least one per turn */
            CHECK(s.presents <= 5u * 189u - 5u);
        } else {
            CHECK_EQ(merged, 0);
            CHECK_EQ(s.presents, 5 * 189);             /* every frame, on its own */
            CHECK(s.max_size <= 8600u && s.min_size >= 2000u);
            CHECK_EQ(s.rebased + s.halved, 0);
        }
        printf("  city turn (%s): %u presents over %d frames, %u merged\n",
               ordered ? "ordered flips" : "size rule", s.presents, 5 * 189, merged);
    }
}

/* A lighter view after the heaviest one, ordered flips: no merged pair. */
static void test_ordered_lighter_view(void)
{
    sim s; sim_init(&s, 1); s.ordered = 1;
    for (int i = 0; i < 50; i++) sim_frame(&s, 9700);
    sim_reset_stats(&s);
    sim_frame(&s, 2000);                  /* presents the last heavy frame */
    CHECK_EQ(s.last_size, 9700);
    sim_reset_stats(&s);
    for (int i = 0; i < 300; i++) sim_frame(&s, 2000);
    CHECK_EQ(s.presents, 300);
    CHECK_EQ(s.max_size, 2000);
    CHECK_EQ(s.g.ref, 2000);              /* the reference is the last whole frame */
    /* the old gate's state machine is untouched for a title that later flips
     * at call time: the reference it starts from is the last real frame */
    s.ordered = 0;
    sim_reset_stats(&s);
    for (int i = 0; i < 100; i++) sim_frame(&s, 1900);
    CHECK_EQ(s.presents, 100);
}

/* The movie after the menu, ordered flips: every movie frame presented. */
static void test_ordered_movie(void)
{
    sim s; sim_init(&s, 1); s.ordered = 1;
    for (int i = 0; i < 600; i++) sim_frame(&s, 7500 + (unsigned)(i % 18));
    sim_reset_stats(&s);
    for (int i = 0; i < 2087; i++) sim_frame(&s, 13u + (unsigned)(i % 6));
    CHECK_EQ(s.presents, 2087);
    CHECK(s.max_size <= 7517u);           /* the first present is the last menu frame */
    sim_reset_stats(&s);
    for (int i = 0; i < 100; i++) sim_frame(&s, 15);
    CHECK_EQ(s.presents, 100);
    CHECK(s.max_size <= 18);              /* one movie frame each */
}

/* DeferredShading's two display clears per flip (the frame's own and the HUD
 * pass's 2-draw batch), in both orders, with ordered flips: one present per
 * flip, each a whole frame's worth (148 records), never the 2-draw
 * intermediate alone. (The size rule shows the same sizes one clear later:
 * it holds the first clear after the flip, whose batch is the 2-draw part,
 * and presents at the second.) A never-flipping title: every clear presents. */
static void test_ordered_same_elsewhere(void)
{
    for (int order = 0; order <= 1; order++) {
        sim s; sim_init(&s, 1); s.ordered = 1;
        for (int f = 0; f < 1010; f++) {
            if (f == 10) sim_reset_stats(&s);
            if (order == 0) {
                sim_clear(&s); sim_draws(&s, 146);
                const int p = sim_clear(&s);       /* the HUD pass's clear: no flip since */
                if (f > 0) CHECK_EQ(p, 0);         /* (before the first flip every clear presents) */
                sim_draws(&s, 2);
            } else {
                sim_draws(&s, 2);   sim_clear(&s);
                sim_draws(&s, 146);
                const int p = sim_clear(&s);
                if (f > 0) CHECK_EQ(p, 0);
            }
            sim_flip(&s);
        }
        CHECK_EQ(s.presents, 1000);
        CHECK_EQ(s.min_size, 148);
        CHECK_EQ(s.max_size, 148);
    }
    sim s; sim_init(&s, 1); s.ordered = 1;
    for (int i = 0; i < 100; i++) { sim_draws(&s, i & 1 ? 1000 : 3); CHECK_EQ(sim_clear(&s), 1); }
}

/* A flip counted at call time since the last present: the size rule decides
 * until a present (the call-time count moved since the snapshot), then
 * ordered flips are trusted again. A save-state load (the backend sets the
 * snapshot one behind): the size rule decides once. */
static void test_ordered_fallback(void)
{
    sim s; sim_init(&s, 1); s.ordered = 1;
    for (int i = 0; i < 20; i++) sim_frame(&s, 4000);
    CHECK_EQ(sim_clear(&s), 1);           /* the last 4000-record frame */
    sim_draws(&s, 300); sim_flip_calltime(&s);
    CHECK_EQ(sim_clear(&s), 0);           /* 300 < 4000/4: held, as the size rule does */
    sim_draws(&s, 700); sim_flip(&s);     /* in-stream, but the call-time flip is not presented yet */
    CHECK_EQ(sim_clear(&s), 1);           /* the size rule: the held batch a flip later (merged) */
    CHECK_EQ(s.last_size, 1000);
    sim_draws(&s, 900); sim_flip(&s);
    CHECK_EQ(sim_clear(&s), 1);           /* every flip since that present in-stream: ordered */
    CHECK_EQ(s.last_size, 900);
    CHECK_EQ(s.g.ref, 900);
    for (int i = 0; i < 5; i++) sim_frame(&s, 4000);
    CHECK_EQ(sim_clear(&s), 1);
    s.snap = s.unord - 1u;                /* a load */
    sim_draws(&s, 300); sim_flip(&s);
    CHECK_EQ(sim_clear(&s), 0);           /* the size rule: 300 < 4000/4, held */
    sim_draws(&s, 4000); sim_flip(&s);
    CHECK_EQ(sim_clear(&s), 1);
    sim_draws(&s, 300); sim_flip(&s);
    CHECK_EQ(sim_clear(&s), 1);           /* trusted again after that present */
    CHECK_EQ(s.last_size, 300);
    /* PRESENT_ORDERED=0: the size rule throughout */
    s.ordered = 0;
    for (int i = 0; i < 5; i++) sim_frame(&s, 4000);
    CHECK_EQ(sim_clear(&s), 1);
    sim_draws(&s, 300); sim_flip(&s);
    CHECK_EQ(sim_clear(&s), 0);
}

int main(void)
{
    test_movie_after_menu();
    test_lighter_view();
    test_deferred_shading();
    test_never_flips();
    test_two_flips_full_frames();
    test_merged_batch_does_not_inflate();
    test_racing_flips_deferred();
    test_racing_flips_movie();
    test_consumed_elsewhere();
    test_ordered_city_turn();
    test_ordered_lighter_view();
    test_ordered_movie();
    test_ordered_same_elsewhere();
    test_ordered_fallback();
    printf("%s: %d checks, %d failed\n", g_fail ? "FAIL" : "ok", g_checks, g_fail);
    return g_fail ? 1 : 0;
}
