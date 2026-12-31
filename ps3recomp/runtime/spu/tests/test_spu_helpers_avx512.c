/* The x86-64-v4 (AVX-512) forms in spu_helpers.h (SPU__AVX512) must return
 * exactly what the scalar references return:
 *   clz, frest, frsqest            all 2^32 lane values
 *   cfltu, cflts                   all 2^32 lane values at 14 scales
 *   csflt, cuflt                   all 2^32 lane values at 15 scales (the
 *                                  RZDAZ form is a round-toward-zero conversion)
 *   roti                           every immediate -64..63, constant and not
 *   rot                            random values x every count 0..255 + random
 *   rotqby shlqby rotqbybi shlqbybi rotqmby rotqmbybi (not AVX-512 forms;
 *                                  checked here too) every low count byte
 *                                  0..255 with random upper bits, random data
 * in every MXCSR mode the build is defined for (an SPU_HELPERS_FP_RZDAZ build:
 * rz+ftz/daz only). Built without AVX-512 it checks the same helpers' other
 * forms, so it can run at every ISA level:
 *   clang-cl /O2 -I.. -I../../../include /arch:AVX512 [-DSPU_HELPERS_FP_RZDAZ] test_spu_helpers_avx512.c
 *   clang -O2 -I.. -I../../../include -march=x86-64-v4 [-DSPU_HELPERS_FP_RZDAZ] test_spu_helpers_avx512.c
 *   test_spu_helpers_avx512 [exhaustive: 1|0] [random-vectors] */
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

static uint64_t g_s = 0x9E3779B97F4A7C15ull;
static uint32_t rnd32(void) { g_s ^= g_s << 13; g_s ^= g_s >> 7; g_s ^= g_s << 17; return (uint32_t)(g_s >> 32); }
static u128 rnd_vec(void) { u128 r; for (int i = 0; i < 4; i++) r._u32[i] = rnd32(); return r; }
static long long g_bad, g_n;
static void check(const char* op, long arg, u128 a, u128 b, u128 got, u128 ref) {
    g_n++;
    if (!memcmp(&got, &ref, 16)) return;
    if (g_bad++ < 20)
        printf("  MISMATCH %s(%ld) a=%08X.%08X.%08X.%08X b=%08X.%08X.%08X.%08X got=%08X.%08X.%08X.%08X ref=%08X.%08X.%08X.%08X\n",
               op, arg, a._u32[0], a._u32[1], a._u32[2], a._u32[3], b._u32[0], b._u32[1], b._u32[2], b._u32[3],
               got._u32[0], got._u32[1], got._u32[2], got._u32[3], ref._u32[0], ref._u32[1], ref._u32[2], ref._u32[3]);
}

/* references the header has no *_ref for */
static u128 roti_ref(u128 a, int sh) {
    u128 r; sh &= 31;
    for (int i = 0; i < 4; i++) r._u32[i] = sh ? ((a._u32[i] << sh) | (a._u32[i] >> (32 - sh))) : a._u32[i];
    return r;
}

/* the conversion helpers with a CONSTANT scale (as lifted code calls them):
 * one switch case per scale, so each is inlined with its immediate */
#define CVT_SCALES(X) X(0) X(28) X(29) X(30) X(46) X(47) X(100) X(123) X(127) X(140) X(141) X(150) X(155) \
                      X(156) X(158) X(173) X(200) X(249) X(250) X(251) X(255)
static NOINL u128 cvt_k(int op, u128 a, int i8) {
#define C(k) case k: return op == 0 ? spu_cflts(a, k) : op == 1 ? spu_cfltu(a, k) : op == 2 ? spu_csflt(a, k) : spu_cuflt(a, k);
    switch (i8) { CVT_SCALES(C) default: break; }
#undef C
    return op == 0 ? spu_cflts(a, i8) : op == 1 ? spu_cfltu(a, i8) : op == 2 ? spu_csflt(a, i8) : spu_cuflt(a, i8);
}
static u128 cvt_ref(int op, u128 a, int i8) {
    return op == 0 ? spu_cflts_ref(a, i8) : op == 1 ? spu_cfltu_ref(a, i8) : op == 2 ? spu_csflt_ref(a, i8) : spu_cuflt_ref(a, i8);
}
static NOINL u128 roti_k(u128 a, int sh) {
#define R(k) case k: return spu_roti(a, k); case -(k) - 1: return spu_roti(a, -(k) - 1);
    switch (sh) {
        R(0) R(1) R(2) R(3) R(4) R(5) R(6) R(7) R(8) R(9) R(10) R(11) R(12) R(13) R(14) R(15)
        R(16) R(17) R(18) R(19) R(20) R(21) R(22) R(23) R(24) R(25) R(26) R(27) R(28) R(29) R(30) R(31)
        R(32) R(33) R(34) R(35) R(36) R(37) R(38) R(39) R(40) R(41) R(42) R(43) R(44) R(45) R(46) R(47)
        R(48) R(49) R(50) R(51) R(52) R(53) R(54) R(55) R(56) R(57) R(58) R(59) R(60) R(61) R(62) R(63)
    default: break;
    }
#undef R
    return spu_roti(a, sh);
}
static int opq_i(int x) { volatile int t = x; return t; }

/* all 2^32 lane values, four per vector, lanes rotating so every value
 * visits every lane over the sweep */
static u128 sweep_vec(uint64_t x) {
    u128 a; const unsigned k = (unsigned)(x >> 2) & 3;
    for (int i = 0; i < 4; i++) a._u32[(i + k) & 3] = (uint32_t)(x + (uint64_t)i);
    return a;
}
static NOINL void exhaustive_unary(void) {
    long long b0 = g_bad;
    for (uint64_t x = 0; x < (1ull << 32); x += 4) {
        const u128 a = sweep_vec(x);
        const u128 g1 = spu_clz(a), r1 = spu_clz_ref(a), g2 = spu_frest(a), r2 = spu_frest_ref(a);
        const u128 g3 = spu_frsqest(a), r3 = spu_frsqest_ref(a);
        g_n += 3;
        if (memcmp(&g1, &r1, 16) | memcmp(&g2, &r2, 16) | memcmp(&g3, &r3, 16)) {
            g_n -= 3; check("clz", 0, a, a, g1, r1); check("frest", 0, a, a, g2, r2); check("frsqest", 0, a, a, g3, r3);
        }
    }
    printf("  2^32 x {clz frest frsqest}: %lld mismatches\n", g_bad - b0);
}
static NOINL void exhaustive_cvt(int op, int i8) {
    static const char* nm[4] = { "cflts", "cfltu", "csflt", "cuflt" };
    long long b0 = g_bad;
    for (uint64_t x = 0; x < (1ull << 32); x += 4) {
        const u128 a = sweep_vec(x), g = cvt_k(op, a, i8), r = cvt_ref(op, a, i8);
        g_n++;
        if (memcmp(&g, &r, 16)) { g_n--; check(nm[op], i8, a, a, g, r); }
    }
    printf("  2^32 x %s(%d): %lld mismatches\n", nm[op], i8, g_bad - b0);
}
static NOINL void random_tests(long n) {
    for (long it = 0; it < n; it++) {
        u128 a = rnd_vec(), b = rnd_vec();
        /* roti: every immediate as a constant and as a run-time value */
        const int sh = (int)(it % 128) - 64;
        check("roti", sh, a, a, roti_k(a, sh), roti_ref(a, sh));
        check("roti/rt", sh, a, a, spu_roti(a, opq_i(sh)), roti_ref(a, sh));
        /* rot: every count in lane 0 (others random) */
        u128 c = b; c._u32[0] = (uint32_t)(it % 256) | (rnd32() & 0xFFFFFF00u);
        if (it & 1) for (int i = 1; i < 4; i++) c._u32[i] = rnd32() % 80u;
        check("rot", (long)c._u32[0], a, c, spu_rot(a, c), spu_rot_ref(a, c));
        /* byte rotates/shifts: every low count byte, random upper bits */
        u128 q = b; q._u32[0] = (uint32_t)(it % 256) | ((it & 2) ? (rnd32() & 0xFFFFFF00u) : 0u);
        check("rotqby", (long)q._u32[0], a, q, spu_rotqby(a, q), spu_rotqby_ref(a, q));
        check("shlqby", (long)q._u32[0], a, q, spu_shlqby(a, q), spu_shlqby_ref(a, q));
        check("rotqbybi", (long)q._u32[0], a, q, spu_rotqbybi(a, q), spu_rotqbybi_ref(a, q));
        check("shlqbybi", (long)q._u32[0], a, q, spu_shlqbybi(a, q), spu_shlqbybi_ref(a, q));
        check("rotqmby", (long)q._u32[0], a, q, spu_rotqmby(a, q), spu_rotqmby_ref(a, q));
        check("rotqmbybi", (long)q._u32[0], a, q, spu_rotqmbybi(a, q), spu_rotqmbybi_ref(a, q));
        check("clz", 0, a, a, spu_clz(a), spu_clz_ref(a));
        /* conversions at every scale, run-time and constant */
        const int i8 = (int)(rnd32() % 256u);
        for (int op = 0; op < 4; op++) {
            u128 v = (op < 2) ? a : b;
            if (it & 4) for (int i = 0; i < 4; i++) v._u32[i] >>= rnd32() % 32;
            check(op == 0 ? "cflts" : op == 1 ? "cfltu" : op == 2 ? "csflt" : "cuflt", i8, v, v, cvt_k(op, v, i8), cvt_ref(op, v, i8));
        }
    }
}

int main(int argc, char** argv) {
    const int ex = argc > 1 ? atoi(argv[1]) : 1;
    const long n = argc > 2 ? atol(argv[2]) : 2000000;
    static const unsigned modes[4] = { 0x1F80u, 0x7F80u, 0x9FC0u, 0xFFC0u };
    static const char* names[4] = { "rn", "rz", "rn+ftz/daz", "rz+ftz/daz" };
    printf("test_spu_helpers_avx512: SPU__AVX512=%d RZDAZ=%d\n", SPU__AVX512,
#if defined(SPU_HELPERS_FP_RZDAZ)
           1);
    const int m0 = 3;                      /* the only mode an RZDAZ build is defined for */
#else
           0);
    const int m0 = 0;
#endif
    long long total = 0;
    for (int m = m0; m < 4; m++) {
        const unsigned saved = _mm_getcsr();
        _mm_setcsr(modes[m]);
        g_bad = 0; g_n = 0;
        random_tests(n);
        if (ex) {
            if (m == m0) exhaustive_unary();
            static const int fs[] = { 173, 141, 158, 46, 47, 100, 127, 150, 200, 0, 255, 30, 140, 250 };
            static const int is[] = { 155, 123, 250, 29, 28, 251, 100, 140, 150, 200, 0, 255, 30, 156, 249 };
            for (int k = 0; k < (int)(sizeof fs / sizeof fs[0]); k++) { exhaustive_cvt(0, fs[k]); exhaustive_cvt(1, fs[k]); }
            for (int k = 0; k < (int)(sizeof is / sizeof is[0]); k++) { exhaustive_cvt(2, is[k]); exhaustive_cvt(3, is[k]); }
        }
        _mm_setcsr(saved);
        printf("  %-11s %lld checks, %lld mismatches\n", names[m], g_n, g_bad);
        total += g_bad;
    }
    puts(total ? "test_spu_helpers_avx512: FAIL" : "test_spu_helpers_avx512: ok");
    return total != 0;
}
