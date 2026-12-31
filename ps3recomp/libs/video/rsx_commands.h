/*
 * ps3recomp - RSX Command Buffer Processor
 *
 * The PS3's RSX (Reality Synthesizer) is an NV47-class GPU that receives
 * rendering commands through a ring buffer. Games write NV47xx method
 * calls to this buffer via cellGcm, and the RSX processes them.
 *
 * In recompilation, we intercept the command buffer and translate
 * NV47xx methods to the host graphics API (D3D12 on Windows, Vulkan
 * on Linux/macOS).
 *
 * Architecture:
 *   Game code → cellGcmSys (state tracking) → command buffer → RSX processor
 *                                                                  ↓
 *                                                          Host GPU backend
 *
 * Reference: NV47xx method registers documented in envytools/rnndb
 * and RPCS3's RSX module (rpcs3/Emu/RSX/).
 */

#ifndef PS3RECOMP_RSX_COMMANDS_H
#define PS3RECOMP_RSX_COMMANDS_H

#include "ps3emu/ps3types.h"
#include "ps3emu/error_codes.h"

#ifdef __cplusplus
extern "C" {
#endif

/* TX1 TEX_FENCE (rsx_commands.c, set by the D3D12 backend's texture cache):
 * called at a completion point the PPU or an SPU can wait on -- SET_REFERENCE
 * (kind 0, also for a reference cellGcmSys's resync rescues), a back-end label
 * (kind 1), a texture-read label (kind 2: a fence only with
 * TEX_FENCE_TEXREAD=1) -- after the reports are delivered and before the point
 * is visible. NULL: no hook (TEX_FENCE=0). */
extern void (*g_rsx_tex_fence_hook)(int kind);

/* ---------------------------------------------------------------------------
 * NV47xx Method Register Addresses
 *
 * These are the GPU method addresses that games write to the command buffer.
 * Each method has a 32-bit address and one or more 32-bit data words.
 *
 * Naming: NV4097_SET_* for 3D methods, NV3062_SET_* for 2D methods
 * -----------------------------------------------------------------------*/

/* Surface / render target configuration (real NV4097 numbering -- RPCS3 /
 * nouveau. The original table here was shuffled: only COLOR_AOFFSET was
 * right, so SET_SURFACE_COLOR_TARGET (MRT selection) was never decoded and
 * clip dims read the format register). */
/* Which context DMA a colour surface's offset is an offset INTO: handle
 * 0xFEED0000 is RSX local memory and 0xFEED0001 is IO-mapped main memory.
 * RSX offsets are two overlapping number spaces, so this is what tells a
 * surface at offset X from a texture at offset X in the other one. Decoded
 * by rsx_dispatch (rsx_dsp_surface.color_location); rsx_state has no field
 * for it and rsx_process_method ignores it. */
#define NV4097_SET_CONTEXT_DMA_COLOR_A         0x00000194
/* ...and the same for colour target B, which sits BELOW A in the register
 * file rather than after it (C and D are at 0x1B4 and 0x1B8). An MRT set
 * whose members disagree about which memory they live in is one the draw
 * engine cannot match a texture unit against, since it keys surfaces by
 * (location, offset). */
#define NV4097_SET_CONTEXT_DMA_COLOR_B         0x0000018C
/* ...and the same question for the depth buffer, which a texture unit coming
 * back to sample it has to agree with. */
#define NV4097_SET_CONTEXT_DMA_ZETA            0x00000198
#define CELL_GCM_CONTEXT_DMA_MEMORY_FRAME_BUFFER 0xFEED0000
#define CELL_GCM_CONTEXT_DMA_MEMORY_HOST_BUFFER  0xFEED0001

#define NV4097_SET_SURFACE_CLIP_HORIZONTAL     0x00000200
#define NV4097_SET_SURFACE_CLIP_VERTICAL       0x00000204
#define NV4097_SET_SURFACE_FORMAT              0x00000208
#define NV4097_SET_SURFACE_PITCH_A             0x0000020C
#define NV4097_SET_SURFACE_COLOR_AOFFSET       0x00000210
#define NV4097_SET_SURFACE_ZETA_OFFSET         0x00000214
#define NV4097_SET_SURFACE_COLOR_BOFFSET       0x00000218
#define NV4097_SET_SURFACE_PITCH_B             0x0000021C
#define NV4097_SET_SURFACE_COLOR_TARGET        0x00000220
#define NV4097_SET_SURFACE_PITCH_Z             0x0000022C
#define NV4097_SET_SURFACE_PITCH_C             0x00000280
#define NV4097_SET_SURFACE_PITCH_D             0x00000284
#define NV4097_SET_SURFACE_COLOR_COFFSET       0x00000288
#define NV4097_SET_SURFACE_COLOR_DOFFSET       0x0000028C

/* SET_SURFACE_COLOR_TARGET values */
#define CELL_GCM_SURFACE_TARGET_NONE  0x00
#define CELL_GCM_SURFACE_TARGET_0     0x01
#define CELL_GCM_SURFACE_TARGET_1     0x02
#define CELL_GCM_SURFACE_TARGET_MRT1  0x13   /* A + B     */
#define CELL_GCM_SURFACE_TARGET_MRT2  0x17   /* A + B + C */
#define CELL_GCM_SURFACE_TARGET_MRT3  0x1F   /* A+B+C+D   */

/* Viewport (real NV4097 numbering -- the old 0x300/0x304 values actually
 * belong to the dither/alpha-test block, so viewport rects read garbage). */
#define NV4097_SET_VIEWPORT_HORIZONTAL         0x00000A00
#define NV4097_SET_VIEWPORT_VERTICAL           0x00000A04
#define NV4097_SET_CLIP_MIN                    0x00000394
#define NV4097_SET_CLIP_MAX                    0x00000398

/* Scissor */
#define NV4097_SET_SCISSOR_HORIZONTAL          0x000008C0
#define NV4097_SET_SCISSOR_VERTICAL            0x000008C4
/* Window conventions (rsx_raster.h): SHADER_WINDOW = envytools/nouveau
 * COORD_CONVENTIONS, WINDOW_OFFSET = nouveau VIEWPORT_TX_ORIGIN. */
#define NV4097_SET_SHADER_WINDOW               0x00001D88
#define NV4097_SET_WINDOW_OFFSET               0x000002B8

/* Clear */
#define NV4097_SET_COLOR_CLEAR_VALUE           0x00001D90
#define NV4097_SET_ZSTENCIL_CLEAR_VALUE        0x00001D8C
#define NV4097_CLEAR_SURFACE                   0x00001D94

/* Draw commands */
#define NV4097_SET_BEGIN_END                    0x00001808
#define NV4097_DRAW_ARRAYS                     0x00001814
#define NV4097_SET_INDEX_ARRAY_ADDRESS         0x0000181C
#define NV4097_SET_INDEX_ARRAY_DMA             0x00001820
#define NV4097_DRAW_INDEX_ARRAY                0x00001824

/* Vertex attributes */
#define NV4097_SET_VERTEX_DATA_ARRAY_FORMAT     0x00001740
#define NV4097_SET_VERTEX_DATA_ARRAY_OFFSET     0x00001680

/* Texture */
#define NV4097_SET_TEXTURE_OFFSET               0x00001A00
#define NV4097_SET_TEXTURE_FORMAT               0x00001A04
#define NV4097_SET_TEXTURE_ADDRESS              0x00001A08
#define NV4097_SET_TEXTURE_CONTROL0             0x00001A0C
#define NV4097_SET_TEXTURE_CONTROL1             0x00001A10
#define NV4097_SET_TEXTURE_FILTER               0x00001A14
#define NV4097_SET_TEXTURE_IMAGE_RECT           0x00001A18
#define NV4097_SET_TEXTURE_BORDER_COLOR         0x00001A1C
/* CONTROL3 sits in its own block, 4 bytes per unit rather than 0x20, because
 * it was added to the register file after the per-unit blocks were laid out.
 * Its low 20 bits are the row pitch of a linear texture and the rest is the
 * depth of a 3D one. */
#define NV4097_SET_TEXTURE_CONTROL3             0x00001840

/* Vertex textures: four units of eight words at 0x0900 + unit*0x20. The block
 * is laid out like a fragment unit's with one substitution -- CONTROL3 sits
 * where CONTROL1 does, so a vertex unit has a row pitch and no component
 * crossbar. A transform program's TXL instruction samples these. */
#define NV4097_SET_VERTEX_TEXTURE_OFFSET        0x00000900
#define NV4097_SET_VERTEX_TEXTURE_FORMAT        0x00000904
#define NV4097_SET_VERTEX_TEXTURE_ADDRESS       0x00000908
#define NV4097_SET_VERTEX_TEXTURE_CONTROL0      0x0000090C
#define NV4097_SET_VERTEX_TEXTURE_CONTROL3      0x00000910
#define NV4097_SET_VERTEX_TEXTURE_FILTER        0x00000914
#define NV4097_SET_VERTEX_TEXTURE_IMAGE_RECT    0x00000918
#define NV4097_SET_VERTEX_TEXTURE_BORDER_COLOR  0x0000091C

/* Shader programs */
#define NV4097_SET_SHADER_PROGRAM               0x000008E4
#define NV4097_SET_SHADER_CONTROL               0x00001D60
/* shader_control bit: fragment colour exports come from r0/r2/r3/r4 (32-bit)
 * instead of h0/h4/h6/h8 (half). */
#define CELL_GCM_SHADER_CONTROL_32_BITS_EXPORTS 0x00000040
/* SET_SHADER_PACKER (cellGcmSetFragmentProgramGammaEnable): nonzero = the
 * fragment program's colour exports are written linear->sRGB (R,G,B; alpha
 * as is) on integer colour targets, before the ROP blends them. */
#define NV4097_SET_SHADER_PACKER                0x00001FEC
#define NV4097_SET_VERTEX_ATTRIB_OUTPUT_MASK    0x00001FF4
#define NV4097_SET_TRANSFORM_PROGRAM_LOAD       0x00001E9C
/* Which INSTRUCTION the vertex program starts executing at. Separate from
 * _LOAD, which only says where following microcode words are written. A title
 * that keeps several programs resident in the 512-instruction store selects
 * between them with this, so ignoring it runs whichever program happens to sit
 * at instruction 0 for every draw. */
#define NV4097_SET_TRANSFORM_PROGRAM_START      0x00001EA0
#define NV4097_SET_TRANSFORM_PROGRAM            0x00000B80
#define NV4097_SET_TRANSFORM_CONSTANT_LOAD      0x00001EFC
/* Vertex constants are written as up to 64 dwords (16 vec4s) per command,
 * starting at 0x1F00. Slot = transform_constant_load + (reg/4); lane = reg%4.
 * The hardware supports 512 vec4 constants total in the vertex register file. */
#define NV4097_SET_TRANSFORM_CONSTANT           0x00001F00
#define RSX_MAX_VERTEX_CONSTANTS                512

/* Color mask */
#define NV4097_SET_COLOR_MASK                   0x00000324
#define NV4097_SET_COLOR_MASK_MRT               0x00000370

/* Alpha test */
#define NV4097_SET_ALPHA_TEST_ENABLE            0x00000304
#define NV4097_SET_ALPHA_FUNC                   0x00000308
#define NV4097_SET_ALPHA_REF                    0x0000030C

/* Blending */
#define NV4097_SET_BLEND_ENABLE                 0x00000310
#define NV4097_SET_BLEND_FUNC_SFACTOR           0x00000314
#define NV4097_SET_BLEND_FUNC_DFACTOR           0x00000318
#define NV4097_SET_BLEND_EQUATION               0x00000320
#define NV4097_SET_BLEND_COLOR                  0x0000031C
/* Bits 1-3: blending on MRT 1-3 (target 0 is SET_BLEND_ENABLE). T2 PSL1GHT
 * rsxSetBlendEnableMrt, T4 Mesa nouveau NV40_3D_MRT_BLEND_ENABLE, T3 the
 * title's func_005014F0. (docs/GROUND_TRUTH.md said 0x012C: it is 0x036C.) */
#define NV4097_SET_BLEND_ENABLE_MRT             0x0000036C
/* fp16 targets: B | A << 16 as fp16 (BLEND_COLOR holds R | G << 16). */
#define NV4097_SET_BLEND_COLOR2                 0x0000037C

/* Depth / stencil */
#define NV4097_SET_DEPTH_TEST_ENABLE            0x00000A74
#define NV4097_SET_DEPTH_FUNC                   0x00000A6C
#define NV4097_SET_DEPTH_MASK                   0x00000A70
#define NV4097_SET_STENCIL_TEST_ENABLE          0x00000328
#define NV4097_SET_STENCIL_FUNC                 0x00000330
#define NV4097_SET_STENCIL_FUNC_REF             0x00000334
#define NV4097_SET_STENCIL_FUNC_MASK            0x00000338
#define NV4097_SET_STENCIL_OP_FAIL              0x0000033C
#define NV4097_SET_STENCIL_OP_ZFAIL             0x00000340
#define NV4097_SET_STENCIL_OP_ZPASS             0x00000344
#define NV4097_SET_STENCIL_MASK                 0x0000032C  /* stencil WRITE mask */
#define NV4097_SET_TWO_SIDED_STENCIL_TEST_ENABLE 0x00000348
#define NV4097_SET_BACK_STENCIL_MASK            0x0000034C
#define NV4097_SET_BACK_STENCIL_FUNC            0x00000350
#define NV4097_SET_BACK_STENCIL_FUNC_REF        0x00000354
#define NV4097_SET_BACK_STENCIL_FUNC_MASK       0x00000358
#define NV4097_SET_BACK_STENCIL_OP_FAIL         0x0000035C
#define NV4097_SET_BACK_STENCIL_OP_ZFAIL        0x00000360
#define NV4097_SET_BACK_STENCIL_OP_ZPASS        0x00000364
#define NV4097_SET_POLYGON_OFFSET_FILL_ENABLE   0x00000A68
#define NV4097_SET_POLYGON_OFFSET_SCALE_FACTOR  0x00000A78
#define NV4097_SET_POLYGON_OFFSET_BIAS          0x00000A7C
#define NV4097_SET_DEPTH_BOUNDS_TEST_ENABLE     0x00000380
#define NV4097_SET_DEPTH_BOUNDS_MIN             0x00000384
#define NV4097_SET_DEPTH_BOUNDS_MAX             0x00000388
#define NV4097_SET_ZMIN_MAX_CONTROL             0x00001D78  /* bit0 near/far clip, bit4 clamp */
#define NV4097_SET_USER_CLIP_PLANE_CONTROL      0x00001478  /* 4 bits per plane 0..5: 0 off, 1 LT, 2 GE */

/* Culling */
#define NV4097_SET_CULL_FACE_ENABLE             0x0000183C
#define NV4097_SET_CULL_FACE                    0x00001830
#define NV4097_SET_FRONT_FACE                   0x00001834

/* Primitive types */
#define RSX_PRIMITIVE_POINTS             1
#define RSX_PRIMITIVE_LINES              2
#define RSX_PRIMITIVE_LINE_LOOP          3
#define RSX_PRIMITIVE_LINE_STRIP         4
#define RSX_PRIMITIVE_TRIANGLES          5
#define RSX_PRIMITIVE_TRIANGLE_STRIP     6
#define RSX_PRIMITIVE_TRIANGLE_FAN       7
#define RSX_PRIMITIVE_QUADS              8
#define RSX_PRIMITIVE_QUAD_STRIP         9
#define RSX_PRIMITIVE_POLYGON            10

/* ---------------------------------------------------------------------------
 * RSX State — tracked as methods are processed
 * -----------------------------------------------------------------------*/

#define RSX_MAX_TEXTURES          16
#define RSX_MAX_VERTEX_TEXTURES    4
#define RSX_MAX_VERTEX_ATTRIBS    16
#define RSX_MAX_RENDER_TARGETS     4

typedef struct rsx_texture_state {
    u32 offset;
    u32 format;
    u32 address;
    u32 control0;
    u32 control1;
    u32 filter;
    u32 image_rect;
    u32 border_color;
    u32 control3;    /* row pitch [19:0], depth [31:20] -- a separate block */
    int dirty;
} rsx_texture_state;

typedef struct rsx_vertex_attrib {
    u32 format;
    u32 offset;
    u32 stride;
    u32 size;
    u32 type;
    u32 frequency;   /* format bits [31:16]: vertex frequency divisor (instancing) */
    int enabled;
} rsx_vertex_attrib;

typedef struct rsx_state {
    /* Render targets */
    u32 surface_format;
    u32 surface_color_offset[RSX_MAX_RENDER_TARGETS];
    u32 surface_color_pitch[RSX_MAX_RENDER_TARGETS];
    u32 surface_zeta_offset;
    u32 surface_zeta_pitch;
    u32 surface_clip_x, surface_clip_y;
    u32 surface_clip_w, surface_clip_h;
    u32 color_target;

    /* Viewport */
    u32 viewport_x, viewport_y, viewport_w, viewport_h;
    float clip_min, clip_max;

    /* Scissor */
    u32 scissor_x, scissor_y, scissor_w, scissor_h;
    /* SET_SHADER_WINDOW (0x1D88): height bits 0-11, origin bit 12 (1 =
     * bottom), pixel centre bit 16 (1 = integer). It sets what f[WPOS] reads
     * (rsx_raster.h, FP_WPOS), not where pixels land. */
    u32 shader_window;
    /* SET_WINDOW_OFFSET (0x02B8): x | y << 16. Recorded, logged when nonzero,
     * not applied. */
    u32 window_offset;

    /* Clear */
    u32 color_clear_value;
    u32 zstencil_clear_value;

    /* Blend */
    int blend_enable;
    u32 blend_sfactor, blend_dfactor;
    u32 blend_equation;
    u32 blend_color;
    u32 blend_enable_mrt;   /* SET_BLEND_ENABLE_MRT: bits 1-3 = MRT 1-3 */
    u32 blend_color2;       /* SET_BLEND_COLOR2 (fp16 targets: B, A) */

    /* Depth */
    int depth_test_enable;
    u32 depth_func;
    int depth_mask;

    /* Stencil */
    int stencil_test_enable;
    u32 stencil_func, stencil_ref, stencil_mask;
    u32 stencil_op_fail, stencil_op_zfail, stencil_op_zpass;
    u32 stencil_write_mask;          /* SET_STENCIL_MASK (stencil_mask is the
                                      * FUNC (read) mask) */
    /* Back faces (SET_TWO_SIDED_STENCIL_TEST_ENABLE + SET_BACK_STENCIL_*). */
    int two_sided_stencil;
    u32 back_stencil_func, back_stencil_ref, back_stencil_mask, back_stencil_write_mask;
    u32 back_stencil_op_fail, back_stencil_op_zfail, back_stencil_op_zpass;

    /* Depth bounds test: a fragment is drawn only where the STORED depth lies
     * in [min, max] (NV_depth_bounds_test). */
    int depth_bounds_enable;
    float depth_bounds_min, depth_bounds_max;
    u32 zminmax_control;   /* SET_ZMIN_MAX_CONTROL (reset 1: clip near/far) */
    /* SET_USER_CLIP_PLANE_CONTROL: plane i in bits 4i..4i+3 -- 0 disabled,
     * 1 (LT) keeps d < 0, 2 (GE) keeps d >= 0; d is the VP's o[5].yzw /
     * o[6].yzw (UC0..UC5). Reset 0. */
    u32 user_clip_control;

    /* Polygon offset (fill): depth += scale * slope + bias * r. */
    int poly_offset_fill;
    float poly_offset_scale, poly_offset_bias;

    /* Culling */
    int cull_face_enable;
    u32 cull_face;
    u32 front_face;

    /* Color mask — bits: [0] B, [8] G, [16] R, [24] A */
    u32 color_mask;
    int color_mask_dirty;
    /* Colour targets B..D (SET_COLOR_MASK_MRT): one nibble each at bits
     * 4/8/12, A,R,G,B = bits 0..3 of the nibble. Applies only once the title
     * has written it (color_mask_mrt_set); before that every target writes. */
    u32 color_mask_mrt;
    int color_mask_mrt_set;

    /* Alpha test */
    int alpha_test_enable;
    u32 alpha_func;
    u32 alpha_ref;
    int alpha_dirty;

    /* NV4097_SET_ANTI_ALIASING_CONTROL (0x1D7C): bit 0 enable, bit 4
     * alpha-to-coverage, bit 8 alpha-to-one, bits 16-31 sample mask. */
    u32 aa_control;

    /* Textures */
    rsx_texture_state textures[RSX_MAX_TEXTURES];
    /* Vertex textures reuse rsx_texture_state deliberately: a vertex unit's
     * registers are a fragment unit's with CONTROL3 in CONTROL1's slot, so
     * decoding one into the same struct with control1 left at zero -- which
     * reads as the identity crossbar -- lets a backend resolve, upload and
     * cache both kinds through one path. */
    rsx_texture_state vertex_textures[RSX_MAX_VERTEX_TEXTURES];

    /* Vertex attributes */
    rsx_vertex_attrib vertex_attribs[RSX_MAX_VERTEX_ATTRIBS];
    /* Constant ("current") vertex attributes -- NV4097_SET_VERTEX_DATA4F_M and
     * friends. When an attribute array is DISABLED, the hardware feeds every
     * vertex this register rather than zero, exactly like glColor4f with the
     * colour array switched off. Default (0,0,0,1) matches the RSX reset state. */
    float vertex_data4f[RSX_MAX_VERTEX_ATTRIBS][4];
    /* Immediate-mode vertices (SET_VERTEX_DATA* between BEGIN_END(prim) and
     * BEGIN_END(0)): each completed write of attribute 0 emits one vertex with
     * the current value of every attribute; imm_mask records which attributes
     * were written in this primitive. Drawn at BEGIN_END(0). */
    u32 imm_count;
    u32 imm_mask;
    /* NV4097_SET_FREQUENCY_DIVIDER_OPERATION (0x1FC0): per-attribute bitmask
     * selecting how the frequency divisor is applied -- bit set = MODULO
     * (index = vertex % freq, repeats a mesh), clear = DIVIDE (index =
     * vertex / freq, advances once per instance). Instancing needs both. */
    u32 frequency_divider_op;

    /* Current draw state */
    u32 primitive_type;
    int in_begin_end;  /* between BEGIN_END(type) and BEGIN_END(0) */

    /* Index array (SET_INDEX_ARRAY_ADDRESS/_DMA): offset is a raw RSX offset;
     * dma bits [3:0] = location context (0=local 1=main via CELL_GCM_DMA ids),
     * bits [7:4] = index type (0 = u32, 1 = u16). */
    /* Incremented on every SET_BEGIN_END(begin). One primitive stream may be
     * split across several DRAW_ARRAYS/DRAW_INDEX_ARRAY entries inside one
     * BEGIN/END; the backend concatenates those and must not merge across a
     * boundary, where the transform constants can change. */
    u32 begin_epoch;
    u32 index_array_offset;
    u32 index_array_dma;

    /* Shader state */
    /* RSX viewport transform (SET_VIEWPORT_OFFSET 0x0A20 / _SCALE 0x0A30,
     * 4 floats each): window = ndc * scale + offset (pixels; z [0,1]). */
    float viewport_offset[4];
    float viewport_scale[4];
    u32 shader_program;       /* fragment program address (offset | location in bits [0:1]) */
    u32 shader_control;       /* SET_SHADER_CONTROL (0x40 = 32-bit colour exports) */
    u32 shader_packer;        /* SET_SHADER_PACKER (0x1FEC): nonzero = sRGB colour output */
    u32 fragment_program_addr;
    u32 vertex_attrib_output_mask;
    u32 transform_program_load;
    u32 transform_program_start; /* vertex program load slot index */
    u32 transform_constant_load;
    int shader_dirty;

    /* Vertex transform constants — written by NV4097_SET_TRANSFORM_CONSTANT.
     * Each constant is a vec4 (4 floats). Games typically place the MVP
     * matrix in the first few slots. Used by the backend as the vertex
     * shader constant buffer when no RSX vertex program is translated. */
    float vertex_constants[RSX_MAX_VERTEX_CONSTANTS][4];
    /* Lowest and highest slot touched since last reset — used to push only
     * the dirty range to the host CBV. */
    u32 vertex_constants_lo;
    u32 vertex_constants_hi;
    int vertex_constants_dirty;
    /* Bumped whenever a vertex_constants value CHANGES (a re-upload of the
     * same bits leaves it). The D3D12 backend lets a draw record reuse the
     * previous record's constant slot while it is unchanged, so EVERY code
     * path that writes vertex_constants must bump it (vp_record_cb's
     * CB_REUSE_VERIFY=1 reports one that does not). */
    u32 vertex_constants_gen;

    /* Captured RSX vertex program microcode (NV40 ISA), filled by
     * NV4097_SET_TRANSFORM_PROGRAM. Words are host-endian (as delivered by the
     * FIFO parser), i.e. RPCS3 order, ready for rsx_vp_decompile. */
    u8  vp_ucode[1024 * 16];  /* up to 1024 instructions (Tiny3D's VP exceeds 128;
                               * truncation dropped the end bit + HPOS write) */
    u32 vp_ucode_write;       /* byte write cursor (from SET_TRANSFORM_PROGRAM_LOAD) */
    u32 vp_ucode_bytes;       /* highest byte written + 1 */
    int vp_dirty;             /* program changed since last translate */

    /* Dirty flags for incremental state updates */
    int surface_dirty;
    int viewport_dirty;
    int blend_dirty;
    int depth_dirty;
    int stencil_dirty;
    int texture_dirty;
    int vertex_dirty;
} rsx_state;

/* ---------------------------------------------------------------------------
 * RSX Command Processor API
 * -----------------------------------------------------------------------*/

/* Initialize RSX state to defaults */
void rsx_state_init(rsx_state* state);

/* Process a single NV47xx method call.
 * method: register address (e.g., NV4097_SET_BLEND_ENABLE)
 * data:   32-bit value to write
 * Returns 0 on success, -1 if method is unrecognized. */
int rsx_process_method(rsx_state* state, u32 method, u32 data);

/* rsx_process_method for n data words of one FIFO packet that are all
 * NV4097_SET_TRANSFORM_CONSTANT words (method .. method + (n-1)*step inside
 * 0x1F00..0x1F7C; step 4 = incrementing, 0 = non-incrementing), read as
 * big-endian words from src. Same effect as the n calls, in order. */
void rsx_transform_constants_be(rsx_state* state, u32 method, u32 step,
                                const void* src, u32 n);

/* Process a command buffer segment.
 * buf:  pointer to command buffer data (host memory)
 * size: size in bytes
 * Returns number of methods processed. */
int rsx_process_command_buffer(rsx_state* state, const u32* buf, u32 size);

/* ---------------------------------------------------------------------------
 * Backend callbacks — implemented per-platform (D3D12, Vulkan, null)
 * -----------------------------------------------------------------------*/

typedef struct rsx_backend {
    void* userdata;

    /* Lifecycle */
    int  (*init)(void* userdata, u32 width, u32 height);
    void (*shutdown)(void* userdata);

    /* Frame */
    void (*begin_frame)(void* userdata);
    void (*end_frame)(void* userdata);
    void (*present)(void* userdata, u32 buffer_id);

    /* State changes (called when dirty flags are set) */
    void (*set_render_target)(void* userdata, const rsx_state* state);
    void (*set_viewport)(void* userdata, const rsx_state* state);
    void (*set_blend)(void* userdata, const rsx_state* state);
    void (*set_depth_stencil)(void* userdata, const rsx_state* state);
    void (*set_color_mask)(void* userdata, const rsx_state* state);
    void (*set_alpha_test)(void* userdata, const rsx_state* state);
    void (*set_shader)(void* userdata, const rsx_state* state);
    void (*set_vertex_attribs)(void* userdata, const rsx_state* state);

    /* Clear */
    void (*clear)(void* userdata, u32 flags, u32 color, float depth, u8 stencil);

    /* Draw */
    void (*draw_arrays)(void* userdata, u32 primitive, u32 first, u32 count);
    void (*draw_indexed)(void* userdata, u32 primitive, u32 index_offset, u32 count);

    /* Texture */
    void (*bind_texture)(void* userdata, u32 unit, const rsx_texture_state* tex);
} rsx_backend;

/* Register a backend. Call before any RSX processing. */
void rsx_set_backend(rsx_backend* backend);

/* Get the current backend (or NULL if none set). */
rsx_backend* rsx_get_backend(void);

/* ---------------------------------------------------------------------------
 * Immediate mode (SET_VERTEX_DATA* between BEGIN_END(prim) and BEGIN_END(0))
 *
 * IMM_FIX=<bits> (default 3; IMM_FIX=0 is the behaviour before the fix):
 *   1  decode SET_VERTEX_DATA1F_M (0x1E40), SET_VERTEX_DATA3F_M (0x1500) and
 *      SET_VERTEX_DATA_SCALED4S_M (0x0A80) like the other encodings of the
 *      constant attribute register -- they were dropped as unknown methods, so
 *      an attribute pushed with them was never part of the primitive;
 *   2  an attribute the primitive did not push reads the constant register,
 *      never a vertex array the guest left enabled for an earlier draw (the
 *      hardware ignores array pointers for an immediate-mode primitive).
 *
 * IMM_DIAG (set to anything) records, for each immediate-mode primitive, what
 * the backend's draw_arrays is being handed; rsx_imm_trace_current() returns it
 * while that draw_arrays call runs, NULL at any other time or without IMM_DIAG.
 * -----------------------------------------------------------------------*/
int rsx_imm_fix(void);

#define RSX_IMM_TRACE_WORDS 256
typedef struct rsx_imm_trace {
    u32 primitive;          /* BEGIN_END argument                                 */
    u32 nverts;             /* vertices emitted (completed attribute-0 writes)    */
    u32 pushed_mask;        /* attributes written inside the primitive            */
    u32 stale_mask;         /* not pushed, but the guest left their array enabled */
    u32 reg_mask;           /* not pushed: fed the constant register this draw    */
    u32 fix;                /* rsx_imm_fix() in effect                            */
    u32 nwords;             /* words recorded below (<= RSX_IMM_TRACE_WORDS)      */
    u32 nwords_total;       /* vertex-data / undecoded words seen in the primitive */
    u32 ndropped;           /* of those, words no handler decoded                 */
    u32 late_mask;          /* written after the last vertex's attribute 0: the
                             * guest pushes them AFTER the provoking write, so the
                             * snapshot gave each vertex the previous one's value */
    u32 method[RSX_IMM_TRACE_WORDS];
    u32 data[RSX_IMM_TRACE_WORDS];
    u8  dropped[RSX_IMM_TRACE_WORDS];
    rsx_vertex_attrib guest_arrays[RSX_MAX_VERTEX_ATTRIBS]; /* as the guest left them */
    const float (*verts)[RSX_MAX_VERTEX_ATTRIBS][4];       /* nverts register snapshots */
} rsx_imm_trace;
const rsx_imm_trace* rsx_imm_trace_current(void);

#ifdef __cplusplus
}
#endif
#endif /* PS3RECOMP_RSX_COMMANDS_H */
