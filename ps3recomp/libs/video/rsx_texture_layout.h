/*
 * ps3recomp - RSX texture layout: format class, sizes, and swizzle addressing
 *
 * Working out what shape a guest texture is -- how many bytes a row takes, how
 * many rows there are, whether the texels are Morton-ordered, where texel
 * (x, y) actually lives -- is RSX semantics. It has nothing to do with the host
 * graphics API, which only needs the answers.
 *
 * It lived inside rsx_d3d12_backend.c's uploader, which is why the Metal
 * backend has no textures at all: a second backend cannot sample a guest
 * texture without first re-deriving all of this. Pulling it out is what makes
 * that possible without a third copy (see rsx_vertex_fetch.h for how the
 * second copy of the vertex fetch worked out).
 *
 * Scope is every texture format the hardware has (rsx_texture_format_known).
 * Anything else falls back to one byte per texel, exactly as it did before, so
 * an unrecognised format degrades rather than reading out of bounds.
 */
#ifndef PS3RECOMP_RSX_TEXTURE_LAYOUT_H
#define PS3RECOMP_RSX_TEXTURE_LAYOUT_H

#include "ps3emu/ps3types.h"

#ifdef __cplusplus
extern "C" {
#endif

/* Host-neutral format class: what the DECODED image is, which is not always
 * what the guest stored. A backend maps these to its own enum -- DXGI,
 * MTLPixelFormat, VkFormat -- rather than each deriving them from the RSX
 * format byte.
 *
 * Two rules decide whether a guest format keeps its bits or is converted.
 * Anything the host has a matching format for keeps them, byte-swapped out of
 * the guest's big-endian order. The packed 16-bit colour formats do not: RSX
 * numbers their fields from the high bit of a big-endian half-word, which is
 * neither of the orders D3D12 and Metal offer, so they are unpacked to RGBA8
 * on the CPU rather than fed to a host 5:6:5 or 5:5:5:1 format that would read
 * their channels rotated. The live draw engine unpacks them the same way. */
typedef enum {
    RSX_TEXFMT_R8 = 0,   /* B8, and the fallback for anything unrecognised */
    RSX_TEXFMT_R8G8,     /* G8B8, COMPRESSED_HILO8, COMPRESSED_HILO_S8 (the
                          * bytes; HILO_S8's are two's complement, which a
                          * backend expresses with a signed view format)  */
    RSX_TEXFMT_R8G8B8A8, /* A8R8G8B8, D8R8G8B8, the packed 16-bit ones, and
                          * the 4:2:2 pairs B8R8_G8R8 / R8B8_R8G8 unpacked */
    RSX_TEXFMT_BC1,      /* DXT1                                           */
    RSX_TEXFMT_BC2,      /* DXT23                                          */
    RSX_TEXFMT_BC3,      /* DXT45                                          */
    RSX_TEXFMT_R16,      /* X16 and DEPTH16: one 16-bit unorm channel      */
    RSX_TEXFMT_R16G16,   /* Y16_X16: two 16-bit unorm channels             */
    RSX_TEXFMT_R16G16F,  /* Y16_X16_FLOAT                                  */
    RSX_TEXFMT_R16G16B16A16F, /* W16_Z16_Y16_X16_FLOAT                     */
    RSX_TEXFMT_R32F,     /* X32_FLOAT, and the depth formats DEPTH24_D8,
                          * DEPTH24_D8_FLOAT and DEPTH16_FLOAT decoded to it */
    RSX_TEXFMT_R32G32B32A32F  /* W32_Z32_Y32_X32_FLOAT                     */
} rsx_texfmt;

/* 1 when the SET_TEXTURE_FORMAT byte `rsx_fmt` (LN/UN flags ignored) is one of
 * the hardware's texture formats, 0 otherwise. The set is libgcm's
 * CELL_GCM_TEXTURE_* list (PSL1GHT rsx/gcm_sys.h GCM_TEXTURE_FORMAT_*: the
 * format field is those codes | 0x80): B8 0x81, A1R5G5B5 0x82, A4R4G4B4 0x83,
 * R5G6B5 0x84, A8R8G8B8 0x85, COMPRESSED_DXT1/23/45 0x86-0x88, G8B8 0x8B,
 * COMPRESSED_B8R8_G8R8 0x8D, COMPRESSED_R8B8_R8G8 0x8E, R6G5B5 0x8F,
 * DEPTH24_D8 0x90, DEPTH24_D8_FLOAT 0x91, DEPTH16 0x92, DEPTH16_FLOAT 0x93,
 * X16 0x94, Y16_X16 0x95, R5G5B5A1 0x97, COMPRESSED_HILO8 0x98,
 * COMPRESSED_HILO_S8 0x99, W16_Z16_Y16_X16_FLOAT 0x9A, W32_Z32_Y32_X32_FLOAT
 * 0x9B, X32_FLOAT 0x9C, D1R5G5B5 0x9D, D8R8G8B8 0x9E, Y16_X16_FLOAT 0x9F.
 * rsx_texture_layout() describes and rsx_texture_decode() converts every one
 * of them. */
int rsx_texture_format_known(u32 rsx_fmt);

/* 1 for the four depth formats (DEPTH24_D8, DEPTH24_D8_FLOAT, DEPTH16,
 * DEPTH16_FLOAT): sampled as one depth value, or -- with a depth comparison
 * function in TEXTURE_ADDRESS bits 28-31 -- as the result of comparing it. */
int rsx_texture_format_is_depth(u32 rsx_fmt);

typedef struct {
    rsx_texfmt fmt;
    u32  base_format;     /* SET_TEXTURE_FORMAT byte with LN/UN masked off   */
    int  compressed;      /* block-compressed: rows are rows of 4x4 blocks   */
    int  swizzled;        /* texels are Morton/Z-ordered, not row-major      */
    u32  bytes_per_texel; /* SOURCE bytes per texel; 0 when compressed       */
    u32  block_bytes;     /* 0 when not compressed (8 for BC1, else 16)      */
    u32  row_bytes;       /* SOURCE row stride: one texel row, or block row  */
    u32  rows;            /* texel rows, or block rows                       */
    u32  face_bytes;      /* row_bytes * rows: one face, one mip level       */
    u32  dst_bytes_per_texel; /* DECODED bytes per texel; 0 when compressed  */
    u32  dst_row_bytes;   /* DECODED row, tightly packed                     */
} rsx_tex_layout;

/* Classify `rsx_fmt` (the NV4097 SET_TEXTURE_FORMAT byte) at `w` x `h`.
 *
 * `swizzled` is set when the LN bit (0x20) is clear, the format is not
 * compressed, and both dimensions are powers of two -- the hardware only
 * swizzles under those conditions, and compressed data is never swizzled.
 * Treating a swizzled texture as linear is what produced diagonal-stripe
 * garbage on LBP's loading screen, so the flag is load-bearing.
 *
 * The source and the decoded image are described separately because they are
 * not always the same shape: a packed 16-bit texel is two bytes in guest
 * memory and four on the host, so `row_bytes` sizes the read and
 * `dst_row_bytes` the write. They are equal for every format that keeps its
 * bits. */
void rsx_texture_layout(u32 rsx_fmt, u32 w, u32 h, rsx_tex_layout* out);

/* As rsx_texture_layout(), with SET_TEXTURE_CONTROL3's row pitch.
 *
 * A LINEAR texture whose pitch register is set stores its rows that many bytes
 * apart rather than w * bytes_per_texel; swizzled and compressed images have no
 * pitch and ignore it, as the live draw engine does. A pitch narrower than one
 * texel row is ignored too: it cannot describe the image, and honouring it
 * would make face_bytes too small to cover the bytes the decode then reads.
 * (This is one level's helper; rsx_texture_mip_chain is the whole texture's
 * layout and also applies the pitch to an LN compressed texture.) */
void rsx_texture_layout_pitched(u32 rsx_fmt, u32 w, u32 h, u32 pitch,
                                rsx_tex_layout* out);

/* --- mip chains and cube faces -------------------------------------------
 *
 * A guest texture is not one image. SET_TEXTURE_FORMAT's level count says how
 * many mip levels follow level 0, packed one after another, and bit 2 says the
 * whole thing is repeated for six cube faces. Where each of those starts is
 * arithmetic on the format and the dimensions, so it lives here with the rest
 * of the layout rather than in each backend.
 */

/* 1x1 is 13 halvings below 4096, the largest texture the hardware takes; the
 * live draw engine caps its own level arrays at 14 for the same reason. */
#define RSX_MAX_TEXTURE_LEVELS 14

typedef struct {
    u32 w, h;            /* texel dimensions of this level              */
    u32 offset;          /* byte offset from the start of the face      */
    rsx_tex_layout tl;   /* this level's own layout                     */
} rsx_tex_level;

/* Levels a `w` x `h` texture whose SET_TEXTURE_FORMAT count is `levels` has:
 * the count (0 read as 1, at most RSX_MAX_TEXTURE_LEVELS) clamped to the
 * halvings down to 1x1. What rsx_texture_mip_chain returns, without the
 * chain. 0 for a zero dimension. */
u32 rsx_texture_level_count(u32 w, u32 h, u32 levels);

/* The row pitch every level of a LINEAR (LN) texture uses, or 0 when the
 * levels are packed at their own size: swizzled formats, LN-clear compressed
 * ones, and a pitch narrower than level 0's packed row (0 = unset included). */
u32 rsx_texture_uniform_pitch(u32 rsx_fmt, u32 w, u32 h, u32 pitch);

/* Describe the mip chain of a `w` x `h` `rsx_fmt` texture into `out`, which
 * holds RSX_MAX_TEXTURE_LEVELS entries. Returns how many levels were written:
 * rsx_texture_level_count(w, h, levels).
 *
 * Levels follow each other with no padding. A swizzled texture's levels are
 * each Morton-ordered within themselves, which falls out of classifying every
 * level separately: halving a power of two stays a power of two, so a
 * swizzled level 0 has swizzled levels below it (a level with a dimension of 1
 * is plain rows), and a linear one -- LN, or a non-power-of-two size -- linear
 * levels, even where a level halves down to a power of two. Compressed levels
 * are whole 4x4 blocks: a 2x2 or 1x1 level is one block, a 256x2 one a row of
 * 64 blocks.
 *
 * `pitch` is SET_TEXTURE_CONTROL3's row pitch. A LINEAR texture (LN set)
 * steps the rows of EVERY level by it, not only level 0's -- the hardware has
 * one pitch register per unit (nouveau's nv30/nv40 "uniform_pitch" miptrees,
 * RPCS3's padded_row layout), so level n takes pitch * its (block) rows. This
 * applies to LN compressed textures too, whose tl.row_bytes is then the pitch
 * and tl.dst_row_bytes the packed block row. See rsx_texture_uniform_pitch for
 * when the pitch is not used. */
u32 rsx_texture_mip_chain(u32 rsx_fmt, u32 w, u32 h, u32 levels, u32 pitch,
                          rsx_tex_level* out);

/* Stride from one cube face to the next.
 *
 * The face stride is NOT one level-0 image: RSX stores each face as its own
 * complete mip pyramid, aligned to 128 bytes (a LINEAR texture's faces are not
 * aligned). Assuming mip-0-sized strides makes face 1 land inside face 0's mip
 * chain, which is what the D3D12 backend's dumps showed before it was fixed --
 * every face after the first a progressively smaller copy of the first. */
u32 rsx_texture_cube_face_stride(u32 rsx_fmt, u32 w, u32 h, u32 levels,
                                 u32 pitch);

/* Byte offset of texel (x, y) within a swizzled (Morton-ordered) image whose
 * dimensions are 2^log2w by 2^log2h, in texels -- multiply by bytes_per_texel.
 * Interleaves the low bits of x and y, then appends whichever axis still has
 * bits left when the other is exhausted (non-square images). */
u32 rsx_swizzle_offset(u32 x, u32 y, u32 log2w, u32 log2h);

/* ceil(log2(v)); 0 for v <= 1. */
u32 rsx_log2_ceil(u32 v);

/* Convert one face/level of a guest texture into host-ready rows.
 *
 *   dst       destination, at least dst_pitch * tl->rows bytes
 *   dst_pitch destination row stride (the host API's alignment,
 *             >= dst_row_bytes)
 *   src       guest bytes for this face, already resolved to a host pointer
 *   w, h      texel dimensions
 *   tl        layout from rsx_texture_layout() for the same w/h/format
 *   argb_as_rgba  see rsx_texture_argb_is_rgba()
 *
 * Undoes Morton ordering where the layout says the source is swizzled, and
 * puts every channel where the host expects it: A8R8G8B8's guest byte order
 * (A,R,G,B) becomes R,G,B,A, the packed 16-bit formats are unpacked to RGBA8,
 * DEPTH24_D8's integer depth and the float depth formats become a float32,
 * the 4:2:2 pairs (B8R8_G8R8, R8B8_R8G8: two texels per word, sharing B and
 * G) are unpacked to one RGBA8 texel each, and anything wider than a byte
 * that the host takes natively is swapped out of big-endian. Compressed
 * formats are copied block-row by block-row without touching the payload,
 * because BC1/2/3 are bit-identical to DXT1/23/45.
 *
 * Output is always tightly packed within each row, so a backend only supplies
 * the destination and its pitch -- it needs to know nothing about swizzling,
 * channel order, endianness or block sizes.
 */
void rsx_texture_decode(void* dst, u32 dst_pitch,
                        const u8* src, u32 w, u32 h,
                        const rsx_tex_layout* tl, int argb_as_rgba);

/* --- component remap (NV4097 TEXTURE_CONTROL1 crossbar) ------------------
 *
 * Each of the texture's four outputs is either a channel of the sampled
 * resource or a forced constant. These are the selector values
 * rsx_texture_component_remap() writes.
 *
 * 0..3 index the UPLOADED RESOURCE's components, which rsx_texture_decode()
 * always lays out as R,G,B,A -- BC1/2/3 decode to RGBA the same way, so both
 * paths agree. (D3D12 happens to encode force-zero and force-one as 4 and 5
 * too, so its backend can pass these through; that is a convenience, not the
 * reason for the values.) */
#define RSX_REMAP_ZERO 4u   /* force 0.0 */
#define RSX_REMAP_ONE  5u   /* force 1.0 */

/* Decode TEXTURE_CONTROL1's crossbar for `rsx_fmt`.
 *
 * `out` receives the selector for each output IN THE CROSSBAR'S OWN FIELD
 * ORDER: out[0] = A, out[1] = R, out[2] = G, out[3] = B. A backend reorders
 * them into whatever its API wants.
 *
 * Layout of control1: the low byte is the crossbar, two bits per output,
 * selecting the source from the presented vector {A,R,G,B}; the next byte is
 * the per-output operation, 0 = force zero, 1 = force one, 2 = use the
 * crossbar. A control word of 0 means "unset" and is treated as the hardware
 * identity, 0xAAE4.
 *
 * The field order is load-bearing and has been got wrong before. Running the
 * fields backwards (B,G,R,A) makes 0xAAE4 -- the documented identity -- decode
 * to a channel rotation, and makes 0xAA1B look like the identity instead. That
 * bug was then papered over by bending the DXT lane table to cancel it, so DXT
 * sampled correctly while every A8R8G8B8 texture came back permuted: Rubber
 * Ducky's bump maps returned (R,A,A) and drove the scene's magenta and green
 * casts. test_texture_layout.c asserts 0xAAE4 is the identity and 0xAA1B is
 * not, which is precisely that regression.
 *
 * The presented vector depends on the format (libgcm's remap layout, PSL1GHT
 * rsx/gcm_sys.h GCM_TEXTURE_REMAP_*: COLOR A/R/G/B = 0..3 at bits 0/2/4/6,
 * TYPE ZERO/ONE/REMAP at bits 8/10/12/14, ORDER XYXY = 0 / XXXY = 1 at bit
 * 16). The four-channel formats present their channels as stored. The others
 * replicate what they have; which lanes get what is not in the public
 * documentation and follows RPCS3's hardware-tested tables (VKFormats.cpp
 * get_component_mapping, RSXTexture.cpp decoded_remap), lanes listed A,R,G,B
 * with resource components R=0, G=1:
 *   B8                 {1, R, R, R}         G8B8      {G, R, G, R}
 *   depth (4 formats)  {R, R, R, R}         X32_FLOAT {R, R, R, R}
 *   X16                {R, 1, R, 1}         Y16_X16   {G, R, G, R}
 *   HILO8 / HILO_S8    {R, G, R, G}         Y16_X16_FLOAT {R, G, R, G}
 * X16, Y16_X16 and the two HILO formats take their crossbar in 16-bit blocks:
 * only the low bytes 0xE4 (as stored) and 0x4E (blocks swapped) are valid,
 * and the hardware reads 0xE4 as 0x66 (ORDER XYXY) or 0x56 (XXXY), 0x4E as
 * 0x99 / 0xA9, 0xEE as 0xAA and 0x44 as 0x55. The float formats cannot be
 * remapped at all (the crossbar byte reads as 0xE4; Y16_X16_FLOAT as 0x66 /
 * 0x56). The operation byte (force 0 / 1) applies to every format. RPCS3
 * takes any of bits 16-31 as the order bit; this follows libgcm, bit 16. */
void rsx_texture_component_remap(u32 control1, u32 rsx_fmt, u8 out[4]);

/* The crossbar word the hardware actually uses for `rsx_fmt` -- control1 with
 * the 16-bit-block and float rewrites above applied (0 read as 0xAAE4). */
u32 rsx_texture_decoded_control1(u32 control1, u32 rsx_fmt);

/* --- per-texel processing ---------------------------------------------------
 *
 * Three per-channel conversions sit between the texel fetch and the program,
 * each gated by the format (RPCS3 get_format_features; on hardware the
 * forbidden combinations hang the GPU or are ignored):
 *   signed  TEXTURE_FILTER bits 28-31 (A,R,G,B lanes; nouveau rnndb
 *           NV40_3D_TEX_FILTER_SIGNED_*): two's complement, max(s/127, -1).
 *           Named per presented lane, so it follows the crossbar to the
 *           outputs. The base 8-bit formats and Y16_X16 (16-bit).
 *   gamma   TEXTURE_ADDRESS bits 20-23 (R,G,B,A outputs; PSL1GHT
 *           NV40TCL_TEX_GAMMA_SHIFT 20, GCM_TEXTURE_GAMMA_R..A): sRGB to
 *           linear. Base formats only; never on a signed channel.
 *   expand  TEXTURE_ADDRESS bits 12-15 == UNSIGNED_REMAP_BIASED (1)
 *           (NV40TCL_TEX_UREMAP_SHIFT 12): 2c - 1 on the outputs the crossbar
 *           reads from the texture, except signed or gamma ones. Base formats,
 *           depth, X16, Y16_X16, HILO8.
 * A depth format with a comparison function (TEXTURE_ADDRESS bits 28-31,
 * NV40TCL_TEX_ZFUNC_SHIFT 28, libgcm CELL_GCM_TEXTURE_ZFUNC_*) returns the
 * comparison of its texels against the coordinate's r, filtered (PCF) when
 * the filter is linear; ZFUNC_NEVER (0) samples the depth value itself, as
 * nouveau programs a depth texture with comparison off (RCOMP 0). */
#define RSX_TEXFEAT_SIGNED 1u   /* the signed bits apply                     */
#define RSX_TEXFEAT_GAMMA  2u   /* the gamma bits apply                      */
#define RSX_TEXFEAT_BIASED 4u   /* UNSIGNED_REMAP_BIASED applies             */
#define RSX_TEXFEAT_16BIT  8u   /* 16-bit channels (X16, Y16_X16)            */
u32 rsx_texture_format_features(u32 rsx_fmt);

typedef struct {
    u32 expand;   /* outputs R,G,B,A (bits 0-3): 2c - 1                     */
    u32 gamma;    /* outputs R,G,B,A: sRGB -> linear                        */
    u32 sext;     /* outputs R,G,B,A: signed (two's complement) channels    */
    int sext16;   /* sext is on 16-bit channels (Y16_X16)                   */
    int depth;    /* depth format: depth value, or comparison if zfunc != 0 */
    u32 zfunc;    /* depth: CELL_GCM_TEXTURE_ZFUNC_* (texel OP reference)   */
    int zlinear;  /* depth: 2x2 bilinear filter of the results (PCF)        */
} rsx_texproc_ctl;

/* What the hardware does to a texel of `rsx_fmt` bound with these registers
 * between the fetch and the program. Out-of-range (zero) control1 is the
 * identity, as for rsx_texture_component_remap. */
void rsx_texture_texproc(u32 rsx_fmt, u32 control1, u32 address, u32 filter,
                         rsx_texproc_ctl* out);

/* TEX_RGBA: treat A8R8G8B8 source bytes as already R,G,B,A and copy them
 * straight through.
 *
 * PSGL uploads its converted textures as GL_RGBA/GL_UNSIGNED_INT_8_8_8_8,
 * which on the big-endian PPU lays the bytes down R,G,B,A even though the GCM
 * format field says A8R8G8B8 -- and the format field alone cannot tell the two
 * apart. Off by default: what looked like a channel rotation turned out to be
 * the TEXTURE_CONTROL1 crossbar being read backwards, and with the crossbar
 * decoded correctly this applies the rotation a second time.
 *
 * Read once and cached. Lives here rather than in each backend so they cannot
 * disagree about it. */
int rsx_texture_argb_is_rgba(void);

#ifdef __cplusplus
}
#endif
#endif /* PS3RECOMP_RSX_TEXTURE_LAYOUT_H */
