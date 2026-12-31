/* The SIMD fast paths of spu_helpers.h must return exactly what their scalar
 * references (*_ref) return, lane for lane, in every MXCSR mode the SPU host
 * threads can run with (SPU_FPMODE: round-to-nearest / toward zero, with and
 * without FTZ+DAZ). Vectors mix all-ordinary lanes (the fast path) with
 * exponent-255, denormal, zero, boundary and cancellation lanes (the
 * fallback), so both sides of every check are exercised. Build it once per
 * ISA level the helpers have paths for, and once more with
 * -DSPU_HELPERS_FP_RZDAZ (then only rz+ftz/daz is run), e.g. from this directory:
 *   clang-cl /O2 -I.. -I../../../include [-msse4.1 | /arch:AVX2] test_spu_helpers_simd.c
 *   clang -O2 -I.. -I../../../include [-msse4.1 | -march=x86-64-v3] test_spu_helpers_simd.c
 *   test_spu_helpers_simd [vectors-per-op-per-mode]   (default 2000000) */
#include "spu_helpers.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <xmmintrin.h>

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
};
#define NSPECIAL (sizeof SPECIAL / sizeof SPECIAL[0])

static uint32_t gen_any(void) {           /* fxtest.c's generator: specials included */
    uint32_t k = rnd32() % 8, s = rnd32() & 0x80000000u, m = rnd32() & 0x7FFFFFu;
    switch (k) {
    case 0: case 1: return rnd32();
    case 2: return SPECIAL[rnd32() % NSPECIAL];
    case 3: { static const uint32_t ex[] = {0,0,1,1,2,3,125,126,127,128,129,130,251,252,253,254,254,255,255,255};
              return s | (ex[rnd32() % 20] << 23) | m; }
    case 4: return s | ((100u + rnd32() % 55u) << 23) | m;
    case 5: return s | (0xFFu << 23) | m;
    case 6: return s | ((rnd32() % 4) << 23) | m;
    default: return s | ((rnd32() % 256u) << 23) | (m & ~0xFFFFu);
    }
}
static uint32_t gen_ord(void) {           /* ordinary game-like values (fast path) */
    uint32_t s = rnd32() & 0x80000000u, m = rnd32() & 0x7FFFFFu;
    switch (rnd32() % 6) {
    case 0: return 0;
    case 1: return s | ((110u + rnd32() % 36u) << 23) | (m & ~0x3FFFu);   /* short mantissas */
    case 2: return s | ((1u + rnd32() % 254u) << 23) | m;                 /* whole normal range */
    default: return s | ((115u + rnd32() % 25u) << 23) | m;
    }
}
static uint32_t perturb(uint32_t v) {
    uint32_t d = rnd32() % 5, r = v;
    switch (rnd32() % 4) { case 0: r = v + d; break; case 1: r = v - d; break; case 2: r = v ^ (rnd32() & 0xFFu); break; default: break; }
    if (rnd32() & 1) r ^= 0x80000000u;
    return r;
}
/* one vector: all lanes ordinary 3/4 of the time, one odd lane 1/8, any 1/8 */
static u128 gen_vec(void) {
    u128 r; uint32_t k = rnd32() % 8;
    for (int i = 0; i < 4; i++) r._u32[i] = gen_ord();
    if (k == 6) r._u32[rnd32() % 4] = gen_any();
    else if (k == 7) for (int i = 0; i < 4; i++) r._u32[i] = gen_any();
    return r;
}
static u128 near_neg(u128 x) {            /* lanes ~ -x: cancellation */
    u128 r; for (int i = 0; i < 4; i++) r._u32[i] = (rnd32() % 3) ? perturb(x._u32[i]) : gen_ord(); return r;
}
static u128 near_prod(u128 a, u128 b) {   /* lanes ~ +-a*b: fused cancellation */
    u128 r;
    for (int i = 0; i < 4; i++) {
        if (rnd32() % 4 == 0) { r._u32[i] = gen_ord(); continue; }
        r._u32[i] = perturb(spu__d2fx(spu__fx2d(a._u32[i]) * spu__fx2d(b._u32[i])));
    }
    return r;
}
static u128 rand_bytes(void) { u128 r; for (int i = 0; i < 4; i++) r._u32[i] = rnd32(); return r; }

/* Edge generators: results at the flush boundary (2^-126), the saturation
 * boundary (FLT_MAX / 2^128), and fused results within 2^-46 of a float
 * halfway point (where a double-rounding emulation would go wrong). */
static uint32_t edge_target(void) {
    uint32_t s = rnd32() & 0x80000000u, d = rnd32() % 7;
    uint32_t t = (rnd32() & 1) ? 0x00800000u : 0x7F7FFFFFu;   /* 2^-126 or FLT_MAX */
    return s | (t + d - 3);
}
static void gen_edge_mul(u128* a, u128* b) {       /* a*b ~ edge (per lane) */
    for (int i = 0; i < 4; i++) {
        uint32_t x = gen_ord() | 0x00800000u, t = edge_target();
        if (!(x & 0x7F800000u)) x |= 0x3F800000u;
        a->_u32[i] = x;
        b->_u32[i] = perturb(spu__d2fx(spu__fx2d(t) / spu__fx2d(x))) & 0xFFFFFFFFu;
        if (rnd32() & 1) b->_u32[i] &= 0x7FFFFFFFu;
    }
}
static void gen_edge_add(u128* a, u128* b) {       /* a+b ~ edge (per lane) */
    for (int i = 0; i < 4; i++) {
        const uint32_t t = edge_target(), s = t & 0x80000000u;
        const uint32_t e = (t & 0x7FFFFFFFu) >= 0x7F000000u ? 250u + rnd32() % 5u : 1u + rnd32() % 5u;
        const uint32_t x = s | (e << 23) | (rnd32() & 0x7FFFFFu);   /* same sign, near the edge */
        a->_u32[i] = x;
        b->_u32[i] = perturb(spu__d2fx(spu__fx2d(t) - spu__fx2d(x)));
        if (rnd32() & 1) b->_u32[i] = (b->_u32[i] & 0x7FFFFFFFu) | (spu__d2fx(spu__fx2d(t) - spu__fx2d(x)) & 0x80000000u);
    }
}
static void gen_near_half(u128* a, u128* b, u128* c) {   /* c +- ulp(c)/2 * (1 -+ 2^-46) */
    for (int i = 0; i < 4; i++) {
        uint32_t cv = (rnd32() & 0x80000000u) | ((30u + rnd32() % 190u) << 23) | (rnd32() & 0x7FFFFFu);
        uint32_t e = (cv >> 23) & 0xFFu;                       /* half ulp of c = 2^(e-127-24) */
        c->_u32[i] = cv;
        a->_u32[i] = (rnd32() & 0x80000000u) | ((e - 24u) << 23) | (rnd32() % 3);
        b->_u32[i] = (rnd32() & 0x80000000u) | ((rnd32() & 1) ? 0x3F7FFFFEu - rnd32() % 3 : 0x3F800000u + rnd32() % 3);
    }
}

static long g_bad, g_n;
static int check(const char* op, u128 got, u128 ref, const u128* in, int nin) {
    g_n++;
    if (!memcmp(&got, &ref, 16)) return 0;
    if (g_bad++ < 12) {
        printf("  MISMATCH %s:", op);
        for (int k = 0; k < nin; k++) printf(" in%d=%08X.%08X.%08X.%08X", k, in[k]._u32[0], in[k]._u32[1], in[k]._u32[2], in[k]._u32[3]);
        printf(" got=%08X.%08X.%08X.%08X ref=%08X.%08X.%08X.%08X\n", got._u32[0], got._u32[1], got._u32[2], got._u32[3],
               ref._u32[0], ref._u32[1], ref._u32[2], ref._u32[3]);
    }
    return 1;
}
#define CHK2(op, a, b) do { const u128 x_ = (a), y_ = (b); u128 in_[2] = {x_, y_}; check(#op, op(x_, y_), op##_ref(x_, y_), in_, 2); } while (0)
#define CHK3(op, a, b, c) do { const u128 x_ = (a), y_ = (b), z_ = (c); u128 in_[3] = {x_, y_, z_}; check(#op, op(x_, y_, z_), op##_ref(x_, y_, z_), in_, 3); } while (0)
#define CHKI(op, a, i) do { const u128 x_ = (a); const int i_ = (i); u128 in_[2] = {x_, spu_splat_u32((uint32_t)i_)}; check(#op, op(x_, i_), op##_ref(x_, i_), in_, 2); } while (0)

static int pick_i8(int base, int span) {
    switch (rnd32() % 4) {
    case 0: return base;
    case 1: return (int)(rnd32() % 256);
    default: return base - span / 2 + (int)(rnd32() % (uint32_t)span);
    }
}

__attribute__((noinline)) static void run(long n) {
    for (long it = 0; it < n; it++) {
        u128 a = gen_vec(), b = gen_vec(), c = gen_vec();
        u128 bc = (it & 3) == 0 ? near_neg(a) : b;
        CHK2(spu_fa, a, bc);
        CHK2(spu_fs, a, (it & 3) == 1 ? a : bc);
        CHK2(spu_fm, a, b);
        u128 cp = (it & 1) ? near_prod(a, b) : c;
        CHK3(spu_fma, a, b, cp);
        CHK3(spu_fms, a, b, cp);
        CHK3(spu_fnms, a, b, cp);
        { u128 ea, eb, ec, one = spu_splat_u32(0x3F800000u), z = spu_zero();
          gen_edge_mul(&ea, &eb);
          CHK2(spu_fm, ea, eb); { u128 cc = (it & 1) ? z : gen_vec(); CHK3(spu_fma, ea, eb, cc); } CHK3(spu_fnms, ea, eb, z);
          gen_edge_add(&ea, &eb);
          CHK2(spu_fa, ea, eb); CHK2(spu_fs, ea, spu_xor(eb, spu_splat_u32(0x80000000u)));
          CHK3(spu_fma, eb, one, ea); CHK3(spu_fms, eb, one, spu_xor(ea, spu_splat_u32(0x80000000u)));
          CHK3(spu_fnms, eb, spu_splat_u32(0xBF800000u), ea);
          gen_near_half(&ea, &eb, &ec);
          CHK3(spu_fma, ea, eb, ec); CHK3(spu_fms, ea, eb, ec); CHK3(spu_fnms, ea, eb, ec); }
        CHK2(spu_fceq, a, (it & 1) ? bc : b);
        CHK2(spu_fcgt, a, (it & 1) ? bc : b);
        CHK2(spu_fcmeq, a, (it & 1) ? bc : b);
        CHK2(spu_fcmgt, a, (it & 1) ? bc : b);
        /* conversions */
        { int i8 = pick_i8(173, 64); CHKI(spu_cflts, a, i8); CHKI(spu_cfltu, a, i8); }
        { u128 v = rand_bytes();
          for (int i = 0; i < 4; i++) if (rnd32() & 1) v._u32[i] >>= rnd32() % 32;
          if (it & 1) for (int i = 0; i < 4; i++) v._u32[i] = (uint32_t)(int32_t)(int16_t)v._u32[i];
          int j8 = pick_i8(155, 64); CHKI(spu_csflt, v, j8); CHKI(spu_cuflt, v, j8); }
        /* fi with estimate-shaped and arbitrary second operands */
        { u128 x = (it & 3) == 3 ? rand_bytes() : a, y;
          switch (rnd32() % 3) {
          case 0: y = spu_frest(x); break;
          case 1: { u128 ax = x; for (int i = 0; i < 4; i++) ax._u32[i] &= 0x7FFFFFFFu; y = spu_frsqest(ax); x = ax; break; }
          default: y = (it & 1) ? rand_bytes() : gen_vec(); break;
          }
          CHK2(spu_fi, x, y); }
        /* bytes */
        { u128 p = rand_bytes(), q = rand_bytes(), s = rand_bytes();
          if (it & 1) for (int i = 0; i < 16; i++) s._u8[i] &= (rnd32() & 1) ? 0x1F : 0xFF;   /* mostly plain selectors */
          CHK3(spu_shufb, p, q, s);
          CHK3(spu_selb, p, q, s);
          u128 cnt = rand_bytes();
          if (it & 1) cnt._u32[0] &= 0xFF;
          CHK2(spu_rotqby, p, cnt); CHK2(spu_shlqby, p, cnt); CHK2(spu_rotqbybi, p, cnt); CHK2(spu_shlqbybi, p, cnt);
          CHK2(spu_rotqmby, p, cnt); CHK2(spu_rotqmbybi, p, cnt);
          int imm = (int)(rnd32() % 192) - 64;
          CHKI(spu_rotqbyi, p, imm); CHKI(spu_shlqbyi, p, imm); CHKI(spu_rotqmbyi, p, imm);
          int pos = (it & 1) ? (int)rnd32() : (int)(rnd32() % 64) - 16;
          { u128 in_[1] = {spu_splat_u32((uint32_t)pos)};
            check("spu_cbd_pos", spu_cbd_pos(pos), spu_cbd_pos_ref(pos), in_, 1);
            check("spu_chd_pos", spu_chd_pos(pos), spu_chd_pos_ref(pos), in_, 1);
            check("spu_cwd_pos", spu_cwd_pos(pos), spu_cwd_pos_ref(pos), in_, 1);
            check("spu_cdd_pos", spu_cdd_pos(pos), spu_cdd_pos_ref(pos), in_, 1); } }
    }
}

/* Constant counts fold to constant pshufb controls: check every immediate. */
__attribute__((noinline)) static void run_imm(void) {
    for (int it = 0; it < 2000; it++) {
        u128 p = rand_bytes();
#define IMM(k) do { CHKI(spu_rotqbyi, p, k); CHKI(spu_shlqbyi, p, k); CHKI(spu_rotqmbyi, p, k); } while (0)
        IMM(0); IMM(1); IMM(2); IMM(3); IMM(4); IMM(5); IMM(7); IMM(8); IMM(11); IMM(12); IMM(15); IMM(16);
        IMM(17); IMM(31); IMM(32); IMM(-1); IMM(-3); IMM(-4); IMM(-8); IMM(-12); IMM(-15); IMM(-16); IMM(-17); IMM(-31); IMM(-64);
        IMM(63); IMM(64);
#undef IMM
        u128 v = gen_vec(), w = rand_bytes();
        CHKI(spu_cflts, v, 173); CHKI(spu_cfltu, v, 173); CHKI(spu_cflts, v, 141); CHKI(spu_cfltu, v, 141);
        CHKI(spu_cflts, v, 150); CHKI(spu_cfltu, v, 158); CHKI(spu_cflts, v, 0); CHKI(spu_cfltu, v, 255);
        CHKI(spu_csflt, w, 155); CHKI(spu_cuflt, w, 155); CHKI(spu_csflt, w, 123); CHKI(spu_cuflt, w, 123);
        CHKI(spu_csflt, w, 140); CHKI(spu_cuflt, w, 140); CHKI(spu_csflt, w, 0); CHKI(spu_cuflt, w, 255);
        CHKI(spu_csflt, w, 252); CHKI(spu_cuflt, w, 252); CHKI(spu_csflt, w, 28); CHKI(spu_cuflt, w, 28);
    }
}

int main(int argc, char** argv) {
    long n = argc > 1 ? atol(argv[1]) : 2000000;
    static const unsigned modes[4] = { 0x1F80u, 0x7F80u, 0x9FC0u, 0xFFC0u };
    static const char* names[4] = { "rn", "rz", "rn+ftz/daz", "rz+ftz/daz" };
    printf("test_spu_helpers_simd: SSSE3=%d SSE4.1=%d AVX2=%d FMA=%d SIMD=%d\n",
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
#ifdef __FMA__
           1,
#else
           0,
#endif
           SPU_SIMD_X86);
    long total = 0;
    /* An SPU_HELPERS_FP_RZDAZ build is defined for rz+ftz/daz (MXCSR 0xFFC0) only */
#if defined(SPU_HELPERS_FP_RZDAZ)
    const int m0 = 3;
#else
    const int m0 = 0;
#endif
    for (int m = m0; m < 4; m++) {
        unsigned saved = _mm_getcsr();
        _mm_setcsr(modes[m]);
        g_bad = 0; g_n = 0;
        run(n); run_imm();
        _mm_setcsr(saved);
        printf("  %-11s %ld checks, %ld mismatches\n", names[m], g_n, g_bad);
        total += g_bad;
    }
    puts(total ? "test_spu_helpers_simd: FAIL" : "test_spu_helpers_simd: ok");
    return total != 0;
}
