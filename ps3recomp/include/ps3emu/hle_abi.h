/*
 * ps3recomp - PPC64 ELFv1 argument marshalling for HLE handlers that take or
 * return floating-point values.
 *
 * The generic HLE adapter (runtime/ppu/ppu_hle.cpp) calls every handler as
 * uint64_t f(uint64_t x8) with r3..r10. That is right for integer and pointer
 * parameters only. A float parameter is not in a GPR at all, so a handler
 * declared `s32 cellVideoOutSetGamma(u32 videoOut, float gamma)` read its
 * gamma from whatever the HOST left in its float argument register
 * (inFamous 2 logged "VideoOutSetGamma(-0.00)").
 *
 * The rules, from the 64-bit PowerPC ELF ABI Supplement 1.9 (T2),
 * section 3.2.3 "Parameter Passing" and 3.2.4 "Return Values"
 * (https://refspecs.linuxfoundation.org/ELF/ppc64/PPC-elf64abi-1.9.html):
 *
 *  - Every parameter occupies doublewords of the parameter save area, in
 *    order. "The first eight doublewords mapped to the parameter save area
 *    correspond to the registers r3 through r10."  The save area itself is
 *    "located at a fixed offset of 48 bytes from the stack pointer".
 *  - "Floating point registers f1 through f13 are used consecutively to pass
 *    up to 13 floating point values." A floating-point parameter still takes
 *    its doubleword slot, so the GPR of that slot is SKIPPED: in the spec's
 *    Figure 3-18, func(c, ff, d, ...) puts c in r3, ff in f1 and d in r5.
 *    Numbering is therefore interleaved: the slot counter advances for every
 *    parameter, the FPR counter only for floating-point ones.
 *  - A floating-point parameter keeps its FPR even past slot 8 (Figure 3-18:
 *    hh, at save-area offset 88, is in f5). Past f13 it is read from its
 *    save-area doubleword; "Single precision floating point values are mapped
 *    to the second word in a single doubleword."
 *  - FPRs hold single-precision values in double format (lfs/frsp), which is
 *    how ppu_context.fpr[] (double) stores them.
 *  - "Functions shall return float or double values in f1, with float values
 *    rounded to single precision." Integer and pointer results go in r3.
 *
 * The PS3 ABI is this one with 32-bit pointers: a pointer is still one
 * doubleword. Aggregates passed by value and varargs functions are NOT
 * handled here; gen_hle_nids.py refuses to emit a thunk for them.
 *
 * That the PS3 toolchain numbers the slots this way is T3 (inFamous 2's own
 * compiled code, lifted): of the 168 functions whose entry block reads f1
 * and r5 as arguments, 77 never read r4 (f(p, float, int); e.g.
 * func_0011DE1C keeps f1 and r5 and overwrites r4); the
 * varargs-style call at 0x1B54C duplicates f3 into r6 and f4 into r9 -- each
 * float's own slot GPR -- and stores its 9th doubleword at r1+0x70; the
 * title's cellGcmBindZcull call (0x4EFC74) passes arguments 9-12 at
 * r1+0x70..0x88.
 *
 * Usage: gen_hle_nids.py emits, for every handler whose prototype has a
 * float/double parameter or result, a thunk that pulls its arguments through
 * a ps3_abi_args cursor in declaration order and stores the result through a
 * ps3_abi_ret; ppu_hle.cpp builds the cursor from the caller's registers and
 * writes r3 or f1 back. The header is C and C++ and depends on nothing but
 * <stdint.h>/<string.h>, so the host unit tests include it directly.
 */
#ifndef PS3EMU_HLE_ABI_H
#define PS3EMU_HLE_ABI_H

#include <stdint.h>
#include <string.h>

#ifdef __cplusplus
extern "C" {
#endif

#define PS3_ABI_GPR_SLOTS      8u    /* r3..r10 */
#define PS3_ABI_FPR_ARGS      13u    /* f1..f13 */
#define PS3_ABI_SAVE_AREA_OFS 48u    /* parameter save area = r1 + 48 */

/* Big-endian doubleword load from guest memory at an effective address. */
typedef uint64_t (*ps3_abi_load64_fn)(uint64_t ea);

typedef struct ps3_abi_args {
    const uint64_t*   gpr;     /* r0..r31 of the caller */
    const double*     fpr;     /* f0..f31 of the caller */
    uint64_t          sp;      /* r1 at the call */
    ps3_abi_load64_fn load64;  /* for parameters past the registers */
    unsigned          slot;    /* next parameter doubleword (0 = r3) */
    unsigned          nfpr;    /* floating-point parameters taken so far */
    unsigned          mem_reads; /* parameters read from the save area */
} ps3_abi_args;

enum { PS3_ABI_RET_NONE = 0, PS3_ABI_RET_GPR = 1, PS3_ABI_RET_FPR = 2 };

typedef struct ps3_abi_ret {
    int      kind;   /* PS3_ABI_RET_* */
    uint64_t gpr;    /* -> r3 */
    double   fpr;    /* -> f1 */
} ps3_abi_ret;

/* A generated marshalling thunk. */
typedef void (*ps3_abi_thunk)(ps3_abi_args* a, ps3_abi_ret* r);

static inline void ps3_abi_begin(ps3_abi_args* a, const uint64_t* gpr, const double* fpr,
                                 uint64_t sp, ps3_abi_load64_fn load64)
{
    a->gpr = gpr; a->fpr = fpr; a->sp = sp; a->load64 = load64;
    a->slot = 0; a->nfpr = 0; a->mem_reads = 0;
}

/* The save-area doubleword of parameter slot s (s >= 8 is memory only). */
static inline uint64_t ps3_abi_slot_mem(ps3_abi_args* a, unsigned s)
{
    a->mem_reads++;
    return a->load64 ? a->load64(a->sp + PS3_ABI_SAVE_AREA_OFS + 8ull * s) : 0;
}

/* Next integer, pointer or enum parameter: the full doubleword. */
static inline uint64_t ps3_abi_int(ps3_abi_args* a)
{
    unsigned s = a->slot++;
    if (s < PS3_ABI_GPR_SLOTS) return a->gpr[3 + s];
    return ps3_abi_slot_mem(a, s);
}

/* Next double parameter. */
static inline double ps3_abi_f64(ps3_abi_args* a)
{
    unsigned s = a->slot++;
    if (a->nfpr < PS3_ABI_FPR_ARGS) return a->fpr[1 + a->nfpr++];
    {   uint64_t bits = ps3_abi_slot_mem(a, s);
        double d; memcpy(&d, &bits, sizeof d); return d; }
}

/* Next float parameter. In an FPR it is a double-format value of single
 * precision, so the narrowing is exact; in memory it is the second word of
 * its doubleword. */
static inline float ps3_abi_f32(ps3_abi_args* a)
{
    unsigned s = a->slot++;
    if (a->nfpr < PS3_ABI_FPR_ARGS) return (float)a->fpr[1 + a->nfpr++];
    {   uint32_t bits = (uint32_t)ps3_abi_slot_mem(a, s);
        float f; memcpy(&f, &bits, sizeof f); return f; }
}

/* Results. Integer results are widened the way the PPU compiler leaves them
 * in r3: signed types sign-extended, unsigned ones zero-extended. */
static inline void ps3_abi_ret_none(ps3_abi_ret* r) { r->kind = PS3_ABI_RET_NONE; }
static inline void ps3_abi_ret_s64(ps3_abi_ret* r, int64_t v)
{ r->kind = PS3_ABI_RET_GPR; r->gpr = (uint64_t)v; }
static inline void ps3_abi_ret_u64(ps3_abi_ret* r, uint64_t v)
{ r->kind = PS3_ABI_RET_GPR; r->gpr = v; }
static inline void ps3_abi_ret_f64(ps3_abi_ret* r, double v)
{ r->kind = PS3_ABI_RET_FPR; r->fpr = v; }
/* "float values rounded to single precision", held in f1 in double format. */
static inline void ps3_abi_ret_f32(ps3_abi_ret* r, float v)
{ r->kind = PS3_ABI_RET_FPR; r->fpr = (double)v; }

#ifdef __cplusplus
}
#endif

#endif /* PS3EMU_HLE_ABI_H */
