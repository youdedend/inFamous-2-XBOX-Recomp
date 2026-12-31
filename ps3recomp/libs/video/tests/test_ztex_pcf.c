/*
 * Windows-only: the depth-compare filter of decompiled RSX fragment programs
 * (rsx_ztex, rsx_fp_decompiler.c) against a double-precision reference, on the
 * D3D11 WARP rasterizer AND on the hardware adapter.
 *
 * The program is hand-assembled: TXP R0, f[TEX0], TEX1 ; MOV R2, f[TEX0] --
 * decompiled exactly as the D3D12 backend does it (rsx_fp_decompile_buffered_ex
 * with unit 1 in DEPTH_PACKED or DEPTH mode, 32-bit exports, two targets), so
 * t0 is rsx_ztex's result and t1 the very coordinate it was given. A 4096x1
 * draw sweeps that coordinate across texel boundaries (1/1024-texel steps; x,
 * y and diagonal, 32 offsets each) of a 1024x1024 depth map:
 *   mode 1: an RGBA8 texture holding depth bits 23-16, 15-8, 7-0 in A, R, G
 *           and a stencil byte in B (the backend's colour alias of a zeta
 *           surface), mode 2: R32_FLOAT whose red is the depth.
 * The reference is ARB_shadow's (T2) bilinear PCF in double: footprint
 * floor(p), weights p - floor(p), p = uv * size - 0.5, each texel compared
 * "texel OP r" by the ZFUNC (libgcm CELL_GCM_TEXTURE_ZFUNC_*), r clamped to
 * [0,1]; CLAMP_TO_EDGE or BORDER (the sampler's border colour as a texel).
 * NEAREST: the texel floor(uv * size).
 *
 * Checks, per device:
 *   exact  (fp_texctl depth byte bits 5-6 = 0, the default): max |err| <= 1/64
 *          for ZFUNC 1-7, linear and nearest, CLAMP and BORDER (edge sweeps
 *          across u = 0 and u = 1), both modes, a two-level map (0.25/0.75,
 *          r = 0.5) and a random 24-bit map with r ramping 0..1.
 *   gather (= 1, the code before 2026-10-20): reported, not judged -- the
 *          samples off by more than 1/64 (the seam band; 0 on WARP, hundreds
 *          on an RTX 5080).
 *   diff   (= 2): 1 exactly where gather and exact differ by more than 1/64.
 *   SampleCmpLevelZero (the GPU's own comparison filter, R32_FLOAT, LESS =
 *          libgcm GREATER): reported (its weights are 8-bit: ~1/150 off).
 * Shadow filtering (rsx_fp_set_shadow_filter: rsx_ztexs, the Soft / Softer
 * kernels), per device, the [SOFT] lines:
 *   kernel  the same sweeps (r constant: a receiver facing the light) against
 *           a double-precision reference built from rsx_fp_shadow_weights:
 *           max |err| <= 1/64 for ZFUNC 1-7, CLAMP and BORDER, both modes,
 *           both maps; NEAREST keeps the PS3 kernel; an r that ramps along a
 *           1-pixel-high sweep (no 2-D receiver plane: degenerate) keeps the
 *           PS3 kernel only with the ZTEX_SOFT_PLANE A/B -- the shipped
 *           variants filter it with the soft kernel, as compared there.
 *   sum     an all-lit map gives 1 and an all-shadowed one 0 (weights sum to
 *           1; also the Poisson variant).
 *   edge    a step in the map: monotone, ramping over 1 / 2 / 4 texels
 *           (PS3 / Soft / Softer).
 *   plane   a 256x256 target over a sloped receiver whose own depth is the
 *           map, biased by just what the PS3's 2x2 needs (one texel of
 *           slope): the PS3 kernel is lit everywhere; Soft / Softer without
 *           the receiver-plane bias are not (acne, counted), with it lit
 *           everywhere again -- also beyond the plane limit (the PS3
 *           fallback) and with no limit; an occluder square drawn into that
 *           map still shadows its inside fully.
 * No game data: every map is generated here.
 *
 * Build, from this directory:
 *   clang-cl -O2 -std:c17 -I../../../include -I.. test_ztex_pcf.c ../rsx_fp_decompiler.c
 * (links d3d11.lib, dxgi.lib and dxguid.lib; D3DCompile comes from d3dcompiler_47.dll at run time).
 * Run: test_ztex_pcf [warp|hw|both]   (default both: WARP, then every hardware
 * adapter; none = SKIP)
 */
#define COBJMACROS
#define _CRT_SECURE_NO_WARNINGS
#include "../rsx_fp_decompiler.h"
#include <windows.h>
#include <d3d11.h>
#include <d3dcompiler.h>
#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#pragma comment(lib, "d3d11.lib")
#pragma comment(lib, "dxgi.lib")
#pragma comment(lib, "dxguid.lib")
#include "fp_pack_programs.h"

#define NS 4096                    /* samples per sweep = render target width */
#define MW 1024                    /* depth map size */
#define REL(p) do { if (p) { (p)->lpVtbl->Release(p); (p) = NULL; } } while (0)

typedef HRESULT (WINAPI *PFN_Compile)(LPCVOID, SIZE_T, LPCSTR, const D3D_SHADER_MACRO*, ID3DInclude*,
                                      LPCSTR, LPCSTR, UINT, UINT, ID3DBlob**, ID3DBlob**);
static PFN_Compile s_compile;
static ID3D11Device* s_dev;
static ID3D11DeviceContext* s_ctx;
static ID3D11VertexShader* s_vs;
static ID3D11PixelShader* s_ps[3];        /* [1] mode 1 (packed), [2] mode 2 (red) */
/* rsx_ztexs variants (rsx_fp_set_shadow_filter), [variant][mode] */
/* the defaults (no receiver plane) first; ZV_SOFT_NP / ZV_SOFTER_NP name the PLANE variants' slots for the
 * reduced case sets (v >= ZV_SOFT_NP) */
enum { ZV_SOFT, ZV_SOFTER, ZV_SOFT_NP, ZV_SOFTER_NP, ZV_POISSON, ZV_SOFT_NOLIM, ZV_SOFTER_LOWER, ZV_N };
static const u32 s_zv_filter[ZV_N] = { RSX_FP_SHADOW_SOFT, RSX_FP_SHADOW_SOFTER,
                                       RSX_FP_SHADOW_SOFT | RSX_FP_SHADOW_PLANE,
                                       RSX_FP_SHADOW_SOFTER | RSX_FP_SHADOW_PLANE,
                                       RSX_FP_SHADOW_SOFTER | RSX_FP_SHADOW_POISSON,
                                       RSX_FP_SHADOW_SOFT | RSX_FP_SHADOW_PLANE,
                                       RSX_FP_SHADOW_SOFTER | RSX_FP_SHADOW_PLANE_LOWER };
static const char* const s_zv_name[ZV_N] = { "soft", "softer", "soft, receiver plane", "softer, receiver plane",
                                             "softer poisson", "soft, receiver plane, no limit",
                                             "softer, lowering plane" };
#define ZV_PLANE(v) ((s_zv_filter[v] & (RSX_FP_SHADOW_PLANE | RSX_FP_SHADOW_PLANE_LOWER)) != 0)
static ID3D11PixelShader* s_pss[ZV_N][3];
static ID3D11PixelShader* s_force_ps;     /* run_sweep / run_2d: this shader instead of s_ps[mode] */
static ID3D11PixelShader* s_ps_cmp;       /* SampleCmpLevelZero */
static ID3D11Texture2D *s_rt[2], *s_st[2];
static ID3D11RenderTargetView* s_rtv[2];
static ID3D11Buffer *s_vcb, *s_pcb;
static u32 s_cb_slots = 1;
static int s_fails, s_checks;

static u32* s_map;                        /* 24-bit depths */

/* VS: a quad over the 4096x1 target; tc0 runs from v_a (left edge) to v_b
 * (right edge). Every other output is 0. */
static const char s_vs_src[] =
    "cbuffer V : register(b0) { float4 v_a; float4 v_b; };\n"
    "struct VSOut { float4 position : SV_POSITION; float4 col0 : COLOR0; float4 col1 : COLOR1;\n"
    "  float4 fog : FOG; float4 tc0:TEXCOORD0; float4 tc1:TEXCOORD1; float4 tc2:TEXCOORD2; float4 tc3:TEXCOORD3;\n"
    "  float4 tc4:TEXCOORD4; float4 tc5:TEXCOORD5; float4 tc6:TEXCOORD6; float4 tc7:TEXCOORD7; };\n"
    "VSOut main(uint id : SV_VertexID) { VSOut o = (VSOut)0;\n"
    "  const float x = (id & 1) ? 1.0 : 0.0, y = (id & 2) ? 1.0 : 0.0;\n"
    "  o.position = float4(x * 2 - 1, 1 - y * 2, 0, 1);\n"
    "  o.tc0 = lerp(v_a, v_b, x);\n"
    "  return o; }\n";

/* The GPU's own comparison filter (info only): r from tc0.z. */
static const char s_ps_cmp_src[] =
    "Texture2D<float> t : register(t1);\n"
    "SamplerComparisonState sc : register(s2);\n"
    "struct PSIn { float4 position : SV_POSITION; float4 col0 : COLOR0; float4 col1 : COLOR1;\n"
    "  float4 fog : FOG; float4 tc0:TEXCOORD0; };\n"
    "struct PSOut { float4 t0 : SV_Target0; float4 t1 : SV_Target1; };\n"
    "PSOut main(PSIn i) { PSOut o; o.t0 = (float4)t.SampleCmpLevelZero(sc, i.tc0.xy, saturate(i.tc0.z));\n"
    "  o.t1 = i.tc0; return o; }\n";

static ID3DBlob* compile(const char* src, const char* target)
{
    ID3DBlob *b = NULL, *e = NULL;
    if (FAILED(s_compile(src, strlen(src), "x", NULL, NULL, "main", target, 0, 0, &b, &e))) {
        printf("compile %s failed: %s\n", target, e ? (const char*)ID3D10Blob_GetBufferPointer(e) : "?");
        REL(e);
        return NULL;
    }
    REL(e);
    return b;
}

/* TXP R0, f[TEX0], TEX1 ; MOV R2, f[TEX0] (END) */
static u32 asm_program(u8* p)
{
    u32 o = 0;
    o += fpt_ins(p + o, FPT_OPC(0x18u) | FPT_DST(0, 0, 0xFu) | FPT_INSRC(4) | FPT_TEXU(1),
                 FPT_INPUT | FPT_XYZW | FPT_ALWAYS, 0, 0, NULL);
    o += fpt_ins(p + o, FPT_OPC(0x01u) | FPT_DST(2, 0, 0xFu) | FPT_INSRC(4) | FPT_END,
                 FPT_INPUT | FPT_XYZW | FPT_ALWAYS, 0, 0, NULL);
    return o;
}

static char s_hlsl[256 * 1024];
/* filter: rsx_fp_set_shadow_filter for this decompile (0 = PS3); lim: the plane limit (< 0: the default) */
static int build_ps_f(u32 mode, u32 filter, double lim, ID3D11PixelShader** out)
{
    u8 prog[64];
    const u32 size = asm_program(prog);
    u32 nk = 0;
    rsx_fp_set_min_targets(2);
    rsx_fp_set_tex_modes(mode << 2);                  /* unit 1 */
    rsx_fp_set_shadow_plane_max(lim < 0.0 ? RSX_FP_SHADOW_PLANE_MAX_DEFAULT : lim);
    rsx_fp_set_shadow_filter(filter);
    const int r = rsx_fp_decompile_buffered_ex(prog, size, 0x40u, 0, s_hlsl, sizeof s_hlsl, &nk);
    rsx_fp_set_shadow_filter(RSX_FP_SHADOW_PS3);
    rsx_fp_set_shadow_plane_max(RSX_FP_SHADOW_PLANE_MAX_DEFAULT);
    rsx_fp_set_tex_modes(0);
    rsx_fp_set_min_targets(1);
    if (r <= 0 || !strstr(s_hlsl, "rsx_ztex(") || (filter && !strstr(s_hlsl, "rsx_ztexs(rsx_tex"))) {
        printf("[FAIL] decompile (mode %u, filter %u)\n", mode, filter); return 1;
    }
    s_cb_slots = nk ? nk : 1u;
    ID3DBlob* b = compile(s_hlsl, "ps_5_0");
    if (!b) return 1;
    ID3D11Device_CreatePixelShader(s_dev, ID3D10Blob_GetBufferPointer(b), ID3D10Blob_GetBufferSize(b), NULL, out);
    REL(b);
    return *out ? 0 : 1;
}
static int build_ps(u32 mode, ID3D11PixelShader** out) { return build_ps_f(mode, RSX_FP_SHADOW_PS3, -1.0, out); }

/* 2-D: tc0 = v_a + x * v_b + y * v_c over a 256x256 target (x, y in [0, 1] at its edges) */
#define N2 256
static const char s_vs2_src[] =
    "cbuffer V : register(b0) { float4 v_a; float4 v_b; float4 v_c; float4 v_pad; };\n"
    "struct VSOut { float4 position : SV_POSITION; float4 col0 : COLOR0; float4 col1 : COLOR1;\n"
    "  float4 fog : FOG; float4 tc0:TEXCOORD0; float4 tc1:TEXCOORD1; float4 tc2:TEXCOORD2; float4 tc3:TEXCOORD3;\n"
    "  float4 tc4:TEXCOORD4; float4 tc5:TEXCOORD5; float4 tc6:TEXCOORD6; float4 tc7:TEXCOORD7; };\n"
    "VSOut main(uint id : SV_VertexID) { VSOut o = (VSOut)0;\n"
    "  const float x = (id & 1) ? 1.0 : 0.0, y = (id & 2) ? 1.0 : 0.0;\n"
    "  o.position = float4(x * 2 - 1, 1 - y * 2, 0, 1);\n"
    "  o.tc0 = v_a + x * v_b + y * v_c;\n"
    "  return o; }\n";
static ID3D11VertexShader* s_vs2;
static ID3D11Buffer* s_vcb2;
static ID3D11Texture2D *s_rt2[2], *s_st2[2];
static ID3D11RenderTargetView* s_rtv2[2];

static int init_device(IDXGIAdapter* ad)
{
    D3D_FEATURE_LEVEL fl = D3D_FEATURE_LEVEL_11_0;
    if (FAILED(D3D11CreateDevice(ad, ad ? D3D_DRIVER_TYPE_UNKNOWN : D3D_DRIVER_TYPE_WARP, NULL, 0, &fl, 1,
                                 D3D11_SDK_VERSION, &s_dev, NULL, &s_ctx)))
        return 1;
    ID3DBlob* b = compile(s_vs_src, "vs_5_0");
    if (!b) return 1;
    ID3D11Device_CreateVertexShader(s_dev, ID3D10Blob_GetBufferPointer(b), ID3D10Blob_GetBufferSize(b), NULL, &s_vs);
    REL(b);
    if (build_ps(RSX_FP_TEX_DEPTH_PACKED, &s_ps[1]) || build_ps(RSX_FP_TEX_DEPTH, &s_ps[2])) return 1;
    for (int v = 0; v < ZV_N; v++)
        for (u32 m = 1; m <= 2; m++)
            if (build_ps_f(m, s_zv_filter[v], v == ZV_SOFT_NOLIM ? 0.0 : -1.0, &s_pss[v][m])) return 1;
    b = compile(s_vs2_src, "vs_5_0");
    if (!b) return 1;
    ID3D11Device_CreateVertexShader(s_dev, ID3D10Blob_GetBufferPointer(b), ID3D10Blob_GetBufferSize(b), NULL, &s_vs2);
    REL(b);
    for (int t2 = 0; t2 < 2; t2++) {
        D3D11_TEXTURE2D_DESC td = {0}; td.Width = N2; td.Height = N2; td.MipLevels = td.ArraySize = 1;
        td.Format = DXGI_FORMAT_R32G32B32A32_FLOAT; td.SampleDesc.Count = 1; td.Usage = D3D11_USAGE_DEFAULT;
        td.BindFlags = D3D11_BIND_RENDER_TARGET;
        ID3D11Device_CreateTexture2D(s_dev, &td, NULL, &s_rt2[t2]);
        ID3D11Device_CreateRenderTargetView(s_dev, (ID3D11Resource*)s_rt2[t2], NULL, &s_rtv2[t2]);
        td.Usage = D3D11_USAGE_STAGING; td.BindFlags = 0; td.CPUAccessFlags = D3D11_CPU_ACCESS_READ;
        ID3D11Device_CreateTexture2D(s_dev, &td, NULL, &s_st2[t2]);
    }
    { D3D11_BUFFER_DESC bd2 = {0}; bd2.Usage = D3D11_USAGE_DEFAULT; bd2.BindFlags = D3D11_BIND_CONSTANT_BUFFER;
      bd2.ByteWidth = 64; ID3D11Device_CreateBuffer(s_dev, &bd2, NULL, &s_vcb2); }
    if (!s_vs2 || !s_vcb2 || !s_rtv2[0] || !s_rtv2[1]) return 1;
    b = compile(s_ps_cmp_src, "ps_5_0");
    if (!b) return 1;
    ID3D11Device_CreatePixelShader(s_dev, ID3D10Blob_GetBufferPointer(b), ID3D10Blob_GetBufferSize(b), NULL, &s_ps_cmp);
    REL(b);
    for (int t = 0; t < 2; t++) {
        D3D11_TEXTURE2D_DESC td = {0}; td.Width = NS; td.Height = 1; td.MipLevels = td.ArraySize = 1;
        td.Format = DXGI_FORMAT_R32G32B32A32_FLOAT; td.SampleDesc.Count = 1; td.Usage = D3D11_USAGE_DEFAULT;
        td.BindFlags = D3D11_BIND_RENDER_TARGET;
        ID3D11Device_CreateTexture2D(s_dev, &td, NULL, &s_rt[t]);
        ID3D11Device_CreateRenderTargetView(s_dev, (ID3D11Resource*)s_rt[t], NULL, &s_rtv[t]);
        td.Usage = D3D11_USAGE_STAGING; td.BindFlags = 0; td.CPUAccessFlags = D3D11_CPU_ACCESS_READ;
        ID3D11Device_CreateTexture2D(s_dev, &td, NULL, &s_st[t]);
    }
    D3D11_BUFFER_DESC bd = {0}; bd.Usage = D3D11_USAGE_DEFAULT; bd.BindFlags = D3D11_BIND_CONSTANT_BUFFER;
    bd.ByteWidth = 32; ID3D11Device_CreateBuffer(s_dev, &bd, NULL, &s_vcb);
    bd.ByteWidth = 256; ID3D11Device_CreateBuffer(s_dev, &bd, NULL, &s_pcb);
    return s_vs && s_ps_cmp && s_rtv[0] && s_rtv[1] && s_vcb && s_pcb ? 0 : 1;
}

static void free_device(void)
{
    if (s_ctx) ID3D11DeviceContext_ClearState(s_ctx);
    for (int t = 0; t < 2; t++) { REL(s_rtv[t]); REL(s_rt[t]); REL(s_st[t]); }
    for (int i = 0; i < 3; i++) REL(s_ps[i]);
    for (int v = 0; v < ZV_N; v++) for (int i = 0; i < 3; i++) REL(s_pss[v][i]);
    for (int t2 = 0; t2 < 2; t2++) { REL(s_rtv2[t2]); REL(s_rt2[t2]); REL(s_st2[t2]); }
    REL(s_vs2); REL(s_vcb2);
    REL(s_ps_cmp); REL(s_vs); REL(s_vcb); REL(s_pcb); REL(s_ctx); REL(s_dev);
}

/* The depth map as both SRVs: [0] RGBA8 alias (A,R,G = depth 23-16, 15-8,
 * 7-0; B a stencil byte), [1] R32_FLOAT. */
static ID3D11Texture2D* s_tex[2];
static ID3D11ShaderResourceView* s_srv[2];
static void upload_map(void)
{
    for (int i = 0; i < 2; i++) { REL(s_srv[i]); REL(s_tex[i]); }
    u32* a = (u32*)malloc((size_t)MW * MW * 4);
    float* f = (float*)malloc((size_t)MW * MW * 4);
    for (u32 i = 0; i < (u32)MW * MW; i++) {
        const u32 d = s_map[i] & 0xFFFFFFu, st = (i * 2654435761u) >> 24;
        a[i] = ((d >> 8) & 0xFFu) | ((d & 0xFFu) << 8) | (st << 16) | ((d >> 16) << 24);   /* R, G, B, A bytes */
        f[i] = (float)((double)d / 16777215.0);
    }
    D3D11_TEXTURE2D_DESC td = {0}; td.Width = td.Height = MW; td.MipLevels = td.ArraySize = 1;
    td.SampleDesc.Count = 1; td.Usage = D3D11_USAGE_DEFAULT; td.BindFlags = D3D11_BIND_SHADER_RESOURCE;
    D3D11_SUBRESOURCE_DATA sd = {0}; sd.SysMemPitch = MW * 4;
    td.Format = DXGI_FORMAT_R8G8B8A8_UNORM; sd.pSysMem = a;
    ID3D11Device_CreateTexture2D(s_dev, &td, &sd, &s_tex[0]);
    td.Format = DXGI_FORMAT_R32_FLOAT; sd.pSysMem = f;
    ID3D11Device_CreateTexture2D(s_dev, &td, &sd, &s_tex[1]);
    for (int i = 0; i < 2; i++)
        ID3D11Device_CreateShaderResourceView(s_dev, (ID3D11Resource*)s_tex[i], NULL, &s_srv[i]);
    free(a); free(f);
}

/* ---- the reference (double) ------------------------------------------- */
static int s_border;          /* address mode BORDER (else CLAMP_TO_EDGE) */
static u32 s_bdepth;          /* border texel's depth (24-bit) */
static double texel_depth(int x, int y)
{
    if (s_border && (x < 0 || y < 0 || x >= MW || y >= MW)) return (double)s_bdepth / 16777215.0;
    x = x < 0 ? 0 : x >= MW ? MW - 1 : x;
    y = y < 0 ? 0 : y >= MW ? MW - 1 : y;
    return (double)s_map[y * MW + x] / 16777215.0;
}
static double cmp(u32 zf, double d, double r)
{
    switch (zf) {
    case 1: return d < r; case 2: return d == r; case 3: return d <= r; case 4: return d > r;
    case 5: return d != r; case 6: return d >= r; case 7: return 1.0; default: return d;
    }
}
/* A texel within 4e-7 of r compares either way in fp32 (the shader rebuilds
 * the depth with a GPU division): such samples are left out (Stat.ties). */
static int s_tie;
static double tex_cmp(u32 zf, int x, int y, double r)
{
    const double d = texel_depth(x, y);
    if (zf != 7u && fabs(d - r) < 4e-7) s_tie = 1;
    return cmp(zf, d, r);
}
static double ref_pcf(double u, double v, double r, u32 zf, int linear)
{
    r = r < 0 ? 0 : r > 1 ? 1 : r;
    s_tie = 0;
    if (!linear) return tex_cmp(zf, (int)floor(u * MW), (int)floor(v * MW), r);
    const double px = u * MW - 0.5, py = v * MW - 0.5, fx = floor(px), fy = floor(py);
    const double wx = px - fx, wy = py - fy;
    const int ix = (int)fx, iy = (int)fy;
    const double a = tex_cmp(zf, ix, iy, r) * (1 - wx) + tex_cmp(zf, ix + 1, iy, r) * wx;
    const double b = tex_cmp(zf, ix, iy + 1, r) * (1 - wx) + tex_cmp(zf, ix + 1, iy + 1, r) * wx;
    return a * (1 - wy) + b * wy;
}

/* One sweep: tc0 from a to b over 4096 pixels. pcf 0/1/2 (fp_texctl bits
 * 5-6), mode 1/2, or mode 0 = the SampleCmpLevelZero shader. out[i] =
 * result, uvr[i] = the coordinate the shader saw. */
static float s_out[NS * 4], s_uv[NS * 4];
static int run_sweep(const float a[4], const float b[4], u32 mode, u32 zf, int linear, u32 pcf)
{
    const float vcb[8] = { a[0], a[1], a[2], a[3], b[0], b[1], b[2], b[3] };
    ID3D11DeviceContext_UpdateSubresource(s_ctx, (ID3D11Resource*)s_vcb, 0, NULL, vcb, 0, 0);
    u32 cb[64]; memset(cb, 0, sizeof cb);
    cb[(s_cb_slots + 1u) * 4u] = (zf | (linear ? 8u : 0u) | (pcf << 5)) << 8;   /* fp_texctl.x, unit 1 */
    ID3D11DeviceContext_UpdateSubresource(s_ctx, (ID3D11Resource*)s_pcb, 0, NULL, cb, 0, 0);
    D3D11_SAMPLER_DESC sd = {0};
    sd.Filter = linear ? D3D11_FILTER_MIN_MAG_LINEAR_MIP_POINT : D3D11_FILTER_MIN_MAG_MIP_POINT;
    sd.AddressU = sd.AddressV = sd.AddressW = s_border ? D3D11_TEXTURE_ADDRESS_BORDER : D3D11_TEXTURE_ADDRESS_CLAMP;
    sd.MaxLOD = 0; sd.ComparisonFunc = D3D11_COMPARISON_NEVER;
    /* the border texel: for the alias the depth bytes in A, R, G; for R32F its red */
    if (mode == RSX_FP_TEX_DEPTH_PACKED) {
        sd.BorderColor[0] = (float)((s_bdepth >> 8) & 0xFFu) / 255.0f;
        sd.BorderColor[1] = (float)(s_bdepth & 0xFFu) / 255.0f;
        sd.BorderColor[3] = (float)(s_bdepth >> 16) / 255.0f;
    } else sd.BorderColor[0] = (float)((double)s_bdepth / 16777215.0);
    ID3D11SamplerState* smp = NULL; ID3D11Device_CreateSamplerState(s_dev, &sd, &smp);
    D3D11_SAMPLER_DESC cd = sd;
    cd.Filter = D3D11_FILTER_COMPARISON_MIN_MAG_LINEAR_MIP_POINT; cd.ComparisonFunc = D3D11_COMPARISON_LESS;
    cd.BorderColor[0] = (float)((double)s_bdepth / 16777215.0);
    ID3D11SamplerState* csm = NULL; ID3D11Device_CreateSamplerState(s_dev, &cd, &csm);
    ID3D11SamplerState* ss[3] = { smp, smp, csm };
    ID3D11ShaderResourceView* srv[2] = { NULL, s_srv[mode == RSX_FP_TEX_DEPTH_PACKED ? 0 : 1] };
    const float clr[4] = { -7, -7, -7, -7 };
    for (int t = 0; t < 2; t++) ID3D11DeviceContext_ClearRenderTargetView(s_ctx, s_rtv[t], clr);
    D3D11_RASTERIZER_DESC rd = {0}; rd.FillMode = D3D11_FILL_SOLID; rd.CullMode = D3D11_CULL_NONE; rd.DepthClipEnable = TRUE;
    ID3D11RasterizerState* rs = NULL; ID3D11Device_CreateRasterizerState(s_dev, &rd, &rs);
    D3D11_VIEWPORT vp = { 0, 0, NS, 1, 0, 1 };
    ID3D11DeviceContext_OMSetRenderTargets(s_ctx, 2, s_rtv, NULL);
    ID3D11DeviceContext_RSSetViewports(s_ctx, 1, &vp);
    ID3D11DeviceContext_RSSetState(s_ctx, rs);
    ID3D11DeviceContext_IASetPrimitiveTopology(s_ctx, D3D11_PRIMITIVE_TOPOLOGY_TRIANGLESTRIP);
    ID3D11DeviceContext_VSSetShader(s_ctx, s_vs, NULL, 0);
    ID3D11DeviceContext_VSSetConstantBuffers(s_ctx, 0, 1, &s_vcb);
    ID3D11DeviceContext_PSSetShader(s_ctx, s_force_ps ? s_force_ps : mode ? s_ps[mode] : s_ps_cmp, NULL, 0);
    ID3D11DeviceContext_PSSetConstantBuffers(s_ctx, 1, 1, &s_pcb);
    if (!mode) srv[1] = s_srv[1];
    ID3D11DeviceContext_PSSetShaderResources(s_ctx, 0, 2, srv);
    ID3D11DeviceContext_PSSetSamplers(s_ctx, 0, 3, ss);
    ID3D11DeviceContext_Draw(s_ctx, 4, 0);
    int rc = 0;
    for (int t = 0; t < 2; t++) {
        ID3D11DeviceContext_CopyResource(s_ctx, (ID3D11Resource*)s_st[t], (ID3D11Resource*)s_rt[t]);
        D3D11_MAPPED_SUBRESOURCE ms;
        if (FAILED(ID3D11DeviceContext_Map(s_ctx, (ID3D11Resource*)s_st[t], 0, D3D11_MAP_READ, 0, &ms))) { rc = 1; continue; }
        memcpy(t ? s_uv : s_out, ms.pData, sizeof s_out);
        ID3D11DeviceContext_Unmap(s_ctx, (ID3D11Resource*)s_st[t], 0);
    }
    ID3D11DeviceContext_ClearState(s_ctx);
    REL(rs); REL(smp); REL(csm);
    return rc;
}

/* The soft kernels' reference (no receiver plane: r constant): the per-axis
 * weights of rsx_fp_shadow_weights around k = round(p), each texel compared
 * with r. */
static double ref_soft(double u, double v, double r, u32 zf, u32 kernel)
{
    r = r < 0 ? 0 : r > 1 ? 1 : r;
    s_tie = 0;
    const double px = u * MW - 0.5, py = v * MW - 0.5, kx = floor(px + 0.5), ky = floor(py + 0.5);
    double wx[5], wy[5], s = 0.0;
    rsx_fp_shadow_weights(kernel, px - kx, wx);
    rsx_fp_shadow_weights(kernel, py - ky, wy);
    for (int j = 0; j < 5; j++)
        for (int i = 0; i < 5; i++)
            if (wx[i] * wy[j] != 0.0) s += wx[i] * wy[j] * tex_cmp(zf, (int)kx + i - 2, (int)ky + j - 2, r);
    return s;
}

/* One 256x256 draw: tc0 = a + x b + y c (x, y over the target). out2 = t0 (the result), uv2 = t1 (the coordinate). */
static float s_out2[N2 * N2 * 4], s_uv2[N2 * N2 * 4];
static int run_2d(const float a[4], const float b[4], const float c[4], ID3D11PixelShader* ps, u32 mode, u32 zf)
{
    const float vcb[16] = { a[0], a[1], a[2], a[3], b[0], b[1], b[2], b[3], c[0], c[1], c[2], c[3], 0, 0, 0, 0 };
    ID3D11DeviceContext_UpdateSubresource(s_ctx, (ID3D11Resource*)s_vcb2, 0, NULL, vcb, 0, 0);
    u32 cb[64]; memset(cb, 0, sizeof cb);
    cb[(s_cb_slots + 1u) * 4u] = (zf | 8u) << 8;                   /* fp_texctl.x, unit 1: linear, exact */
    ID3D11DeviceContext_UpdateSubresource(s_ctx, (ID3D11Resource*)s_pcb, 0, NULL, cb, 0, 0);
    D3D11_SAMPLER_DESC sd = {0};
    sd.Filter = D3D11_FILTER_MIN_MAG_LINEAR_MIP_POINT;
    sd.AddressU = sd.AddressV = sd.AddressW = D3D11_TEXTURE_ADDRESS_CLAMP;
    sd.MaxLOD = 0; sd.ComparisonFunc = D3D11_COMPARISON_NEVER;
    ID3D11SamplerState* smp = NULL; ID3D11Device_CreateSamplerState(s_dev, &sd, &smp);
    ID3D11SamplerState* ss[2] = { smp, smp };
    ID3D11ShaderResourceView* srv[2] = { NULL, s_srv[mode == RSX_FP_TEX_DEPTH_PACKED ? 0 : 1] };
    const float clr[4] = { -7, -7, -7, -7 };
    for (int k = 0; k < 2; k++) ID3D11DeviceContext_ClearRenderTargetView(s_ctx, s_rtv2[k], clr);
    D3D11_RASTERIZER_DESC rd = {0}; rd.FillMode = D3D11_FILL_SOLID; rd.CullMode = D3D11_CULL_NONE; rd.DepthClipEnable = TRUE;
    ID3D11RasterizerState* rs = NULL; ID3D11Device_CreateRasterizerState(s_dev, &rd, &rs);
    D3D11_VIEWPORT vp = { 0, 0, N2, N2, 0, 1 };
    ID3D11DeviceContext_OMSetRenderTargets(s_ctx, 2, s_rtv2, NULL);
    ID3D11DeviceContext_RSSetViewports(s_ctx, 1, &vp);
    ID3D11DeviceContext_RSSetState(s_ctx, rs);
    ID3D11DeviceContext_IASetPrimitiveTopology(s_ctx, D3D11_PRIMITIVE_TOPOLOGY_TRIANGLESTRIP);
    ID3D11DeviceContext_VSSetShader(s_ctx, s_vs2, NULL, 0);
    ID3D11DeviceContext_VSSetConstantBuffers(s_ctx, 0, 1, &s_vcb2);
    ID3D11DeviceContext_PSSetShader(s_ctx, ps, NULL, 0);
    ID3D11DeviceContext_PSSetConstantBuffers(s_ctx, 1, 1, &s_pcb);
    ID3D11DeviceContext_PSSetShaderResources(s_ctx, 0, 2, srv);
    ID3D11DeviceContext_PSSetSamplers(s_ctx, 0, 2, ss);
    ID3D11DeviceContext_Draw(s_ctx, 4, 0);
    int rc = 0;
    for (int k = 0; k < 2; k++) {
        ID3D11DeviceContext_CopyResource(s_ctx, (ID3D11Resource*)s_st2[k], (ID3D11Resource*)s_rt2[k]);
        D3D11_MAPPED_SUBRESOURCE ms;
        if (FAILED(ID3D11DeviceContext_Map(s_ctx, (ID3D11Resource*)s_st2[k], 0, D3D11_MAP_READ, 0, &ms))) { rc = 1; continue; }
        for (int y = 0; y < N2; y++)
            memcpy((k ? s_uv2 : s_out2) + (size_t)y * N2 * 4, (const char*)ms.pData + (size_t)y * ms.RowPitch, N2 * 16);
        ID3D11DeviceContext_Unmap(s_ctx, (ID3D11Resource*)s_st2[k], 0);
    }
    ID3D11DeviceContext_ClearState(s_ctx);
    REL(rs); REL(smp);
    return rc;
}

typedef struct { double maxerr; long bad, n, ties; } Stat;
static void stat_add(Stat* s, double got, double want)
{
    if (s_tie) { s->ties++; return; }
    const double e = fabs(got - want);
    if (!(e <= s->maxerr)) s->maxerr = e != e ? 9.0 : e;
    if (!(e <= 1.0 / 64)) s->bad++;
    s->n++;
}

/* The three sweep families (x, y, diagonal) x 32 offsets near the map centre,
 * or (edge = 1) across u = 0 and u = 1 / v = 0 and v = 1 for the border. */
static void sweep_coords(int fam, int k, int edge, int rramp, float a[4], float b[4])
{
    const double sh = k * 0.37 + 0.05, W = MW;
    double u0, v0, du, dv;
    if (!edge) {
        const double x0 = W / 2 - 4, y0 = W / 2 - 4;
        if (fam == 0)      { u0 = (x0 + 0.0) / W; v0 = (y0 + 2.3 + sh) / W; du = 4.0 / W; dv = 0; }
        else if (fam == 1) { u0 = (x0 + 3.6 + sh) / W; v0 = (y0 - 2.0) / W; du = 0; dv = 4.0 / W; }
        else               { u0 = (x0 + 1.0) / W; v0 = (y0 - 1.0 + sh) / W; du = 3.0 / W; dv = 3.0 / W; }
    } else {                                   /* 4 texels centred on an edge */
        const double e = (k & 1) ? 1.0 : 0.0, c = (100.0 + sh * 20.0) / W;
        if (fam == 0)      { u0 = e - 2.0 / W; v0 = c; du = 4.0 / W; dv = 0; }
        else if (fam == 1) { u0 = c; v0 = e - 2.0 / W; du = 0; dv = 4.0 / W; }
        else               { u0 = e - 2.0 / W; v0 = e - 2.0 / W; du = 4.0 / W; dv = 4.0 / W; }
    }
    /* tc0 at the left and right EDGES of the target: pixel i's centre is at (i + 0.5) / NS */
    a[0] = (float)u0; a[1] = (float)v0; b[0] = (float)(u0 + du); b[1] = (float)(v0 + dv);
    a[2] = rramp ? 0.0f : 0.5f; b[2] = rramp ? 1.0f : 0.5f;
    a[3] = b[3] = 1.0f;
}

static void check(const char* name, const Stat* s, double tol)
{
    const int ok = s->maxerr <= tol && s->n > 0;
    printf("[%s] %s: max|err| %.6f, %ld of %ld samples > 1/64", ok ? "PASS" : "FAIL", name, s->maxerr, s->bad, s->n);
    if (s->ties) printf(" (%ld near-tie samples left out)", s->ties);
    printf("\n");
    s_checks++; s_fails += !ok;
}

static void make_map(int random24)
{
    for (u32 y = 0; y < MW; y++)
        for (u32 x = 0; x < MW; x++) {
            const u32 h = ((x * 73856093u) ^ (y * 19349663u)) * 2654435761u;
            s_map[y * MW + x] = random24 ? (h >> 8) & 0xFFFFFFu : ((h >> 31) ? 0xC00000u : 0x400000u);
        }
}

static void check_soft(const char* name, int ok, const char* detail)
{
    printf("[SOFT] [%s] %s%s%s\n", ok ? "PASS" : "FAIL", name, detail && *detail ? ": " : "", detail ? detail : "");
    s_checks++; s_fails += !ok;
}

/* The receiver-plane test map: depth = z0 + gx * x + gy * y (texel indices) + bias, an occluder square
 * [o0, o1)^2 nearer by 0.05 when occ. */
static void make_plane_map(double z0, double gx, double gy, double bias, int occ, int o0, int o1)
{
    for (int y = 0; y < MW; y++)
        for (int x = 0; x < MW; x++) {
            double d = z0 + gx * x + gy * y + bias;
            if (occ && x >= o0 && x < o1 && y >= o0 && y < o1) d -= 0.05;
            d = d < 0 ? 0 : d > 1 ? 1 : d;
            s_map[y * MW + x] = (u32)floor(d * 16777215.0 + 0.5);
        }
}

/* The soft kernels on this device (the [SOFT] lines; see the header). */
static int run_soft(void)
{
    char nm[200], det[200];
    /* kernel: sweeps against ref_soft, r constant (no plane); NEAREST and ramped r keep the PS3 kernel */
    for (int map = 0; map < 2; map++) {
        make_map(map);
        upload_map();
        for (int v = 0; v < ZV_N; v++) {
            if (v == ZV_POISSON) continue;                         /* noise: not a deterministic reference */
            const u32 kern = s_zv_filter[v] & RSX_FP_SHADOW_KERNEL;
            for (u32 mode = 1; mode <= 2; mode++)
            for (int border = 0; border < 2; border++) {
                if (v >= ZV_SOFT_NP && (mode == 2 || border)) continue;   /* the variants: one case each */
                s_border = border; s_bdepth = border ? 0xFFFFFFu : 0u;
                Stat se = {0}, sn = {0}, sr = {0};
                for (u32 zf = 1u; zf <= 7u; zf++) {
                    if (v >= ZV_SOFT_NP && zf != 4u) continue;
                    for (int f = 0; f < 3; f++)
                        for (int k = 0; k < 32; k += (v >= ZV_SOFT_NP ? 4 : 1)) {
                            float a[4], b[4];
                            sweep_coords(f, k, border, 0, a, b);
                            s_force_ps = s_pss[v][mode];
                            if (run_sweep(a, b, mode, zf, 1, 0)) { s_force_ps = NULL; return 1; }
                            for (int i = 0; i < NS; i++)
                                stat_add(&se, s_out[i * 4], ref_soft(s_uv[i * 4], s_uv[i * 4 + 1], s_uv[i * 4 + 2], zf, kern));
                            if (zf == 4u && f == 0) {                /* NEAREST: the PS3 kernel's texel */
                                if (run_sweep(a, b, mode, zf, 0, 0)) { s_force_ps = NULL; return 1; }
                                for (int i = 0; i < NS; i++)
                                    stat_add(&sn, s_out[i * 4], ref_pcf(s_uv[i * 4], s_uv[i * 4 + 1], s_uv[i * 4 + 2], zf, 0));
                            }
                            if (zf == 4u && map == 1) {              /* r ramps, 1-pixel-high target: no 2-D plane */
                                sweep_coords(f, k, border, 1, a, b);
                                if (run_sweep(a, b, mode, zf, 1, 0)) { s_force_ps = NULL; return 1; }
                                const int noplane = !ZV_PLANE(v);
                                for (int i = 0; i < NS; i++) {
                                    const double u = s_uv[i * 4], vv = s_uv[i * 4 + 1], r = s_uv[i * 4 + 2];
                                    stat_add(&sr, s_out[i * 4], noplane ? ref_soft(u, vv, r, zf, kern) : ref_pcf(u, vv, r, zf, 1));
                                }
                            }
                            s_force_ps = NULL;
                        }
                }
                snprintf(nm, sizeof nm, "kernel %s, %s map, mode %u, %s, zfunc %s", s_zv_name[v],
                         map ? "random-24" : "two-level", mode, border ? "BORDER (edges)" : "CLAMP",
                         v >= ZV_SOFT_NP ? "4" : "1-7");
                snprintf(det, sizeof det, "max|err| %.6f, %ld of %ld > 1/64 (%ld ties left out)", se.maxerr, se.bad, se.n, se.ties);
                check_soft(nm, se.n > 0 && se.maxerr <= 1.0 / 64, det);
                if (sn.n) {
                    snprintf(det, sizeof det, "max|err| %.6f against the PS3 nearest texel", sn.maxerr);
                    snprintf(nm, sizeof nm, "  nearest keeps the PS3 kernel (%s, mode %u)", s_zv_name[v], mode);
                    check_soft(nm, sn.maxerr <= 1.0 / 64, det);
                }
                if (sr.n) {
                    snprintf(det, sizeof det, "max|err| %.6f against %s", sr.maxerr,
                             !ZV_PLANE(v) ? "the soft kernel at the pixel's r" : "the PS3 2x2");
                    snprintf(nm, sizeof nm, "  r ramping on a 1-pixel-high sweep (degenerate plane) (%s, mode %u)",
                             s_zv_name[v], mode);
                    check_soft(nm, sr.maxerr <= 1.0 / 64, det);
                }
            }
        }
    }
    s_border = 0; s_bdepth = 0;
    /* sum: all lit (texel 0.75 > r 0.5, GREATER) = 1, all shadowed = 0 */
    for (int lit = 1; lit >= 0; lit--) {
        for (int i = 0; i < MW * MW; i++) s_map[i] = lit ? 0xC00000u : 0x400000u;
        upload_map();
        for (int v = 0; v < ZV_N; v++)
            for (u32 mode = 1; mode <= 2; mode++) {
                double worst = 0.0;
                for (int f = 0; f < 3; f++)
                    for (int k = 0; k < 32; k += 8) {
                        float a[4], b[4];
                        sweep_coords(f, k, 0, 0, a, b);
                        s_force_ps = s_pss[v][mode];
                        if (run_sweep(a, b, mode, 4, 1, 0)) { s_force_ps = NULL; return 1; }
                        s_force_ps = NULL;
                        for (int i = 0; i < NS; i++) {
                            const double e = fabs(s_out[i * 4] - (lit ? 1.0 : 0.0));
                            if (!(e <= worst)) worst = e != e ? 9.0 : e;
                        }
                    }
                snprintf(nm, sizeof nm, "sum: all %s, %s, mode %u", lit ? "lit -> 1" : "shadowed -> 0", s_zv_name[v], mode);
                snprintf(det, sizeof det, "max|err| %.2e", worst);
                check_soft(nm, worst <= 1e-5, det);
            }
    }
    /* edge: texels x < 512 at 0.25 (shadowed: GREATER fails), x >= 512 at 0.75 (lit); sweep x over 504..520 */
    for (int y = 0; y < MW; y++) for (int x = 0; x < MW; x++) s_map[y * MW + x] = x < 512 ? 0x400000u : 0xC00000u;
    upload_map();
    for (int v = -1; v <= ZV_SOFTER; v++) {
        float a[4] = { 504.0f / MW, 300.3f / MW, 0.5f, 1.0f }, b[4] = { 520.0f / MW, 300.3f / MW, 0.5f, 1.0f };
        s_force_ps = v < 0 ? NULL : s_pss[v][1];
        if (run_sweep(a, b, 1, 4, 1, 0)) { s_force_ps = NULL; return 1; }
        s_force_ps = NULL;
        int mono = 1; double lo = 1e9, hi = -1e9;
        for (int i = 0; i < NS; i++) {
            if (i && s_out[i * 4] < s_out[(i - 1) * 4] - 1e-6f) mono = 0;
            const double px = s_uv[i * 4] * MW - 0.5;
            if (s_out[i * 4] > 1e-6f && px < lo) lo = px;
            if (s_out[i * 4] < 1.0f - 1e-6f && px > hi) hi = px;
        }
        const double want = v < 0 ? 1.0 : v == ZV_SOFT ? 2.0 : 4.0;
        snprintf(nm, sizeof nm, "edge: %s monotone, ramp over %.0f texel(s)", v < 0 ? "ps3" : s_zv_name[v], want);
        snprintf(det, sizeof det, "monotone %d, ramp %.4f texels (texel %.3f .. %.3f)", mono, hi - lo, lo, hi);
        check_soft(nm, mono && fabs((hi - lo) - want) < 0.02, det);
    }
    /* plane: a sloped receiver over its own depth, biased for the PS3's 2x2 (one texel of slope) */
    static const struct { double gx, gy, mag; int rot; const char* what; } pc[] = {
        { 2.0e-4, 1.0e-4, 6.4, 0, "slope 3e-4 / texel, 6.4 px per texel (a close-up)" },
        { -1.5e-4, 2.5e-4, 1.0, 1, "slope 4e-4 / texel, 1 px per texel, rotated 30 deg" },
        { 1.2e-3, 0.0, 3.0, 0, "slope 1.2e-3 / texel (steeper than the plane limit), 3 px per texel" },
    };
    for (size_t c = 0; c < sizeof pc / sizeof pc[0]; c++) {
        const double gx = pc[c].gx, gy = pc[c].gy, z0 = 0.5 - 512.0 * (gx + gy);   /* 0.5 at texel (512, 512) */
        const double bias = 1.05 * (fabs(gx) + fabs(gy)) + 3.0 / 16777215.0;
        for (int occ = 0; occ < 2; occ++) {
            make_plane_map(z0, gx, gy, bias, occ, 500, 524);
            upload_map();
            /* the quad: N2 px over N2 / mag texels around texel (512, 512) */
            const double span = N2 / pc[c].mag / MW, ang = pc[c].rot ? 0.5235987756 : 0.0;
            const double cx = 512.0 / MW - span / 2 * (cos(ang) - sin(ang)), cy = 512.0 / MW - span / 2 * (sin(ang) + cos(ang));
            const double bxu = span * cos(ang), bxv = span * sin(ang), byu = -span * sin(ang), byv = span * cos(ang);
            /* r at a uv: the plane through the texel centres, uv * MW - 0.5 */
            #define RPL(u, v) (z0 + gx * ((u) * MW - 0.5) + gy * ((v) * MW - 0.5))
            const float a[4] = { (float)cx, (float)cy, (float)RPL(cx, cy), 1.0f };
            const float bb[4] = { (float)bxu, (float)bxv, (float)(gx * bxu * MW + gy * bxv * MW), 0.0f };
            const float cc[4] = { (float)byu, (float)byv, (float)(gx * byu * MW + gy * byv * MW), 0.0f };
            #undef RPL
            for (int v = -1; v < ZV_N; v++) {
                if (v == ZV_SOFT_NOLIM && c != 2) continue;
                ID3D11PixelShader* ps = v < 0 ? s_ps[1] : s_pss[v][1];
                if (run_2d(a, bb, cc, ps, 1, 4)) return 1;
                long dark = 0, n = 0, in_n = 0, in_lit = 0; double minv = 9.0;
                for (int i = 0; i < N2 * N2; i++) {
                    const double px = s_uv2[i * 4] * MW - 0.5, py = s_uv2[i * 4 + 1] * MW - 0.5;
                    const int inside = px > 500 + 3 && px < 523 - 3 && py > 500 + 3 && py < 523 - 3;
                    const int outside = px < 500 - 4 || px > 523 + 4 || py < 500 - 4 || py > 523 + 4;
                    if (occ && inside) { in_n++; if (s_out2[i * 4] > 1.0f / 64) in_lit++; }
                    if (occ && !outside) continue;
                    n++;
                    if (s_out2[i * 4] < 1.0f - 1.0f / 255) dark++;
                    if (s_out2[i * 4] < minv) minv = s_out2[i * 4];
                }
                const int noplane = v >= 0 && !ZV_PLANE(v);
                snprintf(nm, sizeof nm, "plane: %s, %s%s", v < 0 ? "ps3" : s_zv_name[v], pc[c].what,
                         occ ? ", with an occluder square" : "");
                snprintf(det, sizeof det, "%ld of %ld receiver pixels darker than 1 - 1/255 (min %.4f)%s", dark, n, minv,
                         noplane ? " -- no receiver plane: the acne a wider reach brings on a minimal PS3 bias (not judged)" : "");
                if (noplane) { printf("[SOFT] [INFO] %s: %s\n", nm, det); }
                else check_soft(nm, n > 0 && dark == 0, det);
                if (occ) {
                    snprintf(det, sizeof det, "%ld of %ld pixels inside it lit", in_lit, in_n);
                    snprintf(nm, sizeof nm, "  the occluder still shadows (%s, %s)", v < 0 ? "ps3" : s_zv_name[v], pc[c].what);
                    check_soft(nm, in_n > 0 && in_lit == 0, det);
                }
            }
        }
    }
    return 0;
}

static int run_device(IDXGIAdapter* hwad)
{
    if (init_device(hwad)) {
        free_device();
        printf("[FAIL] no %s\n", hwad ? "D3D11 device on a hardware adapter" : "WARP device"); s_fails++; return 1;
    }
    { IDXGIDevice* xd = NULL; IDXGIAdapter* ad = NULL; DXGI_ADAPTER_DESC desc;
      if (SUCCEEDED(ID3D11Device_QueryInterface(s_dev, &IID_IDXGIDevice, (void**)&xd)) &&
          SUCCEEDED(IDXGIDevice_GetAdapter(xd, &ad)) && SUCCEEDED(IDXGIAdapter_GetDesc(ad, &desc)))
          printf("== device: %s (%ls)\n", hwad ? "hardware" : "WARP", desc.Description);
      REL(ad); REL(xd); }
    char nm[160];
    for (int map = 0; map < 2; map++) {
        make_map(map);
        upload_map();
        for (u32 mode = 1; mode <= 2; mode++)
        for (int border = 0; border < 2; border++) {
            s_border = border; s_bdepth = border ? 0xFFFFFFu : 0u;
            /* centre sweeps for the map test; edge sweeps for the address mode */
            const int edge = border;
            const u32 zmax = (map || border) ? 4u : 7u;     /* + 6 and 7 always */
            for (u32 zf = 1u; zf <= 7u; zf++) {
                if (zf > zmax && zf != 6u && zf != 7u) continue;
                for (int linear = 1; linear >= 0; linear--) {
                    Stat se = {0}, sg = {0}; long dbad = 0, dn = 0;
                    for (int f = 0; f < 3; f++)
                        for (int k = 0; k < 32; k++) {
                            float a[4], b[4];
                            sweep_coords(f, k, edge, map, a, b);
                            static float ex[NS], ga[NS];
                            if (run_sweep(a, b, mode, zf, linear, 0)) { s_fails++; return 1; }
                            for (int i = 0; i < NS; i++) {
                                ex[i] = s_out[i * 4];
                                stat_add(&se, ex[i], ref_pcf(s_uv[i * 4], s_uv[i * 4 + 1], s_uv[i * 4 + 2], zf, linear));
                            }
                            if (run_sweep(a, b, mode, zf, linear, 1)) { s_fails++; return 1; }
                            for (int i = 0; i < NS; i++) {
                                ga[i] = s_out[i * 4];
                                stat_add(&sg, ga[i], ref_pcf(s_uv[i * 4], s_uv[i * 4 + 1], s_uv[i * 4 + 2], zf, linear));
                            }
                            if (run_sweep(a, b, mode, zf, linear, 2)) { s_fails++; return 1; }
                            for (int i = 0; i < NS; i++) {
                                const float want = fabsf(ex[i] - ga[i]) > 1.0f / 64.0f ? 1.0f : 0.0f;
                                dbad += s_out[i * 4] != want; dn++;
                            }
                        }
                    snprintf(nm, sizeof nm, "%s map, mode %u, %s, zfunc %u, %s: exact", map ? "random-24" : "two-level",
                             mode, border ? "BORDER (edges)" : "CLAMP", zf, linear ? "linear" : "nearest");
                    check(nm, &se, 1.0 / 64);
                    printf("[INFO]   gather (pre-2026-10-20): max|err| %.6f, %ld of %ld samples > 1/64%s\n",
                           sg.maxerr, sg.bad, sg.n, sg.bad ? "  <- the seam band" : "");
                    { const int ok = dbad == 0;
                      printf("[%s]   diff marks exactly the samples where gather and exact differ (%ld of %ld wrong)\n",
                             ok ? "PASS" : "FAIL", dbad, dn);
                      s_checks++; s_fails += !ok; }
                }
            }
        }
        /* The GPU's own comparison filter, GREATER (texel > r = D3D LESS), CLAMP. */
        if (!map) {
            s_border = 0; s_bdepth = 0;
            Stat sh = {0};
            for (int f = 0; f < 3; f++)
                for (int k = 0; k < 32; k++) {
                    float a[4], b[4];
                    sweep_coords(f, k, 0, 0, a, b);
                    if (run_sweep(a, b, 0, 4, 1, 0)) { s_fails++; return 1; }
                    for (int i = 0; i < NS; i++)
                        stat_add(&sh, s_out[i * 4], ref_pcf(s_uv[i * 4], s_uv[i * 4 + 1], s_uv[i * 4 + 2], 4, 1));
                }
            printf("[INFO] SampleCmpLevelZero (the GPU's comparison filter, zfunc 4, CLAMP): max|err| %.6f,"
                   " %ld of %ld > 1/64\n", sh.maxerr, sh.bad, sh.n);
        }
    }
    if (run_soft()) { s_fails++; printf("[FAIL] soft-kernel draws\n"); }
    free_device();
    for (int i = 0; i < 2; i++) { REL(s_srv[i]); REL(s_tex[i]); }
    return 0;
}

int main(int argc, char** argv)
{
    HMODULE m = LoadLibraryA("d3dcompiler_47.dll");
    s_compile = m ? (PFN_Compile)GetProcAddress(m, "D3DCompile") : NULL;
    if (!s_compile) { printf("no d3dcompiler_47.dll\n"); return 2; }
    s_map = (u32*)malloc((size_t)MW * MW * 4);
    const char* which = argc > 1 ? argv[1] : "both";
    if (strcmp(which, "hw")) run_device(NULL);
    if (strcmp(which, "warp")) {                    /* every hardware adapter */
        IDXGIFactory1* fac = NULL; int nhw = 0;
        if (SUCCEEDED(CreateDXGIFactory1(&IID_IDXGIFactory1, (void**)&fac))) {
            IDXGIAdapter1* ad = NULL;
            for (UINT i = 0; IDXGIFactory1_EnumAdapters1(fac, i, &ad) != DXGI_ERROR_NOT_FOUND; i++) {
                DXGI_ADAPTER_DESC1 d; IDXGIAdapter1_GetDesc1(ad, &d);
                if (!(d.Flags & DXGI_ADAPTER_FLAG_SOFTWARE)) { run_device((IDXGIAdapter*)ad); nhw++; }
                REL(ad);
            }
            REL(fac);
        }
        if (!nhw) printf("[SKIP] no hardware adapter\n");
    }
    printf("Results: %d checks, %d failed\n", s_checks, s_fails);
    return s_fails ? 1 : 0;
}
