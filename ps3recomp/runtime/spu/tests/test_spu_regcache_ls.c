/*
 * test_spu_regcache_ls.c -- the helpers register-cached lifted code
 * (spu_lifter.py --reg-cache) uses in place of ctx->gpr / spu_ls_read128 /
 * spu_ls_write128 (spu_helpers.h):
 *   - spu_reg <-> u128 (SPU_RV/SPU_RU) round trips, SPU_RW0/SPU_RH0 = the
 *     union's _u32[0]/_u16[0];
 *   - spu_ls_rd/spu_ls_wr with the gate clear == spu_ls_read128/write128
 *     (value, every byte of local store), for every quadword address and
 *     unaligned / out-of-range addresses (the same masking);
 *   - with the gate set they take the full path: the LS watch sees every
 *     access with the same address, direction, pc, lr and bytes;
 *   - spu_ls_gate is set exactly when one of the diagnostics the full path
 *     runs could fire (SPU_LS_LOWREAD, SPU_SMC_WATCH, an LS watch, the
 *     image-2 policy-module probes), and reads unread (-1) gates first;
 *   - the DP arithmetic helpers of register-cached lifts propagate NaNs by the
 *     expression's own operand order (first NaN operand, quieted), whatever
 *     the operands' values or whether they are compile-time constants.
 * Build with any of /arch:AVX2, -msse4.1, plain SSE2, -DSPU_HELPERS_NO_SIMD.
 */
#define SPU_LIFTED_WITH_REG_CACHE 1     /* as a --reg-cache lift's spu_recomp.h does */
#include "spu_helpers.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

/* spu_channels.c's LS watch, as a recorder */
int g_spu_ls_watch_n = 0;
static unsigned long long s_watch_hash, s_watch_calls;
void spu_ls_watch_slow(uint32_t lsa, int is_write, const uint8_t* p, uint32_t pc, uint32_t lr)
{
    unsigned long long h = s_watch_hash ^ 0x9E3779B97F4A7C15ull;
    const uint32_t v[4] = { lsa, (uint32_t)is_write, pc, lr };
    for (int i = 0; i < 4; i++) h = (h ^ v[i]) * 0x100000001B3ull;
    for (int i = 0; i < 16; i++) h = (h ^ p[i]) * 0x100000001B3ull;
    s_watch_hash = h; s_watch_calls++;
}
unsigned* spu_ls_watch_list(int* out_n)
{
    static unsigned l[4];
    if (g_spu_ls_watch_n < 0) g_spu_ls_watch_n = 0;   /* "env unset" */
    *out_n = g_spu_ls_watch_n;
    return l;
}

static int s_fail, s_checks;
#define CHECK(c, ...) do { s_checks++; if (!(c)) { if (s_fail++ < 20) { printf("FAIL %s:%d: ", __FILE__, __LINE__); printf(__VA_ARGS__); printf("\n"); } } } while (0)

static uint64_t s_rng = 0x2545F4914F6CDD1Dull;
static uint32_t rnd(void) { s_rng ^= s_rng << 13; s_rng ^= s_rng >> 7; s_rng ^= s_rng << 17; return (uint32_t)(s_rng >> 32); }

static spu_context A, B;   /* static: 256 KB of local store each */

/* ---- DP model: x86's NaN rule for each operation as written ---- */
static uint64_t d2u(double d) { uint64_t u; memcpy(&u, &d, 8); return u; }
static double u2d(uint64_t u) { double d; memcpy(&d, &u, 8); return d; }
static int nan_u(uint64_t u) { return (u & 0x7FF0000000000000ull) == 0x7FF0000000000000ull && (u & 0x000FFFFFFFFFFFFFull); }
static double m2(double x, double y, double r)
{
    if (nan_u(d2u(x))) return u2d(d2u(x) | 0x0008000000000000ull);
    if (nan_u(d2u(y))) return u2d(d2u(y) | 0x0008000000000000ull);
    return r;
}
static double vadd(double x, double y) { volatile double a = x, b = y; return a + b; }
static double vsub(double x, double y) { volatile double a = x, b = y; return a - b; }
static double vmul(double x, double y) { volatile double a = x, b = y; return a * b; }
static double get_d(u128 r, int i) { return u2d(((uint64_t)r._u32[2 * i] << 32) | r._u32[2 * i + 1]); }
static void set_d(u128* r, int i, double d) { uint64_t u = d2u(d); r->_u32[2 * i] = (uint32_t)(u >> 32); r->_u32[2 * i + 1] = (uint32_t)u; }
static inline u128 dpconst(uint64_t d0, uint64_t d1)
{
    u128 r; r._u32[0] = (uint32_t)(d0 >> 32); r._u32[1] = (uint32_t)d0; r._u32[2] = (uint32_t)(d1 >> 32); r._u32[3] = (uint32_t)d1;
    return r;
}
static double rnd_d(void)
{
    const uint32_t k = rnd() % 10u, s = rnd() & 0x80000000u;
    const uint64_t m = ((uint64_t)rnd() << 32 | rnd()) & 0x000FFFFFFFFFFFFFull;
    switch (k) {
    case 0: case 1: case 2: return u2d((uint64_t)s << 32 | 0x7FF0000000000000ull | (m ? m : 1));   /* NaN, any */
    case 3: return u2d((uint64_t)s << 32 | 0x7FF8000000000000ull | m);                              /* quiet NaN */
    case 4: return u2d((uint64_t)s << 32 | 0x7FF0000000000000ull);                                  /* inf */
    case 5: return u2d((uint64_t)s << 32);                                                          /* 0 */
    case 6: return u2d((uint64_t)s << 32 | m);                                                      /* denormal */
    default: return u2d((uint64_t)s << 32 | ((uint64_t)(1 + rnd() % 2045u) << 52) | m);             /* normal */
    }
}
static void check_dp(u128 a, u128 b, u128 t)
{
    const u128 ra = spu_dfa(a, b), rs = spu_dfs(a, b), rm = spu_dfm(a, b);
    const u128 r1 = spu_dfma(a, b, t), r2 = spu_dfms(a, b, t), r3 = spu_dfnms(a, b, t), r4 = spu_dfnma(a, b, t);
    for (int i = 0; i < 2; i++) {
        const double x = get_d(a, i), y = get_d(b, i), z = get_d(t, i), p = m2(x, y, vmul(x, y));
        const uint64_t e[7] = { d2u(m2(x, y, vadd(x, y))), d2u(m2(x, y, vsub(x, y))), d2u(p),
                                d2u(m2(p, z, vadd(p, z))), d2u(m2(p, z, vsub(p, z))), d2u(m2(z, p, vsub(z, p))),
                                d2u(m2(p, z, vadd(p, z))) ^ 0x8000000000000000ull };
        const u128* g[7] = { &ra, &rs, &rm, &r1, &r2, &r3, &r4 };
        static const char* nm[7] = { "dfa", "dfs", "dfm", "dfma", "dfms", "dfnms", "dfnma" };
        for (int j = 0; j < 7; j++)
            CHECK(d2u(get_d(*g[j], i)) == e[j], "%s(%016llX, %016llX, %016llX) = %016llX, expected %016llX", nm[j],
                  (unsigned long long)d2u(x), (unsigned long long)d2u(y), (unsigned long long)d2u(z),
                  (unsigned long long)d2u(get_d(*g[j], i)), (unsigned long long)e[j]);
    }
}

int main(void)
{
    /* 1. register conversions */
    for (int k = 0; k < 100000; k++) {
        u128 u; for (int i = 0; i < 4; i++) u._u32[i] = rnd();
        spu_reg r = SPU_RV(u);
        u128 back = SPU_RU(r);
        CHECK(memcmp(&u, &back, 16) == 0, "SPU_RU(SPU_RV(x)) != x");
        CHECK(SPU_RW0(r) == u._u32[0], "SPU_RW0 %08X != %08X", SPU_RW0(r), u._u32[0]);
        CHECK(SPU_RH0(r) == u._u16[0], "SPU_RH0 %04X != %04X", SPU_RH0(r), u._u16[0]);
    }

    /* 2. gate clear: equal to the plain accessors, all of local store */
    spu_context_init(&A, 0); spu_context_init(&B, 0);
    for (int i = 0; i < SPU_LS_SIZE; i++) A.ls_store[i] = B.ls_store[i] = (uint8_t)rnd();
    g_spu_ls_probe = 0; g_spu_smc_watch = 0; g_spu_ls_watch_n = 0;
    CHECK(spu_ls_gate(&A) == 0, "gate set with every diagnostic off");
    for (uint32_t a = 0; a < SPU_LS_SIZE; a += 16) {
        const uint32_t lsa = a + (rnd() & 15u) + ((rnd() & 3u) << 18);   /* unaligned, out of range */
        u128 x = spu_ls_read128(&A, lsa), y = spu_ls_rd(&B, B.ls, 0, lsa);
        CHECK(memcmp(&x, &y, 16) == 0, "rd lsa=%05X", lsa);
        u128 v; for (int i = 0; i < 4; i++) v._u32[i] = rnd();
        spu_ls_write128(&A, lsa, v); spu_ls_wr(&B, B.ls, 0, lsa, v);
    }
    CHECK(memcmp(A.ls_store, B.ls_store, SPU_LS_SIZE) == 0, "local store differs after the writes");

    /* 3. gate set: the full path, with the same LS-watch reports */
    g_spu_ls_watch_n = 1;
    A.pc = 0x1234; B.pc = 0x1234; A.gpr[0]._u32[0] = B.gpr[0]._u32[0] = 0x2A50;
    {   /* the same access sequence through spu_ls_read128/write128 on A and
         * spu_ls_rd/spu_ls_wr on B */
        const uint64_t seed = s_rng;
        s_watch_hash = 0; s_watch_calls = 0;
        uint64_t ra = 0, rb = 0;
        for (int k = 0; k < 4096; k++) {
            const uint32_t lsa = rnd();
            u128 v; for (int i = 0; i < 4; i++) v._u32[i] = rnd();
            u128 x = spu_ls_read128(&A, lsa); ra = ra * 31 + x._u32[k & 3];
            spu_ls_write128(&A, lsa ^ 0x40u, v);
        }
        const unsigned long long ha = s_watch_hash, ca = s_watch_calls;
        s_rng = seed; s_watch_hash = 0; s_watch_calls = 0;
        const int g = spu_ls_gate(&B);
        CHECK(g != 0, "gate clear with an LS watch armed");
        for (int k = 0; k < 4096; k++) {
            const uint32_t lsa = rnd();
            u128 v; for (int i = 0; i < 4; i++) v._u32[i] = rnd();
            u128 x = spu_ls_rd(&B, B.ls, g, lsa); rb = rb * 31 + x._u32[k & 3];
            spu_ls_wr(&B, B.ls, g, lsa ^ 0x40u, v);
        }
        CHECK(ca == 8192 && s_watch_calls == ca, "LS watch calls %llu / %llu", ca, s_watch_calls);
        CHECK(ha == s_watch_hash, "LS watch reports differ");
        CHECK(ra == rb, "values read differ (gated path)");
        CHECK(memcmp(A.ls_store, B.ls_store, SPU_LS_SIZE) == 0, "local store differs (gated path)");
    }

    /* 4. the gate itself */
    g_spu_ls_watch_n = 0;
    CHECK(spu_ls_gate(&A) == 0, "gate (all off)");
    g_spu_ls_probe = 1;  CHECK(spu_ls_gate(&A) != 0, "gate (SPU_LS_LOWREAD)"); g_spu_ls_probe = 0;
    g_spu_smc_watch = 1; CHECK(spu_ls_gate(&A) != 0, "gate (SPU_SMC_WATCH)"); g_spu_smc_watch = 0;
    g_spu_ls_watch_n = 2; CHECK(spu_ls_gate(&A) != 0, "gate (LS watch)"); g_spu_ls_watch_n = 0;
    A.image_id = 2; A.policy_mode = 0; CHECK(spu_ls_gate(&A) == 0, "gate (image 2, no policy mode)");
    A.policy_mode = 1; CHECK(spu_ls_gate(&A) != 0, "gate (image 2 policy module)");
    A.image_id = 3; CHECK(spu_ls_gate(&A) == 0, "gate (policy mode, image 3)");
    A.image_id = 0; A.policy_mode = 0;
    g_spu_ls_probe = -1; g_spu_smc_watch = -1; g_spu_ls_watch_n = -1;    /* unread: read like the probes */
    const int g0 = spu_ls_gate(&A);
    CHECK(g_spu_ls_probe == (getenv("SPU_LS_LOWREAD") ? 1 : 0) && g_spu_smc_watch == (getenv("SPU_SMC_WATCH") ? 1 : 0) &&
          g_spu_ls_watch_n == 0, "unread gates not read");
    CHECK(g0 == ((g_spu_ls_probe | g_spu_smc_watch) != 0), "gate after reading the env");

    /* 5. DP NaN propagation: the expression's operand order */
    for (int k = 0; k < 400000; k++) {
        u128 a, b, t;
        for (int i = 0; i < 2; i++) {
            set_d(&a, i, rnd_d()); set_d(&b, i, rnd_d()); set_d(&t, i, rnd_d());
        }
        check_dp(a, b, t);
    }
    {   /* constant NaN operands (as register caching lets clang see them) */
        u128 v; set_d(&v, 0, u2d(0x7FF0000000000123ull)); set_d(&v, 1, u2d(0xFFF4000000000456ull));
        const u128 c1 = dpconst(0x7FF8000000000ABCull, 0xFFF0000000000001ull);
        const u128 c2 = dpconst(0x3FF0000000000000ull, 0x7FF8000012345678ull);
        check_dp(c1, v, c2); check_dp(v, c1, c2); check_dp(c2, c1, v); check_dp(c1, c2, v);
    }

    printf("test_spu_regcache_ls: %d checks, %d failures (%s)\n", s_checks, s_fail,
#if SPU_SIMD_X86 && defined(__AVX2__)
           "AVX2"
#elif SPU_SIMD_X86 && defined(__SSE4_1__)
           "SSE4.1"
#elif SPU_SIMD_X86
           "SSE2"
#else
           "no SIMD"
#endif
           );
    return s_fail != 0;
}
