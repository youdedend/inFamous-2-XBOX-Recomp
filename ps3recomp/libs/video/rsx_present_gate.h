/*
 * ps3recomp - when a display clear may present the accumulated batch
 * (rsx_d3d12_backend.c, d3d12_clear_impl's frame-boundary present).
 *
 * Header-only and OS-free so the decision can be tested on its own
 * (libs/video/tests/test_present_gate.c).
 *
 * The backend presents a guest frame at the DISPLAY clear that starts the
 * next one, and only once a flip has landed since its last present. A title
 * that clears its display several times per flip (DeferredShading: back
 * buffer, HUD pass, ...) reaches such a clear with only an intermediate in
 * the batch, so a batch below a quarter of a full frame keeps accumulating.
 *
 * "A full frame" used to be the largest batch ever seen. It never came down:
 * inFamous 2's title menu draws ~7500 records a frame, so every later frame
 * under ~1880 records was held until that many had piled up. The full-screen
 * movies (8-16 records a frame, the game flipping ~30 times a second) were
 * presented once every 4-7 s -- 0.13-0.25 fps, each shown frame holding
 * 120-220 guest frames (draws=1885..1898 in the [fps] lines, all just over
 * 7517/4). A merged batch also raised the "full frame" itself.
 *
 * Adaptive rule (PRESENT_ADAPT, default on; 0 = the old all-time-max gate for
 * flips under the size rule -- ordered presents below still set the reference,
 * so an A/B of the original gate needs PRESENT_ORDERED=0 as well):
 *   - the reference is fed the size PER FLIP of the batch (a batch that spans
 *     several flips is several frames, not one big one);
 *   - a batch may be held as an intermediate across ONE flip only. A batch
 *     that was already held at an earlier flip and is still under a quarter
 *     of the reference after another flip landed is the title's frames really
 *     being that small now: present it and take its per-flip size as the new
 *     reference;
 *   - a held batch that reached the threshold only after another flip landed
 *     (a merged present) halves the reference when its per-flip size is under
 *     half of it, so a moderately lighter view stops being shown in merged
 *     pairs after one present.
 * Both adaptive steps key on the batch's own hold history, not on the raw
 * number of flips since the last present: a title whose flip count runs ahead
 * of the drain (cellGcmSetFlip / a flip fired at call time) can show two or
 * more flips at a display clear whose batch holds one frame's intermediate,
 * and presenting that would be the strobe this gate exists to prevent.
 * A title that clears its display several times per flip has every
 * intermediate held exactly as before.
 *
 * Stream-ordered flips (rsx_pgate_decide_ordered, PRESENT_ORDERED in the
 * backend, default on): when every flip since the last present was counted by
 * the FIFO walker where it sits in the command stream (a flip word, or the
 * marker _cellGcmSetFlipCommand leaves at the title's command pointer), the
 * count cannot run ahead of the drain, and the display clear after such a
 * flip is the frame boundary for certain: everything before the flip is the
 * frame the RSX scans out. The batch is presented whatever its size, and the
 * reference becomes that frame's per-flip size. The size rule is for flips
 * that may run ahead; applied to ordered ones it held a whole frame whenever
 * the view got lighter than a quarter of the heaviest recent one -- inFamous 2
 * turning from the city (8600 records) to the water (2150): that frame was
 * shown together with the first half of the next (G-buffer, its readbacks and
 * light uploads), ~11 ms late, and one guest frame was never shown -- once per
 * heavy-to-light turn of the camera ("one doubled frame every 2.52 s" under a
 * steady scripted pan). A hold can also settle for good: the present lands on
 * a display clear in the middle of the next frame, every batch is then "the
 * tail of one frame + the head of the next", the tail stays under a quarter,
 * and every frame is shown a frame late (the pier at 9000 records: flip to
 * present 37 ms instead of 20). A title with several display clears per flip
 * (DeferredShading: its frame's clear and a HUD pass) is presented at the
 * first display clear after the flip -- the whole frame up to the flip, HUD
 * included, which is what the RSX scans out -- where the size rule presented
 * the same sizes one clear later (the HUD of one frame with the next frame's
 * scene). Whether the flips were ordered is the backend's call-time flip
 * count, unchanged since the gate's last present (rsx_pgate_decide_counted).
 */
#ifndef RSX_PRESENT_GATE_H
#define RSX_PRESENT_GATE_H

typedef struct rsx_pgate {
    unsigned ref;         /* reference full-frame size, draw records per flip */
    unsigned last_flip;   /* guest flip count at the last present */
    unsigned held;        /* adaptive: the pending batch was held as an intermediate */
    unsigned held_flip;   /*   ... first at this flip count */
    unsigned held_draws;  /*   ... with this many records (a batch only grows) */
} rsx_pgate;

enum {
    RSX_PGATE_PRESENT     = 0,   /* present the batch now */
    RSX_PGATE_HOLD_NOFLIP = 1,   /* no flip since the last present */
    RSX_PGATE_HOLD_SMALL  = 2,   /* an intermediate: keep accumulating */
};

/* How the reference changed on a PRESENT (for the backend's log line). */
enum {
    RSX_PGATE_REF_KEPT    = 0,
    RSX_PGATE_REF_REBASED = 1,   /* held across a flip and still small: ref = per-flip size */
    RSX_PGATE_REF_HALVED  = 2,   /* merged present of a lighter view: ref halved */
};

/* frame_draws: records accumulated since the last present (flushed parts
 * included); fc: the guest's flip count now (0 = the title never flips);
 * adapt: 1 = adaptive rule, 0 = the original all-time-max gate.
 * *ref_change (may be NULL) reports what happened to the reference;
 * *ref_before (may be NULL) gets the reference before this call. */
/* ordered: every flip since the last present was counted at its place in
 * the command stream (see above); 0 = the size rule as before. */
static inline int rsx_pgate_decide_ordered(rsx_pgate* g, unsigned frame_draws, unsigned fc,
                                           int adapt, int ordered, int* ref_change,
                                           unsigned* ref_before)
{
    const unsigned nfl = fc - g->last_flip;              /* flips since the last present */
    const unsigned pf  = (adapt && nfl > 1u) ? frame_draws / nfl : frame_draws;
    if (ref_change) *ref_change = RSX_PGATE_REF_KEPT;
    if (ref_before) *ref_before = g->ref;
    if (pf > g->ref) g->ref = pf;
    if (fc == 0) return RSX_PGATE_PRESENT;               /* clear-only heuristic */
    if (fc == g->last_flip) return RSX_PGATE_HOLD_NOFLIP;
    /* A batch shrinking means another path presented it (ticker, flip-present):
     * its hold history belongs to a batch that is gone. */
    if (g->held && frame_draws < g->held_draws) g->held = 0;
    if (ordered) {                     /* the flip is in the stream before this clear */
        g->ref = pf;
        g->last_flip = fc;
        g->held = 0;
        return RSX_PGATE_PRESENT;
    }
    /* held at an earlier flip, and a later one has landed since */
    const int merged = adapt && g->held && fc != g->held_flip;
    if (g->ref > 16u && frame_draws < g->ref / 4u) {
        if (!merged) {
            if (adapt && !g->held) { g->held = 1u; g->held_flip = fc; g->held_draws = frame_draws; }
            return RSX_PGATE_HOLD_SMALL;
        }
        g->ref = pf;
        if (ref_change) *ref_change = RSX_PGATE_REF_REBASED;
    } else if (merged && pf < g->ref / 2u) {
        g->ref = g->ref / 2u;
        if (ref_change) *ref_change = RSX_PGATE_REF_HALVED;
    }
    g->last_flip = fc;
    g->held = 0;
    return RSX_PGATE_PRESENT;
}

/* The backend's decision: the flips since the last present were ordered when
 * the call-time flip count `unord` is still *snap (that count at the last
 * present; updated on a present). ordered_on = PRESENT_ORDERED. A save-state
 * load sets *snap one behind, so the first decision after it is the size
 * rule's (the restored flips' history is not known). */
static inline int rsx_pgate_decide_counted(rsx_pgate* g, unsigned frame_draws, unsigned fc,
                                           unsigned unord, unsigned* snap, int adapt,
                                           int ordered_on, int* ref_change, unsigned* ref_before)
{
    const int d = rsx_pgate_decide_ordered(g, frame_draws, fc, adapt, ordered_on && unord == *snap,
                                           ref_change, ref_before);
    if (d == RSX_PGATE_PRESENT) *snap = unord;
    return d;
}

/* Flips that may have run ahead of the drain: the size rule. */
static inline int rsx_pgate_decide(rsx_pgate* g, unsigned frame_draws, unsigned fc,
                                   int adapt, int* ref_change, unsigned* ref_before)
{
    return rsx_pgate_decide_ordered(g, frame_draws, fc, adapt, 0, ref_change, ref_before);
}

#endif /* RSX_PRESENT_GATE_H */
