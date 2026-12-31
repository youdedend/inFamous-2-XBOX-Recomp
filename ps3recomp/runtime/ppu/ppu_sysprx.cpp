/*
 * ps3recomp - sysPrxForUser CRT (boot-critical HLE)
 *
 * The first firmware functions a PS3 program calls at startup come from
 * sysPrxForUser (the libc/CRT bridge). Some need the full ppu_context (e.g.
 * sys_initialize_tls sets the thread pointer r13), so they register as
 * context-aware handlers (ps3_hle_register_ctx) rather than through the generic
 * integer-ABI table.
 *
 * NIDs are computed from the names (ps3_compute_nid), so this stays correct
 * without hand-written NID literals.
 */
#include "ppu_recomp.h"     /* ppu_context */
#include "ps3emu/nid.h"     /* ps3_compute_nid */
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
/* win32_compat.h is <windows.h> on Windows (CRITICAL_SECTION for the real
 * lwmutex exclusion) and the POSIX shims elsewhere -- Sleep, DWORD, QPC. */
#include "../platform/win32_compat.h"
#include "../memory/vm.h"   /* VM_HLE_INJECT_BASE -- not platform-specific */
#include "../savestate/ss_core.h"   /* save-state S3 park points in the blocking waits */
#include "../savestate/ss_state.h"  /* save-state KOBJ / KMEM sections and a TIME anchor (M4b, end of file) */
#include "../platform/guest_clock.h"   /* the one guest clock (save states M4c) */

extern "C" uint8_t* vm_base;
extern "C" void ps3_hle_register_ctx(uint32_t nid, const char* name, void (*fn)(ppu_context*));
extern "C" uint32_t vm_read32(uint64_t a);
extern "C" uint64_t vm_read64(uint64_t a);
extern "C" void     vm_write32(uint64_t a, uint32_t v);
extern "C" void     vm_write64(uint64_t a, uint64_t v);

/* Simple bump allocator for TLS areas, in a free vm region below the stack. */
static uint32_t s_tls_next = 0x0E000000u;

/* sys_initialize_tls(u64 main_thread_id, u32 tls_seg_addr, u32 tls_seg_size,
 *                     u32 tls_mem_size) -- set up the main thread's TLS block
 * and point r13 (the PPC64 thread pointer) at it. TLS variables are accessed
 * at r13 - 0x7000 (the static TLS block bias). */
static void sys_initialize_tls(ppu_context* ctx)
{
    uint32_t seg_addr = (uint32_t)ctx->gpr[4];
    uint32_t seg_size = (uint32_t)ctx->gpr[5];
    uint32_t mem_size = (uint32_t)ctx->gpr[6];

    uint32_t block = s_tls_next;
    uint32_t total = ((mem_size + 0x7000u + 0x1000u) + 0xFFFu) & ~0xFFFu;
    s_tls_next += total;

    if (seg_addr && seg_size) memcpy(vm_base + block, vm_base + seg_addr, seg_size);
    if (mem_size > seg_size)  memset(vm_base + block + seg_size, 0, mem_size - seg_size);

    ctx->gpr[13] = block + 0x7000u;   /* thread pointer; TLS data at r13-0x7000 */
    ctx->gpr[3]  = 0;                  /* CELL_OK */
    fprintf(stderr, "[crt] sys_initialize_tls: block 0x%08X, r13=0x%08X (seg 0x%X+%u, mem %u)\n",
            block, (uint32_t)ctx->gpr[13], seg_addr, seg_size, mem_size);
}

/* sys_time_get_system_time() -> microseconds since boot, REAL time.
 * This was a fake counter advancing 1 ms PER CALL ("so callers see time
 * progress") -- so any guest clock built on it ran at call-rate, not
 * wall-time. LBP's Bink movie clock (sysGetSystemTime import 0x8461E528
 * lands here) paced the intro at ~1/10th speed: video decoded at <1 fps,
 * the audio preload threshold took forever to fill (movie stayed silent),
 * and every frontend animation timed off it crawled. */
extern "C" uint64_t ps3_guest_dilate_qpc(int64_t a, int64_t b);   /* GUEST_TIME_SCALE (sys_timer.c) */
#ifdef _WIN32
/* The clock's base: the QPC frequency and count at the first read (frequency
 * 0: not read yet). File scope for the save-state TIME anchor (end of file). */
static LARGE_INTEGER s_systime_freq, s_systime_base;
/* sys_time_get_system_time's value at QPC count q (anchored). */
static uint64_t systime_us_at(LONGLONG q)
{
    uint64_t dq = ps3_guest_dilate_qpc(s_systime_base.QuadPart, q);
    return (uint64_t)(dq / (uint64_t)s_systime_freq.QuadPart * 1000000ull
                    + dq % (uint64_t)s_systime_freq.QuadPart * 1000000ull / (uint64_t)s_systime_freq.QuadPart);
}
#endif
static void sys_time_get_system_time(ppu_context* ctx)
{
#ifdef _WIN32
    /* the one guest clock (runtime/platform/guest_clock.h; save states M4c) */
    if (!s_systime_freq.QuadPart) { QueryPerformanceFrequency(&s_systime_freq); s_systime_base.QuadPart = ps3_guest_qpc(); }
    ctx->gpr[3] = systime_us_at(ps3_guest_qpc());
#else
    struct timespec ts; clock_gettime(CLOCK_MONOTONIC, &ts);
    ctx->gpr[3] = (uint64_t)ts.tv_sec * 1000000ull + (uint64_t)ts.tv_nsec / 1000ull;
#endif
}

/* sys_process_is_stack(u32 addr) -> 1 if addr is in the stack region. We model
 * a single stack just below the TLS region; good enough for boot checks. */
static void sys_process_is_stack(ppu_context* ctx)
{
    uint32_t a = (uint32_t)ctx->gpr[3];
    ctx->gpr[3] = (a >= 0x0E000000u && a < 0x10000000u) ? 1 : 0;
}

/* ---------------------------------------------------------------------------
 * Lightweight mutex (sys_lwmutex) — sysPrxForUser.
 *
 * The CRT guards global/singleton initialization with lwmutexes. If create is
 * a no-op that never initializes the structure, the guarded init is skipped
 * and the protected registry is left with null function pointers (the early
 * boot then spins calling a null vtable entry). We model the structure for
 * real; locking is a no-op owner stamp (the boot is single-threaded).
 *
 * sys_lwmutex_t (big-endian, 24 bytes):
 *   +0x00 owner (u32)   +0x04 waiter (u32)   +0x08 attribute (u32)
 *   +0x0C recursive_count (u32)   +0x10 sleep_queue (u32)   +0x14 pad
 * sys_lwmutex_attribute_t: +0x00 protocol  +0x04 recursive  +0x08 name[8]
 * -----------------------------------------------------------------------*/
#define LWM_OWNER  0x00
#define LWM_ATTR   0x08
#define LWM_RECUR  0x0C
/* Owner id = ctx->thread_id, which is nonzero for every thread since main
 * registers as id 1 (ppu_thread_register_main). The old 0->1 fallback made
 * main alias the FIRST CREATED thread: each passed the other's recursive
 * re-lock check, both "owned" the lock, and (LBP) main + bringup emitted GCM
 * concurrently -- fences vanished mid-ring. A zero id now means an
 * unregistered context (bug); stamp a sentinel that matches no real thread. */
#define LWM_SELF(ctx) ((uint32_t)(ctx)->thread_id ? (uint32_t)(ctx)->thread_id : 0x7FFFFFFEu)

#ifdef _WIN32
static HANDLE lwm_sem(uint32_t addr);   /* fwd (defined below) */
#endif
static void sys_lwmutex_create(ppu_context* ctx)
{
    uint32_t lwm  = (uint32_t)ctx->gpr[3];
    uint32_t attr = (uint32_t)ctx->gpr[4];
    { static long long _n=0; _n++;
      if (getenv("LWM_COUNT") && (_n<=24 || (_n%50000)==0))
        fprintf(stderr, "[LWM] create #%lld lwm=0x%08X attr=0x%08X\n", _n, lwm, attr); }
    uint32_t protocol = attr ? vm_read32(attr + 0) : 0;
    vm_write32(lwm + 0x00, 0);          /* owner */
    vm_write32(lwm + 0x04, 0);          /* waiter */
    vm_write32(lwm + LWM_ATTR, protocol);
    vm_write32(lwm + LWM_RECUR, 0);     /* recursive_count */
    vm_write32(lwm + 0x10, 0);          /* sleep_queue */
    vm_write32(lwm + 0x14, 0);
#ifdef _WIN32
    /* A recreate at a reused address must not inherit a locked slot (e.g. the
     * previous holder exited while holding). Force the semaphore signaled;
     * over-release of an already-free sem fails harmlessly at max count 1. */
    { HANDLE s = lwm_sem(lwm); if (s) ReleaseSemaphore(s, 1, NULL); }
#endif
    ctx->gpr[3] = 0;
}
/* REAL mutual exclusion. The old no-op ("boot is single-threaded") corrupted
 * every lwmutex-protected structure once LBP spun up its worker/loader threads --
 * notably the dlmalloc mspace behind the game's big-allocator, whose tree then
 * fell apart and reported OOM on a tiny request with 100+ MB free.
 *
 * Backed by a binary SEMAPHORE, not a CRITICAL_SECTION: a CS may only be
 * released by its owning thread, but guest code passes lwmutex ownership
 * between threads (LBP's job system) and threads exit while holding -- one
 * cross-thread unlock silently failed and the still-owned CS parked the next
 * locker forever (the Network-node hang). A semaphore releases from any
 * thread. Recursion is handled explicitly via the guest owner/recur fields
 * we stamp (only the holder ever writes owner=self, so the re-lock check is
 * race-free). Keyed by guest address in an open-addressed table. */
#ifdef _WIN32
#define LWM_HASH 65536u
static struct LwmSlot { volatile long addr; HANDLE sem;
    volatile long holder; volatile long long acq_us; volatile long long acq_fences;
    volatile unsigned long long acq_cpu_us; } g_lwm[LWM_HASH];
extern "C" { extern volatile long long g_gcm_ref_pub_count;    /* cellGcmSys.c */
             unsigned long long ppu_thread_cpu_us(unsigned tid);   /* sys_ppu_thread.c */
             unsigned ppu_thread_prof_pc(unsigned tid); }
static volatile long g_lwm_tab_lock = 0;
/* PS3_LWMUTEX_TRACE=1: reconstruct the lwmutex lock-convoy that stalls LBP's loader.
 * Records, per mutex, the acquiring tid + a QPC microsecond timestamp; on a
 * contended block it logs who holds it and for how long; on unlock it flags a
 * long hold. The leaf holder (the one blocked on a non-lwmutex wait) is the
 * convoy root. Default OFF. */
static int lwm_trace(void){ static int v=-1; if(v<0){const char*e=getenv("PS3_LWMUTEX_TRACE"); v=e?1:0;} return v; }
static long long lwm_now_us(void){
#ifdef _WIN32
    static LARGE_INTEGER freq={0}; if(!freq.QuadPart) QueryPerformanceFrequency(&freq);
    LARGE_INTEGER c; QueryPerformanceCounter(&c);
    return (long long)(c.QuadPart*1000000ll/freq.QuadPart);
#else
    return 0;
#endif
}
/* Find an EXISTING slot (no create) for hold-tracking. */
static struct LwmSlot* lwm_find(uint32_t addr){
    if(!addr) return nullptr;
    uint32_t h=(addr*2654435761u)&(LWM_HASH-1);
    for(uint32_t i=0;i<LWM_HASH;i++){ uint32_t idx=(h+i)&(LWM_HASH-1);
        long cur=g_lwm[idx].addr;
        if((uint32_t)cur==addr) return &g_lwm[idx];
        if(cur==0) return nullptr; }
    return nullptr;
}
static HANDLE lwm_sem(uint32_t addr)
{
    if (!addr) return nullptr;
    uint32_t h = (addr * 2654435761u) & (LWM_HASH - 1);
    for (uint32_t i = 0; i < LWM_HASH; i++) {
        uint32_t idx = (h + i) & (LWM_HASH - 1);
        long cur = g_lwm[idx].addr;
        if ((uint32_t)cur == addr) return g_lwm[idx].sem;
        if (cur == 0) {
            while (_InterlockedExchange(&g_lwm_tab_lock, 1)) YieldProcessor();
            HANDLE r = nullptr;
            if (g_lwm[idx].addr == 0) {
                g_lwm[idx].sem = CreateSemaphoreA(NULL, 1, 1, NULL); /* free */
                g_lwm[idx].addr = (long)addr;   /* publish AFTER init (x86 TSO: readers see init) */
                r = g_lwm[idx].sem;
            } else if ((uint32_t)g_lwm[idx].addr == addr) {
                r = g_lwm[idx].sem;
            }
            _InterlockedExchange(&g_lwm_tab_lock, 0);
            if (r) return r;
            /* someone else claimed this slot for a different addr -> keep probing */
        }
    }
    return nullptr;   /* table full (raise LWM_HASH) */
}
#else
static void* lwm_sem(uint32_t) { return nullptr; }
#endif
/* Contention-probe window flag: 0 by default (prints stay bounded). A title's
 * diagnostic code may set it around a suspect wait to uncap the [LWM-BLOCK]
 * logging during that window only (park hunts: gate on state, not counts). */
volatile int g_nd_inpump = 0;
static void sys_lwmutex_lock(ppu_context* ctx)
{
    uint32_t lwm = (uint32_t)ctx->gpr[3];
    uint32_t self = LWM_SELF(ctx);
    /* lv2 ABI: r4 = timeout in microseconds, 0 = infinite. The real kernel
     * returns ETIMEDOUT (0x8001000B) when the wait expires; games rely on that
     * (e.g. LBP's resource loader locks with a 2s timeout in a retry loop so a
     * contended lock yields to other threads instead of hard-blocking). We had
     * been ignoring r4 and always waiting INFINITE, which defeats that pattern. */
    uint64_t timeout_us = ctx->gpr[4];
#ifdef _WIN32
    HANDLE s = lwm_sem(lwm);
    if (s) {
        /* Recursive re-lock by the current holder: bump the count, no wait.
         * Only the holder ever stamps owner=self, so this check is race-free. */
        if (vm_read32(lwm + LWM_OWNER) == self && vm_read32(lwm + LWM_RECUR) > 0) {
            vm_write32(lwm + LWM_RECUR, vm_read32(lwm + LWM_RECUR) + 1);
            ctx->gpr[3] = 0;
            return;
        }
        if (WaitForSingleObject(s, 0) != WAIT_OBJECT_0) {
            /* Contended: log who we're stuck behind (owner stamped at acquire),
             * then block. Bounded diagnostics for park hunts; uncapped while the
             * probe window is open (g_nd_inpump). */
            static long _bl = 0; long _b = ++_bl;
            if (g_nd_inpump || _b <= 40) fprintf(stderr, "[LWM-BLOCK] tid=%llu lwm=0x%08X owner=%u recur=%u tmo=%lluus\n",
                (unsigned long long)ctx->thread_id, lwm, vm_read32(lwm + LWM_OWNER), vm_read32(lwm + LWM_RECUR),
                (unsigned long long)timeout_us);
            if (lwm_trace()) { struct LwmSlot* sl = lwm_find(lwm);
                long h = sl ? sl->holder : 0; long long held = (sl && h) ? (lwm_now_us() - sl->acq_us) : 0;
                fprintf(stderr, "[LWM-CONVOY] tid=%llu BLOCKs lwm=0x%08X -> held-by-tid=%ld for %lldus (guest-owner=%u)\n",
                    (unsigned long long)ctx->thread_id, lwm, h, held, vm_read32(lwm + LWM_OWNER)); fflush(stderr); }
            long long _blk_start = lwm_trace() ? lwm_now_us() : 0;
            DWORD ms = INFINITE;
            if (timeout_us) { uint64_t m = (timeout_us + 999) / 1000; ms = m > 0xFFFFFFFEull ? 0xFFFFFFFEu : (DWORD)m; }
            /* = WaitForSingleObject unless a save-state switch is set. Save-
             * state S3 (M4c): resumed by RE-ISSUE (the NID, filled in at the
             * park). Audited: nothing above writes an argument register (r3
             * lwm, r4 timeout are only read) and the semaphore is not held
             * while parked; a timed lock restarts its full timeout. */
            DWORD wr = ss_wait_handle_ex(ctx, s, ms, SS_W_LWMUTEX, lwm, NULL);
            if (wr == WAIT_TIMEOUT) {           /* honor the timeout: ETIMEDOUT, no acquire */
                if (lwm_trace()) fprintf(stderr, "[LWM-CONVOY] tid=%llu TIMED-OUT on lwm=0x%08X after %lldus (ETIMEDOUT, retry)\n",
                    (unsigned long long)ctx->thread_id, lwm, lwm_now_us() - _blk_start);
                ctx->gpr[3] = (uint64_t)(int64_t)(int32_t)0x8001000Bu;
                return;
            }
            if (lwm_trace()) fprintf(stderr, "[LWM-CONVOY] tid=%llu ACQUIRED lwm=0x%08X after waiting %lldus\n",
                (unsigned long long)ctx->thread_id, lwm, lwm_now_us() - _blk_start);
            if (g_nd_inpump || _b <= 40) fprintf(stderr, "[LWM-GOT] tid=%llu lwm=0x%08X\n", (unsigned long long)ctx->thread_id, lwm);
        }
    }
    if (lwm_trace()) { struct LwmSlot* sl = lwm_find(lwm); if (sl) { sl->holder = (long)self; sl->acq_us = lwm_now_us(); sl->acq_fences = g_gcm_ref_pub_count; sl->acq_cpu_us = ppu_thread_cpu_us(self); } }
#endif
    vm_write32(lwm + LWM_OWNER, self);
    vm_write32(lwm + LWM_RECUR, 1);
    ctx->gpr[3] = 0;   // CELL_OK
}
static void sys_lwmutex_trylock(ppu_context* ctx)
{
    uint32_t lwm = (uint32_t)ctx->gpr[3];
    uint32_t self = LWM_SELF(ctx);
#ifdef _WIN32
    HANDLE s = lwm_sem(lwm);
    if (s) {
        if (vm_read32(lwm + LWM_OWNER) == self && vm_read32(lwm + LWM_RECUR) > 0) {
            vm_write32(lwm + LWM_RECUR, vm_read32(lwm + LWM_RECUR) + 1);
            ctx->gpr[3] = 0;
            return;
        }
        if (WaitForSingleObject(s, 0) != WAIT_OBJECT_0) { ctx->gpr[3] = (uint64_t)(int64_t)(int32_t)0x8001000Bu; return; } // EBUSY
    }
    if (lwm_trace()) { struct LwmSlot* sl = lwm_find(lwm); if (sl) { sl->holder = (long)self; sl->acq_us = lwm_now_us(); sl->acq_fences = g_gcm_ref_pub_count; sl->acq_cpu_us = ppu_thread_cpu_us(self); } }
#endif
    vm_write32(lwm + LWM_OWNER, self);
    vm_write32(lwm + LWM_RECUR, 1);
    ctx->gpr[3] = 0;
}
static void sys_lwmutex_unlock(ppu_context* ctx)
{
    uint32_t lwm = (uint32_t)ctx->gpr[3];
    uint32_t rc = vm_read32(lwm + LWM_RECUR);
    if (rc > 1) {                       /* recursive hold: count down, keep the lock */
        vm_write32(lwm + LWM_RECUR, rc - 1);
        ctx->gpr[3] = 0;
        return;
    }
    vm_write32(lwm + LWM_RECUR, 0);
    vm_write32(lwm + LWM_OWNER, 0);
#ifdef _WIN32
    if (lwm_trace()) { struct LwmSlot* sl = lwm_find(lwm);
        if (sl && sl->holder) { long long held = lwm_now_us() - sl->acq_us;
            if (held > 100000) {
                long long fences = g_gcm_ref_pub_count - sl->acq_fences;
                unsigned long long cpu_now = ppu_thread_cpu_us((unsigned)sl->holder);
                long long cpu_delta = (cpu_now && sl->acq_cpu_us) ? (long long)(cpu_now - sl->acq_cpu_us) : -1;
                fprintf(stderr, "[LWM-CONVOY] tid=%ld RELEASES lwm=0x%08X after holding %lldus (LONG HOLD) fences=%lld cpu=%lldus (%.0f%% cpu-bound) last-hle-from=0x%08X\n",
                    sl->holder, lwm, held, fences, cpu_delta,
                    cpu_delta >= 0 ? 100.0 * (double)cpu_delta / (double)held : -1.0,
                    ppu_thread_prof_pc((unsigned)sl->holder));
                /* Name the critical section: the unlocker IS the holder, so its
                 * guest stack right now is the exit of the long-held region.
                 * Back-chain LR slots are 0 under the DRAIN/fragment model, so
                 * scan the stack for words in the lifted code range instead
                 * (saved return addresses; a lifted func name IS its guest
                 * addr). Same idiom as [exit-chain] in ppu_hle.cpp. */
                uint32_t sp = (uint32_t)ctx->gpr[1];
                char b[1600]; int p = snprintf(b, sizeof b, "[LWM-CONVOY]   holder-bt sp=0x%08X codeptrs:", sp);
                uint32_t prev = 0; int found = 0;
                for (uint32_t a = sp; a < sp + 0x3000 && found < 48; a += 4) {
                    uint32_t v = vm_read32(a);
                    if (v >= 0x00010000u && v < 0x00900000u && v != prev) {
                        p += snprintf(b + p, sizeof(b) - p, " %08X", v); prev = v; found++; }
                }
                fprintf(stderr, "%s\n", b); fflush(stderr);
            }
            sl->holder = 0; } }
    HANDLE s = lwm_sem(lwm);
    /* Semaphore release works from ANY thread (unlike a CS) -- guest code
     * hands lwmutex ownership across threads. Over-release (unlock of a free
     * mutex) fails harmlessly at the max count of 1. */
    if (s) ReleaseSemaphore(s, 1, NULL);
#endif
    ctx->gpr[3] = 0;
}

/* sys_lwcond (sysPrxForUser) — guest-side condition variable, paired with an
 * lwmutex. The CRT and (newly) libsre's cellSpurs create/wait/signal these. Like
 * sys_lwmutex above, model it directly in guest memory so the args stay GUEST
 * EAs (the generic adapter would pass them raw and the C sysPrxForUser impl
 * deref'd them as host pointers -> AV during cellSpurs init). A no-op wait is
 * adequate here: the CRT/SPURS paths that reach us use these for one-shot init
 * handshakes, not long-term blocking. sys_lwcond_t (SDK / RPCS3 layout):
 * +0x00 lwmutex EA (be32), +0x04 lwcond_queue id (be32). Writing the EA as a
 * be64 at +0 left the first word 0, and a title's own wrapper that sanity-checks
 * that word rejected every cond ("wait for invalid cond" -- inFamous 2's FIOS). */
/* The last lwcond_queue id handed out (the guest keeps it at lwcond+4). File
 * scope for the save-state KMEM section (end of file). */
static uint32_t s_lwcond_id = 0x4C000000u;
static void sys_lwcond_create(ppu_context* ctx)
{
    uint32_t lwcond  = (uint32_t)ctx->gpr[3];
    uint32_t lwmutex = (uint32_t)ctx->gpr[4];
    vm_write32(lwcond + 0x00, lwmutex);
    vm_write32(lwcond + 0x04, ++s_lwcond_id);
    ctx->gpr[3] = 0;
}
static void sys_lwcond_destroy(ppu_context* ctx)    { ctx->gpr[3] = 0; }

/* A REAL condition variable. The wait used to be poll-style (release, Sleep(1),
 * reacquire, return) with no-op signals, i.e. every wait was a spurious wakeup
 * a millisecond later. Guests that re-test a precise predicate survive that;
 * inFamous 2's movie player does not: it sets a request state, waits for the
 * main thread to fill in a buffer and signal, and on waking only checks that
 * the state is non-zero -- so it went on with a NULL buffer, and the Bink SPU
 * decoded every frame to EA 0.
 *
 * Each guest lwcond gets a counting semaphore and a waiter count. A waiter
 * registers BEFORE releasing the lwmutex, so a signal between the release and
 * the wait is never lost; a signal hands out one token per registered waiter.
 * An infinite wait still gives up after a safety interval (logged), so a cond
 * signalled by some path we do not model degrades to the old behaviour instead
 * of deadlocking. */
#ifdef _WIN32
#define LWC_HASH 4096
static struct LwcSlot { volatile long addr; HANDLE sem; volatile long waiters; } g_lwc[LWC_HASH];
static volatile long g_lwc_tab_lock = 0;
static struct LwcSlot* lwc_slot(uint32_t addr)
{
    if (!addr) return nullptr;
    uint32_t h = (addr * 2654435761u) & (LWC_HASH - 1);
    for (uint32_t i = 0; i < LWC_HASH; i++) {
        uint32_t idx = (h + i) & (LWC_HASH - 1);
        long cur = g_lwc[idx].addr;
        if ((uint32_t)cur == addr) return &g_lwc[idx];
        if (cur == 0) {
            while (_InterlockedExchange(&g_lwc_tab_lock, 1)) YieldProcessor();
            struct LwcSlot* r = nullptr;
            if (g_lwc[idx].addr == 0) {
                g_lwc[idx].sem = CreateSemaphoreA(NULL, 0, 0x7FFFFFFF, NULL);
                g_lwc[idx].waiters = 0;
                g_lwc[idx].addr = (long)addr;          /* publish after init */
                r = &g_lwc[idx];
            } else if ((uint32_t)g_lwc[idx].addr == addr) {
                r = &g_lwc[idx];
            }
            _InterlockedExchange(&g_lwc_tab_lock, 0);
            if (r) return r;
        }
    }
    return nullptr;
}
/* Wake up to `n` registered waiters (n < 0 = all). */
static void lwc_wake(uint32_t lwcond, long n)
{
    struct LwcSlot* c = lwc_slot(lwcond);
    if (!c) return;
    long woke = 0;
    for (;;) {
        long w = c->waiters;
        if (w <= 0) break;
        long take = (n < 0 || w < n - woke) ? w : n - woke;
        if (take <= 0) break;
        if (_InterlockedCompareExchange(&c->waiters, w - take, w) == w) { woke += take; break; }
    }
    if (woke) ReleaseSemaphore(c->sem, woke, NULL);
}
#endif
static void sys_lwcond_signal(ppu_context* ctx)
{
#ifdef _WIN32
    lwc_wake((uint32_t)ctx->gpr[3], 1);
#endif
    ctx->gpr[3] = 0;
}
static void sys_lwcond_signal_all(ppu_context* ctx)
{
#ifdef _WIN32
    lwc_wake((uint32_t)ctx->gpr[3], -1);
#endif
    ctx->gpr[3] = 0;
}
static void sys_lwcond_signal_to(ppu_context* ctx)
{
#ifdef _WIN32
    lwc_wake((uint32_t)ctx->gpr[3], 1);   /* the named thread is not tracked: wake one */
#endif
    ctx->gpr[3] = 0;
}
#define SS_GUEST_TIDS 64   /* guest thread ids 1..PPU_THREAD_MAX (sys_ppu_thread.h) */
#ifdef _WIN32
/* Save states (KOBJ "lwcond_waits", end of file): each guest thread's lwcond
 * wait in progress -- what only sys_lwcond_wait's locals know: the owner and
 * recursion count it released (written back once it has the mutex again)
 * and, after a timed-out wait, the ETIMEDOUT it will return. A resumed wait
 * needs all three (critique B2). Written by the waiting thread alone, only
 * while save states are armed; read with that thread parked. */
typedef struct lwc_wait_rec { uint32_t lwcond, lwmutex, own, rc, rc_out, phase; } lwc_wait_rec;
enum { LWC_WAIT_NONE = 0, LWC_WAIT_SIGNAL, LWC_WAIT_REACQ };   /* phase: in SS_W_LWCOND / _REACQ */
static lwc_wait_rec s_lwc_wait[SS_GUEST_TIDS + 1];
static lwc_wait_rec* lwc_wait_rec_of(const ppu_context* ctx)
{
    const uint64_t t = ctx->thread_id;
    return (g_ss_armed && t >= 1 && t <= SS_GUEST_TIDS) ? &s_lwc_wait[t] : nullptr;
}
#endif
#ifdef _WIN32
/* The two halves of an lwcond wait, apart because a save-state load resumes
 * a thread in either (M4c, critique B2: an EXACT re-wait, not a spurious
 * wakeup -- the movie player wakes on nothing but a real signal).
 * The SIGNAL half: registered as a waiter (the caller did that), the mutex
 * released, wait for a token; a wait that times out withdraws its
 * registration unless a signal claimed it first. Returns the call's result
 * so far (ETIMEDOUT or 0). Its S3 parks (SS_W_LWCOND) carry the payload a
 * resume needs: the mutex, the recursion to put back, the timeout. */
static int32_t lwcond_wait_signal(ppu_context* ctx, struct LwcSlot* c, uint32_t lwcond, uint32_t lwmutex,
                                  uint32_t rc, DWORD ms, uint64_t timeout, uint32_t nid)
{
    const ss_wait_rec ssw = { nid, lwmutex, rc, (uint32_t)ms, 0ull };
    int32_t rc_out = 0;
    /* ss_wait_handle = WaitForSingleObject unless a save-state switch is
     * set; then it parks (S3) between slices: here the thread is
     * registered as a waiter with the mutex released (LWCOND), and in the
     * REACQ half it re-takes the mutex (LWCOND_REACQ) -- the two restart
     * variants a resumed lwcond_wait needs. */
    if (ss_wait_handle_ex(ctx, c->sem, ms, SS_W_LWCOND, lwcond, &ssw) == WAIT_TIMEOUT) {
        /* Withdraw our registration unless a signal already claimed it,
         * in which case its token is ours to consume. */
        long w;
        for (;;) {
            w = c->waiters;
            if (w <= 0) break;
            if (_InterlockedCompareExchange(&c->waiters, w - 1, w) == w) break;
        }
        if (w <= 0) ss_wait_handle_ex(ctx, c->sem, INFINITE, SS_W_LWCOND, lwcond, &ssw);
        else if (timeout) rc_out = (int32_t)0x8001000Bu;   /* CELL_ETIMEDOUT */
        else { static int _n = 0; if (_n++ < 8)
            fprintf(stderr, "[lwcond] wait on 0x%08X (lwmutex 0x%08X) tid=%llu: no signal "
                    "after %lu ms -- returning anyway\n", lwcond, lwmutex,
                    (unsigned long long)ctx->thread_id, (unsigned long)ms); }
    }
    return rc_out;
}
/* The REACQ half: take the mutex back and put its owner and recursion back
 * (S3 parks SS_W_LWCOND_REACQ carry the mutex, the recursion and the result
 * the call returns). */
static void lwcond_wait_reacq(ppu_context* ctx, HANDLE s, uint32_t lwmutex, uint32_t own, uint32_t rc,
                              int32_t rc_out, uint32_t nid)
{
    const ss_wait_rec ssw = { nid, lwmutex, rc, (uint32_t)rc_out, 0ull };
    ss_wait_handle_ex(ctx, s, INFINITE, SS_W_LWCOND_REACQ, lwmutex, &ssw);
    vm_write32(lwmutex + LWM_OWNER, own);
    vm_write32(lwmutex + LWM_RECUR, rc ? rc : 1);
}
#endif

static void sys_lwcond_wait(ppu_context* ctx)
{
    uint32_t lwcond  = (uint32_t)ctx->gpr[3];
    uint64_t timeout = ctx->gpr[4];       /* microseconds, 0 = forever */
    uint32_t lwmutex = vm_read32(lwcond + 0x00);
    int32_t  rc_out  = 0;
#ifdef _WIN32
    HANDLE s = lwm_sem(lwmutex);
    struct LwcSlot* c = lwc_slot(lwcond);
    if (s && c) {
        static DWORD s_safety_ms = 0;
        if (!s_safety_ms) { const char* e = getenv("PS3_LWCOND_SAFETY_MS");
                            s_safety_ms = e ? (DWORD)strtoul(e, 0, 0) : 500u;
                            if (!s_safety_ms) s_safety_ms = INFINITE; }
        uint32_t own = vm_read32(lwmutex + LWM_OWNER);
        uint32_t rc  = vm_read32(lwmutex + LWM_RECUR);
        lwc_wait_rec* wr = lwc_wait_rec_of(ctx);         /* save states: NULL unless armed */
        if (wr) { wr->lwcond = lwcond; wr->lwmutex = lwmutex; wr->own = own; wr->rc = rc;
                  wr->rc_out = 0; wr->phase = LWC_WAIT_SIGNAL; }
        _InterlockedIncrement(&c->waiters);              /* register first */
        vm_write32(lwmutex + LWM_RECUR, 0);
        vm_write32(lwmutex + LWM_OWNER, 0);
        ReleaseSemaphore(s, 1, NULL);
        DWORD ms = timeout ? (DWORD)((timeout + 999) / 1000) : s_safety_ms;
        /* LWC_LONG=1: report timed waits longer than 2 s (lwcond, timeout, caller). */
        { static int on = -1; if (on < 0) on = getenv("LWC_LONG") ? 1 : 0;
          static int n = 0;
          if (on && timeout > 2000000ull && n++ < 40)
              fprintf(stderr, "[lwcond] long wait 0x%08X timeout=%llu us (%.1f h) tid=%llu lr=0x%llX\n",
                      lwcond, (unsigned long long)timeout, (double)timeout / 3.6e9,
                      (unsigned long long)ctx->thread_id, (unsigned long long)ctx->lr); }
        rc_out = lwcond_wait_signal(ctx, c, lwcond, lwmutex, rc, ms, timeout, 0u);
        if (wr) { wr->rc_out = (uint32_t)rc_out; wr->phase = LWC_WAIT_REACQ; }
        lwcond_wait_reacq(ctx, s, lwmutex, own, rc, rc_out, 0u);
        if (wr) wr->phase = LWC_WAIT_NONE;
    }
#endif
    ctx->gpr[3] = (uint64_t)(int64_t)rc_out;
}

#ifdef _WIN32
/* Save states (M4c): the resumers of an lwcond wait (ss_core.h's S3 table).
 * The thread resumes as this call would have gone on from its park -- the
 * EXACT rule (critique B2): a LWCOND park waits for a token again WITHOUT
 * registering (its registration is in the lwcond's waiter count, which
 * KOBJ's restore brings back with the pending tokens), then re-takes the
 * mutex; a LWCOND_REACQ park re-takes the mutex. Either way owner = this
 * thread, recursion = the payload's, r3 = the result (ETIMEDOUT after a
 * timed-out wait), as the call returns. */
static void ss_resume_lwcond_common(ppu_context* ctx, uint32_t lwcond, const ss_wait_rec* rec, int signal_half)
{
    const uint32_t lwmutex = rec->a, rc = rec->b;
    HANDLE s = lwm_sem(lwmutex);
    struct LwcSlot* c = signal_half ? lwc_slot(lwcond) : nullptr;
    int32_t rc_out = signal_half ? 0 : (int32_t)rec->c;
    if (!s || (signal_half && !c)) { ctx->gpr[3] = 0; return; }   /* (as the call does without them) */
    lwc_wait_rec* wr = lwc_wait_rec_of(ctx);
    if (wr) { wr->lwcond = lwcond; wr->lwmutex = lwmutex; wr->own = LWM_SELF(ctx); wr->rc = rc;
              wr->rc_out = (uint32_t)rc_out; wr->phase = signal_half ? LWC_WAIT_SIGNAL : LWC_WAIT_REACQ; }
    if (signal_half) {
        rc_out = lwcond_wait_signal(ctx, c, lwcond, lwmutex, rc, rec->c ? (DWORD)rec->c : INFINITE, ctx->gpr[4],
                                    rec->nid_or_sc);
        if (wr) { wr->rc_out = (uint32_t)rc_out; wr->phase = LWC_WAIT_REACQ; }
    }
    lwcond_wait_reacq(ctx, s, lwmutex, LWM_SELF(ctx), rc, rc_out, rec->nid_or_sc);
    if (wr) wr->phase = LWC_WAIT_NONE;
    ctx->gpr[3] = (uint64_t)(int64_t)rc_out;
}
static void ss_resume_lwcond(ppu_context* ctx, uint32_t obj, const ss_wait_rec* rec)
{
    ss_resume_lwcond_common(ctx, obj, rec, 1);
}
static void ss_resume_lwcond_reacq(ppu_context* ctx, uint32_t obj, const ss_wait_rec* rec)
{
    (void)obj;
    ss_resume_lwcond_common(ctx, 0, rec, 0);
}
static int ss_lwcond_resumers_set(void)
{
    ss_set_wait_resumer(SS_W_LWCOND, ss_resume_lwcond);
    ss_set_wait_resumer(SS_W_LWCOND_REACQ, ss_resume_lwcond_reacq);
    return 1;
}
namespace { const int s_ss_lwcond_resumers = ss_lwcond_resumers_set(); }
#endif

/* sys_ppu_thread_get_id(vm::ptr<u64> id) -> *id = calling thread's real id.
 * The old fixed "1" broke every am-I-the-designated-thread check in
 * multithreaded titles (LBP's job system routes work by thread identity, so
 * its queues were never serviced and network-init parked forever). */
static void sys_ppu_thread_get_id(ppu_context* ctx)
{
    uint32_t p = (uint32_t)ctx->gpr[3];
    /* Every registered thread has a nonzero id (main = 1 via
     * ppu_thread_register_main); 0 = unregistered scratch ctx, report the same
     * never-a-real-thread sentinel the lwmutex owner stamps use. */
    if (p) vm_write64(p, ctx->thread_id ? (uint64_t)ctx->thread_id : 0x7FFFFFFEull);
    ctx->gpr[3] = 0;
}

/* sys_mmapper_allocate_memory(u32 size, u64 flags, vm::ptr<u32> mem_id) ->
 * hand back a unique opaque id; the backing is the flat VM, so the later
 * search_and_map just needs a non-zero id to track. */
/* id -> size so sys_mmapper_search_and_map (lv2 337) can lay blocks out
 * without overlap. Ids are dense from 0x1000. */
static uint32_t s_mm_sizes[256];
static uint32_t s_mmapper_next_id = 0x1000;
extern "C" uint32_t ps3_mmapper_block_size(uint32_t mem_id)
{
    uint32_t i = mem_id - 0x1000u;
    return (i < 256) ? s_mm_sizes[i] : 0;
}

static uint32_t mmapper_new_id(uint32_t size)
{
    uint32_t id = s_mmapper_next_id++;
    if (id - 0x1000u < 256) s_mm_sizes[id - 0x1000u] = size;
    return id;
}

static void sys_mmapper_allocate_memory(ppu_context* ctx)
{
    uint32_t size       = (uint32_t)ctx->gpr[3];
    uint32_t mem_id_ptr = (uint32_t)ctx->gpr[5];
    uint32_t id         = mmapper_new_id(size);
    if (getenv("PS3_MEMTRACE"))
        fprintf(stderr, "[mmapper] allocate_memory(size=0x%X flags=0x%llX id_ptr=0x%X) -> id 0x%X\n",
                size, (unsigned long long)ctx->gpr[4], mem_id_ptr, id);
    if (mem_id_ptr) vm_write32(mem_id_ptr, id);
    ctx->gpr[3] = 0;
}
/* sys_mmapper_allocate_memory_from_container(u32 size, u32 container, u64 flags,
 * vm::ptr<u32> mem_id) -> id in *r6. flОw's CRT uses this for its heap/mutex pool;
 * it was previously UNregistered (CRT saw failure -> "not enough memory"). */
static void sys_mmapper_allocate_memory_from_container(ppu_context* ctx)
{
    uint32_t size = (uint32_t)ctx->gpr[3];
    uint32_t mem_id_ptr = (uint32_t)ctx->gpr[6];
    uint32_t id = mmapper_new_id(size);
    if (getenv("PS3_MEMTRACE"))
        fprintf(stderr, "[mmapper] alloc_from_container(size=0x%X cid=0x%X flags=0x%llX id_ptr=0x%X) -> id 0x%X\n",
                size, (uint32_t)ctx->gpr[4], (unsigned long long)ctx->gpr[5], mem_id_ptr, id);
    if (mem_id_ptr) vm_write32(mem_id_ptr, id);
    ctx->gpr[3] = 0;
}

/* A handful of CRT helpers the early boot tends to hit; accept and continue. */
static void crt_ok(ppu_context* ctx) { ctx->gpr[3] = 0; }
static void sys_lwmutex_destroy_counted(ppu_context* ctx)
{
    { static long long _n=0; _n++;
      if (getenv("LWM_COUNT") && (_n<=24 || (_n%50000)==0))
        fprintf(stderr, "[LWM] destroy #%lld lwm=0x%08X r4=0x%08X r5=0x%08X\n", _n,
                (uint32_t)ctx->gpr[3], (uint32_t)ctx->gpr[4], (uint32_t)ctx->gpr[5]); }
    ctx->gpr[3] = 0;
}

/* Real preemptive thread create/exit live in the lv2 syscall layer
 * (syscalls/sys_ppu_thread.c) and spawn a host thread that runs the guest
 * entry through the recompiled code. The CRT also reaches them as
 * sysPrxForUser import NIDs (gen_hle_nids can't see them — they're not defined
 * in the sysPrxForUser lib), so bridge the NIDs to the same implementation.
 * Without this the CRT's thread/static-init runs through an uninitialised
 * object table and calls heap addresses as function pointers. */
extern "C" int64_t sys_ppu_thread_create(ppu_context* ctx);
extern "C" int64_t sys_ppu_thread_exit(ppu_context* ctx);
/* The ctx-aware dispatch (ppu_hle.cpp) does NOT propagate a handler return value
 * into gpr[3] -- each ctx handler must set gpr[3] itself. sys_ppu_thread_create
 * signals success by *returning* CELL_OK(0) (it never writes gpr[3]), so we must
 * store that return into gpr[3]. Otherwise gpr[3] is left as the incoming out-ptr
 * (&tid, nonzero) and the guest wrapper reads it as "create failed" -- e.g. LBP's
 * sub_52613C does `v6 = (ret==0); return v6 ? tid : 0`, so a nonzero ret makes it
 * hand back 0 and the caller's init (sub_C1484 / KdConvert) bails. */
static void hle_ppu_thread_create(ppu_context* ctx) { ctx->gpr[3] = sys_ppu_thread_create(ctx); }
static void hle_ppu_thread_exit(ppu_context* ctx)   { ctx->gpr[3] = sys_ppu_thread_exit(ctx); }

/* _cellGcmInitBody (NID 0x15BAE46B) -- the GCM init every PS3 game calls via the
 * cellGcmInit() SDK macro. cellGcmSys.c provides the layout-correct core
 * (cellGcmSetupContext) but needs the owning vm to allocate the guest
 * CellGcmContextData and write the game's context-out pointer; supply those as
 * callbacks. Without this the game's GCM context stays null -> null deref. */
typedef unsigned int (*CellGcmGuestAlloc)(unsigned int, unsigned int);
typedef void (*CellGcmGuestWrite32)(unsigned int, unsigned int);
extern "C" unsigned int cellGcmSetupContext(unsigned int ctx_out_addr,
    unsigned int cmdSize, unsigned int ioSize, unsigned int ioAddress,
    CellGcmGuestAlloc galloc, CellGcmGuestWrite32 gwrite32);

/* Bump from a small scratch region below the main stack (0x0FF00000) and
 * above the TLS image -- a few control structs, never freed. File scope for
 * the save-state KMEM section (end of file). */
static unsigned int s_gcm_bump = 0x0F800000u;
static unsigned int gcm_guest_alloc(unsigned int size, unsigned int align)
{
    if (align < 16) align = 16;
    s_gcm_bump = (s_gcm_bump + align - 1) & ~(align - 1);
    unsigned int a = s_gcm_bump;
    s_gcm_bump += (size + 15u) & ~15u;
    return a;
}
static void gcm_guest_write32(unsigned int addr, unsigned int val) { vm_write32(addr, val); }

/* FIFO command-buffer-full callback. cellGcmSetupContext points the guest
 * context's callback OPD at GCM_FIFO_CALLBACK_SENTINEL_EA; the title's inline
 * gcmReserve calls context->callback(context, count) on ring wrap, which the
 * indirect dispatcher routes here. r3 = guest context EA.
 *
 * Derived from VM_HLE_INJECT_BASE, the same base libs/video/cellGcmSys.c
 * builds the OPD from. This was a second hardcoded copy of the address, and
 * moving the injected block out of guest-allocatable memory updated only one
 * of them: the OPD then pointed at an EA with no registered function, the
 * garbage-vcall guard no-opped the callback, the FIFO never recycled and the
 * title stopped flipping. One definition, one place. */
#define GCM_FIFO_CALLBACK_SENTINEL_EA (VM_HLE_INJECT_BASE + 0x2F00u)
extern "C" void cellGcm_fifo_recycle(unsigned int ctx_ea);
extern "C" void ppu_register_function(uint64_t addr, void (*fn)(ppu_context*));
static void hle_gcm_callback(ppu_context* ctx)
{
    cellGcm_fifo_recycle((unsigned int)ctx->gpr[3]);   /* r3 = context EA */
    ctx->gpr[3] = 0;                                   /* CELL_OK */
}

static void hle_cellGcmInitBody(ppu_context* ctx)
{
    uint32_t ctx_out = (uint32_t)ctx->gpr[3];
    uint32_t cmdSize = (uint32_t)ctx->gpr[4];
    uint32_t ioSize  = (uint32_t)ctx->gpr[5];
    uint32_t ioAddr  = (uint32_t)ctx->gpr[6];
    fprintf(stderr, "[HLE] _cellGcmInitBody(ctx_out=0x%08X, cmdSize=0x%X, ioSize=0x%X, ioAddr=0x%X)\n",
            ctx_out, cmdSize, ioSize, ioAddr);
    cellGcmSetupContext(ctx_out, cmdSize, ioSize, ioAddr, gcm_guest_alloc, gcm_guest_write32);
    ctx->gpr[3] = 0;   /* CELL_OK */
}

/* --- sys_net offline model ---------------------------------------------
 * LBP's net-services tick (sub_11A864) drains its UDP socket with
 * non-blocking recvfrom until it returns -1 (empty socket = EWOULDBLOCK on
 * real firmware). These NIDs were unresolved, and the unresolved default of
 * r3=0 reads as "received a 0-byte packet": the drain loop spins forever
 * while holding the net-manager lwmutex, wedging the whole boot at the
 * Network init node. Model the offline truth instead: no data, no sockets --
 * every receive/poll would-block. errno lives in a guest scratch cell since
 * _sys_net_errno_loc returns a POINTER the game dereferences. */
#define SYS_NET_EWOULDBLOCK_V 35
extern "C" void ps3_net_host_register(unsigned int (*guest_alloc)(unsigned int, unsigned int));
static uint32_t g_net_errno_ea = 0;
static void hle_net_errno_loc(ppu_context* ctx)
{
    if (!g_net_errno_ea) g_net_errno_ea = gcm_guest_alloc(4, 4);
    vm_write32(g_net_errno_ea, SYS_NET_EWOULDBLOCK_V);
    ctx->gpr[3] = g_net_errno_ea;
}
static void hle_net_wouldblock(ppu_context* ctx)
{
    if (g_net_errno_ea) vm_write32(g_net_errno_ea, SYS_NET_EWOULDBLOCK_V);
    ctx->gpr[3] = (uint64_t)(int64_t)(int32_t)-1;
}
static void hle_net_zero(ppu_context* ctx) { ctx->gpr[3] = 0; }
/* select/poll: nothing is ever ready offline -- but a real select BLOCKS for
 * the caller's timeout before saying so. Returning instantly turned LBP's
 * 30Hz net pump (sub_3A5548: select(1, r/w/e sets, {0s, 33333us})) into a
 * 100%-CPU busy-spin that also dominated the guest-PC profiler, masquerading
 * as a boot hang. Honor the timeout and clear the fd sets (1024-bit each). */
static void hle_net_select(ppu_context* ctx)
{
    uint32_t rd = (uint32_t)ctx->gpr[4], wr = (uint32_t)ctx->gpr[5];
    uint32_t ex = (uint32_t)ctx->gpr[6], tv = (uint32_t)ctx->gpr[7];
    uint64_t us = 10000;              /* NULL timeout = block forever: tick at 10ms instead */
    if (tv) us = vm_read64(tv) * 1000000ull + vm_read64(tv + 8);   /* {s64 sec, s64 usec} BE */
    if (us > 100000) us = 100000;     /* cap so shutdown stays responsive */
    /* an idle poll: save-state park (tier 1). Resume (M4c): RE-ISSUE (the
     * NID, filled in at the park). Audited: nothing above writes a register
     * (r4..r7 are only read; the sets are cleared after the sleep). */
    SS_WAIT_POINT_EX(ctx, SS_W_NET, 0, NULL);
    if (us) Sleep((DWORD)((us + 999) / 1000));
    const uint32_t sets[3] = { rd, wr, ex };
    for (int s = 0; s < 3; s++)
        if (sets[s]) for (uint32_t i = 0; i < 128; i += 4) vm_write32(sets[s] + i, 0);
    ctx->gpr[3] = 0;                  /* 0 fds ready */
}
static void hle_net_poll(ppu_context* ctx)
{
    uint32_t fds  = (uint32_t)ctx->gpr[3];
    uint32_t nfds = (uint32_t)ctx->gpr[4];
    int32_t  ms   = (int32_t)(uint32_t)ctx->gpr[5];
    if (ms < 0 || ms > 100) ms = (ms < 0) ? 10 : 100;   /* -1 = infinite: tick at 10ms */
    /* an idle poll: save-state park (tier 1). Resume (M4c): RE-ISSUE (the
     * NID). Audited: r3..r5 are only read before it. */
    SS_WAIT_POINT_EX(ctx, SS_W_NET, 0, NULL);
    if (ms) Sleep((DWORD)ms);
    for (uint32_t i = 0; i < nfds && i < 64; i++)       /* pollfd = {s32 fd, s16 ev, s16 rev} */
        if (fds) vm_write32(fds + i * 8 + 4, vm_read32(fds + i * 8 + 4) & 0xFFFF0000u);
    ctx->gpr[3] = 0;                  /* 0 fds ready */
}
/* Distinct small fds: the unresolved default handed EVERY socket() call fd 0,
 * making all sockets alias one id in the game's tables. (The next one: file
 * scope for the save-state KMEM section.) */
static uint32_t s_net_fd = 3;
static void hle_net_socket(ppu_context* ctx) { ctx->gpr[3] = s_net_fd++; }
/* sendto: report the full length as sent (packets vanish into the void, matching
 * the RPCS3-offline oracle where broadcasts go out and nothing answers). */
static void hle_net_sendto(ppu_context* ctx) { ctx->gpr[3] = (uint32_t)ctx->gpr[5]; }

/* _sys_spu_image_import (sysPrxForUser NID 0xEBE5F72F) -- the user-space wrapper
 * libsre calls during cellSpursInitialize to load the SPURS SPU kernel into the
 * sys_spu_image struct. Previously UNRESOLVED -> returned 0 -> libsre proceeded
 * with an EMPTY image (entry=0) -> the 5 SPURS SPU threads ran nothing -> PPU
 * busy-waits on an SPU completion that never comes -> 0 GCM draws
 * (prx/spu_kernel/README.txt step 1). Parses the SPU ELF at r4 into the image
 * struct at r3.
 *
 * The ELF-parse (segment/entry layout below) is lifted directly from sagemono's
 * sys_spu_image_import SYSCALL handler in PR #57 (fix/spu-image-import); this is
 * the sysPrxForUser LIBRARY counterpart libsre actually calls. Credit: sagemono
 * (PR #57) for the import implementation + SPU-image syscall-number fix.
 * Self-verifying: no-op unless r4 points to an ELF (so a wrong NID guess is safe).
 * sys_spu_image { u32 type; u32 entry; sys_spu_segment* segs; int nsegs; }
 * sys_spu_segment{ int type; u32 ls_start; int size; u64 src_pa }  (0x18, src@0x10) */
/* Last SPU image parsed below: where its loadable bytes live, which local
 * store address they start at, and how far they span. Read by the SPU DMA
 * path (SPU_DSP_IMAGE_EA in spu_dma.h) to recover a section load whose
 * source address the title lost between import and use. */
extern "C" uint32_t g_spu_image_src_ea = 0, g_spu_image_ls_start = 0,
                    g_spu_image_span = 0;

/* img_ea -> the EA of the SPU ELF it was parsed from. Small and fixed: a title
 * has a handful of images, and a repeat import of the same descriptor replaces
 * its entry. */
#define SPU_IMG_SRC_MAX 32
static struct { uint32_t img, src; } s_spu_img_src[SPU_IMG_SRC_MAX];

extern "C" void ps3_spu_image_record(uint32_t img_ea, uint32_t src_ea)
{
    if (!img_ea || !src_ea) return;
    for (int i = 0; i < SPU_IMG_SRC_MAX; i++)
        if (s_spu_img_src[i].img == img_ea || s_spu_img_src[i].img == 0) {
            s_spu_img_src[i].img = img_ea; s_spu_img_src[i].src = src_ea; return;
        }
}

extern "C" uint32_t ps3_spu_image_source_ea(uint32_t img_ea)
{
    for (int i = 0; i < SPU_IMG_SRC_MAX; i++)
        if (s_spu_img_src[i].img == img_ea) return s_spu_img_src[i].src;
    return 0;
}

extern "C" void spu_raw_note_image(uint32_t src_ea, uint32_t entry);  /* runtime/spu/spu_raw.c */

/* Where the next image's segment table goes (guest scratch 0x0D000000+, the
 * images point at theirs). File scope for the save-state KMEM section. */
static uint32_t s_seg_bump = 0x0D000000u;
static void hle_sys_spu_image_import(ppu_context* ctx)
{
    uint32_t img_ea = (uint32_t)ctx->gpr[3];
    uint32_t src_ea = (uint32_t)ctx->gpr[4];
    fprintf(stderr, "[HLE] _sys_spu_image_import(img=0x%08X src=0x%08X r5=0x%08X r6=0x%08X)\n",
            img_ea, src_ea, (uint32_t)ctx->gpr[5], (uint32_t)ctx->gpr[6]);
    if (!img_ea || !src_ea || !vm_base) { ctx->gpr[3] = 0; return; }
    const uint8_t* e = vm_base + src_ea;
    if (!(e[0]==0x7F && e[1]=='E' && e[2]=='L' && e[3]=='F')) {
        fprintf(stderr, "[HLE] _sys_spu_image_import: src not an ELF -> no-op\n");
        fflush(stderr); ctx->gpr[3] = 0; return;
    }
    uint16_t machine = (uint16_t)((e[0x12] << 8) | e[0x13]);   /* 23 = SPU */
    uint32_t entry   = vm_read32(src_ea + 0x18);
    uint32_t phoff   = vm_read32(src_ea + 0x1C);
    uint16_t phentsz = (uint16_t)((e[0x2A] << 8) | e[0x2B]); if (!phentsz) phentsz = 0x20;
    uint16_t phnum   = (uint16_t)((e[0x2C] << 8) | e[0x2D]);
    uint32_t segs_ea = s_seg_bump; int nsegs = 0;
    for (uint16_t i = 0; i < phnum && nsegs < 32; i++) {
        uint32_t ph = phoff + (uint32_t)i * phentsz;
        if (vm_read32(src_ea + ph + 0x00) != 1) continue;      /* PT_LOAD */
        uint32_t p_off = vm_read32(src_ea + ph + 0x04);
        uint32_t p_va  = vm_read32(src_ea + ph + 0x08);
        uint32_t p_fsz = vm_read32(src_ea + ph + 0x10);
        uint32_t p_msz = vm_read32(src_ea + ph + 0x14);
        uint32_t seg = segs_ea + (uint32_t)nsegs * 0x18;       /* COPY */
        vm_write32(seg + 0x00, 1); vm_write32(seg + 0x04, p_va);
        vm_write32(seg + 0x08, p_fsz);
        /* src is the u64 at +0x10; its low word, which every 32-bit reader
         * takes, is +0x14 -- but LBP's FMOD mixer reads the u32 at +0x10 as
         * the DMA source (it DMA'd its DSP overlay from EA 0 and jumped into
         * zeroed LS), so write both, as the lv2 syscall path already does. */
        vm_write32(seg + 0x10, src_ea + p_off);
        vm_write32(seg + 0x14, src_ea + p_off); nsegs++;
        if (p_msz > p_fsz && nsegs < 32) {                     /* BSS tail -> FILL 0 */
            seg = segs_ea + (uint32_t)nsegs * 0x18;
            vm_write32(seg + 0x00, 2); vm_write32(seg + 0x04, p_va + p_fsz);
            vm_write32(seg + 0x08, p_msz - p_fsz);
            vm_write32(seg + 0x10, 0); vm_write32(seg + 0x14, 0); nsegs++;
        }
    }
    s_seg_bump += (uint32_t)nsegs * 0x18;
    if (s_seg_bump >= 0x0E000000u) s_seg_bump = 0x0D000000u;
    /* Remember where this image's loadable bytes live, for the SPU-side
     * recovery in spu_dma.h (SPU_DSP_IMAGE_EA). The segments are contiguous in
     * the source image, so segment 0's address plus the span from its ls_start
     * to the end of the last segment describes the whole thing. */
    if (nsegs > 0) {
        uint32_t last = segs_ea + (uint32_t)(nsegs - 1) * 0x18;
        g_spu_image_src_ea   = vm_read32(segs_ea + 0x14);
        g_spu_image_ls_start = vm_read32(segs_ea + 0x04);
        g_spu_image_span     = vm_read32(last + 0x04) - g_spu_image_ls_start;
    }
    /* Remember which ELF this descriptor was parsed from. sys_spu_thread_group_
     * start only gets the DESCRIPTOR, but the workload registry is keyed by a
     * fingerprint of the ELF's own bytes -- without this the raw SPU path has no
     * way to ask whether the image it is about to run was lifted. */
    ps3_spu_image_record(img_ea, src_ea);
    /* ...and ask that question now, while the ELF is still identified. A raw SPU
     * is started by an MMIO store to its run-control register, with no syscall in
     * between, so this import is the last point at which the image can be matched
     * to a lifted entry (runtime/spu/spu_raw.c). No-op for a SPU-thread image. */
    spu_raw_note_image(src_ea, entry);
    vm_write32(img_ea + 0x00, 0);                              /* type = USER */
    vm_write32(img_ea + 0x04, entry);
    vm_write32(img_ea + 0x08, nsegs ? segs_ea : 0);
    vm_write32(img_ea + 0x0C, (uint32_t)nsegs);
    fprintf(stderr, "[HLE] _sys_spu_image_import -> entry=0x%05X nsegs=%d machine=%u (SPU=23)\n",
            entry, nsegs, machine);
    /* SPU_IMAGE_DIAG=1: r6 is a caller-supplied guest buffer that differs on
     * every call, which this handler ignores -- it points the segments at the
     * source image instead. Show the segments written and what the caller's
     * buffer holds, to establish whether the caller expects it to be filled. */
    if (getenv("SPU_IMAGE_DIAG")) {
        for (int i = 0; i < nsegs; i++) {
            uint32_t s = segs_ea + (uint32_t)i * 0x18;
            fprintf(stderr, "        seg[%d] type=%u ls=0x%05X size=%u src=0x%08X%08X\n",
                    i, vm_read32(s + 0x00), vm_read32(s + 0x04), vm_read32(s + 0x08),
                    vm_read32(s + 0x10), vm_read32(s + 0x14));
        }
        uint32_t r6 = (uint32_t)ctx->gpr[6];
        if (r6 && r6 < 0xD0000000u) {
            /* Scan a window around the caller's buffer for the DSP descriptor
             * the SPU later reads: its first word is 0x0052E1E8 and it carries
             * the image's {entry, size, ls_start, size} at +0x150. Finding it
             * at a fixed offset says r6 IS that descriptor. */
            for (int32_t o = -0x400; o <= 0x400; o += 4) {
                uint32_t a = (uint32_t)((int32_t)r6 + o);
                if (vm_read32(a) == 0x0052E1E8u)
                    fprintf(stderr, "        descriptor marker 0x0052E1E8 at r6%+d (0x%08X)\n", o, a);
                if (vm_read32(a) == 0x00000248u && vm_read32(a + 4) == 0x00002CB0u)
                    fprintf(stderr, "        image quad {248,2CB0,80,2CB0} at r6%+d (0x%08X) "
                            "=> descriptor+0x150, descriptor=0x%08X, its +0x140=%08X %08X %08X %08X\n",
                            o, a, a - 0x150,
                            vm_read32(a - 0x10), vm_read32(a - 0xC),
                            vm_read32(a - 8), vm_read32(a - 4));
            }
        }
    }
    fflush(stderr);
    ctx->gpr[3] = 0;
}

/* ---- sys_spinlock_* (sysPrxForUser) -------------------------------------
 *
 * A sys_spinlock_t is one 32-bit word in guest memory and nothing else -- the
 * real firmware spins on it with lwarx/stwcx. The guest only ever touches that
 * word through these four calls, so a host test-and-set on the same address is
 * exactly equivalent and stays correct across the title's own threads.
 *
 * Stored big-endian, so a guest that peeks at the word still reads 1.
 *
 * ABI: initialize / lock / unlock return void; trylock returns CELL_OK or
 * EBUSY. Found via Virtua Fighter 5, which locks with trylock in a retry loop
 * and was the first title to import the family -- the three NIDs were unnamed
 * in the database until compute_nid() was brute-forced over the sysPrxForUser
 * export list.
 */
#define SPINLOCK_BE1  0x01000000u          /* be32(1) */

static inline volatile long* spin_word(uint32_t ea)
{
    return (volatile long*)(vm_base + ea);
}

/* Test-and-set, not compare-and-swap: writing "locked" over an already-locked
 * word is idempotent, so a plain atomic exchange is enough -- and _Interlocked-
 * Exchange is the one RMW the POSIX shim in win32_compat.h already provides. */
static inline int spin_try(uint32_t ea)
{
    return _InterlockedExchange(spin_word(ea), (long)SPINLOCK_BE1) == 0;
}

static void sys_spinlock_initialize(ppu_context* ctx)
{
    uint32_t ea = (uint32_t)ctx->gpr[3];
    if (ea) _InterlockedExchange(spin_word(ea), 0);
}

/* Who currently holds each locked word, so a spin that never ends can name the
 * holder instead of just burning a core in silence.
 *
 * A spinlock has no timeout and no failure return, so a lock that is never
 * released is invisible: the thread sits in Sleep(0) at 100% of a core, a
 * sampling profiler attributes every sample to ntdll, and NOTHING says which
 * address or which holder. Guitar Hero III deadlocks exactly this way during
 * its heap bring-up and presented as "all threads idle in ntdll" while pinning
 * a core -- two facts that only make sense together once the lock is named.
 *
 * Small fixed table, linear scan: contention here is rare by construction (a
 * guest spinlock section is a few instructions), and a miss just means the
 * report says "unknown" rather than being wrong. */
#define SPIN_OWNER_MAX 64
static struct { uint32_t ea; unsigned long tid; } s_spin_owner[SPIN_OWNER_MAX];

static void spin_note_acquire(uint32_t ea)
{
    for (int i = 0; i < SPIN_OWNER_MAX; i++)
        if (s_spin_owner[i].ea == 0 || s_spin_owner[i].ea == ea) {
            s_spin_owner[i].ea = ea; s_spin_owner[i].tid = GetCurrentThreadId(); return;
        }
}
static void spin_note_release(uint32_t ea)
{
    for (int i = 0; i < SPIN_OWNER_MAX; i++)
        if (s_spin_owner[i].ea == ea) { s_spin_owner[i].ea = 0; s_spin_owner[i].tid = 0; return; }
}
static unsigned long spin_owner_of(uint32_t ea)
{
    for (int i = 0; i < SPIN_OWNER_MAX; i++)
        if (s_spin_owner[i].ea == ea) return s_spin_owner[i].tid;
    return 0;
}

static void sys_spinlock_lock(ppu_context* ctx)
{
    uint32_t ea = (uint32_t)ctx->gpr[3];
    if (!ea) return;
    /* ponytail: spin briefly, then hand the core back. On real hardware the
     * holder runs to completion in a few instructions; here it is a host thread
     * the OS can deschedule mid-section, so busy-waiting a whole quantum is the
     * wrong trade. Swap in a futex if a title ever shows real contention here. */
    for (unsigned n = 0; !spin_try(ea); n++) {
        if (n < 64) YieldProcessor();
        else      { Sleep(0);
                    /* save-state park while spinning: a holder parked with the
                     * lock held would otherwise keep this thread from parking.
                     * Resume (M4c): RE-ISSUE (the NID); r3 is only read. */
                    SS_WAIT_POINT_EX(ctx, SS_W_SPINLOCK, ea, NULL); }
        /* Report once per stuck lock, well past any legitimate section. */
        if (n == 200000) {
            unsigned long owner = spin_owner_of(ea);
            unsigned long me    = GetCurrentThreadId();
            static int reported = 0;
            if (reported++ < 8)
                fprintf(stderr,
                        "[spinlock] STUCK on 0x%08X after 200k spins: guest lr=0x%08X, "
                        "held by tid %lu, this is tid %lu%s\n",
                        ea, (uint32_t)ctx->lr, owner, me,
                        (owner && owner == me)
                          ? "  <== SELF-DEADLOCK: this thread already holds it"
                          : (owner ? "" : "  (holder unknown -- released without us seeing it?)"));
        }
    }
    spin_note_acquire(ea);
}

static void sys_spinlock_trylock(ppu_context* ctx)
{
    uint32_t ea = (uint32_t)ctx->gpr[3];
    int got = (ea && spin_try(ea));
    if (got) spin_note_acquire(ea);
    ctx->gpr[3] = got
                ? 0                                            /* CELL_OK */
                : (uint64_t)(int64_t)(int32_t)0x8001000Au;     /* EBUSY   */
}

static void sys_spinlock_unlock(ppu_context* ctx)
{
    uint32_t ea = (uint32_t)ctx->gpr[3];
    if (!ea) return;
    spin_note_release(ea);
    _InterlockedExchange(spin_word(ea), 0);
}

extern "C" void ppu_sysprx_register(void)
{
    ps3_hle_register_ctx(0x15BAE46Bu, "_cellGcmInitBody", hle_cellGcmInitBody);
    ps3_hle_register_ctx(0xEBE5F72Fu, "_sys_spu_image_import", hle_sys_spu_image_import);

    /* PS3_NET_ONLINE: real host sockets (libs/network/sysNet.c). Registered
     * first because the first registration of a NID wins, so these shadow the
     * offline model below; without the variable nothing changes. */
    if (getenv("PS3_NET_ONLINE")) ps3_net_host_register(gcm_guest_alloc);
    /* sys_net offline model (NIDs from PSL1GHT libnet exports). Covers every
     * sys_net NID LBP imports so none fall to the unresolved-NID default. */
    ps3_hle_register_ctx(0x6005CDE1u, "_sys_net_errno_loc",     hle_net_errno_loc);
    ps3_hle_register_ctx(0x1F953B9Fu, "sys_net_bnet_recvfrom",  hle_net_wouldblock);
    ps3_hle_register_ctx(0xFBA04F37u, "sys_net_bnet_recv",      hle_net_wouldblock);
    ps3_hle_register_ctx(0xC9D09C34u, "sys_net_bnet_recvmsg",   hle_net_wouldblock);
    ps3_hle_register_ctx(0x051EE3EEu, "sys_net_bnet_poll",      hle_net_poll);
    ps3_hle_register_ctx(0x3F09E20Au, "sys_net_bnet_select",    hle_net_select);
    ps3_hle_register_ctx(0x139A9E9Bu, "netInitializeNetworkEx", hle_net_zero);   /* lib init ok */
    ps3_hle_register_ctx(0x9C056962u, "netSocket",              hle_net_socket);
    ps3_hle_register_ctx(0xB0A59804u, "netBind",                hle_net_zero);
    ps3_hle_register_ctx(0x88F03575u, "netSetSockOpt",          hle_net_zero);
    ps3_hle_register_ctx(0x9647570Bu, "netSendTo",              hle_net_sendto);
    ps3_hle_register_ctx(0x6DB6E8CDu, "netClose",               hle_net_zero);
    ps3_hle_register_ctx(0x71F4C717u, "netGetHostByName",       hle_net_zero);   /* NULL: DNS down */
    ps3_hle_register_ctx(0xB68D5625u, "netFinalizeNetwork",     hle_net_zero);
    ps3_hle_register_ctx(0xFDB8F926u, "netFreethreadContext",   hle_net_zero);
    /* Route the GCM command-buffer-full callback (invoked indirectly via the
     * context OPD) into cellGcm_fifo_recycle so the FIFO ring recycles on wrap. */
    ppu_register_function(GCM_FIFO_CALLBACK_SENTINEL_EA, hle_gcm_callback);
    ps3_hle_register_ctx(ps3_compute_nid("sys_initialize_tls"),       "sys_initialize_tls",       sys_initialize_tls);
    ps3_hle_register_ctx(ps3_compute_nid("sys_time_get_system_time"), "sys_time_get_system_time", sys_time_get_system_time);
    ps3_hle_register_ctx(ps3_compute_nid("sys_process_is_stack"),     "sys_process_is_stack",     sys_process_is_stack);
    /* Atexit registration: nothing to do at boot, just succeed. */
    ps3_hle_register_ctx(ps3_compute_nid("_sys_process_atexitspawn"), "_sys_process_atexitspawn", crt_ok);
    ps3_hle_register_ctx(ps3_compute_nid("_sys_process_at_Exitspawn"),"_sys_process_at_Exitspawn",crt_ok);

    /* Lightweight mutex family (guards global/singleton init in the CRT). */
    ps3_hle_register_ctx(ps3_compute_nid("sys_lwmutex_create"),  "sys_lwmutex_create",  sys_lwmutex_create);
    ps3_hle_register_ctx(ps3_compute_nid("sys_lwmutex_destroy"), "sys_lwmutex_destroy", sys_lwmutex_destroy_counted);
    ps3_hle_register_ctx(ps3_compute_nid("sys_lwmutex_lock"),    "sys_lwmutex_lock",    sys_lwmutex_lock);
    ps3_hle_register_ctx(ps3_compute_nid("sys_lwmutex_unlock"),  "sys_lwmutex_unlock",  sys_lwmutex_unlock);
    ps3_hle_register_ctx(ps3_compute_nid("sys_lwmutex_trylock"), "sys_lwmutex_trylock", sys_lwmutex_trylock);

    /* Spinlocks. One guest word each, no kernel object; see the block above. */
    ps3_hle_register_ctx(ps3_compute_nid("sys_spinlock_initialize"), "sys_spinlock_initialize", sys_spinlock_initialize);
    ps3_hle_register_ctx(ps3_compute_nid("sys_spinlock_lock"),       "sys_spinlock_lock",       sys_spinlock_lock);
    ps3_hle_register_ctx(ps3_compute_nid("sys_spinlock_trylock"),    "sys_spinlock_trylock",    sys_spinlock_trylock);
    ps3_hle_register_ctx(ps3_compute_nid("sys_spinlock_unlock"),     "sys_spinlock_unlock",     sys_spinlock_unlock);

    ps3_hle_register_ctx(ps3_compute_nid("sys_lwcond_create"),     "sys_lwcond_create",     sys_lwcond_create);
    ps3_hle_register_ctx(ps3_compute_nid("sys_lwcond_destroy"),    "sys_lwcond_destroy",    sys_lwcond_destroy);
    ps3_hle_register_ctx(ps3_compute_nid("sys_lwcond_signal"),     "sys_lwcond_signal",     sys_lwcond_signal);
    ps3_hle_register_ctx(ps3_compute_nid("sys_lwcond_signal_all"), "sys_lwcond_signal_all", sys_lwcond_signal_all);
    ps3_hle_register_ctx(ps3_compute_nid("sys_lwcond_signal_to"),  "sys_lwcond_signal_to",  sys_lwcond_signal_to);
    ps3_hle_register_ctx(ps3_compute_nid("sys_lwcond_wait"),       "sys_lwcond_wait",       sys_lwcond_wait);

    /* Thread id + memory manager (high-frequency boot imports). The flat VM
     * means map/unmap/free are no-ops: the memory already exists everywhere. */
    ps3_hle_register_ctx(ps3_compute_nid("sys_ppu_thread_get_id"),      "sys_ppu_thread_get_id",      sys_ppu_thread_get_id);
    ps3_hle_register_ctx(ps3_compute_nid("sys_ppu_thread_create"),      "sys_ppu_thread_create",      hle_ppu_thread_create);
    ps3_hle_register_ctx(ps3_compute_nid("sys_ppu_thread_exit"),        "sys_ppu_thread_exit",        hle_ppu_thread_exit);
    ps3_hle_register_ctx(ps3_compute_nid("sys_mmapper_allocate_memory"), "sys_mmapper_allocate_memory", sys_mmapper_allocate_memory);
    ps3_hle_register_ctx(ps3_compute_nid("sys_mmapper_allocate_memory_from_container"), "sys_mmapper_allocate_memory_from_container", sys_mmapper_allocate_memory_from_container);
    ps3_hle_register_ctx(ps3_compute_nid("sys_mmapper_map_memory"),     "sys_mmapper_map_memory",     crt_ok);
    ps3_hle_register_ctx(ps3_compute_nid("sys_mmapper_unmap_memory"),   "sys_mmapper_unmap_memory",   crt_ok);
    ps3_hle_register_ctx(ps3_compute_nid("sys_mmapper_free_memory"),    "sys_mmapper_free_memory",    crt_ok);
}

/* ===========================================================================
 * SAVE STATES (M4b; engine design 4.2, 5.2, 6.2): the KOBJ and KMEM sections
 * and the system clock's TIME anchor.
 *
 * Both sections gather state that several files own. This file is linked
 * into every program that runs a guest, and the runtime library's files may
 * not call into it, so it holds the two sections and calls the others' parts.
 *
 * KOBJ, the lv2 objects (restore order SS_ORDER_KERNEL)
 *   queues, events, ports, eflags   sys_event.c (sys_event_ss_capture)
 *   semaphores        sys_semaphore.c: the value only, never the waiters
 *   lwmutexes         this file's registry, by guest address: whether its host
 *                     semaphore is taken now (probed: taken if free, given
 *                     straight back), and the guest owner / recursion words
 *                     (no-restore: GMEM restores them; M4c checks the two
 *                     agree before it takes the semaphore as the owner)
 *   lwconds           this file's registry, by guest address: the waiters
 *                     registered and the tokens signals left in the host
 *                     semaphore (drained, counted, given back) -- an exact
 *                     lwcond resume needs both (critique B2)
 *   lwcond_waits      per guest thread inside sys_lwcond_wait (keyed by tid,
 *                     to pair with its PPUT park): the lwcond, its mutex, the
 *                     owner / recursion it released and will write back, the
 *                     return code a timed-out wait will give, and the phase
 *                     (1 waiting for a signal, 2 re-taking the mutex)
 *   asserted_empty    sys_mutex, sys_cond, sys_rwlock, sys_timer, the
 *                     interrupt-thread bindings, sys_vm mappings and the HLE
 *                     cellSpurs tables: the title uses none, so none is
 *                     saved, check() refuses while one is live, and these
 *                     counts (all 0) record that in the image
 * KMEM, the allocators (restore order SS_ORDER_ALLOC)
 *   allocations, containers, shared, sys_memory   sys_memory.c
 *   sys_vm            sys_vm.c: the sys_vm window's bump (unmapping never
 *                     rewinds it, so it is saved with no mapping live)
 *   loader            ppu_loader.cpp: the mmapper VA bumps, the TLS-block
 *                     bump, the OPD fixups
 *   sysprx            this file: the CRT TLS bump, the mmapper ids and sizes,
 *                     the gcm scratch bump, the lwcond id, the SPU segment
 *                     bump and image records, the net fd and errno cell
 *   stacks            sys_ppu_thread.c's g_vm_stack_alloc (guest stacks)
 * TIME anchor "sys_time.system_us": what sys_time_get_system_time reports now
 * (0: never read); M4c re-anchors s_systime_base from it (design 6.4).
 *
 * Everything runs with every guest thread, SPU thread and the mixer parked:
 * plain reads, no lock, no allocation. Probing a host semaphore with a
 * zero-timeout wait and giving the token back takes no lock either, and with
 * everything parked nobody can take or post one in between.
 *
 * THE LOAD (M4c; ss_state.h "THE LOAD", engine design 6.2). No guest thread
 * exists when teardown and restore run, so every host object of the old
 * state is free to close, and every one the image needs is made anew.
 *   KOBJ teardown  the lv2 tables of the files that own them, timers first
 *                  (a timer thread posts to queues): each live object's
 *                  handles and locks closed, the tables empty; then EVERY
 *                  slot of the lwmutex / lwcond registries (critique H8: a
 *                  slot left with its old count would hand it to a later
 *                  object at that address) and the lwcond wait records.
 *   KOBJ restore   the objects at their ids, rings at head 0, waiter counts
 *                  0 (the resumed waits count themselves again); each
 *                  lwmutex's semaphore created taken if it was taken -- GMEM
 *                  already holds the owner and recursion words, so this is
 *                  the design's "take it as the owner" without a call into
 *                  the guest-word shortcut --; each lwcond's with its pending
 *                  tokens and its waiters registered, which the exact resume
 *                  needs (critique B2); the wait records as values.
 *   KMEM restore   every allocator back as values (no teardown: no host
 *                  object; the restore replaces the tables whole).
 * check_image runs the same readers with nothing written (the world
 * running), so a bad record is refused before the stop, by its field.
 * ======================================================================== */
extern "C" {
extern const ss_list g_ss_list_kobj_queues, g_ss_list_kobj_events, g_ss_list_kobj_ports,
                     g_ss_list_kobj_eflags, g_ss_list_kobj_semaphores;                 /* sys_event.c, sys_semaphore.c */
extern const ss_list g_ss_list_kmem_allocs, g_ss_list_kmem_containers, g_ss_list_kmem_shared,
                     g_ss_list_kmem_sysmem, g_ss_list_kmem_loader;                     /* sys_memory.c, ppu_loader.cpp */
extern const ss_list g_ss_list_kmem_vm;                                                /* sys_vm.c */
int      sys_event_ss_check(char* why, size_t n);
int      sys_event_ss_capture(ss_writer* w);
uint64_t sys_event_ss_size(void);
int      sys_semaphore_ss_check(char* why, size_t n);
int      sys_semaphore_ss_capture(ss_writer* w);
int      sys_mutex_ss_live(char* why, size_t n);
int      sys_cond_ss_live(char* why, size_t n);
int      sys_rwlock_ss_live(char* why, size_t n);
int      sys_timer_ss_live(char* why, size_t n);
int      sys_vm_ss_live(char* why, size_t n);                                         /* sys_vm.c */
int      cellSpurs_ss_live(char* why, size_t n);                                      /* libs/spurs/cellSpurs.c */
int      ps3_intr_is_handler(unsigned long long thread);                              /* runtime/spu/spu_intr.inc */
int      sys_memory_ss_capture(ss_writer* w);
int      sys_vm_ss_capture(ss_writer* w);
int      ppu_loader_ss_kmem(ss_writer* w);
extern vm_stack_alloc g_vm_stack_alloc;                                                /* sys_ppu_thread.c */
/* the load (M4c): each owner's teardown and restore; apply 0 = check only */
void     sys_timer_ss_teardown(void);
void     sys_event_ss_teardown(void);
void     sys_semaphore_ss_teardown(void);
void     sys_mutex_ss_teardown(void);
void     sys_cond_ss_teardown(void);
void     sys_rwlock_ss_teardown(void);
int      sys_event_ss_restore(ss_reader* r, int apply);
int      sys_semaphore_ss_restore(ss_reader* r, int apply);
int      sys_memory_ss_restore(ss_reader* r, int apply);
int      ppu_loader_ss_kmem_restore(ss_reader* r, int apply);
}

#define LWC_SS_TOKEN_CAP  4096     /* more pending lwcond tokens than this: not a state to save */

typedef struct lwm_ss_rec { uint32_t addr, held, owner, recursion; } lwm_ss_rec;
static const ss_field k_ss_lwm_fields[] = {
    SS_MEMBER(lwm_ss_rec, addr), SS_MEMBER(lwm_ss_rec, held),
    SS_MEMBER_F(lwm_ss_rec, owner, SS_FF_NO_RESTORE), SS_MEMBER_F(lwm_ss_rec, recursion, SS_FF_NO_RESTORE),
};
static const ss_list k_ss_lwm_list = SS_LIST("lwmutexes", k_ss_lwm_fields);
typedef struct lwc_ss_rec { uint32_t addr; int32_t waiters, tokens; } lwc_ss_rec;
static const ss_field k_ss_lwc_fields[] = {
    SS_MEMBER(lwc_ss_rec, addr), SS_MEMBER(lwc_ss_rec, waiters), SS_MEMBER(lwc_ss_rec, tokens),
};
static const ss_list k_ss_lwc_list = SS_LIST("lwconds", k_ss_lwc_fields);
#ifndef _WIN32
typedef struct lwc_wait_rec { uint32_t lwcond, lwmutex, own, rc, rc_out, phase; } lwc_wait_rec;   /* (no registry) */
#endif
static const ss_field k_ss_lwc_wait_fields[] = {
    SS_MEMBER(lwc_wait_rec, lwcond), SS_MEMBER(lwc_wait_rec, lwmutex), SS_MEMBER(lwc_wait_rec, own),
    SS_MEMBER(lwc_wait_rec, rc), SS_MEMBER(lwc_wait_rec, rc_out), SS_MEMBER(lwc_wait_rec, phase),
};
static const ss_list k_ss_lwc_wait_list = SS_LIST("lwcond_waits", k_ss_lwc_wait_fields);
typedef struct kobj_ss_empty {
    int32_t mutexes, conds, rwlocks, timers, intr_handlers, vm_maps, spurs_hle;
} kobj_ss_empty;
static const ss_field k_ss_empty_fields[] = {
    SS_MEMBER(kobj_ss_empty, mutexes), SS_MEMBER(kobj_ss_empty, conds), SS_MEMBER(kobj_ss_empty, rwlocks),
    SS_MEMBER(kobj_ss_empty, timers), SS_MEMBER(kobj_ss_empty, intr_handlers),
    SS_MEMBER(kobj_ss_empty, vm_maps), SS_MEMBER(kobj_ss_empty, spurs_hle),
};
static const ss_list k_ss_empty_list = SS_LIST("asserted_empty", k_ss_empty_fields);
static const ss_list* const k_kobj_lists[] = {
    &g_ss_list_kobj_queues, &g_ss_list_kobj_events, &g_ss_list_kobj_ports, &g_ss_list_kobj_eflags,
    &g_ss_list_kobj_semaphores, &k_ss_lwm_list, &k_ss_lwc_list, &k_ss_lwc_wait_list, &k_ss_empty_list, NULL,
};

#ifdef _WIN32
/* A guest word without the vm_read32 path's watch / hot-read hooks. */
static uint32_t ss_guest_rd32(uint32_t ea)
{
    const uint8_t* p = vm_base + ea;
    return ((uint32_t)p[0] << 24) | ((uint32_t)p[1] << 16) | ((uint32_t)p[2] << 8) | p[3];
}
/* An lwmutex's host semaphore (count 1 = free): 1 if taken. */
static int lwm_ss_taken(HANDLE s)
{
    if (!s) return 0;
    if (WaitForSingleObject(s, 0) != WAIT_OBJECT_0) return 1;   /* count 0 */
    ReleaseSemaphore(s, 1, NULL);               /* it was free: give the token back */
    return 0;
}
/* The tokens in an lwcond's host semaphore, up to cap: drained, counted,
 * given back. */
static long lwc_ss_tokens(HANDLE s, long cap)
{
    long n = 0;
    while (s && n < cap && WaitForSingleObject(s, 0) == WAIT_OBJECT_0) n++;
    if (n) ReleaseSemaphore(s, n, NULL);
    return n;
}
/* The order a capture lists a registry in: its slots from just after an
 * empty one, round the table. A load puts the records back in that order
 * into the emptied registry, probing as lwm_sem / lwc_slot do, so each lands
 * in the slot it had -- every slot between an entry's hash and its own was
 * taken before it went in, and none of them lies past the empty one (from
 * slot 0 instead, an entry that wrapped round the end would come back
 * first and take another's slot) -- and the capture after the load lists
 * them in the same order, which the fidelity check compares. */
template <class Slot> static uint32_t lw_ss_first(const Slot* tab, uint32_t n)
{
    for (uint32_t i = 0; i < n; i++)
        if (!tab[i].addr) return (i + 1) & (n - 1);
    return 0;                                      /* (full: any start) */
}
/* Probe for addr from its hash in a table of n (a power of 2) slots, as the
 * registries do: the free slot it goes in, or -1 if addr is there already
 * or the table is full. at(i) is slot i's address (0 = free). */
template <class At> static long lw_ss_probe(uint32_t n, uint32_t addr, At at)
{
    const uint32_t h = (addr * 2654435761u) & (n - 1);
    for (uint32_t i = 0; i < n; i++) {
        const uint32_t idx = (h + i) & (n - 1), a = at(idx);
        if (a == addr) return -1;
        if (!a) return (long)idx;
    }
    return -1;
}
#endif

static int kobj_ss_intr_handlers(unsigned* first)
{
    int n = 0;
    for (unsigned tid = 1; tid <= SS_GUEST_TIDS; tid++)
        if (ps3_intr_is_handler(tid)) { if (!n && first) *first = tid; n++; }
    return n;
}

/* Strict eligibility (engine design 4.2) for the lv2 objects: rings the
 * restore can lay out, no semaphore waiter counted, the unused tables empty,
 * no interrupt-thread binding, lwcond token counts that make sense. */
static int kobj_ss_check(char* why, size_t n)
{
    int r;
    if ((r = sys_event_ss_check(why, n)) != 0) return r;
    if ((r = sys_semaphore_ss_check(why, n)) != 0) return r;
    if (sys_mutex_ss_live(why, n) || sys_cond_ss_live(why, n) || sys_rwlock_ss_live(why, n) ||
        sys_timer_ss_live(why, n) || sys_vm_ss_live(why, n) || cellSpurs_ss_live(why, n))
        return SS_REASON_SECTION;
    unsigned tid = 0;
    if (kobj_ss_intr_handlers(&tid)) {
        snprintf(why, n, "PPU thread %u is an interrupt handler (sys_interrupt_thread_establish):"
                         " a save cannot hold one yet", tid);
        return SS_REASON_SECTION;
    }
#ifdef _WIN32
    for (uint32_t i = 0; i < LWC_HASH; i++) {
        const LwcSlot* c = &g_lwc[i];
        if (!c->addr) continue;
        if (c->waiters < 0 || lwc_ss_tokens(c->sem, LWC_SS_TOKEN_CAP) >= LWC_SS_TOKEN_CAP) {
            snprintf(why, n, "lwcond 0x%08X: %ld waiter(s), %d+ pending token(s)",
                     (uint32_t)c->addr, (long)c->waiters, LWC_SS_TOKEN_CAP);
            return SS_REASON_SECTION;
        }
    }
#endif
    return 0;
}

static int kobj_ss_capture(ss_writer* w)
{
    sys_event_ss_capture(w);
    sys_semaphore_ss_capture(w);
    ss_recs_begin(w, &k_ss_lwm_list);
#ifdef _WIN32
    for (uint32_t k = 0, i = lw_ss_first(g_lwm, LWM_HASH); k < LWM_HASH; k++, i = (i + 1) & (LWM_HASH - 1)) {
        const uint32_t a = (uint32_t)g_lwm[i].addr;
        if (!a) continue;
        lwm_ss_rec r;
        r.addr = a;
        r.held = (uint32_t)lwm_ss_taken(g_lwm[i].sem);
        r.owner = ss_guest_rd32(a + LWM_OWNER);
        r.recursion = ss_guest_rd32(a + LWM_RECUR);
        ss_recs_add(w, a, &r);
    }
#endif
    ss_recs_end(w);
    ss_recs_begin(w, &k_ss_lwc_list);
#ifdef _WIN32
    for (uint32_t k = 0, i = lw_ss_first(g_lwc, LWC_HASH); k < LWC_HASH; k++, i = (i + 1) & (LWC_HASH - 1)) {
        const uint32_t a = (uint32_t)g_lwc[i].addr;
        if (!a) continue;
        lwc_ss_rec r;
        r.addr = a;
        r.waiters = (int32_t)g_lwc[i].waiters;
        r.tokens = (int32_t)lwc_ss_tokens(g_lwc[i].sem, LWC_SS_TOKEN_CAP);
        ss_recs_add(w, a, &r);
    }
#endif
    ss_recs_end(w);
    ss_recs_begin(w, &k_ss_lwc_wait_list);       /* keyed by tid; M4c pairs it with PPUT's park */
#ifdef _WIN32
    for (uint32_t t = 1; t <= SS_GUEST_TIDS; t++)
        if (s_lwc_wait[t].phase != LWC_WAIT_NONE) ss_recs_add(w, t, &s_lwc_wait[t]);
#endif
    ss_recs_end(w);
    char scratch[160];                          /* (check() already named any of them) */
    kobj_ss_empty e;
    e.mutexes = sys_mutex_ss_live(scratch, sizeof scratch);
    e.conds = sys_cond_ss_live(scratch, sizeof scratch);
    e.rwlocks = sys_rwlock_ss_live(scratch, sizeof scratch);
    e.timers = sys_timer_ss_live(scratch, sizeof scratch);
    e.intr_handlers = kobj_ss_intr_handlers(nullptr);
    e.vm_maps = sys_vm_ss_live(scratch, sizeof scratch);
    e.spurs_hle = cellSpurs_ss_live(scratch, sizeof scratch);
    ss_write_fields_at(w, &k_ss_empty_list, &e);
    return ss_writer_error(w);
}

/* Outside a stop: the records as the writer lays them out (a key and every
 * field 8-aligned), with room for objects created before the stop. */
static uint64_t kobj_ss_size_hint(void)
{
    uint64_t lwm = 0, lwc = 0;
#ifdef _WIN32
    for (uint32_t i = 0; i < LWM_HASH; i++) lwm += g_lwm[i].addr != 0;
    for (uint32_t i = 0; i < LWC_HASH; i++) lwc += g_lwc[i].addr != 0;
#endif
    const uint64_t b = sys_event_ss_size() + 256u * 40u + lwm * 40u + lwc * 32u +
                       SS_GUEST_TIDS * 56u + 4096u;
    return b + b / 4 + 65536u;
}

/* TEARDOWN (the load, no guest thread alive; see the top of this block). */
static void kobj_ss_teardown(void)
{
    sys_timer_ss_teardown();                    /* first: a timer thread posts to the queues */
    sys_event_ss_teardown();
    sys_semaphore_ss_teardown();
    sys_mutex_ss_teardown();
    sys_cond_ss_teardown();
    sys_rwlock_ss_teardown();
#ifdef _WIN32
    for (uint32_t i = 0; i < LWM_HASH; i++)
        if (g_lwm[i].sem) CloseHandle(g_lwm[i].sem);
    memset((void*)g_lwm, 0, sizeof g_lwm);
    for (uint32_t i = 0; i < LWC_HASH; i++)
        if (g_lwc[i].sem) CloseHandle(g_lwc[i].sem);
    memset((void*)g_lwc, 0, sizeof g_lwc);
    memset(s_lwc_wait, 0, sizeof s_lwc_wait);
#endif
    memset(s_spin_owner, 0, sizeof s_spin_owner);   /* (host thread ids of the old threads) */
}

#ifdef _WIN32
/* The lw registries from the image, into the emptied registries (apply) or,
 * for the check, into keys -- LWM_HASH + LWC_HASH zeroed words probed the
 * same way, so a record listed twice or one too many is refused before the
 * stop. Records come in the capture's order (lw_ss_first), which puts each
 * in the slot it had. */
static int kobj_ss_load_lw(ss_reader* r, int apply, uint32_t* keys)
{
    ss_recs_it it;
    uint32_t key;
    int k, e;
    if ((e = ss_recs_open(r, &k_ss_lwm_list, &it)) != 0) return e;
    for (;;) {
        lwm_ss_rec t;
        memset(&t, 0, sizeof t);
        if ((k = ss_recs_next(&it, &key, &t)) != 1) break;
        if (!key || t.addr != key)
            return ss_reader_fail(r, SS_E_CORRUPT, "lwmutexes[0x%08X].addr: 0x%08X", key, t.addr);
        if (t.held > 1) return ss_reader_fail(r, SS_E_CORRUPT, "lwmutexes[0x%08X].held: %u", key, t.held);
        const long s = apply ? lw_ss_probe(LWM_HASH, key, [](uint32_t i) { return (uint32_t)g_lwm[i].addr; })
                             : lw_ss_probe(LWM_HASH, key, [keys](uint32_t i) { return keys[i]; });
        if (s < 0)
            return ss_reader_fail(r, SS_E_CORRUPT, "lwmutexes[0x%08X]: listed twice, or more than the registry's %u",
                                  key, (unsigned)LWM_HASH);
        if (!apply) { keys[s] = key; continue; }
        /* taken (count 0) or free (1): the owner and recursion words are
         * GMEM's, as captured, so the holder goes on holding it */
        HANDLE h = CreateSemaphoreA(NULL, t.held ? 0 : 1, 1, NULL);
        if (!h)
            return ss_reader_fail(r, SS_E_NOMEM, "lwmutexes[0x%08X]: CreateSemaphore failed (error %lu)", key,
                                  (unsigned long)GetLastError());
        g_lwm[s].sem = h;
        g_lwm[s].addr = (long)key;
    }
    if (k < 0) return k;

    if ((e = ss_recs_open(r, &k_ss_lwc_list, &it)) != 0) return e;
    for (;;) {
        lwc_ss_rec t;
        memset(&t, 0, sizeof t);
        if ((k = ss_recs_next(&it, &key, &t)) != 1) break;
        if (!key || t.addr != key)
            return ss_reader_fail(r, SS_E_CORRUPT, "lwconds[0x%08X].addr: 0x%08X", key, t.addr);
        if (t.waiters < 0) return ss_reader_fail(r, SS_E_CORRUPT, "lwconds[0x%08X].waiters: %d", key, t.waiters);
        if (t.tokens < 0 || t.tokens >= LWC_SS_TOKEN_CAP)
            return ss_reader_fail(r, SS_E_CORRUPT, "lwconds[0x%08X].tokens: %d out of 0..%d", key, t.tokens,
                                  LWC_SS_TOKEN_CAP - 1);
        uint32_t* lk = keys ? keys + LWM_HASH : nullptr;
        const long s = apply ? lw_ss_probe(LWC_HASH, key, [](uint32_t i) { return (uint32_t)g_lwc[i].addr; })
                             : lw_ss_probe(LWC_HASH, key, [lk](uint32_t i) { return lk[i]; });
        if (s < 0)
            return ss_reader_fail(r, SS_E_CORRUPT, "lwconds[0x%08X]: listed twice, or more than the registry's %u",
                                  key, (unsigned)LWC_HASH);
        if (!apply) { lk[s] = key; continue; }
        /* the signals' pending tokens, and the waiters still registered (a
         * LWCOND park resumes by waiting for a token without registering) */
        HANDLE h = CreateSemaphoreA(NULL, (LONG)t.tokens, 0x7FFFFFFF, NULL);
        if (!h)
            return ss_reader_fail(r, SS_E_NOMEM, "lwconds[0x%08X]: CreateSemaphore failed (error %lu)", key,
                                  (unsigned long)GetLastError());
        g_lwc[s].sem = h;
        g_lwc[s].waiters = (long)t.waiters;
        g_lwc[s].addr = (long)key;
    }
    if (k < 0) return k;

    uint64_t seen = 0;
    if ((e = ss_recs_open(r, &k_ss_lwc_wait_list, &it)) != 0) return e;
    for (;;) {
        lwc_wait_rec t;
        memset(&t, 0, sizeof t);
        if ((k = ss_recs_next(&it, &key, &t)) != 1) break;
        if (key < 1 || key > SS_GUEST_TIDS)
            return ss_reader_fail(r, SS_E_CORRUPT, "lwcond_waits[%u]: no such guest thread id", key);
        if (seen & (1ull << (key - 1))) return ss_reader_fail(r, SS_E_CORRUPT, "lwcond_waits[%u]: listed twice", key);
        seen |= 1ull << (key - 1);
        if (t.phase != LWC_WAIT_SIGNAL && t.phase != LWC_WAIT_REACQ)
            return ss_reader_fail(r, SS_E_CORRUPT, "lwcond_waits[%u].phase: %u", key, t.phase);
        if (apply) s_lwc_wait[key] = t;
    }
    return k < 0 ? k : SS_OK;
}
#endif

/* RESTORE (apply 1, after KMEM and GMEM) and check_image (apply 0, the world
 * running, nothing written): the objects the image says are unused must be
 * so (asserted_empty -- this build saves none of them, so it cannot restore
 * one), then the event and semaphore tables, then the lw registries. */
static int kobj_ss_load(ss_reader* r, int apply)
{
    kobj_ss_empty z;
    memset(&z, 0, sizeof z);
    int e = ss_read_fields_at(r, &k_ss_empty_list, &z);
    if (e) return e;
    for (uint32_t i = 0; i < k_ss_empty_list.n; i++) {
        int32_t v;
        memcpy(&v, (const uint8_t*)&z + (uintptr_t)k_ss_empty_list.f[i].at, sizeof v);
        if (v)
            return ss_reader_fail(r, SS_E_STATE, "asserted_empty.%s: %d in the image (this build restores none)",
                                  k_ss_empty_list.f[i].name, v);
    }
    if ((e = sys_event_ss_restore(r, apply)) != 0) return e;
    if ((e = sys_semaphore_ss_restore(r, apply)) != 0) return e;
#ifdef _WIN32
    uint32_t* keys = nullptr;
    if (!apply && !(keys = (uint32_t*)calloc(LWM_HASH + LWC_HASH, sizeof *keys)))
        return ss_reader_fail(r, SS_E_NOMEM, "lwmutexes: no memory to check the records");
    e = kobj_ss_load_lw(r, apply, keys);
    free(keys);
#endif
    return e;
}
static int kobj_ss_restore(ss_reader* r)     { return kobj_ss_load(r, 1); }
static int kobj_ss_check_image(ss_reader* r) { return kobj_ss_load(r, 0); }

static const ss_section_ops k_kobj_ops = {
    SS_FOURCC('K', 'O', 'B', 'J'), 1, 0, SS_ORDER_KERNEL,
    kobj_ss_check, kobj_ss_capture, kobj_ss_teardown, kobj_ss_restore, NULL,
    "lv2 kernel objects", k_kobj_lists, kobj_ss_size_hint, NULL, kobj_ss_check_image,
};
SS_SECTION_REGISTER(k_kobj_ops)

static const ss_field k_ss_sysprx_kmem_fields[] = {
    SS_FIELD(s_tls_next), SS_FIELD(s_mm_sizes), SS_FIELD(s_mmapper_next_id), SS_FIELD(s_gcm_bump),
    SS_FIELD(s_lwcond_id), SS_FIELD(s_seg_bump), SS_FIELD(s_spu_img_src), SS_FIELD(g_spu_image_src_ea),
    SS_FIELD(g_spu_image_ls_start), SS_FIELD(g_spu_image_span), SS_FIELD(s_net_fd), SS_FIELD(g_net_errno_ea),
};
static const ss_list k_ss_sysprx_kmem_list = SS_LIST("sysprx", k_ss_sysprx_kmem_fields);
static const ss_field k_ss_stack_fields[] = { SS_FIELD(g_vm_stack_alloc) };
static const ss_list k_ss_stack_list = SS_LIST("stacks", k_ss_stack_fields);
static const ss_list* const k_kmem_lists[] = {
    &g_ss_list_kmem_allocs, &g_ss_list_kmem_containers, &g_ss_list_kmem_shared, &g_ss_list_kmem_sysmem,
    &g_ss_list_kmem_vm, &g_ss_list_kmem_loader, &k_ss_sysprx_kmem_list, &k_ss_stack_list, NULL,
};

static int kmem_ss_capture(ss_writer* w)
{
    sys_memory_ss_capture(w);
    sys_vm_ss_capture(w);
    ppu_loader_ss_kmem(w);
    ss_write_fields(w, &k_ss_sysprx_kmem_list);
    ss_write_fields(w, &k_ss_stack_list);
    return ss_writer_error(w);
}

/* RESTORE (apply 1, right after GMEM) and check_image (apply 0: the tables'
 * keys and the loader's fixup count; the statics need no check beyond their
 * layout, which the image's validation has compared). No teardown: KMEM
 * holds no host object, and the restore replaces every value. */
static int kmem_ss_load(ss_reader* r, int apply)
{
    int e;
    if ((e = sys_memory_ss_restore(r, apply)) != 0) return e;
    if ((e = ppu_loader_ss_kmem_restore(r, apply)) != 0) return e;
    if (!apply) return SS_OK;
    if ((e = ss_read_fields(r, &g_ss_list_kmem_vm)) != 0) return e;   /* sys_vm.c's window bump */
    if ((e = ss_read_fields(r, &k_ss_sysprx_kmem_list)) != 0) return e;
    return ss_read_fields(r, &k_ss_stack_list);
}
static int kmem_ss_restore(ss_reader* r)     { return kmem_ss_load(r, 1); }
static int kmem_ss_check_image(ss_reader* r) { return kmem_ss_load(r, 0); }

static const ss_section_ops k_kmem_ops = {
    SS_FOURCC('K', 'M', 'E', 'M'), 1, 0, SS_ORDER_ALLOC,
    NULL, kmem_ss_capture, NULL, kmem_ss_restore, NULL,
    "guest allocators", k_kmem_lists, NULL, NULL, kmem_ss_check_image,
};
SS_SECTION_REGISTER(k_kmem_ops)

#ifdef _WIN32
static uint64_t ss_anchor_system_us(void)
{
    if (!s_systime_freq.QuadPart) return 0;
    return systime_us_at(ps3_guest_qpc());
}
/* A load (M4c), inside TIME's restore with the guest clock frozen at the
 * snapshot's instant: the base set so the clock reads the snapshot's value
 * now (and goes on from it), or -- never read then -- unread again. */
extern "C" int64_t ps3_guest_undilate_back(int64_t b, uint64_t d);   /* sys_timer.c */
static void ss_anchor_system_restore(uint64_t saved, const ss_time_info* at)
{
    (void)at;
    if (!saved) { s_systime_freq.QuadPart = 0; s_systime_base.QuadPart = 0; return; }
    QueryPerformanceFrequency(&s_systime_freq);
    const uint64_t f = (uint64_t)s_systime_freq.QuadPart;
    const uint64_t ticks = (saved / 1000000ull) * f + (saved % 1000000ull) * f / 1000000ull;
    s_systime_base.QuadPart = ps3_guest_undilate_back(ps3_guest_qpc(), ticks);
}
static const ss_time_anchor k_ss_anchor_systime = { "sys_time.system_us", ss_anchor_system_us,
                                                    ss_anchor_system_restore };
namespace { const int s_ss_anchor_systime_added = ss_time_anchor_add(&k_ss_anchor_systime); }
#endif
