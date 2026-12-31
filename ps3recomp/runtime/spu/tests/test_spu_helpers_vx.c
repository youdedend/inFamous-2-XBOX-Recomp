/* The fallback of the fa/fs/fm/fma/fms/fnms fast paths (spu_<op>_vx, what
 * SPU__SLOW2/3 run with AVX2+FMA3) must return exactly what the scalar
 * references spu_<op>_ref return, lane for lane, in every MXCSR mode the SPU
 * host threads can run with: round to nearest / toward zero, each with no
 * FTZ/DAZ, FTZ only, DAZ only and FTZ+DAZ (the toward-zero modes take the
 * fallback's double-only path, the others its general one). The public
 * helpers (fast path + fallback) are checked against the reference too, in
 * the modes the build is defined for (only rz+ftz+daz with
 * -DSPU_HELPERS_FP_RZDAZ). Parts:
 *   A  the decode/encode pieces, exhaustively: spu__fx2d_v vs spu__fx2d on
 *      all 2^32 words (a zero operand decodes as +0); spu__d2fx_v vs
 *      spu__d2fx on all 2^32 high dwords of a double (random low dword) and
 *      the low-dword edges over the exponent window that matters
 *   B  random vectors: SPU specials, exponent 255, denormals, zeros, range
 *      edges, cancellation, and reciprocal/rsqrt Newton steps on vectors
 *      with zero lanes (frest/frsqest + fi of 0: the fallback's main
 *      customer in game code)
 *   C  all pairs of a structured set (every exponent class edge x mantissa
 *      edges x sign, plus random values), as a, b and c
 *   D  compile-time constant operands (each slot, and all of them) inlined
 *      into spu_<op>_vx vs the reference on the same values from memory:
 *      no float op of the fallback may be folded (clang folds with
 *      round-to-nearest and IEEE denormals)
 * Build (from this directory), with the flags of lifted SPU TUs:
 *   clang-cl /O2 /arch:AVX2 /clang:-ffp-contract=off [-DSPU_HELPERS_FP_RZDAZ] -I.. -I../../../include test_spu_helpers_vx.c
 *   test_spu_helpers_vx [random-vectors-per-mode] [structured-set-extra] [skip-part-A]
 * (part A takes ~10 s; without AVX2+FMA3 the test has nothing to check.) */
#include "spu_helpers.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <math.h>
#include <xmmintrin.h>

#if SPU_SIMD_X86 && defined(__AVX2__) && defined(__FMA__)

#if defined(_MSC_VER) && !defined(__clang__)
#  define NOINL __declspec(noinline)
#else
#  define NOINL __attribute__((noinline))
#endif

static uint64_t g_s = 0x9E3779B97F4A7C15ull;
static uint32_t rnd32(void) { g_s ^= g_s << 13; g_s ^= g_s >> 7; g_s ^= g_s << 17; return (uint32_t)(g_s >> 32); }

static const uint32_t SPECIAL[] = {
    0x00000000u, 0x80000000u, 0x00000001u, 0x80000001u, 0x007FFFFFu, 0x807FFFFFu,
    0x00400000u, 0x00800000u, 0x80800000u, 0x00800001u, 0x00FFFFFFu, 0x01000000u,
    0x3F800000u, 0xBF800000u, 0x40000000u, 0xC0000000u, 0x3F000000u, 0xBF000000u,
    0x3F7FFFFFu, 0x3F800001u, 0x7F7FFFFFu, 0xFF7FFFFFu, 0x7F000000u, 0x7F7FFFFEu,
    0x7F800000u, 0xFF800000u, 0x7F800001u, 0x7FC00000u, 0xFFC00000u, 0x7FFFFFFFu,
    0xFFFFFFFFu, 0x7FFFFFFEu, 0x7FBFFFFFu, 0x5F800000u, 0x1F800000u, 0x20000000u,
    0x1F7FFFFFu, 0x3F7FFFFEu, 0x4B000000u, 0x4F000000u, 0xCF000000u, 0x4F800000u,
    0x0D800000u, 0x71800000u, 0x7E800000u, 0xFE800000u, 0x00C00000u, 0x80C00000u,
    0x7F7FFFFDu, 0x7FFFFFFDu, 0x00800002u, 0x01000001u, 0x3FFFFFFFu, 0x7F000001u,
};
#define NSPECIAL (sizeof SPECIAL / sizeof SPECIAL[0])

static uint32_t gen_any(void) {
    uint32_t k = rnd32() % 10, s = rnd32() & 0x80000000u, m = rnd32() & 0x7FFFFFu;
    switch (k) {
    case 0: case 1: return rnd32();
    case 2: return SPECIAL[rnd32() % NSPECIAL];
    case 3: { static const uint32_t ex[] = {0,0,1,1,2,3,125,126,127,128,129,130,251,252,253,254,254,255,255,255};
              return s | (ex[rnd32() % 20] << 23) | m; }
    case 4: return s | ((100u + rnd32() % 55u) << 23) | m;
    case 5: return s | (0xFFu << 23) | m;                                /* exponent 255 */
    case 6: return s | ((rnd32() % 4) << 23) | m;                        /* zero / denormal / tiny */
    case 7: return (rnd32() & 3) ? 0 : 0x80000000u;                      /* zeros */
    case 8: return s | ((rnd32() % 256u) << 23) | (m & ~0xFFFFu);        /* short mantissas */
    default: return s | ((rnd32() % 256u) << 23) | m;
    }
}
static uint32_t perturb(uint32_t v) {
    uint32_t d = rnd32() % 5, r = v;
    switch (rnd32() % 4) { case 0: r = v + d; break; case 1: r = v - d; break; case 2: r = v ^ (rnd32() & 0xFFu); break; default: break; }
    if (rnd32() & 1) r ^= 0x80000000u;
    return r;
}

/* MXCSR: all exceptions masked; RC nearest / toward zero; FTZ 0x8000, DAZ 0x40 */
static const unsigned MODES[8] = { 0x1F80u, 0x7F80u, 0x9F80u, 0xFF80u, 0x1FC0u, 0x7FC0u, 0x9FC0u, 0xFFC0u };
static const char* MNAME[8] = { "rn", "rz", "rn+ftz", "rz+ftz", "rn+daz", "rz+daz", "rn+ftz+daz", "rz+ftz+daz" };

static long g_fail, g_checked;
static void report(const char* what, const char* mode, const u128* in, int nin, u128 got, u128 ref) {
    if (++g_fail <= 30) {
        printf("FAIL %s [%s]", what, mode);
        for (int k = 0; k < nin; k++) printf(" %08X.%08X.%08X.%08X", in[k]._u32[0], in[k]._u32[1], in[k]._u32[2], in[k]._u32[3]);
        printf(" got %08X.%08X.%08X.%08X ref %08X.%08X.%08X.%08X\n", got._u32[0], got._u32[1], got._u32[2], got._u32[3],
               ref._u32[0], ref._u32[1], ref._u32[2], ref._u32[3]);
    }
}
static int neq(u128 a, u128 b) { return memcmp(&a, &b, 16) != 0; }

/* the fallback bodies, out of line as in lifted code */
#define VX2(op) static NOINL u128 op##_vxo(u128 a, u128 b) { return spu__u(op##_vx(spu__v(a), spu__v(b))); }
#define VX3(op) static NOINL u128 op##_vxo(u128 a, u128 b, u128 c) { return spu__u(op##_vx(spu__v(a), spu__v(b), spu__v(c))); }
VX2(spu_fa) VX2(spu_fs) VX2(spu_fm) VX3(spu_fma) VX3(spu_fms) VX3(spu_fnms)

static int g_public_ok;     /* are the public helpers defined in the current mode? */
static void check_all(const char* mode, u128 a, u128 b, u128 c) {
    const u128 in[3] = { a, b, c };
#define C2(op) do { const u128 r = op##_ref(a, b), g = op##_vxo(a, b); g_checked++; if (neq(g, r)) report(#op "_vx", mode, in, 2, g, r); \
                    if (g_public_ok) { const u128 p = op(a, b); if (neq(p, r)) report(#op, mode, in, 2, p, r); } } while (0)
#define C3(op) do { const u128 r = op##_ref(a, b, c), g = op##_vxo(a, b, c); g_checked++; if (neq(g, r)) report(#op "_vx", mode, in, 3, g, r); \
                    if (g_public_ok) { const u128 p = op(a, b, c); if (neq(p, r)) report(#op, mode, in, 3, p, r); } } while (0)
    C2(spu_fa); C2(spu_fs); C2(spu_fm); C3(spu_fma); C3(spu_fms); C3(spu_fnms);
#undef C2
#undef C3
}

static u128 V4(uint32_t x, uint32_t y, uint32_t z, uint32_t w) { u128 r; r._u32[0] = x; r._u32[1] = y; r._u32[2] = z; r._u32[3] = w; return r; }
static u128 genv(void) { return V4(gen_any(), gen_any(), gen_any(), gen_any()); }

static void part_a(void) {
    long bad = 0;
    for (uint64_t x0 = 0; x0 < (1ull << 32); x0 += 4) {
        const __m256d d = spu__fx2d_v(_mm_add_epi32(_mm_set1_epi32((int)(uint32_t)x0), _mm_setr_epi32(0, 1, 2, 3)));
        double dd[4]; memcpy(dd, &d, 32);
        for (int l = 0; l < 4; l++) {
            const double r = spu__fx2d((uint32_t)x0 + (uint32_t)l);
            /* the same bits, but a zero operand decodes as +0 (its sign cannot
             * reach a result: see spu_<op>_vx) */
            if (memcmp(&dd[l], &r, 8) != 0 && !(r == 0.0 && dd[l] == 0.0 && !signbit(dd[l])) && ++bad <= 10)
                printf("FAIL fx2d %08X\n", (uint32_t)x0 + (uint32_t)l);
        }
    }
    printf("A  fx2d: all 2^32 words, %ld mismatches\n", bad); g_fail += bad; bad = 0;
    for (uint64_t h0 = 0; h0 < (1ull << 32); h0 += 4) {
        if (((h0 >> 20) & 0x7FF) == 0x7FF) continue;               /* inf/NaN: never an input */
        uint64_t q[4];
        for (int l = 0; l < 4; l++) q[l] = ((h0 + (uint64_t)l) << 32) | rnd32();
        __m256d d; memcpy(&d, q, 32);
        const u128 g = spu__u(spu__d2fx_v(d));
        for (int l = 0; l < 4; l++) {
            double x; memcpy(&x, &q[l], 8);
            const uint32_t r = spu__d2fx(x);
            if (g._u32[l] != r && ++bad <= 10) printf("FAIL d2fx %016llX got %08X ref %08X\n", (unsigned long long)q[l], g._u32[l], r);
        }
    }
    static const uint32_t lows[] = { 0, 1, 0x1FFFFFFFu, 0x20000000u, 0xFFFFFFFFu, 0xE0000000u };
    for (uint32_t de = 850; de <= 1200; de++)
        for (int k = 0; k < 6; k++)
            for (int t = 0; t < 4096; t++) {
                const uint64_t q = ((uint64_t)(rnd32() & 1) << 63) | ((uint64_t)de << 52) | ((uint64_t)(rnd32() & 0xFFFFFu) << 32) | lows[k];
                double x; memcpy(&x, &q, 8);
                const uint32_t g = (uint32_t)_mm_cvtsi128_si32(spu__d2fx_v(_mm256_castsi256_pd(_mm256_set1_epi64x((long long)q)))), r = spu__d2fx(x);
                if (g != r && ++bad <= 10) printf("FAIL d2fx %016llX got %08X ref %08X\n", (unsigned long long)q, g, r);
            }
    printf("A  d2fx: all 2^32 high dwords + low-dword edges, %ld mismatches\n", bad); g_fail += bad;
}

static uint32_t* g_set; static int g_nset;
static void build_set(int extra) {
    static const uint32_t ex[] = { 0, 1, 2, 3, 23, 24, 25, 63, 64, 100, 125, 126, 127, 128, 129, 150, 190, 191, 192, 230, 231, 232, 252, 253, 254, 255 };
    static const uint32_t mt[] = { 0, 1, 2, 0x3FFFFF, 0x400000, 0x400001, 0x7FFFFE, 0x7FFFFF, 0x555555, 0x2AAAAA, 0x100000, 0x7FF000 };
    g_set = (uint32_t*)malloc(sizeof(uint32_t) * (size_t)(2 * 26 * 12 + extra));
    for (int s = 0; s < 2; s++) for (int e = 0; e < 26; e++) for (int m = 0; m < 12; m++)
        g_set[g_nset++] = ((uint32_t)s << 31) | (ex[e] << 23) | mt[m];
    for (int i = 0; i < extra; i++) g_set[g_nset++] = gen_any();
}

/* ---- D: constant operands. One function per (op, constant slots, constant);
 * the reference sees the constant through memory. ---- */
#define CONSTS(X) X(0, 0x00000000u) X(1, 0x80000000u) X(2, 0x3F800000u) X(3, 0xBF800000u) X(4, 0x00800000u) \
    X(5, 0x00000001u) X(6, 0x807FFFFFu) X(7, 0x7F7FFFFFu) X(8, 0x7F800000u) X(9, 0x7FFFFFFFu) X(10, 0xFFFFFFFFu) \
    X(11, 0x0C000001u) X(12, 0x3F000000u) X(13, 0x7F000001u)
static const u128* volatile g_launder;
static u128 opq(u128 x) { u128 t = x; g_launder = &t; return *g_launder; }
#define K(c) spu_splat_u32(c)
#define D2(op, ci, c) \
    static NOINL void d_##op##_a_##ci(const u128* v, u128* g, u128* r)  { *g = spu__u(op##_vx(spu__v(K(c)), spu__v(v[0]))); *r = op##_ref(opq(K(c)), v[0]); } \
    static NOINL void d_##op##_b_##ci(const u128* v, u128* g, u128* r)  { *g = spu__u(op##_vx(spu__v(v[0]), spu__v(K(c)))); *r = op##_ref(v[0], opq(K(c))); } \
    static NOINL void d_##op##_ab_##ci(const u128* v, u128* g, u128* r) { (void)v; *g = spu__u(op##_vx(spu__v(K(c)), spu__v(K(c)))); *r = op##_ref(opq(K(c)), opq(K(c))); }
#define D3(op, ci, c) \
    static NOINL void d_##op##_a_##ci(const u128* v, u128* g, u128* r)  { *g = spu__u(op##_vx(spu__v(K(c)), spu__v(v[0]), spu__v(v[1]))); *r = op##_ref(opq(K(c)), v[0], v[1]); } \
    static NOINL void d_##op##_b_##ci(const u128* v, u128* g, u128* r)  { *g = spu__u(op##_vx(spu__v(v[0]), spu__v(K(c)), spu__v(v[1]))); *r = op##_ref(v[0], opq(K(c)), v[1]); } \
    static NOINL void d_##op##_c_##ci(const u128* v, u128* g, u128* r)  { *g = spu__u(op##_vx(spu__v(v[0]), spu__v(v[1]), spu__v(K(c)))); *r = op##_ref(v[0], v[1], opq(K(c))); } \
    static NOINL void d_##op##_abc_##ci(const u128* v, u128* g, u128* r) { (void)v; *g = spu__u(op##_vx(spu__v(K(c)), spu__v(K(c ^ 0x00400000u)), spu__v(K(c ^ 0x80000001u)))); \
                                                                          *r = op##_ref(opq(K(c)), opq(K(c ^ 0x00400000u)), opq(K(c ^ 0x80000001u))); }
#define DDEFS(ci, c) D2(spu_fa, ci, c) D2(spu_fs, ci, c) D2(spu_fm, ci, c) D3(spu_fma, ci, c) D3(spu_fms, ci, c) D3(spu_fnms, ci, c)
CONSTS(DDEFS)
typedef void (*dfn)(const u128*, u128*, u128*);
static const dfn g_dfn[] = {
#define E2(op, ci) d_##op##_a_##ci, d_##op##_b_##ci, d_##op##_ab_##ci,
#define E3(op, ci) d_##op##_a_##ci, d_##op##_b_##ci, d_##op##_c_##ci, d_##op##_abc_##ci,
#define DENT(ci, c) E2(spu_fa, ci) E2(spu_fs, ci) E2(spu_fm, ci) E3(spu_fma, ci) E3(spu_fms, ci) E3(spu_fnms, ci)
    CONSTS(DENT)
};
static void part_d(const char* mode) {
    for (size_t f = 0; f < sizeof g_dfn / sizeof g_dfn[0]; f++)
        for (int i = 0; i < g_nset; i += 2) {
            const u128 v[2] = { V4(g_set[i], g_set[(i + 1) % g_nset], g_set[(i + 7) % g_nset], g_set[(i + 13) % g_nset]),
                                V4(g_set[(i + 3) % g_nset], g_set[(i + 5) % g_nset], g_set[(i + 11) % g_nset], g_set[(i + 17) % g_nset]) };
            u128 g, r;
            g_dfn[f](v, &g, &r);
            g_checked++;
            if (neq(g, r)) report("const-operand vx", mode, v, 2, g, r);
        }
}

int main(int argc, char** argv) {
    const long NR = argc > 1 ? atol(argv[1]) : 300000;
    const int NS = argc > 2 ? atoi(argv[2]) : 200;
    const int skip_a = argc > 3 && atoi(argv[3]) != 0;
    const unsigned saved = _mm_getcsr();
    if (!skip_a) part_a();
    build_set(NS);
    printf("structured set: %d values\n", g_nset);
    for (int m = 0; m < 8; m++) {
#if defined(SPU_HELPERS_FP_RZDAZ)
        g_public_ok = (MODES[m] == 0xFFC0u);
#else
        g_public_ok = 1;
#endif
        const long f0 = g_fail, c0 = g_checked;
        g_s = 0x9E3779B97F4A7C15ull + (uint64_t)m;
        _mm_setcsr(MODES[m]);
        for (long n = 0; n < NR; n++) {                                  /* B */
            u128 a = genv(), b = genv(), c = genv();
            switch (rnd32() % 8) {
            case 0: for (int l = 0; l < 4; l++) b._u32[l] = perturb(a._u32[l]); break;          /* fa/fs cancellation */
            case 1: for (int l = 0; l < 4; l++) c._u32[l] = perturb(spu__d2fx(spu__fx2d(a._u32[l]) * spu__fx2d(b._u32[l]))); break;
            case 2: {   /* Newton steps on vectors with zero / denormal lanes */
                u128 x = genv();
                for (int l = 0; l < 4; l++) if (rnd32() & 1) x._u32[l] = (rnd32() & 1) ? 0 : (rnd32() & 0x807FFFFFu);
                const u128 y = spu_fi(x, spu_frest(x)), one = spu_splat_u32(0x3F800000u);
                const u128 ax = spu_and(x, spu_splat_u32(0x7FFFFFFFu)), z = spu_fi(ax, spu_frsqest(ax));
                switch (rnd32() % 4) { case 0: a = x; b = y; c = one; break; case 1: a = y; b = y; c = genv(); break;
                                       case 2: a = ax; b = z; c = one; break; default: a = genv(); b = z; c = y; break; }
                break; }
            case 3:     /* products near the range edges */
                for (int l = 0; l < 4; l++) {
                    const int ea = (int)((a._u32[l] >> 23) & 0xFF);
                    int tgt = (rnd32() & 1) ? 254 + 127 - ea + (int)(rnd32() % 4) - 1 : 128 - ea + (int)(rnd32() % 3) - 1;
                    if (tgt < 0) tgt = 0;
                    if (tgt > 255) tgt = 255;
                    b._u32[l] = (rnd32() & 0x80000000u) | ((uint32_t)tgt << 23) | (rnd32() & 0x7FFFFFu);
                }
                break;
            default: break;
            }
            check_all(MNAME[m], a, b, c);
        }
        for (int i = 0; i < g_nset; i++)                                 /* C */
            for (int j = 0; j < g_nset; j += 4) {
                const u128 a = V4(g_set[i], g_set[i], g_set[i], g_set[i]);
                const u128 b = V4(g_set[j], g_set[(j + 1) % g_nset], g_set[(j + 2) % g_nset], g_set[(j + 3) % g_nset]);
                const u128 c = V4(g_set[rnd32() % g_nset], g_set[rnd32() % g_nset], g_set[(i + j) % g_nset], g_set[rnd32() % g_nset]);
                check_all(MNAME[m], a, b, c);
                check_all(MNAME[m], b, a, c);
                check_all(MNAME[m], c, b, a);
            }
        part_d(MNAME[m]);                                                /* D */
        _mm_setcsr(saved);
        printf("  %-11s %10ld vector checks, %ld failures\n", MNAME[m], g_checked - c0, g_fail - f0);
    }
    _mm_setcsr(saved);
    printf("test_spu_helpers_vx: %s (%ld vector checks, %ld failures)\n", g_fail ? "FAIL" : "ok", g_checked, g_fail);
    return g_fail != 0;
}
#else
int main(void) { printf("test_spu_helpers_vx: needs AVX2+FMA3 (the fallback is the scalar reference otherwise): skipped\n"); return 0; }
#endif
