/*
 * ps3recomp - PPU (PowerPC Processing Unit) execution context
 *
 * Models the full architectural state of a Cell PPU thread: 32 GPRs, 32 FPRs,
 * 32 VRs, condition register, link register, count register, XER, FPSCR, VSCR,
 * and the current instruction address (CIA).
 */

#ifndef PPU_CONTEXT_H
#define PPU_CONTEXT_H

#include "../../include/ps3emu/ps3types.h"
#include <stddef.h>
#include <stdint.h>
#include <string.h>

#ifdef __cplusplus
extern "C" {
#endif

/* Thread-local storage qualifier. Defined identically in the lifter's
 * HEADER_PREAMBLE (tools/ppu_lifter.py), which this header is already kept
 * in sync with -- code reaches one or the other depending on whether it
 * built against a generated ppu_recomp.h. The #ifndef makes including both
 * harmless. */
#ifndef PPU_THREAD_LOCAL
#  ifdef _MSC_VER
#    define PPU_THREAD_LOCAL __declspec(thread)
#  else
#    define PPU_THREAD_LOCAL __thread
#  endif
#endif

/* ---------------------------------------------------------------------------
 * Condition Register field -- 4 bits: LT, GT, EQ, SO
 * -----------------------------------------------------------------------*/
#define PPU_CR_LT  0x8
#define PPU_CR_GT  0x4
#define PPU_CR_EQ  0x2
#define PPU_CR_SO  0x1

/* XER bit positions */
#define PPU_XER_SO  (1u << 31)
#define PPU_XER_OV  (1u << 30)
#define PPU_XER_CA  (1u << 29)

/* VSCR bits */
#define PPU_VSCR_NJ  (1u << 16)  /* Non-Java mode */
#define PPU_VSCR_SAT (1u << 0)   /* Saturation */

/* ---------------------------------------------------------------------------
 * PPU thread context
 * -----------------------------------------------------------------------*/
typedef struct ppu_context {
    /* General-purpose registers (r0-r31) */
    uint64_t gpr[32];

    /* Floating-point registers (f0-f31) */
    double   fpr[32];

    /* Vector registers (vr0-vr31) for VMX/AltiVec
     * Each is 128 bits, aligned to 16 bytes. */
#ifdef _MSC_VER
    __declspec(align(16)) u128 vr[32];
#else
    u128     vr[32] __attribute__((aligned(16)));
#endif

    /* Condition register -- 8 x 4-bit fields packed into 32 bits.
     * CR0 is bits 31:28, CR1 is 27:24, ..., CR7 is 3:0. */
    uint32_t cr;

    /* Link register -- return address */
    uint64_t lr;

    /* Count register -- used by bdnz-style branches */
    uint64_t ctr;

    /* Fixed-point exception register */
    uint32_t xer;

    /* Floating-point status and control register */
    uint32_t fpscr;

    /* Vector status and control register */
    uint32_t vscr;

    /* Current instruction address (program counter) */
    uint64_t cia;

    /* Thread identification */
    uint64_t thread_id;

    /* Reserve address for lwarx/stwcx (load-linked / store-conditional) */
    uint64_t reserve_addr;
    uint64_t reserve_value;
    int      reserve_valid;

    /* Return address of the last `sc` this thread executed (the lifter stores
     * it before each lv2_syscall, as it stores lr before every linking call).
     * Runtime-only -- the guest never sees it; it lets a thread parked inside
     * a syscall name where it resumes. Zeroed with the rest by
     * ppu_context_init. 0 = never recorded. Code lifted without the store (a
     * --legacy-indirect-lr lift, or an older lift such as an un-relifted
     * libsre_ns) leaves it alone, so after such a syscall it still holds the
     * LAST recording `sc`'s address: a reader must know which code issued the
     * syscall before trusting it. Nothing reads it yet.
     *
     * A uint32_t right after reserve_valid, in what was the struct's tail
     * padding: every older field keeps its offset AND sizeof(ppu_context) is
     * unchanged (asserted below). The lifter's HEADER_PREAMBLE declares the
     * same field; its --legacy-indirect-lr header (and an older generated
     * header) omits it, but contexts allocated under those headers are just as
     * large, so this header may read or write sc_ra on every context. */
    uint32_t sc_ra;

} ppu_context;
#define PPU_CONTEXT_HAS_SC_RA 1

/* sc_ra must stay in the old tail padding: the struct is exactly as large as
 * the layout without it (the end of reserve_valid rounded up to the 16-byte
 * struct alignment), so generated headers with and without the field agree
 * on sizeof(ppu_context). */
#ifdef __cplusplus
static_assert(
#else
_Static_assert(
#endif
    offsetof(ppu_context, sc_ra) == offsetof(ppu_context, reserve_valid) + sizeof(int) &&
    sizeof(ppu_context) == (offsetof(ppu_context, reserve_valid) + sizeof(int) + 15) / 16 * 16,
    "ppu_context.sc_ra must live in the pre-sc_ra tail padding (sizeof unchanged)");

/* ---------------------------------------------------------------------------
 * Initialization
 * -----------------------------------------------------------------------*/
static inline void ppu_context_init(ppu_context* ctx)
{
    memset(ctx, 0, sizeof(*ctx));
    /* r1 (stack pointer) gets set during thread creation.
     * r2 (TOC) gets set from the ELF entry descriptor.
     * r13 (SDA base) gets set from the module loader. */
}

/* ---------------------------------------------------------------------------
 * Condition Register helpers
 * -----------------------------------------------------------------------*/

/* Get a 4-bit CR field (0-7). */
static inline uint8_t ppu_cr_get(const ppu_context* ctx, int field)
{
    return (uint8_t)((ctx->cr >> (28 - field * 4)) & 0xF);
}

/* Set a 4-bit CR field (0-7). */
static inline void ppu_cr_set(ppu_context* ctx, int field, uint8_t value)
{
    uint32_t shift = (uint32_t)(28 - field * 4);
    ctx->cr = (ctx->cr & ~(0xFu << shift)) | ((uint32_t)(value & 0xF) << shift);
}

/* Set a CR field from a signed 64-bit comparison result. */
static inline void ppu_cr_set_s64(ppu_context* ctx, int field, int64_t a, int64_t b)
{
    uint8_t val;
    if (a < b)      val = PPU_CR_LT;
    else if (a > b) val = PPU_CR_GT;
    else            val = PPU_CR_EQ;
    if (ctx->xer & PPU_XER_SO) val |= PPU_CR_SO;
    ppu_cr_set(ctx, field, val);
}

/* Set a CR field from an unsigned 64-bit comparison result. */
static inline void ppu_cr_set_u64(ppu_context* ctx, int field, uint64_t a, uint64_t b)
{
    uint8_t val;
    if (a < b)      val = PPU_CR_LT;
    else if (a > b) val = PPU_CR_GT;
    else            val = PPU_CR_EQ;
    if (ctx->xer & PPU_XER_SO) val |= PPU_CR_SO;
    ppu_cr_set(ctx, field, val);
}

/* Set a CR field from a signed 32-bit comparison. */
static inline void ppu_cr_set_s32(ppu_context* ctx, int field, int32_t a, int32_t b)
{
    ppu_cr_set_s64(ctx, field, (int64_t)a, (int64_t)b);
}

static inline void ppu_cr_set_u32(ppu_context* ctx, int field, uint32_t a, uint32_t b)
{
    ppu_cr_set_u64(ctx, field, (uint64_t)a, (uint64_t)b);
}

/* ---------------------------------------------------------------------------
 * XER helpers
 * -----------------------------------------------------------------------*/
static inline int ppu_xer_get_so(const ppu_context* ctx) { return (ctx->xer & PPU_XER_SO) != 0; }
static inline int ppu_xer_get_ov(const ppu_context* ctx) { return (ctx->xer & PPU_XER_OV) != 0; }
static inline int ppu_xer_get_ca(const ppu_context* ctx) { return (ctx->xer & PPU_XER_CA) != 0; }

static inline void ppu_xer_set_ca(ppu_context* ctx, int ca)
{
    if (ca) ctx->xer |= PPU_XER_CA;
    else    ctx->xer &= ~PPU_XER_CA;
}

static inline void ppu_xer_set_ov(ppu_context* ctx, int ov)
{
    if (ov) { ctx->xer |= PPU_XER_OV | PPU_XER_SO; }
    else    { ctx->xer &= ~PPU_XER_OV; }
}

/* XER[24:31] byte count field for lswx/stswx */
static inline uint8_t ppu_xer_get_byte_count(const ppu_context* ctx)
{
    return (uint8_t)(ctx->xer & 0x7F);
}

/* ---------------------------------------------------------------------------
 * Stack pointer management
 *
 * PS3/PPC64 ABI: r1 = stack pointer, stack grows downward,
 * 16-byte aligned, with a back-chain word at r1+0.
 * -----------------------------------------------------------------------*/
static inline void ppu_set_stack(ppu_context* ctx, uint64_t stack_top, uint64_t stack_size)
{
    /* Place SP at the top of the allocated region, aligned down to 16 bytes,
     * leaving room for the minimum stack frame (48 bytes on PPC64). */
    uint64_t sp = (stack_top + stack_size - 48) & ~(uint64_t)0xF;
    ctx->gpr[1] = sp;
}

/* Get current stack pointer. */
static inline uint64_t ppu_get_sp(const ppu_context* ctx)
{
    return ctx->gpr[1];
}

/* ---------------------------------------------------------------------------
 * Register accessors by ABI name
 * -----------------------------------------------------------------------*/
#define PPU_SP(ctx)   ((ctx)->gpr[1])
#define PPU_TOC(ctx)  ((ctx)->gpr[2])
#define PPU_ARG0(ctx) ((ctx)->gpr[3])
#define PPU_ARG1(ctx) ((ctx)->gpr[4])
#define PPU_ARG2(ctx) ((ctx)->gpr[5])
#define PPU_ARG3(ctx) ((ctx)->gpr[6])
#define PPU_ARG4(ctx) ((ctx)->gpr[7])
#define PPU_ARG5(ctx) ((ctx)->gpr[8])
#define PPU_ARG6(ctx) ((ctx)->gpr[9])
#define PPU_ARG7(ctx) ((ctx)->gpr[10])
#define PPU_RET(ctx)  ((ctx)->gpr[3])

#ifdef __cplusplus
} /* extern "C" */
#endif

#endif /* PPU_CONTEXT_H */
