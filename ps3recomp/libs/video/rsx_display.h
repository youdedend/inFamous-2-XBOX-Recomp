/*
 * ps3recomp - display configuration and presentation aspect (host window)
 *
 * The presenting backend (rsx_d3d12_backend.c; stubs elsewhere) reads
 * display.ini the way cellPad reads input.ini:
 *   DISPLAY_CONFIG=<file> (or "none"), else the first of .\display.ini,
 *   .\config\display.ini and display.ini next to the exe; then
 *   DISPLAY_CFG="name=value|name=value" overrides single settings, and
 *   RSX_FULLSCREEN / RSX_WINDOW / RSX_MONITOR override those three.
 * Backend keys: fullscreen, window, monitor, present, dpi_aware. Any other
 * key is kept for the title (e.g. aspect, hud, lod, fmv) and read with
 * rsx_display_cfg_get().
 *
 * Content aspect: the guest renders a fixed-size image (1280x720). A title
 * that renders it anamorphically -- a wider (or narrower) field of view
 * squeezed into the same buffer -- tells the backend the aspect the image
 * really has; the window is then sized to it and the image is shown at that
 * aspect, with black bars when the window's shape differs. Never called:
 * the buffer's own aspect, exactly the old presentation.
 */
#ifndef PS3RECOMP_RSX_DISPLAY_H
#define PS3RECOMP_RSX_DISPLAY_H

#ifdef __cplusplus
extern "C" {
#endif

/* Raw value of a display.ini setting (after env overrides), or NULL. */
const char* rsx_display_cfg_get(const char* key);

/* Override a setting (a title's own env variable, e.g. IF2_ASPECT). Takes
 * effect for the window only when called before the backend creates it. */
void rsx_display_cfg_set(const char* key, const char* value);

/* Width/height of the monitor the game window opens on (display.ini
 * "monitor", default the primary monitor), or 0 when unknown. Fills the
 * monitor's pixel size when w/h are not NULL. */
double rsx_display_target_aspect(int* w, int* h);

/* The aspect the guest image represents; <= 0 restores the buffer's own.
 * Callable at any time: before the window exists it also sets the window's
 * default shape; afterwards it re-lays the image out in the window. */
void rsx_display_set_content_aspect(double aspect);

#ifdef __cplusplus
}
#endif
#endif /* PS3RECOMP_RSX_DISPLAY_H */
