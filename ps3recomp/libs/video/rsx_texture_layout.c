/*
 * ps3recomp - RSX texture layout (see rsx_texture_layout.h)
 */
#include "rsx_texture_layout.h"

#include <stdlib.h>   /* getenv, atoi */
#include <string.h>   /* memcpy       */

u32 rsx_log2_ceil(u32 v)
{
    u32 l = 0;
    while ((1u << l) < v) l++;
    return l;
}

u32 rsx_swizzle_offset(u32 x, u32 y, u32 log2w, u32 log2h)
{
    u32 off = 0, shift = 0;
    while (log2w && log2h) {
        off |= (x & 1u) << shift; x >>= 1; shift++;
        off |= (y & 1u) << shift; y >>= 1; shift++;
        log2w--; log2h--;
    }
    off |= (x | y) << shift;     /* only one of x/y still has bits */
    return off;
}

int rsx_texture_format_known(u32 rsx_fmt)
{
    switch (rsx_fmt & 0x9Fu) {
    case 0x81: case 0x82: case 0x83: case 0x84: case 0x85: case 0x86: case 0x87: case 0x88:
    case 0x8B: case 0x8D: case 0x8E: case 0x8F:
    case 0x90: case 0x91: case 0x92: case 0x93: case 0x94: case 0x95:
    case 0x97: case 0x98: case 0x99: case 0x9A: case 0x9B: case 0x9C: case 0x9D: case 0x9E: case 0x9F:
        return 1;
    default:
        return 0;
    }
}

int rsx_texture_format_is_depth(u32 rsx_fmt)
{
    const u32 b = rsx_fmt & 0x9Fu;
    return b >= 0x90u && b <= 0x93u;
}

void rsx_texture_layout(u32 rsx_fmt, u32 w, u32 h, rsx_tex_layout* out)
{
    rsx_texture_layout_pitched(rsx_fmt, w, h, 0, out);
}

void rsx_texture_layout_pitched(u32 rsx_fmt, u32 w, u32 h, u32 pitch,
                                rsx_tex_layout* out)
{
    if (!out) return;

    /* Format classes (base = fmt & 0x9F, masking off the LN/UN flag bits).
     * The LBP loading screen exercises the first group: 0x85 A8R8G8B8
     * (swizzled UI art), 0x8B G8B8 (the 1024x2048 linear font atlas -- without
     * it no text renders at all), 0x86/87/88 DXT1/23/45 (512x512 detail and
     * LUT layers bound on every draw). The rest are what the live draw engine
     * reached for once a real title's frame was being drawn. */
    u32 basef = rsx_fmt & 0x9Fu;
    u32 src_bpp = 1, dst_bpp = 1;
    int pair422 = 0;     /* two texels per 32-bit word */

    out->base_format    = basef;
    out->compressed     = 0;
    out->block_bytes    = 0;
    out->fmt            = RSX_TEXFMT_R8;

    switch (basef) {
    /* B8: one byte. (Also the fallback below for anything unrecognised.) */
    case 0x81: break;
    /* Four bytes, A,R,G,B. D8R8G8B8 is the same image with no alpha channel:
     * the byte is there but means nothing, so the decode forces it to one
     * rather than letting whatever the guest left behind modulate a draw. */
    case 0x85: case 0x9E:
        out->fmt = RSX_TEXFMT_R8G8B8A8; src_bpp = dst_bpp = 4; break;
    /* Two 8-bit channels, kept as stored: G8B8 (0x8B), COMPRESSED_HILO8
     * (0x98) and COMPRESSED_HILO_S8 (0x99, whose bytes are two's complement --
     * a backend samples it through a signed view). Which lane reads which
     * byte is the crossbar's business (rsx_texture_component_remap). These
     * used to be listed as 0x8C / 0x8D, which are not HILO: libgcm numbers
     * HILO8 / HILO_S8 24 / 25 (0x98 / 0x99), and 0x8D is B8R8_G8R8. */
    case 0x8B: case 0x98: case 0x99:
        out->fmt = RSX_TEXFMT_R8G8;     src_bpp = dst_bpp = 2; break;
    /* 4:2:2 pairs, COMPRESSED_B8R8_G8R8 (0x8D) and COMPRESSED_R8B8_R8G8
     * (0x8E): one 32-bit word holds two texels that share B and G and each
     * have their own R, so a row is ceil(w / 2) words. Unpacked to RGBA8.
     * Never swizzled (libgcm defines both with the LN bit, 0xAD / 0xAE). */
    case 0x8D: case 0x8E:
        out->fmt = RSX_TEXFMT_R8G8B8A8; src_bpp = 2; dst_bpp = 4; pair422 = 1; break;
    /* Packed 16-bit colour: two source bytes unpacked to four host ones.
     * R6G5B5 (0x8F) is one of them, red six bits wide. */
    case 0x82: case 0x83: case 0x84: case 0x8F: case 0x97: case 0x9D:
        out->fmt = RSX_TEXFMT_R8G8B8A8; src_bpp = 2; dst_bpp = 4; break;
    case 0x86: out->fmt = RSX_TEXFMT_BC1; out->compressed = 1; out->block_bytes = 8;  break;
    case 0x87: out->fmt = RSX_TEXFMT_BC2; out->compressed = 1; out->block_bytes = 16; break;
    case 0x88: out->fmt = RSX_TEXFMT_BC3; out->compressed = 1; out->block_bytes = 16; break;
    /* Depth read as colour. Both sample as a single red channel: a shader
     * reading one of these wants the depth value, and spreading it across RGB
     * would only make the crossbar's job ambiguous. DEPTH24_D8's 24-bit
     * integer has no host format, so it is normalised into a float, which is
     * exact -- 24 bits fit a float32 mantissa. The float depth formats have no
     * host format either and become float32 too: DEPTH24_D8_FLOAT (0x91) is
     * an unsigned float with an 8-bit exponent and a 16-bit mantissa in the
     * top 24 bits, DEPTH16_FLOAT (0x93) one with a 4-bit exponent (bias 16)
     * and a 12-bit mantissa (RPCS3 TextureUtils get_depth_clear_value). */
    case 0x90: case 0x91: out->fmt = RSX_TEXFMT_R32F;  src_bpp = dst_bpp = 4; break;
    case 0x93: out->fmt = RSX_TEXFMT_R32F;  src_bpp = 2; dst_bpp = 4; break;
    case 0x92: case 0x94:
        out->fmt = RSX_TEXFMT_R16;      src_bpp = dst_bpp = 2; break;
    case 0x95: out->fmt = RSX_TEXFMT_R16G16; src_bpp = dst_bpp = 4; break;
    /* Float render targets sampled back as textures. Host formats take these
     * bit for bit; only the guest's big-endian component order changes. */
    case 0x9A: out->fmt = RSX_TEXFMT_R16G16B16A16F; src_bpp = dst_bpp = 8;  break;
    case 0x9B: out->fmt = RSX_TEXFMT_R32G32B32A32F; src_bpp = dst_bpp = 16; break;
    case 0x9C: out->fmt = RSX_TEXFMT_R32F;   src_bpp = dst_bpp = 4; break;
    case 0x9F: out->fmt = RSX_TEXFMT_R16G16F; src_bpp = dst_bpp = 4; break;
    default:   break;   /* R8, one byte per texel -- the pre-existing fallback */
    }

    if (out->compressed) {
        /* Compressed data is stored as linear rows of 4x4 blocks, and is never
         * Morton-swizzled on RSX. */
        out->bytes_per_texel = 0;
        out->swizzled = 0;
        out->row_bytes = ((w + 3u) / 4u) * out->block_bytes;
        out->rows      = (h + 3u) / 4u;
        out->dst_bytes_per_texel = 0;
        out->dst_row_bytes       = out->row_bytes;
    } else {
        /* Swizzled unless the LN bit is set. The hardware requires power-of-two
         * dimensions to swizzle, so a NPOT image is linear regardless. */
        out->swizzled  = !(rsx_fmt & 0x20u) && !pair422 &&
                         w && h &&
                         (w & (w - 1u)) == 0u && (h & (h - 1u)) == 0u;
        out->bytes_per_texel = src_bpp;
        out->row_bytes = pair422 ? ((w + 1u) / 2u) * 4u : w * src_bpp;
        /* A swizzled image has no rows to space out, so the pitch register
         * only applies to a linear one. */
        if (pitch > out->row_bytes && (rsx_fmt & 0x20u))
            out->row_bytes = pitch;
        out->rows      = h;
        out->dst_bytes_per_texel = dst_bpp;
        out->dst_row_bytes       = w * dst_bpp;
    }

    out->face_bytes = out->row_bytes * out->rows;
}

u32 rsx_texture_level_count(u32 w, u32 h, u32 levels)
{
    if (!w || !h) return 0;
    if (levels == 0) levels = 1;
    if (levels > RSX_MAX_TEXTURE_LEVELS) levels = RSX_MAX_TEXTURE_LEVELS;
    /* floor(log2(max(w, h))) + 1: the halvings down to 1x1 */
    u32 m = w > h ? w : h, n = 1;
    while (m > 1u) { m >>= 1; n++; }
    return levels < n ? levels : n;
}

u32 rsx_texture_uniform_pitch(u32 rsx_fmt, u32 w, u32 h, u32 pitch)
{
    if (!(rsx_fmt & 0x20u) || !pitch || !w || !h) return 0;
    rsx_tex_layout tl;
    rsx_texture_layout(rsx_fmt, w, h, &tl);
    /* LN set is never swizzled; a pitch narrower than level 0's packed row
     * cannot describe the image (the hardware would read rows overlapping),
     * so the levels stay packed as before. */
    return pitch >= tl.row_bytes ? pitch : 0;
}

u32 rsx_texture_mip_chain(u32 rsx_fmt, u32 w, u32 h, u32 levels, u32 pitch,
                          rsx_tex_level* out)
{
    if (!out || !w || !h) return 0;
    levels = rsx_texture_level_count(w, h, levels);
    /* A LINEAR texture (LN set) steps every level's rows by the one pitch
     * register, as NV40-class hardware does with its LINEAR flag (nouveau's
     * nv30 "uniform_pitch" miptrees; RPCS3's padded_row layout); swizzled and
     * LN-clear compressed images have no pitch and pack each level at its own
     * size. */
    const u32 upitch = rsx_texture_uniform_pitch(rsx_fmt, w, h, pitch);

    u32 mw = w, mh = h, off = 0, n = 0;
    while (n < levels) {
        rsx_tex_level* lv = &out[n];
        lv->w = mw; lv->h = mh; lv->offset = off;
        rsx_texture_layout(rsx_fmt, mw, mh, &lv->tl);
        /* Swizzling is the texture's, not a level's: a non-power-of-two
         * level 0 is read linearly, and so are its levels, even one that
         * halves down to a power of two (5x8 -> 2x4). */
        if (n && !out[0].tl.swizzled && lv->tl.swizzled) {
            lv->tl.swizzled = 0;
        }
        if (upitch) {
            lv->tl.row_bytes  = upitch;
            lv->tl.face_bytes = upitch * lv->tl.rows;
        }
        off += lv->tl.face_bytes;
        n++;
        if (mw > 1) mw >>= 1;
        if (mh > 1) mh >>= 1;
    }
    return n;
}

u32 rsx_texture_cube_face_stride(u32 rsx_fmt, u32 w, u32 h, u32 levels,
                                 u32 pitch)
{
    rsx_tex_level lv[RSX_MAX_TEXTURE_LEVELS];
    const u32 n = rsx_texture_mip_chain(rsx_fmt, w, h, levels, pitch, lv);
    if (!n) return 0;
    const u32 total = lv[n - 1].offset + lv[n - 1].tl.face_bytes;
    /* Faces of a swizzled or block-packed texture start 128-byte aligned; a
     * linear (LN) one's follow each other directly. */
    return (rsx_fmt & 0x20u) ? total : ((total + 127u) & ~127u);
}

int rsx_texture_argb_is_rgba(void)
{
    static int cached = -1;
    if (cached < 0) {
        const char* e = getenv("TEX_RGBA");
        cached = e ? atoi(e) : 0;
    }
    return cached;
}

/* A 5- or 6-bit field widened to 8 bits, and a 4-bit one, exactly as the live
 * draw engine's decode_texel widens them. */
static u8 expand5(u32 v) { return (u8)(v * 255u / 31u); }
static u8 expand6(u32 v) { return (u8)(v * 255u / 63u); }
static u8 expand4(u32 v) { return (u8)(v * 17u); }

/* Guest half-words and words are big-endian. */
static u32 be16(const u8* p) { return ((u32)p[0] << 8) | p[1]; }
static u32 be32(const u8* p)
{
    return ((u32)p[0] << 24) | ((u32)p[1] << 16) | ((u32)p[2] << 8) | p[3];
}

/* `n` components of `width` bytes, big-endian in guest memory and
 * little-endian on every host this runs on. */
static void swap_components(u8* d, const u8* s, u32 n, u32 width)
{
    for (u32 c = 0; c < n; c++)
        for (u32 b = 0; b < width; b++)
            d[c * width + b] = s[c * width + (width - 1u - b)];
}

/* One source texel at `s` to one host texel at `d`, which receives
 * tl->dst_bytes_per_texel bytes. */
static void decode_texel(const rsx_tex_layout* tl, const u8* s, u8* d,
                         int argb_as_rgba)
{
    switch (tl->base_format) {
    case 0x85:            /* A8R8G8B8 */
    case 0x9E:            /* D8R8G8B8: the alpha byte is not a channel */
        if (argb_as_rgba) {
            d[0] = s[0]; d[1] = s[1]; d[2] = s[2]; d[3] = s[3];
        } else {
            /* guest A,R,G,B -> host R,G,B,A */
            d[0] = s[1]; d[1] = s[2]; d[2] = s[3]; d[3] = s[0];
        }
        if (tl->base_format == 0x9E) d[3] = 255;
        return;

    /* Packed 16-bit colour. RSX numbers these fields from the high bit of a
     * big-endian half-word, so the half-word is read that way and each field
     * widened to a byte. */
    case 0x82: case 0x9D: {   /* A1R5G5B5, and D1R5G5B5 with no alpha */
        const u32 v = be16(s);
        d[0] = expand5((v >> 10) & 0x1Fu);
        d[1] = expand5((v >>  5) & 0x1Fu);
        d[2] = expand5( v        & 0x1Fu);
        d[3] = (tl->base_format == 0x9D) ? 255u
             : (u8)((v & 0x8000u) ? 255u : 0u);
        return;
    }
    case 0x83: {              /* A4R4G4B4 */
        const u32 v = be16(s);
        d[0] = expand4((v >> 8) & 0xFu);
        d[1] = expand4((v >> 4) & 0xFu);
        d[2] = expand4( v       & 0xFu);
        d[3] = expand4((v >> 12) & 0xFu);
        return;
    }
    case 0x84: {              /* R5G6B5 */
        const u32 v = be16(s);
        d[0] = expand5((v >> 11) & 0x1Fu);
        d[1] = expand6((v >>  5) & 0x3Fu);
        d[2] = expand5( v        & 0x1Fu);
        d[3] = 255;
        return;
    }
    case 0x97: {              /* R5G5B5A1: alpha is the LOW bit, not the high */
        const u32 v = be16(s);
        d[0] = expand5((v >> 11) & 0x1Fu);
        d[1] = expand5((v >>  6) & 0x1Fu);
        d[2] = expand5((v >>  1) & 0x1Fu);
        d[3] = (u8)((v & 1u) ? 255u : 0u);
        return;
    }

    case 0x8F: {              /* R6G5B5: red is the top SIX bits */
        const u32 v = be16(s);
        d[0] = expand6((v >> 10) & 0x3Fu);
        d[1] = expand5((v >>  5) & 0x1Fu);
        d[2] = expand5( v        & 0x1Fu);
        d[3] = 255;
        return;
    }

    case 0x90: {              /* DEPTH24_D8: depth in the top 24 bits */
        const float f = (float)(be32(s) >> 8) / 16777215.0f;
        memcpy(d, &f, sizeof f);
        return;
    }
    case 0x91: {              /* DEPTH24_D8_FLOAT: unsigned e8m16 in the top 24 bits */
        const u32 bits = (be32(s) >> 8) << 7;     /* float32 with the sign clear */
        memcpy(d, &bits, sizeof bits);
        return;
    }
    case 0x93: {              /* DEPTH16_FLOAT: unsigned e4m12, exponent bias 16 */
        const u32 bits = (be16(s) << 11) & 0x07FFF800u;
        float f;
        memcpy(&f, &bits, sizeof f);
        f *= 2596148429267413814265248164610048.0f;   /* 2^111: bias 127 -> 16 */
        memcpy(d, &f, sizeof f);
        return;
    }

    default:
        break;
    }

    /* Everything left keeps its bits. One byte per component needs nothing
     * done to it; wider components are swapped out of big-endian. */
    switch (tl->fmt) {
    case RSX_TEXFMT_R16:             swap_components(d, s, 1, 2); return;
    case RSX_TEXFMT_R16G16:
    case RSX_TEXFMT_R16G16F:         swap_components(d, s, 2, 2); return;
    case RSX_TEXFMT_R16G16B16A16F:   swap_components(d, s, 4, 2); return;
    case RSX_TEXFMT_R32F:            swap_components(d, s, 1, 4); return;
    case RSX_TEXFMT_R32G32B32A32F:   swap_components(d, s, 4, 4); return;
    default:
        for (u32 b = 0; b < tl->dst_bytes_per_texel; b++) d[b] = s[b];
        return;
    }
}

/* Widest image the table-driven decode below handles (the hardware maximum);
 * anything wider takes the per-texel loop. */
#define RSX_DECODE_MAX_DIM 4096u

/* Linear A8R8G8B8 / D8R8G8B8 with pshufb (SSSE3; the build uses -msse4.1,
 * otherwise only the portable loops are built). Every texel is the same byte
 * permutation -- A,R,G,B -> R,G,B,A, or none with argb_as_rgba -- and for
 * D8R8G8B8 the alpha byte forced to 255, so 4 texels are one shuffle and one
 * or. Images a title rewrites every frame and re-uploads are typically this
 * (NV3089 writes linear 32-bit copies: inFamous 2's are 1280x720), and the
 * table loop in rsx_texture_decode ran at 10-16 GB/s into the upload heap,
 * against ~31 GB/s for this (and for a plain row copy). Byte-identical to
 * that loop and to the per-texel one (wider images). A function of its own
 * so the decoder it bypasses is left as it was. TEX_DECODE_SIMD=0 disables. */
#if defined(__SSSE3__) || defined(__SSE4_1__) || defined(__AVX__)
#include <tmmintrin.h>
#define RSX_DECODE_PSHUFB 1
static int rsx_decode_simd_on(void)
{
    static int v = -1;   /* idempotent: callers on several threads agree */
    if (v < 0) { const char* e = getenv("TEX_DECODE_SIMD"); v = (e && *e == '0') ? 0 : 1; }
    return v;
}
#if defined(__clang__) || defined(__GNUC__)
__attribute__((noinline))
#endif
static void decode_argb32_linear(u8* d, u32 dst_pitch, const u8* src, u32 w, u32 h,
                                 u32 row_bytes, int d8, int argb_as_rgba)
{
    const __m128i m = argb_as_rgba
        ? _mm_setr_epi8(0, 1, 2, 3, 4, 5, 6, 7, 8, 9, 10, 11, 12, 13, 14, 15)
        : _mm_setr_epi8(1, 2, 3, 0, 5, 6, 7, 4, 9, 10, 11, 8, 13, 14, 15, 12);
    const u32 or_a = d8 ? 0xFF000000u : 0u;
    const __m128i o = _mm_set1_epi32((int)or_a);
    for (u32 y = 0; y < h; y++) {
        u8* drow = d + (size_t)y * dst_pitch;
        const u8* srow = src + (size_t)y * row_bytes;
        u32 x = 0;
        for (; x + 16u <= w; x += 16u) {
            const __m128i a = _mm_loadu_si128((const __m128i*)(srow + (size_t)x * 4u));
            const __m128i b = _mm_loadu_si128((const __m128i*)(srow + (size_t)x * 4u + 16));
            const __m128i c = _mm_loadu_si128((const __m128i*)(srow + (size_t)x * 4u + 32));
            const __m128i e = _mm_loadu_si128((const __m128i*)(srow + (size_t)x * 4u + 48));
            _mm_storeu_si128((__m128i*)(drow + (size_t)x * 4u),      _mm_or_si128(_mm_shuffle_epi8(a, m), o));
            _mm_storeu_si128((__m128i*)(drow + (size_t)x * 4u + 16), _mm_or_si128(_mm_shuffle_epi8(b, m), o));
            _mm_storeu_si128((__m128i*)(drow + (size_t)x * 4u + 32), _mm_or_si128(_mm_shuffle_epi8(c, m), o));
            _mm_storeu_si128((__m128i*)(drow + (size_t)x * 4u + 48), _mm_or_si128(_mm_shuffle_epi8(e, m), o));
        }
        for (; x + 4u <= w; x += 4u)
            _mm_storeu_si128((__m128i*)(drow + (size_t)x * 4u),
                _mm_or_si128(_mm_shuffle_epi8(_mm_loadu_si128((const __m128i*)(srow + (size_t)x * 4u)), m), o));
        for (; x < w; x++) {
            u32 v;
            memcpy(&v, srow + (size_t)x * 4u, 4);
            if (!argb_as_rgba) v = (v >> 8) | (v << 24);
            v |= or_a;
            memcpy(drow + (size_t)x * 4u, &v, 4);
        }
    }
}
#endif

void rsx_texture_decode(void* dst, u32 dst_pitch,
                        const u8* src, u32 w, u32 h,
                        const rsx_tex_layout* tl, int argb_as_rgba)
{
    if (!dst || !src || !tl || !w || !h) return;

    u8* d = (u8*)dst;

    if (tl->compressed) {
        /* BC1/2/3 are bit-identical to DXT1/23/45, so the payload is copied
         * rather than converted -- only the row stride changes. A linear
         * mip level (rsx_texture_mip_chain) steps its source block rows by the
         * pitch register, wider than the blocks it copies. */
        for (u32 y = 0; y < tl->rows; y++)
            memcpy(d + (size_t)y * dst_pitch,
                   src + (size_t)y * tl->row_bytes, tl->dst_row_bytes);
        return;
    }

    const u32 l2w = rsx_log2_ceil(w), l2h = rsx_log2_ceil(h);
    const u32 sbpp = tl->bytes_per_texel, dbpp = tl->dst_bytes_per_texel;

    /* 4:2:2 pairs: one 32-bit word per two texels, linear rows (never
     * swizzled). The format names list the word's bytes from the most
     * significant, which is the first in memory: B8R8_G8R8 is B, R0, G, R1 and
     * R8B8_R8G8 is R0, B, R1, G (RPCS3 TextureUtils, the B8R8_G8R8 and
     * R8B8_R8G8 upload cases). Texel 2k takes R0, texel 2k + 1 takes R1, both
     * the word's B and G; alpha is one. */
    if (tl->base_format == 0x8D || tl->base_format == 0x8E) {
        const int br = tl->base_format == 0x8D;
        for (u32 y = 0; y < h; y++) {
            u8* drow = d + (size_t)y * dst_pitch;
            const u8* srow = src + (size_t)y * tl->row_bytes;
            for (u32 x = 0; x < w; x++) {
                const u8* q = srow + (size_t)(x >> 1) * 4u;
                u8* t = drow + (size_t)x * 4u;
                t[0] = br ? q[(x & 1u) ? 3 : 1] : q[(x & 1u) ? 2 : 0];   /* R */
                t[1] = br ? q[2] : q[3];                               /* G */
                t[2] = br ? q[0] : q[1];                               /* B */
                t[3] = 255;
            }
        }
        return;
    }

    /* R8 and R8G8 reach the host byte for byte. A linear one is then a
     * straight row copy, which is worth keeping as a separate path: it is the
     * common case (Bink video planes, the G8B8 font atlas) and by far the
     * faster one. G8B8's channel placement is the sampler's component remap,
     * not this. */
    if ((tl->fmt == RSX_TEXFMT_R8 || tl->fmt == RSX_TEXFMT_R8G8) && !tl->swizzled) {
        for (u32 y = 0; y < h; y++)
            memcpy(d + (size_t)y * dst_pitch,
                   src + (size_t)y * tl->row_bytes, (size_t)w * sbpp);
        return;
    }

#ifdef RSX_DECODE_PSHUFB
    if (!tl->swizzled && (tl->base_format == 0x85 || tl->base_format == 0x9E) &&
        sbpp == 4 && dbpp == 4 && rsx_decode_simd_on()) {
        decode_argb32_linear(d, dst_pitch, src, w, h, tl->row_bytes,
                             tl->base_format == 0x9E, argb_as_rgba);
        return;
    }
#endif

    /* Morton order interleaves the low bits of x and y, so a swizzled image
     * has to be walked texel by texel; so does anything the host cannot take
     * as stored.
     *
     * The interleave puts x's bits and y's bits in disjoint positions (for
     * in-range coordinates the axis with bits left over owns everything above
     * the interleaved part), so a texel's Morton index is xo[x] + the row's
     * part, with the x table filled once per image. Recomputing it per texel
     * bit by bit, plus a format switch per texel, was most of the cost of
     * uploading a swizzled A8R8G8B8 texture. Output is byte-identical to the
     * per-texel loop below, which stays for images wider than the table.
     * (The table is on the stack, 16 KB: this runs on more than one thread --
     * the D3D12 and null backends and the draw engine all call it.) */
    if (w <= RSX_DECODE_MAX_DIM) {
        u32 xo[RSX_DECODE_MAX_DIM];
        for (u32 x = 0; x < w; x++)
            xo[x] = tl->swizzled ? rsx_swizzle_offset(x, 0, l2w, l2h) * sbpp : x * sbpp;
#define RSX_DECODE_ROW(y) (src + (tl->swizzled ? (size_t)rsx_swizzle_offset(0, (y), l2w, l2h) * sbpp \
                                                : (size_t)(y) * tl->row_bytes))
        /* A8R8G8B8 / D8R8G8B8: guest A,R,G,B read as one little-endian word
         * is A | R<<8 | G<<16 | B<<24, and R,G,B,A is that rotated right by 8. */
        if ((tl->base_format == 0x85 || tl->base_format == 0x9E) && sbpp == 4 && dbpp == 4) {
            const u32 or_a = (tl->base_format == 0x9E) ? 0xFF000000u : 0u;
            const u32 keep = (tl->base_format == 0x9E) ? 0x00FFFFFFu : 0xFFFFFFFFu;
            for (u32 y = 0; y < h; y++) {
                u8* drow = d + (size_t)y * dst_pitch;
                const u8* srow = RSX_DECODE_ROW(y);
                for (u32 x = 0; x < w; x++) {
                    u32 v;
                    memcpy(&v, srow + xo[x], 4);
                    if (!argb_as_rgba) v = (v >> 8) | (v << 24);
                    v = (v & keep) | or_a;
                    memcpy(drow + (size_t)x * 4u, &v, 4);
                }
            }
            return;
        }
        /* One- and two-byte texels the host takes as stored (B8 and the
         * unrecognised-format fallback; G8B8 and the HILO pair). */
        if ((tl->fmt == RSX_TEXFMT_R8 && sbpp == 1 && dbpp == 1) ||
            (tl->fmt == RSX_TEXFMT_R8G8 && sbpp == 2 && dbpp == 2)) {
            for (u32 y = 0; y < h; y++) {
                u8* drow = d + (size_t)y * dst_pitch;
                const u8* srow = RSX_DECODE_ROW(y);
                if (sbpp == 1) for (u32 x = 0; x < w; x++) drow[x] = srow[xo[x]];
                else for (u32 x = 0; x < w; x++) memcpy(drow + (size_t)x * 2u, srow + xo[x], 2);
            }
            return;
        }
        for (u32 y = 0; y < h; y++) {
            u8* drow = d + (size_t)y * dst_pitch;
            const u8* srow = RSX_DECODE_ROW(y);
            for (u32 x = 0; x < w; x++)
                decode_texel(tl, srow + xo[x], drow + (size_t)x * dbpp, argb_as_rgba);
        }
#undef RSX_DECODE_ROW
        return;
    }
    for (u32 y = 0; y < h; y++) {
        u8* drow = d + (size_t)y * dst_pitch;
        for (u32 x = 0; x < w; x++) {
            const u8* s = tl->swizzled
                ? src + (size_t)rsx_swizzle_offset(x, y, l2w, l2h) * sbpp
                : src + (size_t)y * tl->row_bytes + (size_t)x * sbpp;
            decode_texel(tl, s, drow + (size_t)x * dbpp, argb_as_rgba);
        }
    }
}

u32 rsx_texture_decoded_control1(u32 control1, u32 rsx_fmt)
{
    if (!(control1 & 0xFFFFu)) control1 |= 0xAAE4u;   /* unset -> identity */
    const u32 order = (control1 >> 16) & 1u;          /* GCM_TEXTURE_REMAP_ORDER: XYXY 0, XXXY 1 */
    u32 lo = control1 & 0xFFu;
    switch (rsx_fmt & 0x9Fu) {
    /* Float formats: no crossbar ("cannot be remapped on real hardware",
     * RPCS3 decoded_remap). */
    case 0x9A: case 0x9B: case 0x9C:
        lo = 0xE4u; break;
    case 0x9F:
        lo = order ? 0x56u : 0x66u; break;
    /* 16-bit blocks: only "as stored" and "blocks swapped" exist, plus the two
     * broadcasts. */
    case 0x94: case 0x95: case 0x98: case 0x99:
        switch (lo) {
        case 0xE4u: lo = order ? 0x56u : 0x66u; break;
        case 0x4Eu: lo = order ? 0xA9u : 0x99u; break;
        case 0xEEu: lo = 0xAAu; break;
        case 0x44u: lo = 0x55u; break;
        default: break;
        }
        break;
    default:
        break;
    }
    return (control1 & ~0xFFu) | lo;
}

void rsx_texture_component_remap(u32 control1, u32 rsx_fmt, u8 out[4])
{
    if (!out) return;

    /* Source codes index the presented vector {A,R,G,B}. The uploaded resource
     * holds R,G,B,A at components 0..3, so for the four-channel formats A is
     * component 3 and R,G,B are 0,1,2 -- that is what lanes_argb says. The
     * others present what they have (see the header): G8B8 and Y16_X16
     * {G,R,G,R}, HILO and Y16_X16_FLOAT {R,G,R,G}, X16 {R,1,R,1}, B8
     * {1,R,R,R}, depth and X32_FLOAT {R,R,R,R}. */
    static const u8 lanes_argb[4] = {3, 0, 1, 2};
    static const u8 lanes_g8b8[4] = {1, 0, 1, 0};
    static const u8 lanes_rgrg[4] = {0, 1, 0, 1};
    static const u8 lanes_x16[4]  = {0, RSX_REMAP_ONE, 0, RSX_REMAP_ONE};
    static const u8 lanes_b8[4]   = {RSX_REMAP_ONE, 0, 0, 0};
    static const u8 lanes_rrrr[4] = {0, 0, 0, 0};
    const u8* src2res;
    switch (rsx_fmt & 0x9Fu) {
    case 0x81: src2res = lanes_b8; break;
    case 0x8B: case 0x95: src2res = lanes_g8b8; break;
    case 0x98: case 0x99: case 0x9F: src2res = lanes_rgrg; break;
    case 0x94: src2res = lanes_x16; break;
    case 0x90: case 0x91: case 0x92: case 0x93: case 0x9C: src2res = lanes_rrrr; break;
    default: src2res = lanes_argb; break;
    }

    control1 = rsx_texture_decoded_control1(control1, rsx_fmt);

    /* i runs A, R, G, B -- the crossbar's field order, LSB first. */
    for (int i = 0; i < 4; i++) {
        u32 s  = (control1 >> (i * 2)) & 3u;
        u32 op = (control1 >> (8 + i * 2)) & 3u;
        out[i] = (op == 0) ? (u8)RSX_REMAP_ZERO
               : (op == 1) ? (u8)RSX_REMAP_ONE
                           : src2res[s];
    }
}

u32 rsx_texture_format_features(u32 rsx_fmt)
{
    switch (rsx_fmt & 0x9Fu) {
    /* the base formats: everything applies */
    case 0x81: case 0x82: case 0x83: case 0x84: case 0x85: case 0x86: case 0x87: case 0x88:
    case 0x8B: case 0x8D: case 0x8E: case 0x8F: case 0x97: case 0x9D: case 0x9E:
        return RSX_TEXFEAT_SIGNED | RSX_TEXFEAT_GAMMA | RSX_TEXFEAT_BIASED;
    /* depth: gamma or a signed read hangs the GPU */
    case 0x90: case 0x91: case 0x92: case 0x93:
        return RSX_TEXFEAT_BIASED;
    case 0x94: return RSX_TEXFEAT_BIASED | RSX_TEXFEAT_16BIT;                       /* X16 */
    case 0x95: return RSX_TEXFEAT_SIGNED | RSX_TEXFEAT_BIASED | RSX_TEXFEAT_16BIT;  /* Y16_X16 */
    case 0x98: return RSX_TEXFEAT_BIASED;                                           /* HILO8 */
    default:   return 0;   /* HILO_S8, the float formats, unknown */
    }
}

void rsx_texture_texproc(u32 rsx_fmt, u32 control1, u32 address, u32 filter,
                         rsx_texproc_ctl* out)
{
    if (!out) return;
    memset(out, 0, sizeof *out);
    if (rsx_texture_format_is_depth(rsx_fmt)) {
        /* Compared (zfunc 1-7) or read as a value (0); filtered by the unit's
         * minification filter: NEAREST (1), NEAREST_MIPMAP_* (3, 5) take the
         * nearest texel, everything else blends the 2x2 footprint. */
        const u32 mn = (filter >> 16) & 0xFFu;
        out->depth = 1;
        out->zfunc = (address >> 28) & 0xFu;
        out->zlinear = !(mn == 1u || mn == 3u || mn == 5u);
        return;
    }
    const u32 feat = rsx_texture_format_features(rsx_fmt);
    const u32 dc = rsx_texture_decoded_control1(control1, rsx_fmt);
    const u32 sa = (filter >> 28) & 0xFu;      /* presented lanes A,R,G,B = bits 0-3 */
    u32 live = 0, sx = 0;                      /* outputs R,G,B,A = bits 0-3 */
    for (u32 i = 0; i < 4u; i++) {             /* crossbar fields A,R,G,B */
        const u32 op = (dc >> (8u + i * 2u)) & 3u, s = (dc >> (i * 2u)) & 3u;
        const u32 ob = i == 0u ? 8u : 1u << (i - 1u);
        if (op >= 2u) {
            live |= ob;
            if ((sa >> s) & 1u) sx |= ob;
        }
    }
    out->sext   = (feat & RSX_TEXFEAT_SIGNED) ? sx : 0u;
    out->sext16 = out->sext && (feat & RSX_TEXFEAT_16BIT);
    out->gamma  = (feat & RSX_TEXFEAT_GAMMA) ? ((address >> 20) & 0xFu) & ~out->sext : 0u;
    out->expand = ((feat & RSX_TEXFEAT_BIASED) && ((address >> 12) & 0xFu) == 1u)
                ? live & ~(out->sext | out->gamma) : 0u;
}
