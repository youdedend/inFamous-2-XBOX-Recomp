/*
 * ps3recomp - SPU instruction semantics helpers
 *
 * Pure-C, header-only implementation of the per-instruction semantics used
 * by lifter-generated code. Extracted from spu_lifter.py so the helpers
 * have one source of truth and can be unit-tested directly (see
 * runtime/spu/tests/test_spu_helpers.c).
 *
 * Each helper is `static inline u128 spu_<mnemonic>(...)`. Naming, lane
 * widths and big-endian conventions match runtime/spu/spu_context.h.
 */

#ifndef SPU_HELPERS_H
#define SPU_HELPERS_H

#include "spu_context.h"
#include <string.h>
#include <math.h>

/* ---- host SIMD fast paths (x86-64) ----
 * Lifted SPU code is a straight line of `ctx->gpr[t] = spu_op(...)`, so these
 * helpers ARE the SPU's execution units. The SP float, shuffle and byte-rotate
 * helpers used to be 4-lane (or 16-byte) scalar loops with an inline slow
 * path; at that size clang stopped inlining the float ones, and every
 * fa/fs/fm/fma/shufb became a real call (u128 arguments through memory) plus a
 * CRT fmaf per lane: spu_fma alone was 15-18% of lifted SPU time in inFamous 2.
 *
 * Each hot helper is now a short SIMD fast path, forced inline, that handles
 * all four lanes at once and calls the unchanged scalar reference (`*_ref`,
 * through a cold out-of-line `*_slow` wrapper) when any lane needs it. A fast
 * path returns only when every lane provably equals the reference, so results
 * are bit-identical in every MXCSR mode (round-to-nearest / toward zero, with
 * or without FTZ/DAZ); tests/test_spu_helpers_simd.c compares the two
 * directly. The compares, fi, selb and the generate-controls are exact integer
 * SIMD with no fallback at all.
 *
 * Instruction set: SSE2 covers the float, compare, conversion, fi, selb and
 * generate-control paths; shufb and the quadword byte rotates/shifts need
 * SSSE3 (pshufb) and keep the byte loops without it. SSE4.1 and FMA3 are used
 * when enabled. Lifted SPU sources should be built for x86-64-v3 (/arch:AVX2
 * or -march=x86-64-v3: AVX2+FMA3+BMI2; CMakeLists.txt PS3RECOMP_SPU_HOST_ISA):
 * with FMA3 the fma family is one vfmadd per vector; without it, an exact
 * double-precision emulation (two roundings, equal to one except when an
 * inexact double lands on a float halfway point, which goes to the
 * reference). Floating-point contraction must stay off: clang fuses `x*y + z`
 * by default once FMA is enabled, and clang-cl IGNORES -ffp-contract=off (it
 * needs /clang:-ffp-contract=off) -- so this header turns it off for its own
 * code below. Define SPU_HELPERS_NO_SIMD to get the plain C reference.
 *
 * SPU_HELPERS_FP_RZDAZ (lifted SPU TUs only, CMake PS3RECOMP_SPU_FP_RZDAZ):
 * the code runs with MXCSR = round toward zero + DAZ + FTZ, which the runtime
 * guarantees (spu_host_fp_init, and spu_host_fp_enter around every
 * spu_run_with_halt: lifted code must not be entered any other way). In that mode the host
 * already reads a denormal operand as zero and flushes a denormal result, and
 * its rounding is the SPU's truncation, so the float fast paths only have to
 * catch exponent 255 and overflow: no operand tests (see spu__fxres_rzdaz).
 * Without the define every fast path stays exact in every MXCSR mode. */
#if (defined(__x86_64__) || defined(_M_X64)) && !defined(_M_ARM64EC) && !defined(SPU_HELPERS_NO_SIMD)
#  define SPU_SIMD_X86 1
#  include <immintrin.h>
#else
#  define SPU_SIMD_X86 0
#endif
/* x86-64-v4 (CMake PS3RECOMP_SPU_HOST_ISA=x86-64-v4: AVX-512F/BW/CD/DQ/VL):
 * every __AVX2__/__FMA__/__SSE4_1__/__SSSE3__ path below is taken as at v3 --
 * the same intrinsics, so the same results (an EVEX encoding rounds, flushes
 * and applies DAZ exactly as its VEX form; nothing here uses embedded
 * rounding) -- and these helpers have an AVX-512 form (SPU__AVX512), exact by
 * construction and checked bit for bit against the v3 build and the scalar
 * references (tests/test_spu_helpers_avx512.c): clz (vplzcntd), rot/roti
 * (vprolvd/vprold), cfltu (vcvttps2udq saturates as the SPU does),
 * frest/frsqest (vpermi2d table lookups instead of gathers), and, in an
 * SPU_HELPERS_FP_RZDAZ build, csflt/cuflt (a conversion under round-toward-
 * zero is the SPU's truncation). Roughly half the gain is the 32 vector
 * registers (register-cached lifted code keeps far more SPU registers live
 * than 16 xmm hold), these forms the rest. But xmm16-31 and k0-7 are
 * caller-saved on Win64: values held there are stored and reloaded around
 * every out-of-line fallback call, ~15 cycles a call more than at v3 on Zen 5,
 * so code that falls back very often (Newton steps on zero lanes) can come out
 * a few percent slower than at v3. The float fast paths keep their vector-mask
 * tests (movmsk/vtestps): k-mask forms of spu__any and of the RZDAZ compares'
 * exponent-255 test (kortest, vfpclassps) measured up to 15% slower in the
 * hot regions on Zen 5; and the empty-asm operand barriers (SPU__OPAQUE and
 * friends) keep the "x" constraint (xmm0-15): "v" measured no faster. */
#if SPU_SIMD_X86 && defined(__AVX512F__) && defined(__AVX512VL__) && defined(__AVX512BW__) && \
    defined(__AVX512DQ__) && defined(__AVX512CD__)
#  define SPU__AVX512 1
#else
#  define SPU__AVX512 0
#endif
#if defined(__clang__) || defined(__GNUC__)
#  define SPU_FORCEINLINE      static inline __attribute__((always_inline))
#  define SPU_HLP_COLD         static inline __attribute__((noinline, cold))
#  define SPU_HLP_UNLIKELY(x)  __builtin_expect(!!(x), 0)
#elif defined(_MSC_VER)
#  define SPU_FORCEINLINE      static __forceinline
#  define SPU_HLP_COLD         static __declspec(noinline)
#  define SPU_HLP_UNLIKELY(x)  (x)
#else
#  define SPU_FORCEINLINE      static inline
#  define SPU_HLP_COLD         static
#  define SPU_HLP_UNLIKELY(x)  (x)
#endif
#define SPU_REF                static inline   /* the scalar reference of a fast path */
#if defined(__clang__)        /* GCC honours -ffp-contract=off on the command line */
#  pragma float_control(push)
#  pragma clang fp contract(off)
#endif

#ifdef __cplusplus
extern "C" {
#endif

#if SPU_SIMD_X86
SPU_FORCEINLINE __m128i spu__v(u128 x)    { __m128i r; memcpy(&r, &x, 16); return r; }
SPU_FORCEINLINE u128    spu__u(__m128i x) { u128 r; memcpy(&r, &x, 16); return r; }
SPU_FORCEINLINE __m128  spu__f(__m128i x) { return _mm_castsi128_ps(x); }
SPU_FORCEINLINE __m128i spu__i(__m128 x)  { return _mm_castps_si128(x); }
SPU_FORCEINLINE __m128i spu__k(uint32_t k) { return _mm_set1_epi32((int)k); }
SPU_FORCEINLINE int spu__any(__m128i m)   { return _mm_movemask_epi8(m) != 0; }
SPU_FORCEINLINE __m128i spu__blend(__m128i m, __m128i t, __m128i f) {   /* m ? t : f (m all-ones/zero per byte) */
#  if defined(__SSE4_1__)
    return _mm_blendv_epi8(f, t, m);
#  else
    return _mm_or_si128(_mm_and_si128(m, t), _mm_andnot_si128(m, f));
#  endif
}
/* The out-of-line fallback of a fast path: the reference, taking and
 * returning __m128i in xmm registers. On Win64 a u128 argument is passed by
 * reference to a caller-made stack copy (and a u128 return through a hidden
 * pointer): every lifted function with a float op then had those copies --
 * escaping local aggregates, hence a /GS stack cookie check on every call of
 * it -- although the fallback almost never runs. __vectorcall passes and
 * returns __m128i in xmm0-5. Define SPU_HELPERS_SLOW_HOOK(name) to count
 * fallbacks (name is a string). */
#  ifndef SPU_HELPERS_SLOW_HOOK
#    define SPU_HELPERS_SLOW_HOOK(name) ((void)0)
#  endif
#  if defined(_MSC_VER)
#    define SPU_VECTORCALL __vectorcall
#  else
#    define SPU_VECTORCALL
#  endif
/* SPU__SLOW2/3 are the fallbacks of the fa/fs/fm/fma/fms/fnms fast paths:
 * with AVX2+FMA3 the exact vector form of the reference, spu_<op>_vx. */
#  if defined(__AVX2__) && defined(__FMA__)
#    define SPU__SLOW2(name) SPU_HLP_COLD __m128i SPU_VECTORCALL name##_slow(__m128i a, __m128i b) { SPU_HELPERS_SLOW_HOOK(#name); return name##_vx(a, b); }
#    define SPU__SLOW3(name) SPU_HLP_COLD __m128i SPU_VECTORCALL name##_slow(__m128i a, __m128i b, __m128i c) { SPU_HELPERS_SLOW_HOOK(#name); return name##_vx(a, b, c); }
#  else
#    define SPU__SLOW2(name) SPU_HLP_COLD __m128i SPU_VECTORCALL name##_slow(__m128i a, __m128i b) { SPU_HELPERS_SLOW_HOOK(#name); return spu__v(name##_ref(spu__u(a), spu__u(b))); }
#    define SPU__SLOW3(name) SPU_HLP_COLD __m128i SPU_VECTORCALL name##_slow(__m128i a, __m128i b, __m128i c) { SPU_HELPERS_SLOW_HOOK(#name); return spu__v(name##_ref(spu__u(a), spu__u(b), spu__u(c))); }
#  endif
#  define SPU__SLOWI(name) SPU_HLP_COLD __m128i SPU_VECTORCALL name##_slow(__m128i a, int i) { SPU_HELPERS_SLOW_HOOK(#name); return spu__v(name##_ref(spu__u(a), i)); }
#endif

/* ---- register-cached lifted code (spu_lifter.py --reg-cache) ----
 * SPU registers held in C locals (spu_reg), converted to/from u128 at each
 * helper call (a memcpy: no instruction). A vector type, not the union: a
 * union local read both whole and by lane is promoted to an i128 by clang and
 * lives in general-purpose register pairs. SPU_RW0/SPU_RH0: the preferred
 * word / halfword (word lane 0, its low half -- as _u32[0] / _u16[0]). */
#if SPU_SIMD_X86
typedef __m128i spu_reg;
#  define SPU_RV(x)  spu__v(x)
#  define SPU_RU(x)  spu__u(x)
#  define SPU_RW0(x) ((uint32_t)_mm_cvtsi128_si32(x))
#  define SPU_RH0(x) ((uint16_t)_mm_cvtsi128_si32(x))
#else
typedef u128 spu_reg;
#  define SPU_RV(x)  (x)
#  define SPU_RU(x)  (x)
#  define SPU_RW0(x) ((x)._u32[0])
#  define SPU_RH0(x) ((x)._u16[0])
#endif

/* Local-store access of register-cached lifted code. spu_ls_read128/write128
 * (spu_context.h) test three diagnostic globals and two context fields on
 * EVERY access, and since the access itself goes through a byte pointer into
 * the context, every store forces those tests -- and ctx->ls -- to be read
 * again. Cached code folds them into ONE gate, spu_ls_gate, that it reads with
 * ctx->ls at each function entry and after each nested call or DMA command
 * (the places image_id / policy_mode can change under it, spu_lifter.py). The
 * gate is nonzero whenever any of those probes could fire for this context
 * (SPU_LS_LOWREAD, SPU_LS_WATCH, SPU_SMC_WATCH, the image-2 policy-module WWS
 * probes), and then every access takes the full spu_ls_read128/write128 path
 * out of line. The address, the bytes, the pc (ctx->pc, kept current as
 * before) and the lr (ctx->gpr[0], which cached code writes through) each
 * diagnostic reports are what it saw before. Other registers are NOT: ctx->gpr
 * is exact only at the sync points (spu_lifter.py), so the r1..r4 that the
 * SPU_LS_LOWREAD probe prints are the values of the last exit/call/channel
 * op. Gates still unread (-1) are read first, with the env
 * reads the probes make on first use. No __restrict: local store usually IS
 * the context (ctx->ls == ctx->ls_store), so ls and ctx alias -- what an LS
 * store can no longer clobber is the registers, which are now locals. */
SPU_FORCEINLINE u128 spu_ls_load_be(const uint8_t* p) {     /* big-endian LS -> native lanes */
#if SPU_SIMD_X86 && defined(__SSSE3__)
    const __m128i bswap = _mm_setr_epi8(3, 2, 1, 0, 7, 6, 5, 4, 11, 10, 9, 8, 15, 14, 13, 12);
    return spu__u(_mm_shuffle_epi8(_mm_loadu_si128((const __m128i*)(const void*)p), bswap));
#else
    u128 v;
    for (int i = 0; i < 4; i++)
        v._u32[i] = ((uint32_t)p[4 * i] << 24) | ((uint32_t)p[4 * i + 1] << 16) |
                    ((uint32_t)p[4 * i + 2] << 8) | (uint32_t)p[4 * i + 3];
    return v;
#endif
}
SPU_FORCEINLINE void spu_ls_store_be(uint8_t* p, u128 val) {
#if SPU_SIMD_X86 && defined(__SSSE3__)
    const __m128i bswap = _mm_setr_epi8(3, 2, 1, 0, 7, 6, 5, 4, 11, 10, 9, 8, 15, 14, 13, 12);
    _mm_storeu_si128((__m128i*)(void*)p, _mm_shuffle_epi8(spu__v(val), bswap));
#else
    for (int i = 0; i < 4; i++) {
        const uint32_t w = val._u32[i];
        p[4 * i] = (uint8_t)(w >> 24); p[4 * i + 1] = (uint8_t)(w >> 16);
        p[4 * i + 2] = (uint8_t)(w >> 8); p[4 * i + 3] = (uint8_t)w;
    }
#endif
}
SPU_HLP_COLD void spu_ls_gate_read(void) {
    if (g_spu_ls_probe < 0)   g_spu_ls_probe  = getenv("SPU_LS_LOWREAD") ? 1 : 0;
    if (g_spu_smc_watch < 0)  g_spu_smc_watch = getenv("SPU_SMC_WATCH") ? 1 : 0;
    if (g_spu_ls_watch_n < 0) { int n; (void)spu_ls_watch_list(&n); }
}
SPU_FORCEINLINE int spu_ls_gate(const spu_context* ctx) {
    if (SPU_HLP_UNLIKELY((g_spu_ls_probe | g_spu_smc_watch | g_spu_ls_watch_n) < 0))
        spu_ls_gate_read();
    return (g_spu_ls_probe != 0) | (g_spu_ls_watch_n != 0) | (g_spu_smc_watch != 0) |
           (ctx->image_id == 2 && ctx->policy_mode);
}
/* The gated path out of line: a call per access site, not the probe sequence
 * inlined at each (that doubled the size of cached code); the quadword in xmm. */
#if SPU_SIMD_X86
SPU_HLP_COLD __m128i SPU_VECTORCALL spu_ls_rd_gated(const spu_context* ctx, uint32_t lsa) {
    return spu__v(spu_ls_read128(ctx, lsa));
}
SPU_HLP_COLD void SPU_VECTORCALL spu_ls_wr_gated(spu_context* ctx, uint32_t lsa, __m128i v) {
    spu_ls_write128(ctx, lsa, spu__u(v));
}
#  define SPU__LS_RD_GATED(ctx, lsa)    spu__u(spu_ls_rd_gated((ctx), (lsa)))
#  define SPU__LS_WR_GATED(ctx, lsa, v) spu_ls_wr_gated((ctx), (lsa), spu__v(v))
#else
SPU_HLP_COLD u128 spu_ls_rd_gated(const spu_context* ctx, uint32_t lsa) { return spu_ls_read128(ctx, lsa); }
SPU_HLP_COLD void spu_ls_wr_gated(spu_context* ctx, uint32_t lsa, u128 v) { spu_ls_write128(ctx, lsa, v); }
#  define SPU__LS_RD_GATED(ctx, lsa)    spu_ls_rd_gated((ctx), (lsa))
#  define SPU__LS_WR_GATED(ctx, lsa, v) spu_ls_wr_gated((ctx), (lsa), (v))
#endif
/* = spu_ls_read128(ctx, lsa) / spu_ls_write128(ctx, lsa, val), given
 * ls == ctx->ls and gate == spu_ls_gate(ctx) */
SPU_FORCEINLINE u128 spu_ls_rd(const spu_context* ctx, const uint8_t* ls, int gate, uint32_t lsa) {
    if (SPU_HLP_UNLIKELY(gate)) return SPU__LS_RD_GATED(ctx, lsa);
    return spu_ls_load_be(ls + (lsa & (SPU_LS_MASK & ~0xFu)));
}
SPU_FORCEINLINE void spu_ls_wr(spu_context* ctx, uint8_t* ls, int gate, uint32_t lsa, u128 val) {
    if (SPU_HLP_UNLIKELY(gate)) { SPU__LS_WR_GATED(ctx, lsa, val); return; }
    spu_ls_store_be(ls + (lsa & (SPU_LS_MASK & ~0xFu)), val);
}

#ifdef _MSC_VER
#include <intrin.h>
static inline int spu_clz32(uint32_t x) {
    unsigned long idx;
    if (!x) return 32;
    _BitScanReverse(&idx, x);
    return 31 - (int)idx;
}
#else
static inline int spu_clz32(uint32_t x) { return x ? __builtin_clz(x) : 32; }
#endif

/* Architectural SPU barrier -- the lifted `sync`/`dsync`/`syncc` emission.
 * SPU ISA v1.2 §13 (+ the per-instruction pages): order all earlier LS and
 * channel accesses before later ones; LS must be consistent "if it were\n * observed by another entity" (Table 13-6 is exactly this runtime's
 * host-thread producer -> SPU consumer handoff). A no-op is neither a
 * compiler nor a CPU barrier -- MSVC at /O2 may reorder plain LS accesses
 * across an empty statement (the PPU twin of this bug is LESSONS #11d). A
 * full fence: the locked exchange forces total order and is opaque to the
 * optimizer. */
#ifdef _MSC_VER
static inline void spu_arch_fence(void) { long spu_fence_tmp = 0; _InterlockedExchange(&spu_fence_tmp, 1); }
#else
static inline void spu_arch_fence(void) { __atomic_thread_fence(__ATOMIC_SEQ_CST); }
#endif

/* SPU byte position -> our _u8 index.
 * Our u128 is HOST-NATIVE little-endian (_u32[i]=SPU word i as a value via
 * spu_ls_read128's big-endian load), so within each 4-byte word the _u8[]
 * bytes are reversed vs SPU big-endian byte order. Any op defined in terms of
 * SPU *byte positions* (quadword byte rotates/shifts, gen-controls, shuffle
 * insertion) must map SPU byte P to our index W(P). Word-aligned operations
 * are unaffected (W is identity modulo the within-word reversal). */
#define SPU_W(P) (((P) & ~3) | (3 - ((P) & 3)))

/* ---- constructors ---- */
static inline u128 spu_splat_u32(uint32_t v) {
    u128 r; r._u32[0]=v; r._u32[1]=v; r._u32[2]=v; r._u32[3]=v; return r;
}
/* Link register value for brsl/bisl/bisled: the SPU writes the return address
 * into the PREFERRED word (word 0) and ZEROS the other three slots (matches
 * RPCS3 v128::from32r, SPUInterpreter.cpp BRSL). Splatting it (the old bug)
 * corrupts any code that saves/reloads/operates on the full 128-bit link. */
/* An SPU instruction the lifter could not translate. It emits a bare comment,
 * so an unsupported opcode on a live path silently does NOTHING and the guest
 * computes garbage from there on -- which surfaces much later as a wild DMA or
 * atomic address with no hint of where it came from. Most of these are data
 * embedded in .text that never executes; this fires only if one actually runs.
 * One line per site. */
static inline void spu_unsupported(uint32_t pc, const char* mnemonic)
{
    static int warned;
    if (warned < 64) {
        warned++;
        fprintf(stderr, "[spu] UNSUPPORTED %s at LS 0x%05X -- executed, "
                        "result is wrong from here\n", mnemonic, pc);
        fflush(stderr);
    }
}

static inline u128 spu_link(uint32_t addr) {
    u128 r; r._u32[0]=addr; r._u32[1]=0; r._u32[2]=0; r._u32[3]=0; return r;
}
/* Preferred-slot scalar: value in word 0, remaining slots ZERO. CBEA's scalar
 * channel convention -- rchcnt returns the count this way (RPCS3 measured
 * {1,0,0,0} where the old splat gave {1,1,1,1}). Same bug class as spu_link. */
static inline u128 spu_pref_u32(uint32_t v) {
    u128 r; r._u32[0]=v; r._u32[1]=0; r._u32[2]=0; r._u32[3]=0; return r;
}
static inline u128 spu_splat_u16(uint16_t v) {
    u128 r; for (int i=0;i<8;i++) r._u16[i]=v; return r;
}
static inline u128 spu_splat_u8(uint8_t v) {
    u128 r; for (int i=0;i<16;i++) r._u8[i]=v; return r;
}
static inline u128 spu_zero(void) { u128 r; memset(&r,0,sizeof r); return r; }

/* ---- integer arithmetic (SIMD) ---- */
static inline u128 spu_a(u128 a, u128 b)  { u128 r; for(int i=0;i<4;i++) r._u32[i]=a._u32[i]+b._u32[i]; return r; }
static inline u128 spu_sf(u128 a, u128 b) { u128 r; for(int i=0;i<4;i++) r._u32[i]=b._u32[i]-a._u32[i]; return r; }
static inline u128 spu_ah(u128 a, u128 b) { u128 r; for(int i=0;i<8;i++) r._u16[i]=a._u16[i]+b._u16[i]; return r; }
static inline u128 spu_sfh(u128 a, u128 b){ u128 r; for(int i=0;i<8;i++) r._u16[i]=b._u16[i]-a._u16[i]; return r; }
static inline u128 spu_ai(u128 a, int32_t imm) { u128 r; for(int i=0;i<4;i++) r._u32[i]=a._u32[i]+(uint32_t)imm; return r; }
static inline u128 spu_ahi(u128 a, int32_t imm){ u128 r; for(int i=0;i<8;i++) r._u16[i]=a._u16[i]+(uint16_t)imm; return r; }
static inline u128 spu_sfi(u128 a, int32_t imm) { u128 r; for(int i=0;i<4;i++) r._u32[i]=(uint32_t)imm-a._u32[i]; return r; }
static inline u128 spu_sfhi(u128 a, int32_t imm){ u128 r; for(int i=0;i<8;i++) r._u16[i]=(uint16_t)imm-a._u16[i]; return r; }

/* ---- multiply (low halfword of each word × ... -> 32-bit, per SPU mpy) ----
 * Sub-lane indexing assumes a little-endian host (matches the recompiler's
 * target). The "low halfword of word i" in SPU BE semantics is _s16[2i] on
 * an LE host (NOT _s16[2i+1], which would be correct on a BE host). */
static inline u128 spu_mpy_ref(u128 a, u128 b)  { u128 r; for(int i=0;i<4;i++) r._s32[i]=(int32_t)a._s16[i*2]*(int32_t)b._s16[i*2]; return r; }
/* mpya: 16x16 signed multiply of low halves + add rc (per word, RRR form). */
static inline u128 spu_mpya_ref(u128 a, u128 b, u128 c) { u128 r; for(int i=0;i<4;i++) r._s32[i]=(int32_t)a._s16[i*2]*(int32_t)b._s16[i*2]+c._s32[i]; return r; }
/* sfx: extended subtract rb-ra-1+carry; carry-in = low bit of old rt (RT is 3rd src). */
static inline u128 spu_sfx(u128 a, u128 b, u128 t) { u128 r; for(int i=0;i<4;i++) r._u32[i]=b._u32[i]+~a._u32[i]+(t._u32[i]&1u); return r; }
/* ---- SPU single precision is NOT IEEE (SPU ISA v1.2, "Floating-Point
 * Operations"): there is no infinity or NaN -- exponent 255 is an ordinary
 * exponent (extended range, magnitudes up to 0x7FFFFFFF ~ 6.8e38); denormal
 * operands are zero; results too large saturate to +-0x7FFFFFFF, too small
 * become +0; rounding truncates. The helpers computed in host IEEE floats, so
 * every exponent-255 value -- 0x7FFFFFFF is SPU code's FLT_MAX, the "no hit
 * yet" / bounding-box sentinel, and frest(0) -- was a NaN: every compare
 * against it false, every product with it NaN. A ray or BVH query that starts
 * with t_min = 0x7FFFFFFF and keeps a hit when fcgt(t_min, t) can then never
 * register one (inFamous 2: the player sank through the pier, which had no
 * collision). Compares now order SPU values exactly (sign-magnitude on the
 * bits, denormals as zero); arithmetic keeps the host fast path for normal
 * operands and normal results and redoes any lane that touches exponent 255
 * or the denormal range in double with SPU rounding and saturation (an IEEE FLT_MAX result too: under a round-toward-zero MXCSR,
 * SPU_FPMODE=rz, that is what an overflow rounds to). The
 * 1-ulp round-to-nearest vs truncation difference of the fast path stays. */
static inline int spu__fxs(uint32_t b) {            /* exponent 255 or denormal */
    const uint32_t e = (b >> 23) & 0xFFu;
    return e == 0xFFu || (e == 0 && (b & 0x7FFFFFu));
}
static inline double spu__p2(int k) {              /* 2^k for k in [-1022, 1023], from bits */
    const uint64_t u = (uint64_t)(k + 1023) << 52; double d; memcpy(&d, &u, 8); return d;
}
static inline double spu__fx2d(uint32_t b) {        /* SPU single -> exact double (bits, no libcall) */
    const uint32_t e = (b >> 23) & 0xFFu;
    uint64_t u = (uint64_t)(b >> 31) << 63;          /* e == 0: signed zero */
    if (e) u |= ((uint64_t)(e + 896u) << 52) | ((uint64_t)(b & 0x7FFFFFu) << 29);
    double d; memcpy(&d, &u, 8); return d;
}
static inline uint32_t spu__d2fx(double d) {        /* double -> SPU single: truncate, saturate, flush */
    uint64_t u; memcpy(&u, &d, 8);
    const uint32_t s = (uint32_t)(u >> 63) << 31;
    const int de = (int)((u >> 52) & 0x7FFu);
    if (de == 0) return 0;
    if (de == 0x7FF) return s | 0x7FFFFFFFu;        /* cannot arise from SPU operands; saturate */
    const int e = de - 1023 + 127;
    if (e <= 0) return 0;
    if (e > 255) return s | 0x7FFFFFFFu;
    return s | ((uint32_t)e << 23) | (uint32_t)((u >> 29) & 0x7FFFFFu);
}

static inline uint32_t spu__d2fx2(double u, double v) {   /* trunc(u+v) exactly */
    const double s = u + v, bb = s - u, err = (u - (s - bb)) + (v - bb);
    uint32_t r = spu__d2fx(s);
    if (err != 0.0 && (r & 0x7FFFFFFFu) && fabs(s) <= 0x1.fffffep+128 /* (2^24-1)*2^105 */ && ((err < 0.0) != (s < 0.0))) {
        uint64_t ub; memcpy(&ub, &s, 8);
        if ((ub & 0x1FFFFFFFull) == 0) { r -= 1; if (!(r & 0x7F800000u)) r = 0; }
    }
    return r;
}
static inline int32_t spu__fxkey(uint32_t b) {      /* total order of SPU values; -0 == +0 == denormals */
    uint32_t m = b & 0x7FFFFFFFu;
    if (!(m >> 23)) m = 0;
    return (b >> 31) ? -(int32_t)m : (int32_t)m;
}
static inline uint32_t spu__fxmag(uint32_t b) { const uint32_t m = b & 0x7FFFFFFFu; return (m >> 23) ? m : 0; }
/* FI decodes the base and step fields produced by the hardware estimate
 * instructions; its second operand is not an ordinary reciprocal float. */
SPU_REF u128 spu_fi_ref(u128 a, u128 b) {
    u128 r;
    for (int i = 0; i < 4; i++) {
        uint32_t rb = b._u32[i];
        uint32_t ra = a._u32[i];
        uint32_t exp = (rb >> 23) & 0xFFu;
        uint32_t base_bits = rb & 0xFFFFFC00u;
        double base = spu__fx2d(base_bits);           /* exponent 255 is a number (frest of 0) */
        uint32_t step_frac = rb & 0x3FFu;
        double step = (double)step_frac * spu__p2((int)exp - 127 - 13);
        if (base < 0.0) step = -step;
        double y = (double)(ra & 0x7FFFFu) * 0x1p-19;
        r._u32[i] = spu__d2fx(base - step * y);
    }
    return r;
}
#if SPU_SIMD_X86
SPU_FORCEINLINE __m128i spu__mullo32(__m128i a, __m128i b) {
#  if defined(__SSE4_1__)
    return _mm_mullo_epi32(a, b);
#  else
    const __m128i ev = _mm_mul_epu32(a, b), od = _mm_mul_epu32(_mm_srli_epi64(a, 32), _mm_srli_epi64(b, 32));
    return _mm_unpacklo_epi32(_mm_shuffle_epi32(ev, _MM_SHUFFLE(0, 0, 2, 0)), _mm_shuffle_epi32(od, _MM_SHUFFLE(0, 0, 2, 0)));
#  endif
}
/* The same value in integers, all lanes at once. With E = rb's exponent,
 * H = 0x2000 | rb[22:10], sf = rb[9:0], Y = ra[18:0], the reference computes
 * (exactly, in double) +-v * 2^(E-159) with v = H*2^19 - sf*Y, and truncates
 * it. v lies in (2^32 - 2^29, 2^33), so the top 24 bits of v are those of
 * w = floor(v / 256) = H*2^11 - ceil(sf*Y / 256) -- shifted right once more
 * when v >= 2^32 (w >= 2^24), which also bumps the result exponent from E-1
 * to E. A biased exponent below 1 (E == 0, or E == 1 without the bump) is +0. */
SPU_FORCEINLINE u128 spu_fi(u128 a, u128 b) {
    const __m128i A = spu__v(a), B = spu__v(b);
    const __m128i E  = _mm_and_si128(_mm_srli_epi32(B, 23), spu__k(0xFFu));
    const __m128i H  = _mm_or_si128(_mm_and_si128(_mm_srli_epi32(B, 10), spu__k(0x1FFFu)), spu__k(0x2000u));
    const __m128i P  = spu__mullo32(_mm_and_si128(B, spu__k(0x3FFu)), _mm_and_si128(A, spu__k(0x7FFFFu)));
    const __m128i w  = _mm_sub_epi32(_mm_slli_epi32(H, 11), _mm_srli_epi32(_mm_add_epi32(P, spu__k(255u)), 8));
    const __m128i hi = _mm_cmpgt_epi32(w, spu__k(0x00FFFFFFu));              /* v >= 2^32: all-ones */
    const __m128i t  = spu__blend(hi, _mm_add_epi32(_mm_srli_epi32(w, 1), spu__k(0x00800000u)), w);
    const __m128i mag = _mm_add_epi32(_mm_slli_epi32(_mm_sub_epi32(E, spu__k(2u)), 23), t);
    const __m128i be = _mm_sub_epi32(E, _mm_add_epi32(hi, spu__k(1u)));     /* E-1, or E when bumped */
    const __m128i zero = _mm_cmplt_epi32(be, spu__k(1u));
    return spu__u(_mm_andnot_si128(zero, _mm_or_si128(mag, _mm_and_si128(B, spu__k(0x80000000u)))));
}
#else
static inline u128 spu_fi(u128 a, u128 b) { return spu_fi_ref(a, b); }
#endif
static inline u128 spu_mpyu_ref(u128 a, u128 b) { u128 r; for(int i=0;i<4;i++) r._u32[i]=(uint32_t)a._u16[i*2]*(uint32_t)b._u16[i*2]; return r; }
static inline u128 spu_mpyi_ref(u128 a, int32_t imm) { u128 r; for(int i=0;i<4;i++) r._s32[i]=(int32_t)a._s16[i*2]*(int16_t)imm; return r; }

/* ---- bitwise logic (whole 128 bits) ---- */
static inline u128 spu_and(u128 a, u128 b) { u128 r; r._u64[0]=a._u64[0]&b._u64[0]; r._u64[1]=a._u64[1]&b._u64[1]; return r; }
static inline u128 spu_or(u128 a, u128 b)  { u128 r; r._u64[0]=a._u64[0]|b._u64[0]; r._u64[1]=a._u64[1]|b._u64[1]; return r; }
static inline u128 spu_xor(u128 a, u128 b) { u128 r; r._u64[0]=a._u64[0]^b._u64[0]; r._u64[1]=a._u64[1]^b._u64[1]; return r; }
static inline u128 spu_nand(u128 a, u128 b){ u128 r; r._u64[0]=~(a._u64[0]&b._u64[0]); r._u64[1]=~(a._u64[1]&b._u64[1]); return r; }
static inline u128 spu_nor(u128 a, u128 b) { u128 r; r._u64[0]=~(a._u64[0]|b._u64[0]); r._u64[1]=~(a._u64[1]|b._u64[1]); return r; }
static inline u128 spu_andc(u128 a, u128 b){ u128 r; r._u64[0]=a._u64[0]&~b._u64[0]; r._u64[1]=a._u64[1]&~b._u64[1]; return r; }
static inline u128 spu_orc(u128 a, u128 b) { u128 r; r._u64[0]=a._u64[0]|~b._u64[0]; r._u64[1]=a._u64[1]|~b._u64[1]; return r; }
static inline u128 spu_andi(u128 a, int32_t imm){ u128 r; for(int i=0;i<4;i++) r._u32[i]=a._u32[i]&(uint32_t)imm; return r; }
static inline u128 spu_ori(u128 a, int32_t imm) { u128 r; for(int i=0;i<4;i++) r._u32[i]=a._u32[i]|(uint32_t)imm; return r; }
static inline u128 spu_xori(u128 a, int32_t imm){ u128 r; for(int i=0;i<4;i++) r._u32[i]=a._u32[i]^(uint32_t)imm; return r; }

/* ---- count leading zeros / population count per byte ---- */
static inline u128 spu_clz_ref(u128 a)  { u128 r; for(int i=0;i<4;i++) r._u32[i]=(uint32_t)spu_clz32(a._u32[i]); return r; }
static inline u128 spu_cntb_ref(u128 a) { u128 r; for(int i=0;i<16;i++){ uint8_t v=a._u8[i],c=0; while(v){c+=v&1;v>>=1;} r._u8[i]=c; } return r; }
#if SPU_SIMD_X86
/* clz: y = x & ~(x >> 1) keeps x's leading one and clears the bit below it,
 * so y < 1.5 * 2^msb and no rounding of y to float can reach 2^(msb+1): the
 * float's biased exponent is 127 + msb in every rounding mode. y = 0 gives 0
 * (clz 32 after the clamp); x >= 2^31 converts as a negative int, clz 0. */
#  if SPU__AVX512
SPU_FORCEINLINE u128 spu_clz(u128 a) { return spu__u(_mm_lzcnt_epi32(spu__v(a))); }   /* vplzcntd: 32 for 0 */
#  else
SPU_FORCEINLINE u128 spu_clz(u128 a) {
    const __m128i X = spu__v(a);
    const __m128i y = _mm_andnot_si128(_mm_srli_epi32(X, 1), X);
    const __m128i e = _mm_srli_epi32(spu__i(_mm_cvtepi32_ps(y)), 23);
    __m128i c = _mm_sub_epi32(spu__k(158u), e);
#  if defined(__SSE4_1__)
    c = _mm_min_epu32(c, spu__k(32u));
#  else
    c = spu__blend(_mm_cmpgt_epi32(c, spu__k(32u)), spu__k(32u), c);
#  endif
    return spu__u(_mm_andnot_si128(_mm_srai_epi32(X, 31), c));
}
#  endif
#else
static inline u128 spu_clz(u128 a) { return spu_clz_ref(a); }
#endif
#if SPU_SIMD_X86 && defined(__SSSE3__)
SPU_FORCEINLINE u128 spu_cntb(u128 a) {            /* per byte: two nibble lookups */
    const __m128i A = spu__v(a), m = _mm_set1_epi8(0x0F);
    const __m128i lut = _mm_setr_epi8(0, 1, 1, 2, 1, 2, 2, 3, 1, 2, 2, 3, 2, 3, 3, 4);
    return spu__u(_mm_add_epi8(_mm_shuffle_epi8(lut, _mm_and_si128(A, m)),
                               _mm_shuffle_epi8(lut, _mm_and_si128(_mm_srli_epi16(A, 4), m))));
}
#else
static inline u128 spu_cntb(u128 a) { return spu_cntb_ref(a); }
#endif

/* ---- compares: all-ones / all-zeros per lane ---- */
static inline u128 spu_ceq(u128 a, u128 b)  { u128 r; for(int i=0;i<4;i++) r._u32[i]=(a._u32[i]==b._u32[i])?0xFFFFFFFFu:0; return r; }
static inline u128 spu_ceqh(u128 a, u128 b) { u128 r; for(int i=0;i<8;i++) r._u16[i]=(a._u16[i]==b._u16[i])?0xFFFFu:0; return r; }
static inline u128 spu_ceqb(u128 a, u128 b) { u128 r; for(int i=0;i<16;i++) r._u8[i]=(a._u8[i]==b._u8[i])?0xFFu:0; return r; }
static inline u128 spu_cgt(u128 a, u128 b)  { u128 r; for(int i=0;i<4;i++) r._u32[i]=(a._s32[i]>b._s32[i])?0xFFFFFFFFu:0; return r; }
static inline u128 spu_cgth(u128 a, u128 b) { u128 r; for(int i=0;i<8;i++) r._u16[i]=(a._s16[i]>b._s16[i])?0xFFFFu:0; return r; }
static inline u128 spu_cgtb(u128 a, u128 b) { u128 r; for(int i=0;i<16;i++) r._u8[i]=(a._s8[i]>b._s8[i])?0xFFu:0; return r; }
static inline u128 spu_clgt(u128 a, u128 b) { u128 r; for(int i=0;i<4;i++) r._u32[i]=(a._u32[i]>b._u32[i])?0xFFFFFFFFu:0; return r; }
static inline u128 spu_clgth(u128 a, u128 b){ u128 r; for(int i=0;i<8;i++) r._u16[i]=(a._u16[i]>b._u16[i])?0xFFFFu:0; return r; }
static inline u128 spu_clgtb(u128 a, u128 b){ u128 r; for(int i=0;i<16;i++) r._u8[i]=(a._u8[i]>b._u8[i])?0xFFu:0; return r; }
static inline u128 spu_ceqi(u128 a, int32_t imm) { u128 r; for(int i=0;i<4;i++) r._u32[i]=(a._s32[i]==imm)?0xFFFFFFFFu:0; return r; }
static inline u128 spu_cgti(u128 a, int32_t imm) { u128 r; for(int i=0;i<4;i++) r._u32[i]=(a._s32[i]>imm)?0xFFFFFFFFu:0; return r; }
static inline u128 spu_clgti(u128 a, int32_t imm){ u128 r; for(int i=0;i<4;i++) r._u32[i]=(a._u32[i]>(uint32_t)imm)?0xFFFFFFFFu:0; return r; }

/* ---- select / shuffle ---- */
static inline u128 spu_selb_ref(u128 a, u128 b, u128 c) {
    u128 r;
    r._u64[0]=(a._u64[0]&~c._u64[0])|(b._u64[0]&c._u64[0]);
    r._u64[1]=(a._u64[1]&~c._u64[1])|(b._u64[1]&c._u64[1]);
    return r;
}
#if SPU_SIMD_X86
SPU_FORCEINLINE u128 spu_selb(u128 a, u128 b, u128 c) {
    const __m128i C = spu__v(c);
    return spu__u(_mm_or_si128(_mm_andnot_si128(C, spu__v(a)), _mm_and_si128(C, spu__v(b))));
}
#else
static inline u128 spu_selb(u128 a, u128 b, u128 c) { return spu_selb_ref(a, b, c); }
#endif
/* shufb special selectors per Cell BE ISA:
 *   sel & 0xE0 == 0xE0 -> 0x80
 *   sel & 0xC0 == 0xC0 -> 0xFF
 *   sel & 0xC0 == 0x80 -> 0x00
 *   otherwise           -> concat{a,b}[sel & 0x1F]
 * The byte loop is the reference (tests/test_spu_shufb.c and
 * test_spu_helpers_simd.c check the pshufb version against it). */
SPU_REF u128 spu_shufb_ref(u128 a, u128 b, u128 c) {
    /* shufb is defined on SPU byte positions. Our u128 is host-native LE, so SPU
     * byte P lives at _u8[SPU_W(P)]; map every access (the concat source, the
     * control, and the result) through SPU_W so a control supplied as an immediate
     * (ila/il) or an LS-loaded constant -- already in true SPU byte order -- is
     * interpreted correctly. The cbd/chd/cwd/cdd generators below produce true
     * SPU-byte-order selectors to match. */
    uint8_t cat[32];
    for (int j=0;j<16;j++) cat[j]    = a._u8[SPU_W(j)];   /* concat SPU byte j  = a SPU byte j */
    for (int j=0;j<16;j++) cat[16+j] = b._u8[SPU_W(j)];   /* concat SPU byte 16+j = b SPU byte j */
    u128 r;
    for (int t=0;t<16;t++) {                              /* result SPU byte t */
        uint8_t s = c._u8[SPU_W(t)];                      /* control SPU byte t */
        uint8_t v;
        if      ((s & 0xE0)==0xE0) v=0x80;
        else if ((s & 0xC0)==0xC0) v=0xFF;
        else if ((s & 0xC0)==0x80) v=0x00;
        else                       v=cat[s & 0x1F];       /* concat SPU byte (s & 0x1F) */
        r._u8[SPU_W(t)] = v;
    }
    return r;
}
#if SPU_SIMD_X86 && defined(__SSSE3__)
/* No byte swapping: result SPU byte t lives at host byte h = t^3 (SPU_W), and
 * so does its control byte, so the control is already in host order. Its
 * selector s picks SPU byte s&15 of a or b -- host byte (s&15)^3, i.e. pshufb
 * index s^3, whose bit 7 (kept) zeroes every special selector -- from b when
 * s&0x10 (moved to bit 7 for blendv). The special classes then OR in their
 * constant by the selector's high nibble: 8..B -> 0x00, C..D -> 0xFF,
 * E..F -> 0x80. */
SPU_FORCEINLINE u128 spu_shufb(u128 a, u128 b, u128 c) {
    const __m128i A = spu__v(a), B = spu__v(b), C = spu__v(c);
    const __m128i idx = _mm_xor_si128(C, _mm_set1_epi8(3));
    const __m128i ra = _mm_shuffle_epi8(A, idx), rb = _mm_shuffle_epi8(B, idx);
    const __m128i fromb = _mm_slli_epi16(C, 3);             /* bit 4 -> bit 7 of each byte */
    const __m128i special = _mm_setr_epi8(0,0,0,0, 0,0,0,0, 0,0,0,0, (char)0xFF,(char)0xFF, (char)0x80,(char)0x80);
    const __m128i sp = _mm_shuffle_epi8(special, _mm_and_si128(_mm_srli_epi16(C, 4), _mm_set1_epi8(0x0F)));
#  if defined(__SSE4_1__)
    const __m128i r = _mm_blendv_epi8(ra, rb, fromb);
#  else
    const __m128i mb = _mm_cmpgt_epi8(_mm_setzero_si128(), fromb);
    const __m128i r = _mm_or_si128(_mm_andnot_si128(mb, ra), _mm_and_si128(mb, rb));
#  endif
    return spu__u(_mm_or_si128(r, sp));
}
#else
static inline u128 spu_shufb(u128 a, u128 b, u128 c) { return spu_shufb_ref(a, b, c); }
#endif
/* shufb whose control the lifter expects to be the constant k0..k3 (SPU
 * words): a constant-pool quadword the code loads with lqr/lqa (the value the
 * lifted image holds there), or one computed from those and immediates
 * (spu_lifter.py --reg-cache, _rc_shufb_consts). Loaded controls are opaque to
 * the compiler, so each spu_shufb is two pshufb, a blend and the
 * special-selector OR, plus the control's own preparation; with the literal
 * the compiler folds the shuffle to what it is -- a splat or a word interleave
 * is one pshufd/shufps/unpck. The literal is used only when the control
 * register holds exactly that value (one compare per value of the register,
 * shared by all its uses); any other value takes the generic shufb out of
 * line. Exact for every control value. A miss is meant to be rare (it means
 * local store no longer holds the lifted image's bytes there) and costs more
 * than the plain spu_shufb: with every guard of plug_00821000's hot loop
 * missing that loop runs ~25% slower than with spu_shufb. Misses reach
 * SPU_HELPERS_SLOW_HOOK("shufb_k"), and show as spu_shufb_any in a profile. */
#if SPU_SIMD_X86
SPU_HLP_COLD __m128i SPU_VECTORCALL spu_shufb_any(__m128i a, __m128i b, __m128i c) {
    SPU_HELPERS_SLOW_HOOK("shufb_k");
    return spu__v(spu_shufb(spu__u(a), spu__u(b), spu__u(c)));
}
SPU_FORCEINLINE u128 spu_shufb_k(u128 a, u128 b, u128 c, uint32_t k0, uint32_t k1, uint32_t k2, uint32_t k3) {
    const __m128i K = _mm_setr_epi32((int)k0, (int)k1, (int)k2, (int)k3);
    if (SPU_HLP_UNLIKELY(_mm_movemask_epi8(_mm_cmpeq_epi8(spu__v(c), K)) != 0xFFFF))
        return spu__u(spu_shufb_any(spu__v(a), spu__v(b), spu__v(c)));
    return spu_shufb(a, b, spu__u(K));
}
#else
static inline u128 spu_shufb_k(u128 a, u128 b, u128 c, uint32_t k0, uint32_t k1, uint32_t k2, uint32_t k3) {
    (void)k0; (void)k1; (void)k2; (void)k3;
    return spu_shufb(a, b, c);
}
#endif

/* ---- shift / rotate immediate (word lanes) ---- */
static inline u128 spu_shli(u128 a, int sh)  { u128 r; sh&=0x3F; for(int i=0;i<4;i++) r._u32[i]=(sh>31)?0:(a._u32[i]<<sh); return r; }
static inline u128 spu_shlhi(u128 a, int sh) { u128 r; sh&=0x1F; for(int i=0;i<8;i++) r._u16[i]=(sh>15)?0:(uint16_t)(a._u16[i]<<sh); return r; }
#if SPU__AVX512
SPU_FORCEINLINE u128 spu_roti(u128 a, int sh) { return spu__u(_mm_rolv_epi32(spu__v(a), _mm_set1_epi32(sh))); }   /* vprold: sh & 31 */
#else
static inline u128 spu_roti(u128 a, int sh)  { u128 r; sh&=31; for(int i=0;i<4;i++) r._u32[i]= sh ? ((a._u32[i]<<sh)|(a._u32[i]>>(32-sh))) : a._u32[i]; return r; }
#endif
static inline u128 spu_rothi(u128 a, int sh) { u128 r; sh&=15; for(int i=0;i<8;i++) r._u16[i]=(uint16_t)((a._u16[i]<<sh)|(a._u16[i]>>(16-sh))); return r; }
static inline u128 spu_rotmi(u128 a, int i7)  { u128 r; int sh=(0-i7)&0x3F; for(int i=0;i<4;i++) r._u32[i]=(sh>31)?0:(a._u32[i]>>sh); return r; }
static inline u128 spu_rotmai(u128 a, int i7) { u128 r; int sh=(0-i7)&0x3F; for(int i=0;i<4;i++) r._s32[i]=(sh>31)?(a._s32[i]>>31):(a._s32[i]>>sh); return r; }
static inline u128 spu_rotmhi(u128 a, int i7) { u128 r; int sh=(0-i7)&0x1F; for(int i=0;i<8;i++) r._u16[i]=(sh>15)?0:(uint16_t)(a._u16[i]>>sh); return r; }
static inline u128 spu_shlqbyi_ref(u128 a, int sh) { u128 r=spu_zero(); sh&=0x1F; for(int i=0;i<16;i++){ int s=i+sh; if(s<16) r._u8[SPU_W(i)]=a._u8[SPU_W(s)]; } return r; }
static inline u128 spu_rotqbyi_ref(u128 a, int sh) { u128 r; sh&=0x0F; for(int i=0;i<16;i++) r._u8[SPU_W(i)]=a._u8[SPU_W((i+sh)&0x0F)]; return r; }
#if SPU_SIMD_X86 && defined(__SSSE3__)
/* Quadword byte rotates/shifts as one pshufb. Host byte h holds SPU byte h^3
 * (spu__iota); the source SPU byte is moved by the count and mapped back with
 * ^3. An index with bit 7 set reads 0: below byte 0 it is negative, past byte
 * 15 the +0x70 bias carries into bit 7. A constant count (the *i forms) folds
 * to a constant control. */
SPU_FORCEINLINE __m128i spu__iota(void) { return _mm_setr_epi8(3,2,1,0, 7,6,5,4, 11,10,9,8, 15,14,13,12); }
SPU_FORCEINLINE u128 spu__rotqby_n(u128 a, int sh) {       /* SPU byte i <- byte (i+sh)&15 */
    const __m128i i = _mm_and_si128(_mm_add_epi8(spu__iota(), _mm_set1_epi8((char)sh)), _mm_set1_epi8(0x0F));
    return spu__u(_mm_shuffle_epi8(spu__v(a), _mm_xor_si128(i, _mm_set1_epi8(3))));
}
SPU_FORCEINLINE u128 spu__shlqby_n(u128 a, int sh) {       /* sh in [0,31]: byte i <- byte i+sh, or 0 */
    const __m128i i = _mm_add_epi8(spu__iota(), _mm_set1_epi8((char)(sh + 0x70)));
    return spu__u(_mm_shuffle_epi8(spu__v(a), _mm_xor_si128(i, _mm_set1_epi8(3))));
}
SPU_FORCEINLINE u128 spu__rotqmby_n(u128 a, int sh) {      /* sh in [0,31]: byte i <- byte i-sh, or 0 */
    const __m128i i = _mm_sub_epi8(spu__iota(), _mm_set1_epi8((char)sh));
    return spu__u(_mm_shuffle_epi8(spu__v(a), _mm_xor_si128(i, _mm_set1_epi8(3))));
}
SPU_FORCEINLINE u128 spu_shlqbyi(u128 a, int sh) { return spu__shlqby_n(a, sh & 0x1F); }
SPU_FORCEINLINE u128 spu_rotqbyi(u128 a, int sh) { return spu__rotqby_n(a, sh & 0x0F); }
/* A count from a register (rotqby, shlqby, rotqmby and their bi forms) goes
 * to a general-purpose register for its mask; built as above it then came
 * back as a broadcast for the add and xor: a move each way between register
 * files and four vector ops per rotate (the lqx/rotqby pair of every unaligned
 * SPU load; 48 of them per iteration of plug_00821000's hot loop). Instead the
 * pshufb control is a table row indexed by the masked count: one load and the
 * pshufb. Row s
 * of spu__qby_rot is the control spu__rotqby_n(a, s) builds; row 31 + d of
 * spu__qby_shf moves SPU byte i + d to byte i (0x80, a zero, outside the
 * quadword): spu__shlqby_n(a, s) is row 31 + s, spu__rotqmby_n(a, s) row 31 - s. */
/* byte i <- byte (i + s) & 15, s = 0..15 */
SPU_ALIGN16 static const uint8_t spu__qby_rot[16][16] = {
    {0x00,0x01,0x02,0x03,0x04,0x05,0x06,0x07,0x08,0x09,0x0A,0x0B,0x0C,0x0D,0x0E,0x0F},
    {0x07,0x00,0x01,0x02,0x0B,0x04,0x05,0x06,0x0F,0x08,0x09,0x0A,0x03,0x0C,0x0D,0x0E},
    {0x06,0x07,0x00,0x01,0x0A,0x0B,0x04,0x05,0x0E,0x0F,0x08,0x09,0x02,0x03,0x0C,0x0D},
    {0x05,0x06,0x07,0x00,0x09,0x0A,0x0B,0x04,0x0D,0x0E,0x0F,0x08,0x01,0x02,0x03,0x0C},
    {0x04,0x05,0x06,0x07,0x08,0x09,0x0A,0x0B,0x0C,0x0D,0x0E,0x0F,0x00,0x01,0x02,0x03},
    {0x0B,0x04,0x05,0x06,0x0F,0x08,0x09,0x0A,0x03,0x0C,0x0D,0x0E,0x07,0x00,0x01,0x02},
    {0x0A,0x0B,0x04,0x05,0x0E,0x0F,0x08,0x09,0x02,0x03,0x0C,0x0D,0x06,0x07,0x00,0x01},
    {0x09,0x0A,0x0B,0x04,0x0D,0x0E,0x0F,0x08,0x01,0x02,0x03,0x0C,0x05,0x06,0x07,0x00},
    {0x08,0x09,0x0A,0x0B,0x0C,0x0D,0x0E,0x0F,0x00,0x01,0x02,0x03,0x04,0x05,0x06,0x07},
    {0x0F,0x08,0x09,0x0A,0x03,0x0C,0x0D,0x0E,0x07,0x00,0x01,0x02,0x0B,0x04,0x05,0x06},
    {0x0E,0x0F,0x08,0x09,0x02,0x03,0x0C,0x0D,0x06,0x07,0x00,0x01,0x0A,0x0B,0x04,0x05},
    {0x0D,0x0E,0x0F,0x08,0x01,0x02,0x03,0x0C,0x05,0x06,0x07,0x00,0x09,0x0A,0x0B,0x04},
    {0x0C,0x0D,0x0E,0x0F,0x00,0x01,0x02,0x03,0x04,0x05,0x06,0x07,0x08,0x09,0x0A,0x0B},
    {0x03,0x0C,0x0D,0x0E,0x07,0x00,0x01,0x02,0x0B,0x04,0x05,0x06,0x0F,0x08,0x09,0x0A},
    {0x02,0x03,0x0C,0x0D,0x06,0x07,0x00,0x01,0x0A,0x0B,0x04,0x05,0x0E,0x0F,0x08,0x09},
    {0x01,0x02,0x03,0x0C,0x05,0x06,0x07,0x00,0x09,0x0A,0x0B,0x04,0x0D,0x0E,0x0F,0x08},
};
/* byte i <- byte i + d or 0, d = -31..31 */
SPU_ALIGN16 static const uint8_t spu__qby_shf[63][16] = {
    {0x80,0x80,0x80,0x80,0x80,0x80,0x80,0x80,0x80,0x80,0x80,0x80,0x80,0x80,0x80,0x80},
    {0x80,0x80,0x80,0x80,0x80,0x80,0x80,0x80,0x80,0x80,0x80,0x80,0x80,0x80,0x80,0x80},
    {0x80,0x80,0x80,0x80,0x80,0x80,0x80,0x80,0x80,0x80,0x80,0x80,0x80,0x80,0x80,0x80},
    {0x80,0x80,0x80,0x80,0x80,0x80,0x80,0x80,0x80,0x80,0x80,0x80,0x80,0x80,0x80,0x80},
    {0x80,0x80,0x80,0x80,0x80,0x80,0x80,0x80,0x80,0x80,0x80,0x80,0x80,0x80,0x80,0x80},
    {0x80,0x80,0x80,0x80,0x80,0x80,0x80,0x80,0x80,0x80,0x80,0x80,0x80,0x80,0x80,0x80},
    {0x80,0x80,0x80,0x80,0x80,0x80,0x80,0x80,0x80,0x80,0x80,0x80,0x80,0x80,0x80,0x80},
    {0x80,0x80,0x80,0x80,0x80,0x80,0x80,0x80,0x80,0x80,0x80,0x80,0x80,0x80,0x80,0x80},
    {0x80,0x80,0x80,0x80,0x80,0x80,0x80,0x80,0x80,0x80,0x80,0x80,0x80,0x80,0x80,0x80},
    {0x80,0x80,0x80,0x80,0x80,0x80,0x80,0x80,0x80,0x80,0x80,0x80,0x80,0x80,0x80,0x80},
    {0x80,0x80,0x80,0x80,0x80,0x80,0x80,0x80,0x80,0x80,0x80,0x80,0x80,0x80,0x80,0x80},
    {0x80,0x80,0x80,0x80,0x80,0x80,0x80,0x80,0x80,0x80,0x80,0x80,0x80,0x80,0x80,0x80},
    {0x80,0x80,0x80,0x80,0x80,0x80,0x80,0x80,0x80,0x80,0x80,0x80,0x80,0x80,0x80,0x80},
    {0x80,0x80,0x80,0x80,0x80,0x80,0x80,0x80,0x80,0x80,0x80,0x80,0x80,0x80,0x80,0x80},
    {0x80,0x80,0x80,0x80,0x80,0x80,0x80,0x80,0x80,0x80,0x80,0x80,0x80,0x80,0x80,0x80},
    {0x80,0x80,0x80,0x80,0x80,0x80,0x80,0x80,0x80,0x80,0x80,0x80,0x80,0x80,0x80,0x80},
    {0x80,0x80,0x80,0x80,0x80,0x80,0x80,0x80,0x80,0x80,0x80,0x80,0x03,0x80,0x80,0x80},
    {0x80,0x80,0x80,0x80,0x80,0x80,0x80,0x80,0x80,0x80,0x80,0x80,0x02,0x03,0x80,0x80},
    {0x80,0x80,0x80,0x80,0x80,0x80,0x80,0x80,0x80,0x80,0x80,0x80,0x01,0x02,0x03,0x80},
    {0x80,0x80,0x80,0x80,0x80,0x80,0x80,0x80,0x80,0x80,0x80,0x80,0x00,0x01,0x02,0x03},
    {0x80,0x80,0x80,0x80,0x80,0x80,0x80,0x80,0x03,0x80,0x80,0x80,0x07,0x00,0x01,0x02},
    {0x80,0x80,0x80,0x80,0x80,0x80,0x80,0x80,0x02,0x03,0x80,0x80,0x06,0x07,0x00,0x01},
    {0x80,0x80,0x80,0x80,0x80,0x80,0x80,0x80,0x01,0x02,0x03,0x80,0x05,0x06,0x07,0x00},
    {0x80,0x80,0x80,0x80,0x80,0x80,0x80,0x80,0x00,0x01,0x02,0x03,0x04,0x05,0x06,0x07},
    {0x80,0x80,0x80,0x80,0x03,0x80,0x80,0x80,0x07,0x00,0x01,0x02,0x0B,0x04,0x05,0x06},
    {0x80,0x80,0x80,0x80,0x02,0x03,0x80,0x80,0x06,0x07,0x00,0x01,0x0A,0x0B,0x04,0x05},
    {0x80,0x80,0x80,0x80,0x01,0x02,0x03,0x80,0x05,0x06,0x07,0x00,0x09,0x0A,0x0B,0x04},
    {0x80,0x80,0x80,0x80,0x00,0x01,0x02,0x03,0x04,0x05,0x06,0x07,0x08,0x09,0x0A,0x0B},
    {0x03,0x80,0x80,0x80,0x07,0x00,0x01,0x02,0x0B,0x04,0x05,0x06,0x0F,0x08,0x09,0x0A},
    {0x02,0x03,0x80,0x80,0x06,0x07,0x00,0x01,0x0A,0x0B,0x04,0x05,0x0E,0x0F,0x08,0x09},
    {0x01,0x02,0x03,0x80,0x05,0x06,0x07,0x00,0x09,0x0A,0x0B,0x04,0x0D,0x0E,0x0F,0x08},
    {0x00,0x01,0x02,0x03,0x04,0x05,0x06,0x07,0x08,0x09,0x0A,0x0B,0x0C,0x0D,0x0E,0x0F},
    {0x07,0x00,0x01,0x02,0x0B,0x04,0x05,0x06,0x0F,0x08,0x09,0x0A,0x80,0x0C,0x0D,0x0E},
    {0x06,0x07,0x00,0x01,0x0A,0x0B,0x04,0x05,0x0E,0x0F,0x08,0x09,0x80,0x80,0x0C,0x0D},
    {0x05,0x06,0x07,0x00,0x09,0x0A,0x0B,0x04,0x0D,0x0E,0x0F,0x08,0x80,0x80,0x80,0x0C},
    {0x04,0x05,0x06,0x07,0x08,0x09,0x0A,0x0B,0x0C,0x0D,0x0E,0x0F,0x80,0x80,0x80,0x80},
    {0x0B,0x04,0x05,0x06,0x0F,0x08,0x09,0x0A,0x80,0x0C,0x0D,0x0E,0x80,0x80,0x80,0x80},
    {0x0A,0x0B,0x04,0x05,0x0E,0x0F,0x08,0x09,0x80,0x80,0x0C,0x0D,0x80,0x80,0x80,0x80},
    {0x09,0x0A,0x0B,0x04,0x0D,0x0E,0x0F,0x08,0x80,0x80,0x80,0x0C,0x80,0x80,0x80,0x80},
    {0x08,0x09,0x0A,0x0B,0x0C,0x0D,0x0E,0x0F,0x80,0x80,0x80,0x80,0x80,0x80,0x80,0x80},
    {0x0F,0x08,0x09,0x0A,0x80,0x0C,0x0D,0x0E,0x80,0x80,0x80,0x80,0x80,0x80,0x80,0x80},
    {0x0E,0x0F,0x08,0x09,0x80,0x80,0x0C,0x0D,0x80,0x80,0x80,0x80,0x80,0x80,0x80,0x80},
    {0x0D,0x0E,0x0F,0x08,0x80,0x80,0x80,0x0C,0x80,0x80,0x80,0x80,0x80,0x80,0x80,0x80},
    {0x0C,0x0D,0x0E,0x0F,0x80,0x80,0x80,0x80,0x80,0x80,0x80,0x80,0x80,0x80,0x80,0x80},
    {0x80,0x0C,0x0D,0x0E,0x80,0x80,0x80,0x80,0x80,0x80,0x80,0x80,0x80,0x80,0x80,0x80},
    {0x80,0x80,0x0C,0x0D,0x80,0x80,0x80,0x80,0x80,0x80,0x80,0x80,0x80,0x80,0x80,0x80},
    {0x80,0x80,0x80,0x0C,0x80,0x80,0x80,0x80,0x80,0x80,0x80,0x80,0x80,0x80,0x80,0x80},
    {0x80,0x80,0x80,0x80,0x80,0x80,0x80,0x80,0x80,0x80,0x80,0x80,0x80,0x80,0x80,0x80},
    {0x80,0x80,0x80,0x80,0x80,0x80,0x80,0x80,0x80,0x80,0x80,0x80,0x80,0x80,0x80,0x80},
    {0x80,0x80,0x80,0x80,0x80,0x80,0x80,0x80,0x80,0x80,0x80,0x80,0x80,0x80,0x80,0x80},
    {0x80,0x80,0x80,0x80,0x80,0x80,0x80,0x80,0x80,0x80,0x80,0x80,0x80,0x80,0x80,0x80},
    {0x80,0x80,0x80,0x80,0x80,0x80,0x80,0x80,0x80,0x80,0x80,0x80,0x80,0x80,0x80,0x80},
    {0x80,0x80,0x80,0x80,0x80,0x80,0x80,0x80,0x80,0x80,0x80,0x80,0x80,0x80,0x80,0x80},
    {0x80,0x80,0x80,0x80,0x80,0x80,0x80,0x80,0x80,0x80,0x80,0x80,0x80,0x80,0x80,0x80},
    {0x80,0x80,0x80,0x80,0x80,0x80,0x80,0x80,0x80,0x80,0x80,0x80,0x80,0x80,0x80,0x80},
    {0x80,0x80,0x80,0x80,0x80,0x80,0x80,0x80,0x80,0x80,0x80,0x80,0x80,0x80,0x80,0x80},
    {0x80,0x80,0x80,0x80,0x80,0x80,0x80,0x80,0x80,0x80,0x80,0x80,0x80,0x80,0x80,0x80},
    {0x80,0x80,0x80,0x80,0x80,0x80,0x80,0x80,0x80,0x80,0x80,0x80,0x80,0x80,0x80,0x80},
    {0x80,0x80,0x80,0x80,0x80,0x80,0x80,0x80,0x80,0x80,0x80,0x80,0x80,0x80,0x80,0x80},
    {0x80,0x80,0x80,0x80,0x80,0x80,0x80,0x80,0x80,0x80,0x80,0x80,0x80,0x80,0x80,0x80},
    {0x80,0x80,0x80,0x80,0x80,0x80,0x80,0x80,0x80,0x80,0x80,0x80,0x80,0x80,0x80,0x80},
    {0x80,0x80,0x80,0x80,0x80,0x80,0x80,0x80,0x80,0x80,0x80,0x80,0x80,0x80,0x80,0x80},
    {0x80,0x80,0x80,0x80,0x80,0x80,0x80,0x80,0x80,0x80,0x80,0x80,0x80,0x80,0x80,0x80},
};
SPU_FORCEINLINE u128 spu__qby_ctl(u128 a, const uint8_t* row) {
    return spu__u(_mm_shuffle_epi8(spu__v(a), _mm_load_si128((const __m128i*)(const void*)row)));
}
#else
static inline u128 spu_shlqbyi(u128 a, int sh) { return spu_shlqbyi_ref(a, sh); }
static inline u128 spu_rotqbyi(u128 a, int sh) { return spu_rotqbyi_ref(a, sh); }
#endif
/* Bit-level quadword shifts/rotates operate on the WHOLE 128-bit big-endian
 * value. Our _u64[0]/_u64[1] are word-SCRAMBLED (host-LE: _u64[0] = word0 |
 * word1<<32, but SPU's MS half is word0<<32 | word1), so native shifts on them
 * corrupt any bits crossing a 32-bit boundary. Assemble the logical hi/lo halves
 * with _u32[0] as most-significant, shift, then disassemble. */
static inline u128 spu_shlqbii_ref(u128 a, int sh) { sh&=7; if(!sh) return a;
    uint64_t hi=((uint64_t)a._u32[0]<<32)|a._u32[1], lo=((uint64_t)a._u32[2]<<32)|a._u32[3];
    uint64_t nhi=(hi<<sh)|(lo>>(64-sh)), nlo=(lo<<sh);
    u128 r; r._u32[0]=(uint32_t)(nhi>>32); r._u32[1]=(uint32_t)nhi; r._u32[2]=(uint32_t)(nlo>>32); r._u32[3]=(uint32_t)nlo; return r; }
static inline u128 spu_rotqbii_ref(u128 a, int sh) { sh&=7; if(!sh) return a;
    uint64_t hi=((uint64_t)a._u32[0]<<32)|a._u32[1], lo=((uint64_t)a._u32[2]<<32)|a._u32[3];
    uint64_t nhi=(hi<<sh)|(lo>>(64-sh)), nlo=(lo<<sh)|(hi>>(64-sh));
    u128 r; r._u32[0]=(uint32_t)(nhi>>32); r._u32[1]=(uint32_t)nhi; r._u32[2]=(uint32_t)(nlo>>32); r._u32[3]=(uint32_t)nlo; return r; }

/* ---- single-precision float (4 lanes) ---- */
#define SPU__FX_BIN(name, expr_f, expr_d)                                              \
SPU_REF u128 name(u128 a, u128 b) { u128 r;                                            \
    for (int i = 0; i < 4; i++) {                                                       \
        const uint32_t x = a._u32[i], y = b._u32[i];                                    \
        if (!(spu__fxs(x) | spu__fxs(y))) {                                             \
            const float fa_ = a._f32[i], fb_ = b._f32[i]; const float f = (expr_f);      \
            uint32_t fbits; memcpy(&fbits, &f, 4);                                      \
            if (!spu__fxs(fbits) && (fbits & 0x7FFFFFFFu) != 0x7F7FFFFFu && (fbits & 0x7FFFFFFFu) != 0x00800000u) { r._u32[i] = (fbits == 0x80000000u) ? 0u : fbits; continue; }                      \
        }                                                                               \
        { const double da_ = spu__fx2d(x), db_ = spu__fx2d(y); r._u32[i] = expr_d; } \
    } return r; }
#define SPU__FX_TRI(name, expr_f, expr_d)                                              \
SPU_REF u128 name(u128 a, u128 b, u128 c) { u128 r;                                    \
    for (int i = 0; i < 4; i++) {                                                       \
        const uint32_t x = a._u32[i], y = b._u32[i], z = c._u32[i];                     \
        if (!(spu__fxs(x) | spu__fxs(y) | spu__fxs(z))) {                               \
            const float fa_ = a._f32[i], fb_ = b._f32[i], fc_ = c._f32[i]; const float f = (expr_f); \
            uint32_t fbits; memcpy(&fbits, &f, 4);                                      \
            if (!spu__fxs(fbits) && (fbits & 0x7FFFFFFFu) != 0x7F7FFFFFu && (fbits & 0x7FFFFFFFu) != 0x00800000u) { r._u32[i] = (fbits == 0x80000000u) ? 0u : fbits; continue; }                      \
        }                                                                               \
        { const double da_ = spu__fx2d(x), db_ = spu__fx2d(y), dc_ = spu__fx2d(z);      \
          r._u32[i] = expr_d; }                                              \
    } return r; }
SPU__FX_BIN(spu_fa_ref, fa_ + fb_, spu__d2fx2(da_, db_))
SPU__FX_BIN(spu_fs_ref, fa_ - fb_, spu__d2fx2(da_, -db_))
/* spu_fs: with spu_fa above (SPU extended range) */

/* RI8 scale: float-to-int uses 2^(173-i8), int-to-float 2^(i8-155).
 * The canonical immediates 173 and 155 are identity conversions. */
SPU_REF u128 spu_cflts_ref(u128 a, int i8){ u128 r; double f=spu__p2(173-i8);
    for(int i=0;i<4;i++){ double v=spu__fx2d(a._u32[i])*f; if(v>2147483647.0)v=2147483647.0; if(v<-2147483648.0)v=-2147483648.0; r._s32[i]=(int32_t)v; } return r; }
SPU_REF u128 spu_cfltu_ref(u128 a, int i8){ u128 r; double f=spu__p2(173-i8);
    for(int i=0;i<4;i++){ double v=spu__fx2d(a._u32[i])*f; if(v<0)v=0; if(v>4294967295.0)v=4294967295.0; r._u32[i]=(uint32_t)v; } return r; }
SPU_REF u128 spu_csflt_ref(u128 a, int i8){ u128 r; double f=spu__p2(i8-155);
    for(int i=0;i<4;i++) r._u32[i]=spu__d2fx((double)a._s32[i]*f); return r; }   /* exact product; SPU truncation */
SPU_REF u128 spu_cuflt_ref(u128 a, int i8){ u128 r; double f=spu__p2(i8-155);
    for(int i=0;i<4;i++) r._u32[i]=spu__d2fx((double)a._u32[i]*f); return r; }
SPU__FX_BIN(spu_fm_ref, fa_ * fb_, spu__d2fx(da_ * db_))
SPU__FX_TRI(spu_fma_ref, fmaf(fa_, fb_, fc_), spu__d2fx2(da_ * db_, dc_))
SPU__FX_TRI(spu_fms_ref, fmaf(fa_, fb_, -fc_), spu__d2fx2(da_ * db_, -dc_))
SPU__FX_TRI(spu_fnms_ref, fmaf(fa_, -fb_, fc_), spu__d2fx2(dc_, -(da_ * db_)))
static inline u128 spu_fceq_ref(u128 a, u128 b) { u128 r; for(int i=0;i<4;i++) r._u32[i]=(spu__fxkey(a._u32[i])==spu__fxkey(b._u32[i]))?0xFFFFFFFFu:0; return r; }
static inline u128 spu_fcgt_ref(u128 a, u128 b) { u128 r; for(int i=0;i<4;i++) r._u32[i]=(spu__fxkey(a._u32[i])>spu__fxkey(b._u32[i]))?0xFFFFFFFFu:0; return r; }

#if SPU_SIMD_X86
/* ---- SP float fast paths: one host SIMD op for all four lanes ----
 * A lane may keep the host result when the reference would, and also when
 * the reference's slow path is known to give the same bits:
 *  - no operand is a denormal (the SPU reads it as 0, the host may not).
 *    Exponent-255 operands need no test: any host op on inf/NaN gives inf or
 *    NaN, which the result test rejects.
 *  - the result is not inf/NaN/+-FLT_MAX (exponent 255 or overflow: the
 *    reference saturates or uses the extended range) and not +-2^-126 (the
 *    truncation boundary of the flush). A zero or denormal result is +0: host
 *    rounding is monotonic and 2^-126 is representable, so it means
 *    |exact| < 2^-126, which the SPU (and the reference's slow path) flushes.
 * If any lane fails, the whole vector is redone by the reference, so every
 * result equals the reference's in every rounding/FTZ/DAZ mode. */
SPU_FORCEINLINE __m128i spu__fxden_u(__m128i x) {   /* |x|-1 mod 2^31: +-0 -> 0x7FFFFFFF, denormal -> [0, 0x7FFFFE] */
    return _mm_and_si128(_mm_add_epi32(x, spu__k(0x7FFFFFFFu)), spu__k(0x7FFFFFFFu));
}
SPU_FORCEINLINE __m128i spu__fxden2(__m128i x, __m128i y) {      /* lanes with a denormal operand */
    const __m128i u = spu__fxden_u(x), v = spu__fxden_u(y);
#  if defined(__SSE4_1__)
    return _mm_cmplt_epi32(_mm_min_epi32(u, v), spu__k(0x007FFFFFu));
#  else
    return _mm_or_si128(_mm_cmplt_epi32(u, spu__k(0x007FFFFFu)), _mm_cmplt_epi32(v, spu__k(0x007FFFFFu)));
#  endif
}
SPU_FORCEINLINE __m128i spu__fxden3(__m128i x, __m128i y, __m128i z) {
    const __m128i w = spu__fxden_u(z);
#  if defined(__SSE4_1__)
    const __m128i u = spu__fxden_u(x), v = spu__fxden_u(y);
    return _mm_cmplt_epi32(_mm_min_epi32(_mm_min_epi32(u, v), w), spu__k(0x007FFFFFu));
#  else
    return _mm_or_si128(spu__fxden2(x, y), _mm_cmplt_epi32(w, spu__k(0x007FFFFFu)));
#  endif
}
/* Result test + flush: ORs the lanes the reference must redo into *bad and
 * returns the SPU bits of the others. */
SPU_FORCEINLINE __m128i spu__fxres(__m128 f, __m128i* bad) {
    const __m128i fi = spu__i(f), m = _mm_and_si128(fi, spu__k(0x7FFFFFFFu));
    *bad = _mm_or_si128(*bad, _mm_or_si128(_mm_cmpeq_epi32(m, spu__k(0x00800000u)),
                                           _mm_cmpgt_epi32(m, spu__k(0x7F7FFFFEu))));
    return _mm_andnot_si128(_mm_cmplt_epi32(m, spu__k(0x00800000u)), fi);
}
#if defined(SPU_HELPERS_FP_RZDAZ)
/* The result test when MXCSR is round-toward-zero + DAZ + FTZ (the runtime
 * guarantees it for every SPU host thread of a build with this define):
 *  - a denormal operand already reads as zero, which is what the SPU (and
 *    the reference's slow path) does: x*0, x+0 and a*b+0 are exact. With a
 *    denormal c the reference truncates a*b exactly, and so does the host
 *    under round-toward-zero.
 *  - the host rounding is the SPU's truncation, so a result of exactly
 *    2^-126 is the truncated one; below it, FTZ has made it a signed zero,
 *    and adding +0 turns -0 into +0 (exact for every other value).
 *  - an exponent-255 operand is an infinity or NaN on the host, and any op
 *    on one gives an infinity or NaN; an overflow gives +-FLT_MAX: all of
 *    them are |r| > 0x7F7FFFFE and go to the reference, as before.
 * fxtest.c / test_spu_helpers_simd.c check it against the reference in that
 * mode.
 * The compiler does not know about DAZ/FTZ: it assumes IEEE denormals (clang's
 * default denormal mode) and folds `x + 0.0f` away whenever it can "prove" x
 * is never -0 -- e.g. `fadd y, C` for a nonzero constant C that lifted code
 * built with ilhu/iohl. Under FTZ a tiny negative sum is -0, so the result
 * must be opaque before the +0, and so must the operand of any conversion
 * whose denormal flush is left to DAZ (spu__cflt_x): no constant folding with
 * IEEE denormals. SPU__RZ_OPAQUE costs no instruction. */
#  if defined(__clang__) || defined(__GNUC__)
#    define SPU__RZ_OPAQUE(v) __asm__("" : "+x"(v))
#  else
#    define SPU__RZ_OPAQUE(v) ((void)0)
#  endif
SPU_FORCEINLINE __m128i spu__fxres_rzdaz(__m128 f, __m128i* bad) {
    *bad = _mm_or_si128(*bad, _mm_cmpgt_epi32(_mm_and_si128(spu__i(f), spu__k(0x7FFFFFFFu)), spu__k(0x7F7FFFFEu)));
    SPU__RZ_OPAQUE(f);
    return spu__i(_mm_add_ps(f, _mm_setzero_ps()));
}
#  define SPU__FXDEN2(x, y)    _mm_setzero_si128()
#  define SPU__FXDEN3(x, y, z) _mm_setzero_si128()
#  define SPU__FXRES           spu__fxres_rzdaz
#else
#  define SPU__FXDEN2(x, y)    spu__fxden2(x, y)
#  define SPU__FXDEN3(x, y, z) spu__fxden3(x, y, z)
#  define SPU__FXRES           spu__fxres
#endif
/* a*b + c rounded once in the current MXCSR mode (what the reference's fmaf
 * returns: the UCRT fmaf is vfmadd on every FMA3 CPU and agrees with it on the
 * lanes kept here). Without FMA3: a*b is exact in double, a*b+c is rounded once
 * to double and once more to float. Two directed roundings compose exactly;
 * two to-nearest ones too, unless an inexact double sum lands exactly on a
 * float halfway point (low 29 fraction bits 1000...0): those lanes are flagged
 * in *bad.
 * Overflow, the denormal range and FTZ then behave as the single rounding does
 * on every lane the result test keeps. */
SPU_FORCEINLINE __m128 spu__fmadd(__m128 a, __m128 b, __m128 c, __m128i* bad) {
#  if defined(__FMA__)
    (void)bad;
    return _mm_fmadd_ps(a, b, c);
#  else
#    if defined(SPU_HELPERS_FP_RZDAZ)
    /* DAZ zeroes a denormal in the cvtps2pd below at run time; a constant
     * operand's conversion folded at compile time would not (a is opaque). */
    SPU__RZ_OPAQUE(b); SPU__RZ_OPAQUE(c);
#    endif
    const __m128d plo = _mm_mul_pd(_mm_cvtps_pd(a), _mm_cvtps_pd(b)), clo = _mm_cvtps_pd(c);
    const __m128d phi = _mm_mul_pd(_mm_cvtps_pd(_mm_movehl_ps(a, a)), _mm_cvtps_pd(_mm_movehl_ps(b, b)));
    const __m128d chi = _mm_cvtps_pd(_mm_movehl_ps(c, c));
    const __m128d lo = _mm_add_pd(plo, clo), hi = _mm_add_pd(phi, chi);
    const __m128i mk = _mm_set_epi32(0, 0x1FFFFFFF, 0, 0x1FFFFFFF);
    const __m128i md = _mm_set_epi32(-1, 0x10000000, -1, 0x10000000);   /* high dwords never match */
    /* An exact double sum is a correctly rounded float input, so only an
     * inexact one is a hazard. Under round-to-nearest, s = p + c rounded is
     * exact iff s - p == c and s - c == p (Fast2Sum: whichever operand is the
     * larger, s minus it is computed exactly). Other modes need no test. */
    const __m128d xlo = _mm_or_pd(_mm_cmpneq_pd(_mm_sub_pd(lo, plo), clo), _mm_cmpneq_pd(_mm_sub_pd(lo, clo), plo));
    const __m128d xhi = _mm_or_pd(_mm_cmpneq_pd(_mm_sub_pd(hi, phi), chi), _mm_cmpneq_pd(_mm_sub_pd(hi, chi), phi));
    *bad = _mm_or_si128(*bad, _mm_or_si128(
        _mm_and_si128(_mm_cmpeq_epi32(_mm_and_si128(_mm_castpd_si128(lo), mk), md), _mm_castpd_si128(xlo)),
        _mm_and_si128(_mm_cmpeq_epi32(_mm_and_si128(_mm_castpd_si128(hi), mk), md), _mm_castpd_si128(xhi))));
    return _mm_movelh_ps(_mm_cvtpd_ps(lo), _mm_cvtpd_ps(hi));
#  endif
}
SPU_FORCEINLINE __m128 spu__fneg(__m128 x) { return _mm_xor_ps(x, _mm_castsi128_ps(spu__k(0x80000000u))); }
#  if defined(__AVX2__) && defined(__FMA__)
/* ---- the fallback of the fa/fs/fm/fma/fms/fnms fast paths (AVX2 + FMA3) ----
 * spu_<op>_vx(a, b[, c]) returns exactly what spu_<op>_ref returns, lane for
 * lane, in every MXCSR mode (round-to-nearest / toward zero, with or without
 * FTZ/DAZ). It runs whenever a lane of the fast path touches exponent 255 or
 * overflows: every lane of a reciprocal or rsqrt Newton step on a zero
 * (frest(0) = 0x7FFFFFFF, fi of it an exponent-255 number), and whatever is
 * computed from the saturated result. The reference's lane loop (which clang
 * vectorizes, to ~200 instructions and ten callee-saved xmm spills) took
 * 39-57 TSC ticks per call (Zen 5, back to back); this takes 13-17 under
 * round-toward-zero.
 * Per lane the reference keeps the host result f (the same IEEE op, so the
 * same bits in the same mode) when no operand is a denormal and f is not
 * inf/NaN, a denormal, +-FLT_MAX or +-2^-126; otherwise it computes in double
 * from the exact SPU values: d2fx(da*db), or d2fx2(u, v) = the truncation of
 * s = u + v, less 1 ulp when the two-sum error of s has the sign opposite to
 * s and s is an SPU single (s rounded up in magnitude).
 * - Rounding toward zero (MXCSR RC = 11: every SPU host thread of an
 *   SPU_HELPERS_FP_RZDAZ build, SPU_FPMODE=rz otherwise) makes all of that
 *   the double path without the correction, in every lane:
 *   . RZ(u + v) truncated to 24 bits is the truncation of the exact u + v
 *     (two truncations compose; flush/saturation agree since 2^-126 and
 *     2^129 are doubles), and the correction never fires: with x = u + v > 0
 *     (x < 0 is symmetric) the two-sum err is >= 0 under RZ. Proof: if s ==
 *     x, err = 0. Else if |u| >= |v|, s - u is exact (Sterbenz), so err =
 *     RZ(x - s) >= 0. Else v > |u|; let d >= 0 be the rounding error of
 *     bb = RZ(s - u): v - bb = (x - s) + d and s - bb = u + d, so t1 =
 *     RZ(s - bb) is in [u, u + d] (u >= 0) or exactly u + d (u < 0:
 *     Sterbenz, s and bb are in [v/2, v]); either way t2 = RZ(u - t1) is a
 *     float with |t2| <= d, so t3 = RZ(v - bb) >= |t2| and err = RZ(t2 + t3)
 *     >= 0. Every value is a multiple of 2^-298: no double denormal arises
 *     and DAZ/FTZ change nothing. (Also checked exhaustively in p-bit
 *     formats, p = 3..11, and on 10^8 SPU-shaped sums at p = 53.)
 *   . a lane where the reference keeps f has no denormal operand and a
 *     normal f, which under RZ is that same truncation.
 * - Rounding to nearest: f, the operand test and the double path op for op
 *   (two-sum and correction included), in four double lanes, with two
 *   shortcuts, both exact: an exponent-255 operand needs no test (the host
 *   reads it as inf/NaN, any op on one gives inf/NaN, which the f test
 *   rejects); a zero f, kept by the reference as +0, is taken from the
 *   double path, which gives +0 there too (f == +-0 means |exact| < 2^-126,
 *   which d2fx flushes, and d2fx2's s reaches 2^-126 only by rounding up,
 *   which its correction undoes: r - 1 has exponent 0, giving +0).
 * fx2d decodes exponent 255 as 254 and doubles the result (exact), and
 * e == 0 as +0: the sign of a zero operand cannot reach a result (a zero
 * product or addend leaves the sum exact and the two-sum error 0). The
 * operands are opaque so that no float op here is folded with constants
 * (see SPU__OPAQUE). */
#    if defined(__clang__) || defined(__GNUC__)
#      define SPU__VX_OPAQUE(v) __asm__("" : "+x"(v))
#    else
#      define SPU__VX_OPAQUE(v) ((void)0)
#    endif
/* Is the rounding toward zero? A probe, not stmxcsr (reading MXCSR waits for
 * the FP pipeline: +12 ticks a call): +-(1 + 0.75 ulp) stays +-1 only under
 * RZ (RN rounds both away from 1, RD the negative one, RU the positive one). */
SPU_FORCEINLINE int spu__fx_rz(void) {
    __m128 x = _mm_setr_ps(1.0f, -1.0f, 1.0f, -1.0f);
    SPU__VX_OPAQUE(x);
    return _mm_movemask_ps(_mm_cmpeq_ps(_mm_add_ps(x, _mm_setr_ps(0x1.8p-24f, -0x1.8p-24f, 0x1.8p-24f, -0x1.8p-24f)), x)) == 0xF;
}
SPU_FORCEINLINE __m256d spu__fx2d_v(__m128i x) {                   /* spu__fx2d, 4 lanes */
    const __m128i e8 = _mm_and_si128(x, spu__k(0x7F800000u));
    const __m128i big = _mm_cmpeq_epi32(e8, spu__k(0x7F800000u));
    x = _mm_andnot_si128(_mm_cmpeq_epi32(e8, _mm_setzero_si128()), _mm_sub_epi32(x, _mm_and_si128(big, spu__k(0x00800000u))));
    const __m256i d = _mm256_castpd_si256(_mm256_cvtps_pd(spu__f(x)));
    return _mm256_castsi256_pd(_mm256_add_epi64(d, _mm256_and_si256(_mm256_cvtepi32_epi64(big), _mm256_set1_epi64x(1ll << 52))));
}
/* spu__d2fx of 4 doubles: the SPU single in the low dword of each qword;
 * *tiny gets the flushed lanes (|d| < 2^-126), *mag |d|. */
SPU_FORCEINLINE __m256i spu__d2fx_q(__m256d d, __m256i* tiny, __m256d* mag) {
    const __m256d a = _mm256_and_pd(d, _mm256_castsi256_pd(_mm256_set1_epi64x(0x7FFFFFFFFFFFFFFFll)));
    const __m256i u = _mm256_castpd_si256(d);
    *tiny = _mm256_castpd_si256(_mm256_cmp_pd(a, _mm256_set1_pd(0x1p-126), _CMP_LT_OQ));
    *mag = a;
    __m256i r = _mm256_add_epi32(_mm256_srli_epi64(u, 29), _mm256_set1_epi32(0x40000000));   /* exponent - 896 | fraction */
    r = _mm256_blendv_epi8(r, _mm256_set1_epi32(0x7FFFFFFF), _mm256_castpd_si256(_mm256_cmp_pd(a, _mm256_set1_pd(0x1p129), _CMP_GE_OQ)));
    r = _mm256_or_si256(r, _mm256_and_si256(_mm256_srli_epi64(u, 32), _mm256_set1_epi32((int)0x80000000u)));
    return _mm256_andnot_si256(*tiny, r);
}
SPU_FORCEINLINE __m128i spu__fxpack(__m256i q) {                   /* the low dwords of 4 qwords */
    return _mm256_castsi256_si128(_mm256_permutevar8x32_epi32(q, _mm256_setr_epi32(0, 2, 4, 6, 0, 2, 4, 6)));
}
SPU_FORCEINLINE __m128i spu__d2fx_v(__m256d d) { __m256i t; __m256d m; return spu__fxpack(spu__d2fx_q(d, &t, &m)); }
SPU_FORCEINLINE __m128i spu__d2fx2_v(__m256d u, __m256d v) {       /* spu__d2fx2, 4 lanes */
    const __m256d s = _mm256_add_pd(u, v), bb = _mm256_sub_pd(s, u);
    const __m256d err = _mm256_add_pd(_mm256_sub_pd(u, _mm256_sub_pd(s, bb)), _mm256_sub_pd(v, bb));
    __m256i tiny; __m256d a;
    __m256i r = spu__d2fx_q(s, &tiny, &a);
    /* r -= 1 where err != 0, r != 0, |s| <= 0x1.fffffep+128, err and s of
     * opposite signs (neither is 0) and the low 29 bits of s are 0 */
    const __m256i su = _mm256_castpd_si256(s);
    __m256i fix = _mm256_castpd_si256(_mm256_and_pd(_mm256_cmp_pd(err, _mm256_setzero_pd(), _CMP_NEQ_UQ),
                                                    _mm256_cmp_pd(a, _mm256_set1_pd(0x1.fffffep+128), _CMP_LE_OQ)));
    fix = _mm256_and_si256(_mm256_andnot_si256(tiny, fix), _mm256_cmpgt_epi64(_mm256_setzero_si256(), _mm256_xor_si256(_mm256_castpd_si256(err), su)));
    fix = _mm256_and_si256(fix, _mm256_cmpeq_epi64(_mm256_and_si256(su, _mm256_set1_epi64x(0x1FFFFFFF)), _mm256_setzero_si256()));
    r = _mm256_add_epi32(r, fix);
    r = _mm256_andnot_si256(_mm256_cmpeq_epi32(_mm256_and_si256(r, _mm256_set1_epi32(0x7F800000)), _mm256_setzero_si256()), r);
    return spu__fxpack(r);
}
/* The reference's choice: f where no operand is a denormal and |f| is in
 * [0x00800001, 0x7F7FFFFE] -- (|f| + 0x7F7FFFFF) < (int)0xFEFFFFFE as signed
 * integers -- else the double path's d. */
SPU_FORCEINLINE __m128i spu__fxpick(__m128 f, __m128i den, __m128i d) {
    const __m128i t = _mm_add_epi32(_mm_and_si128(spu__i(f), spu__k(0x7FFFFFFFu)), spu__k(0x7F7FFFFFu));
    return spu__blend(_mm_andnot_si128(den, _mm_cmpgt_epi32(spu__k(0xFEFFFFFEu), t)), spu__i(f), d);
}
SPU_FORCEINLINE __m256d spu__dneg(__m256d x) { return _mm256_xor_pd(x, _mm256_set1_pd(-0.0)); }
/* the sum ops: f = the host op, the double path's two-sum operands u, v */
#    define SPU__FX_VXSUM(f, den, u, v)                                                  \
    if (SPU_HLP_UNLIKELY(!spu__fx_rz())) return spu__fxpick((f), (den), spu__d2fx2_v((u), (v))); \
    return spu__d2fx_v(_mm256_add_pd((u), (v)))
SPU_FORCEINLINE __m128i spu_fa_vx(__m128i a, __m128i b) {
    SPU__VX_OPAQUE(a); SPU__VX_OPAQUE(b);
    const __m256d u = spu__fx2d_v(a), v = spu__fx2d_v(b);
    SPU__FX_VXSUM(_mm_add_ps(spu__f(a), spu__f(b)), spu__fxden2(a, b), u, v);
}
SPU_FORCEINLINE __m128i spu_fs_vx(__m128i a, __m128i b) {
    SPU__VX_OPAQUE(a); SPU__VX_OPAQUE(b);
    const __m256d u = spu__fx2d_v(a), v = spu__dneg(spu__fx2d_v(b));
    SPU__FX_VXSUM(_mm_sub_ps(spu__f(a), spu__f(b)), spu__fxden2(a, b), u, v);
}
SPU_FORCEINLINE __m128i spu_fm_vx(__m128i a, __m128i b) {
    SPU__VX_OPAQUE(a); SPU__VX_OPAQUE(b);
    const __m128i d = spu__d2fx_v(_mm256_mul_pd(spu__fx2d_v(a), spu__fx2d_v(b)));   /* the product is exact */
    if (SPU_HLP_UNLIKELY(!spu__fx_rz())) return spu__fxpick(_mm_mul_ps(spu__f(a), spu__f(b)), spu__fxden2(a, b), d);
    return d;
}
SPU_FORCEINLINE __m128i spu_fma_vx(__m128i a, __m128i b, __m128i c) {
    SPU__VX_OPAQUE(a); SPU__VX_OPAQUE(b); SPU__VX_OPAQUE(c);
    const __m256d u = _mm256_mul_pd(spu__fx2d_v(a), spu__fx2d_v(b)), v = spu__fx2d_v(c);
    SPU__FX_VXSUM(_mm_fmadd_ps(spu__f(a), spu__f(b), spu__f(c)), spu__fxden3(a, b, c), u, v);
}
SPU_FORCEINLINE __m128i spu_fms_vx(__m128i a, __m128i b, __m128i c) {
    SPU__VX_OPAQUE(a); SPU__VX_OPAQUE(b); SPU__VX_OPAQUE(c);
    const __m256d u = _mm256_mul_pd(spu__fx2d_v(a), spu__fx2d_v(b)), v = spu__dneg(spu__fx2d_v(c));
    SPU__FX_VXSUM(_mm_fmsub_ps(spu__f(a), spu__f(b), spu__f(c)), spu__fxden3(a, b, c), u, v);
}
SPU_FORCEINLINE __m128i spu_fnms_vx(__m128i a, __m128i b, __m128i c) {
    SPU__VX_OPAQUE(a); SPU__VX_OPAQUE(b); SPU__VX_OPAQUE(c);
    const __m256d u = spu__fx2d_v(c), v = spu__dneg(_mm256_mul_pd(spu__fx2d_v(a), spu__fx2d_v(b)));
    SPU__FX_VXSUM(_mm_fnmadd_ps(spu__f(a), spu__f(b), spu__f(c)), spu__fxden3(a, b, c), u, v);
}
#    undef SPU__FX_VXSUM
#    undef SPU__VX_OPAQUE
#  endif
/* Constant operands must not be folded: clang folds a float op whose inputs
 * are all compile-time constants with round-to-nearest, while SPU host threads
 * run round-toward-zero (SPU_FPMODE=rz), so a folded fa/fm/fma can differ from
 * the run-time result in the last bit. Lifted code does build such operands
 * (ilhu/iohl constants, e.g. a polynomial evaluated at x = 1.0), and with the
 * helpers inlined their stores to ctx->gpr can be forwarded straight into the
 * op. An empty asm on one operand makes it opaque: no instruction, no fold. */
#  if defined(__clang__) || defined(__GNUC__)
#    define SPU__OPAQUE(v) __asm__("" : "+x"(v))
#  else
#    define SPU__OPAQUE(v) ((void)0)
#  endif

#define SPU__FX_FAST2(name, op)                                                         \
SPU__SLOW2(name)                                                                        \
SPU_FORCEINLINE u128 name(u128 a, u128 b) {                                             \
    const __m128i A = spu__v(a), B = spu__v(b);                                         \
    __m128i bad = SPU__FXDEN2(A, B);                                                    \
    __m128 x_ = spu__f(A); SPU__OPAQUE(x_);                                             \
    __m128i r = SPU__FXRES(op(x_, spu__f(B)), &bad);                                    \
    if (SPU_HLP_UNLIKELY(spu__any(bad))) r = name##_slow(A, B);                         \
    return spu__u(r); }
SPU__FX_FAST2(spu_fa, _mm_add_ps)
SPU__FX_FAST2(spu_fs, _mm_sub_ps)
SPU__FX_FAST2(spu_fm, _mm_mul_ps)
#undef SPU__FX_FAST2
/* fms = fmaf(a, b, -c), fnms = fmaf(a, -b, c): a negated operand is exact. */
#define SPU__FX_FAST3(name, na, nb, nc)                                                 \
SPU__SLOW3(name)                                                                        \
SPU_FORCEINLINE u128 name(u128 a, u128 b, u128 c) {                                     \
    const __m128i A = spu__v(a), B = spu__v(b), C = spu__v(c);                          \
    __m128i bad = SPU__FXDEN3(A, B, C);                                                 \
    __m128 x_ = na(spu__f(A)); SPU__OPAQUE(x_);                                         \
    const __m128 f = spu__fmadd(x_, nb(spu__f(B)), nc(spu__f(C)), &bad);                \
    __m128i r = SPU__FXRES(f, &bad);                                                    \
    if (SPU_HLP_UNLIKELY(spu__any(bad))) r = name##_slow(A, B, C);                      \
    return spu__u(r); }
#define SPU__FX_ID(x) (x)
SPU__FX_FAST3(spu_fma,  SPU__FX_ID, SPU__FX_ID, SPU__FX_ID)
SPU__FX_FAST3(spu_fms,  SPU__FX_ID, SPU__FX_ID, spu__fneg)
SPU__FX_FAST3(spu_fnms, SPU__FX_ID, spu__fneg,  SPU__FX_ID)
#undef SPU__FX_FAST3
#undef SPU__FX_ID
#undef SPU__OPAQUE
#undef SPU__FXDEN2
#undef SPU__FXDEN3
#undef SPU__FXRES

/* Compares: the reference's total order (sign-magnitude, -0 == +0 ==
 * denormals) as two's-complement integers. Exact, no fallback. */
SPU_FORCEINLINE __m128i spu__fxmag_v(__m128i x) {    /* |x|, denormals -> 0 */
    const __m128i m = _mm_and_si128(x, spu__k(0x7FFFFFFFu));
    return _mm_andnot_si128(_mm_cmplt_epi32(m, spu__k(0x00800000u)), m);
}
SPU_FORCEINLINE __m128i spu__fxkey_v(__m128i x) {
    const __m128i s = _mm_srai_epi32(x, 31);
    return _mm_sub_epi32(_mm_xor_si128(spu__fxmag_v(x), s), s);
}
SPU_FORCEINLINE __m128i spu__fceq_i(__m128i a, __m128i b) { return _mm_cmpeq_epi32(spu__fxkey_v(a), spu__fxkey_v(b)); }
SPU_FORCEINLINE __m128i spu__fcgt_i(__m128i a, __m128i b) { return _mm_cmpgt_epi32(spu__fxkey_v(a), spu__fxkey_v(b)); }
SPU_FORCEINLINE __m128i spu__fcmeq_i(__m128i a, __m128i b) { return _mm_cmpeq_epi32(spu__fxmag_v(a), spu__fxmag_v(b)); }
SPU_FORCEINLINE __m128i spu__fcmgt_i(__m128i a, __m128i b) { return _mm_cmpgt_epi32(spu__fxmag_v(a), spu__fxmag_v(b)); }
#  if defined(SPU_HELPERS_FP_RZDAZ)
/* Under DAZ the host's compares order SPU values exactly -- a denormal reads
 * as zero, -0 == +0 -- for every value but exponent 255 (an infinity or NaN
 * to the host). x - x is a NaN exactly for those, so one unordered compare
 * finds them; such a vector takes the integer compare. One operand is made
 * opaque so a compare of two constants cannot be folded (the fold would not
 * apply DAZ). */
#    if defined(__clang__) || defined(__GNUC__)
#      define SPU__CMP_OPAQUE(v) __asm__("" : "+x"(v))
#    else
#      define SPU__CMP_OPAQUE(v) ((void)0)
#    endif
#    define SPU__FCMP(name, pre, cmp)                                                   \
SPU_FORCEINLINE u128 spu_##name(u128 a, u128 b) {                                       \
    const __m128i A = spu__v(a), B = spu__v(b);                                         \
    __m128 x = pre(spu__f(A)); SPU__CMP_OPAQUE(x);                                      \
    const __m128 y = pre(spu__f(B));                                                    \
    if (SPU_HLP_UNLIKELY(_mm_movemask_ps(_mm_cmpunord_ps(_mm_sub_ps(x, x), _mm_sub_ps(y, y))))) \
        return spu__u(spu__##name##_i(A, B));                                           \
    return spu__u(spu__i(cmp(x, y))); }
#    define SPU__FX_ID(v)  (v)
#    define SPU__FX_ABS(v) _mm_and_ps(v, spu__f(spu__k(0x7FFFFFFFu)))
SPU__FCMP(fceq, SPU__FX_ID, _mm_cmpeq_ps)
SPU__FCMP(fcgt, SPU__FX_ID, _mm_cmpgt_ps)
#  else
SPU_FORCEINLINE u128 spu_fceq(u128 a, u128 b) { return spu__u(spu__fceq_i(spu__v(a), spu__v(b))); }
SPU_FORCEINLINE u128 spu_fcgt(u128 a, u128 b) { return spu__u(spu__fcgt_i(spu__v(a), spu__v(b))); }
#  endif

/* Conversions. int -> float through exact doubles: the scaled value is
 * truncated to 24 significant bits in the double (low 29 fraction bits
 * cleared), so the conversion to float is exact in any rounding mode; below
 * 2^-126 is +0. |x| >= 2^128 (only for i8 > 251) goes to the reference. */
SPU_FORCEINLINE __m128i spu__d2fx_pd(__m128d lo, __m128d hi, __m128i* bad) {
    const __m128d keep = _mm_castsi128_pd(_mm_set_epi32(-1, (int)0xE0000000u, -1, (int)0xE0000000u));
    const __m128d absm = _mm_castsi128_pd(_mm_set_epi32(0x7FFFFFFF, -1, 0x7FFFFFFF, -1));
    const __m128d tiny = _mm_set1_pd(0x1p-126), huge = _mm_set1_pd(0x1p128);
    lo = _mm_and_pd(lo, keep); hi = _mm_and_pd(hi, keep);
    const __m128d alo = _mm_and_pd(lo, absm), ahi = _mm_and_pd(hi, absm);
    *bad = _mm_or_si128(*bad, _mm_castpd_si128(_mm_or_pd(_mm_cmpge_pd(alo, huge), _mm_cmpge_pd(ahi, huge))));
    lo = _mm_andnot_pd(_mm_cmplt_pd(alo, tiny), lo);
    hi = _mm_andnot_pd(_mm_cmplt_pd(ahi, tiny), hi);
    return spu__i(_mm_movelh_ps(_mm_cvtpd_ps(lo), _mm_cvtpd_ps(hi)));
}
SPU__SLOWI(spu_csflt)
SPU__SLOWI(spu_cuflt)
SPU__SLOWI(spu_cflts)
SPU__SLOWI(spu_cfltu)
SPU_FORCEINLINE int spu__nonzero(__m128i m) {
#  if defined(__SSE4_1__)
    return !_mm_testz_si128(m, m);
#  else
    return _mm_movemask_epi8(_mm_cmpeq_epi32(m, _mm_setzero_si128())) != 0xFFFF;
#  endif
}
SPU_FORCEINLINE __m128 spu__p2f(int k) { return spu__f(spu__k((uint32_t)(k + 127) << 23)); }  /* 2^k, k in [-126,127] */
/* The scale is an immediate, so the i8 tests below fold away. With
 * 2^(i8-155) >= 2^-126 no nonzero result can flush, and an integer below 2^24
 * in magnitude converts exactly: one cvtdq2ps and one exact multiply. Other
 * lanes take the double path. */
#  if defined(__AVX2__)
/* An unsigned 32-bit integer truncated to 24 significant bits, as float bits:
 * v >> d, d = max(msb(v) - 23, 0), is below 2^24 and converts exactly; its
 * exponent field then gets + d. msb(v) comes from the exact conversion of
 * v >> 8 (exponent field 119 + msb, or 0 when v < 256), so d is that field
 * minus 142, saturated at 0 (psubusw: the field sits in the low halfword).
 * v == 0 gives +0. No rounding anywhere: the same bits in every MXCSR mode.
 * With 29 <= i8 <= 250 every nonzero |v| * 2^(i8-155) is a normal float
 * (1 <= |v| <= 2^32), so the scaling is exact too: the reference's result
 * without its double-precision detour, for every input. */
SPU_FORCEINLINE __m128i spu__u2f_trunc(__m128i V) {
    const __m128i eh = _mm_srli_epi32(spu__i(_mm_cvtepi32_ps(_mm_srli_epi32(V, 8))), 23);
    const __m128i d = _mm_subs_epu16(eh, spu__k(142u));
    return _mm_add_epi32(spu__i(_mm_cvtepi32_ps(_mm_srlv_epi32(V, d))), _mm_slli_epi32(d, 23));
}
#  endif
/* x86-64-v4 with SPU_HELPERS_FP_RZDAZ: MXCSR rounds toward zero, so
 * cvtdq2ps / vcvtudq2ps (AVX-512) of v already IS v truncated to 24 significant
 * bits, sign kept -- for 29 <= i8 <= 250 the reference's result (|v| *
 * 2^(i8-155) is then exact and normal, and v == 0 gives +0) in one
 * instruction. The operand is opaque: a compile-time conversion of a constant
 * would round to nearest. */
SPU_FORCEINLINE u128 spu_csflt(u128 a, int i8) {
    const __m128i A = spu__v(a);
    __m128i r;
#  if SPU__AVX512 && defined(SPU_HELPERS_FP_RZDAZ)
    if (i8 >= 29 && i8 <= 250) {
        __m128i X = A; SPU__RZ_OPAQUE(X);
        return spu__u(spu__i(_mm_mul_ps(_mm_cvtepi32_ps(X), spu__p2f(i8 - 155))));
    }
#  elif defined(__AVX2__)
    if (i8 >= 29 && i8 <= 250)
        return spu__u(spu__i(_mm_mul_ps(spu__f(_mm_or_si128(spu__u2f_trunc(_mm_abs_epi32(A)), _mm_and_si128(A, spu__k(0x80000000u)))),
                                        spu__p2f(i8 - 155))));
#  endif
    if (i8 >= 29 && !spu__nonzero(_mm_srli_epi32(_mm_add_epi32(A, spu__k(0x01000000u)), 25)))   /* -2^24 <= v < 2^24 */
        r = spu__i(_mm_mul_ps(_mm_cvtepi32_ps(A), spu__p2f(i8 - 155)));
    else {
        const __m128d f = _mm_set1_pd(spu__p2(i8 - 155));
        __m128i bad = _mm_setzero_si128();
        r = spu__d2fx_pd(_mm_mul_pd(_mm_cvtepi32_pd(A), f),
                         _mm_mul_pd(_mm_cvtepi32_pd(_mm_unpackhi_epi64(A, A)), f), &bad);
        if (SPU_HLP_UNLIKELY(spu__any(bad))) r = spu_csflt_slow(A, i8);
    }
    return spu__u(r);
}
SPU_FORCEINLINE u128 spu_cuflt(u128 a, int i8) {
    const __m128i U = spu__v(a);
    __m128i r;
#  if SPU__AVX512 && defined(SPU_HELPERS_FP_RZDAZ)
    if (i8 >= 29 && i8 <= 250) {
        __m128i X = U; SPU__RZ_OPAQUE(X);
        return spu__u(spu__i(_mm_mul_ps(_mm_cvtepu32_ps(X), spu__p2f(i8 - 155))));
    }
#  elif defined(__AVX2__)
    if (i8 >= 29 && i8 <= 250)
        return spu__u(spu__i(_mm_mul_ps(spu__f(spu__u2f_trunc(U)), spu__p2f(i8 - 155))));
#  endif
    if (i8 >= 29 && !spu__nonzero(_mm_srli_epi32(U, 24)))                                       /* v < 2^24 */
        r = spu__i(_mm_mul_ps(_mm_cvtepi32_ps(U), spu__p2f(i8 - 155)));
    else {
        const __m128i A = _mm_xor_si128(U, spu__k(0x80000000u));   /* v - 2^31 as int32 */
        const __m128d f = _mm_set1_pd(spu__p2(i8 - 155)), b31 = _mm_set1_pd(2147483648.0);
        __m128i bad = _mm_setzero_si128();
        r = spu__d2fx_pd(_mm_mul_pd(_mm_add_pd(_mm_cvtepi32_pd(A), b31), f),
                         _mm_mul_pd(_mm_add_pd(_mm_cvtepi32_pd(_mm_unpackhi_epi64(A, A)), b31), f), &bad);
        if (SPU_HLP_UNLIKELY(spu__any(bad))) r = spu_cuflt_slow(U, i8);
    }
    return spu__u(r);
}
/* float -> int: exponent-255 lanes go to the reference; denormals are +0.
 * With the scale 2^(173-i8) a float, x*scale is exact wherever it matters:
 * a normal product is exact, a product that flushes or goes denormal is below
 * 1 (truncates to 0 either way), and one that overflows saturates either way.
 * cvttps2dq truncates in any rounding mode. Scales outside float range use
 * exact doubles. */
SPU_FORCEINLINE __m128 spu__cflt_x(__m128i A, int* sp, int i8) {  /* operand with denormals -> +0 */
    const __m128i m = _mm_and_si128(A, spu__k(0x7FFFFFFFu));
    *sp = spu__any(_mm_cmpgt_epi32(m, spu__k(0x7F7FFFFFu)));
#  if defined(SPU_HELPERS_FP_RZDAZ)
    /* DAZ: the multiply below reads a denormal as zero -- at run time; a
     * compile-time fold of a constant operand would not. That only matters
     * with a scale of 2^127 or more (i8 <= 46: a denormal times anything
     * smaller is below 1 and truncates to 0 either way), so the common
     * scales (i8 = 173: 1.0) keep their folds. */
    __m128 x = spu__f(A);
    if (173 - i8 >= 127) SPU__RZ_OPAQUE(x);
    return x;
#  else
    (void)i8;
    return spu__f(_mm_andnot_si128(_mm_cmplt_epi32(m, spu__k(0x00800000u)), A));
#  endif
}
/* the conversion of x = spu__cflt_x(a): exact unless a lane of a is exponent 255 */
SPU_FORCEINLINE __m128i spu__cflts_x(__m128 x, int i8) {
    __m128i r;
    if (173 - i8 >= -126 && 173 - i8 <= 127) {
        const __m128 y = _mm_mul_ps(x, spu__p2f(173 - i8));
        /* cvtt gives 0x80000000 out of range: right below -2^31, flipped to 0x7FFFFFFF above */
        r = _mm_xor_si128(_mm_cvttps_epi32(y), spu__i(_mm_cmpge_ps(y, _mm_set1_ps(2147483648.0f))));
    } else {
        const __m128d f = _mm_set1_pd(spu__p2(173 - i8));
        const __m128d mx = _mm_set1_pd(2147483647.0), mn = _mm_set1_pd(-2147483648.0);
        const __m128d lo = _mm_max_pd(_mm_min_pd(_mm_mul_pd(_mm_cvtps_pd(x), f), mx), mn);
        const __m128d hi = _mm_max_pd(_mm_min_pd(_mm_mul_pd(_mm_cvtps_pd(_mm_movehl_ps(x, x)), f), mx), mn);
        r = _mm_unpacklo_epi64(_mm_cvttpd_epi32(lo), _mm_cvttpd_epi32(hi));
    }
    return r;
}
SPU_FORCEINLINE u128 spu_cflts(u128 a, int i8) {
    int sp;
    const __m128 x = spu__cflt_x(spu__v(a), &sp, i8);
    __m128i r = spu__cflts_x(x, i8);
    if (SPU_HLP_UNLIKELY(sp)) r = spu_cflts_slow(spu__v(a), i8);
    return spu__u(r);
}
SPU_FORCEINLINE __m128i spu__cfltu_x(__m128 x, int i8) {
    __m128i r;
    if (173 - i8 >= -126 && 173 - i8 <= 127) {
        const __m128 y = _mm_max_ps(_mm_mul_ps(x, spu__p2f(173 - i8)), _mm_setzero_ps());   /* negative -> 0 */
#  if SPU__AVX512
        r = _mm_cvttps_epu32(y);   /* vcvttps2udq truncates; y >= 2^32 gives 0xFFFFFFFF: the saturation */
#  else
        const __m128 b31 = _mm_set1_ps(2147483648.0f);
        const __m128i lo = _mm_cvttps_epi32(y);                                   /* y < 2^31 */
        const __m128i hi = _mm_xor_si128(_mm_cvttps_epi32(_mm_sub_ps(y, b31)), spu__k(0x80000000u)); /* 2^31 <= y < 2^32: exact */
        r = spu__blend(spu__i(_mm_cmpge_ps(y, b31)), hi, lo);
        r = _mm_or_si128(r, spu__i(_mm_cmpge_ps(y, _mm_set1_ps(4294967296.0f))));   /* saturate */
#  endif
    } else {
        const __m128d f = _mm_set1_pd(spu__p2(173 - i8));
        const __m128d mx = _mm_set1_pd(4294967295.0), z = _mm_setzero_pd(), b31 = _mm_set1_pd(2147483648.0);
        const __m128d lo = _mm_min_pd(_mm_max_pd(_mm_mul_pd(_mm_cvtps_pd(x), f), z), mx);
        const __m128d hi = _mm_min_pd(_mm_max_pd(_mm_mul_pd(_mm_cvtps_pd(_mm_movehl_ps(x, x)), f), z), mx);
        const __m128i small = _mm_unpacklo_epi64(_mm_cvttpd_epi32(lo), _mm_cvttpd_epi32(hi));
        const __m128i big = _mm_xor_si128(_mm_unpacklo_epi64(_mm_cvttpd_epi32(_mm_sub_pd(lo, b31)),
                                                             _mm_cvttpd_epi32(_mm_sub_pd(hi, b31))), spu__k(0x80000000u));
        const __m128 ge = _mm_shuffle_ps(_mm_castpd_ps(_mm_cmpge_pd(lo, b31)), _mm_castpd_ps(_mm_cmpge_pd(hi, b31)), _MM_SHUFFLE(2, 0, 2, 0));
        r = spu__blend(spu__i(ge), big, small);
    }
    return r;
}
SPU_FORCEINLINE u128 spu_cfltu(u128 a, int i8) {
    int sp;
    const __m128 x = spu__cflt_x(spu__v(a), &sp, i8);
    __m128i r = spu__cfltu_x(x, i8);
    if (SPU_HLP_UNLIKELY(sp)) r = spu_cfltu_slow(spu__v(a), i8);
    return spu__u(r);
}
#else
static inline u128 spu_fa(u128 a, u128 b)           { return spu_fa_ref(a, b); }
static inline u128 spu_fs(u128 a, u128 b)           { return spu_fs_ref(a, b); }
static inline u128 spu_fm(u128 a, u128 b)           { return spu_fm_ref(a, b); }
static inline u128 spu_fma(u128 a, u128 b, u128 c)  { return spu_fma_ref(a, b, c); }
static inline u128 spu_fms(u128 a, u128 b, u128 c)  { return spu_fms_ref(a, b, c); }
static inline u128 spu_fnms(u128 a, u128 b, u128 c) { return spu_fnms_ref(a, b, c); }
static inline u128 spu_fceq(u128 a, u128 b)         { return spu_fceq_ref(a, b); }
static inline u128 spu_fcgt(u128 a, u128 b)         { return spu_fcgt_ref(a, b); }
static inline u128 spu_csflt(u128 a, int i8)        { return spu_csflt_ref(a, i8); }
static inline u128 spu_cuflt(u128 a, int i8)        { return spu_cuflt_ref(a, i8); }
static inline u128 spu_cflts(u128 a, int i8)        { return spu_cflts_ref(a, i8); }
static inline u128 spu_cfltu(u128 a, int i8)        { return spu_cfltu_ref(a, i8); }
#endif

/* ---- speculative windows (spu_lifter.py --reg-cache, _rc_windows) ----
 * Every float helper above tests its result (and fcgt/fceq/cflts/cfltu their
 * operands) and branches to the exact path when a lane needs it. The tests
 * themselves are cheap, but in a long float loop they are a third of the
 * vector work and a branch per op: plug_00821000's hot loop (the top lifted
 * SPU loop of inFamous 2) spent 22% of its time on them.
 * The lifter therefore emits each long straight run of side-effect-free
 * statements in a loop (a "window": at least 4 float ops, no store, call,
 * channel op or label inside) twice:
 *   - a fast copy, into fresh temporaries, made of the forms below: each is
 *     the fast path of its helper with the test taken out -- the float ops
 *     return the leaf their helper would test, fcgt/fceq/cflts/cfltu trust
 *     operands that a leaf covers (spu_wchk), shufb_k uses its literal and
 *     returns the guard (control ^ literal), local-store loads skip the gate;
 *   - the original statements, unchanged.
 * The fast copy runs first; if every leaf passes -- exactly when no statement
 * of the window would have left its fast path -- its results are committed
 * to the registers and the original statements are skipped; otherwise they
 * run as before. So a window computes the same bits as its statements in
 * every case: the fast copy is never committed unless each of its results is
 * what the statement's helper returns (the same instructions in the same
 * MXCSR mode), and nothing in a window has a side effect to undo.
 *   - float op (fa/fs/fm/fma/fms/fnms): leaf = f << 1, the result before the
 *     +0 (sign dropped); bad iff (f << 1) >= 0xFEFFFFFE, i.e. |f| >
 *     0x7F7FFFFE: the RZDAZ result test (spu__fxres_rzdaz). The leaves meet in
 *     a tree of unsigned maxima.
 *   - fcgt/fceq: the host compare is the helper's fast path, exact unless an
 *     operand lane is exponent 255; cflts/cfltu: spu__cflt[su]_x, exact
 *     unless the operand has an exponent-255 lane. Such an operand is a float
 *     result of the window (a leaf already bounds it below 0x7F7FFFFF) or is
 *     checked once, spu_wchk = x & 0x7F800000 (max == 0x7F800000: exponent
 *     255) in a second tree.
 *   - shufb_k: the guard (control ^ literal) of each distinct (control,
 *     literal) pair is ORed together; nonzero means the generic path.
 *   - the +0 that turns a -0 result into the SPU's +0 is skipped
 *     (spu_w<op>_r) for a result that is not committed and is read only by
 *     float ops, float compares and float->int conversions of the window:
 *     with a -0 instead of a +0 those give the same leaf and the same bits
 *     but a zero sign of their own result (fa/fs/fm/fma: a zero operand
 *     changes no nonzero result; fcgt/fceq under DAZ: -0 == +0; cflts/cfltu:
 *     0), and a result of that kind is itself either normalized or read only
 *     by such ops. The same holds for a denormal in place of the +0: clang
 *     folds x*1, x-0, x+(-0) to x, so a raw result can be a denormal operand
 *     passed through where the statement's +0 flushed it -- and every reader
 *     above runs under DAZ, which reads it as a zero of its sign.
 *   - the fast copy runs only when the local-store gate is clear (the loads
 *     then are spu_ls_rd's ungated path) and the function invocation has
 *     failed fewer than g_spu_win_tries (spu_drain.c, env SPU_WINDOWS, 4 by
 *     default) fast attempts: code whose operands keep leaving the fast paths
 *     (Newton steps on zero lanes) stops paying for the attempt. (With the
 *     fast copies not taken, the statements may run slower than in a build
 *     without windows: SPU_WINDOWS=0 is no speed baseline, see spu_drain.c.)
 * The forms need SPU_HELPERS_FP_RZDAZ (the result tests are the RZDAZ ones)
 * and FMA3; elsewhere, or with -DSPU_WIN_ENABLE=0, the fast copies compile
 * out and every window is its statements. Failed attempts reach
 * SPU_HELPERS_SLOW_HOOK("window"). */
#ifndef SPU_WIN_ENABLE
#  if SPU_SIMD_X86 && defined(SPU_HELPERS_FP_RZDAZ) && defined(__AVX2__) && defined(__FMA__) && \
      (defined(__clang__) || defined(__GNUC__))
#    define SPU_WIN_ENABLE 1
#  else
#    define SPU_WIN_ENABLE 0
#  endif
#endif
#if SPU_WIN_ENABLE
extern int g_spu_win_tries;
#  ifndef SPU_WIN_ON      /* (test builds may redefine these two) */
#    define SPU_WIN_ON(gate, n) (((gate) == 0) & ((n) > 0))
#  endif
#  ifndef SPU_WIN_OK
#    define SPU_WIN_OK(r, o, x) __builtin_expect(spu_w_ok((r), (o), (x)), 1)
#  endif
#  define SPU_WIN_FAILED(n)   do { SPU_HELPERS_SLOW_HOOK("window"); (n)--; } while (0)
#  define SPU__W_OPAQUE(v)    __asm__("" : "+x"(v))
SPU_FORCEINLINE u128 spu_wls_rd(const uint8_t* ls, uint32_t lsa) {
    return spu_ls_load_be(ls + (lsa & (SPU_LS_MASK & ~0xFu)));
}
SPU_FORCEINLINE __m128i spu__wnorm(__m128 f) { SPU__W_OPAQUE(f); return spu__i(_mm_add_ps(f, _mm_setzero_ps())); }
#  define SPU__WF2(name, op)                                                            \
SPU_FORCEINLINE u128 spu_w##name(u128 a, u128 b, __m128i* leaf) {                       \
    __m128 x_ = spu__f(spu__v(a)); SPU__W_OPAQUE(x_);                                   \
    const __m128 f_ = op(x_, spu__f(spu__v(b)));                                        \
    *leaf = _mm_slli_epi32(spu__i(f_), 1);                                              \
    return spu__u(spu__wnorm(f_)); }                                                    \
SPU_FORCEINLINE u128 spu_w##name##_r(u128 a, u128 b, __m128i* leaf) {                   \
    __m128 x_ = spu__f(spu__v(a)); SPU__W_OPAQUE(x_);                                   \
    const __m128 f_ = op(x_, spu__f(spu__v(b)));                                        \
    *leaf = _mm_slli_epi32(spu__i(f_), 1);                                              \
    return spu__u(spu__i(f_)); }
SPU__WF2(fa, _mm_add_ps)
SPU__WF2(fs, _mm_sub_ps)
SPU__WF2(fm, _mm_mul_ps)
#  undef SPU__WF2
#  define SPU__W_ID(x) (x)
#  define SPU__WF3(name, na, nb, nc)                                                    \
SPU_FORCEINLINE __m128 spu__w##name(u128 a, u128 b, u128 c) {                           \
    __m128i bad_ = _mm_setzero_si128();                                                 \
    __m128 x_ = na(spu__f(spu__v(a))); SPU__W_OPAQUE(x_);                               \
    const __m128 f_ = spu__fmadd(x_, nb(spu__f(spu__v(b))), nc(spu__f(spu__v(c))), &bad_); \
    (void)bad_; return f_; }                                                            \
SPU_FORCEINLINE u128 spu_w##name(u128 a, u128 b, u128 c, __m128i* leaf) {               \
    const __m128 f_ = spu__w##name(a, b, c);                                            \
    *leaf = _mm_slli_epi32(spu__i(f_), 1);                                              \
    return spu__u(spu__wnorm(f_)); }                                                    \
SPU_FORCEINLINE u128 spu_w##name##_r(u128 a, u128 b, u128 c, __m128i* leaf) {           \
    const __m128 f_ = spu__w##name(a, b, c);                                            \
    *leaf = _mm_slli_epi32(spu__i(f_), 1);                                              \
    return spu__u(spu__i(f_)); }
SPU__WF3(fma,  SPU__W_ID, SPU__W_ID, SPU__W_ID)
SPU__WF3(fms,  SPU__W_ID, SPU__W_ID, spu__fneg)
SPU__WF3(fnms, SPU__W_ID, spu__fneg,  SPU__W_ID)
#  undef SPU__WF3
#  undef SPU__W_ID
/* operands with no exponent-255 lane */
SPU_FORCEINLINE u128 spu_wfcgt(u128 a, u128 b) {
    __m128 x = spu__f(spu__v(a)); SPU__W_OPAQUE(x);
    return spu__u(spu__i(_mm_cmpgt_ps(x, spu__f(spu__v(b)))));
}
SPU_FORCEINLINE u128 spu_wfceq(u128 a, u128 b) {
    __m128 x = spu__f(spu__v(a)); SPU__W_OPAQUE(x);
    return spu__u(spu__i(_mm_cmpeq_ps(x, spu__f(spu__v(b)))));
}
SPU_FORCEINLINE u128 spu_wcflts(u128 a, int i8) {
    int sp; const __m128 x = spu__cflt_x(spu__v(a), &sp, i8); (void)sp;
    return spu__u(spu__cflts_x(x, i8));
}
SPU_FORCEINLINE u128 spu_wcfltu(u128 a, int i8) {
    int sp; const __m128 x = spu__cflt_x(spu__v(a), &sp, i8); (void)sp;
    return spu__u(spu__cfltu_x(x, i8));
}
SPU_FORCEINLINE __m128i spu_wchk(u128 x) { return _mm_and_si128(spu__v(x), spu__k(0x7F800000u)); }
SPU_FORCEINLINE u128 spu_wshufb_k(u128 a, u128 b, uint32_t k0, uint32_t k1, uint32_t k2, uint32_t k3) {
    return spu_shufb(a, b, spu__u(_mm_setr_epi32((int)k0, (int)k1, (int)k2, (int)k3)));
}
SPU_FORCEINLINE __m128i spu_wguard(u128 c, uint32_t k0, uint32_t k1, uint32_t k2, uint32_t k3) {
    return _mm_xor_si128(spu__v(c), _mm_setr_epi32((int)k0, (int)k1, (int)k2, (int)k3));
}
/* r: max of the float leaves, o: max of the operand checks, x: OR of guards */
SPU_FORCEINLINE int spu_w_ok(__m128i r, __m128i o, __m128i x) {
    const __m128i bad = _mm_or_si128(_mm_or_si128(_mm_cmpeq_epi32(_mm_max_epu32(r, spu__k(0xFEFFFFFEu)), r),
                                                  _mm_cmpeq_epi32(o, spu__k(0x7F800000u))), x);
    return _mm_testz_si128(bad, bad);
}
#  undef SPU__W_OPAQUE
#endif

/* ---- SPU double-precision (2 doubles/reg; dword i = words 2i(high),2i+1(low)).
 * Reassemble via _u32 -- our u128 is host-LE, so a naive _f64[i] would SWAP the
 * two words. Semantics from RPCS3 SPUInterpreter (DFASM / DFMA / FESD / FRDS).
 *
 * These compute in host doubles (and fesd/frds convert), where DAZ/FTZ would
 * zero a denormal operand or result. SPU host threads of an
 * SPU_HELPERS_FP_RZDAZ build run with both set (the single-precision fast
 * paths rely on it), so the DP helpers clear them for their own operation --
 * only when set: with the default host mode this is one stmxcsr and a test.
 * The empty asm statements pin the operands and results between the two
 * ldmxcsr: LLVM treats FP arithmetic as independent of MXCSR and could move
 * it across. ---- */
#if (defined(__x86_64__) || defined(_M_X64)) && !defined(_M_ARM64EC)
#  include <xmmintrin.h>
#  if defined(__clang__) || defined(__GNUC__)
#    define SPU__DP_PIN(x) __asm__ volatile("" : "+m"(x))
#  else
#    define SPU__DP_PIN(x) do { volatile u128 spu__t = (x); (x) = spu__t; } while (0)
#  endif
#  define SPU__DP_ON()  const unsigned spu__csr = _mm_getcsr(); \
                        if (SPU_HLP_UNLIKELY(spu__csr & 0x8040u)) _mm_setcsr(spu__csr & ~0x8040u)
#  define SPU__DP_OFF() if (SPU_HLP_UNLIKELY(spu__csr & 0x8040u)) _mm_setcsr(spu__csr)
#else
#  define SPU__DP_PIN(x) ((void)0)
#  define SPU__DP_ON()   ((void)0)
#  define SPU__DP_OFF()  ((void)0)
#endif
#define SPU__DP_BEGIN1(a)       SPU__DP_ON(); SPU__DP_PIN(a)
#define SPU__DP_BEGIN2(a, b)    SPU__DP_ON(); SPU__DP_PIN(a); SPU__DP_PIN(b)
#define SPU__DP_BEGIN3(a, b, c) SPU__DP_ON(); SPU__DP_PIN(a); SPU__DP_PIN(b); SPU__DP_PIN(c)
#define SPU__DP_END(r)          SPU__DP_PIN(r); SPU__DP_OFF()
static inline double spu__dget(u128 r, int i) {
    uint64_t u = ((uint64_t)r._u32[i*2] << 32) | r._u32[i*2+1];
    double d; memcpy(&d, &u, sizeof d); return d;
}
static inline void spu__dset(u128* r, int i, double d) {
    uint64_t u; memcpy(&u, &d, sizeof u);
    r->_u32[i*2] = (uint32_t)(u >> 32); r->_u32[i*2+1] = (uint32_t)u;
}
#if defined(SPU_LIFTED_WITH_REG_CACHE)
/* NaN propagation, explicit, in register-cached lifts (spu_lifter.py
 * --reg-cache defines SPU_LIFTED_WITH_REG_CACHE in the lifted header). With two
 * NaN operands the host returns the one the instruction has as its FIRST
 * source (quieted), and clang may emit a commutative fadd/fmul either way
 * round -- to fold a memory operand, or after canonicalising a constant to the
 * right -- so the surviving payload depends on the surrounding code: register
 * caching, which keeps operands in registers and lets constants through,
 * flipped it where the plain lift had the expression's own order. spu__dnan2
 * applies x86's rule for the expression as written: a NaN result takes the
 * first operand's NaN if it is one, else the second's, quieted; no NaN operand
 * leaves the host result (the default NaN for inf-inf, 0*inf). Products are
 * formed first, as written -- the order the plain lift's code computes in
 * (tests/test_spu_regcache_ls.c checks the rule). Other lifts keep the plain
 * expressions below. */
static inline double spu__dnan2(double x, double y, double r) {
    if (SPU_HLP_UNLIKELY(r != r)) {
        uint64_t u;
        if (x != x)      memcpy(&u, &x, sizeof u);
        else if (y != y) memcpy(&u, &y, sizeof u);
        else             return r;
        u |= 0x0008000000000000ull;                   /* quiet */
        memcpy(&r, &u, sizeof r);
    }
    return r;
}
static inline double spu__dmul(double x, double y) { return spu__dnan2(x, y, x * y); }
static inline double spu__dadd(double x, double y) { return spu__dnan2(x, y, x + y); }
static inline double spu__dsub(double x, double y) { return spu__dnan2(x, y, x - y); }
static inline u128 spu_dfa(u128 a, u128 b) { u128 r; SPU__DP_BEGIN2(a, b); for(int i=0;i<2;i++) spu__dset(&r,i, spu__dadd(spu__dget(a,i), spu__dget(b,i))); SPU__DP_END(r); return r; }
static inline u128 spu_dfs(u128 a, u128 b) { u128 r; SPU__DP_BEGIN2(a, b); for(int i=0;i<2;i++) spu__dset(&r,i, spu__dsub(spu__dget(a,i), spu__dget(b,i))); SPU__DP_END(r); return r; }
static inline u128 spu_dfm(u128 a, u128 b) { u128 r; SPU__DP_BEGIN2(a, b); for(int i=0;i<2;i++) spu__dset(&r,i, spu__dmul(spu__dget(a,i), spu__dget(b,i))); SPU__DP_END(r); return r; }
/* double FMA family: c = rt (accumulator, 3-register). */
static inline u128 spu_dfma(u128 a, u128 b, u128 t)  { u128 r; SPU__DP_BEGIN3(a, b, t); for(int i=0;i<2;i++) spu__dset(&r,i, spu__dadd(spu__dmul(spu__dget(a,i), spu__dget(b,i)), spu__dget(t,i))); SPU__DP_END(r); return r; }
static inline u128 spu_dfms(u128 a, u128 b, u128 t)  { u128 r; SPU__DP_BEGIN3(a, b, t); for(int i=0;i<2;i++) spu__dset(&r,i, spu__dsub(spu__dmul(spu__dget(a,i), spu__dget(b,i)), spu__dget(t,i))); SPU__DP_END(r); return r; }
static inline u128 spu_dfnms(u128 a, u128 b, u128 t) { u128 r; SPU__DP_BEGIN3(a, b, t); for(int i=0;i<2;i++) spu__dset(&r,i, spu__dsub(spu__dget(t,i), spu__dmul(spu__dget(a,i), spu__dget(b,i)))); SPU__DP_END(r); return r; }
static inline u128 spu_dfnma(u128 a, u128 b, u128 t) { u128 r; SPU__DP_BEGIN3(a, b, t); for(int i=0;i<2;i++) spu__dset(&r,i, -spu__dadd(spu__dmul(spu__dget(a,i), spu__dget(b,i)), spu__dget(t,i))); SPU__DP_END(r); return r; }
#else
static inline u128 spu_dfa(u128 a, u128 b) { u128 r; SPU__DP_BEGIN2(a, b); for(int i=0;i<2;i++) spu__dset(&r,i, spu__dget(a,i)+spu__dget(b,i)); SPU__DP_END(r); return r; }
static inline u128 spu_dfs(u128 a, u128 b) { u128 r; SPU__DP_BEGIN2(a, b); for(int i=0;i<2;i++) spu__dset(&r,i, spu__dget(a,i)-spu__dget(b,i)); SPU__DP_END(r); return r; }
static inline u128 spu_dfm(u128 a, u128 b) { u128 r; SPU__DP_BEGIN2(a, b); for(int i=0;i<2;i++) spu__dset(&r,i, spu__dget(a,i)*spu__dget(b,i)); SPU__DP_END(r); return r; }
/* double FMA family: c = rt (accumulator, 3-register). */
static inline u128 spu_dfma(u128 a, u128 b, u128 t)  { u128 r; SPU__DP_BEGIN3(a, b, t); for(int i=0;i<2;i++) spu__dset(&r,i, spu__dget(a,i)*spu__dget(b,i)+spu__dget(t,i)); SPU__DP_END(r); return r; }
static inline u128 spu_dfms(u128 a, u128 b, u128 t)  { u128 r; SPU__DP_BEGIN3(a, b, t); for(int i=0;i<2;i++) spu__dset(&r,i, spu__dget(a,i)*spu__dget(b,i)-spu__dget(t,i)); SPU__DP_END(r); return r; }
static inline u128 spu_dfnms(u128 a, u128 b, u128 t) { u128 r; SPU__DP_BEGIN3(a, b, t); for(int i=0;i<2;i++) spu__dset(&r,i, spu__dget(t,i)-spu__dget(a,i)*spu__dget(b,i)); SPU__DP_END(r); return r; }
static inline u128 spu_dfnma(u128 a, u128 b, u128 t) { u128 r; SPU__DP_BEGIN3(a, b, t); for(int i=0;i<2;i++) spu__dset(&r,i, -(spu__dget(a,i)*spu__dget(b,i)+spu__dget(t,i))); SPU__DP_END(r); return r; }
#endif
/* double compares -> per-lane 64-bit mask (RPCS3 stubs these; sane impl here). */
static inline u128 spu_dfceq(u128 a, u128 b)  { u128 r; SPU__DP_BEGIN2(a, b); for(int i=0;i<2;i++){ uint64_t m=(spu__dget(a,i)==spu__dget(b,i))?~0ull:0ull; r._u32[i*2]=(uint32_t)(m>>32); r._u32[i*2+1]=(uint32_t)m; } SPU__DP_END(r); return r; }
static inline u128 spu_dfcmeq(u128 a, u128 b) { u128 r; SPU__DP_BEGIN2(a, b); for(int i=0;i<2;i++){ double x=spu__dget(a,i),y=spu__dget(b,i); if(x<0)x=-x; if(y<0)y=-y; uint64_t m=(x==y)?~0ull:0ull; r._u32[i*2]=(uint32_t)(m>>32); r._u32[i*2+1]=(uint32_t)m; } SPU__DP_END(r); return r; }
/* Singles occupy preferred words 0 and 2 when converting doubleword lanes. */
static inline u128 spu_fesd(u128 a) { u128 r; memset(&r,0,sizeof r); SPU__DP_BEGIN1(a); for(int i=0;i<2;i++) spu__dset(&r,i,(double)a._f32[i*2]); SPU__DP_END(r); return r; }
static inline u128 spu_frds(u128 a) { u128 r; memset(&r,0,sizeof r); SPU__DP_BEGIN1(a); for(int i=0;i<2;i++) r._f32[i*2]=(float)spu__dget(a,i); SPU__DP_END(r); return r; }
/* mpyhhu: high-16 x high-16 of each word, unsigned, full 32-bit product. */
static inline u128 spu_mpyhhu(u128 a, u128 b){ u128 r; for(int i=0;i<4;i++) r._u32[i]=(uint32_t)a._u16[2*i+1]*(uint32_t)b._u16[2*i+1]; return r; }
/* cgx: extended carry-generate, carry-in = low bit of old rt (RPCS3 CGX). */
static inline u128 spu_cgx(u128 a, u128 b, u128 t){ u128 r; for(int i=0;i<4;i++) r._u32[i]=(uint32_t)(((uint64_t)(t._u32[i]&1u)+a._u32[i]+b._u32[i])>>32); return r; }

/* ---- remaining SPU ISA ops (RPCS3 SPUInterpreter: EQV/ABSDB/AVGB/MPYHHA/
 * MPYHHAU/DFCGT/DFCMGT/XORBI/DFTSV). Completes the lifter's opcode coverage. ---- */
static inline u128 spu_eqv(u128 a, u128 b)   { u128 r; for(int i=0;i<4;i++) r._u32[i]=~(a._u32[i]^b._u32[i]); return r; }
static inline u128 spu_xorbi(u128 a, int32_t imm){ u128 r; for(int i=0;i<16;i++) r._u8[i]=(uint8_t)(a._u8[i]^(uint8_t)imm); return r; }
static inline u128 spu_absdb(u128 a, u128 b)  { u128 r; for(int i=0;i<16;i++){ uint8_t x=a._u8[i],y=b._u8[i]; r._u8[i]=(uint8_t)(x>y?x-y:y-x); } return r; }
static inline u128 spu_avgb(u128 a, u128 b)   { u128 r; for(int i=0;i<16;i++) r._u8[i]=(uint8_t)(((uint32_t)a._u8[i]+(uint32_t)b._u8[i]+1u)>>1); return r; }
/* mpyhha/mpyhhau: high-16 x high-16, ACCUMULATE into rt (3-register). */
static inline u128 spu_mpyhha(u128 a, u128 b, u128 t)  { u128 r; for(int i=0;i<4;i++) r._s32[i]=t._s32[i]+(int32_t)a._s16[2*i+1]*(int32_t)b._s16[2*i+1]; return r; }
static inline u128 spu_mpyhhau(u128 a, u128 b, u128 t) { u128 r; for(int i=0;i<4;i++) r._u32[i]=t._u32[i]+(uint32_t)a._u16[2*i+1]*(uint32_t)b._u16[2*i+1]; return r; }
/* double compare greater (RPCS3 stubs these; sane impl) -> per-lane mask. */
static inline u128 spu_dfcgt(u128 a, u128 b)  { u128 r; SPU__DP_BEGIN2(a, b); for(int i=0;i<2;i++){ uint64_t m=(spu__dget(a,i)>spu__dget(b,i))?~0ull:0ull; r._u32[i*2]=(uint32_t)(m>>32); r._u32[i*2+1]=(uint32_t)m; } SPU__DP_END(r); return r; }
static inline u128 spu_dfcmgt(u128 a, u128 b) { u128 r; SPU__DP_BEGIN2(a, b); for(int i=0;i<2;i++){ double x=spu__dget(a,i),y=spu__dget(b,i); if(x<0)x=-x; if(y<0)y=-y; uint64_t m=(x>y)?~0ull:0ull; r._u32[i*2]=(uint32_t)(m>>32); r._u32[i*2+1]=(uint32_t)m; } SPU__DP_END(r); return r; }
/* dftsv: double test special value -- RPCS3 stubs (fatal); 0 = no special. */
static inline u128 spu_dftsv(u128 a, int32_t imm){ (void)a; (void)imm; u128 r; memset(&r,0,sizeof r); return r; }

/* ---- Phase 2: register-variable shifts/rotates ---- */
static inline u128 spu_shl_ref(u128 a, u128 b)   { u128 r; for(int i=0;i<4;i++){ uint32_t sh=b._u32[i]&0x3F; r._u32[i]=(sh>31)?0:(a._u32[i]<<sh); } return r; }
static inline u128 spu_shlh(u128 a, u128 b)  { u128 r; for(int i=0;i<8;i++){ uint32_t sh=b._u16[i]&0x1F; r._u16[i]=(sh>15)?0:(uint16_t)(a._u16[i]<<sh); } return r; }
static inline u128 spu_rot_ref(u128 a, u128 b)   { u128 r; for(int i=0;i<4;i++){ uint32_t sh=b._u32[i]&31; r._u32[i]= sh ? ((a._u32[i]<<sh)|(a._u32[i]>>(32-sh))) : a._u32[i]; } return r; }
static inline u128 spu_roth(u128 a, u128 b)  { u128 r; for(int i=0;i<8;i++){ uint32_t sh=b._u16[i]&15; r._u16[i]= sh ? (uint16_t)((a._u16[i]<<sh)|(a._u16[i]>>(16-sh))) : a._u16[i]; } return r; }
static inline u128 spu_shlqbi_ref(u128 a, u128 b){ int sh=b._u32[0]&7; if(!sh) return a;
    uint64_t hi=((uint64_t)a._u32[0]<<32)|a._u32[1], lo=((uint64_t)a._u32[2]<<32)|a._u32[3];
    uint64_t nhi=(hi<<sh)|(lo>>(64-sh)), nlo=(lo<<sh);
    u128 r; r._u32[0]=(uint32_t)(nhi>>32); r._u32[1]=(uint32_t)nhi; r._u32[2]=(uint32_t)(nlo>>32); r._u32[3]=(uint32_t)nlo; return r; }
static inline u128 spu_rotqbi_ref(u128 a, u128 b){ int sh=b._u32[0]&7; if(!sh) return a;
    uint64_t hi=((uint64_t)a._u32[0]<<32)|a._u32[1], lo=((uint64_t)a._u32[2]<<32)|a._u32[3];
    uint64_t nhi=(hi<<sh)|(lo>>(64-sh)), nlo=(lo<<sh)|(hi>>(64-sh));
    u128 r; r._u32[0]=(uint32_t)(nhi>>32); r._u32[1]=(uint32_t)nhi; r._u32[2]=(uint32_t)(nlo>>32); r._u32[3]=(uint32_t)nlo; return r; }
static inline u128 spu_shlqby_ref(u128 a, u128 b){ int sh=b._u32[0]&0x1F; u128 r=spu_zero(); if(sh>=16) return r; for(int i=0;i<16;i++){ int s=i+sh; if(s<16) r._u8[SPU_W(i)]=a._u8[SPU_W(s)]; } return r; }
static inline u128 spu_rotqby_ref(u128 a, u128 b){ int sh=b._u32[0]&0x0F; u128 r; for(int i=0;i<16;i++) r._u8[SPU_W(i)]=a._u8[SPU_W((i+sh)&0x0F)]; return r; }
static inline u128 spu_shlqbybi_ref(u128 a, u128 b){ int sh=(b._u32[0]>>3)&0x1F; u128 r=spu_zero(); if(sh>=16) return r; for(int i=0;i<16;i++){ int s=i+sh; if(s<16) r._u8[SPU_W(i)]=a._u8[SPU_W(s)]; } return r; }
static inline u128 spu_rotqbybi_ref(u128 a, u128 b){ int sh=(b._u32[0]>>3)&0x0F; u128 r; for(int i=0;i<16;i++) r._u8[SPU_W(i)]=a._u8[SPU_W((i+sh)&0x0F)]; return r; }
#if SPU_SIMD_X86 && defined(__SSSE3__)
SPU_FORCEINLINE u128 spu_shlqby(u128 a, u128 b)   { return spu__qby_ctl(a, spu__qby_shf[31 + (b._u32[0] & 0x1Fu)]); }
SPU_FORCEINLINE u128 spu_rotqby(u128 a, u128 b)   { return spu__qby_ctl(a, spu__qby_rot[b._u32[0] & 0x0Fu]); }
SPU_FORCEINLINE u128 spu_shlqbybi(u128 a, u128 b) { return spu__qby_ctl(a, spu__qby_shf[31 + ((b._u32[0] >> 3) & 0x1Fu)]); }
SPU_FORCEINLINE u128 spu_rotqbybi(u128 a, u128 b) { return spu__qby_ctl(a, spu__qby_rot[(b._u32[0] >> 3) & 0x0Fu]); }
#else
static inline u128 spu_shlqby(u128 a, u128 b)   { return spu_shlqby_ref(a, b); }
static inline u128 spu_rotqby(u128 a, u128 b)   { return spu_rotqby_ref(a, b); }
static inline u128 spu_shlqbybi(u128 a, u128 b) { return spu_shlqbybi_ref(a, b); }
static inline u128 spu_rotqbybi(u128 a, u128 b) { return spu_rotqbybi_ref(a, b); }
#endif

/* ---- Phase 2: rotmahi ---- */
static inline u128 spu_rotmahi(u128 a, int i7) { u128 r; int sh=(0-i7)&0x1F; for(int i=0;i<8;i++) r._s16[i]=(sh>15)?(a._s16[i]>>15):(a._s16[i]>>sh); return r; }

/* ---- Phase 2: byte/half immediate compares ---- */
static inline u128 spu_ceqbi_ref(u128 a, int32_t imm)  { u128 r; uint8_t v=(uint8_t)imm; for(int i=0;i<16;i++) r._u8[i]=(a._u8[i]==v)?0xFFu:0; return r; }
static inline u128 spu_ceqhi_ref(u128 a, int32_t imm)  { u128 r; int16_t v=(int16_t)imm; for(int i=0;i<8;i++) r._u16[i]=(a._s16[i]==v)?0xFFFFu:0; return r; }
static inline u128 spu_clgtbi_ref(u128 a, int32_t imm) { u128 r; uint8_t v=(uint8_t)imm; for(int i=0;i<16;i++) r._u8[i]=(a._u8[i]>v)?0xFFu:0; return r; }
static inline u128 spu_clgthi_ref(u128 a, int32_t imm) { u128 r; uint16_t v=(uint16_t)imm; for(int i=0;i<8;i++) r._u16[i]=(a._u16[i]>v)?0xFFFFu:0; return r; }
static inline u128 spu_cgthi_ref(u128 a, int32_t imm)  { u128 r; int16_t v=(int16_t)imm; for(int i=0;i<8;i++) r._u16[i]=(a._s16[i]>v)?0xFFFFu:0; return r; }
static inline u128 spu_cgtbi_ref(u128 a, int32_t imm)  { u128 r; int8_t v=(int8_t)imm; for(int i=0;i<16;i++) r._u8[i]=(a._s8[i]>v)?0xFFu:0; return r; }
#if SPU_SIMD_X86
/* Forced inline: clang left ~150 of these as real calls in the largest
 * lifted functions. Unsigned compares flip the sign bit of both sides. */
SPU_FORCEINLINE u128 spu_ceqbi(u128 a, int32_t imm)  { return spu__u(_mm_cmpeq_epi8(spu__v(a), _mm_set1_epi8((char)imm))); }
SPU_FORCEINLINE u128 spu_ceqhi(u128 a, int32_t imm)  { return spu__u(_mm_cmpeq_epi16(spu__v(a), _mm_set1_epi16((short)imm))); }
SPU_FORCEINLINE u128 spu_cgtbi(u128 a, int32_t imm)  { return spu__u(_mm_cmpgt_epi8(spu__v(a), _mm_set1_epi8((char)imm))); }
SPU_FORCEINLINE u128 spu_cgthi(u128 a, int32_t imm)  { return spu__u(_mm_cmpgt_epi16(spu__v(a), _mm_set1_epi16((short)imm))); }
SPU_FORCEINLINE u128 spu_clgtbi(u128 a, int32_t imm) {
    return spu__u(_mm_cmpgt_epi8(_mm_xor_si128(spu__v(a), _mm_set1_epi8((char)0x80)), _mm_set1_epi8((char)(imm ^ 0x80))));
}
SPU_FORCEINLINE u128 spu_clgthi(u128 a, int32_t imm) {
    return spu__u(_mm_cmpgt_epi16(_mm_xor_si128(spu__v(a), _mm_set1_epi16((short)0x8000)), _mm_set1_epi16((short)(imm ^ 0x8000))));
}
#else
static inline u128 spu_ceqbi(u128 a, int32_t imm)  { return spu_ceqbi_ref(a, imm); }
static inline u128 spu_ceqhi(u128 a, int32_t imm)  { return spu_ceqhi_ref(a, imm); }
static inline u128 spu_clgtbi(u128 a, int32_t imm) { return spu_clgtbi_ref(a, imm); }
static inline u128 spu_clgthi(u128 a, int32_t imm) { return spu_clgthi_ref(a, imm); }
static inline u128 spu_cgthi(u128 a, int32_t imm)  { return spu_cgthi_ref(a, imm); }
static inline u128 spu_cgtbi(u128 a, int32_t imm)  { return spu_cgtbi_ref(a, imm); }
#endif

/* ---- Phase 2: misc one-offs ---- */
static inline u128 spu_fscrrd(u128 a) { (void)a; return spu_zero(); }
static inline u128 spu_gb_ref(u128 a) {
    uint32_t v = ((a._u32[0]&1)<<3)|((a._u32[1]&1)<<2)|((a._u32[2]&1)<<1)|(a._u32[3]&1);
    u128 r = spu_zero(); r._u32[0]=v; return r;
}
static inline u128 spu_gbh_ref(u128 a) {
    /* gather LSB of each SPU halfword H into bit (7-H). SPU halfword H maps to
     * our _u16[H^1] (the within-word halfword swap of the value layout). */
    uint32_t v=0; for(int i=0;i<8;i++) v |= ((uint32_t)(a._u16[i^1]&1) << (7-i));
    u128 r = spu_zero(); r._u32[0]=v; return r;
}
/* gather LSB of each SPU byte i into bit (15-i); exact inverse of spu_fsmb.
 * SPU byte i lives at our _u8[SPU_W(i)] (byte-reversed within each word). */
static inline u128 spu_gbb_ref(u128 a) {
    uint32_t v=0; for(int i=0;i<16;i++) v |= ((uint32_t)(a._u8[SPU_W(i)]&1) << (15-i));
    u128 r = spu_zero(); r._u32[0]=v; return r;
}
#if SPU_SIMD_X86 && defined(__SSSE3__)
/* Order the units so result bit p is the unit's LSB at host byte p (SPU unit
 * 7-p / 15-p, host byte via SPU_W), move each LSB to its byte's top bit and
 * take pmovmskb. gb: words reversed, movmskps. */
SPU_FORCEINLINE u128 spu_gb(u128 a) {
    const int v = _mm_movemask_ps(spu__f(_mm_slli_epi32(_mm_shuffle_epi32(spu__v(a), _MM_SHUFFLE(0, 1, 2, 3)), 31)));
    return spu__u(_mm_cvtsi32_si128(v));
}
SPU_FORCEINLINE u128 spu_gbh(u128 a) {
    const __m128i c = _mm_setr_epi8(12, 14, 8, 10, 4, 6, 0, 2, -128, -128, -128, -128, -128, -128, -128, -128);
    const int v = _mm_movemask_epi8(_mm_slli_epi16(_mm_shuffle_epi8(spu__v(a), c), 7));
    return spu__u(_mm_cvtsi32_si128(v));
}
SPU_FORCEINLINE u128 spu_gbb(u128 a) {
    const __m128i c = _mm_setr_epi8(12, 13, 14, 15, 8, 9, 10, 11, 4, 5, 6, 7, 0, 1, 2, 3);
    const int v = _mm_movemask_epi8(_mm_slli_epi16(_mm_shuffle_epi8(spu__v(a), c), 7));
    return spu__u(_mm_cvtsi32_si128(v));
}
#else
static inline u128 spu_gb(u128 a) { return spu_gb_ref(a); }
static inline u128 spu_gbh(u128 a) { return spu_gbh_ref(a); }
static inline u128 spu_gbb(u128 a) { return spu_gbb_ref(a); }
#endif
static inline u128 spu_cg(u128 a, u128 b)   { u128 r; for(int i=0;i<4;i++) r._u32[i]=(uint32_t)(((uint64_t)a._u32[i]+(uint64_t)b._u32[i])>>32); return r; }
/* sumb: sum the 4 bytes of each word. Per CBEA, RT halfword 2i (the HIGH half of
 * word i) = sum of RB's 4 bytes of word i; halfword 2i+1 (LOW half) = sum of RA's
 * 4 bytes of word i. Computed on word VALUES so byte order is irrelevant. */
static inline u128 spu_sumb_ref(u128 a, u128 b) {
    u128 r;
    for(int i=0;i<4;i++) {
        uint32_t wa=a._u32[i], wb=b._u32[i];
        uint32_t sa=((wa>>24)&0xFF)+((wa>>16)&0xFF)+((wa>>8)&0xFF)+(wa&0xFF);
        uint32_t sb=((wb>>24)&0xFF)+((wb>>16)&0xFF)+((wb>>8)&0xFF)+(wb&0xFF);
        r._u32[i]=(sb<<16)|sa;
    }
    return r;
}
#if SPU_SIMD_X86 && defined(__SSSE3__)
SPU_FORCEINLINE __m128i spu__sum4b(__m128i x) {      /* sum of each word's 4 bytes */
    return _mm_madd_epi16(_mm_maddubs_epi16(x, _mm_set1_epi8(1)), _mm_set1_epi16(1));
}
SPU_FORCEINLINE u128 spu_sumb(u128 a, u128 b) {
    return spu__u(_mm_or_si128(_mm_slli_epi32(spu__sum4b(spu__v(b)), 16), spu__sum4b(spu__v(a))));
}
#else
static inline u128 spu_sumb(u128 a, u128 b) { return spu_sumb_ref(a, b); }
#endif
/* Borrow generate: carry-out of (b + ~a + 1) == (b >= a unsigned ? 1 : 0).
 * The subtract-side sibling of cg; pairs with sf/sfx for extended subtraction. */
static inline u128 spu_bg(u128 a, u128 b)   { u128 r; for(int i=0;i<4;i++) r._u32[i]=(uint32_t)(((uint64_t)b._u32[i]+(uint64_t)(~a._u32[i])+1u)>>32); return r; }
static inline u128 spu_addx(u128 a, u128 b, u128 t) { u128 r; for(int i=0;i<4;i++) r._u32[i]=a._u32[i]+b._u32[i]+(t._u32[i]&1); return r; }
/* LE host: high half of word i = _s16[2i+1], low half = _s16[2i]. */
static inline u128 spu_mpyh_ref(u128 a, u128 b) { u128 r; for(int i=0;i<4;i++) r._s32[i]=((int32_t)a._s16[2*i+1] * (int32_t)b._s16[2*i]) << 16; return r; }
static inline u128 spu_mpyhh_ref(u128 a, u128 b){ u128 r; for(int i=0;i<4;i++) r._s32[i]=(int32_t)a._s16[2*i+1] * (int32_t)b._s16[2*i+1]; return r; }
static inline u128 spu_mpys_ref(u128 a, u128 b) { u128 r; for(int i=0;i<4;i++){ int32_t p=(int32_t)a._s16[2*i]*(int32_t)b._s16[2*i]; r._s32[i]=(int16_t)(p>>16); } return r; }
static inline u128 spu_mpyui_ref(u128 a, int32_t imm) { u128 r; for(int i=0;i<4;i++) r._u32[i]=(uint32_t)a._u16[2*i]*(uint32_t)(uint16_t)imm; return r; }
#if SPU_SIMD_X86
/* 16 x 16 -> 32 multiplies of word halves. pmaddwd multiplies signed
 * halfwords and adds each word's two products; with one factor's other half
 * zero it is one exact product. The unsigned forms use pmulld (SSE4.1) on
 * zero-extended halves: the product fits in 32 bits. Host word i = SPU word i;
 * its low halfword (bits 0-15) is the SPU's "low" half. */
SPU_FORCEINLINE __m128i spu__lo16(__m128i x) {           /* low half of each word, zero-extended */
#  if defined(__SSE4_1__)
    return _mm_blend_epi16(x, _mm_setzero_si128(), 0xAA);
#  else
    return _mm_srli_epi32(_mm_slli_epi32(x, 16), 16);
#  endif
}
SPU_FORCEINLINE u128 spu_mpy(u128 a, u128 b)  { return spu__u(_mm_madd_epi16(spu__lo16(spu__v(a)), spu__v(b))); }
SPU_FORCEINLINE u128 spu_mpya(u128 a, u128 b, u128 c) { return spu__u(_mm_add_epi32(_mm_madd_epi16(spu__lo16(spu__v(a)), spu__v(b)), spu__v(c))); }
SPU_FORCEINLINE u128 spu_mpyi(u128 a, int32_t imm) { return spu__u(_mm_madd_epi16(spu__v(a), spu__k((uint32_t)imm & 0xFFFFu))); }
SPU_FORCEINLINE u128 spu_mpyh(u128 a, u128 b) { return spu__u(_mm_slli_epi32(_mm_madd_epi16(_mm_srli_epi32(spu__v(a), 16), spu__v(b)), 16)); }
SPU_FORCEINLINE u128 spu_mpyhh(u128 a, u128 b) { return spu__u(_mm_madd_epi16(_mm_srli_epi32(spu__v(a), 16), _mm_srli_epi32(spu__v(b), 16))); }
SPU_FORCEINLINE u128 spu_mpys(u128 a, u128 b) { return spu__u(_mm_srai_epi32(_mm_madd_epi16(spu__lo16(spu__v(a)), spu__v(b)), 16)); }
#  if defined(__SSE4_1__)
SPU_FORCEINLINE u128 spu_mpyu(u128 a, u128 b) { return spu__u(_mm_mullo_epi32(spu__lo16(spu__v(a)), spu__lo16(spu__v(b)))); }
SPU_FORCEINLINE u128 spu_mpyui(u128 a, int32_t imm) { return spu__u(_mm_mullo_epi32(spu__lo16(spu__v(a)), spu__k((uint32_t)imm & 0xFFFFu))); }
#  else
static inline u128 spu_mpyu(u128 a, u128 b) { return spu_mpyu_ref(a, b); }
static inline u128 spu_mpyui(u128 a, int32_t imm) { return spu_mpyui_ref(a, imm); }
#  endif
#else
static inline u128 spu_mpy(u128 a, u128 b)  { return spu_mpy_ref(a, b); }
static inline u128 spu_mpya(u128 a, u128 b, u128 c) { return spu_mpya_ref(a, b, c); }
static inline u128 spu_mpyi(u128 a, int32_t imm) { return spu_mpyi_ref(a, imm); }
static inline u128 spu_mpyh(u128 a, u128 b) { return spu_mpyh_ref(a, b); }
static inline u128 spu_mpyhh(u128 a, u128 b) { return spu_mpyhh_ref(a, b); }
static inline u128 spu_mpys(u128 a, u128 b) { return spu_mpys_ref(a, b); }
static inline u128 spu_mpyu(u128 a, u128 b) { return spu_mpyu_ref(a, b); }
static inline u128 spu_mpyui(u128 a, int32_t imm) { return spu_mpyui_ref(a, imm); }
#endif
static inline u128 spu_fcmeq_ref(u128 a, u128 b){ u128 r; for(int i=0;i<4;i++) r._u32[i]=(spu__fxmag(a._u32[i])==spu__fxmag(b._u32[i]))?0xFFFFFFFFu:0; return r; }
static inline u128 spu_fcmgt_ref(u128 a, u128 b){ u128 r; for(int i=0;i<4;i++) r._u32[i]=(spu__fxmag(a._u32[i])>spu__fxmag(b._u32[i]))?0xFFFFFFFFu:0; return r; }
#if SPU_SIMD_X86
#  if defined(SPU_HELPERS_FP_RZDAZ)
SPU__FCMP(fcmeq, SPU__FX_ABS, _mm_cmpeq_ps)
SPU__FCMP(fcmgt, SPU__FX_ABS, _mm_cmpgt_ps)
#    undef SPU__FCMP
#    undef SPU__FX_ID
#    undef SPU__FX_ABS
#    undef SPU__CMP_OPAQUE
#  else
SPU_FORCEINLINE u128 spu_fcmeq(u128 a, u128 b) { return spu__u(spu__fcmeq_i(spu__v(a), spu__v(b))); }
SPU_FORCEINLINE u128 spu_fcmgt(u128 a, u128 b) { return spu__u(spu__fcmgt_i(spu__v(a), spu__v(b))); }
#  endif
#else
static inline u128 spu_fcmeq(u128 a, u128 b) { return spu_fcmeq_ref(a, b); }
static inline u128 spu_fcmgt(u128 a, u128 b) { return spu_fcmgt_ref(a, b); }
#endif
static const uint32_t spu_frest_fraction_lut[32] = {
    0x7FFBE0, 0x7F87A6, 0x70EF72, 0x708B40, 0x638B12, 0x633AEA, 0x5792C4, 0x574AA0,
    0x4CCA7E, 0x4C9262, 0x430A44, 0x42D62A, 0x3A2E12, 0x39FDFA, 0x3215E4, 0x31F1D2,
    0x2AA9BE, 0x2A85AC, 0x23D59A, 0x23BD8E, 0x1D8576, 0x1D8576, 0x17AD5A, 0x17AD5A,
    0x124543, 0x124543, 0x0D392D, 0x0D392D, 0x08851A, 0x08851A, 0x041D07, 0x041D07
};

static const uint32_t spu_frsqest_fraction_lut[64] = {
    0x350160, 0x34E954, 0x2F993D, 0x2F993D, 0x2AA523, 0x2AA523, 0x26190D, 0x26190D,
    0x21E4F9, 0x21E4F9, 0x1E00E9, 0x1E00E9, 0x1A5CD9, 0x1A5CD9, 0x16F8CB, 0x16F8CB,
    0x13CCC0, 0x13CCC0, 0x10CCB3, 0x10CCB3, 0x0E00AA, 0x0E00AA, 0x0B58A1, 0x0B58A1,
    0x08D498, 0x08D498, 0x067491, 0x067491, 0x043089, 0x043089, 0x020C83, 0x020C83,
    0x7FFDF4, 0x7FD1DE, 0x7859C8, 0x783DBA, 0x71559C, 0x71559C, 0x6AE57C, 0x6AE57C,
    0x64F561, 0x64F561, 0x5F7149, 0x5F7149, 0x5A4D33, 0x5A4D33, 0x55811F, 0x55811F,
    0x51050F, 0x51050F, 0x4CC8FE, 0x4CC8FE, 0x48D0F0, 0x48D0F0, 0x4510E4, 0x4510E4,
    0x4180D7, 0x4180D7, 0x3E24CC, 0x3E24CC, 0x3AF4C3, 0x3AF4C3, 0x37E8BA, 0x37E8BA
};

static inline u128 spu_frsqest_ref(u128 a) {
    u128 r;
    for (int i = 0; i < 4; i++) {
        uint32_t bits = a._u32[i];
        uint32_t exp  = (bits >> 23) & 0xFFu;
        uint32_t frac_idx = (bits >> 18) & 0x3Fu;
        uint32_t rexp = (exp == 0u) ? 0xFFu : (190u - (exp + 1u) / 2u);
        uint32_t fraction = spu_frsqest_fraction_lut[frac_idx];
        uint32_t out = (rexp << 23) | (fraction & 0x7FFFFFu);
        memcpy(&r._f32[i], &out, sizeof out);
    }
    return r;
}
/* frest: reciprocal estimate (refined by the following spu_fi Newton step).
 * Full-precision 1/x is exact after fi and >= HW-estimate accuracy. */
static inline u128 spu_frest_ref(u128 a) {
    u128 r;
    for (int i = 0; i < 4; i++) {
        uint32_t bits = a._u32[i];
        uint32_t sign = bits & 0x80000000u;
        uint32_t exp  = (bits >> 23) & 0xFFu;
        uint32_t frac_idx = (bits >> 18) & 0x1Fu;
        uint32_t out;
        if (exp == 0u) {
            /* zero or denormal operand: ISA p.215 "1/0 is defined to give the
             * maximum SPU single-precision extended-range fp number", sign of
             * the (zero) input preserved. Same bucket for true denormals
             * (their biased exponent field is also 0). */
            out = sign | 0x7FFFFFFFu;
        } else {
            /* result biased exponent = 253 - input biased exponent (253 =
             * 2*127-1, i.e. reciprocal negates the unbiased exponent),
             * clamped to 0 on underflow (ISA p.215 "Big: if |x|>=2^126,
             * 1/x underflows to zero"). Verified bit-exact against RPCS3's
             * raw 256-entry spu_frest_exponent_lut for all 256 inputs. */
            uint32_t rexp = (exp >= 253u) ? 0u : (253u - exp);
            uint32_t fraction = spu_frest_fraction_lut[frac_idx];
            out = sign | (rexp << 23) | (fraction & 0x7FFFFFu);
        }
        memcpy(&r._f32[i], &out, sizeof out);
    }
    return r;
}

#if SPU_SIMD_X86 && defined(__AVX2__)
/* The estimates as integer SIMD, the fraction tables read with one gather.
 * E = exponent field, from shifts (no mask constants). frest: result exponent
 * 253 - E saturated at 0 (psubusw: E sits in the low halfword), E == 0 gives
 * the sign-preserving 0x7FFFFFFF (all 31 magnitude bits ORed in). frsqest:
 * 190 - (E + 1) / 2 (pavgw rounds up), 0xFF when E == 0, sign cleared.
 * The tables' entries are below 2^23, so their 0x7FFFFF mask is a no-op.
 * x86-64-v4 reads them with two-table permutes instead (vpermi2d: 32 entries
 * per zmm pair; it uses index bits 4:0 only, so A >> 18 is the frest index as
 * it is): on Zen 4/5 ~4x the throughput of the gather at a third of its
 * latency, and no Gather Data Sampling microcode penalty on Intel. */
#  if SPU__AVX512
SPU_FORCEINLINE __m128i spu__frest_fr(__m128i A) {
    return _mm512_castsi512_si128(_mm512_permutex2var_epi32(_mm512_loadu_si512(spu_frest_fraction_lut),
        _mm512_zextsi128_si512(_mm_srli_epi32(A, 18)), _mm512_loadu_si512(spu_frest_fraction_lut + 16)));
}
SPU_FORCEINLINE __m128i spu__frsqest_fr(__m128i A) {      /* index bits 4:0 = A[22:18], bit 5 = A[23] */
    const __m512i I = _mm512_zextsi128_si512(_mm_srli_epi32(A, 18));
    const __m512i lo = _mm512_permutex2var_epi32(_mm512_loadu_si512(spu_frsqest_fraction_lut), I,
                                                 _mm512_loadu_si512(spu_frsqest_fraction_lut + 16));
    const __m512i hi = _mm512_permutex2var_epi32(_mm512_loadu_si512(spu_frsqest_fraction_lut + 32), I,
                                                 _mm512_loadu_si512(spu_frsqest_fraction_lut + 48));
    return _mm512_castsi512_si128(_mm512_mask_mov_epi32(lo, (__mmask16)_mm_test_epi32_mask(A, spu__k(0x00800000u)), hi));
}
#  else
SPU_FORCEINLINE __m128i spu__frest_fr(__m128i A) {
    return _mm_i32gather_epi32((const int*)spu_frest_fraction_lut, _mm_srli_epi32(_mm_slli_epi32(A, 9), 27), 4);
}
SPU_FORCEINLINE __m128i spu__frsqest_fr(__m128i A) {
    return _mm_i32gather_epi32((const int*)spu_frsqest_fraction_lut, _mm_srli_epi32(_mm_slli_epi32(A, 8), 26), 4);
}
#  endif
SPU_FORCEINLINE u128 spu_frest(u128 a) {
    const __m128i A = spu__v(a);
    const __m128i E = _mm_srli_epi32(_mm_slli_epi32(A, 1), 24);
    const __m128i fr = spu__frest_fr(A);
    const __m128i ex = _mm_slli_epi32(_mm_subs_epu16(spu__k(253u), E), 23);
    const __m128i z = _mm_srli_epi32(_mm_cmpeq_epi32(E, _mm_setzero_si128()), 1);
    return spu__u(_mm_or_si128(_mm_or_si128(ex, fr), _mm_or_si128(z, _mm_and_si128(A, spu__k(0x80000000u)))));
}
SPU_FORCEINLINE u128 spu_frsqest(u128 a) {
    const __m128i A = spu__v(a);
    const __m128i E = _mm_srli_epi32(_mm_slli_epi32(A, 1), 24);
    const __m128i fr = spu__frsqest_fr(A);
    const __m128i ex = _mm_or_si128(_mm_sub_epi32(spu__k(190u), _mm_avg_epu16(E, _mm_setzero_si128())),
                                    _mm_srli_epi32(_mm_cmpeq_epi32(E, _mm_setzero_si128()), 24));
    return spu__u(_mm_or_si128(_mm_slli_epi32(ex, 23), fr));
}
#else
static inline u128 spu_frest(u128 a) { return spu_frest_ref(a); }
static inline u128 spu_frsqest(u128 a) { return spu_frsqest_ref(a); }
#endif

/* ---- Phase 3: sign extension ----
 * LE host: low sub-lane = _u8[2i] / _s16[2i] / _s32[2i] (the byte/half/word
 * at the *lower* storage address). Same caveat as the mpy family. */
static inline u128 spu_xsbh_ref(u128 a) { u128 r; for(int i=0;i<8;i++) r._s16[i] = (int8_t)a._u8[2*i]; return r; }
static inline u128 spu_xshw_ref(u128 a) { u128 r; for(int i=0;i<4;i++) r._s32[i] = (int16_t)a._s16[2*i]; return r; }
#if SPU_SIMD_X86
SPU_FORCEINLINE u128 spu_xsbh(u128 a) { return spu__u(_mm_srai_epi16(_mm_slli_epi16(spu__v(a), 8), 8)); }
SPU_FORCEINLINE u128 spu_xshw(u128 a) { return spu__u(_mm_srai_epi32(_mm_slli_epi32(spu__v(a), 16), 16)); }
#else
static inline u128 spu_xsbh(u128 a) { return spu_xsbh_ref(a); }
static inline u128 spu_xshw(u128 a) { return spu_xshw_ref(a); }
#endif
/* xswd: rt.doubleword[d] = sign_extend_64(ra.word[2d+1]) -- the ODD word of
 * each doubleword, because that is the low half in big-endian order.
 *
 * This read the EVEN words (2d) and wrote the result through _s64, which is a
 * host little-endian lane: writing it puts the value in _u32[2d] (SPU word 2d,
 * the HIGH half) and the sign fill in _u32[2d+1]. Both halves were therefore
 * wrong, and the common case -- a small positive value -- came out as ZERO.
 *
 * You Don't Know Jack's FMOD mixer hit exactly that: a compiler-generated
 * 64-bit multiply helper received `1 * 0` instead of `1 * 16`, so the mixer's
 * block count was zero and it stopped on its own assert. Unlike its siblings
 * xsbh/xshw, whose source and destination swaps cancel, nothing cancels here.
 * Write the two words explicitly. */
static inline u128 spu_xswd_ref(u128 a) {
    u128 r;
    for (int d = 0; d < 2; d++) {
        int32_t v = (int32_t)a._u32[2*d + 1];
        r._u32[2*d]     = (uint32_t)(v >> 31);   /* sign fill (high word) */
        r._u32[2*d + 1] = (uint32_t)v;           /* value      (low word) */
    }
    return r;
}

#if SPU_SIMD_X86
SPU_FORCEINLINE u128 spu_xswd(u128 a) {             /* {sign(w1), w1, sign(w3), w3} */
    const __m128i o = _mm_shuffle_epi32(spu__v(a), _MM_SHUFFLE(3, 1, 3, 1));
    return spu__u(_mm_unpacklo_epi32(_mm_srai_epi32(o, 31), o));
}
#else
static inline u128 spu_xswd(u128 a) { return spu_xswd_ref(a); }
#endif

/* ---- Phase 3: OR across ---- */
static inline u128 spu_orx(u128 a) {
    u128 r = spu_zero();
    r._u32[0] = a._u32[0] | a._u32[1] | a._u32[2] | a._u32[3];
    return r;
}

/* ---- Phase 3: form-select mask from bits ---- */
static inline u128 spu_fsm(u128 a) {
    u128 r; uint32_t v = a._u32[0] & 0xF;
    for(int i=0;i<4;i++) r._u32[i] = ((v>>(3-i))&1) ? 0xFFFFFFFFu : 0;
    return r;
}
/* fsmh: per-halfword mask from 8 bits. SPU halfword H <- bit (7-H); store at
 * our _u16[H^1] (within-word halfword swap of the value layout). Per-halfword
 * both bytes are identical so byte order within a halfword is irrelevant, but
 * the halfword ORDER within each word must be swapped. */
static inline u128 spu_fsmh(u128 a) {
    u128 r; uint32_t v = a._u32[0] & 0xFF;
    for(int i=0;i<8;i++) r._u16[i^1] = ((v>>(7-i))&1) ? 0xFFFFu : 0;
    return r;
}
/* fsmb/fsmbi: per-byte mask from 16 bits. SPU byte position P <- bit (15-P);
 * store at our _u8[SPU_W(P)] (byte-reversed within each word). A bit set at SPU
 * byte P must land at our _u8[SPU_W(P)] so that downstream word arithmetic (e.g.
 * andbi(fsmbi(0x101),-128) building a +0x80 EA offset in the low byte of words
 * 1,3) places the value in the correct byte lane. Raw _u8[P] would put 0x80 in
 * the high byte (bit 31) instead -> wrong DMA EA. */
static inline u128 spu_fsmb(u128 a) {
    u128 r; uint32_t v = a._u32[0] & 0xFFFF;
    for(int i=0;i<16;i++) r._u8[SPU_W(i)] = ((v>>(15-i))&1) ? 0xFFu : 0;
    return r;
}
static inline u128 spu_fsmbi(int32_t imm) {
    u128 r; uint32_t v = imm & 0xFFFF;
    for(int i=0;i<16;i++) r._u8[SPU_W(i)] = ((v>>(15-i))&1) ? 0xFFu : 0;
    return r;
}

/* ---- Phase 3: constant generators (insertion shuffle patterns) ---- */
/* Generate-controls (cbd/chd/cwd/cdd) — insertion selectors for the (now
 * SPU-byte-correct) shufb. Each builds a control in TRUE SPU byte order: the
 * base selects b's SPU byte t at result SPU byte t (selector 0x10+t), and the
 * insert positions select a's preferred scalar bytes -- SPU byte 3 for a byte
 * (selector 0x03), SPU bytes 2,3 for a halfword (0x02,0x03), SPU bytes 0..3 for
 * a word, 0..7 for a doubleword. Every store is mapped through SPU_W to land at
 * the right host index. Verified to compose correctly with the fixed shufb for
 * both cbd-generated and immediate/LS-constant controls. */
static inline u128 spu_cbd_pos_ref(int pos) {
    u128 r; for(int t=0;t<16;t++) r._u8[SPU_W(t)] = (uint8_t)(0x10 + t);
    r._u8[SPU_W(pos & 0xF)] = 0x03;                 /* a's preferred byte = SPU byte 3 */
    return r;
}
static inline u128 spu_chd_pos_ref(int pos) {
    u128 r; for(int t=0;t<16;t++) r._u8[SPU_W(t)] = (uint8_t)(0x10 + t);
    int p = (pos & 0xF) & ~1;                       /* SPU halfword byte positions p, p+1 */
    r._u8[SPU_W(p)]   = 0x02;                        /* a SPU byte 2 (hi byte of preferred hw) */
    r._u8[SPU_W(p+1)] = 0x03;                        /* a SPU byte 3 (lo byte) */
    return r;
}
static inline u128 spu_cwd_pos_ref(int pos) {
    u128 r; for(int t=0;t<16;t++) r._u8[SPU_W(t)] = (uint8_t)(0x10 + t);
    int p = (pos & 0xF) & ~3;
    for(int k=0;k<4;k++) r._u8[SPU_W(p+k)] = (uint8_t)k;   /* a SPU bytes 0..3 (preferred word) */
    return r;
}
static inline u128 spu_cdd_pos_ref(int pos) {
    u128 r; for(int t=0;t<16;t++) r._u8[SPU_W(t)] = (uint8_t)(0x10 + t);
    int p = (pos & 0xF) & ~7;
    for(int k=0;k<8;k++) r._u8[SPU_W(p+k)] = (uint8_t)k;   /* a SPU bytes 0..7 (preferred dword) */
    return r;
}
#if SPU_SIMD_X86
/* The same controls without byte stores (a 16-byte reload of byte stores is a
 * store-forwarding stall). Host byte h holds SPU byte t = h^3; the base
 * selector is 0x10+t, and the bytes whose aligned group `key` equals the
 * insert position become base - delta = the inserted selector. */
SPU_FORCEINLINE u128 spu__cXd(int p, __m128i key, __m128i delta) {
    const __m128i base = _mm_setr_epi8(0x13,0x12,0x11,0x10, 0x17,0x16,0x15,0x14, 0x1B,0x1A,0x19,0x18, 0x1F,0x1E,0x1D,0x1C);
    const __m128i m = _mm_cmpeq_epi8(key, _mm_set1_epi8((char)p));
    return spu__u(_mm_sub_epi8(base, _mm_and_si128(m, delta)));
}
SPU_FORCEINLINE u128 spu_cbd_pos(int pos) {         /* SPU byte p <- 0x03 */
    return spu__cXd(pos & 0xF,
        _mm_setr_epi8(3,2,1,0, 7,6,5,4, 11,10,9,8, 15,14,13,12),
        _mm_setr_epi8(0x10,0x0F,0x0E,0x0D, 0x14,0x13,0x12,0x11, 0x18,0x17,0x16,0x15, 0x1C,0x1B,0x1A,0x19));
}
SPU_FORCEINLINE u128 spu_chd_pos(int pos) {         /* SPU bytes p,p+1 <- 0x02,0x03 */
    return spu__cXd(pos & 0xE,
        _mm_setr_epi8(2,2,0,0, 6,6,4,4, 10,10,8,8, 14,14,12,12),
        _mm_setr_epi8(0x10,0x10,0x0E,0x0E, 0x14,0x14,0x12,0x12, 0x18,0x18,0x16,0x16, 0x1C,0x1C,0x1A,0x1A));
}
SPU_FORCEINLINE u128 spu_cwd_pos(int pos) {         /* SPU bytes p..p+3 <- 0x00..0x03 */
    return spu__cXd(pos & 0xC,
        _mm_setr_epi8(0,0,0,0, 4,4,4,4, 8,8,8,8, 12,12,12,12),
        _mm_setr_epi8(0x10,0x10,0x10,0x10, 0x14,0x14,0x14,0x14, 0x18,0x18,0x18,0x18, 0x1C,0x1C,0x1C,0x1C));
}
SPU_FORCEINLINE u128 spu_cdd_pos(int pos) {         /* SPU bytes p..p+7 <- 0x00..0x07 */
    return spu__cXd(pos & 0x8,
        _mm_setr_epi8(0,0,0,0, 0,0,0,0, 8,8,8,8, 8,8,8,8),
        _mm_setr_epi8(0x10,0x10,0x10,0x10, 0x10,0x10,0x10,0x10, 0x18,0x18,0x18,0x18, 0x18,0x18,0x18,0x18));
}
#else
static inline u128 spu_cbd_pos(int pos) { return spu_cbd_pos_ref(pos); }
static inline u128 spu_chd_pos(int pos) { return spu_chd_pos_ref(pos); }
static inline u128 spu_cwd_pos(int pos) { return spu_cwd_pos_ref(pos); }
static inline u128 spu_cdd_pos(int pos) { return spu_cdd_pos_ref(pos); }
#endif
static inline u128 spu_cbd(u128 a, int i7){ return spu_cbd_pos((int)a._u32[0]+i7); }
static inline u128 spu_chd(u128 a, int i7){ return spu_chd_pos((int)a._u32[0]+i7); }
static inline u128 spu_cwd(u128 a, int i7){ return spu_cwd_pos((int)a._u32[0]+i7); }
static inline u128 spu_cdd(u128 a, int i7){ return spu_cdd_pos((int)a._u32[0]+i7); }
static inline u128 spu_cbx(u128 a, u128 b){ return spu_cbd_pos((int)(a._u32[0]+b._u32[0])); }
static inline u128 spu_chx(u128 a, u128 b){ return spu_chd_pos((int)(a._u32[0]+b._u32[0])); }
static inline u128 spu_cwx(u128 a, u128 b){ return spu_cwd_pos((int)(a._u32[0]+b._u32[0])); }
static inline u128 spu_cdx(u128 a, u128 b){ return spu_cdd_pos((int)(a._u32[0]+b._u32[0])); }

/* ---- Phase 3: rotate-and-mask family ---- */
static inline u128 spu_rotm_ref(u128 a, u128 b)   { u128 r; for(int i=0;i<4;i++){ uint32_t sh=(0-b._u32[i])&0x3F; r._u32[i]=(sh>31)?0:(a._u32[i]>>sh); } return r; }
static inline u128 spu_rotma_ref(u128 a, u128 b)  { u128 r; for(int i=0;i<4;i++){ uint32_t sh=(0-b._u32[i])&0x3F; r._s32[i]=(sh>31)?(a._s32[i]>>31):(a._s32[i]>>sh); } return r; }
static inline u128 spu_rothm(u128 a, u128 b)  { u128 r; for(int i=0;i<8;i++){ uint32_t sh=(0-b._u16[i])&0x1F; r._u16[i]=(sh>15)?0:(uint16_t)(a._u16[i]>>sh); } return r; }
static inline u128 spu_rothma(u128 a, u128 b) { u128 r; for(int i=0;i<8;i++){ uint32_t sh=(0-b._u16[i])&0x1F; r._s16[i]=(sh>15)?(a._s16[i]>>15):(a._s16[i]>>sh); } return r; }
static inline u128 spu_rothmi(u128 a, int i7) { u128 r; int sh=(0-i7)&0x1F; for(int i=0;i<8;i++) r._u16[i]=(sh>15)?0:(uint16_t)(a._u16[i]>>sh); return r; }
static inline u128 spu_rotqmbi_ref(u128 a, u128 b)   { int sh=(0-(int)b._u32[0])&7; if(!sh) return a;
    uint64_t hi=((uint64_t)a._u32[0]<<32)|a._u32[1], lo=((uint64_t)a._u32[2]<<32)|a._u32[3];
    uint64_t nlo=(lo>>sh)|(hi<<(64-sh)), nhi=(hi>>sh);
    u128 r; r._u32[0]=(uint32_t)(nhi>>32); r._u32[1]=(uint32_t)nhi; r._u32[2]=(uint32_t)(nlo>>32); r._u32[3]=(uint32_t)nlo; return r; }
static inline u128 spu_rotqmby_ref(u128 a, u128 b)   { int sh=(0-(int)b._u32[0])&0x1F; u128 r=spu_zero(); if(sh>=16) return r; for(int i=0;i<16;i++){ int s=i-sh; if(s>=0) r._u8[SPU_W(i)]=a._u8[SPU_W(s)]; } return r; }
static inline u128 spu_rotqmbybi_ref(u128 a, u128 b) { int sh=(0-((int)b._u32[0]>>3))&0x1F; u128 r=spu_zero(); if(sh>=16) return r; for(int i=0;i<16;i++){ int s=i-sh; if(s>=0) r._u8[SPU_W(i)]=a._u8[SPU_W(s)]; } return r; }
static inline u128 spu_rotqmbii_ref(u128 a, int i7)  { int sh=(0-i7)&7; if(!sh) return a;
    uint64_t hi=((uint64_t)a._u32[0]<<32)|a._u32[1], lo=((uint64_t)a._u32[2]<<32)|a._u32[3];
    uint64_t nlo=(lo>>sh)|(hi<<(64-sh)), nhi=(hi>>sh);
    u128 r; r._u32[0]=(uint32_t)(nhi>>32); r._u32[1]=(uint32_t)nhi; r._u32[2]=(uint32_t)(nlo>>32); r._u32[3]=(uint32_t)nlo; return r; }
static inline u128 spu_rotqmbyi_ref(u128 a, int i7)  { int sh=(0-i7)&0x1F; u128 r=spu_zero(); if(sh>=16) return r; for(int i=0;i<16;i++){ int s=i-sh; if(s>=0) r._u8[SPU_W(i)]=a._u8[SPU_W(s)]; } return r; }
#if SPU_SIMD_X86
/* Bit shifts of the whole quadword by 0..7: host word i is SPU word i (most
 * significant first), so each word takes the bits shifted out of its
 * neighbour: left, (w[i] << n) | (w[i+1] >> (32-n)); right, (w[i] >> n) |
 * (w[i-1] << (32-n)). The neighbour is a word shuffle (rotate) or a byte
 * shift (shift, zero fill); a count of 32 gives 0, so n = 0 is the identity. */
SPU_FORCEINLINE u128 spu__qbl(__m128i A, __m128i nxt, int n) {
    return spu__u(_mm_or_si128(_mm_sll_epi32(A, _mm_cvtsi32_si128(n)), _mm_srl_epi32(nxt, _mm_cvtsi32_si128(32 - n))));
}
SPU_FORCEINLINE u128 spu__qbr(__m128i A, __m128i prv, int n) {
    return spu__u(_mm_or_si128(_mm_srl_epi32(A, _mm_cvtsi32_si128(n)), _mm_sll_epi32(prv, _mm_cvtsi32_si128(32 - n))));
}
SPU_FORCEINLINE u128 spu_shlqbii(u128 a, int sh) { const __m128i A = spu__v(a); return spu__qbl(A, _mm_srli_si128(A, 4), sh & 7); }
SPU_FORCEINLINE u128 spu_rotqbii(u128 a, int sh) { const __m128i A = spu__v(a); return spu__qbl(A, _mm_shuffle_epi32(A, _MM_SHUFFLE(0, 3, 2, 1)), sh & 7); }
SPU_FORCEINLINE u128 spu_rotqmbii(u128 a, int i7) { const __m128i A = spu__v(a); return spu__qbr(A, _mm_slli_si128(A, 4), (0 - i7) & 7); }
SPU_FORCEINLINE u128 spu_shlqbi(u128 a, u128 b) { const __m128i A = spu__v(a); return spu__qbl(A, _mm_srli_si128(A, 4), (int)(b._u32[0] & 7u)); }
SPU_FORCEINLINE u128 spu_rotqbi(u128 a, u128 b) { const __m128i A = spu__v(a); return spu__qbl(A, _mm_shuffle_epi32(A, _MM_SHUFFLE(0, 3, 2, 1)), (int)(b._u32[0] & 7u)); }
SPU_FORCEINLINE u128 spu_rotqmbi(u128 a, u128 b) { const __m128i A = spu__v(a); return spu__qbr(A, _mm_slli_si128(A, 4), (int)((0u - b._u32[0]) & 7u)); }
#else
static inline u128 spu_shlqbii(u128 a, int sh) { return spu_shlqbii_ref(a, sh); }
static inline u128 spu_rotqbii(u128 a, int sh) { return spu_rotqbii_ref(a, sh); }
static inline u128 spu_rotqmbii(u128 a, int i7) { return spu_rotqmbii_ref(a, i7); }
static inline u128 spu_shlqbi(u128 a, u128 b) { return spu_shlqbi_ref(a, b); }
static inline u128 spu_rotqbi(u128 a, u128 b) { return spu_rotqbi_ref(a, b); }
static inline u128 spu_rotqmbi(u128 a, u128 b) { return spu_rotqmbi_ref(a, b); }
#endif
#if SPU_SIMD_X86 && defined(__SSSE3__)
SPU_FORCEINLINE u128 spu_rotqmby(u128 a, u128 b)   { return spu__qby_ctl(a, spu__qby_shf[31 - ((0u - b._u32[0]) & 0x1Fu)]); }
SPU_FORCEINLINE u128 spu_rotqmbybi(u128 a, u128 b) { return spu__qby_ctl(a, spu__qby_shf[31 - ((0u - (b._u32[0] >> 3)) & 0x1Fu)]); }
SPU_FORCEINLINE u128 spu_rotqmbyi(u128 a, int i7)  { return spu__rotqmby_n(a, (0 - i7) & 0x1F); }
#else
static inline u128 spu_rotqmby(u128 a, u128 b)   { return spu_rotqmby_ref(a, b); }
static inline u128 spu_rotqmbybi(u128 a, u128 b) { return spu_rotqmbybi_ref(a, b); }
static inline u128 spu_rotqmbyi(u128 a, int i7)  { return spu_rotqmbyi_ref(a, i7); }
#endif

#if SPU_SIMD_X86 && defined(__AVX2__)
/* Per-word variable shifts: vpsllvd/vpsrlvd give 0 and vpsravd the sign for
 * a count above 31, which is the SPU's rule for counts 32..63. */
SPU_FORCEINLINE u128 spu_shl(u128 a, u128 b)   { return spu__u(_mm_sllv_epi32(spu__v(a), _mm_and_si128(spu__v(b), spu__k(0x3Fu)))); }
SPU_FORCEINLINE u128 spu_rotm(u128 a, u128 b)  { return spu__u(_mm_srlv_epi32(spu__v(a), _mm_and_si128(_mm_sub_epi32(_mm_setzero_si128(), spu__v(b)), spu__k(0x3Fu)))); }
SPU_FORCEINLINE u128 spu_rotma(u128 a, u128 b) { return spu__u(_mm_srav_epi32(spu__v(a), _mm_and_si128(_mm_sub_epi32(_mm_setzero_si128(), spu__v(b)), spu__k(0x3Fu)))); }
#  if SPU__AVX512
SPU_FORCEINLINE u128 spu_rot(u128 a, u128 b) { return spu__u(_mm_rolv_epi32(spu__v(a), spu__v(b))); }   /* vprolvd: count & 31 */
#  else
SPU_FORCEINLINE u128 spu_rot(u128 a, u128 b) {
    const __m128i A = spu__v(a), n = _mm_and_si128(spu__v(b), spu__k(31u));
    return spu__u(_mm_or_si128(_mm_sllv_epi32(A, n), _mm_srlv_epi32(A, _mm_sub_epi32(spu__k(32u), n))));
}
#  endif
#else
static inline u128 spu_shl(u128 a, u128 b)   { return spu_shl_ref(a, b); }
static inline u128 spu_rotm(u128 a, u128 b)  { return spu_rotm_ref(a, b); }
static inline u128 spu_rotma(u128 a, u128 b) { return spu_rotma_ref(a, b); }
static inline u128 spu_rot(u128 a, u128 b)   { return spu_rot_ref(a, b); }
#endif

/* ---- Phase 3: halfword/byte immediate logic ---- */
static inline u128 spu_andhi(u128 a, int32_t imm) { u128 r; uint16_t v=(uint16_t)imm; for(int i=0;i<8;i++) r._u16[i]=a._u16[i]&v; return r; }
static inline u128 spu_andbi(u128 a, int32_t imm) { u128 r; uint8_t  v=(uint8_t)imm;  for(int i=0;i<16;i++) r._u8[i]=a._u8[i]&v;   return r; }
static inline u128 spu_orhi(u128 a, int32_t imm)  { u128 r; uint16_t v=(uint16_t)imm; for(int i=0;i<8;i++) r._u16[i]=a._u16[i]|v; return r; }
static inline u128 spu_orbi(u128 a, int32_t imm)  { u128 r; uint8_t  v=(uint8_t)imm;  for(int i=0;i<16;i++) r._u8[i]=a._u8[i]|v;   return r; }
static inline u128 spu_xorhi(u128 a, int32_t imm) { u128 r; uint16_t v=(uint16_t)imm; for(int i=0;i<8;i++) r._u16[i]=a._u16[i]^v; return r; }

/* ---- Phase 3: borrow-generate extended ---- */
static inline u128 spu_bgx(u128 a, u128 b, u128 t) {
    u128 r;
    for(int i=0;i<4;i++) {
        uint64_t s = (uint64_t)b._u32[i] + (uint64_t)(~a._u32[i]) + (uint64_t)(t._u32[i]&1);
        r._u32[i] = (uint32_t)(s >> 32);
    }
    return r;
}

/* ---- Phase 3: mfspr stub ---- */
static inline u128 spu_mfspr(u128 a) { (void)a; return spu_zero(); }

/* ---- immediate loaders ---- */
static inline u128 spu_il(int32_t imm)   { return spu_splat_u32((uint32_t)imm); }
static inline u128 spu_ila(uint32_t i18) { return spu_splat_u32(i18 & 0x3FFFF); }
static inline u128 spu_ilh(uint16_t imm) { return spu_splat_u16(imm); }
static inline u128 spu_ilhu(uint16_t imm){ return spu_splat_u32((uint32_t)imm << 16); }
static inline u128 spu_iohl(u128 a, uint16_t imm){ u128 r; for(int i=0;i<4;i++) r._u32[i]=a._u32[i]|(uint32_t)imm; return r; }

#ifdef __cplusplus
}
#endif

#if defined(__clang__)
#  pragma float_control(pop)
#endif

#endif /* SPU_HELPERS_H */
