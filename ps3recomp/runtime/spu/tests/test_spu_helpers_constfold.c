/* The float helpers with operands the COMPILER can see as constants must
 * still return what the scalar reference returns. Lifted code builds such
 * operands with il/ilhu/iohl, and once the helpers are inlined the stores to
 * ctx->gpr forward straight into them (a register-caching lifter makes that
 * the rule). clang folds float code assuming round-to-nearest and IEEE
 * denormals -- it knows nothing of the MXCSR the SPU host threads run with
 * (SPU_FPMODE rz, and DAZ+FTZ in an SPU_HELPERS_FP_RZDAZ build), so any fold
 * that is exact only under IEEE assumptions shows up here: e.g. dropping the
 * `+ 0.0f` that turns an FTZ -0 into +0 because "fadd x, C cannot be -0", or
 * folding a conversion of a denormal constant that DAZ would read as zero.
 * test_spu_helpers_simd.c feeds every operand from memory, so it cannot see
 * these.
 *
 * Every fa/fs/fm/fma/fms/fnms/fcgt/fceq/fcmgt/fcmeq with each operand slot (or
 * pair) constant, cflts/cfltu/csflt/cuflt of a constant: the helper inlined
 * with the constant vs the reference on the same values from memory, over a
 * list of variable operands that includes the constant's neighbours (tiny
 * sums). Built once per ISA level and once with -DSPU_HELPERS_FP_RZDAZ (then
 * only rz+ftz/daz is run, the mode that build is defined for):
 *   clang-cl /O2 -I.. -I../../../include [/arch:AVX2 /clang:-ffp-contract=off | -msse4.1] [-DSPU_HELPERS_FP_RZDAZ] test_spu_helpers_constfold.c */
#include "spu_helpers.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <xmmintrin.h>

#if defined(_MSC_VER) && !defined(__clang__)
#  define NOINL __declspec(noinline)
#else
#  define NOINL __attribute__((noinline))
#endif

#define CONSTS(X) \
    X(0, 0x00000000u) X(1, 0x80000000u) X(2, 0x3F800000u) X(3, 0xBF800000u) X(4, 0x40000000u) \
    X(5, 0x3F000000u) X(6, 0x00800000u) X(7, 0x80800000u) X(8, 0x00800001u) X(9, 0x80800003u) \
    X(10, 0x00000001u) X(11, 0x807FFFFFu) X(12, 0x0C000001u) X(13, 0x8C000001u) X(14, 0x7F7FFFFFu) \
    X(15, 0xFF7FFFFFu) X(16, 0x7F800000u) X(17, 0x7FFFFFFFu) X(18, 0x42020000u) X(19, 0x8DA24260u) \
    X(20, 0x006CE3EEu) X(21, 0x01000000u)
static const uint32_t g_consts[] = {
#define X(i, c) c,
    CONSTS(X)
#undef X
};
#define NC ((int)(sizeof g_consts / sizeof g_consts[0]))

typedef void (*test_fn)(const u128* v, u128* got, u128* ref);
static const u128* volatile g_launder;            /* the reference sees no constant */
static u128 opq(u128 x) { u128 t = x; g_launder = &t; return *g_launder; }
#define K(c) spu_splat_u32(c)

/* one function per (helper, constant slots, constant): the constant is a
 * literal inside it, the other operands come from v[] */
#define T2(op, ci, c) \
    static NOINL void t_##op##_a_##ci(const u128* v, u128* g, u128* r) { *g = op(K(c), v[0]); *r = op##_ref(opq(K(c)), v[0]); } \
    static NOINL void t_##op##_b_##ci(const u128* v, u128* g, u128* r) { *g = op(v[0], K(c)); *r = op##_ref(v[0], opq(K(c))); }
#define T3(op, ci, c) \
    static NOINL void t_##op##_a_##ci(const u128* v, u128* g, u128* r)  { *g = op(K(c), v[0], v[1]); *r = op##_ref(opq(K(c)), v[0], v[1]); } \
    static NOINL void t_##op##_b_##ci(const u128* v, u128* g, u128* r)  { *g = op(v[0], K(c), v[1]); *r = op##_ref(v[0], opq(K(c)), v[1]); } \
    static NOINL void t_##op##_c_##ci(const u128* v, u128* g, u128* r)  { *g = op(v[0], v[1], K(c)); *r = op##_ref(v[0], v[1], opq(K(c))); } \
    static NOINL void t_##op##_bc_##ci(const u128* v, u128* g, u128* r) { *g = op(v[0], K(c), K(c)); *r = op##_ref(v[0], opq(K(c)), opq(K(c))); } \
    static NOINL void t_##op##_ab_##ci(const u128* v, u128* g, u128* r) { *g = op(K(c), K(c), v[0]); *r = op##_ref(opq(K(c)), opq(K(c)), v[0]); }
#define TC(op, ci, c, i8) \
    static NOINL void t_##op##_##i8##_##ci(const u128* v, u128* g, u128* r) { (void)v; *g = op(K(c), i8); *r = op##_ref(opq(K(c)), i8); }
#define TCV(op, i8) \
    static NOINL void t_##op##_v##i8(const u128* v, u128* g, u128* r) { *g = op(v[0], i8); *r = op##_ref(v[0], i8); }
#define CVT_I8(X, op, ci, c) X(op, ci, c, 0) X(op, ci, c, 40) X(op, ci, c, 46) X(op, ci, c, 120) X(op, ci, c, 150) \
                             X(op, ci, c, 173) X(op, ci, c, 200) X(op, ci, c, 255)
#define DEFS(ci, c) \
    T2(spu_fa, ci, c) T2(spu_fs, ci, c) T2(spu_fm, ci, c) \
    T3(spu_fma, ci, c) T3(spu_fms, ci, c) T3(spu_fnms, ci, c) \
    T2(spu_fcgt, ci, c) T2(spu_fceq, ci, c) T2(spu_fcmgt, ci, c) T2(spu_fcmeq, ci, c) \
    CVT_I8(TC, spu_cflts, ci, c) CVT_I8(TC, spu_cfltu, ci, c) CVT_I8(TC, spu_csflt, ci, c) CVT_I8(TC, spu_cuflt, ci, c)
CONSTS(DEFS)
#define CVT_V(X, op) X(op, 0) X(op, 28) X(op, 29) X(op, 40) X(op, 46) X(op, 120) X(op, 150) X(op, 155) X(op, 173) X(op, 200) X(op, 250) X(op, 251) X(op, 255)
CVT_V(TCV, spu_cflts) CVT_V(TCV, spu_cfltu) CVT_V(TCV, spu_csflt) CVT_V(TCV, spu_cuflt)

static const struct { const char* name; test_fn fn; } g_tests[] = {
#define E2(op, ci) { #op "/a/" #ci, t_##op##_a_##ci }, { #op "/b/" #ci, t_##op##_b_##ci },
#define E3(op, ci) E2(op, ci) { #op "/c/" #ci, t_##op##_c_##ci }, { #op "/bc/" #ci, t_##op##_bc_##ci }, { #op "/ab/" #ci, t_##op##_ab_##ci },
#define EC(op, ci, c, i8) { #op "/" #i8 "/" #ci, t_##op##_##i8##_##ci },
#define ENTS(ci, c) \
    E2(spu_fa, ci) E2(spu_fs, ci) E2(spu_fm, ci) E3(spu_fma, ci) E3(spu_fms, ci) E3(spu_fnms, ci) \
    E2(spu_fcgt, ci) E2(spu_fceq, ci) E2(spu_fcmgt, ci) E2(spu_fcmeq, ci) \
    CVT_I8(EC, spu_cflts, ci, c) CVT_I8(EC, spu_cfltu, ci, c) CVT_I8(EC, spu_csflt, ci, c) CVT_I8(EC, spu_cuflt, ci, c)
    CONSTS(ENTS)
#define ECV(op, i8) { #op "/v" #i8, t_##op##_v##i8 },
    CVT_V(ECV, spu_cflts) CVT_V(ECV, spu_cfltu) CVT_V(ECV, spu_csflt) CVT_V(ECV, spu_cuflt)
};

static uint64_t g_s = 0x243F6A8885A308D3ull;
static uint32_t rnd32(void) { g_s ^= g_s << 13; g_s ^= g_s >> 7; g_s ^= g_s << 17; return (uint32_t)(g_s >> 32); }
static uint32_t lane(int k) {
    static const uint32_t S[] = { 0, 0x80000000u, 1, 0x80000001u, 0x007FFFFFu, 0x807FFFFFu, 0x00800000u, 0x80800000u,
        0x00800001u, 0x80800001u, 0x00FFFFFFu, 0x80FFFFFFu, 0x3F800000u, 0xBF800000u, 0x7F7FFFFFu, 0xFF7FFFFFu,
        0x7F800000u, 0xFF800000u, 0x7FC00000u, 0x7FFFFFFFu, 0xFFFFFFFFu, 0x4F000000u, 0xCF000000u, 0x4F800000u };
    const int ns = (int)(sizeof S / sizeof S[0]);
    if (k < ns) return S[k];
    if (k < ns + NC * 8) {                 /* +-C and its neighbours: tiny sums and differences */
        k -= ns;
        const uint32_t c = g_consts[k / 8];
        return ((k & 4) ? (c ^ 0x80000000u) : c) + (uint32_t)((k & 3) - 1);
    }
    uint32_t r = rnd32();
    switch (r & 7) { case 0: r &= 0x80FFFFFFu; break; case 1: r &= 0x807FFFFFu; break; case 2: r |= 0x7F800000u; break; default: break; }
    return r;
}

int main(int argc, char** argv) {
    const int nv = argc > 1 ? atoi(argv[1]) : 1024;
    static const unsigned modes[4] = { 0x1F80u, 0x7F80u, 0x9FC0u, 0xFFC0u };
    static const char* names[4] = { "rn", "rz", "rn+ftz/daz", "rz+ftz/daz" };
#if defined(SPU_HELPERS_FP_RZDAZ)
    const int m0 = 3;                      /* the only mode an RZDAZ build is defined for */
#else
    const int m0 = 0;
#endif
    const int nt = (int)(sizeof g_tests / sizeof g_tests[0]);
    long long total_bad = 0;
    for (int m = m0; m < 4; m++) {
        const unsigned saved = _mm_getcsr();
        _mm_setcsr(modes[m]);
        long long bad = 0, n = 0;
        for (int t = 0; t < nt; t++) {
            g_s = 0x243F6A8885A308D3ull;
            for (int i = 0; i < nv; i++) {
                u128 v[2], got, ref;
                for (int l = 0; l < 4; l++) { v[0]._u32[l] = lane((i + 7 * l) % nv); v[1]._u32[l] = lane((i * 5 + 3 * l + 1) % nv); }
                g_tests[t].fn(v, &got, &ref);
                n++;
                if (memcmp(&got, &ref, 16) && bad++ < 12)
                    printf("  MISMATCH [%s] %s v0=%08X.%08X.%08X.%08X got=%08X.%08X.%08X.%08X ref=%08X.%08X.%08X.%08X\n",
                           names[m], g_tests[t].name, v[0]._u32[0], v[0]._u32[1], v[0]._u32[2], v[0]._u32[3],
                           got._u32[0], got._u32[1], got._u32[2], got._u32[3], ref._u32[0], ref._u32[1], ref._u32[2], ref._u32[3]);
            }
        }
        _mm_setcsr(saved);
        printf("  %-11s %d functions, %lld checks, %lld mismatches\n", names[m], nt, n, bad);
        total_bad += bad;
    }
    puts(total_bad ? "test_spu_helpers_constfold: FAIL" : "test_spu_helpers_constfold: ok");
    return total_bad != 0;
}
