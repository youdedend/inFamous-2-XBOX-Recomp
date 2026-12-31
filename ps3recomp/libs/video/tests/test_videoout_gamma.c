/*
 * ps3recomp - video-out gamma: cellVideoOutSetGamma validation and the
 * display transfer the present pass applies (libs/video/rsx_videoout_gamma.h).
 *
 * Mechanism test. The rules it encodes and their tiers:
 *  - range [0.8, 1.2], NaN out, PARAMETER_OUT_OF_RANGE then
 *    UNSUPPORTED_VIDEO_OUT, a rejected value leaves the gamma alone: T5
 *    (RPCS3) -- the upper bound is an open question (CryEngine 3: 1.25);
 *  - transfer out = round(255 * (in/255)^(1/g)), 0 and 255 fixed, 1.0 the
 *    identity, VIDEOOUT_GAMMA=inv the other direction: the display-gamma
 *    convention (SDL 1.2 SDL_gamma.c), direction an open question;
 *  - GetGamma stores the big-endian float bits at the guest address.
 * The spot values were computed independently (Python, the same formula).
 *
 * From external/ps3recomp (clang-cl; cc works the same with -o):
 *   clang-cl /nologo -DRSX_VOG_NO_D3D12 -I include -I libs/video -I libs/misc
 *     libs/video/tests/test_videoout_gamma.c libs/video/rsx_videoout_gamma.c
 *     libs/misc/cellAvconfExt.c /Fe:T/tvg.exe
 *   T/tvg.exe                              (defaults)
 *   set VIDEOOUT_GAMMA=0   && T/tvg.exe off
 *   set VIDEOOUT_GAMMA=inv && T/tvg.exe inv
 *   set VIDEOOUT_GAMMA_FORCE=0.9 && T/tvg.exe force
 */
#include "rsx_videoout_gamma.h"
#include "cellAvconfExt.h"
#include "cellVideoOut.h"
#include <math.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

/* ---- what cellAvconfExt.c's guest-memory helpers reach, stubbed ---------- */
static uint8_t s_ram[0x1000];
uint8_t* vm_base = s_ram;
uint32_t g_ww_lo = 0, g_ww_hi = 0;
void ps3_ww_report_inline(uint32_t addr, uint64_t val, int width) { (void)addr; (void)val; (void)width; }
int  g_resv_store_active = 0;
void ppu_resv_break_store(uint64_t ea) { (void)ea; }
int  spu_coh_is_reserved(uint32_t addr) { (void)addr; return 0; }
void spu_lockline_lock(void) {}
void spu_lockline_unlock(void) {}
void spu_coh_notify_write(uint32_t addr) { (void)addr; }

static int s_fail = 0, s_pass = 0;
#define CHECK(c, ...) do { if (c) s_pass++; else { s_fail++; printf("[FAIL] %s:%d: ", __FILE__, __LINE__); \
                           printf(__VA_ARGS__); printf("\n"); } } while (0)

static void test_rules(void)
{
    /* Range, NaN included. */
    CHECK(rsx_vog_in_range(0.8f) && rsx_vog_in_range(1.0f) && rsx_vog_in_range(1.2f), "0.8, 1.0, 1.2 accepted");
    CHECK(!rsx_vog_in_range(0.7999f) && !rsx_vog_in_range(1.2001f) && !rsx_vog_in_range(0.0f) &&
          !rsx_vog_in_range(-1.0f) && !rsx_vog_in_range(1.25f), "outside [0.8,1.2] rejected");
    CHECK(!rsx_vog_in_range(nanf("")), "NaN rejected");

    /* VIDEOOUT_GAMMA. */
    int ok;
    CHECK(rsx_vog_parse_mode(NULL, &ok) == RSX_VOG_ON && ok, "unset -> on");
    CHECK(rsx_vog_parse_mode("1", &ok) == RSX_VOG_ON && ok, "1 -> on");
    CHECK(rsx_vog_parse_mode("0", &ok) == RSX_VOG_OFF && ok, "0 -> off");
    CHECK(rsx_vog_parse_mode("inv", &ok) == RSX_VOG_INV && ok, "inv");
    CHECK(rsx_vog_parse_mode("bogus", &ok) == RSX_VOG_ON && !ok, "unknown -> reported, default kept");

    /* Exponent per mode. */
    CHECK(rsx_vog_exponent(1.2f, RSX_VOG_ON) == 1.0f / 1.2f, "on: 1/g");
    CHECK(rsx_vog_exponent(1.2f, RSX_VOG_INV) == 1.2f, "inv: g");
    CHECK(rsx_vog_exponent(1.2f, RSX_VOG_OFF) == 1.0f, "off: identity");
    CHECK(rsx_vog_exponent(1.0f, RSX_VOG_ON) == 1.0f && rsx_vog_exponent(1.0f, RSX_VOG_INV) == 1.0f,
          "1.0 is the identity in both readings");

    /* The 8-bit transfer. */
    int ident = 1, fixed = 1, mono = 1;
    const float es[] = { 1.0f / 1.2f, 1.0f / 0.8f, 1.2f, 0.8f };
    for (int v = 0; v < 256; v++) ident &= rsx_vog_apply8((uint8_t)v, 1.0f) == v;
    for (int k = 0; k < 4; k++) {
        fixed &= rsx_vog_apply8(0, es[k]) == 0 && rsx_vog_apply8(255, es[k]) == 255;
        for (int v = 1; v < 256; v++) mono &= rsx_vog_apply8((uint8_t)v, es[k]) >= rsx_vog_apply8((uint8_t)(v - 1), es[k]);
    }
    CHECK(ident, "exponent 1 is the identity on all 256 codes");
    CHECK(fixed, "0 and 255 are fixed points");
    CHECK(mono, "monotonic");
    static const uint8_t in[6] = { 1, 16, 64, 128, 192, 254 };
    static const uint8_t g12[6]  = { 3, 25, 81, 144, 201, 254 };   /* g=1.2, on  */
    static const uint8_t g08[6]  = { 0, 8, 45, 108, 179, 254 };    /* g=0.8, on  */
    static const uint8_t g12i[6] = { 0, 9, 49, 112, 181, 254 };    /* g=1.2, inv */
    for (int i = 0; i < 6; i++) {
        CHECK(rsx_vog_apply8(in[i], rsx_vog_exponent(1.2f, RSX_VOG_ON)) == g12[i], "g=1.2 on: %u -> %u, want %u",
              in[i], rsx_vog_apply8(in[i], rsx_vog_exponent(1.2f, RSX_VOG_ON)), g12[i]);
        CHECK(rsx_vog_apply8(in[i], rsx_vog_exponent(0.8f, RSX_VOG_ON)) == g08[i], "g=0.8 on: %u -> %u, want %u",
              in[i], rsx_vog_apply8(in[i], rsx_vog_exponent(0.8f, RSX_VOG_ON)), g08[i]);
        CHECK(rsx_vog_apply8(in[i], rsx_vog_exponent(1.2f, RSX_VOG_INV)) == g12i[i], "g=1.2 inv: %u -> %u, want %u",
              in[i], rsx_vog_apply8(in[i], rsx_vog_exponent(1.2f, RSX_VOG_INV)), g12i[i]);
    }
    CHECK(rsx_vog_apply8(128, rsx_vog_exponent(1.2f, RSX_VOG_ON)) > 128, "on: gamma > 1 brightens");
    /* g then 1/g round-trips within one code. */
    int rt = 1;
    for (int v = 0; v < 256; v++) {
        int w = rsx_vog_apply8(rsx_vog_apply8((uint8_t)v, 1.0f / 1.1f), 1.1f);
        rt &= abs(w - v) <= 1;
    }
    CHECK(rt, "1/g then g round-trips within 1 code");
}

static uint32_t be32(const uint8_t* p) { return ((uint32_t)p[0] << 24) | ((uint32_t)p[1] << 16) | ((uint32_t)p[2] << 8) | p[3]; }
static uint32_t fbits(float f) { uint32_t b; memcpy(&b, &f, 4); return b; }

static void test_hle(void)
{
    CHECK(rsx_videoout_gamma_get() == 1.0f, "boot value 1.0");
    CHECK(cellVideoOutSetGamma(CELL_VIDEO_OUT_PRIMARY, 1.1f) == CELL_OK && rsx_videoout_gamma_get() == 1.1f,
          "1.1 accepted and stored");
    CHECK(cellVideoOutSetGamma(CELL_VIDEO_OUT_PRIMARY, 1.3f) == CELL_VIDEO_OUT_ERROR_PARAMETER_OUT_OF_RANGE &&
          rsx_videoout_gamma_get() == 1.1f, "1.3 rejected, gamma unchanged");
    CHECK(cellVideoOutSetGamma(CELL_VIDEO_OUT_PRIMARY, nanf("")) == CELL_VIDEO_OUT_ERROR_PARAMETER_OUT_OF_RANGE &&
          rsx_videoout_gamma_get() == 1.1f, "NaN rejected");
    /* The garbage the integer adapter used to pass (-0.0) is out of range. */
    CHECK(cellVideoOutSetGamma(CELL_VIDEO_OUT_PRIMARY, -0.0f) == CELL_VIDEO_OUT_ERROR_PARAMETER_OUT_OF_RANGE,
          "-0.0 rejected");
    CHECK(cellVideoOutSetGamma(CELL_VIDEO_OUT_SECONDARY, 1.0f) == CELL_VIDEO_OUT_ERROR_UNSUPPORTED_VIDEO_OUT &&
          rsx_videoout_gamma_get() == 1.1f, "secondary output rejected");
    CHECK(cellVideoOutSetGamma(CELL_VIDEO_OUT_SECONDARY, 2.0f) == CELL_VIDEO_OUT_ERROR_PARAMETER_OUT_OF_RANGE,
          "range is checked before the output");
    CHECK(cellVideoOutSetGamma(CELL_VIDEO_OUT_PRIMARY, 0.8f) == CELL_OK &&
          cellVideoOutSetGamma(CELL_VIDEO_OUT_PRIMARY, 1.2f) == CELL_OK && rsx_videoout_gamma_get() == 1.2f,
          "bounds accepted");
    memset(s_ram, 0, sizeof s_ram);
    CHECK(cellVideoOutGetGamma(CELL_VIDEO_OUT_PRIMARY, (float*)(uintptr_t)0x100) == CELL_OK &&
          be32(s_ram + 0x100) == fbits(1.2f), "GetGamma: big-endian float at the guest address (0x%08X)",
          be32(s_ram + 0x100));
}

static void test_mode(const char* mode)
{
    float g = 0.0f;
    rsx_videoout_gamma_set(1.2f);
    float e = rsx_videoout_gamma_exponent_now(&g);
    if (!strcmp(mode, "off"))
        CHECK(rsx_videoout_gamma_mode() == RSX_VOG_OFF && e == 1.0f && g == 1.2f, "VIDEOOUT_GAMMA=0: identity (e=%g)", (double)e);
    else if (!strcmp(mode, "inv"))
        CHECK(rsx_videoout_gamma_mode() == RSX_VOG_INV && e == 1.2f, "VIDEOOUT_GAMMA=inv: e=g (e=%g)", (double)e);
    else if (!strcmp(mode, "force"))
        CHECK(g == 0.9f && e == 1.0f / 0.9f, "VIDEOOUT_GAMMA_FORCE=0.9: g=%g e=%g", (double)g, (double)e);
    else
        CHECK(rsx_videoout_gamma_mode() == RSX_VOG_ON && g == 1.2f && e == 1.0f / 1.2f, "default: e=1/g (e=%g)", (double)e);
}

/* The PC brightness (settings store "brightness"): 1.0 leaves the exponent
 * bit for bit; b divides it; out of [0.25, 4] or NaN means 1.0. */
static void test_brightness(void)
{
    float g = 0.0f;
    rsx_videoout_gamma_set(1.09091f);   /* inFamous 2's */
    const float e0 = rsx_videoout_gamma_exponent_now(&g);
    CHECK(rsx_videoout_gamma_brightness() == 1.0f, "brightness 1.0 at boot");
    rsx_videoout_gamma_set_brightness(1.0f);
    CHECK(fbits(rsx_videoout_gamma_exponent_now(&g)) == fbits(e0), "brightness 1.0: the exponent bit-identical");
    rsx_videoout_gamma_set_brightness(1.3f);
    CHECK(rsx_videoout_gamma_exponent_now(&g) == e0 / 1.3f, "brightness 1.3: e / 1.3");
    CHECK(rsx_vog_apply8(128, rsx_videoout_gamma_exponent_now(&g)) > rsx_vog_apply8(128, e0), "1.3 brightens mid-grey");
    rsx_videoout_gamma_set_brightness(0.8f);
    CHECK(rsx_vog_apply8(128, rsx_videoout_gamma_exponent_now(&g)) < rsx_vog_apply8(128, e0), "0.8 darkens mid-grey");
    rsx_videoout_gamma_set_brightness(9.0f);
    CHECK(rsx_videoout_gamma_brightness() == 1.0f, "out of range -> 1.0");
    rsx_videoout_gamma_set_brightness(nanf(""));
    CHECK(rsx_videoout_gamma_brightness() == 1.0f && fbits(rsx_videoout_gamma_exponent_now(&g)) == fbits(e0),
          "NaN -> 1.0, exponent unchanged");
}

int main(int argc, char** argv)
{
    const char* mode = argc > 1 ? argv[1] : "default";
    if (!strcmp(mode, "default")) {
        test_rules();
        test_hle();
        test_brightness();
    }
    test_mode(mode);
    printf("test_videoout_gamma (%s): %d passed, %d failed\n", mode, s_pass, s_fail);
    return s_fail ? 1 : 0;
}
