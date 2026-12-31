/*
 * ps3recomp - RSX reports, conditional rendering, zcull state and the
 * texture-cache epoch, platform-neutral (rsx_report.c).
 *
 * What the hardware does (docs/GROUND_TRUTH.md 5.3):
 *   - ZPASS_PIXEL_COUNT_ENABLE (0x17CC) turns sample counting on and off;
 *     CLEAR_REPORT_VALUE (0x17C8, data = report type) zeroes the counter; the
 *     counter keeps accumulating across GET_REPORTs until the next clear
 *     (T2: PSL1GHT rsx/commands_impl.h SetZPixelCountEnable / SetClearReport /
 *     SetReport; T4: Mesa nouveau nv30_query.c, MIT -- begin = QUERY_RESET +
 *     QUERY_ENABLE 1, end = QUERY_GET + QUERY_ENABLE 0, result = the record's
 *     third word).
 *   - GET_REPORT (0x1800, data = type << 24 | offset) writes the big-endian
 *     CellGcmReportData {u64 timer (ns); u32 value; u32 zero} at offset in the
 *     report context DMA (SET_CONTEXT_DMA_REPORT 0x1A8): REPORT_LOCATION_LOCAL
 *     = the RSX report area (2048 records), REPORT_LOCATION_MAIN = IO
 *     0x0E000000 + offset, and the memory DMAs HOST_BUFFER (IO offset) /
 *     FRAME_BUFFER (local memory offset).
 *   - RENDER_ENABLE (0x1E98): 0x01000000 = render, 0x02000000 | offset =
 *     render only while the report at offset is non-zero (T2 PSL1GHT
 *     SetRenderEnable; T4 nouveau nv40_query_render_condition).
 *
 * inFamous 2 (T3, EBOOT): SET_CONTEXT_DMA_REPORT = 0xFEED0001 (HOST_BUFFER)
 * at 0x4EF5DC and 0x1326B0; func_00131A80 clears, enables, draws a 36-vertex
 * box and reports into its 0x80-byte buffer at IO 0x14080 (indices 5128/5129
 * are IO offsets 0x14080/0x14090, not REPORT_LOCATION_MAIN); the buffer is
 * bound back as a 4x2 Y16_X16 texture (func_00131924, consumer func_000E43AC)
 * and fragment program 97197763A2494DB3 divides the depth-tested count by the
 * untested one: a sun-glow visibility fraction computed on the GPU.
 *
 * The exact count comes from the backend (rsx_report_backend.measure; D3D12
 * occlusion queries in rsx_d3d12_backend.c). Draws record the counter
 * SEGMENT they belong to (rsx_report_draw_tag); a report sums its segments.
 * A report is written into guest memory before anything can observe it: at
 * GET_REPORT (REPORT_SYNC=0), or (REPORT_SYNC=1, default) before the first
 * draw that samples memory under it, before a RENDER_ENABLE test of it, and
 * at every label / semaphore / reference write (rsx_report_sync).
 *
 * The texture rule counts only units the draw's fragment program can fetch
 * (REPORT_PRECISE=1, default; rsx_report_backend.draw_reads). The gate's sun
 * glow draws its second box with the 4x2 record texture still bound to unit 0
 * but a program that does not sample it, so the old rule ("any enabled unit")
 * delivered and flushed before every second box: 19 flushes a frame instead
 * of 10. A report the old rule would have delivered and this one did not is
 * "owed" and is delivered at the next walker stop or flip (rsx_report_idle),
 * so no point the PPU can observe sees it later than before.
 *
 * Toggles: REPORT_EXACT=0 (the old host-array path in cellGcmSys.c, nothing
 * written to guest memory), REPORT_SYNC=0|1, REPORT_LOG=<n>,
 * RENDER_COND=0 (ignore RENDER_ENABLE, draw everything), REPORT_PRECISE=0
 * (every enabled unit triggers a delivery), REPORT_STAT=1 (deliveries by
 * reason every 2 s), REPORT_WHY=<n> (the first n texture-read deliveries).
 * The backend checks every upload: a unit the rule skipped that reads guest
 * memory after all is logged and turns REPORT_PRECISE off for the run.
 * REPORT_TEX_VOLATILE=0 (D3D12 texture cache): validate the record texture
 * like any other instead of re-reading it at every bind with no write-watch
 * round (each delivery rewrites it, and each one starts a new batch).
 * REPORT_TEXREAD_DEFER=1: an A/B probe with WRONG values -- no texture read
 * delivers, so reports reach memory only at walker stops, flips, user
 * commands, labels and references: the timeline a GPU-side delivery of the
 * record texels would have. At the gate (2026-10-22) everything then lands at
 * the frame's reference, and the probe was only 0.66 ms per loop (+2.9%) ahead
 * of the precise rule, so that GPU path was not built then (2026-10-28: +5.0%; REPORT_GPU, below).
 *
 * REPORT_GPU (PF6, default 1; =0 the path above): a draw that samples a 4xh
 * Y16_X16 linear texture over pending ZPASS records -- the gate's sun glow,
 * ten consumers a frame, each a flush and a GPU wait -- delivers nothing and
 * makes a PLAN per such unit instead: each 16-byte row the latest pending
 * report there (its timer, its counter segments) or, with none pending, the
 * four words memory holds. The backend binds a texture of the CPU upload's
 * shape that the GPU fills right before the draw, in the same command list
 * (rsx_d3d12_report.c: the counts of that list's occlusion queries for the
 * row's segments plus the samples collected before, saturated as deliver_n
 * does, each word's halves swapped as the CPU decode does). The reports stay
 * pending and are owed: they reach guest memory at the next walker stop, flip,
 * user command or 2D-engine operation, label, semaphore, reference or RENDER_
 * ENABLE test, written by deliver_n exactly as before. A unit that cannot be
 * planned (another shape, a row a pending report only partly covers, a draw
 * whose route the backend cannot vouch for, a diagnostic that reorders or
 * rewrites records) takes the old delivery. REPORT_GPU_VERIFY=1 compares, after
 * each list ran, every composed row with the value and texels the exact path
 * gives (the delivery's own formula, the CPU decoder) and every delivered
 * value with the GPU's ([RPTVER]).
 */
#ifndef RSX_REPORT_H
#define RSX_REPORT_H

#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

/* NV4097 methods (T2 PSL1GHT rsx/nv40.h names in parentheses). */
#define RSX_M_SET_CONTEXT_DMA_REPORT   0x01A8u  /* (DMA_QUERY) */
#define RSX_M_INVALIDATE_ZCULL         0x0234u
#define RSX_M_CLEAR_ZCULL_SURFACE      0x1438u
#define RSX_M_CLEAR_REPORT_VALUE       0x17C8u  /* (QUERY_RESET) */
#define RSX_M_ZPASS_PIXEL_COUNT_ENABLE 0x17CCu  /* (QUERY_ENABLE) */
#define RSX_M_GET_REPORT               0x1800u  /* (QUERY_GET) */
#define RSX_M_ZCULL_STATS_ENABLE       0x1804u
#define RSX_M_ZCULL_EN                 0x1D84u
#define RSX_M_RENDER_ENABLE            0x1E98u
#define RSX_M_ZCULL_CONTROL0           0x1EA4u
#define RSX_M_ZCULL_CONTROL1           0x1EA8u
#define RSX_M_SCULL_CONTROL            0x1EACu
#define RSX_M_INVALIDATE_TEXTURE_CACHE 0x1FD8u  /* (TEX_CACHE_CTL) */

/* Context DMA handles (libgcm ABI constants). */
#define RSX_DMA_FRAME_BUFFER  0xFEED0000u
#define RSX_DMA_HOST_BUFFER   0xFEED0001u
#define RSX_DMA_REPORT_LOCAL  0x66626660u
#define RSX_DMA_REPORT_MAIN   0xBAD68000u

#define RSX_REPORT_ZPASS      1u          /* CELL_GCM_ZPASS_PIXEL_CNT */
#define RSX_REPORT_LOCAL_N    2048u       /* records in the local report area */
#define RSX_REPORT_MAIN_IO    0x0E000000u /* REPORT_LOCATION_MAIN base (IO) */
#define RSX_REPORT_NO_EA      0xFFFFFFFFu

struct rsx_state;

/* What the backend gives the report logic. */
typedef struct rsx_report_backend {
    /* Make every draw tagged with a segment <= seg_hi executed and its
     * samples delivered through rsx_report_add_samples. Returns 1 when that
     * holds, 0 if it cannot (no device, re-entered from a flush). */
    int  (*measure)(void* ud, uint32_t seg_hi);
    /* A counter segment closed: never merge a later draw into the previous
     * record. May be NULL. */
    void (*seg_break)(void* ud);
    void* ud;
    /* Appended (positional initialisers above stay valid; NULL = the old
     * rule). The texture units the draw starting now -- SET_BEGIN_END(prim),
     * program and textures already pushed -- can fetch from guest memory, as
     * a bit mask in *mask. Returns 0 when the backend cannot tell; then every
     * enabled unit counts. Must not change any backend state. */
    int  (*draw_reads)(void* ud, const struct rsx_state* st, uint32_t* mask);
    /* Appended (PF6, REPORT_GPU): 1 when the backend can compose a planned
     * unit's record texels on the GPU for texture unit `unit` of the draw
     * starting now -- the texture it will bind there is at guest address ea,
     * format byte fmt (SET_TEXTURE_FORMAT bits 8-15), w x h --; 0 = deliver
     * as before. NULL = never. */
    int  (*plan_ok)(void* ud, int unit, uint32_t ea, uint32_t fmt, uint32_t w, uint32_t h);
} rsx_report_backend;

void rsx_report_set_backend(const rsx_report_backend* be);

/* ---- walker side ---------------------------------------------------------- */
/* Every method of the set above; returns 1 if handled. Unhandled methods are
 * left to the caller. REPORT_EXACT=0 leaves GET_REPORT / CLEAR /
 * ZPASS enable unhandled here (0) so the legacy path runs. */
int  rsx_report_method(uint32_t method, uint32_t data);
/* A point where the PPU or an SPU can observe that the RSX got past the
 * reports issued so far (label/semaphore release, SET_REFERENCE, flip):
 * deliver all of them. O(1) when nothing is pending. */
void rsx_report_sync(const char* why);
/* SET_BEGIN_END(prim): deliver pending reports a bound texture would read
 * (tex_ea/tex_len: the units' guest ranges, n units), then evaluate
 * RENDER_ENABLE. Sets the result rsx_report_draw_allowed returns. */
void rsx_report_begin_draw(const uint32_t* tex_ea, const uint32_t* tex_len, int n);
/* The same from the RSX state at SET_BEGIN_END(prim): the guest ranges of the
 * fragment texture units the draw can fetch (computed only while a report is
 * pending). */
void rsx_report_begin(const struct rsx_state* st);
/* A walker stop, a flip, a user command: deliver the reports the old texture
 * rule would already have delivered (see REPORT_PRECISE). O(1) when none. */
void rsx_report_idle(const char* why);
/* Units of the latest SET_BEGIN_END(prim) whose texture covered a pending
 * report but which the precise rule did not count as read; 0 when none. The
 * backend keeps it with each record and checks it at upload. */
uint32_t rsx_report_skip_mask(void);
/* A skipped unit reads guest memory after all: log it and use the old rule
 * for the rest of the run. */
void rsx_report_precise_violation(const char* what);
/* RB_SEQ=<n> diagnostic: a 2D-engine copy read a rendered surface back; the
 * next observer (label, semaphore, reference, flip, user command) is logged
 * with the draws, time and walker stops in between, for n copies. */
void rsx_report_note_blit(const char* what);
/* 1 if [ea, ea+len) covers a place a report record has been written to (the
 * texture cache treats a small texture there as volatile: REPORT_TEX_VOLATILE). */
int rsx_report_written_overlap(uint32_t ea, uint32_t len);
/* 0 while RENDER_ENABLE's condition is false: drop the draw. */
int  rsx_report_draw_allowed(void);
/* Upper bound of the guest bytes a texture unit reads: (pitch, or 16 bytes a
 * texel when swizzled) x height, x6 for a cube, x depth, x2 for mipmaps,
 * capped at 64 MB; 0 when the unit is disabled. location: format bits 0-1
 * (1 local, 2 main). Exposed for tests. */
uint32_t rsx_report_tex_span(uint32_t format, uint32_t control0, uint32_t image_rect,
                             uint32_t control3);

/* ---- backend side --------------------------------------------------------- */
/* Counter segment of the draw being recorded, 0 = counting off. */
uint32_t rsx_report_draw_tag(void);
/* Samples that passed in draws of segment seg (accumulates). */
void rsx_report_add_samples(uint32_t seg, uint64_t samples);
/* Texture-cache epoch: bumped by INVALIDATE_TEXTURE_CACHE (0x1FD8). */
uint32_t rsx_report_tex_epoch(void);
/* Copy-on-sample policy for a draw that samples its own colour target
 * (RT_SELFSAMPLE, read once): returns the mode -- 2 a copy before every such
 * draw (default: memory as the draw starts), 1 one copy per texture-cache
 * epoch and frame (the cache hypothesis, opt-in), 0 the old live view. */
int rsx_selfsample_mode(void);
/* 1 = take a new copy for this draw. have_copy: a copy of this target exists
 * (and, for mode 1, was taken in this frame); copy_epoch: the epoch it was
 * taken in; draw_epoch: the draw's. */
int rsx_selfsample_need_copy(int mode, int have_copy, uint32_t copy_epoch, uint32_t draw_epoch);
/* PF2 (RT_SELFSAMPLE_REUSE, read once): what mode 2 does with a copy it already
 * took in the same replay -- 0 a copy for every unit (the old path), 1 reuse it
 * while nothing has written its plane since, 2 (default) also bring a written
 * copy up to date over its writers' coverage instead of copying the plane
 * whole. Both give the bytes a new copy would hold. Any other value: 0 (it is
 * the kill switch), logged. */
int rsx_selfsample_reuse_level(void);
/* PF2: the colour targets (RTV 0..3) a draw writes, as bits 0..3. bound: bit t
 * = target t is one of the backend's surfaces (bit 0 clear: target A is the
 * backbuffer); cmask: the draw's write masks, a D3D nibble per target (target
 * t at bits 4t..4t+3); all: every bound target (a draw without the guest's
 * pipeline, CMASK_FORCE). An MRT plane after an unbound one counts as written:
 * the bind stops at the gap, so it is not even bound (conservative). */
uint32_t rsx_selfsample_writes(uint32_t bound, uint32_t cmask, int all);
/* PF2: one self-sample copy's standing in the replay (render_frame op loop)
 * that took it; the backend's per-plane copy holds one. A copy is reused only
 * in its own loop: as it is while nothing has written the plane since (clean),
 * or brought up to date over the coverage of the draws that wrote it (its
 * writers: the loop's writer records from wfirst on) -- never after anything
 * else may have written the plane (bar) or after a writer that cannot be drawn
 * again (wbad). */
typedef struct {
    uint32_t loop;      /* the loop of the copy (0: none) */
    int      clean;     /* nothing has written the plane since the copy */
    int      bar;       /* something other than a draw may have written it since */
    int      wbad;      /* a draw that cannot be drawn again wrote it since */
    uint32_t wfirst;    /* the first writer record of its writers */
} rsx_ss_copy;
enum { RSX_SS_COPY = 0, RSX_SS_REUSE = 1, RSX_SS_COVER = 2 };
/* A full copy of the plane in loop `loop`; wn = the loop's writer records so far. */
void rsx_ss_copied(rsx_ss_copy* c, uint32_t loop, uint32_t wn);
/* Anything but a draw that may have written planes in loop `loop` (a clear, a
 * display snapshot; a rebind and the read-only hooks too, conservatively):
 * the copy, clean or written, is copied whole when next sampled. */
void rsx_ss_barrier(rsx_ss_copy* c, uint32_t loop);
/* 1 = a draw of loop `loop` that writes the plane is recorded as a writer. */
int  rsx_ss_takes_writer(const rsx_ss_copy* c, uint32_t loop);
/* A draw wrote the plane; drawable 0: it cannot be drawn again (no guest
 * pipeline, its vertex shader gone, user clip planes, the records full). */
void rsx_ss_written(rsx_ss_copy* c, int drawable);
/* Brought up to date over its writers: clean, the writers from wn on. */
void rsx_ss_covered(rsx_ss_copy* c, uint32_t wn);
/* What a unit of loop `loop` that samples the plane gets at reuse level
 * `level` (rsx_selfsample_reuse_level): RSX_SS_REUSE the copy as it is,
 * RSX_SS_COVER the copy brought up to date over its `writers` writers (level
 * 2, 1..maxw of them), else RSX_SS_COPY a new full copy. */
int  rsx_ss_decide(const rsx_ss_copy* c, uint32_t loop, int level, uint32_t writers, uint32_t maxw);
int  rsx_report_exact_on(void);
int  rsx_report_pending(void);

/* ---- addresses ----------------------------------------------------------- */
/* Guest EA of report offset `off` in context DMA `dma` (RSX_REPORT_NO_EA:
 * unmapped or unknown handle -- logged). */
uint32_t rsx_report_sink_ea(uint32_t dma, uint32_t off);
/* Guest EA of the local report area (RSX_REPORT_LOCAL_N records). */
uint32_t rsx_report_local_base(void);

/* ---- zcull binding (cellGcmBindZcull / cellGcmSetZcull) ------------------ */
typedef struct rsx_zcull_binding {
    uint32_t offset, width, height, cull_start;
    uint32_t z_format, aa_format, dir, format;
    uint32_t sfunc, sref, smask;
    int bound;
} rsx_zcull_binding;
#define RSX_ZCULL_COUNT 8u
/* Record a binding; returns a bit mask of libgcm alignment rules it breaks
 * (1 offset % 4096, 2 width % 64, 4 height % 64, 8 cullStart % 4096,
 * 16 zFormat, 32 dir, 64 format, 128 sFunc) -- logged, never refused. */
uint32_t rsx_zcull_bind(uint32_t index, const rsx_zcull_binding* b);
void     rsx_zcull_unbind(uint32_t index);
const rsx_zcull_binding* rsx_zcull_get(uint32_t index);

/* ---- PF6 REPORT_GPU: a consumer's record texels composed on the GPU ------- */
typedef struct rsx_rplan_row {
    uint32_t mode;      /* 0 sum: base + this list's counts in lo..hi; 1 value known (w[2]); 2 raw words */
    uint32_t w[4];      /* modes 0/1: timer high, timer low, value (mode 1), 0; mode 2: memory's four BE words */
    uint32_t lo, hi;    /* mode 0: the report's counter segments (Pend lo..hi) */
    uint64_t base;      /* mode 0: its folded samples + those of lo..hi collected so far */
    uint32_t seq;       /* modes 0/1: the report's GET number; 0 for raw */
} rsx_rplan_row;
int      rsx_report_gpu_on(void);
int      rsx_report_gpu_verify(void);
/* Units of the latest SET_BEGIN_END(prim) with a plan (bit u), 0 when none;
 * *first = the lowest such unit's plan id, the others follow in unit order. */
uint32_t rsx_report_unit_plans(uint32_t* first);
/* Plan `id` now: its rows (mode 0's base computed now), the texture's guest
 * address and format byte. Returns its row count h (1..4), 0 if not live. */
int      rsx_report_plan_rows(uint32_t id, rsx_rplan_row* rows, uint32_t* ea, uint32_t* fmt);
/* As rsx_report_plan_rows, address / format / h only. */
int      rsx_report_plan_info(uint32_t id, uint32_t* ea, uint32_t* fmt);
/* A replay finished: every plan but the latest BEGIN's (a record carried into
 * the next batch still uses those) is dead. */
void     rsx_report_plans_replayed(void);
/* The backend could not honour a plan: logged, and no NEW plan for the rest
 * of the run (the live ones keep their values and their owed delivery). */
void     rsx_report_plan_violation(const char* what);
/* Deliver, without a measurement, the FIFO prefix of the pending reports whose
 * draws are all collected (counted ones whose segments end below seg_limit:
 * the lowest segment a draw not yet run counts into; uncounted ones). The
 * backend's fallback when a planned unit cannot use its plan (inside a
 * replay, where a measurement would flush recursively). Returns how many. */
int      rsx_report_deliver_complete(uint32_t seg_limit, const char* why);
/* 1 if a pending report overlaps [ea, ea+len). */
int      rsx_report_pending_overlap(uint32_t ea, uint32_t len);
/* A 2D-engine operation (NV3089 / NV308A / NV309E) reads or writes guest
 * memory as the walker passes it: with REPORT_GPU the owed reports land first
 * (the memory the old delivery would have left). O(1) when none. */
void     rsx_report_engine2d(const char* why);
/* REPORT_GPU_VERIFY: report `seq`'s value now -- 1 still pending (its folded +
 * collected samples: complete once the lists of its draws ran), 2 delivered
 * (the value written), 0 unknown. */
int      rsx_report_seq_value(uint32_t seq, uint32_t* v);
/* REPORT_GPU_VERIFY: the value the GPU composed for report `seq` -- compared
 * with the value its delivery writes (now, if written already). */
void     rsx_report_verify_gpu_value(uint32_t seq, uint32_t v);
/* REPORT_GPU_VERIFY: delivered values compared with the GPU's so far, and how many differed. */
void     rsx_report_verify_counts(unsigned long long* cmp, unsigned long long* bad);

/* Reset everything (cellGcmInit, tests). */
void rsx_report_reset(void);

/* Big-endian CellGcmReportData into 16 bytes (exposed for tests). */
void rsx_report_encode(uint8_t out[16], uint64_t timer_ns, uint32_t value);

#ifdef __cplusplus
}
#endif
#endif /* RSX_REPORT_H */
