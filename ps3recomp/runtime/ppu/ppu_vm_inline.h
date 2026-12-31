/*
 * ps3recomp - the guest memory accessors' fast path, shared by the out-of-line
 * accessors (ppu_loader.cpp) and, with PPU_VM_INLINE, inlined into lifted code.
 *
 * Every lifted guest load and store calls vm_read8..64 / vm_write8..64
 * (ppu_recomp.h). They live in ppu_loader.cpp, so each one is a call into
 * another translation unit, and a PPU main thread spends a large share of its
 * compute in those calls and their bodies (inFamous 2: ~43%). The decision
 * whether an access is ordinary is a few predictable compares, and that
 * decision is all this header holds:
 *
 *   - PPU_VM_RD_GATE() / PPU_VM_WR_GATE(): zero while no env-armed read / write
 *     diagnostic, no POSIX bounds check (ppu_vm_size) and no run-time store
 *     watch (g_barrier_sync_watch) is set (see vm_diag_init in ppu_loader.cpp);
 *   - PPU_VM_FAST_RD_OK / PPU_VM_FAST_WR_OK: the address is not in the null
 *     window ([null-read] / [null-write]) and not in the raw-SPU problem-state
 *     window at 0xE0000000+ (MMIO side effects);
 *   - reads of the GCM ref register (PPU_VM_GCM_REF_EA, GCM_REFPOLL) are never
 *     ordinary;
 *   - stores to a 128-byte line an SPU has reserved are never ordinary
 *     (lock-line serialization + lost-reservation event).
 *
 * ppu_loader.cpp's vm_read* / vm_write* test exactly these macros, so the two
 * paths cannot drift apart.
 *
 * PPU_VM_INLINE (the project defines it, and force-includes this header, for
 * the lifted PPU translation units only): the accessors the lifted code calls
 * become always-inline functions here. An ordinary access is the byte-swapped
 * load or store in place; EVERY other access calls the out-of-line accessor of
 * the same name with the same arguments, which tests again and takes its full
 * path -- so null reports, dropped null stores, raw-SPU MMIO, GCM_REFPOLL, SPU
 * lock-line coherence, the env-armed watches and the POSIX bounds check behave
 * exactly as before, and their reports still name the lifted caller
 * (__builtin_return_address(0) of the out-of-line call is in it).
 * PPU_VM_INLINE_READS / PPU_VM_INLINE_WRITES (default 1 each) pick the kinds:
 * inline stores carry the reserved-line test and grow the code more than they
 * save, so the project's IF2_PPU_VM_INLINE=reads inlines loads only.
 *
 * The one difference is diagnostic: the HOTREAD spin detector ([HOTREAD*]
 * "spinning on" lines, and STALL_DUMP / PPU_SPINBT, which hang off its report)
 * is a per-thread counter bumped on every read of the out-of-line fast path;
 * inline, that TLS update costs more than the call it replaces, so inline reads
 * skip it. It only ever prints (STALL_DUMP also asks the SPUs to dump). Built
 * with PPU_VM_INLINE_LIFTED, ppu_loader.cpp counts PPU_HOTREAD=1, STALL_DUMP
 * and PPU_SPINBT as read diagnostics: setting one sends every lifted read
 * through the out-of-line full path, where the detector runs as before.
 *
 * Loads and stores are volatile, unaligned-tolerant accesses (PPC allows
 * unaligned lwz/stw; the out-of-line accessors memcpy): the compiler keeps
 * every guest access, in program order, exactly as the opaque calls forced it
 * to -- it cannot merge, drop, hoist or reorder them against each other (a
 * guest spin on a word stays a spin) or move them across a call (the
 * out-of-line accessors, syscalls, fences) -- and on x86-64 each one is one
 * plain mov. The lifted vector loads/stores (memcpy at vm_base, not accessor
 * calls) may now be scheduled across an inline access to a provably different
 * address, which the PPC memory model allows anyway without a sync/lwsync,
 * and those are fences in the lifted code.
 *
 * Clang/GCC only (statement attributes, __builtin_bswap*, __builtin_expect).
 */
#ifndef PPU_VM_INLINE_H
#define PPU_VM_INLINE_H

#include <stdint.h>
#include "../spu/spu_raw.h"          /* SPU_RAW_BASE                       */
#include "../spu/spu_coh_bitmap.h"   /* spu_coh_is_reserved_inline         */

#ifdef __cplusplus
extern "C" {
#endif
extern uint8_t* vm_base;                /* guest address 0 (the host owns it)   */
extern int      g_vm_rd_diag;           /* ppu_loader.cpp: vm_diag_init          */
extern int      g_vm_wr_diag;
extern uint32_t ppu_vm_size;            /* 0 = unchecked (Windows backs 4 GB)    */
extern uint32_t g_barrier_sync_watch;   /* store watch armed at run time         */
extern uint32_t ppu_hle_inject_base;    /* = VM_HLE_INJECT_BASE (memory/vm.h)    */
#ifdef __cplusplus
}
#endif

/* Address windows the fast path never serves. Reads: the 64 KB null window
 * ([null-read]) and everything from the raw-SPU window up (vm_read32's
 * problem-state loads). Writes: the 4 KB null page ([null-write], dropped
 * stores) and the raw-SPU window (vm_write32's problem-state side effects).
 * The other widths had nothing special there; sending them to the full path
 * anyway costs nothing but keeps one rule. */
#define PPU_VM_FAST_RD_OK(ea) ((uint32_t)((ea) - 0x10000u) < (SPU_RAW_BASE - 0x10000u))
#define PPU_VM_FAST_WR_OK(ea) ((uint32_t)((ea) - 0x1000u)  < (SPU_RAW_BASE - 0x1000u))
/* Nonzero while anything at all can apply to an access of that kind. */
#define PPU_VM_RD_GATE() ((uint32_t)g_vm_rd_diag | ppu_vm_size)
#define PPU_VM_WR_GATE() ((uint32_t)g_vm_wr_diag | ppu_vm_size | g_barrier_sync_watch)
/* The GCM ref register: a read advances queued fences (GCM_REFPOLL). */
#define PPU_VM_GCM_REF_EA() (ppu_hle_inject_base + 0x2008u)

/* PPU_VM_INLINE_SHARED_ONLY: ppu_loader.cpp, which defines the out-of-line
 * accessors and wants only the predicates above. */
#if defined(PPU_VM_INLINE) && PPU_VM_INLINE && !defined(PPU_VM_INLINE_SHARED_ONLY)

#ifdef __cplusplus
extern "C" {
#endif
/* The out-of-line accessors (ppu_loader.cpp): every access the inline test
 * does not take goes here, unchanged. */
uint8_t  vm_read8 (uint64_t addr);
uint16_t vm_read16(uint64_t addr);
uint32_t vm_read32(uint64_t addr);
uint64_t vm_read64(uint64_t addr);
void     vm_write8 (uint64_t addr, uint8_t  val);
void     vm_write16(uint64_t addr, uint16_t val);
void     vm_write32(uint64_t addr, uint32_t val);
void     vm_write64(uint64_t addr, uint64_t val);

#define PPU_VMI_FN static inline __attribute__((always_inline))

/* One guest-width load or store at host address p (no byte swap). */
typedef uint16_t ppu_vmi_u16 __attribute__((aligned(1), may_alias));
typedef uint32_t ppu_vmi_u32 __attribute__((aligned(1), may_alias));
typedef uint64_t ppu_vmi_u64 __attribute__((aligned(1), may_alias));
PPU_VMI_FN uint8_t  ppu_vmi_ld8 (const uint8_t* p) { return *(const volatile uint8_t*)p; }
PPU_VMI_FN uint16_t ppu_vmi_ld16(const uint8_t* p) { return *(const volatile ppu_vmi_u16*)p; }
PPU_VMI_FN uint32_t ppu_vmi_ld32(const uint8_t* p) { return *(const volatile ppu_vmi_u32*)p; }
PPU_VMI_FN uint64_t ppu_vmi_ld64(const uint8_t* p) { return *(const volatile ppu_vmi_u64*)p; }
PPU_VMI_FN void ppu_vmi_st8 (uint8_t* p, uint8_t  v) { *(volatile uint8_t*)p = v; }
PPU_VMI_FN void ppu_vmi_st16(uint8_t* p, uint16_t v) { *(volatile ppu_vmi_u16*)p = v; }
PPU_VMI_FN void ppu_vmi_st32(uint8_t* p, uint32_t v) { *(volatile ppu_vmi_u32*)p = v; }
PPU_VMI_FN void ppu_vmi_st64(uint8_t* p, uint64_t v) { *(volatile ppu_vmi_u64*)p = v; }

#define PPU_VMI_RD_OK(ea)  __builtin_expect(PPU_VM_RD_GATE() == 0 && PPU_VM_FAST_RD_OK(ea), 1)
#define PPU_VMI_WR_OK(ea)  __builtin_expect(PPU_VM_WR_GATE() == 0 && PPU_VM_FAST_WR_OK(ea) && \
                                            !spu_coh_is_reserved_inline(ea), 1)

PPU_VMI_FN uint8_t ppu_vmi_read8(uint64_t a)
{
    const uint32_t ea = (uint32_t)a;
    if (PPU_VMI_RD_OK(ea)) return ppu_vmi_ld8(vm_base + ea);
    return vm_read8(a);
}
PPU_VMI_FN uint16_t ppu_vmi_read16(uint64_t a)
{
    const uint32_t ea = (uint32_t)a;
    if (PPU_VMI_RD_OK(ea)) return __builtin_bswap16(ppu_vmi_ld16(vm_base + ea));
    return vm_read16(a);
}
PPU_VMI_FN uint32_t ppu_vmi_read32(uint64_t a)
{
    const uint32_t ea = (uint32_t)a;
    if (__builtin_expect(PPU_VM_RD_GATE() == 0 && PPU_VM_FAST_RD_OK(ea) &&
                         ea != PPU_VM_GCM_REF_EA(), 1))
        return __builtin_bswap32(ppu_vmi_ld32(vm_base + ea));
    return vm_read32(a);
}
PPU_VMI_FN uint64_t ppu_vmi_read64(uint64_t a)
{
    const uint32_t ea = (uint32_t)a;
    if (PPU_VMI_RD_OK(ea)) return __builtin_bswap64(ppu_vmi_ld64(vm_base + ea));
    return vm_read64(a);
}
PPU_VMI_FN void ppu_vmi_write8(uint64_t a, uint8_t v)
{
    const uint32_t ea = (uint32_t)a;
    if (PPU_VMI_WR_OK(ea)) { ppu_vmi_st8(vm_base + ea, v); return; }
    vm_write8(a, v);
}
PPU_VMI_FN void ppu_vmi_write16(uint64_t a, uint16_t v)
{
    const uint32_t ea = (uint32_t)a;
    if (PPU_VMI_WR_OK(ea)) { ppu_vmi_st16(vm_base + ea, __builtin_bswap16(v)); return; }
    vm_write16(a, v);
}
PPU_VMI_FN void ppu_vmi_write32(uint64_t a, uint32_t v)
{
    const uint32_t ea = (uint32_t)a;
    if (PPU_VMI_WR_OK(ea)) { ppu_vmi_st32(vm_base + ea, __builtin_bswap32(v)); return; }
    vm_write32(a, v);
}
PPU_VMI_FN void ppu_vmi_write64(uint64_t a, uint64_t v)
{
    const uint32_t ea = (uint32_t)a;
    if (PPU_VMI_WR_OK(ea)) { ppu_vmi_st64(vm_base + ea, __builtin_bswap64(v)); return; }
    vm_write64(a, v);
}
#ifdef __cplusplus
}
#endif

/* The lifted code (and ppu_recomp.h's prototypes, which then redeclare these
 * static functions) see the inline versions under the usual names. This header
 * is force-included ahead of ppu_recomp.h, so the out-of-line names above were
 * bound before the rename. */
#ifndef PPU_VM_INLINE_READS
#  define PPU_VM_INLINE_READS 1      /* 0: loads stay out-of-line calls  */
#endif
#ifndef PPU_VM_INLINE_WRITES
#  define PPU_VM_INLINE_WRITES 1     /* 0: stores stay out-of-line calls */
#endif
#if PPU_VM_INLINE_READS
#define vm_read8   ppu_vmi_read8
#define vm_read16  ppu_vmi_read16
#define vm_read32  ppu_vmi_read32
#define vm_read64  ppu_vmi_read64
#endif
#if PPU_VM_INLINE_WRITES
#define vm_write8  ppu_vmi_write8
#define vm_write16 ppu_vmi_write16
#define vm_write32 ppu_vmi_write32
#define vm_write64 ppu_vmi_write64
#endif

#endif /* PPU_VM_INLINE */
#endif /* PPU_VM_INLINE_H */
