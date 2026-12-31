/*
 * ps3recomp - save-state slots (see ss_slots.h)
 *
 * One job at a time (s_job, s_busy): a save from its request to its file, a
 * load from its read to its release, or SS_LOAD's launch load. The window's
 * own one-at-a-time rule (ss_ui) sits on top: a second request is refused
 * as busy before it reaches here.
 *
 * Threads: the engine callback and every ss_core done() run on the frame-clock
 * thread (which is also the window's); a save's file is written and a load's
 * file read on a worker thread of their own, each with more workers for the
 * codec (ss_file.c); the thumbnail grab arrives on the frame-clock thread.
 */
#include "ss_slots.h"
#include "ss_core.h"
#include "ss_state.h"
#include "../platform/win32_compat.h"

#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#ifdef _WIN32
#  include <windows.h>
#endif

#ifdef _WIN32

/* ---------------------------------------------------------------------------
 * State
 * -----------------------------------------------------------------------*/
static ss_slots_host     s_host;
static volatile LONG     s_inited;
static ss_file_identity  s_id;
static HANDLE            s_id_ev;           /* set once s_id is complete (the SHA-1) */
static int               s_codec = P3SS_CODEC_XPRESS_HUFF;
static int               s_thumb_on = 1;
static double            s_give_up_s = 3.0;
static int               s_backup = 1;      /* savestates.ini backup_before_load: the undo point */
static void            (*s_launch_hook)(int ok, const char* what);

enum { ORIGIN_UI = 0, ORIGIN_SAVE_AT, ORIGIN_LAUNCH };
enum { JOB_FREE = 0, JOB_SAVE, JOB_LOAD };
static volatile LONG s_busy;                /* JOB_*: one job at a time */
static volatile LONG s_writing;             /* a captured image is being written (other stops wait) */

typedef struct slot_job {
    int           op, slot, origin;
    unsigned      seq;                      /* ss_ui's request (ORIGIN_UI) */
    char          path[MAX_PATH * 2];
    double        t_req;                    /* ms (now_ms) when asked */
    const ss_image* img;                    /* SAVE: the capture */
    ss_file_meta  meta;
    double        pause_ms;
    ss_file_image fi;                       /* LOAD: the image read */
    ss_file_stats fst;
    HANDLE        done_ev;                  /* LOAD: the request is done */
    volatile LONG done_ok, done_reason;
    ss_request_result res;
    void*         png;                      /* the thumbnail, PNG */
    size_t        png_n;
    int           thumb_w, thumb_h;
    /* LOAD: its undo point (img / meta / pause_ms hold the capture meanwhile) */
    volatile LONG backing_up;               /* the undo point is being taken (the writer's check names it) */
    double        undo_pause_ms, undo_write_ms, undo_ms;   /* its pause, write, request to written */
} slot_job;
static slot_job s_job;

/* the thumbnail the backend hands over (frame-clock thread) */
#define THUMB_W 320
#define THUMB_HMAX 480
static struct {
    volatile LONG want, have;               /* the grab asked for / delivered (a sequence) */
    int           w, h;
    double        t_armed;
    uint8_t       px[THUMB_W * THUMB_HMAX * 4];
} s_thumb;
static HANDLE s_thumb_ev;

/* the menu's header cache */
typedef struct hdr_cache {
    int           valid;
    uint64_t      size, mtime;
    ss_slot_info  info;
} hdr_cache;
static hdr_cache s_cache[SS_UI_UNDO + 1];
static SRWLOCK   s_cache_lk = SRWLOCK_INIT;

static double now_ms(void)
{
    static LARGE_INTEGER f;
    LARGE_INTEGER c;
    if (!f.QuadPart) QueryPerformanceFrequency(&f);
    QueryPerformanceCounter(&c);
    return (double)c.QuadPart * 1000.0 / (double)f.QuadPart;
}

/* seconds since this process started */
static double proc_s(void)
{
    FILETIME c, e, k, u, now;
    if (!GetProcessTimes(GetCurrentProcess(), &c, &e, &k, &u)) return 0.0;
    GetSystemTimePreciseAsFileTime(&now);
    const uint64_t a = ((uint64_t)c.dwHighDateTime << 32) | c.dwLowDateTime;
    const uint64_t b = ((uint64_t)now.dwHighDateTime << 32) | now.dwLowDateTime;
    return b > a ? (double)(b - a) / 1e7 : 0.0;
}

static void logf_(const char* fmt, ...)
{
    va_list ap;
    va_start(ap, fmt);
    vfprintf(stderr, fmt, ap);
    va_end(ap);
    fflush(stderr);
}

static void slot_name(int slot, char* b, size_t n, int upper)
{
    if (slot == SS_UI_QUICK) snprintf(b, n, upper ? "The quick slot" : "the quick slot");
    else if (slot == SS_UI_UNDO) snprintf(b, n, upper ? "The undo point" : "the undo point");
    else snprintf(b, n, upper ? "Slot %d" : "slot %d", slot);
}

void ss_slots_fmt_play(uint64_t ms, char* b, size_t n)
{
    const uint64_t s = ms / 1000u;
    if (s >= 3600u) snprintf(b, n, "%u:%02u:%02u", (unsigned)(s / 3600u), (unsigned)(s / 60u % 60u), (unsigned)(s % 60u));
    else snprintf(b, n, "%u:%02u", (unsigned)(s / 60u), (unsigned)(s % 60u));
}

int ss_slots_path(int slot, const char* ext, char* buf, size_t n)
{
    if (slot < 0 || slot > SS_UI_UNDO || !buf || !n) return 0;
    const char* e = ext ? ext : ".p3ss";
    const int w = slot == SS_UI_QUICK ? snprintf(buf, n, "%s\\quick%s", ss_ui_dir(), e)
                : slot == SS_UI_UNDO  ? snprintf(buf, n, "%s\\undo%s", ss_ui_dir(), e)
                                      : snprintf(buf, n, "%s\\slot%02d%s", ss_ui_dir(), slot, e);
    return w > 0 && (size_t)w < n;
}

int ss_slots_busy(void) { return s_busy != JOB_FREE; }

int ss_slots_wait_written(unsigned max_ms)
{
    if (!s_writing) return 1;
    /* the thumbnail would come from the frame clock -- the caller's thread,
     * which is not presenting any more: the file goes without one */
    InterlockedExchange(&s_thumb.want, 0);
    if (s_thumb_ev) SetEvent(s_thumb_ev);
    logf_("[ss] a save state is being written: waiting for it\n");
    const double t0 = now_ms();
    while (s_writing && now_ms() - t0 < (double)max_ms) Sleep(10);
    if (s_writing) logf_("[ss] the save state was still being written after %u ms: not waiting longer\n", max_ms);
    return !s_writing;
}

void ss_slots_set_launch_hook(void (*fn)(int ok, const char* what)) { s_launch_hook = fn; }

/* ---------------------------------------------------------------------------
 * Identity (what files are checked against)
 * -----------------------------------------------------------------------*/
static DWORD WINAPI id_thread(LPVOID p)
{
    (void)p;
    const double t0 = now_ms();
    uint8_t sha[20];
    if (s_host.eboot_path && *s_host.eboot_path && ss_file_sha1(s_host.eboot_path, sha)) {
        memcpy(s_id.eboot_sha1, sha, sizeof sha);      /* (whole, then have_sha1, then the event) */
        s_id.have_sha1 = 1;
        char hx[41];
        ss_file_sha1_hex(sha, hx);
        logf_("[ss-slots] EBOOT SHA-1 %s (%s, %.0f ms)\n", hx, s_host.eboot_path, now_ms() - t0);
    } else if (s_host.eboot_path && *s_host.eboot_path) {
        logf_("[ss-slots] WARNING: cannot hash the EBOOT %s: slot files are not checked against it\n",
              s_host.eboot_path);
    }
    SetEvent(s_id_ev);
    return 0;
}

/* The identity once the EBOOT's SHA-1 is in (or known missing): 1. 0 when it
 * was not ready within wait_ms (a cold disk, a virus scan): `out` then has no
 * SHA-1 -- have_sha1 0 and its bytes cleared, as id_thread may be writing
 * them -- and a verdict made with it is not to be kept. */
static int id_get(ss_file_identity* out, DWORD wait_ms)
{
    const int full = !s_id_ev || WaitForSingleObject(s_id_ev, wait_ms) == WAIT_OBJECT_0;
    if (out) {
        *out = s_id;
        if (!full) { out->have_sha1 = 0; memset(out->eboot_sha1, 0, sizeof out->eboot_sha1); }
    }
    if (!full) {
        static volatile LONG warned;
        if (!InterlockedExchange(&warned, 1))
            logf_("[ss-slots] WARNING: the EBOOT's SHA-1 was not ready after %lu ms: a check without it\n",
                  (unsigned long)wait_ms);
    }
    return full;
}

int ss_slots_identity(ss_file_identity* out) { return id_get(out, 5000); }

/* ---------------------------------------------------------------------------
 * The menu's slot reader: the header (cached by size and time)
 * -----------------------------------------------------------------------*/
static int file_stat(const char* p, uint64_t* size, uint64_t* mtime)
{
    WIN32_FILE_ATTRIBUTE_DATA a;
    if (!GetFileAttributesExA(p, GetFileExInfoStandard, &a) || (a.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY))
        return 0;
    *size = ((uint64_t)a.nFileSizeHigh << 32) | a.nFileSizeLow;
    *mtime = ((uint64_t)a.ftLastWriteTime.dwHighDateTime << 32) | a.ftLastWriteTime.dwLowDateTime;
    return 1;
}

static void cache_drop(int slot)
{
    if (slot < 0 || slot > SS_UI_UNDO) return;
    AcquireSRWLockExclusive(&s_cache_lk);
    s_cache[slot].valid = 0;
    ReleaseSRWLockExclusive(&s_cache_lk);
}

/* A state of another build that this build cannot resume (the LOAD's
 * continuation / resumer check refused it): the menu greys it with that
 * reason until the file changes. */
static void cache_mark_unresumable(int slot)
{
    if (slot < 0 || slot > SS_UI_UNDO) return;
    ss_slot_info in;
    memset(&in, 0, sizeof in);
    in.slot = slot;
    if (!ss_slots_read_info(slot, &in, NULL)) return;     /* (fills the cache for the file as it is) */
    AcquireSRWLockExclusive(&s_cache_lk);
    if (s_cache[slot].valid && s_cache[slot].info.used) {
        s_cache[slot].info.used = 0;
        s_cache[slot].info.tag[0] = 0;
        snprintf(s_cache[slot].info.reason, sizeof s_cache[slot].info.reason, "another build: cannot resume it");
    }
    ReleaseSRWLockExclusive(&s_cache_lk);
}

/* "3. Forward Momentum - 1:02:13" within the label's note */
static void make_note(const p3ss_hdr* h, char* note, size_t n)
{
    char play[24] = "";
    if (h->play_time_ms) ss_slots_fmt_play(h->play_time_ms, play, sizeof play);
    const char* m = h->mission[0] ? h->mission : ss_file_mode_name(h->game_mode);
    if (m[0] && play[0]) {
        const size_t room = n > strlen(play) + 4 ? n - strlen(play) - 4 : 0;
        snprintf(note, n, "%.*s - %s", (int)room, m, play);
    } else if (m[0]) snprintf(note, n, "%s", m);
    else if (play[0]) snprintf(note, n, "played %s", play);
    else note[0] = 0;
}

int ss_slots_read_info(int slot, ss_slot_info* in, void* user)
{
    (void)user;
    char path[MAX_PATH * 2];
    uint64_t size = 0, mtime = 0;
    if (!ss_slots_path(slot, NULL, path, sizeof path) || !file_stat(path, &size, &mtime)) {
        in->used = 0;
        return 0;
    }
    AcquireSRWLockShared(&s_cache_lk);
    const int hit = s_cache[slot].valid && s_cache[slot].size == size && s_cache[slot].mtime == mtime;
    if (hit) {
        const int sl = in->slot;
        *in = s_cache[slot].info;
        in->slot = sl;
    }
    ReleaseSRWLockShared(&s_cache_lk);
    if (hit) return in->used;
    p3ss_hdr h;
    char why[300];
    const char* sw = "";
    uint32_t warn = 0;
    ss_file_identity id;
    memset(&id, 0, sizeof id);
    int idfull = 1;                                    /* (without the EBOOT's SHA-1: not kept) */
    int e = ss_file_read_header(path, &h, why, sizeof why, &sw);
    if (!e) {
        idfull = ss_slots_identity(&id);
        e = ss_file_check_compat_ex(&h, &id, why, sizeof why, &sw, &warn);
        in->time = (long long)(h.created_unix_ms / 1000u);
        make_note(&h, in->note, sizeof in->note);
    }
    in->used = e == SS_OK;
    in->damaged = e == SS_E_CORRUPT;
    in->tag[0] = 0;
    if (!in->used) snprintf(in->reason, sizeof in->reason, "%s", sw && *sw ? sw : "cannot be loaded");
    /* (once per file: the cache below keeps the answer until the file changes) */
    if (!in->used) {
        logf_("[ss-slots] %s cannot be loaded: %s\n", path, why);
    } else if (warn & SS_COMPAT_OTHER_BUILD) {
        const int age = ss_file_build_order(h.build_id, id.build_id);
        snprintf(in->tag, sizeof in->tag, "%s", age < 0 ? "older build" : age > 0 ? "newer build" : "another build");
        logf_("[ss-slots] %s: made by %s build of the port (%s; this is %s) -- it loads, with a warning\n", path,
              age < 0 ? "an older" : age > 0 ? "a newer" : "another", h.build_id, id.build_id);
    }
    AcquireSRWLockExclusive(&s_cache_lk);
    s_cache[slot].valid = idfull;
    s_cache[slot].size = size;
    s_cache[slot].mtime = mtime;
    s_cache[slot].info = *in;
    ReleaseSRWLockExclusive(&s_cache_lk);
    return in->used;
}

/* ---------------------------------------------------------------------------
 * Availability, and the writer's check on every other stop
 * -----------------------------------------------------------------------*/
static int avail(int op, char* why, unsigned n, void* user)
{
    (void)op; (void)user;
    if (!g_ss_armed) {
        snprintf(why, n, "save states are turned off (%s)", getenv("SAVESTATES") ? "SAVESTATES=0"
                                                                                  : "savestates.ini: enabled = 0");
        return 0;
    }
    if (ss_flip_count() == 0) { snprintf(why, n, "available once the game is running"); return 0; }
    if (s_busy != JOB_FREE) {
        snprintf(why, n, s_busy == JOB_SAVE ? "a save is still being written" : "a load is still in progress");
        return 0;
    }
    return 1;
}

static int writing_check(char* what, unsigned n)
{
    if (!s_writing) return 0;
    char b[24];
    slot_name(s_job.backing_up ? SS_UI_UNDO : s_job.slot, b, sizeof b, 0);
    snprintf(what, n, "%s", b);
    return 1;
}

/* ---------------------------------------------------------------------------
 * The thumbnail
 * -----------------------------------------------------------------------*/
static void thumb_cb(const uint8_t* rgba, int w, int h, int stride, void* user)
{
    const LONG seq = (LONG)(intptr_t)user;
    if (seq != s_thumb.want || !rgba || w <= 0 || h <= 0 || w > THUMB_W || h > THUMB_HMAX) return;
    for (int y = 0; y < h; y++) memcpy(s_thumb.px + (size_t)y * THUMB_W * 4, rgba + (size_t)y * (size_t)stride, (size_t)w * 4);
    s_thumb.w = w;
    s_thumb.h = h;
    InterlockedExchange(&s_thumb.have, seq);
    SetEvent(s_thumb_ev);
}

static void thumb_arm(void)
{
    static volatile LONG s_seq;
    if (!s_thumb_on || !s_host.thumb_grab || !s_host.png_encode) return;
    const LONG seq = InterlockedIncrement(&s_seq);
    ResetEvent(s_thumb_ev);
    InterlockedExchange(&s_thumb.want, seq);
    s_thumb.t_armed = now_ms();
    if (!s_host.thumb_grab(THUMB_W, thumb_cb, (void*)(intptr_t)seq)) InterlockedExchange(&s_thumb.want, 0);
}

/* ss_file_write's late section: wait for the grab (at most 1.5 s after it was
 * armed: a window that presents nothing gets no thumbnail), encode it. */
static int thumb_late(void* user, const void** png, size_t* n)
{
    slot_job* j = (slot_job*)user;
    const LONG want = s_thumb.want;
    if (!want) return 0;
    const double left = 1500.0 - (now_ms() - s_thumb.t_armed);
    if (s_thumb.have != want) WaitForSingleObject(s_thumb_ev, left > 0 ? (DWORD)left : 0);
    InterlockedExchange(&s_thumb.want, 0);                 /* a late grab is ignored from here */
    if (s_thumb.have != want) return 0;
    if (!s_host.png_encode(s_thumb.px, s_thumb.w, s_thumb.h, THUMB_W * 4, &j->png, &j->png_n) || !j->png) return 0;
    j->thumb_w = s_thumb.w;
    j->thumb_h = s_thumb.h;
    *png = j->png;
    *n = j->png_n;
    return 1;
}

static void write_png_beside(const slot_job* j)
{
    char p[MAX_PATH * 2], tmp[MAX_PATH * 2 + 8];
    if (!j->png || !ss_slots_path(j->slot, ".png", p, sizeof p)) return;
    snprintf(tmp, sizeof tmp, "%s.tmp", p);
    FILE* f = fopen(tmp, "wb");
    if (!f) return;
    const int ok = fwrite(j->png, 1, j->png_n, f) == j->png_n;
    if (fclose(f) == 0 && ok) MoveFileExA(tmp, p, MOVEFILE_REPLACE_EXISTING | MOVEFILE_WRITE_THROUGH);
    else DeleteFileA(tmp);
}

/* ---------------------------------------------------------------------------
 * SAVE
 * -----------------------------------------------------------------------*/
static void job_end(void)
{
    InterlockedExchange(&s_writing, 0);
    InterlockedExchange(&s_busy, JOB_FREE);
}

static void hhmm(uint64_t unix_ms, char* b, size_t n)
{
    time_t t = (time_t)(unix_ms / 1000u);
    struct tm lt;
    if (localtime_s(&lt, &t) != 0) { snprintf(b, n, "?"); return; }
    snprintf(b, n, "%02d:%02d", lt.tm_hour, lt.tm_min);
}

static DWORD WINAPI save_writer(LPVOID p)
{
    slot_job* j = (slot_job*)p;
    char why[300] = "";
    int e = ss_ui_ensure_dir() ? SS_OK : SS_E_IO;
    if (e) snprintf(why, sizeof why, "cannot create the folder %s", ss_ui_dir());
    ss_file_wopts o;
    memset(&o, 0, sizeof o);
    o.codec = s_codec;
    o.below_normal = 1;
    o.keep_bak = 1;
    o.thumb = s_thumb.want ? thumb_late : NULL;
    o.thumb_user = j;
    if (!e) e = ss_file_write(j->path, j->img, &j->meta, &o, &j->fst, why, sizeof why);
    if (!e) write_png_beside(j);
    cache_drop(j->slot);
    const double t_done = now_ms();
    char nm[24], up[24], when[16];
    slot_name(j->slot, nm, sizeof nm, 0);
    slot_name(j->slot, up, sizeof up, 1);
    hhmm(j->meta.created_unix_ms, when, sizeof when);
    if (!e) {
        logf_("[ss] %s saved: %s -- %.1f MB (image %.1f MB, %.1f%%; %u of %u chunks stored as is), pause %.1f ms,"
              " request to saved %.2f s (write %.2f s: %s on %d thread(s) %.2f s busy, I/O %.2f s, thumbnail wait"
              " %.2f s), thumbnail %s; mission '%s', mode %s, play %llu ms, flip %u\n",
              nm, j->path, (double)j->fst.file_bytes / 1048576.0, (double)j->fst.raw_bytes / 1048576.0,
              100.0 * j->fst.ratio, j->fst.stored_none, j->fst.chunks, j->pause_ms, (t_done - j->t_req) / 1000.0,
              j->fst.ms_total / 1000.0, ss_file_codec_name(s_codec), j->fst.threads, j->fst.ms_codec / 1000.0,
              j->fst.ms_io / 1000.0, j->fst.ms_wait_thumb / 1000.0,
              j->png ? "yes" : "none", j->meta.mission, ss_file_mode_name(j->meta.game_mode),
              (unsigned long long)j->meta.play_time_ms, j->meta.flip_count);
        if (j->png) logf_("[ss]   thumbnail %dx%d, %.1f KB (also %s)\n", j->thumb_w, j->thumb_h,
                          (double)j->png_n / 1024.0, "beside the slot as .png");
    } else {
        logf_("[ss] %s NOT saved: %s\n", nm, why);
    }
    free(j->png);
    j->png = NULL;
    const int origin = j->origin;
    const unsigned seq = j->seq;
    j->img = NULL;
    job_end();                                         /* (before the completion: a new request may follow) */
    if (origin == ORIGIN_UI) {
        char msg[96];
        if (!e) snprintf(msg, sizeof msg, "Saved %s (%s)", nm, when);
        ss_ui_complete(seq, !e, !e ? msg : why);
    } else if (!e) {
        ss_ui_notify(2500, "Saved %s (%s)", nm, when);
    } else {
        ss_ui_notify(5000, "%s was not saved: %s", up, why);
    }
    return 0;
}

/* The capture's metadata, the game running again (frame-clock thread). */
static void fill_meta(slot_job* j)
{
    ss_file_meta* m = &j->meta;
    memset(m, 0, sizeof *m);
    if (s_host.title_id) snprintf(m->title_id, sizeof m->title_id, "%s", s_host.title_id);
    if (s_host.disc_ver) snprintf(m->disc_ver, sizeof m->disc_ver, "%s", s_host.disc_ver);
    if (s_id_ev && WaitForSingleObject(s_id_ev, 0) == WAIT_OBJECT_0 && s_id.have_sha1)
        memcpy(m->eboot_sha1, s_id.eboot_sha1, 20);
    snprintf(m->build_id, sizeof m->build_id, "%s", s_id.build_id);
    if (s_host.cont_hash) m->cont_hash = s_host.cont_hash();
    m->spu_table_hash = 0;                            /* (the image's own: ss_file reads SPUC) */
    m->guest_time_scale = s_host.guest_time_scale;
    if (s_host.display) s_host.display(&m->aspect, &m->hud, &m->lod, &m->fmv);
    if (s_host.describe) s_host.describe(m->mission, sizeof m->mission, &m->game_mode);
    TIME_ZONE_INFORMATION tz;
    const DWORD r = GetTimeZoneInformation(&tz);
    m->tz_min = r == TIME_ZONE_ID_INVALID ? 0 : -(int32_t)(tz.Bias + (r == TIME_ZONE_ID_DAYLIGHT ? tz.DaylightBias : 0));
    m->slot = (uint32_t)j->slot;
    m->pause_us = (uint32_t)(j->pause_ms * 1000.0);
    if (j->img) {
        ss_time_info ti;
        if (ss_time_read(j->img, &ti) == SS_OK) {
            m->created_unix_ms = ti.unix_ms;
            m->play_time_ms = ti.play_ms;
            m->guest_time_ns = ti.guest_ns;
            m->flip_count = ti.flip_count;
        }
    }
}

/* A capture is sealed in the staging buffer: write it out (frame-clock thread). */
static int start_writer(slot_job* j)
{
    j->img = ss_image_last();
    if (!j->img) return 0;
    ss_request_result o;
    ss_last_request(&o);
    j->pause_ms = o.pause_ms;
    fill_meta(j);
    thumb_arm();
    InterlockedExchange(&s_writing, 1);
    HANDLE t = CreateThread(NULL, 256 * 1024, save_writer, j, 0, NULL);
    if (!t) { InterlockedExchange(&s_writing, 0); return 0; }
    CloseHandle(t);
    return 1;
}

static void reason_msg(int reason, const ss_request_result* o, char* b, size_t n)
{
    const char* t = ss_reason_text(reason);
    if ((reason == SS_REASON_IMAGE || reason == SS_REASON_NOT_RESUMABLE) && o->why[0]) snprintf(b, n, "%s", o->why);
    else if (o->detail[0]) snprintf(b, n, "%s (%s)", t, o->detail);
    else snprintf(b, n, "%s", t);
}

static void save_done(int ok, int reason, void* user)
{
    (void)user;
    slot_job* j = &s_job;
    ss_request_result o;
    ss_last_request(&o);
    if (ok && start_writer(j)) return;
    char why[200];
    if (ok) snprintf(why, sizeof why, "the capture could not be written");
    else reason_msg(reason, &o, why, sizeof why);
    char nm[24];
    slot_name(j->slot, nm, sizeof nm, 0);
    logf_("[ss] %s NOT saved: %s\n", nm, why);
    const unsigned seq = j->seq;
    job_end();
    ss_ui_complete(seq, 0, why);
}

/* SS_SAVE_AT with SS_SAVE_SLOT=<n>[,<n>...]: the k-th capture (in time
 * order) to the k-th slot listed, the last one for the rest. */
static int s_save_at_slot[16];
static int s_save_at_n;
static volatile LONG s_save_at_calls;
static void save_at_sink(int ok, int reason, double t)
{
    (void)reason;
    const LONG k = InterlockedIncrement(&s_save_at_calls) - 1;
    if (!ok || s_save_at_n <= 0) return;
    const int slot = s_save_at_slot[k < s_save_at_n ? k : s_save_at_n - 1];
    if (InterlockedCompareExchange(&s_busy, JOB_SAVE, JOB_FREE) != JOB_FREE) {
        logf_("[ss] SS_SAVE_AT t=%.1f: not written to a slot -- another save or load is in progress\n", t);
        return;
    }
    slot_job* j = &s_job;
    HANDLE ev = j->done_ev;                            /* (kept: a later load's) */
    memset(j, 0, sizeof *j);
    j->done_ev = ev;
    j->op = SS_UI_OP_SAVE;
    j->slot = slot;
    j->origin = ORIGIN_SAVE_AT;
    j->t_req = now_ms();
    ss_slots_path(j->slot, NULL, j->path, sizeof j->path);
    if (!start_writer(j)) {
        logf_("[ss] SS_SAVE_AT t=%.1f: the capture could not be written\n", t);
        job_end();
    }
}

/* ---------------------------------------------------------------------------
 * LOAD
 * -----------------------------------------------------------------------*/
static void load_done(int ok, int reason, void* user)
{
    slot_job* j = (slot_job*)user;
    ss_last_request(&j->res);
    InterlockedExchange(&j->done_reason, reason);
    InterlockedExchange(&j->done_ok, ok ? 1 : 0);
    SetEvent(j->done_ev);
}

static int transient(int reason)
{
    return reason != SS_REASON_OFF && reason != SS_REASON_DEBUG_SWITCH && reason != SS_REASON_NOT_YET &&
           reason != SS_REASON_IMAGE && reason != SS_REASON_NOT_RESUMABLE;
}

/* Submit the LOAD of j->fi and wait until it is done. 1 = loaded. */
static int run_load(slot_job* j, double give_up_s, char* why, size_t why_n)
{
    const double t_end = now_ms() + give_up_s * 1000.0;
    int image_tries = 0;
    for (;;) {
        ss_request r;
        memset(&r, 0, sizeof r);
        r.purpose = SS_P_LOAD;
        r.slot = j->slot;
        r.image = &j->fi.img;
        r.flags = SS_RQ_CRC_CHECKED;
        r.give_up_s = (t_end - now_ms()) / 1000.0;
        if (r.give_up_s < 0.5) r.give_up_s = 0.5;
        r.done = load_done;
        r.user = j;
        ResetEvent(j->done_ev);
        const int q = ss_request_submit(&r);
        if (q == SS_R_OFF) { snprintf(why, why_n, "%s", ss_reason_text(SS_REASON_OFF)); return 0; }
        if (q != SS_R_QUEUED) {
            if (now_ms() > t_end) { snprintf(why, why_n, "the save-state engine stayed busy"); return 0; }
            Sleep(20);
            continue;
        }
        WaitForSingleObject(j->done_ev, INFINITE);
        if (j->done_ok) return 1;
        reason_msg(j->done_reason, &j->res, why, why_n);
        /* a launch load at boot: the session's own SPU work may still be on
         * (a check_image refusal) -- try again while there is time */
        const int again = j->origin == ORIGIN_LAUNCH &&
                          (transient(j->done_reason) || (j->done_reason == SS_REASON_IMAGE && ++image_tries < 20));
        if (!again || now_ms() + 500.0 > t_end) return 0;
        logf_("[ss] SS_LOAD: refused (%s: %s) -- trying again\n", ss_reason_name(j->done_reason), why);
        Sleep(j->done_reason == SS_REASON_IMAGE ? 1000 : 100);
    }
}

static DWORD WINAPI free_thread(LPVOID p)
{
    ss_file_image* fi = (ss_file_image*)p;
    ss_file_image_free(fi);
    free(fi);
    return 0;
}

/* Let the 350 MB go off the calling thread (VirtualFree of that much takes a
 * few ms). */
static void free_image_async(ss_file_image* fi)
{
    ss_file_image* c = (ss_file_image*)malloc(sizeof *c);
    if (!c) { ss_file_image_free(fi); return; }
    *c = *fi;
    memset(fi, 0, sizeof *fi);
    HANDLE t = CreateThread(NULL, 64 * 1024, free_thread, c, 0, NULL);
    if (t) CloseHandle(t);
    else free_thread(c);
}

/* ---------------------------------------------------------------------------
 * The undo point (backup_before_load): the moment before a load
 * -----------------------------------------------------------------------*/
/* The load waits for the undo point's file: xpress, not the slots' xpress_huff -- measured (pier, 6 loads
 * each): written in 0.18-0.20 s instead of 0.30-0.31 s, 237 MB instead of 204 MB. */
static int undo_codec(void) { return s_codec == P3SS_CODEC_XPRESS_HUFF ? P3SS_CODEC_XPRESS : s_codec; }

int ss_slots_undo_write(const ss_image* img, const ss_file_meta* meta, ss_file_stats* st, char* why, size_t why_n)
{
    char path[MAX_PATH * 2];
    if (!ss_slots_path(SS_UI_UNDO, NULL, path, sizeof path)) {
        snprintf(why, why_n, "the save-state folder's path is too long");
        return SS_E_ARG;
    }
    if (!ss_ui_ensure_dir()) {
        snprintf(why, why_n, "cannot create the folder %s", ss_ui_dir());
        return SS_E_IO;
    }
    ss_file_wopts o;
    memset(&o, 0, sizeof o);
    o.codec = undo_codec();
    o.below_normal = 0;                     /* (the load waits for it) */
    o.keep_bak = 1;                         /* the previous undo point, until the load is done */
    const int e = ss_file_write(path, img, meta, &o, st, why, why_n);
    cache_drop(SS_UI_UNDO);
    return e;
}

/* A rename / delete of a file just written or read: an indexer or an antivirus can hold it for a moment
 * (ss_file.c retries the same way). 1 done. */
static int undo_retry(const char* from, const char* to)
{
    for (int k = 0;; k++) {
        if (to ? MoveFileExA(from, to, MOVEFILE_REPLACE_EXISTING | MOVEFILE_WRITE_THROUGH) : DeleteFileA(from)) return 1;
        const DWORD le = GetLastError();
        if (k >= 20 || le == ERROR_FILE_NOT_FOUND || le == ERROR_PATH_NOT_FOUND) { SetLastError(le); return 0; }
        Sleep(100);
    }
}

void ss_slots_undo_settle(int loaded)
{
    char p[MAX_PATH * 2], bak[MAX_PATH * 2 + 8];
    if (!ss_slots_path(SS_UI_UNDO, NULL, p, sizeof p)) return;
    snprintf(bak, sizeof bak, "%s.bak", p);
    const int had = GetFileAttributesA(bak) != INVALID_FILE_ATTRIBUTES;
    if (loaded) {
        if (had && !undo_retry(bak, NULL))
            logf_("[ss] undo point: cannot remove the previous one, %s (error %lu)\n", bak, (unsigned long)GetLastError());
    } else if (had) {
        if (!undo_retry(bak, p))
            logf_("[ss] undo point: cannot put the previous one back from %s (error %lu)\n", bak,
                  (unsigned long)GetLastError());
    } else {
        DeleteFileA(p);                     /* (no load happened: there is nothing to undo) */
    }
    cache_drop(SS_UI_UNDO);
}

/* The undo point's SAVE is done (frame-clock thread): the moment's metadata
 * now, as after a slot's capture, and every other stop held off until the
 * file is written (the image stays in the staging buffer meanwhile). */
static void undo_done(int ok, int reason, void* user)
{
    slot_job* j = (slot_job*)user;
    ss_last_request(&j->res);
    const ss_image* img = ok ? ss_image_last() : NULL;
    if (img) {
        j->img = img;
        j->pause_ms = j->res.pause_ms;
        fill_meta(j);
        j->meta.slot = (uint32_t)SS_UI_UNDO;
        InterlockedExchange(&s_writing, 1);
    }
    InterlockedExchange(&j->done_reason, ok && !img ? SS_REASON_CAPTURE : reason);
    InterlockedExchange(&j->done_ok, img ? 1 : 0);
    SetEvent(j->done_ev);
}

/* Before a load from the menu or a key (load_reader, the file read and
 * accepted): save the game as it is now to the undo point. The SAVE gets at
 * most a second to find a moment (a game that cannot stop now is loaded
 * over without one). 1 = kept (ss_slots_undo_settle once the load is done),
 * 0 with why. */
static int undo_keep(slot_job* j, char* why, size_t why_n)
{
    const double t0 = now_ms();
    ss_request r;
    memset(&r, 0, sizeof r);
    r.purpose = SS_P_SAVE;
    r.slot = SS_UI_UNDO;
    r.give_up_s = s_give_up_s < 1.0 ? s_give_up_s : 1.0;
    r.done = undo_done;
    r.user = j;
    InterlockedExchange(&j->backing_up, 1);
    ResetEvent(j->done_ev);
    const int q = ss_request_submit(&r);
    if (q != SS_R_QUEUED) {
        InterlockedExchange(&j->backing_up, 0);
        snprintf(why, why_n, "%s", q == SS_R_OFF ? ss_reason_text(SS_REASON_OFF) : "the save-state engine was busy");
        return 0;
    }
    WaitForSingleObject(j->done_ev, INFINITE);
    if (!j->done_ok) {
        InterlockedExchange(&j->backing_up, 0);
        reason_msg(j->done_reason, &j->res, why, why_n);
        return 0;
    }
    const double t_cap = now_ms();
    ss_file_stats st;
    memset(&st, 0, sizeof st);
    const int e = ss_slots_undo_write(j->img, &j->meta, &st, why, why_n);
    j->img = NULL;
    InterlockedExchange(&s_writing, 0);
    InterlockedExchange(&j->backing_up, 0);
    const double t_end = now_ms();
    j->undo_pause_ms = j->pause_ms;
    j->undo_write_ms = t_end - t_cap;
    j->undo_ms = t_end - t0;
    if (e) return 0;
    char up[MAX_PATH * 2];
    ss_slots_path(SS_UI_UNDO, NULL, up, sizeof up);
    logf_("[ss] undo point: the moment before the load kept in %s -- pause %.1f ms, %.1f MB written in %.2f s"
          " (%s on %d thread(s)); %.2f s from its request\n", up, j->undo_pause_ms, (double)st.file_bytes / 1048576.0,
          j->undo_write_ms / 1000.0, ss_file_codec_name(undo_codec()), st.threads,
          j->undo_ms / 1000.0);
    return 1;
}

static DWORD WINAPI load_reader(LPVOID p)
{
    slot_job* j = (slot_job*)p;
    char nm[24], why[300] = "";
    slot_name(j->slot, nm, sizeof nm, 0);
    const char* sw = "";
    ss_file_identity id;
    id_get(&id, 60000);                                /* (a state is checked against the EBOOT: wait longer) */
    int ok = 0;
    const double t0 = now_ms();
    int e = ss_file_load(j->path, &id, 0, &j->fi, &j->fst, why, sizeof why, &sw);
    const double t_read = now_ms() - t0;
    double t_flip = 0;
    const int other = !e && (j->fi.compat_warn & SS_COMPAT_OTHER_BUILD);
    int undo_tried = 0, undo_kept = 0;
    char uwhy[200] = "", when[16] = "";
    if (!e) {
        logf_("[ss] %s read: %s -- %.1f MB -> %.1f MB in %.0f ms (%d thread(s), codec %.0f ms busy); made %s,"
              " mission '%s', play %llu ms\n", j->origin == ORIGIN_LAUNCH ? "SS_LOAD" : nm, j->path,
              (double)j->fst.file_bytes / 1048576.0, (double)j->fst.raw_bytes / 1048576.0, t_read, j->fst.threads,
              j->fst.ms_codec, j->fi.hdr.build_id, j->fi.hdr.mission, (unsigned long long)j->fi.hdr.play_time_ms);
        hhmm(j->fi.hdr.created_unix_ms, when, sizeof when);
        if (other) {
            const int age = ss_file_build_order(j->fi.hdr.build_id, id.build_id);
            logf_("[ss]   made by %s build of the port (this is %s): loaded with a warning -- its layouts and SPU"
                  " table agree; savestates.ini build_check = 1 refuses it\n",
                  age < 0 ? "an older" : age > 0 ? "a newer" : "another", id.build_id);
        }
        double aspect = 0;
        uint8_t hud = 0, lod = 0, fmv = 0;
        if (s_host.display) s_host.display(&aspect, &hud, &lod, &fmv);
        if ((aspect > 0 || j->fi.hdr.aspect > 0) && (aspect - j->fi.hdr.aspect > 0.002 || j->fi.hdr.aspect - aspect > 0.002))
            logf_("[ss]   saved at aspect %.4f, this session %.4f: the loaded state keeps its own (design 5.6)\n",
                  j->fi.hdr.aspect, aspect);
        if (j->origin == ORIGIN_LAUNCH) {
            /* as soon as the game has presented its first frame */
            while (ss_flip_count() == 0 && g_ss_armed) Sleep(5);
            t_flip = proc_s();
        }
        /* the undo point: the game as it is now, before it is replaced */
        if (j->origin == ORIGIN_UI && s_backup) {
            undo_tried = 1;
            undo_kept = undo_keep(j, uwhy, sizeof uwhy);
            if (!undo_kept && j->slot != SS_UI_UNDO)
                logf_("[ss] undo point: the moment before the load could not be kept (%s) -- the load goes ahead;"
                      " Undo last load stays as it was\n", uwhy);
        }
        /* Undo itself keeps the way back (its moment becomes the next undo point): without it -- the game cannot
         * be saved this second, or backup_before_load = 0 -- it would replace the game for good. Refused; the game
         * goes on as it is. */
        const int undo_refused = j->origin == ORIGIN_UI && j->slot == SS_UI_UNDO && !undo_kept;
        if (undo_refused) {
            if (s_backup)
                snprintf(why, sizeof why, "the game could not be saved first, which Undo needs to keep the way back"
                         " (%.140s) -- try again in a moment", uwhy);
            else
                snprintf(why, sizeof why, "Undo last load is off (savestates.ini backup_before_load = 0)");
        }
        InterlockedExchange(&j->done_reason, SS_REASON_OK);   /* (the LOAD's own reason from here) */
        const double t_sub = now_ms();
        const double give = j->origin == ORIGIN_LAUNCH
                          ? ss_ui_cfg_num("launch_give_up_s", getenv("SS_LOAD_GIVE_UP_S") ? atof(getenv("SS_LOAD_GIVE_UP_S")) : 60.0)
                          : s_give_up_s;
        ok = undo_refused ? 0 : run_load(j, give, why, sizeof why);
        const double t_done = now_ms();
        if (undo_kept) ss_slots_undo_settle(ok);
        if (ok) {
            const ss_request_result* o = &j->res;
            char ub[160] = "";
            if (undo_kept)
                snprintf(ub, sizeof ub, "; the undo point first: pause %.1f ms, written in %.2f s, %.2f s in all",
                         j->undo_pause_ms, j->undo_write_ms / 1000.0, j->undo_ms / 1000.0);
            else if (undo_tried)
                snprintf(ub, sizeof ub, "; no undo point (%.100s)", uwhy);
            if (j->origin == ORIGIN_LAUNCH)
                logf_("[ss] loaded %s at t=%.1fs (boot to gameplay %.1f s; read + decompress %.0f ms while booting,"
                      " first frame at t=%.1fs, load %.0f ms after it, pause %.1f ms)\n", j->path, proc_s(), proc_s(),
                      t_read, t_flip, t_done - t_sub, o->pause_ms);
            else
                logf_("[ss] %s loaded: %s -- read + decompress %.0f ms, then the load: pause %.1f ms (stop %.1f,"
                      " discard %.1f, teardown %.1f, restore %.1f, recreate %.1f, release %.1f); request to loaded"
                      " %.2f s%s\n", nm, j->path, t_read, o->pause_ms,
                      o->pause_ms - o->discard_ms - o->teardown_ms - o->restore_ms - o->verify_ms - o->recreate_ms -
                      o->release_ms, o->discard_ms, o->teardown_ms, o->restore_ms, o->recreate_ms, o->release_ms,
                      (t_done - j->t_req) / 1000.0, ub);
        } else if (other && j->done_reason == SS_REASON_NOT_RESUMABLE && !strcmp(j->res.detail, "the image")) {
            /* another build's state this one cannot resume: say so, here and in the menu */
            char w2[300];
            snprintf(w2, sizeof w2, "it was made by another build of the port, which this build cannot resume (%s)", why);
            snprintf(why, sizeof why, "%s", w2);
            if (j->origin == ORIGIN_UI) cache_mark_unresumable(j->slot);
        }
    }
    if (!ok) logf_("[ss] %s NOT loaded (%s): %s\n", j->origin == ORIGIN_LAUNCH ? "SS_LOAD" : nm, j->path, why);
    free_image_async(&j->fi);
    const int origin = j->origin;
    const unsigned seq = j->seq;
    char path[sizeof j->path];                        /* (s_job is the next job's after job_end) */
    snprintf(path, sizeof path, "%s", j->path);
    const int slot = j->slot;
    job_end();
    /* the notice: what was loaded, a state of another build (longer), and an
     * undo point that could not be kept */
    static const char k_other[] = " -- a state made by another build of the port: something fixed since then may"
                                  " behave differently";
    if (origin == ORIGIN_UI) {
        char msg[256];
        if (slot == SS_UI_UNDO) snprintf(msg, sizeof msg, "Undid the last load (back to %s)", when);
        else snprintf(msg, sizeof msg, "Loaded %s", nm);
        if (ok && other) strncat(msg, k_other, sizeof msg - strlen(msg) - 1);
        if (ok && undo_tried && !undo_kept) {
            const size_t u = strlen(msg);
            snprintf(msg + u, sizeof msg - u, " (no undo point: %.80s)", uwhy);
        }
        ss_ui_complete_ms(seq, ok, ok ? msg : why, ok && (other || (undo_tried && !undo_kept)) ? 8000 : 0);
    } else if (origin == ORIGIN_LAUNCH) {
        if (ok) ss_ui_notify(other ? 8000 : 2500, "Loaded %s%s", slot >= 0 ? nm : "the save state", other ? k_other : "");
        else ss_ui_notify(6000, "The save state was not loaded: %s", why);
        if (s_launch_hook) s_launch_hook(ok, ok ? path : why);
    }
    return 0;
}

static int start_reader(slot_job* j)
{
    if (!j->done_ev) j->done_ev = CreateEventA(NULL, TRUE, FALSE, NULL);
    if (!j->done_ev) return 0;
    HANDLE t = CreateThread(NULL, 256 * 1024, load_reader, j, 0, NULL);
    if (!t) return 0;
    CloseHandle(t);
    return 1;
}

/* ---------------------------------------------------------------------------
 * The window menu's engine (frame-clock thread, ss_ui_service)
 * -----------------------------------------------------------------------*/
static int engine(const ss_ui_request* req, char* why, unsigned why_n, void* user)
{
    (void)user;
    if (!avail(req->op, why, why_n, NULL)) return SS_UI_ENGINE_REFUSED;
    const LONG kind = req->op == SS_UI_OP_SAVE ? JOB_SAVE : JOB_LOAD;
    if (InterlockedCompareExchange(&s_busy, kind, JOB_FREE) != JOB_FREE) {
        snprintf(why, why_n, "another save or load is in progress");
        return SS_UI_ENGINE_REFUSED;
    }
    slot_job* j = &s_job;
    HANDLE ev = j->done_ev;
    memset(j, 0, sizeof *j);
    j->done_ev = ev;
    j->op = req->op;
    j->slot = req->slot;
    j->seq = req->seq;
    j->origin = ORIGIN_UI;
    j->t_req = now_ms();
    if (!ss_slots_path(j->slot, NULL, j->path, sizeof j->path)) {
        job_end();
        snprintf(why, why_n, "the save-state folder's path is too long");
        return SS_UI_ENGINE_REFUSED;
    }
    if (req->op == SS_UI_OP_SAVE) {
        ss_request r;
        memset(&r, 0, sizeof r);
        r.purpose = SS_P_SAVE;
        r.slot = j->slot;
        r.give_up_s = s_give_up_s;
        r.done = save_done;
        r.user = j;
        const int q = ss_request_submit(&r);
        if (q != SS_R_QUEUED) {
            job_end();
            snprintf(why, why_n, "%s", q == SS_R_OFF ? ss_reason_text(SS_REASON_OFF) : "the game is busy");
            return SS_UI_ENGINE_REFUSED;
        }
        return SS_UI_ENGINE_STARTED;
    }
    if (!start_reader(j)) {
        job_end();
        snprintf(why, why_n, "no thread to read the file");
        return SS_UI_ENGINE_REFUSED;
    }
    return SS_UI_ENGINE_STARTED;
}

/* SAVESTATES=0: the menu still says why */
static int engine_off(const ss_ui_request* req, char* why, unsigned why_n, void* user)
{
    (void)req;
    avail(0, why, why_n, user);
    return SS_UI_ENGINE_REFUSED;
}

/* ---------------------------------------------------------------------------
 * Setup
 * -----------------------------------------------------------------------*/
static int parse_slot(const char* v)
{
    if (!v || !*v) return -1;
    if (!_stricmp(v, "q") || !_stricmp(v, "quick")) return SS_UI_QUICK;
    char* end;
    const long n = strtol(v, &end, 10);
    return (*end == 0 && n >= 0 && n <= SS_UI_SLOTS) ? (int)n : -2;   /* -2: not a slot number (a path) */
}

/* the exe's link stamp: the build id's last part */
static void exe_stamp(char* b, size_t n)
{
    const uint8_t* base = (const uint8_t*)GetModuleHandleA(NULL);
    const IMAGE_DOS_HEADER* d = (const IMAGE_DOS_HEADER*)base;
    if (!base || d->e_magic != IMAGE_DOS_SIGNATURE) { snprintf(b, n, "?"); return; }
    const IMAGE_NT_HEADERS* nt = (const IMAGE_NT_HEADERS*)(base + d->e_lfanew);
    snprintf(b, n, "%08lX-%08lX", (unsigned long)nt->FileHeader.TimeDateStamp,
             (unsigned long)nt->OptionalHeader.SizeOfImage);
}

/* What a write cut short left in the folder (the game was killed, or the
 * final rename failed twice -- ss_file_write keeps the new .tmp then): a
 * complete .tmp whose slot file is missing becomes the slot file; any other
 * .tmp (and a thumbnail's) older than two minutes is removed -- a younger one
 * may be another instance's write in progress. */
int ss_slots_sweep(void)
{
    FILETIME now;
    GetSystemTimeAsFileTime(&now);
    const uint64_t t_now = ((uint64_t)now.dwHighDateTime << 32) | now.dwLowDateTime;
    int done = 0;
    for (int k = 0; k <= SS_UI_UNDO; k++) {
        static const char* const k_ext[2] = { ".p3ss.tmp", ".png.tmp" };
        for (int x = 0; x < 2; x++) {
            char tmp[MAX_PATH * 2], path[MAX_PATH * 2];
            WIN32_FILE_ATTRIBUTE_DATA a;
            if (!ss_slots_path(k, k_ext[x], tmp, sizeof tmp) || !GetFileAttributesExA(tmp, GetFileExInfoStandard, &a))
                continue;
            if (x == 0 && ss_slots_path(k, NULL, path, sizeof path) &&
                GetFileAttributesA(path) == INVALID_FILE_ATTRIBUTES) {
                p3ss_hdr* h = (p3ss_hdr*)malloc(sizeof *h);
                char why[200] = "";
                const int whole = h && ss_file_read_header(tmp, h, why, sizeof why, NULL) == SS_OK;
                free(h);
                if (whole && MoveFileExA(tmp, path, MOVEFILE_WRITE_THROUGH)) {
                    logf_("[ss-slots] %s: a complete save state left as %s -- it is the slot's file again\n", path, tmp);
                    done++;
                    continue;
                }
            }
            const uint64_t t = ((uint64_t)a.ftLastWriteTime.dwHighDateTime << 32) | a.ftLastWriteTime.dwLowDateTime;
            if (t_now > t && t_now - t > 120ull * 10000000ull && DeleteFileA(tmp)) {
                logf_("[ss-slots] removed %s, left by a write that did not finish\n", tmp);
                done++;
            }
        }
    }
    return done;
}

void ss_slots_init(const ss_slots_host* host)
{
    if (InterlockedCompareExchange(&s_inited, 1, 0) != 0) return;
    if (host) s_host = *host;
    /* the folder: SS_DIR, else savestates.ini dir (default savestates) + the title id */
    if (!getenv("SS_DIR") || !*getenv("SS_DIR")) {
        const char* d = ss_ui_cfg("dir");
        char dir[MAX_PATH * 2];
        snprintf(dir, sizeof dir, "%s%s%s", d && *d ? d : "savestates", s_host.title_id && *s_host.title_id ? "\\" : "",
                 s_host.title_id ? s_host.title_id : "");
        ss_ui_set_dir(dir);
    }
    /* settings */
    const char* c = ss_ui_cfg("compression");
    if (c && *c) {
        const int k = ss_file_codec_parse(c);
        if (k >= 0) s_codec = k;
        else logf_("[ss-slots] savestates.ini compression = %s: expected xpress_huff, xpress or none\n", c);
    }
    s_thumb_on = ss_ui_cfg_int("thumbnail", 1) != 0;
    s_give_up_s = ss_ui_cfg_num("give_up_s", 3.0);
    if (!(s_give_up_s >= 0.2 && s_give_up_s <= 60.0)) s_give_up_s = 3.0;
    s_backup = ss_ui_cfg_int("backup_before_load", 1) != 0;
    /* what files are checked against */
    if (s_host.title_id) snprintf(s_id.title_id, sizeof s_id.title_id, "%s", s_host.title_id);
    if (s_host.disc_ver) snprintf(s_id.disc_ver, sizeof s_id.disc_ver, "%s", s_host.disc_ver);
    char stamp[40];
    exe_stamp(stamp, sizeof stamp);
    snprintf(s_id.build_id, sizeof s_id.build_id, "%.44s | %s", s_host.build_text ? s_host.build_text : "?", stamp);
    if (s_host.spu_table) s_id.spu_table_hash = s_host.spu_table();
    /* the build policy (M7b, design 5.4): another build's state loads, with a warning, when the
     * game, every section's layout, the SPU table and (the load's own check) every continuation
     * agree; build_check = 1 (savestates.ini, SAVESTATES_CFG) keeps the first vertical slice's
     * rule -- this build's states only */
    s_id.check_build = ss_ui_cfg_int("build_check", 0) != 0;
    logf_("[ss-slots] build policy: %s; undo point before each load %s\n",
          s_id.check_build ? "this build's states only (build_check = 1)"
                           : "other builds' states load with a warning when their layouts agree (build_check = 0)",
          s_backup ? "on (backup_before_load = 1)" : "off (backup_before_load = 0)");
    s_id_ev = CreateEventA(NULL, TRUE, FALSE, NULL);
    s_thumb_ev = CreateEventA(NULL, TRUE, FALSE, NULL);
    HANDLE t = s_id_ev ? CreateThread(NULL, 64 * 1024, id_thread, NULL, 0, NULL) : NULL;
    if (t) CloseHandle(t);
    else if (s_id_ev) SetEvent(s_id_ev);

    ss_ui_set_slot_reader(ss_slots_read_info, NULL);
    ss_ui_set_availability(avail, NULL);
    ss_slots_sweep();
    if (!g_ss_armed) {
        ss_ui_set_engine(engine_off, NULL);
        logf_("[ss-slots] save states are off: the Save / Load menus are greyed%s\n",
              getenv("SS_LOAD") ? "; SS_LOAD ignored" : "");
        return;
    }
    ss_ui_set_engine(engine, NULL);
    ss_add_check(SS_REASON_WRITING, writing_check);
    logf_("[ss-slots] slots in %s (%s, thumbnails %s, give up after %.1f s; settings: %s); build id '%s'\n",
          ss_ui_dir(), ss_file_codec_name(s_codec), s_thumb_on ? "on" : "off", s_give_up_s,
          ss_ui_cfg_file()[0] ? ss_ui_cfg_file() : "defaults (no savestates.ini)", s_id.build_id);

    const char* sv = getenv("SS_SAVE_SLOT");
    if (sv && *sv) {
        char b[96];
        snprintf(b, sizeof b, "%s", sv);
        int bad = 0;
        char* ctx = NULL;
        for (char* tok = strtok_s(b, ", ", &ctx); tok && s_save_at_n < 16; tok = strtok_s(NULL, ", ", &ctx)) {
            const int k = parse_slot(tok);
            if (k >= 0) s_save_at_slot[s_save_at_n++] = k;
            else bad = 1;
        }
        if (s_save_at_n > 0 && !bad) {
            ss_set_save_at_sink(save_at_sink);
            logf_("[ss-slots] SS_SAVE_SLOT=%s: SS_SAVE_AT captures are written to these slots, in time order\n", sv);
        } else {
            s_save_at_n = 0;
            logf_("[ss-slots] SS_SAVE_SLOT=%s: expected slot numbers (0-%d) or q, comma-separated\n", sv, SS_UI_SLOTS);
        }
    }
    const char* lv = getenv("SS_LOAD");
    if (lv && *lv) {
        slot_job* j = &s_job;
        memset(j, 0, sizeof *j);
        j->op = SS_UI_OP_LOAD;
        j->origin = ORIGIN_LAUNCH;
        j->t_req = now_ms();
        const int k = parse_slot(lv);
        j->slot = k >= 0 ? k : -1;
        if (k >= 0) ss_slots_path(k, NULL, j->path, sizeof j->path);
        else if (!GetFullPathNameA(lv, (DWORD)sizeof j->path, j->path, NULL)) snprintf(j->path, sizeof j->path, "%s", lv);
        InterlockedExchange(&s_busy, JOB_LOAD);
        logf_("[ss-slots] SS_LOAD=%s: %s is read now and loaded at the game's first frame\n", lv, j->path);
        if (!start_reader(j)) {
            job_end();
            logf_("[ss] SS_LOAD: no thread to read %s\n", j->path);
            if (s_launch_hook) s_launch_hook(0, "no thread to read the file");
        }
    }
}

#else /* !_WIN32 */

void ss_slots_init(const ss_slots_host* host) { (void)host; }
int  ss_slots_path(int slot, const char* ext, char* buf, size_t n) { (void)slot; (void)ext; (void)buf; (void)n; return 0; }
int  ss_slots_busy(void) { return 0; }
int  ss_slots_wait_written(unsigned max_ms) { (void)max_ms; return 1; }
int  ss_slots_sweep(void) { return 0; }
int  ss_slots_read_info(int slot, ss_slot_info* info, void* user) { (void)slot; (void)user; info->used = 0; return 0; }
int  ss_slots_identity(ss_file_identity* out) { if (out) memset(out, 0, sizeof *out); return 1; }
void ss_slots_set_launch_hook(void (*fn)(int ok, const char* what)) { (void)fn; }
void ss_slots_fmt_play(uint64_t ms, char* b, size_t n) { snprintf(b, n, "%llu", (unsigned long long)(ms / 1000u)); }
int  ss_slots_undo_write(const ss_image* img, const ss_file_meta* meta, ss_file_stats* st, char* why, size_t why_n)
{ (void)img; (void)meta; (void)st; if (why && why_n) snprintf(why, why_n, "slot files are Windows only"); return SS_E_STATE; }
void ss_slots_undo_settle(int loaded) { (void)loaded; }

#endif
