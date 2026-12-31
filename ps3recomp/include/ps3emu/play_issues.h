/*
 * ps3recomp - the play-session issues log (runtime/diag/play_issues.c)
 *
 * A short text file beside the play log -- logs\play-<time>-issues.txt -- holding what a player would
 * call a problem: frames that took too long (each with what the frame spent its time on), stretches
 * below the frame-rate target, frames that stopped coming, problem lines from the log, crashes, and
 * the moments the player marked (F8). Its header names the machine and the settings that are not at
 * their defaults, so a file someone else sends can be read without asking them anything. It holds no
 * user or computer name: paths under the profile or the game folder are written relative to them.
 *
 * Built to cost nothing while playing, on slower PCs too:
 *   - the render thread's part (pi_frame) is a few compares and adds per presented frame on memory
 *     only it touches; a frame worth writing about is copied into a small queue (one short lock);
 *   - nothing is formatted or written on a game thread: one background thread (lowest CPU and I/O
 *     priority, efficiency cores where the CPU has them) wakes every two seconds, writes what the
 *     queue holds and reads what the log gained since its last look;
 *   - the renderer's timers it reads are the light set (FRAME_TRACE's counters without the per-draw
 *     ones), so turning this on adds no per-draw work.
 * The file is written as the session goes: a crash or a kill leaves everything up to the last two
 * seconds, and a crash adds its own lines (and a small minidump beside the file).
 *
 * Off unless started: play mode (the exe started with no arguments) starts it, PLAY_ISSUES=0 keeps it
 * off there, PLAY_ISSUES=<file> starts it in any run. tools/play_triage.py reads the files.
 */
#ifndef PS3EMU_PLAY_ISSUES_H
#define PS3EMU_PLAY_ISSUES_H

#ifdef __cplusplus
extern "C" {
#endif

#if defined(__GNUC__) || defined(__clang__)
#define PI_PRINTF(f, a) __attribute__((format(printf, f, a)))
#else
#define PI_PRINTF(f, a)
#endif

/* What one presented frame cost (ms), from the renderer's light frame trace. */
typedef struct pi_frame_info {
    double interval_ms;      /* since the previous present */
    double present_ms;       /* Present() held the render thread */
    double pace_ms;          /* the frame limiter's wait before Present */
    double render_ms;        /* the render thread's batch work (compiles and uploads included) */
    double gpu_wait_ms;      /* waits for the GPU to finish earlier work */
    double game_wait_ms;     /* the render thread idle, waiting for the game to send the frame */
    double compile_ms;       /* shader compiles, cache reads, waits for a compile worker */
    double pipeline_ms;      /* pipeline state creation */
    double readback_ms;      /* GPU results copied back for the game, which waited for them */
    unsigned compiles, pipelines, readbacks;
    unsigned tex_uploads, tex_new, new_targets;
    double tex_mb;
} pi_frame_info;

/* Start: create `path` (its folder must exist), write the header once the GPU is known (or after a
 * few seconds), start the writer thread, install the crash handlers. `build` names this build.
 * Returns 1 when started (0: already started, or the file could not be created). Any thread. */
int  pi_start(const char* path, const char* build);
int  pi_active(void);

/* The session's own log (play mode's redirected output): read for problem lines. */
void pi_set_log(const char* path);
/* The GPU in use: an IDXGIAdapter* (any version; NULL = unknown). Its name, memory and driver go in
 * the header; its video-memory budget and use are sampled once a minute. A reference is kept. */
void pi_set_adapter(void* dxgi_adapter);

/* The render thread, after each present (only it calls this). */
void pi_frame(const pi_frame_info* f);

/* Context: the game's own events (menus, movies, missions, loads), newest kept. `name` is copied. */
void pi_signal(const char* name);
/* A one-off problem the runtime knows about (any thread). */
PI_PRINTF(1, 2) void pi_note(const char* fmt, ...);
/* The player marked this moment (F8): the mark's number (1, 2, ..), 0 when off. Any thread. The hook,
 * when set, is called with the number and a suggested screenshot path (beside the issues file). */
int  pi_mark(void);
void pi_set_mark_hook(void (*hook)(int n, const char* shot_path));

/* The session ends (`how`: "quit from the menu", "window closed", ...): write the summary and close
 * the file. Call from the render thread, or once it has stopped. */
void pi_end(const char* how);

#ifdef __cplusplus
}
#endif
#endif /* PS3EMU_PLAY_ISSUES_H */
