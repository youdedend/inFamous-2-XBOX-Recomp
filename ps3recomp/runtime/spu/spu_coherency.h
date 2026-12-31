/*
 * ps3recomp - PPU <-> SPU lock-line coherence
 *
 * An SPU that issues GETLLAR holds a reservation on a 128-byte line and then
 * spins, waiting for someone else to change it. On real hardware a store by
 * ANY other processor to that line kills the reservation and raises
 * SPU_EVENT_LR on the reserving SPU, which is how a parked SPURS idle service
 * learns that the PPU has posted work. Emulated, the two halves live on
 * different host threads with nothing between them, so the SPU half alone gets
 * PUTLLC right (it compares the line before committing) while the PPU half
 * never tells anyone it wrote. The service sleeps through the signal.
 *
 * This is the missing half. Every line an SPU reserves is marked in a bitmap;
 * the PPU store paths (runtime/ppu/ppu_memory.h and runtime/ppu/ppu_loader.cpp)
 * check the bitmap, and on a hit commit the store under the same lock-line lock
 * the SPU's GETLLAR/PUTLLC transaction takes, then notify. That does two things
 * at once: the store can no longer land inside a PUTLLC's compare/commit window
 * (where it would be silently reverted), and the reserving SPU gets its event.
 *
 * The bitmap check is a shift and a load against a global that stays zero until
 * an SPU actually reserves something, so a title that never runs SPU code pays
 * one predictable branch per store.
 */

#ifndef SPU_COHERENCY_H
#define SPU_COHERENCY_H

#include "spu_context.h"

#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

/* SPU external event: lock-line reservation lost. */
#define SPU_EVENT_LR  0x400u

/* The lock-line lock. One process-wide spinlock serializing every lock-line
 * transaction, SPU and PPU alike: the SPU's GETLLAR snapshot and PUTLLC
 * compare-and-commit, and a PPU store or stwcx to a line some SPU has
 * reserved. The critical sections are two 128-byte memcpy and a memcmp. */
void spu_lockline_lock(void);
void spu_lockline_unlock(void);

/* Mark `ea`'s 128-byte line as SPU-reserved and remember `ctx` as a possible
 * reservation holder. Called from the SPU's GETLLAR with the lock held.
 *
 * Lines are marked and never unmarked. A line the SPURS kernel reserves is
 * reserved again microseconds later, so unmarking would buy nothing; a stale
 * mark costs one locked PPU store to a line the kernel owns anyway. */
void spu_coh_reserve(spu_context* ctx, uint32_t ea);

/* Is `addr`'s line marked? The PPU store fast path -- a range-free O(1) bitmap
 * lookup guarded by a global that is zero until the first GETLLAR. */
int spu_coh_is_reserved(uint32_t addr);

/* A store by the PPU landed on `ea`'s line. Raise SPU_EVENT_LR on every SPU
 * whose live reservation covers it, drop that reservation, and wake the host
 * thread in case it is parked in `rdch SPU_RdEventStat`.
 *
 * Expects the lock-line lock held, so that the store this is reporting and the
 * reservation state it clears are seen by an SPU's PUTLLC as one transaction. */
void spu_coh_notify_write(uint32_t ea);
/* Remove a context from the reserving set. MUST be called before a
 * transient (stack-allocated) spu_context goes out of scope. */
void spu_coh_unregister(spu_context* ctx);
void spu_coh_forget_range(uintptr_t lo, uintptr_t hi);  /* thread exit */
/* As above, but leaves `self`'s own reservation alone: an SPU's own MFC
 * write does not cost it its reservation on hardware. */
void spu_coh_notify_write_except(uint32_t ea, const void* self);

/* Count of LR events delivered. A parked SPURS service that never wakes with
 * this at zero is a coherence miss; nonzero moves the question downstream. */
extern unsigned long g_spu_lr_raise;

/* The other direction: SPU writes kill PPU reservations, line-wide.
 *
 * On hardware a PPU lwarx/ldarx reserves the whole 128-byte line its word
 * lives in, and ANY store to that line by another processor -- an SPU's
 * PUTLLC, PUTLLUC or DMA put included -- makes the next stwcx./stdcx. fail.
 * The lifted PPU code remembers only the word (ctx->reserve_addr), and
 * ppu_stwcx32/ppu_stdcx64 are a compare-exchange of that word. So a guest
 * sequence of the shape
 *
 *     lwarx  r0, q+0x08       ; reserve the push counter
 *     lhz    r9, q+0x30       ; read ANOTHER field of the line: the waiter ring
 *     ...no waiter...
 *     stwcx. r0', q+0x08      ; hardware: fails if the line moved
 *
 * committed with a stale r9 whenever an SPU registered itself in q+0x30
 * between the lhz and the stwcx. -- the store-conditional only compared
 * q+0x08, which the SPU never touched. That is libsre's LFQueue push
 * (_cellSpursLFQueuePushBody -> completePushPointer, 0x30002978) racing the
 * SPU task's pop: the pop registers as a waiter, the push is published with
 * no signal, and the task sleeps in WAIT_SIGNAL forever (inFamous 2: the
 * light task never patches the RSX side buffer, the FIFO parks, the kicker
 * never sees its label, the main thread spins on 0xA25A18).
 *
 * The SPU side therefore calls spu_coh_break_ppu after every write it
 * commits. For PUTLLC (and PUTLLUC/PUT to a line an SPU has reserved) that is
 * under the lock-line lock, and the PPU store-conditionals re-check their
 * reservation under the same lock, so a commit+break and a check+CAS are
 * mutually atomic; elsewhere it is best effort (a few-ns window). Lines no PPU
 * store-conditional has ever targeted are skipped by a bitmap test. */

/* Installed by the PPU runtime (ppu_loader.cpp, which owns the reservation
 * registry): break every PPU reservation whose address is in [lo, hi).
 * NULL until then, and when PPU_RESV_SPU_BREAK=0. */
extern void (*g_spu_ppu_resv_break_hook)(uint64_t lo, uint64_t hi);
/* An SPU wrote [ea, ea+len): break PPU reservations on every line it touches.
 * Call after the write is in guest memory -- with the lock-line lock held when
 * the write is a serialized commit (PUTLLC/PUTLLUC). */
void spu_coh_break_ppu(uint32_t ea, uint32_t len);
/* PPU side: `ea`'s line is the target of a store-conditional, so SPU writes to
 * it must break PPU reservations. Lock-free; first touch of a line only. */
void spu_coh_ppu_atomic_note(uint32_t ea);
/* Atomic read-modify-write of a big-endian guest word SPUs also update with
 * GETLLAR/PUTLLC (the taskset bitsets the HLE WAIT_SIGNAL consumes):
 * new = (old & and_mask) | or_mask under the lock-line lock, reserving SPUs
 * notified, PPU reservations broken. Returns the old value. */
uint32_t spu_coh_guest_rmw32(uint32_t ea, uint32_t and_mask, uint32_t or_mask);
/* PPU reservations broken by SPU-side writes (diagnostic, STALL_DUMP). */
extern volatile long g_ppu_resv_spu_breaks;

#ifdef __cplusplus
}
#endif

#endif /* SPU_COHERENCY_H */
