/*
 * Standalone unit test for the RSX fragment-program decompiler.
 *
 * Build (no D3D12 dependency), from this directory:
 *   cc -std=c11 -Wall -Wextra -I../../../include \
 *       test_fp_decompiler.c ../rsx_fp_decompiler.c -o test_fp
 *
 * Exercises the decode path (word swap, source swizzle/type, opcode -> HLSL,
 * dest mask, inline constants) by hand-assembling tiny programs and checking
 * the generated HLSL contains the expected expressions, then the colour
 * export selection: which register file the fragment colour comes out of, and
 * how many SV_TARGETs a program that writes more than one export gets.
 */

#ifndef _WIN32
#define _POSIX_C_SOURCE 200809L   /* setenv / unsetenv under -std=c11 */
#endif
#include "../rsx_fp_decompiler.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <math.h>
#include "fp_pack_programs.h"   /* fpt_gbuffer: hand-assembled (tests 18+) */

static int g_pass = 0, g_fail = 0;

/* Store host word H into guest bytes so that rsx_fp_read_word(p) == H.
 * rsx_fp_read_word does be32-load then 16-bit half-swap, so we invert: the
 * guest stores big-endian of swap16(H). */
static void put_word(u8* p, u32 h)
{
    u32 be = (h << 16) | (h >> 16);
    p[0] = (u8)(be >> 24); p[1] = (u8)(be >> 16);
    p[2] = (u8)(be >> 8);  p[3] = (u8)(be);
}

static void put_float(u8* p, float f)
{
    u32 h; memcpy(&h, &f, 4);
    put_word(p, h);
}

static void check(const char* test, const char* hlsl, const char* needle)
{
    if (strstr(hlsl, needle)) {
        printf("[PASS] %s -- found \"%s\"\n", test, needle);
        g_pass++;
    } else {
        printf("[FAIL] %s -- missing \"%s\"\nHLSL:\n%s\n", test, needle, hlsl);
        g_fail++;
    }
}

static void check_absent(const char* test, const char* hlsl, const char* needle)
{
    if (!strstr(hlsl, needle)) {
        printf("[PASS] %s -- no \"%s\"\n", test, needle);
        g_pass++;
    } else {
        printf("[FAIL] %s -- unexpected \"%s\"\nHLSL:\n%s\n", test, needle, hlsl);
        g_fail++;
    }
}

static void check_true(const char* test, int cond)
{
    if (cond) { printf("[PASS] %s\n", test); g_pass++; }
    else      { printf("[FAIL] %s\n", test); g_fail++; }
}

/* OPDEST/SRC bit helpers (mirror the decoder's macros). */
#define OPC(x)      ((u32)(x) << 24)
#define OUTMASK_ALL (0xFu << 9)
#define END         (1u << 0)
#define OUTREG(i)   ((u32)(i) << 1)
#define OUTHALF     (1u << 7)
#define INSRC(x)    ((u32)(x) << 13)
#define TEXU(x)     ((u32)(x) << 17)
#define SWZ_IDENT   ((0u<<9)|(1u<<11)|(2u<<13)|(3u<<15))
#define T_TEMP      0u
#define T_INPUT     1u
#define T_CONST     2u
#define REG(i)      ((u32)(i) << 2)
/* The execution condition, exec_if lt/eq/gt at [18:20] with its swizzle at
 * [21:28]. All three bits set is unconditional; an all-zero source word is
 * "never", which suppresses the write -- so every instruction below carries
 * this, as a real program's does. */
#define EXEC_ALWAYS ((7u << 18) | (0u << 21) | (1u << 23) | (2u << 25) | (3u << 27))

/* SHADER_CONTROL: 0x40 exports fp32 (colour from r0/r2/r3/r4), clear exports
 * fp16 (colour from h0/h4/h6/h8). */
#define CTRL_32BIT  0x40u
#define CTRL_16BIT  0x00u

/* ---- Hardware semantics (P0-4, docs/GROUND_TRUTH.md section 3): the rule
 * each env switch encodes, and that the switch restores the old text. ---- */
static void set_env(const char* k, const char* v)   /* v NULL: unset */
{
#ifdef _WIN32
    _putenv_s(k, v ? v : "");
#else
    if (v) setenv(k, v, 1); else unsetenv(k);
#endif
}

static int fp_one(u32 w0, u32 w1, u32 w2, u32 w3, const float* k, u32 ctrl, char* out, u32 n)
{
    u8 prog[32];
    memset(prog, 0, sizeof prog);
    put_word(prog, w0); put_word(prog + 4, w1); put_word(prog + 8, w2); put_word(prog + 12, w3);
    if (k) for (int i = 0; i < 4; i++) put_float(prog + 16 + 4 * i, k[i]);
    return rsx_fp_decompile(prog, k ? 32u : 16u, ctrl, out, n);
}

#define PREC(p)      ((u32)(p) << 22)        /* OPDEST destination precision */
#define SRCMOD(i, m) ((u32)(m) << (19 + 3 * (i)))  /* DWORD2 source i precision */
#define SRC_NEG      (1u << 17)
#define SRC0_ABS     (1u << 29)
#define SRC_HALF     (1u << 8)
#define PERSP        (1u << 31)              /* DWORD3 perspective_corr */
#define SETCC        (1u << 8)

static void test_hw_semantics(void)
{
    static char h[16384];
    static const float k1[4] = { 1.0f, 0.0f, 0.0f, 0.0f };
    static const float k5[4] = { 5.0f, 5.0f, 5.0f, 5.0f };
    static const char* sw[] = { "FP_SRCPREC", "FP_PERSP", "FP_DSTPREC", "FP_HROUND", "FP_CCRULE", "VP_COLSAT" };
    for (u32 i = 0; i < sizeof sw / sizeof sw[0]; i++) set_env(sw[i], NULL);

    /* HW1: source precision modifiers. God rays ADD0CB4D op 8, ADD R2.zw,
     * R1, -R1[sat]: saturate, then negate. Without it the ADD is 0. */
    {
        const u32 w0 = OPC(0x03) | (3u << 11) | OUTREG(2) | END;
        const u32 w1 = T_TEMP | REG(1) | SWZ_IDENT | EXEC_ALWAYS;
        const u32 w2 = T_TEMP | REG(1) | SWZ_IDENT | SRC_NEG | SRCMOD(1, 4);
        fp_one(w0, w1, w2, 0, NULL, CTRL_32BIT, h, sizeof h);
        check("hw1_sat_then_neg", h, "((r[1]).xyzw) + (-(saturate((r[1]).xyzw)))");
        set_env("FP_SRCPREC", "0");
        fp_one(w0, w1, w2, 0, NULL, CTRL_32BIT, h, sizeof h);
        check("hw1_off_old_text", h, "((r[1]).xyzw) + (-((r[1]).xyzw))");
        set_env("FP_SRCPREC", NULL);
        /* saturate BEFORE abs: -|sat(R1)| */
        fp_one(w0, w1 | SRC0_ABS | SRC_NEG, T_TEMP | REG(2) | SWZ_IDENT | SRCMOD(0, 4), 0, NULL,
               CTRL_32BIT, h, sizeof h);
        check("hw1_sat_before_abs", h, "-(abs(saturate((r[1]).xyzw)))");
        /* fx9, as 3200686E op 27 ADD H2.y, -|H2.z|[fx9], c: clamp AFTER abs,
         * negate last -- honoured only with FP_SRCPREC bit 3 (no title
         * instruction needs it: default off) */
        const u32 x0 = OPC(0x03) | (1u << 10) | OUTREG(2) | OUTHALF | END;
        const u32 x1 = T_TEMP | REG(2) | SRC_HALF | (2u << 9) | (2u << 11) | (2u << 13) | (2u << 15) |
                       SRC_NEG | SRC0_ABS | EXEC_ALWAYS;
        const u32 x2 = T_CONST | SWZ_IDENT | SRCMOD(0, 3);
        fp_one(x0, x1, x2, 0, k1, CTRL_16BIT, h, sizeof h);
        check("hw1_fx9_default_off", h, "-(abs((h[2]).zzzz))");
        check_absent("hw1_fx9_default_no_helper", h, "rsx_fx9");
        set_env("FP_SRCPREC", "0x18");
        fp_one(x0, x1, x2, 0, k1, CTRL_16BIT, h, sizeof h);
        check("hw1_fx9_after_abs", h, "-(rsx_fx9(abs((h[2]).zzzz)))");
        check("hw1_fx9_helper", h, "float4 rsx_fx9(float4 x) { return isnan(x) ? (float4)0 : clamp(x, -1.0, 1.0); }");
        /* mode 5 is "does nothing" from hw tests, even when every bit is set */
        set_env("FP_SRCPREC", "0xFF");
        fp_one(x0, x1, (x2 & ~SRCMOD(0, 7)) | SRCMOD(0, 5), 0, k1, CTRL_16BIT, h, sizeof h);
        check("hw1_mode5_noop", h, "-(abs((h[2]).zzzz))");
        /* fx12: NV_fp's range and NaN 0 */
        fp_one(x0, x1, (x2 & ~SRCMOD(0, 7)) | SRCMOD(0, 2), 0, k1, CTRL_16BIT, h, sizeof h);
        check("hw1_fx12", h, "-(rsx_fx12(abs((h[2]).zzzz)))");
        check("hw1_fx12_helper", h, "clamp(x, -2.0, 1.9990234375)");
        /* COL0/COL1 and SSA take no modifier: -|SSA[sat]| stays -|SSA| */
        fp_one(x0 | INSRC(0xE), (x1 & ~(0x3u | (0x3Fu << 2) | SRC_HALF)) | 0x1u,
               SRCMOD(0, 4) | T_CONST | SWZ_IDENT, 0, k1, CTRL_16BIT, h, sizeof h);
        check("hw1_ssa_read", h, "-(abs(((input.face ? (float4)1.0 : (float4)-1.0)).zzzz))");
        check_absent("hw1_ssa_no_sat", h, "saturate(");
        fp_one(x0 | INSRC(0x1), (x1 & ~(0x3u | (0x3Fu << 2) | SRC_HALF)) | 0x1u,
               SRCMOD(0, 4) | T_CONST | SWZ_IDENT, 0, k1, CTRL_16BIT, h, sizeof h);
        check_absent("hw1_col0_no_sat", h, "saturate(");
        /* a branch's DWORD2 is not a modifier field: LOOP whose increment
         * (DWORD2 [19:26]) = 1 reads as no fp16 modifier, no helper */
        {
            u8 lp[48];
            memset(lp, 0, sizeof lp);
            put_word(lp, OPC(0x03) | 0x0u);                                   /* LOOP */
            put_word(lp + 4, 0x1C9DC800u);
            put_word(lp + 8, 0x80080040u);                                    /* branch, end 16 init 0 inc 1 */
            put_word(lp + 12, 0x8u);                                          /* end: word 8 = byte 32 */
            put_word(lp + 16, OPC(0x01) | OUTMASK_ALL | END);
            put_word(lp + 20, T_TEMP | REG(1) | SWZ_IDENT | EXEC_ALWAYS);
            rsx_fp_decompile(lp, 32u, CTRL_32BIT, h, sizeof h);
            check("hw1_loop_decoded", h, "[loop] for (int _l0 = 0; _l0 < 16; _l0 += 1)");
            check_absent("hw1_loop_no_helper", h, "rsx_h16");
        }
        /* fp16 of an fp16 register is the register; of an fp32 one, a round */
        fp_one(x0, x1, (x2 & ~SRCMOD(0, 7)) | SRCMOD(0, 1), 0, k1, CTRL_16BIT, h, sizeof h);
        check("hw1_fp16_of_h_noop", h, "-(abs((h[2]).zzzz))");
        fp_one(x0, x1 & ~SRC_HALF, (x2 & ~SRCMOD(0, 7)) | SRCMOD(0, 1), 0, k1, CTRL_16BIT, h, sizeof h);
        check("hw1_fp16_of_r", h, "-(rsx_h16(abs((r[2]).zzzz)))");
        set_env("FP_SRCPREC", NULL);
    }

    /* HW2: SRC2.perspective_corr -- TEXn * 1/w, 1/w from D3D's clip-w
     * SV_Position.w. TEX R0, TEX2 (the title's screen-space lookups). */
    {
        const u32 w0 = OPC(0x17) | OUTMASK_ALL | INSRC(6) | TEXU(0) | END;
        const u32 w1 = T_INPUT | SWZ_IDENT | EXEC_ALWAYS;
        fp_one(w0, w1, 0, PERSP, NULL, CTRL_32BIT, h, sizeof h);
        check("hw2_persp_read", h, "rsx_tex[0].Sample(rsx_samp[0], (((input.tc2 * rsx_iw)).xyzw).xy)");
        check("hw2_persp_invw", h, "float4 main(PSInput input) : SV_TARGET {\n"
                                   "    const float rsx_iw = 1.0 / input.position.w;\n");
        fp_one(w0, w1, 0, 0, NULL, CTRL_32BIT, h, sizeof h);
        check("hw2_no_flag", h, "rsx_tex[0].Sample(rsx_samp[0], ((input.tc2).xyzw).xy)");
        check_absent("hw2_no_flag_no_invw", h, "rsx_iw");
        /* only TEXn: COL0 with the bit is COL0 */
        fp_one(OPC(0x01) | OUTMASK_ALL | INSRC(1) | END, w1, 0, PERSP, NULL, CTRL_32BIT, h, sizeof h);
        check_absent("hw2_col_unaffected", h, "rsx_iw");
        set_env("FP_PERSP", "0");
        fp_one(w0, w1, 0, PERSP, NULL, CTRL_32BIT, h, sizeof h);
        check("hw2_off_old_text", h, "rsx_tex[0].Sample(rsx_samp[0], ((input.tc2).xyzw).xy)");
        check_absent("hw2_off_no_invw", h, "rsx_iw");
        set_env("FP_PERSP", NULL);
    }

    /* HW3: COL0/COL1 are [0,1]. The clamp is the VS output's (VP_COLSAT=1,
     * rsx_vp_decompiler.c); VP_COLSAT=2 moves it to the fragment read. */
    {
        const u32 w0 = OPC(0x01) | OUTMASK_ALL | INSRC(1) | END;
        const u32 w1 = T_INPUT | SWZ_IDENT | EXEC_ALWAYS;
        fp_one(w0, w1, 0, 0, NULL, CTRL_32BIT, h, sizeof h);
        check("hw3_default_read_raw", h, "((input.col0).xyzw)");
        set_env("VP_COLSAT", "2");
        fp_one(w0, w1, 0, 0, NULL, CTRL_32BIT, h, sizeof h);
        check("hw3_fs_clamp", h, "((saturate(input.col0)).xyzw)");
        set_env("VP_COLSAT", NULL);
    }

    /* HW4: destination precision. MOV_X H0.w, 5 -> fx12 [-2, 2047/1024]. */
    {
        const u32 w0 = OPC(0x01) | (1u << 12) | OUTHALF | PREC(2) | END;
        const u32 w1 = T_CONST | SWZ_IDENT | EXEC_ALWAYS;
        fp_one(w0, w1, 0, 0, k5, CTRL_16BIT, h, sizeof h);
        check("hw4_fx12", h, "{ float4 _v = (float4)((float4(5,5,5,5)).xyzw); _v = rsx_fx12(_v); h[0].w = rsx_h16(_v).w; }");
        check("hw4_fx12_helper", h, "float4 rsx_fx12(float4 x) { return isnan(x) ? (float4)0 : clamp(x, -2.0, 1.9990234375); }");
        /* after the scale, before/with _SAT */
        fp_one(w0 | (1u << 31), w1, 1u << 28, 0, k5, CTRL_16BIT, h, sizeof h);
        check("hw4_scale_prec_sat", h, " * 2.0; _v = rsx_fx12(_v); _v = saturate(_v);");
        /* fx9 dest: T4 only, unused by the title -- FP_DSTPREC bit 3 */
        fp_one((w0 & ~PREC(3)) | PREC(3), w1, 0, 0, k5, CTRL_16BIT, h, sizeof h);
        check_absent("hw4_fx9_default_off", h, "rsx_fx9");
        set_env("FP_DSTPREC", "0x0C");
        fp_one((w0 & ~PREC(3)) | PREC(3), w1, 0, 0, k5, CTRL_16BIT, h, sizeof h);
        check("hw4_fx9_on", h, "_v = rsx_fx9(_v);");
        set_env("FP_DSTPREC", "0");
        fp_one(w0, w1, 0, 0, k5, CTRL_16BIT, h, sizeof h);
        check_absent("hw4_off", h, "rsx_fx12");
        set_env("FP_DSTPREC", NULL);
        /* a pack's result is bits: no conversion */
        fp_one(OPC(0x27) | (1u << 9) | PREC(2) | END, T_TEMP | REG(1) | SRC_HALF | SWZ_IDENT | EXEC_ALWAYS,
               0, 0, NULL, CTRL_32BIT, h, sizeof h);
        check_absent("hw4_not_on_pack", h, "rsx_fx12");
    }

    /* HW5: H registers store fp16 (rsx_h16 on every H write). */
    {
        const u32 w0 = OPC(0x01) | OUTMASK_ALL | OUTHALF | END;
        const u32 w1 = T_TEMP | REG(1) | SWZ_IDENT | EXEC_ALWAYS;
        fp_one(w0, w1, 0, 0, NULL, CTRL_16BIT, h, sizeof h);
        check("hw5_h_store", h, "h[0].xyzw = rsx_h16(_v).xyzw;");
        check("hw5_helper", h, "float4 rsx_h16(float4 x) { return f16tof32(f32tof16(x)); }");
        fp_one(w0 & ~OUTHALF, w1, 0, 0, NULL, CTRL_32BIT, h, sizeof h);
        check_absent("hw5_r_store_exact", h, "rsx_h16");
        set_env("FP_HROUND", "2");
        fp_one(w0, w1, 0, 0, NULL, CTRL_16BIT, h, sizeof h);
        check("hw5_inf_overflow", h, "abs(x) >= 65536.0 ? x * asfloat(0x7F800000u) : f16tof32(f32tof16(x));");
        set_env("FP_HROUND", "0");
        fp_one(w0, w1, 0, 0, NULL, CTRL_16BIT, h, sizeof h);
        check("hw5_off_old_text", h, "h[0].xyzw = _v.xyzw;");
        set_env("FP_HROUND", NULL);
        /* a packed word into an H register keeps its bits */
        fp_one(OPC(0x27) | (1u << 9) | OUTHALF | END, w1, 0, 0, NULL, CTRL_16BIT, h, sizeof h);
        check("hw5_pack_raw", h, "h[0].x = _v.x;");
    }

    /* HW6: NV_fp 3.11.4.4 -- a destination and a CC component change only
     * where the write mask and the condition test pass. MOV_C0 R0.x, k (EQ
     * cc0.x). */
    {
        const u32 w0 = OPC(0x01) | (1u << 9) | SETCC | END;
        const u32 w1 = T_CONST | SWZ_IDENT | (2u << 18);     /* exec_if EQ, cc0.xxxx */
        fp_one(w0, w1, 0, 0, k1, CTRL_32BIT, h, sizeof h);
        check("hw6_pred", h, "bool4 _p = (cc0).xxxx == (float4)0.0;");
        check("hw6_dst_select", h, "r[0].x = _p.x ? _v.x : r[0].x;");
        check("hw6_cc_keeps_old", h, "cc0.x = _p.x ? _v.x : cc0.x;");
        check_absent("hw6_no_lerp", h, "lerp(");
        /* H destination: the register stores fp16, and the CC is generated
         * from that stored value (GenerateCC(DstT)) */
        fp_one(w0 | OUTHALF, w1, 0, 0, k1, CTRL_16BIT, h, sizeof h);
        check("hw6_h_select", h, "h[0].x = _p.x ? rsx_h16(_v).x : h[0].x;");
        check("hw6_h_cc_stored", h, "cc0.x = _p.x ? rsx_h16(_v).x : cc0.x;");
        fp_one(w0 | OUTHALF, w1 | (7u << 18), 0, 0, k1, CTRL_16BIT, h, sizeof h);
        check("hw6_h_uncond_cc_stored", h, "cc0.x = rsx_h16(_v).x;");
        /* "FL": neither the destination nor the CC */
        fp_one(w0, w1 & ~(7u << 18), 0, 0, k1, CTRL_32BIT, h, sizeof h);
        check_absent("hw6_never_no_cc", h, "cc0.x =");
        check_absent("hw6_never_no_dst", h, "r[0].x =");
        /* unconditional: the CC is the written value */
        fp_one(w0, w1 | (7u << 18), 0, 0, k1, CTRL_32BIT, h, sizeof h);
        check("hw6_uncond_cc", h, "cc0.x = _v.x;");
        /* RC (no destination) under a condition */
        fp_one(w0 | (1u << 30), w1, 0, 0, k1, CTRL_32BIT, h, sizeof h);
        check("hw6_rc_cc_keeps_old", h, "cc0.x = _p.x ? _v.x : cc0.x;");
        set_env("FP_CCRULE", "0");
        fp_one(w0, w1, 0, 0, k1, CTRL_32BIT, h, sizeof h);
        check("hw6_off_old_lerp", h, "r[0].x = lerp(r[0].x, _v.x, _p.x);");
        check("hw6_off_old_cc", h, "cc0.x = r[0].x;");
        set_env("FP_CCRULE", NULL);
    }
}

/* The Empire City gate pillar (2026-10-15): the deferred sun pass 6B8AE6FE
 * (title census 6BFFD9CDF07FC47D) feeds the sun's N.L, H5.z = dot(N, -sun),
 * through the source SATURATE in two places:
 *   op 40  MAD_H H7.w, H1, H0, H5.zzzz[src2 sat]       sun weight
 *          = sat(-N.L) * k + sat(N.L), k = 0 or 0.5 (a back-light material bit)
 *   op 43  MUL_H H1.w, H5.zzzz[src0 sat], c(0,0,0,129) specular gate
 * Without the modifier a sun-visible face turned away from the sun (the
 * pillar's left face, N.L = -0.85) got the warm sun colour times a NEGATIVE
 * weight, which drove red and blue below zero and left it green. Hand-built
 * from the census disassembly (word fields as in rsx_fp_decompiler.c). */
static void test_gate_pillar(void)
{
    static char h[16384];
    static const float k129[4] = { 0.0f, 0.0f, 0.0f, 129.0f };
    const u32 zzzz = (2u << 9) | (2u << 11) | (2u << 13) | (2u << 15);
    set_env("FP_SRCPREC", NULL);
    /* op 40 */
    const u32 a0 = OPC(0x04) | (1u << 12) | OUTREG(7) | OUTHALF | END;
    const u32 a1 = T_TEMP | REG(1) | SRC_HALF | SWZ_IDENT | EXEC_ALWAYS;
    const u32 a2 = T_TEMP | REG(0) | SRC_HALF | SWZ_IDENT | SRCMOD(2, 4);
    const u32 a3 = T_TEMP | REG(5) | SRC_HALF | zzzz;
    fp_one(a0, a1, a2, a3, NULL, CTRL_16BIT, h, sizeof h);
    check("pillar_op40_sun_weight_sat", h, "(float4)(((h[1]).xyzw) * ((h[0]).xyzw) + (saturate((h[5]).zzzz)));");
    /* op 43 */
    const u32 b0 = OPC(0x02) | (1u << 12) | OUTREG(1) | OUTHALF | END;
    const u32 b1 = T_TEMP | REG(5) | SRC_HALF | zzzz | EXEC_ALWAYS;
    const u32 b2 = T_CONST | SWZ_IDENT | SRCMOD(0, 4);
    fp_one(b0, b1, b2, 0, k129, CTRL_16BIT, h, sizeof h);
    check("pillar_op43_spec_gate_sat", h, "(float4)((saturate((h[5]).zzzz)) * ((float4(0,0,0,129)).xyzw));");
    /* FP_SRCPREC=0 is the green pillar's text */
    set_env("FP_SRCPREC", "0");
    fp_one(a0, a1, a2, a3, NULL, CTRL_16BIT, h, sizeof h);
    check("pillar_op40_off", h, "(float4)(((h[1]).xyzw) * ((h[0]).xyzw) + ((h[5]).zzzz));");
    fp_one(b0, b1, b2, 0, k129, CTRL_16BIT, h, sizeof h);
    check("pillar_op43_off", h, "(float4)(((h[5]).zzzz) * ((float4(0,0,0,129)).xyzw));");
    set_env("FP_SRCPREC", NULL);
    /* the modifier sits in SRC1 for all three sources: src2's field set on
     * op 40 must not saturate src0/src1, nor src0's on op 43 the constant */
    fp_one(a0, a1, a2, a3, NULL, CTRL_16BIT, h, sizeof h);
    check_absent("pillar_op40_only_src2", h, "saturate((h[1])");
    check_absent("pillar_op40_only_src2_b", h, "saturate((h[0])");
    fp_one(b0, b1, b2, 0, k129, CTRL_16BIT, h, sizeof h);
    check_absent("pillar_op43_only_src0", h, "saturate((float4(0,0,0,129))");
}

int main(void)
{
    char hlsl[16384];
    /* FP_TC89 is read at every decompile (FpSem): unset, every check below sees
     * the default (TEX8 on, TEX9 off); test 1b selects the other levels. */
    set_env("FP_TC89", NULL);

    /* Test 1: MOV r0, COL0  (write all, END). */
    {
        u8 prog[16];
        put_word(prog + 0, OPC(0x01) | OUTMASK_ALL | INSRC(1) | END); /* MOV, COL0 */
        put_word(prog + 4, T_INPUT | SWZ_IDENT | EXEC_ALWAYS);        /* src0 = INPUT */
        put_word(prog + 8, 0);
        put_word(prog + 12, 0);
        int n = rsx_fp_decompile(prog, sizeof(prog), CTRL_32BIT, hlsl, sizeof(hlsl));
        printf("-- test1 MOV: %d instr\n", n);
        check("mov_dest",   hlsl, "r[0].xyzw =");
        check("mov_input",  hlsl, "input.col0");
        check("mov_entry",  hlsl, "float4 main(PSInput input) : SV_TARGET {");
        check("mov_return", hlsl, "    float4 _o = r[0];\n"
                                  "    return (_o == _o) ? _o : (float4)0;\n}\n");
        /* a program that reads neither TEX8 nor TEX9 keeps the old PSInput */
        check_absent("mov_no_tc89_decl", hlsl, "TEXCOORD8");
    }

    /* Test 1b: MOV r0, TEX8 / TEX9 (input_src 0xC / 0xD), FP_TC89. They used
     * to read 0 ("not plumbed"). The VS outputs TEX8 = o15, TEX9 = o6 after
     * TEXCOORD7. By default (level 1) TEX8 is read and TEX9 is 0: TEX8 = o15
     * has nouveau's NV40 output map and the title's code behind it (30 of its
     * 322 programs read TEX8, each as the third colour of a mask-weighted tint,
     * t.x*TEX6 + t.y*TEX7 + t.z*TEX8 -- the gate lanterns' glass -- or a fill
     * colour; the skin program 632599C5 reads TEX8 too, not TEX9). No title
     * program reads TEX9, and its source (RPCS3 o6, nouveau o16) is open.
     * Level 2 reads TEX9 too; level 0 neither. */
    {
        u8 prog[16];
        put_word(prog + 0, OPC(0x01) | OUTMASK_ALL | INSRC(0xC) | END); /* MOV, TEX8 */
        put_word(prog + 4, T_INPUT | SWZ_IDENT | EXEC_ALWAYS);
        put_word(prog + 8, 0);
        put_word(prog + 12, 0);
        rsx_fp_decompile(prog, sizeof(prog), CTRL_32BIT, hlsl, sizeof(hlsl));
        check("tc8_read_default", hlsl, "(float4)((input.tc8).xyzw); r[0].xyzw = _v.xyzw;");
        check("tc89_decl", hlsl, "float4 tc7:TEXCOORD7;\n"
                                 "    float4 tc8:TEXCOORD8; float4 tc9:TEXCOORD9;\n"
                                 "    bool face : SV_IsFrontFace;\n");
        /* with SRC2.perspective_corr (FP_PERSP) like any TEXn */
        put_word(prog + 12, 1u << 31);
        rsx_fp_decompile(prog, sizeof(prog), CTRL_32BIT, hlsl, sizeof(hlsl));
        check("tc8_persp", hlsl, "(float4)(((input.tc8 * rsx_iw)).xyzw);");
        put_word(prog + 12, 0);
        put_word(prog + 0, OPC(0x01) | OUTMASK_ALL | INSRC(0xD) | END); /* MOV, TEX9 */
        rsx_fp_decompile(prog, sizeof(prog), CTRL_32BIT, hlsl, sizeof(hlsl));
        check("tc9_zero_default", hlsl, "(float4)((float4(0,0,0,0)).xyzw); r[0].xyzw = _v.xyzw;");
        check_absent("tc9_no_decl_default", hlsl, "TEXCOORD8");
        set_env("FP_TC89", "2");
        rsx_fp_decompile(prog, sizeof(prog), CTRL_32BIT, hlsl, sizeof(hlsl));
        check("tc9_read_level2", hlsl, "(float4)((input.tc9).xyzw); r[0].xyzw = _v.xyzw;");
        check("tc89_decl_level2", hlsl, "float4 tc8:TEXCOORD8; float4 tc9:TEXCOORD9;");
        set_env("FP_TC89", "0");
        put_word(prog + 0, OPC(0x01) | OUTMASK_ALL | INSRC(0xC) | END); /* MOV, TEX8 */
        rsx_fp_decompile(prog, sizeof(prog), CTRL_32BIT, hlsl, sizeof(hlsl));
        check("tc8_zero_level0", hlsl, "(float4)((float4(0,0,0,0)).xyzw); r[0].xyzw = _v.xyzw;");
        check_absent("tc8_no_decl_level0", hlsl, "TEXCOORD8");
        set_env("FP_TC89", NULL);
        rsx_fp_decompile(prog, sizeof(prog), CTRL_32BIT, hlsl, sizeof(hlsl));
        check("tc8_read_unset_again", hlsl, "(input.tc8).xyzw");
    }

    /* Test 2: MUL r1.xy, r0, r0  (partial write mask). */
    {
        u8 prog[16];
        u32 mask_xy = (1u<<9)|(1u<<10);
        put_word(prog + 0, OPC(0x02) | mask_xy | OUTREG(1) | END); /* MUL, dest r1 */
        put_word(prog + 4, T_TEMP | REG(0) | SWZ_IDENT | EXEC_ALWAYS);
        put_word(prog + 8, T_TEMP | REG(0) | SWZ_IDENT);
        put_word(prog + 12, 0);
        rsx_fp_decompile(prog, sizeof(prog), CTRL_32BIT, hlsl, sizeof(hlsl));
        check("mul_mask", hlsl, "r[1].xy =");
        check("mul_expr", hlsl, "(r[0]).xyzw) * ((r[0]).xyzw)");
    }

    /* Test 3: MAD r0, r0, CONST, r0 with inline constant + saturate. */
    {
        u8 prog[32];
        put_word(prog + 0, OPC(0x04) | OUTMASK_ALL | (1u<<31) | END); /* MAD + SAT */
        put_word(prog + 4, T_TEMP  | REG(0) | SWZ_IDENT | EXEC_ALWAYS);
        put_word(prog + 8, T_CONST | SWZ_IDENT);                      /* src1 CONST */
        put_word(prog + 12, T_TEMP | REG(0) | SWZ_IDENT);
        put_float(prog + 16, 0.5f);  /* inline constant float4 */
        put_float(prog + 20, 0.25f);
        put_float(prog + 24, 0.0f);
        put_float(prog + 28, 1.0f);
        int n = rsx_fp_decompile(prog, sizeof(prog), CTRL_32BIT, hlsl, sizeof(hlsl));
        printf("-- test3 MAD: %d instr\n", n);
        check("mad_sat",   hlsl, "saturate(");
        check("mad_const", hlsl, "float4(0.5,0.25,0,1)");

        /* ...and the buffered variant, which hoists that constant into b1. */
        u32 nk = 0;
        rsx_fp_decompile_buffered_ex(prog, sizeof(prog), CTRL_32BIT, 0,
                                     hlsl, sizeof(hlsl), &nk);
        check_true("mad_buffered_count", nk == 1);
        check("mad_buffered", hlsl, "fp_constants[0]");
    }

    /* Test 4: TEX r0, TC0 from texture unit 3. */
    {
        u8 prog[16];
        put_word(prog + 0, OPC(0x17) | OUTMASK_ALL | INSRC(4) | TEXU(3) | END); /* TEX */
        put_word(prog + 4, T_INPUT | SWZ_IDENT | EXEC_ALWAYS);
        put_word(prog + 8, 0);
        put_word(prog + 12, 0);
        rsx_fp_decompile(prog, sizeof(prog), CTRL_32BIT, hlsl, sizeof(hlsl));
        check("tex_sample", hlsl, "rsx_tex[3].Sample(rsx_samp[3]");
        check("tex_coord",  hlsl, "input.tc0");
    }

    /* Test 5: negate + abs on a source (MOV r0, -|r1|). */
    {
        u8 prog[16];
        put_word(prog + 0, OPC(0x01) | OUTMASK_ALL | END);
        put_word(prog + 4, T_TEMP | REG(1) | SWZ_IDENT | (1u<<17) | (1u<<29)
                           | EXEC_ALWAYS); /* neg+abs */
        put_word(prog + 8, 0);
        put_word(prog + 12, 0);
        rsx_fp_decompile(prog, sizeof(prog), CTRL_32BIT, hlsl, sizeof(hlsl));
        check("neg_abs", hlsl, "-(abs((r[1]).xyzw))");
    }

    /* Test 6: the export register file follows SHADER_CONTROL, not whichever
     * temp was written. A program writing h0 exports h0 with 16-bit exports;
     * with 32-bit ones it exports r0 -- whose .x/.y ARE h0's storage on RSX
     * (one register file), so those lanes are h0 packed back to fp32
     * (RPCS3 RegisterDependencyPass build_barrier32), .z/.w untouched r0. */
    {
        u8 prog[16];
        put_word(prog + 0, OPC(0x01) | OUTMASK_ALL | INSRC(1) | OUTHALF | END);
        put_word(prog + 4, T_INPUT | SWZ_IDENT | EXEC_ALWAYS);
        put_word(prog + 8, 0);
        put_word(prog + 12, 0);
        rsx_fp_decompile(prog, sizeof(prog), CTRL_16BIT, hlsl, sizeof(hlsl));
        check("h0_16bit", hlsl, "float4 _o = h[0];");
        rsx_fp_decompile(prog, sizeof(prog), CTRL_32BIT, hlsl, sizeof(hlsl));
        check("h0_32bit", hlsl, "float4 _o = float4(asfloat(f32tof16(h[0].x) | (f32tof16(h[0].y) << 16)), "
                                "asfloat(f32tof16(h[0].z) | (f32tof16(h[0].w) << 16)), r[0].z, r[0].w);");
    }

    /* Test 7: MRT. The second colour export is r2 with 32-bit exports and h4
     * with 16-bit ones, so the same instruction is a second render target in
     * one mode and an ordinary temp write in the other. A deferred pass
     * writing both planes has to come out as a struct of SV_TARGETs; a
     * material shader accumulating into r2 while its colour goes to h0 must
     * not. */
    {
        u8 prog[32];
        put_word(prog +  0, OPC(0x01) | OUTMASK_ALL | INSRC(1) | OUTREG(0));
        put_word(prog +  4, T_INPUT | SWZ_IDENT | EXEC_ALWAYS);
        put_word(prog +  8, 0);
        put_word(prog + 12, 0);
        put_word(prog + 16, OPC(0x01) | OUTMASK_ALL | INSRC(2) | OUTREG(2) | END);
        put_word(prog + 20, T_INPUT | SWZ_IDENT | EXEC_ALWAYS);
        put_word(prog + 24, 0);
        put_word(prog + 28, 0);

        int n = rsx_fp_decompile(prog, sizeof(prog), CTRL_32BIT, hlsl, sizeof(hlsl));
        printf("-- test7 MRT: %d instr\n", n);
        check("mrt_struct",  hlsl, "struct PSOutput {\n"
                                   "    float4 t0 : SV_TARGET0;\n"
                                   "    float4 t1 : SV_TARGET1;\n"
                                   "};\n");
        check("mrt_entry",   hlsl, "PSOutput main(PSInput input) {");
        check("mrt_t0",      hlsl, "float4 _o0 = r[0];\n"
                                   "    _out.t0 = (_o0 == _o0) ? _o0 : (float4)0;");
        check("mrt_t1",      hlsl, "float4 _o1 = r[2];\n"
                                   "    _out.t1 = (_o1 == _o1) ? _o1 : (float4)0;");
        check("mrt_return",  hlsl, "    return _out;\n}\n");
        check_absent("mrt_no_target2", hlsl, "SV_TARGET2");

        /* ...and the alpha test still patches it, testing target 0's alpha. */
        check_true("mrt_alpha_patched",
                   rsx_fp_apply_alpha_test(hlsl, sizeof(hlsl), 0x204u, 0.5f) == 1);
        check("mrt_alpha_type", hlsl, "PSOutput _rsx_out = _out;");
        check("mrt_alpha_cmp",  hlsl, "if (!(_rsx_out.t0.a > _rsx_alpha_ref)) discard;");

        /* The same program under 16-bit exports: r2 is a plain temp there, so
         * there is one target -- h0, which this program only wrote through r0
         * (h0 = r0.x/.y's halves, unpackHalf2x16 order: low half first). */
        rsx_fp_decompile(prog, sizeof(prog), CTRL_16BIT, hlsl, sizeof(hlsl));
        check_absent("mrt_16bit_single", hlsl, "PSOutput");
        check("mrt_16bit_h0", hlsl, "float4 _o = float4(f16tof32(asuint(r[0].x)), f16tof32(asuint(r[0].x) >> 16), "
                                    "f16tof32(asuint(r[0].y)), f16tof32(asuint(r[0].y) >> 16));");
    }

    /* Test 8: all four exports, and the highest written one decides how many
     * targets come out -- r3 alone still declares SV_TARGET0 through 2. */
    {
        u8 prog[16];
        put_word(prog + 0, OPC(0x01) | OUTMASK_ALL | INSRC(1) | OUTREG(3) | END);
        put_word(prog + 4, T_INPUT | SWZ_IDENT | EXEC_ALWAYS);
        put_word(prog + 8, 0);
        put_word(prog + 12, 0);
        rsx_fp_decompile(prog, sizeof(prog), CTRL_32BIT, hlsl, sizeof(hlsl));
        check("r3_target0", hlsl, "float4 t0 : SV_TARGET0;");
        check("r3_target2", hlsl, "float4 t2 : SV_TARGET2;");
        check("r3_reads",   hlsl, "float4 _o2 = r[3];");
        check_absent("r3_no_target3", hlsl, "SV_TARGET3");
    }

    /* Test 9: the structural hash separates programs that differ only in
     * which export register they write -- so a pipeline cache keyed on it
     * cannot hand an MRT program the single-target program's shader. It is
     * the instruction bytes that are hashed, and the destination register is
     * one of them; nothing had to be added for the MRT case. */
    {
        u8 single[16], mrt[16];
        put_word(single + 0, OPC(0x01) | OUTMASK_ALL | INSRC(1) | OUTREG(0) | END);
        put_word(single + 4, T_INPUT | SWZ_IDENT | EXEC_ALWAYS);
        put_word(single + 8, 0);
        put_word(single + 12, 0);
        memcpy(mrt, single, sizeof mrt);
        put_word(mrt + 0, OPC(0x01) | OUTMASK_ALL | INSRC(1) | OUTREG(2) | END);

        const u64 seed = 1469598103934665603ull;
        const u64 hs = rsx_fp_structural_hash(single, sizeof single, seed);
        const u64 hm = rsx_fp_structural_hash(mrt, sizeof mrt, seed);
        check_true("hash_nonzero", hs != 0 && hm != 0);
        check_true("hash_distinguishes_mrt", hs != hm);
        check_true("hash_stable",
                   hs == rsx_fp_structural_hash(single, sizeof single, seed));
    }

    /* Test 10: IFE with an else branch. The IFE's SRC1/SRC2 hold the else and
     * end addresses in words; each side must land in its own HLSL block, not
     * run one after the other (Crazy Taxi's uber shader drew the city black
     * that way). @0 IFE(cc0.x > 0) else=@32 end=@48; @16 MOV r0,COL0;
     * @32 MOV r0,COL1; @48 LIF r1,r0 END. */
    {
        u8 prog[64];
        const u32 exec_gt_x = (1u << 20);   /* exec_if gr, cond swizzle x */
        put_word(prog +  0, OPC(0x02));
        put_word(prog +  4, exec_gt_x);
        put_word(prog +  8, (1u << 31) | (32u >> 2));   /* branch, else */
        put_word(prog + 12, 48u >> 2);                  /* end */
        put_word(prog + 16, OPC(0x01) | OUTMASK_ALL | INSRC(1));
        put_word(prog + 20, T_INPUT | SWZ_IDENT | EXEC_ALWAYS);
        put_word(prog + 24, 0);
        put_word(prog + 28, 0);
        put_word(prog + 32, OPC(0x01) | OUTMASK_ALL | INSRC(2));
        put_word(prog + 36, T_INPUT | SWZ_IDENT | EXEC_ALWAYS);
        put_word(prog + 40, 0);
        put_word(prog + 44, 0);
        put_word(prog + 48, OPC(0x3C) | OUTMASK_ALL | OUTREG(1) | END);
        put_word(prog + 52, T_TEMP | REG(0) | SWZ_IDENT | EXEC_ALWAYS);
        put_word(prog + 56, 0);
        put_word(prog + 60, 0);
        rsx_fp_decompile(prog, sizeof(prog), CTRL_32BIT, hlsl, sizeof(hlsl));
        const char* ife  = strstr(hlsl, "    if (cc0.x > 0.0) {\n");
        const char* then = strstr(hlsl, "input.col0");
        const char* els  = strstr(hlsl, "    } else {\n");
        const char* alt  = strstr(hlsl, "input.col1");
        const char* lif  = strstr(hlsl, "float4(1.0, ");
        check_true("ife_order", ife && then && els && alt && lif &&
                                ife < then && then < els && els < alt && alt < lif);
        check_absent("ife_not_skipped", hlsl, "flow-control op skipped");
        check_absent("lif_handled", hlsl, "unhandled FP opcode");
    }

    /* Test 11: rsx_fp_scan_program agrees with the walks the D3D12 path used
     * to combine (program size, structural hash, constants) and reports the
     * sampled units; the hash ignores constant values. */
    {
        static rsx_fp_constant_block kb;
        u8 prog[32];
        put_word(prog + 0, OPC(0x04) | OUTMASK_ALL | END);           /* MAD r0, r0, c, r0 */
        put_word(prog + 4, T_TEMP  | REG(0) | SWZ_IDENT | EXEC_ALWAYS);
        put_word(prog + 8, T_CONST | SWZ_IDENT);
        put_word(prog + 12, T_TEMP | REG(0) | SWZ_IDENT);
        put_float(prog + 16, 0.5f); put_float(prog + 20, 0.25f);
        put_float(prog + 24, 0.0f); put_float(prog + 28, 1.0f);
        u32 k[4][4]; u32 sz = 0, tm = 7; u64 h = 0;
        int n = rsx_fp_scan_program(prog, sizeof(prog), 0, k, 4, &sz, &h, &tm);
        check_true("scan_count", n == 1);
        check_true("scan_size", sz == 32 && sz == rsx_fp_program_size(prog, sizeof(prog)));
        check_true("scan_hash", h != 0 && h == rsx_fp_structural_hash(prog, sizeof(prog), 0));
        check_true("scan_values", rsx_fp_collect_constants(prog, sizeof(prog), &kb) == 1 &&
                                  memcmp(k[0], kb.values[0], 16) == 0);
        check_true("scan_texmask_none", tm == 0);
        put_float(prog + 16, 2.0f);
        u64 h2 = 0;
        rsx_fp_scan_program(prog, sizeof(prog), 0, NULL, 4, NULL, &h2, NULL);
        check_true("scan_hash_ignores_constants", h2 == h);
        check_true("scan_too_many_consts", rsx_fp_scan_program(prog, sizeof(prog), 0, k, 0, NULL, NULL, NULL) < 0);
        u8 unterminated[16];
        put_word(unterminated + 0, OPC(0x01) | OUTMASK_ALL | INSRC(1));  /* no END */
        put_word(unterminated + 4, T_INPUT | SWZ_IDENT | EXEC_ALWAYS);
        put_word(unterminated + 8, 0); put_word(unterminated + 12, 0);
        check_true("scan_unterminated", rsx_fp_scan_program(unterminated, sizeof(unterminated), 0, NULL, 4, NULL, NULL, NULL) < 0);
        /* the buffered decompile numbers the same slots */
        u32 nk = 0;
        rsx_fp_decompile_buffered_ex(prog, sizeof(prog), CTRL_32BIT, 0, hlsl, sizeof(hlsl), &nk);
        check_true("scan_matches_decompile", nk == (u32)n);

        u8 tex[16];
        put_word(tex + 0, OPC(0x17) | OUTMASK_ALL | INSRC(4) | TEXU(3) | END); /* TEX unit 3 */
        put_word(tex + 4, T_INPUT | SWZ_IDENT | EXEC_ALWAYS);
        put_word(tex + 8, 0); put_word(tex + 12, 0);
        tm = 0;
        check_true("scan_texmask_unit3", rsx_fp_scan_program(tex, sizeof(tex), 0, NULL, 4, NULL, NULL, &tm) == 0 &&
                                         tm == (1u << 3));
    }

    /* Test 12: the dynamic alpha test (func, ref and quantization from b1). */
    {
        u8 prog[16];
        put_word(prog + 0, OPC(0x01) | OUTMASK_ALL | INSRC(1) | END);
        put_word(prog + 4, T_INPUT | SWZ_IDENT | EXEC_ALWAYS);
        put_word(prog + 8, 0); put_word(prog + 12, 0);
        u32 nk = 0;
        rsx_fp_decompile_buffered_ex(prog, sizeof(prog), CTRL_32BIT, 0, hlsl, sizeof(hlsl), &nk);
        check_true("alpha_dyn_applied", rsx_fp_apply_alpha_test_dynamic(hlsl, sizeof(hlsl)) == 1);
        check("alpha_dyn_ref",   hlsl, "const float _rsx_alpha_ref = fp_alpha.x;");
        check("alpha_dyn_func",  hlsl, "const uint _rsx_f = (uint)fp_alpha.y;");
        check("alpha_dyn_quant", hlsl, "if (fp_alpha.z == 1.0) _rsx_a = round(saturate(_rsx_a) * 255.0);");
        check("alpha_dyn_alpha", hlsl, "float _rsx_a = _rsx_out.a;");
        check("alpha_dyn_discard", hlsl, "if (!_rsx_pass) discard;");
        check("alpha_dyn_return", hlsl, "    return _rsx_out;\n}\n");
        rsx_fp_decompile(prog, sizeof(prog), CTRL_32BIT, hlsl, sizeof(hlsl));
        check_true("alpha_dyn_needs_buffered", rsx_fp_apply_alpha_test_dynamic(hlsl, sizeof(hlsl)) == -1);

        /* MRT: tests colour target 0 */
        u8 mrt[32];
        put_word(mrt +  0, OPC(0x01) | OUTMASK_ALL | INSRC(1) | OUTREG(0));
        put_word(mrt +  4, T_INPUT | SWZ_IDENT | EXEC_ALWAYS);
        put_word(mrt +  8, 0); put_word(mrt + 12, 0);
        put_word(mrt + 16, OPC(0x01) | OUTMASK_ALL | INSRC(2) | OUTREG(2) | END);
        put_word(mrt + 20, T_INPUT | SWZ_IDENT | EXEC_ALWAYS);
        put_word(mrt + 24, 0); put_word(mrt + 28, 0);
        rsx_fp_decompile_buffered_ex(mrt, sizeof(mrt), CTRL_32BIT, 0, hlsl, sizeof(hlsl), &nk);
        check_true("alpha_dyn_mrt_applied", rsx_fp_apply_alpha_test_dynamic(hlsl, sizeof(hlsl)) == 1);
        check("alpha_dyn_mrt_out", hlsl, "PSOutput _rsx_out = _out;");
        check("alpha_dyn_mrt_t0",  hlsl, "float _rsx_a = _rsx_out.t0.a;");
    }

    /* Test 13: cube declarations in the buffered decompile. */
    {
        u8 tex[16];
        put_word(tex + 0, OPC(0x17) | OUTMASK_ALL | INSRC(4) | TEXU(3) | END);
        put_word(tex + 4, T_INPUT | SWZ_IDENT | EXEC_ALWAYS);
        put_word(tex + 8, 0); put_word(tex + 12, 0);
        u32 nk = 0;
        rsx_fp_decompile_buffered_ex(tex, sizeof(tex), CTRL_32BIT, 1u << 3, hlsl, sizeof(hlsl), &nk);
        check("cube_decl",   hlsl, "TextureCube rsx_tex3 : register(t3);");
        check("cube_sample", hlsl, "rsx_tex3.Sample(rsx_samp[3], (");
        rsx_fp_decompile_buffered_ex(tex, sizeof(tex), CTRL_32BIT, 1u << 1, hlsl, sizeof(hlsl), &nk);
        check("cube_other_2d", hlsl, "Texture2D   rsx_tex3 : register(t3);");
    }

    /* Test 14: the alpha reference per surface format (CELL_GCM codes:
     * 11 F_W16Z16Y16X16, 12 F_W32Z32Y32X32, 13 F_X32, others 8-bit). */
    {
        float q = 0.25f; u32 qb; memcpy(&qb, &q, 4);
        check_true("alpha_ref_unorm8",   rsx_fp_alpha_ref(0x80u, 8u) == 128.0f / 255.0f);
        check_true("alpha_ref_fp16",     rsx_fp_alpha_ref(0x3800u, 11u) == 0.5f);
        check_true("alpha_ref_fp32",     rsx_fp_alpha_ref(qb, 12u) == 0.25f && rsx_fp_alpha_ref(qb, 13u) == 0.25f);
        check_true("alpha_ref_a8b8g8r8", rsx_fp_alpha_ref(0x80u, 16u) == 128.0f / 255.0f);
    }

    /* Test 15: depth export (SHADER_CONTROL 0xE): SV_Depth from r1.z, a struct
     * output even with one colour target, and the alpha-test epilogue still
     * finds the struct return. */
    {
        u8 prog[16];
        put_word(prog + 0, OPC(0x01) | OUTMASK_ALL | INSRC(1) | END); /* MOV r0, COL0 */
        put_word(prog + 4, T_INPUT | SWZ_IDENT | EXEC_ALWAYS);
        put_word(prog + 8, 0);
        put_word(prog + 12, 0);
        rsx_fp_decompile(prog, sizeof(prog), CTRL_32BIT | 0xEu, hlsl, sizeof(hlsl));
        check("zexp_decl",  hlsl, "    float depth : SV_Depth;\n");
        check("zexp_entry", hlsl, "PSOutput main(PSInput input) {");
        check("zexp_t0",    hlsl, "    _out.t0 = (_o0 == _o0) ? _o0 : (float4)0;\n");
        check("zexp_write", hlsl, "    _out.depth = saturate(r[1].z);\n    return _out;\n}\n");
        rsx_fp_decompile(prog, sizeof(prog), CTRL_16BIT | 0xEu, hlsl, sizeof(hlsl));
        check("zexp_fp16_from_r1", hlsl, "    _out.depth = saturate(r[1].z);\n");
        rsx_fp_decompile(prog, sizeof(prog), CTRL_32BIT, hlsl, sizeof(hlsl));
        check_absent("zexp_off", hlsl, "SV_Depth");
        u32 nk = 0;
        rsx_fp_decompile_buffered_ex(prog, sizeof(prog), CTRL_32BIT | 0xEu, 0, hlsl, sizeof(hlsl), &nk);
        check_true("zexp_alpha", rsx_fp_apply_alpha_test_dynamic(hlsl, sizeof(hlsl)) == 1);
        check("zexp_alpha_t0", hlsl, "float _rsx_a = _rsx_out.t0.a;");
        check("zexp_alpha_depth_kept", hlsl, "_out.depth = saturate(r[1].z);");
    }

    /* Test 16: SSA, the facing register (input 0xE): +1 front, -1 back from
     * SV_IsFrontFace, declared at the end of PSInput. */
    {
        u8 prog[16];
        put_word(prog + 0, OPC(0x01) | OUTMASK_ALL | INSRC(0xE) | END); /* MOV r0, SSA */
        put_word(prog + 4, T_INPUT | SWZ_IDENT | EXEC_ALWAYS);
        put_word(prog + 8, 0);
        put_word(prog + 12, 0);
        rsx_fp_decompile(prog, sizeof(prog), CTRL_32BIT, hlsl, sizeof(hlsl));
        check("ssa_decl", hlsl, "    bool face : SV_IsFrontFace;\n};\n");
        check("ssa_value", hlsl, "(input.face ? (float4)1.0 : (float4)-1.0)");
    }

    /* Test 17: a buffered program post-processes its texels (rsx_texproc:
     * expansion and sRGB decode from fp_texctl, declared after fp_alpha);
     * an unbuffered one has no per-draw block and samples raw. */
    {
        u8 tex[16];
        put_word(tex + 0, OPC(0x17) | OUTMASK_ALL | INSRC(4) | TEXU(3) | END);
        put_word(tex + 4, T_INPUT | SWZ_IDENT | EXEC_ALWAYS);
        put_word(tex + 8, 0); put_word(tex + 12, 0);
        u32 nk = 0;
        rsx_fp_decompile_buffered_ex(tex, sizeof(tex), CTRL_32BIT, 0, hlsl, sizeof(hlsl), &nk);
        check("texctl_decl", hlsl, "    float4 fp_alpha;\n    uint4 fp_texctl;\n};\n");
        check("texproc_wrap", hlsl, "rsx_texproc(rsx_tex[3].Sample(rsx_samp[3], (");
        check("texproc_unit", hlsl, ".xy), 3u)");
        rsx_fp_decompile(tex, sizeof(tex), CTRL_32BIT, hlsl, sizeof(hlsl));
        check_true("texproc_unbuffered_raw", strstr(hlsl, "rsx_texproc(") == NULL);
    }

    /* Test 18: the shape of inFamous 2's G-buffer character materials
     * (fp_pack_programs.h fpt_gbuffer; Cole's head program 6004A381 has the
     * same sequence). The albedo leaves through PKG R0.x, H4 (linear -> sRGB,
     * 4 x unorm8) ; UPB H0.xyz, R0, and the texel is linearised through
     * PKB R0.x, H2 ; UPG R3.xyz, R0. All four were "unhandled FP opcode ?":
     * h0 kept the mask texel TEX H0.y had put there => green heads. The
     * normal map is a TEX_bx2. */
    {
        u8 p[FPT_GBUFFER_BYTES];
        const u32 sz = fpt_gbuffer(p);
        u32 k[8][4]; u32 slot[8]; u32 size = 0, tm = 0; u64 h = 0;
        const int n = rsx_fp_scan_program_slots(p, sz, 0, k, 8, &size, &h, &tm, slot);
        check_true("gbuf_scan", sz == FPT_GBUFFER_BYTES && n == 1 && size == sz && h != 0);
        check_true("gbuf_scan_slot", slot[0] == 0x40u);
        check_true("gbuf_texmask_units_0_1_7", tm == 0x83u);

        /* The constant slots located the way RPCS3's
         * fragment_program_utils::analyse_fragment_program walks: raw
         * little-endian words, is_any_src_constant = (word & 0x300) == 0x200
         * on any source word, END = word0 bit 8 -- branches included, as in
         * rsx_fp_scan_program_slots. */
        u32 ref_slot[8]; int nref = 0;
        for (u32 off = 0; off + 16 <= sz; off += 16) {
            u32 w[4];
            for (int i = 0; i < 4; i++)
                w[i] = (u32)p[off + 4*i] | ((u32)p[off + 4*i + 1] << 8) |
                       ((u32)p[off + 4*i + 2] << 16) | ((u32)p[off + 4*i + 3] << 24);
            const int end = (w[0] >> 8) & 1u;
            if ((w[1] & 0x300u) == 0x200u || (w[2] & 0x300u) == 0x200u || (w[3] & 0x300u) == 0x200u) {
                if (nref < 8) ref_slot[nref] = off + 16;
                nref++;
                off += 16;
            }
            if (end) break;
        }
        check_true("gbuf_slots_match_rpcs3_walk", nref == n && ref_slot[0] == slot[0]);

        u32 nk = 0;
        rsx_fp_set_min_targets(4);
        const int ni = rsx_fp_decompile_buffered_ex(p, sz, CTRL_16BIT, 0, hlsl, sizeof(hlsl), &nk);
        rsx_fp_set_min_targets(1);
        check_true("gbuf_decompiles", ni == 8 && nk == 1);
        check_absent("gbuf_all_handled", hlsl, "unhandled FP opcode");
        check("gbuf_pkb", hlsl, "{ float4 _v = (float4)(rsx_pkb((h[2]).xyzx)); r[0].x = _v.x; }");
        check("gbuf_upg", hlsl, "{ float4 _v = (float4)(rsx_upg(((r[0]).xyzw).x)); r[3].xyz = _v.xyz; }");
        check("gbuf_pkg", hlsl, "{ float4 _v = (float4)(rsx_pkg((h[4]).xyzx)); r[0].x = _v.x; }");
        /* H registers store fp16 (FP_HROUND, NV_fragment_program 3.11.4.1) */
        check("gbuf_bx2", hlsl, "{ float4 _v = (float4)(rsx_texproc_bx2(rsx_tex[1].Sample(rsx_samp[1], "
                                "((input.tc0).xyzw).xy), 1u)); h[6].yw = rsx_h16(_v).yw; }");
        check("gbuf_mask_plain", hlsl, "rsx_texproc(rsx_tex[7].Sample(rsx_samp[7], ((input.tc0).xyzw).xy), 7u)");
        static const char albedo[] = "{ float4 _v = (float4)(rsx_upb(((r[0]).xyzw).x)); h[0].xyz = rsx_h16(_v).xyz; }";
        const char* mask_tex = strstr(hlsl, "rsx_tex[7].Sample");
        const char* final_albedo = strstr(hlsl, albedo);
        check("gbuf_albedo_unpacked", hlsl, albedo);
        check_true("gbuf_albedo_after_mask_texel", mask_tex && final_albedo && final_albedo > mask_tex);
        check("gbuf_export_h0", hlsl, "    float4 _o0 = h[0];\n");
        check("gbuf_export_h6", hlsl, "    float4 _o2 = h[6];\n");
        check("gbuf_decl_pkg", hlsl, "float rsx_pkg(float4 v) { return rsx_pkb(rsx_l2s(v)); }\n");
        check("gbuf_decl_upg", hlsl, "float4 rsx_upg(float v) { return rsx_s2l(rsx_upb(v)); }\n");
        check("gbuf_decl_bx2", hlsl, "float4 rsx_texproc_bx2(float4 c, uint u) {\n");
        const char* l2s = strstr(hlsl, "float4 rsx_l2s(");
        const char* s2l = strstr(hlsl, "float4 rsx_s2l(");
        const char* pkb = strstr(hlsl, "float rsx_pkb(");
        const char* upb = strstr(hlsl, "float4 rsx_upb(");
        const char* pkg = strstr(hlsl, "float rsx_pkg(");
        const char* upg = strstr(hlsl, "float4 rsx_upg(");
        check_true("gbuf_decl_order", l2s && s2l && pkb && upb && pkg && upg &&
                                      l2s < pkg && pkb < pkg && s2l < upg && upb < upg);
        check_absent("gbuf_only_used_helpers", hlsl, "rsx_pk2(");
        check_absent("gbuf_only_used_helpers2", hlsl, "rsx_up16(");
        check_true("gbuf_decl_before_main", pkg && pkg < strstr(hlsl, "PSOutput main("));
        /* The alpha-test patch anchors on the LAST "    return ": still main's. */
        const char* last_ret = NULL;
        for (const char* q = strstr(hlsl, "    return "); q; q = strstr(q + 1, "    return "))
            last_ret = q;
        check_true("gbuf_last_return_is_mains", last_ret && strncmp(last_ret, "    return _out;", 16) == 0);
    }

    /* Test 19: every pack/unpack opcode, names and the HLSL each becomes. */
    {
        static const struct { u32 op; const char* name; const char* call; const char* decl; int unpack; } t[] = {
            { 0x27, "PKB",  "rsx_pkb((h[1]).xyzw)",          "float rsx_pkb(float4 v)",   0 },
            { 0x2C, "PKG",  "rsx_pkg((h[1]).xyzw)",          "float rsx_pkg(float4 v)",   0 },
            { 0x13, "PK4",  "rsx_pk4((h[1]).xyzw)",          "float rsx_pk4(float4 v)",   0 },
            { 0x24, "PK2",  "rsx_pk2((h[1]).xyzw)",          "float rsx_pk2(float4 v)",   0 },
            { 0x29, "PK16", "rsx_pk16((h[1]).xyzw)",         "float rsx_pk16(float4 v)",  0 },
            { 0x28, "UPB",  "rsx_upb(((r[1]).xyzw).x)",      "float4 rsx_upb(float v)",   1 },
            { 0x2D, "UPG",  "rsx_upg(((r[1]).xyzw).x)",      "float4 rsx_upg(float v)",   1 },
            { 0x14, "UP4",  "rsx_up4(((r[1]).xyzw).x)",      "float4 rsx_up4(float v)",   1 },
            { 0x25, "UP2",  "rsx_up2(((r[1]).xyzw).x)",      "float4 rsx_up2(float v)",   1 },
            { 0x2A, "UP16", "rsx_up16(((r[1]).xyzw).x)",     "float4 rsx_up16(float v)",  1 },
        };
        for (u32 i = 0; i < sizeof t / sizeof t[0]; i++) {
            u8 prog[16];
            const u32 xmask = 1u << 9;
            /* pack: R0.x <- pack(H1) ; unpack: H0.xyzw <- unpack(R1.x) */
            put_word(prog + 0, OPC(t[i].op) | (t[i].unpack ? (OUTMASK_ALL | OUTHALF) : xmask) | END);
            put_word(prog + 4, T_TEMP | REG(1) | (t[i].unpack ? 0u : (1u << 8)) | SWZ_IDENT | EXEC_ALWAYS);
            put_word(prog + 8, 0); put_word(prog + 12, 0);
            char tn[64];
            snprintf(tn, sizeof tn, "pack_name_%s", t[i].name);
            check_true(tn, strcmp(rsx_fp_opcode_name(t[i].op), t[i].name) == 0);
            u32 nk = 0;
            rsx_fp_decompile_buffered_ex(prog, sizeof(prog), CTRL_16BIT, 0, hlsl, sizeof(hlsl), &nk);
            snprintf(tn, sizeof tn, "pack_call_%s", t[i].name);
            check(tn, hlsl, t[i].call);
            snprintf(tn, sizeof tn, "pack_decl_%s", t[i].name);
            check(tn, hlsl, t[i].decl);
            snprintf(tn, sizeof tn, "pack_write_%s", t[i].name);
            check(tn, hlsl, t[i].unpack ? "h[0].xyzw = rsx_h16(_v).xyzw;" : "r[0].x = _v.x;");
            /* the same in an unbuffered program (pure ALU) */
            rsx_fp_decompile(prog, sizeof(prog), CTRL_16BIT, hlsl, sizeof(hlsl));
            snprintf(tn, sizeof tn, "pack_unbuffered_%s", t[i].name);
            check(tn, hlsl, t[i].decl);
        }
        /* A program with no pack op declares none of the helpers. */
        u8 mov[16];
        put_word(mov + 0, OPC(0x01) | OUTMASK_ALL | INSRC(1) | END);
        put_word(mov + 4, T_INPUT | SWZ_IDENT | EXEC_ALWAYS);
        put_word(mov + 8, 0); put_word(mov + 12, 0);
        u32 nk = 0;
        rsx_fp_decompile_buffered_ex(mov, sizeof(mov), CTRL_32BIT, 0, hlsl, sizeof(hlsl), &nk);
        check_absent("pack_none_declared", hlsl, "rsx_pkb");
        check_absent("pack_none_l2s", hlsl, "rsx_l2s");
        check_absent("bx2_none_declared", hlsl, "rsx_texproc_bx2");
    }

    /* Test 20: TEX_bx2 (OPDEST bit 21). Buffered: rsx_texproc_bx2, whose
     * per-unit channel mask is a nibble of fp_alpha.w; unbuffered: the raw
     * sample as before (no per-draw texture state to consult). */
    {
        u8 tex[16];
        put_word(tex + 0, OPC(0x17) | OUTMASK_ALL | INSRC(4) | TEXU(2) | (1u << 21) | END);
        put_word(tex + 4, T_INPUT | SWZ_IDENT | EXEC_ALWAYS);
        put_word(tex + 8, 0); put_word(tex + 12, 0);
        u32 nk = 0;
        rsx_fp_decompile_buffered_ex(tex, sizeof(tex), CTRL_32BIT, 0, hlsl, sizeof(hlsl), &nk);
        check("bx2_call", hlsl, "rsx_texproc_bx2(rsx_tex[2].Sample(rsx_samp[2], ((input.tc0).xyzw).xy), 2u)");
        check("bx2_mask_from_alpha_w", hlsl, "(asuint(fp_alpha.w) >> (u * 4u)) & 0xFu");
        check("bx2_fallback", hlsl, "if (m == 0u) return rsx_texproc(c, u);");
        const char* tp = strstr(hlsl, "float4 rsx_texproc(float4 c, uint u)");
        const char* bp = strstr(hlsl, "float4 rsx_texproc_bx2(float4 c, uint u)");
        check_true("bx2_after_texproc", tp && bp && tp < bp);
        rsx_fp_decompile(tex, sizeof(tex), CTRL_32BIT, hlsl, sizeof(hlsl));
        check_absent("bx2_unbuffered_raw", hlsl, "rsx_texproc");
        check("bx2_unit_not_widened", hlsl, "rsx_tex[2].Sample(rsx_samp[2]");

        /* The per-unit mask the backend uploads. */
        check_true("bx2_dxt5_identity",  rsx_fp_bx2_channel_mask(0x88u, 0xAAE4u, 0x02062000u) == 0xFu);
        check_true("bx2_unset_remap",    rsx_fp_bx2_channel_mask(0x86u, 0u, 0u) == 0xFu);
        check_true("bx2_linear_bit",     rsx_fp_bx2_channel_mask(0xA5u, 0xAAE4u, 0u) == 0xFu);
        check_true("bx2_b8_alpha_forced",rsx_fp_bx2_channel_mask(0xA1u, 0xA9FFu, 0u) == 0x7u); /* A op ONE */
        check_true("bx2_float_none",     rsx_fp_bx2_channel_mask(0x9Au, 0xAAE4u, 0u) == 0u);
        check_true("bx2_hilo_s8_none",   rsx_fp_bx2_channel_mask(0x99u, 0xAAE4u, 0u) == 0u);
        check_true("bx2_depth_ok",       rsx_fp_bx2_channel_mask(0x90u, 0xAAE4u, 0u) == 0xFu);
        check_true("bx2_signed_r_off",   rsx_fp_bx2_channel_mask(0x85u, 0xAAE4u, 0x2u << 28) == 0xEu);
    }

    /* Test 21: SRC2's abs bit (word 3 bit 18, RPCS3 SRC2.abs) and DDX/DDY. */
    {
        u8 prog[16];
        put_word(prog + 0, OPC(0x04) | OUTMASK_ALL | END);          /* MAD r0, r1, r2, |r3| */
        put_word(prog + 4, T_TEMP | REG(1) | SWZ_IDENT | EXEC_ALWAYS);
        put_word(prog + 8, T_TEMP | REG(2) | SWZ_IDENT);
        put_word(prog + 12, T_TEMP | REG(3) | SWZ_IDENT | (1u << 18));
        rsx_fp_decompile(prog, sizeof(prog), CTRL_32BIT, hlsl, sizeof(hlsl));
        check("src2_abs", hlsl, "+ (abs((r[3]).xyzw))");
        put_word(prog + 0, OPC(0x15) | OUTMASK_ALL | END);          /* DDX r0, r1 */
        put_word(prog + 12, 0);
        rsx_fp_decompile(prog, sizeof(prog), CTRL_32BIT, hlsl, sizeof(hlsl));
        check("ddx", hlsl, "ddx((r[1]).xyzw)");
        put_word(prog + 0, OPC(0x16) | OUTMASK_ALL | END);          /* DDY r0, r1 */
        rsx_fp_decompile(prog, sizeof(prog), CTRL_32BIT, hlsl, sizeof(hlsl));
        check("ddy", hlsl, "ddy((r[1]).xyzw)");
        check_absent("ddy_handled", hlsl, "unhandled");
    }

    /* Test 22: per-unit sampling modes (rsx_fp_set_tex_modes). Unset, every
     * program is byte-identical to before; a DEPTH unit samples through
     * rsx_ztex (the comparison / PCF helper), a SIGNED one through rsx_texsx.
     * inFamous 2's sun-shadow resolve is TXP on unit 1 (DEPTH24_D8, the zeta
     * surface's packed colour alias: mode 1). */
    {
        u8 tex[16], txp[16];
        put_word(tex + 0, OPC(0x17) | OUTMASK_ALL | INSRC(4) | TEXU(1) | END);   /* TEX unit 1 */
        put_word(tex + 4, T_INPUT | SWZ_IDENT | EXEC_ALWAYS);
        put_word(tex + 8, 0); put_word(tex + 12, 0);
        put_word(txp + 0, OPC(0x18) | OUTMASK_ALL | TEXU(1) | END);              /* TXP unit 1, r0 */
        put_word(txp + 4, T_TEMP | REG(0) | SWZ_IDENT | EXEC_ALWAYS);
        put_word(txp + 8, 0); put_word(txp + 12, 0);
        static char base[16384];
        u32 nk = 0;
        rsx_fp_decompile_buffered_ex(tex, sizeof(tex), CTRL_16BIT, 0, base, sizeof(base), &nk);
        rsx_fp_set_tex_modes(0u);
        rsx_fp_decompile_buffered_ex(tex, sizeof(tex), CTRL_16BIT, 0, hlsl, sizeof(hlsl), &nk);
        check_true("texmode_zero_identical", strcmp(base, hlsl) == 0);
        check_absent("texmode_zero_no_ztex", hlsl, "rsx_ztex");
        check_absent("texmode_zero_no_texsx", hlsl, "rsx_texsx");
        /* a mode on ANOTHER unit changes nothing either */
        rsx_fp_set_tex_modes(RSX_FP_TEX_DEPTH_PACKED << (2u * 5u));
        rsx_fp_decompile_buffered_ex(tex, sizeof(tex), CTRL_16BIT, 0, hlsl, sizeof(hlsl), &nk);
        check_true("texmode_other_unit_identical", strcmp(base, hlsl) == 0);

        rsx_fp_set_tex_modes(RSX_FP_TEX_DEPTH_PACKED << 2u);
        rsx_fp_decompile_buffered_ex(txp, sizeof(txp), CTRL_16BIT, 0, hlsl, sizeof(hlsl), &nk);
        check("ztex_txp_call", hlsl, "rsx_ztex(rsx_tex[1], rsx_samp[1], 1u, 1u, ((r[0]).xyzw), 1u)");
        check("ztex_declared", hlsl, "float4 rsx_ztex(Texture2D t, SamplerState s, uint u, uint mode, float4 c, uint proj)");
        check("ztex_gather_packed", hlsl, "t.GatherAlpha(s, g) * 255.0) * 65536.0");
        check("ztex_ref_projected", hlsl, "const float zr = saturate(proj != 0u ? c.z / c.w : c.z);");
        check("ztex_pcf", hlsl, "lerp(lerp(d.w, d.z, q.x), lerp(d.x, d.y, q.x), q.y)");
        /* ZTEX_PCF (fp_texctl depth byte bits 5-6): exact gathers at the
         * footprint's centre with the weights of the same coordinate; 1 is
         * the old gather at uv with frac() weights */
        check("ztex_pcf_exact", hlsl, "rsx_zpcf(t, s, mode, b, zr, p - f, (f + 1.0) / sz)");
        check("ztex_pcf_gather", hlsl, "if (pcf == 1u) return (float4)rsx_zpcf(t, s, mode, b, zr, frac(p), uv);");
        check_absent("ztex_no_texproc_wrap", hlsl, "rsx_texproc(rsx_ztex");
        check_absent("ztex_no_texsx", hlsl, "rsx_texsx");
        rsx_fp_set_tex_modes(RSX_FP_TEX_DEPTH << 2u);
        rsx_fp_decompile_buffered_ex(tex, sizeof(tex), CTRL_16BIT, 0, hlsl, sizeof(hlsl), &nk);
        check("ztex_tex_call", hlsl, "rsx_ztex(rsx_tex[1], rsx_samp[1], 1u, 2u, ((input.tc0).xyzw), 0u)");
        /* a cube unit is never a depth unit: sampled as before */
        rsx_fp_decompile_buffered_ex(tex, sizeof(tex), CTRL_16BIT, 1u << 1, hlsl, sizeof(hlsl), &nk);
        check_absent("ztex_not_on_cube", hlsl, "rsx_ztex(");
        check("ztex_cube_sample", hlsl, "rsx_tex1.Sample(rsx_samp[1], ((input.tc0).xyzw).xyz)");
        /* individually declared units (another unit is a cube): by name */
        rsx_fp_decompile_buffered_ex(tex, sizeof(tex), CTRL_16BIT, 1u << 4, hlsl, sizeof(hlsl), &nk);
        check("ztex_named_unit", hlsl, "rsx_ztex(rsx_tex1, rsx_samp[1], 1u, 2u,");
        /* unbuffered programs have no per-draw texture state: unchanged */
        rsx_fp_decompile(tex, sizeof(tex), CTRL_16BIT, hlsl, sizeof(hlsl));
        check_absent("ztex_unbuffered_raw", hlsl, "rsx_ztex");

        rsx_fp_set_tex_modes(RSX_FP_TEX_SIGNED << 2u);
        rsx_fp_decompile_buffered_ex(tex, sizeof(tex), CTRL_16BIT, 0, hlsl, sizeof(hlsl), &nk);
        check("texsx_call", hlsl,
              "rsx_texsx(rsx_tex[1].Sample(rsx_samp[1], ((input.tc0).xyzw).xy), "
              "rsx_texproc(rsx_tex[1].Sample(rsx_samp[1], ((input.tc0).xyzw).xy), 1u), 1u)");
        check("texsx_declared", hlsl, "float4 rsx_texsx(float4 raw, float4 c, uint u)");
        check("texsx_twos_complement", hlsl, "max((v >= 128.0 ? v - 256.0 : v) / 127.0, -1.0)");
        check_absent("texsx_no_ztex", hlsl, "rsx_ztex");
        /* TEX_bx2 on a signed unit: the bx2 path processes the rest */
        put_word(tex + 0, OPC(0x17) | OUTMASK_ALL | INSRC(4) | TEXU(1) | (1u << 21) | END);
        rsx_fp_decompile_buffered_ex(tex, sizeof(tex), CTRL_16BIT, 0, hlsl, sizeof(hlsl), &nk);
        check("texsx_bx2", hlsl, "rsx_texsx(rsx_tex[1].Sample(rsx_samp[1], ((input.tc0).xyzw).xy), "
                                 "rsx_texproc_bx2(rsx_tex[1].Sample(");
        rsx_fp_set_tex_modes(0u);
        rsx_fp_decompile_buffered_ex(tex, sizeof(tex), CTRL_16BIT, 0, hlsl, sizeof(hlsl), &nk);
        check_absent("texmode_reset", hlsl, "rsx_texsx");
    }

    /* Test 23: UN textures (rsx_fp_set_tex_unnorm): texel coordinates are
     * divided by the bound texture's size before sampling; unset, unchanged. */
    {
        u8 tex[16], txp[16];
        put_word(tex + 0, OPC(0x17) | OUTMASK_ALL | INSRC(4) | TEXU(1) | END);   /* TEX unit 1 */
        put_word(tex + 4, T_INPUT | SWZ_IDENT | EXEC_ALWAYS);
        put_word(tex + 8, 0); put_word(tex + 12, 0);
        put_word(txp + 0, OPC(0x18) | OUTMASK_ALL | TEXU(1) | END);              /* TXP unit 1, r0 */
        put_word(txp + 4, T_TEMP | REG(0) | SWZ_IDENT | EXEC_ALWAYS);
        put_word(txp + 8, 0); put_word(txp + 12, 0);
        static char base[16384];
        u32 nk = 0;
        rsx_fp_decompile_buffered_ex(tex, sizeof(tex), CTRL_16BIT, 0, base, sizeof(base), &nk);
        rsx_fp_set_tex_unnorm(1u << 3);                    /* another unit */
        rsx_fp_decompile_buffered_ex(tex, sizeof(tex), CTRL_16BIT, 0, hlsl, sizeof(hlsl), &nk);
        check_true("unn_other_unit_identical", strcmp(base, hlsl) == 0);
        rsx_fp_set_tex_unnorm(1u << 1);
        rsx_fp_decompile_buffered_ex(tex, sizeof(tex), CTRL_16BIT, 0, hlsl, sizeof(hlsl), &nk);
        check("unn_tex", hlsl, "rsx_tex[1].Sample(rsx_samp[1], (rsx_unn((input.tc0).xyzw, rsx_tex[1])).xy)");
        check("unn_declared", hlsl, "float4 rsx_unn(float4 c, Texture2D t) { uint w, h; t.GetDimensions(w, h);");
        rsx_fp_decompile_buffered_ex(txp, sizeof(txp), CTRL_16BIT, 0, hlsl, sizeof(hlsl), &nk);
        check("unn_txp", hlsl, "(rsx_unn((r[0]).xyzw, rsx_tex[1])).xy / (rsx_unn((r[0]).xyzw, rsx_tex[1])).w");
        /* with a depth mode: the comparison gets the scaled coordinate */
        rsx_fp_set_tex_modes(RSX_FP_TEX_DEPTH << 2u);
        rsx_fp_decompile_buffered_ex(txp, sizeof(txp), CTRL_16BIT, 0, hlsl, sizeof(hlsl), &nk);
        check("unn_ztex", hlsl, "rsx_ztex(rsx_tex[1], rsx_samp[1], 1u, 2u, (rsx_unn((r[0]).xyzw, rsx_tex[1])), 1u)");
        rsx_fp_set_tex_modes(0u);
        /* a cube unit is never UN */
        rsx_fp_decompile_buffered_ex(tex, sizeof(tex), CTRL_16BIT, 1u << 1, hlsl, sizeof(hlsl), &nk);
        check_absent("unn_not_on_cube", hlsl, "rsx_unn");
        /* unbuffered: no per-draw state */
        rsx_fp_decompile(tex, sizeof(tex), CTRL_16BIT, hlsl, sizeof(hlsl));
        check_absent("unn_unbuffered", hlsl, "rsx_unn");
        rsx_fp_set_tex_unnorm(0u);
        rsx_fp_decompile_buffered_ex(tex, sizeof(tex), CTRL_16BIT, 0, hlsl, sizeof(hlsl), &nk);
        check_true("unn_reset_identical", strcmp(base, hlsl) == 0);
    }

    /* Test 24: shadow filtering (rsx_fp_set_shadow_filter). The PS3 kernel is
     * the default and its HLSL is byte-identical to a decompile that never
     * touched the setting; a soft kernel replaces rsx_ztex only at a depth
     * unit the program samples once, outside flow control; the title's
     * multi-tap resolves (a centre TXP + four TEX on one unit) keep the PS3
     * HLSL byte for byte; the per-axis weights are the tents' areas. */
    {
        u8 txp[16], two[32], tap5[80], mix[48], ife[48];
        static char base[16384], hs[16384];
        u32 nk = 0;
        /* TXP r0, r0, TEX1 (END) */
        put_word(txp + 0, OPC(0x18) | OUTMASK_ALL | TEXU(1) | END);
        put_word(txp + 4, T_TEMP | REG(0) | SWZ_IDENT | EXEC_ALWAYS);
        put_word(txp + 8, 0); put_word(txp + 12, 0);
        /* TXP r0, r0, TEX1 ; TEX r1, f[TEX0], TEX1 (END): two taps on unit 1 */
        put_word(two + 0, OPC(0x18) | OUTMASK_ALL | TEXU(1));
        put_word(two + 4, T_TEMP | REG(0) | SWZ_IDENT | EXEC_ALWAYS);
        put_word(two + 8, 0); put_word(two + 12, 0);
        put_word(two + 16, OPC(0x17) | OUTMASK_ALL | OUTREG(1) | INSRC(4) | TEXU(1) | END);
        put_word(two + 20, T_INPUT | SWZ_IDENT | EXEC_ALWAYS);
        put_word(two + 24, 0); put_word(two + 28, 0);
        /* the multi-tap shape: TXP + four TEX on unit 1 */
        for (int i = 0; i < 5; i++) {
            put_word(tap5 + 16 * i, OPC(i ? 0x17 : 0x18) | OUTMASK_ALL | OUTREG(i) | INSRC(4) | TEXU(1) | (i == 4 ? END : 0u));
            put_word(tap5 + 16 * i + 4, (i ? T_INPUT : T_TEMP) | SWZ_IDENT | EXEC_ALWAYS);
            put_word(tap5 + 16 * i + 8, 0); put_word(tap5 + 16 * i + 12, 0);
        }
        /* TXP r0, r0, TEX1 ; TEX r1, f[TEX0], TEX2 ; TEX r2, f[TEX0], TEX2 (END): unit 1 once, unit 2 twice */
        put_word(mix + 0, OPC(0x18) | OUTMASK_ALL | TEXU(1));
        put_word(mix + 4, T_TEMP | REG(0) | SWZ_IDENT | EXEC_ALWAYS);
        put_word(mix + 8, 0); put_word(mix + 12, 0);
        put_word(mix + 16, OPC(0x17) | OUTMASK_ALL | OUTREG(1) | INSRC(4) | TEXU(2));
        put_word(mix + 20, T_INPUT | SWZ_IDENT | EXEC_ALWAYS);
        put_word(mix + 24, 0); put_word(mix + 28, 0);
        put_word(mix + 32, OPC(0x17) | OUTMASK_ALL | OUTREG(2) | INSRC(4) | TEXU(2) | END);
        put_word(mix + 36, T_INPUT | SWZ_IDENT | EXEC_ALWAYS);
        put_word(mix + 40, 0); put_word(mix + 44, 0);
        /* @0 IFE(cc0.x > 0) end=@32 ; @16 TXP r0, r0, TEX1 ; @32 MOV r1, r0 (END): the tap inside a block */
        put_word(ife + 0, OPC(0x02));
        put_word(ife + 4, 1u << 20);
        put_word(ife + 8, (1u << 31) | (32u >> 2));
        put_word(ife + 12, 32u >> 2);
        put_word(ife + 16, OPC(0x18) | OUTMASK_ALL | TEXU(1));
        put_word(ife + 20, T_TEMP | REG(0) | SWZ_IDENT | EXEC_ALWAYS);
        put_word(ife + 24, 0); put_word(ife + 28, 0);
        put_word(ife + 32, OPC(0x01) | OUTMASK_ALL | OUTREG(1) | END);
        put_word(ife + 36, T_TEMP | REG(0) | SWZ_IDENT | EXEC_ALWAYS);
        put_word(ife + 40, 0); put_word(ife + 44, 0);

        check_true("zsoft_default_ps3", rsx_fp_shadow_filter() == RSX_FP_SHADOW_PS3);
        check_true("multi_fetch_none", rsx_fp_multi_fetch_units(txp, sizeof txp) == 0u);
        check_true("multi_fetch_two", rsx_fp_multi_fetch_units(two, sizeof two) == (1u << 1));
        check_true("multi_fetch_tap5", rsx_fp_multi_fetch_units(tap5, sizeof tap5) == (1u << 1));
        check_true("multi_fetch_mix", rsx_fp_multi_fetch_units(mix, sizeof mix) == (1u << 2));
        check_true("multi_fetch_unterminated", rsx_fp_multi_fetch_units(two, 16) == 0xFFFFu);

        /* PS3: byte-identical to the decompile that never set the filter */
        const u32 modes = (RSX_FP_TEX_DEPTH_PACKED << 2u) | (RSX_FP_TEX_DEPTH_PACKED << 4u);
        static char p3[5][16384];
        const u8* progs[5] = { txp, two, tap5, mix, ife };
        const u32 sizes[5] = { sizeof txp, sizeof two, sizeof tap5, sizeof mix, sizeof ife };
        rsx_fp_set_tex_modes(modes);
        for (int i = 0; i < 5; i++)
            rsx_fp_decompile_buffered_ex(progs[i], sizes[i], CTRL_16BIT, 0, p3[i], sizeof p3[i], &nk);
        rsx_fp_set_shadow_filter(RSX_FP_SHADOW_PS3);
        int same = 1;
        for (int i = 0; i < 5; i++) {
            rsx_fp_decompile_buffered_ex(progs[i], sizes[i], CTRL_16BIT, 0, hs, sizeof hs, &nk);
            same &= strcmp(hs, p3[i]) == 0;
        }
        check_true("zsoft_ps3_identical", same);
        check_absent("zsoft_ps3_no_ztexs", p3[0], "rsx_ztexs");

        static const u32 kern[4] = { RSX_FP_SHADOW_SOFT, RSX_FP_SHADOW_SOFTER,
                                     RSX_FP_SHADOW_SOFTER | RSX_FP_SHADOW_POISSON,
                                     RSX_FP_SHADOW_SOFT | RSX_FP_SHADOW_PLANE };
        static const char* const kn[4] = { "soft", "softer", "poisson", "soft_plane" };
        for (int ki = 0; ki < 4; ki++) {
            char nm[64];
            rsx_fp_set_shadow_filter(kern[ki]);
            rsx_fp_decompile_buffered_ex(txp, sizeof txp, CTRL_16BIT, 0, hs, sizeof hs, &nk);
            snprintf(nm, sizeof nm, "zsoft_%s_call", kn[ki]);
            check(nm, hs, "rsx_ztexs(rsx_tex[1], rsx_samp[1], 1u, 1u, ((r[0]).xyzw), 1u, input.position.xy)");
            snprintf(nm, sizeof nm, "zsoft_%s_helper", kn[ki]);
            check(nm, hs, "float4 rsx_ztexs(Texture2D t, SamplerState s, uint u, uint mode, float4 c, uint proj, float2 sp)");
            snprintf(nm, sizeof nm, "zsoft_%s_ps3_fallback", kn[ki]);
            check(nm, hs, "return rsx_ztex(t, s, u, mode, c, proj);");
            snprintf(nm, sizeof nm, "zsoft_%s_ps3_helper_kept", kn[ki]);
            check(nm, hs, "float4 rsx_ztex(Texture2D t, SamplerState s, uint u, uint mode, float4 c, uint proj)");
            snprintf(nm, sizeof nm, "zsoft_%s_kernel", kn[ki]);
            check(nm, hs, ki == 0 || ki == 3 ? "w1 = 0.75 - d * d" : ki == 1 ? "wc = 0.4375 - d * d * 0.25"
                                                                                : "static const float2 o[12]");
            snprintf(nm, sizeof nm, "zsoft_%s_plane", kn[ki]);
            if (ki == 3) check(nm, hs, "ddx(p)"); else check_absent(nm, hs, "ddx(p)");
            /* several taps on unit 1 (the title's multi-tap): the PS3 HLSL, byte for byte */
            rsx_fp_decompile_buffered_ex(two, sizeof two, CTRL_16BIT, 0, hs, sizeof hs, &nk);
            snprintf(nm, sizeof nm, "zsoft_%s_two_taps_ps3", kn[ki]);
            check_true(nm, strcmp(hs, p3[1]) == 0);
            rsx_fp_decompile_buffered_ex(tap5, sizeof tap5, CTRL_16BIT, 0, hs, sizeof hs, &nk);
            snprintf(nm, sizeof nm, "zsoft_%s_multitap_ps3", kn[ki]);
            check_true(nm, strcmp(hs, p3[2]) == 0);
            /* unit 1 once (soft), unit 2 twice (PS3) */
            rsx_fp_decompile_buffered_ex(mix, sizeof mix, CTRL_16BIT, 0, hs, sizeof hs, &nk);
            snprintf(nm, sizeof nm, "zsoft_%s_mix_unit1_soft", kn[ki]);
            check(nm, hs, "rsx_ztexs(rsx_tex[1], rsx_samp[1], 1u, 1u,");
            snprintf(nm, sizeof nm, "zsoft_%s_mix_unit2_ps3", kn[ki]);
            check(nm, hs, "rsx_ztex(rsx_tex[2], rsx_samp[2], 2u, 1u, ((input.tc0).xyzw), 0u)");
            snprintf(nm, sizeof nm, "zsoft_%s_mix_unit2_not_soft", kn[ki]);
            check_absent(nm, hs, "rsx_ztexs(rsx_tex[2]");
            /* inside a flow-control block: the PS3 HLSL (derivatives) */
            rsx_fp_decompile_buffered_ex(ife, sizeof ife, CTRL_16BIT, 0, hs, sizeof hs, &nk);
            snprintf(nm, sizeof nm, "zsoft_%s_in_block_ps3", kn[ki]);
            check_true(nm, strcmp(hs, p3[4]) == 0);
        }
        /* not a depth unit, unbuffered, cube: never the soft kernel */
        rsx_fp_set_shadow_filter(RSX_FP_SHADOW_SOFT);
        rsx_fp_set_tex_modes(0u);
        rsx_fp_decompile_buffered_ex(txp, sizeof txp, CTRL_16BIT, 0, base, sizeof base, &nk);
        check_absent("zsoft_no_depth_unit", base, "rsx_ztex");
        rsx_fp_set_tex_modes(modes);
        rsx_fp_decompile(txp, sizeof txp, CTRL_16BIT, hs, sizeof hs);
        check_absent("zsoft_unbuffered", hs, "rsx_ztex");
        rsx_fp_decompile_buffered_ex(txp, sizeof txp, CTRL_16BIT, 1u << 1, hs, sizeof hs, &nk);
        check_absent("zsoft_not_on_cube", hs, "rsx_ztexs");
        /* the plane (an A/B) and its limit are the text's */
        rsx_fp_set_shadow_filter(RSX_FP_SHADOW_SOFT | RSX_FP_SHADOW_PLANE);
        rsx_fp_set_shadow_plane_max(0.25);
        rsx_fp_decompile_buffered_ex(txp, sizeof txp, CTRL_16BIT, 0, hs, sizeof hs, &nk);
        check("zsoft_plane_limit", hs, "abs(pl.x) + abs(pl.y) <= 0.25);");
        rsx_fp_set_shadow_plane_max(0.0);
        rsx_fp_decompile_buffered_ex(txp, sizeof txp, CTRL_16BIT, 0, hs, sizeof hs, &nk);
        check("zsoft_plane_unlimited", hs, "abs(pl.x) + abs(pl.y) <= 1e+30);");
        check("zsoft_plane_two_sided", hs, "saturate(zr + pl.x * ox + pl.y * oy)");
        rsx_fp_set_shadow_filter(RSX_FP_SHADOW_SOFT | RSX_FP_SHADOW_PLANE_LOWER);
        rsx_fp_decompile_buffered_ex(txp, sizeof txp, CTRL_16BIT, 0, hs, sizeof hs, &nk);
        check("zsoft_plane_lowering", hs, "saturate(zr + min(pl.x * ox + pl.y * oy, 0.0))");
        rsx_fp_set_shadow_filter(RSX_FP_SHADOW_SOFT);
        rsx_fp_decompile_buffered_ex(txp, sizeof txp, CTRL_16BIT, 0, hs, sizeof hs, &nk);
        check("zsoft_default_no_plane", hs, "const float2 pl = (float2)0.0;");
        check_absent("zsoft_default_no_ddx", hs, "ddx(");
        rsx_fp_set_shadow_plane_max(RSX_FP_SHADOW_PLANE_MAX_DEFAULT);
        /* back to PS3: identical again */
        rsx_fp_set_shadow_filter(RSX_FP_SHADOW_PS3);
        same = 1;
        for (int i = 0; i < 5; i++) {
            rsx_fp_decompile_buffered_ex(progs[i], sizes[i], CTRL_16BIT, 0, hs, sizeof hs, &nk);
            same &= strcmp(hs, p3[i]) == 0;
        }
        check_true("zsoft_ps3_again_identical", same);
        rsx_fp_set_tex_modes(0u);

        /* the weights: >= 0, sum 1, mirror-symmetric, = the tents' areas over
         * the texel squares (numerically integrated), PS3 = the bilinear pair */
        int ok_sum = 1, ok_pos = 1, ok_sym = 1, ok_area = 1, ok_ps3 = 1;
        double worst = 0.0;
        for (int i = 0; i <= 1000; i++) {
            const double d = -0.5 + i / 1000.0 * 0.999999;
            for (u32 k = 0; k <= 2; k++) {
                double w[5], wm[5], s = 0.0;
                rsx_fp_shadow_weights(k, d, w);
                rsx_fp_shadow_weights(k, -d, wm);
                for (int j = 0; j < 5; j++) {
                    s += w[j];
                    if (w[j] < 0.0) ok_pos = 0;
                    if (fabs(w[j] - wm[4 - j]) > 1e-12) ok_sym = 0;
                }
                if (fabs(s - 1.0) > 1e-12) ok_sum = 0;
                if (k == 0) {
                    const double f = d >= 0.0 ? d : 1.0 + d;   /* p - floor(p) */
                    const int i0 = d >= 0.0 ? 2 : 1;          /* floor(p) - round(p) + 2 */
                    if (fabs(w[i0] - (1.0 - f)) > 1e-12 || fabs(w[i0 + 1] - f) > 1e-12) ok_ps3 = 0;
                    continue;
                }
                const double R = k == 1 ? 1.0 : 2.0;             /* tent radius */
                for (int j = 0; j < 5; j++) {                    /* texel j - 2 covers [j-2.5, j-1.5] - d */
                    double a = 0.0;
                    const int n = 4000;
                    for (int q = 0; q < n; q++) {
                        const double x = (j - 2) - 0.5 + (q + 0.5) / n - d;
                        a += (fabs(x) < R ? (R - fabs(x)) / (R * R) : 0.0) / n;
                    }
                    if (fabs(a - w[j]) > worst) worst = fabs(a - w[j]);
                    if (fabs(a - w[j]) > 1e-6) ok_area = 0;
                }
            }
        }
        check_true("zsoft_weights_sum_1", ok_sum);
        check_true("zsoft_weights_nonnegative", ok_pos);
        check_true("zsoft_weights_symmetric", ok_sym);
        check_true("zsoft_weights_ps3_bilinear", ok_ps3);
        printf("    tent areas: worst |closed form - numeric| %.2e\n", worst);
        check_true("zsoft_weights_tent_areas", ok_area);
        /* an edge between texel 0 (shadowed) and 1 (lit) ramps over 1 / 2 / 4 texels, monotonically */
        for (u32 k = 0; k <= 2; k++) {
            double prev = -1.0, lo = 1e9, hi = -1e9;
            int mono = 1;
            for (int i = 0; i <= 8000; i++) {
                const double p = -3.0 + i / 1000.0;              /* sample position, texel centres at integers */
                const double r = floor(p + 0.5), d = p - r;
                double w[5], v = 0.0;
                rsx_fp_shadow_weights(k, d, w);
                for (int j = 0; j < 5; j++) v += (r + j - 2 >= 1.0 ? 1.0 : 0.0) * w[j];
                if (v < prev - 1e-12) mono = 0;
                prev = v;
                if (v > 1e-9 && p < lo) lo = p;
                if (v < 1.0 - 1e-9 && p > hi) hi = p;
            }
            char nm[64];
            snprintf(nm, sizeof nm, "zsoft_edge_monotone_k%u", k);
            check_true(nm, mono);
            snprintf(nm, sizeof nm, "zsoft_edge_ramp_k%u (%.3f texels)", k, hi - lo);
            check_true(nm, fabs((hi - lo) - (k == 0 ? 1.0 : k == 1 ? 2.0 : 4.0)) < 0.01);
        }
    }

    test_hw_semantics();
    test_gate_pillar();

    printf("\n===========================================\n");
    printf("Results: %d passed, %d failed\n", g_pass, g_fail);
    return g_fail ? 1 : 0;
}
