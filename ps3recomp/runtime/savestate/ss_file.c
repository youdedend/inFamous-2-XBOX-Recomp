/*
 * ps3recomp - save-state slot files: the P3SS v1 container (see ss_file.h)
 *
 * The codec is the Windows Compression API in raw mode (cabinet.dll, loaded on
 * first use: an OS component, nothing linked, nothing shipped). One
 * compressor / decompressor handle per worker thread (a handle is not
 * thread-safe). Writing compresses ahead on workers into a ring of slots and
 * the caller's thread writes them out in order; reading maps the file and
 * decompresses every chunk on workers straight into the raw image.
 */
#include "ss_file.h"
#include "../platform/win32_compat.h"
#include "../platform/host_placement.h"   /* the codec pool runs on every core (HOST_PLACEMENT) */

#include <stddef.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

#ifdef _WIN32
#  include <windows.h>
#endif

#if defined(__cplusplus) || (defined(__STDC_VERSION__) && __STDC_VERSION__ >= 201112L)
_Static_assert(sizeof(p3ss_sec) == 56, "p3ss_sec is 56 bytes");
_Static_assert(sizeof(p3ss_chunk) == 24, "p3ss_chunk is 24 bytes");
_Static_assert(offsetof(p3ss_hdr, sec) == 448, "p3ss_hdr.sec at 448");
_Static_assert(sizeof(p3ss_hdr) == P3SS_HDR_SIZE, "p3ss_hdr is 4096 bytes");
#endif

#define FNV64_INIT 1469598103934665603ull
static uint64_t fnv64(uint64_t h, const void* p, size_t n)
{
    const uint8_t* b = (const uint8_t*)p;
    for (size_t i = 0; i < n; i++) { h ^= b[i]; h *= 1099511628211ull; }
    return h;
}

static double now_ms(void)
{
#ifdef _WIN32
    static LARGE_INTEGER f;
    LARGE_INTEGER c;
    if (!f.QuadPart) QueryPerformanceFrequency(&f);
    QueryPerformanceCounter(&c);
    return (double)c.QuadPart * 1000.0 / (double)f.QuadPart;
#else
    return (double)clock() * 1000.0 / CLOCKS_PER_SEC;
#endif
}

#define FAIL(e, sw, ...) do { if (why && why_n) snprintf(why, why_n, __VA_ARGS__); \
                              if (short_why) *short_why = (sw); return (e); } while (0)

/* ---------------------------------------------------------------------------
 * Names
 * -----------------------------------------------------------------------*/
static const char* const k_codec[P3SS_CODEC__N] = { "none", "xpress", "xpress_huff" };
const char* ss_file_codec_name(int c) { return (c >= 0 && c < P3SS_CODEC__N) ? k_codec[c] : "?"; }
int ss_file_codec_parse(const char* s)
{
    if (!s) return -1;
    for (int i = 0; i < P3SS_CODEC__N; i++) if (!_stricmp(s, k_codec[i])) return i;
    if (!_stricmp(s, "xpress-huff") || !_stricmp(s, "huff")) return P3SS_CODEC_XPRESS_HUFF;
    if (!_stricmp(s, "0") || !_stricmp(s, "off")) return P3SS_CODEC_NONE;
    return -1;
}

static const char* const k_mode[P3SS_MODE__N] = {
    "", "gameplay", "pause menu", "title menu", "movie", "cutscene", "loading" };
const char* ss_file_mode_name(uint32_t m) { return m < P3SS_MODE__N ? k_mode[m] : ""; }

/* ---------------------------------------------------------------------------
 * The Compression API (cabinet.dll)
 * -----------------------------------------------------------------------*/
#ifdef _WIN32
typedef BOOL (WINAPI *cz_create_fn)(DWORD, void*, void**);
typedef BOOL (WINAPI *cz_run_fn)(void*, LPCVOID, SIZE_T, PVOID, SIZE_T, SIZE_T*);
typedef BOOL (WINAPI *cz_close_fn)(void*);
static struct {
    volatile LONG state;              /* 0 not loaded, 1 loading, 2 ok, 3 unavailable */
    cz_create_fn  create_c, create_d;
    cz_run_fn     compress, decompress;
    cz_close_fn   close_c, close_d;
} s_cz;

static int cz_load(void)
{
    for (;;) {
        const LONG st = s_cz.state;
        if (st == 2) return 1;
        if (st == 3) return 0;
        if (st == 0 && InterlockedCompareExchange(&s_cz.state, 1, 0) == 0) break;
        Sleep(0);
    }
    HMODULE m = LoadLibraryA("cabinet.dll");
    if (m) {
        s_cz.create_c = (cz_create_fn)(void*)GetProcAddress(m, "CreateCompressor");
        s_cz.create_d = (cz_create_fn)(void*)GetProcAddress(m, "CreateDecompressor");
        s_cz.compress = (cz_run_fn)(void*)GetProcAddress(m, "Compress");
        s_cz.decompress = (cz_run_fn)(void*)GetProcAddress(m, "Decompress");
        s_cz.close_c = (cz_close_fn)(void*)GetProcAddress(m, "CloseCompressor");
        s_cz.close_d = (cz_close_fn)(void*)GetProcAddress(m, "CloseDecompressor");
    }
    const int ok = m && s_cz.create_c && s_cz.create_d && s_cz.compress && s_cz.decompress && s_cz.close_c &&
                   s_cz.close_d;
    InterlockedExchange(&s_cz.state, ok ? 2 : 3);
    return ok;
}

enum { CZ_ALG_XPRESS = 3, CZ_ALG_XPRESS_HUFF = 4, CZ_RAW = 1 << 29 };   /* compressapi.h */
static DWORD cz_alg(int codec) { return (codec == P3SS_CODEC_XPRESS ? CZ_ALG_XPRESS : CZ_ALG_XPRESS_HUFF) | CZ_RAW; }
#endif

/* ---------------------------------------------------------------------------
 * Workers
 * -----------------------------------------------------------------------*/
static int cpu_count(void)
{
#ifdef _WIN32
#ifdef PS3RECOMP_UWP
    SYSTEM_INFO si;
    GetNativeSystemInfo(&si);
    return si.dwNumberOfProcessors ? (int)si.dwNumberOfProcessors : 4;
#else
    DWORD n = GetActiveProcessorCount(ALL_PROCESSOR_GROUPS);
    return n ? (int)n : 4;
#endif
#else
    return 4;
#endif
}

static int env_threads(void)
{
    const char* e = getenv("SS_THREADS");
    const int n = e && *e ? atoi(e) : 0;
    return n > 0 && n <= 64 ? n : 0;
}

/* ---------------------------------------------------------------------------
 * Writing
 * -----------------------------------------------------------------------*/
#ifdef _WIN32
#define WSLOTS_PER_THREAD 3
#define CZ_OUT_CAP (SS_CHUNK_BYTES + SS_CHUNK_BYTES / 8 + 4096)

typedef struct wjob {
    const ss_image* img;
    int             codec;
    uint32_t        n;                 /* chunks (the image's chunk table) */
    int             nslots;
    uint8_t**       sbuf;              /* per slot: the compressed bytes */
    uint32_t*       sn;                /* per slot: stored size */
    uint32_t*       scodec;            /* per slot: P3SS_CODEC_* */
    volatile LONG*  schunk;            /* per slot: the chunk it holds, ready; -1 none */
    LONG            next, written;     /* under lk */
    int             stop;              /* under lk */
    SRWLOCK         lk;
    CONDITION_VARIABLE cv_ready, cv_free;
    volatile LONG64 codec_us;          /* busy time, summed */
    volatile LONG   none;              /* chunks stored as they are */
    int             below_normal;
} wjob;

static DWORD WINAPI wjob_worker(LPVOID p)
{
    wjob* j = (wjob*)p;
    if (!j->below_normal) ps3_host_unplace_thread();   /* a background F5 write stays on the shared cores */
    if (j->below_normal) SetThreadPriority(GetCurrentThread(), THREAD_PRIORITY_BELOW_NORMAL);
    void* cz = NULL;
    if (j->codec != P3SS_CODEC_NONE && !s_cz.create_c(cz_alg(j->codec), NULL, &cz)) cz = NULL;
    for (;;) {
        AcquireSRWLockExclusive(&j->lk);
        while (!j->stop && j->next < (LONG)j->n && j->next >= j->written + j->nslots)
            SleepConditionVariableSRW(&j->cv_free, &j->lk, INFINITE, 0);
        if (j->stop || j->next >= (LONG)j->n) { ReleaseSRWLockExclusive(&j->lk); break; }
        const LONG i = j->next++;
        ReleaseSRWLockExclusive(&j->lk);
        const int s = (int)(i % j->nslots);
        const ss_chunk_ent* c = &j->img->chunk[i];
        const uint8_t* src = j->img->data + c->offset;
        const double t0 = now_ms();
        SIZE_T got = 0;
        int ok = 0;
        if (cz && c->size) {
            ok = s_cz.compress(cz, src, c->size, j->sbuf[s], CZ_OUT_CAP, &got) && got > 0 &&
                 (uint64_t)got * 100u < (uint64_t)c->size * 98u;            /* < 98%: else stored as is */
        }
        if (ok) { j->sn[s] = (uint32_t)got; j->scodec[s] = (uint32_t)j->codec; }
        else { j->sn[s] = c->size; j->scodec[s] = P3SS_CODEC_NONE; InterlockedIncrement(&j->none); }
        InterlockedAdd64(&j->codec_us, (LONG64)((now_ms() - t0) * 1000.0));
        AcquireSRWLockExclusive(&j->lk);
        j->schunk[s] = i;
        WakeAllConditionVariable(&j->cv_ready);
        ReleaseSRWLockExclusive(&j->lk);
    }
    if (cz) s_cz.close_c(cz);
    return 0;
}

static int write_all(HANDLE f, const void* p, uint64_t n, double* io_ms)
{
    const double t0 = now_ms();
    const uint8_t* b = (const uint8_t*)p;
    while (n) {
        const DWORD k = (DWORD)(n > (64u << 20) ? (64u << 20) : n);
        DWORD wr = 0;
        if (!WriteFile(f, b, k, &wr, NULL) || wr != k) return 0;
        b += k;
        n -= k;
    }
    if (io_ms) *io_ms += now_ms() - t0;
    return 1;
}

static uint64_t file_pos(HANDLE f)
{
    LARGE_INTEGER z, p;
    z.QuadPart = 0;
    return SetFilePointerEx(f, z, &p, FILE_CURRENT) ? (uint64_t)p.QuadPart : 0;
}

/* MoveFileEx(REPLACE_EXISTING | WRITE_THROUGH), retried for ~2 s; GetLastError
 * is the last attempt's. */
static int move_retry(const char* from, const char* to)
{
    for (int k = 0;; k++) {
        if (MoveFileExA(from, to, MOVEFILE_REPLACE_EXISTING | MOVEFILE_WRITE_THROUGH)) return 1;
        const DWORD le = GetLastError();
        if (k >= 20 || le == ERROR_FILE_NOT_FOUND || le == ERROR_PATH_NOT_FOUND) { SetLastError(le); return 0; }
        Sleep(100);
    }
}

static void copy_str(char* d, size_t cap, const char* s)
{
    size_t k = 0;
    for (; s && s[k] && k + 1 < cap; k++) d[k] = s[k];
    for (; k < cap; k++) d[k] = 0;
}
#endif

uint64_t ss_file_image_spu_table(const ss_image* img)
{
    ss_reader r;
    uint64_t v = 0;
    if (!img || ss_reader_open(&r, img, SS_FOURCC('S', 'P', 'U', 'C')) != SS_OK) return 0;
    return ss_read_u64(&r, "image_table", &v) == SS_OK ? v : 0;
}

int ss_file_write(const char* path, const ss_image* img, const ss_file_meta* meta, const ss_file_wopts* o,
                  ss_file_stats* st, char* why, size_t why_n)
{
    const char** short_why = NULL;
    ss_file_stats dummy;
    if (!st) st = &dummy;
    memset(st, 0, sizeof *st);
    if (!path || !img || !img->sealed || !img->sec) FAIL(SS_E_STATE, "", "no sealed image to write");
#ifndef _WIN32
    (void)meta; (void)o;
    FAIL(SS_E_STATE, "", "slot files are Windows only");
#else
    const double t_start = now_ms();
    const ss_img_hdr* ih = &img->hdr;
    if (ih->nsections >= P3SS_SEC_MAX) FAIL(SS_E_ARG, "", "%u sections: more than a slot file holds", ih->nsections);
    int codec = o ? o->codec : P3SS_CODEC_XPRESS_HUFF;
    if (codec < 0 || codec >= P3SS_CODEC__N) codec = P3SS_CODEC_XPRESS_HUFF;
    if (codec != P3SS_CODEC_NONE && !cz_load()) codec = P3SS_CODEC_NONE;   /* (no cabinet.dll: stored) */
    int threads = o && o->threads > 0 ? o->threads : env_threads();
    if (threads <= 0) { threads = cpu_count() / 2; if (threads > 6) threads = 6; }
    if (threads < 1) threads = 1;
    if (codec == P3SS_CODEC_NONE) threads = 1;

    /* the header, filled as the file is written */
    p3ss_hdr* h = (p3ss_hdr*)calloc(1, sizeof *h);
    if (!h) FAIL(SS_E_NOMEM, "", "out of memory");
    memcpy(h->magic, P3SS_MAGIC, 8);
    h->format_version = P3SS_VERSION;
    h->header_size = P3SS_HDR_SIZE;
    ss_time_info ti;
    memset(&ti, 0, sizeof ti);
    (void)ss_time_read(img, &ti);
    if (meta) {
        copy_str(h->title_id, sizeof h->title_id, meta->title_id);
        copy_str(h->disc_ver, sizeof h->disc_ver, meta->disc_ver);
        memcpy(h->eboot_sha1, meta->eboot_sha1, 20);
        h->spu_table_hash = meta->spu_table_hash;
        h->cont_hash = meta->cont_hash;
        copy_str(h->build_id, sizeof h->build_id, meta->build_id);
        h->aspect = meta->aspect;
        h->hud = meta->hud; h->lod = meta->lod; h->fmv = meta->fmv;
        h->guest_time_scale = meta->guest_time_scale;
        h->created_unix_ms = meta->created_unix_ms;
        h->tz_min = meta->tz_min;
        h->play_time_ms = meta->play_time_ms;
        h->guest_time_ns = meta->guest_time_ns;
        h->flip_count = meta->flip_count;
        h->game_mode = meta->game_mode;
        copy_str(h->mission, sizeof h->mission, meta->mission);
        copy_str(h->label, sizeof h->label, meta->label);
        h->slot = meta->slot;
        h->pause_us = meta->pause_us;
    } else {
        h->slot = ~0u;
    }
    if (!h->spu_table_hash) h->spu_table_hash = ss_file_image_spu_table(img);
    if (!h->created_unix_ms) h->created_unix_ms = ti.unix_ms ? ti.unix_ms : ih->created_unix_ms;
    if (!h->play_time_ms) h->play_time_ms = ti.play_ms;
    if (!h->guest_time_ns) h->guest_time_ns = ti.guest_ns;
    if (!h->flip_count) h->flip_count = ti.flip_count;
    h->layout_hash = ih->layout_hash;
    h->img_nsections = ih->nsections;
    h->img_nchunks = ih->nchunks;
    h->chunk_bytes = ih->chunk_bytes;
    h->img_data_off = ih->data_off;
    h->img_data_size = ih->data_size;
    h->codec = (uint32_t)codec;

    char tmp[MAX_PATH * 2], bak[MAX_PATH * 2];
    snprintf(tmp, sizeof tmp, "%s.tmp", path);
    snprintf(bak, sizeof bak, "%s.bak", path);
    HANDLE f = CreateFileA(tmp, GENERIC_WRITE, 0, NULL, CREATE_ALWAYS,
                           FILE_ATTRIBUTE_NORMAL | FILE_FLAG_SEQUENTIAL_SCAN, NULL);
    if (f == INVALID_HANDLE_VALUE) {
        const DWORD e = GetLastError();
        free(h);
        FAIL(SS_E_IO, "", "cannot create %s (error %lu)", tmp, (unsigned long)e);
    }

    /* the job: worker threads compress ahead into nslots buffers */
    wjob j;
    memset(&j, 0, sizeof j);
    j.img = img;
    j.codec = codec;
    j.n = ih->nchunks;
    j.nslots = threads * WSLOTS_PER_THREAD;
    j.below_normal = o ? o->below_normal : 1;
    InitializeSRWLock(&j.lk);
    InitializeConditionVariable(&j.cv_ready);
    InitializeConditionVariable(&j.cv_free);
    j.sbuf = (uint8_t**)calloc((size_t)j.nslots, sizeof *j.sbuf);
    j.sn = (uint32_t*)calloc((size_t)j.nslots, sizeof *j.sn);
    j.scodec = (uint32_t*)calloc((size_t)j.nslots, sizeof *j.scodec);
    j.schunk = (volatile LONG*)calloc((size_t)j.nslots, sizeof *j.schunk);
    p3ss_chunk* tab = (p3ss_chunk*)calloc((size_t)(ih->nchunks ? ih->nchunks : 1), sizeof *tab);
    int ok = j.sbuf && j.sn && j.scodec && j.schunk && tab;
    for (int s = 0; ok && s < j.nslots; s++) {
        j.schunk[s] = -1;
        ok = (j.sbuf[s] = (uint8_t*)malloc(codec == P3SS_CODEC_NONE ? 16 : CZ_OUT_CAP)) != NULL;
    }
    HANDLE th[64];
    int nth = 0;
    double io_ms = 0, wait_thumb = 0;
    int err = SS_OK;
    char ebuf[200] = "";
    static const uint8_t k_zero[P3SS_HDR_SIZE];
    if (!ok) { err = SS_E_NOMEM; snprintf(ebuf, sizeof ebuf, "out of memory"); }

    /* the header's place, then the image's own metadata (its header and tables) */
    if (!err && !write_all(f, k_zero, P3SS_HDR_SIZE, &io_ms)) err = SS_E_IO;
    if (!err) {
        h->img_meta_off = P3SS_HDR_SIZE;
        const uint64_t ns = (uint64_t)ih->nsections * sizeof(ss_sec_ent), nc = (uint64_t)ih->nchunks * sizeof(ss_chunk_ent);
        h->img_meta_size = sizeof *ih + ns + nc;
        if (!write_all(f, ih, sizeof *ih, &io_ms) || !write_all(f, img->sec, ns, &io_ms) ||
            !write_all(f, img->chunk, nc, &io_ms) ||
            !write_all(f, k_zero, (8 - (h->img_meta_size & 7)) & 7, &io_ms))   /* 8-aligned from here */
            err = SS_E_IO;
    }
    for (int t = 0; !err && t < threads && t < 64; t++) {
        th[nth] = CreateThread(NULL, 256 * 1024, wjob_worker, &j, 0, NULL);
        if (th[nth]) nth++;
    }
    if (!err && !nth) { err = SS_E_NOMEM; snprintf(ebuf, sizeof ebuf, "no worker thread"); }

    /* in order: each section's chunks, then its chunk table */
    uint32_t nsec = 0;
    for (uint32_t si = 0; !err && si < ih->nsections; si++) {
        const ss_sec_ent* se = &img->sec[si];
        p3ss_sec* ps = &h->sec[nsec++];
        ps->fourcc = se->fourcc;
        ps->version = se->version;
        ps->layout_hash = se->layout_hash;
        ps->raw = se->size;
        ps->codec = (uint32_t)codec;
        ps->flags = se->flags & 0xFFFFu;
        ps->nchunks = se->nchunks;
        const uint64_t start = file_pos(f);
        for (uint32_t c = se->chunk0; !err && c < se->chunk0 + se->nchunks; c++) {
            const int s = (int)(c % (uint32_t)j.nslots);
            AcquireSRWLockExclusive(&j.lk);
            while (j.schunk[s] != (LONG)c) SleepConditionVariableSRW(&j.cv_ready, &j.lk, INFINITE, 0);
            ReleaseSRWLockExclusive(&j.lk);
            const ss_chunk_ent* ce = &img->chunk[c];
            p3ss_chunk* pc = &tab[c];
            pc->off = file_pos(f);
            pc->stored = j.sn[s];
            pc->raw = ce->size;
            pc->crc32c = ce->crc;
            pc->codec = j.scodec[s];
            const void* bytes = pc->codec == P3SS_CODEC_NONE ? (const void*)(img->data + ce->offset) : j.sbuf[s];
            if (!write_all(f, bytes, pc->stored, &io_ms)) err = SS_E_IO;
            st->raw_bytes += ce->size;
            st->chunks++;
            AcquireSRWLockExclusive(&j.lk);
            j.schunk[s] = -1;
            j.written++;
            WakeAllConditionVariable(&j.cv_free);
            ReleaseSRWLockExclusive(&j.lk);
        }
        if (err) break;
        ps->offset = file_pos(f);
        const uint64_t tn = (uint64_t)se->nchunks * sizeof(p3ss_chunk);
        ps->crc32c = ss_crc32c(0, &tab[se->chunk0], (size_t)tn);
        if (tn && !write_all(f, &tab[se->chunk0], tn, &io_ms)) err = SS_E_IO;
        ps->stored = file_pos(f) - start;
    }
    AcquireSRWLockExclusive(&j.lk);
    j.stop = 1;
    WakeAllConditionVariable(&j.cv_free);
    ReleaseSRWLockExclusive(&j.lk);
    if (nth) WaitForMultipleObjects((DWORD)nth, th, TRUE, INFINITE);
    for (int t = 0; t < nth; t++) CloseHandle(th[t]);
    if (err == SS_E_IO && !ebuf[0]) snprintf(ebuf, sizeof ebuf, "cannot write %s (error %lu)", tmp, (unsigned long)GetLastError());

    /* the thumbnail: a FILE section (one chunk, stored), if the caller has one */
    if (!err && o && o->thumb && nsec < P3SS_SEC_MAX) {
        const void* png = NULL;
        size_t pn = 0;
        const double t0 = now_ms();
        const int have = o->thumb(o->thumb_user, &png, &pn);
        wait_thumb = now_ms() - t0;
        if (have && png && pn && pn < (64u << 20)) {
            p3ss_sec* ps = &h->sec[nsec++];
            memset(ps, 0, sizeof *ps);
            ps->fourcc = P3SS_THMB;
            ps->version = 1;
            ps->raw = pn;
            ps->codec = P3SS_CODEC_NONE;
            ps->flags = P3SS_SF_FILE | SS_SEC_OPTIONAL | SS_SEC_INFO;
            ps->nchunks = 1;
            const uint64_t start = file_pos(f);
            p3ss_chunk pc;
            memset(&pc, 0, sizeof pc);
            pc.off = start;
            pc.stored = pc.raw = (uint32_t)pn;
            pc.crc32c = ss_crc32c(0, png, pn);
            pc.codec = P3SS_CODEC_NONE;
            ps->offset = start + pn;
            ps->crc32c = ss_crc32c(0, &pc, sizeof pc);
            if (!write_all(f, png, pn, &io_ms) || !write_all(f, &pc, sizeof pc, &io_ms)) err = SS_E_IO;
            ps->stored = file_pos(f) - start;
        }
    }
    if (!err) {
        h->nsections = nsec;
        h->file_size = file_pos(f);
        h->write_ms = (uint32_t)(now_ms() - t_start);
        h->header_crc32c = 0;
        h->header_crc32c = ss_crc32c(0, h, sizeof *h);
        LARGE_INTEGER z;
        z.QuadPart = 0;
        if (!SetFilePointerEx(f, z, NULL, FILE_BEGIN) || !write_all(f, h, sizeof *h, &io_ms)) err = SS_E_IO;
        const double t0 = now_ms();
        if (!err && !FlushFileBuffers(f)) err = SS_E_IO;
        io_ms += now_ms() - t0;
        if (err && !ebuf[0]) snprintf(ebuf, sizeof ebuf, "cannot write %s (error %lu)", tmp, (unsigned long)GetLastError());
    }
    st->file_bytes = h->file_size;
    CloseHandle(f);
    int keep_tmp = 0;
    if (!err) {
        /* old -> .bak, then .tmp -> path; each rename retried for ~2 s (an
         * antivirus scan, the indexer or a sync client can hold a just-closed
         * file for a moment). If the second fails the old file goes back; only
         * when that fails too is the new .tmp kept (ss_slots_init promotes a
         * complete .tmp whose slot file is missing) -- a complete .tmp is never
         * deleted once the old file has moved. */
        const int keep_bak = o ? o->keep_bak : 1;
        const int had_old = keep_bak && GetFileAttributesA(path) != INVALID_FILE_ATTRIBUTES;
        /* (file names, not paths: the reason is the window's notice too, and the folder is in the log) */
        const char* nm = strrchr(path, '\\') ? strrchr(path, '\\') + 1 : path;
        if (had_old && !move_retry(path, bak)) {
            err = SS_E_IO;
            snprintf(ebuf, sizeof ebuf, "cannot keep the old %s as .bak (error %lu)", nm, (unsigned long)GetLastError());
        }
        if (!err && !move_retry(tmp, path)) {
            const DWORD le = GetLastError();
            err = SS_E_IO;
            if (!had_old || move_retry(bak, path))
                snprintf(ebuf, sizeof ebuf, "cannot replace %s (error %lu)%s", nm, (unsigned long)le,
                         GetFileAttributesA(path) != INVALID_FILE_ATTRIBUTES ? "; the slot keeps its previous state"
                                                                             : "");
            else {
                keep_tmp = 1;
                snprintf(ebuf, sizeof ebuf, "cannot replace %s (error %lu); the new state stays in %s.tmp and the"
                         " previous one in %s.bak", nm, (unsigned long)le, nm, nm);
            }
        }
    }
    if (err && !keep_tmp) DeleteFileA(tmp);
    for (int s = 0; j.sbuf && s < j.nslots; s++) free(j.sbuf[s]);
    free(j.sbuf); free(j.sn); free(j.scodec); free((void*)j.schunk); free(tab);
    st->threads = nth;
    st->stored_none = (uint32_t)j.none;
    st->ms_codec = (double)j.codec_us / 1000.0;
    st->ms_io = io_ms;
    st->ms_wait_thumb = wait_thumb;
    st->ms_total = now_ms() - t_start;
    st->ratio = st->raw_bytes ? (double)st->file_bytes / (double)st->raw_bytes : 1.0;
    free(h);
    if (err) {
        if (why && why_n) snprintf(why, why_n, "%s", ebuf[0] ? ebuf : ss_strerror(err));
        return err;
    }
    return SS_OK;
#endif
}

/* ---------------------------------------------------------------------------
 * The header and the compatibility checks
 * -----------------------------------------------------------------------*/
static int is_zero(const void* p, size_t n)
{
    const uint8_t* b = (const uint8_t*)p;
    for (size_t i = 0; i < n; i++) if (b[i]) return 0;
    return 1;
}

int ss_file_parse_header(const void* buf, uint64_t file_size, p3ss_hdr* h, char* why, size_t why_n,
                         const char** short_why)
{
    if (short_why) *short_why = "";
    if (!buf || !h) FAIL(SS_E_ARG, "damaged", "no header");
    memcpy(h, buf, sizeof *h);
    if (memcmp(h->magic, P3SS_MAGIC, 8)) FAIL(SS_E_CORRUPT, "not a save state", "not a save-state file");
    if (h->format_version != P3SS_VERSION || h->header_size != P3SS_HDR_SIZE)
        FAIL(SS_E_LAYOUT, "made by another build", "a save-state file of format %u (this build reads %u)",
             h->format_version, P3SS_VERSION);
    p3ss_hdr c = *h;
    c.header_crc32c = 0;
    if (ss_crc32c(0, &c, sizeof c) != h->header_crc32c)
        FAIL(SS_E_CORRUPT, "damaged", "the file is damaged (its header fails its CRC)");
    if (file_size && h->file_size != file_size)
        FAIL(SS_E_CORRUPT, "damaged", "the file is damaged (%llu bytes, its header says %llu: cut short?)",
             (unsigned long long)file_size, (unsigned long long)h->file_size);
    if (h->nsections > P3SS_SEC_MAX || h->img_nsections > h->nsections || h->img_nsections >= SS_SECTION_MAX ||
        h->img_nchunks > SS_CHUNK_MAX || h->chunk_bytes == 0 || h->chunk_bytes > SS_CHUNK_BYTES)
        FAIL(SS_E_CORRUPT, "damaged", "the file is damaged (its section table is out of bounds)");
    /* the image's layout hash is the one its sections add up to */
    uint64_t lh = FNV64_INIT;
    for (uint32_t i = 0; i < h->img_nsections; i++) {
        const p3ss_sec* s = &h->sec[i];
        if (s->flags & P3SS_SF_FILE) FAIL(SS_E_CORRUPT, "damaged", "the file is damaged (section %u)", i);
        if (s->flags & SS_SEC_INFO) continue;
        lh = fnv64(lh, &s->fourcc, 4);
        lh = fnv64(lh, &s->layout_hash, 8);
    }
    if (lh != h->layout_hash) FAIL(SS_E_CORRUPT, "damaged", "the file is damaged (its section layouts)");
    h->title_id[sizeof h->title_id - 1] = 0;
    h->disc_ver[sizeof h->disc_ver - 1] = 0;
    h->build_id[sizeof h->build_id - 1] = 0;
    h->mission[sizeof h->mission - 1] = 0;
    h->label[sizeof h->label - 1] = 0;
    return SS_OK;
}

int ss_file_read_header(const char* path, p3ss_hdr* h, char* why, size_t why_n, const char** short_why)
{
    if (short_why) *short_why = "";
#ifndef _WIN32
    (void)path; (void)h;
    FAIL(SS_E_STATE, "unavailable", "slot files are Windows only");
#else
    HANDLE f = CreateFileA(path, GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_DELETE, NULL, OPEN_EXISTING,
                           FILE_ATTRIBUTE_NORMAL, NULL);
    if (f == INVALID_HANDLE_VALUE) {
        const DWORD e = GetLastError();
        if (e == ERROR_FILE_NOT_FOUND || e == ERROR_PATH_NOT_FOUND) FAIL(SS_E_NOT_FOUND, "empty", "no such file");
        FAIL(SS_E_IO, "unreadable", "cannot open %s (error %lu)", path, (unsigned long)e);
    }
    LARGE_INTEGER sz;
    uint8_t buf[P3SS_HDR_SIZE];
    DWORD rd = 0;
    const int ok = GetFileSizeEx(f, &sz) && ReadFile(f, buf, sizeof buf, &rd, NULL);
    CloseHandle(f);
    if (!ok) FAIL(SS_E_IO, "unreadable", "cannot read %s", path);
    if (rd < sizeof buf) {
        if (rd >= 8 && !memcmp(buf, P3SS_MAGIC, 8)) FAIL(SS_E_CORRUPT, "damaged", "the file is damaged (cut short)");
        FAIL(SS_E_CORRUPT, "not a save state", "not a save-state file");
    }
    return ss_file_parse_header(buf, (uint64_t)sz.QuadPart, h, why, why_n, short_why);
#endif
}

uint64_t ss_file_build_layout_hash(const p3ss_hdr* h)
{
    uint64_t lh = FNV64_INIT;
    for (uint32_t i = 0; h && i < h->img_nsections; i++) {
        const p3ss_sec* s = &h->sec[i];
        if (s->flags & SS_SEC_INFO) continue;
        const ss_section_ops* o = ss_section_find(s->fourcc);
        const uint64_t mine = o ? ss_section_layout_hash(o) : 0;
        lh = fnv64(lh, &s->fourcc, 4);
        lh = fnv64(lh, &mine, 8);
    }
    return lh;
}

/* "<text> | 6AE06214-0A5BC000": the link stamp (the first hex number after
 * the last " | "); 0 = none. */
static int build_stamp(const char* id, unsigned long* out)
{
    const char* bar = NULL;
    for (const char* p = id; p && (p = strstr(p, " | ")) != NULL; p += 3) bar = p;
    if (!bar) return 0;
    char* end;
    const unsigned long v = strtoul(bar + 3, &end, 16);
    if (end == bar + 3 || (*end != '-' && *end != 0)) return 0;
    *out = v;
    return 1;
}

int ss_file_build_order(const char* a, const char* b)
{
    unsigned long x = 0, y = 0;
    if (!build_stamp(a, &x) || !build_stamp(b, &y) || x == y) return 0;
    return x < y ? -1 : 1;
}

int ss_file_check_compat(const p3ss_hdr* h, const ss_file_identity* id, char* why, size_t why_n,
                         const char** short_why)
{
    return ss_file_check_compat_ex(h, id, why, why_n, short_why, NULL);
}

int ss_file_check_compat_ex(const p3ss_hdr* h, const ss_file_identity* id, char* why, size_t why_n,
                            const char** short_why, uint32_t* warn)
{
    if (short_why) *short_why = "";
    if (warn) *warn = 0;
    if (!h) FAIL(SS_E_ARG, "damaged", "no header");
    if (!id) return SS_OK;
    if (id->title_id[0] && strncmp(h->title_id, id->title_id, sizeof h->title_id))
        FAIL(SS_E_STATE, "another game", "this save state is of another game (%.11s; this is %.11s)",
             h->title_id[0] ? h->title_id : "unknown", id->title_id);
    if (id->disc_ver[0] && h->disc_ver[0] && strncmp(h->disc_ver, id->disc_ver, sizeof h->disc_ver))
        FAIL(SS_E_STATE, "another game version", "this save state is of another version of the game (%.7s; this"
             " build runs %.7s)", h->disc_ver, id->disc_ver);
    if (id->have_sha1 && !is_zero(h->eboot_sha1, 20) && memcmp(h->eboot_sha1, id->eboot_sha1, 20)) {
        char a[41], b[41];
        ss_file_sha1_hex(h->eboot_sha1, a);
        ss_file_sha1_hex(id->eboot_sha1, b);
        FAIL(SS_E_STATE, "another game version", "this save state was made with another EBOOT (SHA-1 %.12s..., this"
             " build runs %.12s...)", a, b);
    }
    /* another build of the port: refused only by the strict rule; else every
     * check below decides, and a pass is a warning (the M7b policy) */
    const int other_build = id->build_id[0] && strncmp(h->build_id, id->build_id, sizeof h->build_id) != 0;
    if (other_build && id->check_build)
        FAIL(SS_E_STATE, "made by another build", "this save state was made by another build of the game's port"
             " (%.63s; this is %.63s), and build_check = 1 (savestates.ini) loads only this build's",
             h->build_id[0] ? h->build_id : "unknown", id->build_id);
    for (uint32_t i = 0; i < h->img_nsections; i++) {
        const p3ss_sec* s = &h->sec[i];
        char f4[5];
        ss_fourcc_str(s->fourcc, f4);
        const ss_section_ops* o = ss_section_find(s->fourcc);
        if (!o) {
            if (s->flags & (SS_SEC_OPTIONAL | SS_SEC_INFO)) continue;
            FAIL(SS_E_LAYOUT, "another build: unknown data", "made by another build: it has a section %s this build"
                 " does not know", f4);
        }
        if (s->flags & SS_SEC_INFO) continue;
        if (o->version != s->version || ss_section_layout_hash(o) != s->layout_hash)
            FAIL(SS_E_LAYOUT, "another build: layout changed", "made by another build: section %s (%s) is laid out"
                 " differently (version %u, layout %016llX; this build: %u, %016llX)", f4, o->name ? o->name : f4,
                 s->version, (unsigned long long)s->layout_hash, o->version,
                 (unsigned long long)ss_section_layout_hash(o));
    }
    /* every section this build cannot do without is in the file (a capture
     * writes every registered one; a missing one would keep this session's
     * state past the point of no return) */
    for (int k = 0; k < ss_section_count(); k++) {
        const ss_section_ops* o = ss_section_at(k);
        if (!o || (o->flags & (SS_SEC_OPTIONAL | SS_SEC_INFO))) continue;
        uint32_t i = 0;
        while (i < h->img_nsections && h->sec[i].fourcc != o->fourcc) i++;
        if (i == h->img_nsections) {
            char f4[5];
            ss_fourcc_str(o->fourcc, f4);
            FAIL(SS_E_LAYOUT, "another build: data missing", "made by another build: it has no section %s (%s),"
                 " which this build needs", f4, o->name ? o->name : f4);
        }
    }
    if (id->spu_table_hash && h->spu_table_hash && h->spu_table_hash != id->spu_table_hash)
        FAIL(SS_E_LAYOUT, "another build: SPU code changed", "made by another build: its SPU program table differs"
             " (%016llX; this build: %016llX)", (unsigned long long)h->spu_table_hash,
             (unsigned long long)id->spu_table_hash);
    if (other_build && warn) *warn |= SS_COMPAT_OTHER_BUILD;
    return SS_OK;
}

/* ---------------------------------------------------------------------------
 * Reading
 * -----------------------------------------------------------------------*/
#ifdef _WIN32
typedef struct rjob {
    const uint8_t*    map;             /* the file */
    uint64_t          map_n;
    uint8_t*          data;            /* the raw image's data region */
    const p3ss_chunk* ch;              /* every image chunk, in the image's order */
    const ss_chunk_ent* ich;           /* the image's own chunk table */
    uint32_t          n;
    volatile LONG     next;
    volatile LONG     err;             /* the first bad chunk + 1 */
    volatile LONG     kind;            /* 1 decompress, 2 CRC, 3 size */
    volatile LONG64   codec_us;
} rjob;

static DWORD WINAPI rjob_worker(LPVOID p)
{
    rjob* j = (rjob*)p;
    ps3_host_unplace_thread();
    void* dz[P3SS_CODEC__N] = { NULL, NULL, NULL };
    for (;;) {
        const LONG i = InterlockedIncrement(&j->next) - 1;
        if (i >= (LONG)j->n || j->err) break;
        const p3ss_chunk* c = &j->ch[i];
        uint8_t* dst = j->data + j->ich[i].offset;
        const uint8_t* src = j->map + c->off;
        const double t0 = now_ms();
        int bad = 0;
        if (c->codec == P3SS_CODEC_NONE) {
            if (c->stored != c->raw) bad = 3;
            else memcpy(dst, src, c->raw);
        } else {
            if (!dz[c->codec] && !s_cz.create_d(cz_alg((int)c->codec), NULL, &dz[c->codec])) dz[c->codec] = NULL;
            SIZE_T got = 0;
            if (!dz[c->codec] || !s_cz.decompress(dz[c->codec], src, c->stored, dst, c->raw, &got) || got != c->raw)
                bad = 1;
        }
        if (!bad && ss_crc32c(0, dst, c->raw) != c->crc32c) bad = 2;
        InterlockedAdd64(&j->codec_us, (LONG64)((now_ms() - t0) * 1000.0));
        if (bad && InterlockedCompareExchange(&j->err, i + 1, 0) == 0) InterlockedExchange(&j->kind, bad);
    }
    for (int k = 0; k < P3SS_CODEC__N; k++) if (dz[k]) s_cz.close_d(dz[k]);
    return 0;
}
#endif

static int span_ok(uint64_t off, uint64_t len, uint64_t n) { return off <= n && len <= n - off; }

void ss_file_image_free(ss_file_image* fi)
{
    if (!fi) return;
#ifdef _WIN32
    if (fi->buf) VirtualFree(fi->buf, 0, MEM_RELEASE);
#else
    free(fi->buf);
#endif
    free(fi->thumb);
    memset(fi, 0, sizeof *fi);
}

int ss_file_load(const char* path, const ss_file_identity* id, int threads, ss_file_image* out,
                 ss_file_stats* st, char* why, size_t why_n, const char** short_why)
{
    ss_file_stats dummy;
    if (!st) st = &dummy;
    memset(st, 0, sizeof *st);
    if (short_why) *short_why = "";
    if (!out) FAIL(SS_E_ARG, "damaged", "no output");
    memset(out, 0, sizeof *out);
#ifndef _WIN32
    (void)path; (void)id; (void)threads;
    FAIL(SS_E_STATE, "unavailable", "slot files are Windows only");
#else
    const double t_start = now_ms();
    int e = ss_file_read_header(path, &out->hdr, why, why_n, short_why);
    if (e) return e;
    if ((e = ss_file_check_compat_ex(&out->hdr, id, why, why_n, short_why, &out->compat_warn)) != 0) return e;
    const p3ss_hdr* h = &out->hdr;
    if (!cz_load()) {
        for (uint32_t i = 0; i < h->nsections; i++)
            if (h->sec[i].codec != P3SS_CODEC_NONE) FAIL(SS_E_STATE, "unavailable", "the Windows Compression API"
                                                          " (cabinet.dll) is not available");
    }
    HANDLE f = CreateFileA(path, GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_DELETE, NULL, OPEN_EXISTING,
                           FILE_ATTRIBUTE_NORMAL | FILE_FLAG_SEQUENTIAL_SCAN, NULL);
    if (f == INVALID_HANDLE_VALUE) FAIL(SS_E_IO, "unreadable", "cannot open %s (error %lu)", path,
                                        (unsigned long)GetLastError());
    HANDLE m = CreateFileMappingA(f, NULL, PAGE_READONLY, 0, 0, NULL);
    const uint8_t* map = m ? (const uint8_t*)MapViewOfFile(m, FILE_MAP_READ, 0, 0, 0) : NULL;
    if (!map) {
        const DWORD le = GetLastError();
        if (m) CloseHandle(m);
        CloseHandle(f);
        FAIL(SS_E_IO, "unreadable", "cannot map %s (error %lu)", path, (unsigned long)le);
    }
    /* the file the header came from is replaced between the two opens (another
     * instance saving to the slot, a sync client): every bound below is the
     * header's size, so the mapping must be that size */
    LARGE_INTEGER msz;
    if (!GetFileSizeEx(f, &msz) || (uint64_t)msz.QuadPart != h->file_size) {
        UnmapViewOfFile(map);
        CloseHandle(m);
        CloseHandle(f);
        FAIL(SS_E_CORRUPT, "damaged", "%s changed while it was read (try again)", path);
    }
    const uint64_t fsz = h->file_size;
    p3ss_chunk* ch = NULL;
    uint8_t* raw = NULL;
    uint64_t raw_n = 0;
    e = SS_OK;
    char ebuf[220] = "";
    const char* sw = "damaged";
    /* the image's metadata: its own header and tables (their CRC is checked by
     * ss_image_parse at the end, over the copy) */
    ss_img_hdr ih;
    if (!span_ok(h->img_meta_off, h->img_meta_size, fsz) || h->img_meta_size < sizeof ih) {
        e = SS_E_CORRUPT; snprintf(ebuf, sizeof ebuf, "the file is damaged (the image's tables are out of bounds)");
    } else {
        memcpy(&ih, map + h->img_meta_off, sizeof ih);
        if (memcmp(ih.magic, SS_RAW_MAGIC, 8) || ih.version != SS_RAW_VERSION || ih.nsections != h->img_nsections ||
            ih.nchunks != h->img_nchunks || ih.data_off != h->img_data_off || ih.data_size != h->img_data_size ||
            ih.layout_hash != h->layout_hash || ih.sec_off != sizeof ih ||
            ih.chunk_off != ih.sec_off + (uint64_t)ih.nsections * sizeof(ss_sec_ent) ||
            ih.chunk_off + (uint64_t)ih.nchunks * sizeof(ss_chunk_ent) > ih.data_off ||
            sizeof ih + (uint64_t)ih.nsections * sizeof(ss_sec_ent) + (uint64_t)ih.nchunks * sizeof(ss_chunk_ent) !=
                h->img_meta_size || ih.data_off > (64ull << 20) || ih.data_size > (uint64_t)SS_CHUNK_MAX * SS_CHUNK_BYTES) {
            e = SS_E_CORRUPT; snprintf(ebuf, sizeof ebuf, "the file is damaged (the image's header)");
        }
    }
    /* the raw image: its metadata at the start, the data at data_off */
    if (!e) {
        raw_n = ih.data_off + ih.data_size;
        raw = (uint8_t*)VirtualAlloc(NULL, (SIZE_T)(raw_n ? raw_n : 1), MEM_RESERVE | MEM_COMMIT, PAGE_READWRITE);
        ch = (p3ss_chunk*)calloc((size_t)(ih.nchunks ? ih.nchunks : 1), sizeof *ch);
        if (!raw || !ch) { e = SS_E_NOMEM; sw = "no memory"; snprintf(ebuf, sizeof ebuf, "out of memory (%.0f MB"
                                                                      " for the image)", (double)raw_n / 1048576.0); }
        else memcpy(raw, map + h->img_meta_off, (size_t)h->img_meta_size);
    }
    const ss_sec_ent* isec = raw ? (const ss_sec_ent*)(raw + ih.sec_off) : NULL;
    const ss_chunk_ent* ichk = raw ? (const ss_chunk_ent*)(raw + ih.chunk_off) : NULL;
    /* every image section: its chunk table (bounds, CRC, agreeing with the
     * image's own table) */
    for (uint32_t i = 0; !e && i < h->img_nsections; i++) {
        const p3ss_sec* ps = &h->sec[i];
        const ss_sec_ent* se = &isec[i];
        char f4[5];
        ss_fourcc_str(ps->fourcc, f4);
        const uint64_t tn = (uint64_t)ps->nchunks * sizeof(p3ss_chunk);
        if (se->fourcc != ps->fourcc || se->version != ps->version || se->nchunks != ps->nchunks ||
            se->size != ps->raw || se->layout_hash != ps->layout_hash ||
            se->chunk0 + (uint64_t)se->nchunks > ih.nchunks || !span_ok(ps->offset, tn, fsz)) {
            e = SS_E_CORRUPT; snprintf(ebuf, sizeof ebuf, "the file is damaged (section %s's table)", f4);
            break;
        }
        if (ss_crc32c(0, map + ps->offset, (size_t)tn) != ps->crc32c) {
            e = SS_E_CORRUPT; snprintf(ebuf, sizeof ebuf, "the file is damaged (section %s's chunk table fails its"
                                       " CRC)", f4);
            break;
        }
        memcpy(&ch[se->chunk0], map + ps->offset, (size_t)tn);
        for (uint32_t k = 0; k < se->nchunks; k++) {
            const p3ss_chunk* c = &ch[se->chunk0 + k];
            const ss_chunk_ent* ic = &ichk[se->chunk0 + k];
            if (c->raw != ic->size || c->crc32c != ic->crc || c->codec >= P3SS_CODEC__N ||
                !span_ok(c->off, c->stored, fsz) || c->off < h->img_meta_off + h->img_meta_size ||
                !span_ok(ic->offset, ic->size, ih.data_size) || c->raw > ih.chunk_bytes) {
                e = SS_E_CORRUPT;
                snprintf(ebuf, sizeof ebuf, "the file is damaged (section %s, chunk %u)", f4, k);
                break;
            }
        }
    }
    /* decompress, CRC every chunk */
    if (!e) {
        if (threads <= 0) threads = env_threads();
        if (threads <= 0) { threads = cpu_count() - 2; if (threads > 8) threads = 8; }
        if (threads < 1) threads = 1;
        if ((uint32_t)threads > ih.nchunks) threads = ih.nchunks ? (int)ih.nchunks : 1;
        rjob j;
        memset(&j, 0, sizeof j);
        j.map = map; j.map_n = fsz; j.data = raw + ih.data_off; j.ch = ch; j.ich = ichk; j.n = ih.nchunks;
        HANDLE th[64];
        int nth = 0;
        for (int t = 0; t < threads && t < 64; t++) {
            th[nth] = CreateThread(NULL, 256 * 1024, rjob_worker, &j, 0, NULL);
            if (th[nth]) nth++;
        }
        if (!nth) rjob_worker(&j);
        else WaitForMultipleObjects((DWORD)nth, th, TRUE, INFINITE);
        for (int t = 0; t < nth; t++) CloseHandle(th[t]);
        st->threads = nth ? nth : 1;
        st->ms_codec = (double)j.codec_us / 1000.0;
        if (j.err) {
            const uint32_t bad = (uint32_t)j.err - 1;
            uint32_t si = 0;
            while (si + 1 < ih.nsections && bad >= isec[si].chunk0 + isec[si].nchunks) si++;
            char f4[5];
            e = SS_E_CORRUPT;
            snprintf(ebuf, sizeof ebuf, "the file is damaged (section %s, chunk %u: %s)",
                     ss_fourcc_str(isec[si].fourcc, f4), bad - isec[si].chunk0,
                     j.kind == 2 ? "fails its CRC" : j.kind == 3 ? "bad size" : "does not decompress");
        }
        for (uint32_t i = 0; i < ih.nchunks; i++) {
            st->raw_bytes += ch[i].raw;
            st->chunks++;
            st->stored_none += ch[i].codec == P3SS_CODEC_NONE;
        }
    }
    /* the thumbnail, if the file has one */
    for (uint32_t i = h->img_nsections; !e && i < h->nsections; i++) {
        const p3ss_sec* ps = &h->sec[i];
        if (ps->fourcc != P3SS_THMB || ps->nchunks != 1 || !span_ok(ps->offset, sizeof(p3ss_chunk), fsz)) continue;
        p3ss_chunk c;
        memcpy(&c, map + ps->offset, sizeof c);
        if (ss_crc32c(0, &c, sizeof c) != ps->crc32c || c.codec != P3SS_CODEC_NONE || c.stored != c.raw ||
            !span_ok(c.off, c.stored, fsz) || ss_crc32c(0, map + c.off, c.stored) != c.crc32c)
            continue;                                   /* (a thumbnail is optional: a bad one is dropped) */
        out->thumb = malloc(c.stored ? c.stored : 1);
        if (out->thumb) { memcpy(out->thumb, map + c.off, c.stored); out->thumb_n = c.stored; }
    }
    UnmapViewOfFile(map);
    CloseHandle(m);
    CloseHandle(f);
    free(ch);
    if (!e) {
        char pw[160] = "";
        if (ss_image_parse(&out->img, raw, raw_n, pw, sizeof pw) != SS_OK) {
            e = SS_E_CORRUPT;
            snprintf(ebuf, sizeof ebuf, "the file is damaged (%s)", pw);
        }
    }
    st->file_bytes = fsz;
    st->ms_total = now_ms() - t_start;
    st->ratio = st->raw_bytes ? (double)fsz / (double)st->raw_bytes : 1.0;
    if (e) {
        if (raw) VirtualFree(raw, 0, MEM_RELEASE);
        free(out->thumb);
        const p3ss_hdr keep = out->hdr;
        memset(out, 0, sizeof *out);
        out->hdr = keep;
        if (short_why) *short_why = sw;
        if (why && why_n) snprintf(why, why_n, "%s", ebuf);
        return e;
    }
    out->buf = raw;
    out->buf_size = raw_n;
    return SS_OK;
#endif
}

/* ---------------------------------------------------------------------------
 * SHA-1 (BCrypt, an OS component; loaded on first use)
 * -----------------------------------------------------------------------*/
void ss_file_sha1_hex(const uint8_t s[20], char out[41])
{
    static const char hx[] = "0123456789abcdef";
    for (int i = 0; i < 20; i++) { out[2 * i] = hx[s[i] >> 4]; out[2 * i + 1] = hx[s[i] & 15]; }
    out[40] = 0;
}

int ss_file_sha1(const char* path, uint8_t out[20])
{
    memset(out, 0, 20);
#ifdef _WIN32
    typedef LONG (WINAPI *open_fn)(void**, LPCWSTR, LPCWSTR, ULONG);
    typedef LONG (WINAPI *create_fn)(void*, void**, PUCHAR, ULONG, PUCHAR, ULONG, ULONG);
    typedef LONG (WINAPI *hash_fn)(void*, PUCHAR, ULONG, ULONG);
    typedef LONG (WINAPI *finish_fn)(void*, PUCHAR, ULONG, ULONG);
    typedef LONG (WINAPI *destroy_fn)(void*);
    typedef LONG (WINAPI *close_fn)(void*, ULONG);
    HMODULE b = LoadLibraryA("bcrypt.dll");
    if (!b) return 0;
    open_fn op = (open_fn)(void*)GetProcAddress(b, "BCryptOpenAlgorithmProvider");
    create_fn cr = (create_fn)(void*)GetProcAddress(b, "BCryptCreateHash");
    hash_fn hs = (hash_fn)(void*)GetProcAddress(b, "BCryptHashData");
    finish_fn fi = (finish_fn)(void*)GetProcAddress(b, "BCryptFinishHash");
    destroy_fn de = (destroy_fn)(void*)GetProcAddress(b, "BCryptDestroyHash");
    close_fn cl = (close_fn)(void*)GetProcAddress(b, "BCryptCloseAlgorithmProvider");
    if (!op || !cr || !hs || !fi || !de || !cl) return 0;
    FILE* f = fopen(path, "rb");
    if (!f) return 0;
    void* alg = NULL;
    void* hh = NULL;
    int ok = op(&alg, L"SHA1", NULL, 0) == 0 && cr(alg, &hh, NULL, 0, NULL, 0, 0) == 0;
    uint8_t* buf = ok ? (uint8_t*)malloc(1u << 20) : NULL;
    ok = ok && buf;
    size_t n;
    while (ok && (n = fread(buf, 1, 1u << 20, f)) > 0) ok = hs(hh, buf, (ULONG)n, 0) == 0;
    ok = ok && !ferror(f) && fi(hh, out, 20, 0) == 0;
    if (hh) de(hh);
    if (alg) cl(alg, 0);
    free(buf);
    fclose(f);
    if (!ok) memset(out, 0, 20);
    return ok;
#else
    (void)path;
    return 0;
#endif
}
