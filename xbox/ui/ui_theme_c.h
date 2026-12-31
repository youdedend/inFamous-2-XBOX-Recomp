/* ui_theme_c.h -- GENERATED mirror of xbox/ui/ui_theme.h.
 * Do not edit: edit ui_theme.h and run python3 xbox/ui/gen_theme_c.py.
 * The C-compatible palette keeps renderer colors synchronized. */
#ifndef XBOX_UI_THEME_C_H
#define XBOX_UI_THEME_C_H

/* Colours, straight sRGB 0..1 for ClearRenderTargetView. */
static const float LD_THEME_BG[4] = { 0.0314f, 0.0431f, 0.0706f, 1.0f };  /* #080B12 */
static const float LD_THEME_SURFACE[4] = { 0.0667f, 0.0941f, 0.1412f, 1.0f };  /* #111824 */
static const float LD_THEME_TEXT[4] = { 0.9176f, 0.9686f, 1.0000f, 1.0f };  /* #EAF7FF */
static const float LD_THEME_MUTED[4] = { 0.7059f, 0.6902f, 0.6588f, 1.0f };  /* #B4B0A8 */
static const float LD_THEME_ACCENT[4] = { 0.1333f, 0.8275f, 0.9333f, 1.0f };  /* #22D3EE */
static const float LD_THEME_ACCENT_SOFT[4] = { 0.0627f, 0.1961f, 0.2275f, 1.0f };  /* #10323A */
static const float LD_THEME_SURFACE_ELEVATED[4] = { 0.0941f, 0.1412f, 0.1961f, 1.0f };  /* #182432 */
static const float LD_THEME_FOCUS[4] = { 0.1333f, 0.8275f, 0.9333f, 1.0f };  /* #22D3EE */
static const float LD_THEME_DANGER[4] = { 0.9098f, 0.4392f, 0.3725f, 1.0f };  /* #E8705F */
static const float LD_THEME_SUCCESS[4] = { 0.4980f, 0.7490f, 0.4784f, 1.0f };  /* #7FBF7A */
static const float LD_THEME_BORDER[4] = { 0.2275f, 0.2510f, 0.2902f, 1.0f };  /* #3A404A */

/* 5% TV safe area at 1080p. */
#define LD_THEME_SAFE_X 96
#define LD_THEME_SAFE_Y 54

/* Type scale at 1080p. */
#define LD_THEME_BODY_PX    26
#define LD_THEME_HINTBAR_PX 22

#endif /* XBOX_UI_THEME_C_H */
