/*
 * Hand-assembled RSX fragment programs for the pack/unpack and TEX_bx2 tests
 * (test_fp_decompiler.c, test_fp_warp.c), in guest byte order as the RSX
 * reads them. Field layout as rsx_fp_decompiler.c (RPCS3 RSXFragmentProgram.h).
 * No title's microcode is embedded here.
 *
 * fpt_gbuffer is the shape of inFamous 2's G-buffer character materials
 * (Cole's head is fphash 6004A381), reduced to what decides the albedo export:
 *
 *   0 TEX     H2.xyz, TC0, TEX0      albedo texel (sRGB-encoded bytes)
 *   1 PKB     R0.x, H2.xyzx          \ sRGB -> linear through a packed word
 *   2 UPG     R3.xyz, R0             /
 *   3 MUL     H4.xyz, R3, c[0]       the "lit" albedo (c[0] = 1)
 *   4 TEX_bx2 H6.yw, TC0, TEX1       DXT5-style normal x/y, expanded to 2c - 1
 *   5 TEX     H0.y, TC0, TEX7        a mask texel lands in H0 ...
 *   6 PKG     R0.x, H4.xyzx          \ ... and is overwritten by the albedo,
 *   7 UPB     H0.xyz, R0     END     / linear -> sRGB -> 4 x unorm8 -> H0
 *
 * 16-bit exports: t0 = H0, t1 = H4, t2 = H6, t3 = H8. With 1/2/6/7 dropped
 * (the decompiler before pack/unpack support) t0 is (0, mask.y, 0, 0): the
 * solid green heads.
 */
#ifndef FP_PACK_PROGRAMS_H
#define FP_PACK_PROGRAMS_H

#include "../rsx_fp_decompiler.h"
#include <string.h>

#define FPT_OPC(x)              ((u32)(x) << 24)
#define FPT_END                 1u
#define FPT_MX 1u
#define FPT_MY 2u
#define FPT_MZ 4u
#define FPT_MW 8u
#define FPT_DST(reg, half, m)   (((u32)(reg) << 1) | ((half) ? 0x80u : 0u) | ((u32)(m) << 9))
#define FPT_INSRC(x)            ((u32)(x) << 13)
#define FPT_TEXU(x)             ((u32)(x) << 17)
#define FPT_BX2                 (1u << 21)
#define FPT_SWZ(x, y, z, w)     (((u32)(x) << 9) | ((u32)(y) << 11) | ((u32)(z) << 13) | ((u32)(w) << 15))
#define FPT_XYZW                FPT_SWZ(0, 1, 2, 3)
#define FPT_XYZX                FPT_SWZ(0, 1, 2, 0)
#define FPT_TEMP(reg, half)     (((u32)(reg) << 2) | ((half) ? 0x100u : 0u))
#define FPT_INPUT               1u
#define FPT_CONST               2u
#define FPT_SRC2_ABS            (1u << 18)
/* exec_if lt|eq|gt, identity condition swizzle: unconditional. */
#define FPT_ALWAYS              ((7u << 18) | (0u << 21) | (1u << 23) | (2u << 25) | (3u << 27))

#define FPT_OP_MUL  0x02u
#define FPT_OP_MAD  0x04u
#define FPT_OP_TEX  0x17u
#define FPT_OP_PK4  0x13u
#define FPT_OP_UP4  0x14u
#define FPT_OP_PK2  0x24u
#define FPT_OP_UP2  0x25u
#define FPT_OP_PKB  0x27u
#define FPT_OP_UPB  0x28u
#define FPT_OP_PK16 0x29u
#define FPT_OP_UP16 0x2Au
#define FPT_OP_PKG  0x2Cu
#define FPT_OP_UPG  0x2Du

/* Guest bytes such that rsx_fp_read_word(p) == w (big-endian, halves swapped). */
static inline void fpt_put(u8* p, u32 w)
{
    const u32 be = (w << 16) | (w >> 16);
    p[0] = (u8)(be >> 24); p[1] = (u8)(be >> 16); p[2] = (u8)(be >> 8); p[3] = (u8)be;
}

static inline void fpt_putf(u8* p, float f)
{
    u32 w;
    memcpy(&w, &f, 4);
    fpt_put(p, w);
}

/* One instruction at p; `k` (when not NULL) is its inline constant slot.
 * Returns the bytes written (16 or 32). */
static inline u32 fpt_ins(u8* p, u32 w0, u32 w1, u32 w2, u32 w3, const float* k)
{
    fpt_put(p + 0, w0); fpt_put(p + 4, w1); fpt_put(p + 8, w2); fpt_put(p + 12, w3);
    if (!k)
        return 16u;
    for (int i = 0; i < 4; i++)
        fpt_putf(p + 16 + 4 * i, k[i]);
    return 32u;
}

#define FPT_GBUFFER_BYTES 144u   /* 8 instructions + 1 constant slot */

static inline u32 fpt_gbuffer(u8* p)
{
    static const float one[4] = { 1.0f, 1.0f, 1.0f, 1.0f };
    u32 o = 0;
    o += fpt_ins(p + o, FPT_OPC(FPT_OP_TEX) | FPT_DST(2, 1, FPT_MX | FPT_MY | FPT_MZ) | FPT_INSRC(4) | FPT_TEXU(0),
                 FPT_INPUT | FPT_XYZW | FPT_ALWAYS, 0, 0, NULL);
    o += fpt_ins(p + o, FPT_OPC(FPT_OP_PKB) | FPT_DST(0, 0, FPT_MX),
                 FPT_TEMP(2, 1) | FPT_XYZX | FPT_ALWAYS, 0, 0, NULL);
    o += fpt_ins(p + o, FPT_OPC(FPT_OP_UPG) | FPT_DST(3, 0, FPT_MX | FPT_MY | FPT_MZ),
                 FPT_TEMP(0, 0) | FPT_XYZW | FPT_ALWAYS, 0, 0, NULL);
    o += fpt_ins(p + o, FPT_OPC(FPT_OP_MUL) | FPT_DST(4, 1, FPT_MX | FPT_MY | FPT_MZ),
                 FPT_TEMP(3, 0) | FPT_XYZW | FPT_ALWAYS, FPT_CONST | FPT_XYZW, 0, one);
    o += fpt_ins(p + o, FPT_OPC(FPT_OP_TEX) | FPT_DST(6, 1, FPT_MY | FPT_MW) | FPT_INSRC(4) | FPT_TEXU(1) | FPT_BX2,
                 FPT_INPUT | FPT_XYZW | FPT_ALWAYS, 0, 0, NULL);
    o += fpt_ins(p + o, FPT_OPC(FPT_OP_TEX) | FPT_DST(0, 1, FPT_MY) | FPT_INSRC(4) | FPT_TEXU(7),
                 FPT_INPUT | FPT_XYZW | FPT_ALWAYS, 0, 0, NULL);
    o += fpt_ins(p + o, FPT_OPC(FPT_OP_PKG) | FPT_DST(0, 0, FPT_MX),
                 FPT_TEMP(4, 1) | FPT_XYZX | FPT_ALWAYS, 0, 0, NULL);
    o += fpt_ins(p + o, FPT_OPC(FPT_OP_UPB) | FPT_DST(0, 1, FPT_MX | FPT_MY | FPT_MZ) | FPT_END,
                 FPT_TEMP(0, 0) | FPT_XYZW | FPT_ALWAYS, 0, 0, NULL);
    return o;
}

/* `OP dst, c[0]` (END): a pack writes R0.x, an unpack H0.xyzw. 32 bytes. */
static inline u32 fpt_pack_op(u8* p, u32 op, int unpack, const float k[4])
{
    const u32 dst = unpack ? FPT_DST(0, 1, FPT_MX | FPT_MY | FPT_MZ | FPT_MW) : FPT_DST(0, 0, FPT_MX);
    return fpt_ins(p, FPT_OPC(op) | dst | FPT_END, FPT_CONST | FPT_XYZW | FPT_ALWAYS, 0, 0, k);
}

/* PKB R1.x, c[0] ; UPB H0.xyzw, R1 (END): a packed word carried through a
 * register between two instructions. 48 bytes. */
static inline u32 fpt_pkb_upb(u8* p, const float k[4])
{
    u32 o = fpt_ins(p, FPT_OPC(FPT_OP_PKB) | FPT_DST(1, 0, FPT_MX), FPT_CONST | FPT_XYZW | FPT_ALWAYS, 0, 0, k);
    o += fpt_ins(p + o, FPT_OPC(FPT_OP_UPB) | FPT_DST(0, 1, FPT_MX | FPT_MY | FPT_MZ | FPT_MW) | FPT_END,
                 FPT_TEMP(1, 0) | FPT_XYZW | FPT_ALWAYS, 0, 0, NULL);
    return o;
}

/* MAD R0, c[0], c[0], |c[0]| (END): SRC2's abs bit. 32 bytes. */
static inline u32 fpt_mad_src2_abs(u8* p, const float k[4])
{
    return fpt_ins(p, FPT_OPC(FPT_OP_MAD) | FPT_DST(0, 0, FPT_MX | FPT_MY | FPT_MZ | FPT_MW) | FPT_END,
                   FPT_CONST | FPT_XYZW | FPT_ALWAYS, FPT_CONST | FPT_XYZW, FPT_CONST | FPT_XYZW | FPT_SRC2_ABS, k);
}

#endif /* FP_PACK_PROGRAMS_H */
