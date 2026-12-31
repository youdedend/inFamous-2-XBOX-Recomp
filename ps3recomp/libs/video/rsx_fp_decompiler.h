/*
 * ps3recomp - RSX Fragment Program (NV40 ISA) → HLSL decompiler
 *
 * Translates an RSX fragment shader (NVIDIA NV40 "nvfx" fragment program
 * encoding) into an HLSL pixel shader source string suitable for D3DCompile.
 *
 * See docs/RSX_FRAGMENT_PROGRAM.md for the instruction encoding reference
 * (sourced from Mesa/nouveau nvfx_shader.h). This module is self-contained:
 * it has no D3D12 dependency and can be built/tested standalone.
 */

#ifndef PS3RECOMP_RSX_FP_DECOMPILER_H
#define PS3RECOMP_RSX_FP_DECOMPILER_H

#include "ps3emu/ps3types.h"

#ifdef __cplusplus
extern "C" {
#endif

#define RSX_FP_BUFFERED_CONSTANTS_API 1
#define RSX_FP_MAX_INLINE_CONSTANTS 2048u

/* Runtime payload for a structurally decompiled fragment program. Values are
 * retained as host-order IEEE-754 bit patterns so signed zero, infinities,
 * NaNs, and NaN payloads survive the guest-word conversion exactly. One slot
 * is consumed per instruction that references CONST; multiple CONST operands
 * in that instruction share the slot, matching the RSX encoding. */
typedef struct rsx_fp_constant_block {
    u32 count;
    u32 values[RSX_FP_MAX_INLINE_CONSTANTS][4];
} rsx_fp_constant_block;

/* Read one fragment-program word from guest (PS3) memory: big-endian load
 * followed by a 16-bit half-word swap, yielding a host-order instruction
 * word. The decoder operates on host-order words. */
u32 rsx_fp_read_word(const u8* p);
u32 rsx_fp_sanitize_constant_word(u32 w);
extern unsigned long long g_rsx_fp_nonfinite_constants;

/* Decompile an NV40 fragment program into an HLSL pixel shader.
 *
 *   ucode     : pointer to the fragment-program bytecode in guest memory
 *               (big-endian, half-word-swapped — i.e. exactly as the RSX
 *               reads it; this function applies rsx_fp_read_word internally).
 *   max_bytes : safety bound on how far to read (program stops at PROGRAM_END
 *               or when this many bytes are consumed).
 *   out       : caller buffer for the generated HLSL (NUL-terminated).
 *   out_size  : size of `out` in bytes.
 *
 * Returns the number of instructions decoded (>=0) on success, or -1 on
 * error (null args, output overflow). The emitted entry point is
 * `float4 main(PSInput input) : SV_TARGET`, matching the backend's
 * placeholder PSInput { float4 position : SV_POSITION; float4 col : COLOR; }.
 *
 * Texture sampling and full input plumbing are partial — see the doc's
 * "Integration TODO". Unhandled opcodes emit a comment and a safe default so
 * the shader still compiles.
 *
 *   ctrl : the NV4097_SET_SHADER_CONTROL word (reg 0x1D60) for this program.
 *          Bit 0x40 (CELL_GCM_SHADER_CONTROL_32_BITS_EXPORTS) selects the
 *          fragment-output register set: clear => fp16 output (color = h0),
 *          set => fp32 output (color = r0). Pass RSX_FP_CTRL_AUTO when no
 *          control word is available (standalone tests) to fall back to the
 *          legacy "whichever of r0/h0 was written" heuristic. */
#define RSX_FP_CTRL_AUTO 0xFFFFFFFFu
int rsx_fp_decompile(const u8* ucode, u32 max_bytes, u32 ctrl, char* out, u32 out_size);

/* Colour targets the next decompile must feed however few export registers the
 * program writes (1..4; the caller's bound MRT count). RSX writes every enabled
 * target from its export register -- h0/h4/h6/h8 or r0/r2/r3/r4 -- and an
 * export the program never wrote holds 0 (RPCS3 FragmentProgramDecompiler
 * initialises all four; some titles rely on it instead of clearing a G-buffer
 * plane). A D3D pixel shader that does not output a bound target leaves it
 * untouched instead. Ignored for RSX_FP_CTRL_AUTO. */
void rsx_fp_set_min_targets(u32 n);

/* How the next BUFFERED decompile samples each texture unit, two bits per unit
 * (unit u at bits 2u..2u+1). 0 (every unit, the default) emits exactly what it
 * always did. Like rsx_fp_set_min_targets this is a setting the caller makes
 * before the decompile and clears after it; it is part of the program's
 * variant key.
 *   RSX_FP_TEX_DEPTH_PACKED  depth texture whose SRV holds the 24-bit depth
 *                            packed into RGBA8 as A,R,G (the D3D12 backend's
 *                            colour alias of a zeta surface, or an A8R8G8B8
 *                            render target read as DEPTH24_D8): rsx_ztex
 *   RSX_FP_TEX_DEPTH         depth texture whose SRV's red is the depth value
 *                            (an upload from guest memory): rsx_ztex
 *   RSX_FP_TEX_SIGNED        the unit has signed channels (rsx_texsx)
 * rsx_ztex compares each texel of the 2x2 footprint with the coordinate's r
 * (z, or z/w for TXP; clamped to [0,1]) by the unit's ZFUNC, then filters the
 * results (PCF) or takes the nearest; ZFUNC 0 returns the (filtered) depth
 * itself. Its control
 * byte in fp_texctl is ZFUNC (bits 0-2) | linear (bit 3) | footprint (bits
 * 5-6: 0 exact, 1 the old gather-at-uv, 2 diagnostic diff) instead of the
 * expand/gamma bits (the byte is the same at every rsx_fp_set_shadow_filter setting; that setting only swaps the
 * kernel the decompiled helper applies). A SIGNED unit's byte marks a signed channel by setting
 * both its expand and its gamma bit, a combination that cannot otherwise
 * occur. Cube units are never DEPTH. */
#define RSX_FP_TEX_NORMAL        0u
#define RSX_FP_TEX_DEPTH_PACKED  1u
#define RSX_FP_TEX_DEPTH         2u
#define RSX_FP_TEX_SIGNED        3u
void rsx_fp_set_tex_modes(u32 modes);

/* Units (bit u) whose texture is UN -- SET_TEXTURE_FORMAT bit 0x40, libgcm
 * CELL_GCM_TEXTURE_UN / PSL1GHT GCM_TEXTURE_FORMAT_UNRM: addressed in texels,
 * not [0,1] -- for the next BUFFERED decompile: a 2D sample of such a unit
 * divides the coordinate's xy by the bound texture's size (rsx_unn, from
 * GetDimensions) before sampling. 0 (the default) emits what it always did.
 * Cube units are never UN. Set and cleared around the decompile like
 * rsx_fp_set_tex_modes, and part of the variant key. */
void rsx_fp_set_tex_unnorm(u32 mask);

/* f[WPOS] (input 0) as NV_fragment_program 3.11.1.1 and SET_SHADER_WINDOW
 * (0x1D88) define it, for BUFFERED decompiles: a program that reads WPOS gets
 *     (pos.x + k.x, pos.y * k.y + k.z, pos.z, 1 / pos.w)
 * from D3D's SV_Position, with k = float4 fp_window, declared in b1 right after
 * fp_texctl (the caller fills it with rsx_raster_wpos_consts: origin and pixel
 * centre). An unbuffered decompile gets (pos.xyz, 1 / pos.w). 0 (the default)
 * = SV_Position as it is, the old HLSL. A setting the caller makes, like
 * rsx_fp_set_tex_modes: the D3D12 backend sets it from FP_WPOS (default 0 --
 * no inFamous 2 program reads WPOS, so the rule has no title instruction
 * behind it, docs/GROUND_TRUTH.md 1.2 rule 2) and fills fp_window; a backend
 * that does not lay out fp_window never sets it. A program that never reads
 * WPOS is byte-identical either way. */
void rsx_fp_set_wpos_window(int on);

/* Shadow filtering for BUFFERED decompiles: how a depth-compare unit that the
 * program samples ONCE filters its comparisons (rsx_ztexs). A process-wide
 * setting made once before the first decompile (the D3D12 backend: the
 * "Shadow filtering" settings row, a restart row), like
 * rsx_fp_set_wpos_window: it is not part of a shader key. Kernel, bits 0-1:
 *   RSX_FP_SHADOW_PS3     0  (the default) one 2x2 bilinear PCF per tap, the
 *                            RSX's -- the HLSL is exactly what it was
 *   RSX_FP_SHADOW_SOFT    1  a tent of 1-texel radius over the texel squares
 *                            (the quadratic B-spline): 3x3 texels per tap
 *   RSX_FP_SHADOW_SOFTER  2  a tent of 2-texel radius over the texel squares:
 *                            5x5 texels per tap
 * Radii are in texels of the bound map (GetDimensions), so they hold at any
 * shadow-map size. Flags (diagnostics / A/B; the defaults are 0):
 *   RSX_FP_SHADOW_POISSON  with SOFTER: 12 bilinear PCF taps of a Poisson disc
 *                          of 2-texel radius, rotated per pixel, instead
 *   RSX_FP_SHADOW_PLANE    a receiver-plane depth bias (below)
 *   RSX_FP_SHADOW_PLANE_LOWER  the same, but the plane only ever LOWERS a
 *                          texel's reference (toward lit), never raises it
 * Receiver-plane depth bias (A/B only): every texel of the wider kernel is
 * compared with the receiver's depth at that texel -- the plane through the
 * pixel from the screen-space derivatives of (u, v, r) (Isidoro, GDC 2006) --
 * instead of the pixel's r; where the plane is degenerate or steeper than
 * rsx_fp_set_shadow_plane_max allows (a 2x2 pixel quad across two surfaces)
 * the pixel keeps the PS3 kernel. Off by default: in inFamous 2 the resolves
 * rebuild the receiver from the depth buffer, and the plane solved from those
 * derivatives is noisy (speckles on posts, crates and Cole), while the wider
 * kernels without it shadow no surface the PS3 kernel leaves lit (2026-10-27,
 * docs/NOTES.md); on a clean analytic slope (tests/test_ztex_pcf.c) it removes
 * the acne a wider reach brings.
 * Units the program samples more than once (the title's own multi-tap
 * resolves: a centre TXP plus four taps at +-0.7 texel), units sampled inside
 * a flow-control block (derivatives), cube units, ZFUNC 0 (a depth read, no
 * comparison), NEAREST units and ZTEX_PCF's diagnostic footprints (fp_texctl
 * bits 5-6 != 0) keep the PS3 kernel; a program with no such unit sampled
 * once is byte-identical to the PS3 HLSL. */
#define RSX_FP_SHADOW_PS3      0u
#define RSX_FP_SHADOW_SOFT     1u
#define RSX_FP_SHADOW_SOFTER   2u
#define RSX_FP_SHADOW_KERNEL   3u          /* mask */
#define RSX_FP_SHADOW_POISSON  4u
#define RSX_FP_SHADOW_PLANE    8u
#define RSX_FP_SHADOW_PLANE_LOWER 16u
void rsx_fp_set_shadow_filter(u32 filter);
u32  rsx_fp_shadow_filter(void);
/* The steepest receiver plane trusted, in depth units (0..1) per texel; a
 * steeper (or degenerate) plane gives the pixel the PS3 kernel. <= 0: no
 * limit. Default RSX_FP_SHADOW_PLANE_MAX_DEFAULT. Set with the filter. */
#define RSX_FP_SHADOW_PLANE_MAX_DEFAULT 0.0005
void rsx_fp_set_shadow_plane_max(double max_per_texel);
/* The per-axis texel weights of a kernel (CPU twin of the HLSL), at the
 * sample position's offset d = p - round(p) in [-0.5, 0.5) from its nearest
 * texel centre (p = uv * size - 0.5): w[0..4] for texels round(p) - 2 ..
 * round(p) + 2. PS3: the bilinear pair (1 - |d| and |d|); SOFT, SOFTER: the
 * tents above. Each sums to 1; the 2-D weight is wx * wy. */
void rsx_fp_shadow_weights(u32 kernel, double d, double w[5]);
/* The units (bit u) the program samples with two or more texture
 * instructions (TEX, TXP, TXD, TXB, TXL), by the same walk as
 * rsx_fp_txl_units; 0xFFFF when it does not terminate inside max_bytes. */
u32 rsx_fp_multi_fetch_units(const u8* ucode, u32 max_bytes);

/* Apply the NV4097 fixed-function alpha test to an already-decompiled pixel
 * shader. D3D12 has no fixed-function alpha test, so the comparison is
 * emitted immediately before the shader's final color return. `func` uses
 * the CELL_GCM comparison values 0x200..0x207 and `ref` is normalized to the
 * render target's component representation. Returns 1 when a test was
 * inserted, 0 for ALWAYS, and -1 if the generated shader could not be
 * patched safely. */
int rsx_fp_apply_alpha_test(char* hlsl, u32 out_size, u32 func, float ref);

/* Decode NV4097_SET_ALPHA_REF for the active surface color format
 * (SET_SURFACE_FORMAT & 0x1F). Ordinary integer render targets use the low 8
 * bits as UNORM8; 11 (W16Z16Y16X16) a half float; 12/13 (W32Z32Y32X32, X32) a
 * 32-bit float. */
float rsx_fp_alpha_ref(u32 raw, u32 surface_color_format);

/* Scale texel-space (RSX_TEX_FMT_UNNORM) coordinates into HLSL's 0..1 range.
 * unnorm_mask selects the units; dim[u] gives that unit's {width, height};
 * cube units are skipped. Returns the number of Sample sites patched, or -1 if
 * the buffer would overflow. A no-op when unnorm_mask is 0. */
int rsx_fp_apply_unnorm_scale(char* hlsl, u32 hlsl_size, u32 unnorm_mask,
                              const u32 dim[][2], u32 cube_mask);

/* Same as rsx_fp_decompile, plus per-texture-unit dimensionality.
 *
 *   tex_cube_mask : bit N set => texture unit N is a CUBEMAP. Cube units are
 *                   declared `TextureCube` and sampled with the full
 *                   3-component direction (a.xyz); 2D units keep `Texture2D`
 *                   and a.xy sampling. Pass 0 for the legacy all-2D behavior
 *                   (rsx_fp_decompile forwards 0, so its output is unchanged
 *                   byte-for-byte).
 *
 * The mask must match what the backend actually binds: a cube unit needs a
 * TextureCube SRV at register tN, and a 2D unit a Texture2D SRV. See the
 * fragment lane report (scratch/a010_reports/fragment.md) for replay_main.c
 * call-site guidance. */
int rsx_fp_decompile_ex(const u8* ucode, u32 max_bytes, u32 ctrl,
                        u32 tex_cube_mask, char* out, u32 out_size);

/* Buffered-constant variant of rsx_fp_decompile_ex. Inline CONST payloads are
 * represented as fp_constants[N] in a b1 PSConstants cbuffer rather than
 * printed as HLSL literals. `out_constant_count` receives the exact slot
 * count and may be NULL. */
int rsx_fp_decompile_buffered_ex(
    const u8* ucode, u32 max_bytes, u32 ctrl, u32 tex_cube_mask,
    char* out, u32 out_size, u32* out_constant_count);

/* Extract the exact runtime inline-CONST payload. Returns the slot count on
 * success or -1 for an unterminated/truncated/oversized program. */
int rsx_fp_collect_constants(
    const u8* ucode, u32 max_bytes, rsx_fp_constant_block* out);

/* Canonical structural fragment-program hash. Instruction bytes and their
 * order are hashed; inline CONST payload bytes are skipped. Returns zero for
 * malformed input. */
u64 rsx_fp_structural_hash(const u8* ucode, u32 max_bytes, u64 seed);

/* Hash the exact legacy HLSL literal spellings (%g) for a program while also
 * retaining structural identity. This is intended for aggregate diagnostics;
 * PSO identity should use rsx_fp_structural_hash in buffered mode. */
u64 rsx_fp_literal_source_hash(
    const u8* ucode, u32 max_bytes, u64 seed);

/* Buffered-alpha counterpart to rsx_fp_apply_alpha_test. It emits the compare
 * against fp_alpha.x from PSConstants instead of embedding a numeric value. */
int rsx_fp_apply_alpha_test_buffered(
    char* hlsl, u32 out_size, u32 func);

/* One walk for per-draw use: program byte size (as rsx_fp_program_size),
 * structural hash (bit-identical to rsx_fp_structural_hash(ucode, max_bytes,
 * seed)), the inline constants (same slots and sanitized values as
 * rsx_fp_collect_constants, without its 32 KB clear; consts may be NULL) and
 * the texture units TEX/TXP/TXD/TXL/TXB sample (out_tex_mask may be NULL).
 * Returns the constant count, or -1 where rsx_fp_collect_constants would
 * (unterminated, truncated slot, more than max_consts slots). */
int rsx_fp_scan_program(const u8* ucode, u32 max_bytes, u64 seed,
                        u32 (*consts)[4], u32 max_consts,
                        u32* out_size, u64* out_hash, u32* out_tex_mask);
/* rsx_fp_scan_program, plus the byte offset of every inline constant slot
 * it read (slot_offs[0 .. return value); at most min(max_consts,
 * max_bytes / 32) entries are written; may be NULL).
 * Everything but the constant values is a function of the instruction words
 * alone: a program whose bytes outside those slots are unchanged scans the
 * same apart from the constants. */
int rsx_fp_scan_program_slots(const u8* ucode, u32 max_bytes, u64 seed,
                              u32 (*consts)[4], u32 max_consts,
                              u32* out_size, u64* out_hash, u32* out_tex_mask,
                              u32* slot_offs);
/* The texture units the program samples with TXL (absolute LOD), by the same
 * instruction walk; 0xFFFF when it does not terminate inside max_bytes. */
u32 rsx_fp_txl_units(const u8* ucode, u32 max_bytes);

/* Alpha test whose comparison AND reference come from b1, so it is not a
 * shader variant per function: fp_alpha.x = reference, fp_alpha.y = CELL_GCM
 * func - 0x200 (0 NEVER .. 7 ALWAYS), fp_alpha.z = how to quantize the alpha
 * before comparing (0 raw; 1 to 8 bits, compared as an integer 0..255, so the
 * reference must be the raw 8-bit value; 2 to fp16 -- the target's precision).
 * Tests colour target 0 (t0 for MRT programs). Only valid on
 * rsx_fp_decompile_buffered_ex output. Returns 1 when inserted, -1 if the
 * shader could not be patched. */
int rsx_fp_apply_alpha_test_dynamic(char* hlsl, u32 out_size);

/* NV4097_SET_SHADER_PACKER: every colour target's R,G,B leave the program
 * encoded linear->sRGB (saturated; alpha unchanged), as the RSX output path
 * does before the ROP quantizes and blends (RPCS3 RSXROPEpilogue
 * _ENABLE_FRAMEBUFFER_SRGB). Wraps the final return, so call it after
 * rsx_fp_apply_alpha_test_dynamic. Returns 1 when inserted, -1 if the shader
 * could not be patched. */
int rsx_fp_apply_srgb_output(char* hlsl, u32 out_size);

/* Plan one 256-byte-aligned allocation in a fence-retired PS constant ring.
 * Returns 1 when it fits, 0 when the caller must submit/wait/reset first, and
 * -1 when one allocation can never fit. */
int rsx_fp_constant_ring_plan(
    u32 used, u32 capacity, u32 data_bytes,
    u32* out_offset, u32* out_allocation_bytes);

/* Plan one already-aligned fixed-size vertex-constant block.  The caller must
 * fence and retry from offset zero when this returns 0; silently dropping the
 * draw would leave a multi-buffered display surface on an older generation. */
int rsx_vertex_constant_ring_plan(
    u32 used, u32 capacity, u32 block_bytes, u32* out_offset);

/* Return the mnemonic for an NV40 fragment opcode (or "?" if unknown).
 * Useful for disassembly/logging. */
const char* rsx_fp_opcode_name(u32 opcode);

/* TEX_bx2 channel mask for one bound texture unit: R,G,B,A = bits 0-3, the
 * channels a _bx2 sample of it expands to 2c - 1 (gamma off) -- those its
 * crossbar reads (TEXTURE_CONTROL1 remap op REMAP; 0 = identity 0xAAE4)
 * minus the signed ones (TEXTURE_FILTER bits 28-31, A,R,G,B), and 0 for a
 * format without the hardware expansion (float formats, HILO_S8; RPCS3
 * get_format_features). `format` is the TEXTURE_FORMAT byte (LN/UN bits
 * ignored). Buffered programs read unit u's mask from bits 4u..4u+3 of
 * fp_alpha.w (units 0-7; see rsx_texproc_bx2 in the .c). */
u32 rsx_fp_bx2_channel_mask(u32 format, u32 remap, u32 filter);

/* Total byte length of the fragment program at `ucode` (including inline
 * CONST slots), up to and including the PROGRAM_END instruction, bounded by
 * `max_bytes`. Returns 0 if no terminator is found within the bound. Shared
 * walk logic so callers (e.g. a shader cache hashing the bytecode) agree with
 * the decompiler on where a program ends. */
u32 rsx_fp_program_size(const u8* ucode, u32 max_bytes);

#ifdef __cplusplus
}
#endif

/* Kept from this tree (see the .c) -- used by rsx_d3d12_backend.c. */
int rsx_fp_extract_consts(const u8* ucode, u32 max_bytes, float* out, int max_out);
u32 rsx_fp_code_hash(const u8* ucode, u32 max_bytes);
#endif /* PS3RECOMP_RSX_FP_DECOMPILER_H */
