/*
 * spec_audit_test.c -- hardware-spec expectations for the RSX shader decompilers
 * and the texture layout/remap helpers. Every check states the HARDWARE/SPEC
 * behaviour; a FAIL is a discrepancy in our implementation (not a test bug).
 *
 * Sources per check (docs/GROUND_TRUTH.md sections 2, 3, 6): NV_fragment_program
 * (3.11.1.1 f[WPOS].w = 1/w, 3.11.4.1 storage precision, 3.11.4.2 fx12
 * conversion, 3.11.4.4 destination and CC update, 3.11.5.x PK and UP ops),
 * NV_fragment_program_option (X precision overflow), NV_vertex_program
 * 2.14.1.5 (colour clamp), 2.14.1.9 (relative reads out of range),
 * 2.14.1.10.x, NV_vertex_program1_1 / NV_vertex_program2 (RCC, RSQ, LG2,
 * EXP, LOG), NV_fragment_program2 3.11.5.51 (NRM), RPCS3 hw-test notes for the
 * encoding-only fields (source precision modifiers, SRC2.perspective_corr,
 * per-format texture presentation / remap rules). Checks of RSX-only fields
 * that the title does not need (GROUND_TRUTH 1.2 rule 2) test the mechanism
 * with its env switch on and say that the default is off.
 *
 * Build, from this directory (no D3D dependency):
 *   cc -std=c11 -I../../../include -I.. spec_audit_test.c ../rsx_fp_decompiler.c \
 *      ../rsx_vp_decompiler.c ../rsx_texture_layout.c -lm -o spec_audit_test
 *   (Windows: clang-cl -std:c17 -I../../../include -I.. spec_audit_test.c
 *    ../rsx_fp_decompiler.c ../rsx_vp_decompiler.c ../rsx_texture_layout.c)
 */
#ifndef _WIN32
#define _POSIX_C_SOURCE 200809L   /* setenv / unsetenv under -std=c11 */
#endif
#include "rsx_fp_decompiler.h"
#include "rsx_vp_decompiler.h"
#include "rsx_texture_layout.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <math.h>
#include <stdint.h>

static void set_env(const char* k, const char* v)   /* v NULL: unset */
{
#ifdef _WIN32
    _putenv_s(k, v ? v : "");
#else
    if (v) setenv(k, v, 1); else unsetenv(k);
#endif
}

static int g_pass = 0, g_fail = 0;
static void res(const char* id, int ok, const char* what)
{
    printf("[%s] %-34s %s\n", ok ? "PASS" : "FAIL", id, what);
    if (ok) g_pass++; else g_fail++;
}

/* ---- FP encoding helpers (same convention as tests/test_fp_decompiler.c) */
static void put_word(u8* p, u32 h)
{
    u32 be = (h << 16) | (h >> 16);
    p[0] = (u8)(be >> 24); p[1] = (u8)(be >> 16); p[2] = (u8)(be >> 8); p[3] = (u8)be;
}
static void put_float(u8* p, float f) { u32 h; memcpy(&h, &f, 4); put_word(p, h); }
#define OPC(x)      ((u32)(x) << 24)
#define END         1u
#define OUTREG(i)   ((u32)(i) << 1)
#define OUTHALF     (1u << 7)
#define SETCC       (1u << 8)
#define MASK(x,y,z,w) (((x)<<9)|((y)<<10)|((z)<<11)|((w)<<12))
#define INSRC(x)    ((u32)(x) << 13)
#define TEXU(x)     ((u32)(x) << 17)
#define PREC(p)     ((u32)(p) << 22)
#define SAT         (1u << 31)
#define T_TEMP 0u
#define T_INPUT 1u
#define T_CONST 2u
#define REG(i)      ((u32)(i) << 2)
#define SHALF       (1u << 8)
#define SWZ(a,b,c,d) (((u32)(a)<<9)|((u32)(b)<<11)|((u32)(c)<<13)|((u32)(d)<<15))
#define SWZ_IDENT   SWZ(0,1,2,3)
#define NEG         (1u << 17)
#define ABS0        (1u << 29)        /* SRC0 abs, in w1 */
#define EXEC_ALWAYS ((7u << 18) | (0u << 21) | (1u << 23) | (2u << 25) | (3u << 27))
#define EXEC_EQ_X   ((2u << 18))      /* exec_if_eq only, cond swizzle xxxx */
#define SRCMOD0(m)  ((u32)(m) << 19)  /* in w2 (SRC1 word) */
#define SRCMOD1(m)  ((u32)(m) << 22)
#define PERSP       (1u << 31)        /* in w3 (SRC2 word) */

static char hlsl[65536];

static int fp1(u32 w0, u32 w1, u32 w2, u32 w3, const float* k, u32 ctrl)
{
    u8 prog[32]; memset(prog, 0, sizeof prog);
    put_word(prog, w0); put_word(prog + 4, w1); put_word(prog + 8, w2); put_word(prog + 12, w3);
    u32 n = 16;
    if (k) { for (int i = 0; i < 4; i++) put_float(prog + 16 + 4 * i, k[i]); n = 32; }
    return rsx_fp_decompile(prog, n, ctrl, hlsl, sizeof hlsl);
}

/* ---- VP encoding (rsx_vp_decompiler.c header): one instruction, LE words */
static char vh[300000];
#define VSRC_IDENT ((3u << 8) | (2u << 10) | (1u << 12) | (0u << 14))
static int vp1(u32 d0, u32 d1, u32 d2, u32 d3)
{
    u8 vp[16]; u32 w[4] = { d0, d1, d2, d3 };
    for (int i = 0; i < 4; i++) { vp[4*i] = (u8)w[i]; vp[4*i+1] = (u8)(w[i] >> 8); vp[4*i+2] = (u8)(w[i] >> 16); vp[4*i+3] = (u8)(w[i] >> 24); }
    return rsx_vp_decompile(vp, 16, vh, sizeof vh);
}
/* scalar op `sca` on c[cidx].x into o[dst].x (the scalar unit reads SRC2) */
static int vp_sca(u32 sca, u32 cidx, u32 dst)
{
    const u32 src2 = 3u;                                     /* constant, .xxxx */
    return vp1(0x3Fu << 15, (sca << 27) | (cidx << 12), (src2 >> 11) & 0x3Fu,
               1u | (dst << 2) | (0x3Fu << 7) | (1u << 20) | ((src2 & 0x7FFu) << 21));
}
/* MOV o[dst], <src0> with the vector unit */
static int vp_mov(u32 src0, u32 cidx, int index_const, u32 dst)
{
    return vp1((1u << 30) | (0x3Fu << 15), (1u << 22) | (cidx << 12) | ((src0 >> 9) & 0xFFu),
               (src0 & 0x1FFu) << 23,
               1u | ((u32)index_const << 1) | (dst << 2) | (0x3Fu << 7) | (0xFu << 13));
}

/* the body line of the single instruction (first line with "_v =") */
static const char* body_line(void)
{
    static char line[2048];
    const char* p = strstr(hlsl, "float4 _v =");
    if (!p) return "";
    const char* e = strchr(p, '\n'); size_t n = e ? (size_t)(e - p) : strlen(p);
    if (n >= sizeof line) n = sizeof line - 1;
    memcpy(line, p, n); line[n] = 0; return line;
}

/* ---- C mirrors of the HLSL pack helpers (text in rsx_fp_decompiler.c) ---- */
static float clampf(float v, float lo, float hi) { return v < lo ? lo : v > hi ? hi : v; }
static u32 ours_pk4(const float v[4])
{
    u32 r = 0;
    for (int i = 0; i < 4; i++) r |= ((u32)(int)nearbyintf(clampf(v[i], -1.f, 1.f) * 127.f) & 0xFFu) << (8 * i);
    return r;
}
static void ours_up4(u32 u, float o[4])
{
    for (int i = 0; i < 4; i++) { int b = (int)(int8_t)(u >> (8 * i)); o[i] = fmaxf((float)b / 127.f, -1.f); }
}
/* NV_fragment_program 3.11.5.21 PK4B / 3.11.5.42 UP4B */
static u32 spec_pk4(const float v[4])
{
    u32 r = 0;
    for (int i = 0; i < 4; i++) {
        float t = clampf(v[i], -128.f / 127.f, 127.f / 127.f);
        r |= ((u32)nearbyintf(127.f * t + 128.f) & 0xFFu) << (8 * i);
    }
    return r;
}
static void spec_up4(u32 u, float o[4])
{
    for (int i = 0; i < 4; i++) o[i] = ((float)((u >> (8 * i)) & 0xFFu) - 128.f) / 127.f;
}
static u32 pkb(const float v[4])   /* ours == spec 3.11.5.22 */
{
    u32 r = 0;
    for (int i = 0; i < 4; i++) r |= ((u32)nearbyintf(clampf(v[i], 0.f, 1.f) * 255.f)) << (8 * i);
    return r;
}
static float h2f(u32 h)
{
    u32 s = (h >> 15) & 1, e = (h >> 10) & 31, m = h & 1023;
    float f;
    if (e == 0) f = ldexpf((float)m, -24);
    else if (e == 31) f = m ? NAN : INFINITY;
    else f = ldexpf((float)(m | 1024), (int)e - 25);
    return s ? -f : f;
}

int main(void)
{
    /* ================= FRAGMENT PROGRAM ================= */
    float k5[4] = { 5.f, 5.f, 5.f, 5.f };
    float k1[4] = { 1.f, 0.f, 0.f, 0.f };

    /* FP-1: source precision modifier SATURATE (SRC1 bits 22-24 = 4) on src1:
     * ADD R2.zw, R1, -sat(R1)  (inFamous 2 god-ray loop, fp ADD0CB4D..., op 8) */
    fp1(OPC(0x03) | MASK(0,0,1,1) | OUTREG(2) | END,
        T_TEMP | REG(1) | SWZ_IDENT | EXEC_ALWAYS,
        T_TEMP | REG(1) | SWZ_IDENT | NEG | SRCMOD1(4), 0, NULL, 0x40);
    res("FP-1 srcmod sat (src1)", strstr(body_line(), "saturate") != NULL,
        "ADD R2.zw,R1,-R1[sat] must read -saturate(R1)");
    printf("        ours: %s\n", body_line());

    /* FP-2: source modifier FX9 (3) on src0 -- clamp to [-1,1] after abs, before
     * neg (RPCS3 GetSRC order, hw-tested). RSX-only, no title instruction needs
     * it (3200686E's three uses clamp |cos| <= 1): off by default, so the
     * mechanism is checked with FP_SRCPREC=0x18. */
    set_env("FP_SRCPREC", "0x18");
    fp1(OPC(0x03) | MASK(0,1,0,0) | OUTREG(2) | OUTHALF | PREC(1) | END,
        T_TEMP | REG(2) | SHALF | SWZ(2,2,2,2) | NEG | ABS0 | EXEC_ALWAYS,
        T_CONST | SWZ(0,0,0,0) | SRCMOD0(3), 0, k1, 0x00);
    set_env("FP_SRCPREC", NULL);
    res("FP-2 srcmod fx9 (src0)", strstr(body_line(), "-(rsx_fx9(abs((h[2]).zzzz)))") != NULL &&
                                  strstr(hlsl, "clamp(x, -1.0, 1.0)") != NULL,
        "ADD H2.y,-|H2.z|[fx9],c must read -clamp(|H2.z|,-1,1) [default off: FP_SRCPREC=0x18]");

    /* FP-3: destination precision FX12 (OPDEST 22-23 = 2): MOV_X H0.w, 5.0 ->
     * [-2048/1024, 2047/1024], NaN 0 (NV_fp 3.11.4.2, NV_fp_option) */
    fp1(OPC(0x01) | MASK(0,0,0,1) | OUTHALF | PREC(2) | END,
        T_CONST | SWZ_IDENT | EXEC_ALWAYS, 0, 0, k5, 0x00);
    res("FP-3 dst prec fx12", strstr(body_line(), "_v = rsx_fx12(_v);") != NULL &&
                              strstr(hlsl, "isnan(x) ? (float4)0 : clamp(x, -2.0, 1.9990234375)") != NULL,
        "MOV_X result must clamp to [-2, 2047/1024] (NV_fp fx12 conversion)");

    /* FP-4: COL0/COL1 reach the program in [0,1]: clamped per vertex, then
     * interpolated (NV_vertex_program 2.14.1.5) -- the VS epilogue (VP-1), so
     * the read is raw; VP_COLSAT=2 clamps at the read instead (RPCS3's
     * placement of its hw-test finding). */
    fp1(OPC(0x01) | MASK(1,1,1,1) | INSRC(1) | END, T_INPUT | SWZ_IDENT | EXEC_ALWAYS, 0, 0, NULL, 0x40);
    {
        const int raw = strstr(body_line(), "((input.col0).xyzw)") != NULL;
        set_env("VP_COLSAT", "2");
        fp1(OPC(0x01) | MASK(1,1,1,1) | INSRC(1) | END, T_INPUT | SWZ_IDENT | EXEC_ALWAYS, 0, 0, NULL, 0x40);
        set_env("VP_COLSAT", NULL);
        res("FP-4 COL0 in [0,1]", raw && strstr(body_line(), "saturate(input.col0)") != NULL,
            "clamped once: at the VS output (default) or at the read (VP_COLSAT=2)");
    }

    /* FP-5: SRC2.perspective_corr (w3 bit 31): TEX R0, TEX2 with the flag =
     * sample at tc2 * (1/w); D3D's SV_Position.w is clip w (NV f[WPOS].w is 1/w) */
    fp1(OPC(0x17) | MASK(1,1,1,1) | INSRC(6) | TEXU(0) | END,
        T_INPUT | SWZ_IDENT | EXEC_ALWAYS, 0, PERSP, NULL, 0x40);
    res("FP-5 persp flag on TEXn", strstr(hlsl, "(input.tc2 * rsx_iw)") != NULL &&
                                   strstr(hlsl, "const float rsx_iw = 1.0 / input.position.w;") != NULL,
        "TEX with SRC2.perspective_corr must scale TEX2 by 1/w");
    printf("        ours: %s\n", body_line());

    /* FP-6: CC update under a conditional write (NV_fp 3.11.4.4: CC changes only
     * where write mask AND condition test pass). MOV_C0 R0.x, k (EQ cc0.x) */
    fp1(OPC(0x01) | MASK(1,0,0,0) | SETCC | END, T_CONST | SWZ_IDENT | EXEC_EQ_X, 0, 0, k1, 0x40);
    {
        const char* c = strstr(hlsl, "cc0.x =");
        int ok = c && strncmp(c, "cc0.x = _p.x ? _v.x : cc0.x;", 28) == 0;
        res("FP-6 CC update predicated", ok, "failing components must keep their OLD CC, not the old dest value");
        if (c) { char l[96]; snprintf(l, sizeof l, "%.60s", c); char* e = strchr(l, '\n'); if (e) *e = 0;
                 printf("        ours: %s\n", l); }
        /* FP-11: the destination half of the same rule -- a select, since
         * lerp(dst, v, p) is NaN when either side is INF/NaN */
        res("FP-11 dst update predicated", strstr(hlsl, "r[0].x = _p.x ? _v.x : r[0].x;") != NULL &&
                                           strstr(hlsl, "lerp(") == NULL,
            "a failing component keeps its old value exactly (INF/NaN included)");
        /* FP-12: "FL" (no exec bit) writes neither the register nor the CC */
        fp1(OPC(0x01) | MASK(1,0,0,0) | SETCC | END, T_CONST | SWZ_IDENT, 0, 0, k1, 0x40);
        res("FP-12 FL writes nothing", strstr(hlsl, "cc0.x =") == NULL && strstr(hlsl, "r[0].x =") == NULL,
            "exec_if none: destination and CC unchanged");
    }

    /* FP-13: H registers are fp16 storage (NV_fp 3.11.4.1): MOV H0, R1 */
    fp1(OPC(0x01) | MASK(1,1,1,1) | OUTHALF | END, T_TEMP | REG(1) | SWZ_IDENT | EXEC_ALWAYS, 0, 0, NULL, 0x00);
    res("FP-13 H write is fp16", strstr(body_line(), "h[0].xyzw = rsx_h16(_v).xyzw;") != NULL &&
                                 strstr(hlsl, "f16tof32(f32tof16(x))") != NULL,
        "an H register holds an fp16 value");

    /* FP-15: the CC is generated from the value the destination holds (NV_fp
     * 3.11.4.4: "each component of the destination register enabled for
     * writes is compared to zero"; GenerateCC(DstT)): MOVC H0.x, k */
    fp1(OPC(0x01) | MASK(1,0,0,0) | OUTHALF | SETCC | END, T_CONST | SWZ_IDENT | EXEC_ALWAYS, 0, 0, k1, 0x00);
    res("FP-15 CC from the stored value", strstr(hlsl, "cc0.x = rsx_h16(_v).x;") != NULL,
        "an H destination's CC is the fp16 value it now holds");

    /* FP-14: source saturate before abs (RPCS3 GetSRC, hw-tested order):
     * -|sat(R1)| */
    fp1(OPC(0x03) | MASK(1,1,1,1) | OUTREG(2) | END, T_TEMP | REG(1) | SWZ_IDENT | NEG | ABS0 | EXEC_ALWAYS,
        T_TEMP | REG(1) | SWZ_IDENT | SRCMOD0(4), 0, NULL, 0x40);
    res("FP-14 srcmod sat before abs", strstr(body_line(), "-(abs(saturate((r[1]).xyzw)))") != NULL,
        "saturate, then abs, then negate");

    /* FP-7: opcodes the specs define that the decompiler leaves unhandled */
    {
        static const struct { u32 op; const char* name; int nsrc; } u[] = {
            { 0x07, "DST", 2 }, { 0x1E, "LIT", 1 }, { 0x36, "RFL", 2 }, { 0x20, "STR", 0 },
            { 0x21, "SFL", 0 }, { 0x2E, "DP2A", 3 }, { 0x19, "TXD", 3 }, { 0x2B, "BEM", 3 },
            { 0x33, "TEXBEM", 3 }, { 0x34, "TXPBEM", 3 } };
        for (unsigned i = 0; i < sizeof u / sizeof u[0]; i++) {
            fp1(OPC(u[i].op) | MASK(1,1,1,1) | END, T_TEMP | REG(1) | SWZ_IDENT | EXEC_ALWAYS,
                T_TEMP | REG(2) | SWZ_IDENT, T_TEMP | REG(3) | SWZ_IDENT, NULL, 0x40);
            char id[48]; snprintf(id, sizeof id, "FP-7 opcode %s", u[i].name);
            res(id, strstr(hlsl, "TODO: unhandled") == NULL, "defined by NV_fp/NV_fp2 (unused by inFamous 2)");
        }
    }

    /* FP-8: KIL with a condition kills if ANY tested component passes (3.11.5.11) */
    fp1(OPC(0x12) | END, (5u << 18) /* GT|LT = NE */ | EXEC_ALWAYS * 0 | ((u32)0 << 21), 0, 0, NULL, 0x40);
    res("FP-8 KIL any()", strstr(hlsl, "if (any(cc0") != NULL, "KIL NE cc0.xxxx -> any()");

    /* FP-9: scale is applied before saturate (RPCS3 SetDst, no public spec) */
    fp1(OPC(0x01) | MASK(1,1,1,1) | SAT | END, T_CONST | SWZ_IDENT | EXEC_ALWAYS, (1u << 28), 0, k1, 0x40);
    res("FP-9 scale then saturate", strstr(body_line(), "* 2.0; _v = saturate(_v)") != NULL ||
                                   strstr(body_line(), "* 2.0; _v = saturate") != NULL, "x2 then _SAT");

    /* FP-10: an export gathered from the other register file carries RAW BITS
     * (e.g. PKB/PKG packed words into h4 under 16-bit exports). Hardware stores
     * the bits; our NaN guard zeroes that channel (the guard is per component,
     * GROUND_TRUTH 3.5) when a half is a NaN pattern. PKB(1,1,0,0) =
     * 0x0000FFFF -> h4.x = fp16 0xFFFF = NaN. */
    {
        u8 prog[64]; memset(prog, 0, sizeof prog);
        /* PKB R2.x, R1 ; MOV H0, R1 (END) -- 16-bit exports, target 1 = h4 = r2.x/y */
        put_word(prog + 0, OPC(0x27) | MASK(1,0,0,0) | OUTREG(2));
        put_word(prog + 4, T_TEMP | REG(1) | SWZ_IDENT | EXEC_ALWAYS);
        put_word(prog + 16, OPC(0x01) | MASK(1,1,1,1) | OUTHALF | END);
        put_word(prog + 20, T_TEMP | REG(1) | SWZ_IDENT | EXEC_ALWAYS);
        rsx_fp_set_min_targets(2);
        rsx_fp_decompile(prog, 32, 0x00, hlsl, sizeof hlsl);
        rsx_fp_set_min_targets(1);
        const float v[4] = { 1.f, 1.f, 0.f, 0.f };
        u32 word = pkb(v);
        float hx = h2f(word & 0xFFFF);
        int gathered = strstr(hlsl, "f16tof32(asuint(r[2].x))") != NULL;
        int guard = strstr(hlsl, "_out.t1 = (_o1 == _o1) ? _o1 : (float4)0;") != NULL;
        printf("        PKB(1,1,0,0)=0x%08X h4.x=fp16(0x%04X)=%f  gathered=%d nan-guard=%d\n",
               word, word & 0xFFFF, hx, gathered, guard);
        res("FP-10 raw-bit export survives", !(gathered && guard && isnan(hx)),
            "bit-packed export must reach the target bit-exactly (no NaN guard / float round-trip)");
    }

    /* ================= PACK / UNPACK numerics (NV_fragment_program 3.11.5) ===== */
    {
        const float z[4] = { 0.f, 0.5f, -0.5f, 1.f };
        u32 a = ours_pk4(z), b = spec_pk4(z);
        printf("        PK4B(0,.5,-.5,1): ours 0x%08X spec 0x%08X\n", a, b);
        res("PK-1 PK4B encoding", a == b, "spec: byte = round(127*clamp(v,-128/127,1) + 128) (excess-128)");
        float o1[4], o2[4]; ours_up4(0x00000080u, o1); spec_up4(0x00000080u, o2);
        printf("        UP4B(0x80): ours x=%f spec x=%f\n", o1[0], o2[0]);
        res("PK-2 UP4B decoding", fabsf(o1[0] - o2[0]) < 1e-6f, "spec: (byte - 128)/127");
        const float c[4] = { 0.1f, 0.2f, 0.3f, 0.4f };
        u32 w = pkb(c);
        res("PK-3 PK4UB byte order", (w & 0xFF) == 26 && ((w >> 24) & 0xFF) == 102, "x -> bits 0-7 ... w -> 24-31 (matches)");
    }

    /* ================= TEXTURES ================= */
    {
        static const struct { u32 fmt; u32 bpp; const char* name; } t[] = {
            { 0x8F, 2, "R6G5B5" }, { 0x91, 4, "DEPTH24_D8_FLOAT" }, { 0x93, 2, "DEPTH16_FLOAT" },
            { 0x98, 2, "COMPRESSED_HILO8" }, { 0x99, 2, "COMPRESSED_HILO_S8" },
            { 0x8D, 2, "COMPRESSED_B8R8_G8R8 (2 texels/32b)" }, { 0x8E, 2, "COMPRESSED_R8B8_R8G8" },
            { 0x94, 2, "X16" }, { 0x95, 4, "Y16_X16" }, { 0x9F, 4, "Y16_X16_FLOAT" } };
        for (unsigned i = 0; i < sizeof t / sizeof t[0]; i++) {
            rsx_tex_layout tl; rsx_texture_layout(t[i].fmt | 0x20u, 64, 64, &tl);
            char id[48], what[128];
            snprintf(id, sizeof id, "TX-1 layout 0x%02X", t[i].fmt);
            snprintf(what, sizeof what, "%s: source bytes/texel %u (ours %u, row %u)", t[i].name, t[i].bpp,
                     tl.bytes_per_texel, tl.row_bytes);
            res(id, tl.bytes_per_texel == t[i].bpp && (t[i].fmt != 0x8D && t[i].fmt != 0x8E), what);
        }
    }
    {
        /* Presented vector per format (RPCS3 GLTexture get_swizzle_remap, ARGB):
         * X16 = (X, 1, X, 1); B8 = (1, B, B, B); Y16_X16 = (X, Y, X, Y). Our
         * resource for X16 is R16 (R = X, G = B = 0, A = 1). With the title's
         * X16 remap 0xAAEE (A<-G R<-B G<-G B<-B; RPCS3 rewrites 0xEE->0xAA for
         * 16-bit-channel formats, i.e. all from G) hardware returns X in every
         * channel; ours selects resource components 1/2 = 0. */
        u8 out[4]; rsx_texture_component_remap(0xAAEEu, 0x94u, out);
        /* out[] = A,R,G,B selectors into an R16 resource: 0 = X, 1/2 = 0.0, 3 = 1.0 */
        int any_x = 0; for (int i = 0; i < 4; i++) if (out[i] == 0) any_x = 1;
        printf("        X16 remap 0xAAEE -> selectors A=%u R=%u G=%u B=%u (0 = the X16 value)\n",
               out[0], out[1], out[2], out[3]);
        res("TX-2 X16 remap 0xAAEE", any_x, "hardware returns the X16 value; ours reads only constant-0 lanes");
        rsx_texture_component_remap(0xAAE4u, 0x81u, out);
        printf("        B8 identity -> A=%u R=%u G=%u B=%u (resource R8: 0 = value)\n", out[0], out[1], out[2], out[3]);
        res("TX-3 B8 identity presents B in RGB", out[1] == 0 && out[2] == 0 && out[3] == 0,
            "B8 presents (A=1, R=G=B=value); ours: G,B from resource lanes 1,2 (=0) "
            "[the prepass then forces mapping 0x1000 = value in all four, A wrong]");
        rsx_texture_component_remap(0xAAE4u, 0x95u, out);
        printf("        Y16_X16 identity -> A=%u R=%u G=%u B=%u\n", out[0], out[1], out[2], out[3]);
        res("TX-4 Y16_X16 presents A,B", out[0] != 3 && out[3] != 2,
            "Y16_X16 presents (A=X, R=Y, G=X, B=Y); ours A=1.0, B=0.0");
        /* float formats cannot be remapped on hardware (RPCS3: low byte forced 0xE4) */
        rsx_texture_component_remap(0xAA1Bu, 0x9Au, out);
        res("TX-5 W16 float ignores crossbar", out[1] == 0 && out[2] == 1 && out[3] == 2 && out[0] == 3,
            "float formats: crossbar low byte forced to identity");
    }

    /* ================= VERTEX PROGRAM ================= */
    {
        /* MOV o1, v0 (END): D1 vec_op=MOV, src0 = input v0 identity; D3 dst=1 */
        int n = vp_mov(2u | VSRC_IDENT, 0, 0, 1);
        int wrote = strstr(vh, "o[1].xyzw = _v.xyzw") != NULL;
        int clamped = strstr(vh, "Out.col0 = saturate(Out.col0); Out.col1 = saturate(Out.col1);") != NULL;
        printf("        vp n=%d wrote_o1=%d\n", n, wrote);
        res("VP-1 COL0/COL1 output clamp", clamped, "NV_vertex_program 2.14.1.5: colours clamped to [0,1], then interpolated");
    }
    {
        /* RCC (NV_vertex_program1_1 2.14.1.10.19, NV_vp2 2.14.3.25): the sign
         * is kept and |1/x| clamped to [2^-64, 2^+64] (0x1F800000, 0x5F800000) */
        vp_sca(3u, 5u, 7u);
        res("VP-3 RCC sign", strstr(vh, "o[7].x = _v.x") != NULL && strstr(vh, "vp_rcc(((vp_c[5]).xxxx).x)") != NULL &&
                             strstr(vh, "clamp(abs(r), asfloat(0x1F800000u), asfloat(0x5F800000u))") != NULL &&
                             strstr(vh, "(asuint(r) >> 31) != 0u ? -m : m") != NULL,
            "RCC(-2) must be -0.5; |RCC| in [2^-64, 2^64]");
        /* RSQ(0) = +INF (NV_vp 2.14.1.10.7, NV_vp2 2.14.3.28) */
        vp_sca(4u, 5u, 7u);
        res("VP-4 RSQ(0) = +INF", strstr(vh, "rsqrt(abs(((vp_c[5]).xxxx).x))") != NULL && strstr(vh, "1e-10") == NULL,
            "no epsilon guard: 1/sqrt(|+-0|) is +INF");
        /* LG2(+-0) = -INF, LG2(x < 0) = NaN (NV_vp2 2.14.3.17) */
        vp_sca(0x0Du, 5u, 7u);
        res("VP-5 LG2 special cases", strstr(vh, "log2(((vp_c[5]).xxxx).x)") != NULL && strstr(vh, "1e-10") == NULL,
            "log2(x): -INF at 0, NaN below");
        /* EXP / LOG vector forms (NV_vp 2.14.1.10.15/16, NV_vp2 2.14.3.14/19) */
        vp_sca(0x05u, 5u, 7u);
        const int exp_ok = strstr(vh, "float4(exp2(f), isinf(x) ? 0.0 : x - f, exp2(x), 1.0)") != NULL;
        vp_sca(0x06u, 5u, 7u);
        const int log_ok = strstr(vh, "if (a == 0.0) return float4(-inf, 1.0, -inf, 1.0);") != NULL &&
                           strstr(vh, "asfloat((u & 0x007FFFFFu) | 0x3F800000u), log2(a), 1.0)") != NULL;
        res("VP-6 EXP/LOG vector forms", exp_ok && log_ok,
            "EXP = (2^floor x, frac x, 2^x, 1); LOG = (exponent, mantissa, log2|x|, 1)");
        /* relative constant reads outside the file read (0,0,0,0) (NV_vp 2.14.1.9) */
        vp_mov(3u | VSRC_IDENT, 5u, 1, 7u);
        res("VP-7 relative read out of range = 0", strstr(vh, "vp_cr(5 + a0.x)") != NULL &&
                                                  strstr(vh, "(uint)i < 512u ? vp_c[min((uint)i, 511u)] : (float4)0") != NULL,
            "c[A0.x + 5] beyond the constant file reads 0, not a wrapped entry");
    }

    printf("\n%d pass, %d fail (each FAIL = a spec discrepancy in our implementation)\n", g_pass, g_fail);
    return 0;
}
