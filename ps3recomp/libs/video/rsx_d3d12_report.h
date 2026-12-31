/*
 * ps3recomp - the D3D12 half of exact ZPASS reports and copy-on-sample
 * (rsx_d3d12_report.c). rsx_d3d12_backend.c calls these around its replay;
 * libs/video/tests/test_report_d3d12.c runs them on WARP.
 */
#ifndef RSX_D3D12_REPORT_H
#define RSX_D3D12_REPORT_H

#ifdef _WIN32
#include <stdint.h>
#include <d3d12.h>

#ifdef __cplusplus
extern "C" {
#endif

/* Occlusion queries, one per counted draw: D3D12_QUERY_TYPE_OCCLUSION is the
 * exact number of samples that pass the depth and stencil tests (one sample per
 * pixel without MSAA), what the RSX's ZPASS counter counts. */
int  rsx_zpass_init(ID3D12Device* dev, uint32_t capacity);   /* 1 ready, 0 unavailable (logged once) */
int  rsx_zpass_begin(ID3D12GraphicsCommandList* cl, uint32_t seg);   /* query index, -1 = full / unavailable */
void rsx_zpass_end(ID3D12GraphicsCommandList* cl, int q);
/* RES_SCALE: query q (this list) counts a target scaled by kx * ky = div; its
 * count is normalised to guest pixels at collect (rsx_rs_norm_count). */
void rsx_zpass_set_div(int q, uint32_t div);
/* Before the list closes: its queries into the readback buffer. */
void rsx_zpass_resolve(ID3D12GraphicsCommandList* cl);
/* Queries resolved into the readback buffer and not yet collected. */
uint32_t rsx_zpass_resolved(void);
/* Once the GPU has run that list: each query's count to its segment
 * (rsx_report_add_samples). Returns the number collected. */
uint32_t rsx_zpass_collect(void);
/* A save-state load (rsx_d3d12_backend_ss_reset, the GPU idle): drop every
 * query recorded or resolved and not collected -- their counts belong to the
 * state being thrown away, whose report segments GCM_'s restore replaces.
 * Returns how many were dropped. */
uint32_t rsx_zpass_reset(void);

/* ---- PF6 REPORT_GPU (rsx_report.h): a planned unit's record texels ---------
 * composed on the GPU in the command list of the draw that samples them. */
/* At device init (REPORT_GPU): make the compose pipeline and its resources on
 * a thread of their own (capacity: the query heap's), so the first lamp does
 * not wait for D3DCompile and ~140 resources. */
void rsx_rgpu_prewarm(ID3D12Device* dev, uint32_t capacity);
/* 1 when a 4 x h texture of format byte fmt can be composed now (the CPU
 * upload would make it R16G16_UNORM, linear rows of 16 bytes, 1 level); 0
 * while the pipeline is still being made (the old delivery meanwhile) or if it
 * could not be (logged). Without a prewarm it is made here, on first use. */
int  rsx_rgpu_ready(ID3D12Device* dev, uint32_t fmt, uint32_t w, uint32_t h);
/* The texture plan `id` is composed into (the prepass binds the unit's view to
 * it); NULL if the plan is not live or its rows cannot be had -- then the
 * prepass falls back. *ea / *fmt: the plan's texture. */
ID3D12Resource* rsx_rgpu_texture(uint32_t id, uint32_t* ea, uint32_t* fmt);
/* A new command list; its end (before rsx_zpass_resolve); after the GPU ran it
 * and its queries were collected (REPORT_GPU_VERIFY reads its composes back). */
void rsx_rgpu_list_begin(void);
void rsx_rgpu_list_end(ID3D12GraphicsCommandList* cl);
void rsx_rgpu_collected(void);
/* Before the draw of a record that samples plan `id`: compose its texels
 * unless this list already did. 1 = a compute pass was recorded (the caller's
 * graphics pipeline must be set again), 0 = nothing to do, -1 = a bug (counted). */
int  rsx_rgpu_compose(ID3D12GraphicsCommandList* cl, uint32_t id);
/* A save-state load (the GPU idle): nothing composed, nothing to verify. */
void rsx_rgpu_reset(void);

/* Copy-on-sample: dst := src. src is left in src_state (a bound render target:
 * RENDER_TARGET), dst ends in PIXEL_SHADER_RESOURCE (*dst_state tracks it). */
void rsx_d3d12_snapshot_copy(ID3D12GraphicsCommandList* cl,
                             ID3D12Resource* dst, D3D12_RESOURCE_STATES* dst_state,
                             ID3D12Resource* src, D3D12_RESOURCE_STATES src_state);

#ifdef __cplusplus
}
#endif
#endif /* _WIN32 */
#endif /* RSX_D3D12_REPORT_H */
