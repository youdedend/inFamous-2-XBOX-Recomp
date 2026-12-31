/*
 * ps3recomp - save states: the user-facing side (menu, hotkeys, slot files)
 *
 * The window menu (libs/video/rsx_winmenu.c) and the hotkeys ask for a save or
 * a load through this API; nothing here touches the guest. A request is only
 * QUEUED: the save-state coordinator takes it at its next frame-clock step
 * (ss_frame_tick in ss_core.c, on the frame-clock thread, outside the window
 * procedure) and hands it to the engine: runtime/savestate/ss_slots.c (M5),
 * which registers itself (ss_ui_set_engine, _set_slot_reader, _set_dir,
 * _set_availability) and keeps its own files, slotNN.p3ss. With no engine
 * registered a stub answers instead: one log line and a notice on screen
 * ("Save states are not available yet"). Nothing is saved.
 *
 * SLOTS. 10 numbered slots (1..SS_UI_SLOTS) and the quick slot (0, F5 / F9),
 * one file pair each in the save-state folder:
 *   <dir>\slot3.meta   written LAST, when the state is complete (so a .meta
 *   <dir>\slot3.state  means a usable slot); quick.meta / quick.state
 * <dir> is SS_DIR (env) or ".\savestates" (resolved against the working
 * directory at first use; tools\run.ps1 runs from the project root).
 *
 * .meta is text, "name = value" lines, '#' comments (ss_ui_write_meta writes
 * it, atomically: a temporary file renamed over the old one):
 *   format = 1
 *   time   = 1792512191         seconds since 1970-01-01 UTC (the menu shows
 *                               local time; missing: the file's own time)
 *   note   = New Marais docks   optional, shown in the menu after the time
 *   data   = slot3.state        optional: the state file; when named and
 *                               missing the slot shows "(damaged)"
 *
 * The engine may keep its own files instead (ss_ui_set_slot_reader,
 * ss_ui_set_dir): the menu only needs a time, a note and loadable or not.
 *
 * THREADS. Requests, slot info and the folder: the window thread (any thread
 * is safe). ss_ui_service: the coordinator (frame-clock thread). The engine
 * calls ss_ui_complete from any thread. Notices go to a sink (the window's
 * notice box) that must be thread-safe.
 * In this port the window thread IS the frame-clock thread (main.cpp's
 * frame_clock creates and pumps the window), so "not on the UI thread" means:
 * a request is taken at the frame clock's own step, outside DispatchMessage --
 * never inside the window procedure that queued it -- and work longer than a
 * frame (compression, file writes) belongs on the engine's worker threads.
 * Inside a modal loop (a window drag) the step runs from the backend's modal
 * timer, as the census already does.
 */
#ifndef PS3RECOMP_SS_UI_H
#define PS3RECOMP_SS_UI_H

#ifdef __cplusplus
extern "C" {
#endif

#define SS_UI_SLOTS 10              /* numbered slots 1..10 */
#define SS_UI_QUICK 0               /* the quick slot */
/* The undo point (M7b, savestates.ini backup_before_load): the moment before
 * the last load, kept by the engine in <dir>\undo.* -- loaded by "Undo last
 * load" (ss_ui_request_undo), never saved to by the user. Its slot info and
 * paths work like a slot's; ss_ui_request_save / _load refuse it. */
#define SS_UI_UNDO  (SS_UI_SLOTS + 1)

enum { SS_UI_OP_SAVE = 1, SS_UI_OP_LOAD = 2 };

/* ss_ui_request_save / _load results */
enum {
    SS_UI_QUEUED   = 1,             /* taken: the coordinator runs it at its next step */
    SS_UI_BUSY     = 0,             /* another request is queued or running (notice shown) */
    SS_UI_BAD_SLOT = -1,
    SS_UI_EMPTY    = -2,            /* load: nothing in that slot (notice shown) */
    SS_UI_UNAVAILABLE = -3          /* the engine says not now (ss_ui_set_availability; notice shown) */
};

/* ---- UI side --------------------------------------------------------- */
int ss_ui_request_save(int slot);
int ss_ui_request_load(int slot);
/* "Undo last load": a load of the undo point (SS_UI_UNDO), with the same
 * rules as a slot's (SS_UI_EMPTY: "There is no load to undo"). */
int ss_ui_request_undo(void);
int ss_ui_busy(void);               /* a request is queued or the engine is on one */
/* Whether a save (SS_UI_OP_SAVE) or a load (SS_UI_OP_LOAD) can be asked for
 * now -- the engine's rule (design 3.2: not before the game's first frame,
 * not while another save or load runs, not with save states off): 1, or 0
 * with the reason in why ("available once the game is running"). With no
 * availability hook (and no engine) always 1. The menu greys its items by
 * it; a request it refuses shows the reason. */
int ss_ui_available(int op, char* why, unsigned why_n);
typedef int (*ss_ui_avail_fn)(int op, char* why, unsigned why_n, void* user);
void ss_ui_set_availability(ss_ui_avail_fn fn, void* user);
/* The numbered slots the menus list: savestates.ini `slots` (1..SS_UI_SLOTS,
 * default SS_UI_SLOTS). */
int ss_ui_slot_count(void);

typedef struct ss_slot_info {
    int       slot;                 /* 0 quick, 1..10, SS_UI_UNDO */
    int       used;                 /* a complete state is there: it can be loaded */
    int       damaged;              /* a .meta, but unreadable or its data file is missing */
    long long time;                 /* when it was saved (seconds since 1970 UTC), 0 unknown */
    char      when[32];             /* "today 14:03", "yesterday 21:40", "2026-10-18 09:12" */
    char      note[48];             /* the engine's description, "" if none */
    char      reason[48];           /* why a slot with something in it cannot be loaded
                                     * ("damaged", "another build: layout changed"), "" if it can */
    char      tag[24];              /* a loadable slot's warning ("older build"), "" if none */
    char      label[136];           /* menu text, '&' doubled: "Slot 3  -  today 14:03" */
} ss_slot_info;
/* Reads <dir>\slotN.meta now (no cache: the menu calls it as it opens), or
 * asks the engine's reader (ss_ui_set_slot_reader). Returns info->used. */
int ss_ui_slot_info(int slot, ss_slot_info* info);
/* The engine's own reader, in place of the .meta files (e.g. its state
 * file's header): fill used, time, note and reason of *info (slot is set,
 * the rest zero) and return info->used; ss_ui formats `when` and the label.
 * Called on the window thread while a menu opens and for each load request:
 * keep it quick and safe against the engine's writer. NULL: the .meta files. */
typedef int (*ss_ui_slot_reader_fn)(int slot, ss_slot_info* info, void* user);
void ss_ui_set_slot_reader(ss_ui_slot_reader_fn fn, void* user);

const char* ss_ui_dir(void);        /* the save-state folder (absolute) */
int ss_ui_ensure_dir(void);         /* create it if missing; 1 = it exists */
/* Another folder than SS_DIR / .\savestates (a relative one resolves against
 * the working directory now). Call it before the window opens (ss_init). */
void ss_ui_set_dir(const char* dir);
/* "<dir>\slot3<ext>" ("quick<ext>" for slot 0, "undo<ext>" for SS_UI_UNDO).
 * Returns 0 if it does not fit. */
int ss_ui_slot_path(int slot, const char* ext, char* buf, unsigned n);

/* ---- notices ("toasts") ------------------------------------------------ */
/* A short line on screen for `ms` milliseconds (and in the log). */
void ss_ui_notify(unsigned ms, const char* fmt, ...)
#if defined(__GNUC__) || defined(__clang__)
    __attribute__((format(printf, 2, 3)))
#endif
    ;
typedef void (*ss_ui_notice_fn)(const char* text, unsigned ms, void* user);
void ss_ui_set_notice_sink(ss_ui_notice_fn fn, void* user);

/* ---- coordinator side -------------------------------------------------- */
/* Non-zero while a request waits for the coordinator. main.cpp's frame clock
 * calls ss_frame_tick when this or g_ss_armed is set. */
extern volatile long g_ss_ui_pending;
/* ss_frame_tick's first step: hand a queued request to the engine (or the
 * stub). Cheap when nothing is queued. */
void ss_ui_service(unsigned flip_count);

/* ---- engine side (M4-M7) ----------------------------------------------- */
typedef struct ss_ui_request {
    int      op;                    /* SS_UI_OP_SAVE / SS_UI_OP_LOAD */
    int      slot;                  /* 0 quick, 1..10 */
    unsigned seq;                   /* pass to ss_ui_complete */
    unsigned flip;                  /* the flip count at the hand-over */
    char     meta_path[300];        /* <dir>\slotN.meta */
    char     data_path[300];        /* <dir>\slotN.state */
} ss_ui_request;
enum { SS_UI_ENGINE_REFUSED = 0, SS_UI_ENGINE_STARTED = 1 };
/* Runs on the coordinator's thread from ss_frame_tick: start the work (a
 * stop at the next flip, ...) and return STARTED, then call ss_ui_complete
 * exactly once when done; or return REFUSED with a reason in why (shown to the
 * user). Do not block the frame clock for long here: it is also the window's
 * message pump (a write of hundreds of MB belongs on a worker thread). */
typedef int (*ss_ui_engine_fn)(const ss_ui_request* req, char* why, unsigned why_n, void* user);
void ss_ui_set_engine(ss_ui_engine_fn fn, void* user);
/* The engine is done with request seq: ok, or a reason (msg) it failed. On
 * success a non-empty msg is the notice itself ("Saved slot 3 (14:32)"),
 * else "Saved to slot 3" / "Loaded slot 3". _ms: the notice stays that long
 * (0: the usual 2.5 s for a success, 5 s for a failure). */
void ss_ui_complete(unsigned seq, int ok, const char* msg);
void ss_ui_complete_ms(unsigned seq, int ok, const char* msg, unsigned ms);
/* Write <dir>\slotN.meta (after the data file is complete). time 0 = now.
 * note / data may be NULL. Returns 1 on success. */
int ss_ui_write_meta(int slot, long long time, const char* note, const char* data_name);

/* ---- savestates.ini (engine design 3.3) --------------------------------- */
/* The save-state settings: "name = value" lines, '#' comments (also after a
 * value), found through SAVESTATES_CONFIG, then .\savestates.ini, then
 * .\config\savestates.ini, then next to the exe and in <exe dir>\..\config
 * (a double-clicked exe starts in build\); SAVESTATES_CFG="k=v|k=v"
 * overrides lines. Read once, on first use (any thread). Names are lower
 * case ("give_up_s"); NULL when not set. */
const char* ss_ui_cfg(const char* name);
int         ss_ui_cfg_int(const char* name, int dflt);
double      ss_ui_cfg_num(const char* name, double dflt);
const char* ss_ui_cfg_file(void);   /* the file read, "" if none */
/* Parse text into the settings (tests; sep '|' for the override string). */
void        ss_ui_cfg_parse(const char* text, int pipe_sep);

/* ---- pure helpers (tests) ---------------------------------------------- */
typedef struct ss_meta_fields {
    int       format;
    long long time;                 /* 0: none */
    char      note[48];
    char      data[64];
} ss_meta_fields;
/* Parse .meta text; returns 1 if it is one (a "format", "time" or "data"
 * line or an empty file of comments counts: the engine writes the meta last). */
int  ss_ui_parse_meta(const char* text, ss_meta_fields* out);
/* "today 14:03" / "yesterday 21:40" / "2026-10-18 09:12" from broken-down
 * local times (struct tm fields: year-1900, mon 0-11, mday, hour, min). */
void ss_ui_format_when(int y, int mon, int mday, int hour, int min,
                       int now_y, int now_mon, int now_mday, char* buf, unsigned n);
/* The menu label for a slot info whose used/damaged/time/when/note/reason/
 * tag are set:
 *   "Slot 3  -  today 14:03[  -  note][  (tag)]" loadable
 *   "Slot 3  -  today 14:03  -  (reason)"       something there, not loadable
 *   "Slot 3  -  (empty)"                        nothing there
 * damaged with no reason reads "(damaged)"; no time leaves the time out.
 * The undo point reads "Undo last load  -  ..." ("(nothing to undo)" when
 * empty). */
void ss_ui_format_label(ss_slot_info* info);

#ifdef __cplusplus
}
#endif

#endif /* PS3RECOMP_SS_UI_H */
