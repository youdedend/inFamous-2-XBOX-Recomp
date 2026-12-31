/*
 * ps3recomp - the pure parts of the PC post-processing (libs/video/rsx_postfx.h):
 *
 *   parse.aa / parse.sharpen / parse.ids   the settings' and knobs' spellings
 *   cas.weight     the sharpen's negative-lobe weight: 0 at setting 0 (identity),
 *                  in [-0.2, 0], 0 at a hard 0/1 edge and at black / white (no
 *                  halo, no clipping), largest (-0.2 * s) on a flat mid-grey,
 *                  monotonic in the setting
 *   cas.px         flat colour unchanged at every setting, setting 0 the identity
 *                  on random neighbourhoods, the kernel normalised (weights sum
 *                  to 1), a soft bump raised, results in [0, 1]
 *   plan           the passes per (aa, sharpen, masked): none at the PS3 values
 *
 * No D3D, no game data. From external/ps3recomp:
 *   clang-cl /nologo /W3 -I libs/video libs/video/tests/test_postfx.c /Fe:T/test_postfx.exe
 */
#include <math.h>
#include <stdio.h>
#include <stdint.h>
#include "rsx_postfx.h"

static int g_fail, g_pass;
#define CHECK(c, ...) do { if (c) g_pass++; else { g_fail++; printf("FAIL: "); printf(__VA_ARGS__); printf("\n"); } } while (0)

static uint32_t rng = 2463534242u;
static float rnd(void) { rng ^= rng << 13; rng ^= rng >> 17; rng ^= rng << 5; return (float)(rng & 0xFFFFFF) / 16777215.0f; }

int main(void)
{
    /* ---- parse.aa */
    CHECK(rsx_pfx_parse_aa("off") == RSX_PFX_AA_OFF, "aa off");
    CHECK(rsx_pfx_parse_aa("OFF") == RSX_PFX_AA_OFF, "aa OFF");
    CHECK(rsx_pfx_parse_aa("0") == RSX_PFX_AA_OFF, "aa 0");
    CHECK(rsx_pfx_parse_aa("ps3") == RSX_PFX_AA_OFF, "aa ps3");
    CHECK(rsx_pfx_parse_aa(" none ") == RSX_PFX_AA_OFF, "aa none");
    CHECK(rsx_pfx_parse_aa("fast") == RSX_PFX_AA_FAST, "aa fast");
    CHECK(rsx_pfx_parse_aa(" Fast\r\n") == RSX_PFX_AA_FAST, "aa Fast CRLF");
    CHECK(rsx_pfx_parse_aa("fxaa") == RSX_PFX_AA_FAST, "aa fxaa");
    CHECK(rsx_pfx_parse_aa("1") == RSX_PFX_AA_FAST, "aa 1");
    CHECK(rsx_pfx_parse_aa("high") == -1, "aa high is not a value (yet)");
    CHECK(rsx_pfx_parse_aa("2") == -1, "aa 2");
    CHECK(rsx_pfx_parse_aa("") == -1, "aa empty");
    CHECK(rsx_pfx_parse_aa(NULL) == -1, "aa NULL");
    CHECK(rsx_pfx_parse_aa("fastest") == -1, "aa fastest");

    /* ---- parse.sharpen */
    CHECK(rsx_pfx_parse_sharpen("0") == 0, "sharpen 0");
    CHECK(rsx_pfx_parse_sharpen("100") == 100, "sharpen 100");
    CHECK(rsx_pfx_parse_sharpen("50%") == 50, "sharpen 50%%");
    CHECK(rsx_pfx_parse_sharpen(" 25 ") == 25, "sharpen ' 25 '");
    CHECK(rsx_pfx_parse_sharpen("101") == -1, "sharpen 101");
    CHECK(rsx_pfx_parse_sharpen("-1") == -1, "sharpen -1");
    CHECK(rsx_pfx_parse_sharpen("abc") == -1, "sharpen abc");
    CHECK(rsx_pfx_parse_sharpen("5x") == -1, "sharpen 5x");
    CHECK(rsx_pfx_parse_sharpen("") == -1, "sharpen empty");
    CHECK(rsx_pfx_parse_sharpen(NULL) == -1, "sharpen NULL");

    /* ---- parse.ids */
    {
        unsigned ids[8] = {0};
        CHECK(rsx_pfx_parse_ids("E933D344,F4BBE02F", ids, 8) == 2 && ids[0] == 0xE933D344u && ids[1] == 0xF4BBE02Fu,
              "ids two");
        CHECK(rsx_pfx_parse_ids(" e933d344 ", ids, 8) == 1 && ids[0] == 0xE933D344u, "ids one, lower case, spaces");
        CHECK(rsx_pfx_parse_ids("frame", ids, 8) == 0, "ids frame");
        CHECK(rsx_pfx_parse_ids("none", ids, 8) == 0, "ids none");
        CHECK(rsx_pfx_parse_ids("hook", ids, 8) == -1, "ids hook");
        CHECK(rsx_pfx_parse_ids("", ids, 8) == -1, "ids empty");
        CHECK(rsx_pfx_parse_ids(NULL, ids, 8) == -1, "ids NULL");
        CHECK(rsx_pfx_parse_ids("zz", ids, 8) == -2, "ids zz");
        CHECK(rsx_pfx_parse_ids("0", ids, 8) == -2, "ids 0");
        CHECK(rsx_pfx_parse_ids("1,2,3", ids, 2) == -2, "ids over the max");
        CHECK(rsx_pfx_parse_ids("12 34", ids, 8) == -2, "ids without a comma");
        CHECK(rsx_pfx_parse_ids("1FFFFFFFF", ids, 8) == -2, "ids over 32 bits");
    }

    /* ---- cas.weight */
    CHECK(rsx_pfx_cas_weight(0.3f, 0.6f, 0.0f) == 0.0f, "weight 0 at setting 0");
    CHECK(fabsf(rsx_pfx_cas_weight(0.5f, 0.5f, 1.0f) + 0.2f) < 1e-6f, "weight -0.2 on flat mid-grey at 100%%");
    CHECK(fabsf(rsx_pfx_cas_weight(0.5f, 0.5f, 0.5f) + 0.1f) < 1e-6f, "weight -0.1 on flat mid-grey at 50%%");
    CHECK(rsx_pfx_cas_weight(0.0f, 1.0f, 1.0f) == 0.0f, "weight 0 at a hard 0/1 edge");
    CHECK(rsx_pfx_cas_weight(0.9f, 1.0f, 1.0f) == 0.0f, "weight 0 at white");
    CHECK(rsx_pfx_cas_weight(0.0f, 0.2f, 1.0f) == 0.0f, "weight 0 touching black");
    CHECK(rsx_pfx_cas_weight(0.0f, 0.0f, 1.0f) == 0.0f, "weight 0 on black (no division by 0)");
    {
        int bad_range = 0, bad_mono = 0;
        for (int i = 0; i < 20000; i++) {
            float a = rnd(), b = rnd();
            const float mn = a < b ? a : b, mx = a < b ? b : a;
            float prev = 1.0f;
            for (int k = 0; k <= 10; k++) {
                const float w = rsx_pfx_cas_weight(mn, mx, k / 10.0f);
                if (!(w <= 0.0f && w >= -RSX_PFX_CAS_PEAK - 1e-6f)) bad_range++;
                if (w > prev + 1e-7f) bad_mono++;
                prev = w;
            }
        }
        CHECK(bad_range == 0, "weight in [-0.2, 0]: %d out", bad_range);
        CHECK(bad_mono == 0, "weight non-increasing in the setting: %d not", bad_mono);
    }

    /* ---- cas.px */
    {
        int bad_flat = 0, bad_id = 0, bad_rng = 0, bad_norm = 0;
        double maxd = 0.0;
        for (int i = 0; i < 20000; i++) {
            const float c = rnd(), s = rnd();
            const float o = rsx_pfx_cas_px(c, c, c, c, c, s);
            if (fabsf(o - c) > 1e-6f) { bad_flat++; if (fabsf(o - c) > maxd) maxd = fabsf(o - c); }
            const float n = rnd(), so = rnd(), w = rnd(), e = rnd();
            if (rsx_pfx_cas_px(c, n, so, w, e, 0.0f) != c) bad_id++;
            const float q = rsx_pfx_cas_px(c, n, so, w, e, s);
            if (!(q >= 0.0f && q <= 1.0f)) bad_rng++;
            /* normalised: adding a constant d to all five inputs adds d to the output (unclamped region) */
            const float mn = fminf(fminf(fminf(n, so), fminf(w, e)), c), mx = fmaxf(fmaxf(fmaxf(n, so), fmaxf(w, e)), c);
            const float wt = rsx_pfx_cas_weight(mn, mx, s);
            const float sum = 1.0f / (1.0f + 4.0f * wt) + 4.0f * wt / (1.0f + 4.0f * wt);
            if (fabsf(sum - 1.0f) > 1e-5f) bad_norm++;
        }
        CHECK(bad_flat == 0, "flat colour unchanged: %d differ (max %g)", bad_flat, maxd);
        CHECK(bad_id == 0, "setting 0 is the identity: %d differ", bad_id);
        CHECK(bad_rng == 0, "results in [0, 1]: %d out", bad_rng);
        CHECK(bad_norm == 0, "weights sum to 1: %d not", bad_norm);
        const float up = rsx_pfx_cas_px(0.6f, 0.5f, 0.5f, 0.5f, 0.5f, 1.0f);
        CHECK(up > 0.6f, "a soft bump is raised: %f", up);
        const float dn = rsx_pfx_cas_px(0.4f, 0.5f, 0.5f, 0.5f, 0.5f, 1.0f);
        CHECK(dn < 0.4f, "a soft dip is lowered: %f", dn);
        const float half = rsx_pfx_cas_px(0.6f, 0.5f, 0.5f, 0.5f, 0.5f, 0.5f);
        CHECK(half > 0.6f && half < up, "50%% sharpens less than 100%%: %f vs %f", half, up);
        CHECK(rsx_pfx_cas_px(1.0f, 0.0f, 0.0f, 0.0f, 0.0f, 1.0f) == 1.0f, "a hard 0/1 point is left alone");
    }

    /* ---- plan */
    {
        rsx_pfx_step st[2];
        CHECK(rsx_pfx_plan(RSX_PFX_AA_OFF, 0, 1, st) == 0, "PS3 values: no pass");
        CHECK(rsx_pfx_plan(RSX_PFX_AA_OFF, 0, 0, st) == 0, "PS3 values, unmasked: no pass");
        CHECK(rsx_pfx_plan(RSX_PFX_AA_FAST, 0, 1, st) == 1 && st[0].kind == RSX_PFX_FXAA && !st[0].src_prev &&
              st[0].dst_out && st[0].masked, "aa only: one masked pass to the picture");
        CHECK(rsx_pfx_plan(RSX_PFX_AA_OFF, 50, 1, st) == 1 && st[0].kind == RSX_PFX_CAS && !st[0].src_prev &&
              st[0].dst_out && st[0].masked, "sharpen only: one masked pass from the scene");
        CHECK(rsx_pfx_plan(RSX_PFX_AA_FAST, 50, 1, st) == 2 && st[0].kind == RSX_PFX_FXAA && !st[0].dst_out &&
              !st[0].masked && st[1].kind == RSX_PFX_CAS && st[1].src_prev && st[1].dst_out && st[1].masked,
              "both: aa to the temporary, then the masked sharpen from it");
        CHECK(rsx_pfx_plan(RSX_PFX_AA_FAST, 50, 0, st) == 2 && !st[0].masked && !st[1].masked, "both, unmasked");
        CHECK(rsx_pfx_plan(RSX_PFX_AA_FAST, 101, 1, st) == 1, "sharpen out of range: no sharpen");
        CHECK(rsx_pfx_plan(-1, 0, 1, st) == 0, "unknown aa: no pass");
    }

    printf("test_postfx: %d passed, %d failed\n", g_pass, g_fail);
    return g_fail ? 1 : 0;
}
