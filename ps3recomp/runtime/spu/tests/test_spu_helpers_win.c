/* Exactness of the speculative-window forms of spu_helpers.h (spu_lifter.py
 * --reg-cache, _rc_windows). A window commits its fast copy only when every
 * leaf passes; this checks, op by op, on random and special operands in all
 * four MXCSR modes (rz, rn, rz+ftz/daz, rn+ftz/daz -- the lifted code runs in
 * rz+ftz/daz, the others must hold too: a window never changes a result in
 * any mode), that
 *   1. a float op's leaf passes exactly when its helper keeps its fast path
 *      (|f| <= 0x7F7FFFFE), and then the window form returns the helper's
 *      bits; the raw form (no +0) returns the same bits but for the sign of a
 *      zero, and the same leaf;
 *   2. fcgt/fceq/cflts/cfltu: with every operand passing spu_wchk (no
 *      exponent-255 lane) the window form returns the helper's bits, and
 *      spu_wchk fails exactly on an exponent-255 lane;
 *   3. the ops a raw (unnormalized) result may feed -- fa/fs/fm/fma/fms/fnms
 *      (both forms), fcgt/fceq, cflts/cfltu -- give the same leaf and the
 *      same bits (float ops: up to the sign of a zero result) when a +0
 *      operand lane is replaced by -0;
 *   4. shufb_k: a zero guard means the literal path equals spu_shufb;
 *   5. spu_w_ok over a tree of leaves is the AND of the per-leaf tests.
 * Build (x86-64, FMA3; the forms exist only with SPU_HELPERS_FP_RZDAZ):
 *   clang-cl /O2 -I.. -I../../../include /arch:AVX2 -DSPU_HELPERS_FP_RZDAZ test_spu_helpers_win.c
 *   clang-cl /O2 -I.. -I../../../include /arch:AVX512 -DSPU_HELPERS_FP_RZDAZ test_spu_helpers_win.c */
#include "spu_helpers.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#if !SPU_WIN_ENABLE
int main(void) { printf("SPU_WIN_ENABLE is 0 in this configuration: nothing to test\n"); return 0; }
#else
int g_spu_win_tries = 4;
static uint64_t g_s = 0x2545F4914F6CDD1Dull;
static uint32_t rnd32(void) { g_s ^= g_s << 13; g_s ^= g_s >> 7; g_s ^= g_s << 17; return (uint32_t)(g_s >> 32); }
static const uint32_t g_sp[] = { 0x00000000u, 0x80000000u, 0x00000001u, 0x807FFFFFu, 0x00800000u, 0x80800000u,
    0x3F800000u, 0xBF800000u, 0x7F7FFFFEu, 0x7F7FFFFFu, 0xFF7FFFFFu, 0x7F800000u, 0xFF800000u, 0x7FC00000u,
    0x7FFFFFFFu, 0xFFFFFFFFu, 0x5F800000u, 0xDF800000u, 0x1F800000u, 0x20000000u, 0x60000000u, 0x00012345u };
static uint32_t word(void) {
    const uint32_t k = rnd32() % 16u;
    if (k < 4) return g_sp[rnd32() % (sizeof g_sp / 4)];
    if (k < 6) return rnd32();                                            /* raw bits */
    if (k < 8) return (rnd32() & 0x807FFFFFu) | ((uint32_t)(rnd32() % 3u + 252u) << 23);   /* near overflow */
    if (k < 10) return (rnd32() & 0x807FFFFFu) | ((uint32_t)(rnd32() % 4u) << 23);         /* near underflow */
    return (rnd32() & 0x807FFFFFu) | ((uint32_t)(rnd32() % 60u + 98u) << 23);              /* ordinary */
}
static u128 rq(void) { u128 r; for (int i = 0; i < 4; i++) r._u32[i] = word(); return r; }
static u128 opq(u128 v) { volatile u128 t = v; return t; }
static long long g_bad, g_n, g_fast;
static void fail(const char* what, int mode, u128 a, u128 b, u128 c, u128 got, u128 want) {
    if (g_bad++ < 30)
        printf("MISMATCH %s mode %d a=%08X%08X%08X%08X b=%08X%08X%08X%08X c=%08X%08X%08X%08X got=%08X%08X%08X%08X want=%08X%08X%08X%08X\n",
               what, mode, a._u32[0], a._u32[1], a._u32[2], a._u32[3], b._u32[0], b._u32[1], b._u32[2], b._u32[3],
               c._u32[0], c._u32[1], c._u32[2], c._u32[3], got._u32[0], got._u32[1], got._u32[2], got._u32[3],
               want._u32[0], want._u32[1], want._u32[2], want._u32[3]);
}
static int same(u128 x, u128 y) { return !memcmp(&x, &y, 16); }
static int same_but_zero_sign(u128 x, u128 y) {
    for (int i = 0; i < 4; i++)
        if (x._u32[i] != y._u32[i] && !((x._u32[i] | y._u32[i]) == 0x80000000u && (x._u32[i] & y._u32[i] & 0x7FFFFFFFu) == 0)) return 0;
    return 1;
}
static int leaf_ok(__m128i l) { return spu_w_ok(l, _mm_setzero_si128(), _mm_setzero_si128()); }
static int helper_fast(__m128 f) {   /* the RZDAZ result test: every |f| <= 0x7F7FFFFE */
    u128 r; memcpy(&r, &f, 16);
    for (int i = 0; i < 4; i++) if ((r._u32[i] & 0x7FFFFFFFu) > 0x7F7FFFFEu) return 0;
    return 1;
}
static int no_e255(u128 x) { for (int i = 0; i < 4; i++) if ((x._u32[i] & 0x7F800000u) == 0x7F800000u) return 0; return 1; }
static __m128 hostf(int op, u128 a, u128 b, u128 c) {    /* the helpers' fast-path value before the +0 */
    __m128 x = spu__f(spu__v(a)), y = spu__f(spu__v(b)), z = spu__f(spu__v(c));
    __asm__("" : "+x"(x), "+x"(y), "+x"(z));
    switch (op) {
    case 0: return _mm_add_ps(x, y);
    case 1: return _mm_sub_ps(x, y);
    case 2: return _mm_mul_ps(x, y);
    case 3: return _mm_fmadd_ps(x, y, z);
    case 4: return _mm_fmsub_ps(x, y, z);
    default: return _mm_fnmadd_ps(x, y, z);
    }
}
static const char* g_fname[6] = { "fa", "fs", "fm", "fma", "fms", "fnms" };
static u128 helper(int op, u128 a, u128 b, u128 c) {
    switch (op) {
    case 0: return spu_fa(a, b);
    case 1: return spu_fs(a, b);
    case 2: return spu_fm(a, b);
    case 3: return spu_fma(a, b, c);
    case 4: return spu_fms(a, b, c);
    default: return spu_fnms(a, b, c);
    }
}
static u128 wform(int op, int raw, u128 a, u128 b, u128 c, __m128i* l) {
    switch (op * 2 + raw) {
    case 0: return spu_wfa(a, b, l);       case 1: return spu_wfa_r(a, b, l);
    case 2: return spu_wfs(a, b, l);       case 3: return spu_wfs_r(a, b, l);
    case 4: return spu_wfm(a, b, l);       case 5: return spu_wfm_r(a, b, l);
    case 6: return spu_wfma(a, b, c, l);   case 7: return spu_wfma_r(a, b, c, l);
    case 8: return spu_wfms(a, b, c, l);   case 9: return spu_wfms_r(a, b, c, l);
    case 10: return spu_wfnms(a, b, c, l); default: return spu_wfnms_r(a, b, c, l);
    }
}
static u128 leafu(__m128i l) { return spu__u(l); }

static void float_ops(int mode, u128 a, u128 b, u128 c) {
    for (int op = 0; op < 6; op++) {
        const u128 h = helper(op, a, b, c);
        const int fast = helper_fast(hostf(op, a, b, c));
        __m128i l0, l1;
        const u128 w0 = wform(op, 0, a, b, c, &l0), w1 = wform(op, 1, a, b, c, &l1);
        g_n++;
        if (leaf_ok(l0) != fast) fail(g_fname[op], mode, a, b, c, leafu(l0), h);
        if (!same(leafu(l0), leafu(l1))) fail("raw leaf", mode, a, b, c, leafu(l1), leafu(l0));
        if (fast) {
            g_fast++;
            if (!same(w0, h)) fail(g_fname[op], mode, a, b, c, w0, h);
            if (!same_but_zero_sign(w1, h)) fail("raw", mode, a, b, c, w1, h);
        }
    }
}
static void cmp_cvt(int mode, u128 a, u128 b) {
    const int ok = no_e255(a) && no_e255(b);
    const int chk = spu_w_ok(_mm_setzero_si128(), _mm_max_epu32(spu_wchk(a), spu_wchk(b)), _mm_setzero_si128());
    g_n++;
    if (chk != ok) fail("wchk", mode, a, b, b, spu__u(spu_wchk(a)), spu__u(spu_wchk(b)));
    if (!ok) return;
    u128 g, w;
    if (!same(g = spu_wfcgt(a, b), w = spu_fcgt(a, b))) fail("fcgt", mode, a, b, b, g, w);
    if (!same(g = spu_wfceq(a, b), w = spu_fceq(a, b))) fail("fceq", mode, a, b, b, g, w);
#define CVT(i8) \
    if (!same(g = spu_wcflts(a, i8), w = spu_cflts(a, i8))) fail("cflts " #i8, mode, a, b, b, g, w); \
    if (!same(g = spu_wcfltu(a, i8), w = spu_cfltu(a, i8))) fail("cfltu " #i8, mode, a, b, b, g, w);
    CVT(173) CVT(165) CVT(155) CVT(150) CVT(100) CVT(46) CVT(30) CVT(240) CVT(0) CVT(255)
#undef CVT
}
/* 3: a raw result may be -0 where the normalized one is +0 */
static u128 negz(u128 x, uint32_t m) {
    for (int i = 0; i < 4; i++) if ((m >> i) & 1 && x._u32[i] == 0) x._u32[i] = 0x80000000u;
    return x;
}
static u128 denz(u128 x, uint32_t m) {    /* zero lanes -> a denormal of either sign */
    for (int i = 0; i < 4; i++)
        if ((x._u32[i] & 0x7FFFFFFFu) == 0)
            x._u32[i] = ((m >> i) & 1 ? 0x80000000u : 0u) | (1u + rnd32() % 0x7FFFFFu);
    return x;
}
static void zero_sign(int mode, u128 a, u128 b, u128 c) {
    for (int i = 0; i < 4; i++) {           /* plant some zeros */
        if (rnd32() % 3 == 0) a._u32[i] = 0;
        if (rnd32() % 3 == 0) b._u32[i] = 0;
        if (rnd32() % 3 == 0) c._u32[i] = 0;
    }
    const uint32_t m = rnd32();
    const u128 a2 = negz(a, m), b2 = negz(b, m >> 4), c2 = negz(c, m >> 8);
    for (int op = 0; op < 6; op++)
        for (int raw = 0; raw < 2; raw++) {
            __m128i l1, l2;
            const u128 w1 = wform(op, raw, a, b, c, &l1), w2 = wform(op, raw, a2, b2, c2, &l2);
            g_n++;
            /* a window commits only when the leaf passes: then the leaf and
             * the result must not depend on the zero signs (a failing leaf --
             * an inf/NaN or overflow lane -- may: e.g. a NaN's sign) */
            if (leaf_ok(l1) != leaf_ok(l2)) fail("zero-sign leaf", mode, a2, b2, c2, leafu(l2), leafu(l1));
            else if (leaf_ok(l1)) {
                if (!same(leafu(l1), leafu(l2))) fail("zero-sign leaf bits", mode, a2, b2, c2, leafu(l2), leafu(l1));
                if (raw ? !same_but_zero_sign(w1, w2) : !same(w1, w2)) fail("zero-sign op", mode, a2, b2, c2, w2, w1);
            }
        }
    if (no_e255(a) && no_e255(b)) {
        if (!same(spu_wfcgt(a, b), spu_wfcgt(a2, b2))) fail("zero-sign fcgt", mode, a2, b2, b2, spu_wfcgt(a2, b2), spu_wfcgt(a, b));
        if (!same(spu_wfceq(a, b), spu_wfceq(a2, b2))) fail("zero-sign fceq", mode, a2, b2, b2, spu_wfceq(a2, b2), spu_wfceq(a, b));
        if (!same(spu_wcflts(a, 173), spu_wcflts(a2, 173))) fail("zero-sign cflts", mode, a2, b2, b2, a2, a);
        if (!same(spu_wcfltu(a, 165), spu_wcfltu(a2, 165))) fail("zero-sign cfltu", mode, a2, b2, b2, a2, a);
    }
    /* 3b (DAZ modes, the only ones lifted code runs in): a raw result may also
     * be a DENORMAL where the statement's is +0 -- clang folds x*1, x-0 and
     * x+(-0) to x, so a denormal operand passes through a raw form unflushed
     * (the +0 of the normalized form flushes it under DAZ) */
    if (mode >= 2) {
        const u128 a3 = denz(a, m), b3 = denz(b, m >> 4), c3 = denz(c, m >> 8);
        for (int op = 0; op < 6; op++)
            for (int raw = 0; raw < 2; raw++) {
                __m128i l1, l3;
                const u128 w1 = wform(op, raw, a, b, c, &l1), w3 = wform(op, raw, a3, b3, c3, &l3);
                g_n++;
                if (leaf_ok(l1) != leaf_ok(l3)) fail("denormal leaf", mode, a3, b3, c3, leafu(l3), leafu(l1));
                else if (leaf_ok(l1)) {
                    if (!same(leafu(l1), leafu(l3))) fail("denormal leaf bits", mode, a3, b3, c3, leafu(l3), leafu(l1));
                    if (raw ? !same_but_zero_sign(w1, w3) : !same(w1, w3)) fail("denormal op", mode, a3, b3, c3, w3, w1);
                }
            }
        if (no_e255(a) && no_e255(b)) {
            if (!same(spu_wfcgt(a, b), spu_wfcgt(a3, b3))) fail("denormal fcgt", mode, a3, b3, b3, spu_wfcgt(a3, b3), spu_wfcgt(a, b));
            if (!same(spu_wfceq(a, b), spu_wfceq(a3, b3))) fail("denormal fceq", mode, a3, b3, b3, spu_wfceq(a3, b3), spu_wfceq(a, b));
            for (int i8 = 0; i8 < 256; i8 += 51) {
                if (!same(spu_wcflts(a, i8), spu_wcflts(a3, i8))) fail("denormal cflts", mode, a3, b3, b3, a3, a);
                if (!same(spu_wcfltu(a, i8), spu_wcfltu(a3, i8))) fail("denormal cfltu", mode, a3, b3, b3, a3, a);
            }
        }
    }
}
static void shuf(int mode) {
    static const uint32_t ks[][4] = { { 0x10111213u, 0x10111213u, 0x10111213u, 0x10111213u },
        { 0x00010203u, 0x08090A0Bu, 0x14151617u, 0x1C1D1E1Fu }, { 0x80031380u, 0x80071780u, 0x800B1B80u, 0x800F1F80u },
        { 0xC0E0801Fu, 0x01020304u, 0x1E1D1C1Bu, 0xFFFFFFFFu } };
    for (int k = 0; k < 4; k++) {
        const u128 a = opq(rq()), b = opq(rq());
        u128 c; memcpy(&c, ks[k], 16);
        if (rnd32() & 1) c._u8[rnd32() % 16] ^= (uint8_t)(1u << (rnd32() % 8));
        c = opq(c);
        const __m128i g = spu_wguard(c, ks[k][0], ks[k][1], ks[k][2], ks[k][3]);
        g_n++;
        if (spu_w_ok(_mm_setzero_si128(), _mm_setzero_si128(), g) != same(c, *(const u128*)ks[k])) fail("guard", mode, a, b, c, spu__u(g), c);
        if (_mm_testz_si128(g, g)) {
            const u128 w = spu_wshufb_k(a, b, ks[k][0], ks[k][1], ks[k][2], ks[k][3]), r = spu_shufb_ref(a, b, c);
            if (!same(w, r)) fail("shufb_k", mode, a, b, c, w, r);
        }
    }
}
static void tree(int mode) {   /* 5: max-tree + ok == AND of the per-leaf tests */
    __m128i acc = _mm_setzero_si128(), oacc = _mm_setzero_si128();
    int all = 1, oall = 1;
    const int n = 1 + (int)(rnd32() % 12u);
    for (int i = 0; i < n; i++) {
        const u128 a = opq(rq()), b = opq(rq());
        __m128i l;
        (void)spu_wfm(a, b, &l);
        all &= helper_fast(hostf(2, a, b, b));
        acc = _mm_max_epu32(acc, l);
        oacc = _mm_max_epu32(oacc, spu_wchk(a));
        oall &= no_e255(a);
    }
    g_n++;
    if (spu_w_ok(acc, oacc, _mm_setzero_si128()) != (all && oall)) fail("tree", mode, spu__u(acc), spu__u(oacc), spu__u(oacc), spu__u(acc), spu__u(oacc));
}
int main(int argc, char** argv) {
    const long iters = argc > 1 ? atol(argv[1]) : 200000;
    static const unsigned modes[4] = { 0x7F80u, 0x1F80u, 0xFFC0u, 0x9FC0u };
    const unsigned saved = _mm_getcsr();
    for (int m = 0; m < 4; m++) {
        _mm_setcsr(modes[m]);
        for (long i = 0; i < iters; i++) {
            const u128 a = opq(rq()), b = opq(rq()), c = opq(rq());
            float_ops(m, a, b, c);
            cmp_cvt(m, a, b);
            zero_sign(m, a, b, c);
            if ((i & 15) == 0) { shuf(m); tree(m); }
        }
        _mm_setcsr(saved);
    }
    printf("%lld checks (%lld float-op cases on the fast path), %lld mismatches\n", g_n, g_fast, g_bad);
    return g_bad != 0;
}
#endif
