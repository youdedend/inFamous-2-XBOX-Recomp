/* test_fp_srgb_output: rsx_fp_apply_srgb_output (NV4097_SET_SHADER_PACKER sRGB colour output).
 * 1. synthetic HLSL tails: single target, MRT (3 targets + depth), unpatchable input, too-small
 *    buffer.
 * 2. optional, Windows: every raw program in an RPCS3 shader cache (raw/ *.fp) decompiled with
 *    16-bit exports, patched with the dynamic alpha test + sRGB output and with sRGB output alone,
 *    D3DCompile ps_5_0 -- all must compile and keep the body byte-identical. The ids file lists the
 *    programs RPCS3 runs with RSX_SHADER_CONTROL_SRGB_FRAMEBUFFER (inFamous 2: 28 of 322); each
 *    must be found.
 * 3. the HLSL formula (saturate, then encode) against RPCS3's clamp(mix(high, low, c < 0.0031308)).
 * Build (libs/video/tests): clang-cl -O2 -I../../../include -I.. test_fp_srgb_output.c
 *                           ../rsx_fp_decompiler.c d3dcompiler.lib
 * Run: test_fp_srgb_output [<rpcs3 shaders_cache/raw dir> <srgb ids file>] */
#define _CRT_SECURE_NO_WARNINGS
#include "rsx_fp_decompiler.h"
#include <windows.h>
#include <d3dcompiler.h>
#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static int fails = 0, checks = 0;
#define CHECK(c, ...) do { checks++; if (!(c)) { fails++; printf("FAIL: " __VA_ARGS__); printf("\n"); } } while (0)

static char buf[512 * 1024], buf2[512 * 1024];
static unsigned char fp[65536];

static int compile_ps(const char* src, const char* name, char* err, size_t errn)
{
    ID3DBlob* b = NULL; ID3DBlob* e = NULL;
    HRESULT hr = D3DCompile(src, strlen(src), name, NULL, NULL, "main", "ps_5_0", 0, 0, &b, &e);
    if (e) { snprintf(err, errn, "%.*s", (int)e->lpVtbl->GetBufferSize(e), (const char*)e->lpVtbl->GetBufferPointer(e)); e->lpVtbl->Release(e); }
    else err[0] = 0;
    if (b) b->lpVtbl->Release(b);
    return SUCCEEDED(hr);
}

int main(int argc, char** argv)
{
    /* ---- 1. synthetic tails */
    {
        char h[4096];
        strcpy(h, "cbuffer PSConstants : register(b1) {\n    float4 fp_constants[1];\n    float4 fp_alpha;\n    uint4 fp_texctl;\n};\n"
                  "float4 main(PSInput input) : SV_TARGET {\n    float4 r[2]; float4 h[2];\n"
                  "    float4 _o = h[0];\n    return (_o == _o) ? _o : (float4)0;\n}\n");
        CHECK(rsx_fp_apply_srgb_output(h, sizeof h) == 1, "single-target patch");
        CHECK(strstr(h, "float4 _rsx_srgb = (_o == _o) ? _o : (float4)0;") != NULL, "single: wraps the export");
        CHECK(strstr(h, "_rsx_srgb.rgb = _c < 0.0031308") != NULL, "single: converts rgb");
        CHECK(strstr(h, "_rsx_srgb.a") == NULL && strstr(h, ".w =") == NULL, "single: alpha untouched");
        CHECK(strstr(h, "    return _rsx_srgb;\n}\n") != NULL, "single: returns it");
        /* idempotence guard is the caller's job; a second call wraps again (still valid HLSL) */
    }
    {
        char h[4096];
        strcpy(h, "struct PSOutput {\n    float4 t0 : SV_TARGET0;\n    float4 t1 : SV_TARGET1;\n    float4 t2 : SV_TARGET2;\n"
                  "    float depth : SV_Depth;\n};\nPSOutput main(PSInput input) {\n    PSOutput _out;\n    _out.t0 = 0; _out.t1 = 0; _out.t2 = 0;\n"
                  "    _out.depth = 0.5;\n    return _out;\n}\n");
        CHECK(rsx_fp_apply_srgb_output(h, sizeof h) == 1, "mrt patch");
        CHECK(strstr(h, "PSOutput _rsx_srgb = _out;") != NULL, "mrt: wraps");
        CHECK(strstr(h, "_rsx_srgb.t0.rgb =") && strstr(h, "_rsx_srgb.t1.rgb =") && strstr(h, "_rsx_srgb.t2.rgb ="), "mrt: all 3 targets");
        CHECK(strstr(h, "_rsx_srgb.t3") == NULL && strstr(h, "depth.rgb") == NULL, "mrt: no t3, no depth");
    }
    {
        char h[64] = "float4 main() { return 1; }";   /* no "    return " marker */
        CHECK(rsx_fp_apply_srgb_output(h, sizeof h) == -1, "unpatchable input refused");
        char t[300];
        strcpy(t, "float4 main(PSInput input) : SV_TARGET {\n    float4 _o = h[0];\n    return (_o == _o) ? _o : (float4)0;\n}\n");
        CHECK(rsx_fp_apply_srgb_output(t, (u32)strlen(t) + 8) == -1, "too-small buffer refused");
        CHECK(strstr(t, "_rsx_srgb") == NULL, "too-small buffer left untouched");
    }
    /* ---- 3. formula: saturate-then-encode == RPCS3 clamp(mix(high, low, c < 0.0031308)) */
    {
        const float xs[] = { -0.5f, 0.0f, 0.001f, 0.0031307f, 0.0031309f, 0.05f, 0.18f, 0.5f, 0.99f, 1.0f, 1.7f };
        for (unsigned i = 0; i < sizeof xs / sizeof xs[0]; i++) {
            float x = xs[i];
            float c = x < 0 ? 0 : (x > 1 ? 1 : x);
            float ours = c < 0.0031308f ? c * 12.92f : 1.055f * powf(c, 1.0f / 2.4f) - 0.055f;
            float low = x * 12.92f, high = 1.055f * powf(fabsf(x), 1.0f / 2.4f) - 0.055f;   /* fabs: GLSL pow(neg) is undefined, mix discards it */
            float ref = x < 0.0031308f ? low : high; ref = ref < 0 ? 0 : (ref > 1 ? 1 : ref);
            CHECK(fabsf(ours - ref) < 1e-6f, "formula at %g: %g vs %g", x, ours, ref);
        }
    }
    /* ---- 2. real programs */
    if (argc >= 3) {
        char ids[64][16]; int nid = 0;
        FILE* f = fopen(argv[2], "r");
        while (f && nid < 64 && fscanf(f, "%15s", ids[nid]) == 1) nid++;
        if (f) fclose(f);
        char pat[1024]; snprintf(pat, sizeof pat, "%s\\*.fp", argv[1]);
        WIN32_FIND_DATAA fd; HANDLE hf = FindFirstFileA(pat, &fd);
        int tot = 0, ok = 0, srgb_seen = 0, srgb_ok = 0, alpha_ok = 0;
        do {
            if (hf == INVALID_HANDLE_VALUE) break;
            char path[1024]; snprintf(path, sizeof path, "%s\\%s", argv[1], fd.cFileName);
            FILE* g = fopen(path, "rb"); if (!g) continue;
            long len = (long)fread(fp, 1, sizeof fp, g); fclose(g);
            u32 sz = rsx_fp_program_size(fp, (u32)len); if (!sz) sz = (u32)len;
            u32 id = rsx_fp_code_hash(fp, sz);
            char sid[16]; snprintf(sid, sizeof sid, "%08X", id);
            int is_srgb = 0;
            for (int i = 0; i < nid; i++) if (!strcmp(ids[i], sid)) is_srgb = 1;
            u32 nconst = 0;
            if (rsx_fp_decompile_buffered_ex(fp, sz, 0u, 0u, buf, sizeof buf, &nconst) <= 0) continue;
            tot++;
            strcpy(buf2, buf);
            const int a = rsx_fp_apply_alpha_test_dynamic(buf2, sizeof buf2);   /* alpha + sRGB: the worst case */
            const int s = rsx_fp_apply_srgb_output(buf2, sizeof buf2);
            char err[2048];
            const int c = (a == 1 && s == 1) && compile_ps(buf2, sid, err, sizeof err);
            if (c) ok++;
            else printf("program %s (%s): alpha=%d srgb=%d compile=%d %s\n", sid, fd.cFileName, a, s, c, err);
            if (a == 1) alpha_ok++;
            if (is_srgb) { srgb_seen++; if (c) srgb_ok++; }
            /* the plain program must be a prefix of the patched one up to the old return */
            char* r0 = NULL; for (char* p = strstr(buf, "    return "); p; p = strstr(p + 1, "    return ")) r0 = p;
            CHECK(r0 && !strncmp(buf, buf2, (size_t)(r0 - buf)), "program %s: body changed by the patch", sid);
            /* sRGB alone on the plain output, compiled too (the FB_SRGB path without alpha test) */
            strcpy(buf2, buf);
            const int s2 = rsx_fp_apply_srgb_output(buf2, sizeof buf2);
            CHECK(s2 == 1 && compile_ps(buf2, sid, err, sizeof err), "program %s: sRGB-only variant does not compile: %s", sid, err);
        } while (FindNextFileA(hf, &fd));
        if (hf != INVALID_HANDLE_VALUE) FindClose(hf);
        printf("corpus: %d programs decompiled, %d alpha-tested+sRGB variants compile (alpha patch %d), sRGB programs %d/%d compile\n",
               tot, ok, alpha_ok, srgb_ok, srgb_seen);
        CHECK(ok == tot, "every corpus program compiles patched");
        CHECK(srgb_seen == nid && srgb_ok == nid, "all %d RPCS3 sRGB programs found and compile (%d, %d)", nid, srgb_seen, srgb_ok);
    }
    printf("%s: %d checks, %d failed\n", fails ? "FAIL" : "PASS", checks, fails);
    return fails ? 1 : 0;
}
