/*
 * rsx_uwp_fps_hud.h -- Lightweight D3D12 backbuffer FPS HUD for PS3RECOMP_UWP.
 *
 * Self-contained: no HWND, GDI, DirectComposition, or descriptor heap changes.
 * Draws a translucent pill and crisp 5x7 bitmap-font "FPS XX.X" in the top-left
 * corner right before Present, controlled by UWP_SHOW_FPS (default 1).
 */
#ifndef RSX_UWP_FPS_HUD_H
#define RSX_UWP_FPS_HUD_H

#ifdef PS3RECOMP_UWP

typedef struct {
    float x, y;
    float r, g, b, a;
} uwp_hud_vert;

#define UWP_HUD_MAX_QUADS 1024
#define UWP_HUD_MAX_VERTS (UWP_HUD_MAX_QUADS * 6)

static struct {
    int inited;        /* 0 = uninit, 1 = ready, -1 = failed */
    int enabled;       /* -1 = unknown, 0 = off, 1 = on */
    ID3D12RootSignature* rs;
    ID3D12PipelineState* pso;
    ID3D12Resource* vb;
    uwp_hud_vert* vb_ptr;
    LARGE_INTEGER freq;
    LARGE_INTEGER last_t;
    unsigned frames;
    double fps;
} s_uwp_hud = { 0, -1 };

static int uwp_hud_enabled(void)
{
    if (s_uwp_hud.enabled < 0) {
        const char* e = getenv("UWP_SHOW_FPS");
        s_uwp_hud.enabled = (e && e[0] == '0' && e[1] == '\0') ? 0 : 1;
    }
    return s_uwp_hud.enabled;
}

static void uwp_hud_note_present(void)
{
    if (!s_uwp_hud.freq.QuadPart) {
        QueryPerformanceFrequency(&s_uwp_hud.freq);
        QueryPerformanceCounter(&s_uwp_hud.last_t);
        s_uwp_hud.frames = 0;
        return;
    }
    s_uwp_hud.frames++;
    LARGE_INTEGER now;
    QueryPerformanceCounter(&now);
    const double dt = (double)(now.QuadPart - s_uwp_hud.last_t.QuadPart) / (double)s_uwp_hud.freq.QuadPart;
    if (dt >= 0.5) {
        s_uwp_hud.fps = (double)s_uwp_hud.frames / dt;
        s_uwp_hud.frames = 0;
        s_uwp_hud.last_t = now;
    }
}

static void uwp_hud_shutdown(void)
{
    if (s_uwp_hud.vb) {
        s_uwp_hud.vb->lpVtbl->Unmap(s_uwp_hud.vb, 0, NULL);
        s_uwp_hud.vb->lpVtbl->Release(s_uwp_hud.vb);
        s_uwp_hud.vb = NULL;
        s_uwp_hud.vb_ptr = NULL;
    }
    if (s_uwp_hud.pso) { s_uwp_hud.pso->lpVtbl->Release(s_uwp_hud.pso); s_uwp_hud.pso = NULL; }
    if (s_uwp_hud.rs)  { s_uwp_hud.rs->lpVtbl->Release(s_uwp_hud.rs);   s_uwp_hud.rs = NULL; }
    s_uwp_hud.inited = 0;
}

static int uwp_hud_init(ID3D12Device* dev)
{
    if (s_uwp_hud.inited != 0) return s_uwp_hud.inited == 1;
    s_uwp_hud.inited = -1;
    if (!dev) return 0;

    static const char kHlsl[] =
        "struct VSIn  { float2 pos : POSITION; float4 col : COLOR; };\n"
        "struct VSOut { float4 pos : SV_POSITION; float4 col : COLOR; };\n"
        "VSOut vs_main(VSIn v) { VSOut o; o.pos = float4(v.pos, 0.0, 1.0); o.col = v.col; return o; }\n"
        "float4 ps_main(VSOut i) : SV_TARGET { return i.col; }\n";

    ID3DBlob *vs = NULL, *ps = NULL, *rs_blob = NULL, *err = NULL;
    D3D12_ROOT_SIGNATURE_DESC rsd;
    memset(&rsd, 0, sizeof rsd);
    rsd.Flags = D3D12_ROOT_SIGNATURE_FLAG_ALLOW_INPUT_ASSEMBLER_INPUT_LAYOUT;
    if (FAILED(D3D12SerializeRootSignature(&rsd, D3D_ROOT_SIGNATURE_VERSION_1, &rs_blob, &err))) goto fail;
    if (FAILED(dev->lpVtbl->CreateRootSignature(dev, 0,
            rs_blob->lpVtbl->GetBufferPointer(rs_blob),
            rs_blob->lpVtbl->GetBufferSize(rs_blob),
            &IID_ID3D12RootSignature, (void**)&s_uwp_hud.rs))) goto fail;
    if (FAILED(D3DCompile(kHlsl, sizeof(kHlsl) - 1, "uwp_hud", NULL, NULL, "vs_main", "vs_5_0", 0, 0, &vs, &err))) goto fail;
    if (FAILED(D3DCompile(kHlsl, sizeof(kHlsl) - 1, "uwp_hud", NULL, NULL, "ps_main", "ps_5_0", 0, 0, &ps, &err))) goto fail;

    D3D12_INPUT_ELEMENT_DESC elems[2] = {
        { "POSITION", 0, DXGI_FORMAT_R32G32_FLOAT,       0, 0, D3D12_INPUT_CLASSIFICATION_PER_VERTEX_DATA, 0 },
        { "COLOR",    0, DXGI_FORMAT_R32G32B32A32_FLOAT, 0, 8, D3D12_INPUT_CLASSIFICATION_PER_VERTEX_DATA, 0 },
    };
    D3D12_GRAPHICS_PIPELINE_STATE_DESC pd;
    memset(&pd, 0, sizeof pd);
    pd.pRootSignature = s_uwp_hud.rs;
    pd.VS.pShaderBytecode = vs->lpVtbl->GetBufferPointer(vs);
    pd.VS.BytecodeLength  = vs->lpVtbl->GetBufferSize(vs);
    pd.PS.pShaderBytecode = ps->lpVtbl->GetBufferPointer(ps);
    pd.PS.BytecodeLength  = ps->lpVtbl->GetBufferSize(ps);
    pd.InputLayout.pInputElementDescs = elems;
    pd.InputLayout.NumElements = 2;
    pd.PrimitiveTopologyType = D3D12_PRIMITIVE_TOPOLOGY_TYPE_TRIANGLE;
    pd.NumRenderTargets = 1;
    pd.RTVFormats[0] = DXGI_FORMAT_R8G8B8A8_UNORM;
    pd.SampleDesc.Count = 1;
    pd.SampleMask = UINT_MAX;
    pd.RasterizerState.FillMode = D3D12_FILL_MODE_SOLID;
    pd.RasterizerState.CullMode = D3D12_CULL_MODE_NONE;
    pd.BlendState.RenderTarget[0].BlendEnable = TRUE;
    pd.BlendState.RenderTarget[0].SrcBlend = D3D12_BLEND_SRC_ALPHA;
    pd.BlendState.RenderTarget[0].DestBlend = D3D12_BLEND_INV_SRC_ALPHA;
    pd.BlendState.RenderTarget[0].BlendOp = D3D12_BLEND_OP_ADD;
    pd.BlendState.RenderTarget[0].SrcBlendAlpha = D3D12_BLEND_ONE;
    pd.BlendState.RenderTarget[0].DestBlendAlpha = D3D12_BLEND_INV_SRC_ALPHA;
    pd.BlendState.RenderTarget[0].BlendOpAlpha = D3D12_BLEND_OP_ADD;
    pd.BlendState.RenderTarget[0].RenderTargetWriteMask = D3D12_COLOR_WRITE_ENABLE_ALL;
    if (FAILED(dev->lpVtbl->CreateGraphicsPipelineState(dev, &pd, &IID_ID3D12PipelineState, (void**)&s_uwp_hud.pso))) goto fail;

    D3D12_HEAP_PROPERTIES hp;
    memset(&hp, 0, sizeof hp);
    hp.Type = D3D12_HEAP_TYPE_UPLOAD;
    D3D12_RESOURCE_DESC rd;
    memset(&rd, 0, sizeof rd);
    rd.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER;
    rd.Width = UWP_HUD_MAX_VERTS * sizeof(uwp_hud_vert);
    rd.Height = 1; rd.DepthOrArraySize = 1; rd.MipLevels = 1;
    rd.SampleDesc.Count = 1; rd.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
    if (FAILED(dev->lpVtbl->CreateCommittedResource(dev, &hp, D3D12_HEAP_FLAG_NONE, &rd,
            D3D12_RESOURCE_STATE_GENERIC_READ, NULL, &IID_ID3D12Resource, (void**)&s_uwp_hud.vb))) goto fail;
    D3D12_RANGE rr = { 0, 0 };
    if (FAILED(s_uwp_hud.vb->lpVtbl->Map(s_uwp_hud.vb, 0, &rr, (void**)&s_uwp_hud.vb_ptr))) goto fail;

    s_uwp_hud.inited = 1;
fail:
    if (vs) vs->lpVtbl->Release(vs);
    if (ps) ps->lpVtbl->Release(ps);
    if (rs_blob) rs_blob->lpVtbl->Release(rs_blob);
    if (err) err->lpVtbl->Release(err);
    return s_uwp_hud.inited == 1;
}

static void uwp_hud_push_rect(uwp_hud_vert* dst, unsigned* nv,
                              float x0, float y0, float x1, float y1,
                              float inv_w, float inv_h,
                              float r, float g, float b, float a)
{
    if (*nv + 6 > UWP_HUD_MAX_VERTS) return;
    const float nx0 = x0 * inv_w * 2.0f - 1.0f;
    const float nx1 = x1 * inv_w * 2.0f - 1.0f;
    const float ny0 = 1.0f - y0 * inv_h * 2.0f;
    const float ny1 = 1.0f - y1 * inv_h * 2.0f;
    uwp_hud_vert* v = dst + *nv;
    v[0] = (uwp_hud_vert){ nx0, ny0, r, g, b, a };
    v[1] = (uwp_hud_vert){ nx1, ny0, r, g, b, a };
    v[2] = (uwp_hud_vert){ nx1, ny1, r, g, b, a };
    v[3] = (uwp_hud_vert){ nx0, ny0, r, g, b, a };
    v[4] = (uwp_hud_vert){ nx1, ny1, r, g, b, a };
    v[5] = (uwp_hud_vert){ nx0, ny1, r, g, b, a };
    *nv += 6;
}

static const unsigned char* uwp_hud_glyph(char ch)
{
    /* 5x7 bitmap glyphs (5 bits wide per row, MSB = left pixel). */
    static const unsigned char g0[7] = { 0x0E,0x11,0x13,0x15,0x19,0x11,0x0E };
    static const unsigned char g1[7] = { 0x04,0x0C,0x04,0x04,0x04,0x04,0x0E };
    static const unsigned char g2[7] = { 0x0E,0x11,0x01,0x02,0x04,0x08,0x1F };
    static const unsigned char g3[7] = { 0x1E,0x01,0x01,0x0E,0x01,0x01,0x1E };
    static const unsigned char g4[7] = { 0x02,0x06,0x0A,0x12,0x1F,0x02,0x02 };
    static const unsigned char g5[7] = { 0x1F,0x10,0x1E,0x01,0x01,0x11,0x0E };
    static const unsigned char g6[7] = { 0x06,0x08,0x10,0x1E,0x11,0x11,0x0E };
    static const unsigned char g7[7] = { 0x1F,0x01,0x02,0x04,0x08,0x08,0x08 };
    static const unsigned char g8[7] = { 0x0E,0x11,0x11,0x0E,0x11,0x11,0x0E };
    static const unsigned char g9[7] = { 0x0E,0x11,0x11,0x0F,0x01,0x02,0x0C };
    static const unsigned char gF[7] = { 0x1F,0x10,0x10,0x1E,0x10,0x10,0x10 };
    static const unsigned char gP[7] = { 0x1E,0x11,0x11,0x1E,0x10,0x10,0x10 };
    static const unsigned char gS[7] = { 0x0F,0x10,0x10,0x0E,0x01,0x01,0x1E };
    static const unsigned char gDot[7] = { 0x00,0x00,0x00,0x00,0x00,0x0C,0x0C };
    static const unsigned char gSp[7]  = { 0,0,0,0,0,0,0 };
    switch (ch) {
        case '0': return g0; case '1': return g1; case '2': return g2;
        case '3': return g3; case '4': return g4; case '5': return g5;
        case '6': return g6; case '7': return g7; case '8': return g8;
        case '9': return g9; case 'F': return gF; case 'P': return gP;
        case 'S': return gS; case '.': return gDot;
        default:  return gSp;
    }
}

static void uwp_hud_draw(ID3D12Device* dev, ID3D12GraphicsCommandList* cl,
                         D3D12_CPU_DESCRIPTOR_HANDLE rtv, unsigned w, unsigned h)
{
    if (!uwp_hud_enabled() || !cl || !w || !h) return;
    if (!uwp_hud_init(dev)) return;

    char text[32];
    snprintf(text, sizeof text, "FPS %.1f", s_uwp_hud.fps);
    const size_t len = strlen(text);
    const float scale = (h >= 1440) ? 3.0f : 2.0f;
    const float pad_x = 8.0f * scale * 0.5f;
    const float pad_y = 6.0f * scale * 0.5f;
    const float x0 = 16.0f, y0 = 14.0f;
    const float box_w = (float)len * 6.0f * scale + pad_x * 2.0f;
    const float box_h = 7.0f * scale + pad_y * 2.0f;
    const float inv_w = 1.0f / (float)w;
    const float inv_h = 1.0f / (float)h;

    unsigned nv = 0;
    uwp_hud_push_rect(s_uwp_hud.vb_ptr, &nv, x0, y0, x0 + box_w, y0 + box_h,
                      inv_w, inv_h, 0.05f, 0.07f, 0.10f, 0.72f);

    const float cr = (s_uwp_hud.fps >= 50.0) ? 0.45f : (s_uwp_hud.fps >= 28.0) ? 0.98f : 1.00f;
    const float cg = (s_uwp_hud.fps >= 50.0) ? 0.95f : (s_uwp_hud.fps >= 28.0) ? 0.85f : 0.42f;
    const float cb = (s_uwp_hud.fps >= 50.0) ? 0.55f : (s_uwp_hud.fps >= 28.0) ? 0.30f : 0.38f;
    for (size_t i = 0; i < len; ++i) {
        const unsigned char* bm = uwp_hud_glyph(text[i]);
        const float gx = x0 + pad_x + (float)i * 6.0f * scale;
        const float gy = y0 + pad_y;
        for (int row = 0; row < 7; ++row) {
            const unsigned char bits = bm[row];
            for (int col = 0; col < 5; ++col) {
                if (bits & (1u << (4 - col))) {
                    const float px = gx + (float)col * scale;
                    const float py = gy + (float)row * scale;
                    uwp_hud_push_rect(s_uwp_hud.vb_ptr, &nv, px, py, px + scale, py + scale,
                                      inv_w, inv_h, cr, cg, cb, 1.0f);
                }
            }
        }
    }

    D3D12_VIEWPORT vp = { 0.0f, 0.0f, (float)w, (float)h, 0.0f, 1.0f };
    D3D12_RECT sc = { 0, 0, (LONG)w, (LONG)h };
    cl->lpVtbl->OMSetRenderTargets(cl, 1, &rtv, FALSE, NULL);
    cl->lpVtbl->RSSetViewports(cl, 1, &vp);
    cl->lpVtbl->RSSetScissorRects(cl, 1, &sc);
    cl->lpVtbl->SetGraphicsRootSignature(cl, s_uwp_hud.rs);
    cl->lpVtbl->SetPipelineState(cl, s_uwp_hud.pso);
    cl->lpVtbl->IASetPrimitiveTopology(cl, D3D_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
    D3D12_VERTEX_BUFFER_VIEW vbv;
    vbv.BufferLocation = s_uwp_hud.vb->lpVtbl->GetGPUVirtualAddress(s_uwp_hud.vb);
    vbv.SizeInBytes = nv * (UINT)sizeof(uwp_hud_vert);
    vbv.StrideInBytes = (UINT)sizeof(uwp_hud_vert);
    cl->lpVtbl->IASetVertexBuffers(cl, 0, 1, &vbv);
    cl->lpVtbl->DrawInstanced(cl, nv, 1, 0, 0);
}

#endif /* PS3RECOMP_UWP */
#endif /* RSX_UWP_FPS_HUD_H */
