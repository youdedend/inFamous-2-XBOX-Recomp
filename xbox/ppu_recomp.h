/* Public CI-only replacement for the lifter-generated PPU header.
 *
 * This is deliberately a small ABI shim, not a second runtime.  The field
 * layout mirrors tools/ppu_lifter.py (including sc_ra); a host test compares it
 * with runtime/ppu/ppu_context.h.  No guest function is defined here.
 */
#pragma once

#include <stdint.h>
#include <string.h>

#ifndef PPU_FENCE
#  ifdef __cplusplus
#    include <atomic>
#    define PPU_FENCE(o) std::atomic_thread_fence(std::memory_order_##o)
#  else
#    include <stdatomic.h>
#    define PPU_FENCE(o) atomic_thread_fence(memory_order_##o)
#  endif
#endif

#ifndef PPU_RESERVE
#  if defined(_MSC_VER) && !defined(__clang__)
#    include <intrin.h>
#    define PPU_RESERVE(ctx, ea) ((void)_InterlockedExchange64((volatile __int64*)&(ctx)->reserve_addr, (__int64)(uint32_t)(ea)))
#  else
#    define PPU_RESERVE(ctx, ea) ((void)__atomic_exchange_n(&(ctx)->reserve_addr, (uint64_t)(uint32_t)(ea), __ATOMIC_SEQ_CST))
#  endif
#endif

/* Keep this layout in lockstep with ppu_lifter.py's HEADER_PREAMBLE. */
typedef union {
    uint8_t  b[16];
    uint16_t h[8];
    uint32_t w[4];
    uint64_t d[2];
    float    f[4];
} ppu_vr;

typedef struct ppu_context {
    uint64_t gpr[32];
    double   fpr[32];
#ifdef _MSC_VER
    __declspec(align(16)) ppu_vr vr[32];
#else
    ppu_vr vr[32] __attribute__((aligned(16)));
#endif
    uint32_t cr;
    uint64_t lr;
    uint64_t ctr;
    uint32_t xer;
    uint32_t fpscr;
    uint32_t vscr;
    uint64_t cia;
    uint64_t thread_id;
    uint64_t reserve_addr;
    uint64_t reserve_value;
    int      reserve_valid;
    uint32_t sc_ra;
} ppu_context;
#define PPU_CONTEXT_HAS_SC_RA 1

#ifndef PPU_THREAD_LOCAL
#  ifdef _MSC_VER
#    define PPU_THREAD_LOCAL __declspec(thread)
#  else
#    define PPU_THREAD_LOCAL __thread
#  endif
#endif

typedef struct {
    uint64_t addr;
    void (*func)(ppu_context*);
    const char* name;
} func_entry;

#ifdef __cplusplus
extern "C" {
#endif

/* Defined by ppu_recomp_stub.c in the public target and by the real lift in a
 * private full-lift target. */
extern const func_entry function_table[];
extern const uint64_t function_table_count;

uint8_t  vm_read8(uint64_t addr);
uint16_t vm_read16(uint64_t addr);
uint32_t vm_read32(uint64_t addr);
uint64_t vm_read64(uint64_t addr);
void     vm_write8(uint64_t addr, uint8_t value);
void     vm_write16(uint64_t addr, uint16_t value);
void     vm_write32(uint64_t addr, uint32_t value);
void     vm_write64(uint64_t addr, uint64_t value);
int      ppu_stwcx32(uint64_t addr, uint32_t expected, uint32_t value);
int      ppu_stdcx64(uint64_t addr, uint64_t expected, uint64_t value);

extern uint8_t* vm_base;
extern int vm_inline_ok;
extern int vm_inline_st_ok;
extern uint32_t ppu_vm_size;
extern uint32_t ppu_hle_inject_base;
extern PPU_THREAD_LOCAL ppu_context* g_active_ctx;
extern PPU_THREAD_LOCAL void (*g_trampoline_fn)(void*);

void lv2_syscall(ppu_context* ctx);
void ps3_indirect_call(ppu_context* ctx);
void ps3_indirect_call_to(ppu_context* ctx, uint32_t target);
void ps3_hle_call(unsigned int nid, ppu_context* ctx);
void ppu_recomp_register(void);
uint64_t ppu_timebase_now(void);

#ifdef __cplusplus
}
#endif

static inline void vm_raw_ld16(void* dst, uint64_t ea)
{
    memcpy(dst, vm_base + (uint32_t)ea, 16);
}
static inline void vm_raw_st16(uint64_t ea, const void* src)
{
    memcpy(vm_base + (uint32_t)ea, src, 16);
}

#ifndef DRAIN_TRAMPOLINE
#define DRAIN_TRAMPOLINE(ctx) do { \
    while (g_trampoline_fn) { \
        void (*if2_tf)(void*) = g_trampoline_fn; \
        g_trampoline_fn = 0; \
        if2_tf((void*)(ctx)); \
    } \
} while (0)
#endif
