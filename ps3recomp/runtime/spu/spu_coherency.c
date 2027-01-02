/*
 * ps3recomp - PPU <-> SPU lock-line coherence
 *
 * See spu_coherency.h for what this is for. The state here is deliberately
 * plain: a bit per 128-byte line, a small table of the SPU contexts that have
 * ever reserved one, and the lock-line spinlock. Everything that WRITES it runs
 * with the lock-line lock held (the SPU's GETLLAR, the PPU's coherent store),
 * so the read-modify-write on a shared bitmap byte is serialized. Only
 * spu_coh_is_reserved reads without the lock, which is the entire point: it is
 * on every PPU store.
 */

#include <stdlib.h>
#include <string.h>
#include "spu_coherency.h"

#include <stdint.h>
#include <stdio.h>

#ifdef __cplusplus
extern "C" {
#endif

/* ===========================================================================
 * The lock-line lock
 *
 * Moved here from spu_channels.c, where it was a file-static and so could
 * serialize SPU against SPU but not SPU against PPU -- which left the PPU free
 * to write a line in the middle of a PUTLLC's compare-and-commit. Same
 * spinlock, same semantics, now shared. _InterlockedExchange is a clang-cl/MSVC
 * intrinsic (no runtime library symbol needed); elsewhere use the C11
 * equivalent, which lowers to the same LL/SC or lock-xchg on every target.
 * ===========================================================================*/
#if defined(_MSC_VER)
#include <intrin.h>
#include <windows.h>   /* SwitchToThread */
/* Alone on its cache line. Every lock and unlock writes it, and as a bare
 * static it shared 64 bytes with g_spu_ppu_resv_break_hook and the LR
 * counters -- the hook is read by every SPU PUT, so each PUT that followed
 * any SPU's atomic op on another core paid a miss for it. */
static struct { __attribute__((aligned(64))) volatile long v; } s_lockline_line;
#define g_lockline (s_lockline_line.v)
/* Test-and-test-and-set: spin on a plain read (no cache-line ping-pong) with a
 * pause, and yield after a long wait. The bare exchange loop let GH3's four
 * idle job-policy pollers saturate the line and delay every other SPU atomic
 * -- FMOD's mixer task among them, 25-40 ms at a time. */
void spu_lockline_lock(void)
{
    unsigned spins = 0;
    while (_InterlockedExchange(&g_lockline, 1)) {
        do {
            _mm_pause();
            if (++spins >= 4096) { spins = 0; SwitchToThread(); }
        } while (g_lockline);
    }
}
void spu_lockline_unlock(void)
{
    /* Plain release store on x86-64: x86-64 stores already have release
     * semantics, avoiding the expensive LOCK XCHG on every unlock. */
    _ReadWriteBarrier();
    g_lockline = 0;
}
#else
#include <stdatomic.h>
static atomic_flag g_lockline = ATOMIC_FLAG_INIT;
void spu_lockline_lock(void)   { while (atomic_flag_test_and_set_explicit(&g_lockline, memory_order_acquire)) { } }
void spu_lockline_unlock(void) { atomic_flag_clear_explicit(&g_lockline, memory_order_release); }
#endif

/* ===========================================================================
 * The reserved-line bitmap
 *
 * One bit per 128-byte line over the whole 32-bit guest address space: 4 MiB of
 * zero-initialized BSS, of which only the pages around addresses an SPU has
 * actually reserved are ever touched. The reference implementation scopes its
 * bitmap to the one window a single title's SPURS structures live in; this
 * runtime hands out guest memory from several disjoint regions (the ELF image,
 * the sys_memory window at 0x40000000, the raw-SPU local-store windows), and a
 * line outside a hardcoded window would be silently non-coherent, which is the
 * failure this whole file exists to remove.
 * ===========================================================================*/
/* The geometry and the inline reader live in spu_coh_bitmap.h: the PPU store
 * fast path (ppu_loader.cpp) does this lookup inline on every guest store
 * rather than calling spu_coh_is_reserved across the library boundary. */
#include "spu_coh_bitmap.h"

unsigned char g_spu_coh_bitmap[SPU_COH_BITMAP_SZ];

/* Zero until the first GETLLAR anywhere. Keeps the PPU fast path off the
 * bitmap entirely for a title that runs no SPU code, and keeps every existing
 * test that stores through vm_write* paying one compare against a hot global.
 * Written once, under the lock; read unlocked, where a stale zero costs at most
 * one missed event on the very first reservation of the run.
 *
 * On its own cache line: every guest store on every PPU thread reads it, and
 * the registry and counters below are written by SPU threads all the time
 * (a transient job context registers and unregisters per job). */
_Alignas(64) int g_spu_coh_armed;

/* The SPU contexts that have reserved a line. Sized to match the MFC engine
 * registry in spu_channels.c, which is the ceiling on live SPU contexts. */
#define SPU_COH_MAX_CTX 8
_Alignas(64) static spu_context* s_coh_ctxs[SPU_COH_MAX_CTX];

unsigned long g_spu_lr_raise = 0;

/* SPU -> PPU reservation breaking (spu_coherency.h). */
/* Read by every SPU PUT: on a line of its own rather than next to
 * g_spu_lr_raise, which every lost-reservation notify increments. */
__attribute__((aligned(64))) void (*g_spu_ppu_resv_break_hook)(uint64_t lo, uint64_t hi) = 0;
volatile long g_ppu_resv_spu_breaks = 0;

/* One bit per 128-byte line a PPU store-conditional has targeted -- the lines
 * an SPU write can owe a PPU reservation break to. Same shape and cost model
 * as s_coh_bitmap; set with an interlocked OR the first time a line is seen
 * (PPU threads do not hold the lock-line lock there), read without a lock. */
static unsigned char s_ppu_atom_bitmap[SPU_COH_BITMAP_SZ];
static volatile int s_ppu_atom_armed;

void spu_coh_ppu_atomic_note(uint32_t ea)
{
    uint32_t line = ea >> SPU_COH_LINE_SHIFT;
    unsigned char bit = (unsigned char)(1u << (line & 7));
    if (s_ppu_atom_bitmap[line >> 3] & bit) return;
#if defined(_MSC_VER)
    _InterlockedOr8((volatile char*)&s_ppu_atom_bitmap[line >> 3], (char)bit);
#else
    __atomic_fetch_or(&s_ppu_atom_bitmap[line >> 3], bit, __ATOMIC_SEQ_CST);
#endif
    s_ppu_atom_armed = 1;
}

extern volatile long g_ppu_resv_ctx_count;

void spu_coh_break_ppu(uint32_t ea, uint32_t len)
{
    void (*hook)(uint64_t, uint64_t) = g_spu_ppu_resv_break_hook;
    if (!hook || !len || !s_ppu_atom_armed || g_ppu_resv_ctx_count == 0) return;
    const uint64_t lo = (uint64_t)(ea & ~127u);
    const uint64_t hi = ((uint64_t)ea + len + 127u) & ~(uint64_t)127u;
    /* Any marked line in [lo, min(hi, 4 GB))? Tested a bitmap byte (eight
     * lines) at a time: every SPU PUT asks, and a 16 KB one used to walk its
     * 128 lines one bit test at a time. */
    {
        const uint32_t l0 = (uint32_t)(lo >> SPU_COH_LINE_SHIFT);
        const uint32_t l1 = (uint32_t)(((hi < 0x100000000ull ? hi : 0x100000000ull)
                                        >> SPU_COH_LINE_SHIFT) - 1u);   /* inclusive; >= l0 */
        const uint32_t b0 = l0 >> 3, b1 = l1 >> 3;
        const unsigned m0 = 0xFFu << (l0 & 7), m1 = 0xFFu >> (7 - (l1 & 7));
        int any;
        if (b0 == b1) any = (s_ppu_atom_bitmap[b0] & m0 & m1) != 0;
        else {
            any = (s_ppu_atom_bitmap[b0] & m0) != 0;
            for (uint32_t b = b0 + 1; !any && b < b1; b++) any = s_ppu_atom_bitmap[b] != 0;
            if (!any) any = (s_ppu_atom_bitmap[b1] & m1) != 0;
        }
        if (!any) return;
    }
    /* The write has to be visible before the reservations are looked at:
     * without a full barrier the loads in the hook may pass the stores of the
     * commit, and a PPU that reserved the line just then would be neither
     * broken nor shown the new data. */
#if defined(_MSC_VER)
    MemoryBarrier();
#else
    __atomic_thread_fence(__ATOMIC_SEQ_CST);
#endif
    hook(lo, hi);
}

extern uint8_t* vm_base;
/* For the stall dump only: a context's resv_ea can name an uncommitted page
 * (a GETLLAR the MFC rejected still records it), and the dump must not fault. */
static int coh_line_readable(uint32_t ea)
{
#if defined(_MSC_VER)
    MEMORY_BASIC_INFORMATION mi;
    if (!vm_base || !VirtualQuery(vm_base + (ea & ~127u), &mi, sizeof mi)) return 0;
    return mi.State == MEM_COMMIT && !(mi.Protect & (PAGE_NOACCESS | PAGE_GUARD));
#else
    return vm_base != 0;
#endif
}

static uint32_t coh_bswap32(uint32_t v)
{
    return ((v & 0xFFu) << 24) | ((v & 0xFF00u) << 8) | ((v >> 8) & 0xFF00u) | (v >> 24);
}

uint32_t spu_coh_guest_rmw32(uint32_t ea, uint32_t and_mask, uint32_t or_mask)
{
    volatile uint32_t* w = (volatile uint32_t*)(vm_base + (ea & ~3u));
    uint32_t raw, old, nv;
    spu_lockline_lock();
    /* The lock serializes this with SPU commits and with PPU store-conditionals
     * on SPU-reserved lines. A PPU stwcx. to a line no SPU has reserved commits
     * WITHOUT it (ppu_stwcx32: coh == 0), so the word itself is updated with a
     * compare-exchange: a plain read-then-store would overwrite that commit. */
    for (;;) {
        raw = *w;
        old = coh_bswap32(raw);
        nv = (old & and_mask) | or_mask;
        if (nv == old) break;
#if defined(_MSC_VER)
        if ((uint32_t)_InterlockedCompareExchange((volatile long*)w, (long)coh_bswap32(nv), (long)raw) != raw)
            continue;
#else
        { uint32_t exp = raw;
          if (!__atomic_compare_exchange_n((uint32_t*)w, &exp, coh_bswap32(nv), 0,
                                           __ATOMIC_SEQ_CST, __ATOMIC_SEQ_CST)) continue; }
#endif
        if (spu_coh_is_reserved(ea)) spu_coh_notify_write(ea);
        spu_coh_break_ppu(ea, 4);
        break;
    }
    spu_lockline_unlock();
    return old;
}

void spu_coh_reserve(spu_context* ctx, uint32_t ea)
{
    uint32_t line = ea >> SPU_COH_LINE_SHIFT;
    /* Store only on a change. The SPURS kernels re-reserve the same few lines
     * constantly, and an unconditional store dirtied the bitmap byte and the
     * armed flag on every GETLLAR -- cache lines that every PPU store on every
     * thread reads -- for no new information. */
    unsigned char bit = (unsigned char)(1u << (line & 7));
    unsigned char old = g_spu_coh_bitmap[line >> 3];
    if (!(old & bit))
        __atomic_store_n(&g_spu_coh_bitmap[line >> 3], (unsigned char)(old | bit), __ATOMIC_RELAXED);
    if (!g_spu_coh_armed)
        __atomic_store_n(&g_spu_coh_armed, 1, __ATOMIC_RELAXED);

    if (!ctx) return;
    for (int i = 0; i < SPU_COH_MAX_CTX; i++) {
        if (s_coh_ctxs[i] == ctx) return;
        if (s_coh_ctxs[i] == NULL) { s_coh_ctxs[i] = ctx; return; }
    }
    /* More live SPU contexts than the registry holds. The ones already in it
     * still get their events; this one would silently never wake, so say so. */
    { static int warned = 0;
      if (!warned) { warned = 1;
          fprintf(stderr, "[spu-coh] more than %d reserving SPU contexts -- "
                          "spu=0x%X will not receive lock-line events\n",
                  SPU_COH_MAX_CTX, ctx->spu_id);
          fflush(stderr); } }
}

/* Drop a context from the reserving set.
 *
 * There was no way to do this, and the contexts that most need it are
 * TRANSIENT: spu_run_lifted_job_abi runs each job on a STACK-LOCAL
 * spu_context, which registered itself here on its first reservation and then
 * returned. The entry outlived the object, so spu_coh_notify_write walked a
 * dangling pointer -- reading resv_valid, writing event_status and calling
 * spu_ch_wake on reclaimed stack. Undefined behaviour, and observable: Guitar
 * Hero III showed THREE live-looking contexts for one dispatch, stealing each
 * other`s reservations, with every PUTLLC failing "no reservation". */
void spu_coh_unregister(spu_context* ctx)
{
    if (!ctx) return;
    /* Under the lock-line lock, which every walker of s_coh_ctxs holds: a
     * notifier that loaded this pointer just before the NULL store would
     * otherwise go on dereferencing it after the job returned and its stack
     * (or its whole async thread) was gone. GH3 at -O2 crashed that way in
     * spu_coh_notify_write, reading a freed thread stack. */
    spu_lockline_lock();
    for (int i = 0; i < SPU_COH_MAX_CTX; i++)
        if (s_coh_ctxs[i] == ctx) { s_coh_ctxs[i] = NULL; break; }
    spu_lockline_unlock();
}

/* Drop every registered context that lies in [lo, hi) -- a host thread's
 * stack, called as that thread exits. A stack-local context still registered
 * then has leaked past its unregister; the next walker would read an unmapped
 * stack (GH3 at the end of a Havok task: spu_coh_notify_write faulting).
 * ponytail: safety net that also names the leak; find the path that skips
 * spu_coh_unregister if it keeps firing. */
void spu_coh_forget_range(uintptr_t lo, uintptr_t hi)
{
    spu_lockline_lock();
    for (int i = 0; i < SPU_COH_MAX_CTX; i++) {
        uintptr_t c = (uintptr_t)s_coh_ctxs[i];
        if (c >= lo && c < hi) {
            static int _n = 0;
            if (_n++ < 16)
                fprintf(stderr, "[spu-coh] leaked ctx %p (img=%d) dropped at thread exit\n",
                        (void*)c, s_coh_ctxs[i]->image_id);
            s_coh_ctxs[i] = NULL;
        }
    }
    spu_lockline_unlock();
}

/* Is ctx in the notify registry? Only a registered context is woken when its
 * reserved line is written (spu_coh_notify_write), so only it may park on a
 * lost-reservation wait (spu_channels.c spu_ch_lr_wait_parks). */
int spu_coh_is_registered(const spu_context* ctx)
{
    for (int i = 0; i < SPU_COH_MAX_CTX; i++)
        if (s_coh_ctxs[i] == ctx) return 1;
    return 0;
}

/* Stall diagnostics: every registered SPU context's visible state, for the
 * PPU spin detector (ppu_loader.cpp, STALL_DUMP). A SPURS stall shows as
 * kernels parked on their Lr wait plus the one context that is not -- this
 * names where that one is. Transient contexts live on job-thread stacks, so
 * the fields are copied under the lock-line lock (as every walker of the
 * registry must) and printed after it is released. The values themselves are
 * still racy snapshots of running SPUs. */
void spu_coh_dump_contexts(const char* why)
{
    struct snap { const void* c; uint32_t spu, pc, lr, r1, r3, depth, status, evmask, evstat, resv_ea;
                  int img, ovl, task, pol, intr, resv; int rimg[4]; uint32_t rlsa[4], rsize[4];
                  int have_line; uint8_t line[128]; uint8_t arg[16]; };
    static struct snap s[SPU_COH_MAX_CTX];
    int n = 0;
    spu_lockline_lock();
    for (int i = 0; i < SPU_COH_MAX_CTX; i++) {
        const spu_context* c = s_coh_ctxs[i];
        if (!c) continue;
        struct snap* o = &s[n++];
        o->c = c; o->spu = c->spu_id; o->img = c->image_id; o->ovl = (int)c->resident_ovl;
        o->task = (int)c->resident_task; o->pol = c->policy_mode; o->pc = (unsigned)c->pc & 0x3FFFFu;
        o->lr = c->gpr[0]._u32[0] & 0x3FFFFu; o->r1 = c->gpr[1]._u32[0] & 0x3FFFFu;
        o->r3 = c->gpr[3]._u32[0]; o->depth = c->host_depth; o->status = c->status;
        o->intr = (int)c->int_enable; o->evmask = c->event_mask; o->evstat = c->event_status;
        o->resv = c->resv_valid; o->resv_ea = c->resv_ea;
        /* The line the context last reserved, as it is NOW, and LS 0x2FD0
         * (a SPURS task's syscall argument: the object a WAIT_SIGNAL waits
         * on). A task parked in WAIT_SIGNAL after GETLLAR on a sync object
         * shows that object here -- for an LFQueue, whether a waiter is
         * registered (q+0x30 low 5 bits != bits 10-14) while data is ready. */
        o->have_line = (c->resv_ea && coh_line_readable(c->resv_ea)) ? 1 : 0;
        if (o->have_line) memcpy(o->line, vm_base + (c->resv_ea & ~127u), 128);
        if (c->ls) memcpy(o->arg, c->ls + 0x2FD0, 16); else memset(o->arg, 0, 16);
        for (unsigned k = 0; k < 4; k++) {
            o->rimg[k] = c->resident_code[k].image_id;
            o->rlsa[k] = c->resident_code[k].lsa; o->rsize[k] = c->resident_code[k].size;
        }
    }
    spu_lockline_unlock();
    fprintf(stderr, "[stall] %s -- registered SPU contexts (PPU reservations broken by SPU writes: %ld):\n",
            why, (long)g_ppu_resv_spu_breaks);
    for (int i = 0; i < n; i++) {
        const struct snap* o = &s[i];
        fprintf(stderr, "[stall]  ctx %p spu=0x%X img=%d ovl=%d task=%d pol=%d pc=0x%05X lr=0x%05X r1=0x%05X "
                "r3=%08X depth=%u status=0x%X int=%d evmask=0x%X evstat=0x%X resv[%d 0x%08X] slots:",
                o->c, o->spu, o->img, o->ovl, o->task, o->pol, o->pc, o->lr, o->r1, o->r3, o->depth,
                o->status, o->intr, o->evmask, o->evstat, o->resv, o->resv_ea);
        for (unsigned k = 0; k < 4; k++)
            if (o->rimg[k]) fprintf(stderr, " [%d@0x%05X+0x%X]", o->rimg[k], o->rlsa[k], o->rsize[k]);
        fprintf(stderr, "\n");
        fprintf(stderr, "[stall]    ls[0x2FD0]: %02X%02X%02X%02X %02X%02X%02X%02X %02X%02X%02X%02X %02X%02X%02X%02X\n",
                o->arg[0], o->arg[1], o->arg[2], o->arg[3], o->arg[4], o->arg[5], o->arg[6], o->arg[7],
                o->arg[8], o->arg[9], o->arg[10], o->arg[11], o->arg[12], o->arg[13], o->arg[14], o->arg[15]);
        if (o->have_line)
            for (unsigned r = 0; r < 128; r += 32) {
                const uint8_t* q = o->line + r;
                fprintf(stderr, "[stall]    line 0x%08X+%02X:", o->resv_ea & ~127u, r);
                for (unsigned k = 0; k < 32; k += 4)
                    fprintf(stderr, " %02X%02X%02X%02X", q[k], q[k+1], q[k+2], q[k+3]);
                fprintf(stderr, "\n");
            }
    }
    { extern void spu_taskset_dump_parked(void); spu_taskset_dump_parked(); }
    fflush(stderr);
}

int spu_coh_is_reserved(uint32_t addr)
{
    return spu_coh_is_reserved_inline(addr);
}

/* A DMA PUT is issued BY an SPU, and hardware does not take that SPU's own
 * reservation away for its own MFC write -- the MFC is part of the same SPE.
 * Our notify had no way to say "everyone but me", so an SPU that reserved a
 * line and then DMA'd a buffer overlapping it killed its own reservation and
 * its next PUTLLC could never succeed. Guitar Hero III's job policy module
 * livelocks exactly there: 16 million atomic ops on one line, every PUTLLC
 * failing for "no reservation", 600k of them self-inflicted.
 *
 * The PUTLLC path already guards this case by dropping its own reservation
 * before notifying; this gives the DMA path the same ability. */
void spu_coh_notify_write_except(uint32_t ea, const void* self)
{
    uint32_t line = ea & ~127u;
    for (int i = 0; i < SPU_COH_MAX_CTX; i++) {
        spu_context* c = s_coh_ctxs[i];
        if (!c || (const void*)c == self) continue;
        if (c->resv_valid && (c->resv_ea & ~127u) == line) {
            c->event_status |= SPU_EVENT_LR;
            c->resv_valid = 0;
            g_spu_lr_raise++;
            spu_ch_wake(c);
        }
    }
}

void spu_coh_notify_write(uint32_t ea)
{
    uint32_t line = ea & ~127u;
    for (int i = 0; i < SPU_COH_MAX_CTX; i++) {
        spu_context* c = s_coh_ctxs[i];
        if (!c) continue;
        if (c->resv_valid && (c->resv_ea & ~127u) == line) {
            c->event_status |= SPU_EVENT_LR;
            c->resv_valid = 0;          /* reservation lost, PUTLLC must fail */
            /* SPU_PUTLLC_WHY=1: name the agent that killed it. A PUTLLC that
             * always fails for "no reservation" is useless without knowing who
             * took it away -- a peer SPU, or the PPU committing to the line. */
            { static int s_w = -1;
              if (s_w < 0) s_w = getenv("SPU_PUTLLC_WHY") ? 1 : 0;
              if (s_w) { static unsigned long long n;
                  if ((++n % 200000) == 1)
                      fprintf(stderr, "[resv-lost] %llu: line 0x%08X taken from img=%d ctx=%p\n",
                              n, line, c->image_id, (void*)c); } }
            g_spu_lr_raise++;
            /* The event_status store has to be visible before the wake. The
             * waiter re-polls its predicate on a timeout as well, so a
             * straggling store costs latency and not the wakeup itself. */
            spu_ch_wake(c);
        }
    }
}

#ifdef __cplusplus
}
#endif
