/* The integer SIMD helpers added to spu_helpers.h (frest, frsqest, clz, cntb,
 * the multiplies, quadword bit shifts, sign extensions, gather-bits, variable
 * word shifts, byte/halfword immediate compares, sumb) must return exactly
 * what their scalar references (*_ref) return. Unary word functions are
 * checked on all 2^32 inputs; the rest on random vectors plus every shift
 * count / immediate. MXCSR-independent (no float arithmetic), but run under
 * two modes anyway (clz and the int -> float conversions use the FP unit).
 * An x86-64-v4 SPU_HELPERS_FP_RZDAZ build (SPU__AVX512) is defined for
 * rz+ftz/daz only -- its csflt/cuflt convert in the rounding mode -- so it
 * runs that mode alone, exhaustive sweep included; every other build still
 * runs both.
 * Also: the double-precision helpers give the same bits with and without
 * DAZ/FTZ (dp_modes).
 *   clang-cl /O2 -I.. -I../../../include [/arch:AVX2 | -msse4.1 | ] test_spu_helpers_simd2.c
 *   test_spu_helpers_simd2 [random-vectors] [exhaustive: 1|0] */
#include "spu_helpers.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <xmmintrin.h>

static uint64_t g_s = 0x9E3779B97F4A7C15ull;
static uint32_t rnd32(void) { g_s ^= g_s << 13; g_s ^= g_s >> 7; g_s ^= g_s << 17; return (uint32_t)(g_s >> 32); }
static u128 rnd_vec(void) {
    u128 r;
    for (int i = 0; i < 4; i++) {
        uint32_t v = rnd32();
        switch (rnd32() % 8) {                 /* small, large, sign-boundary values too */
        case 0: v >>= rnd32() % 32; break;
        case 1: v = (uint32_t)-(int32_t)(v >> (rnd32() % 32)); break;
        case 2: v = (rnd32() & 1) ? 0x80000000u : 0x7FFFFFFFu; v += rnd32() % 3 - 1; break;
        case 3: v &= 0x0000FFFFu; break;
        case 4: v |= 0xFFFF0000u; break;
        default: break;
        }
        r._u32[i] = v;
    }
    return r;
}
static long long g_bad, g_n;
static void check(const char* op, u128 got, u128 ref, u128 a, u128 b, long imm) {
    g_n++;
    if (!memcmp(&got, &ref, 16)) return;
    if (g_bad++ < 20)
        printf("  MISMATCH %s a=%08X.%08X.%08X.%08X b=%08X.%08X.%08X.%08X imm=%ld got=%08X.%08X.%08X.%08X ref=%08X.%08X.%08X.%08X\n",
               op, a._u32[0], a._u32[1], a._u32[2], a._u32[3], b._u32[0], b._u32[1], b._u32[2], b._u32[3], imm,
               got._u32[0], got._u32[1], got._u32[2], got._u32[3], ref._u32[0], ref._u32[1], ref._u32[2], ref._u32[3]);
}
#define C1(op, a)        check(#op, op(a), op##_ref(a), a, a, 0)
#define C2(op, a, b)     check(#op, op(a, b), op##_ref(a, b), a, b, 0)
#define C3(op, a, b, c)  check(#op, op(a, b, c), op##_ref(a, b, c), a, b, 0)
#define CI(op, a, i)     check(#op, op(a, i), op##_ref(a, i), a, a, (long)(i))

/* all 2^32 inputs of the per-word unary functions, four per vector; lanes
 * rotate so every input visits every lane over the sweep */
__attribute__((noinline)) static void exhaustive(void) {
    long long bad0 = g_bad;
    for (uint64_t x = 0; x < (1ull << 32); x += 4) {
        u128 a;
        const unsigned k = (unsigned)(x >> 2) & 3;
        for (int i = 0; i < 4; i++) a._u32[(i + k) & 3] = (uint32_t)(x + (uint64_t)i);
        u128 g1 = spu_frest(a), r1 = spu_frest_ref(a);
        u128 g2 = spu_frsqest(a), r2 = spu_frsqest_ref(a);
        u128 g3 = spu_clz(a), r3 = spu_clz_ref(a);
        u128 g4 = spu_xshw(a), r4 = spu_xshw_ref(a);
        u128 g5 = spu_xsbh(a), r5 = spu_xsbh_ref(a);
        u128 g6 = spu_cntb(a), r6 = spu_cntb_ref(a);
        u128 g7 = spu_cuflt(a, 123), r7 = spu_cuflt_ref(a, 123);     /* int -> float: the AVX2 path */
        u128 g8 = spu_csflt(a, 155), r8 = spu_csflt_ref(a, 155);
        u128 g9 = spu_cuflt(a, 250), r9 = spu_cuflt_ref(a, 250);
        g_n += 9;
        if (memcmp(&g1, &r1, 16) | memcmp(&g2, &r2, 16) | memcmp(&g3, &r3, 16) |
            memcmp(&g4, &r4, 16) | memcmp(&g5, &r5, 16) | memcmp(&g6, &r6, 16) |
            memcmp(&g7, &r7, 16) | memcmp(&g8, &r8, 16) | memcmp(&g9, &r9, 16)) {
            g_n -= 9;
            C1(spu_frest, a); C1(spu_frsqest, a); C1(spu_clz, a); C1(spu_xshw, a); C1(spu_xsbh, a); C1(spu_cntb, a);
            CI(spu_cuflt, a, 123); CI(spu_csflt, a, 155); CI(spu_cuflt, a, 250);
        }
    }
    printf("  exhaustive 2^32 x {frest frsqest clz xshw xsbh cntb cuflt/123 csflt/155 cuflt/250}: %lld mismatches\n", g_bad - bad0);
}

__attribute__((noinline)) static void randomized(long n) {
    for (long it = 0; it < n; it++) {
        u128 a = rnd_vec(), b = rnd_vec(), c = rnd_vec();
        C2(spu_mpy, a, b); C3(spu_mpya, a, b, c); C2(spu_mpyu, a, b); C2(spu_mpyh, a, b);
        C2(spu_mpyhh, a, b); C2(spu_mpys, a, b);
        { int32_t imm = (int32_t)(rnd32() % 1024) - 512; if (it & 1) imm = (int32_t)(int16_t)rnd32();
          CI(spu_mpyi, a, imm); CI(spu_mpyui, a, imm); }
        C1(spu_xswd, a); C1(spu_gb, a); C1(spu_gbh, a); C1(spu_gbb, a);
        C2(spu_sumb, a, b);
        { u128 cnt = b;
          if (it & 1) for (int i = 0; i < 4; i++) cnt._u32[i] = rnd32() % 80u;            /* around 32 and 64 */
          if ((it & 3) == 2) for (int i = 0; i < 4; i++) cnt._u32[i] = (uint32_t)-(int32_t)(rnd32() % 80u);
          C2(spu_shl, a, cnt); C2(spu_rot, a, cnt); C2(spu_rotm, a, cnt); C2(spu_rotma, a, cnt);
          C2(spu_shlqbi, a, cnt); C2(spu_rotqbi, a, cnt); C2(spu_rotqmbi, a, cnt); }
        { const int imm = (int)(rnd32() % 512) - 256;
          CI(spu_shlqbii, a, imm); CI(spu_rotqbii, a, imm); CI(spu_rotqmbii, a, imm);
          u128 e = a;                                              /* lanes equal to the immediate too */
          for (int i = 0; i < 16; i++) if (rnd32() & 1) e._u8[i] = (uint8_t)imm;
          CI(spu_ceqbi, e, imm); CI(spu_cgtbi, e, imm); CI(spu_clgtbi, e, imm);
          for (int i = 0; i < 8; i++) if (rnd32() & 1) e._u16[i] = (uint16_t)imm;
          CI(spu_ceqhi, e, imm); CI(spu_cgthi, e, imm); CI(spu_clgthi, e, imm); }
        { const int i8 = (int)(rnd32() % 256u); CI(spu_cuflt, a, i8); CI(spu_csflt, a, i8); }
    }
}
/* every constant count (they fold to immediates after inlining) */
__attribute__((noinline)) static void constants(void) {
    for (int it = 0; it < 4000; it++) {
        u128 a = rnd_vec();
#define K(k) do { CI(spu_shlqbii, a, k); CI(spu_rotqbii, a, k); CI(spu_rotqmbii, a, k); } while (0)
        K(0); K(1); K(2); K(3); K(4); K(5); K(6); K(7); K(8); K(9); K(15); K(-1); K(-2); K(-3); K(-4); K(-5); K(-6); K(-7); K(-8);
#undef K
#define M(k) do { CI(spu_mpyi, a, k); CI(spu_mpyui, a, k); CI(spu_ceqbi, a, k); CI(spu_cgtbi, a, k); CI(spu_clgtbi, a, k); \
                  CI(spu_ceqhi, a, k); CI(spu_cgthi, a, k); CI(spu_clgthi, a, k); } while (0)
        M(0); M(1); M(-1); M(2); M(44); M(127); M(128); M(255); M(-128); M(-129); M(511); M(-512); M(32767); M(-32768); M(65535);
#undef M
    }
}

/* The double-precision helpers (and fesd/frds) must not depend on DAZ/FTZ:
 * an SPU_HELPERS_FP_RZDAZ build runs SPU threads with both set, and these
 * must still give what they give without (the default "rz" mode). Same
 * header, two modes, operands full of denormals and results that land in
 * the denormal range. */
static uint64_t gen_dbits(void) {
    const uint64_t s = (uint64_t)(rnd32() & 1u) << 63, m = ((uint64_t)rnd32() << 32 | rnd32()) & 0xFFFFFFFFFFFFFull;
    switch (rnd32() % 8) {
    case 0: return s | m;                                              /* denormal */
    case 1: return s | (1ull << 52) | m;                               /* smallest normals */
    case 2: return s;                                                  /* zero */
    case 3: return s | ((uint64_t)(1 + rnd32() % 60) << 52) | m;       /* tiny: products underflow */
    case 4: return s | ((uint64_t)(870 + rnd32() % 40) << 52) | m;     /* frds: float denormal range */
    case 5: return s | (0x7FFull << 52) | ((rnd32() & 1) ? 0 : m);     /* inf / NaN */
    default: return s | ((uint64_t)(990 + rnd32() % 60) << 52) | m;
    }
}
static u128 gen_dvec(void) {
    u128 r;
    for (int i = 0; i < 2; i++) { const uint64_t d = gen_dbits(); r._u32[2 * i] = (uint32_t)(d >> 32); r._u32[2 * i + 1] = (uint32_t)d; }
    if (rnd32() & 1) { r._u32[0] = (rnd32() & 0x80000000u) | (rnd32() & 0x807FFFFFu); }   /* fesd: a denormal single in word 0 */
    return r;
}
__attribute__((noinline)) static long long dp_modes(long n) {
    static const unsigned with[2] = { 0xFFC0u, 0x9FC0u }, without[2] = { 0x7F80u, 0x1F80u };
    const unsigned saved = _mm_getcsr();
    long long bad = 0, chk = 0;
    for (long it = 0; it < n; it++) {
        const u128 a = gen_dvec(), b = (it & 3) ? gen_dvec() : a, c = gen_dvec();
        for (int m = 0; m < 2; m++) {
            u128 r[2][13];
            for (int k = 0; k < 2; k++) {
                _mm_setcsr(k ? with[m] : without[m]);
                r[k][0] = spu_dfa(a, b); r[k][1] = spu_dfs(a, b); r[k][2] = spu_dfm(a, b);
                r[k][3] = spu_dfma(a, b, c); r[k][4] = spu_dfms(a, b, c); r[k][5] = spu_dfnms(a, b, c); r[k][6] = spu_dfnma(a, b, c);
                r[k][7] = spu_dfceq(a, b); r[k][8] = spu_dfcmeq(a, b); r[k][9] = spu_dfcgt(a, b); r[k][10] = spu_dfcmgt(a, b);
                r[k][11] = spu_fesd(a); r[k][12] = spu_frds(a);
                if ((_mm_getcsr() & ~0x3Fu) != (k ? with[m] : without[m])) bad++;   /* mode restored */
            }
            for (int j = 0; j < 13; j++) {
                chk++;
                if (memcmp(&r[0][j], &r[1][j], 16) && bad++ < 10)
                    printf("  MISMATCH dp op %d (%s): a=%08X%08X.%08X%08X b=%08X%08X.%08X%08X\n", j, m ? "rn" : "rz",
                           a._u32[0], a._u32[1], a._u32[2], a._u32[3], b._u32[0], b._u32[1], b._u32[2], b._u32[3]);
            }
        }
    }
    _mm_setcsr(saved);
    printf("  double precision with vs without DAZ/FTZ: %lld checks, %lld mismatches\n", chk, bad);
    return bad;
}

int main(int argc, char** argv) {
    long n = argc > 1 ? atol(argv[1]) : 2000000;
    int ex = argc > 2 ? atoi(argv[2]) : 1;
    printf("test_spu_helpers_simd2: SSSE3=%d SSE4.1=%d AVX2=%d SIMD=%d\n",
#ifdef __SSSE3__
           1,
#else
           0,
#endif
#ifdef __SSE4_1__
           1,
#else
           0,
#endif
#ifdef __AVX2__
           1,
#else
           0,
#endif
           SPU_SIMD_X86);
    static const unsigned modes[2] = { 0x1F80u, 0xFFC0u };
    static const char* names[2] = { "rn", "rz+ftz/daz" };
    long long total = 0;
#if defined(SPU_HELPERS_FP_RZDAZ) && SPU__AVX512
    const int m0 = 1;
#else
    const int m0 = 0;
#endif
    for (int m = m0; m < 2; m++) {
        unsigned saved = _mm_getcsr();
        _mm_setcsr(modes[m]);
        g_bad = 0; g_n = 0;
        if (ex == 2 || (ex && m == m0)) exhaustive();
        randomized(n); constants();
        _mm_setcsr(saved);
        printf("  %-11s %lld checks, %lld mismatches\n", names[m], g_n, g_bad);
        total += g_bad;
    }
    total += dp_modes(n);
    puts(total ? "test_spu_helpers_simd2: FAIL" : "test_spu_helpers_simd2: ok");
    return total != 0;
}
