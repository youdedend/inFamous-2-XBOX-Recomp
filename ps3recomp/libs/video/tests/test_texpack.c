/*
 * ps3recomp - texture dump / replacement packs: the pure parts and the image
 * I/O (rsx_texpack.h, rsx_texpack_io.h). Synthetic data only.
 *
 *   1. Identity: the canonical texel stream and its pack hash, against a
 *      reference written from the layout rules alone (not from
 *      rsx_texture_mip_chain), for every format, LN / swizzled / NPOT, mip
 *      counts, cubes and CONTROL3 pitches; padding, cube gaps and X bits
 *      never change it, any texel byte does; the cache's own hash is it when
 *      the layout is contiguous; portable == AVX-512; the level-0 hash.
 *   2. Uniform textures, register vetoes (depth, UN, 3D, border), classes.
 *   3. File names: make -> parse round trip, malformed names rejected.
 *   4. DDS: header writer -> parser round trip per format, truncated /
 *      oversized / inconsistent headers rejected, and 200k random mutations
 *      of valid files parse or fail without touching memory past the file
 *      (each mutated file sits at the end of a page followed by a guard page).
 *   5. PARAM.SFO TITLE_ID, index.jsonl fields, torn lines.
 *   6. Sampler LOD shift: unshifted codes are bit-identical, clamps move by s,
 *      0 stays 0, non-mip promotion, view level caps, scales.
 *   7. Mip generation (gamma-space box, linear light, signed bytes) and the
 *      BC1/2/3 decoder.
 *   8. WIC: PNG round trips (BGRA8, gray8, gray16, RGBA16) are exact; pack
 *      files decode to each class with full mip chains; sRGB DDS gets a UNORM
 *      view format; wrong class / shape / scale is refused; garbage and huge
 *      images are refused before decoding.
 *
 * Windows only. From external/ps3recomp:
 *   clang-cl /nologo /O1 -I include -I libs/video libs/video/tests/test_texpack.c
 *     libs/video/rsx_texture_layout.c /Fe:T/test_texpack.exe
 */
#include "rsx_texpack_io.h"
#include <stdio.h>
#include <string.h>

static int g_fail, g_pass;
#define CHECK(c) do { if (c) g_pass++; else { g_fail++; printf("FAIL %s:%d  %s\n", __FILE__, __LINE__, #c); } } while (0)

static uint32_t g_seed = 12345u;
static uint32_t rnd(void) { g_seed = g_seed * 1664525u + 1013904223u; return g_seed >> 8; }
static void fill(uint8_t* p, size_t n) { for (size_t i = 0; i < n; i++) p[i] = (uint8_t)rnd(); }

/* ---------------------------------------------------------------------------
 * Reference layout, from the rules (libgcm / nouveau layout as documented in
 * rsx_texture_layout.h), independent of rsx_texture_mip_chain.
 * -----------------------------------------------------------------------*/
typedef struct { uint32_t bpp, block, pair; } ref_fmt;
static int ref_fmt_of(uint32_t f, ref_fmt* r)
{
    memset(r, 0, sizeof *r);
    switch (f & 0x9Fu) {
    case 0x81: r->bpp = 1; return 0;
    case 0x82: case 0x83: case 0x84: case 0x8F: case 0x97: case 0x9D: case 0x92: case 0x93: case 0x94: r->bpp = 2; return 0;
    case 0x8B: case 0x98: case 0x99: r->bpp = 2; return 0;
    case 0x8D: case 0x8E: r->bpp = 2; r->pair = 1; return 0;
    case 0x85: case 0x9E: case 0x90: case 0x91: case 0x95: case 0x9C: case 0x9F: r->bpp = 4; return 0;
    case 0x9A: r->bpp = 8; return 0;
    case 0x9B: r->bpp = 16; return 0;
    case 0x86: r->block = 8; return 0;
    case 0x87: case 0x88: r->block = 16; return 0;
    default: return -1;
    }
}
static uint32_t ref_packed_row(const ref_fmt* r, uint32_t w)
{
    return r->block ? ((w + 3) / 4) * r->block : r->pair ? ((w + 1) / 2) * 4 : w * r->bpp;
}
static uint32_t ref_rows(const ref_fmt* r, uint32_t h) { return r->block ? (h + 3) / 4 : h; }
static uint32_t ref_levels(uint32_t w, uint32_t h, uint32_t mips)
{
    uint32_t n = 1, m = w > h ? w : h;
    while (m > 1) { m >>= 1; n++; }
    if (!mips) mips = 1;
    if (mips > 14) mips = 14;
    return mips < n ? mips : n;
}
/* the canonical stream, byte by byte */
static uint8_t* ref_stream(const tp_desc* d, const uint8_t* base, size_t* n, size_t* n0, uint64_t* span)
{
    ref_fmt rf; if (ref_fmt_of(d->fmt, &rf)) return NULL;
    const uint32_t lv = ref_levels(d->w, d->h, d->levels);
    const int ln = (d->fmt & 0x20u) != 0;
    const uint32_t row0 = ref_packed_row(&rf, d->w);
    const uint32_t upitch = (ln && d->pitch >= row0) ? d->pitch : 0;
    uint32_t off[16], rowb[16], rows[16], pk[16], pyramid = 0;
    for (uint32_t m = 0, w = d->w, h = d->h; m < lv; m++) {
        pk[m] = ref_packed_row(&rf, w); rows[m] = ref_rows(&rf, h);
        rowb[m] = upitch ? upitch : pk[m];
        off[m] = pyramid; pyramid += rowb[m] * rows[m];
        if (w > 1) w >>= 1; if (h > 1) h >>= 1;
    }
    const uint32_t faces = d->cube ? 6 : 1;
    const uint32_t stride = d->cube ? (ln ? pyramid : ((pyramid + 127u) & ~127u)) : pyramid;
    size_t total = 0;
    for (uint32_t m = 0; m < lv; m++) total += (size_t)pk[m] * rows[m] * faces;
    uint8_t* s = (uint8_t*)malloc(total ? total : 1);
    size_t o = 0;
    const uint32_t bf = d->fmt & 0x9Fu;
    *n0 = 0;
    for (uint32_t f = 0; f < faces; f++)
        for (uint32_t m = 0; m < lv; m++)
            for (uint32_t r = 0; r < rows[m]; r++)
                for (uint32_t b = 0; b < pk[m]; b++) {
                    uint8_t v = base[(size_t)f * stride + off[m] + (size_t)r * rowb[m] + b];
                    if (bf == 0x9Eu && (b % 4u) == 0) v = 0;
                    if (bf == 0x9Du && (b % 2u) == 0) v &= 0x7Fu;
                    s[o++] = v;
                }
    for (uint32_t f = 0; f < faces; f++) *n0 += (size_t)pk[0] * rows[0];
    *n = o;
    *span = (uint64_t)(faces - 1) * stride + pyramid;
    return s;
}
/* the level-0 part of the reference stream (face by face) */
static uint64_t ref_h0(const tp_desc* d, const uint8_t* stream, size_t n)
{
    ref_fmt rf; ref_fmt_of(d->fmt, &rf);
    const uint32_t faces = d->cube ? 6 : 1;
    const size_t per_face = n / faces, l0 = (size_t)ref_packed_row(&rf, d->w) * ref_rows(&rf, d->h);
    uint8_t* t = (uint8_t*)malloc(l0 * faces);
    for (uint32_t f = 0; f < faces; f++) memcpy(t + f * l0, stream + f * per_face, l0);
    const uint64_t h = tc_hash64_v2(t, l0 * faces);
    free(t);
    return h;
}

static void test_identity(void)
{
    static const uint32_t fmts[] = { 0x81, 0x82, 0x83, 0x84, 0x85, 0x86, 0x87, 0x88, 0x8B, 0x8D, 0x8E, 0x8F,
                                     0x94, 0x95, 0x97, 0x98, 0x99, 0x9A, 0x9B, 0x9C, 0x9D, 0x9E, 0x9F };
    static const uint32_t sizes[][2] = { {64, 64}, {128, 32}, {16, 128}, {300, 200}, {5, 8}, {1, 1}, {256, 1}, {4, 4} };
    const size_t arena_n = 8u << 20;
    uint8_t* arena = (uint8_t*)malloc(arena_n);
    fill(arena, arena_n);
    int cases = 0, contiguous_cases = 0;
    for (size_t fi = 0; fi < sizeof fmts / sizeof fmts[0]; fi++)
        for (int ln = 0; ln < 2; ln++)
            for (size_t si = 0; si < sizeof sizes / sizeof sizes[0]; si++)
                for (int mi = 0; mi < 3; mi++)
                    for (int cube = 0; cube < 2; cube++)
                        for (int pi = 0; pi < 3; pi++) {
                            const uint32_t w = sizes[si][0], h = sizes[si][1];
                            if (cube && w != h) continue;
                            if (!ln && pi) continue;                  /* pitch only on LN */
                            tp_desc d; memset(&d, 0, sizeof d);
                            d.fmt = fmts[fi] | (ln ? 0x20u : 0u); d.w = w; d.h = h; d.cube = cube;
                            d.levels = mi == 0 ? 1 : mi == 1 ? 3 : 14;
                            ref_fmt rf; ref_fmt_of(d.fmt, &rf);
                            const uint32_t row0 = ref_packed_row(&rf, w);
                            d.pitch = pi == 0 ? 0 : pi == 1 ? row0 : row0 + 64;
                            tp_layout L;
                            if (tp_layout_of(&d, &L)) { CHECK(0); continue; }
                            size_t rn, rn0; uint64_t rspan;
                            uint8_t* rs = ref_stream(&d, arena + 4096, &rn, &rn0, &rspan);
                            if (!rs) { CHECK(0); continue; }
                            if (rspan + 8192 > arena_n) { free(rs); continue; }
                            cases++;
                            CHECK(L.stream_bytes == rn);
                            CHECK(L.stream0_bytes == rn0);
                            CHECK(L.guest_span == rspan);
                            uint64_t full = 0, h0 = 0;
                            CHECK(!tp_hashes(&L, arena + 4096, &full, &h0));
                            CHECK(full == tc_hash64_v2(rs, rn));
                            CHECK(h0 == ref_h0(&d, rs, rn));
                            if (L.glv == 1) CHECK(h0 == full);
                            if (L.contiguous) {                       /* the cache's own hash IS the pack hash */
                                contiguous_cases++;
                                CHECK(full == tc_hash64_v2(arena + 4096, (size_t)L.guest_span));
                            }
#ifdef TC_HAVE_AVX512_PATH
                            if (tc_cpu_avx512()) { uint64_t f2 = 0; uint8_t* g = (uint8_t*)malloc(rn); tp_gather(&L, arena + 4096, g, 0);
                                                   f2 = tc_hash64_v2_avx512(g, rn); CHECK(f2 == full); free(g); }
#endif
                            /* the same bytes at another address: the same name */
                            uint8_t* copy = (uint8_t*)malloc((size_t)rspan + 64);
                            memcpy(copy + 13, arena + 4096, (size_t)rspan);
                            uint64_t fc = 0; tp_hashes(&L, copy + 13, &fc, NULL); CHECK(fc == full);
                            /* any texel byte changes it: flip the last stream byte's source */
                            { uint32_t f = L.nfaces - 1, m = L.glv - 1;
                              const size_t a = (size_t)f * L.face_stride + L.lv[m].offset + (size_t)(L.lv[m].tl.rows - 1) * L.lv[m].tl.row_bytes +
                                               L.packed_row[m] - 1;
                              const uint8_t keep = copy[13 + a];
                              copy[13 + a] ^= 0x01u;
                              uint64_t fx = 0; tp_hashes(&L, copy + 13, &fx, NULL);
                              const int xbit = ((d.fmt & 0x9Fu) == 0x9Du && ((L.packed_row[m] - 1) % 2) == 0) ||
                                               ((d.fmt & 0x9Fu) == 0x9Eu && ((L.packed_row[m] - 1) % 4) == 0);
                              CHECK(xbit ? fx == full : fx != full);
                              copy[13 + a] = keep; }
                            /* padding after a pitched row, and a cube's alignment gap, do not */
                            if (L.packed_row[0] < L.lv[0].tl.row_bytes) {
                                copy[13 + L.packed_row[0]] ^= 0xFFu;
                                uint64_t fp = 0; tp_hashes(&L, copy + 13, &fp, NULL); CHECK(fp == full);
                                copy[13 + L.packed_row[0]] ^= 0xFFu;
                            }
                            if (d.cube && L.face_stride > L.pyramid) {
                                copy[13 + L.pyramid] ^= 0xFFu;
                                uint64_t fg = 0; tp_hashes(&L, copy + 13, &fg, NULL); CHECK(fg == full);
                                copy[13 + L.pyramid] ^= 0xFFu;
                            }
                            /* the X byte of D8R8G8B8 / X bit of D1R5G5B5 do not */
                            if ((d.fmt & 0x9Fu) == 0x9Eu || (d.fmt & 0x9Fu) == 0x9Du) {
                                copy[13] ^= (d.fmt & 0x9Fu) == 0x9Eu ? 0xFFu : 0x80u;
                                uint64_t fxm = 0; tp_hashes(&L, copy + 13, &fxm, NULL); CHECK(fxm == full);
                            }
                            free(copy);
                            free(rs);
                        }
    printf("identity: %d layouts checked against the reference stream (%d contiguous)\n", cases, contiguous_cases);
    CHECK(cases > 400 && contiguous_cases > 100);
    /* the design prototype's names */
    { tp_desc d = {0x88, 512, 512, 10, 0, 0}; char nm[128];
      tp_make_name(nm, sizeof nm, &d, 0xc095f01e9261e877ull, ".png");
      CHECK(!strcmp(nm, "c095f01e9261e877_512x512_DXT45_m10.png")); }
    { tp_desc d = {0x86, 256, 256, 9, 1, 0}; char nm[128];
      tp_make_name(nm, sizeof nm, &d, 0x8a70e85d51491392ull, ".dds");
      CHECK(!strcmp(nm, "8a70e85d51491392_256x256_DXT1_m9_cube.dds")); }
    { tp_desc d = {0xA5, 300, 200, 1, 0, 2048}; char nm[128];
      tp_make_name(nm, sizeof nm, &d, 0x5210e4d64ed1fca9ull, ".png");
      CHECK(!strcmp(nm, "5210e4d64ed1fca9_300x200_A8R8G8B8_ln.png")); }
    free(arena);
}

static void test_uniform_veto(void)
{
    uint8_t* b = (uint8_t*)calloc(1, 1u << 20);
    tp_desc d = {0x85, 64, 64, 1, 0, 0}; tp_layout L; tp_layout_of(&d, &L);
    CHECK(tp_is_uniform(&L, &d, b));                       /* all zero */
    for (int i = 0; i < 64 * 64; i++) { b[i * 4] = 1; b[i * 4 + 1] = 2; b[i * 4 + 2] = 3; b[i * 4 + 3] = 4; }
    CHECK(tp_is_uniform(&L, &d, b));                       /* one colour */
    b[4 * 100 + 2] = 9;
    CHECK(!tp_is_uniform(&L, &d, b));
    /* D8R8G8B8: a differing X byte is still one colour */
    tp_desc dx = {0x9E, 64, 64, 1, 0, 0}; tp_layout LX; tp_layout_of(&dx, &LX);
    for (int i = 0; i < 64 * 64; i++) { b[i * 4] = (uint8_t)i; b[i * 4 + 1] = 2; b[i * 4 + 2] = 3; b[i * 4 + 3] = 4; }
    CHECK(tp_is_uniform(&LX, &dx, b));
    /* DXT1: identical blocks */
    tp_desc dd = {0x86, 64, 64, 1, 0, 0}; tp_layout LD; tp_layout_of(&dd, &LD);
    for (int i = 0; i < 16 * 16; i++) memcpy(b + i * 8, "\x12\x34\x56\x78\x9A\xBC\xDE\xF0", 8);
    CHECK(tp_is_uniform(&LD, &dd, b));
    b[8 * 77] ^= 1;
    CHECK(!tp_is_uniform(&LD, &dd, b));
    free(b);
    /* register vetoes */
    CHECK(tp_reg_veto(0x90, 0) != NULL && tp_reg_veto(0x92 | 0x20, 0) != NULL);     /* depth */
    CHECK(tp_reg_veto(0x85 | 0x40, 0) != NULL);                                     /* UN */
    CHECK(tp_reg_veto(0x85, (0x85u << 8) | (3u << 4) | 8u) != NULL);                 /* 3D */
    CHECK(tp_reg_veto(0x85, (0x85u << 8) | (2u << 4)) != NULL);                      /* border bit clear */
    CHECK(tp_reg_veto(0x85, (0x85u << 8) | (2u << 4) | 8u) == NULL);                 /* plain 2D */
    CHECK(tp_reg_veto(0x8C, 0) != NULL);                                            /* not a format */
    CHECK(tp_reg_veto(0x86, 0) == NULL && tp_reg_veto(0xA5, 0) == NULL);
    /* classes */
    CHECK(tp_class_of(0x85) == TP_CLS_RGBA8 && tp_class_of(0x84) == TP_CLS_RGBA8 && tp_class_of(0x8D) == TP_CLS_RGBA8);
    CHECK(tp_class_of(0x86) == TP_CLS_BC1 && tp_class_of(0x88) == TP_CLS_BC3 && tp_class_of(0x81) == TP_CLS_R8);
    CHECK(tp_class_of(0x8B) == TP_CLS_R8G8 && tp_class_of(0x99) == TP_CLS_R8G8S && tp_class_of(0x94) == TP_CLS_R16);
    CHECK(tp_class_of(0x95) == TP_CLS_R16G16 && tp_class_of(0x9A) == TP_CLS_F16X4 && tp_class_of(0x91) == TP_CLS_DEPTH);
    CHECK(tp_class_is_color(TP_CLS_BC2) && !tp_class_is_color(TP_CLS_R16) && !tp_class_is_color(TP_CLS_R8G8S));
    CHECK(tp_class_accepts_dxgi(TP_CLS_BC1, TP_DXGI_BC7_UNORM_SRGB) && tp_class_accepts_dxgi(TP_CLS_RGBA8, TP_DXGI_BC3_UNORM));
    CHECK(!tp_class_accepts_dxgi(TP_CLS_R8G8S, TP_DXGI_R8G8_UNORM) && tp_class_accepts_dxgi(TP_CLS_R8G8S, TP_DXGI_BC5_SNORM));
    CHECK(!tp_class_accepts_dxgi(TP_CLS_R16, TP_DXGI_R8_UNORM) && !tp_class_accepts_dxgi(TP_CLS_RGBA8, TP_DXGI_R16G16_UNORM));
    CHECK(tp_dxgi_unorm(TP_DXGI_BC7_UNORM_SRGB) == TP_DXGI_BC7_UNORM && tp_dxgi_unorm(TP_DXGI_R8G8B8A8_UNORM_SRGB) == TP_DXGI_R8G8B8A8_UNORM);
}

static void test_names(void)
{
    tp_name_info ni;
    CHECK(!tp_parse_name("c095f01e9261e877_512x512_DXT45_m10.png", &ni));
    CHECK(ni.hash == 0xc095f01e9261e877ull && ni.w == 512 && ni.h == 512 && ni.fmt == 0x88 && ni.levels == 10 && !ni.ln && !ni.cube && ni.kind == TP_KIND_PNG);
    CHECK(!tp_parse_name("8a70e85d51491392_256x256_DXT1_m9_cube.dds", &ni) && ni.cube && ni.kind == TP_KIND_DDS && ni.fmt == 0x86);
    CHECK(!tp_parse_name("5210E4D64ED1FCA9_300x200_A8R8G8B8_ln.PNG", &ni) && ni.ln && ni.hash == 0x5210e4d64ed1fca9ull);
    CHECK(!tp_parse_name("0000000000000001_1024x8_X16.png", &ni) && ni.fmt == 0x94);
    CHECK(!tp_parse_name("0000000000000001_64x64_Y16_X16F.dds", &ni) && ni.fmt == 0x9F);   /* longest name wins */
    CHECK(!tp_parse_name("0000000000000001_64x64_Y16_X16.png", &ni) && ni.fmt == 0x95);
    CHECK(!tp_parse_name("0000000000000001_64x64_HILO_S8_m7_hd edit.png", &ni) && ni.fmt == 0x99 && ni.levels == 7);
    CHECK(!tp_parse_name("0000000000000001_64x64_B8R8_G8R8_ln.png", &ni) && ni.fmt == 0x8D && ni.ln);
    static const char* const bad[] = {
        "", "c095f01e9261e87_512x512_DXT45.png", "c095f01e9261e877x512x512_DXT45.png", "c095f01e9261e877_512_DXT45.png",
        "c095f01e9261e877_0x512_DXT45.png", "c095f01e9261e877_512x512_DXT9.png", "c095f01e9261e877_512x512_DXT45.jpg",
        "c095f01e9261e877_512x512_DXT45", "g095f01e9261e877_512x512_DXT45.png", "c095f01e9261e877_99999999x1_B8.png",
        "c095f01e9261e877_512x512_DXT45x.png", "c095f01e9261e877_512x512_DXT45_m99999999999.png", "README.txt", "index.jsonl" };
    for (size_t i = 0; i < sizeof bad / sizeof bad[0]; i++) { const int r = tp_parse_name(bad[i], &ni); if (r == 0) printf("  accepted: %s\n", bad[i]); CHECK(r != 0); }
    /* make -> parse for every format */
    for (uint32_t f = 0x80; f <= 0x9F; f++) {
        if (!tp_fmt_name(f)) continue;
        for (int ln = 0; ln < 2; ln++) {
            tp_desc d = { f | (ln ? 0x20u : 0u), 128, 64, 8, 0, 0 }; char nm[160];
            tp_make_name(nm, sizeof nm, &d, 0x0123456789abcdefull, ".dds");
            CHECK(!tp_parse_name(nm, &ni) && ni.fmt == f && ni.ln == ln && ni.w == 128 && ni.h == 64 && ni.levels == 8 && ni.hash == 0x0123456789abcdefull);
        }
    }
}

/* a mutated DDS sits right before a no-access page: a read past the file faults */
static uint8_t* g_guard_page;   /* the no-access page after the buffer */
static uint8_t* guard_buf(size_t n)
{
    static uint8_t* region; static size_t cap;
    if (!region) {
        cap = 64u << 10;
        region = (uint8_t*)VirtualAlloc(NULL, cap + 4096, MEM_RESERVE | MEM_COMMIT, PAGE_READWRITE);
        DWORD old; VirtualProtect(region + cap, 4096, PAGE_NOACCESS, &old);
        g_guard_page = region + cap;
    }
    return n <= cap ? region + cap - n : NULL;
}

static void test_dds(void)
{
    static const uint32_t fmts[] = { TP_DXGI_R8G8B8A8_UNORM, TP_DXGI_BC1_UNORM, TP_DXGI_BC2_UNORM, TP_DXGI_BC3_UNORM, TP_DXGI_BC7_UNORM,
                                     TP_DXGI_BC4_UNORM, TP_DXGI_BC5_UNORM, TP_DXGI_BC5_SNORM, TP_DXGI_R8_UNORM, TP_DXGI_R8G8_UNORM,
                                     TP_DXGI_R8G8_SNORM, TP_DXGI_R16_UNORM, TP_DXGI_R16G16_UNORM, TP_DXGI_R16G16_FLOAT,
                                     TP_DXGI_R16G16B16A16_FLOAT, TP_DXGI_R32_FLOAT, TP_DXGI_R32G32B32A32_FLOAT, TP_DXGI_B8G8R8A8_UNORM,
                                     TP_DXGI_BC7_UNORM_SRGB };
    uint8_t* samples[8] = {0}; size_t sample_n[8]; int ns = 0;
    for (size_t i = 0; i < sizeof fmts / sizeof fmts[0]; i++)
        for (int cube = 0; cube < 2; cube++) {
            const uint32_t w = 64, h = cube ? 64 : 32, lv = 4;
            uint8_t hd[148];
            const size_t hn = tp_dds_header(hd, fmts[i], w, h, lv, cube);
            uint64_t data = 0;
            for (uint32_t m = 0; m < lv; m++) data += tp_dxgi_level_bytes(fmts[i], (w >> m) ? w >> m : 1, (h >> m) ? h >> m : 1, NULL, NULL);
            data *= cube ? 6u : 1u;
            const size_t n = hn + (size_t)data;
            uint8_t* f = (uint8_t*)malloc(n);
            memcpy(f, hd, hn); fill(f + hn, (size_t)data);
            tp_dds_info di;
            const int r = tp_dds_parse(f, n, &di);
            if (r) printf("  dds %u cube %d: %s\n", fmts[i], cube, di.err);
            CHECK(r == 0 && di.dxgi == fmts[i] && di.w == w && di.h == h && di.levels == lv && di.faces == (cube ? 6u : 1u));
            CHECK(r == 0 && di.data_bytes == data && di.off[0] == hn);
            CHECK(tp_dds_parse(f, n - 1, &di) != 0);                     /* one byte short */
            if (ns < 8 && (cube || i % 3 == 0)) { samples[ns] = f; sample_n[ns] = n; ns++; } else free(f);
        }
    /* inconsistent headers */
    { uint8_t hd[148]; tp_dds_header(hd, TP_DXGI_BC1_UNORM, 64, 64, 1, 0); tp_dds_info di;
      uint8_t* f = (uint8_t*)calloc(1, 148 + 4096); memcpy(f, hd, 128);
      tp_wr32le(f + 4 + 8, 0); CHECK(tp_dds_parse(f, 128 + 2048, &di) != 0);                        /* height 0 */
      tp_wr32le(f + 4 + 8, 40000); CHECK(tp_dds_parse(f, 128 + 2048, &di) != 0);                    /* too tall */
      tp_wr32le(f + 4 + 8, 64); tp_wr32le(f + 4 + 24, 9); CHECK(tp_dds_parse(f, 128 + 4096, &di) != 0);   /* 9 levels at 64 */
      tp_wr32le(f + 4 + 24, 1); tp_wr32le(f + 4 + 8, 16384); tp_wr32le(f + 4 + 12, 16384);
      CHECK(tp_dds_parse(f, 128 + 4096, &di) != 0);                                                 /* 128 MB of blocks in 4 KB */
      tp_wr32le(f + 4 + 8, 64); tp_wr32le(f + 4 + 12, 64); tp_wr32le(f + 4 + 20, 4);
      CHECK(tp_dds_parse(f, 128 + 4096, &di) != 0);                                                 /* volume */
      memcpy(f, "DDX ", 4); CHECK(tp_dds_parse(f, 128 + 4096, &di) != 0);
      free(f); }
    { uint8_t hd[148]; tp_dds_header(hd, TP_DXGI_R16_UNORM, 64, 64, 1, 0); tp_dds_info di;   /* DX10 array of 2 */
      uint8_t* f = (uint8_t*)calloc(1, 148 + 65536); memcpy(f, hd, 148);
      tp_wr32le(f + 128 + 12, 2); CHECK(tp_dds_parse(f, 148 + 65536, &di) != 0);
      tp_wr32le(f + 128 + 12, 1); tp_wr32le(f + 128 + 4, 4); CHECK(tp_dds_parse(f, 148 + 65536, &di) != 0);   /* 3D */
      tp_wr32le(f + 128 + 4, 3); tp_wr32le(f + 128, 999); CHECK(tp_dds_parse(f, 148 + 65536, &di) != 0);    /* bad dxgi */
      free(f); }
    /* random mutations: parse never reads past the file (guard page) and never
     * describes a level outside it */
    int ok = 0, rejected = 0;
    for (int it = 0; it < 200000 && ns; it++) {
        const int k = it % ns;
        const size_t n = sample_n[k] > 65536 ? 65536 : sample_n[k];
        size_t cut = (rnd() & 3u) == 0 ? (size_t)(rnd() % (uint32_t)n) : n;
        uint8_t* g = guard_buf(cut);
        if (!g) continue;
        memcpy(g, samples[k], cut);
        const int muts = 1 + (int)(rnd() % 6u);
        for (int m = 0; m < muts && cut; m++) {
            const size_t at = (rnd() & 1u) ? rnd() % (cut < 148 ? (uint32_t)cut : 148u) : rnd() % (uint32_t)cut;
            g[at] = (rnd() & 3u) ? (uint8_t)rnd() : (uint8_t)((rnd() & 1u) ? 0xFF : 0);
        }
        tp_dds_info di;
        if (tp_dds_parse(g, cut, &di) == 0) {
            ok++;
            const uint64_t last = di.off[di.faces * di.levels - 1];
            const uint32_t lm = di.levels - 1;
            const uint64_t lb = tp_dxgi_level_bytes(di.dxgi, (di.w >> lm) ? di.w >> lm : 1, (di.h >> lm) ? di.h >> lm : 1, NULL, NULL);
            CHECK(last + lb <= cut);
        } else rejected++;
    }
    printf("dds: 200000 mutated files: %d parsed in bounds, %d rejected, no read past the end\n", ok, rejected);
    for (int i = 0; i < ns; i++) free(samples[i]);
}

static void test_sfo_json(void)
{
    uint8_t s[256]; memset(s, 0, sizeof s);
    s[1] = 'P'; s[2] = 'S'; s[3] = 'F'; s[4] = 1; s[5] = 1;
    tp_wr32le(s + 8, 0x14 + 2 * 16);        /* key table */
    tp_wr32le(s + 12, 0x14 + 2 * 16 + 32);  /* data table */
    tp_wr32le(s + 16, 2);
    /* entry 0: CATEGORY "DG", entry 1: TITLE_ID "BCUS98125" */
    s[0x14] = 0; s[0x14 + 1] = 0; tp_wr32le(s + 0x14 + 4, 3); tp_wr32le(s + 0x14 + 8, 4); tp_wr32le(s + 0x14 + 12, 0);
    s[0x24] = 9; s[0x24 + 1] = 0; tp_wr32le(s + 0x24 + 4, 10); tp_wr32le(s + 0x24 + 8, 16); tp_wr32le(s + 0x24 + 12, 4);
    memcpy(s + 0x34, "CATEGORY\0TITLE_ID\0", 18);
    memcpy(s + 0x54, "DG\0\0BCUS98125\0", 14);
    char out[64];
    CHECK(!tp_sfo_string(s, sizeof s, "TITLE_ID", out, sizeof out) && !strcmp(out, "BCUS98125"));
    CHECK(!tp_sfo_string(s, sizeof s, "CATEGORY", out, sizeof out) && !strcmp(out, "DG"));
    CHECK(tp_sfo_string(s, sizeof s, "TITLE", out, sizeof out) != 0);
    CHECK(tp_sfo_string(s, 0x30, "TITLE_ID", out, sizeof out) != 0);       /* entries cut off */
    tp_wr32le(s + 0x24 + 12, 0xFFFFFF00u);
    CHECK(tp_sfo_string(s, sizeof s, "TITLE_ID", out, sizeof out) != 0);   /* data outside */
    s[0] = 1; CHECK(tp_sfo_string(s, sizeof s, "TITLE_ID", out, sizeof out) != 0);
    /* index.jsonl fields */
    const char* line = "{\"hash\":\"c095f01e9261e877\",\"h0\":\"00000000000000aa\",\"w\":512,\"fmt\":\"DXT45\",\"dec\":1,\"file\":\"DXT45/a \\\"b\\\".png\"}";
    uint64_t h; long long v; char str[64];
    CHECK(!tp_json_hex64(line, "hash", &h) && h == 0xc095f01e9261e877ull);
    CHECK(!tp_json_hex64(line, "h0", &h) && h == 0xaa);
    CHECK(!tp_json_int(line, "w", &v) && v == 512);
    CHECK(!tp_json_str(line, "fmt", str, sizeof str) && !strcmp(str, "DXT45"));
    CHECK(!tp_json_str(line, "file", str, sizeof str) && !strcmp(str, "DXT45/a \"b\".png"));
    CHECK(tp_json_hex64(line, "missing", &h) != 0 && tp_json_str("{\"x\":\"unterminated", "x", str, sizeof str) != 0);
    CHECK(tp_json_str(line, "file", str, 4) != 0);                           /* too long for the buffer */
    CHECK(tp_json_hex64("{\"hash\":\"c095f01e9261e87\"}", "hash", &h) != 0); /* 15 digits */
    /* key set */
    tp_hset hs; memset(&hs, 0, sizeof hs);
    for (uint64_t i = 0; i < 5000; i++) CHECK(tp_hset_add(&hs, i * 0x9E3779B97F4A7C15ull) == 1);
    CHECK(tp_hset_add(&hs, 0) == 0 && tp_hset_has(&hs, 1) && tp_hset_has(&hs, 4999 * 0x9E3779B97F4A7C15ull) && !tp_hset_has(&hs, 12345));
    tp_hset_free(&hs);
}

static void test_sampler(void)
{
    /* a mip code with guest LOD state: min 1.0, max 3.5, bias 0.25 */
    const uint64_t base = 1u | 2u | 4u | 8u;
    const uint64_t lod = base | (1ull << 53) | (64ull << 13) | (256ull << 26) | (896ull << 38);
    const uint64_t neutral_mip = base;
    const uint64_t nomip = 1u | 2u;                     /* LINEAR, no mips */
    CHECK(tp_samp_shift(lod, 0, 1) == lod && tp_samp_shift(nomip, 0, 1) == nomip);           /* s = 0: today's codes */
    CHECK(tp_samp_shift(neutral_mip, 2, 1) == neutral_mip);                                   /* no clamp: the view ends the chain */
    CHECK(tp_samp_shift(nomip, 2, 0) == nomip);                                               /* minify = guest */
    float a, b; int pm;
    CHECK(!tp_samp_lod(lod, &a, &b, &pm));                                                    /* unshifted: nothing to apply */
    const uint64_t s2 = tp_samp_shift(lod, 2, 1);
    CHECK(s2 != lod && (s2 & ~(0x1Full << 59)) == lod);                                       /* only bits 59-63 added */
    CHECK(!(s2 & (0x1Full << 54)) && !(tp_samp_shift(lod, -2, 1) & (0x1Full << 54)) &&
          !(tp_samp_shift(nomip, 4, 1) & (0x1Full << 54)));                                    /* never TEX_BORDER's 54-58 */
    { const uint64_t border = lod | (31ull << 54);                                            /* a border index alone */
      CHECK(!tp_samp_lod(border, &a, &b, &pm)); }                                              /* is not a shift */
    CHECK(tp_samp_lod(s2, &a, &b, &pm) && !pm && a == 3.0f && b == 5.5f);
    const uint64_t zmin = base | (1ull << 53) | (0ull << 26) | (512ull << 38);               /* min 0 stays 0 */
    CHECK(tp_samp_lod(tp_samp_shift(zmin, 1, 1), &a, &b, &pm) && a == 0.0f && b == 3.0f);
    const uint64_t pn = tp_samp_shift(nomip, 2, 1);
    CHECK(tp_samp_lod(pn, &a, &b, &pm) && pm && a == 0.0f && b == 2.0f);                     /* non-mip: levels [0, s] */
    const uint64_t sm = tp_samp_shift(lod, -1, 1);                                            /* a half-size replacement */
    CHECK(tp_samp_lod(sm, &a, &b, &pm) && a == 0.0f && b == 2.5f);
    CHECK(tp_samp_shift(nomip, -1, 1) == nomip);
    const uint64_t pinned = base | (1ull << 53) | (0ull << 26) | (0ull << 38);              /* max LOD 0 (pinned to level 0) */
    CHECK(tp_samp_lod(tp_samp_shift(pinned, 2, 1), &a, &b, &pm) && a == 0.0f && b == 2.0f);
    /* view levels: never past the guest's coarsest level */
    CHECK(tp_view_levels(11, 9, 2) == 11 && tp_view_levels(11, 1, 2) == 3 && tp_view_levels(10, 10, 0) == 10);
    CHECK(tp_view_levels(1, 9, 2) == 1 && tp_view_levels(5, 1, -2) == 1 && tp_view_levels(9, 9, -1) == 8);
    /* scales */
    int s;
    CHECK(tp_scale_log2(512, 256, 1024, 512, &s) && s == 1);
    CHECK(tp_scale_log2(512, 256, 8192, 4096, &s) && s == 4);
    CHECK(tp_scale_log2(512, 256, 128, 64, &s) && s == -2);
    CHECK(tp_scale_log2(300, 200, 1200, 800, &s) && s == 2);
    CHECK(!tp_scale_log2(512, 256, 1024, 1024, &s) && !tp_scale_log2(512, 512, 1536, 1536, &s) && !tp_scale_log2(512, 512, 16384, 16384, &s));
    CHECK(!tp_scale_log2(300, 200, 75, 50, &s) || s == -2);
    CHECK(!tp_scale_log2(6, 6, 3, 3, &s) || s == -1);
    CHECK(!tp_scale_log2(5, 5, 2, 2, &s));                                                    /* not exact */
}

static void test_mips_bc(void)
{
    const uint8_t src[2 * 2 * 4] = { 0, 10, 255, 0,   255, 20, 255, 255,   0, 30, 0, 255,   255, 40, 0, 255 };
    uint8_t d[4];
    tp_mip_down8(src, 2, 2, 4, d, 0);
    CHECK(d[0] == 128 && d[1] == 25 && d[2] == 128 && d[3] == 191);                          /* gamma-space box, rounded */
    tp_mip_down8(src, 2, 2, 4, d, 1);
    CHECK(d[0] == 188 && d[1] == 27 && d[2] == 188 && d[3] == 191);                          /* linear light (sRGB 0/255 -> 188), alpha plain */
    uint8_t row[3 * 1 * 1] = { 9, 0, 0 }; uint8_t o1[1];
    tp_mip_down8(row, 3, 1, 1, o1, 0); CHECK(o1[0] == 5);                                     /* 3x1 -> 1x1: first pair (odd column dropped) */
    const uint16_t s16[4] = { 0, 65535, 65535, 65535 }; uint16_t o16[1];
    tp_mip_down16(s16, 2, 2, 1, o16); CHECK(o16[0] == 49151);
    /* BC1: c0 = pure red (0xF800), c1 = pure blue (0x001F), indices 0,1,2,3 in row 0 */
    const uint8_t blk[8] = { 0x00, 0xF8, 0x1F, 0x00, 0xE4, 0x00, 0x00, 0x00 };
    uint8_t px[4 * 4 * 4];
    tp_bc_decode(px, 16, blk, 4, 4, 1);
    CHECK(px[0] == 255 && px[2] == 0 && px[3] == 255);                 /* index 0: red */
    CHECK(px[4] == 0 && px[6] == 255);                                 /* index 1: blue */
    CHECK(px[8] == 170 && px[10] == 85);                               /* index 2: 2/3 red + 1/3 blue */
    CHECK(px[12] == 85 && px[14] == 170);                              /* index 3 */
    CHECK(px[16] == 255 && px[18] == 0);                               /* row 1: index 0 */
    /* BC3 alpha: a0 = 255, a1 = 0, index 1 everywhere -> 0 */
    uint8_t b3[16] = { 255, 0, 0x49, 0x92, 0x24, 0x49, 0x92, 0x24, 0x00, 0xF8, 0x1F, 0x00, 0, 0, 0, 0 };
    tp_bc_decode(px, 16, b3, 4, 4, 3);
    CHECK(px[3] == 0 && px[63] == 0 && px[0] == 255);
}

/* ---------------------------------------------------------------------------
 * WIC and pack-file decoding
 * -----------------------------------------------------------------------*/
static void test_io(void)
{
    if (!tp_wic()) { printf("no WIC: image tests skipped\n"); CHECK(0); return; }
    const uint32_t W = 64, H = 32;
    uint8_t* bgra = (uint8_t*)malloc(W * H * 4); fill(bgra, W * H * 4);
    size_t n = 0;
    uint8_t* png = tp_png_encode(&GUID_WICPixelFormat32bppBGRA, W, H, W * 4, bgra, &n);
    CHECK(png && n > 0);
    uint32_t w = 0, h = 0; const char* err = NULL;
    uint8_t* rgba = png ? tp_img_decode(png, n, &GUID_WICPixelFormat32bppRGBA, 4, &w, &h, &err) : NULL;
    int exact = rgba && w == W && h == H;
    for (uint32_t i = 0; exact && i < W * H; i++)
        exact = rgba[i * 4] == bgra[i * 4 + 2] && rgba[i * 4 + 1] == bgra[i * 4 + 1] && rgba[i * 4 + 2] == bgra[i * 4] && rgba[i * 4 + 3] == bgra[i * 4 + 3];
    CHECK(exact);                                                                 /* 8-bit RGBA: exact */
    free(rgba);
    { uint8_t g8[64 * 32]; fill(g8, sizeof g8); size_t gn = 0;
      uint8_t* p = tp_png_encode(&GUID_WICPixelFormat8bppGray, W, H, W, g8, &gn);
      uint8_t* back = p ? tp_img_decode(p, gn, &GUID_WICPixelFormat8bppGray, 1, &w, &h, &err) : NULL;
      CHECK(back && !memcmp(back, g8, sizeof g8)); free(back); free(p); }
    { uint16_t g16[64 * 32]; fill((uint8_t*)g16, sizeof g16); size_t gn = 0;
      uint8_t* p = tp_png_encode(&GUID_WICPixelFormat16bppGray, W, H, W * 2, g16, &gn);
      uint8_t* back = p ? tp_img_decode(p, gn, &GUID_WICPixelFormat16bppGray, 2, &w, &h, &err) : NULL;
      CHECK(back && !memcmp(back, g16, sizeof g16)); free(back); free(p); }
    { uint16_t c64[64 * 32 * 4]; fill((uint8_t*)c64, sizeof c64); size_t gn = 0;
      uint8_t* p = tp_png_encode(&GUID_WICPixelFormat64bppRGBA, W, H, W * 8, c64, &gn);
      uint8_t* back = p ? tp_img_decode(p, gn, &GUID_WICPixelFormat64bppRGBA, 8, &w, &h, &err) : NULL;
      CHECK(back && !memcmp(back, c64, sizeof c64)); free(back); free(p); }
    /* PNG -> RGBA8 class: full chain, level 1 = gamma box of level 0 */
    tp_img im;
    CHECK(!tp_img_load(png, n, TP_KIND_PNG, TP_CLS_BC3, 0, &im, &err));
    CHECK(im.dxgi == TP_DXGI_R8G8B8A8_UNORM && im.w == W && im.h == H && im.levels == 7 && im.faces == 1);
    { uint8_t l1[32 * 16 * 4]; tp_mip_down8(im.sub[0], W, H, 4, l1, 0); CHECK(!memcmp(l1, im.sub[1], sizeof l1)); }
    CHECK(im.row_bytes[6] == 4 && im.rows[6] == 1);
    int s = 0;
    CHECK(!tp_img_fits(&im, 32, 16, 0, &s, &err) && s == 1);                     /* a 2x replacement of 32x16 */
    CHECK(!tp_img_fits(&im, 16, 8, 0, &s, &err) && s == 2);
    CHECK(tp_img_fits(&im, 32, 32, 0, &s, &err) != 0);                           /* aspect */
    CHECK(tp_img_fits(&im, 32, 16, 1, &s, &err) != 0);                           /* not a cube */
    tp_img_free(&im);
    /* PNG -> R8G8 (R, G), R8 (gray), R16 */
    CHECK(!tp_img_load(png, n, TP_KIND_PNG, TP_CLS_R8G8, 0, &im, &err) && im.dxgi == TP_DXGI_R8G8_UNORM);
    CHECK(im.sub[0][0] == bgra[2] && im.sub[0][1] == bgra[1] && im.row_bytes[0] == W * 2);
    tp_img_free(&im);
    CHECK(!tp_img_load(png, n, TP_KIND_PNG, TP_CLS_R8G8S, 0, &im, &err) && im.dxgi == TP_DXGI_R8G8_SNORM);
    { /* signed mips: -128 and +127 average to about 0, not 127 */
      tp_img t; memset(&t, 0, sizeof t); uint8_t q[2 * 2 * 2] = { 0x80, 0x7F, 0x7F, 0x80, 0x80, 0x7F, 0x7F, 0x80 };
      t.dxgi = TP_DXGI_R8G8_SNORM; t.w = 2; t.h = 2; t.levels = 1; t.faces = 1; t.sub[0] = q; t.row_bytes[0] = 4; t.rows[0] = 2;
      CHECK(!tp_img_gen_mips(&t, 2, 0) && t.levels == 2 && (t.sub[1][0] == 0xFF || t.sub[1][0] == 0x00)); tp_img_free(&t); }
    tp_img_free(&im);
    CHECK(!tp_img_load(png, n, TP_KIND_PNG, TP_CLS_R8, 0, &im, &err) && im.dxgi == TP_DXGI_R8_UNORM && im.row_bytes[0] == W);
    tp_img_free(&im);
    CHECK(tp_img_load(png, n, TP_KIND_PNG, TP_CLS_F16X4, 0, &im, &err) != 0);    /* floats need DDS */
    /* DDS: BC1 with one level stays one level; sRGB gets the UNORM view format */
    { uint8_t hd[148]; const size_t hn = tp_dds_header(hd, TP_DXGI_BC7_UNORM_SRGB, 64, 64, 1, 0);
      const size_t dn = hn + 16 * 16 * 16; uint8_t* f = (uint8_t*)malloc(dn); memcpy(f, hd, hn); fill(f + hn, dn - hn);
      CHECK(!tp_img_load(f, dn, TP_KIND_DDS, TP_CLS_RGBA8, 0, &im, &err) && im.dxgi == TP_DXGI_BC7_UNORM && im.levels == 1);
      CHECK(im.sub[0] == f + hn);
      CHECK(!tp_img_fits(&im, 16, 16, 0, &s, &err) && s == 2);
      tp_img_free(&im);
      CHECK(tp_img_load(f, dn, TP_KIND_DDS, TP_CLS_R16, 0, &im, &err) != 0);     /* wrong class */
      free(f); }
    { /* B8G8R8A8 DDS becomes RGBA8, with generated levels */
      uint8_t hd[148]; const size_t hn = tp_dds_header(hd, TP_DXGI_B8G8R8A8_UNORM, 8, 8, 1, 0);
      const size_t dn = hn + 8 * 8 * 4; uint8_t* f = (uint8_t*)malloc(dn); memcpy(f, hd, hn); fill(f + hn, dn - hn);
      CHECK(!tp_img_load(f, dn, TP_KIND_DDS, TP_CLS_RGBA8, 0, &im, &err) && im.dxgi == TP_DXGI_R8G8B8A8_UNORM && im.levels == 4);
      CHECK(im.sub[0][0] == f[hn + 2] && im.sub[0][2] == f[hn] && im.sub[0][3] == f[hn + 3]);
      tp_img_free(&im); free(f); }
    { /* a cube DDS fits a cube texture only; a BC texture must be whole blocks */
      uint8_t hd[148]; const size_t hn = tp_dds_header(hd, TP_DXGI_BC1_UNORM, 8, 8, 1, 1);
      const size_t dn = hn + 6 * 4 * 8; uint8_t* f = (uint8_t*)malloc(dn); memcpy(f, hd, hn); fill(f + hn, dn - hn);
      CHECK(!tp_img_load(f, dn, TP_KIND_DDS, TP_CLS_BC1, 0, &im, &err) && im.faces == 6);
      CHECK(!tp_img_fits(&im, 4, 4, 1, &s, &err) && s == 1 && tp_img_fits(&im, 4, 4, 0, &s, &err) != 0);
      tp_img_free(&im); free(f); }
    { tp_img t; memset(&t, 0, sizeof t); t.dxgi = TP_DXGI_BC1_UNORM; t.w = 6; t.h = 6; t.faces = 1; t.levels = 1;
      CHECK(tp_img_fits(&t, 3, 3, 0, &s, &err) != 0);
      CHECK(!tp_img_fits_ex(&t, 3, 3, 0, 1, &s, &err) && s == 1); }   /* a device that takes unaligned BC */
    /* garbage and huge images are refused (the header is read before decoding) */
    { uint8_t junk[300]; fill(junk, sizeof junk);
      CHECK(tp_img_load(junk, sizeof junk, TP_KIND_PNG, TP_CLS_RGBA8, 0, &im, &err) != 0); }
    { uint8_t big[64]; memcpy(big, png, 33);
      big[16] = 0; big[17] = 1; big[18] = 0x86; big[19] = 0xA0;            /* width 100000 */
      big[20] = 0; big[21] = 1; big[22] = 0x86; big[23] = 0xA0;
      err = NULL;
      CHECK(tp_img_load(big, 33, TP_KIND_PNG, TP_CLS_RGBA8, 0, &im, &err) != 0);
      uint32_t ww, hh; int dep, ct; CHECK(tp_png_ihdr(png, n, &ww, &hh, &dep, &ct) == 0 && ww == W && hh == H && dep == 8); }
    { uint8_t big[64]; memcpy(big, png, 33);
      big[16] = 0; big[17] = 0; big[18] = 0x30; big[19] = 0x00;            /* 12288 x 12288: over TP_MAX_REP_DIM */
      big[20] = 0; big[21] = 0; big[22] = 0x30; big[23] = 0x00;
      err = NULL;
      CHECK(tp_img_load(big, 33, TP_KIND_PNG, TP_CLS_RGBA8, 0, &im, &err) != 0 && err && strstr(err, "too large")); }
    free(png); free(bgra);
}

int main(void)
{
    test_identity();
    test_uniform_veto();
    test_names();
    test_dds();
    test_sfo_json();
    test_sampler();
    test_mips_bc();
    test_io();
    printf("test_texpack: %d passed, %d failed\n", g_pass, g_fail);
    return g_fail ? 1 : 0;
}
