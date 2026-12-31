/*
 * ps3recomp - event-driven guest poll waits (WAIT_EVENTS)
 *
 * A guest poll loop -- `while (!cond) sys_timer_usleep(N)` -- re-reads guest
 * memory after every sleep. Sub-millisecond sleeps are a SwitchToThread + QPC
 * spin in this runtime (sys_timer.c), so such a loop burns a host core for as
 * long as it waits, and a long period (a 900 us poll) only notices the change
 * up to a period late.
 *
 * A "site" names one such loop by the address of its `sc` (ppu_context.sc_ra)
 * AND the values ctx->lr can have there (the loop's own call sites, or its
 * callers' when it makes no call) -- sc_ra alone can be stale: code lifted
 * without the sc_ra store (libsre_ns: its spin lock at 0x3000BF10 sleeps with
 * usleep(100)) leaves the LAST recorded `sc` in it, so a thread that polled a
 * site and then sleeps in such code would look like the site with unrelated
 * registers. The site supplies two callbacks:
 *   arm(ctx, usec, w)  on the waiting thread, at the usleep: read the guest
 *                      registers, fill `w` with the guest memory the loop
 *                      re-checks (ranges) and whatever ready() needs (p[]).
 *                      Return 0 to leave this call alone (plain sleep).
 *   ready(w)           1 once the loop's condition would pass. Guest memory
 *                      reads only, no side effects; called on the waiter and
 *                      on whatever thread just wrote guest memory.
 * The usleep then blocks on a host event instead of spinning, and the writers
 * -- an SPU PUT/PUTLLC/PUTLLUC landing in a watched range, the RSX walker
 * writing a label into one, a PPU thread entering lv2 (its stores precede the
 * `sc`) -- evaluate ready() and wake it. The sleep ends at the latest after
 * the original period rounded up to the host timer slice
 * (WAIT_EVENTS_SLICE_US), so a missed wake costs one poll, never a hang; it
 * ends early only when ready() holds. After waking the guest
 * re-reads memory exactly as before: what it computes is unchanged; only how
 * many times it polls (already timing-dependent) and how much host CPU the
 * wait costs change. A call whose ready() is already true sleeps the plain
 * way -- the guest wants more than the site's predicate checks, so it gets
 * today's poll period.
 *
 * Sites are title-specific (the title registers them at startup, after the
 * EBOOT is mapped). WAIT_EVENTS=0 turns everything off (today's spin).
 */
#ifndef PS3RECOMP_WAIT_EVENTS_H
#define PS3RECOMP_WAIT_EVENTS_H

#include <stdint.h>
#include <string.h>

#ifdef __cplusplus
extern "C" {
#endif

/* Writer classes (bit index = slot mask index). */
#define WEV_SRC_PPU 0x1u   /* a guest PPU thread entered lv2_syscall */
#define WEV_SRC_SPU 0x2u   /* an SPU PUT / PUTLLC / PUTLLUC committed to main memory */
#define WEV_SRC_RSX 0x4u   /* the RSX walker (or a GCM HLE call) wrote a label */
#define WEV_SRC_ALL 0x7u

#define WEV_MAX_RANGES 4
#define WEV_MAX_PARAMS 12
#define WEV_MAX_SCRA   4
#define WEV_MAX_LR     4

typedef struct wev_watch {
    uint32_t src;                      /* writer classes that can make ready() true
                                        * (preset WEV_SRC_ALL; arm() may narrow it --
                                        * a class left out is noticed at the timeout) */
    uint32_t n;                        /* ranges used (0..WEV_MAX_RANGES) */
    uint32_t ea[WEV_MAX_RANGES];       /* guest ranges whose SPU/RSX writes are worth a look */
    uint32_t len[WEV_MAX_RANGES];
    uint32_t p[WEV_MAX_PARAMS];        /* site parameters (guest addresses, targets) */
} wev_watch;

struct ppu_context;

typedef struct wev_site {
    const char* name;
    uint32_t    sc_ra[WEV_MAX_SCRA];   /* ctx->sc_ra of each `sc` of the loop; 0 = unused */
    int  (*arm)(const struct ppu_context* ctx, uint64_t usec, wev_watch* w);
    int  (*ready)(const wev_watch* w);
    uint32_t    lr[WEV_MAX_LR];        /* ctx->lr values at those `sc`s; all 0 = any
                                        * (a call with another lr sleeps the plain way) */
} wev_site;

/* Register a site (static storage; the table keeps the pointer). Returns 1 if
 * it is active, 0 if WAIT_EVENTS=0 or the table is full. Call before the
 * guest runs. */
int wev_register(const wev_site* site);

/* 1 when WAIT_EVENTS is on (reads the environment on the first call). */
int wev_enabled(void);

/* 1 once a site is registered (WAIT_EVENTS on); never changes after boot. */
extern volatile uint32_t g_wev_on;
/* Slots blocked right now (bit i = slot i): any class, and per class. */
extern volatile uint32_t g_wev_any;
extern volatile uint32_t g_wev_mask[3];

/* Slow path: some waiter is blocked. [ea, ea+size) is the guest range
 * written (ignored for WEV_SRC_PPU, which has no range). */
void wev_poke(uint32_t src, uint32_t ea, uint32_t size);

/* Writer hook, after the guest store. WAIT_EVENTS off: one load. On: a
 * PPU / RSX note first orders its store before the look at g_wev_any
 * (StoreLoad), so a waiter publishing at the same instant either sees the
 * store on its re-check or is seen here -- no missed wake; SPU notes skip
 * the fence (hot path; a race costs one slice), and wev_note_fenced is for
 * callers that just executed a locked instruction (the PUTLLC commit). */
static inline void wev_note_fenced(uint32_t src, uint32_t ea, uint32_t size)
{
    if (__builtin_expect(__atomic_load_n(&g_wev_any, __ATOMIC_RELAXED) != 0u, 0))
        wev_poke(src, ea, size);
}
static inline void wev_note(uint32_t src, uint32_t ea, uint32_t size)
{
    if (__builtin_expect(__atomic_load_n(&g_wev_on, __ATOMIC_RELAXED) != 0u, 0)) {
        if (src != WEV_SRC_SPU) __atomic_thread_fence(__ATOMIC_SEQ_CST);
        wev_note_fenced(src, ea, size);
    }
}

/* Big-endian guest reads for ready() callbacks (vm_base: runtime/memory/vm.h;
 * every 32-bit guest offset is mapped -- the host demand-commits on fault).
 * Raw loads: none of the guest accessor's side effects, so a watch must never
 * name a word whose guest load does something (the GCM ref register's
 * read-driven fence publication, the raw-SPU problem-state window). */
extern uint8_t* vm_base;
static inline uint32_t wev_rd32(uint32_t ea)
{
    uint32_t v; memcpy(&v, vm_base + ea, 4); return __builtin_bswap32(v);
}
static inline uint32_t wev_rd16(uint32_t ea)
{
    uint16_t v; memcpy(&v, vm_base + ea, 2); return (uint32_t)__builtin_bswap16(v);
}
static inline uint32_t wev_rd8(uint32_t ea) { return vm_base[ea]; }

#ifdef __cplusplus
}
#endif

#endif /* PS3RECOMP_WAIT_EVENTS_H */
