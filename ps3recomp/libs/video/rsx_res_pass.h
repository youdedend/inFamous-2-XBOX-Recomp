/*
 * ps3recomp - internal resolution scaling: the D3D12 passes (rsx_res_pass.c).
 *
 *   rsx_rs_blit        resample a texture onto a render target: an exact box
 *                      average at integer shrink ratios, an area average (a
 *                      grid of bilinear taps) at fractional ones, bilinear
 *                      when growing, the texel itself at 1:1. Optionally in
 *                      linear light (2.2) and with the video-out exponent
 *                      applied afterwards. The present pass (scaled display
 *                      surface -> the guest backbuffer, and -> the window).
 *                      opts.filter (rsx_upscale.h: bilinear / Catmull-Rom /
 *                      Lanczos-2, the window pass's "upscale" row) selects a
 *                      separable kernel of its own instead (a second shader:
 *                      filter 0 runs the code above unchanged).
 *   rsx_rs_nearest_cs  dst[i] = src[floor((i + 0.5) * S / D)] per axis, a
 *                      compute pass: the readback PICK when shrinking (the
 *                      host texel holding each guest pixel's centre,
 *                      rsx_rs_pick) and the nearest UPSCALE when growing
 *                      (rsx_rs_guest_of) -- one formula. Never an average:
 *                      packed depth, normals and encoded light buffers stay
 *                      exact texels (critique C6).
 * Both are self-contained (own root signatures and pipelines); the blit also
 * has its own descriptor heap, the compute pass writes its two descriptors
 * where the caller says (a heap the caller has set on the list).
 */
#ifndef RSX_RES_PASS_H
#define RSX_RES_PASS_H

#ifdef _WIN32
#include <d3d12.h>

#ifdef __cplusplus
extern "C" {
#endif

typedef struct {
    int   linear_light;   /* average in linear light: decode ^2.2, average, encode */
    float gamma_e;        /* video-out exponent applied after the resample (1 = none) */
    int   filter;         /* 0: the resample above; RSX_UP_BILINEAR / _BICUBIC / _LANCZOS (rsx_upscale.h):
                           * that kernel, in linear light only when an axis shrinks (and linear_light) */
    int   antiring;       /* with a kernel: clamp to the main lobe's min / max (no halos) */
} rsx_rs_blit_opts;       /* zero-initialise it: new fields default to the old behaviour */

/* src: sw x sh in PIXEL_SHADER_RESOURCE; rtv: dw x dh of format dfmt in
 * RENDER_TARGET. Changes the list's root signature, pipeline, descriptor
 * heaps, render targets, viewport, scissor and topology. 0 = not drawn
 * (logged once). */
int rsx_rs_blit(ID3D12Device* dev, ID3D12GraphicsCommandList* cl, ID3D12Resource* src, DXGI_FORMAT sfmt,
                unsigned sw, unsigned sh, D3D12_CPU_DESCRIPTOR_HANDLE rtv, DXGI_FORMAT dfmt,
                unsigned dw, unsigned dh, const rsx_rs_blit_opts* o);

/* src (sw x sh, sfmt) in NON_PIXEL_SHADER_RESOURCE, dst (dw x dh, dfmt, UAV
 * capable) in UNORDERED_ACCESS. Two descriptors at cpu (SRV, then UAV) whose
 * shader-visible twins start at gpu, in the heap the caller has set on cl.
 * Changes the compute root signature and pipeline only (graphics bindings
 * survive). 0 = not run (logged once). */
int rsx_rs_nearest_cs(ID3D12Device* dev, ID3D12GraphicsCommandList* cl, ID3D12Resource* src, DXGI_FORMAT sfmt,
                      unsigned sw, unsigned sh, ID3D12Resource* dst, DXGI_FORMAT dfmt, unsigned dw, unsigned dh,
                      D3D12_CPU_DESCRIPTOR_HANDLE cpu, UINT inc, D3D12_GPU_DESCRIPTOR_HANDLE gpu);

#ifdef __cplusplus
}
#endif
#endif /* _WIN32 */

/* Backend API (rsx_d3d12_backend.c) for the options menu: request a RES_SCALE
 * mode (0 off, 1 plumbing at x1, 2..4 main class factor), applied after the
 * next guest frame's Present; and the mode in use. */
#ifdef __cplusplus
extern "C" {
#endif
void rsx_res_scale_request(int mode);
int  rsx_res_scale_active(void);
#ifdef __cplusplus
}
#endif

#endif /* RSX_RES_PASS_H */
