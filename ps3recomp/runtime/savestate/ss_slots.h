/*
 * ps3recomp - save-state slots: the engine behind the window menu's Save /
 * Load, F5 / F9 and the slot hotkeys (engine design 3.2, 3.3; milestone M5)
 *
 * What a slot is: <dir>\slot03.p3ss (numbered slots 1..10) or <dir>\quick.p3ss
 * (the quick slot, F5 / F9), a P3SS v1 file (ss_file.h), with slot03.png (the
 * thumbnail, 320 wide) and slot03.p3ss.bak (the previous version) beside it.
 * <dir> is SS_DIR, else savestates.ini `dir` (default "savestates", under the
 * working directory) + "\<title id>": savestates\BCUS98125.
 *
 * SAVE (ss_ui's request, on the frame-clock thread): a SAVE request to the
 * coordinator (ss_core.h); its capture is the pause. Then, the game running:
 * a grab of the next presented frame for the thumbnail (the host's
 * thumb_grab), and on a worker thread the file written -- compression on
 * more workers, .tmp, flush, .bak, rename -- and the PNG beside it; then
 * "Saved slot 3 (14:32)", or the reason it failed. While a file is being
 * written every other stop waits (ss_add_check, SS_REASON_WRITING), so the
 * image in the staging buffer stays as captured.
 * LOAD: on a worker thread the file is read, checked against this build (ss_
 * file_check_compat_ex: another game / EBOOT, a section's layout, a section
 * missing, the SPU table; another build only with build_check = 1) and
 * decompressed into RAM while the game plays on ("Loading slot 3..."); then,
 * for a load from the menu or a key with backup_before_load = 1, THE UNDO
 * POINT: the game as it is now saved (a SAVE request, a pause like F5's) and
 * written to <dir>\undo.p3ss, the previous one kept as undo.p3ss.bak until the
 * load is done (ss_slots_undo_settle: dropped after a load, put back after a
 * refusal) -- a game that cannot be saved now is loaded over all the same,
 * and the log says so; then a LOAD request with the image read (the M4c in-
 * process load: everything else is checked before its stop too --
 * continuations, resumable waits, files changed on disk; a refusal there
 * leaves the game running), then "Loaded slot 3". "Undo last load" is a load
 * of the undo point (SS_UI_UNDO), with its own undo point first: two undos
 * swap the moments.
 * THE BUILD POLICY (engine design 5.4, M7b): every place that checks a slot
 * -- the menu's labels and greying, F9 and the slot keys (ss_ui's request
 * reads the label), the load itself, SS_LOAD at launch -- uses this build's
 * identity (ss_slots_identity) with ss_file_check_compat_ex: a state of
 * another build of the same EBOOT loads when its data agrees, tagged "(older
 * build)" (or newer) in the menu and with a longer notice after its load;
 * savestates.ini build_check = 1 refuses it. A state another build made that
 * this one cannot resume (the LOAD's continuation / resumer check) is marked
 * so in the menu until the file changes ("another build: cannot resume it").
 * AVAILABILITY (the menu greys, a hotkey says why): not before the game's
 * first frame, not while another save or load is in progress, not with save
 * states off (SAVESTATES=0, savestates.ini enabled = 0); an empty or
 * incompatible slot cannot be loaded (its menu item says why).
 * THE MENU'S LABELS come from each file's 4 KB header (ss_slots_read_info,
 * ss_ui's slot reader), cached by the file's size and time.
 *
 * SWITCHES
 *   SS_LOAD=<slot number | q | path>   load that state as soon as the game
 *                         has presented its first frame (an in-process load at
 *                         the title): "[ss] loaded <file> at t=... (boot to
 *                         gameplay N s)". The file is read and checked while
 *                         the game boots. Retried while the game cannot stop
 *                         (SS_LOAD_GIVE_UP_S, default 60 s)
 *   SS_SAVE_SLOT=<n | q>  every SS_SAVE_AT capture is written to this slot
 *   SS_THREADS=<n>        compression / decompression workers
 *   savestates.ini        enabled, dir, slots, compression, thumbnail,
 *                         give_up_s, build_check, backup_before_load
 *                         (config\savestates.ini documents them)
 */
#ifndef PS3RECOMP_SS_SLOTS_H
#define PS3RECOMP_SS_SLOTS_H

#include <stddef.h>
#include <stdint.h>

#include "ss_ui.h"
#include "ss_file.h"

#ifdef __cplusplus
extern "C" {
#endif

/* The backend's grab of the next presented frame for a thumbnail: arm it and
 * return 1; later (on the frame-clock thread) cb gets the frame box-
 * downscaled to max_w wide at its aspect, RGBA rows. 0: no frame to grab. */
typedef void (*ss_thumb_cb)(const uint8_t* rgba, int w, int h, int stride, void* user);
typedef int  (*ss_thumb_grab_fn)(int max_w, ss_thumb_cb cb, void* user);
/* PNG of RGBA pixels into malloc'd bytes (the host's WIC writer). 1 = ok. */
typedef int  (*ss_png_fn)(const uint8_t* rgba, int w, int h, int stride, void** png, size_t* n);

/* What the port provides (main.cpp). Any member may be NULL / empty. */
typedef struct ss_slots_host {
    const char*      title_id;           /* "BCUS98125" (the folder's name too) */
    const char*      disc_ver;           /* "01.04" */
    const char*      eboot_path;         /* the EBOOT this build runs: its SHA-1 is checked */
    const char*      build_text;         /* with the exe's link stamp: the build id */
    uint64_t       (*cont_hash)(void);   /* the continuation table's (informational) */
    uint64_t       (*spu_table)(void);   /* the SPU image table's (checked) */
    /* the moment's description for the menu: mission text and game mode
     * (P3SS_MODE_*); called on the frame-clock thread right after a capture */
    void           (*describe)(char* mission, size_t n, uint32_t* game_mode);
    /* the display configuration in force (informational in the header) */
    void           (*display)(double* aspect, uint8_t* hud, uint8_t* lod, uint8_t* fmv);
    ss_thumb_grab_fn thumb_grab;
    ss_png_fn        png_encode;
    double           guest_time_scale;
} ss_slots_host;

/* Register the slots with the window menu (ss_ui_set_engine / _set_slot_
 * reader / _set_availability / _set_dir), the SS_SAVE_AT sink, the writer's
 * eligibility check, and start SS_LOAD's read. main.cpp, once the game's
 * folder is the working directory, after ss_init. Idempotent. With save
 * states off the menu greys Save and Load with that reason. */
void ss_slots_init(const ss_slots_host* host);

/* <dir>\slot03.p3ss ("quick.p3ss" for slot 0, "undo.p3ss" for SS_UI_UNDO);
 * ext replaces ".p3ss" (".png"). 1 = it fits. */
int  ss_slots_path(int slot, const char* ext, char* buf, size_t n);
/* The undo point's two steps (the load job; also for tests). _write: a
 * sealed image into <dir>\undo.p3ss, the one there kept as undo.p3ss.bak
 * (0, or an SS_E_* with why). _settle, once the load it was taken for is
 * done: loaded -- the .bak is dropped (undo.p3ss is the moment before that
 * load); not loaded -- the .bak becomes undo.p3ss again (none: undo.p3ss is
 * removed), so a refused load leaves "Undo last load" as it was. */
int  ss_slots_undo_write(const ss_image* img, const ss_file_meta* meta, ss_file_stats* st, char* why, size_t why_n);
void ss_slots_undo_settle(int loaded);
/* A save being written or a load being read (or the launch load pending). */
int  ss_slots_busy(void);
/* Quitting: wait (up to max_ms) for a slot file being written to be on disk,
 * without its thumbnail if that has not come yet. The frame-clock thread
 * (main.cpp's exit path). 1 = nothing left being written. */
int  ss_slots_wait_written(unsigned max_ms);
/* What a write cut short left in the folder: a complete slot03.p3ss.tmp whose
 * slot03.p3ss is missing becomes it; other .tmp files older than two minutes
 * are removed. ss_slots_init runs it (also for tests). Returns how many. */
int  ss_slots_sweep(void);
/* ss_ui's slot reader (also for tests): the header, the compatibility
 * checks, the label's note ("3. Forward Momentum - 1:02:13"). */
int  ss_slots_read_info(int slot, ss_slot_info* info, void* user);
/* What files are checked against (filled at init; the SHA-1 is computed once,
 * on a thread). Returns 1, or 0 when the SHA-1 was not ready within 5 s: `out`
 * then has none (have_sha1 0) and a verdict made with it is not to be kept. */
int  ss_slots_identity(ss_file_identity* out);
/* Called when SS_LOAD's launch load is done (ok) or given up (ok 0, why):
 * the checkpoint harness's READY / fail. Any thread. */
void ss_slots_set_launch_hook(void (*fn)(int ok, const char* what));
/* "1:02:13" / "42:10" from milliseconds. */
void ss_slots_fmt_play(uint64_t ms, char* buf, size_t n);

#ifdef __cplusplus
}
#endif

#endif /* PS3RECOMP_SS_SLOTS_H */
