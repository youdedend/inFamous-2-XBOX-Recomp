/*
 * ps3recomp - self-contained tests for RSX texture layout
 *
 * Build and run directly, no framework:
 *   cc -I include -I libs/video -o /tmp/t libs/video/tests/test_texture_layout.c \
 *      libs/video/rsx_texture_layout.c && /tmp/t
 *
 * The expectations are the behaviour rsx_d3d12_backend.c's uploader had before
 * the layout maths moved out of it, so this is a regression net for the
 * extraction as much as a unit test.
 */
#include "rsx_texture_layout.h"

#include <stdio.h>
#include <string.h>

static int g_fail = 0;

#define CHECK(cond)                                                        \
    do { if (!(cond)) { printf("FAIL %s:%d  %s\n", __FILE__, __LINE__, #cond); \
                        g_fail++; } } while (0)

#define CHECK_EQ(got, want)                                                \
    do { unsigned long long _g = (unsigned long long)(got),                \
                            _w = (unsigned long long)(want);               \
         if (_g != _w) { printf("FAIL %s:%d  %s = %llu, want %llu\n",      \
                                __FILE__, __LINE__, #got, _g, _w);         \
                         g_fail++; } } while (0)

/* NV4097 texture format bytes. 0x20 is the LN (linear) flag. */
#define FMT_B8       0x81u
#define FMT_A1R5G5B5 0x82u
#define FMT_A4R4G4B4 0x83u
#define FMT_R5G6B5   0x84u
#define FMT_A8R8G8B8 0x85u
#define FMT_DXT1     0x86u
#define FMT_DXT23    0x87u
#define FMT_DXT45    0x88u
#define FMT_G8B8     0x8Bu
#define FMT_B8R8_G8R8 0x8Du
#define FMT_R8B8_R8G8 0x8Eu
#define FMT_R6G5B5   0x8Fu
#define FMT_HILO8    0x98u   /* libgcm COMPRESSED_HILO8 = 24 | 0x80 (was 0x8C here) */
#define FMT_HILO_S8  0x99u   /* COMPRESSED_HILO_S8 = 25 | 0x80 (was 0x8D)   */
#define FMT_DEPTH24  0x90u
#define FMT_DEPTH24F 0x91u
#define FMT_DEPTH16  0x92u
#define FMT_DEPTH16F 0x93u
#define FMT_X16      0x94u
#define FMT_Y16X16   0x95u
#define FMT_R5G5B5A1 0x97u
#define FMT_W16F     0x9Au
#define FMT_W32F     0x9Bu
#define FMT_X32F     0x9Cu
#define FMT_D1R5G5B5 0x9Du
#define FMT_D8R8G8B8 0x9Eu
#define FMT_Y16X16F  0x9Fu
#define FMT_LN       0x20u

static void test_argb(void)
{
    rsx_tex_layout L;
    /* Swizzled UI art: no LN bit, power-of-two dims. */
    rsx_texture_layout(FMT_A8R8G8B8, 256, 256, &L);
    CHECK_EQ(L.fmt, RSX_TEXFMT_R8G8B8A8);
    CHECK_EQ(L.bytes_per_texel, 4);
    CHECK(!L.compressed);
    CHECK(L.swizzled);
    CHECK_EQ(L.row_bytes, 256u * 4u);
    CHECK_EQ(L.rows, 256);
    CHECK_EQ(L.face_bytes, 256u * 256u * 4u);

    /* The LN bit turns swizzling off and changes nothing else. */
    rsx_texture_layout(FMT_A8R8G8B8 | FMT_LN, 256, 256, &L);
    CHECK(!L.swizzled);
    CHECK_EQ(L.fmt, RSX_TEXFMT_R8G8B8A8);
    CHECK_EQ(L.face_bytes, 256u * 256u * 4u);

    /* Non-power-of-two cannot be swizzled even with the LN bit clear -- the
     * hardware only swizzles POT, and treating NPOT as swizzled would read
     * the image apart. */
    rsx_texture_layout(FMT_A8R8G8B8, 100, 100, &L);
    CHECK(!L.swizzled);
    CHECK_EQ(L.row_bytes, 400);

    /* One POT axis is not enough. */
    rsx_texture_layout(FMT_A8R8G8B8, 256, 100, &L);
    CHECK(!L.swizzled);
}

static void test_g8b8(void)
{
    rsx_tex_layout L;
    /* The 1024x2048 font atlas: two bytes per texel, linear. */
    rsx_texture_layout(FMT_G8B8 | FMT_LN, 1024, 2048, &L);
    CHECK_EQ(L.fmt, RSX_TEXFMT_R8G8);
    CHECK_EQ(L.bytes_per_texel, 2);
    CHECK(!L.compressed);
    CHECK(!L.swizzled);
    CHECK_EQ(L.row_bytes, 2048);
    CHECK_EQ(L.rows, 2048);
    CHECK_EQ(L.face_bytes, 1024u * 2048u * 2u);
}

static void test_compressed(void)
{
    rsx_tex_layout L;
    /* DXT1: 8-byte blocks, one block row per 4 texel rows. */
    rsx_texture_layout(FMT_DXT1, 512, 512, &L);
    CHECK_EQ(L.fmt, RSX_TEXFMT_BC1);
    CHECK(L.compressed);
    CHECK_EQ(L.block_bytes, 8);
    CHECK_EQ(L.bytes_per_texel, 0);
    CHECK_EQ(L.row_bytes, (512u / 4u) * 8u);
    CHECK_EQ(L.rows, 512u / 4u);
    CHECK_EQ(L.face_bytes, (512u / 4u) * 8u * (512u / 4u));

    /* Compressed data is NEVER swizzled, LN bit clear or not. */
    CHECK(!L.swizzled);

    rsx_texture_layout(FMT_DXT23, 512, 512, &L);
    CHECK_EQ(L.fmt, RSX_TEXFMT_BC2);
    CHECK_EQ(L.block_bytes, 16);
    CHECK_EQ(L.row_bytes, (512u / 4u) * 16u);

    rsx_texture_layout(FMT_DXT45, 64, 32, &L);
    CHECK_EQ(L.fmt, RSX_TEXFMT_BC3);
    CHECK_EQ(L.block_bytes, 16);
    CHECK_EQ(L.rows, 8);

    /* Dimensions that are not a multiple of 4 round UP to whole blocks;
     * rounding down would truncate the last row and column. */
    rsx_texture_layout(FMT_DXT1, 10, 10, &L);
    CHECK_EQ(L.row_bytes, 3u * 8u);
    CHECK_EQ(L.rows, 3);
}

static void test_unknown_format_degrades(void)
{
    rsx_tex_layout L;
    /* Anything unrecognised falls back to one byte per texel rather than
     * guessing wider and reading past the end of guest memory. B8 lands there
     * too, and means it. */
    rsx_texture_layout(0x8Au /* not a format */, 64, 64, &L);
    CHECK_EQ(L.fmt, RSX_TEXFMT_R8);
    CHECK_EQ(L.bytes_per_texel, 1);
    CHECK(!L.compressed);
    CHECK_EQ(L.face_bytes, 64u * 64u);

    rsx_texture_layout(FMT_B8, 64, 64, &L);
    CHECK_EQ(L.fmt, RSX_TEXFMT_R8);
    CHECK_EQ(L.bytes_per_texel, 1);
    CHECK_EQ(L.dst_bytes_per_texel, 1);
    CHECK_EQ(L.face_bytes, 64u * 64u);
}

/* --- the formats added for the Metal backend ---------------------------- */

/* Source and destination row sizes are tracked separately because a packed
 * 16-bit texel is two bytes in guest memory and four after the decode. */
static void test_packed16_rows(void)
{
    rsx_tex_layout L;
    const u32 packed[] = { FMT_A1R5G5B5, FMT_A4R4G4B4, FMT_R5G6B5,
                           FMT_R5G5B5A1, FMT_D1R5G5B5 };
    for (unsigned i = 0; i < sizeof packed / sizeof packed[0]; i++) {
        rsx_texture_layout(packed[i] | FMT_LN, 64, 32, &L);
        CHECK_EQ(L.fmt, RSX_TEXFMT_R8G8B8A8);
        CHECK_EQ(L.bytes_per_texel, 2);
        CHECK_EQ(L.dst_bytes_per_texel, 4);
        CHECK_EQ(L.row_bytes, 64u * 2u);
        CHECK_EQ(L.dst_row_bytes, 64u * 4u);
        CHECK_EQ(L.rows, 32);
        CHECK_EQ(L.face_bytes, 64u * 32u * 2u);   /* the SOURCE span */
        CHECK(!L.compressed);
    }
}

/* Each packed format's field order, decoded from one texel. The half-word is
 * big-endian, so the high bits of the first byte are the format's leading
 * field. */
static void decode_one(u32 fmt, const u8* src, u8 out[4])
{
    rsx_tex_layout L;
    rsx_texture_layout(fmt | FMT_LN, 1, 1, &L);
    rsx_texture_decode(out, 4, src, 1, 1, &L, 0);
}

static void test_packed16_texels(void)
{
    u8 d[4];

    /* A1R5G5B5 0xFC1F = 1 11111 00000 11111: opaque magenta. */
    { const u8 s[2] = { 0xFC, 0x1F };
      decode_one(FMT_A1R5G5B5, s, d);
      CHECK_EQ(d[0], 255); CHECK_EQ(d[1], 0); CHECK_EQ(d[2], 255); CHECK_EQ(d[3], 255); }
    /* The top bit is the alpha, and clearing it must clear the alpha only. */
    { const u8 s[2] = { 0x7C, 0x1F };
      decode_one(FMT_A1R5G5B5, s, d);
      CHECK_EQ(d[0], 255); CHECK_EQ(d[2], 255); CHECK_EQ(d[3], 0); }
    /* D1R5G5B5 is the same bits with no alpha channel: the top bit is a
     * don't-care and the texel is opaque either way. */
    { const u8 s[2] = { 0x7C, 0x1F };
      decode_one(FMT_D1R5G5B5, s, d);
      CHECK_EQ(d[0], 255); CHECK_EQ(d[2], 255); CHECK_EQ(d[3], 255); }

    /* A4R4G4B4 0x8F00 = A 8, R F, G 0, B 0. */
    { const u8 s[2] = { 0x8F, 0x00 };
      decode_one(FMT_A4R4G4B4, s, d);
      CHECK_EQ(d[0], 0xFF); CHECK_EQ(d[1], 0); CHECK_EQ(d[2], 0);
      CHECK_EQ(d[3], 0x88); }

    /* R5G6B5 0x07E0 = R 0, G 63, B 0: pure green, opaque. */
    { const u8 s[2] = { 0x07, 0xE0 };
      decode_one(FMT_R5G6B5, s, d);
      CHECK_EQ(d[0], 0); CHECK_EQ(d[1], 255); CHECK_EQ(d[2], 0);
      CHECK_EQ(d[3], 255); }

    /* R5G5B5A1 0xF801 = R 31, G 0, B 0, A 1. Alpha is the LOW bit here, which
     * is the whole difference from A1R5G5B5: reading it as A1R5G5B5 would
     * give a transparent blue-ish texel instead of an opaque red one. */
    { const u8 s[2] = { 0xF8, 0x01 };
      decode_one(FMT_R5G5B5A1, s, d);
      CHECK_EQ(d[0], 255); CHECK_EQ(d[1], 0); CHECK_EQ(d[2], 0);
      CHECK_EQ(d[3], 255); }
}

/* D8R8G8B8 is A8R8G8B8 with no alpha channel: the byte is still there, and
 * whatever it holds must not modulate a draw. */
static void test_x8r8g8b8(void)
{
    rsx_tex_layout L;
    rsx_texture_layout(FMT_D8R8G8B8 | FMT_LN, 8, 8, &L);
    CHECK_EQ(L.fmt, RSX_TEXFMT_R8G8B8A8);
    CHECK_EQ(L.bytes_per_texel, 4);
    CHECK_EQ(L.dst_bytes_per_texel, 4);
    CHECK_EQ(L.row_bytes, 32);
    CHECK_EQ(L.dst_row_bytes, 32);

    const u8 s[4] = { 0x00, 0x12, 0x34, 0x56 };   /* X, R, G, B */
    u8 d[4];
    decode_one(FMT_D8R8G8B8, s, d);
    CHECK_EQ(d[0], 0x12); CHECK_EQ(d[1], 0x34); CHECK_EQ(d[2], 0x56);
    CHECK_EQ(d[3], 255);
}

/* Depth sampled as colour: one red channel each. */
static void test_depth(void)
{
    rsx_tex_layout L;
    rsx_texture_layout(FMT_DEPTH16 | FMT_LN, 16, 4, &L);
    CHECK_EQ(L.fmt, RSX_TEXFMT_R16);
    CHECK_EQ(L.bytes_per_texel, 2);
    CHECK_EQ(L.row_bytes, 32);
    CHECK_EQ(L.dst_row_bytes, 32);

    /* Big-endian 0x1234 becomes a little-endian 16-bit unorm. */
    { const u8 s[2] = { 0x12, 0x34 };
      u8 d[2]; rsx_texture_layout(FMT_DEPTH16 | FMT_LN, 1, 1, &L);
      rsx_texture_decode(d, 2, s, 1, 1, &L, 0);
      CHECK_EQ(d[0], 0x34); CHECK_EQ(d[1], 0x12); }

    /* DEPTH24_D8 has no host 24-bit format, so its integer depth is
     * normalised into a float; the low byte is stencil and is dropped. */
    rsx_texture_layout(FMT_DEPTH24 | FMT_LN, 16, 4, &L);
    CHECK_EQ(L.fmt, RSX_TEXFMT_R32F);
    CHECK_EQ(L.bytes_per_texel, 4);
    CHECK_EQ(L.dst_row_bytes, 64);
    { const u8 s[4] = { 0xFF, 0xFF, 0xFF, 0x7B };   /* depth all ones */
      float f = 0.0f;
      rsx_texture_layout(FMT_DEPTH24 | FMT_LN, 1, 1, &L);
      rsx_texture_decode(&f, 4, s, 1, 1, &L, 0);
      CHECK(f == 1.0f); }
    { const u8 s[4] = { 0x00, 0x00, 0x00, 0xFF };   /* depth zero, stencil set */
      float f = 1.0f;
      rsx_texture_decode(&f, 4, s, 1, 1, &L, 0);
      CHECK(f == 0.0f); }
}

/* X16 / Y16_X16 keep their bits; only the guest's big-endian component order
 * changes. */
static void test_x16_y16x16(void)
{
    rsx_tex_layout L;
    rsx_texture_layout(FMT_X16 | FMT_LN, 32, 8, &L);
    CHECK_EQ(L.fmt, RSX_TEXFMT_R16);
    CHECK_EQ(L.row_bytes, 64);
    CHECK_EQ(L.dst_row_bytes, 64);

    rsx_texture_layout(FMT_Y16X16 | FMT_LN, 32, 8, &L);
    CHECK_EQ(L.fmt, RSX_TEXFMT_R16G16);
    CHECK_EQ(L.bytes_per_texel, 4);
    CHECK_EQ(L.row_bytes, 128);
    CHECK_EQ(L.dst_row_bytes, 128);

    /* X first in memory, then Y: each half-word byte-swapped in place, and
     * the two NOT exchanged with each other. */
    { const u8 s[4] = { 0x11, 0x22, 0x33, 0x44 };
      u8 d[4];
      rsx_texture_layout(FMT_Y16X16 | FMT_LN, 1, 1, &L);
      rsx_texture_decode(d, 4, s, 1, 1, &L, 0);
      CHECK_EQ(d[0], 0x22); CHECK_EQ(d[1], 0x11);
      CHECK_EQ(d[2], 0x44); CHECK_EQ(d[3], 0x33); }
}

/* The float render-target formats reach the host bit for bit, byte-swapped. */
static void test_float_formats(void)
{
    rsx_tex_layout L;

    rsx_texture_layout(FMT_Y16X16F | FMT_LN, 64, 64, &L);
    CHECK_EQ(L.fmt, RSX_TEXFMT_R16G16F);
    CHECK_EQ(L.bytes_per_texel, 4);
    CHECK_EQ(L.row_bytes, 64u * 4u);
    CHECK_EQ(L.dst_row_bytes, 64u * 4u);

    rsx_texture_layout(FMT_W16F | FMT_LN, 64, 64, &L);
    CHECK_EQ(L.fmt, RSX_TEXFMT_R16G16B16A16F);
    CHECK_EQ(L.bytes_per_texel, 8);
    CHECK_EQ(L.row_bytes, 64u * 8u);

    rsx_texture_layout(FMT_X32F | FMT_LN, 64, 64, &L);
    CHECK_EQ(L.fmt, RSX_TEXFMT_R32F);
    CHECK_EQ(L.bytes_per_texel, 4);

    rsx_texture_layout(FMT_W32F | FMT_LN, 64, 64, &L);
    CHECK_EQ(L.fmt, RSX_TEXFMT_R32G32B32A32F);
    CHECK_EQ(L.bytes_per_texel, 16);
    CHECK_EQ(L.row_bytes, 64u * 16u);

    /* Half-float 1.0 is 0x3C00, stored high byte first. */
    { const u8 s[8] = { 0x3C,0x00, 0x00,0x00, 0xBC,0x00, 0x3C,0x00 };
      u8 d[8];
      rsx_texture_layout(FMT_W16F | FMT_LN, 1, 1, &L);
      rsx_texture_decode(d, 8, s, 1, 1, &L, 0);
      CHECK_EQ(d[0], 0x00); CHECK_EQ(d[1], 0x3C);   /* X = 1.0  */
      CHECK_EQ(d[4], 0x00); CHECK_EQ(d[5], 0xBC);   /* Z = -1.0 */ }

    /* float 1.0 is 0x3F800000. */
    { const u8 s[4] = { 0x3F, 0x80, 0x00, 0x00 };
      float f = 0.0f;
      rsx_texture_layout(FMT_X32F | FMT_LN, 1, 1, &L);
      rsx_texture_decode(&f, 4, s, 1, 1, &L, 0);
      CHECK(f == 1.0f); }
}

/* HILO is a two-channel 8-bit normal-map pair, laid out like G8B8. */
static void test_hilo(void)
{
    rsx_tex_layout L;
    rsx_texture_layout(FMT_HILO8 | FMT_LN, 128, 128, &L);
    CHECK_EQ(L.fmt, RSX_TEXFMT_R8G8);
    CHECK_EQ(L.bytes_per_texel, 2);
    CHECK_EQ(L.row_bytes, 256);
    CHECK_EQ(L.dst_row_bytes, 256);

    rsx_texture_layout(FMT_HILO_S8 | FMT_LN, 128, 128, &L);
    CHECK_EQ(L.fmt, RSX_TEXFMT_R8G8);
    CHECK_EQ(L.dst_row_bytes, 256);

    const u8 s[2] = { 0x40, 0xC0 };
    u8 d[2];
    rsx_texture_layout(FMT_HILO8 | FMT_LN, 1, 1, &L);
    rsx_texture_decode(d, 2, s, 1, 1, &L, 0);
    CHECK_EQ(d[0], 0x40); CHECK_EQ(d[1], 0xC0);
}

/* SET_TEXTURE_CONTROL3's pitch spaces out a LINEAR image's rows. It cannot
 * describe a swizzled one, and a pitch narrower than a texel row is not a
 * pitch at all. */
static void test_control3_pitch(void)
{
    rsx_tex_layout L;
    rsx_texture_layout_pitched(FMT_A8R8G8B8 | FMT_LN, 16, 4, 128, &L);
    CHECK_EQ(L.row_bytes, 128);
    CHECK_EQ(L.dst_row_bytes, 64);
    CHECK_EQ(L.face_bytes, 128u * 4u);

    /* Swizzled: no pitch. */
    rsx_texture_layout_pitched(FMT_A8R8G8B8, 16, 4, 128, &L);
    CHECK(L.swizzled);
    CHECK_EQ(L.row_bytes, 64);

    /* Too narrow to hold a row: ignored. */
    rsx_texture_layout_pitched(FMT_A8R8G8B8 | FMT_LN, 16, 4, 32, &L);
    CHECK_EQ(L.row_bytes, 64);

    /* And the decode steps the source by the pitch, not by the row. */
    u8 src[2 * 128];
    memset(src, 0, sizeof src);
    src[0] = 0xAA; src[1] = 0xBB; src[2] = 0xCC; src[3] = 0xDD;   /* row 0 */
    src[128] = 0x11; src[129] = 0x22; src[130] = 0x33; src[131] = 0x44;
    rsx_texture_layout_pitched(FMT_A8R8G8B8 | FMT_LN, 1, 2, 128, &L);
    u8 dst[2 * 4];
    rsx_texture_decode(dst, 4, src, 1, 2, &L, 0);
    CHECK_EQ(dst[0], 0xBB); CHECK_EQ(dst[3], 0xAA);
    CHECK_EQ(dst[4], 0x22); CHECK_EQ(dst[7], 0x11);
}

static void test_swizzle_offset(void)
{
    /* 4x4 Morton order: x and y bits interleave, x first. */
    CHECK_EQ(rsx_swizzle_offset(0, 0, 2, 2), 0);
    CHECK_EQ(rsx_swizzle_offset(1, 0, 2, 2), 1);
    CHECK_EQ(rsx_swizzle_offset(0, 1, 2, 2), 2);
    CHECK_EQ(rsx_swizzle_offset(1, 1, 2, 2), 3);
    CHECK_EQ(rsx_swizzle_offset(2, 0, 2, 2), 4);
    CHECK_EQ(rsx_swizzle_offset(3, 3, 2, 2), 15);

    /* Every texel of a 4x4 image maps to a distinct offset in [0,16). */
    int seen[16] = {0};
    for (u32 y = 0; y < 4; y++)
        for (u32 x = 0; x < 4; x++) {
            u32 o = rsx_swizzle_offset(x, y, 2, 2);
            CHECK(o < 16);
            if (o < 16) { CHECK_EQ(seen[o], 0); seen[o] = 1; }
        }

    /* Non-square: once the short axis runs out, the long axis's remaining
     * bits are appended above the interleaved part. */
    CHECK_EQ(rsx_swizzle_offset(5, 1, 3, 1), 11);

    /* 8x2 covers [0,16) exactly once, same as the square case. */
    int seen2[16] = {0};
    for (u32 y = 0; y < 2; y++)
        for (u32 x = 0; x < 8; x++) {
            u32 o = rsx_swizzle_offset(x, y, 3, 1);
            CHECK(o < 16);
            if (o < 16) { CHECK_EQ(seen2[o], 0); seen2[o] = 1; }
        }
}

static void test_log2_ceil(void)
{
    CHECK_EQ(rsx_log2_ceil(1), 0);
    CHECK_EQ(rsx_log2_ceil(2), 1);
    CHECK_EQ(rsx_log2_ceil(3), 2);   /* ceil, not floor */
    CHECK_EQ(rsx_log2_ceil(4), 2);
    CHECK_EQ(rsx_log2_ceil(256), 8);
    CHECK_EQ(rsx_log2_ceil(1024), 10);
}

/* --- decode ------------------------------------------------------------- */

/* A8R8G8B8 source is A,R,G,B per texel; the host wants R,G,B,A. */
static void test_decode_argb_linear(void)
{
    rsx_tex_layout L;
    rsx_texture_layout(FMT_A8R8G8B8 | FMT_LN, 2, 2, &L);
    CHECK(!L.swizzled);

    /* four texels, each A,R,G,B */
    const u8 src[16] = {
        0x11,0x22,0x33,0x44,   0x55,0x66,0x77,0x88,
        0x99,0xAA,0xBB,0xCC,   0xDD,0xEE,0xFF,0x01,
    };
    u8 dst[2 * 16];                    /* pitch deliberately > row_bytes */
    memset(dst, 0xA5, sizeof dst);
    rsx_texture_decode(dst, 16, src, 2, 2, &L, 0);

    /* row 0: R,G,B,A of each source texel */
    CHECK_EQ(dst[0], 0x22); CHECK_EQ(dst[1], 0x33);
    CHECK_EQ(dst[2], 0x44); CHECK_EQ(dst[3], 0x11);
    CHECK_EQ(dst[4], 0x66); CHECK_EQ(dst[5], 0x77);
    CHECK_EQ(dst[6], 0x88); CHECK_EQ(dst[7], 0x55);
    /* row 1 starts at the PITCH, not at row_bytes */
    CHECK_EQ(dst[16], 0xAA); CHECK_EQ(dst[19], 0x99);
    /* padding between row_bytes and pitch is left alone */
    CHECK_EQ(dst[8], 0xA5);

    /* TEX_RGBA: bytes are already R,G,B,A and pass straight through. */
    memset(dst, 0xA5, sizeof dst);
    rsx_texture_decode(dst, 16, src, 2, 2, &L, 1);
    CHECK_EQ(dst[0], 0x11); CHECK_EQ(dst[1], 0x22);
    CHECK_EQ(dst[2], 0x33); CHECK_EQ(dst[3], 0x44);
}

/* A swizzled image must come out in raster order. Build the source so that
 * texel (x,y) holds a known value AT ITS MORTON OFFSET, then check the decode
 * lays it back out row by row. */
static void test_decode_swizzled(void)
{
    rsx_tex_layout L;
    rsx_texture_layout(0x81u, 4, 4, &L);          /* one byte per texel */
    CHECK_EQ(L.bytes_per_texel, 1);
    CHECK(L.swizzled);                            /* no LN bit, POT dims */

    u8 src[16];
    for (u32 y = 0; y < 4; y++)
        for (u32 x = 0; x < 4; x++)
            src[rsx_swizzle_offset(x, y, 2, 2)] = (u8)(y * 4 + x);

    u8 dst[4 * 8];
    memset(dst, 0xA5, sizeof dst);
    rsx_texture_decode(dst, 8, src, 4, 4, &L, 0);

    for (u32 y = 0; y < 4; y++)
        for (u32 x = 0; x < 4; x++)
            CHECK_EQ(dst[y * 8 + x], y * 4 + x);

    /* Same bytes read as LINEAR must NOT come out in raster order -- otherwise
     * the swizzled path is not doing anything and the test proves nothing. */
    rsx_tex_layout Lin;
    rsx_texture_layout(0x81u | FMT_LN, 4, 4, &Lin);
    CHECK(!Lin.swizzled);
    u8 dst2[4 * 8];
    rsx_texture_decode(dst2, 8, src, 4, 4, &Lin, 0);
    int differs = 0;
    for (u32 y = 0; y < 4; y++)
        for (u32 x = 0; x < 4; x++)
            if (dst2[y * 8 + x] != dst[y * 8 + x]) differs = 1;
    CHECK(differs);
}

/* Two-byte texels deswizzle as a unit: both bytes move together. */
static void test_decode_g8b8_swizzled(void)
{
    rsx_tex_layout L;
    rsx_texture_layout(FMT_G8B8, 4, 4, &L);
    CHECK_EQ(L.bytes_per_texel, 2);
    CHECK(L.swizzled);

    u8 src[32];
    for (u32 y = 0; y < 4; y++)
        for (u32 x = 0; x < 4; x++) {
            u32 o = rsx_swizzle_offset(x, y, 2, 2) * 2;
            src[o + 0] = (u8)(0x10 + y * 4 + x);
            src[o + 1] = (u8)(0x80 + y * 4 + x);
        }

    u8 dst[4 * 16];
    rsx_texture_decode(dst, 16, src, 4, 4, &L, 0);
    for (u32 y = 0; y < 4; y++)
        for (u32 x = 0; x < 4; x++) {
            CHECK_EQ(dst[y * 16 + x * 2 + 0], 0x10 + y * 4 + x);
            CHECK_EQ(dst[y * 16 + x * 2 + 1], 0x80 + y * 4 + x);
        }
}

/* Compressed payload is copied verbatim -- BC1/2/3 are bit-identical to
 * DXT1/23/45 -- with only the row stride changing. */
static void test_decode_compressed_is_verbatim(void)
{
    rsx_tex_layout L;
    rsx_texture_layout(FMT_DXT1, 8, 8, &L);
    CHECK_EQ(L.row_bytes, 16);        /* 2 blocks of 8 bytes */
    CHECK_EQ(L.rows, 2);

    u8 src[32];
    for (u32 i = 0; i < sizeof src; i++) src[i] = (u8)(i * 7 + 1);

    u8 dst[2 * 24];
    memset(dst, 0xA5, sizeof dst);
    rsx_texture_decode(dst, 24, src, 8, 8, &L, 0);

    for (u32 y = 0; y < 2; y++)
        for (u32 b = 0; b < 16; b++)
            CHECK_EQ(dst[y * 24 + b], src[y * 16 + b]);
    CHECK_EQ(dst[16], 0xA5);          /* padding untouched */
}

/* --- mip chains ------------------------------------------------------------
 * SET_TEXTURE_FORMAT's level count, clamped to the halvings down to 1x1. */
static void test_level_count(void)
{
    CHECK_EQ(rsx_texture_level_count(1024, 8, 11), 11);
    CHECK_EQ(rsx_texture_level_count(1024, 8, 15), 11);   /* 1024 = 2^10: 11 levels */
    CHECK_EQ(rsx_texture_level_count(8, 2, 20), 4);       /* 8x2 4x1 2x1 1x1 */
    CHECK_EQ(rsx_texture_level_count(64, 64, 0), 1);      /* 0 reads as 1 */
    CHECK_EQ(rsx_texture_level_count(1, 1, 9), 1);
    CHECK_EQ(rsx_texture_level_count(320, 180, 99), 9);   /* NPOT: floor(log2 320) + 1 */
    CHECK_EQ(rsx_texture_level_count(0, 4, 3), 0);
    rsx_tex_level lv[RSX_MAX_TEXTURE_LEVELS];
    CHECK_EQ(rsx_texture_mip_chain(FMT_A8R8G8B8, 8, 2, 20, 0, lv), 4);
    CHECK_EQ(lv[3].w, 1); CHECK_EQ(lv[3].h, 1);
}

/* Swizzled levels: packed back to back, each Morton-ordered at its own size. */
static void test_mip_chain_swizzled(void)
{
    rsx_tex_level lv[RSX_MAX_TEXTURE_LEVELS];
    const u32 n = rsx_texture_mip_chain(FMT_A8R8G8B8, 64, 16, 7, 0, lv);
    CHECK_EQ(n, 7);
    static const u32 w[7] = {64, 32, 16, 8, 4, 2, 1}, h[7] = {16, 8, 4, 2, 1, 1, 1};
    u32 off = 0;
    for (u32 m = 0; m < 7; m++) {
        CHECK_EQ(lv[m].w, w[m]); CHECK_EQ(lv[m].h, h[m]);
        CHECK_EQ(lv[m].offset, off);
        CHECK(lv[m].tl.swizzled);
        CHECK_EQ(lv[m].tl.face_bytes, w[m] * h[m] * 4u);
        off += w[m] * h[m] * 4u;
    }
    /* a pitch does not apply to a swizzled texture */
    rsx_tex_level lp[RSX_MAX_TEXTURE_LEVELS];
    rsx_texture_mip_chain(FMT_A8R8G8B8, 64, 16, 7, 1024, lp);
    for (u32 m = 0; m < 7; m++) CHECK_EQ(lp[m].offset, lv[m].offset);

    /* level 1 of a swizzled 4x4 decodes from its own Morton order */
    u8 src[16 * 4 + 4 * 4];
    for (u32 i = 0; i < sizeof src; i++) src[i] = (u8)i;
    rsx_texture_mip_chain(FMT_A8R8G8B8, 4, 4, 2, 0, lv);
    CHECK_EQ(lv[1].offset, 64);
    u8 dst[2 * 8];
    rsx_texture_decode(dst, 8, src + lv[1].offset, 2, 2, &lv[1].tl, 0);
    /* texel (1,0) is Morton index 1, (0,1) index 2: guest A,R,G,B -> R,G,B,A */
    CHECK_EQ(dst[4], src[64 + 4 + 1]); CHECK_EQ(dst[7], src[64 + 4 + 0]);
    CHECK_EQ(dst[8], src[64 + 8 + 1]);
}

/* Compressed levels are whole blocks: a 2-texel-high level is one block row,
 * a 1x1 one a whole block. 1024x8 DXT1 is the fairground gate's strip. */
static void test_mip_chain_dxt(void)
{
    rsx_tex_level lv[RSX_MAX_TEXTURE_LEVELS];
    const u32 n = rsx_texture_mip_chain(FMT_DXT1, 1024, 8, 11, 0, lv);
    CHECK_EQ(n, 11);
    static const u32 off[11] = {0, 4096, 5120, 5632, 5888, 6016, 6080, 6112, 6128, 6136, 6144};
    for (u32 m = 0; m < 11; m++) CHECK_EQ(lv[m].offset, off[m]);
    CHECK_EQ(lv[2].w, 256); CHECK_EQ(lv[2].h, 2);
    CHECK_EQ(lv[2].tl.rows, 1); CHECK_EQ(lv[2].tl.row_bytes, 512);
    CHECK_EQ(lv[10].tl.face_bytes, 8);
    CHECK_EQ(lv[10].offset + lv[10].tl.face_bytes, 6152);

    /* DXT45: 16-byte blocks */
    rsx_texture_mip_chain(FMT_DXT45, 16, 16, 5, 0, lv);
    CHECK_EQ(lv[1].offset, 256); CHECK_EQ(lv[2].offset, 320);
    CHECK_EQ(lv[3].offset, 336); CHECK_EQ(lv[4].offset, 352);
}

/* A LINEAR texture steps every level's rows by the one pitch register. */
static void test_mip_chain_linear_pitch(void)
{
    rsx_tex_level lv[RSX_MAX_TEXTURE_LEVELS];
    CHECK_EQ(rsx_texture_uniform_pitch(FMT_A8R8G8B8 | FMT_LN, 16, 4, 128), 128);
    CHECK_EQ(rsx_texture_uniform_pitch(FMT_A8R8G8B8 | FMT_LN, 16, 4, 64), 64);   /* = packed: still every level */
    CHECK_EQ(rsx_texture_uniform_pitch(FMT_A8R8G8B8 | FMT_LN, 16, 4, 32), 0);    /* too narrow */
    CHECK_EQ(rsx_texture_uniform_pitch(FMT_A8R8G8B8 | FMT_LN, 16, 4, 0), 0);
    CHECK_EQ(rsx_texture_uniform_pitch(FMT_A8R8G8B8, 16, 4, 128), 0);            /* swizzled */
    CHECK_EQ(rsx_texture_uniform_pitch(FMT_DXT1, 16, 16, 64), 0);                /* LN clear */

    rsx_texture_mip_chain(FMT_A8R8G8B8 | FMT_LN, 16, 4, 3, 128, lv);
    CHECK_EQ(lv[0].offset, 0);   CHECK_EQ(lv[0].tl.row_bytes, 128); CHECK_EQ(lv[0].tl.dst_row_bytes, 64);
    CHECK_EQ(lv[1].offset, 512); CHECK_EQ(lv[1].tl.row_bytes, 128); CHECK_EQ(lv[1].tl.dst_row_bytes, 32);
    CHECK_EQ(lv[2].offset, 768); CHECK_EQ(lv[2].tl.row_bytes, 128); CHECK_EQ(lv[2].tl.face_bytes, 128);

    /* pitch unset: packed at each level's own width, as before */
    rsx_texture_mip_chain(FMT_A8R8G8B8 | FMT_LN, 16, 4, 3, 0, lv);
    CHECK_EQ(lv[1].offset, 256); CHECK_EQ(lv[2].offset, 320); CHECK_EQ(lv[1].tl.row_bytes, 32);

    /* LN DXT1: block rows at the pitch, each copying only its own blocks */
    rsx_texture_mip_chain(FMT_DXT1 | FMT_LN, 16, 16, 3, 64, lv);
    CHECK_EQ(lv[0].tl.row_bytes, 64); CHECK_EQ(lv[0].tl.dst_row_bytes, 32); CHECK_EQ(lv[0].tl.face_bytes, 256);
    CHECK_EQ(lv[1].offset, 256); CHECK_EQ(lv[1].tl.face_bytes, 128); CHECK_EQ(lv[1].tl.dst_row_bytes, 16);
    CHECK_EQ(lv[2].offset, 384); CHECK_EQ(lv[2].tl.face_bytes, 64);
    u8 src[128], dst[2 * 20];
    for (u32 i = 0; i < sizeof src; i++) src[i] = (u8)(i + 1);
    memset(dst, 0xEE, sizeof dst);
    rsx_texture_decode(dst, 20, src, 8, 8, &lv[1].tl, 0);   /* level 1: 2 block rows, 16 bytes each */
    for (u32 b = 0; b < 16; b++) { CHECK_EQ(dst[b], src[b]); CHECK_EQ(dst[20 + b], src[64 + b]); }
    CHECK_EQ(dst[16], 0xEE);                                  /* no spill past the blocks */
}

/* Cube faces: a whole pyramid apart, 128-aligned unless LINEAR. */
static void test_cube_face_stride(void)
{
    CHECK_EQ(rsx_texture_cube_face_stride(FMT_A8R8G8B8, 16, 16, 5, 0), 1408);   /* 1364 -> 1408 */
    CHECK_EQ(rsx_texture_cube_face_stride(FMT_A8R8G8B8, 16, 16, 1, 0), 1024);
    CHECK_EQ(rsx_texture_cube_face_stride(FMT_DXT1, 16, 16, 5, 0), 256);       /* 128+32+8+8+8 = 184 -> 256 */
    CHECK_EQ(rsx_texture_cube_face_stride(FMT_A8R8G8B8 | FMT_LN, 16, 16, 3, 64), 1792);   /* not aligned */
    CHECK_EQ(rsx_texture_cube_face_stride(FMT_A8R8G8B8 | FMT_LN, 4, 4, 2, 0), 80);    /* 64 + 16, not aligned */
}

/* Nothing should be written through a null or zero-sized request. */
static void test_decode_rejects_nonsense(void)
{
    rsx_tex_layout L;
    rsx_texture_layout(FMT_A8R8G8B8 | FMT_LN, 2, 2, &L);
    u8 dst[16];
    memset(dst, 0xA5, sizeof dst);
    const u8 src[16] = {0};
    rsx_texture_decode(NULL, 8, src, 2, 2, &L, 0);
    rsx_texture_decode(dst, 8, NULL, 2, 2, &L, 0);
    rsx_texture_decode(dst, 8, src, 0, 2, &L, 0);
    rsx_texture_decode(dst, 8, src, 2, 2, NULL, 0);
    for (u32 i = 0; i < sizeof dst; i++) CHECK_EQ(dst[i], 0xA5);
}

/* --- component remap (TEXTURE_CONTROL1 crossbar) ------------------------ */

/* out[] is in the crossbar's field order: A, R, G, B. */
#define A_ 0
#define R_ 1
#define G_ 2
#define B_ 3

/* The uploaded resource is always R,G,B,A at components 0..3, so the identity
 * mapping is R->0, G->1, B->2, A->3. */
static void test_remap_identity(void)
{
    u8 m[4];
    rsx_texture_component_remap(0xAAE4u, FMT_A8R8G8B8, m);
    CHECK_EQ(m[R_], 0); CHECK_EQ(m[G_], 1);
    CHECK_EQ(m[B_], 2); CHECK_EQ(m[A_], 3);

    /* An unset control word means identity, not "all channels read A". */
    u8 z[4];
    rsx_texture_component_remap(0u, FMT_A8R8G8B8, z);
    for (int i = 0; i < 4; i++) CHECK_EQ(z[i], m[i]);
}

/* Packed the way D3D12 wants it, the identity must equal
 * D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING (0x1688). That constant is not
 * available here, so it is spelled out -- it is what makes this assertion
 * meaningful rather than self-referential. */
static void test_remap_identity_packs_to_d3d_default(void)
{
    u8 m[4];
    rsx_texture_component_remap(0xAAE4u, FMT_A8R8G8B8, m);
    u32 packed = m[R_] | (m[G_] << 3) | (m[B_] << 6) | (m[A_] << 9) | (1u << 12);
    CHECK_EQ(packed, 0x1688u);
}

/* THE regression this file exists for. Reading the crossbar fields backwards
 * (B,G,R,A instead of A,R,G,B) makes 0xAA1B decode as the identity and 0xAAE4
 * as a rotation -- the exact inversion that permuted every A8R8G8B8 texture
 * and gave Rubber Ducky its magenta and green casts. */
static void test_remap_field_order_is_not_reversed(void)
{
    u8 e4[4], b1[4];
    rsx_texture_component_remap(0xAAE4u, FMT_A8R8G8B8, e4);
    rsx_texture_component_remap(0xAA1Bu, FMT_A8R8G8B8, b1);

    /* 0xAA1B is the REVERSE mapping, so it must not be the identity... */
    int is_identity = (b1[R_] == 0 && b1[G_] == 1 && b1[B_] == 2 && b1[A_] == 3);
    CHECK(!is_identity);
    /* ...and it must differ from the real identity somewhere. */
    int differs = 0;
    for (int i = 0; i < 4; i++) if (e4[i] != b1[i]) differs = 1;
    CHECK(differs);

    /* Spelled out: 0x1B selects sources 3,2,1,0 for A,R,G,B. */
    CHECK_EQ(b1[A_], 2);   /* source 3 (B) -> resource comp 2 */
    CHECK_EQ(b1[R_], 1);   /* source 2 (G) -> comp 1 */
    CHECK_EQ(b1[G_], 0);   /* source 1 (R) -> comp 0 */
    CHECK_EQ(b1[B_], 3);   /* source 0 (A) -> comp 3 */
}

/* The high byte forces constants per output, overriding the crossbar. */
static void test_remap_force_zero_and_one(void)
{
    u8 m[4];
    rsx_texture_component_remap(0x00E4u, FMT_A8R8G8B8, m);      /* all ops = 0 */
    for (int i = 0; i < 4; i++) CHECK_EQ(m[i], RSX_REMAP_ZERO);

    rsx_texture_component_remap(0x55E4u, FMT_A8R8G8B8, m);      /* all ops = 1 */
    for (int i = 0; i < 4; i++) CHECK_EQ(m[i], RSX_REMAP_ONE);

    /* Mixed: ops byte 0xA1 is, from the low bits up, 01 00 10 10 --
     * force ONE for A, force ZERO for R, crossbar for G and B. Forcing is
     * per-output, not all-or-nothing. */
    rsx_texture_component_remap(0xA1E4u, FMT_A8R8G8B8, m);
    CHECK_EQ(m[A_], RSX_REMAP_ONE);
    CHECK_EQ(m[R_], RSX_REMAP_ZERO);
    CHECK_EQ(m[G_], 1);
    CHECK_EQ(m[B_], 2);
}

/* G8B8 has two real channels, presented as {G,R,G,R}. */
static void test_remap_g8b8_lanes(void)
{
    u8 m[4];
    rsx_texture_component_remap(0xAAE4u, FMT_G8B8, m);
    CHECK_EQ(m[A_], 1); CHECK_EQ(m[R_], 0);
    CHECK_EQ(m[G_], 1); CHECK_EQ(m[B_], 0);

    /* The LN flag must not change the crossbar decode. */
    u8 n[4];
    rsx_texture_component_remap(0xAAE4u, FMT_G8B8 | FMT_LN, n);
    for (int i = 0; i < 4; i++) CHECK_EQ(n[i], m[i]);
}

/* Compressed formats decode to RGBA, so they use the same lanes as A8R8G8B8 --
 * NOT a bent table cancelling a reversed crossbar, which is how the old bug
 * hid on DXT while breaking everything else. */
static void test_remap_dxt_matches_argb(void)
{
    u8 a[4], d[4];
    rsx_texture_component_remap(0xAAE4u, FMT_A8R8G8B8, a);
    rsx_texture_component_remap(0xAAE4u, FMT_DXT1,     d);
    for (int i = 0; i < 4; i++) CHECK_EQ(d[i], a[i]);
}

static void test_remap_rejects_null(void)
{
    rsx_texture_component_remap(0xAAE4u, FMT_A8R8G8B8, NULL);   /* must not crash */
}

/* --- every hardware format (rsx_texture_format_known) -------------------- */

/* libgcm's texture formats, PSL1GHT GCM_TEXTURE_FORMAT_* | 0x80. */
static const u32 k_all_formats[] = {
    0x81, 0x82, 0x83, 0x84, 0x85, 0x86, 0x87, 0x88, 0x8B, 0x8D, 0x8E, 0x8F,
    0x90, 0x91, 0x92, 0x93, 0x94, 0x95, 0x97, 0x98, 0x99, 0x9A, 0x9B, 0x9C,
    0x9D, 0x9E, 0x9F };

static void test_format_known(void)
{
    for (unsigned i = 0; i < sizeof k_all_formats / sizeof k_all_formats[0]; i++) {
        const u32 f = k_all_formats[i];
        CHECK(rsx_texture_format_known(f));
        CHECK(rsx_texture_format_known(f | FMT_LN));
        CHECK(rsx_texture_format_known(f | 0x40u));          /* UN */
        CHECK(rsx_texture_format_known(f | FMT_LN | 0x40u));
        CHECK_EQ(rsx_texture_format_is_depth(f), f >= 0x90u && f <= 0x93u);
        /* every one has a real layout: a compressed block or a source and a
         * decoded texel size, and the source span covers the image */
        rsx_tex_layout L;
        rsx_texture_layout(f | FMT_LN, 16, 8, &L);
        if (L.compressed) CHECK(L.block_bytes == 8 || L.block_bytes == 16);
        else {
            CHECK(L.bytes_per_texel >= 1 && L.dst_bytes_per_texel >= 1);
            CHECK(L.face_bytes >= 16u * 8u * L.bytes_per_texel);
        }
    }
    /* not formats: 0x8C (the old, wrong HILO8 code), 0x89, 0x8A, 0x96, 0x80 */
    const u32 bad[] = { 0x80, 0x89, 0x8A, 0x8C, 0x96, 0x00, 0x01, 0x05 };
    for (unsigned i = 0; i < sizeof bad / sizeof bad[0]; i++) {
        CHECK(!rsx_texture_format_known(bad[i]));
        CHECK(!rsx_texture_format_is_depth(bad[i]));
    }
}

/* Sizes per format, the ones a backend's view format has to agree with. */
static void test_format_classes(void)
{
    rsx_tex_layout L;
    rsx_texture_layout(FMT_HILO8 | FMT_LN, 8, 8, &L);
    CHECK_EQ(L.fmt, RSX_TEXFMT_R8G8); CHECK_EQ(L.bytes_per_texel, 2);
    rsx_texture_layout(FMT_HILO_S8, 8, 8, &L);
    CHECK_EQ(L.fmt, RSX_TEXFMT_R8G8); CHECK(L.swizzled);
    rsx_texture_layout(FMT_R6G5B5, 8, 8, &L);
    CHECK_EQ(L.fmt, RSX_TEXFMT_R8G8B8A8); CHECK_EQ(L.bytes_per_texel, 2);
    CHECK_EQ(L.dst_bytes_per_texel, 4);
    rsx_texture_layout(FMT_DEPTH24F | FMT_LN, 8, 8, &L);
    CHECK_EQ(L.fmt, RSX_TEXFMT_R32F); CHECK_EQ(L.bytes_per_texel, 4);
    rsx_texture_layout(FMT_DEPTH16F | FMT_LN, 8, 8, &L);
    CHECK_EQ(L.fmt, RSX_TEXFMT_R32F); CHECK_EQ(L.bytes_per_texel, 2);
    CHECK_EQ(L.dst_bytes_per_texel, 4); CHECK_EQ(L.row_bytes, 16); CHECK_EQ(L.dst_row_bytes, 32);
    rsx_texture_layout(FMT_DEPTH16 | FMT_LN, 8, 8, &L);
    CHECK_EQ(L.fmt, RSX_TEXFMT_R16);
    /* 4:2:2: a word per two texels, never swizzled */
    rsx_texture_layout(FMT_B8R8_G8R8, 4, 4, &L);   /* POT, LN clear */
    CHECK(!L.swizzled);
    CHECK_EQ(L.row_bytes, 8); CHECK_EQ(L.dst_row_bytes, 16); CHECK_EQ(L.face_bytes, 32);
    rsx_texture_layout(FMT_R8B8_R8G8 | FMT_LN, 5, 2, &L);
    CHECK_EQ(L.row_bytes, 12);                     /* ceil(5 / 2) words */
    rsx_texture_layout_pitched(FMT_R8B8_R8G8 | FMT_LN, 5, 2, 64, &L);
    CHECK_EQ(L.row_bytes, 64);
}

static void test_r6g5b5_texels(void)
{
    u8 d[4];
    { const u8 s[2] = { 0xFC, 0x00 };          /* R6 = 63 */
      decode_one(FMT_R6G5B5, s, d);
      CHECK_EQ(d[0], 255); CHECK_EQ(d[1], 0); CHECK_EQ(d[2], 0); CHECK_EQ(d[3], 255); }
    { const u8 s[2] = { 0x04, 0x00 };          /* R6 = 1: six bits, not five */
      decode_one(FMT_R6G5B5, s, d);
      CHECK_EQ(d[0], 4); CHECK_EQ(d[1], 0); }
    { const u8 s[2] = { 0x03, 0xE0 };          /* G5 = 31 */
      decode_one(FMT_R6G5B5, s, d);
      CHECK_EQ(d[0], 0); CHECK_EQ(d[1], 255); CHECK_EQ(d[2], 0); }
    { const u8 s[2] = { 0x00, 0x1F };          /* B5 = 31 */
      decode_one(FMT_R6G5B5, s, d);
      CHECK_EQ(d[2], 255); CHECK_EQ(d[1], 0); }
}

/* B8R8_G8R8 = bytes B, R0, G, R1; R8B8_R8G8 = R0, B, R1, G. Texel 2k takes R0,
 * texel 2k + 1 R1, both the word's B and G. Odd width: the last word's R1 is
 * not a texel. */
static void test_422_texels(void)
{
    const u8 s[8] = { 0x10, 0x20, 0x30, 0x40, 0x50, 0x60, 0x70, 0x80 };
    u8 d[3 * 4];
    rsx_tex_layout L;
    rsx_texture_layout(FMT_B8R8_G8R8 | FMT_LN, 3, 1, &L);
    memset(d, 0, sizeof d);
    rsx_texture_decode(d, 12, s, 3, 1, &L, 0);
    CHECK_EQ(d[0], 0x20); CHECK_EQ(d[1], 0x30); CHECK_EQ(d[2], 0x10); CHECK_EQ(d[3], 255);
    CHECK_EQ(d[4], 0x40); CHECK_EQ(d[5], 0x30); CHECK_EQ(d[6], 0x10); CHECK_EQ(d[7], 255);
    CHECK_EQ(d[8], 0x60); CHECK_EQ(d[9], 0x70); CHECK_EQ(d[10], 0x50); CHECK_EQ(d[11], 255);

    rsx_texture_layout(FMT_R8B8_R8G8 | FMT_LN, 3, 1, &L);
    rsx_texture_decode(d, 12, s, 3, 1, &L, 0);
    CHECK_EQ(d[0], 0x10); CHECK_EQ(d[1], 0x40); CHECK_EQ(d[2], 0x20);
    CHECK_EQ(d[4], 0x30); CHECK_EQ(d[5], 0x40); CHECK_EQ(d[6], 0x20);
    CHECK_EQ(d[8], 0x50); CHECK_EQ(d[9], 0x80); CHECK_EQ(d[10], 0x60);

    /* rows step by the source row (pitch), not by the decoded row */
    u8 s2[2 * 16];
    memset(s2, 0, sizeof s2);
    s2[16 + 1] = 0xAB;                          /* row 1, texel 0's R0 */
    u8 d2[2 * 2 * 4];
    rsx_texture_layout_pitched(FMT_B8R8_G8R8 | FMT_LN, 2, 2, 16, &L);
    rsx_texture_decode(d2, 8, s2, 2, 2, &L, 0);
    CHECK_EQ(d2[8], 0xAB);
}

/* The float depth formats (RPCS3 get_depth_clear_value): DEPTH24_D8_FLOAT is
 * an unsigned e8m16 float in the top 24 bits (float32 bits = d24 << 7),
 * DEPTH16_FLOAT an unsigned e4m12 one with exponent bias 16. */
static void test_float_depth(void)
{
    rsx_tex_layout L;
    float f = -1.0f;
    rsx_texture_layout(FMT_DEPTH24F | FMT_LN, 1, 1, &L);
    { const u8 s[4] = { 0x7F, 0x00, 0x00, 0x55 };     /* 1.0 (0x3F800000 >> 7), stencil 0x55 */
      rsx_texture_decode(&f, 4, s, 1, 1, &L, 0); CHECK(f == 1.0f); }
    { const u8 s[4] = { 0x7E, 0x00, 0x00, 0x00 };     /* 0.5 */
      rsx_texture_decode(&f, 4, s, 1, 1, &L, 0); CHECK(f == 0.5f); }
    { const u8 s[4] = { 0x7E, 0x80, 0x00, 0xFF };     /* 0.75 */
      rsx_texture_decode(&f, 4, s, 1, 1, &L, 0); CHECK(f == 0.75f); }
    rsx_texture_layout(FMT_DEPTH16F | FMT_LN, 1, 1, &L);
    { const u8 s[2] = { 0xF0, 0x00 };                 /* E 15: 2^(15-16) */
      rsx_texture_decode(&f, 4, s, 1, 1, &L, 0); CHECK(f == 0.5f); }
    { const u8 s[2] = { 0xE8, 0x00 };                 /* E 14, M 0x800: 0.25 * 1.5 */
      rsx_texture_decode(&f, 4, s, 1, 1, &L, 0); CHECK(f == 0.375f); }
    { const u8 s[2] = { 0x00, 0x00 };
      rsx_texture_decode(&f, 4, s, 1, 1, &L, 0); CHECK(f == 0.0f); }
    { const u8 s[2] = { 0xFF, 0xFF };                 /* the largest: just under 1 */
      rsx_texture_decode(&f, 4, s, 1, 1, &L, 0); CHECK(f > 0.9998f && f < 1.0f); }
}

/* --- the crossbar per format -------------------------------------------- */

static void test_decoded_control1(void)
{
    CHECK_EQ(rsx_texture_decoded_control1(0u, FMT_A8R8G8B8), 0xAAE4u);
    CHECK_EQ(rsx_texture_decoded_control1(0xAA1Bu, FMT_A8R8G8B8), 0xAA1Bu);
    CHECK_EQ(rsx_texture_decoded_control1(0xAAE4u, FMT_X16), 0xAA66u);
    CHECK_EQ(rsx_texture_decoded_control1(0x1AAE4u, FMT_X16 | FMT_LN), 0x1AA56u);   /* ORDER XXXY */
    CHECK_EQ(rsx_texture_decoded_control1(0xAA4Eu, FMT_HILO8), 0xAA99u);
    CHECK_EQ(rsx_texture_decoded_control1(0x1AA4Eu, FMT_HILO_S8), 0x1AAA9u);
    CHECK_EQ(rsx_texture_decoded_control1(0xAAEEu, FMT_Y16X16), 0xAAAAu);
    CHECK_EQ(rsx_texture_decoded_control1(0x1AAEEu, FMT_Y16X16), 0x1AAAAu);  /* no order variant */
    CHECK_EQ(rsx_texture_decoded_control1(0xAA44u, FMT_X16), 0xAA55u);
    CHECK_EQ(rsx_texture_decoded_control1(0xAA1Bu, FMT_X16), 0xAA1Bu);      /* not a valid one: as is */
    CHECK_EQ(rsx_texture_decoded_control1(0xAA1Bu, FMT_W16F), 0xAAE4u);     /* float: no crossbar */
    CHECK_EQ(rsx_texture_decoded_control1(0x55C6u, FMT_X32F), 0x55E4u);     /* ops still apply */
    CHECK_EQ(rsx_texture_decoded_control1(0xAA1Bu, FMT_Y16X16F), 0xAA66u);
    CHECK_EQ(rsx_texture_decoded_control1(0x1AA1Bu, FMT_Y16X16F), 0x1AA56u);
    CHECK_EQ(rsx_texture_decoded_control1(0xAAEEu, FMT_G8B8), 0xAAEEu);     /* 8-bit: no rewrite */
}

/* X16: one channel, presented {R,1,R,1}. inFamous 2's specular-power lookup
 * (1024x8 X16, CONTROL1 0xAAEE) reads X on every output; with the generic
 * ARGB lanes it read resource component 2 -- zero. */
static void test_remap_x16(void)
{
    u8 m[4];
    rsx_texture_component_remap(0x0000AAEEu, FMT_X16 | FMT_LN, m);
    for (int i = 0; i < 4; i++) CHECK_EQ(m[i], 0);
    rsx_texture_component_remap(0xAAE4u, FMT_X16, m);           /* -> 0x66 */
    CHECK_EQ(m[A_], 0); CHECK_EQ(m[R_], RSX_REMAP_ONE);
    CHECK_EQ(m[G_], 0); CHECK_EQ(m[B_], RSX_REMAP_ONE);
    u8 z[4];
    rsx_texture_component_remap(0u, FMT_X16, z);                /* unset = identity */
    for (int i = 0; i < 4; i++) CHECK_EQ(z[i], m[i]);
    rsx_texture_component_remap(0x0001AAE4u, FMT_X16, m);       /* -> 0x56 */
    CHECK_EQ(m[A_], 0); CHECK_EQ(m[R_], RSX_REMAP_ONE);
    CHECK_EQ(m[G_], RSX_REMAP_ONE); CHECK_EQ(m[B_], RSX_REMAP_ONE);
    rsx_texture_component_remap(0xAA44u, FMT_X16, m);           /* -> 0x55 */
    for (int i = 0; i < 4; i++) CHECK_EQ(m[i], RSX_REMAP_ONE);
    rsx_texture_component_remap(0x50EEu, FMT_X16, m);           /* B,G one; R,A zero */
    CHECK_EQ(m[A_], RSX_REMAP_ZERO); CHECK_EQ(m[R_], RSX_REMAP_ZERO);
    CHECK_EQ(m[G_], RSX_REMAP_ONE);  CHECK_EQ(m[B_], RSX_REMAP_ONE);
}

/* Y16_X16: {G,R,G,R} like G8B8, with the 16-bit-block rewrite: 0xAAE4 reads
 * (A,R,G,B) = (c1, c0, c1, c0) -- inFamous 2's water normal map. */
static void test_remap_y16x16(void)
{
    u8 m[4];
    rsx_texture_component_remap(0xAAE4u, FMT_Y16X16, m);
    CHECK_EQ(m[A_], 1); CHECK_EQ(m[R_], 0); CHECK_EQ(m[G_], 1); CHECK_EQ(m[B_], 0);
    rsx_texture_component_remap(0xAAEEu, FMT_Y16X16 | FMT_LN, m);   /* -> 0xAA: lane G */
    for (int i = 0; i < 4; i++) CHECK_EQ(m[i], 1);
    rsx_texture_component_remap(0xAA4Eu, FMT_Y16X16, m);            /* -> 0x99 */
    CHECK_EQ(m[A_], 0); CHECK_EQ(m[R_], 1); CHECK_EQ(m[G_], 0); CHECK_EQ(m[B_], 1);
    /* the words stay in memory order, each byte-swapped */
    rsx_tex_layout L;
    rsx_texture_layout(FMT_Y16X16 | FMT_LN, 1, 1, &L);
    const u8 src[4] = {0x12, 0x34, 0xAB, 0xCD};
    u8 dst[4] = {0};
    rsx_texture_decode(dst, 4, src, 1, 1, &L, 0);
    CHECK_EQ(dst[0], 0x34); CHECK_EQ(dst[1], 0x12); CHECK_EQ(dst[2], 0xCD); CHECK_EQ(dst[3], 0xAB);
}

static void test_remap_other_formats(void)
{
    u8 m[4];
    /* B8 {1,R,R,R}: identity gives alpha one; inFamous 2's shadow mask
     * (0xA9FF: RGB from B, A forced one) reads the byte on R,G,B */
    rsx_texture_component_remap(0xAAE4u, FMT_B8 | FMT_LN, m);
    CHECK_EQ(m[A_], RSX_REMAP_ONE); CHECK_EQ(m[R_], 0); CHECK_EQ(m[G_], 0); CHECK_EQ(m[B_], 0);
    rsx_texture_component_remap(0xA9FFu, FMT_B8 | FMT_LN, m);
    CHECK_EQ(m[A_], RSX_REMAP_ONE); CHECK_EQ(m[R_], 0); CHECK_EQ(m[G_], 0); CHECK_EQ(m[B_], 0);
    rsx_texture_component_remap(0xAAFFu, FMT_B8, m);
    for (int i = 0; i < 4; i++) CHECK_EQ(m[i], 0);
    /* depth and X32_FLOAT: the one value everywhere */
    const u32 one[] = { FMT_DEPTH24, FMT_DEPTH24F, FMT_DEPTH16, FMT_DEPTH16F, FMT_X32F };
    for (unsigned k = 0; k < 5; k++) {
        rsx_texture_component_remap(0xAA1Bu, one[k], m);
        for (int i = 0; i < 4; i++) CHECK_EQ(m[i], 0);
    }
    /* HILO {R,G,R,G} (+ 16-bit-block rewrite) */
    rsx_texture_component_remap(0xAAE4u, FMT_HILO8, m);
    CHECK_EQ(m[A_], 0); CHECK_EQ(m[R_], 1); CHECK_EQ(m[G_], 0); CHECK_EQ(m[B_], 1);
    rsx_texture_component_remap(0xAAE4u, FMT_HILO_S8 | FMT_LN, m);
    CHECK_EQ(m[R_], 1); CHECK_EQ(m[G_], 0);
    /* the 4-channel float formats take no crossbar: identity whatever is set */
    rsx_texture_component_remap(0xAA1Bu, FMT_W16F, m);
    CHECK_EQ(m[R_], 0); CHECK_EQ(m[G_], 1); CHECK_EQ(m[B_], 2); CHECK_EQ(m[A_], 3);
    rsx_texture_component_remap(0xAA1Bu, FMT_W32F | FMT_LN, m);
    CHECK_EQ(m[R_], 0); CHECK_EQ(m[G_], 1); CHECK_EQ(m[B_], 2); CHECK_EQ(m[A_], 3);
    rsx_texture_component_remap(0x00E4u, FMT_W16F, m);          /* forced zero still applies */
    for (int i = 0; i < 4; i++) CHECK_EQ(m[i], RSX_REMAP_ZERO);
    /* Y16_X16_FLOAT {R,G,R,G}, crossbar fixed at 0x66 */
    rsx_texture_component_remap(0xAA1Bu, FMT_Y16X16F, m);
    CHECK_EQ(m[A_], 0); CHECK_EQ(m[R_], 1); CHECK_EQ(m[G_], 0); CHECK_EQ(m[B_], 1);
    /* the packed and 4:2:2 formats decode to RGBA: the A8R8G8B8 lanes */
    u8 a[4];
    rsx_texture_component_remap(0xAA1Bu, FMT_A8R8G8B8, a);
    const u32 rgba[] = { FMT_A1R5G5B5, FMT_A4R4G4B4, FMT_R5G6B5, FMT_R6G5B5, FMT_R5G5B5A1,
                         FMT_D1R5G5B5, FMT_D8R8G8B8, FMT_B8R8_G8R8, FMT_R8B8_R8G8,
                         FMT_DXT1, FMT_DXT23, FMT_DXT45 };
    for (unsigned k = 0; k < sizeof rgba / sizeof rgba[0]; k++) {
        rsx_texture_component_remap(0xAA1Bu, rgba[k], m);
        for (int i = 0; i < 4; i++) CHECK_EQ(m[i], a[i]);
    }
}

/* --- per-texel processing ----------------------------------------------- */

static void test_texproc(void)
{
    rsx_texproc_ctl c;
    /* gamma: R,G,B (TEXTURE_ADDRESS 0x00730303 -- inFamous 2's albedo) */
    rsx_texture_texproc(FMT_A8R8G8B8, 0xAAE4u, 0x00730303u, 0x02062000u, &c);
    CHECK_EQ(c.gamma, 7); CHECK_EQ(c.expand, 0); CHECK_EQ(c.sext, 0); CHECK(!c.depth);
    /* BIASED: every output the crossbar reads, minus gamma ones */
    rsx_texture_texproc(FMT_A8R8G8B8 | FMT_LN, 0xAAE4u, 0x00031303u, 0x01012000u, &c);
    CHECK_EQ(c.expand, 0xF); CHECK_EQ(c.gamma, 0);
    rsx_texture_texproc(FMT_A8R8G8B8, 0xAAE4u, 0x00731303u, 0, &c);
    CHECK_EQ(c.expand, 8); CHECK_EQ(c.gamma, 7);
    rsx_texture_texproc(FMT_A8R8G8B8, 0xA9E4u, 0x00001000u, 0, &c);     /* A forced one */
    CHECK_EQ(c.expand, 7);
    /* signed: all lanes; gamma and expand step aside */
    rsx_texture_texproc(FMT_DXT1, 0xAAE4u, 0x00731000u, 0xF0000000u, &c);
    CHECK_EQ(c.sext, 0xF); CHECK_EQ(c.gamma, 0); CHECK_EQ(c.expand, 0); CHECK(!c.sext16);
    /* the signed bits name presented lanes and follow the crossbar: lane R
     * (bit 29) signed, 0xAA1B routes lane R to output G */
    rsx_texture_texproc(FMT_A8R8G8B8, 0xAAE4u, 0, 0x20000000u, &c);
    CHECK_EQ(c.sext, 1);                    /* output R */
    rsx_texture_texproc(FMT_A8R8G8B8, 0xAA1Bu, 0, 0x20000000u, &c);
    CHECK_EQ(c.sext, 2);                    /* output G */
    rsx_texture_texproc(FMT_A8R8G8B8, 0xAAE4u, 0, 0x10000000u, &c);
    CHECK_EQ(c.sext, 8);                    /* lane A -> output A */
    rsx_texture_texproc(FMT_A8R8G8B8, 0x2AE4u, 0, 0xF0000000u, &c);     /* B forced zero */
    CHECK_EQ(c.sext, 0xB);
    /* X16: no gamma (it would hang the GPU), BIASED yes, signed ignored */
    rsx_texture_texproc(FMT_X16 | FMT_LN, 0xAAEEu, 0x00731303u, 0xF2022000u, &c);
    CHECK_EQ(c.gamma, 0); CHECK_EQ(c.sext, 0); CHECK_EQ(c.expand, 0xF);
    rsx_texture_texproc(FMT_X16 | FMT_LN, 0xAAEEu, 0x00030303u, 0x02022000u, &c);   /* the lookup */
    CHECK_EQ(c.gamma, 0); CHECK_EQ(c.sext, 0); CHECK_EQ(c.expand, 0); CHECK(!c.depth);
    /* Y16_X16: signed works, on 16-bit channels */
    rsx_texture_texproc(FMT_Y16X16, 0xAAE4u, 0x00700000u, 0x60000000u, &c);
    CHECK(c.sext != 0); CHECK(c.sext16); CHECK_EQ(c.gamma, 0);
    /* HILO_S8 and the float formats: nothing applies */
    rsx_texture_texproc(FMT_HILO_S8, 0xAAE4u, 0x00731000u, 0xF0000000u, &c);
    CHECK_EQ(c.sext | c.gamma | c.expand, 0);
    rsx_texture_texproc(FMT_W16F | FMT_LN, 0xAAE4u, 0x00731000u, 0xF0000000u, &c);
    CHECK_EQ(c.sext | c.gamma | c.expand, 0);
    /* HILO8: BIASED only */
    rsx_texture_texproc(FMT_HILO8, 0xAAE4u, 0x00731000u, 0xF0000000u, &c);
    CHECK_EQ(c.sext, 0); CHECK_EQ(c.gamma, 0); CHECK_EQ(c.expand, 0xF);
    /* depth: inFamous 2's sun shadow map (DEPTH24_D8 LN, ADDRESS 0x40030303:
     * ZFUNC 4 = GREATER, FILTER 0x02022000: linear) */
    rsx_texture_texproc(FMT_DEPTH24 | FMT_LN, 0xAAE4u, 0x40030303u, 0x02022000u, &c);
    CHECK(c.depth); CHECK_EQ(c.zfunc, 4); CHECK(c.zlinear);
    CHECK_EQ(c.sext | c.gamma | c.expand, 0);
    rsx_texture_texproc(FMT_DEPTH16, 0xAAE4u, 0x00030303u, 0x01012000u, &c);
    CHECK(c.depth); CHECK_EQ(c.zfunc, 0); CHECK(!c.zlinear);
    rsx_texture_texproc(FMT_DEPTH16F, 0, 0x70000000u, 0x03032000u, &c);
    CHECK(c.depth); CHECK_EQ(c.zfunc, 7); CHECK(!c.zlinear);     /* NEAREST_MIPMAP_NEAREST */
    rsx_texture_texproc(FMT_DEPTH24F, 0, 0x10000000u, 0x06062000u, &c);
    CHECK(c.depth); CHECK_EQ(c.zfunc, 1); CHECK(c.zlinear);
    rsx_texture_texproc(FMT_A8R8G8B8, 0, 0x40030303u, 0, &c);   /* ZFUNC on a colour format: ignored */
    CHECK(!c.depth);
    /* feature table spot checks */
    CHECK_EQ(rsx_texture_format_features(FMT_B8 | FMT_LN),
             RSX_TEXFEAT_SIGNED | RSX_TEXFEAT_GAMMA | RSX_TEXFEAT_BIASED);
    CHECK_EQ(rsx_texture_format_features(FMT_DEPTH24), RSX_TEXFEAT_BIASED);
    CHECK_EQ(rsx_texture_format_features(FMT_X16), RSX_TEXFEAT_BIASED | RSX_TEXFEAT_16BIT);
    CHECK_EQ(rsx_texture_format_features(0x8Au), 0);
    rsx_texture_texproc(FMT_A8R8G8B8, 0, 0, 0, NULL);           /* must not crash */
}

int main(void)
{
    test_argb();
    test_g8b8();
    test_compressed();
    test_unknown_format_degrades();
    test_packed16_rows();
    test_packed16_texels();
    test_x8r8g8b8();
    test_depth();
    test_x16_y16x16();
    test_float_formats();
    test_hilo();
    test_control3_pitch();
    test_swizzle_offset();
    test_log2_ceil();
    test_decode_argb_linear();
    test_decode_swizzled();
    test_decode_g8b8_swizzled();
    test_decode_compressed_is_verbatim();
    test_level_count();
    test_mip_chain_swizzled();
    test_mip_chain_dxt();
    test_mip_chain_linear_pitch();
    test_cube_face_stride();
    test_decode_rejects_nonsense();
    test_remap_identity();
    test_remap_identity_packs_to_d3d_default();
    test_remap_field_order_is_not_reversed();
    test_remap_force_zero_and_one();
    test_remap_g8b8_lanes();
    test_remap_dxt_matches_argb();
    test_remap_rejects_null();
    test_format_known();
    test_format_classes();
    test_r6g5b5_texels();
    test_422_texels();
    test_float_depth();
    test_decoded_control1();
    test_remap_x16();
    test_remap_y16x16();
    test_remap_other_formats();
    test_texproc();

    if (g_fail) { printf("\nRSX texture layout: %d FAILED\n", g_fail); return 1; }
    printf("RSX texture layout tests: all passed\n");
    return 0;
}
