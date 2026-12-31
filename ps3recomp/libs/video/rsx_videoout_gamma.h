/*
 * ps3recomp - video-out gamma (cellVideoOutSetGamma) as the display transfer.
 *
 * A PS3 title sets the gamma of the video output with
 * cellVideoOutSetGamma(videoOut, gamma) (libsysutil avconf ext). It is part
 * of the scanout, not of the frame buffer: the frame the title rendered, and
 * every copy it reads back from guest memory, stay untouched; only what the
 * display receives changes. So the transfer is applied to the backbuffer as
 * the very last step before the Present (and before a CELLMARK dump, which
 * stands in for a capture of the HDMI output), after every copy of the
 * frame that the title can sample.
 *
 * Evidence (docs/GROUND_TRUTH.md tiers):
 *  - Call shape, T3: inFamous 2's func_0013287C passes r3 = 0 (the primary
 *    output) and, in f1, the saved option at settings +0x6A4 (written by the
 *    options setter func_0004C12C; by its use here, the brightness option).
 *    It calls only when the value differs from the one cached at this+8.
 *  - Accepted range [0.8, 1.2] with CELL_VIDEO_OUT_ERROR_PARAMETER_OUT_OF_RANGE
 *    outside it, then UNSUPPORTED_VIDEO_OUT for a non-primary output: T5 only
 *    (RPCS3 cellAvconfExt.cpp, no hardware note). No public Sony document was
 *    found (no PSL1GHT binding, no psdevwiki page). CryEngine 3's published
 *    r_Gamma documentation (https://www.cryengine.com/docs/static/engines/
 *    cryengine-3/categories/9895942/pages/9218939) calls it the "graphics card
 *    gamma correction" that "affects also HUD and desktop" -- an output-stage
 *    transfer, as placed here -- and gives the PS3 range as 0.8 to 1.25, so the
 *    lower bound agrees and the upper bound is an OPEN QUESTION. A rejected
 *    value is logged with its bits, so a title passing 1.2..1.25 shows up.
 *  - The transfer itself: out = in ^ (1 / gamma) per 8-bit RGB channel, alpha
 *    untouched, 1.0 = identity, gamma > 1 brightens. That is the usual
 *    display-gamma convention (SDL 1.2's SDL_SetGamma builds its ramp as
 *    pow(i/256, 1/gamma), src/video/SDL_gamma.c), not a Sony document: the
 *    DIRECTION is an OPEN QUESTION, which is why VIDEOOUT_GAMMA=inv exists.
 *    At 1.0 both readings are the identity.
 *  - Default on, as the P0-3 task specified, although the direction has no
 *    T4 note (GROUND_TRUTH rule 2 would default an unproven RSX-only rule
 *    off): leaving the title's request unapplied is certainly wrong for any
 *    gamma != 1.0, and 1.0 -- the boot value -- is a no-op. If the logged
 *    gamma at default settings is not 1.0, the default is decided by the T1b
 *    A/B (default / inv / 0) and recorded in GROUND_TRUTH open question 12.
 *
 * Switches:
 *   VIDEOOUT_GAMMA=0        do not apply it (the value is still validated,
 *                           stored and logged)
 *   VIDEOOUT_GAMMA=1/unset  out = in ^ (1/gamma)
 *   VIDEOOUT_GAMMA=inv      out = in ^ gamma (the other reading, for A/B)
 *   VIDEOOUT_GAMMA_FORCE=g  use g instead of the title's value (picture A/B)
 */
#ifndef RSX_VIDEOOUT_GAMMA_H
#define RSX_VIDEOOUT_GAMMA_H

#include <math.h>
#include <stdint.h>
#include <string.h>

#ifdef __cplusplus
extern "C" {
#endif

#define RSX_VOG_MIN     0.8f
#define RSX_VOG_MAX     1.2f
#define RSX_VOG_DEFAULT 1.0f

enum { RSX_VOG_OFF = 0, RSX_VOG_ON = 1, RSX_VOG_INV = 2 };

/* The accepted range; NaN is out of range. */
static inline int rsx_vog_in_range(float g)
{
    return g >= RSX_VOG_MIN && g <= RSX_VOG_MAX;
}

/* VIDEOOUT_GAMMA. *ok = 0 for a value it does not know (the caller logs it
 * and keeps the default rather than guessing). */
static inline int rsx_vog_parse_mode(const char* v, int* ok)
{
    *ok = 1;
    if (!v || !*v || !strcmp(v, "1") || !strcmp(v, "on")) return RSX_VOG_ON;
    if (!strcmp(v, "0") || !strcmp(v, "off")) return RSX_VOG_OFF;
    if (!strcmp(v, "inv")) return RSX_VOG_INV;
    *ok = 0;
    return RSX_VOG_ON;
}

/* The exponent applied to the normalised channel value. */
static inline float rsx_vog_exponent(float gamma, int mode)
{
    if (mode == RSX_VOG_OFF || !(gamma > 0.0f)) return 1.0f;
    return mode == RSX_VOG_INV ? gamma : 1.0f / gamma;
}

/* The 8-bit transfer, the reference the present shader implements:
 * round(255 * (v/255)^e). 0 and 255 are fixed points for every e. */
static inline uint8_t rsx_vog_apply8(uint8_t v, float e)
{
    if (e == 1.0f || v == 0 || v == 255) return v;
    double y = pow((double)v / 255.0, (double)e) * 255.0;
    long o = (long)floor(y + 0.5);
    return (uint8_t)(o < 0 ? 0 : o > 255 ? 255 : o);
}

/* State shared by cellVideoOutSetGamma (libs/misc/cellAvconfExt.c) and the
 * present pass (rsx_videoout_gamma.c). */
void        rsx_videoout_gamma_set(float gamma);   /* a value already validated */
float       rsx_videoout_gamma_get(void);          /* last accepted, 1.0 at boot */
int         rsx_videoout_gamma_mode(void);         /* VIDEOOUT_GAMMA */
const char* rsx_videoout_gamma_mode_name(int mode);
/* The exponent the present pass applies this frame (mode, force, value),
 * divided by the PC brightness when that is not 1. */
float       rsx_videoout_gamma_exponent_now(float* gamma_used);
/* PC brightness (settings store "brightness", default 1.0 = the PS3's
 * transfer exactly; outside [0.25, 4] means 1.0). Not a PS3 behaviour: the
 * game's own brightness option is the gamma above. */
void        rsx_videoout_gamma_set_brightness(float b);
float       rsx_videoout_gamma_brightness(void);

#ifdef __cplusplus
}
#endif

#endif /* RSX_VIDEOOUT_GAMMA_H */
