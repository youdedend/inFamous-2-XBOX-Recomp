/*
 * ps3recomp - RSX Fragment Program (NV40 ISA) → HLSL decompiler
 *
 * See rsx_fp_decompiler.h and docs/RSX_FRAGMENT_PROGRAM.md.
 *
 * The encoding (4 words / 16 bytes per instruction; CONST sources carry an
 * inline 16-byte constant in the following slot) is taken verbatim from
 * Mesa/nouveau nvfx_shader.h. Bit positions are spelled out as named macros
 * below so this file is self-documenting.
 */

#include <stdlib.h>
#include "rsx_fp_decompiler.h"
#include <stdio.h>
#include <string.h>

/* ---- DWORD 0 (OPDEST) --------------------------------------------------- */
#define FP_END              (1u << 0)
#define FP_OUT_REG_SHIFT    1
#define FP_OUT_REG_MASK     (63u << 1)
#define FP_OUT_HALF         (1u << 7)
#define FP_COND_WRITE       (1u << 8)
#define FP_OUT_MASK_SHIFT   9          /* X@9 Y@10 Z@11 W@12 */
#define FP_INPUT_SRC_SHIFT  13
#define FP_INPUT_SRC_MASK   (15u << 13)
#define FP_TEX_UNIT_SHIFT   17
#define FP_TEX_UNIT_MASK    (15u << 17)
/* exp_tex (RPCS3 OPDEST.exp_tex, "_bx2"): the texture instruction expands its
 * texel to [-1,1] (2c - 1) on the channels the unit's crossbar reads, with
 * the unit's sRGB decode suppressed (RPCS3 _enable_texture_expand). Bits
 * 22-23 are the precision field. Ignored until now: 195 TEX/TXB in 160 of
 * inFamous 2's 322 programs (RPCS3 cache) carry it -- every DXT5 normal map
 * (TEX_bx2 H4.yw, ..., TEX1 in Cole's head program 6004A381) was sampled
 * unexpanded, so a flat texel bent the normal by +0.5 T + 0.5 B. */
#define FP_EXP_TEX          (1u << 21)
/* Destination precision, bits 22-23 (nouveau nvfx_shader.h
 * NVFX_FP_OP_PRECISION_SHIFT, RPCS3 OPDEST.prec): 0 fp32, 1 fp16, 2 fx12,
 * 3 fx9 -- NV_fragment_program's R/H/X instruction suffixes. */
#define FP_PREC_SHIFT       22
#define FP_OPCODE_SHIFT     24
#define FP_OPCODE_MASK      (0x3Fu << 24)
#define FP_OUT_NONE         (1u << 30)
#define FP_OUT_SAT          (1u << 31)

/* ---- DWORD 1/2/3 (SRC0/1/2) --------------------------------------------- */
#define FP_REG_TYPE_SHIFT   0
#define FP_REG_TYPE_MASK    (3u << 0)
#define   FP_REG_TYPE_TEMP  0
#define   FP_REG_TYPE_INPUT 1
#define   FP_REG_TYPE_CONST 2
#define FP_SRC_REG_SHIFT    2
#define FP_SRC_REG_MASK     (63u << 2)
#define FP_SRC_HALF         (1u << 8)
#define FP_SRC_SWZ_SHIFT    9          /* X@9 Y@11 Z@13 W@15, 2 bits each */
#define FP_SRC_NEGATE       (1u << 17)
#define FP_SRC0_ABS         (1u << 29) /* in DWORD1 */
#define FP_SRC1_ABS         (1u << 18) /* in DWORD2 */
#define FP_SRC2_ABS         (1u << 18) /* in DWORD3 (RPCS3 SRC2.abs) */
#define FP_BRANCH           (1u << 31) /* DWORD2 bit31: instruction is a branch */
/* Per-source precision modifiers, 3 bits each in DWORD2 (RPCS3 SRC1
 * src0/src1/src2_prec_mod): src0 [19:21], src1 [22:24], src2 [25:27]. */
#define FP_SRC_PREC_SHIFT   19
/* DWORD3 bit 31 (RPCS3 SRC2.perspective_corr): the TEXn input this
 * instruction reads is multiplied by 1/w. */
#define FP_SRC2_PERSP       (1u << 31)

/* ---- Execution-condition / condition-code fields (SRC0 = DWORD1) ---------
 * The NV40 fragment ISA predicates each instruction on a condition register
 * (CC0/CC1). Layout verified against RPCS3's RSXFragmentProgram.h SRC0 union
 * (exec_if_lt@18, exec_if_eq@19, exec_if_gr@20, cond_swizzle@21..28,
 * cond_mod_reg_index@30, cond_reg_index@31) and OPDEST.set_cond@8. All three
 * exec bits set (0b111) == unconditional (the default); none set == never.
 * Dropped entirely until now: MEASURED present in 4 of this capture's 43
 * fragment programs (scratch/a010_reports/fragment/, cond_detail_out.txt) —
 * genuine SET_CC→exec_if producer/consumer pairs (incl. conditional TEX). */
#define FP_EXEC_IF_LT       (1u << 18)
#define FP_EXEC_IF_EQ       (1u << 19)
#define FP_EXEC_IF_GR       (1u << 20)
#define FP_COND_SWZ_SHIFT   21          /* X@21 Y@23 Z@25 W@27, 2 bits each */
#define FP_COND_MOD_REG     (1u << 30)  /* set_cond WRITE target: cc0/cc1     */
#define FP_COND_REG         (1u << 31)  /* exec_if READ source:   cc0/cc1     */

/* ---- Opcodes ------------------------------------------------------------ */
enum {
    OP_NOP=0x00, OP_MOV=0x01, OP_MUL=0x02, OP_ADD=0x03, OP_MAD=0x04,
    OP_DP3=0x05, OP_DP4=0x06, OP_DST=0x07, OP_MIN=0x08, OP_MAX=0x09,
    OP_SLT=0x0A, OP_SGE=0x0B, OP_SLE=0x0C, OP_SGT=0x0D, OP_SNE=0x0E,
    OP_SEQ=0x0F, OP_FRC=0x10, OP_FLR=0x11, OP_KIL=0x12, OP_PK4B=0x13,
    OP_UP4B=0x14, OP_DDX=0x15, OP_DDY=0x16, OP_TEX=0x17, OP_TXP=0x18,
    OP_TXD=0x19, OP_RCP=0x1A, OP_RSQ=0x1B, OP_EX2=0x1C, OP_LG2=0x1D,
    OP_LIT=0x1E, OP_LRP=0x1F, OP_STR=0x20, OP_SFL=0x21, OP_COS=0x22,
    OP_SIN=0x23, OP_PK2H=0x24, OP_UP2H=0x25, OP_POW=0x26, OP_PK4UB=0x27,
    OP_UP4UB=0x28, OP_PK2US=0x29, OP_UP2US=0x2A, OP_BEM=0x2B, OP_PKG=0x2C,
    OP_UPG=0x2D, OP_DP2A=0x2E, OP_TXL=0x2F,
    OP_TXB=0x31, OP_TEXBEM=0x33, OP_TXPBEM=0x34, OP_BEMLUM=0x35,
    OP_RFL=0x36, OP_TIMESWTEX=0x37, OP_DP2=0x38, OP_NRM=0x39, OP_DIV=0x3A,
    OP_DIVSQ=0x3B, OP_LIF=0x3C, OP_FENCT=0x3D, OP_FENCB=0x3E
};

const char* rsx_fp_opcode_name(u32 op)
{
    switch (op) {
    case OP_NOP: return "NOP"; case OP_MOV: return "MOV"; case OP_MUL: return "MUL";
    case OP_ADD: return "ADD"; case OP_MAD: return "MAD"; case OP_DP3: return "DP3";
    case OP_DP4: return "DP4"; case OP_DST: return "DST"; case OP_MIN: return "MIN";
    case OP_MAX: return "MAX"; case OP_SLT: return "SLT"; case OP_SGE: return "SGE";
    case OP_SLE: return "SLE"; case OP_SGT: return "SGT"; case OP_SNE: return "SNE";
    case OP_SEQ: return "SEQ"; case OP_FRC: return "FRC"; case OP_FLR: return "FLR";
    case OP_KIL: return "KIL"; case OP_DDX: return "DDX"; case OP_DDY: return "DDY";
    case OP_TEX: return "TEX"; case OP_TXP: return "TXP"; case OP_TXD: return "TXD";
    case OP_RCP: return "RCP"; case OP_RSQ: return "RSQ"; case OP_EX2: return "EX2";
    case OP_LG2: return "LG2"; case OP_LIT: return "LIT"; case OP_LRP: return "LRP";
    case OP_STR: return "STR"; case OP_SFL: return "SFL"; case OP_COS: return "COS";
    case OP_SIN: return "SIN"; case OP_POW: return "POW"; case OP_DP2A: return "DP2A";
    case OP_TXL: return "TXL"; case OP_TXB: return "TXB"; case OP_RFL: return "RFL";
    case OP_DIV: return "DIV"; case OP_DP2: return "DP2"; case OP_NRM: return "NRM";
    case OP_DIVSQ: return "DIVSQ"; case OP_LIF: return "LIF";
    case OP_FENCT: return "FENCT"; case OP_FENCB: return "FENCB";
    /* RPCS3 names; NV_fragment_program's are PK4B/UP4B, PK2H/UP2H,
     * PK4UB/UP4UB, PK2US/UP2US. PKG/UPG are PKB/UPB with sRGB. */
    case OP_PK4B: return "PK4"; case OP_UP4B: return "UP4";
    case OP_PK2H: return "PK2"; case OP_UP2H: return "UP2";
    case OP_PK4UB: return "PKB"; case OP_UP4UB: return "UPB";
    case OP_PK2US: return "PK16"; case OP_UP2US: return "UP16";
    case OP_PKG: return "PKG"; case OP_UPG: return "UPG";
    case OP_BEM: return "BEM"; case OP_TEXBEM: return "TEXBEM";
    case OP_TXPBEM: return "TXPBEM"; case OP_BEMLUM: return "BEMLUM";
    case OP_TIMESWTEX: return "TIMESWTEX";
    default:     return "?";
    }
}

/* ------------------------------------------------------------------------- */

u32 rsx_fp_read_word(const u8* p)
{
    u32 be = ((u32)p[0] << 24) | ((u32)p[1] << 16) | ((u32)p[2] << 8) | (u32)p[3];
    return (be << 16) | (be >> 16);   /* 16-bit half-word swap */
}

u32 rsx_fp_program_size(const u8* ucode, u32 max_bytes)
{
    if (!ucode) return 0;
    u32 off = 0;
    while (off + 16 <= max_bytes) {
        u32 w0 = rsx_fp_read_word(ucode + off + 0);
        u32 w1 = rsx_fp_read_word(ucode + off + 4);
        u32 w2 = rsx_fp_read_word(ucode + off + 8);
        u32 w3 = rsx_fp_read_word(ucode + off + 12);
        off += 16;
        /* A CONST source pulls an inline 16-byte constant slot. */
        if (((w1 & FP_REG_TYPE_MASK) >> FP_REG_TYPE_SHIFT) == FP_REG_TYPE_CONST ||
            ((w2 & FP_REG_TYPE_MASK) >> FP_REG_TYPE_SHIFT) == FP_REG_TYPE_CONST ||
            ((w3 & FP_REG_TYPE_MASK) >> FP_REG_TYPE_SHIFT) == FP_REG_TYPE_CONST) {
            if (off + 16 <= max_bytes) off += 16;
        }
        if (w0 & FP_END) return off;
    }
    return 0;
}

static int fp_instruction_has_constant(u32 w1, u32 w2, u32 w3)
{
    return
        ((w1 & FP_REG_TYPE_MASK) >> FP_REG_TYPE_SHIFT) ==
            FP_REG_TYPE_CONST ||
        ((w2 & FP_REG_TYPE_MASK) >> FP_REG_TYPE_SHIFT) ==
            FP_REG_TYPE_CONST ||
        ((w3 & FP_REG_TYPE_MASK) >> FP_REG_TYPE_SHIFT) ==
            FP_REG_TYPE_CONST;
}

unsigned long long g_rsx_fp_nonfinite_constants = 0;

/* An inline fragment constant is never legitimately non-finite.  A NaN one
 * poisons every pixel the program touches, which on an FP16 HDR target shows
 * up as a saturated white fill rather than as an obviously broken draw.
 * Substitute zero and count it so the underlying bad read stays visible. */
u32 rsx_fp_sanitize_constant_word(u32 w)
{
    float f;
    memcpy(&f, &w, sizeof f);
    if (f == f && f <= 3.0e38f && f >= -3.0e38f)
        return w;
    g_rsx_fp_nonfinite_constants++;
    return 0;
}

int rsx_fp_collect_constants(
    const u8* ucode, u32 max_bytes, rsx_fp_constant_block* out)
{
    if (!ucode || !out)
        return -1;
    memset(out, 0, sizeof(*out));

    u32 off = 0;
    while (off + 16 <= max_bytes) {
        const u32 w0 = rsx_fp_read_word(ucode + off + 0);
        const u32 w1 = rsx_fp_read_word(ucode + off + 4);
        const u32 w2 = rsx_fp_read_word(ucode + off + 8);
        const u32 w3 = rsx_fp_read_word(ucode + off + 12);
        off += 16;
        if (fp_instruction_has_constant(w1, w2, w3)) {
            if (off + 16 > max_bytes ||
                out->count >= RSX_FP_MAX_INLINE_CONSTANTS)
                return -1;
            for (u32 component = 0; component < 4; ++component)
                out->values[out->count][component] =
                    rsx_fp_sanitize_constant_word(
                        rsx_fp_read_word(ucode + off + component * 4));
            out->count++;
            off += 16;
        }
        if (w0 & FP_END)
            return (int)out->count;
    }
    return -1;
}

static u64 fp_hash_bytes(const void* data, u32 size, u64 hash)
{
    const u8* bytes = (const u8*)data;
    for (u32 i = 0; i < size; ++i) {
        hash ^= bytes[i];
        hash *= 1099511628211ull;
    }
    return hash;
}

u64 rsx_fp_structural_hash(const u8* ucode, u32 max_bytes, u64 seed)
{
    if (!ucode)
        return 0;
    static const u32 structural_tag = 0x31535046u; /* "FPS1" */
    u64 hash = fp_hash_bytes(&structural_tag, sizeof(structural_tag), seed);
    u32 off = 0;
    u32 instruction_count = 0;
    u32 constant_count = 0;
    while (off + 16 <= max_bytes) {
        const u32 w0 = rsx_fp_read_word(ucode + off + 0);
        const u32 w1 = rsx_fp_read_word(ucode + off + 4);
        const u32 w2 = rsx_fp_read_word(ucode + off + 8);
        const u32 w3 = rsx_fp_read_word(ucode + off + 12);
        hash = fp_hash_bytes(ucode + off, 16, hash);
        instruction_count++;
        off += 16;
        if (fp_instruction_has_constant(w1, w2, w3)) {
            if (off + 16 > max_bytes ||
                constant_count >= RSX_FP_MAX_INLINE_CONSTANTS)
                return 0;
            constant_count++;
            off += 16;
        }
        if (w0 & FP_END) {
            hash = fp_hash_bytes(
                &instruction_count, sizeof(instruction_count), hash);
            hash = fp_hash_bytes(
                &constant_count, sizeof(constant_count), hash);
            return hash;
        }
    }
    return 0;
}

/* One walk for per-draw use (see the header): size, structural hash, the
 * inline constants and the texture units the program samples. */
int rsx_fp_scan_program(const u8* ucode, u32 max_bytes, u64 seed,
                        u32 (*consts)[4], u32 max_consts,
                        u32* out_size, u64* out_hash, u32* out_tex_mask)
{
    return rsx_fp_scan_program_slots(ucode, max_bytes, seed, consts, max_consts,
                                     out_size, out_hash, out_tex_mask, NULL);
}

int rsx_fp_scan_program_slots(const u8* ucode, u32 max_bytes, u64 seed,
                              u32 (*consts)[4], u32 max_consts,
                              u32* out_size, u64* out_hash, u32* out_tex_mask,
                              u32* slot_offs)
{
    if (!ucode)
        return -1;
    if (max_consts > RSX_FP_MAX_INLINE_CONSTANTS)
        max_consts = RSX_FP_MAX_INLINE_CONSTANTS;
    static const u32 structural_tag = 0x31535046u; /* "FPS1", as rsx_fp_structural_hash */
    u64 hash = fp_hash_bytes(&structural_tag, sizeof(structural_tag), seed);
    u32 off = 0, instruction_count = 0, constant_count = 0, tex_mask = 0;
    while (off + 16 <= max_bytes) {
        const u32 w0 = rsx_fp_read_word(ucode + off + 0);
        const u32 w1 = rsx_fp_read_word(ucode + off + 4);
        const u32 w2 = rsx_fp_read_word(ucode + off + 8);
        const u32 w3 = rsx_fp_read_word(ucode + off + 12);
        hash = fp_hash_bytes(ucode + off, 16, hash);
        instruction_count++;
        if (!(w2 & FP_BRANCH)) {
            const u32 op = (w0 & FP_OPCODE_MASK) >> FP_OPCODE_SHIFT;
            if (op == OP_TEX || op == OP_TXP || op == OP_TXD || op == OP_TXL || op == OP_TXB)
                tex_mask |= 1u << ((w0 & FP_TEX_UNIT_MASK) >> FP_TEX_UNIT_SHIFT);
        }
        off += 16;
        /* Same slot walk as rsx_fp_collect_constants and the decompiler's
         * constant_slot: branches get a slot too. */
        if (fp_instruction_has_constant(w1, w2, w3)) {
            if (off + 16 > max_bytes || constant_count >= max_consts)
                return -1;
            if (slot_offs)
                slot_offs[constant_count] = off;
            if (consts)
                for (u32 c = 0; c < 4; ++c)
                    consts[constant_count][c] = rsx_fp_sanitize_constant_word(
                        rsx_fp_read_word(ucode + off + c * 4));
            constant_count++;
            off += 16;
        }
        if (w0 & FP_END) {
            hash = fp_hash_bytes(&instruction_count, sizeof(instruction_count), hash);
            hash = fp_hash_bytes(&constant_count, sizeof(constant_count), hash);
            if (out_size) *out_size = off;
            if (out_hash) *out_hash = hash;
            if (out_tex_mask) *out_tex_mask = tex_mask;
            return (int)constant_count;
        }
    }
    return -1;
}

/* Units the program samples with TXL (an absolute LOD: SampleLevel), by the
 * same instruction walk as rsx_fp_scan_program_slots. A texture pack keeps
 * the original texture on such a unit unless the replacement has the same
 * size and levels (the LOD would mean another level). 0xFFFF on a program
 * that does not terminate inside max_bytes. */
u32 rsx_fp_txl_units(const u8* ucode, u32 max_bytes)
{
    if (!ucode) return 0xFFFFu;
    u32 off = 0, txl = 0;
    while (off + 16 <= max_bytes) {
        const u32 w0 = rsx_fp_read_word(ucode + off + 0);
        const u32 w1 = rsx_fp_read_word(ucode + off + 4);
        const u32 w2 = rsx_fp_read_word(ucode + off + 8);
        const u32 w3 = rsx_fp_read_word(ucode + off + 12);
        if (!(w2 & FP_BRANCH) && ((w0 & FP_OPCODE_MASK) >> FP_OPCODE_SHIFT) == OP_TXL)
            txl |= 1u << ((w0 & FP_TEX_UNIT_MASK) >> FP_TEX_UNIT_SHIFT);
        off += 16;
        if (fp_instruction_has_constant(w1, w2, w3)) off += 16;
        if (w0 & FP_END) return txl;
    }
    return 0xFFFFu;
}

/* Units sampled by two or more texture instructions, by the same walk (the
 * title's multi-tap shadow resolves: a centre TXP plus four TEX at +-0.7
 * texel on one depth unit keep the PS3 kernel per tap). */
u32 rsx_fp_multi_fetch_units(const u8* ucode, u32 max_bytes)
{
    if (!ucode) return 0xFFFFu;
    u32 off = 0, once = 0, more = 0;
    while (off + 16 <= max_bytes) {
        const u32 w0 = rsx_fp_read_word(ucode + off + 0);
        const u32 w1 = rsx_fp_read_word(ucode + off + 4);
        const u32 w2 = rsx_fp_read_word(ucode + off + 8);
        const u32 w3 = rsx_fp_read_word(ucode + off + 12);
        if (!(w2 & FP_BRANCH)) {
            const u32 op = (w0 & FP_OPCODE_MASK) >> FP_OPCODE_SHIFT;
            if (op == OP_TEX || op == OP_TXP || op == OP_TXD || op == OP_TXL || op == OP_TXB) {
                const u32 bit = 1u << ((w0 & FP_TEX_UNIT_MASK) >> FP_TEX_UNIT_SHIFT);
                more |= once & bit;
                once |= bit;
            }
        }
        off += 16;
        if (fp_instruction_has_constant(w1, w2, w3)) off += 16;
        if (w0 & FP_END) return more;
    }
    return 0xFFFFu;
}

u64 rsx_fp_literal_source_hash(
    const u8* ucode, u32 max_bytes, u64 seed)
{
    const u64 structural =
        rsx_fp_structural_hash(ucode, max_bytes, seed);
    if (!structural)
        return 0;
    rsx_fp_constant_block constants;
    if (rsx_fp_collect_constants(ucode, max_bytes, &constants) < 0)
        return 0;
    u64 hash = structural;
    for (u32 slot = 0; slot < constants.count; ++slot) {
        float value[4];
        for (u32 component = 0; component < 4; ++component)
            memcpy(
                &value[component],
                &constants.values[slot][component],
                sizeof(value[component]));
        char literal[128];
        const int length = snprintf(
            literal, sizeof(literal), "float4(%g,%g,%g,%g)",
            value[0], value[1], value[2], value[3]);
        if (length < 0 || (u32)length >= sizeof(literal))
            return 0;
        hash = fp_hash_bytes(literal, (u32)length, hash);
    }
    return hash;
}

int rsx_fp_constant_ring_plan(
    u32 used, u32 capacity, u32 data_bytes,
    u32* out_offset, u32* out_allocation_bytes)
{
    if (!out_offset || !out_allocation_bytes || data_bytes == 0)
        return -1;
    if (data_bytes > 0xFFFFFF00u)
        return -1;
    const u32 allocation = (data_bytes + 255u) & ~255u;
    if (allocation > capacity)
        return -1;
    if (used > capacity || allocation > capacity - used)
        return 0;
    *out_offset = used;
    *out_allocation_bytes = allocation;
    return 1;
}

int rsx_vertex_constant_ring_plan(
    u32 used, u32 capacity, u32 block_bytes, u32* out_offset)
{
    if (!out_offset || block_bytes == 0 || (block_bytes & 255u) != 0 ||
        block_bytes > capacity)
        return -1;
    if (used > capacity || block_bytes > capacity - used)
        return 0;
    *out_offset = used;
    return 1;
}

/* Bounded string appender. */
typedef struct { char* p; u32 cap; u32 len; int ok; } Out;

static void out_puts(Out* o, const char* s)
{
    if (!o->ok) return;
    u32 n = (u32)strlen(s);
    if (o->len + n + 1 > o->cap) { o->ok = 0; return; }
    memcpy(o->p + o->len, s, n);
    o->len += n;
    o->p[o->len] = '\0';
}

/* Decoded view of one source word. */
typedef struct {
    u32 type;       /* FP_REG_TYPE_* */
    u32 index;
    int half;
    int negate;
    int abs;
    u32 prec;       /* source precision modifier (FP_SRC_PREC_SHIFT), 0..7 */
    char swz[5];    /* e.g. "xyzw" */
} Src;

static void decode_src(u32 w, int abs_bit, Src* s)
{
    static const char comp[4] = {'x','y','z','w'};
    s->type   = (w & FP_REG_TYPE_MASK) >> FP_REG_TYPE_SHIFT;
    s->index  = (w & FP_SRC_REG_MASK)  >> FP_SRC_REG_SHIFT;
    s->half   = (w & FP_SRC_HALF) ? 1 : 0;
    s->negate = (w & FP_SRC_NEGATE) ? 1 : 0;
    s->abs    = abs_bit ? 1 : 0;
    s->prec   = 0;
    for (int i = 0; i < 4; i++)
        s->swz[i] = comp[(w >> (FP_SRC_SWZ_SHIFT + 2 * i)) & 3];
    s->swz[4] = '\0';
}

/* FP_TC89 (an FpSem switch, below): the fragment inputs TEX8 / TEX9
 * (input_src 0xC / 0xD).
 *   unset or 1 (default since 2026-10-15): TEX8 = VP o15; TEX9 reads 0.
 *   2: TEX9 = VP o6 as well.   0: both read 0 (the state before 2026-10-14).
 * On hardware an output reaches the fragment program only when its bit is set
 * in SET_VERTEX_ATTRIB_OUTPUT_MASK (0x1FF4; PSL1GHT GCM_ATTRIB_OUTPUT_MASK_TEX8/9
 * = bits 12/13); the VS applies that mask (vp_posoffset.w, VP_OUTMASK).
 * TEX8 = o15 meets the two-evidence rule (docs/GROUND_TRUTH.md 1.2, 3.2):
 *   T4: Mesa nouveau's NV40 vertex program outputs, NV40_VP_INST_DEST_TC(n) =
 *       7 + n with ten texcoords on nv4x (nv40_vertprog.h, nvfx_vertprog.c), so
 *       TC8 = 15, enabled by VP_RESULT_EN bit 12 (nvfx_fragprog.c), the same
 *       bit as PSL1GHT's mask; RPCS3's output table agrees.
 *   T3: the title's vertex programs write three material colours to
 *       o13/o14/o15 (c260/c261/c262 or c256..c258) for fragment programs that
 *       blend them by a 3-channel mask, t.x*TEX6 + t.y*TEX7 + t.z*TEX8 (30 of
 *       its 322 fragment programs read TEX8, all this way); its two-colour
 *       vertex programs write o13 + o15 only, for fragment programs that read
 *       TEX6 + TEX8 only.
 *   T1b: the Empire City gate lanterns are cream-white on a real PS3 (LACRY
 *       t=219-226); with TEX8 = 0 the mask's third colour drops out and they
 *       render saturated yellow.
 * TEX9 does not: RPCS3 reads it from o6 (point size, user clip 3-5 in .yzw),
 * nouveau's NV40 from output 16, and no title program reads it (0 of 322) or
 * writes o6 / o16. So it stays opt-in -- an open question (GROUND_TRUTH 11).
 * The green gate pillar seen with TEX8 on (2026-10-15) was not TEX8. It is
 * written by the deferred sun pass 6B8AE6FE, which reads no TEX8: its sun
 * weight MAD_H H7.w, H1, H0, H5.z[sat] (op 40) and specular gate MUL_H H1.w,
 * H5.z[sat], 129 (op 43) take N.L through the source SATURATE (FP_SRCPREC).
 * Without it a sun-visible face turned away from the sun got the sun colour
 * (0.89, 0.62, 0.54) times N.L < 0 -- red and blue driven below zero, green
 * left. With TEX8 = 0 the pillar's face rendered dark olive instead, which hid
 * it. */

/* ---- Hardware semantics of the NV40/RSX encoding (docs/GROUND_TRUTH.md
 * section 3). Each rule is an env A/B switch, read at every decompile (a test
 * or a run can flip it; the disk shader cache is keyed on the HLSL text):
 *
 *  FP_SRCPREC  mask of the source precision modifiers honoured, bit m = mode
 *              m (DWORD2 [19:27]): 1 fp16, 2 fx12, 3 fx9, 4 saturate. Default
 *              0x10 = saturate only. Order (RPCS3 GetSRC, hw-tested "neg after
 *              precision clamping (Naruto UNS)", T4): saturate before abs,
 *              fp16/fx12/fx9 after abs, negate last; mode 5 "does nothing
 *              from hw tests" (T4), 6/7 unknown (logged). Saturate has its T3:
 *              god rays ADD0CB4D op 8 `ADD R2.zw, R1, -R1[sat]` is zero
 *              without it, as is C2EBEA7F `SNE H0, H0, H0[sat]`. fx9 (3
 *              instructions, all -|cos|[fx9] whose |.| <= 1 already) and
 *              fp16/fx12 (unused) have no title instruction that needs them:
 *              off by default (open question, GROUND_TRUTH 11).
 *  FP_PERSP    DWORD3 bit 31: TEXn * (1/w) (default on). T4: RPCS3 PR #10764
 *              ("multiplies TEX0-TEX9 by 1/w", found fuzzing SRC2 bits); T3:
 *              the title's VPs pre-multiply screen coordinates by clip w
 *              (12C68310 `MUL o8.xyz, R0.wwww, R6` after R6 = ndc*c466.xy +
 *              c466.zw, 125CC02B o14) and 39 programs sample with the flagged
 *              TEXn as their coordinate. NV_fragment_program 3.11.1.1 (T2):
 *              f[WPOS].w is 1/w; D3D's SV_Position.w is clip w (measured on
 *              WARP: 4 for a clip w of 4), hence rsx_iw = 1 / position.w.
 *  VP_COLSAT=2 clamp COL0/COL1 here at the read (RPCS3's placement) instead
 *              of at the VS output (rsx_vp_decompiler.c, the default 1).
 *  FP_DSTPREC  mask of the destination precisions honoured, bit p = OPDEST
 *              [22:23] value p: 2 fx12, 3 fx9. Default 0x04 = fx12: the
 *              result becomes [-2048/1024, 2047/1024], NaN 0 (NV_fragment_
 *              program 3.11.4.2 and Issues; NV_fragment_program_option
 *              "-2048/1024 or +2047/1024 for X precision", T2). fx9 [-1,1]
 *              is T4 only and unused by the title: off. fp16 instruction
 *              precision into an R register stays fp32 (NV_fp_option: "no
 *              less than" fp16).
 *  FP_HROUND   H registers store fp16 (NV_fragment_program 3.11.4.1, T2):
 *              every H write goes through rsx_h16. 1 (default) rounds to
 *              fp16; 2 also overflows |x| >= 2^16 to +-INF (NV_fp 3.11.4.2;
 *              f32tof16 saturates at 65504). Pack results (raw bits) exempt.
 *  FP_CCRULE   NV_fragment_program 3.11.4.4 (T2): a condition-code component
 *              and a destination component change only where both the write
 *              mask and the condition test pass; elsewhere they keep their
 *              OLD values. A per-component select, not lerp (lerp turns an
 *              INF/NaN on either side into NaN). Default on; 0 = the old
 *              lerp, and the CC copied from the post-select destination. */
typedef struct {
    u32 srcprec;
    int persp;
    int colsat_fs;
    u32 dstprec;
    int hround;
    int ccrule;
    int tc89;       /* FP_TC89 (see its comment above): 0, 1 TEX8, 2 TEX8 + TEX9 */
} FpSem;

static u32 fp_env_u32(const char* name, u32 def)
{
    const char* e = getenv(name);
    return (e && *e) ? (u32)strtoul(e, NULL, 0) : def;
}

static void fp_sem_read(FpSem* s)
{
    s->srcprec   = fp_env_u32("FP_SRCPREC", 0x10u);
    s->persp     = fp_env_u32("FP_PERSP", 1u) != 0;
    s->colsat_fs = fp_env_u32("VP_COLSAT", 1u) == 2u;
    s->dstprec   = fp_env_u32("FP_DSTPREC", 0x04u);
    s->hround    = (int)fp_env_u32("FP_HROUND", 1u);
    s->ccrule    = fp_env_u32("FP_CCRULE", 1u) != 0;
    const u32 tc = fp_env_u32("FP_TC89", 1u);
    s->tc89      = tc <= 2u ? (int)tc : 1;
}

/* HLSL helpers, declared only by a program that calls them (every other
 * program's text is unchanged). fx12: NV_fp's conversion. fx9: RPCS3's
 * [-1,1] (T4), NaN 0 as for the other fixed-point format. h16: f32tof16
 * rounds toward zero -- one of the "two nearest representable values" NV_fp
 * 3.11.4.2 allows; whether the RSX rounds to nearest is open -- and keeps INF,
 * NaN, -0 and fp16 denormals, but clamps a finite overflow to +-65504 (all
 * measured on WARP), where NV_fp makes |x| >= 2^16 +-INF. FP_HROUND=1
 * (default) is the round trip alone: +41% FXC instruction slots over the
 * title's 322 programs. FP_HROUND=2 adds the exact overflow: +103%. The
 * rounding itself is identical. */
enum { FP_HLP_FX12 = 1, FP_HLP_FX9 = 2, FP_HLP_H16 = 4, FP_HLP_IW = 8, FP_HLP_H16INF = 16 };
static const struct { u32 bit; const char* hlsl; } s_fp_sem_hlsl[] = {
    { FP_HLP_FX12, "float4 rsx_fx12(float4 x) { return isnan(x) ? (float4)0 : clamp(x, -2.0, 1.9990234375); }\n" },
    { FP_HLP_FX9,  "float4 rsx_fx9(float4 x) { return isnan(x) ? (float4)0 : clamp(x, -1.0, 1.0); }\n" },
    { FP_HLP_H16,  "float4 rsx_h16(float4 x) { return f16tof32(f32tof16(x)); }\n" },
    { FP_HLP_H16INF, "float4 rsx_h16(float4 x) { return abs(x) >= 65536.0 ? x * asfloat(0x7F800000u) :"
                     " f16tof32(f32tof16(x)); }\n" },
};

/* Unknown source precision modes (6, 7): logged, then read as no-ops. */
static void fp_log_unknown_srcprec(u32 mode)
{
    static int n = 0;
    if (n++ < 8) fprintf(stderr, "[FP] unknown source precision modifier %u (ignored)\n", mode);
}

/* f[WPOS] through SHADER_WINDOW (rsx_fp_set_wpos_window; rsx_raster.h). */
static int s_fp_wpos_window;
void rsx_fp_set_wpos_window(int on) { s_fp_wpos_window = on ? 1 : 0; }

/* HLSL expression for the interpolated input selected by OPDEST.INPUT_SRC.
 * The VS forwards COL0/COL1/FOG/TEXCOORD0..9 (TEX8 = VP o15, TEX9 = VP o6, each
 * gated by the output mask; read per FP_TC89); WPOS maps to SV_POSITION (screen-space — an
 * approximation of the RSX window coord). TEX8/9 are declared in PSInput only by
 * programs that read them, so every other program's HLSL is unchanged. */
static const char* input_expr(u32 input_src, int persp, const FpSem* sem, u32* helpers)
{
    static const char* tc[10] = {
        "input.tc0", "input.tc1", "input.tc2", "input.tc3",
        "input.tc4", "input.tc5", "input.tc6", "input.tc7",
        "input.tc8", "input.tc9" };
    /* SRC2.perspective_corr (FP_PERSP): TEXn * 1/w */
    static const char* tcp[10] = {
        "(input.tc0 * rsx_iw)", "(input.tc1 * rsx_iw)", "(input.tc2 * rsx_iw)",
        "(input.tc3 * rsx_iw)", "(input.tc4 * rsx_iw)", "(input.tc5 * rsx_iw)",
        "(input.tc6 * rsx_iw)", "(input.tc7 * rsx_iw)", "(input.tc8 * rsx_iw)",
        "(input.tc9 * rsx_iw)" };
    const int pc = persp && sem->persp;
    switch (input_src) {
    case 0x0: return s_fp_wpos_window ? "rsx_wpos" : "input.position"; /* WPOS */
    case 0x1: return sem->colsat_fs ? "saturate(input.col0)" : "input.col0";   /* COL0 */
    case 0x2: return sem->colsat_fs ? "saturate(input.col1)" : "input.col1";   /* COL1 */
    case 0x3: return "input.fog";      /* FOGC */
    /* SSA, the facing register: +1 front, -1 back (RPCS3: gl_FrontFacing ?
     * 1 : -1). Two-sided materials multiply their normal by it; as 0 the
     * normal normalized to NaN. */
    case 0xE: return "(input.face ? (float4)1.0 : (float4)-1.0)";
    default:
        if ((input_src >= 0x4 && input_src <= 0xB) ||                          /* TC0..7 */
            (input_src == 0xC && sem->tc89 >= 1) ||                             /* TEX8 = o15 */
            (input_src == 0xD && sem->tc89 >= 2)) {                             /* TEX9 = o6 */
            if (pc) *helpers |= FP_HLP_IW;
            return pc ? tcp[input_src - 0x4] : tc[input_src - 0x4];
        }
        if (input_src == 0xD) {    /* no inFamous 2 program reads it: say so if one does */
            static int said = 0;
            if (!said) { said = 1;
                fprintf(stderr, "[FP] TEX9 (input 0xD) read as 0 -- FP_TC89=2 routes VP o6%c", 10); }
        }
        return "float4(0,0,0,0)";
    }
}

/* Build the swizzled/negated/abs'd HLSL for one source into `buf`, with its
 * precision modifier (FP_SRCPREC) in the hardware order: saturate, abs,
 * fp16/fx12/fx9, negate. */
static void emit_src(const Src* s, u32 input_src, int persp, const FpSem* sem, u32* helpers,
                     const float* k, int has_k,
                     int buffered, u32 constant_slot, char* buf, u32 bufsz)
{
    char base[96];
    if (s->type == FP_REG_TYPE_TEMP) {
        snprintf(base, sizeof(base), "%s[%u]", s->half ? "h" : "r", s->index);
    } else if (s->type == FP_REG_TYPE_INPUT) {
        snprintf(base, sizeof(base), "%s", input_expr(input_src, persp, sem, helpers));
    } else { /* CONST */
        if (buffered && has_k)
            snprintf(
                base, sizeof(base), "fp_constants[%u]", constant_slot);
        else if (has_k)
            snprintf(base, sizeof(base), "float4(%g,%g,%g,%g)",
                     k[0], k[1], k[2], k[3]);
        else
            snprintf(base, sizeof(base), "float4(0,0,0,0)");
    }

    char swz[160];
    snprintf(swz, sizeof(swz), "(%s).%s", base, s->swz);

    u32 mode = s->prec;
    /* COL0/COL1 (already [0,1]) and SSA/unknown inputs take no modifier
     * (GROUND_TRUTH 3.1; RPCS3 GetSRC reads them at full precision). */
    if (s->type == FP_REG_TYPE_INPUT && (input_src == 0x1 || input_src == 0x2 || input_src >= 0xE)) mode = 0;
    if (mode >= 6u) { fp_log_unknown_srcprec(mode); mode = 0; }
    if (mode == 5u || !((sem->srcprec >> mode) & 1u)) mode = 0;
    if (mode == 1u && s->type == FP_REG_TYPE_TEMP && s->half) mode = 0;  /* already fp16 */
    char t0[192], t1[200];
    const char* x = swz;
    if (mode == 4u) { snprintf(t0, sizeof t0, "saturate(%s)", x); x = t0; }
    if (s->abs)     { snprintf(t1, sizeof t1, "abs(%s)", x); x = t1; }
    if (mode >= 1u && mode <= 3u) {
        static const char* fn[4] = { "", "rsx_h16", "rsx_fx12", "rsx_fx9" };
        static const u32 hb[4] = { 0, FP_HLP_H16, FP_HLP_FX12, FP_HLP_FX9 };
        *helpers |= hb[mode];
        char* t = (x == t0) ? t1 : t0;
        snprintf(t, (x == t0) ? sizeof t1 : sizeof t0, "%s(%s)", fn[mode], x);
        x = t;
    }
    if (s->negate) snprintf(buf, bufsz, "-(%s)", x);
    else           snprintf(buf, bufsz, "%s", x);
}

/* Dest write-mask letters from OPDEST bits 9..12 (X..W). */
static void dest_mask(u32 op0, char* m)
{
    int n = 0;
    if (op0 & (1u << (FP_OUT_MASK_SHIFT + 0))) m[n++] = 'x';
    if (op0 & (1u << (FP_OUT_MASK_SHIFT + 1))) m[n++] = 'y';
    if (op0 & (1u << (FP_OUT_MASK_SHIFT + 2))) m[n++] = 'z';
    if (op0 & (1u << (FP_OUT_MASK_SHIFT + 3))) m[n++] = 'w';
    if (n == 0) { m[0] = 'x'; m[1] = 'y'; m[2] = 'z'; m[3] = 'w'; n = 4; }
    m[n] = '\0';
}

/* CELL_GCM_SHADER_CONTROL_32_BITS_EXPORTS: when set, fragment output is fp32
 * (color = r0); when clear, output is fp16 (color = h0). Matches RPCS3
 * FragmentProgramDecompiler::BuildCode (gcm_enums.h). */
#define FP_CTRL_32BIT_EXPORTS 0x40u
#define FP_CTRL_DEPTH_EXPORT  0x0Eu   /* CELL_GCM_SHADER_CONTROL_DEPTH_EXPORT */

/* The four colour exports live at fixed register indices, one set per export
 * width: r0/r2/r3/r4 with 32-bit exports and h0/h4/h6/h8 with 16-bit ones
 * (rsx_commands.h, SHADER_CONTROL 0x40; RPCS3 FragmentProgramDecompiler's
 * BuildCode table). Everything else in the file is a plain temp. */
#define FP_MAX_COLOR_TARGETS 4
static const u32 fp_export_reg[2][FP_MAX_COLOR_TARGETS] = {
    { 0, 2, 3, 4 },   /* 32-bit exports: r */
    { 0, 4, 6, 8 },   /* 16-bit exports: h */
};

/* Which colour target a destination register is, or -1 for a plain temp. */
static int fp_export_target(u32 index, int half)
{
    for (int t = 0; t < FP_MAX_COLOR_TARGETS; t++)
        if (fp_export_reg[half][t] == index) return t;
    return -1;
}

int rsx_fp_decompile(const u8* ucode, u32 max_bytes, u32 ctrl, char* out, u32 out_size)
{
    return rsx_fp_decompile_ex(ucode, max_bytes, ctrl, 0u, out, out_size);
}

static u32 s_fp_min_targets = 1;
void rsx_fp_set_min_targets(u32 n)
{
    s_fp_min_targets = (n < 1) ? 1 : (n > FP_MAX_COLOR_TARGETS ? FP_MAX_COLOR_TARGETS : n);
}

/* A buffered program post-processes every texel it samples (rsx_texproc):
 * the unit's expansion to [-1,1] (TEXTURE_ADDRESS unsigned remap BIASED, or
 * the TEXTURE_FILTER signed bits) and its sRGB decode (TEXTURE_ADDRESS gamma
 * bits), from per-draw control bits in fp_texctl -- as RPCS3 does in its
 * process_texel. inFamous 2 stores its G-buffer normals biased (n/2 + 0.5)
 * and samples them with BIASED remap, and its colour textures are sRGB:
 * undecoded, every normal leaned into the +++ octant and every albedo was
 * too bright. */
static void wrap_texproc(char* rhs, size_t n, u32 unit, int bx2)
{
    char tmp[2048];
    snprintf(tmp, sizeof tmp, "%s(%s, %uu)", bx2 ? "rsx_texproc_bx2" : "rsx_texproc",
             rhs, unit);
    snprintf(rhs, n, "%s", tmp);
}

/* Per-unit sampling modes for the next buffered decompile (see
 * rsx_fp_set_tex_modes in the header). 0 = every unit as before. */
static u32 s_fp_tex_modes;
void rsx_fp_set_tex_modes(u32 modes) { s_fp_tex_modes = modes; }
static u32 s_fp_tex_unnorm;
void rsx_fp_set_tex_unnorm(u32 mask) { s_fp_tex_unnorm = mask; }

/* UN textures: texel coordinates to the [0,1] range the sampler wants (the
 * texture's level-0 size), z and w kept for a projective or depth sample. */
static const char s_fp_unn_hlsl[] =
    "float4 rsx_unn(float4 c, Texture2D t) { uint w, h; t.GetDimensions(w, h); return float4(c.xy / float2(w, h), c.zw); }\n";

/* wrap_texproc, plus a SIGNED unit's conversion: rsx_texsx gets the raw
 * sample and the processed one and picks, per channel, the two's-complement
 * reading where the unit's control byte marks the channel signed. Returns 1
 * when it emitted rsx_texsx. With mode != SIGNED the text is exactly
 * wrap_texproc's. */
static int wrap_texproc_mode(char* rhs, size_t n, u32 unit, int bx2, u32 mode)
{
    if (mode != RSX_FP_TEX_SIGNED) { wrap_texproc(rhs, n, unit, bx2); return 0; }
    char raw[1024], tmp[2048];
    snprintf(raw, sizeof raw, "%s", rhs);
    snprintf(tmp, sizeof tmp, "rsx_texsx(%s, %s(%s, %uu), %uu)", raw,
             bx2 ? "rsx_texproc_bx2" : "rsx_texproc", raw, unit, unit);
    snprintf(rhs, n, "%s", tmp);
    return 1;
}

/* A DEPTH unit (RSX_FP_TEX_DEPTH[_PACKED]) of a 2D sample: the comparison /
 * depth read, coordinate a (projected when proj). Returns 0 for a cube unit,
 * which samples as before; 1 for rsx_ztex, 2 for rsx_ztexs (soft: the
 * shadow-filter setting's kernel, rsx_fp_set_shadow_filter). */
static int emit_ztex(char* rhs, size_t n, u32 unit, u32 cube_mask, u32 mode, const char* a, int proj, int soft)
{
    if ((cube_mask >> unit) & 1u) return 0;
    char tn[32];
    snprintf(tn, sizeof tn, cube_mask ? "rsx_tex%u" : "rsx_tex[%u]", unit);
    if (soft) {
        snprintf(rhs, n, "rsx_ztexs(%s, rsx_samp[%u], %uu, %uu, (%s), %uu, input.position.xy)", tn, unit, unit,
                 mode, a, proj ? 1u : 0u);
        return 2;
    }
    snprintf(rhs, n, "rsx_ztex(%s, rsx_samp[%u], %uu, %uu, (%s), %uu)", tn, unit, unit, mode, a,
             proj ? 1u : 0u);
    return 1;
}

/* SIGNED channels (TEXTURE_FILTER bits 28-31 after the crossbar; rsx_texture_
 * texproc): the 8-bit two's-complement reading max(s / 127, -1) of the
 * fetched byte (RPCS3 _sext_unorm8x4). Exact for point sampling; a filtered
 * fetch blends the unsigned bytes first, as RPCS3's does. */
static const char s_fp_texsx_hlsl[] =
    "float4 rsx_texsx(float4 raw, float4 c, uint u) {\n"
    "    const uint w = u < 4u ? fp_texctl.x : (u < 8u ? fp_texctl.y : (u < 12u ? fp_texctl.z : fp_texctl.w));\n"
    "    const uint m = (w >> ((u & 3u) * 8u)) & (w >> ((u & 3u) * 8u + 4u)) & 0xFu;\n"
    "    if (m == 0u) return c;\n"
    "    const float4 v = round(saturate(raw) * 255.0);\n"
    "    const float4 s = max((v >= 128.0 ? v - 256.0 : v) / 127.0, -1.0);\n"
    "    return bool4((m & 1u) != 0u, (m & 2u) != 0u, (m & 4u) != 0u, (m & 8u) != 0u) ? s : c;\n"
    "}\n";

/* Depth textures (DEPTH24_D8, DEPTH16 and their FLOAT forms). The 2x2
 * footprint of a bilinear fetch at uv is gathered (x,y,z,w = lower-left,
 * lower-right, upper-right, upper-left), each texel's depth is compared with
 * the reference r (coordinate z, or z/w for TXP; clamped to [0,1] as for any
 * fixed-point depth format, ARB_shadow) by the unit's ZFUNC --
 * libgcm CELL_GCM_TEXTURE_ZFUNC_* name the TEXEL's relation to r: 1 LESS
 * (texel < r), 2 EQUAL, 3 LEQUAL, 4 GREATER, 5 NOTEQUAL, 6 GEQUAL, 7 ALWAYS
 * (nouveau's RCOMP encodes the same values as "r OP texel": GREATER = 1 ...)
 * -- and the 0/1 results are blended with the bilinear weights (NVIDIA's
 * hardware PCF) when the unit filters linearly, else the nearest one is
 * taken. ZFUNC 0 (NEVER) is no comparison: the depth itself, filtered the
 * same way. mode 1: the SRV is RGBA8 holding depth bits 23-16, 15-8, 7-0 in
 * A, R, G (a zeta surface's colour alias / an A8R8G8B8 target); mode 2: its
 * red is the depth. Control byte: ZFUNC bits 0-2, linear bit 3, footprint
 * bits 5-6 (the D3D12 backend's ZTEX_PCF):
 *   0 exact -- one fp32 position p = uv * size - 0.5 gives both the 2x2
 *     footprint floor(p) and the weights p - floor(p), and the footprint is
 *     gathered at its own centre (floor(p) + 1) / size, half a texel from any
 *     footprint boundary, so the GPU cannot fetch another 2x2 than the one
 *     the weights describe (ARB_shadow, T2: one footprint per sample). The
 *     sampler still applies the address mode (CLAMP, BORDER, WRAP, MIRROR).
 *   1 gather -- the 2x2 gathered at uv itself with the weights frac(p): the
 *     code before 2026-10-20. Within about 1/512 texel before every texel
 *     boundary a GPU whose Gather snaps to its 8-bit sub-texel grid has
 *     already moved to the next footprint while frac(p) still says ~1, and
 *     the result is off by up to 1.0 -- isolated lit/shadowed pixels along
 *     shadow edges (RTX 5080; tests/test_ztex_pcf.c measures it).
 *   2 diff (diagnostic) -- 1 where exact and gather differ by more than
 *     1/64, else 0. */
static const char s_fp_ztex_hlsl[] =
    "float rsx_zpcf(Texture2D t, SamplerState s, uint mode, uint b, float zr, float2 q, float2 g) {\n"
    "    float4 d;\n"
    "    if (mode == 1u)\n"
    "        d = (round(t.GatherAlpha(s, g) * 255.0) * 65536.0 + round(t.GatherRed(s, g) * 255.0) * 256.0 +\n"
    "             round(t.GatherGreen(s, g) * 255.0)) / 16777215.0;\n"
    "    else\n"
    "        d = t.GatherRed(s, g);\n"
    "    const uint f = b & 7u;\n"
    "    if (f != 0u) {\n"
    "        const bool4 lt = d < zr, eq = d == zr;\n"
    "        d = (float4)(f == 1u ? lt : f == 2u ? eq : f == 3u ? (lt || eq) : f == 4u ? !(lt || eq) :\n"
    "                     f == 5u ? !eq : f == 6u ? !lt : (bool4)true);\n"
    "    }\n"
    "    return (b & 8u) != 0u ? lerp(lerp(d.w, d.z, q.x), lerp(d.x, d.y, q.x), q.y)\n"
    "                          : (q.y < 0.5 ? (q.x < 0.5 ? d.w : d.z) : (q.x < 0.5 ? d.x : d.y));\n"
    "}\n"
    "float4 rsx_ztex(Texture2D t, SamplerState s, uint u, uint mode, float4 c, uint proj) {\n"
    "    const uint w = u < 4u ? fp_texctl.x : (u < 8u ? fp_texctl.y : (u < 12u ? fp_texctl.z : fp_texctl.w));\n"
    "    const uint b = (w >> ((u & 3u) * 8u)) & 0xFFu;\n"
    "    const float2 uv = proj != 0u ? c.xy / c.w : c.xy;\n"
    "    const float zr = saturate(proj != 0u ? c.z / c.w : c.z);   /* r is clamped to the depth range */\n"
    "    uint tw, th; t.GetDimensions(tw, th);\n"
    "    const float2 sz = float2(tw, th), p = uv * sz - 0.5, f = floor(p);\n"
    "    const uint pcf = (b >> 5) & 3u;\n"
    "    if (pcf == 1u) return (float4)rsx_zpcf(t, s, mode, b, zr, frac(p), uv);\n"
    "    const float r = rsx_zpcf(t, s, mode, b, zr, p - f, (f + 1.0) / sz);   /* exact */\n"
    "    if (pcf == 0u) return (float4)r;\n"
    "    return (float4)(abs(r - rsx_zpcf(t, s, mode, b, zr, frac(p), uv)) > 1.0 / 64.0 ? 1.0 : 0.0);\n"
    "}\n";

/* ---- Shadow filtering (rsx_fp_set_shadow_filter; the header has the rules) ----
 * rsx_ztexs replaces rsx_ztex at a depth unit the program samples once. Its
 * texels come in 2x2 blocks, each gathered at the block's own centre (i + 1) /
 * size as the exact footprint above (so the sampler's address mode applies),
 * each texel compared with its own reference, the blocks weighted per axis
 * (rsx_fp_shadow_weights is the CPU twin): with k = round(p), d = p - k,
 *   SOFT   texels k-1, k, k+1:  (1/2 - d)^2 / 2, 3/4 - d^2, (1/2 + d)^2 / 2
 *          = a tent of 1-texel radius integrated over each texel's square
 *          (bilinear PCF is the box of one texel over the same squares, so
 *          this is that box once more: the quadratic B-spline), 4 blocks;
 *   SOFTER texels k-2 .. k+2:   (1/2 - d)^2 / 8, (1 - d) / 4, 7/16 - d^2 / 4,
 *          (1 + d) / 4, (1/2 + d)^2 / 8 = a tent of 2-texel radius over the
 *          squares, 9 blocks;
 *   POISSON (with SOFTER, diagnostic) 12 bilinear PCF taps of a Poisson disc
 *          of 2-texel radius, rotated per pixel (interleaved gradient noise).
 * The edge of a step in the map ramps over 1 texel with the PS3's 2x2, 2 with
 * SOFT and 4 with SOFTER, monotonically (every weight >= 0). Receiver plane
 * (RSX_FP_SHADOW_PLANE[_LOWER], an A/B; without it pl = 0 and every texel is
 * compared with r, as the PS3's 2x2 does): the reference of the texel at
 * offset o (texels) from p is saturate(r + pl.o), pl = d r / d(texel) solved
 * from ddx / ddy of (p, r); a constant r (a receiver facing the light) is
 * pl = 0 whatever the derivatives; a degenerate or steeper plane than the
 * limit returns rsx_ztex (the PS3 kernel). */
static u32 s_fp_zfilt;                        /* RSX_FP_SHADOW_*: once, before the first decompile */
static double s_fp_zplane_max = RSX_FP_SHADOW_PLANE_MAX_DEFAULT;
static char s_fp_zsoft_hlsl[6144];            /* rsx_ztexs and its helpers for that setting (fp_zsoft_build) */
/* rsx_zblk's plane term (its %s): two-sided, or (RSX_FP_SHADOW_PLANE_LOWER) only toward lit */
static const char s_fp_zsoft_term2[] = "pl.x * ox + pl.y * oy";
static const char s_fp_zsoft_term1[] = "min(pl.x * ox + pl.y * oy, 0.0)";
static const char s_fp_zsoft_common_hlsl[] =
    "float4 rsx_zcmp4(Texture2D t, SamplerState s, uint mode, uint f, float2 i, float2 sz, float4 zr) {\n"
    "    const float2 g = (i + 1.0) / sz;   /* the texels i .. i + 1, gathered at their centre */\n"
    "    float4 d;\n"
    "    if (mode == 1u)\n"
    "        d = (round(t.GatherAlpha(s, g) * 255.0) * 65536.0 + round(t.GatherRed(s, g) * 255.0) * 256.0 +\n"
    "             round(t.GatherGreen(s, g) * 255.0)) / 16777215.0;\n"
    "    else\n"
    "        d = t.GatherRed(s, g);\n"
    "    const bool4 lt = d < zr, eq = d == zr;\n"
    "    return (float4)(f == 1u ? lt : f == 2u ? eq : f == 3u ? (lt || eq) : f == 4u ? !(lt || eq) :\n"
    "                    f == 5u ? !eq : f == 6u ? !lt : (bool4)true);\n"
    "}\n"
    "float rsx_zblk(Texture2D t, SamplerState s, uint mode, uint f, float2 i, float2 sz, float2 p, float zr,\n"
    "               float2 pl, float2 wx, float2 wy) {   /* wx: columns i.x, i.x + 1; wy: rows i.y, i.y + 1 */\n"
    "    const float4 ox = i.x + float4(0.0, 1.0, 1.0, 0.0) - p.x, oy = i.y + float4(1.0, 1.0, 0.0, 0.0) - p.y;\n"
    "    const float4 r = rsx_zcmp4(t, s, mode, f, i, sz, saturate(zr + %s));\n"
    "    return dot(r, float4(wx.x * wy.y, wx.y * wy.y, wx.y * wy.x, wx.x * wy.x));\n"
    "}\n"
    "float4 rsx_ztexs(Texture2D t, SamplerState s, uint u, uint mode, float4 c, uint proj, float2 sp) {\n"
    "    const uint w = u < 4u ? fp_texctl.x : (u < 8u ? fp_texctl.y : (u < 12u ? fp_texctl.z : fp_texctl.w));\n"
    "    const uint b = (w >> ((u & 3u) * 8u)) & 0xFFu;\n"
    "    const float2 uv = proj != 0u ? c.xy / c.w : c.xy;\n"
    "    const float zr = saturate(proj != 0u ? c.z / c.w : c.z);\n"
    "    uint tw, th; t.GetDimensions(tw, th);\n"
    "    const float2 sz = float2(tw, th), p = uv * sz - 0.5;\n";
/* the receiver plane; one %s: the steepest trusted plane (depth per texel) */
static const char s_fp_zsoft_plane_hlsl[] =
    "    const float2 px = ddx(p), py = ddy(p);   /* receiver plane (Isidoro 2006): d r / d texel */\n"
    "    const float zx = ddx(zr), zy = ddy(zr), det = px.x * py.y - px.y * py.x;\n"
    "    const bool flat = zx == 0.0 && zy == 0.0;\n"
    "    const float2 pl = flat ? (float2)0.0 :\n"
    "                      float2(py.y * zx - px.y * zy, px.x * zy - py.x * zx) / (abs(det) > 1e-30 ? det : 1e-30);\n"
    "    const bool steep = !flat && !(abs(det) > 1e-30 && abs(pl.x) + abs(pl.y) <= %s);\n";
static const char s_fp_zsoft_noplane_hlsl[] =
    "    const float2 pl = (float2)0.0;\n"
    "    const bool steep = false;\n";
static const char s_fp_zsoft_guard_hlsl[] =
    "    if ((b & 7u) == 0u || (b & 8u) == 0u || (b & 0x60u) != 0u || steep) return rsx_ztex(t, s, u, mode, c, proj);\n"
    "    const uint f = b & 7u;\n"
    "    const float2 k = floor(p + 0.5), d = p - k, a = 0.5 - d, e = 0.5 + d;\n";
static const char s_fp_zsoft_soft_hlsl[] =
    "    const float2 w0 = a * a * 0.5, w1 = 0.75 - d * d, w2 = e * e * 0.5;   /* texels k - 1, k, k + 1 */\n"
    "    const float2 x0 = float2(w0.x, w1.x), x1 = float2(w2.x, 0.0), y0 = float2(w0.y, w1.y), y1 = float2(w2.y, 0.0);\n"
    "    float r = rsx_zblk(t, s, mode, f, k + float2(-1.0, -1.0), sz, p, zr, pl, x0, y0);\n"
    "    r += rsx_zblk(t, s, mode, f, k + float2( 1.0, -1.0), sz, p, zr, pl, x1, y0);\n"
    "    r += rsx_zblk(t, s, mode, f, k + float2(-1.0,  1.0), sz, p, zr, pl, x0, y1);\n"
    "    r += rsx_zblk(t, s, mode, f, k + float2( 1.0,  1.0), sz, p, zr, pl, x1, y1);\n"
    "    return (float4)(r >= 0.999999 ? 1.0 : (r <= 0.000001 ? 0.0 : r));   /* exact 0 / 1 as the PS3 kernel */\n"
    "}\n";
static const char s_fp_zsoft_softer_hlsl[] =
    "    const float2 wa = a * a * 0.125, wb = (1.0 - d) * 0.25, wc = 0.4375 - d * d * 0.25, wd = (1.0 + d) * 0.25,\n"
    "                 we = e * e * 0.125;   /* texels k - 2 .. k + 2 */\n"
    "    const float2 x0 = float2(wa.x, wb.x), x1 = float2(wc.x, wd.x), x2 = float2(we.x, 0.0);\n"
    "    const float2 y0 = float2(wa.y, wb.y), y1 = float2(wc.y, wd.y), y2 = float2(we.y, 0.0);\n"
    "    float r = rsx_zblk(t, s, mode, f, k + float2(-2.0, -2.0), sz, p, zr, pl, x0, y0);\n"
    "    r += rsx_zblk(t, s, mode, f, k + float2( 0.0, -2.0), sz, p, zr, pl, x1, y0);\n"
    "    r += rsx_zblk(t, s, mode, f, k + float2( 2.0, -2.0), sz, p, zr, pl, x2, y0);\n"
    "    r += rsx_zblk(t, s, mode, f, k + float2(-2.0,  0.0), sz, p, zr, pl, x0, y1);\n"
    "    r += rsx_zblk(t, s, mode, f, k + float2( 0.0,  0.0), sz, p, zr, pl, x1, y1);\n"
    "    r += rsx_zblk(t, s, mode, f, k + float2( 2.0,  0.0), sz, p, zr, pl, x2, y1);\n"
    "    r += rsx_zblk(t, s, mode, f, k + float2(-2.0,  2.0), sz, p, zr, pl, x0, y2);\n"
    "    r += rsx_zblk(t, s, mode, f, k + float2( 0.0,  2.0), sz, p, zr, pl, x1, y2);\n"
    "    r += rsx_zblk(t, s, mode, f, k + float2( 2.0,  2.0), sz, p, zr, pl, x2, y2);\n"
    "    return (float4)(r >= 0.999999 ? 1.0 : (r <= 0.000001 ? 0.0 : r));   /* exact 0 / 1 as the PS3 kernel */\n"
    "}\n";
static const char s_fp_zsoft_poisson_hlsl[] =
    "    static const float2 o[12] = { float2(-0.326212, -0.405810), float2(-0.840144, -0.073580),\n"
    "        float2(-0.695914, 0.457137), float2(-0.203345, 0.620716), float2(0.962340, -0.194983),\n"
    "        float2(0.473434, -0.480026), float2(0.519456, 0.767022), float2(0.185461, -0.893124),\n"
    "        float2(0.507431, 0.064425), float2(0.896420, 0.412458), float2(-0.321940, -0.932615),\n"
    "        float2(-0.791559, -0.597710) };\n"
    "    const float an = 6.2831853 * frac(52.9829189 * frac(dot(sp, float2(0.06711056, 0.00583715))));\n"
    "    const float cs = 2.0 * cos(an), sn = 2.0 * sin(an);\n"
    "    float r = 0.0;\n"
    "    [unroll] for (int j = 0; j < 12; j++) {\n"
    "        const float2 q = p + float2(cs * o[j].x - sn * o[j].y, sn * o[j].x + cs * o[j].y), fq = floor(q), tq = q - fq;\n"
    "        r += rsx_zblk(t, s, mode, f, fq, sz, p, zr, pl, float2(1.0 - tq.x, tq.x), float2(1.0 - tq.y, tq.y));\n"
    "    }\n"
    "    r /= 12.0;\n"
    "    return (float4)(r >= 0.999999 ? 1.0 : (r <= 0.000001 ? 0.0 : r));   /* exact 0 / 1 as the PS3 kernel */\n"
    "}\n";
static void fp_zsoft_put(size_t* o, const char* s)
{
    const size_t n = strlen(s);
    if (*o + n + 1 > sizeof s_fp_zsoft_hlsl) { s_fp_zsoft_hlsl[0] = 0; *o = sizeof s_fp_zsoft_hlsl; return; }
    memcpy(s_fp_zsoft_hlsl + *o, s, n + 1);
    *o += n;
}
/* rsx_ztexs for the current setting into s_fp_zsoft_hlsl ("" at PS3: no unit
 * gets it). */
static void fp_zsoft_build(void)
{
    const u32 k = s_fp_zfilt & RSX_FP_SHADOW_KERNEL;
    size_t o = 0;
    s_fp_zsoft_hlsl[0] = 0;
    if (k != RSX_FP_SHADOW_SOFT && k != RSX_FP_SHADOW_SOFTER) return;
    {   /* the common part, with the plane term (two-sided or lowering only) */
        char txt[sizeof s_fp_zsoft_common_hlsl + 64];
        snprintf(txt, sizeof txt, s_fp_zsoft_common_hlsl,
                 (s_fp_zfilt & RSX_FP_SHADOW_PLANE_LOWER) ? s_fp_zsoft_term1 : s_fp_zsoft_term2);
        fp_zsoft_put(&o, txt);
    }
    if (!(s_fp_zfilt & (RSX_FP_SHADOW_PLANE | RSX_FP_SHADOW_PLANE_LOWER))) fp_zsoft_put(&o, s_fp_zsoft_noplane_hlsl);
    else {
        char lim[48], txt[sizeof s_fp_zsoft_plane_hlsl + 48];
        snprintf(lim, sizeof lim, "%.9g", s_fp_zplane_max > 0.0 ? s_fp_zplane_max : 1e30);
        snprintf(txt, sizeof txt, s_fp_zsoft_plane_hlsl, lim);
        fp_zsoft_put(&o, txt);
    }
    fp_zsoft_put(&o, s_fp_zsoft_guard_hlsl);
    fp_zsoft_put(&o, k == RSX_FP_SHADOW_SOFT ? s_fp_zsoft_soft_hlsl :
                     (s_fp_zfilt & RSX_FP_SHADOW_POISSON) ? s_fp_zsoft_poisson_hlsl : s_fp_zsoft_softer_hlsl);
}
void rsx_fp_set_shadow_filter(u32 filter)
{
    s_fp_zfilt = filter & (RSX_FP_SHADOW_KERNEL | RSX_FP_SHADOW_POISSON | RSX_FP_SHADOW_PLANE |
                           RSX_FP_SHADOW_PLANE_LOWER);
    fp_zsoft_build();
}
u32 rsx_fp_shadow_filter(void) { return s_fp_zfilt; }
void rsx_fp_set_shadow_plane_max(double max_per_texel)
{
    s_fp_zplane_max = max_per_texel;
    fp_zsoft_build();
}
void rsx_fp_shadow_weights(u32 kernel, double d, double w[5])
{
    const double a = 0.5 - d, e = 0.5 + d;
    for (int i = 0; i < 5; i++) w[i] = 0.0;
    switch (kernel & RSX_FP_SHADOW_KERNEL) {
    case RSX_FP_SHADOW_SOFT:
        w[1] = a * a * 0.5; w[2] = 0.75 - d * d; w[3] = e * e * 0.5;
        break;
    case RSX_FP_SHADOW_SOFTER:
        w[0] = a * a * 0.125; w[1] = (1.0 - d) * 0.25; w[2] = 0.4375 - d * d * 0.25;
        w[3] = (1.0 + d) * 0.25; w[4] = e * e * 0.125;
        break;
    default:   /* the PS3's bilinear pair: floor(p) and floor(p) + 1 */
        w[2] = 1.0 - (d < 0.0 ? -d : d);
        if (d < 0.0) w[1] = -d; else w[3] = d;
        break;
    }
}

/* TEX_bx2 (FP_EXP_TEX) in a buffered program. fp_alpha.w carries, as raw
 * bits, one nibble per texture unit 0-7 (R,G,B,A = bits 0-3): the channels a
 * _bx2 sample of that unit expands -- the ones its crossbar reads from the
 * texture and that are not signed, and only for formats whose hardware has
 * the expansion (RPCS3 get_format_features: BIASED_RENORMALIZATION, i.e. not
 * the float formats or HILO_S8). A zero nibble (any backend that leaves
 * fp_alpha.w at 0, FP_BX2=0, or units 8-15) samples exactly as before.
 * When it applies, gamma is erased and expansion is a plain 2c - 1
 * (RPCS3 RSXFragmentTextureOps.glsl _enable_texture_expand). */
static const char s_fp_texproc_bx2_hlsl[] =
    "float4 rsx_texproc_bx2(float4 c, uint u) {\n"
    "    const uint m = u < 8u ? (asuint(fp_alpha.w) >> (u * 4u)) & 0xFu : 0u;\n"
    "    if (m == 0u) return rsx_texproc(c, u);\n"
    "    const bool4 bx = bool4((m & 1u) != 0u, (m & 2u) != 0u, (m & 4u) != 0u, (m & 8u) != 0u);\n"
    "    return bx ? c * 2.0 - 1.0 : c;\n"
    "}\n";

/* Pack/unpack (RPCS3 FragmentProgramDecompiler handle_sct_scb/handle_tex_srb,
 * after NV_fragment_program): a pack writes the 32-bit packed word, as float
 * bits, to every component (the write mask picks .x in practice); an unpack
 * reads .x's bits. PKB/UPB = 4 x unorm8 (x in the low byte), PK4/UP4 = 4 x
 * snorm8, PK2/UP2 = 2 x fp16, PK16/UP16 = 2 x unorm16, PKG = linear->sRGB
 * then PKB, UPG = UPB then sRGB->linear (all four channels, as RPCS3).
 * inFamous 2's G-buffer materials end on PKG R0.x, H4 ; UPB H0.xyz, R0 -- its
 * albedo leaves through these two. Unhandled, h0 kept whatever it last held
 * (Cole's head: a mask texture's .y => solid green). One function per op,
 * declared only when the program uses it. */
enum { FP_PK_PKB = 1, FP_PK_UPB = 2, FP_PK_PKG = 4, FP_PK_UPG = 8, FP_PK_PK4 = 16,
       FP_PK_UP4 = 32, FP_PK_PK2 = 64, FP_PK_UP2 = 128, FP_PK_PK16 = 256, FP_PK_UP16 = 512,
       FP_PK_L2S = 1024, FP_PK_S2L = 2048 };
static const struct { u32 bit; const char* hlsl; } s_fp_pack_hlsl[] = {
    { FP_PK_L2S,
      "float4 rsx_l2s(float4 c) { return saturate(c < 0.0031308 ? c * 12.92 : 1.055 * pow(abs(c), 1.0 / 2.4) - 0.055); }\n" },
    { FP_PK_S2L,
      "float4 rsx_s2l(float4 c) { return c > 0.04045 ? pow((c + 0.055) / 1.055, 2.4) : c / 12.92; }\n" },
    { FP_PK_PKB,
      "float rsx_pkb(float4 v) { const uint4 b = (uint4)round(saturate(v) * 255.0);"
      " return asfloat(b.x | (b.y << 8) | (b.z << 16) | (b.w << 24)); }\n" },
    { FP_PK_UPB,
      "float4 rsx_upb(float v) { const uint u = asuint(v);"
      " return float4(u & 0xFFu, (u >> 8) & 0xFFu, (u >> 16) & 0xFFu, u >> 24) / 255.0; }\n" },
    { FP_PK_PKG, "float rsx_pkg(float4 v) { return rsx_pkb(rsx_l2s(v)); }\n" },
    { FP_PK_UPG, "float4 rsx_upg(float v) { return rsx_s2l(rsx_upb(v)); }\n" },
    { FP_PK_PK4,
      "float rsx_pk4(float4 v) { const uint4 b = asuint((int4)round(clamp(v, -1.0, 1.0) * 127.0)) & 0xFFu;"
      " return asfloat(b.x | (b.y << 8) | (b.z << 16) | (b.w << 24)); }\n" },
    { FP_PK_UP4,
      "float4 rsx_up4(float v) { const uint u = asuint(v);"
      " return max((float4)(asint(uint4(u << 24, u << 16, u << 8, u)) >> 24) / 127.0, -1.0); }\n" },
    { FP_PK_PK2, "float rsx_pk2(float4 v) { return asfloat(f32tof16(v.x) | (f32tof16(v.y) << 16)); }\n" },
    { FP_PK_UP2,
      "float4 rsx_up2(float v) { const uint u = asuint(v);"
      " return float4(f16tof32(u), f16tof32(u >> 16), f16tof32(u), f16tof32(u >> 16)); }\n" },
    { FP_PK_PK16,
      "float rsx_pk16(float4 v) { const uint2 s = (uint2)round(saturate(v.xy) * 65535.0);"
      " return asfloat(s.x | (s.y << 16)); }\n" },
    { FP_PK_UP16,
      "float4 rsx_up16(float v) { const uint u = asuint(v);"
      " return float4(u & 0xFFFFu, u >> 16, u & 0xFFFFu, u >> 16) / 65535.0; }\n" },
};

u32 rsx_fp_bx2_channel_mask(u32 format, u32 remap, u32 filter)
{
    switch (format & ~0x60u) {   /* CELL_GCM_TEXTURE_LN / _UN */
    case 0x81: case 0x82: case 0x83: case 0x84: case 0x85: case 0x86: case 0x87: case 0x88:
    case 0x8B: case 0x8D: case 0x8E: case 0x8F:
    case 0x90: case 0x91: case 0x92: case 0x93: case 0x94: case 0x95:
    case 0x97: case 0x98: case 0x9D: case 0x9E:
        break;                   /* RSX_FORMAT_FEATURE_BIASED_NORMALIZATION */
    default:
        return 0;                /* float formats, HILO_S8, unknown */
    }
    u32 c1 = remap & 0xFFFFu;
    if (!c1) c1 = 0xAAE4u;
    u32 live = 0;                /* R,G,B,A; remap ops are listed A,R,G,B */
    for (u32 i = 0; i < 4u; i++)
        if (((c1 >> (8u + i * 2u)) & 3u) >= 2u) live |= (i == 0u) ? 8u : (1u << (i - 1u));
    const u32 sa = (filter >> 28) & 0xFu;                 /* A,R,G,B */
    const u32 sg = ((sa >> 1) & 1u) | (((sa >> 2) & 1u) << 1) | (((sa >> 3) & 1u) << 2) |
                   ((sa & 1u) << 3);
    return live & ~sg & 0xFu;
}

/* FP_PACK=0: leave the pack/unpack ops unhandled again (the old output). */
static int fp_pack_enabled(void)
{
    static int en = -1;
    if (en < 0) { const char* e = getenv("FP_PACK"); en = (e && *e == '0') ? 0 : 1; }
    return en;
}

static int rsx_fp_decompile_internal(
    const u8* ucode, u32 max_bytes, u32 ctrl, u32 tex_cube_mask,
    int buffered, char* out, u32 out_size, u32* out_constant_count)
{
    if (!ucode || !out || out_size == 0) return -1;

    u32 buffered_constant_count = 0;
    if (buffered) {
        rsx_fp_constant_block constants;
        const int result =
            rsx_fp_collect_constants(ucode, max_bytes, &constants);
        if (result < 0)
            return -1;
        buffered_constant_count = constants.count;
    }
    if (out_constant_count)
        *out_constant_count = buffered_constant_count;

    /* The BODY is emitted first and the preamble is inserted in front of it
     * afterwards. main's signature names the return type, and the return type
     * is a struct as soon as the program turns out to write a second colour
     * export -- which is only known once every instruction has been decoded.
     * Emitting the preamble here would mean guessing it. */
    Out o = { out, out_size, 0, 1 };
    out[0] = '\0';
    out_puts(&o,
        "    float4 r[48]; float4 h[48];\n"
        /* Fully initialise both register files: RSX programs routinely read a
         * register lane before writing it (the hardware reads undefined), but
         * HLSL rejects use-before-init (error X4000). Zero everything. */
        "    [unroll] for (int _i = 0; _i < 48; _i++) { r[_i] = (float4)0; h[_i] = (float4)0; }\n"
        /* Condition-code registers for exec_if predication / set_cond. Reset
         * to 0 (NV40 CC power-up state). Dead in non-predicated programs. */
        "    float4 cc0 = (float4)0; float4 cc1 = (float4)0;\n");

    /* Which colour export each register file received a write to, indexed
     * [half][target]. The whole file is tracked, not just target 0, because
     * the highest one written decides how many SV_TARGETs come out. */
    int wrote[2][FP_MAX_COLOR_TARGETS];
    /* Order of the last write to each 32-bit lane of the export registers,
     * per file (0 = never). h(2n)/h(2n+1) share storage with r(n): r(n).x is
     * h(2n).xy, .y h(2n).zw, .z h(2n+1).xy, .w h(2n+1).zw -- and each export
     * pair aliases (h0/r0, h4/r2, h6/r3, h8/r4), so per lane whichever file
     * wrote LAST holds the exported bits (the gather at the end). Per lane,
     * not per register: compilers interleave e.g. MOVH H0 with an R0.w
     * set_cond temp, which leaves H0 intact on hardware. */
    int lane_w[2][FP_MAX_COLOR_TARGETS][4];
    int wseq = 0;
    memset(lane_w, 0, sizeof lane_w);
    memset(wrote, 0, sizeof wrote);
    int count = 0;
    u32 off = 0;
    u32 constant_slot = 0;
    u32 pack_used = 0;      /* FP_PK_* helpers the body calls */
    int bx2_used = 0;       /* a buffered TEX_bx2 calls rsx_texproc_bx2 */
    int ztex_used = 0;      /* a DEPTH unit's sample calls rsx_ztex       */
    int ztexs_used = 0;     /* ... rsx_ztexs (rsx_fp_set_shadow_filter)   */
    /* Units whose depth samples may take the soft kernel: sampled once in the
     * program. None at the PS3 setting (the default): the HLSL as before. */
    const u32 zsoft_units = (buffered && s_fp_zsoft_hlsl[0] && s_fp_tex_modes)
                          ? ~rsx_fp_multi_fetch_units(ucode, max_bytes) & 0xFFFFu : 0u;
    int texsx_used = 0;     /* a SIGNED unit's sample calls rsx_texsx     */
    int unn_used = 0;       /* a UN unit's coordinate goes through rsx_unn */
    FpSem sem;              /* the hardware-semantics switches (see FpSem) */
    fp_sem_read(&sem);
    u32 sem_used = 0;       /* FP_HLP_* helpers the body calls */

    /* Open IFE/LOOP/REP blocks: the byte offset each one's else branch starts
     * at (0 = none) and where it ends. See the branch case below. */
    enum { FP_MAX_BLOCKS = 32 };
    u32 blk_else[FP_MAX_BLOCKS], blk_end[FP_MAX_BLOCKS];
    int blk_loop[FP_MAX_BLOCKS];
    int n_blk = 0, n_loop = 0, loops_open = 0;

    while (off + 16 <= max_bytes) {
        /* Close blocks ending here, innermost first, then open an else. Ends
         * before elses, as RPCS3's FragmentProgramDecompiler::Decompile does. */
        while (n_blk > 0 && blk_end[n_blk - 1] == off) {
            out_puts(&o, "    }\n");
            loops_open -= blk_loop[--n_blk];
        }
        if (n_blk > 0 && blk_else[n_blk - 1] == off) {
            out_puts(&o, "    } else {\n");
            blk_else[n_blk - 1] = 0;
        }
        u32 w0 = rsx_fp_read_word(ucode + off + 0);
        u32 w1 = rsx_fp_read_word(ucode + off + 4);
        u32 w2 = rsx_fp_read_word(ucode + off + 8);
        u32 w3 = rsx_fp_read_word(ucode + off + 12);
        off += 16;
        count++;

        u32 opcode    = (w0 & FP_OPCODE_MASK) >> FP_OPCODE_SHIFT;
        u32 input_src = (w0 & FP_INPUT_SRC_MASK) >> FP_INPUT_SRC_SHIFT;
        u32 tex_unit  = (w0 & FP_TEX_UNIT_MASK) >> FP_TEX_UNIT_SHIFT;
        int is_branch = (w2 & FP_BRANCH) ? 1 : 0;
        const int exp_tex = (w0 & FP_EXP_TEX) ? 1 : 0;   /* TEX_bx2 */
        /* rsx_fp_set_tex_modes: how this unit is sampled (buffered only) */
        const u32 tex_mode = buffered ? (s_fp_tex_modes >> (tex_unit * 2u)) & 3u : 0u;
        /* the soft shadow kernel: a unit sampled once, outside flow control
         * (the receiver-plane A/B takes screen-space derivatives) */
        const int zsoft = (int)((zsoft_units >> tex_unit) & 1u) && n_blk == 0;
        int zk = 0;

        /* Execution condition (exec_if) + condition-code write (set_cond).
         * Faithful to RPCS3 FragmentProgramDecompiler {GetRawCond, AddCodeCond,
         * SetDst}: all-set == unconditional, none-set == never, otherwise a
         * per-component select of the result vs the destination, gated by a
         * sign test of the cond-swizzled CC register. */
        int exec_lt   = (w1 & FP_EXEC_IF_LT) ? 1 : 0;
        int exec_eq   = (w1 & FP_EXEC_IF_EQ) ? 1 : 0;
        int exec_gr   = (w1 & FP_EXEC_IF_GR) ? 1 : 0;
        int is_uncond = (exec_lt && exec_eq && exec_gr);
        int is_never  = (!exec_lt && !exec_eq && !exec_gr);
        int set_cond  = (w0 & FP_COND_WRITE) ? 1 : 0;
        u32 cc_read   = (w1 & FP_COND_REG)     ? 1u : 0u;
        u32 cc_write  = (w1 & FP_COND_MOD_REG) ? 1u : 0u;
        static const char comp_c[4] = {'x','y','z','w'};
        char cswz[5];
        for (int ci = 0; ci < 4; ci++)
            cswz[ci] = comp_c[(w1 >> (FP_COND_SWZ_SHIFT + 2 * ci)) & 3];
        cswz[4] = '\0';
        /* HLSL comparison operator for the exec_if sign mask (matches the
         * oracle's SGE/SLE/SNE/SGT/SLT/SEQ selection in GetRawCond). */
        const char* cmp_op = "==";
        if      (exec_gr && exec_eq) cmp_op = ">=";
        else if (exec_lt && exec_eq) cmp_op = "<=";
        else if (exec_gr && exec_lt) cmp_op = "!=";
        else if (exec_gr)            cmp_op = ">";
        else if (exec_lt)            cmp_op = "<";
        else                         cmp_op = "==";  /* exec_eq only */

        Src s0, s1, s2;
        decode_src(w1, w1 & FP_SRC0_ABS, &s0);
        decode_src(w2, w2 & FP_SRC1_ABS, &s1);
        decode_src(w3, w3 & FP_SRC2_ABS, &s2);
        /* (a branch's DWORD2/3 hold loop counters and addresses instead:
         * the god-ray LOOP's increment would read as an fp16 modifier) */
        if (!is_branch) {
            s0.prec = (w2 >> FP_SRC_PREC_SHIFT) & 7u;
            s1.prec = (w2 >> (FP_SRC_PREC_SHIFT + 3)) & 7u;
            s2.prec = (w2 >> (FP_SRC_PREC_SHIFT + 6)) & 7u;
        }
        const int persp = (!is_branch && (w3 & FP_SRC2_PERSP)) ? 1 : 0;

        /* Inline constant: any CONST source pulls the next 16 bytes as a
         * float4 literal and advances past it. */
        float k[4] = {0,0,0,0};
        int has_k = 0;
        if (s0.type == FP_REG_TYPE_CONST || s1.type == FP_REG_TYPE_CONST ||
            s2.type == FP_REG_TYPE_CONST) {
            if (off + 16 <= max_bytes) {
                for (int i = 0; i < 4; i++) {
                    u32 cw = rsx_fp_sanitize_constant_word(
                        rsx_fp_read_word(ucode + off + i * 4));
                    memcpy(&k[i], &cw, 4);
                }
                off += 16;
            }
            has_k = 1;
        }

        char a[200], b[200], c[200];
        emit_src(
            &s0, input_src, persp, &sem, &sem_used, k, has_k, buffered, constant_slot,
            a, sizeof(a));
        /* a UN unit's texture coordinate (rsx_fp_set_tex_unnorm): to [0,1] */
        if (buffered && ((s_fp_tex_unnorm >> tex_unit) & 1u) && !((tex_cube_mask >> tex_unit) & 1u) &&
            (opcode == OP_TEX || opcode == OP_TXP || opcode == OP_TXB || opcode == OP_TXL)) {
            char ua[sizeof a];
            if (snprintf(ua, sizeof ua, tex_cube_mask ? "rsx_unn(%s, rsx_tex%u)" : "rsx_unn(%s, rsx_tex[%u])",
                         a, tex_unit) < (int)sizeof ua) {
                memcpy(a, ua, sizeof a);
                unn_used = 1;
            }
        }
        emit_src(
            &s1, input_src, persp, &sem, &sem_used, k, has_k, buffered, constant_slot,
            b, sizeof(b));
        emit_src(
            &s2, input_src, persp, &sem, &sem_used, k, has_k, buffered, constant_slot,
            c, sizeof(c));
        if (has_k)
            constant_slot++;

        /* Flow control: SRC1.branch set, and OPDEST's opcode field selects
         * BRK/CAL/IFE/LOOP/REP/RET (RPCS3 RSXFragmentProgram.h, 0x40..0x45).
         * IFE carries the else and end addresses in SRC1/SRC2 [0:30] as word
         * offsets; LOOP/REP carry end/init/increment counters in SRC1 [2:9],
         * [10:17], [19:26] and the end address in SRC2. The condition is the
         * exec_if test on the first component of the condition swizzle.
         * Skipping these ran both sides of every if/else: Crazy Taxi's uber
         * material shader then overwrote its lit colour with a COLOR0 the
         * vertex program never writes, and the whole city drew black. */
        if (is_branch) {
            char cond[64], line[160];
            if (is_uncond)
                snprintf(cond, sizeof cond, "true");
            else if (is_never)
                snprintf(cond, sizeof cond, "false");
            else
                snprintf(cond, sizeof cond, "cc%u.%c %s 0.0", cc_read, cswz[0], cmp_op);
            const u32 end_at = (w3 & 0x7FFFFFFFu) << 2;
            switch (opcode) {
            case 0x02: /* IFE */
            case 0x03: /* LOOP */
            case 0x04: /* REP */
                if (n_blk == FP_MAX_BLOCKS || end_at <= off) {
                    out_puts(&o, "    /* TODO: malformed flow-control op skipped */\n");
                    break;
                }
                if (opcode == 0x02) {
                    const u32 else_at = (w2 & 0x7FFFFFFFu) << 2;
                    blk_else[n_blk] = else_at != end_at ? else_at : 0;
                    blk_loop[n_blk] = 0;
                    snprintf(line, sizeof line, "    if (%s) {\n", cond);
                } else {
                    const u32 end_n = (w2 >> 2) & 0xFFu, init = (w2 >> 10) & 0xFFu;
                    const u32 inc = (w2 >> 19) & 0xFFu;
                    blk_else[n_blk] = 0;
                    blk_loop[n_blk] = 1;
                    snprintf(line, sizeof line,
                             "    if (%s) [loop] for (int _l%d = %u; _l%d < %u; _l%d += %u) {\n",
                             cond, n_loop, init, n_loop, end_n, n_loop, inc ? inc : 1u);
                    n_loop++;
                    loops_open++;
                }
                blk_end[n_blk++] = end_at;
                out_puts(&o, line);
                break;
            case 0x00: /* BRK */
                snprintf(line, sizeof line, "    if (%s) break;\n", cond);
                if (loops_open) out_puts(&o, line);
                break;
            default:   /* CAL / RET: no subroutine support yet */
                out_puts(&o, "    /* TODO: CAL/RET flow-control op skipped */\n");
                break;
            }
            if (w0 & FP_END) break;
            continue;
        }

        /* Build the RHS expression for this opcode. */
        char rhs[640];
        int handled = 1;
        switch (opcode) {
        case OP_NOP: rhs[0] = '\0'; handled = 0; break;
        case OP_MOV: snprintf(rhs, sizeof(rhs), "%s", a); break;
        case OP_MUL: snprintf(rhs, sizeof(rhs), "(%s) * (%s)", a, b); break;
        case OP_ADD: snprintf(rhs, sizeof(rhs), "(%s) + (%s)", a, b); break;
        case OP_MAD: snprintf(rhs, sizeof(rhs), "(%s) * (%s) + (%s)", a, b, c); break;
        case OP_DP3: snprintf(rhs, sizeof(rhs), "dot((%s).xyz, (%s).xyz)", a, b); break;
        case OP_DP4: snprintf(rhs, sizeof(rhs), "dot((%s), (%s))", a, b); break;
        case OP_MIN: snprintf(rhs, sizeof(rhs), "min((%s), (%s))", a, b); break;
        case OP_MAX: snprintf(rhs, sizeof(rhs), "max((%s), (%s))", a, b); break;
        case OP_FRC: snprintf(rhs, sizeof(rhs), "frac(%s)", a); break;
        case OP_FLR: snprintf(rhs, sizeof(rhs), "floor(%s)", a); break;
        case OP_RCP: snprintf(rhs, sizeof(rhs), "(1.0 / (%s).x)", a); break;
        /* Real RSX RSQ ignores the input's sign — 1/sqrt(|x|), not 1/sqrt(x)
         * (oracle: RPCS3 FragmentProgramDecompiler.cpp, "RSQ ignores the sign
         * of the inputs (Metro Last Light, GTA4)"). The strict form NaN'd the
         * normal-map Z-reconstruction (1-x²-y² measurably negative for most
         * pixels, median -0.0078) and poisoned the whole lighting chain — the
         * s25-s27 black/blue character class (scratch/s26_fp_bisect.md s27
         * part 4; two independent shader pairs confirmed). */
        case OP_RSQ: snprintf(rhs, sizeof(rhs), "rsqrt(abs((%s).x))", a); break;
        case OP_EX2: snprintf(rhs, sizeof(rhs), "exp2((%s).x)", a); break;
        case OP_LG2: snprintf(rhs, sizeof(rhs), "log2((%s).x)", a); break;
        case OP_COS: snprintf(rhs, sizeof(rhs), "cos((%s).x)", a); break;
        case OP_SIN: snprintf(rhs, sizeof(rhs), "sin((%s).x)", a); break;
        case OP_POW: snprintf(rhs, sizeof(rhs), "pow((%s).x, (%s).x)", a, b); break;
        case OP_DIV: snprintf(rhs, sizeof(rhs), "(%s) / (%s).x", a, b); break;
        /* Real RSX DIVSQ shares RSQ's sign-ignoring sqrt on the denominator
         * (oracle: RPCS3 FragmentProgramDecompiler.cpp's _builtin_sqrt macro,
         * reused by _builtin_divsq) AND forces the result to exactly 0,
         * component-wise, wherever the NUMERATOR component is 0 -- even if
         * the denominator is also 0 (oracle: same file, "DIVSQ is not
         * compliant. Result is 0 if numerator is 0 regardless of
         * denominator", FragmentProgramDecompiler.cpp:1076). Using a true
         * per-component select (HLSL vector `?:`, not lerp/mix) avoids NaN
         * contamination from the 0/0 branch, matching the oracle's own note
         * on why it can't use a blend here. */
        case OP_DIVSQ:
            snprintf(rhs, sizeof(rhs),
                     "(abs(%s) > 0.0 ? (%s) / sqrt(abs((%s).x)) : (float4)0.0)",
                     a, a, b);
            break;
        case OP_DP2: snprintf(rhs, sizeof(rhs), "dot((%s).xy, (%s).xy)", a, b); break;
        case OP_NRM: snprintf(rhs, sizeof(rhs), "float4(normalize((%s).xyz), 1.0)", a); break;
        case OP_LRP: snprintf(rhs, sizeof(rhs), "lerp((%s), (%s), (%s))", c, b, a); break;
        /* Lighting coefficients: (1, y, y > 0 ? 2^w : 0, 1) (RPCS3
         * FragmentProgramDecompiler, RSX_FP_OPCODE_LIF). */
        case OP_LIF:
            snprintf(rhs, sizeof(rhs),
                     "float4(1.0, (%s).y, (%s).y > 0.0 ? exp2((%s).w) : 0.0, 1.0)", a, a, a);
            break;
        /* Texture/branch fences: ordering hints with no result -- no-op. */
        case OP_FENCT: case OP_FENCB: rhs[0] = '\0'; handled = 0; break;
        case OP_SLT: snprintf(rhs, sizeof(rhs), "(float4)((%s) <  (%s))", a, b); break;
        case OP_SGE: snprintf(rhs, sizeof(rhs), "(float4)((%s) >= (%s))", a, b); break;
        case OP_SLE: snprintf(rhs, sizeof(rhs), "(float4)((%s) <= (%s))", a, b); break;
        case OP_SGT: snprintf(rhs, sizeof(rhs), "(float4)((%s) >  (%s))", a, b); break;
        case OP_SNE: snprintf(rhs, sizeof(rhs), "(float4)((%s) != (%s))", a, b); break;
        case OP_SEQ: snprintf(rhs, sizeof(rhs), "(float4)((%s) == (%s))", a, b); break;
        case OP_TEX:
            if ((tex_mode == RSX_FP_TEX_DEPTH_PACKED || tex_mode == RSX_FP_TEX_DEPTH) &&
                (zk = emit_ztex(rhs, sizeof(rhs), tex_unit, tex_cube_mask, tex_mode, a, 0, zsoft)) != 0) {
                ztex_used = 1; ztexs_used |= zk == 2;
                break;
            }
            if ((tex_cube_mask >> tex_unit) & 1u)
                /* Cubemap: sample with the full 3-component direction vector. */
                snprintf(rhs, sizeof(rhs),
                         "rsx_tex%u.Sample(rsx_samp[%u], (%s).xyz)", tex_unit, tex_unit, a);
            else if (tex_cube_mask)
                snprintf(rhs, sizeof(rhs),
                         "rsx_tex%u.Sample(rsx_samp[%u], (%s).xy)", tex_unit, tex_unit, a);
            else
                snprintf(rhs, sizeof(rhs),
                         "rsx_tex[%u].Sample(rsx_samp[%u], (%s).xy)", tex_unit, tex_unit, a);
            if (buffered) texsx_used |= wrap_texproc_mode(rhs, sizeof(rhs), tex_unit, exp_tex, tex_mode);
            break;
        case OP_TXP:
            if ((tex_mode == RSX_FP_TEX_DEPTH_PACKED || tex_mode == RSX_FP_TEX_DEPTH) &&
                (zk = emit_ztex(rhs, sizeof(rhs), tex_unit, tex_cube_mask, tex_mode, a, 1, zsoft)) != 0) {
                ztex_used = 1; ztexs_used |= zk == 2;
                break;
            }
            if ((tex_cube_mask >> tex_unit) & 1u)
                /* Projective divide is meaningless for a cube lookup; sample
                 * the direction directly. */
                snprintf(rhs, sizeof(rhs),
                         "rsx_tex%u.Sample(rsx_samp[%u], (%s).xyz)", tex_unit, tex_unit, a);
            else if (tex_cube_mask)
                snprintf(rhs, sizeof(rhs),
                         "rsx_tex%u.Sample(rsx_samp[%u], (%s).xy / (%s).w)",
                         tex_unit, tex_unit, a, a);
            else
                snprintf(rhs, sizeof(rhs),
                         "rsx_tex[%u].Sample(rsx_samp[%u], (%s).xy / (%s).w)",
                         tex_unit, tex_unit, a, a);
            if (buffered) texsx_used |= wrap_texproc_mode(rhs, sizeof(rhs), tex_unit, exp_tex, tex_mode);
            break;
        case OP_TXB: case OP_TXL: {
            /* Biased / explicit-LOD sample; bias or LOD is src1.x (RPCS3
             * TEXTURE_SAMPLE2D_BIAS / _LOD). GH3's fret buttons and fret lines
             * are TXB: unhandled, they sampled nothing and output alpha 0.
             * (A depth unit has one level: the bias / LOD changes nothing.) */
            if ((tex_mode == RSX_FP_TEX_DEPTH_PACKED || tex_mode == RSX_FP_TEX_DEPTH) &&
                (zk = emit_ztex(rhs, sizeof(rhs), tex_unit, tex_cube_mask, tex_mode, a, 0, zsoft)) != 0) {
                ztex_used = 1; ztexs_used |= zk == 2;
                break;
            }
            const int cube = (tex_cube_mask >> tex_unit) & 1u;
            char tn[32];
            snprintf(tn, sizeof(tn), tex_cube_mask ? "rsx_tex%u" : "rsx_tex[%u]", tex_unit);
            snprintf(rhs, sizeof(rhs), "%s.%s(rsx_samp[%u], (%s).%s, (%s).x)", tn,
                     opcode == OP_TXB ? "SampleBias" : "SampleLevel", tex_unit, a,
                     cube ? "xyz" : "xy", b);
            if (buffered) texsx_used |= wrap_texproc_mode(rhs, sizeof(rhs), tex_unit, exp_tex, tex_mode);
            break;
        }
        case OP_KIL:
            /* Fragment kill. Predicated by the same exec_if condition as any
             * other instruction (RPCS3 FragmentProgramDecompiler case
             * RSX_FP_OPCODE_KIL: AddFlowOp("discard") under GetCond());
             * unconditional encodings discard outright. Dropping this (the
             * old TODO) rendered every alpha-cutout material as a solid
             * quad. */
            if (is_never) {
                rhs[0] = '\0';
            } else if (is_uncond) {
                out_puts(&o, "    discard;\n");
            } else {
                char kil[128];
                snprintf(kil, sizeof(kil),
                         "    if (any(cc%u.%s %s (float4)0)) discard;\n",
                         cc_read, cswz, cmp_op);
                out_puts(&o, kil);
            }
            handled = 0;   /* no destination write */
            break;
        /* Screen-space derivatives (RPCS3 DFDX/DFDY). */
        case OP_DDX: snprintf(rhs, sizeof(rhs), "ddx(%s)", a); break;
        case OP_DDY: snprintf(rhs, sizeof(rhs), "ddy(%s)", a); break;
        /* Pack: the packed word to every component; unpack: from .x (see
         * s_fp_pack_hlsl). */
        case OP_PK4UB: case OP_PKG: case OP_PK4B: case OP_PK2H: case OP_PK2US:
        case OP_UP4UB: case OP_UPG: case OP_UP4B: case OP_UP2H: case OP_UP2US: {
            if (!fp_pack_enabled()) {
                out_puts(&o, "    /* TODO: unhandled FP opcode ");
                out_puts(&o, rsx_fp_opcode_name(opcode));
                out_puts(&o, " (FP_PACK=0) */\n");
                handled = 0;
                break;
            }
            const char* fn = "";
            u32 need = 0;
            int unpack = 0;
            switch (opcode) {
            case OP_PK4UB: fn = "rsx_pkb";  need = FP_PK_PKB; break;
            case OP_PKG:   fn = "rsx_pkg";  need = FP_PK_PKG | FP_PK_PKB | FP_PK_L2S; break;
            case OP_PK4B:  fn = "rsx_pk4";  need = FP_PK_PK4; break;
            case OP_PK2H:  fn = "rsx_pk2";  need = FP_PK_PK2; break;
            case OP_PK2US: fn = "rsx_pk16"; need = FP_PK_PK16; break;
            case OP_UP4UB: fn = "rsx_upb";  need = FP_PK_UPB; unpack = 1; break;
            case OP_UPG:   fn = "rsx_upg";  need = FP_PK_UPG | FP_PK_UPB | FP_PK_S2L; unpack = 1; break;
            case OP_UP4B:  fn = "rsx_up4";  need = FP_PK_UP4; unpack = 1; break;
            case OP_UP2H:  fn = "rsx_up2";  need = FP_PK_UP2; unpack = 1; break;
            default:       fn = "rsx_up16"; need = FP_PK_UP16; unpack = 1; break;
            }
            pack_used |= need;
            snprintf(rhs, sizeof(rhs), unpack ? "%s((%s).x)" : "%s(%s)", fn, a);
            break;
        }
        default:
            out_puts(&o, "    /* TODO: unhandled FP opcode ");
            out_puts(&o, rsx_fp_opcode_name(opcode));
            out_puts(&o, " */\n");
            handled = 0;
            break;
        }
        if (buffered && exp_tex &&
            (opcode == OP_TEX || opcode == OP_TXP || opcode == OP_TXB || opcode == OP_TXL))
            bx2_used = 1;

        int has_dest = !(w0 & FP_OUT_NONE);
        if (handled && (has_dest || set_cond)) {
            u32 dst_idx = (w0 & FP_OUT_REG_MASK) >> FP_OUT_REG_SHIFT;
            int dst_half = (w0 & FP_OUT_HALF) ? 1 : 0;
            const char* reg = dst_half ? "h" : "r";
            char m[5];
            dest_mask(w0, m);

            const char* sat = (w0 & FP_OUT_SAT) ? " _v = saturate(_v);" : "";
            /* NV40 per-instruction result-scale modifier (SRC1 word bits
             * 28-30): 1/2/3 = *2/*4/*8, 5/6/7 = /2//4//8; applied to the
             * result BEFORE saturate (RPCS3 FragmentProgramDecompiler.cpp
             * SetDst, RSXFragmentProgram.h SRC1.scale:3). Dropped entirely
             * until s32: draw 1625's two-tap box filter (÷2 on the final
             * ADD) summed unaveraged -- the flat 2x composite gain behind
             * the whiteout/overbright class (scratch/s32_gain_hunt.md). */
            u32 res_scale = (w2 >> 28) & 0x7u;
            static const char* scale_txt[8] = { "", " * 2.0", " * 4.0", " * 8.0",
                                                "", " / 2.0", " / 4.0", " / 8.0" };
            /* A pack writes 32 raw bits and an unpack reads them: no value
             * conversion applies to either (bits, not a number). */
            const int is_pack = opcode == OP_PK4UB || opcode == OP_PKG || opcode == OP_PK4B ||
                                opcode == OP_PK2H || opcode == OP_PK2US;
            /* Destination precision (FP_DSTPREC): after the scale, with or
             * before the _SAT clamp (they commute; both send NaN to 0). A
             * set-on result is exactly 0 or 1, inside every range: skipped
             * (94 of the title's 111 X-precision instructions are SLT). */
            const int is_set = (opcode >= OP_SLT && opcode <= OP_SEQ) || opcode == OP_STR || opcode == OP_SFL;
            const u32 dprec = (w0 >> FP_PREC_SHIFT) & 3u;
            const char* prec_txt = "";
            if (!is_pack && !is_set && dprec >= 2u && ((sem.dstprec >> dprec) & 1u)) {
                prec_txt = dprec == 2u ? " _v = rsx_fx12(_v);" : " _v = rsx_fx9(_v);";
                sem_used |= dprec == 2u ? FP_HLP_FX12 : FP_HLP_FX9;
            }
            /* What an H register stores (FP_HROUND): fp16. The condition code
             * is generated from that stored value: NV_fp 3.11.4.4 compares "each
             * component of the destination register enabled for writes" and
             * types it GenerateCC(DstT value). Without a destination (RC) it is
             * the result itself. */
            const int hstore = dst_half && has_dest && !is_pack && sem.hround;
            const char* sv = hstore ? "rsx_h16(_v)" : "_v";
            if (hstore) sem_used |= sem.hround >= 2 ? FP_HLP_H16INF : FP_HLP_H16;

            /* Broadcast the result to float4 first so the write-mask picks the
             * CORRESPONDING components: `dst.w = rhs` would HLSL-truncate a
             * vector rhs to its .x, but NV40 writes rhs.w to dst.w. Scalar
             * results (DPx/RCP/...) replicate, which is also the hardware
             * behavior. */
            if (has_dest && is_uncond && !set_cond) {
                /* Common unconditional path — kept byte-identical so the 39
                 * non-predicated programs in this capture emit unchanged. */
                char line[800];
                snprintf(line, sizeof(line),
                         "    { float4 _v = (float4)(%s)%s;%s%s %s[%u].%s = %s.%s; }\n",
                         rhs, scale_txt[res_scale], prec_txt, sat, reg, dst_idx, m, sv, m);
                out_puts(&o, line);
            } else if (sem.ccrule) {
                /* Predicated and/or CC-writing instruction, NV_fp 3.11.4.4: a
                 * component of the destination AND of the condition code
                 * changes only where the write mask and the condition test
                 * both pass; "FL" (exec_if none) changes neither. */
                char buf[1200];
                snprintf(buf, sizeof(buf),
                         "    { float4 _v = (float4)(%s)%s;%s%s\n",
                         rhs, scale_txt[res_scale], prec_txt, sat);
                out_puts(&o, buf);
                if (is_never) {
                    out_puts(&o, "      /* exec_if=none: write suppressed */\n");
                } else {
                    if (!is_uncond) {
                        snprintf(buf, sizeof(buf),
                                 "      bool4 _p = (cc%u).%s %s (float4)0.0;\n", cc_read, cswz, cmp_op);
                        out_puts(&o, buf);
                    }
                    if (has_dest) {
                        if (is_uncond)
                            snprintf(buf, sizeof(buf), "      %s[%u].%s = %s.%s;\n",
                                     reg, dst_idx, m, sv, m);
                        else
                            snprintf(buf, sizeof(buf), "      %s[%u].%s = _p.%s ? %s.%s : %s[%u].%s;\n",
                                     reg, dst_idx, m, m, sv, m, reg, dst_idx, m);
                        out_puts(&o, buf);
                    }
                    if (set_cond) {
                        if (is_uncond)
                            snprintf(buf, sizeof(buf), "      cc%u.%s = %s.%s;\n", cc_write, m, sv, m);
                        else
                            snprintf(buf, sizeof(buf), "      cc%u.%s = _p.%s ? %s.%s : cc%u.%s;\n",
                                     cc_write, m, m, sv, m, cc_write, m);
                        out_puts(&o, buf);
                    }
                }
                out_puts(&o, "    }\n");
            } else {
                /* FP_CCRULE=0: the previous emission. */
                char buf[1200];
                snprintf(buf, sizeof(buf),
                         "    { float4 _v = (float4)(%s)%s;%s%s\n",
                         rhs, scale_txt[res_scale], prec_txt, sat);
                out_puts(&o, buf);
                if (has_dest) {
                    if (is_uncond) {
                        snprintf(buf, sizeof(buf),
                                 "      %s[%u].%s = %s.%s;\n", reg, dst_idx, m, sv, m);
                    } else if (is_never) {
                        snprintf(buf, sizeof(buf),
                                 "      /* exec_if=none: write suppressed */\n");
                    } else {
                        /* Per-component select gated by the CC sign test.
                         * lerp(dst, _v, mask) == mask ? _v : dst since the
                         * mask is exactly 0.0/1.0 from the bool->float cast. */
                        snprintf(buf, sizeof(buf),
                                 "      float4 _p = (float4)((cc%u).%s %s (float4)0.0);\n"
                                 "      %s[%u].%s = lerp(%s[%u].%s, %s.%s, _p.%s);\n",
                                 cc_read, cswz, cmp_op,
                                 reg, dst_idx, m, reg, dst_idx, m, sv, m, m);
                    }
                    out_puts(&o, buf);
                }
                if (set_cond) {
                    /* CC receives the destination value (post-select), masked;
                     * for no-dest set_cond it receives the raw result. */
                    if (has_dest)
                        snprintf(buf, sizeof(buf),
                                 "      cc%u.%s = %s[%u].%s;\n", cc_write, m, reg, dst_idx, m);
                    else
                        snprintf(buf, sizeof(buf),
                                 "      cc%u.%s = _v.%s;\n", cc_write, m, m);
                    out_puts(&o, buf);
                }
                out_puts(&o, "    }\n");
            }

            if (has_dest) {
                const int target = fp_export_target(dst_idx, dst_half);
                if (target >= 0) wrote[dst_half][target] = 1;
                /* Lanes this write touches (a suppressed write touches none). */
                if (!is_never) {
                    int t2 = -1, hi_pair = 0;
                    if (!dst_half) t2 = fp_export_target(dst_idx, 0);
                    else if ((t2 = fp_export_target(dst_idx, 1)) < 0 && dst_idx > 0 &&
                             (t2 = fp_export_target(dst_idx - 1, 1)) >= 0)
                        hi_pair = 1;   /* h(2n+1): lanes z,w of r(n) */
                    if (t2 >= 0) {
                        ++wseq;
                        for (const char* c = m; *c; c++) {
                            int comp = *c == 'x' ? 0 : *c == 'y' ? 1 : *c == 'z' ? 2 : 3;
                            int lane = dst_half ? hi_pair * 2 + comp / 2 : comp;
                            lane_w[dst_half][t2][lane] = wseq;
                        }
                    }
                }
            }
        }

        if (w0 & FP_END) break;
    }
    /* A block whose end address is at or past END never saw it: close it. */
    while (n_blk-- > 0)
        out_puts(&o, "    }\n");

    /* Fragment color output register selection. The NV40 hardware picks the
     * output from the SHADER_CONTROL word's 32_BITS_EXPORTS bit, not from
     * whichever temp happened to be written: fp32-export programs output r0,
     * fp16-export programs (the default) output h0 (RPCS3
     * FragmentProgramDecompiler::BuildCode). Many real material/lighting
     * shaders accumulate into fp32 temps (r2/r3/r4) but write their FINAL
     * color to h0 — the old "wrote_r0 => return r0" heuristic returned a stale
     * intermediate, producing flat/constant surfaces. */
    int half_exports;
    if (ctrl == RSX_FP_CTRL_AUTO) {
        /* No control word (standalone tests): legacy heuristic. */
        half_exports = (wrote[0][0] || !wrote[1][0]) ? 0 : 1;
    } else {
        half_exports = (ctrl & FP_CTRL_32BIT_EXPORTS) ? 0 : 1;
    }
    const char* export_file = half_exports ? "h" : "r";
    /* SHADER_CONTROL depth export: the program's depth replaces the rasterised
     * one -- always fp32 r1.z whatever the colour export width, clamped to
     * [0,1] (RPCS3 GLFragmentProgram insertMainEnd; NV_fragment_program).
     * inFamous 2 downsamples its depth buffer this way (reads it as A8R8G8B8,
     * rebuilds the 24-bit value into r1.z, colour writes masked off). The
     * output becomes a struct even for one colour target. */
    const int zexp = (ctrl != RSX_FP_CTRL_AUTO) && (ctrl & FP_CTRL_DEPTH_EXPORT) != 0;

    /* How many colour targets the program feeds: one past the highest export
     * register of the selected file it wrote. A program that writes only the
     * first keeps the single-value return it has always had, byte for byte;
     * only a program that reaches the second, third or fourth grows a struct.
     * Writes to the OTHER file's export registers do not count -- r2/r3/r4 are
     * ordinary temps under 16-bit exports, and accumulating into them while
     * the colour goes to h0 is what most material shaders do. */
    u32 targets = 1;
    for (u32 t = FP_MAX_COLOR_TARGETS; t-- > 1; )
        if (wrote[half_exports][t]) { targets = t + 1; break; }
    /* Every bound target is written, from a zero export if the program never
     * wrote it (rsx_fp_set_min_targets). */
    if (ctrl != RSX_FP_CTRL_AUTO && targets < s_fp_min_targets)
        targets = s_fp_min_targets;

    /* The exported value of target t. RSX has one register file: h(2n).xy is
     * r(n).x's two halves (low half first), h(2n).zw r(n).y's, h(2n+1) r(n).z/w
     * (RPCS3 RegisterDependencyPass build_barrier16/32). A program whose last
     * write to the export pair went to the OTHER file -- an fp32 r2 under
     * 16-bit exports -- exports those bits reinterpreted. Ours keeps two
     * arrays, so convert here; an export never written in either file is 0. */
    char exp_expr[FP_MAX_COLOR_TARGETS][700];
    for (u32 t = 0; t < FP_MAX_COLOR_TARGETS; t++) {
        const u32 ri = fp_export_reg[0][t], hi = fp_export_reg[1][t];
        static const char cc[4] = { 'x', 'y', 'z', 'w' };
        char comp[4][160];
        int any_other = 0;
        for (int c = 0; c < 4; c++) {
            if (half_exports) {           /* h(2n).c <- lane c/2 of r(n) */
                int lane = c / 2;
                if (ctrl != RSX_FP_CTRL_AUTO && lane_w[0][t][lane] > lane_w[1][t][lane]) {
                    snprintf(comp[c], sizeof comp[c], "f16tof32(asuint(r[%u].%c)%s)",
                             ri, cc[lane], (c & 1) ? " >> 16" : "");
                    any_other = 1;
                } else
                    snprintf(comp[c], sizeof comp[c], "h[%u].%c", hi, cc[c]);
            } else {                      /* r(n).c <- lane c = h(2n + c/2).(2*(c&1)..+1) */
                if (ctrl != RSX_FP_CTRL_AUTO && lane_w[1][t][c] > lane_w[0][t][c]) {
                    u32 hreg = hi + (u32)(c / 2);
                    char a = (c & 1) ? 'z' : 'x', b = (c & 1) ? 'w' : 'y';
                    snprintf(comp[c], sizeof comp[c],
                             "asfloat(f32tof16(h[%u].%c) | (f32tof16(h[%u].%c) << 16))",
                             hreg, a, hreg, b);
                    any_other = 1;
                } else
                    snprintf(comp[c], sizeof comp[c], "r[%u].%c", ri, cc[c]);
            }
        }
        if (any_other)
            snprintf(exp_expr[t], sizeof exp_expr[t], "float4(%s, %s, %s, %s)",
                     comp[0], comp[1], comp[2], comp[3]);
        else
            snprintf(exp_expr[t], sizeof exp_expr[t], "%s[%u]",
                     export_file, fp_export_reg[half_exports][t]);
    }

    if (targets == 1 && !zexp) {
        char tail[1024];
        snprintf(tail, sizeof(tail),
                 "    float4 _o = %s;\n"
                 "    return (_o == _o) ? _o : (float4)0;\n}\n", exp_expr[0]);
        out_puts(&o, tail);
    } else {
        /* Multiple render targets. The NaN guard is per target: a poisoned
         * G-buffer plane is as fatal as a poisoned colour one, and the planes
         * are computed independently. */
        out_puts(&o, "    PSOutput _out;\n");
        for (u32 t = 0; t < targets; t++) {
            char line[1600];
            snprintf(line, sizeof(line),
                     "    float4 _o%u = %s;\n"
                     "    _out.t%u = (_o%u == _o%u) ? _o%u : (float4)0;\n",
                     t, exp_expr[t],
                     t, t, t, t);
            out_puts(&o, line);
        }
        if (zexp) out_puts(&o, "    _out.depth = saturate(r[1].z);\n");
        out_puts(&o, "    return _out;\n}\n");
    }

    /* Preamble: PSInput matches the backend's placeholder layout; temp/half
     * register files; texture+sampler banks for TEX. Built here, in front of
     * the body, now that the return type is known. */
    char preamble[16384];  /* 2048 until the pack helpers: a cube program was near it; 8192 until rsx_ztexs */
    Out p = { preamble, sizeof(preamble), 0, 1 };
    preamble[0] = '\0';
    out_puts(&p,
        "struct PSInput {\n"
        "    float4 position : SV_POSITION; float4 col0 : COLOR0; float4 col1 : COLOR1;\n"
        "    float4 fog : FOG;\n"
        "    float4 tc0:TEXCOORD0; float4 tc1:TEXCOORD1; float4 tc2:TEXCOORD2; float4 tc3:TEXCOORD3;\n"
        "    float4 tc4:TEXCOORD4; float4 tc5:TEXCOORD5; float4 tc6:TEXCOORD6; float4 tc7:TEXCOORD7;\n");
    /* TEX8/9 only when the body reads them: the VS always outputs them right
     * after TEXCOORD7, so either way PSInput is a prefix of the VS output. */
    if (strstr(out, "input.tc8") || strstr(out, "input.tc9"))
        out_puts(&p, "    float4 tc8:TEXCOORD8; float4 tc9:TEXCOORD9;\n");
    out_puts(&p,
        "    bool face : SV_IsFrontFace;\n"
        "};\n");
    /* Texture bank. With no cube units (the default) emit the exact legacy
     * array declaration so 2D-only programs are byte-identical. When any unit
     * is a cubemap, declare each unit individually at its t-register so the
     * cube units can be TextureCube while the rest stay Texture2D. */
    if (tex_cube_mask == 0) {
        out_puts(&p, "Texture2D    rsx_tex[16] : register(t0);\n");
    } else {
        char decl[64];
        for (u32 u = 0; u < 16; u++) {
            snprintf(decl, sizeof(decl), "%s rsx_tex%u : register(t%u);\n",
                     ((tex_cube_mask >> u) & 1u) ? "TextureCube" : "Texture2D  ", u, u);
            out_puts(&p, decl);
        }
    }
    out_puts(&p,
        "SamplerState rsx_samp[16] : register(s0);\n"
    );
    if (buffered) {
        char constants_decl[1536];
        snprintf(
            constants_decl, sizeof(constants_decl),
            "cbuffer PSConstants : register(b1) {\n"
            "    float4 fp_constants[%u];\n"
            "    float4 fp_alpha;\n"
            "    uint4 fp_texctl;\n"
            "%s"
            "};\n"
            "float4 rsx_texproc(float4 c, uint u) {\n"
            "    const uint w = u < 4u ? fp_texctl.x : (u < 8u ? fp_texctl.y : (u < 12u ? fp_texctl.z : fp_texctl.w));\n"
            "    const uint b = (w >> ((u & 3u) * 8u)) & 0xFFu;\n"
            "    if (b == 0u) return c;\n"
            "    const bool4 ex = bool4((b & 1u) != 0u, (b & 2u) != 0u, (b & 4u) != 0u, (b & 8u) != 0u);\n"
            "    c = ex ? c * 2.0 - 1.0 : c;\n"
            "    const bool4 ga = bool4((b & 16u) != 0u, (b & 32u) != 0u, (b & 64u) != 0u, (b & 128u) != 0u);\n"
            "    const float4 lin = c <= 0.04045 ? c / 12.92 : pow((max(c, 0.0) + 0.055) / 1.055, 2.4);\n"
            "    return ga ? lin : c;\n"
            "}\n",
            buffered_constant_count ? buffered_constant_count : 1u,
            strstr(out, "rsx_wpos") ? "    float4 fp_window;\n" : "");
        out_puts(&p, constants_decl);
        if (bx2_used) out_puts(&p, s_fp_texproc_bx2_hlsl);
        /* only when used: every other program's HLSL is byte-identical */
        if (texsx_used) out_puts(&p, s_fp_texsx_hlsl);
        if (ztex_used) out_puts(&p, s_fp_ztex_hlsl);
        if (ztexs_used) out_puts(&p, s_fp_zsoft_hlsl);   /* (calls rsx_ztex where it keeps the PS3 kernel) */
        if (unn_used) out_puts(&p, s_fp_unn_hlsl);
    }
    /* Only the pack helpers this program calls: every other program's HLSL
     * stays byte-identical (and keeps its shader-cache entry). */
    for (u32 i = 0; i < sizeof(s_fp_pack_hlsl) / sizeof(s_fp_pack_hlsl[0]); i++)
        if (pack_used & s_fp_pack_hlsl[i].bit) out_puts(&p, s_fp_pack_hlsl[i].hlsl);
    /* Likewise the precision helpers (FpSem); one rsx_h16, the exact one if
     * both were asked for. */
    if (sem_used & FP_HLP_H16INF) sem_used &= ~(u32)FP_HLP_H16;
    for (u32 i = 0; i < sizeof(s_fp_sem_hlsl) / sizeof(s_fp_sem_hlsl[0]); i++)
        if (sem_used & s_fp_sem_hlsl[i].bit) out_puts(&p, s_fp_sem_hlsl[i].hlsl);
    if (targets == 1 && !zexp) {
        out_puts(&p, "float4 main(PSInput input) : SV_TARGET {\n");
    } else {
        out_puts(&p, "struct PSOutput {\n");
        for (u32 t = 0; t < targets; t++) {
            char member[64];
            snprintf(member, sizeof(member),
                     "    float4 t%u : SV_TARGET%u;\n", t, t);
            out_puts(&p, member);
        }
        if (zexp) out_puts(&p, "    float depth : SV_Depth;\n");
        out_puts(&p, "};\n"
                     "PSOutput main(PSInput input) {\n");
    }
    /* 1/w of the fragment for SRC2.perspective_corr: D3D's SV_Position.w is
     * the clip w itself (NV's f[WPOS].w, GL's gl_FragCoord.w, is already 1/w).
     * glslang's HLSL front end (rsx_shader_msl.cpp, the Metal path) reads it
     * Vulkan-style, as 1/w, unless its DX position-w option is set. */
    if (sem_used & FP_HLP_IW)
        out_puts(&p, "    const float rsx_iw = 1.0 / input.position.w;\n");
    /* f[WPOS] (FP_WPOS): x, y in SHADER_WINDOW's convention from fp_window,
     * z, and w = 1/w (NV_fragment_program 3.11.1.1). */
    if (strstr(out, "rsx_wpos"))
        out_puts(&p, buffered
            ? "    const float4 rsx_wpos = float4(input.position.x + fp_window.x,"
              " input.position.y * fp_window.y + fp_window.z, input.position.z, 1.0 / input.position.w);\n"
            : "    const float4 rsx_wpos = float4(input.position.xyz, 1.0 / input.position.w);\n");

    if (!o.ok || !p.ok) return -1;
    if (o.len + p.len + 1 > out_size) return -1;
    memmove(out + p.len, out, o.len + 1);
    memcpy(out, preamble, p.len);
    return count;
}

int rsx_fp_decompile_ex(const u8* ucode, u32 max_bytes, u32 ctrl,
                        u32 tex_cube_mask, char* out, u32 out_size)
{
    return rsx_fp_decompile_internal(
        ucode, max_bytes, ctrl, tex_cube_mask, 0, out, out_size, NULL);
}

int rsx_fp_decompile_buffered_ex(
    const u8* ucode, u32 max_bytes, u32 ctrl, u32 tex_cube_mask,
    char* out, u32 out_size, u32* out_constant_count)
{
    return rsx_fp_decompile_internal(
        ucode, max_bytes, ctrl, tex_cube_mask, 1, out, out_size,
        out_constant_count);
}

static float fp_half_to_float(u16 h)
{
    const u32 sign = (u32)(h & 0x8000u) << 16;
    u32 exponent = (h >> 10) & 0x1Fu;
    u32 mantissa = h & 0x03FFu;
    u32 bits;
    if (exponent == 0) {
        if (mantissa == 0) {
            bits = sign;
        } else {
            exponent = 127u - 15u + 1u;
            while ((mantissa & 0x0400u) == 0) {
                mantissa <<= 1;
                exponent--;
            }
            mantissa &= 0x03FFu;
            bits = sign | (exponent << 23) | (mantissa << 13);
        }
    } else if (exponent == 0x1Fu) {
        bits = sign | 0x7F800000u | (mantissa << 13);
    } else {
        bits = sign | ((exponent + (127u - 15u)) << 23) | (mantissa << 13);
    }
    float value;
    memcpy(&value, &bits, sizeof(value));
    return value;
}

float rsx_fp_alpha_ref(u32 raw, u32 surface_color_format)
{
    /* CELL_GCM_SURFACE_* colour formats (cellGcmSys.h): 11 F_W16Z16Y16X16,
     * 12 F_W32Z32Y32X32, 13 F_X32; 14..16 are 8-bit X8B8G8R8/A8B8G8R8. This
     * used to test 14/15/16 for the float formats: FP16 targets decoded the
     * reference as 8-bit and A8B8G8R8 ones bit-cast it as a float (~0). */
    switch (surface_color_format & 0x1Fu) {
    case 11u:
        return fp_half_to_float((u16)(raw & 0xFFFFu));
    case 12u: case 13u: {
        float value;
        memcpy(&value, &raw, sizeof(value));
        return value;
    }
    default:
        return (float)(raw & 0xFFu) / 255.0f;
    }
}

/* The comparison the alpha test has to pass. The alpha it tests is colour
 * target 0's, which for a single-target program is the returned value itself
 * and for an MRT one is the returned struct's first member -- the NV40 alpha
 * test has one input however many targets the program feeds. `cmp` is the
 * CELL_GCM function minus 0x200, with NEVER (0) spelled out and ALWAYS (7)
 * already handled by the caller. */
static void fp_alpha_pass_expr(u32 cmp, const char* alpha, char* out, u32 out_size)
{
    static const char* op[8] = { NULL, "<", "==", "<=", ">", "!=", ">=", NULL };
    if (cmp == 0 || cmp >= 7 || !op[cmp])
        snprintf(out, out_size, "false");
    else
        snprintf(out, out_size, "%s.a %s _rsx_alpha_ref", alpha, op[cmp]);
}

/* Where that alpha lives, and what type the value being returned has. */
static int fp_returns_struct(const char* hlsl)
{
    return strstr(hlsl, "struct PSOutput") != NULL;
}

int rsx_fp_apply_alpha_test(char* hlsl, u32 out_size, u32 func, float ref)
{
    if (!hlsl || out_size == 0)
        return -1;

    const u32 cmp = func >= 0x0200u && func <= 0x0207u ? func - 0x0200u : 7u;
    if (cmp == 7u)
        return 0;

    char* marker = NULL;
    for (char* p = strstr(hlsl, "    return "); p;
         p = strstr(p + 1, "    return "))
        marker = p;
    if (!marker)
        return -1;
    char* expression = marker + strlen("    return ");
    char* terminator = strstr(expression, ";\n}\n");
    if (!terminator || terminator == expression ||
        (size_t)(terminator - expression) >= 96)
        return -1;
    char output[96];
    memcpy(output, expression, (size_t)(terminator - expression));
    output[terminator - expression] = '\0';

    const int mrt = fp_returns_struct(hlsl);
    char pass[96];
    fp_alpha_pass_expr(cmp, mrt ? "_rsx_out.t0" : "_rsx_out", pass, sizeof(pass));
    char suffix[512];
    const int n = snprintf(suffix, sizeof(suffix),
        "    %s _rsx_out = %s;\n"
        "    const float _rsx_alpha_ref = %.9g;\n"
        "    if (!(%s)) discard;\n"
        "    return _rsx_out;\n}\n",
        mrt ? "PSOutput" : "float4", output, (double)ref, pass);
    if (n < 0 || (u32)n >= sizeof(suffix))
        return -1;
    const size_t prefix = (size_t)(marker - hlsl);
    if (prefix + (size_t)n + 1 > out_size)
        return -1;
    memcpy(marker, suffix, (size_t)n + 1);
    return 1;
}

int rsx_fp_apply_alpha_test_buffered(
    char* hlsl, u32 out_size, u32 func)
{
    if (!hlsl || out_size == 0)
        return -1;

    const u32 cmp =
        func >= 0x0200u && func <= 0x0207u ? func - 0x0200u : 7u;
    if (cmp == 7u)
        return 0;

    char* marker = NULL;
    for (char* p = strstr(hlsl, "    return "); p;
         p = strstr(p + 1, "    return "))
        marker = p;
    if (!marker)
        return -1;
    char* expression = marker + strlen("    return ");
    char* terminator = strstr(expression, ";\n}\n");
    if (!terminator || terminator == expression ||
        (size_t)(terminator - expression) >= 96)
        return -1;
    char output[96];
    memcpy(output, expression, (size_t)(terminator - expression));
    output[terminator - expression] = '\0';

    const int mrt = fp_returns_struct(hlsl);
    char pass[96];
    fp_alpha_pass_expr(cmp, mrt ? "_rsx_out.t0" : "_rsx_out", pass, sizeof(pass));
    char suffix[512];
    const int n = snprintf(
        suffix, sizeof(suffix),
        "    %s _rsx_out = %s;\n"
        "    const float _rsx_alpha_ref = fp_alpha.x;\n"
        "    if (!(%s)) discard;\n"
        "    return _rsx_out;\n}\n",
        mrt ? "PSOutput" : "float4", output, pass);
    if (n < 0 || (u32)n >= sizeof(suffix))
        return -1;
    const size_t prefix = (size_t)(marker - hlsl);
    if (prefix + (size_t)n + 1 > out_size)
        return -1;
    memcpy(marker, suffix, (size_t)n + 1);
    return 1;
}

/* Alpha test with the comparison, the reference and the quantization all read
 * from b1 (see the header), so one compiled shader serves every func/ref. */
int rsx_fp_apply_alpha_test_dynamic(char* hlsl, u32 out_size)
{
    if (!hlsl || out_size == 0)
        return -1;
    if (!strstr(hlsl, "    float4 fp_alpha;\n"))   /* buffered output only */
        return -1;
    char* marker = NULL;
    for (char* p = strstr(hlsl, "    return "); p; p = strstr(p + 1, "    return "))
        marker = p;
    if (!marker)
        return -1;
    char* expression = marker + strlen("    return ");
    char* terminator = strstr(expression, ";\n}\n");
    if (!terminator || terminator == expression ||
        (size_t)(terminator - expression) >= 96)
        return -1;
    char output[96];
    memcpy(output, expression, (size_t)(terminator - expression));
    output[terminator - expression] = '\0';
    const int mrt = fp_returns_struct(hlsl);
    char suffix[1400];
    const int n = snprintf(suffix, sizeof(suffix),
        "    %s _rsx_out = %s;\n"
        "    {\n"
        "        float _rsx_a = %s.a;\n"
        "        if (fp_alpha.z == 1.0) _rsx_a = round(saturate(_rsx_a) * 255.0);\n"
        "        else if (fp_alpha.z == 2.0) _rsx_a = f16tof32(f32tof16(_rsx_a));\n"
        "        const float _rsx_alpha_ref = fp_alpha.x;\n"
        "        const uint _rsx_f = (uint)fp_alpha.y;\n"
        "        bool _rsx_pass = true;\n"
        "        if      (_rsx_f == 0u) _rsx_pass = false;\n"
        "        else if (_rsx_f == 1u) _rsx_pass = _rsx_a <  _rsx_alpha_ref;\n"
        "        else if (_rsx_f == 2u) _rsx_pass = _rsx_a == _rsx_alpha_ref;\n"
        "        else if (_rsx_f == 3u) _rsx_pass = _rsx_a <= _rsx_alpha_ref;\n"
        "        else if (_rsx_f == 4u) _rsx_pass = _rsx_a >  _rsx_alpha_ref;\n"
        "        else if (_rsx_f == 5u) _rsx_pass = _rsx_a != _rsx_alpha_ref;\n"
        "        else if (_rsx_f == 6u) _rsx_pass = _rsx_a >= _rsx_alpha_ref;\n"
        "        if (!_rsx_pass) discard;\n"
        "    }\n"
        "    return _rsx_out;\n}\n",
        mrt ? "PSOutput" : "float4", output, mrt ? "_rsx_out.t0" : "_rsx_out");
    if (n < 0 || (u32)n >= sizeof(suffix))
        return -1;
    const size_t prefix = (size_t)(marker - hlsl);
    if (prefix + (size_t)n + 1 > out_size)
        return -1;
    memcpy(marker, suffix, (size_t)n + 1);
    return 1;
}

/* SET_SHADER_PACKER sRGB colour output (see the header). The conversion is
 * RPCS3's linear_to_srgb, clamped to [0,1] (saturating first gives the same
 * result: the curve is monotonic with l2s(0) = 0 and l2s(1) = 1). Every
 * target the PSOutput struct declares is converted; the depth export is
 * not a colour. */
int rsx_fp_apply_srgb_output(char* hlsl, u32 out_size)
{
    if (!hlsl || out_size == 0)
        return -1;
    char* marker = NULL;
    for (char* p = strstr(hlsl, "    return "); p; p = strstr(p + 1, "    return "))
        marker = p;
    if (!marker)
        return -1;
    char* expression = marker + strlen("    return ");
    char* terminator = strstr(expression, ";\n}\n");
    if (!terminator || terminator == expression ||
        (size_t)(terminator - expression) >= 96)
        return -1;
    char output[96];
    memcpy(output, expression, (size_t)(terminator - expression));
    output[terminator - expression] = '\0';
    const int mrt = fp_returns_struct(hlsl);
    u32 targets = 1;
    if (mrt) {
        targets = 0;
        for (u32 t = 0; t < 4u; t++) {
            char member[48];
            snprintf(member, sizeof(member), "    float4 t%u : SV_TARGET%u;\n", t, t);
            if (strstr(hlsl, member)) targets = t + 1;
        }
        if (!targets)
            return -1;
    }
    char suffix[1400];
    int n = snprintf(suffix, sizeof(suffix), "    %s _rsx_srgb = %s;\n",
                     mrt ? "PSOutput" : "float4", output);
    for (u32 t = 0; t < targets && n > 0 && (size_t)n < sizeof(suffix); t++) {
        char lane[8] = "";
        if (mrt) snprintf(lane, sizeof(lane), ".t%u", t);
        n += snprintf(suffix + n, sizeof(suffix) - (size_t)n,
            "    { const float3 _c = saturate(_rsx_srgb%s.rgb);\n"
            "      _rsx_srgb%s.rgb = _c < 0.0031308 ? _c * 12.92 : 1.055 * pow(_c, 1.0 / 2.4) - 0.055; }\n",
            lane, lane);
    }
    if (n > 0 && (size_t)n < sizeof(suffix))
        n += snprintf(suffix + n, sizeof(suffix) - (size_t)n, "    return _rsx_srgb;\n}\n");
    if (n < 0 || (u32)n >= sizeof(suffix))
        return -1;
    const size_t prefix = (size_t)(marker - hlsl);
    if (prefix + (size_t)n + 1 > out_size)
        return -1;
    memcpy(marker, suffix, (size_t)n + 1);
    return 1;
}

/* --- kept from this tree when adopting the newer decompiler ---------------
 * rsx_d3d12_backend.c calls both of these: extract_consts feeds the per-draw
 * fp_k[] slots, code_hash keys the PSO cache on the ucode rather than the
 * constants. The live-draw engine does not need them, so they are absent
 * upstream in caner's fork. */

/* Walk a program the same way the decompiler does and copy out its inline
 * constants in the SAME order the decompiler assigns fp_k[] indices. The backend
 * calls this per draw, so re-patched constants take effect without recompiling. */
int rsx_fp_extract_consts(const u8* ucode, u32 max_bytes, float* out, int max_out)
{
    if (!ucode || !out) return 0;
    u32 off = 0; int n = 0;
    while (off + 16 <= max_bytes) {
        u32 w0 = rsx_fp_read_word(ucode + off + 0);
        u32 w1 = rsx_fp_read_word(ucode + off + 4);
        u32 w2 = rsx_fp_read_word(ucode + off + 8);
        u32 w3 = rsx_fp_read_word(ucode + off + 12);
        off += 16;
        int is_branch = (w2 & FP_BRANCH) != 0;
        int has_k = !is_branch &&
            ((((w1 & FP_REG_TYPE_MASK) >> FP_REG_TYPE_SHIFT) == FP_REG_TYPE_CONST) ||
             (((w2 & FP_REG_TYPE_MASK) >> FP_REG_TYPE_SHIFT) == FP_REG_TYPE_CONST) ||
             (((w3 & FP_REG_TYPE_MASK) >> FP_REG_TYPE_SHIFT) == FP_REG_TYPE_CONST));
        if (has_k) {
            if (off + 16 <= max_bytes) {
                for (int i = 0; i < 4; i++) {
                    u32 cw = rsx_fp_sanitize_constant_word(
                        rsx_fp_read_word(ucode + off + i * 4));
                    if (n < max_out) memcpy(&out[n * 4 + i], &cw, 4);
                }
                off += 16;
            }
            if (n < max_out) n++;
        }
        if (w0 & FP_END) break;
    }
    { static int dbg = -1;
      if (dbg < 0) { const char* e = getenv("FP_KDBG"); dbg = e ? atoi(e) : 0; }
      if (dbg) { static int m = 0; if (m++ < 3) {
        fprintf(stderr, "[FPK] %d consts%c", n, 10);
        for (int _q = 0; _q < n; _q++)
            fprintf(stderr, "   k[%2d] = (%g %g %g %g)%c", _q, out[_q*4+0],
                    out[_q*4+1], out[_q*4+2], out[_q*4+3], 10); } }
    }
    return n;
}

/* FNV-1a over a program's INSTRUCTION words only, skipping the inline constant
 * slots. With constants hoisted into fp_k[] the compiled shader does not depend
 * on their values, so including them in the pipeline key made it change every
 * time the title re-patched a constant -- which is exactly what thrashed the
 * cache. */
u32 rsx_fp_code_hash(const u8* ucode, u32 max_bytes)
{
    u32 h = 2166136261u;
    if (!ucode) return h;
    u32 off = 0;
    while (off + 16 <= max_bytes) {
        u32 w0 = rsx_fp_read_word(ucode + off + 0);
        u32 w1 = rsx_fp_read_word(ucode + off + 4);
        u32 w2 = rsx_fp_read_word(ucode + off + 8);
        u32 w3 = rsx_fp_read_word(ucode + off + 12);
        for (u32 i = 0; i < 16; i++) { h ^= ucode[off + i]; h *= 16777619u; }
        off += 16;
        int is_branch = (w2 & FP_BRANCH) != 0;
        int has_k = !is_branch &&
            ((((w1 & FP_REG_TYPE_MASK) >> FP_REG_TYPE_SHIFT) == FP_REG_TYPE_CONST) ||
             (((w2 & FP_REG_TYPE_MASK) >> FP_REG_TYPE_SHIFT) == FP_REG_TYPE_CONST) ||
             (((w3 & FP_REG_TYPE_MASK) >> FP_REG_TYPE_SHIFT) == FP_REG_TYPE_CONST));
        if (has_k) off += 16;            /* skip the constant, do not hash it */
        if (w0 & FP_END) break;
    }
    return h;
}

/* Scale texel-space coordinates to the 0..1 range HLSL sampling expects.
 *
 * An RSX texture whose format carries RSX_TEX_FMT_UNNORM (0x40) is addressed in
 * TEXELS, not normalised units. ps1_netemu composites the PS1 framebuffer with
 * exactly that: format 0xE2 (A1R5G5B5 | UNNORM | LINEAR) over a 1024x512
 * texture, and a quad whose texture coordinates run 1..638 by 2..474 --
 *
 *     [uvdbg] unit=0 ps1fb 1024x512 pitch=2048 fmt=0xE2
 *     [uvdbg]   v0 pos(-1.0 -1.0) tc(1.0000 2.0000)
 *     [uvdbg]   v2 pos(0.8 0.8)   tc(638.0000 474.0000)
 *
 * The bit was only ever masked OUT of the base format so the decoder could
 * recognise A1R5G5B5, and never honoured for addressing. So the sampler was
 * handed coordinates hundreds of times out of range, which under clamp lands on
 * one edge texel for the whole quad -- a flat, uniform result. That is the
 * black screen: the PS1 renders, the composite pass runs, and it samples one
 * corner texel.
 *
 * D3D12 has no unnormalised addressing mode, so the division has to happen in
 * the shader. Doing it as a post-pass over the generated HLSL rather than
 * inside the emitter keeps it beside rsx_fp_apply_alpha_test, which already
 * works this way, and leaves every non-UNNORM program byte-identical.
 *
 * Cube units are skipped: their coordinate is a float3 direction, and
 * RSX_TEX_FMT_UNNORM has no meaning for one.
 */
int rsx_fp_apply_unnorm_scale(char* hlsl, u32 hlsl_size, u32 unnorm_mask,
                              const u32 dim[][2], u32 cube_mask)
{
    if (!hlsl || !unnorm_mask) return 0;
    int patched = 0;

    for (u32 u = 0; u < 16; u++) {
        if (!((unnorm_mask >> u) & 1u)) continue;
        if ((cube_mask >> u) & 1u) continue;
        const u32 w = dim[u][0], h = dim[u][1];
        if (!w || !h) continue;

        /* Both spellings the emitter produces for a 2D unit. */
        char needles[2][40];
        snprintf(needles[0], sizeof needles[0], "rsx_tex[%u].Sample(rsx_samp[%u],", u, u);
        snprintf(needles[1], sizeof needles[1], "rsx_tex%u.Sample(rsx_samp[%u],", u, u);

        for (int nidx = 0; nidx < 2; nidx++) {
            const char* needle = needles[nidx];
            const u32 nlen = (u32)strlen(needle);
            for (;;) {
                char* at = strstr(hlsl, needle);
                if (!at) break;
                /* The '(' of Sample(, then its matching ')'. */
                char* open = at + nlen - 1;   /* the ',' ... step back to '(' */
                while (open > at && *open != '(') open--;
                if (*open != '(') break;
                int depth = 0;
                char* p = open;
                for (; *p; p++) {
                    if (*p == '(') depth++;
                    else if (*p == ')') { depth--; if (!depth) break; }
                }
                if (*p != ')') break;

                char scale[80];
                snprintf(scale, sizeof scale, " * float2(%.9g, %.9g)",
                         1.0 / (double)w, 1.0 / (double)h);
                const u32 slen = (u32)strlen(scale);
                const u32 used = (u32)strlen(hlsl);
                if (used + slen + 1 > hlsl_size) return -1;

                memmove(p + slen, p, used - (u32)(p - hlsl) + 1);
                memcpy(p, scale, slen);
                patched++;

                /* Mark this call site done so the next strstr moves past it:
                 * the inserted text is inside the call, so an unmarked scan
                 * would find the same site forever. */
                memcpy(at, "rsx_TEX", 7);
            }
        }
        /* Restore the marker. */
        for (char* q = hlsl; (q = strstr(q, "rsx_TEX")) != NULL; )
            memcpy(q, "rsx_tex", 7);
    }
    return patched;
}
