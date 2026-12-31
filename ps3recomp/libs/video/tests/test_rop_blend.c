/*
 * ps3recomp - RSX ROP rules (libs/video/rsx_rop.h) without a GPU.
 *
 * Checks the PSO blend key and the shader epilogue variant the backend builds
 * from the guest blend state:
 *  - with every toggle off, the key is the backend's old one (old_key below is
 *    the pre-change rsx_blend_key, kept here as the reference) for every
 *    factor/equation code, and the MRT bits mirror target 0;
 *  - the title's six SetBlendEquation(0xF006) sites (T3) become the two-pass
 *    signed blend, with the factors ignored (both of the title's factor pairs
 *    give the same key);
 *  - SET_BLEND_ENABLE_MRT values the title writes (0x3, 0x9, 0x8);
 *  - fp32 targets, fp16 targets, 0xF005/0xF007, unknown codes, XRGB rules,
 *    CONSTANT_COLOR + CONSTANT_ALPHA, the blend constant decode, fp16;
 *  - the HLSL epilogue text.
 *
 * From external/ps3recomp:
 *   clang-cl /nologo -I libs/video libs/video/tests/test_rop_blend.c /Fe:T/trb.exe && T/trb.exe
 */
#ifndef _CRT_SECURE_NO_WARNINGS
#define _CRT_SECURE_NO_WARNINGS
#endif
#include <math.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>
#include "rsx_rop.h"

static int s_fail, s_pass;
#define CHECK(c, ...) do { if (c) s_pass++; else { s_fail++; printf("[FAIL] " __VA_ARGS__); printf("\n"); } } while (0)

/* ---- the backend's key before this change (reference for the legacy mode) */
static uint32_t old_factor(uint32_t f, int is_alpha)
{
    switch (f & 0xFFFF) {
    case 0x0000: return 1;  case 0x0001: return 2;
    case 0x0300: return is_alpha ? 5u : 3u;  case 0x0301: return is_alpha ? 6u : 4u;
    case 0x0302: return 5;  case 0x0303: return 6;  case 0x0304: return 7;  case 0x0305: return 8;
    case 0x0306: return is_alpha ? 7u : 9u;  case 0x0307: return is_alpha ? 8u : 10u;
    case 0x0308: return 11; case 0x8001: return 14; case 0x8002: return 15;
    case 0x8003: return 14; case 0x8004: return 15;
    default: return 2;
    }
}
static uint32_t old_op(uint32_t e)
{
    switch (e & 0xFFFF) {
    case 0x8007: return 4; case 0x8008: return 5; case 0x800A: return 2; case 0x800B: return 3;
    default: return 1;
    }
}
static uint32_t old_key(uint32_t enable, uint32_t sf, uint32_t df, uint32_t eq)
{
    if (!enable) return 0;
    if (sf == 0 && df == 0)
        return 1u | (5u << 1) | (6u << 6) | (2u << 11) | (6u << 16) | (1u << 21) | (1u << 24);
    return 1u | (old_factor(sf, 0) << 1) | (old_factor(df, 0) << 6) | (old_factor(sf >> 16, 1) << 11)
              | (old_factor(df >> 16, 1) << 16) | (old_op(eq) << 21) | (old_op(eq >> 16) << 24);
}

static rsx_rop_cfg cfg_old(void) { rsx_rop_cfg c; memset(&c, 0, sizeof c); return c; }
static rsx_rop_cfg cfg_new(void)
{
    rsx_rop_cfg c; memset(&c, 0, sizeof c);
    c.mrt = 1; c.sgn = 1; c.f32off = 1; c.round8 = 1; c.alpha_factor = 0; c.xrgb = 0;
    return c;
}
static rsx_rop_in in_of(uint32_t en, uint32_t mrt, uint32_t sf, uint32_t df, uint32_t eq, uint32_t fmt)
{
    rsx_rop_in i; i.blend_enable = en; i.blend_enable_mrt = mrt; i.sfactor = sf; i.dfactor = df;
    i.equation = eq; i.surface_format = fmt; return i;
}
#define KF_SC(k) (((k) >> 1) & 31u)
#define KF_DC(k) (((k) >> 6) & 31u)
#define KF_SA(k) (((k) >> 11) & 31u)
#define KF_DA(k) (((k) >> 16) & 31u)
#define KF_OC(k) (((k) >> 21) & 7u)
#define KF_OA(k) (((k) >> 24) & 7u)

int main(void)
{
    static const uint32_t factors[] = { 0x0000, 0x0001, 0x0300, 0x0301, 0x0302, 0x0303, 0x0304, 0x0305,
                                        0x0306, 0x0307, 0x0308, 0x8001, 0x8002, 0x8003, 0x8004, 0x1234 };
    static const uint32_t eqs[] = { 0x0000, 0x8006, 0x8007, 0x8008, 0x800A, 0x800B, 0xF005, 0xF006, 0xF007, 0x4321 };
    const int nf = (int)(sizeof factors / sizeof factors[0]), ne = (int)(sizeof eqs / sizeof eqs[0]);

    /* 1. legacy equivalence over every factor/equation pair in both halves */
    {
        const rsx_rop_cfg c = cfg_old();
        int bad = 0, n = 0;
        for (int en = 0; en < 2; en++)
        for (int a = 0; a < nf; a++) for (int b = 0; b < nf; b++)
        for (int e1 = 0; e1 < ne; e1++) for (int e2 = 0; e2 < ne; e2 += 3) {
            const uint32_t sf = factors[a] | (factors[(a + 3) % nf] << 16);
            const uint32_t df = factors[b] | (factors[(b + 5) % nf] << 16);
            const uint32_t eq = eqs[e1] | (eqs[e2] << 16);
            for (uint32_t fmt = 1; fmt <= 16; fmt += 5) {
                const rsx_rop_in in = in_of((uint32_t)en, 0, sf, df, eq, fmt);
                const rsx_rop_plan p = rsx_rop_make_plan(&in, &c);
                const uint32_t want = old_key((uint32_t)en, sf, df, eq);
                const uint32_t mirror = en ? RSX_ROP_KEY_MRT_MASK : 0u;
                n++;
                if ((p.key & 0x07FFFFFFu) != want || (p.key & RSX_ROP_KEY_MRT_MASK) != mirror ||
                    (p.key & (RSX_ROP_KEY_SGN_RGB | RSX_ROP_KEY_SGN_A)) || p.rop) {
                    if (bad++ < 4)
                        printf("  legacy key en=%d sf=%08X df=%08X eq=%08X fmt=%u: %08X rop %X, want %08X\n",
                               en, sf, df, eq, fmt, p.key, p.rop, want);
                }
            }
        }
        CHECK(bad == 0, "legacy mode: %d of %d keys differ from the old rsx_blend_key", bad, n);
        /* the never-programmed factors and NULL-state legacy straight alpha */
        const rsx_rop_in in = in_of(1, 0, 0, 0, 0, 8);
        CHECK(rsx_rop_make_plan(&in, &c).key == (old_key(1, 0, 0, 0) | RSX_ROP_KEY_MRT_MASK),
              "legacy straight alpha");
    }

    /* 2. the title's ADD_SIGNED sites (T3: func_00501680(0xF006) -> 0x320 = 0xF006F006) */
    {
        const rsx_rop_cfg c = cfg_new();
        const rsx_rop_in one = in_of(1, 0, 0x00010001, 0x00010001, 0xF006F006, RSX_ROP_FMT_A8R8G8B8);
        const rsx_rop_in sa  = in_of(1, 0, 0x03020302, 0x03030303, 0xF006F006, RSX_ROP_FMT_A8R8G8B8);
        const rsx_rop_plan p1 = rsx_rop_make_plan(&one, &c), p2 = rsx_rop_make_plan(&sa, &c);
        CHECK(p1.key == p2.key, "ADD_SIGNED ignores the factors: ONE/ONE key %08X vs SRC_ALPHA key %08X", p1.key, p2.key);
        CHECK(KF_SC(p1.key) == RSX_ROP_D3D_ONE && KF_DC(p1.key) == RSX_ROP_D3D_ONE &&
              KF_SA(p1.key) == RSX_ROP_D3D_ONE && KF_DA(p1.key) == RSX_ROP_D3D_ONE, "signed: ONE/ONE factors");
        CHECK(KF_OC(p1.key) == RSX_ROP_D3D_OP_ADD && KF_OA(p1.key) == RSX_ROP_D3D_OP_ADD, "0xF006: positive pass ADD");
        CHECK((p1.key & RSX_ROP_KEY_SGN_RGB) && (p1.key & RSX_ROP_KEY_SGN_A), "0xF006F006: both groups signed");
        CHECK(p1.rop == (RSX_ROP_ROUND8 | RSX_ROP_PASS_P | RSX_ROP_SGN_RGB | RSX_ROP_SGN_A | (1u << RSX_ROP_SGN_T_SHIFT)),
              "0xF006 rop %04X", p1.rop);
        CHECK(p1.notes & RSX_ROP_NOTE_SIGNED, "signed note");
        CHECK(rsx_rop_pass(p1.rop) == 1 && rsx_rop_pass(rsx_rop_pass_n(p1.rop)) == 2 &&
              !(rsx_rop_pass_n(p1.rop) & RSX_ROP_PASS_P) && rsx_rop_pass_n(0) == 0, "pass P/N words");
        /* the old mapping kept the factors: ADD with SRC_ALPHA/INV_SRC_ALPHA */
        const rsx_rop_cfg o = cfg_old();
        const rsx_rop_plan po = rsx_rop_make_plan(&sa, &o);
        CHECK(KF_SC(po.key) == RSX_ROP_D3D_SRC_ALPHA && KF_OC(po.key) == RSX_ROP_D3D_OP_ADD && !po.rop,
              "BLEND_SIGNED=0: the old ADD with the programmed factors");
        /* 0xF005: dst - s8(src): positive pass REV_SUBTRACT */
        const rsx_rop_in f5 = in_of(1, 0, 1, 1, 0xF005F005, RSX_ROP_FMT_A8R8G8B8);
        const rsx_rop_plan p5 = rsx_rop_make_plan(&f5, &c);
        CHECK(KF_OC(p5.key) == RSX_ROP_D3D_OP_REV_SUBTRACT && KF_OA(p5.key) == RSX_ROP_D3D_OP_REV_SUBTRACT &&
              (p5.key & RSX_ROP_KEY_SGN_RGB), "0xF005: REV_SUBTRACT positive pass");
        /* signed RGB only, alpha a plain ADD with its factors */
        const rsx_rop_in mix = in_of(1, 0, 0x03020302, 0x03030303, 0x8006F006, RSX_ROP_FMT_A8R8G8B8);
        const rsx_rop_plan pm = rsx_rop_make_plan(&mix, &c);
        CHECK((pm.key & RSX_ROP_KEY_SGN_RGB) && !(pm.key & RSX_ROP_KEY_SGN_A) &&
              KF_SA(pm.key) == RSX_ROP_D3D_SRC_ALPHA && KF_SC(pm.key) == RSX_ROP_D3D_ONE &&
              (pm.rop & RSX_ROP_SGN_RGB) && !(pm.rop & RSX_ROP_SGN_A), "signed RGB, plain alpha");
        /* 0xF007: approximated (said), not two-pass */
        const rsx_rop_in f7 = in_of(1, 0, 1, 1, 0xF007F007, RSX_ROP_FMT_A8R8G8B8);
        const rsx_rop_plan p7 = rsx_rop_make_plan(&f7, &c);
        CHECK((p7.notes & RSX_ROP_NOTE_F007) && !(p7.key & RSX_ROP_KEY_SGN_RGB) && KF_OC(p7.key) == RSX_ROP_D3D_OP_ADD &&
              !rsx_rop_pass(p7.rop), "0xF007 approximated as ADD and noted");
        /* fp16 target: the plain add / subtract, no two-pass */
        const rsx_rop_in fh = in_of(1, 0, 0x03020302, 1, 0xF005F006, RSX_ROP_FMT_F_W16Z16Y16X16);
        const rsx_rop_plan ph = rsx_rop_make_plan(&fh, &c);
        CHECK(!(ph.key & (RSX_ROP_KEY_SGN_RGB | RSX_ROP_KEY_SGN_A)) && KF_OC(ph.key) == RSX_ROP_D3D_OP_ADD &&
              KF_OA(ph.key) == RSX_ROP_D3D_OP_REV_SUBTRACT && KF_SC(ph.key) == RSX_ROP_D3D_ONE &&
              (ph.notes & RSX_ROP_NOTE_SIGNED_FLOAT) && !(ph.rop & RSX_ROP_ROUND8), "signed on fp16");
        /* unknown equation */
        const rsx_rop_in uq = in_of(1, 0, 1, 1, 0x80061234, RSX_ROP_FMT_A8R8G8B8);
        const rsx_rop_plan pu = rsx_rop_make_plan(&uq, &c);
        CHECK((pu.notes & RSX_ROP_NOTE_EQ_UNKNOWN) && pu.bad_eq == 0x1234 && KF_OC(pu.key) == RSX_ROP_D3D_OP_ADD,
              "unknown equation noted");
    }

    /* 3. SET_BLEND_ENABLE_MRT values the title writes (func_005014F0(m): 0x310 = m&1, 0x36C = m&0xE) */
    {
        const rsx_rop_cfg c = cfg_new();
        static const uint32_t ms[] = { 0x3, 0x9, 0x8, 0x1, 0x0 };
        for (int i = 0; i < 5; i++) {
            const uint32_t m = ms[i];
            const rsx_rop_in in = in_of(m & 1u, m & 0xEu, 0x00010001, 0x00010001, 0x80068006, RSX_ROP_FMT_A8R8G8B8);
            const rsx_rop_plan p = rsx_rop_make_plan(&in, &c);
            int ok = 1;
            for (int t = 0; t < 4; t++) ok &= rsx_rop_key_target_blends(p.key, t) == (int)((m >> t) & 1u);
            CHECK(ok, "MRT enable 0x%X -> key %08X", m, p.key);
            CHECK(((p.key & RSX_ROP_KEY_ANY_EN) != 0) == (m != 0), "MRT 0x%X: any-enable bit", m);
            if (m == 0x8) CHECK(KF_SC(p.key) == RSX_ROP_D3D_ONE, "MRT 0x8: factors kept although target 0 is off");
        }
        /* legacy: target 0 decides for all */
        const rsx_rop_cfg o = cfg_old();
        const rsx_rop_in in8 = in_of(0, 0x8, 1, 1, 0x80068006, RSX_ROP_FMT_A8R8G8B8);
        CHECK(rsx_rop_make_plan(&in8, &o).key == 0, "BLEND_MRT=0: 0x8 blends nothing (old)");
        const rsx_rop_in in9 = in_of(1, 0x8, 1, 1, 0x80068006, RSX_ROP_FMT_A8R8G8B8);
        const uint32_t k9 = rsx_rop_make_plan(&in9, &o).key;
        CHECK(rsx_rop_key_target_blends(k9, 1) && rsx_rop_key_target_blends(k9, 2), "BLEND_MRT=0: 0x9 mirrors (old)");
    }

    /* 4. fp32 targets do not blend */
    {
        rsx_rop_cfg c = cfg_new();
        const rsx_rop_in in = in_of(1, 0xE, 1, 1, 0x80068006, RSX_ROP_FMT_F_W32Z32Y32X32);
        const rsx_rop_plan p = rsx_rop_make_plan(&in, &c);
        CHECK(p.key == 0 && (p.notes & RSX_ROP_NOTE_F32_DROPPED), "fp32: no blend, noted");
        const rsx_rop_in in2 = in_of(1, 0, 1, 1, 0x80068006, RSX_ROP_FMT_F_X32);
        CHECK(rsx_rop_make_plan(&in2, &c).key == 0, "F_X32: no blend");
        c.f32off = 0;
        CHECK(rsx_rop_make_plan(&in, &c).key != 0, "BLEND_F32=0 blends fp32 (old)");
        const rsx_rop_in in3 = in_of(1, 0, 1, 1, 0x80068006, RSX_ROP_FMT_F_W16Z16Y16X16);
        CHECK(rsx_rop_make_plan(&in3, &c).key != 0, "fp16 blends");
    }

    /* 5. XRGB targets */
    {
        rsx_rop_cfg c = cfg_new(); c.xrgb = 1;
        /* 1-DST_ALPHA / DST_ALPHA: DST_ALPHA reads 1 -> ZERO / ONE; alpha = forced src */
        const rsx_rop_in z = in_of(1, 0, 0x03050305, 0x03040304, 0x80068006, RSX_ROP_FMT_X8R8G8B8_Z8R8G8B8);
        const rsx_rop_plan pz = rsx_rop_make_plan(&z, &c);
        CHECK(KF_SC(pz.key) == RSX_ROP_D3D_ZERO && KF_DC(pz.key) == RSX_ROP_D3D_ONE, "XRGB: DST_ALPHA -> 1 (%08X)", pz.key);
        CHECK(KF_SA(pz.key) == RSX_ROP_D3D_ONE && KF_DA(pz.key) == RSX_ROP_D3D_ZERO &&
              ((pz.rop >> RSX_ROP_XA_T_SHIFT) & 0xFu) == 0xFu && !(pz.rop & RSX_ROP_XA_ONE), "XRGB Z: alpha exported 0");
        const rsx_rop_in o = in_of(1, 0, 0x03050305, 0x03040304, 0x80068006, RSX_ROP_FMT_X8R8G8B8_O8R8G8B8);
        CHECK(rsx_rop_make_plan(&o, &c).rop & RSX_ROP_XA_ONE, "XRGB O: alpha exported 1");
        /* SRC_ALPHA colour factors: the shader keeps its alpha, the stored one is forced by the blend */
        const rsx_rop_in zs = in_of(1, 0, 0x03020302, 0x03030303, 0x80068006, RSX_ROP_FMT_X8R8G8B8_Z8R8G8B8);
        const rsx_rop_plan pzs = rsx_rop_make_plan(&zs, &c);
        CHECK(KF_SC(pzs.key) == RSX_ROP_D3D_SRC_ALPHA && KF_SA(pzs.key) == RSX_ROP_D3D_ZERO &&
              KF_DA(pzs.key) == RSX_ROP_D3D_ZERO && ((pzs.rop >> RSX_ROP_XA_T_SHIFT) & 1u) == 0, "XRGB Z, SRC_ALPHA");
        const rsx_rop_in os = in_of(1, 0, 0x03020302, 0x03030303, 0x80068006, RSX_ROP_FMT_X8R8G8B8_O8R8G8B8);
        const rsx_rop_plan pos = rsx_rop_make_plan(&os, &c);
        CHECK(KF_DA(pos.key) == RSX_ROP_D3D_ONE && (pos.notes & RSX_ROP_NOTE_XRGB_KEEPDST), "XRGB O, SRC_ALPHA: keep");
        /* SRC_ALPHA_SATURATE: min(As, 1 - 1) = 0 */
        const rsx_rop_in ss = in_of(1, 0, 0x00010308, 0x00000001, 0x80068006, RSX_ROP_FMT_X8B8G8R8_Z8B8G8R8);
        CHECK(KF_SC(rsx_rop_make_plan(&ss, &c).key) == RSX_ROP_D3D_ZERO, "XRGB: SRC_ALPHA_SATURATE -> 0");
        /* no blend: alpha exported as the X value on every target */
        const rsx_rop_in nb = in_of(0, 0, 0, 0, 0, RSX_ROP_FMT_X1R5G5B5_O1R5G5B5);
        const rsx_rop_plan pnb = rsx_rop_make_plan(&nb, &c);
        CHECK(pnb.key == 0 && pnb.rop == ((0xFu << RSX_ROP_XA_T_SHIFT) | RSX_ROP_XA_ONE), "XRGB O, no blend");
        /* off by default: A8R8G8B8 and ROP_XRGB=0 leave DST_ALPHA alone */
        c.xrgb = 0;
        CHECK(KF_SC(rsx_rop_make_plan(&z, &c).key) == RSX_ROP_D3D_INV_DEST_ALPHA, "ROP_XRGB=0: unchanged");
        CHECK(rsx_rop_xrgb_class(RSX_ROP_FMT_A8R8G8B8) == 0 && rsx_rop_xrgb_class(4) == 1 &&
              rsx_rop_xrgb_class(5) == 2 && rsx_rop_xrgb_class(14) == 1 && rsx_rop_xrgb_class(15) == 2 &&
              rsx_rop_xrgb_class(1) == 1 && rsx_rop_xrgb_class(2) == 2, "XRGB classes");
    }

    /* 6. constant colour + constant alpha (the title's 0x41B17C: CONSTANT_COLOR / ONE_MINUS_CONSTANT_ALPHA) */
    {
        rsx_rop_cfg c = cfg_new();
        const rsx_rop_in in = in_of(1, 0, 0x80018001, 0x80048004, 0x80068006, RSX_ROP_FMT_A8R8G8B8);
        rsx_rop_plan p = rsx_rop_make_plan(&in, &c);
        CHECK((p.notes & RSX_ROP_NOTE_KCONFLICT) && KF_DC(p.key) == RSX_ROP_D3D_INV_BLEND_FACTOR,
              "no ALPHA_FACTOR: conflict noted");
        c.alpha_factor = 1;
        p = rsx_rop_make_plan(&in, &c);
        CHECK(!(p.notes & RSX_ROP_NOTE_KCONFLICT) && KF_DC(p.key) == RSX_ROP_D3D_INV_ALPHA_FACTOR &&
              KF_SC(p.key) == RSX_ROP_D3D_BLEND_FACTOR && KF_DA(p.key) == RSX_ROP_D3D_INV_BLEND_FACTOR,
              "ALPHA_FACTOR in the colour slot only (%08X)", p.key);
    }

    /* 7. the blend constant */
    {
        float k[4];
        rsx_rop_blend_constant(0xCC336699u, 0, RSX_ROP_FMT_A8R8G8B8, 0, 0, k);
        CHECK(fabsf(k[0] - 0.2f) < 1e-6f && fabsf(k[1] - 0.4f) < 1e-6f && fabsf(k[2] - 0.6f) < 1e-6f &&
              fabsf(k[3] - 0.8f) < 1e-6f, "ARGB8 constant");
        rsx_rop_blend_constant(0xCC336699u, 0, RSX_ROP_FMT_A8R8G8B8, 0, 1, k);
        CHECK(k[0] == k[3] && k[1] == k[3] && k[2] == k[3], "splat");
        rsx_rop_blend_constant(0x38003C00u, 0x7C00C000u, RSX_ROP_FMT_F_W16Z16Y16X16, 1, 0, k);
        CHECK(k[0] == 1.0f && k[1] == 0.5f && k[2] == -2.0f && isinf(k[3]) && k[3] > 0, "fp16 constant (%g %g %g %g)",
              (double)k[0], (double)k[1], (double)k[2], (double)k[3]);
        rsx_rop_blend_constant(0x38003C00u, 0x7C00C000u, RSX_ROP_FMT_F_W16Z16Y16X16, 0, 0, k);
        CHECK(fabsf(k[3] - 56.0f / 255.0f) < 1e-6f, "BLEND_C16=0: fp16 targets read ARGB8 (old)");
        int bad = 0;
        for (uint32_t h = 0; h < 65536u; h++) {
            const uint32_t e = (h >> 10) & 31u, m = h & 1023u;
            double v = e == 0 ? ldexp((double)m, -24) : e == 31 ? (m ? NAN : INFINITY) : ldexp(1024.0 + m, (int)e - 25);
            if (h & 0x8000u) v = -v;
            const float f = rsx_rop_half(h);
            if (isnan(v) ? !isnan(f) : (double)f != v) bad++;
        }
        CHECK(bad == 0, "fp16 decode: %d of 65536 wrong", bad);
    }

    /* 8. round8 only for blended 8-bit targets */
    {
        const rsx_rop_cfg c = cfg_new();
        const rsx_rop_in b8 = in_of(1, 0, 0x03020302, 0x03030303, 0x80068006, RSX_ROP_FMT_A8R8G8B8);
        CHECK(rsx_rop_make_plan(&b8, &c).rop == RSX_ROP_ROUND8, "8-bit blend: round8");
        const rsx_rop_in nb = in_of(0, 0, 0x03020302, 0x03030303, 0x80068006, RSX_ROP_FMT_A8R8G8B8);
        CHECK(rsx_rop_make_plan(&nb, &c).rop == 0, "no blend: no variant");
        const rsx_rop_in fh = in_of(1, 0, 0x03020302, 0x03030303, 0x80068006, RSX_ROP_FMT_F_W16Z16Y16X16);
        CHECK(rsx_rop_make_plan(&fh, &c).rop == 0, "fp16 blend: no round8");
    }

    /* 9. the HLSL epilogue */
    {
        static const char single[] =
            "float4 main(PSInput input) : SV_TARGET {\n"
            "    float4 _o = h[0];\n"
            "    return (_o == _o) ? _o : (float4)0;\n}\n";
        char buf[4096];
        strcpy(buf, single);
        CHECK(rsx_rop_apply_epilogue(buf, sizeof buf, 0) == 0 && !strcmp(buf, single), "rop 0: untouched");
        strcpy(buf, single);
        CHECK(rsx_rop_apply_epilogue(buf, sizeof buf, RSX_ROP_ROUND8) == 1 &&
              strstr(buf, "    float4 _rsx_rop = (_o == _o) ? _o : (float4)0;\n") &&
              strstr(buf, "floor(saturate(_c) * 255.0 + 0.5) / 255.0") &&
              strstr(buf, "    return _rsx_rop;\n}\n") && !strstr(buf, "_s, 0.0"), "round8 epilogue");
        const uint32_t sp = RSX_ROP_PASS_P | RSX_ROP_SGN_RGB | (1u << RSX_ROP_SGN_T_SHIFT);
        strcpy(buf, single);
        CHECK(rsx_rop_apply_epilogue(buf, sizeof buf, sp) == 1 && strstr(buf, "max(_s, 0.0)") &&
              strstr(buf, "_c.rgb = _t.rgb;") && !strstr(buf, "_c.a = _t.a;"), "signed positive pass, RGB only");
        strcpy(buf, single);
        CHECK(rsx_rop_apply_epilogue(buf, sizeof buf, rsx_rop_pass_n(sp)) == 1 && strstr(buf, "max(-_s, 0.0)"),
              "signed negative pass");
        static const char mrt[] =
            "struct PSOutput {\n    float4 t0 : SV_TARGET0;\n    float4 t1 : SV_TARGET1;\n    float4 t2 : SV_TARGET2;\n};\n"
            "PSOutput main(PSInput input) {\n"
            "    PSOutput _out;\n"
            "    _out.t0 = h[0];\n    _out.t1 = h[4];\n    _out.t2 = h[6];\n"
            "    return _out;\n}\n";
        strcpy(buf, mrt);
        CHECK(rsx_rop_apply_epilogue(buf, sizeof buf, sp | (0xBu << RSX_ROP_XA_T_SHIFT)) == 1 &&
              strstr(buf, "    PSOutput _rsx_rop = _out;\n") && strstr(buf, "_rsx_rop.t0 = _c;") &&
              strstr(buf, "_rsx_rop.t1 = _c;") && !strstr(buf, "_rsx_rop.t2 = _c;") && !strstr(buf, "t3"),
              "MRT: per-target transform (signed t0, x-alpha t0/t1, nothing on t2)");
        strcpy(buf, "float4 main() : SV_TARGET { return 1; }");
        CHECK(rsx_rop_apply_epilogue(buf, sizeof buf, RSX_ROP_ROUND8) == -1, "unpatchable tail reported");
        strcpy(buf, single);
        CHECK(rsx_rop_apply_epilogue(buf, sizeof single + 8, RSX_ROP_ROUND8) == -1, "too small a buffer reported");
    }

    printf("test_rop_blend: %d passed, %d failed\n", s_pass, s_fail);
    return s_fail ? 1 : 0;
}
