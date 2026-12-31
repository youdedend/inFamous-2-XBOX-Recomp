/* rsx_d3d12_glight.h -- GL1: a title's SPU deferred-lighting job done on the GPU.
 *
 * inFamous 2 lights its G-buffer on the SPUs: the walker copies the normals
 * (ARGB8) and depth (Z24S8) surfaces to two 1280x720 main-memory buffers, a
 * job module rewrites both in place with tiled deferred lighting (diffuse RGB
 * with a shared scale in the first, specular in the second's high byte), and
 * later draws sample them as textures. With GL1 the title replaces the job's
 * per-tile kernel with a stub that only snapshots its parameters (the job's
 * synchronisation still runs), and this module computes the same two images
 * in a compute pass right before the first draw that samples them, binding
 * its own textures in place of the guest upload.
 *
 * The title supplies where the buffers are and a parameter snapshot; the
 * shader is the job's arithmetic (docs/NOTES.md "GL1"). Verify mode: the
 * title keeps the SPU kernel running and supplies the kernel's own input;
 * the module compares its output with the SPU's (GLIGHT_VERIFY). */
#ifndef RSX_D3D12_GLIGHT_H
#define RSX_D3D12_GLIGHT_H
#include <stdint.h>
#ifdef __cplusplus
extern "C" {
#endif

typedef struct {
    uint32_t ea_c0, ea_c1;   /* normals in / diffuse out; depth in / specular out */
    uint32_t w, h, pitch;    /* 1280, 720, 5120 */
    uint32_t ea_ao;          /* the SSAO job's full-res B8 output (0: the lighting job only) */
    /* the job's parameters: returns the snapshot's sequence (0: none yet);
     * copies the 256-byte constant block and up to cap lights (48 B each) */
    uint32_t (*params_seq)(void);
    int (*params_copy)(uint8_t* consts256, uint8_t* lights, uint32_t cap, uint8_t* ao_params /* 0x130 B */,
                       uint32_t* nlights, uint32_t* seq);
    /* verify mode only (NULL otherwise): the kernel's own input, both planes */
    int (*verify_input)(uint8_t* dst, uint32_t bytes, uint32_t seq);
    /* the pipeline could not be built: put the SPU kernel back */
    void (*unavailable)(void);
} rsx_glight_cfg;

/* Title: before the device is made. */
void rsx_glight_configure(const rsx_glight_cfg* cfg);
int  rsx_glight_enabled(void);

/* Backend: */
void rsx_glight_prewarm(void* device);                 /* at device init, on a thread */
int  rsx_glight_match(uint32_t ea, uint32_t fmt, uint32_t w, uint32_t h, uint32_t pitch);  /* 0/1 lighting, 2 AO, -1 */
void* rsx_glight_texture(int which, int argb_is_rgba); /* ID3D12Resource*, NULL: guest path */
void rsx_glight_record(void* cmd_list);                /* the pass, if one is pending */
void rsx_glight_set_wait(void (*wait_gpu)(void));      /* verify: the backend's full GPU wait */
/* the walker's 2D copy of a G-buffer surface into a lighting input: done on the GPU */
int  rsx_glight_capture_plane(uint32_t dst_ea, uint32_t w, uint32_t h, uint32_t* dst_off);   /* 0/1, -1: not ours */
void* rsx_glight_gin(uint64_t* plane_bytes);           /* ID3D12Resource*: both planes */
void* rsx_glight_capture_begin(void);                  /* a reset command list */
void rsx_glight_capture_end(void* queue, int plane, uint32_t cols);   /* executed; plane current once its columns cover it */

#ifdef __cplusplus
}
#endif
#endif
