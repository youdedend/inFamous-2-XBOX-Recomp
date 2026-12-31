/*
 * ps3recomp - RSX Command Buffer Processor
 *
 * Parses NV47xx GPU methods from the command buffer and updates RSX state.
 * Dispatches to the registered graphics backend for actual rendering.
 *
 * Command buffer format (NV47xx FIFO):
 *   Each command is a 32-bit header followed by N data words.
 *   Header format: [31:29] type | [28:18] count | [17:13] subchannel | [12:2] method | [1:0] flags
 *
 *   Type 0 (increasing): method, method+4, method+8, ... for each data word
 *   Type 2 (non-increasing): same method repeated for each data word
 *   Type 1 (jump): jump to address in data
 *   Type 3 (call/return): call/return from subroutine
 */

#include "rsx_commands.h"
#include "rsx_report.h"         /* reports, RENDER_ENABLE, zcull, texture-cache epoch */
#include "ps3emu/milestone.h"   /* ps3_ms -- boot milestone log */
#include <stdio.h>
#include <stdlib.h>   /* getenv -- an implicit decl returns int, truncating the pointer */
#include <string.h>
#include "../../runtime/memory/vm.h"    /* VM_HLE_INJECT_BASE */
#include "../../runtime/syscalls/wait_events.h"   /* WAIT_EVENTS: label pokes */
#include "../../runtime/platform/chain_trace.h"   /* CHAIN_TRACE: the label after the readback */

/* ---------------------------------------------------------------------------
 * Global backend
 * -----------------------------------------------------------------------*/

static rsx_backend* s_backend = NULL;

/* Last NV406E_SET_REFERENCE value seen in the FIFO. The title writes a
 * reference then spins on the GCM control register's `ref` field until the RSX
 * reports it as reached; cellGcmSys mirrors this into the guest control
 * register after each drain so those waits (cellGcmFinish / wait-label) unblock. */
u32 g_rsx_last_reference = 0;

/* NV4097_SET_SEMAPHORE_OFFSET (0x1D6C): the label the next back-end / texture-
 * read semaphore release (0x1D70 / 0x1D74) writes. A register of the RSX, so
 * global like the reference above: cellGcmSys.c's GCM_ save-state section
 * captures both. */
extern u32 g_rsx_sem_off;
u32 g_rsx_sem_off = 0;

/* TX1 TEX_FENCE (rsx_commands.h): on a PS3 a back-end label and SET_REFERENCE
 * are written after every texture read of the draws before them; the backend
 * fixes what those draws read here (rsx_d3d12_backend.c tex_fence_hook). */
void (*g_rsx_tex_fence_hook)(int kind) = NULL;

void rsx_set_backend(rsx_backend* backend)
{
    s_backend = backend;
}

rsx_backend* rsx_get_backend(void)
{
    return s_backend;
}

/* ---------------------------------------------------------------------------
 * State initialization
 * -----------------------------------------------------------------------*/

void rsx_state_init(rsx_state* state)
{
    memset(state, 0, sizeof(rsx_state));
    /* RSX reset value for the constant vertex attributes is (0,0,0,1); a zeroed
     * struct would leave w at 0. */
    for (int _i = 0; _i < RSX_MAX_VERTEX_ATTRIBS; _i++)
        state->vertex_data4f[_i][3] = 1.0f;

    /* Default viewport */
    state->viewport_w = 1280;
    state->viewport_h = 720;
    state->clip_min = 0.0f;
    state->clip_max = 1.0f;

    /* Default scissor */
    state->scissor_w = 4096;
    state->scissor_h = 4096;

    /* Default depth */
    state->depth_func = 1; /* LESS */
    state->depth_mask = 1;

    /* Default cull */
    state->cull_face = 1; /* BACK */
    state->front_face = 0; /* CW */

    /* Default color mask: all channels writable (A|R|G|B) */
    state->color_mask = 0x01010101;

    /* Default stencil: sensible initial values */
    state->stencil_func = 0x0207; /* ALWAYS */
    state->stencil_ref = 0;
    state->stencil_mask = 0xFF;
    state->stencil_op_fail = 0x1E00;  /* KEEP */
    state->stencil_op_zfail = 0x1E00; /* KEEP */
    state->stencil_op_zpass = 0x1E00; /* KEEP */
    state->stencil_write_mask = 0xFF;
    state->back_stencil_func = 0x0207; /* ALWAYS */
    state->back_stencil_mask = 0xFF;
    state->back_stencil_write_mask = 0xFF;
    state->back_stencil_op_fail = 0x1E00;
    state->back_stencil_op_zfail = 0x1E00;
    state->back_stencil_op_zpass = 0x1E00;
    state->depth_bounds_max = 1.0f;
    state->zminmax_control = 1u;

    /* Default alpha test */
    state->alpha_func = 0x0207; /* ALWAYS */
    state->alpha_ref = 0;

    /* Default shader control: 32-bit colour exports (r0..) -- matches every
     * title that never programs the register. */
    state->shader_control = CELL_GCM_SHADER_CONTROL_32_BITS_EXPORTS;

    /* Mark everything dirty */
    state->surface_dirty = 1;
    state->viewport_dirty = 1;
    state->blend_dirty = 1;
    state->depth_dirty = 1;
    state->stencil_dirty = 1;
    state->texture_dirty = 1;
    state->vertex_dirty = 1;
    state->color_mask_dirty = 1;
    state->alpha_dirty = 1;
    state->shader_dirty = 1;
}

/* ---------------------------------------------------------------------------
 * Method processing
 * -----------------------------------------------------------------------*/

static int process_surface_method(rsx_state* state, u32 method, u32 data)
{
    switch (method) {
    case NV4097_SET_SURFACE_FORMAT:
        { static int s_aalog = -1; static u32 s_modes = 0;
          if (s_aalog < 0) { const char* e = getenv("RSX_AALOG"); s_aalog = (e && *e && *e != '0') ? 1 : 0; }
          const u32 aa = (data >> 12) & 0xFu;
          if (s_aalog && !(s_modes & (1u << aa))) {
              s_modes |= 1u << aa;
              printf("[RSX] surface antialias mode %u first seen (SURFACE_FORMAT 0x%08X)\n", aa, data);
          } }
        state->surface_format = data;
        state->surface_dirty = 1;
        return 0;
    case NV4097_SET_SURFACE_CLIP_HORIZONTAL:
        state->surface_clip_x = data & 0xFFFF;
        state->surface_clip_w = (data >> 16) & 0xFFFF;
        state->surface_dirty = 1;
        return 0;
    case NV4097_SET_SURFACE_CLIP_VERTICAL:
        state->surface_clip_y = data & 0xFFFF;
        state->surface_clip_h = (data >> 16) & 0xFFFF;
        state->surface_dirty = 1;
        return 0;
    case NV4097_SET_SURFACE_COLOR_AOFFSET:
        state->surface_color_offset[0] = data;
        { static int _s = -1; if (_s < 0) _s = getenv("SURFDBG") ? 1 : 0;
          static unsigned _seen[32]; static int _n = 0;
          if (_s) { int f = 0; for (int k = 0; k < _n; k++) if (_seen[k] == data) f = 1;
              if (!f && _n < 32) { _seen[_n++] = data;
                  fprintf(stderr, "[SURF] color offset -> 0x%08X%c", data, 10); } } }
        state->surface_dirty = 1;
        return 0;
    case NV4097_SET_SURFACE_COLOR_BOFFSET:
        state->surface_color_offset[1] = data;
        state->surface_dirty = 1;
        return 0;
    case NV4097_SET_SURFACE_COLOR_COFFSET:
        state->surface_color_offset[2] = data;
        state->surface_dirty = 1;
        return 0;
    case NV4097_SET_SURFACE_COLOR_DOFFSET:
        state->surface_color_offset[3] = data;
        state->surface_dirty = 1;
        return 0;
    case NV4097_SET_SURFACE_ZETA_OFFSET:
        state->surface_zeta_offset = data;
        state->surface_dirty = 1;
        return 0;
    case NV4097_SET_SURFACE_COLOR_TARGET:
        { static int _ct=0; if (_ct++ < 24 && getenv("RTT_DUMP"))
            fprintf(stderr, "[RSXCT] color_target=0x%X offA=0x%X offB=0x%X offC=0x%X offD=0x%X%s",
                    data, state->surface_color_offset[0], state->surface_color_offset[1],
                    state->surface_color_offset[2], state->surface_color_offset[3], "\n"); }
        state->color_target = data;
        state->surface_dirty = 1;
        return 0;
    case NV4097_SET_SURFACE_PITCH_A:
        state->surface_color_pitch[0] = data;
        return 0;
    case NV4097_SET_SURFACE_PITCH_B:
        state->surface_color_pitch[1] = data;
        return 0;
    case NV4097_SET_SURFACE_PITCH_C:
        state->surface_color_pitch[2] = data;
        return 0;
    case NV4097_SET_SURFACE_PITCH_D:
        state->surface_color_pitch[3] = data;
        return 0;
    case NV4097_SET_SURFACE_PITCH_Z:
        state->surface_zeta_pitch = data;
        return 0;
    default:
        return -1;
    }
}

/* ---------------------------------------------------------------------------
 * Texture method processing
 *
 * Texture registers are laid out in 16 units, each spanning 0x20 bytes:
 *   Unit 0: 0x1A00..0x1A1C
 *   Unit 1: 0x1A20..0x1A3C
 *   ...
 *   Unit N: 0x1A00 + N*0x20 .. 0x1A1C + N*0x20
 * -----------------------------------------------------------------------*/

static int process_texture_method(rsx_state* state, u32 method, u32 data)
{
    /* Compute texture unit index and register offset within the unit */
    u32 base = method - NV4097_SET_TEXTURE_OFFSET; /* 0x1A00 */
    u32 unit = base / 0x20;
    u32 reg  = base % 0x20;

    if (unit >= RSX_MAX_TEXTURES)
        return -1;

    rsx_texture_state* tex = &state->textures[unit];

    switch (reg) {
    case 0x00: /* TEXTURE_OFFSET */
        tex->offset = data;
        break;
    case 0x04: /* TEXTURE_FORMAT */
        tex->format = data;
        break;
    case 0x08: /* TEXTURE_ADDRESS (wrap S/T/R) */
        tex->address = data;
        break;
    case 0x0C: /* TEXTURE_CONTROL0 (enable, min/max LOD, max aniso) */
        tex->control0 = data;
        break;
    case 0x10: /* TEXTURE_CONTROL1 (remap) */
        tex->control1 = data;
        break;
    case 0x14: /* TEXTURE_FILTER (bias, min/mag filter) */
        tex->filter = data;
        break;
    case 0x18: /* TEXTURE_IMAGE_RECT (width << 16 | height) */
        tex->image_rect = data;
        break;
    case 0x1C: /* TEXTURE_BORDER_COLOR */
        tex->border_color = data;
        break;
    default:
        return -1;
    }

    tex->dirty = 1;
    state->texture_dirty = 1;
    return 0;
}

/* Vertex texture unit block: 0x0900 + unit*0x20, eight words. Same order as a
 * fragment unit's except at +0x10, which is CONTROL3 (the row pitch) rather
 * than CONTROL1 (the component crossbar) -- a vertex unit has no crossbar. */
static int process_vertex_texture_method(rsx_state* state, u32 method, u32 data)
{
    u32 base = method - NV4097_SET_VERTEX_TEXTURE_OFFSET;
    u32 unit = base / 0x20;
    u32 reg  = base % 0x20;

    if (unit >= RSX_MAX_VERTEX_TEXTURES)
        return -1;

    rsx_texture_state* tex = &state->vertex_textures[unit];

    switch (reg) {
    case 0x00: tex->offset       = data; break;
    case 0x04: tex->format       = data; break;
    case 0x08: tex->address      = data; break;
    case 0x0C: tex->control0     = data; break;
    case 0x10: tex->control3     = data; break;   /* CONTROL1's slot */
    case 0x14: tex->filter       = data; break;
    case 0x18: tex->image_rect   = data; break;
    case 0x1C: tex->border_color = data; break;
    default:
        return -1;
    }

    tex->dirty = 1;
    state->texture_dirty = 1;
    return 0;
}

/* SET_TEXTURE_CONTROL3: 0x1840 + unit*4, one word per unit rather than a slot
 * in the 0x20-byte unit block. */
static int process_texture_control3(rsx_state* state, u32 method, u32 data)
{
    u32 unit = (method - NV4097_SET_TEXTURE_CONTROL3) / 4;
    if (unit >= RSX_MAX_TEXTURES)
        return -1;
    state->textures[unit].control3 = data;
    state->textures[unit].dirty = 1;
    state->texture_dirty = 1;
    return 0;
}

/* ---------------------------------------------------------------------------
 * Vertex attribute method processing
 *
 * FORMAT registers: 0x1740 + attrib*4  (16 attributes)
 * OFFSET registers: 0x1680 + attrib*4  (16 attributes)
 * -----------------------------------------------------------------------*/

static int process_vertex_attrib_method(rsx_state* state, u32 method, u32 data)
{
    if (method >= NV4097_SET_VERTEX_DATA_ARRAY_FORMAT &&
        method < NV4097_SET_VERTEX_DATA_ARRAY_FORMAT + RSX_MAX_VERTEX_ATTRIBS * 4) {
        u32 index = (method - NV4097_SET_VERTEX_DATA_ARRAY_FORMAT) / 4;
        rsx_vertex_attrib* attr = &state->vertex_attribs[index];

        /*
         * Format register layout:
         *   [3:0]   type   (float, half, ubyte, short, etc.)
         *   [7:4]   size   (number of components: 1-4)
         *   [15:8]  stride (bytes between consecutive elements)
         *   [16]    enable
         */
        attr->type      = data & 0xF;
        attr->size      = (data >> 4) & 0xF;
        attr->stride    = (data >> 8) & 0xFF;
        attr->frequency = (data >> 16) & 0xFFFF;   /* instancing divisor */
        /* SIZE (the component count) is what enables the attribute: NV4097 uses
         * size == 0 to mean "this array is off". Keying off `type` instead marked
         * every unused slot enabled-with-zero-components, because PSGL writes a
         * bare type (e.g. 0x00000002 = float32, size 0, stride 0) into the slots
         * it is NOT using -- so the input layout was built from 16 attributes of
         * which most were degenerate, and the draws rasterized nothing. */
        attr->enabled   = (attr->size != 0);
        attr->format    = data;
        state->vertex_dirty = 1;
        return 0;
    }

    if (method >= NV4097_SET_VERTEX_DATA_ARRAY_OFFSET &&
        method < NV4097_SET_VERTEX_DATA_ARRAY_OFFSET + RSX_MAX_VERTEX_ATTRIBS * 4) {
        u32 index = (method - NV4097_SET_VERTEX_DATA_ARRAY_OFFSET) / 4;
        state->vertex_attribs[index].offset = data;
        state->vertex_dirty = 1;
        return 0;
    }

    return -1;
}

/* ---------------------------------------------------------------------------
 * Main method dispatch
 * -----------------------------------------------------------------------*/

/* Immediate-mode geometry (see the SET_VERTEX_DATA* handling below). Vertices
 * are snapshots of the whole attribute register file; at BEGIN_END(0) they are
 * written as float4 arrays into a scratch block at the top of local memory, the
 * written attributes are pointed at it, and the primitive goes to the backend as
 * an ordinary draw_arrays -- so every backend gets immediate mode for free. */
#define RSX_IMM_MAX_VERTS    256u
#define RSX_IMM_SCRATCH_OFF  0x0FFF0000u   /* last 64 KB of 256 MB local memory */
#define RSX_IMM_VTX_STRIDE   (RSX_MAX_VERTEX_ATTRIBS * 16u)
static float s_imm_verts[RSX_IMM_MAX_VERTS][RSX_MAX_VERTEX_ATTRIBS][4];

/* For cellGcmSys.c's GCM_ save-state section: the vertices emitted so far by
 * the immediate-mode primitive the walker is inside (state->imm_count of
 * them; RSX_MAX_VERTEX_ATTRIBS * 16 bytes each), and the array's size. The
 * capture copies the live part; a load (M4c) writes it back here. */
void* rsx_imm_ss_verts(u32* bytes);
void* rsx_imm_ss_verts(u32* bytes)
{
    if (bytes) *bytes = (u32)sizeof s_imm_verts;
    return s_imm_verts;
}

/* IMM_FIX (see rsx_commands.h). inFamous 2's depth-of-field composite (fp
 * 501D327C) is a 12-vertex immediate-mode fan around the screen centre; its
 * vertex program (9C3DCDA1) takes the texcoord from the position and reads
 * attribute 8.x as a per-vertex blur weight -- tc0.z, the floor of the fragment
 * program's UNCLAMPED lerp towards the blurred image (the depth term it is
 * max()ed with stays <= c[5].x, 0.55 in the capture, so only attribute 8 can
 * take it past 1). With
 * attribute 8 not pushed in an encoding this file decoded, the flush left it
 * on whatever array the guest had enabled (the draws just before the pass are
 * meshes whose programs read attribute 8), so the fan's vertices took that
 * mesh's first 12 elements as weights: triangles of the fan blurred or not at
 * random, and where a weight passed 1 the lerp extrapolated into saturated
 * colour -- the suspected cause of the sliver along the centre -> top-right
 * edge; IMM_DIAG=501D327C prints the words and the vertices that decide it.
 * IMM_FIX 2 is what RPCS3 does ("immediate render bypasses
 * array pointers completely, even falling back to fixed-function register
 * defaults"); IMM_FIX 1 decodes the encodings this file did not know. */
int rsx_imm_fix(void)
{
    static int v = -1;
    if (v < 0) {
        const char* e = getenv("IMM_FIX");
        v = (e && *e) ? (int)(strtol(e, NULL, 0) & 3) : 3;
    }
    return v;
}

/* IMM_DIAG: the words of the current primitive (rsx_imm_trace_current). */
static int s_imm_diag = -1;
static rsx_imm_trace s_imm_tr;
static int s_imm_tr_live;
static u32 s_imm_since_emit;   /* attributes written since the last emitted vertex */
static int rsx_imm_diag_on(void)
{
    if (s_imm_diag < 0) s_imm_diag = getenv("IMM_DIAG") ? 1 : 0;
    return s_imm_diag;
}
static void rsx_imm_trace_word(u32 method, u32 data, int dropped)
{
    rsx_imm_trace* t = &s_imm_tr;
    t->nwords_total++;
    if (dropped) t->ndropped++;
    if (t->nwords < RSX_IMM_TRACE_WORDS) {
        t->method[t->nwords] = method;
        t->data[t->nwords] = data;
        t->dropped[t->nwords] = (u8)(dropped ? 1 : 0);
        t->nwords++;
    }
}
const rsx_imm_trace* rsx_imm_trace_current(void)
{
    return s_imm_tr_live ? &s_imm_tr : NULL;
}
/* A method no handler decodes, met inside BEGIN/END: noted for IMM_DIAG. */
static int rsx_unhandled_in_prim(const rsx_state* state, u32 method, u32 data)
{
    if (state->in_begin_end && rsx_imm_diag_on()) rsx_imm_trace_word(method, data, 1);
    return -1;
}

static void rsx_imm_emit(rsx_state* state)
{
    if (state->imm_count >= RSX_IMM_MAX_VERTS) {
        static int _w = 0; if (_w++ < 4)
            fprintf(stderr, "[RSX] immediate-mode primitive over %u vertices -- extra dropped\n",
                    RSX_IMM_MAX_VERTS);
        return;
    }
    memcpy(s_imm_verts[state->imm_count++], state->vertex_data4f, sizeof s_imm_verts[0]);
}

static void rsx_imm_flush(rsx_state* state, u32 primitive)
{
    u32 n = state->imm_count;
    state->imm_count = 0;
    if (!n || !s_backend || !s_backend->draw_arrays) { state->imm_mask = 0; return; }
    if (!rsx_report_draw_allowed()) { state->imm_mask = 0; return; }   /* RENDER_ENABLE */
    extern uint8_t* vm_base;
    extern u32 cellGcmResolveLocated(int local, u32 offset);
    u32 ea = cellGcmResolveLocated(1, RSX_IMM_SCRATCH_OFF);
    if (!vm_base || !ea) { state->imm_mask = 0; return; }
    uint8_t* dst = vm_base + ea;
    for (u32 i = 0; i < n; i++)
        for (u32 a = 0; a < RSX_MAX_VERTEX_ATTRIBS; a++)
            for (u32 k = 0; k < 4; k++) {
                u32 w; memcpy(&w, &s_imm_verts[i][a][k], 4);
                uint8_t* p = dst + i * RSX_IMM_VTX_STRIDE + a * 16u + k * 4u;
                p[0] = (uint8_t)(w >> 24); p[1] = (uint8_t)(w >> 16);
                p[2] = (uint8_t)(w >> 8);  p[3] = (uint8_t)w;
            }
    rsx_vertex_attrib saved[RSX_MAX_VERTEX_ATTRIBS];
    memcpy(saved, state->vertex_attribs, sizeof saved);
    const int fix = rsx_imm_fix();
    u32 stale_mask = 0, reg_mask = 0;
    for (u32 a = 0; a < RSX_MAX_VERTEX_ATTRIBS; a++) {
        rsx_vertex_attrib* va = &state->vertex_attribs[a];
        if (!(state->imm_mask & (1u << a))) {
            /* Not pushed: the constant register. An array the guest left
             * enabled for an earlier draw is not this primitive's -- reading
             * it fed elements 0..n-1 of another mesh to these vertices. */
            const int arr = va->enabled && va->stride;
            if (arr) stale_mask |= 1u << a;
            if (arr && (fix & 2)) va->enabled = 0;
            if (!arr || (fix & 2)) reg_mask |= 1u << a;
            continue;
        }
        va->enabled = 1;
        va->offset  = RSX_IMM_SCRATCH_OFF + a * 16u;    /* bit 31 clear = LOCAL */
        va->stride  = RSX_IMM_VTX_STRIDE;
        va->size    = 4;
        va->type    = 2;                                /* float32 */
        va->frequency = 0;
        va->format  = (RSX_IMM_VTX_STRIDE << 8) | (4u << 4) | 2u;
    }
    { static int _n = 0; if (_n++ < 8)
        fprintf(stderr, "[RSX] immediate-mode draw prim=%u verts=%u attrs=0x%X\n",
                primitive, n, state->imm_mask); }
    if (s_backend->set_vertex_attribs) s_backend->set_vertex_attribs(s_backend->userdata, state);
    if (rsx_imm_diag_on()) {
        s_imm_tr.primitive = primitive;
        s_imm_tr.nverts = n;
        s_imm_tr.pushed_mask = state->imm_mask;
        s_imm_tr.stale_mask = stale_mask;
        s_imm_tr.reg_mask = reg_mask;
        s_imm_tr.fix = (u32)fix;
        s_imm_tr.late_mask = s_imm_since_emit & ~1u;
        memcpy(s_imm_tr.guest_arrays, saved, sizeof saved);
        s_imm_tr.verts = (const float (*)[RSX_MAX_VERTEX_ATTRIBS][4])s_imm_verts;
        s_imm_tr_live = 1;
    }
    s_backend->draw_arrays(s_backend->userdata, primitive, 0, n);
    s_imm_tr_live = 0;
    memcpy(state->vertex_attribs, saved, sizeof saved);
    if (s_backend->set_vertex_attribs) s_backend->set_vertex_attribs(s_backend->userdata, state);
    state->imm_mask = 0;
}

#if defined(_MSC_VER) && !defined(__clang__)
#define RSX_FORCEINLINE __forceinline
#define RSX_NOINLINE    __declspec(noinline)
#else
#define RSX_FORCEINLINE inline __attribute__((always_inline))
#define RSX_NOINLINE    __attribute__((noinline))
#endif

/* NV4097_SET_TRANSFORM_CONSTANT[0..63]: the handler (see the comment at its
 * place in the chain in rsx_process_method_chain for what it does). It lives
 * here, once, so that the chain, the front of rsx_process_method and the
 * packet loop rsx_transform_constants_be all run this same code -- the last
 * one inlined into its loop, so a run of constants pays for the frame once,
 * not once per word. */
static RSX_FORCEINLINE int rsx_transform_constant_body(rsx_state* state, u32 method, u32 data)
{
    if (method >= NV4097_SET_TRANSFORM_CONSTANT &&
        method <  NV4097_SET_TRANSFORM_CONSTANT + 64 * 4) {
        u32 reg_offset = (method - NV4097_SET_TRANSFORM_CONSTANT) / 4;
        u32 slot = state->transform_constant_load + (reg_offset >> 2);
        u32 lane = reg_offset & 3;
        if (slot < RSX_MAX_VERTEX_CONSTANTS) {
            float f;
            memcpy(&f, &data, 4);
            { static int _en=-1; if(_en<0){const char*e=getenv("TCONST_DBG");_en=e?1:0;}
              static int _n=0;
              static int _max=-1; if(_max<0){const char*m=getenv("TCONST_MAX");_max=m?atoi(m):64;}
              int _hit = _en && (getenv("TCONST_ALL") ? (_n<_max) : (slot>=12 && slot<=30 && _n<400));
              if(_hit){ _n++; fprintf(stderr,"[TCONST] load=%u slot=%u lane=%u = %.4f\n", state->transform_constant_load, slot, lane, f); } }
            /* Every writer of vertex_constants comes through here: bump the
             * generation only when the bits change, so a re-upload of the same
             * values still lets vp_record_cb reuse the previous slot. */
            { u32 _old; memcpy(&_old, &state->vertex_constants[slot][lane], 4);
              if (_old != data) state->vertex_constants_gen++; }   /* see rsx_commands.h */
            state->vertex_constants[slot][lane] = f;
            { static int _sq=0, _e=-1; if (_e < 0) _e = getenv("SEQ_DBG") ? 1 : 0; if (_e && slot==256 && lane==0 && _sq++ < 500)
                fprintf(stderr, "[SEQ] upload c256.x=%.4f (load=%u)\n", f, state->transform_constant_load); }
            if (!state->vertex_constants_dirty) {
                state->vertex_constants_lo = slot;
                state->vertex_constants_hi = slot;
                state->vertex_constants_dirty = 1;
            } else {
                if (slot < state->vertex_constants_lo) state->vertex_constants_lo = slot;
                if (slot > state->vertex_constants_hi) state->vertex_constants_hi = slot;
            }
        }
        return 0;
    }
    return -1;
}
static RSX_NOINLINE int rsx_transform_constant(rsx_state* state, u32 method, u32 data)
{
    return rsx_transform_constant_body(state, method, data);
}

/* Methods that fall through every handler below to the "unknown" exit, by
 * method >> 2 (release builds; see the end of rsx_process_method_chain). The
 * FIFO decode hands rsx_process_method methods below 0x4000 only: an
 * incrementing run starts at most at 0x1FFC and is at most 2047 words long. */
#ifdef NDEBUG
#define RSX_UNHANDLED_SPAN 0x4000u
static u8 s_rsx_unhandled[RSX_UNHANDLED_SPAN >> 2];
#endif

/* The three method traces at the top of rsx_process_method_chain are
 * environment switches, read once each (nothing changes the environment under
 * a running title): -1 = not read yet, 0 = none set. */
static int s_rsx_trace_any = -1;

static RSX_NOINLINE int rsx_process_method_chain(rsx_state* state, u32 method, u32 data)
{
    /* With none of the traces set, one predictable test skips all three. */
    if (s_rsx_trace_any) {
    if (s_rsx_trace_any < 0)
        s_rsx_trace_any = (getenv("RSX_TRACE") || getenv("QUERY_LOG") || getenv("BE_METHODS")) ? 1 : 0;
    if (s_rsx_trace_any) {
    /* RSX_TRACE=<N>: trace the first N methods (bare "1" keeps the old 250).
     * The fixed 250 was spent entirely on boot-time setup, so the methods around
     * the first real draw -- exactly the ones worth seeing -- were never traced. */
    { static int _rt=-1; if(_rt<0){ const char* e=getenv("RSX_TRACE");
        _rt = e ? (atoi(e) > 1 ? atoi(e) : 250) : 0; }
      if(_rt){ static int _m=0; if(_m++<_rt) fprintf(stderr,"[rsxm] method=0x%04X data=0x%08X\n", method, data); } }
    /* QUERY_LOG=<N>: the first N occlusion-query / conditional-render methods
     * (ZPASS_PIXEL_COUNT_ENABLE 0x17CC, RENDER_ENABLE 0x1E98, CLEAR_REPORT_VALUE
     * 0x17C8, GET_REPORT 0x1800 -- rsx_report.c) and USER_CLIP_PLANE_CONTROL
     * 0x1478. ZCULL_STATS_ENABLE (0x1804) is left out: inFamous 2 sets it every
     * pass and it filled the budget. */
    { static int ql = -1, qn = 0;
      if (ql < 0) { const char* e = getenv("QUERY_LOG"); ql = e ? atoi(e) : 0; }
      if (ql && qn < ql && (method == 0x17CCu || method == 0x1E98u ||
                            method == 0x17C8u || method == 0x1800u || method == 0x1478u)) {
          qn++;
          fprintf(stderr, "[QUERY] method 0x%04X data 0x%08X (cmask 0x%08X depth_mask %u depth_test %u)\n",
                  method, data, state->color_mask, (unsigned)state->depth_mask, (unsigned)state->depth_test_enable);
      } }
    /* BE_METHODS=1: each distinct method seen between BEGIN_END(prim) and
     * BEGIN_END(0), once. A draw submitted some way this file does not turn into
     * a backend draw call (inline vertex data, inline indices) shows up here and
     * nowhere else. */
    { static int _be = -1; if (_be < 0) _be = getenv("BE_METHODS") ? 1 : 0;
      if (_be && state->in_begin_end) {
          static u32 seen[64]; static int ns = 0; int f = 0;
          for (int i = 0; i < ns; i++) if (seen[i] == method) f = 1;
          if (!f && ns < 64) { seen[ns++] = method;
              fprintf(stderr, "[BE] method 0x%04X inside begin/end (prim=%u, data=0x%08X)\n",
                      method, state->primitive_type, data); } } }
    } } /* s_rsx_trace_any */

    /* Pre-dispatch. The handler chain below is ~100 tests in register order,
     * and the methods a frame is made of paid for most of it: a transform
     * constant word ran ~70 of them before reaching its handler, and a title
     * streams hundreds of thousands of those a frame. Send the methods every
     * draw carries straight to their handlers.
     *
     * Each range here goes to the handler the chain would send it to, and no
     * test earlier in the chain matches any method in it (0x1FC0, the only
     * earlier test near the constants, is outside 0x1F00..0x1F7C). A handler
     * added to the chain for a method inside one of these ranges must be
     * added here as well. */
    if ((u32)(method - NV4097_SET_TRANSFORM_CONSTANT) < 32u * 4u)
        return rsx_transform_constant(state, method, data);
    if ((u32)(method - NV4097_SET_TEXTURE_OFFSET) < RSX_MAX_TEXTURES * 0x20u)
        return process_texture_method(state, method, data);
    if ((u32)(method - NV4097_SET_VERTEX_DATA_ARRAY_FORMAT) < RSX_MAX_VERTEX_ATTRIBS * 4u ||
        (u32)(method - NV4097_SET_VERTEX_DATA_ARRAY_OFFSET) < RSX_MAX_VERTEX_ATTRIBS * 4u)
        return process_vertex_attrib_method(state, method, data);
    switch (method) {
    case NV4097_SET_TRANSFORM_CONSTANT_LOAD: goto h_tconst_load;
    case NV4097_SET_BEGIN_END:               goto h_begin_end;
    case NV4097_DRAW_ARRAYS:                 goto h_draw_arrays;
    case NV4097_SET_INDEX_ARRAY_ADDRESS:     goto h_index_address;
    case NV4097_SET_INDEX_ARRAY_DMA:         goto h_index_dma;
    case NV4097_DRAW_INDEX_ARRAY:            goto h_draw_index;
    default: break;
    }
    if ((u32)(method - NV4097_SET_TEXTURE_CONTROL3) < RSX_MAX_TEXTURES * 4u)
        return process_texture_control3(state, method, data);
    if ((u32)(method - NV4097_SET_TRANSFORM_PROGRAM) < 32u * 4u)
        goto h_tprog;
#ifdef NDEBUG
    /* A method no handler takes (the vertex data base, cache invalidates,
     * SET_TEX_COORD_CONTROL, ...) walked the whole chain to the "unknown"
     * exit every time; the exit remembers it. */
    if (method < RSX_UNHANDLED_SPAN && s_rsx_unhandled[method >> 2])
        return rsx_unhandled_in_prim(state, method, data);
#endif
    /* Back-end write label / semaphore (cellGcmSetWriteBackEndLabel): the RSX
     * writes a value to a report/label the CPU polls for CPU<->RSX sync (double
     * buffering). Real hardware DOES this; without it the game's frame-fence
     * loop (func_0006E6E0 polling label 0x41 @ 0x03000410) spins forever and
     * never reaches render. NV4097_SET_SEMAPHORE_OFFSET(0x1D6C)=offset (index*0x10
     * into the GCM label window @0x03000000); NV4097_BACK_END_WRITE_SEMAPHORE_
     * RELEASE(0x1D70)=value. Also NV406E semaphore release (0x0010 offset/0x0014
     * value) for the sub-channel path. */
    /* NV4097_SET_FREQUENCY_DIVIDER_OPERATION: per-attribute modulo/divide mask
     * for the frequency divisor (instancing). Captured for read_vp_vertex. */
    if (method == 0x00001FC0) { state->frequency_divider_op = data; return 0; }
    /* NV4097_SET_SHADER_PACKER (cellGcmSetFragmentProgramGammaEnable): while
     * it is nonzero the colour exports are encoded linear->sRGB on the way to
     * an 8-bit target (rsx_d3d12_backend.c vp_record_fp, FB_SRGB). inFamous 2
     * sets it around its light accumulation and water passes (RPCS3's
     * pipeline cache for the title: RSX_SHADER_CONTROL_SRGB_FRAMEBUFFER on 28
     * of its 322 programs). It was dropped as an unknown method. */
    if (method == NV4097_SET_SHADER_PACKER) {
        { static int n = 0; if (data && n++ < 2)
            fprintf(stderr, "[SRGBPK] SET_SHADER_PACKER = 0x%X (sRGB colour output)\n", data); }
        state->shader_packer = data;
        return 0;
    }

    {   /* g_rsx_sem_off: SET_SEMAPHORE_OFFSET (at the top of the file) */
      if (method == 0x1D6C) { g_rsx_sem_off = data; return 0; }
      if (method == 0x1D70) {
        extern void vm_write32(uint32_t a, uint32_t v);
        /* The RSX back-end semaphore write swaps bytes 0<->2 of the value (hw
         * quirk); libgcm's cellGcmSetWriteBackEndLabel PRE-swaps to compensate
         * (SDK gcm_implementation_sub.h: "// swap byte 0 and 2"). Writing the
         * FIFO value verbatim left the label byte-swapped, so gcmutil's
         * cellGcmUtilFinish poll (label 255 == sLabelVal, starts at 1) compared
         * 0x00010000 != 1 and spun forever (gcm/cube sample hang after init).
         * Apply the same swap the hardware does so the pre-swap cancels out. */
        u32 val = (data & 0xff00ff00u) | ((data >> 16) & 0xffu) | ((data & 0xffu) << 16);
        rsx_report_sync("back-end label");   /* reports before it land first */
        if (g_rsx_tex_fence_hook) g_rsx_tex_fence_hook(1);   /* TX1: the reads before it are done */
        vm_write32(VM_HLE_INJECT_BASE + (g_rsx_sem_off & 0x00FFFFFFu), val);
        ps3_chain_stamp(3);                  /* CHAIN_TRACE (runtime/platform/chain_trace.h) */
        wev_note(WEV_SRC_RSX, VM_HLE_INJECT_BASE + (g_rsx_sem_off & 0x00FFFFFFu), 4u);   /* WAIT_EVENTS */
        { static int st = -1; static unsigned long nb = 0;
          if (st < 0) { const char* e = getenv("SEMA_TRACE"); st = e ? atoi(e) : 0; }
          if (st && nb++ < (unsigned long)st)
              fprintf(stderr, "[SEMTR] backend label off=0x%X val=0x%X%c", g_rsx_sem_off, val, 10); }
        { static int _l=0; if(_l++<8) fprintf(stderr,"[RSX] label write @0x%08X = 0x%08X (sync fence, raw 0x%08X)\n", VM_HLE_INJECT_BASE+(g_rsx_sem_off&0xFFFFFF), val, data); }
        return 0;
      }
      if (method == 0x1D74) {
        extern void vm_write32(uint32_t a, uint32_t v);
        rsx_report_sync("texture-read label");
        if (g_rsx_tex_fence_hook) g_rsx_tex_fence_hook(2);   /* TX1: a fence only with TEX_FENCE_TEXREAD=1 */
        vm_write32(VM_HLE_INJECT_BASE + (g_rsx_sem_off & 0x00FFFFFFu), data);
        wev_note(WEV_SRC_RSX, VM_HLE_INJECT_BASE + (g_rsx_sem_off & 0x00FFFFFFu), 4u);   /* WAIT_EVENTS */
        { static int st = -1; static unsigned long nt = 0;
          if (st < 0) { const char* e = getenv("SEMA_TRACE"); st = e ? atoi(e) : 0; }
          if (st && nt++ < (unsigned long)st)
              fprintf(stderr, "[SEMTR] texread label off=0x%X val=0x%X%c", g_rsx_sem_off, data, 10); }
        return 0;
      } }
    /* GET_REPORT, CLEAR_REPORT_VALUE, ZPASS enable, the report context DMA,
     * RENDER_ENABLE, the zcull registers and the texture-cache invalidate
     * (rsx_report.c). All of these fell through to "unknown" before. */
    switch (method) {
    case RSX_M_SET_CONTEXT_DMA_REPORT: case RSX_M_INVALIDATE_ZCULL:
    case RSX_M_CLEAR_ZCULL_SURFACE:    case RSX_M_CLEAR_REPORT_VALUE:
    case RSX_M_ZPASS_PIXEL_COUNT_ENABLE: case RSX_M_GET_REPORT:
    case RSX_M_ZCULL_STATS_ENABLE:     case RSX_M_ZCULL_EN:
    case RSX_M_RENDER_ENABLE:          case RSX_M_ZCULL_CONTROL0:
    case RSX_M_ZCULL_CONTROL1:         case RSX_M_SCULL_CONTROL:
    case RSX_M_INVALIDATE_TEXTURE_CACHE:
        if (rsx_report_method(method, data)) return 0;
        break;
    default: break;
    }
    if ((method >= 0x200 && method <= 0x23C) ||
        (method >= 0x280 && method <= 0x28C))
        return process_surface_method(state, method, data);

    /* Texture methods: 0x1A00..0x1A00 + 16*0x20 - 1 */
    if (method >= 0x1A00 && method < 0x1A00 + RSX_MAX_TEXTURES * 0x20)
        return process_texture_method(state, method, data);

    /* Texture CONTROL3: 0x1840..0x187C */
    if (method >= NV4097_SET_TEXTURE_CONTROL3 &&
        method < NV4097_SET_TEXTURE_CONTROL3 + RSX_MAX_TEXTURES * 4)
        return process_texture_control3(state, method, data);

    /* Vertex texture units: 0x0900..0x097C */
    if (method >= NV4097_SET_VERTEX_TEXTURE_OFFSET &&
        method < NV4097_SET_VERTEX_TEXTURE_OFFSET + RSX_MAX_VERTEX_TEXTURES * 0x20)
        return process_vertex_texture_method(state, method, data);

    /* Vertex attribute FORMAT: 0x1740..0x177C */
    if (method >= 0x1740 && method < 0x1740 + RSX_MAX_VERTEX_ATTRIBS * 4)
        return process_vertex_attrib_method(state, method, data);

    /* Vertex attribute OFFSET: 0x1680..0x16BC */
    if (method >= 0x1680 && method < 0x1680 + RSX_MAX_VERTEX_ATTRIBS * 4)
        return process_vertex_attrib_method(state, method, data);

    /* Viewport */
    /* Viewport transform: window = ndc*scale + offset. The z lane is the
     * GL->[0,1] depth remap (offset.z=0.5/scale.z=0.5); without honoring it,
     * GL-convention projections (SDK gcm samples) get their near-camera
     * geometry clipped by D3D's 0<=z<=w rule (gcm/cube: missing polygons). */
    if (method >= 0x0A20 && method < 0x0A30) {
        u32 f = data; float v; memcpy(&v, &f, 4);
        state->viewport_offset[(method - 0x0A20) >> 2] = v;
        return 0;
    }
    if (method >= 0x0A30 && method < 0x0A40) {
        u32 f = data; float v; memcpy(&v, &f, 4);
        state->viewport_scale[(method - 0x0A30) >> 2] = v;
        return 0;
    }

    if (method == NV4097_SET_VIEWPORT_HORIZONTAL) {
        state->viewport_x = data & 0xFFFF;
        state->viewport_w = (data >> 16) & 0xFFFF;
        state->viewport_dirty = 1;
        return 0;
    }
    if (method == NV4097_SET_VIEWPORT_VERTICAL) {
        state->viewport_y = data & 0xFFFF;
        state->viewport_h = (data >> 16) & 0xFFFF;
        state->viewport_dirty = 1;
        return 0;
    }

    /* Color mask */
    if (method == NV4097_SET_COLOR_MASK) {
        state->color_mask = data;
        state->color_mask_dirty = 1;
        return 0;
    }
    if (method == NV4097_SET_COLOR_MASK_MRT) {
        state->color_mask_mrt = data;
        state->color_mask_mrt_set = 1;
        state->color_mask_dirty = 1;
        return 0;
    }

    /* Anti-aliasing control (alpha-to-coverage etc.). RSX_AALOG=1 logs the
     * first 32 distinct values. */
    if (method == 0x1D7Cu) {
        static int s_aalog = -1;
        if (s_aalog < 0) { const char* e = getenv("RSX_AALOG"); s_aalog = (e && *e && *e != '0') ? 1 : 0; }
        if (s_aalog && data != state->aa_control) {
            static u32 s_seen[32]; static int s_n = 0; int k = 0;
            while (k < s_n && s_seen[k] != data) k++;
            if (k == s_n && s_n < 32) {
                s_seen[s_n++] = data;
                printf("[RSX] ANTI_ALIASING_CONTROL = 0x%08X (enable %u, alpha-to-coverage %u, alpha-to-one %u, mask 0x%04X)\n",
                       data, data & 1u, (data >> 4) & 1u, (data >> 8) & 1u, data >> 16);
            }
        }
        state->aa_control = data;
        return 0;
    }

    /* Alpha test */
    if (method == NV4097_SET_ALPHA_TEST_ENABLE) {
        state->alpha_test_enable = data ? 1 : 0;
        state->alpha_dirty = 1;
        return 0;
    }
    if (method == NV4097_SET_ALPHA_FUNC) {
        state->alpha_func = data;
        state->alpha_dirty = 1;
        return 0;
    }
    if (method == NV4097_SET_ALPHA_REF) {
        state->alpha_ref = data;
        state->alpha_dirty = 1;
        return 0;
    }

    /* Clear */
    if (method == NV4097_SET_COLOR_CLEAR_VALUE) {
        state->color_clear_value = data;
        return 0;
    }
    if (method == NV4097_SET_ZSTENCIL_CLEAR_VALUE) {
        state->zstencil_clear_value = data;
        return 0;
    }
    if (method == NV4097_CLEAR_SURFACE) {
        { static int _c=0; if (_c++ < 12) fprintf(stderr, "[RSX] CLEAR_SURFACE mask=0x%X color=0x%08X\n", data, state->color_clear_value); }
        if (s_backend && s_backend->clear) {
            float depth = (float)(state->zstencil_clear_value >> 8) / (float)0xFFFFFF;
            u8 stencil = state->zstencil_clear_value & 0xFF;
            s_backend->clear(s_backend->userdata, data,
                           state->color_clear_value, depth, stencil);
        }
        return 0;
    }

    /* Blend */
    if (method == NV4097_SET_BLEND_ENABLE) {
        state->blend_enable = data ? 1 : 0;
        state->blend_dirty = 1;
        return 0;
    }
    if (method == NV4097_SET_BLEND_FUNC_SFACTOR) {
        state->blend_sfactor = data;
        state->blend_dirty = 1;
        return 0;
    }
    if (method == NV4097_SET_BLEND_FUNC_DFACTOR) {
        state->blend_dfactor = data;
        state->blend_dirty = 1;
        return 0;
    }
    if (method == NV4097_SET_BLEND_EQUATION) {
        state->blend_equation = data;
        state->blend_dirty = 1;
        /* [BLENDEQ]: every distinct equation word once (rgb low 16 bits,
         * alpha high; 0xF005-0xF007 are the RSX's signed modes). */
        { static u32 seen[16]; static int ns = 0; int k = 0;
          for (; k < ns && seen[k] != data; k++) ;
          if (k == ns && ns < 16) { seen[ns++] = data;
              fprintf(stderr, "[BLENDEQ] SET_BLEND_EQUATION 0x%08X first seen (rgb 0x%04X, alpha 0x%04X)%c",
                      data, data & 0xFFFFu, data >> 16, 10); } }
        return 0;
    }
    if (method == NV4097_SET_BLEND_ENABLE_MRT) {
        state->blend_enable_mrt = data;
        state->blend_dirty = 1;
        { static u32 seen[8]; static int ns = 0; int k = 0;
          for (; k < ns && seen[k] != data; k++) ;
          if (k == ns && ns < 8) { seen[ns++] = data;
              fprintf(stderr, "[BLENDMRT] SET_BLEND_ENABLE_MRT 0x%X first seen%s%c", data,
                      (data & ~0xEu) ? " (bits outside 1-3 set)" : "", 10); } }
        return 0;
    }
    if (method == NV4097_SET_BLEND_COLOR2) {
        state->blend_color2 = data;
        state->blend_dirty = 1;
        return 0;
    }
    /* Constant blend colour (0xAARRGGBB for 8-bit surfaces): the factor the
     * CONSTANT_COLOR/CONSTANT_ALPHA blend factors use. */
    if (method == NV4097_SET_BLEND_COLOR) {
        state->blend_color = data;
        state->blend_dirty = 1;
        return 0;
    }

    /* Depth */
    if (method == NV4097_SET_DEPTH_TEST_ENABLE) {
        state->depth_test_enable = data ? 1 : 0;
        state->depth_dirty = 1;
        return 0;
    }
    if (method == NV4097_SET_DEPTH_FUNC) {
        state->depth_func = data;
        state->depth_dirty = 1;
        return 0;
    }
    if (method == NV4097_SET_DEPTH_MASK) {
        state->depth_mask = data ? 1 : 0;
        state->depth_dirty = 1;
        return 0;
    }

    /* Stencil */
    if (method == NV4097_SET_STENCIL_TEST_ENABLE) {
        state->stencil_test_enable = data ? 1 : 0;
        state->stencil_dirty = 1;
        return 0;
    }
    if (method == NV4097_SET_STENCIL_FUNC) {
        state->stencil_func = data;
        state->stencil_dirty = 1;
        return 0;
    }
    if (method == NV4097_SET_STENCIL_FUNC_REF) {
        state->stencil_ref = data;
        state->stencil_dirty = 1;
        return 0;
    }
    if (method == NV4097_SET_STENCIL_FUNC_MASK) {
        state->stencil_mask = data;
        state->stencil_dirty = 1;
        return 0;
    }
    if (method == NV4097_SET_STENCIL_OP_FAIL) {
        state->stencil_op_fail = data;
        state->stencil_dirty = 1;
        return 0;
    }
    if (method == NV4097_SET_STENCIL_OP_ZFAIL) {
        state->stencil_op_zfail = data;
        state->stencil_dirty = 1;
        return 0;
    }
    if (method == NV4097_SET_STENCIL_OP_ZPASS) {
        state->stencil_op_zpass = data;
        state->stencil_dirty = 1;
        return 0;
    }
    if (method == NV4097_SET_STENCIL_MASK) {
        state->stencil_write_mask = data;
        state->stencil_dirty = 1;
        return 0;
    }
    if (method >= NV4097_SET_TWO_SIDED_STENCIL_TEST_ENABLE &&
        method <= NV4097_SET_BACK_STENCIL_OP_ZPASS) {
        switch (method) {
        case NV4097_SET_TWO_SIDED_STENCIL_TEST_ENABLE: state->two_sided_stencil = data ? 1 : 0; break;
        case NV4097_SET_BACK_STENCIL_MASK:      state->back_stencil_write_mask = data; break;
        case NV4097_SET_BACK_STENCIL_FUNC:      state->back_stencil_func = data; break;
        case NV4097_SET_BACK_STENCIL_FUNC_REF:  state->back_stencil_ref = data; break;
        case NV4097_SET_BACK_STENCIL_FUNC_MASK: state->back_stencil_mask = data; break;
        case NV4097_SET_BACK_STENCIL_OP_FAIL:   state->back_stencil_op_fail = data; break;
        case NV4097_SET_BACK_STENCIL_OP_ZFAIL:  state->back_stencil_op_zfail = data; break;
        case NV4097_SET_BACK_STENCIL_OP_ZPASS:  state->back_stencil_op_zpass = data; break;
        default: break;
        }
        state->stencil_dirty = 1;
        return 0;
    }
    /* Depth range (SET_CLIP_MIN/MAX, glDepthRange): the window z of [0,1]
     * after the viewport transform lands in [min, max]. inFamous 2 draws its
     * sky dome into the G-buffer with a range squeezed to the far end, so
     * without it the dome occludes the distant skyline. */
    if (method == NV4097_SET_CLIP_MIN || method == NV4097_SET_CLIP_MAX) {
        float v; memcpy(&v, &data, 4);
        if (method == NV4097_SET_CLIP_MIN) state->clip_min = v;
        else                               state->clip_max = v;
        state->depth_dirty = 1;
        return 0;
    }
    if (method == NV4097_SET_USER_CLIP_PLANE_CONTROL) {
        state->user_clip_control = data;
        return 0;
    }
    if (method == NV4097_SET_ZMIN_MAX_CONTROL) {
        state->zminmax_control = data;
        state->depth_dirty = 1;
        return 0;
    }
    if (method == NV4097_SET_DEPTH_BOUNDS_TEST_ENABLE) {
        state->depth_bounds_enable = data ? 1 : 0;
        state->depth_dirty = 1;
        return 0;
    }
    if (method == NV4097_SET_DEPTH_BOUNDS_MIN || method == NV4097_SET_DEPTH_BOUNDS_MAX) {
        float v; memcpy(&v, &data, 4);
        if (method == NV4097_SET_DEPTH_BOUNDS_MIN) state->depth_bounds_min = v;
        else                                       state->depth_bounds_max = v;
        state->depth_dirty = 1;
        return 0;
    }
    if (method == NV4097_SET_POLYGON_OFFSET_FILL_ENABLE) {
        state->poly_offset_fill = data ? 1 : 0;
        state->depth_dirty = 1;
        return 0;
    }
    if (method == NV4097_SET_POLYGON_OFFSET_SCALE_FACTOR ||
        method == NV4097_SET_POLYGON_OFFSET_BIAS) {
        float v; memcpy(&v, &data, 4);
        if (method == NV4097_SET_POLYGON_OFFSET_BIAS) state->poly_offset_bias = v;
        else                                          state->poly_offset_scale = v;
        state->depth_dirty = 1;
        return 0;
    }

    /* Culling */
    if (method == NV4097_SET_CULL_FACE_ENABLE) {
        state->cull_face_enable = data ? 1 : 0;
        return 0;
    }
    if (method == NV4097_SET_CULL_FACE) {
        state->cull_face = data;
        return 0;
    }
    if (method == NV4097_SET_FRONT_FACE) {
        state->front_face = data;
        return 0;
    }

    /* Shader programs */
    if (method == NV4097_SET_SHADER_PROGRAM) {
        /*
         * Fragment program address register:
         *   [1:0]  location (0 = local, 1 = main)
         *   [31:2] offset (4-byte aligned)
         */
        state->shader_program = data;
        state->fragment_program_addr = data & ~0x3u;
        state->shader_dirty = 1;
        return 0;
    }
    if (method == NV4097_SET_TRANSFORM_PROGRAM_LOAD) {
        /* Vertex program load slot — instruction index (each = 16 bytes).
         * Following NV4097_SET_TRANSFORM_PROGRAM words fill from here. */
        state->transform_program_load = data;
        state->vp_ucode_write = data * 16;
        state->shader_dirty = 1;
        return 0;
    }

    if (method == NV4097_SET_TRANSFORM_PROGRAM_START) {
        if (state->transform_program_start != data) state->vp_dirty = 1;
        state->transform_program_start = data;
        state->shader_dirty = 1;
        return 0;
    }

    /* NV4097_SET_TRANSFORM_PROGRAM[0..31] — a run of 32-bit vertex-program
     * microcode words appended at the current write cursor. Capture them so the
     * backend can decompile the real VP (4 words = one NV40 instruction). */
    if (method >= NV4097_SET_TRANSFORM_PROGRAM &&
        method <  NV4097_SET_TRANSFORM_PROGRAM + 32 * 4) {
    h_tprog: ;
        u32 w = state->vp_ucode_write;
        if (w + 4 <= sizeof(state->vp_ucode)) {
            /* data is host-endian already; store as little-endian bytes. */
            state->vp_ucode[w+0] = (u8)(data);
            state->vp_ucode[w+1] = (u8)(data >> 8);
            state->vp_ucode[w+2] = (u8)(data >> 16);
            state->vp_ucode[w+3] = (u8)(data >> 24);
            state->vp_ucode_write = w + 4;
            if (w + 4 > state->vp_ucode_bytes) state->vp_ucode_bytes = w + 4;
            state->vp_dirty = 1;
        }
        return 0;
    }
    if (method == NV4097_SET_VERTEX_ATTRIB_OUTPUT_MASK) {
        state->vertex_attrib_output_mask = data;
        return 0;
    }
    /* NV4097_SET_VERTEX_DATA4F_M (0x1C00): the constant/"current" value for each
     * vertex attribute, 16 attributes x 4 floats. The hardware feeds this to
     * every vertex when the attribute's ARRAY is disabled -- it is not zero.
     *
     * Rubber Ducky leaves attribute 3 (diffuse colour) disabled and sets it here
     * instead; its duck shader computes (lighting * col0) * texture + spec, so a
     * zero col0 multiplies the texture away and the ducks rendered as a dim grey
     * specular term only -- present in the framebuffer, invisible on screen.
     *
     * SET_VERTEX_DATA2F/2S/4UB/4S are the other encodings of the same register
     * file. Written between BEGIN_END(prim) and BEGIN_END(0) they are also
     * IMMEDIATE-MODE geometry: completing attribute 0 emits a vertex. inFamous 2
     * fills the screen that way every UI frame -- one fullscreen triangle as 2F
     * position + 2F texcoord + 4UB colour, its colour "clear" (its CLEAR_SURFACE
     * only clears depth/stencil) -- and with no immediate mode it never drew.
     *
     * 1F (0x1E40 + 4i), 3F (0x1500 + 16i, x/y/z) and SCALED4S (0x0A80 + 8i,
     * normalised) are the remaining encodings (RPCS3 nv4097.h binds all eight).
     * Unknown to this chain they fell out as unhandled methods: the register kept
     * its old value and the attribute was not part of an immediate primitive. */
    {
        int attr = -1, done = 0;
        float v[4] = { 0.0f, 0.0f, 0.0f, 1.0f };
        int partial = 0;   /* 4F/2F/4S: one lane per word, register updated in place */
        if (method >= 0x1C00u && method < 0x1C00u + RSX_MAX_VERTEX_ATTRIBS * 16u) {
            attr = (int)((method - 0x1C00u) >> 4);
            u32 lane = ((method - 0x1C00u) >> 2) & 3;
            float f; memcpy(&f, &data, 4);
            state->vertex_data4f[attr][lane] = f;
            partial = 1; done = (lane == 3);
            { static int _d = -1; if (_d < 0) _d = getenv("VDATA_DBG") ? 1 : 0;
              static int _n = 0;
              if (_d && _n < 400) { _n++;
                fprintf(stderr, "[VDATA4F] attr=%u lane=%u = %.4f%c", attr, lane, f, 10); } }
        } else if (method >= 0x1880u && method < 0x1880u + RSX_MAX_VERTEX_ATTRIBS * 8u) {
            attr = (int)((method - 0x1880u) >> 3);              /* DATA2F_M */
            u32 lane = ((method - 0x1880u) >> 2) & 1;
            float f; memcpy(&f, &data, 4);
            if (lane == 0) { state->vertex_data4f[attr][2] = 0.0f; state->vertex_data4f[attr][3] = 1.0f; }
            state->vertex_data4f[attr][lane] = f;
            partial = 1; done = (lane == 1);
        } else if (method >= 0x1900u && method < 0x1900u + RSX_MAX_VERTEX_ATTRIBS * 4u) {
            attr = (int)((method - 0x1900u) >> 2);              /* DATA2S_M */
            v[0] = (float)(s16)(data & 0xFFFF); v[1] = (float)(s16)(data >> 16);
            done = 1;
        } else if (method >= 0x1940u && method < 0x1940u + RSX_MAX_VERTEX_ATTRIBS * 4u) {
            attr = (int)((method - 0x1940u) >> 2);              /* DATA4UB_M */
            for (int k = 0; k < 4; k++) v[k] = (float)((data >> (8 * k)) & 0xFF) / 255.0f;
            done = 1;
        } else if (method >= 0x1980u && method < 0x1980u + RSX_MAX_VERTEX_ATTRIBS * 8u) {
            attr = (int)((method - 0x1980u) >> 3);              /* DATA4S_M */
            u32 word = ((method - 0x1980u) >> 2) & 1;
            state->vertex_data4f[attr][word * 2 + 0] = (float)(s16)(data & 0xFFFF);
            state->vertex_data4f[attr][word * 2 + 1] = (float)(s16)(data >> 16);
            partial = 1; done = (word == 1);
        } else if (!(rsx_imm_fix() & 1)) {
            /* IMM_FIX without 1: 1F/3F/SCALED4S stay undecoded (old behaviour) */
        } else if (method >= 0x1E40u && method < 0x1E40u + RSX_MAX_VERTEX_ATTRIBS * 4u) {
            attr = (int)((method - 0x1E40u) >> 2);              /* DATA1F_M: (x,0,0,1) */
            memcpy(&v[0], &data, 4);
            done = 1;
        } else if (method >= 0x1500u && method < 0x1500u + RSX_MAX_VERTEX_ATTRIBS * 16u) {
            attr = (int)((method - 0x1500u) >> 4);              /* DATA3F_M: 4-word slots, */
            const u32 lane = ((method - 0x1500u) >> 2) & 3;     /* x,y,z used (RPCS3 binds 64) */
            if (lane == 3) return 0;
            float f; memcpy(&f, &data, 4);
            if (lane == 0) state->vertex_data4f[attr][3] = 1.0f;
            state->vertex_data4f[attr][lane] = f;
            partial = 1; done = (lane == 2);
        } else if (method >= 0x0A80u && method < 0x0A80u + RSX_MAX_VERTEX_ATTRIBS * 8u) {
            attr = (int)((method - 0x0A80u) >> 3);              /* DATA_SCALED4S_M */
            const u32 word = ((method - 0x0A80u) >> 2) & 1;     /* normalised, x low */
            state->vertex_data4f[attr][word * 2 + 0] = (float)(s16)(data & 0xFFFF) / 32767.0f;
            state->vertex_data4f[attr][word * 2 + 1] = (float)(s16)(data >> 16) / 32767.0f;
            partial = 1; done = (word == 1);
        }
        if (attr >= 0) {
            if (!partial) memcpy(state->vertex_data4f[attr], v, sizeof v);
            if (state->in_begin_end) {
                state->imm_mask |= 1u << attr;
                if (rsx_imm_diag_on()) {
                    rsx_imm_trace_word(method, data, 0);
                    s_imm_since_emit = (attr == 0 && done) ? 0u : (s_imm_since_emit | (1u << attr));
                }
                if (attr == 0 && done) rsx_imm_emit(state);
            }
            return 0;
        }
    }

    if (method == NV4097_SET_TRANSFORM_CONSTANT_LOAD) {
    h_tconst_load:
        { static int _n=0, _e=-1; if (_e < 0) _e = getenv("LOAD_DBG") ? 1 : 0; if (_e && _n++ < 200)
            fprintf(stderr, "[LOAD] transform_constant_load = %u\n", data); }
        state->transform_constant_load = data;
        return 0;
    }

    /* NV4097_SET_TRANSFORM_CONSTANT[0..63] — up to 64 dwords (16 vec4s) per
     * command. Each register slot writes to a lane of one vertex constant
     * vec4: vec_index = LOAD + (reg_offset/4), lane = reg_offset%4.
     * The data arrives as a host-endian u32; reinterpret the bits as float
     * because the game's intent is "these 32 bits are a float". The hardware
     * does NOT auto-advance LOAD between commands — games re-issue
     * SET_TRANSFORM_CONSTANT_LOAD before each block. */
    if (method >= NV4097_SET_TRANSFORM_CONSTANT &&
        method <  NV4097_SET_TRANSFORM_CONSTANT + 64 * 4)
        return rsx_transform_constant(state, method, data);

    /* Draw */
    if (method == NV4097_SET_BEGIN_END) {
    h_begin_end:
        if (data != 0) {
            state->primitive_type = data;
            state->in_begin_end = 1;
            state->begin_epoch++;
            state->imm_count = 0;
            state->imm_mask  = 0;
            if (rsx_imm_diag_on()) {
                s_imm_tr.nwords = s_imm_tr.nwords_total = s_imm_tr.ndropped = 0;
                s_imm_since_emit = 0;
            }

            /* Flush dirty state to backend before drawing */
            if (s_backend) {
                if (state->surface_dirty && s_backend->set_render_target)
                    s_backend->set_render_target(s_backend->userdata, state);
                if (state->viewport_dirty && s_backend->set_viewport)
                    s_backend->set_viewport(s_backend->userdata, state);
                if (state->blend_dirty && s_backend->set_blend)
                    s_backend->set_blend(s_backend->userdata, state);
                if ((state->depth_dirty || state->stencil_dirty) && s_backend->set_depth_stencil)
                    s_backend->set_depth_stencil(s_backend->userdata, state);
                if (state->color_mask_dirty && s_backend->set_color_mask)
                    s_backend->set_color_mask(s_backend->userdata, state);
                if (state->alpha_dirty && s_backend->set_alpha_test)
                    s_backend->set_alpha_test(s_backend->userdata, state);
                if (state->shader_dirty && s_backend->set_shader)
                    s_backend->set_shader(s_backend->userdata, state);
                if (state->vertex_dirty && s_backend->set_vertex_attribs)
                    s_backend->set_vertex_attribs(s_backend->userdata, state);

                /* Bind dirty textures */
                if (state->texture_dirty && s_backend->bind_texture) {
                    for (u32 i = 0; i < RSX_MAX_TEXTURES; i++) {
                        if (state->textures[i].dirty) {
                            s_backend->bind_texture(s_backend->userdata, i, &state->textures[i]);
                            state->textures[i].dirty = 0;
                        }
                    }
                }

                state->surface_dirty = 0;
                state->viewport_dirty = 0;
                state->blend_dirty = 0;
                state->depth_dirty = 0;
                state->stencil_dirty = 0;
                state->color_mask_dirty = 0;
                state->alpha_dirty = 0;
                state->shader_dirty = 0;
                state->vertex_dirty = 0;
                state->texture_dirty = 0;
            }
            /* Reports a bound texture would read reach memory first, and
             * RENDER_ENABLE decides whether this primitive draws. */
            rsx_report_begin(state);
        } else {
            state->in_begin_end = 0;
            if (state->imm_count) rsx_imm_flush(state, state->primitive_type);
        }
        return 0;
    }

    if (method == NV4097_DRAW_ARRAYS) {
    h_draw_arrays: ;
        u32 first = data & 0xFFFFFF;
        u32 count = ((data >> 24) & 0xFF) + 1;
        { static int _d=0; if (_d++ < 32) fprintf(stderr, "[RSX] DRAW_ARRAYS prim=%u first=%u count=%u\n", state->primitive_type, first, count); }
        { static int _sq=0, _e=-1; if (_e < 0) _e = getenv("SEQ_DBG") ? 1 : 0; if (_e && _sq++ < 500)
            fprintf(stderr, "[SEQ] DRAW surf0=0x%X c256.x=%.4f c257.y=%.4f\n",
                    state->surface_color_offset[0], state->vertex_constants[256][0],
                    state->vertex_constants[257][1]); }
        /* MVPDBG: dump every non-zero vertex-constant slot the FIRST time a
         * G-buffer draw (surf0=0xCC0000) is dispatched -- the true MVP the GPU
         * will use, read live (no snapshot/parity indirection). */
        static int s_mvp = -1; if (s_mvp < 0) s_mvp = getenv("MVPDBG") ? 1 : 0;
        if (s_mvp && state->surface_color_offset[0] == 0xCC0000) {
            static int _once = 0;
            if (!_once) { _once = 1;
                for (int s = 0; s < RSX_MAX_VERTEX_CONSTANTS; s++) {
                    float* v = state->vertex_constants[s];
                    if (v[0]||v[1]||v[2]||v[3])
                        fprintf(stderr, "[MVP] c[%3d] = %10.4f %10.4f %10.4f %10.4f\n",
                                s, v[0], v[1], v[2], v[3]);
                }
            }
        }
        ps3_ms("rsx:draw_arrays");
        if (!rsx_report_draw_allowed()) return 0;   /* RENDER_ENABLE */
        if (s_backend && s_backend->draw_arrays)
            s_backend->draw_arrays(s_backend->userdata, state->primitive_type, first, count);
        return 0;
    }

    if (method == NV4097_SET_SHADER_CONTROL) {
        { static int _sc=0; if (_sc++ < 12 && getenv("RTT_DUMP"))
            fprintf(stderr, "[RSXSC] shader_control=0x%X\n", data); }
        state->shader_control = data;
        state->shader_dirty = 1;
        return 0;
    }
    if (method == NV4097_SET_INDEX_ARRAY_ADDRESS) {
    h_index_address:
        state->index_array_offset = data;
        return 0;
    }
    if (method == NV4097_SET_INDEX_ARRAY_DMA) {
    h_index_dma:
        state->index_array_dma = data;
        return 0;
    }
    if (method == NV4097_DRAW_INDEX_ARRAY) {
    h_draw_index: ;
        /* [23:0] first index, [31:24] count-1 (same packing as DRAW_ARRAYS). */
        u32 first = data & 0xFFFFFF;
        u32 count = ((data >> 24) & 0xFF) + 1;
        { static int _d=0; if (_d++ < 8) fprintf(stderr, "[RSX] DRAW_INDEX_ARRAY prim=%u first=%u count=%u idxoff=0x%X dma=0x%X\n", state->primitive_type, first, count, state->index_array_offset, state->index_array_dma); }
        ps3_ms("rsx:draw_indexed");
        if (!rsx_report_draw_allowed()) return 0;   /* RENDER_ENABLE */
        if (s_backend && s_backend->draw_indexed)
            s_backend->draw_indexed(s_backend->userdata, state->primitive_type,
                                    first, count);
        return 0;
    }

    /* Scissor */
    if (method == NV4097_SET_SCISSOR_HORIZONTAL) {
        state->scissor_x = data & 0xFFFF;
        state->scissor_w = (data >> 16) & 0xFFFF;
        return 0;
    }
    if (method == NV4097_SET_SCISSOR_VERTICAL) {
        state->scissor_y = data & 0xFFFF;
        state->scissor_h = (data >> 16) & 0xFFFF;
        return 0;
    }

    /* SET_SHADER_WINDOW (cellGcmSetSurface; envytools COORD_CONVENTIONS):
     * height 0-11, origin 12 (1 = bottom: WPOS.y = height - y), pixel centre
     * 16 (1 = integer). The D3D12 backend gives it to f[WPOS] (FP_WPOS); it
     * does not move pixels (rsx_raster.h). Each distinct value is logged once
     * (RASTER_LOG=0: silent), bits outside those three always once. */
    if (method == NV4097_SET_SHADER_WINDOW) {
        if (data != state->shader_window) {
            static u32 seen[8]; static int ns = 0, lg = -1;
            if (lg < 0) { const char* e = getenv("RASTER_LOG"); lg = (e && *e == '0') ? 0 : 1; }
            int f = 0;
            for (int i = 0; i < ns; i++) if (seen[i] == data) f = 1;
            if (!f && ns < 8) {
                seen[ns++] = data;
                if (lg || (data & ~0x11FFFu))
                    fprintf(stderr, "[RASTER] SHADER_WINDOW 0x%08X: height %u, origin %s, pixel centre %s%s\n",
                            data, (data & 0xFFFu) ? (data & 0xFFFu) : 4096u,
                            (data & 0x1000u) ? "bottom" : "top", (data & 0x10000u) ? "integer" : "half",
                            (data & ~0x11FFFu) ? " -- UNKNOWN BITS (ignored)" : "");
            }
        }
        state->shader_window = data;
        return 0;
    }
    /* SET_WINDOW_OFFSET (cellGcmSetSurface x/y): would move the window origin
     * inside the surface. Not applied; a nonzero value is logged. */
    if (method == NV4097_SET_WINDOW_OFFSET) {
        if (data && data != state->window_offset) {
            static int n = 0;
            if (n++ < 4)
                fprintf(stderr, "[RASTER] WINDOW_OFFSET (%u, %u) is nonzero: NOT applied\n",
                        data & 0xFFFFu, data >> 16);
        }
        state->window_offset = data;
        return 0;
    }

    /* NV406E_SET_REFERENCE (0x0050): the title writes a reference value it then
     * spins on (cellGcmFinish / cellGcmSetWaitLabel). Record the latest so the
     * GCM control register can report completion back to the guest and unblock
     * the spin. Class 0 (software) method, no subchannel state needed here. */
    if (method == 0x0050) {
        rsx_report_sync("reference");   /* reports before it land first */
        if (g_rsx_tex_fence_hook) g_rsx_tex_fence_hook(0);   /* TX1: the reads before it are done */
        g_rsx_last_reference = data;
        return 0;
    }

    /* GCM_FLIP_HEAD (0xE920/0xE924): immediate display flip from the FIFO.
     * The draw engine handles the actual present; suppress the unknown log. */
    if (method == 0xE920 || method == 0xE924) return 0;

    /* Unrecognized method -- log in debug builds */
#ifndef NDEBUG
    static int s_unknown_count = 0;
    if (s_unknown_count < 50) {
        printf("[RSX] unknown method 0x%04X = 0x%08X\n", method, data);
        s_unknown_count++;
    }
#else
    /* Every test above depends on the method alone, so a method that got
     * here once always will: remember it, and the pre-dispatch skips the
     * chain for it from now on. */
    if (method < RSX_UNHANDLED_SPAN) s_rsx_unhandled[method >> 2] = 1;
#endif

    return rsx_unhandled_in_prim(state, method, data);
}

/* The method entry point. The chain above runs ~100 tests in register order
 * and is one big function whose frame -- eight saved registers and five
 * vector registers, set up and torn down on every call -- cost as much as the
 * handlers themselves. The four families of methods a frame is made of
 * (transform constants, texture units, vertex arrays, texture CONTROL3) go
 * straight to their handlers from here; everything else, and everything
 * while a method trace is on, takes the chain. Each range here goes to the
 * handler the chain sends it to, and no test in the chain before that
 * handler matches any method in it. */
int rsx_process_method(rsx_state* state, u32 method, u32 data)
{
    if (!s_rsx_trace_any) {
        if ((u32)(method - NV4097_SET_TRANSFORM_CONSTANT) < 32u * 4u)
            return rsx_transform_constant(state, method, data);
        if ((u32)(method - NV4097_SET_TEXTURE_OFFSET) < RSX_MAX_TEXTURES * 0x20u)
            return process_texture_method(state, method, data);
        if ((u32)(method - NV4097_SET_VERTEX_DATA_ARRAY_FORMAT) < RSX_MAX_VERTEX_ATTRIBS * 4u ||
            (u32)(method - NV4097_SET_VERTEX_DATA_ARRAY_OFFSET) < RSX_MAX_VERTEX_ATTRIBS * 4u)
            return process_vertex_attrib_method(state, method, data);
        if ((u32)(method - NV4097_SET_TEXTURE_CONTROL3) < RSX_MAX_TEXTURES * 4u)
            return process_texture_control3(state, method, data);
#ifdef NDEBUG
        if (method < RSX_UNHANDLED_SPAN && s_rsx_unhandled[method >> 2])
            return rsx_unhandled_in_prim(state, method, data);
#endif
    }
    return rsx_process_method_chain(state, method, data);
}

/* n data words of one FIFO packet that are all transform constants: method,
 * method + step, ... must all lie in NV4097_SET_TRANSFORM_CONSTANT's 32
 * registers (step 4: incrementing, 0: non-incrementing). `src` points at the
 * big-endian words in guest memory. The same as n rsx_process_method calls in
 * order -- which is what it makes while a trace is on; otherwise the handler
 * those calls reach is inlined into the loop. */
void rsx_transform_constants_be(rsx_state* state, u32 method, u32 step, const void* src, u32 n)
{
    const u8* p = (const u8*)src;
    if (s_rsx_trace_any) {                    /* traces on (or not read yet) */
        for (u32 i = 0; i < n; i++, method += step) {
            const u8* b = p + 4 * i;
            rsx_process_method(state, method, ((u32)b[0] << 24) | ((u32)b[1] << 16) |
                                              ((u32)b[2] << 8)  |  (u32)b[3]);
        }
        return;
    }
    for (u32 i = 0; i < n; i++, method += step) {
        const u8* b = p + 4 * i;
        (void)rsx_transform_constant_body(state, method, ((u32)b[0] << 24) | ((u32)b[1] << 16) |
                                                         ((u32)b[2] << 8)  |  (u32)b[3]);
    }
}

/* ---------------------------------------------------------------------------
 * Command buffer parsing
 * -----------------------------------------------------------------------*/

int rsx_process_command_buffer(rsx_state* state, const u32* buf, u32 size)
{
    int methods_processed = 0;
    u32 pos = 0;
    u32 count = size / 4; /* size in dwords */

    { static int _c=0; if (count && _c++ < 16) fprintf(stderr, "[RSX] process_cmd_buffer words=%u first_hdr=0x%08X\n", count, buf[0]); }
    while (pos < count) {
        u32 header = buf[pos++];
        u32 type = (header >> 29) & 0x7;

        if (type == 0 || type == 2) {
            /* Increasing or non-increasing method */
            u32 method = (header >> 2) & 0x7FF;
            method <<= 2; /* method addresses are dword-aligned */
            u32 num_data = (header >> 18) & 0x7FF;
            int increasing = (type == 0);

            for (u32 i = 0; i < num_data && pos < count; i++) {
                u32 data = buf[pos++];
                u32 m = increasing ? (method + i * 4) : method;
                rsx_process_method(state, m, data);
                methods_processed++;
            }
        } else if (type == 1) {
            /* Jump — change command buffer read position */
            /* In recomp context, this is handled by the caller */
            break;
        } else {
            /* Unknown type, skip */
            break;
        }
    }

    return methods_processed;
}
