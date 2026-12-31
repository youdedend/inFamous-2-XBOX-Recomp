/*
 * ps3recomp - rsx_vpc_norm.h test (RSX_CAP_VPC lane sums, VPC_NORM)
 *
 * A  parsing of VPC_NORM / RSX_CAP_VPC values (defaults, every lane, bad input);
 * B  a 5-tap separable blur bank laid out like inFamous 2's glow pyramid
 *    (c[462..466] = offset.xy, weight; horizontal pass weights summing to 1,
 *    vertical pass 2x that, as every capture measured): lane sums, and the
 *    vertical pass normalized back onto the horizontal weights while the
 *    offsets and the horizontal pass stay bit-identical;
 * C  sums that must be left alone (already 1, zero, negative, NaN, inf);
 * D  what that factor does to the pyramid: with the vertical pass at 2x the
 *    20x11 level ends 32x as bright as the 320x180 source and the composite
 *    (BLOOM_MULTIPLIERS 1, 0.25, 0.125, 0.25, 0.09375 over 320..20 levels)
 *    has a gain of 11 instead of 1.72 -- a mid-grey glow source saturates;
 * E  the sum gate (default @2): only the 2.0 vertical passes are rescaled,
 *    never the horizontal passes (1.0) or the water-reflection blur (0.90),
 *    which the same fragment program draws with a different VP.
 *
 * Build (clang-cl, from libs/video/tests):
 *   clang-cl -O2 -I.. test_vpc_norm.c -Fe:test_vpc_norm.exe
 */
#include "rsx_vpc_norm.h"

#include <math.h>
#include <stdio.h>
#include <string.h>

static int g_fail, g_checks;
#define CHECK(c, ...) do { g_checks++; if (!(c)) { g_fail++; printf("FAIL %s:%d: ", __FILE__, __LINE__); \
                                                   printf(__VA_ARGS__); printf("\n"); } } while (0)

static float bank[512 * 4];

static void set_c(unsigned slot, float x, float y, float z, float w)
{
    bank[slot * 4 + 0] = x; bank[slot * 4 + 1] = y; bank[slot * 4 + 2] = z; bank[slot * 4 + 3] = w;
}

/* Taps as fitted from the captures (texel offsets 0, +-1.39, +-3.29; weights
 * 0.183 / 0.295 / 0.1145, normalized). dir 0 = horizontal, 1 = vertical. */
static const float k_off[5] = { 0.0f, 1.39f, -1.39f, 3.29f, -3.29f };
static const float k_w[5]   = { 0.182f, 0.2955f, 0.2955f, 0.1135f, 0.1135f };
static void blur_bank(int dir, float gain, float texel)
{
    memset(bank, 0, sizeof bank);
    set_c(461, 0.0f, 1.0f, 0.0f, 0.0f);                      /* the program's literal */
    for (int i = 0; i < 5; i++)
        set_c(466u - (unsigned)i, dir ? 0.0f : k_off[i] * texel, dir ? k_off[i] * texel : 0.0f,
              k_w[i] * gain, 0.0f);
    set_c(467, 0.5f, -0.5f, 0.5f, 0.5f);                      /* uv = pos * xy + zw */
}

static void test_parse(void)
{
    rsx_vpc_norm_cfg c;
    CHECK(rsx_vpc_norm_parse("62949BCC", &c) && c.fp_id == 0x62949BCCu && c.lo == 462 && c.hi == 466 &&
          c.lane == 2, "defaults: id %08X %u-%u lane %u", c.fp_id, c.lo, c.hi, c.lane);
    CHECK(rsx_vpc_norm_parse("62949bcc:456-467", &c) && c.lo == 456 && c.hi == 467 && c.lane == 2,
          "range: %u-%u lane %u", c.lo, c.hi, c.lane);
    const char* lanes = "xyzw";
    for (unsigned l = 0; l < 4; l++) {
        char s[64]; snprintf(s, sizeof s, "1:10-12.%c", lanes[l]);
        CHECK(rsx_vpc_norm_parse(s, &c) && c.fp_id == 1 && c.lo == 10 && c.hi == 12 && c.lane == l,
              "lane %c -> %u", lanes[l], c.lane);
    }
    static const char* bad[] = { "", "0", "zz", "62949BCC:", "62949BCC:466-462", "62949BCC:462",
                                 "62949BCC:462-466.q", "62949BCC:462-466.zz", "62949BCC:1-600",
                                 "62949BCC junk" };
    for (unsigned i = 0; i < sizeof bad / sizeof bad[0]; i++)
        CHECK(!rsx_vpc_norm_parse(bad[i], &c) && c.fp_id == 0, "accepted bad \"%s\"", bad[i]);
    CHECK(!rsx_vpc_norm_parse(NULL, &c), "NULL accepted");

    unsigned lo = 0, hi = 0;
    CHECK(rsx_vpc_range_parse("456-467", &lo, &hi) && lo == 456 && hi == 467, "range %u-%u", lo, hi);
    CHECK(rsx_vpc_range_parse("461", &lo, &hi) && lo == 461 && hi == 461, "single %u-%u", lo, hi);
    CHECK(!rsx_vpc_range_parse("467-456", &lo, &hi), "reversed range accepted");
    CHECK(!rsx_vpc_range_parse("1-512", &lo, &hi), "slot 512 accepted");
    CHECK(!rsx_vpc_range_parse("x", &lo, &hi) && !rsx_vpc_range_parse("", &lo, &hi), "garbage accepted");
}

static void test_blur_bank(void)
{
    const float texel = 1.0f / 80.0f;
    blur_bank(0, 1.0f, texel);
    const float sh = rsx_vpc_lane_sum(bank, 462, 466, 2);
    CHECK(fabsf(sh - 1.0f) < 1e-5f, "horizontal weights sum %f", sh);
    float before[512 * 4]; memcpy(before, bank, sizeof bank);
    CHECK(fabsf(rsx_vpc_normalize(bank, 462, 466, 2) - 1.0f) < 1e-5f &&
          !memcmp(before, bank, sizeof bank), "a bank already summing to 1 was changed");

    blur_bank(1, 2.0f, 1.0f / 45.0f);
    float hz[5];
    for (int i = 0; i < 5; i++) hz[i] = k_w[i];
    const float sv = rsx_vpc_lane_sum(bank, 462, 466, 2);
    CHECK(fabsf(sv - 2.0f) < 1e-5f, "vertical weights sum %f", sv);
    memcpy(before, bank, sizeof bank);
    const float got = rsx_vpc_normalize(bank, 462, 466, 2);
    CHECK(fabsf(got - 2.0f) < 1e-5f, "normalize returned %f", got);
    CHECK(fabsf(rsx_vpc_lane_sum(bank, 462, 466, 2) - 1.0f) < 1e-5f, "after: sum %f",
          rsx_vpc_lane_sum(bank, 462, 466, 2));
    for (int i = 0; i < 5; i++) {
        const unsigned s = 466u - (unsigned)i;
        CHECK(fabsf(bank[s * 4 + 2] - hz[i]) < 1e-6f, "tap %d weight %f, want %f", i, bank[s * 4 + 2], hz[i]);
        CHECK(bank[s * 4 + 0] == before[s * 4 + 0] && bank[s * 4 + 1] == before[s * 4 + 1] &&
              bank[s * 4 + 3] == before[s * 4 + 3], "tap %d: other lanes changed", i);
    }
    for (unsigned s = 0; s < 512; s++)
        if (s < 462 || s > 466)
            CHECK(!memcmp(&bank[s * 4], &before[s * 4], 16), "slot %u outside the range changed", s);
}

static void test_left_alone(void)
{
    static const float sums[] = { 0.0f, -1.0f };
    for (unsigned k = 0; k < 2; k++) {
        memset(bank, 0, sizeof bank);
        bank[462 * 4 + 2] = sums[k];
        float b[512 * 4]; memcpy(b, bank, sizeof bank);
        rsx_vpc_normalize(bank, 462, 466, 2);
        CHECK(!memcmp(b, bank, sizeof bank), "sum %f was rescaled", sums[k]);
    }
    memset(bank, 0, sizeof bank);
    bank[463 * 4 + 2] = NAN;
    rsx_vpc_normalize(bank, 462, 466, 2);
    CHECK(isnan(bank[463 * 4 + 2]) && bank[462 * 4 + 2] == 0.0f, "NaN sum rescaled");
    memset(bank, 0, sizeof bank);
    bank[463 * 4 + 2] = INFINITY;
    rsx_vpc_normalize(bank, 462, 466, 2);
    CHECK(isinf(bank[463 * 4 + 2]), "inf sum rescaled");
    CHECK(rsx_vpc_lane_sum(bank, 462, 466, 4) == 0.0f && rsx_vpc_lane_sum(NULL, 0, 1, 0) == 0.0f &&
          rsx_vpc_lane_sum(bank, 5, 4, 0) == 0.0f, "bad lane / NULL / empty range not 0");
}

/* The pyramid as the captures run it: level 0 = 320x180 (the glow source S
 * after its own H/V blur), each further level = 2:1 downsample (gain 1) +
 * horizontal blur (sum h) + vertical blur (sum v). Composite =
 * level0 * k0 + sum(level_n * k_n) (fp 1666FA8D added onto 0xE3C000). */
static float pyramid_gain(float h, float v)
{
    static const float k[5] = { 1.0f, 0.25f, 0.125f, 0.25f, 0.09375f };   /* 320,160,80,40,20 */
    float level = h * v, total = 0.0f;                                     /* 320x180 after its blur */
    for (int n = 0; n < 5; n++) {
        total += k[n] * level;
        level *= h * v;                                                    /* next level's blur */
    }
    return total;
}

static void test_pyramid(void)
{
    const float g2 = pyramid_gain(1.0f, 2.0f), g1 = pyramid_gain(1.0f, 1.0f);
    CHECK(fabsf(g2 - 11.0f) < 1e-4f, "2x vertical: composite gain %f, want 11", g2);
    CHECK(fabsf(g1 - 1.71875f) < 1e-4f, "normalized: composite gain %f, want 1.71875", g1);
    /* a glow source of 0.1 (scene 0.5 x glow mask 0.2) over a 0.5 scene */
    CHECK(0.5f + 0.1f * g2 > 1.0f && 0.5f + 0.1f * g1 < 0.7f,
          "saturation: %f vs %f", 0.5f + 0.1f * g2, 0.5f + 0.1f * g1);
}

/* E  the sum gate: by default VPC_NORM only rescales a sum near 2.0 (the
 *    pyramid's vertical passes). The same fragment program blurs the 256x256
 *    water reflection with a different VP (vertical gain measured 0.90) and
 *    the horizontal passes sum to 1; neither may be touched, or the water the
 *    experiment is judged on changes too. "@0" restores normalize-any. */
static void test_gate(void)
{
    rsx_vpc_norm_cfg c;
    CHECK(rsx_vpc_norm_parse("62949BCC", &c) && c.from == 2.0f, "default from %f", (double)c.from);
    CHECK(rsx_vpc_norm_parse("62949BCC@0", &c) && c.from == 0.0f && c.lo == 462 && c.lane == 2,
          "@0: from %f", (double)c.from);
    CHECK(rsx_vpc_norm_parse("62949BCC:456-467.w@1.5", &c) && c.from == 1.5f && c.lo == 456 &&
          c.hi == 467 && c.lane == 3, "range+lane+@: %u-%u lane %u from %f", c.lo, c.hi, c.lane, (double)c.from);
    static const char* bad[] = { "62949BCC@", "62949BCC@-1", "62949BCC@x", "62949BCC@2junk",
                                 "62949BCC@2@3", "62949BCC:462-466@" };
    for (unsigned i = 0; i < sizeof bad / sizeof bad[0]; i++)
        CHECK(!rsx_vpc_norm_parse(bad[i], &c) && c.fp_id == 0, "accepted bad \"%s\"", bad[i]);

    rsx_vpc_norm_cfg two;
    rsx_vpc_norm_parse("62949BCC", &two);
    static const struct { float s; int want; } g2[] = {
        { 2.0f, 1 }, { 1.999f, 1 }, { 1.95f, 1 }, { 2.05f, 1 },     /* the vertical passes (fits 1.9989..2.0000) */
        { 1.0f, 0 }, { 0.8996f, 0 }, { 1.9f, 0 }, { 2.1f, 0 },      /* horizontal, reflection blur, near misses */
        { 0.0f, 0 }, { -2.0f, 0 }, { 4.0f, 0 } };
    for (unsigned i = 0; i < sizeof g2 / sizeof g2[0]; i++)
        CHECK(rsx_vpc_norm_wants(&two, g2[i].s) == g2[i].want, "@2: sum %f -> %d", (double)g2[i].s,
              rsx_vpc_norm_wants(&two, g2[i].s));
    CHECK(!rsx_vpc_norm_wants(&two, NAN) && !rsx_vpc_norm_wants(&two, INFINITY) &&
          !rsx_vpc_norm_wants(NULL, 2.0f), "NaN / inf / NULL cfg accepted");
    rsx_vpc_norm_cfg any;
    rsx_vpc_norm_parse("62949BCC@0", &any);
    CHECK(rsx_vpc_norm_wants(&any, 0.8996f) && rsx_vpc_norm_wants(&any, 2.0f) &&
          !rsx_vpc_norm_wants(&any, 1.0f) && !rsx_vpc_norm_wants(&any, 0.0f), "@0 gate");

    /* One frame's 62949BCC draws as the gate sees them: reflection blur H/V,
     * then the pyramid's H/V pairs. Only the 2.0 banks are rescaled. */
    static const float frame[] = { 1.0f, 0.8996f, 1.0f, 2.0f, 1.0f, 2.0f, 1.0f, 2.0f };
    int rescaled = 0;
    for (unsigned i = 0; i < sizeof frame / sizeof frame[0]; i++) {
        blur_bank((int)(i & 1u), frame[i], 1.0f / 80.0f);
        float before[512 * 4]; memcpy(before, bank, sizeof bank);
        const float s = rsx_vpc_lane_sum(bank, two.lo, two.hi, two.lane);
        if (rsx_vpc_norm_wants(&two, s)) { rsx_vpc_normalize(bank, two.lo, two.hi, two.lane); rescaled++; }
        const float after = rsx_vpc_lane_sum(bank, two.lo, two.hi, two.lane);
        if (frame[i] == 2.0f)
            CHECK(fabsf(after - 1.0f) < 1e-5f, "draw %u: vertical pass sum %f after", i, (double)after);
        else
            CHECK(!memcmp(before, bank, sizeof bank), "draw %u (sum %f) was changed", i, (double)frame[i]);
    }
    CHECK(rescaled == 3, "rescaled %d draws, want 3", rescaled);
}

int main(void)
{
    test_parse();
    test_blur_bank();
    test_left_alone();
    test_pyramid();
    test_gate();
    printf("%s: %d checks, %d failed\n", g_fail ? "FAIL" : "PASS", g_checks, g_fail);
    return g_fail ? 1 : 0;
}
