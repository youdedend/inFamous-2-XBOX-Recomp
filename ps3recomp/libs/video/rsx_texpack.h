/*
 * ps3recomp - texture dump / replacement packs: the pure parts.
 *
 * What a guest texture IS, independent of the host API: its identity (the pack
 * hash and the level-0 hash), its file name, whether it may be dumped or
 * replaced at all, the DDS container (parsed as untrusted input), the PNG
 * header, mip generation, block decoding for dumps, and how a larger
 * replacement shifts a sampler's LOD clamps. No D3D12, no threads, no file
 * I/O: rsx_texpack_rt.h (the Windows runtime) and tools/texpack build on this,
 * and libs/video/tests/test_texpack.c drives it with synthetic data.
 *
 * ---------------------------------------------------------------------------
 * Identity (design.md section 3, critique M1/M2)
 * ---------------------------------------------------------------------------
 *   pack hash  = tc_hash64_v2(canonical texel stream)      -- pinned to v2
 *   level-0 hash = tc_hash64_v2(the stream's level-0 rows of every face)
 *   canonical texel stream = for each face (1, or 6 for a cube), for each
 *     GUEST level (rsx_texture_level_count of the format word, whatever
 *     TEX_MIPS_MAX uploads), for each texel / 4x4-block row: that row's
 *     texel bytes as stored in guest memory (swizzled stays swizzled, DXT
 *     blocks stay blocks), with
 *       - a LINEAR texture's CONTROL3 pitch padding left out,
 *       - the 128-byte alignment gap between cube faces left out,
 *       - the don't-care X bits of D8R8G8B8 (0x9E) / D1R5G5B5 (0x9D) forced 0.
 *   When none of those apply the stream IS the contiguous guest span the
 *   texture cache already hashed (rsx_tex_cache.h, default v2): no extra pass.
 *   The level-0 hash is the fallback key when a pack file's full hash does not
 *   match: a mip tail the title never fills (or fills differently from run to
 *   run) changes the full hash but not level 0.
 *
 * File name: <hash16>_<W>x<H>_<FMT>[_ln][_m<levels>][_cube].png|.dds
 *   e.g. c095f01e9261e877_512x512_DXT45_m10.png. Only the hash is the key; W,
 *   H, FMT, ln and cube are checked against the texture (levels are not: they
 *   are implied by the full hash and may differ for a level-0 match).
 */
#ifndef PS3RECOMP_RSX_TEXPACK_H
#define PS3RECOMP_RSX_TEXPACK_H

#include <stdint.h>
#include <stddef.h>
#include <string.h>
#include <stdlib.h>
#include <stdio.h>
#include <math.h>
#include "rsx_texture_layout.h"
#include "rsx_tex_cache.h"      /* tc_hash64_v2 (+ the AVX-512 form) */

/* Header-only: every function is static inline, so a translation unit that
 * uses a few of them carries no unused-function noise for the rest. */
#define TP_FN static inline

/* Bumped when rsx_texture_decode's output changes for some format, so a
 * texture dumped through an older decode is written again (critique M14). */
#define TP_DECODER_VERSION 1
#define TP_HASHV "tc64v2"

/* ---------------------------------------------------------------------------
 * Per-slot state (embedded in the backend's VPTexSlot; all zero = nothing)
 * -----------------------------------------------------------------------*/
#define TP_F_HASHED     0x0001u  /* hash / hash0 valid for the slot's current bytes   */
#define TP_F_NOREPLACE  0x0002u  /* not eligible for replacement (see tp_flags_of)  */
#define TP_F_NODUMP     0x0004u  /* not eligible for dumping                         */
#define TP_F_DYNAMIC    0x0008u  /* content changed >= 2 times at this key: no dump   */
#define TP_F_RSXMADE    0x0010u  /* bytes written by an RSX copy / readback           */
#define TP_F_UNIFORM    0x0020u  /* level 0 is one colour: never dumped or replaced   */
#define TP_F_DPENDING   0x0040u  /* new hash: dump once it has settled                 */
#define TP_F_DQUEUED    0x0080u  /* copied for the dump thread                         */
#define TP_F_USENOTED   0x0100u  /* a usage record was sent for the last tuple        */

struct tp_rep;
typedef struct tp_slot {
    uint64_t hash, hash0;      /* canonical pack hash, level-0 hash              */
    uint64_t use_key;          /* last usage tuple noted (dump mode)             */
    uint32_t flags;            /* TP_F_*                                          */
    uint32_t changes;          /* canonical content changes at this key          */
    uint32_t up_batch;         /* batch of the last upload                       */
    uint64_t up_frame;         /* backend frame of the last upload               */
    uint32_t gen;              /* pack generation the lookup was made against    */
    struct tp_rep* rep;        /* replacement (render thread object), or NULL     */
} tp_slot;

/* ---------------------------------------------------------------------------
 * Canonical layout and hashes
 * -----------------------------------------------------------------------*/
typedef struct {
    uint32_t fmt;      /* SET_TEXTURE_FORMAT byte as bound (LN 0x20 / UN 0x40 kept) */
    uint32_t w, h;
    uint32_t levels;   /* the format word's level count (or the guest level count) */
    int      cube;
    uint32_t pitch;    /* CONTROL3 pitch (0 = packed)                               */
} tp_desc;

typedef struct {
    rsx_tex_level lv[RSX_MAX_TEXTURE_LEVELS];
    uint32_t glv;              /* guest levels                                   */
    uint32_t nfaces;
    uint32_t pyramid;          /* guest bytes of one face's pyramid (with pitch)  */
    uint32_t face_stride;      /* guest bytes from one face to the next           */
    uint32_t packed_row[RSX_MAX_TEXTURE_LEVELS];   /* texel bytes per row, no pitch */
    uint64_t stream_bytes;     /* canonical stream length                         */
    uint64_t stream0_bytes;    /* its level-0 part (all faces)                    */
    uint64_t guest_span;       /* guest bytes from the base the stream draws from */
    int      contiguous;       /* stream == guest bytes [0, guest_span)           */
    int      contiguous0;      /* level-0 stream == guest bytes [0, stream0_bytes) */
    int      xmask;            /* 0, 4 (0x9E: byte 0 of each 4), 2 (0x9D: bit 7 of byte 0 of each 2) */
} tp_layout;

/* 0 when the texture has a shape (non-zero dimensions, at most 4096 a side,
 * the hardware's limit), -1 otherwise. */
TP_FN int tp_layout_of(const tp_desc* d, tp_layout* L)
{
    memset(L, 0, sizeof *L);
    if (!d->w || !d->h || d->w > 4096u || d->h > 4096u) return -1;
    L->glv = rsx_texture_mip_chain(d->fmt, d->w, d->h, d->levels, d->pitch, L->lv);
    if (!L->glv) return -1;
    L->pyramid = L->lv[L->glv - 1].offset + L->lv[L->glv - 1].tl.face_bytes;
    L->nfaces = d->cube ? 6u : 1u;
    L->face_stride = d->cube ? rsx_texture_cube_face_stride(d->fmt, d->w, d->h, d->levels, d->pitch) : L->pyramid;
    const uint32_t basef = d->fmt & 0x9Fu;
    L->xmask = basef == 0x9Eu ? 4 : basef == 0x9Du ? 2 : 0;
    int gaps = 0;
    for (uint32_t m = 0; m < L->glv; m++) {
        rsx_tex_layout packed;
        rsx_texture_layout(d->fmt, L->lv[m].w, L->lv[m].h, &packed);   /* no pitch: the texel bytes */
        L->packed_row[m] = packed.row_bytes;
        if (packed.row_bytes != L->lv[m].tl.row_bytes) gaps = 1;
        L->stream_bytes += (uint64_t)packed.row_bytes * L->lv[m].tl.rows * L->nfaces;
        if (m == 0) L->stream0_bytes = (uint64_t)packed.row_bytes * L->lv[0].tl.rows * L->nfaces;
    }
    if (d->cube && L->face_stride != L->pyramid) gaps = 1;
    L->guest_span = (uint64_t)(L->nfaces - 1u) * L->face_stride + L->pyramid;
    L->contiguous  = !gaps && !L->xmask;
    L->contiguous0 = L->nfaces == 1u && !L->xmask && L->packed_row[0] == L->lv[0].tl.row_bytes;
    return 0;
}

/* Write the canonical stream (level0_only: only level 0 of every face) of the
 * texture at `base` to `out` (stream_bytes / stream0_bytes long). */
TP_FN void tp_gather(const tp_layout* L, const uint8_t* base, uint8_t* out, int level0_only)
{
    uint8_t* o = out;
    const uint32_t nlv = level0_only ? 1u : L->glv;
    for (uint32_t f = 0; f < L->nfaces; f++)
        for (uint32_t m = 0; m < nlv; m++) {
            const uint8_t* lvl = base + (size_t)f * L->face_stride + L->lv[m].offset;
            if (L->packed_row[m] == L->lv[m].tl.row_bytes) {
                memcpy(o, lvl, (size_t)L->packed_row[m] * L->lv[m].tl.rows);
                o += (size_t)L->packed_row[m] * L->lv[m].tl.rows;
            } else
                for (uint32_t r = 0; r < L->lv[m].tl.rows; r++) {
                    memcpy(o, lvl + (size_t)r * L->lv[m].tl.row_bytes, L->packed_row[m]);
                    o += L->packed_row[m];
                }
        }
    const size_t n = (size_t)(o - out);
    if (L->xmask == 4) for (size_t i = 0; i < n; i += 4) out[i] = 0;          /* X of X8R8G8B8 */
    if (L->xmask == 2) for (size_t i = 0; i < n; i += 2) out[i] &= 0x7Fu;     /* X bit of D1R5G5B5 */
}

/* The pinned hash: tc_hash64_v2, in its fastest form on this CPU (both forms
 * return the same value for every input, rsx_tex_cache.h). */
typedef uint64_t (*tp_hash_fn_t)(const uint8_t*, size_t);
TP_FN tp_hash_fn_t tp_hash_fn(void)
{
    static tp_hash_fn_t f;
    if (!f) {
        tp_hash_fn_t g = tc_hash64_v2;
#ifdef TC_HAVE_AVX512_PATH
        if (tc_cpu_avx512()) g = tc_hash64_v2_avx512;
#endif
        f = g;
    }
    return f;
}

/* Both hashes of the texture at `base`. `scratch` (stream_bytes long, may be
 * NULL: then it is allocated) holds the gathered stream when the layout is
 * not contiguous. Returns 0, or -1 when no memory could be had. */
TP_FN int tp_hashes(const tp_layout* L, const uint8_t* base, uint64_t* full, uint64_t* h0)
{
    const tp_hash_fn_t hf = tp_hash_fn();
    uint8_t* tmp = NULL;
    if (full) {
        if (L->contiguous) *full = hf(base, (size_t)L->stream_bytes);
        else {
            tmp = (uint8_t*)malloc((size_t)L->stream_bytes ? (size_t)L->stream_bytes : 1u);
            if (!tmp) return -1;
            tp_gather(L, base, tmp, 0);
            *full = hf(tmp, (size_t)L->stream_bytes);
        }
    }
    if (h0) {
        if (L->contiguous0) *h0 = hf(base, (size_t)L->stream0_bytes);
        else {
            /* level 0 of face f starts every face; the full stream (gathered
             * above) holds face f's level 0 at f * (stream_bytes / nfaces) */
            if (tmp && L->nfaces == 1u) *h0 = hf(tmp, (size_t)L->stream0_bytes);
            else {
                uint8_t* t0 = (uint8_t*)malloc((size_t)L->stream0_bytes ? (size_t)L->stream0_bytes : 1u);
                if (!t0) { free(tmp); return -1; }
                tp_gather(L, base, t0, 1);
                *h0 = hf(t0, (size_t)L->stream0_bytes);
                free(t0);
            }
        }
    }
    free(tmp);
    return 0;
}

/* 1 when level 0 of face 0 is one value repeated: every texel (or 4x4 block,
 * or 4:2:2 pair) the same bytes, X bits ignored. Such a texture (a cleared
 * buffer, an evicted render target's zeros, a placeholder) shares its name
 * with every other one of its size and format, so replacing it would replace
 * all of them (critique M5). */
TP_FN int tp_is_uniform(const tp_layout* L, const tp_desc* d, const uint8_t* base)
{
    const rsx_tex_layout* tl = &L->lv[0].tl;
    uint32_t unit = tl->compressed ? tl->block_bytes : tl->bytes_per_texel;
    const uint32_t basef = d->fmt & 0x9Fu;
    if (basef == 0x8Du || basef == 0x8Eu) unit = 4u;
    if (!unit || unit > 16u || L->packed_row[0] < unit) return 0;
    uint8_t ref[16], mask[16];
    memcpy(ref, base, unit);
    memset(mask, 0xFF, sizeof mask);
    if (L->xmask == 4) mask[0] = 0;
    if (L->xmask == 2) mask[0] = 0x7F;
    for (uint32_t i = 0; i < unit; i++) ref[i] &= mask[i];
    for (uint32_t r = 0; r < tl->rows; r++) {
        const uint8_t* row = base + (size_t)r * tl->row_bytes;
        for (uint32_t x = 0; x + unit <= L->packed_row[0]; x += unit)
            for (uint32_t i = 0; i < unit; i++)
                if ((row[x + i] & mask[i]) != ref[i]) return 0;
    }
    return 1;
}

/* ---------------------------------------------------------------------------
 * Format names and classes
 * -----------------------------------------------------------------------*/
TP_FN const char* tp_fmt_name(uint32_t fmt)
{
    switch (fmt & 0x9Fu) {
    case 0x81: return "B8";        case 0x82: return "A1R5G5B5";  case 0x83: return "A4R4G4B4";
    case 0x84: return "R5G6B5";    case 0x85: return "A8R8G8B8";  case 0x86: return "DXT1";
    case 0x87: return "DXT23";     case 0x88: return "DXT45";     case 0x8B: return "G8B8";
    case 0x8D: return "B8R8_G8R8"; case 0x8E: return "R8B8_R8G8"; case 0x8F: return "R6G5B5";
    case 0x90: return "DEPTH24_D8"; case 0x91: return "DEPTH24_D8F"; case 0x92: return "DEPTH16";
    case 0x93: return "DEPTH16F";
    case 0x94: return "X16";       case 0x95: return "Y16_X16";   case 0x97: return "R5G5B5A1";
    case 0x98: return "HILO8";     case 0x99: return "HILO_S8";   case 0x9A: return "W16Z16Y16X16F";
    case 0x9B: return "W32Z32Y32X32F"; case 0x9C: return "X32F";  case 0x9D: return "D1R5G5B5";
    case 0x9E: return "D8R8G8B8";  case 0x9F: return "Y16_X16F";  default: return NULL;
    }
}

/* Format byte (0x80-0x9F, no LN/UN) from a name at `s`; *len gets the name's
 * length. The longest matching name wins (Y16_X16 vs Y16_X16F). 0 = none. */
TP_FN uint32_t tp_fmt_from_name(const char* s, size_t* len)
{
    uint32_t best = 0; size_t bl = 0;
    for (uint32_t f = 0x80; f <= 0x9F; f++) {
        const char* n = tp_fmt_name(f);
        if (!n) continue;
        const size_t l = strlen(n);
        if (l > bl && !strncmp(s, n, l)) { best = f; bl = l; }
    }
    if (len) *len = bl;
    return best;
}

/* What the uploader decodes a format to (rsx_texture_layout's class), and so
 * what a replacement must provide. */
enum {
    TP_CLS_NONE = 0, TP_CLS_RGBA8, TP_CLS_BC1, TP_CLS_BC2, TP_CLS_BC3, TP_CLS_R8, TP_CLS_R8G8,
    TP_CLS_R8G8S, TP_CLS_R16, TP_CLS_R16G16, TP_CLS_F16X2, TP_CLS_F16X4, TP_CLS_F32, TP_CLS_F32X4,
    TP_CLS_DEPTH
};
TP_FN int tp_class_of(uint32_t fmt)
{
    const uint32_t b = fmt & 0x9Fu;
    if (rsx_texture_format_is_depth(b)) return TP_CLS_DEPTH;
    if (!rsx_texture_format_known(b)) return TP_CLS_NONE;
    if (b == 0x99u) return TP_CLS_R8G8S;
    rsx_tex_layout tl; rsx_texture_layout(b, 4, 4, &tl);
    switch (tl.fmt) {
    case RSX_TEXFMT_R8:       return TP_CLS_R8;
    case RSX_TEXFMT_R8G8:     return TP_CLS_R8G8;
    case RSX_TEXFMT_R8G8B8A8: return TP_CLS_RGBA8;
    case RSX_TEXFMT_BC1:      return TP_CLS_BC1;
    case RSX_TEXFMT_BC2:      return TP_CLS_BC2;
    case RSX_TEXFMT_BC3:      return TP_CLS_BC3;
    case RSX_TEXFMT_R16:      return TP_CLS_R16;
    case RSX_TEXFMT_R16G16:   return TP_CLS_R16G16;
    case RSX_TEXFMT_R16G16F:  return TP_CLS_F16X2;
    case RSX_TEXFMT_R16G16B16A16F: return TP_CLS_F16X4;
    case RSX_TEXFMT_R32F:     return TP_CLS_F32;
    case RSX_TEXFMT_R32G32B32A32F: return TP_CLS_F32X4;
    default: return TP_CLS_NONE;
    }
}
/* Colour classes: dumped by default ("color"); the others (16-bit data,
 * signed, float) only with TEXDUMP_WHAT=all. */
TP_FN int tp_class_is_color(int cls)
{
    return cls == TP_CLS_RGBA8 || cls == TP_CLS_BC1 || cls == TP_CLS_BC2 || cls == TP_CLS_BC3 ||
           cls == TP_CLS_R8 || cls == TP_CLS_R8G8;
}

/* Why a texture may never be dumped or replaced, from its registers alone:
 * a depth format (depth semantics, rsx_ztex reads GetDimensions), UN
 * (texel-addressed: rsx_unn divides by the resource's size), a 3D texture
 * (format word dimension 3: not implemented by the backend), a border texture
 * (format word bit 3 clear: not modelled), an unknown format. `fword` is the
 * whole SET_TEXTURE_FORMAT word (0 when unknown: dimension / border not
 * checked). Returns 0 when allowed, else a short reason. */
TP_FN const char* tp_reg_veto(uint32_t fmt, uint32_t fword)
{
    const int cls = tp_class_of(fmt);
    if (cls == TP_CLS_NONE) return "unknown format";
    if (cls == TP_CLS_DEPTH) return "depth format";
    if (fmt & 0x40u) return "UN (texel coordinates)";
    if (fword) {
        if (((fword >> 4) & 0xFu) == 3u) return "3D texture";
        if (!(fword & 8u)) return "border texture";
    }
    return NULL;
}

/* ---------------------------------------------------------------------------
 * File names
 * -----------------------------------------------------------------------*/
TP_FN int tp_make_name(char* out, size_t n, const tp_desc* d, uint64_t hash, const char* ext)
{
    const char* fn = tp_fmt_name(d->fmt);
    const uint32_t glv = rsx_texture_level_count(d->w, d->h, d->levels);
    char lvs[16] = "";
    if (glv > 1) snprintf(lvs, sizeof lvs, "_m%u", glv);
    return snprintf(out, n, "%016llx_%ux%u_%s%s%s%s%s", (unsigned long long)hash, d->w, d->h,
                    fn ? fn : "UNK", (d->fmt & 0x20u) ? "_ln" : "", lvs, d->cube ? "_cube" : "",
                    ext ? ext : "");
}

enum { TP_KIND_NONE = 0, TP_KIND_PNG = 1, TP_KIND_DDS = 2 };
typedef struct {
    uint64_t hash;
    uint32_t w, h, fmt;   /* fmt: base format byte 0x80-0x9F */
    int ln, cube;
    uint32_t levels;      /* 0 when the name has no _m */
    int kind;             /* TP_KIND_PNG / DDS */
} tp_name_info;

static int tp_hexval(int c)
{
    return (c >= '0' && c <= '9') ? c - '0' : (c >= 'a' && c <= 'f') ? c - 'a' + 10
         : (c >= 'A' && c <= 'F') ? c - 'A' + 10 : -1;
}
static int tp_parse_u32(const char** p, uint32_t* v, uint32_t maxv)
{
    const char* s = *p; uint64_t x = 0; int n = 0;
    while (*s >= '0' && *s <= '9' && n < 7) { x = x * 10u + (uint64_t)(*s - '0'); s++; n++; }
    if (!n || x > maxv || (*s >= '0' && *s <= '9')) return -1;
    *v = (uint32_t)x; *p = s;
    return 0;
}
/* Parse a pack/dump file name (no directory). 0 = ok. Anything after the
 * recognised suffixes and before the extension is ignored, so an author may
 * keep a note in the name ("..._DXT45_m10_hd.png"). */
TP_FN int tp_parse_name(const char* name, tp_name_info* o)
{
    memset(o, 0, sizeof *o);
    const char* s = name;
    uint64_t h = 0;
    for (int i = 0; i < 16; i++) {
        const int v = tp_hexval((unsigned char)s[i]);
        if (v < 0) return -1;
        h = (h << 4) | (uint64_t)v;
    }
    s += 16;
    if (*s++ != '_') return -1;
    if (tp_parse_u32(&s, &o->w, 16384) || *s++ != 'x' || tp_parse_u32(&s, &o->h, 16384) || *s++ != '_') return -1;
    if (!o->w || !o->h) return -1;
    size_t fl = 0;
    o->fmt = tp_fmt_from_name(s, &fl);
    if (!o->fmt) return -1;
    s += fl;
    if (!strncmp(s, "_ln", 3) && (s[3] == '_' || s[3] == '.')) { o->ln = 1; s += 3; }
    if (s[0] == '_' && s[1] == 'm' && s[2] >= '0' && s[2] <= '9') {
        s += 2;
        if (tp_parse_u32(&s, &o->levels, 64)) return -1;
    }
    if (!strncmp(s, "_cube", 5) && (s[5] == '_' || s[5] == '.')) { o->cube = 1; s += 5; }
    const char* dot = strrchr(s, '.');
    if (!dot) return -1;
    if (!strcmp(dot, ".png") || !strcmp(dot, ".PNG")) o->kind = TP_KIND_PNG;
    else if (!strcmp(dot, ".dds") || !strcmp(dot, ".DDS")) o->kind = TP_KIND_DDS;
    else return -1;
    if (*s != '.' && *s != '_' && *s != '-' && *s != ' ') return -1;   /* "…_DXT45x.png" is not a name */
    o->hash = h;
    return 0;
}

/* ---------------------------------------------------------------------------
 * DXGI formats used by packs (values from dxgiformat.h, so this header needs
 * no Windows headers)
 * -----------------------------------------------------------------------*/
enum {
    TP_DXGI_UNKNOWN = 0, TP_DXGI_R32G32B32A32_FLOAT = 2, TP_DXGI_R16G16B16A16_FLOAT = 10,
    TP_DXGI_R16G16_FLOAT = 34, TP_DXGI_R16G16_UNORM = 35, TP_DXGI_R8G8B8A8_UNORM = 28,
    TP_DXGI_R8G8B8A8_UNORM_SRGB = 29, TP_DXGI_R32_FLOAT = 41, TP_DXGI_R8G8_UNORM = 49,
    TP_DXGI_R8G8_SNORM = 51, TP_DXGI_R16_UNORM = 56, TP_DXGI_R8_UNORM = 61,
    TP_DXGI_BC1_UNORM = 71, TP_DXGI_BC1_UNORM_SRGB = 72, TP_DXGI_BC2_UNORM = 74,
    TP_DXGI_BC2_UNORM_SRGB = 75, TP_DXGI_BC3_UNORM = 77, TP_DXGI_BC3_UNORM_SRGB = 78,
    TP_DXGI_BC4_UNORM = 80, TP_DXGI_BC4_SNORM = 81, TP_DXGI_BC5_UNORM = 83, TP_DXGI_BC5_SNORM = 84,
    TP_DXGI_B8G8R8A8_UNORM = 87, TP_DXGI_B8G8R8X8_UNORM = 88, TP_DXGI_B8G8R8A8_UNORM_SRGB = 91,
    TP_DXGI_B8G8R8X8_UNORM_SRGB = 93, TP_DXGI_BC7_UNORM = 98, TP_DXGI_BC7_UNORM_SRGB = 99
};

/* The UNORM form of an sRGB format (critique M6: an _SRGB view would make the
 * hardware linearise and then rsx_texproc linearise again). */
TP_FN uint32_t tp_dxgi_unorm(uint32_t f)
{
    switch (f) {
    case TP_DXGI_R8G8B8A8_UNORM_SRGB: return TP_DXGI_R8G8B8A8_UNORM;
    case TP_DXGI_BC1_UNORM_SRGB: return TP_DXGI_BC1_UNORM;
    case TP_DXGI_BC2_UNORM_SRGB: return TP_DXGI_BC2_UNORM;
    case TP_DXGI_BC3_UNORM_SRGB: return TP_DXGI_BC3_UNORM;
    case TP_DXGI_BC7_UNORM_SRGB: return TP_DXGI_BC7_UNORM;
    case TP_DXGI_B8G8R8A8_UNORM_SRGB: return TP_DXGI_B8G8R8A8_UNORM;
    case TP_DXGI_B8G8R8X8_UNORM_SRGB: return TP_DXGI_B8G8R8X8_UNORM;
    default: return f;
    }
}
/* Bytes per texel (uncompressed) or per 4x4 block (*block = 1). 0 = not a
 * format packs use. */
TP_FN uint32_t tp_dxgi_size(uint32_t f, int* block)
{
    *block = 0;
    switch (tp_dxgi_unorm(f)) {
    case TP_DXGI_R32G32B32A32_FLOAT: return 16;
    case TP_DXGI_R16G16B16A16_FLOAT: return 8;
    case TP_DXGI_R16G16_FLOAT: case TP_DXGI_R16G16_UNORM: case TP_DXGI_R8G8B8A8_UNORM:
    case TP_DXGI_R32_FLOAT: case TP_DXGI_B8G8R8A8_UNORM: case TP_DXGI_B8G8R8X8_UNORM: return 4;
    case TP_DXGI_R8G8_UNORM: case TP_DXGI_R8G8_SNORM: case TP_DXGI_R16_UNORM: return 2;
    case TP_DXGI_R8_UNORM: return 1;
    case TP_DXGI_BC1_UNORM: case TP_DXGI_BC4_UNORM: case TP_DXGI_BC4_SNORM: *block = 1; return 8;
    case TP_DXGI_BC2_UNORM: case TP_DXGI_BC3_UNORM: case TP_DXGI_BC5_UNORM: case TP_DXGI_BC5_SNORM:
    case TP_DXGI_BC7_UNORM: *block = 1; return 16;
    default: return 0;
    }
}
/* Tight row bytes and rows of one w x h level. 0 on an unknown format. */
TP_FN uint64_t tp_dxgi_level_bytes(uint32_t f, uint32_t w, uint32_t h, uint32_t* row_bytes, uint32_t* rows)
{
    int blk; const uint32_t sz = tp_dxgi_size(f, &blk);
    if (!sz || !w || !h) return 0;
    const uint64_t rb = blk ? (uint64_t)((w + 3u) / 4u) * sz : (uint64_t)w * sz;
    const uint32_t nr = blk ? (h + 3u) / 4u : h;
    if (rb > 0xFFFFFFFFull) return 0;
    if (row_bytes) *row_bytes = (uint32_t)rb;
    if (rows) *rows = nr;
    return rb * nr;
}
TP_FN uint32_t tp_full_levels(uint32_t w, uint32_t h)
{
    uint32_t m = w > h ? w : h, n = 1;
    while (m > 1u) { m >>= 1; n++; }
    return n;
}

/* Which file formats can stand in for a guest class (design 6.2). The
 * replacement's view format is always UNORM (or SNORM where the original is),
 * never _SRGB. */
TP_FN int tp_class_accepts_dxgi(int cls, uint32_t f)
{
    f = tp_dxgi_unorm(f);
    switch (cls) {
    case TP_CLS_RGBA8: case TP_CLS_BC1: case TP_CLS_BC2: case TP_CLS_BC3:
        return f == TP_DXGI_R8G8B8A8_UNORM || f == TP_DXGI_B8G8R8A8_UNORM || f == TP_DXGI_B8G8R8X8_UNORM ||
               f == TP_DXGI_BC1_UNORM || f == TP_DXGI_BC2_UNORM || f == TP_DXGI_BC3_UNORM || f == TP_DXGI_BC7_UNORM;
    case TP_CLS_R8:     return f == TP_DXGI_R8_UNORM || f == TP_DXGI_BC4_UNORM;
    case TP_CLS_R8G8:   return f == TP_DXGI_R8G8_UNORM || f == TP_DXGI_BC5_UNORM;
    case TP_CLS_R8G8S:  return f == TP_DXGI_R8G8_SNORM || f == TP_DXGI_BC5_SNORM;
    case TP_CLS_R16:    return f == TP_DXGI_R16_UNORM;
    case TP_CLS_R16G16: return f == TP_DXGI_R16G16_UNORM;
    case TP_CLS_F16X2:  return f == TP_DXGI_R16G16_FLOAT;
    case TP_CLS_F16X4:  return f == TP_DXGI_R16G16B16A16_FLOAT;
    case TP_CLS_F32:    return f == TP_DXGI_R32_FLOAT;
    case TP_CLS_F32X4:  return f == TP_DXGI_R32G32B32A32_FLOAT;
    default: return 0;
    }
}
/* The DXGI format the uploader gives the original (rsx_d3d12_backend.c). */
TP_FN uint32_t tp_class_dxgi(int cls)
{
    switch (cls) {
    case TP_CLS_RGBA8: return TP_DXGI_R8G8B8A8_UNORM;
    case TP_CLS_BC1: return TP_DXGI_BC1_UNORM;  case TP_CLS_BC2: return TP_DXGI_BC2_UNORM;
    case TP_CLS_BC3: return TP_DXGI_BC3_UNORM;  case TP_CLS_R8: return TP_DXGI_R8_UNORM;
    case TP_CLS_R8G8: return TP_DXGI_R8G8_UNORM; case TP_CLS_R8G8S: return TP_DXGI_R8G8_SNORM;
    case TP_CLS_R16: return TP_DXGI_R16_UNORM;  case TP_CLS_R16G16: return TP_DXGI_R16G16_UNORM;
    case TP_CLS_F16X2: return TP_DXGI_R16G16_FLOAT; case TP_CLS_F16X4: return TP_DXGI_R16G16B16A16_FLOAT;
    case TP_CLS_F32: case TP_CLS_DEPTH: return TP_DXGI_R32_FLOAT;
    case TP_CLS_F32X4: return TP_DXGI_R32G32B32A32_FLOAT;
    default: return TP_DXGI_UNKNOWN;
    }
}

/* ---------------------------------------------------------------------------
 * DDS container. Pack files are untrusted input (critique M7): every size is
 * computed in 64 bits and checked against the file before anything is read.
 * -----------------------------------------------------------------------*/
#define TP_DDS_MAX_DIM 16384u
#define TP_MAX_SUB (6u * 16u)
typedef struct {
    uint32_t dxgi;             /* as stored (may be _SRGB; tp_dxgi_unorm for the view) */
    uint32_t w, h, levels, faces;   /* faces: 1, or 6 for a cube */
    uint64_t off[TP_MAX_SUB];  /* byte offset of subresource face * levels + level */
    uint32_t row_bytes[16], rows[16];
    uint64_t data_bytes;       /* bytes of every subresource together */
    const char* err;
} tp_dds_info;

static uint32_t tp_rd32le(const uint8_t* p) { return (uint32_t)p[0] | ((uint32_t)p[1] << 8) | ((uint32_t)p[2] << 16) | ((uint32_t)p[3] << 24); }
static void tp_wr32le(uint8_t* p, uint32_t v) { p[0] = (uint8_t)v; p[1] = (uint8_t)(v >> 8); p[2] = (uint8_t)(v >> 16); p[3] = (uint8_t)(v >> 24); }
#define TP_FOURCC(a, b, c, d) ((uint32_t)(uint8_t)(a) | ((uint32_t)(uint8_t)(b) << 8) | ((uint32_t)(uint8_t)(c) << 16) | ((uint32_t)(uint8_t)(d) << 24))

/* 0 = ok (o filled), -1 = rejected (o->err says why). */
TP_FN int tp_dds_parse(const uint8_t* d, size_t n, tp_dds_info* o)
{
    memset(o, 0, sizeof *o);
    if (n < 128 || tp_rd32le(d) != TP_FOURCC('D', 'D', 'S', ' ')) { o->err = "not a DDS file"; return -1; }
    const uint8_t* hd = d + 4;
    if (tp_rd32le(hd) != 124u) { o->err = "bad header size"; return -1; }
    const uint32_t flags = tp_rd32le(hd + 4);
    uint32_t h = tp_rd32le(hd + 8), w = tp_rd32le(hd + 12);
    const uint32_t depth = tp_rd32le(hd + 20);
    uint32_t mips = tp_rd32le(hd + 24);
    const uint8_t* pf = hd + 72;          /* DDS_PIXELFORMAT */
    const uint32_t pfflags = tp_rd32le(pf + 4), fourcc = tp_rd32le(pf + 8), bits = tp_rd32le(pf + 12);
    const uint32_t rm = tp_rd32le(pf + 16), gm = tp_rd32le(pf + 20), bm = tp_rd32le(pf + 24), am = tp_rd32le(pf + 28);
    const uint32_t caps2 = tp_rd32le(hd + 108);
    size_t data_at = 128;
    uint32_t dxgi = 0, faces = 1;
    (void)flags;
    if ((pfflags & 4u) && fourcc == TP_FOURCC('D', 'X', '1', '0')) {
        if (n < 148) { o->err = "truncated DX10 header"; return -1; }
        const uint8_t* x = d + 128;
        dxgi = tp_rd32le(x);
        const uint32_t dim = tp_rd32le(x + 4), misc = tp_rd32le(x + 8), arr = tp_rd32le(x + 12);
        if (dim != 3u) { o->err = "not a 2D texture"; return -1; }
        if (misc & 4u) { if (arr != 1u) { o->err = "cube arrays not supported"; return -1; } faces = 6; }
        else if (arr != 1u) { o->err = "texture arrays not supported"; return -1; }
        data_at = 148;
    } else if (pfflags & 4u) {
        switch (fourcc) {
        case TP_FOURCC('D', 'X', 'T', '1'): dxgi = TP_DXGI_BC1_UNORM; break;
        case TP_FOURCC('D', 'X', 'T', '2'): case TP_FOURCC('D', 'X', 'T', '3'): dxgi = TP_DXGI_BC2_UNORM; break;
        case TP_FOURCC('D', 'X', 'T', '4'): case TP_FOURCC('D', 'X', 'T', '5'): dxgi = TP_DXGI_BC3_UNORM; break;
        case TP_FOURCC('A', 'T', 'I', '1'): case TP_FOURCC('B', 'C', '4', 'U'): dxgi = TP_DXGI_BC4_UNORM; break;
        case TP_FOURCC('A', 'T', 'I', '2'): case TP_FOURCC('B', 'C', '5', 'U'): dxgi = TP_DXGI_BC5_UNORM; break;
        case TP_FOURCC('B', 'C', '5', 'S'): dxgi = TP_DXGI_BC5_SNORM; break;
        case 113u: dxgi = TP_DXGI_R16G16B16A16_FLOAT; break;   /* D3DFMT_A16B16G16R16F */
        case 116u: dxgi = TP_DXGI_R32G32B32A32_FLOAT; break;   /* D3DFMT_A32B32G32R32F */
        case 114u: dxgi = TP_DXGI_R32_FLOAT; break;            /* D3DFMT_R32F */
        case 112u: dxgi = TP_DXGI_R16G16_FLOAT; break;         /* D3DFMT_G16R16F */
        default: o->err = "unsupported FourCC"; return -1;
        }
    } else if (pfflags & 0x40u) {         /* DDPF_RGB */
        if (bits == 32 && rm == 0xFFu && gm == 0xFF00u && bm == 0xFF0000u) dxgi = TP_DXGI_R8G8B8A8_UNORM;
        else if (bits == 32 && rm == 0xFF0000u && gm == 0xFF00u && bm == 0xFFu) dxgi = am ? TP_DXGI_B8G8R8A8_UNORM : TP_DXGI_B8G8R8X8_UNORM;
        else if (bits == 32 && rm == 0xFFFFu && gm == 0xFFFF0000u) dxgi = TP_DXGI_R16G16_UNORM;
        else { o->err = "unsupported RGB layout"; return -1; }
    } else if (pfflags & 0x20000u) {      /* DDPF_LUMINANCE */
        if (bits == 8 && rm == 0xFFu) dxgi = TP_DXGI_R8_UNORM;
        else if (bits == 16 && rm == 0xFFFFu) dxgi = TP_DXGI_R16_UNORM;
        else if (bits == 16 && rm == 0xFFu && (pfflags & 1u) && am == 0xFF00u) dxgi = TP_DXGI_R8G8_UNORM;
        else { o->err = "unsupported luminance layout"; return -1; }
    } else { o->err = "unsupported pixel format"; return -1; }
    if (!(pfflags & 4u) || fourcc != TP_FOURCC('D', 'X', '1', '0')) {
        if ((caps2 & 0x200u)) {
            if ((caps2 & 0xFC00u) != 0xFC00u) { o->err = "partial cube map"; return -1; }
            faces = 6;
        }
        if (caps2 & 0x200000u) { o->err = "volume textures not supported"; return -1; }
    }
    if (depth > 1u) { o->err = "volume textures not supported"; return -1; }
    if (!w || !h || w > TP_DDS_MAX_DIM || h > TP_DDS_MAX_DIM) { o->err = "bad dimensions"; return -1; }
    if (faces == 6 && w != h) { o->err = "cube faces not square"; return -1; }
    int blk; if (!tp_dxgi_size(dxgi, &blk)) { o->err = "unsupported DXGI format"; return -1; }
    if (!mips) mips = 1;
    const uint32_t full = tp_full_levels(w, h);
    if (mips > full || mips > 16u) { o->err = "more mip levels than the size has"; return -1; }
    uint64_t at = data_at;
    for (uint32_t f = 0; f < faces; f++)
        for (uint32_t m = 0; m < mips; m++) {
            const uint32_t lw = (w >> m) ? (w >> m) : 1u, lh = (h >> m) ? (h >> m) : 1u;
            uint32_t rb = 0, nr = 0;
            const uint64_t lb = tp_dxgi_level_bytes(dxgi, lw, lh, &rb, &nr);
            if (!lb) { o->err = "bad level size"; return -1; }
            o->off[f * mips + m] = at;
            if (f == 0) { o->row_bytes[m] = rb; o->rows[m] = nr; }
            at += lb;
            if (at > (uint64_t)n) { o->err = "file shorter than its levels"; return -1; }
        }
    o->dxgi = dxgi; o->w = w; o->h = h; o->levels = mips; o->faces = faces;
    o->data_bytes = at - data_at;
    return 0;
}

/* A DDS header for (dxgi, w, h, levels, cube): the legacy form for BC1/2/3 and
 * R8G8B8A8 (readable by every tool), the DX10 form otherwise. Returns its
 * size (128 or 148); `out` holds 148 bytes. */
TP_FN size_t tp_dds_header(uint8_t* out, uint32_t dxgi, uint32_t w, uint32_t h, uint32_t levels, int cube)
{
    memset(out, 0, 148);
    tp_wr32le(out, TP_FOURCC('D', 'D', 'S', ' '));
    uint8_t* hd = out + 4;
    int blk; const uint32_t sz = tp_dxgi_size(dxgi, &blk);
    uint32_t rb = 0, nr = 0; tp_dxgi_level_bytes(dxgi, w, h, &rb, &nr);
    tp_wr32le(hd, 124);
    tp_wr32le(hd + 4, 0x1u | 0x2u | 0x4u | 0x1000u | (levels > 1 ? 0x20000u : 0u) | (blk ? 0x80000u : 0x8u));
    tp_wr32le(hd + 8, h); tp_wr32le(hd + 12, w);
    tp_wr32le(hd + 16, blk ? rb * nr : rb);
    tp_wr32le(hd + 24, levels);
    uint8_t* pf = hd + 72;
    tp_wr32le(pf, 32);
    tp_wr32le(hd + 104, 0x1000u | (levels > 1 ? 0x400008u : 0u) | (cube ? 0x8u : 0u));
    tp_wr32le(hd + 108, cube ? 0xFE00u : 0u);
    const uint32_t u = tp_dxgi_unorm(dxgi);
    if (u == TP_DXGI_BC1_UNORM || u == TP_DXGI_BC2_UNORM || u == TP_DXGI_BC3_UNORM) {
        tp_wr32le(pf + 4, 4u);
        tp_wr32le(pf + 8, u == TP_DXGI_BC1_UNORM ? TP_FOURCC('D', 'X', 'T', '1')
                        : u == TP_DXGI_BC2_UNORM ? TP_FOURCC('D', 'X', 'T', '3') : TP_FOURCC('D', 'X', 'T', '5'));
        return 128;
    }
    if (dxgi == TP_DXGI_R8G8B8A8_UNORM) {
        tp_wr32le(pf + 4, 0x40u | 0x1u); tp_wr32le(pf + 12, 32);
        tp_wr32le(pf + 16, 0xFFu); tp_wr32le(pf + 20, 0xFF00u); tp_wr32le(pf + 24, 0xFF0000u); tp_wr32le(pf + 28, 0xFF000000u);
        return 128;
    }
    (void)sz;
    tp_wr32le(pf + 4, 4u); tp_wr32le(pf + 8, TP_FOURCC('D', 'X', '1', '0'));
    uint8_t* x = out + 128;
    tp_wr32le(x, dxgi); tp_wr32le(x + 4, 3u); tp_wr32le(x + 8, cube ? 4u : 0u); tp_wr32le(x + 12, 1u);
    return 148;
}

/* ---------------------------------------------------------------------------
 * PNG header (dimensions without decoding). 0 = ok.
 * -----------------------------------------------------------------------*/
TP_FN int tp_png_ihdr(const uint8_t* d, size_t n, uint32_t* w, uint32_t* h, int* depth, int* ctype)
{
    static const uint8_t sig[8] = {0x89, 'P', 'N', 'G', 0x0D, 0x0A, 0x1A, 0x0A};
    if (n < 33 || memcmp(d, sig, 8) || memcmp(d + 12, "IHDR", 4)) return -1;
    const uint32_t W = ((uint32_t)d[16] << 24) | ((uint32_t)d[17] << 16) | ((uint32_t)d[18] << 8) | d[19];
    const uint32_t H = ((uint32_t)d[20] << 24) | ((uint32_t)d[21] << 16) | ((uint32_t)d[22] << 8) | d[23];
    if (!W || !H || W > TP_DDS_MAX_DIM || H > TP_DDS_MAX_DIM) return -1;
    *w = W; *h = H; *depth = d[24]; *ctype = d[25];
    return 0;
}

/* ---------------------------------------------------------------------------
 * Replacement shape rules
 * -----------------------------------------------------------------------*/
/* log2 of a replacement's scale against the original: rw = ow * 2^s and
 * rh = oh * 2^s exactly, s in [-2, 4] (a quarter to 16 times). The aspect
 * must match. Returns 1 with *s set, 0 when the shape cannot replace it.
 * Non-power-of-two originals take any exact power-of-two multiple. */
TP_FN int tp_scale_log2(uint32_t ow, uint32_t oh, uint32_t rw, uint32_t rh, int* s)
{
    for (int k = -2; k <= 4; k++) {
        const uint64_t ew = k >= 0 ? (uint64_t)ow << k : (uint64_t)(ow >> -k);
        const uint64_t eh = k >= 0 ? (uint64_t)oh << k : (uint64_t)(oh >> -k);
        if (k < 0 && ((ow & ((1u << -k) - 1u)) || (oh & ((1u << -k) - 1u)))) continue;
        if (ew == rw && eh == rh) { *s = k; return 1; }
    }
    return 0;
}
/* Levels a replacement view shows for a slot whose original has `glv` levels
 * uploaded: never past the guest's coarsest level (critique C3: the guest's
 * chain end is an implicit clamp), so at most glv + s; at least 1. */
TP_FN uint32_t tp_view_levels(uint32_t rep_levels, uint32_t glv, int s)
{
    int64_t cap = (int64_t)glv + s;
    if (cap < 1) cap = 1;
    uint32_t v = rep_levels < (uint64_t)cap ? rep_levels : (uint32_t)cap;
    return v ? v : 1u;
}

/* ---------------------------------------------------------------------------
 * Sampler LOD with a larger (or smaller) replacement (design 6.5 + critique
 * C3/B9). The backend's sampler code (rsx_d3d12_backend.c samp_code /
 * samp_lod_bits): bit 3 mips on, bit 2 mip linear, bit 53 guest LOD state
 * present with min LOD bits 26-37 and max LOD bits 38-49 (unsigned 4.8, 0xFFF =
 * none). Hardware LOD from derivatives scales with the resource, so a 2^s
 * replacement picks level k + s where the original picked k; only the absolute
 * clamps move. This adds, only when it changes the sampler (so every other
 * code -- and every code with packs off -- stays exactly today's):
 *   bit 63: shifted, bits 59-62: s + 8.
 * (Bits 54-58 are TEX_BORDER's border-colour index in the shadow work's
 * samp_border_bits: the two must never share a bit, or a border index >= 16
 * would read as a shift with packs off.)
 * A mip filter whose LOD state clamps nothing needs no shift (the view's level
 * count, tp_view_levels, already ends the chain where the guest's ends). A
 * non-mip guest filter (level 0 only) with s > 0 and minify = mip becomes a
 * linear-mip filter limited to levels [0, s]: never coarser than the PS3's
 * level 0, never more aliased.
 * -----------------------------------------------------------------------*/
#define TP_SAMP_SHIFTED (1ull << 63)
#define TP_SAMP_S_SHIFT 59
TP_FN uint64_t tp_samp_shift(uint64_t code, int s, int minify_mip)
{
    if (s == 0 || s < -7 || s > 7) return code;
    if (code & 8u) {
        if (!((code >> 53) & 1u)) return code;
        const uint32_t mn = (uint32_t)(code >> 26) & 0xFFFu, mx = (uint32_t)(code >> 38) & 0xFFFu;
        if (mn == 0u && mx == 0xFFFu) return code;
    } else if (!(s > 0 && minify_mip)) return code;
    return code | TP_SAMP_SHIFTED | ((uint64_t)((uint32_t)(s + 8) & 0xFu) << TP_SAMP_S_SHIFT);
}
/* What a shifted code means (samp_write): the absolute min/max LOD and
 * whether a non-mip filter was promoted. Returns 0 for an unshifted code. */
TP_FN int tp_samp_lod(uint64_t code, float* min_lod, float* max_lod, int* promote_mip)
{
    if (!(code & TP_SAMP_SHIFTED)) return 0;
    const int s = (int)((code >> TP_SAMP_S_SHIFT) & 0xFu) - 8;
    *promote_mip = 0;
    if (!(code & 8u)) {                       /* non-mip guest filter, s > 0 */
        *promote_mip = 1; *min_lod = 0.0f; *max_lod = (float)s;
        return 1;
    }
    const uint32_t mn = (uint32_t)(code >> 26) & 0xFFFu, mx = (uint32_t)(code >> 38) & 0xFFFu;
    float a = mn ? (float)mn / 256.0f + (float)s : 0.0f;   /* 0 stays 0: the extra detail is sampled */
    if (a < 0.0f) a = 0.0f;
    float b = mx == 0xFFFu ? 3.402823466e+38f : (float)mx / 256.0f + (float)s;
    if (b < a) b = a;
    *min_lod = a; *max_lod = b;
    return 1;
}

/* ---------------------------------------------------------------------------
 * Mip generation (critique M13: in gamma space by default -- 2011-era chains
 * were box-filtered on the stored values, so this keeps the PS3's distance
 * look; "linear" averages in linear light, an enhancement).
 * -----------------------------------------------------------------------*/
static float tp_srgb_to_lin(float c) { return c <= 0.04045f ? c / 12.92f : powf((c + 0.055f) / 1.055f, 2.4f); }
static float tp_lin_to_srgb(float c) { return c <= 0.0031308f ? c * 12.92f : 1.055f * powf(c, 1.0f / 2.4f) - 0.055f; }
/* One 2x2 box step of an 8-bit image with `ch` channels (1, 2 or 4); in
 * linear mode the first min(ch, 3) channels are averaged in linear light
 * (alpha never). dst is (max(1,w/2)) x (max(1,h/2)), tightly packed. */
TP_FN void tp_mip_down8(const uint8_t* src, uint32_t w, uint32_t h, uint32_t ch, uint8_t* dst, int linear)
{
    static float lut[256]; static int lut_ok;
    if (linear && !lut_ok) { for (int i = 0; i < 256; i++) lut[i] = tp_srgb_to_lin((float)i / 255.0f); lut_ok = 1; }
    const uint32_t dw = w > 1 ? w / 2 : 1, dh = h > 1 ? h / 2 : 1;
    for (uint32_t y = 0; y < dh; y++)
        for (uint32_t x = 0; x < dw; x++) {
            const uint32_t x0 = w > 1 ? 2 * x : 0, x1 = w > 1 ? 2 * x + 1 : 0;
            const uint32_t y0 = h > 1 ? 2 * y : 0, y1 = h > 1 ? 2 * y + 1 : 0;
            const uint8_t* p[4] = { src + ((size_t)y0 * w + x0) * ch, src + ((size_t)y0 * w + x1) * ch,
                                    src + ((size_t)y1 * w + x0) * ch, src + ((size_t)y1 * w + x1) * ch };
            uint8_t* o = dst + ((size_t)y * dw + x) * ch;
            for (uint32_t c = 0; c < ch; c++) {
                if (linear && c < 3 && ch != 2) {
                    const float v = (lut[p[0][c]] + lut[p[1][c]] + lut[p[2][c]] + lut[p[3][c]]) * 0.25f;
                    int q = (int)(tp_lin_to_srgb(v) * 255.0f + 0.5f);
                    o[c] = (uint8_t)(q < 0 ? 0 : q > 255 ? 255 : q);
                } else
                    o[c] = (uint8_t)(((uint32_t)p[0][c] + p[1][c] + p[2][c] + p[3][c] + 2u) / 4u);
            }
        }
}
/* The same for 16-bit channels (R16, R16G16: data, never gamma). */
TP_FN void tp_mip_down16(const uint16_t* src, uint32_t w, uint32_t h, uint32_t ch, uint16_t* dst)
{
    const uint32_t dw = w > 1 ? w / 2 : 1, dh = h > 1 ? h / 2 : 1;
    for (uint32_t y = 0; y < dh; y++)
        for (uint32_t x = 0; x < dw; x++) {
            const uint32_t x0 = w > 1 ? 2 * x : 0, x1 = w > 1 ? 2 * x + 1 : 0;
            const uint32_t y0 = h > 1 ? 2 * y : 0, y1 = h > 1 ? 2 * y + 1 : 0;
            for (uint32_t c = 0; c < ch; c++)
                dst[((size_t)y * dw + x) * ch + c] = (uint16_t)(((uint32_t)src[((size_t)y0 * w + x0) * ch + c] +
                    src[((size_t)y0 * w + x1) * ch + c] + src[((size_t)y1 * w + x0) * ch + c] +
                    src[((size_t)y1 * w + x1) * ch + c] + 2u) / 4u);
        }
}

/* ---------------------------------------------------------------------------
 * BC1/2/3 (DXT1/23/45) decode to RGBA8 -- for dumping a DXT texture as PNG
 * and for the tool. Integer palette, as the backend's TEX_MIPDUMP decoder.
 * -----------------------------------------------------------------------*/
TP_FN void tp_bc_decode(uint8_t* out, uint32_t opitch, const uint8_t* src, uint32_t w, uint32_t h, int bcn)
{
    const uint32_t bb = bcn == 1 ? 8u : 16u, bw = (w + 3u) / 4u;
    for (uint32_t by = 0; by < (h + 3u) / 4u; by++)
        for (uint32_t bx = 0; bx < bw; bx++) {
            const uint8_t* blk = src + ((size_t)by * bw + bx) * bb;
            const uint8_t* cb = bb == 16u ? blk + 8 : blk;
            const uint32_t c0 = (uint32_t)cb[0] | ((uint32_t)cb[1] << 8), c1 = (uint32_t)cb[2] | ((uint32_t)cb[3] << 8);
            uint8_t pal[4][4];
            for (int i = 0; i < 2; i++) {
                const uint32_t c = i ? c1 : c0;
                pal[i][0] = (uint8_t)(((c >> 11) & 31u) * 255u / 31u);
                pal[i][1] = (uint8_t)(((c >> 5) & 63u) * 255u / 63u);
                pal[i][2] = (uint8_t)((c & 31u) * 255u / 31u);
                pal[i][3] = 255;
            }
            const int four = bcn != 1 || c0 > c1;
            for (int c = 0; c < 3; c++) {
                pal[2][c] = (uint8_t)(four ? (2u * pal[0][c] + pal[1][c]) / 3u : (pal[0][c] + pal[1][c]) / 2u);
                pal[3][c] = (uint8_t)(four ? (pal[0][c] + 2u * pal[1][c]) / 3u : 0u);
            }
            pal[2][3] = 255; pal[3][3] = four ? 255 : 0;
            const uint32_t idx = (uint32_t)cb[4] | ((uint32_t)cb[5] << 8) | ((uint32_t)cb[6] << 16) | ((uint32_t)cb[7] << 24);
            uint8_t a8[8] = {0};
            if (bcn == 3) {
                a8[0] = blk[0]; a8[1] = blk[1];
                for (int i = 2; i < 8; i++)
                    a8[i] = (uint8_t)(blk[0] > blk[1] ? ((8 - i) * blk[0] + (i - 1) * blk[1]) / 7
                                                      : (i < 6 ? ((6 - i) * blk[0] + (i - 1) * blk[1]) / 5 : (i == 6 ? 0 : 255)));
            }
            const uint64_t abits = bcn == 3 ? ((uint64_t)blk[2] | ((uint64_t)blk[3] << 8) | ((uint64_t)blk[4] << 16) |
                                               ((uint64_t)blk[5] << 24) | ((uint64_t)blk[6] << 32) | ((uint64_t)blk[7] << 40)) : 0;
            for (uint32_t i = 0; i < 16u; i++) {
                const uint32_t x = bx * 4u + (i & 3u), y = by * 4u + (i >> 2);
                if (x >= w || y >= h) continue;
                uint8_t* p = out + (size_t)y * opitch + (size_t)x * 4u;
                memcpy(p, pal[(idx >> (2u * i)) & 3u], 4);
                if (bcn == 2) p[3] = (uint8_t)(((blk[i >> 1] >> (4u * (i & 1u))) & 15u) * 17u);
                else if (bcn == 3) p[3] = a8[(abits >> (3u * i)) & 7u];
            }
        }
}

/* ---------------------------------------------------------------------------
 * index.jsonl: one JSON object per line, written by the dump; read back by
 * the dump (what was dumped before) and by the pack loader (level-0 hashes).
 * Only flat "key":"string" / "key":number fields are read; a line that does
 * not parse (a torn last line after a crash, critique M9) is skipped.
 * -----------------------------------------------------------------------*/
TP_FN const char* tp_json_find(const char* line, const char* key)
{
    char pat[48];
    const int n = snprintf(pat, sizeof pat, "\"%s\":", key);
    if (n <= 0 || n >= (int)sizeof pat) return NULL;
    const char* p = strstr(line, pat);
    return p ? p + n : NULL;
}
TP_FN int tp_json_str(const char* line, const char* key, char* out, size_t n)
{
    const char* p = tp_json_find(line, key);
    if (!p || *p != '"' || !n) return -1;
    p++;
    size_t i = 0;
    while (*p && *p != '"') {
        if (*p == '\\') { p++; if (!*p) return -1; }
        if (i + 1 >= n) return -1;
        out[i++] = *p++;
    }
    if (*p != '"') return -1;
    out[i] = 0;
    return 0;
}
TP_FN int tp_json_hex64(const char* line, const char* key, uint64_t* v)
{
    char b[24];
    if (tp_json_str(line, key, b, sizeof b) || strlen(b) != 16) return -1;
    uint64_t x = 0;
    for (int i = 0; i < 16; i++) { const int d = tp_hexval((unsigned char)b[i]); if (d < 0) return -1; x = (x << 4) | (uint64_t)d; }
    *v = x;
    return 0;
}
TP_FN int tp_json_int(const char* line, const char* key, long long* v)
{
    const char* p = tp_json_find(line, key);
    if (!p) return -1;
    char* e = NULL;
    const long long x = strtoll(p, &e, 10);
    if (e == p) return -1;
    *v = x;
    return 0;
}

/* ---------------------------------------------------------------------------
 * A set of 64-bit keys (open addressing; key 0 is stored as 1).
 * -----------------------------------------------------------------------*/
typedef struct { uint64_t* k; uint32_t cap, n; } tp_hset;
static uint64_t tp_hset_mix(uint64_t k) { k ^= k >> 33; k *= 0xFF51AFD7ED558CCDull; k ^= k >> 33; return k; }
TP_FN int tp_hset_has(const tp_hset* s, uint64_t k)
{
    if (!s->cap) return 0;
    if (!k) k = 1;
    for (uint32_t i = (uint32_t)tp_hset_mix(k) & (s->cap - 1u); ; i = (i + 1u) & (s->cap - 1u)) {
        if (s->k[i] == k) return 1;
        if (!s->k[i]) return 0;
    }
}
TP_FN int tp_hset_add(tp_hset* s, uint64_t k)   /* 1 = added, 0 = present, -1 = no memory */
{
    if (!k) k = 1;
    if ((s->n + 1u) * 4u >= s->cap * 3u) {
        const uint32_t nc = s->cap ? s->cap * 2u : 1024u;
        uint64_t* nk = (uint64_t*)calloc(nc, sizeof *nk);
        if (!nk) return -1;
        for (uint32_t j = 0; j < s->cap; j++)
            if (s->k[j])
                for (uint32_t i = (uint32_t)tp_hset_mix(s->k[j]) & (nc - 1u); ; i = (i + 1u) & (nc - 1u))
                    if (!nk[i]) { nk[i] = s->k[j]; break; }
        free(s->k); s->k = nk; s->cap = nc;
    }
    for (uint32_t i = (uint32_t)tp_hset_mix(k) & (s->cap - 1u); ; i = (i + 1u) & (s->cap - 1u)) {
        if (s->k[i] == k) return 0;
        if (!s->k[i]) { s->k[i] = k; s->n++; return 1; }
    }
}
TP_FN void tp_hset_free(tp_hset* s) { free(s->k); memset(s, 0, sizeof *s); }

/* ---------------------------------------------------------------------------
 * PARAM.SFO: one string value (the folders are named after TITLE_ID). The
 * format is little-endian: magic "\0PSF", key table @0x08, data table @0x0C,
 * entry count @0x10, 16-byte entries from 0x14 (key offset u16, format u16,
 * length u32, max u32, data offset u32). 0 = found.
 * -----------------------------------------------------------------------*/
TP_FN int tp_sfo_string(const uint8_t* d, size_t n, const char* key, char* out, size_t on)
{
    if (n < 0x14 || n > (1u << 20) || !on || d[0] != 0 || d[1] != 'P' || d[2] != 'S' || d[3] != 'F') return -1;
    const uint32_t kt = tp_rd32le(d + 8), dt = tp_rd32le(d + 12), cnt = tp_rd32le(d + 16);
    for (uint32_t i = 0; i < cnt && i < 4096u; i++) {
        const uint64_t e = 0x14u + (uint64_t)i * 0x10u;
        if (e + 0x10u > n) break;
        const uint32_t ko = (uint32_t)d[e] | ((uint32_t)d[e + 1] << 8);
        const uint32_t len = tp_rd32le(d + e + 4), dof = tp_rd32le(d + e + 12);
        const uint64_t ka = (uint64_t)kt + ko;
        if (ka >= n) continue;
        const size_t kmax = n - (size_t)ka;
        if (strnlen((const char*)d + ka, kmax) == kmax || strcmp((const char*)d + ka, key)) continue;
        const uint64_t da = (uint64_t)dt + dof;
        if (da >= n) return -1;
        size_t c = len; if (c > n - (size_t)da) c = n - (size_t)da;
        if (c >= on) c = on - 1;
        memcpy(out, d + da, c); out[c] = 0;
        out[strnlen(out, c)] = 0;
        return out[0] ? 0 : -1;
    }
    return -1;
}

/* The dump's "already written" key: the hash and the decoder version. */
static uint64_t tp_dump_key(uint64_t hash) { return hash ^ ((uint64_t)TP_DECODER_VERSION * 0x9E3779B97F4A7C15ull); }

#endif /* PS3RECOMP_RSX_TEXPACK_H */
