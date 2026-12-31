/*
 * ps3recomp - cellSaveData HLE implementation
 *
 * Game save data management with callback-driven flow.
 * Desktop save data is stored under {root}/gamedata/dev_hdd0/home/00000001/savedata/{dirName}/
 * ({root} is the working directory).  UWP uses the configured absolute HDD or
 * LocalState hdd0 root instead; PS3_SAVEDATA_DIR replaces the whole path.
 *
 * The on-disk layout is RPCS3's: a binary PARAM.SFO (PSF) next to the title's
 * own files, unencrypted, so a save directory copies between RPCS3's
 * dev_hdd0/home/00000001/savedata and ours in either direction.
 *
 * Testing knobs, all optional:
 *   PS3_SAVEDATA_DIR=<dir>    use <dir> as the savedata directory
 *   PS3_SAVEDATA_PICK=<name>  list save <name> first and load it from list dialogs
 *   PS3_SAVEDATA_READONLY=1   run every save callback, write nothing to disk
 * Host tooling can ask which directory is in use (ps3_savedata_root) and which
 * save the last call loaded or wrote (ps3_savedata_last_op).
 */

#if !defined(_WIN32)
/* Make fseeko/ftello/ftruncate declarations visible in strict C builds. */
#ifndef _POSIX_C_SOURCE
#  define _POSIX_C_SOURCE 200809L
#endif
#endif

#include "cellSaveData.h"
#include "ps3emu/guest_call.h"
#include "../../runtime/ppu/ppu_memory.h"
#include "../../runtime/memory/vm.h"
#include "../../runtime/savestate/ss_core.h"    /* SS_REASON_GAME_SAVING */
#include "../../runtime/savestate/ss_state.h"   /* field lists: this file's part of MISC */
#include <stdio.h>
#include <string.h>
#include <stdlib.h>
#include <sys/stat.h>
#include <errno.h>
#include <time.h>
#include "../../runtime/platform/if2_host_stat.h"

/* glibc's <sys/stat.h> exposes st_atime/st_mtime/st_ctime as macros (st_atim.tv_sec
 * etc.) that collide with the identically named members of CellSaveData*Stat; undef
 * them so the struct fields resolve, and read host times via the explicit timespec
 * fields in the POSIX branches below. */
#ifdef st_atime
#  undef st_atime
#endif
#ifdef st_mtime
#  undef st_mtime
#endif
#ifdef st_ctime
#  undef st_ctime
#endif

#if defined(_WIN32) && !defined(PS3RECOMP_UWP)
#  include <windows.h>
#  include <io.h>
#  include <direct.h>
#  define HOST_MKDIR(p) _mkdir(p)
#  define HOST_STAT     _stat64
#  define HOST_STAT_T   struct __stat64
#elif defined(PS3RECOMP_UWP)
#  include <unistd.h>
#  include <dirent.h>
#  include <sys/types.h>
#  include "uwp_vfs_paths.h"
#  define HOST_MKDIR(p) uwp_mkdir((p), 0755)
#  define HOST_STAT     IF2_STAT
#  define HOST_STAT_T   IF2_STAT_T
#else
#  include <unistd.h>
#  include <dirent.h>
#  include <sys/types.h>
#  define HOST_MKDIR(p) mkdir(p, 0755)
#  define HOST_STAT     stat
#  define HOST_STAT_T   struct stat
#endif

/* ---------------------------------------------------------------------------
 * Internal helpers
 * -----------------------------------------------------------------------*/

static char s_save_root[1024] = "./gamedata/dev_hdd0/home/00000001/savedata";
static int  s_save_root_checked;

/* Save states: an operation in progress (cellSaveData.h, ps3_savedata_busy).
 * A count, as the list / fixed entries nest the execute they end in. */
static volatile long s_savedata_busy;
int ps3_savedata_busy(void) { return __atomic_load_n(&s_savedata_busy, __ATOMIC_ACQUIRE) != 0; }
static void savedata_busy(int d) { __atomic_add_fetch(&s_savedata_busy, (long)d, __ATOMIC_SEQ_CST); }

#ifdef PS3RECOMP_UWP
static int savedata_uwp_absolute(const char* path)
{
    return path && (path[0] == '/' || path[0] == '\\' ||
        (path[0] && path[1] == ':' && (path[2] == '/' || path[2] == '\\')));
}

static void savedata_uwp_join(char* out, size_t cap, const char* base, const char* suffix)
{
    if (!savedata_uwp_absolute(base) || !suffix || !*suffix ||
        if2_uwp_join_root(base, suffix, out, cap) != 0) {
        if (out && cap) out[0] = 0;
    }
}
#endif

/* The savedata directory. PS3_SAVEDATA_DIR replaces it, so a run can be
 * pointed at a folder of saved checkpoints without touching the player's own
 * saves.  UWP never falls back to the process working directory: its default
 * follows the configured HDD root (or LocalState's hdd0 fallback).  An
 * unresolved root is an empty string and every path constructor fails closed. */
static const char* save_root(void)
{
    if (!s_save_root_checked) {
        s_save_root_checked = 1;
        const char* env = getenv("PS3_SAVEDATA_DIR");
        const int explicit_dir = env && *env;
#ifdef PS3RECOMP_UWP
        if (explicit_dir) {
            if (savedata_uwp_absolute(env))
                snprintf(s_save_root, sizeof s_save_root, "%s", env);
            else {
                const char* base = getenv("IF2_LOCAL_STATE_ROOT");
                if (!base || !*base) base = getenv("PS3_HDD0_ROOT");
                if (!base || !*base) base = getenv("PS3_VFS_ROOT");
                savedata_uwp_join(s_save_root, sizeof s_save_root, base, env);
            }
        } else {
            const char* hdd0 = getenv("PS3_HDD0_ROOT");
            const char* local = getenv("IF2_LOCAL_STATE_ROOT");
            if (hdd0 && *hdd0)
                savedata_uwp_join(s_save_root, sizeof s_save_root, hdd0,
                                  "home/00000001/savedata");
            else if (local && *local)
                savedata_uwp_join(s_save_root, sizeof s_save_root, local,
                                  "hdd0/home/00000001/savedata");
            else
                /* Do not invent a second HDD layout from the disc root: the
                 * VFS mapper also requires an explicit HDD or LocalState root. */
                s_save_root[0] = 0;
        }
#elif defined(_WIN32)
        if (explicit_dir) snprintf(s_save_root, sizeof s_save_root, "%s", env);
#else
        if (explicit_dir) snprintf(s_save_root, sizeof s_save_root, "%s", env);
#endif
        char full[1024];
#if defined(_WIN32) && !defined(PS3RECOMP_UWP)
        if (!_fullpath(full, s_save_root, sizeof full))
            snprintf(full, sizeof full, "%s", s_save_root);
#elif !defined(_WIN32) && !defined(PS3RECOMP_UWP)
        if (!realpath(s_save_root, full))
            snprintf(full, sizeof full, "%s", s_save_root);
#else
        snprintf(full, sizeof full, "%s", s_save_root);
#endif
        printf("[cellSaveData] savedata directory: %s%s\n",
               full[0] ? full : "<unresolved>", explicit_dir ? " (PS3_SAVEDATA_DIR)" : "");
    }
    return s_save_root;
}

const char* ps3_savedata_root(void) { return save_root(); }

/* The last operation that completed, for ps3_savedata_last_op. */
static struct {
    u32  count;
    char dir[CELL_SAVEDATA_DIRNAME_SIZE];
    int  wrote;
} s_last_op;

static void savedata_note_op(const char* dirName, int wrote)
{
    snprintf(s_last_op.dir, sizeof s_last_op.dir, "%s", dirName);
    s_last_op.wrote = wrote;
    s_last_op.count++;
}

u32 ps3_savedata_last_op(char* dirName, int* wrote)
{
    if (dirName) memcpy(dirName, s_last_op.dir, sizeof s_last_op.dir);
    if (wrote) *wrote = s_last_op.wrote;
    return s_last_op.count;
}

/* The PARAM.SFO text of the save the title last wrote or loaded -- title,
 * subtitle, detail -- for ps3_savedata_last_text: what a save-state slot is
 * described by (engine design 5.5; inFamous 2's subtitle names the mission,
 * "3. Forward Momentum"). A save state carries it (the MISC section), so a
 * loaded state keeps its own text until the title saves again. Written by
 * the one guest thread inside an operation, read by any thread: seq is odd
 * while it is being written. */
static struct {
    volatile long seq;
    u32  count;
    int  wrote;
    char dir[CELL_SAVEDATA_DIRNAME_SIZE];
    char title[CELL_SAVEDATA_SYSP_TITLE_SIZE];
    char subTitle[CELL_SAVEDATA_SYSP_SUBTITLE_SIZE];
    char detail[CELL_SAVEDATA_SYSP_DETAIL_SIZE];
} s_last_text;

static void savedata_note_text(const char* dirName, const CellSaveDataSystemFileParam* p, int wrote)
{
    __atomic_add_fetch(&s_last_text.seq, 1, __ATOMIC_SEQ_CST);
    snprintf(s_last_text.dir, sizeof s_last_text.dir, "%s", dirName);
    snprintf(s_last_text.title, sizeof s_last_text.title, "%.*s", (int)sizeof p->title, p->title);
    snprintf(s_last_text.subTitle, sizeof s_last_text.subTitle, "%.*s", (int)sizeof p->subTitle, p->subTitle);
    snprintf(s_last_text.detail, sizeof s_last_text.detail, "%.*s", (int)sizeof p->detail, p->detail);
    s_last_text.wrote = wrote;
    s_last_text.count++;
    __atomic_add_fetch(&s_last_text.seq, 1, __ATOMIC_SEQ_CST);
}

/* Copies of that text (any of the buffers may be NULL); returns how many
 * operations noted one (0: none yet, and the copies are empty). */
u32 ps3_savedata_last_text(char* title, size_t title_n, char* subTitle, size_t subTitle_n,
                           char* detail, size_t detail_n)
{
    for (int tries = 0; tries < 1000; tries++) {
        const long s0 = __atomic_load_n(&s_last_text.seq, __ATOMIC_ACQUIRE);
        if (s0 & 1) continue;
        /* bounded reads: a copy torn by a writer is thrown away below */
        if (title && title_n)
            snprintf(title, title_n, "%.*s", (int)sizeof s_last_text.title - 1, s_last_text.title);
        if (subTitle && subTitle_n)
            snprintf(subTitle, subTitle_n, "%.*s", (int)sizeof s_last_text.subTitle - 1, s_last_text.subTitle);
        if (detail && detail_n)
            snprintf(detail, detail_n, "%.*s", (int)sizeof s_last_text.detail - 1, s_last_text.detail);
        const u32 n = s_last_text.count;
        if (__atomic_load_n(&s_last_text.seq, __ATOMIC_ACQUIRE) == s0) return n;
    }
    return 0;
}

static int savedata_env_flag(const char* name)
{
    const char* e = getenv(name);
    return e && *e && *e != '0';
}

/* Ensure directory (and parents) exist */
static void ensure_dirs(const char* path)
{
    if (!path || !*path) return;
    char tmp[1024];
    strncpy(tmp, path, sizeof(tmp) - 1);
    tmp[sizeof(tmp) - 1] = '\0';

    for (char* p = tmp + 1; *p; p++) {
        if (*p == '/' || *p == '\\') {
            char saved = *p;
            *p = '\0';
            HOST_MKDIR(tmp);
            *p = saved;
        }
    }
    HOST_MKDIR(tmp);
}

static void build_save_path(char* buf, size_t buf_size, const char* dirName)
{
    if (!buf || !buf_size) return;
    buf[0] = 0;
    const char* root = save_root();
    if (!root || !*root || !dirName || !*dirName) return;
    const int written = snprintf(buf, buf_size, "%s/%s", root, dirName);
    if (written < 0 || (size_t)written >= buf_size) { buf[0] = 0; return; }
#ifdef _WIN32
    for (char* p = buf; *p; p++) {
        if (*p == '/') *p = '\\';
    }
#endif
}

/* The generic HLE adapter passes PPC register values raw, so string args
 * arrive as GUEST addresses (< 4GB). Translate to a host pointer once at
 * the entry point; the internal helpers all expect host char*. */
static const char* savedata_host_str(const char* p)
{
    uintptr_t v = (uintptr_t)p;
    if (v && v < 0x100000000ull)
        return (const char*)(vm_base + (uint32_t)v);
    return p;
}

static int dir_exists(const char* path)
{
    HOST_STAT_T st;
    if (HOST_STAT(path, &st) != 0)
        return 0;
#ifdef _WIN32
    return (st.st_mode & _S_IFDIR) != 0;
#else
    return S_ISDIR(st.st_mode);
#endif
}

/* Does this directory hold an actual save, as opposed to merely existing?
 *
 * Firmware writes a PARAM.SFO into every savedata directory, so its presence is
 * what separates a real save from an empty or half-made one. dir_exists() alone
 * is not that test, and the difference is not academic: an empty
 * BLUS30020-SYSTEM directory made Virtua Fighter 5's stat callback come back
 * CELL_SAVEDATA_CBRESULT_ERR_BROKEN (-3), because we had told it isNewData=0 --
 * "your save is there" -- and then handed it a directory with nothing in it.
 * Reporting isNewData=1 for that case is both true and the answer that lets a
 * title create the save it was looking for. */
static int dir_has_save(const char* path)
{
    if (!dir_exists(path)) return 0;
    char sfo[1024];
    snprintf(sfo, sizeof(sfo), "%s/PARAM.SFO", path);
    HOST_STAT_T st;
    return HOST_STAT(sfo, &st) == 0;
}

static void path_join(char* out, size_t n, const char* dir, const char* name)
{
    if (!out || !n) return;
    out[0] = 0;
    /* An empty directory is an unresolved save root, not permission to write
     * a file at the filesystem root.  Also reject truncation rather than
     * silently operating on a different path. */
    if (!dir || !*dir || !name || !*name) return;
    const int written = snprintf(out, n, "%s/%s", dir, name);
    if (written < 0 || (size_t)written >= n) { out[0] = 0; return; }
#ifdef _WIN32
    for (char* p = out; *p; p++) if (*p == '/') *p = '\\';
#endif
}

static void host_times(const HOST_STAT_T* st, s64* a, s64* m, s64* c)
{
#if defined(_WIN32) || defined(PS3RECOMP_UWP)
    *a = (s64)st->st_atime; *m = (s64)st->st_mtime; *c = (s64)st->st_ctime;
#elif defined(__APPLE__)
/* Darwin names the sub-second stat fields st_*timespec, not glibc's st_*tim. */
    *a = (s64)st->st_atimespec.tv_sec; *m = (s64)st->st_mtimespec.tv_sec;
    *c = (s64)st->st_ctimespec.tv_sec;
#else
    *a = (s64)st->st_atim.tv_sec; *m = (s64)st->st_mtim.tv_sec; *c = (s64)st->st_ctim.tv_sec;
#endif
}

/* Directory rename that works for directories on every host. */
static int host_rename(const char* from, const char* to)
{
#if defined(_WIN32) && !defined(PS3RECOMP_UWP)
    return MoveFileExA(from, to, 0) ? 0 : -1;
#else
    return rename(from, to);
#endif
}

/* SDK directory names are upper-case letters, digits, '-' and '_'. Only what
 * would escape the savedata directory or collide with the service's own
 * ".NAME.tmp" / ".NAME.old" work directories is refused here. */
static int savedata_dirname_ok(const char* name)
{
    size_t len = strnlen(name, CELL_SAVEDATA_DIRNAME_SIZE);
    return len && len < CELL_SAVEDATA_DIRNAME_SIZE && name[0] != '.' &&
           !strchr(name, '/') && !strchr(name, '\\') && !strchr(name, ':');
}

/* The entries of one directory, read up front so callers may delete or rename
 * while they walk them. */
typedef struct savedata_names {
    char (*v)[260];
    u8*  dir;
    u32  n, cap;
} savedata_names;

static int names_add(savedata_names* s, const char* name, int is_dir)
{
    if (s->n == s->cap) {
        u32 cap = s->cap ? s->cap * 2 : 16;
        char (*v)[260] = (char (*)[260])realloc(s->v, cap * sizeof *s->v);
        if (!v) return -1;
        s->v = v;
        u8* d = (u8*)realloc(s->dir, cap);
        if (!d) return -1;
        s->dir = d;
        s->cap = cap;
    }
    snprintf(s->v[s->n], sizeof s->v[0], "%s", name);
    s->dir[s->n++] = (u8)(is_dir != 0);
    return 0;
}

static void names_free(savedata_names* s)
{
    free(s->v); free(s->dir);
    memset(s, 0, sizeof *s);
}

/* -1 when the directory cannot be read (`out` is then empty). */
static int list_dir(const char* path, savedata_names* out)
{
    memset(out, 0, sizeof *out);
#if defined(_WIN32) && !defined(PS3RECOMP_UWP)
    char search[1024];
    snprintf(search, sizeof search, "%s\\*", path);
    for (char* p = search; *p; p++) if (*p == '/') *p = '\\';
    WIN32_FIND_DATAA fd;
    HANDLE h = FindFirstFileA(search, &fd);
    if (h == INVALID_HANDLE_VALUE) return -1;
    do {
        if (!strcmp(fd.cFileName, ".") || !strcmp(fd.cFileName, "..")) continue;
        if (names_add(out, fd.cFileName, (fd.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) != 0))
            break;
    } while (FindNextFileA(h, &fd));
    FindClose(h);
#else
    DIR* dp = opendir(path);
    if (!dp) return -1;
    struct dirent* de;
    while ((de = readdir(dp)) != NULL) {
        if (!strcmp(de->d_name, ".") || !strcmp(de->d_name, "..")) continue;
        char full[1024];
        snprintf(full, sizeof full, "%s/%s", path, de->d_name);
        if (names_add(out, de->d_name, dir_exists(full))) break;
    }
    closedir(dp);
#endif
    return 0;
}

/* Delete a save directory: its files, then the directory.  Return failure if
 * any unlink or the final rmdir fails; callers must not treat a partially
 * removed recovery directory as a successful cleanup.  Saves are flat, so a
 * subdirectory is left alone and makes the removal fail closed. */
static int remove_save_dir(const char* path)
{
    savedata_names s;
    if (list_dir(path, &s) < 0) return -1;
    int failed = 0;
    char full[1024];
    for (u32 i = 0; i < s.n; i++) {
        if (s.dir[i]) { failed = 1; continue; }
        path_join(full, sizeof full, path, s.v[i]);
        if (remove(full) != 0) failed = 1;
    }
    names_free(&s);
    if (failed) {
        printf("[cellSaveData] could not completely remove '%s'\n", path);
        return -1;
    }
#if defined(_WIN32) && !defined(PS3RECOMP_UWP)
    if (_rmdir(path) != 0)
#else
    if (rmdir(path) != 0)
#endif
    {
        printf("[cellSaveData] could not remove '%s'\n", path);
        return -1;
    }
    return 0;
}

static int copy_file(const char* from, const char* to)
{
    FILE* in = fopen(from, "rb");
    if (!in) return -1;
    FILE* out = fopen(to, "wb");
    if (!out) { fclose(in); return -1; }
    char buf[16384];
    size_t n;
    int bad = 0;
    while (!bad && (n = fread(buf, 1, sizeof buf, in)) > 0)
        bad = fwrite(buf, 1, n, out) != n;
    if (ferror(in)) bad = 1;
    fclose(in);
    if (fclose(out) != 0) bad = 1;
    return bad ? -1 : 0;
}

/* Copy every file of one save directory into another, except PARAM.PFD: the
 * copy is about to be rewritten, and neither RPCS3 nor this service keeps a
 * PFD (the one-name-per-line text PFD this file used to write is folded into
 * PARAM.SFO's "*NAME" keys when the save is rewritten). */
static int copy_save_files(const char* from, const char* to)
{
    savedata_names s;
    if (list_dir(from, &s) < 0) return 0;
    char a[1024], b[1024];
    int bad = 0;
    for (u32 i = 0; i < s.n; i++) {
        if (s.dir[i] || !strcmp(s.v[i], "PARAM.PFD")) continue;
        path_join(a, sizeof a, from, s.v[i]);
        path_join(b, sizeof b, to, s.v[i]);
        if (copy_file(a, b) != 0) {
            printf("[cellSaveData] copy '%s' -> '%s' failed\n", a, b);
            bad = 1;
        }
    }
    names_free(&s);
    return bad ? -1 : 0;
}

/* System metadata belongs to the service, not the guest file list. */
static int savedata_system_file(const char* name)
{
    return !strcmp(name, "PARAM.SFO") || !strcmp(name, "PARAM.PFD");
}

/* Which files of a save are SECUREFILEs. Firmware records them in PARAM.PFD;
 * RPCS3, and this service, as an int key "*NAME" in PARAM.SFO (1 = secure).
 * Without it every file came back as NORMALFILE, and a title that looks for
 * its secure payload in the stat list (The Simpsons Arcade Game) called its
 * own fresh save corrupt. */
#define SAVEDATA_FILES_MAX 64
typedef struct savedata_files {
    u32  n;
    char name[SAVEDATA_FILES_MAX][CELL_SAVEDATA_FILENAME_SIZE + 3];
    u8   secure[SAVEDATA_FILES_MAX];
} savedata_files;

static int files_find(const savedata_files* f, const char* name)
{
    for (u32 i = 0; f && i < f->n; i++)
        if (!strcmp(f->name[i], name)) return (int)i;
    return -1;
}

/* 1 secure, 0 normal, -1 not recorded */
static int files_get(const savedata_files* f, const char* name)
{
    int i = files_find(f, name);
    return i < 0 ? -1 : f->secure[i];
}

static void files_set(savedata_files* f, const char* name, int secure)
{
    if (!f || strlen(name) >= sizeof f->name[0]) return;
    int i = files_find(f, name);
    if (i < 0) {
        if (f->n == SAVEDATA_FILES_MAX) return;
        i = (int)f->n++;
        strcpy(f->name[i], name);
    }
    f->secure[i] = (u8)(secure != 0);
}

static void files_remove(savedata_files* f, const char* name)
{
    int i = files_find(f, name);
    if (i < 0) return;
    f->n--;
    if ((u32)i != f->n) {
        memcpy(f->name[i], f->name[f->n], sizeof f->name[0]);
        f->secure[i] = f->secure[f->n];
    }
}

/* ---------------------------------------------------------------------------
 * PARAM.SFO
 *
 * This file used to write a private text PARAM.SFO ("TITLE=...\n"). That lost
 * every line of a multi-line DETAIL after the first -- inFamous 2's is
 * "Completion: 1%\nPowers and Upgrades: 13\n" -- and made our saves and
 * RPCS3's unreadable to each other. It is now the real format: little-endian
 * PSF 1.1 with the key set RPCS3 writes for a save (keys sorted, data slots
 * at their maximum size), so a save copied in from RPCS3 loads here and ours
 * load there. The old text form and the one-name-per-line PARAM.PFD that went
 * with it are still read.
 * -----------------------------------------------------------------------*/
#define PSF_FMT_UTF8S 0x0004u   /* utf8, not NUL-terminated */
#define PSF_FMT_UTF8  0x0204u   /* utf8, NUL-terminated     */
#define PSF_FMT_INT32 0x0404u

typedef struct psf_item {
    const char* key;
    u16 fmt;
    u32 len, max;
    const void* data;
    u32 ival;
} psf_item;

static u32 psf_le32(const u8* p) { return p[0] | (u32)p[1] << 8 | (u32)p[2] << 16 | (u32)p[3] << 24; }
static u16 psf_le16(const u8* p) { return (u16)(p[0] | p[1] << 8); }
static void psf_put32(u8* p, u32 v) { p[0] = (u8)v; p[1] = (u8)(v >> 8); p[2] = (u8)(v >> 16); p[3] = (u8)(v >> 24); }
static void psf_put16(u8* p, u16 v) { p[0] = (u8)v; p[1] = (u8)(v >> 8); }

static void psf_str(psf_item* it, const char* key, const char* s, u32 max)
{
    it->key = key; it->fmt = PSF_FMT_UTF8; it->max = max; it->data = s; it->ival = 0;
    it->len = (u32)(s ? strnlen(s, max - 1) : 0) + 1;
}

static void psf_int(psf_item* it, const char* key, u32 v)
{
    it->key = key; it->fmt = PSF_FMT_INT32; it->len = it->max = 4; it->data = NULL; it->ival = v;
}

static int psf_item_cmp(const void* a, const void* b)
{
    return strcmp(((const psf_item*)a)->key, ((const psf_item*)b)->key);
}

static int psf_write_file(const char* path, psf_item* it, u32 n)
{
    qsort(it, n, sizeof *it, psf_item_cmp);
    u32 keys = 0, data = 0;
    for (u32 i = 0; i < n; i++) {
        keys += (u32)strlen(it[i].key) + 1;
        data += (it[i].max + 3) & ~3u;
    }
    const u32 key_start = 0x14 + n * 0x10;
    const u32 data_start = key_start + ((keys + 3) & ~3u);
    u8* b = (u8*)calloc(1, data_start + data);
    if (!b) return -1;
    memcpy(b, "\0PSF", 4);
    psf_put32(b + 4, 0x101);
    psf_put32(b + 8, key_start);
    psf_put32(b + 12, data_start);
    psf_put32(b + 16, n);
    u32 ko = 0, doff = 0;
    for (u32 i = 0; i < n; i++) {
        u8* e = b + 0x14 + i * 0x10;
        psf_put16(e, (u16)ko);
        psf_put16(e + 2, it[i].fmt);
        psf_put32(e + 4, it[i].len);
        psf_put32(e + 8, it[i].max);
        psf_put32(e + 12, doff);
        strcpy((char*)b + key_start + ko, it[i].key);
        ko += (u32)strlen(it[i].key) + 1;
        u8* d = b + data_start + doff;
        if (it[i].fmt == PSF_FMT_INT32) psf_put32(d, it[i].ival);
        else if (it[i].data) memcpy(d, it[i].data, it[i].fmt == PSF_FMT_UTF8 ? it[i].len - 1 : it[i].len);
        doff += (it[i].max + 3) & ~3u;
    }
    FILE* fp = fopen(path, "wb");
    int bad = !fp;
    if (fp) {
        bad = fwrite(b, 1, data_start + data, fp) != data_start + data;
        if (fclose(fp) != 0) bad = 1;
    }
    free(b);
    return bad ? -1 : 0;
}

static int name_cmp(const void* a, const void* b)
{
    return strcmp((const char*)a, (const char*)b);
}

/* CellSaveDataSystemFileParam.reserved2 is RPCS3's (and SDK < 3.70's)
 * parental_level, a big-endian u32 in guest layout. RPCS3 writes it to
 * PARENTAL_LEVEL and hands it back in getParam, so a title that edits getParam
 * in place (inFamous 2) round-trips it. */
static u32 sysparam_parental(const CellSaveDataSystemFileParam* p)
{
    const u8* b = (const u8*)p->reserved2;
    return (u32)b[0] << 24 | (u32)b[1] << 16 | (u32)b[2] << 8 | b[3];
}

static void sysparam_set_parental(CellSaveDataSystemFileParam* p, u32 v)
{
    u8* b = (u8*)p->reserved2;
    b[0] = (u8)(v >> 24); b[1] = (u8)(v >> 16); b[2] = (u8)(v >> 8); b[3] = (u8)v;
}

/* Write PARAM.SFO into save directory `dir`, with a "*NAME" flag for each
 * file the directory holds and, as RPCS3 does, RPCS3_BLIST: those names
 * sorted and joined with '/' ("ICON0.PNG/STATE"). */
static int savedata_write_sfo(const char* dir, const CellSaveDataSystemFileParam* p,
                              const char* dirName, const savedata_files* files)
{
    psf_item it[16 + SAVEDATA_FILES_MAX];
    char keys[SAVEDATA_FILES_MAX][CELL_SAVEDATA_FILENAME_SIZE + 4];
    char blist[SAVEDATA_FILES_MAX * (CELL_SAVEDATA_FILENAME_SIZE + 3)];
    char account[16];
    u32 n = 0, k = 0;
    memset(account, '0', sizeof account);
    it[n].key = "ACCOUNT_ID"; it[n].fmt = PSF_FMT_UTF8S; it[n].len = it[n].max = 16;
    it[n].data = account; it[n].ival = 0; n++;
    psf_int(&it[n++], "ATTRIBUTE", p->attribute);
    psf_str(&it[n++], "CATEGORY", "SD", 4);
    psf_str(&it[n++], "DETAIL", p->detail, CELL_SAVEDATA_SYSP_DETAIL_SIZE);
    psf_str(&it[n++], "PARAMS", "", 1024);
    psf_str(&it[n++], "PARAMS2", "", 12);
    psf_int(&it[n++], "PARENTAL_LEVEL", sysparam_parental(p));
    psf_str(&it[n++], "SAVEDATA_DIRECTORY", dirName, CELL_SAVEDATA_DIRNAME_SIZE);
    psf_str(&it[n++], "SAVEDATA_LIST_PARAM", p->listParam, CELL_SAVEDATA_SYSP_LPARAM_SIZE);
    psf_str(&it[n++], "SUB_TITLE", p->subTitle, CELL_SAVEDATA_SYSP_SUBTITLE_SIZE);
    psf_str(&it[n++], "TITLE", p->title, CELL_SAVEDATA_SYSP_TITLE_SIZE);
    savedata_names s;
    if (list_dir(dir, &s) == 0) {
        for (u32 i = 0; i < s.n && k < SAVEDATA_FILES_MAX; i++) {
            if (s.dir[i] || savedata_system_file(s.v[i]) ||
                strlen(s.v[i]) > CELL_SAVEDATA_FILENAME_SIZE + 2) continue;
            snprintf(keys[k], sizeof keys[k], "*%s", s.v[i]);
            psf_int(&it[n++], keys[k], files_get(files, s.v[i]) == 1);
            k++;
        }
        names_free(&s);
    }
    if (k) {
        /* sorted copy: it[] points into keys[] */
        char sorted[SAVEDATA_FILES_MAX][CELL_SAVEDATA_FILENAME_SIZE + 4];
        memcpy(sorted, keys, k * sizeof keys[0]);
        qsort(sorted, k, sizeof sorted[0], name_cmp);
        size_t len = 0;
        for (u32 i = 0; i < k; i++)
            len += (size_t)snprintf(blist + len, sizeof blist - len, "%s%s", i ? "/" : "", sorted[i] + 1);
        it[n].key = "RPCS3_BLIST"; it[n].fmt = PSF_FMT_UTF8; it[n].data = blist; it[n].ival = 0;
        it[n].len = (u32)len + 1; it[n].max = ((u32)len + 1 + 3) & ~3u; n++;
    }
    char path[1024];
    path_join(path, sizeof path, dir, "PARAM.SFO");
    return psf_write_file(path, it, n);
}

static void sfo_copy(char* dst, size_t cap, const u8* v, u32 len)
{
    size_t n = strnlen((const char*)v, len);
    if (n >= cap) n = cap - 1;
    memcpy(dst, v, n);
    dst[n] = '\0';
}

/* Fill `param` (and, if given, the secure-file flags) from a save's
 * PARAM.SFO. Accepts the PSF every writer uses and this file's old text form. */
static void read_param_sfo(const char* save_path, CellSaveDataSystemFileParam* param,
                           savedata_files* files)
{
    if (!param) return;
    memset(param, 0, sizeof(CellSaveDataSystemFileParam));

    char sfo_path[1024];
    path_join(sfo_path, sizeof sfo_path, save_path, "PARAM.SFO");
    FILE* fp = fopen(sfo_path, "rb");
    if (!fp) return;
    u8* d = NULL;
    long sz = -1;
    if (fseek(fp, 0, SEEK_END) == 0) sz = ftell(fp);
    if (sz >= 0x14 && sz <= (1 << 20) && fseek(fp, 0, SEEK_SET) == 0) {
        d = (u8*)malloc((size_t)sz);
        if (d && fread(d, 1, (size_t)sz, fp) != (size_t)sz) { free(d); d = NULL; }
    }
    if (d && !memcmp(d, "\0PSF", 4)) {
        const u32 ks = psf_le32(d + 8), ds = psf_le32(d + 12), n = psf_le32(d + 16);
        for (u32 i = 0; i < n && 0x14 + (u64)(i + 1) * 0x10 <= (u64)sz; i++) {
            const u8* e = d + 0x14 + i * 0x10;
            const u64 kp = (u64)ks + psf_le16(e), vp = (u64)ds + psf_le32(e + 12);
            const u32 fmt = psf_le16(e + 2), len = psf_le32(e + 4);
            if (kp >= (u64)sz || vp + len > (u64)sz || !memchr(d + kp, 0, (size_t)((u64)sz - kp)))
                continue;
            const char* key = (const char*)d + kp;
            const u8* v = d + vp;
            if (!strcmp(key, "TITLE"))
                sfo_copy(param->title, sizeof param->title, v, len);
            else if (!strcmp(key, "SUB_TITLE"))
                sfo_copy(param->subTitle, sizeof param->subTitle, v, len);
            else if (!strcmp(key, "DETAIL"))
                sfo_copy(param->detail, sizeof param->detail, v, len);
            else if (!strcmp(key, "SAVEDATA_LIST_PARAM"))
                sfo_copy(param->listParam, sizeof param->listParam, v, len);
            else if (!strcmp(key, "ATTRIBUTE") && fmt == PSF_FMT_INT32 && len >= 4)
                param->attribute = psf_le32(v);
            else if (!strcmp(key, "PARENTAL_LEVEL") && fmt == PSF_FMT_INT32 && len >= 4)
                sysparam_set_parental(param, psf_le32(v));
            else if (key[0] == '*' && fmt == PSF_FMT_INT32 && len >= 4)
                files_set(files, key + 1, psf_le32(v) != 0);
        }
        free(d);
        fclose(fp);
        return;
    }
    free(d);

    /* The text form this file wrote before it wrote PSF. */
    fseek(fp, 0, SEEK_SET);
    char line[2048];
    while (fgets(line, sizeof(line), fp)) {
        size_t len = strlen(line);
        while (len > 0 && (line[len-1] == '\n' || line[len-1] == '\r'))
            line[--len] = '\0';

        if (strncmp(line, "TITLE=", 6) == 0)
            strncpy(param->title, line + 6, CELL_SAVEDATA_SYSP_TITLE_SIZE - 1);
        else if (strncmp(line, "SUB_TITLE=", 10) == 0)
            strncpy(param->subTitle, line + 10, CELL_SAVEDATA_SYSP_SUBTITLE_SIZE - 1);
        else if (strncmp(line, "DETAIL=", 7) == 0)
            strncpy(param->detail, line + 7, CELL_SAVEDATA_SYSP_DETAIL_SIZE - 1);
        else if (strncmp(line, "ATTRIBUTE=", 10) == 0)
            param->attribute = (u32)atoi(line + 10);
        else if (strncmp(line, "LIST_PARAM=", 11) == 0)
            strncpy(param->listParam, line + 11, CELL_SAVEDATA_SYSP_LPARAM_SIZE - 1);
    }
    fclose(fp);

    /* ...and its PARAM.PFD: one secure file name per line. A firmware PFD
     * is binary ("\0\0\0\0PFDB") and is not this. */
    if (!files) return;
    path_join(sfo_path, sizeof sfo_path, save_path, "PARAM.PFD");
    fp = fopen(sfo_path, "rb");
    if (!fp) return;
    char magic[8] = {0};
    if (fread(magic, 1, 8, fp) == 8 && !memcmp(magic, "\0\0\0\0PFDB", 8)) { fclose(fp); return; }
    fseek(fp, 0, SEEK_SET);
    while (fgets(line, sizeof line, fp)) {
        line[strcspn(line, "\r\n")] = 0;
        if (line[0]) files_set(files, line, 1);
    }
    fclose(fp);
}

/* A crash between the two renames of a commit leaves only ".NAME.old": put
 * it back, or the save would be gone. */
static void savedata_recover(const char* dirName)
{
    char path[1024], old[1024], oldn[64];
    build_save_path(path, sizeof path, dirName);
    if (dir_exists(path)) return;
    snprintf(oldn, sizeof oldn, ".%s.old", dirName);
    build_save_path(old, sizeof old, oldn);
    if (dir_exists(old) && host_rename(old, path) == 0)
        printf("[cellSaveData] restored '%s' left behind by an interrupted save\n", dirName);
}

/* Replace save directory `path` with the finished staging directory `stage`.
 * A save is written into ".NAME.tmp" and swapped in only once every callback
 * has succeeded, so a crash, a refused write or a failing callback leaves the
 * previous save untouched -- this used to write in place, and the runtime
 * dying mid-autosave would have taken the player's only save with it. */
static s32 savedata_commit(const char* dirName, const char* stage, const char* path,
                           int* wrote)
{
    *wrote = 0;
    if (savedata_env_flag("PS3_SAVEDATA_READONLY")) {
        remove_save_dir(stage);
        printf("[cellSaveData] PS3_SAVEDATA_READONLY: '%s' not written\n", dirName);
        return CELL_OK;
    }
    *wrote = 1;
    char oldn[64], old[1024];
    snprintf(oldn, sizeof oldn, ".%s.old", dirName);
    build_save_path(old, sizeof old, oldn);
    int had = dir_exists(path);
    if (dir_exists(old)) {
        /* An old directory is a recovery copy, never disposable scratch.
         * If the live directory is absent, try to restore it.  If both exist,
         * a PARAM.SFO in the live directory identifies the completed generation
         * left by a crash after the staged rename; only then may the old copy
         * be cleaned up.  Otherwise retain both and abort. */
        if (had && dir_has_save(path)) {
            if (remove_save_dir(old) != 0) {
                printf("[cellSaveData] '%s': recovery cleanup incomplete; write aborted\n", dirName);
                return CELL_SAVEDATA_ERROR_ACCESS_ERROR;
            }
        } else if (!had && host_rename(old, path) == 0) had = 1;
        else {
            printf("[cellSaveData] '%s': recovery directory retained; write aborted\n", dirName);
            return CELL_SAVEDATA_ERROR_ACCESS_ERROR;
        }
    }
    if (had && host_rename(path, old) != 0) {
        /* Do not overwrite the live save in place after a refused rename.
         * The live directory is still in place; leave the staged directory for
         * diagnosis/recovery. */
        printf("[cellSaveData] '%s': could not preserve the previous save; write aborted\n",
               dirName);
        return CELL_SAVEDATA_ERROR_ACCESS_ERROR;
    }
    if (host_rename(stage, path) == 0) {
        if (had && remove_save_dir(old) != 0) {
            /* The new save is complete.  Keep the old generation for recovery
             * and report the cleanup problem, but do not turn a successful
             * commit into a failed save that the title will retry. */
            printf("[cellSaveData] '%s': new save installed; old recovery cleanup incomplete\n",
                   dirName);
        }
        return CELL_OK;
    }

    if (had && host_rename(old, path) == 0) {
        printf("[cellSaveData] '%s': staged save refused; previous save restored\n",
               dirName);
        if (remove_save_dir(stage) != 0)
            printf("[cellSaveData] '%s': staged directory cleanup incomplete\n", dirName);
    } else {
        /* If rollback itself fails, retain both directories.  In particular,
         * never delete old: it may be the only complete copy of the save. */
        printf("[cellSaveData] '%s': staged save refused; recovery directories retained\n",
               dirName);
    }
    return CELL_SAVEDATA_ERROR_ACCESS_ERROR;
}

/* ---------------------------------------------------------------------------
 * Directory list
 *
 * The saves a List/Fixed call offers: directories under the savedata root
 * whose name starts with one of the '|'-separated prefixes and that hold a
 * PARAM.SFO, sorted the way CellSaveDataSetList asks. The order is not
 * cosmetic. inFamous 2's ListAutoLoad callback loads dirList[0] and nothing
 * else, trusting the firmware to put the newest save first (it asks for
 * MODIFIEDTIME, DESCENT); unsorted, the alphabetically first save -- the
 * autosave, BCUS98125_INFAMOUS2_0 -- won over a newer manual save.
 * -----------------------------------------------------------------------*/
typedef struct savedata_dir_entry {
    CellSaveDataDirList list;   /* guest layout: dirName[32] listParam[8] reserved[8] */
    s64  mtime;                 /* of PARAM.SFO, rewritten by every save */
    char subTitle[CELL_SAVEDATA_SYSP_SUBTITLE_SIZE];
} savedata_dir_entry;

typedef struct savedata_dirs {
    savedata_dir_entry* e;
    u32 n;
} savedata_dirs;

static void savedata_dirs_free(savedata_dirs* d)
{
    free(d->e);
    d->e = NULL; d->n = 0;
}

static s64 savedata_dirs_mtime(const savedata_dirs* d, const char* name)
{
    for (u32 i = 0; d && i < d->n; i++)
        if (!strcmp(d->e[i].list.dirName, name)) return d->e[i].mtime;
    return 0;
}

static int savedata_prefix_match(const char* prefixes, const char* name)
{
    if (!prefixes || !*prefixes) return 1;
    for (const char* p = prefixes;;) {
        const char* bar = strchr(p, '|');
        size_t n = bar ? (size_t)(bar - p) : strlen(p);
        if (strncmp(name, p, n) == 0) return 1;
        if (!bar) return 0;
        p = bar + 1;
    }
}

static u32 s_sort_type, s_sort_order;

static int savedata_dir_cmp(const void* a, const void* b)
{
    const savedata_dir_entry* x = (const savedata_dir_entry*)a;
    const savedata_dir_entry* y = (const savedata_dir_entry*)b;
    int c = s_sort_type == CELL_SAVEDATA_SORTTYPE_SUBTITLE
          ? strcmp(x->subTitle, y->subTitle)
          : (x->mtime > y->mtime) - (x->mtime < y->mtime);
    if (!c) c = strcmp(x->list.dirName, y->list.dirName);
    return s_sort_order == CELL_SAVEDATA_SORTORDER_ASCENT ? c : -c;
}

/* PS3_SAVEDATA_PICK moves the named save to the head of every list, which is
 * what a title that auto-loads dirList[0] then loads. */
static u32 savedata_scan(const char* prefix, u32 sortType, u32 sortOrder, savedata_dirs* out)
{
    memset(out, 0, sizeof *out);
    const char* root = save_root();
    ensure_dirs(root);
    savedata_names s;
    if (list_dir(root, &s) < 0) return 0;
    for (u32 i = 0; i < s.n; i++) {
        size_t len = strlen(s.v[i]);
        if (s.dir[i] && s.v[i][0] == '.' && len > 5 && !strcmp(s.v[i] + len - 4, ".old")) {
            char name[64];
            snprintf(name, sizeof name, "%.*s", (int)(len - 5), s.v[i] + 1);
            savedata_recover(name);
            if (names_add(&s, name, 1)) break;
        }
    }
    out->e = (savedata_dir_entry*)calloc(s.n ? s.n : 1, sizeof *out->e);
    if (!out->e) { names_free(&s); return 0; }
    for (u32 i = 0; i < s.n; i++) {
        const char* name = s.v[i];
        if (!s.dir[i] || name[0] == '.' || strlen(name) >= CELL_SAVEDATA_DIRNAME_SIZE ||
            !savedata_prefix_match(prefix, name))
            continue;
        int dup = 0;
        for (u32 k = 0; k < out->n && !dup; k++) dup = !strcmp(out->e[k].list.dirName, name);
        char path[1024], sfo[1024];
        build_save_path(path, sizeof path, name);
        path_join(sfo, sizeof sfo, path, "PARAM.SFO");
        HOST_STAT_T st;
        if (dup || !dir_exists(path) || HOST_STAT(sfo, &st) != 0) continue;
        savedata_dir_entry* e = &out->e[out->n++];
        CellSaveDataSystemFileParam param;
        read_param_sfo(path, &param, NULL);
        strncpy(e->list.dirName, name, CELL_SAVEDATA_DIRNAME_SIZE - 1);
        memcpy(e->list.listParam, param.listParam, CELL_SAVEDATA_SYSP_LPARAM_SIZE);
        memcpy(e->subTitle, param.subTitle, sizeof e->subTitle);
        e->subTitle[sizeof e->subTitle - 1] = '\0';
        s64 at, ct;
        host_times(&st, &at, &e->mtime, &ct);
    }
    names_free(&s);
    s_sort_type = sortType;
    s_sort_order = sortOrder;
    qsort(out->e, out->n, sizeof *out->e, savedata_dir_cmp);
    const char* pick = getenv("PS3_SAVEDATA_PICK");
    for (u32 i = 1; pick && *pick && i < out->n; i++) {
        if (strcmp(out->e[i].list.dirName, pick)) continue;
        savedata_dir_entry t = out->e[i];
        memmove(&out->e[1], &out->e[0], i * sizeof *out->e);
        out->e[0] = t;
        break;
    }
    printf("[cellSaveData] saves matching '%s' (sort %u/%u): %u", prefix ? prefix : "",
           sortType, sortOrder, out->n);
    for (u32 i = 0; i < out->n && i < 12; i++)
        printf("%s%s", i ? ", " : " -> ", out->e[i].list.dirName);
    printf("\n");
    return out->n;
}


/* ---------------------------------------------------------------------------
 * Guest-callback marshalling
 *
 * The funcStat / funcFile callbacks the game registers are GUEST function
 * pointers (OPD addresses), not host-callable. We have to:
 *   1. Allocate guest memory for the StatGet/StatSet/CBResult structures
 *   2. Write the structs in big-endian format
 *   3. Dispatch the OPD via g_ps3_guest_caller with the guest pointers
 *   4. Read the structures back (game may have updated CBResult.result)
 *
 * Layout (sizes in PS3 ABI, all big-endian, 32-bit pointers):
 *   CellSaveDataCBResult:    4 + 4 + 4 + 4 + 4                = 20 bytes
 *   CellSaveDataStatGet:     4 + 4 + 56 + 1552 + 4*5 + 4      = 1640 bytes
 *   CellSaveDataStatSet:     4 + 4 + 4                        = 12 bytes (pointers + reCreateMode)
 *
 * We use a fixed scratch region at 0x024E0000 (128 KB, just before the
 * cmdbuf region at 0x02500000). Only one savedata operation is in flight
 * at a time, so a bump allocator is sufficient.
 * -----------------------------------------------------------------------*/

#define SAVEDATA_SCRATCH_BASE  0x024E0000u
#define SAVEDATA_SCRATCH_SIZE  0x00020000u  /* 128 KB */

static uint32_t s_scratch_base = SAVEDATA_SCRATCH_BASE;
static uint32_t s_scratch_size = SAVEDATA_SCRATCH_SIZE;
static uint32_t s_scratch_next = SAVEDATA_SCRATCH_BASE;

/* Configure a committed, runtime-owned guest window before guest execution.
 * Ports with modules at the legacy default must supply nonoverlapping space. */
s32 cellSaveData_set_scratch_region(u32 base, u32 size)
{
    if (!base || (base & 15) || size < 0x20000u || (u64)base + size > UINT32_MAX)
        return CELL_SAVEDATA_ERROR_PARAM;
    s_scratch_base = base; s_scratch_size = size; s_scratch_next = base;
    return CELL_OK;
}

static void scratch_reset(void) { s_scratch_next = s_scratch_base; }

static uint32_t scratch_alloc(uint32_t size)
{
    /* 16-byte align */
    size = (size + 0xF) & ~0xFu;
    if ((u64)s_scratch_next + size > (u64)s_scratch_base + s_scratch_size)
        return 0;
    uint32_t addr = s_scratch_next;
    s_scratch_next += size;
    /* Zero-init */
    memset(vm_base + addr, 0, size);
    return addr;
}

/* Big-endian struct field writers. Offsets are in PS3 ABI layout.
 *
 * CellSaveDataCBResult (sysutil_savedata.h) is 20 bytes, and invalidMsg is a
 * POINTER, not an inline buffer:
 *   int   result;                +0
 *   unsigned int progressBarInc; +4
 *   int   errNeedSizeKB;         +8
 *   char *invalidMsg;            +12   (32-bit guest pointer, NULL when unused)
 *   void *userdata;              +16   (32-bit guest pointer)
 *
 * userdata is the pointer the title handed to cellSaveData*(..., userdata) and
 * it MUST be echoed back here: a callback typically recovers its own object
 * from it. LBP's funcStat is literally
 *     v = cbResult->userdata; r = (*(v+104))(cbResult, get, set); ...
 * so leaving it zero made it dispatch through guest address 104, read the VM's
 * zero-fill, and report CELL_SAVEDATA_CBRESULT_ERR_NODATA (-4) -- it never
 * reached its own handler at all. */
static void marshal_cbresult_init(uint32_t addr, s32 result, uint32_t userdata_ea)
{
    vm_write32(addr + 0,  (uint32_t)result);     /* result */
    vm_write32(addr + 4,  0);                    /* progressBarInc */
    vm_write32(addr + 8,  0);                    /* errNeedSizeKB */
    vm_write32(addr + 12, 0);                    /* invalidMsg = NULL */
    vm_write32(addr + 16, userdata_ea);          /* userdata (echoed back) */
}

static s32 marshal_cbresult_read_result(uint32_t addr)
{
    return (s32)vm_read32(addr + 0);
}

/* PS3 ABI layout of CellSaveDataStatGet (all big-endian on PPC, 32-bit pointers):
 *   s32 hddFreeSizeKB                     +0
 *   u32 isNewData                         +4
 *   CellSaveDataDirStat dir               +8   (s64*3 + char[32] = 56 bytes)
 *   CellSaveDataSystemFileParam getParam  +64  (128+128+1024+4+4+8+256 = 1552 bytes)
 *   u32 bind                              +1616
 *   s32 sizeKB                            +1620
 *   s32 sysSizeKB                         +1624
 *   u32 fileNum                           +1628
 *   u32 fileListNum                       +1632
 *   ptr fileList                          +1636 (32-bit guest ptr)
 *   reserved[64]                          +1640
 *   total                                 1704 bytes
 */
#define SAVEDATA_STATGET_SIZE   1704u
#define SAVEDATA_STATSET_SIZE   16u    /* setParam ptr + reCreateMode + indicator ptr */
#define SAVEDATA_CBRESULT_SIZE  20u    /* s32 + u32 + s32 + char* + void* */

/* CellSaveDataFileGet is 0x44 (excSize + reserved[64]); CellSaveDataFileSet is
 * 0x30 (fileOperation, reserved, fileType, secureFileId[16], fileName ptr,
 * fileOffset, fileSize, fileBufSize, fileBuf ptr). */
#define SAVEDATA_FILEGET_SIZE   0x44u
#define SAVEDATA_FILESET_SIZE   0x30u

/* Preserve callback-updated userdata and read the requested operation back
 * before scratch is reused. FileGet reports the previous operation's byte count. */
static s32 dispatch_func_file(uint32_t func_opd, uint32_t* userdata_ea,
                              u32 exc_size, CellSaveDataFileSet* out)
{
    if (!g_ps3_guest_caller) return CELL_SAVEDATA_CBRESULT_ERR_FAILURE;
    scratch_reset();
    u32 cb_ea = scratch_alloc(SAVEDATA_CBRESULT_SIZE);
    u32 get_ea = scratch_alloc(SAVEDATA_FILEGET_SIZE);
    u32 set_ea = scratch_alloc(SAVEDATA_FILESET_SIZE);
    if (!cb_ea || !get_ea || !set_ea) return CELL_SAVEDATA_CBRESULT_ERR_FAILURE;
    marshal_cbresult_init(cb_ea, CELL_SAVEDATA_CBRESULT_OK_NEXT, *userdata_ea);
    vm_write32(get_ea, exc_size);
    g_ps3_guest_caller(func_opd, cb_ea, get_ea, set_ea, 0, 0, 0, 0, 0);
    *userdata_ea = vm_read32(cb_ea + 16);
    memset(out, 0, sizeof(*out));
    out->fileOperation = vm_read32(set_ea);
    out->fileType = vm_read32(set_ea + 8);
    memcpy(out->secureFileId, vm_base + set_ea + 12, 16);
    u32 name = vm_read32(set_ea + 28), buffer = vm_read32(set_ea + 44);
    out->fileName = name ? (char*)vm_base + name : NULL;
    out->fileOffset = vm_read32(set_ea + 32);
    out->fileSize = vm_read32(set_ea + 36);
    out->fileBufSize = vm_read32(set_ea + 40);
    out->fileBuf = buffer ? vm_base + buffer : NULL;
    /* fread/fwrite on fileBuf go through the kernel, which cannot fault in a
     * demand-committed guest page (see sys_fs_read). Commit it first. */
    if (buffer && out->fileBufSize) vm_commit(buffer, out->fileBufSize);
    return marshal_cbresult_read_result(cb_ea);
}

static void marshal_statget_init(uint32_t addr, int is_new, const char* dirName,
                                  s32 sizeKB, u32 fileNum)
{
    vm_write32(addr + 0,    1024 * 1024);    /* hddFreeSizeKB = 1 GB */
    vm_write32(addr + 4,    is_new ? 1 : 0); /* isNewData */
    vm_write64(addr + 8,    0);              /* dir.st_atime */
    vm_write64(addr + 16,   0);              /* dir.st_mtime */
    vm_write64(addr + 24,   0);              /* dir.st_ctime */
    if (dirName) {
        size_t len = strnlen(dirName, CELL_SAVEDATA_DIRNAME_SIZE - 1);
        memcpy(vm_base + addr + 32, dirName, len);
        ((char*)vm_base)[addr + 32 + len] = 0;
    }
    /* getParam (+64..+1615) left zero — no PARAM.SFO data */
    vm_write32(addr + 1616, 0);              /* bind */
    vm_write32(addr + 1620, (uint32_t)sizeKB); /* sizeKB */
    vm_write32(addr + 1624, 0);              /* sysSizeKB */
    vm_write32(addr + 1628, fileNum);        /* fileNum */
    vm_write32(addr + 1632, 0);              /* fileListNum */
    vm_write32(addr + 1636, 0);              /* fileList ptr (NULL — no files) */
}

/* Dispatch funcStat callback via the guest-caller hook.
 * Returns the cbResult.result value the callback wrote, or
 * CELL_SAVEDATA_CBRESULT_ERR_FAILURE if no dispatcher is installed. */
static s32 dispatch_func_stat_full(uint32_t func_opd, int is_new, const char* dirName,
                                   uint32_t* userdata_ea, const CellSaveDataStatGet* input,
                                   CellSaveDataStatSet* output)
{
    if (!g_ps3_guest_caller) return CELL_SAVEDATA_CBRESULT_ERR_FAILURE;

    scratch_reset();
    uint32_t cb_ea  = scratch_alloc(SAVEDATA_CBRESULT_SIZE);
    uint32_t get_ea = scratch_alloc(SAVEDATA_STATGET_SIZE);
    uint32_t set_ea = scratch_alloc(SAVEDATA_STATSET_SIZE);
    if (!cb_ea || !get_ea || !set_ea) {
        printf("[cellSaveData] scratch alloc failed\n");
        return CELL_SAVEDATA_CBRESULT_ERR_FAILURE;
    }

    marshal_cbresult_init(cb_ea, CELL_SAVEDATA_CBRESULT_OK_NEXT, *userdata_ea);
    marshal_statget_init(get_ea, is_new, dirName, 0, 0);
    if (input) {
        vm_write32(get_ea, (u32)input->hddFreeSizeKB);
        vm_write64(get_ea + 8, (u64)input->dir.st_atime);
        vm_write64(get_ea + 16, (u64)input->dir.st_mtime);
        vm_write64(get_ea + 24, (u64)input->dir.st_ctime);
        memcpy(vm_base + get_ea + 64, &input->getParam, 1552);
        vm_write32(get_ea + 64 + 1280, input->getParam.attribute);
        vm_write32(get_ea + 1616, input->bind);
        vm_write32(get_ea + 1620, (u32)input->sizeKB);
        vm_write32(get_ea + 1624, (u32)input->sysSizeKB);
        vm_write32(get_ea + 1628, input->fileNum);
        vm_write32(get_ea + 1632, input->fileListNum);
        u32 files = input->fileListNum ? scratch_alloc(input->fileListNum * 56) : 0;
        if (input->fileListNum && !files) return CELL_SAVEDATA_CBRESULT_ERR_FAILURE;
        vm_write32(get_ea + 1636, files);
        for (u32 i = 0; i < input->fileListNum; i++) {
            const CellSaveDataFileStat* f = input->fileList + i;
            u32 dst = files + i * 56;
            vm_write32(dst, f->fileType); vm_write64(dst + 8, f->st_size);
            vm_write64(dst + 16, (u64)f->st_atime);
            vm_write64(dst + 24, (u64)f->st_mtime);
            vm_write64(dst + 32, (u64)f->st_ctime);
            memcpy(vm_base + dst + 40, f->fileName, CELL_SAVEDATA_FILENAME_SIZE);
        }
    }
    /* StatSet zero-init by scratch_alloc */

    printf("[cellSaveData] dispatching funcStat OPD=0x%08X (cb=0x%X get=0x%X set=0x%X, isNew=%d, userdata=0x%08X)\n",
           func_opd, cb_ea, get_ea, set_ea, is_new, *userdata_ea);
    g_ps3_guest_caller(func_opd, cb_ea, get_ea, set_ea, 0, 0, 0, 0, 0);

    *userdata_ea = vm_read32(cb_ea + 16);
    if (output) {
        u32 params = vm_read32(set_ea);
        output->setParam = params ? (CellSaveDataSystemFileParam*)(vm_base + params) : NULL;
        output->reCreateMode = vm_read32(set_ea + 4);
        output->indicator = NULL;
    }
    s32 result = marshal_cbresult_read_result(cb_ea);
    printf("[cellSaveData] funcStat returned cbResult.result=%d\n", result);
    return result;
}

/* List callback. (The List/Fixed entry points once called the guest OPD as a
 * HOST function pointer -- an access violation the first time a title got
 * there: Virtua Fighter 5's cellSaveDataFixedLoad, rip == OPD 0x00691F30.)
 *
 * The directory list is marshalled into the title's own
 * CellSaveDataSetBuf (SDK: "dirList uses CellSaveDataSetBuf *buf"), and the
 * directory the title picks is read back out of the GUEST CellSaveDataListSet:
 * the callers used to inspect a host listSet nothing ever filled, so every
 * List{Save,Load}2 with no existing saves returned NODATA -- Tornado
 * Outbreak's "New Game" then showed "Unable to save game data".
 *
 * Guest layouts (sysutil_savedata.h, 32-bit pointers):
 *   ListGet  { dirNum +0; dirListNum +4; dirList* +8; reserved[64] }
 *   ListSet  { focusPosition +0; focusDirName* +4; fixedListNum +8;
 *              fixedList* +12; newData* +16; reserved* +20 }
 *   NewData  { iconPosition +0; dirName* +4; icon* +8; reserved* +12 }
 *   DirList  { dirName[32]; listParam[8]; reserved[8] }  (48 bytes)
 *   SetBuf   { dirListMax +0; fileListMax +4; reserved[6]; bufSize +32; buf* +36 }
 *
 * `selected` receives the chosen directory, "" when there is none. There is
 * no user to pick from the list, so the choice follows the title's own
 * ListSet: loading, PS3_SAVEDATA_PICK when it names a listed save; saving,
 * never that (a test checkpoint is not overwritten from a menu) but the
 * new-save entry whenever the title offers one, so a free slot is used before
 * anything is overwritten; else focusPosition over fixedList -- LATEST/OLDEST
 * by modification time, DIRNAME, LISTTAIL, otherwise the head. The list
 * offered is fixedList, never dirList: that is what the title chose to show.
 * inFamous 2's "Load Game" lists every save focused on LATEST, and its "Save
 * Game" lists slots 1-9 with the first free one as new data.
 *
 * `*userdata_ea` goes in as the title's userdata and comes back as the value
 * the callback left in cbResult->userdata. */
static void guest_name(char* out, size_t cap, uint32_t ea)
{
    size_t i = 0;
    for (; ea && i + 1 < cap; i++) {
        out[i] = (char)vm_read8(ea + (uint32_t)i);
        if (!out[i]) return;
    }
    out[i] = '\0';
}

static s32 dispatch_func_select(uint32_t func_opd, const CellSaveDataDirList* dirList,
                                uint32_t dirCount, uint32_t setBuf_ea, int is_save,
                                uint32_t* userdata_ea, const savedata_dirs* dirs,
                                const char* who, char selected[64])
{
    selected[0] = '\0';
    if (!g_ps3_guest_caller) return CELL_SAVEDATA_CBRESULT_ERR_FAILURE;

    scratch_reset();
    uint32_t cb_ea  = scratch_alloc(SAVEDATA_CBRESULT_SIZE);
    uint32_t get_ea = scratch_alloc(SAVEDATA_STATGET_SIZE);
    uint32_t set_ea = scratch_alloc(SAVEDATA_STATSET_SIZE);
    if (!cb_ea || !get_ea || !set_ea) return CELL_SAVEDATA_CBRESULT_ERR_FAILURE;
    for (uint32_t i = 0; i < 24; i += 4) vm_write32(set_ea + i, 0);

    uint32_t buf_ea = setBuf_ea ? vm_read32(setBuf_ea + 36) : 0;
    uint32_t cap = setBuf_ea ? vm_read32(setBuf_ea + 32) / 48u : 0;
    if (setBuf_ea && vm_read32(setBuf_ea + 0) < cap) cap = vm_read32(setBuf_ea + 0);
    uint32_t listed = buf_ea ? (dirCount < cap ? dirCount : cap) : 0;
    for (uint32_t i = 0; i < listed; i++)
        for (uint32_t k = 0; k < 48; k++)
            vm_write8(buf_ea + i * 48 + k, (uint8_t)((const char*)&dirList[i])[k]);

    marshal_cbresult_init(cb_ea, CELL_SAVEDATA_CBRESULT_OK_NEXT, *userdata_ea);
    vm_write32(get_ea + 0, dirCount);        /* dirNum     */
    vm_write32(get_ea + 4, listed);          /* dirListNum */
    vm_write32(get_ea + 8, listed ? buf_ea : 0);

    printf("[cellSaveData] dispatching %s OPD=0x%08X (dirNum=%u listed=%u)%c",
           who, func_opd, dirCount, listed, 10);
    g_ps3_guest_caller(func_opd, cb_ea, get_ea, set_ea, 0, 0, 0, 0, 0);

    s32 result = marshal_cbresult_read_result(cb_ea);
    *userdata_ea = vm_read32(cb_ea + 16);
    const uint32_t focus_pos = vm_read32(set_ea + 0), focus = vm_read32(set_ea + 4);
    const uint32_t fixed = vm_read32(set_ea + 12), newd = vm_read32(set_ea + 16);
    uint32_t fixed_n = fixed ? vm_read32(set_ea + 8) : 0;
    if (fixed_n > CELL_SAVEDATA_LISTITEM_MAX) fixed_n = CELL_SAVEDATA_LISTITEM_MAX;
    const uint32_t new_name = newd ? vm_read32(newd + 4) : 0;

    char name[CELL_SAVEDATA_DIRNAME_SIZE + 1], want[CELL_SAVEDATA_DIRNAME_SIZE + 1];
    uint32_t pick = 0;
    const char* env_pick = getenv("PS3_SAVEDATA_PICK");
    for (uint32_t i = 0; !is_save && env_pick && *env_pick && i < fixed_n && !pick; i++) {
        guest_name(name, sizeof name, fixed + i * 48);
        if (!strcmp(name, env_pick)) pick = fixed + i * 48;
    }
    if (!pick && is_save && new_name) pick = new_name;
    if (!pick && fixed_n) {
        pick = fixed;                                             /* LISTHEAD */
        if (focus_pos == CELL_SAVEDATA_FOCUSPOS_LISTTAIL) {
            pick = fixed + (fixed_n - 1) * 48;
        } else if (focus_pos == CELL_SAVEDATA_FOCUSPOS_DIRNAME && focus) {
            guest_name(want, sizeof want, focus);
            for (uint32_t i = 0; i < fixed_n; i++) {
                guest_name(name, sizeof name, fixed + i * 48);
                if (!strcmp(name, want)) { pick = fixed + i * 48; break; }
            }
        } else if (focus_pos == CELL_SAVEDATA_FOCUSPOS_LATEST ||
                   focus_pos == CELL_SAVEDATA_FOCUSPOS_OLDEST) {
            s64 best = 0;
            for (uint32_t i = 0; i < fixed_n; i++) {
                guest_name(name, sizeof name, fixed + i * 48);
                const s64 t = savedata_dirs_mtime(dirs, name);
                if (!i || (focus_pos == CELL_SAVEDATA_FOCUSPOS_LATEST ? t > best : t < best)) {
                    best = t;
                    pick = fixed + i * 48;
                }
            }
        }
    }
    if (pick) guest_name(selected, 64, pick);
    printf("[cellSaveData] %s returned cbResult.result=%d fixed=%u focus=%u newData=%s -> '%s'%c",
           who, result, fixed_n, focus_pos, new_name ? "yes" : "no", selected, 10);
    return result;
}

static u32 savedata_content_type(const char* name)
{
    if (!strcmp(name, "ICON0.PNG")) return CELL_SAVEDATA_FILETYPE_CONTENT_ICON0;
    if (!strcmp(name, "ICON1.PAM")) return CELL_SAVEDATA_FILETYPE_CONTENT_ICON1;
    if (!strcmp(name, "PIC1.PNG")) return CELL_SAVEDATA_FILETYPE_CONTENT_PIC1;
    if (!strcmp(name, "SND0.AT3")) return CELL_SAVEDATA_FILETYPE_CONTENT_SND0;
    return CELL_SAVEDATA_FILETYPE_NORMALFILE;
}

static u32 savedata_file_type(const char* name, const savedata_files* files)
{
    u32 t = savedata_content_type(name);
    return t == CELL_SAVEDATA_FILETYPE_NORMALFILE && files_get(files, name) == 1
         ? CELL_SAVEDATA_FILETYPE_SECUREFILE : t;
}

/* Enumerate files in a save directory. Returns the count, fills fileList up
 * to max, and adds each file's size, rounded up to a KB as firmware rounds
 * it, to *kb. */
static u32 enumerate_save_files(const char* save_path, const savedata_files* files,
                                CellSaveDataFileStat* fileList, u32 max, u64* kb)
{
    u32 count = 0;
    savedata_names s;
    if (list_dir(save_path, &s) < 0)
        return 0;
    for (u32 i = 0; i < s.n; i++) {
        if (s.dir[i] || savedata_system_file(s.v[i]))
            continue;
        char full[1024];
        HOST_STAT_T st;
        path_join(full, sizeof full, save_path, s.v[i]);
        if (HOST_STAT(full, &st) != 0)
            continue;
        if (kb) *kb += ((u64)st.st_size + 1023) / 1024;
        if (count < max && fileList) {
            CellSaveDataFileStat* f = &fileList[count];
            memset(f, 0, sizeof(CellSaveDataFileStat));
            f->fileType = savedata_file_type(s.v[i], files);
            strncpy(f->fileName, s.v[i], CELL_SAVEDATA_FILENAME_SIZE - 1);
            f->st_size = (u64)st.st_size;
            host_times(&st, &f->st_atime, &f->st_mtime, &f->st_ctime);
        }
        count++;
    }
    names_free(&s);
    return count;
}

static int file_truncate(FILE* fp, u64 len)
{
    if (fflush(fp) != 0) return -1;
#if defined(_WIN32) && !defined(PS3RECOMP_UWP)
    return len <= (u64)INT64_MAX && _chsize_s(_fileno(fp), (long long)len) == 0 ? 0 : -1;
#elif defined(PS3RECOMP_UWP)
    return len <= (u64)INT64_MAX && uwp_ftruncate(fileno(fp), (int64_t)len) == 0 ? 0 : -1;
#else
    return if2_host_ftruncate64(fileno(fp), len);
#endif
}

/* Execute file callback: read/write/delete files in the save directory.
 * `files` tracks which files are SECUREFILEs; `*dirty` is set by any change. */
static s32 process_file_op(const char* save_path, CellSaveDataFileSet* set,
                           savedata_files* files, int* dirty)
{
    if (!set) return CELL_SAVEDATA_ERROR_PARAM;
    const char* name = set->fileName;
    switch (set->fileType) {
    case CELL_SAVEDATA_FILETYPE_CONTENT_ICON0: name = "ICON0.PNG"; break;
    case CELL_SAVEDATA_FILETYPE_CONTENT_ICON1: name = "ICON1.PAM"; break;
    case CELL_SAVEDATA_FILETYPE_CONTENT_PIC1: name = "PIC1.PNG"; break;
    case CELL_SAVEDATA_FILETYPE_CONTENT_SND0: name = "SND0.AT3"; break;
    case CELL_SAVEDATA_FILETYPE_SECUREFILE:
    case CELL_SAVEDATA_FILETYPE_NORMALFILE: break;
    default: return CELL_SAVEDATA_ERROR_PARAM;
    }
    if (!name || !name[0] || strnlen(name, CELL_SAVEDATA_FILENAME_SIZE) == CELL_SAVEDATA_FILENAME_SIZE ||
        strchr(name, '/') || strchr(name, '\\') || !strcmp(name, ".") || !strcmp(name, "..") ||
        savedata_system_file(name) ||
        (set->fileOperation != CELL_SAVEDATA_FILEOP_DELETE && !set->fileBuf))
        return CELL_SAVEDATA_ERROR_PARAM;
    char file_path[1024];
    path_join(file_path, sizeof file_path, save_path, name);

    switch (set->fileOperation) {
    case CELL_SAVEDATA_FILEOP_READ: {
        FILE* fp = fopen(file_path, "rb");
        if (!fp) {
            printf("[cellSaveData] file read: cannot open '%s'\n", file_path);
            return CELL_SAVEDATA_ERROR_ACCESS_ERROR;
        }
        if (set->fileOffset > 0 &&
            if2_host_seek64(fp, (int64_t)set->fileOffset, SEEK_SET) != 0) {
            fclose(fp);
            return CELL_SAVEDATA_ERROR_ACCESS_ERROR;
        }
        size_t read_size = (size_t)set->fileSize;
        if (read_size > set->fileBufSize) read_size = set->fileBufSize;
        size_t got = fread(set->fileBuf, 1, read_size, fp);
        int failed = ferror(fp);
        if (fclose(fp) != 0) failed = 1;
        return failed ? CELL_SAVEDATA_ERROR_ACCESS_ERROR : (s32)got;
    }

    case CELL_SAVEDATA_FILEOP_WRITE:
    case CELL_SAVEDATA_FILEOP_WRITE_NOTRUNC: {
        ensure_dirs(save_path);
        /* WRITE leaves the file ending where the write ends; WRITE_NOTRUNC
         * keeps whatever lies beyond it. Both create a missing file. */
        FILE* fp = NULL;
        if (set->fileOperation == CELL_SAVEDATA_FILEOP_WRITE && set->fileOffset == 0)
            fp = fopen(file_path, "wb");
        else if (!(fp = fopen(file_path, "r+b")))
            fp = fopen(file_path, "w+b");
        if (!fp) {
            printf("[cellSaveData] file write: cannot open '%s'\n", file_path);
            return CELL_SAVEDATA_ERROR_ACCESS_ERROR;
        }
        if (set->fileOffset > 0 &&
            if2_host_seek64(fp, (int64_t)set->fileOffset, SEEK_SET) != 0) {
            fclose(fp);
            return CELL_SAVEDATA_ERROR_ACCESS_ERROR;
        }
        size_t write_size = (size_t)set->fileSize;
        if (write_size > set->fileBufSize) write_size = set->fileBufSize;
        size_t wrote = fwrite(set->fileBuf, 1, write_size, fp);
        int failed = wrote != write_size;
        if (!failed && set->fileOperation == CELL_SAVEDATA_FILEOP_WRITE && set->fileOffset > 0)
            failed = file_truncate(fp, (u64)set->fileOffset + wrote) != 0;
        if (fclose(fp) != 0) failed = 1;
        if (failed) return CELL_SAVEDATA_ERROR_ACCESS_ERROR;
        files_set(files, name, set->fileType == CELL_SAVEDATA_FILETYPE_SECUREFILE);
        *dirty = 1;
        return (s32)wrote;
    }

    case CELL_SAVEDATA_FILEOP_DELETE:
        remove(file_path);
        files_remove(files, name);
        *dirty = 1;
        return 0;

    default:
        return 0;
    }
}

/* Firmware always reserves this much for PARAM.SFO and friends (RPCS3: 35). */
#define SAVEDATA_SYS_SIZE_KB 35

/* Core save/load implementation shared by List/Fixed/Auto variants */
static s32 savedata_execute_body(const char* dirName, int is_save,
                                  CellSaveDataSetBuf* setBuf,
                                  CellSaveDataStatCallback funcStat,
                                  CellSaveDataFileCallback funcFile,
                                  void* userdata)
{
    if (!dirName || !funcStat)
        return CELL_SAVEDATA_ERROR_PARAM;
    if (!savedata_dirname_ok(dirName)) {
        printf("[cellSaveData] unusable dirName '%s'\n", dirName);
        return CELL_SAVEDATA_ERROR_PARAM;
    }

    char save_path[1024];
    build_save_path(save_path, sizeof(save_path), dirName);
    savedata_recover(dirName);

    int is_new = !dir_has_save(save_path);

    printf("[cellSaveData] %s dir='%s' (new=%d)\n",
           is_save ? "SAVE" : "LOAD", dirName, is_new);

    /* If loading and directory doesn't exist, it's not an error -
       the stat callback will see isNewData=1 and can handle it */

    /* Prepare stat get */
    /* setBuf is a GUEST address, not a host pointer. Dereferencing it faulted
     * the moment the title autosaved: cellSaveDataAutoSave2 -> savedata_execute
     * read setBuf->fileListMax off a guest stack address and took an access
     * violation (0xD00DCF84 = r1+0x90). Read it out of guest memory, the way
     * the dirListMax read below already does. fileListMax is at +4. */
    u32 file_list_max = setBuf ? vm_read32((u32)(uintptr_t)setBuf + 4) : 64;
    if (file_list_max > CELL_SAVEDATA_LISTITEM_MAX) return CELL_SAVEDATA_ERROR_PARAM;
    CellSaveDataFileStat* fileList = NULL;
    u32 fileNum = 0;
    u64 size_kb = 0;
    savedata_files files;
    memset(&files, 0, sizeof files);

    if (file_list_max > 0) {
        fileList = (CellSaveDataFileStat*)calloc(file_list_max, sizeof(CellSaveDataFileStat));
        if (!fileList) return CELL_SAVEDATA_ERROR_INTERNAL;
    }

    CellSaveDataStatGet statGet;
    memset(&statGet, 0, sizeof(statGet));
    statGet.hddFreeSizeKB = 1024 * 1024; /* report 1GB free */
    statGet.isNewData = is_new ? 1 : 0;
    strncpy(statGet.dir.dirName, dirName, CELL_SAVEDATA_DIRNAME_SIZE - 1);

    if (!is_new) {
        HOST_STAT_T hst;
        if (HOST_STAT(save_path, &hst) == 0)
            host_times(&hst, &statGet.dir.st_atime, &statGet.dir.st_mtime, &statGet.dir.st_ctime);
        read_param_sfo(save_path, &statGet.getParam, &files);
        fileNum = enumerate_save_files(save_path, &files, fileList, file_list_max, &size_kb);
    }

    statGet.fileNum = fileNum;
    statGet.fileListNum = fileNum < file_list_max ? fileNum : file_list_max;
    statGet.fileList = fileList;
    statGet.bind = 0;
    statGet.sysSizeKB = SAVEDATA_SYS_SIZE_KB;
    statGet.sizeKB = is_new ? 0 : (s32)(size_kb + SAVEDATA_SYS_SIZE_KB);

    /* Call stat callback */
    CellSaveDataCBResult cbResult;
    memset(&cbResult, 0, sizeof(cbResult));
    cbResult.result = CELL_SAVEDATA_CBRESULT_OK_NEXT;

    CellSaveDataStatSet statSet;
    memset(&statSet, 0, sizeof(statSet));

    /* Same guest-OPD-as-host-pointer bug as funcFile below: this jumped into
     * guest memory as host code -- ACCESS VIOLATION: execute at host 0x34C250
     * -- the moment Tokyo Jungle autosaved. Route it through the marshalling
     * dispatcher, which builds StatGet/StatSet in guest memory. */
    u32 callback_userdata = (u32)(uintptr_t)userdata;
    cbResult.result = dispatch_func_stat_full((uint32_t)(uintptr_t)funcStat, is_new,
                         dirName, &callback_userdata, &statGet, &statSet);

    if (cbResult.result < 0) {
        printf("[cellSaveData] stat callback returned error %d\n", cbResult.result);
        free(fileList);
        if (cbResult.result == CELL_SAVEDATA_CBRESULT_ERR_NODATA)
            return CELL_SAVEDATA_ERROR_NODATA;
        return CELL_SAVEDATA_ERROR_CBRESULT;
    }

    /* setParam usually points into the StatGet scratch (inFamous 2 edits
     * getParam in place), which the file callbacks reuse: copy it now. */
    CellSaveDataSystemFileParam params;
    int have_params = 0;
    if (is_save && statSet.setParam) {
        memcpy(&params, statSet.setParam, sizeof(params));
        params.attribute = ps3_bswap32(params.attribute);
        have_params = 1;
    }

    /* A save is built in ".NAME.tmp" -- a copy of the current save, or empty
     * when the title asks for it to be recreated (inFamous 2 always does:
     * reCreateMode RECREATE_YES) -- and swapped in by savedata_commit. */
    const char* work = save_path;
    char stage[1024];
    int staged = 0, dirty = have_params;
    if (is_save) {
        const u32 recreate = statSet.reCreateMode & CELL_SAVEDATA_RECREATE_MASK;
        const int fresh = is_new || recreate == CELL_SAVEDATA_RECREATE_YES ||
                          recreate == CELL_SAVEDATA_RECREATE_YES_RESET_OWNER;
        char stage_name[64];
        snprintf(stage_name, sizeof stage_name, ".%s.tmp", dirName);
        build_save_path(stage, sizeof stage, stage_name);
        ensure_dirs(save_root());
        if (dir_exists(stage)) remove_save_dir(stage);
        HOST_MKDIR(stage);
        if (!dir_exists(stage) || (!fresh && copy_save_files(save_path, stage) != 0)) {
            printf("[cellSaveData] cannot stage '%s'\n", stage);
            if (dir_exists(stage)) remove_save_dir(stage);
            free(fileList);
            return CELL_SAVEDATA_ERROR_ACCESS_ERROR;
        }
        if (fresh && !is_new) {
            printf("[cellSaveData] recreating '%s' (reCreateMode=%u)\n", dirName, recreate);
            memset(&files, 0, sizeof files);
            dirty = 1;
        }
        if (is_new && !have_params)
            printf("[cellSaveData] new save '%s' set no setParam: no PARAM.SFO\n", dirName);
        work = stage;
        staged = 1;
    }

    /* Each NEXT callback requests one operation. LAST ends the sequence;
     * its zero-initialized FileSet is not an implicit read request. */
    if (funcFile && cbResult.result == CELL_SAVEDATA_CBRESULT_OK_NEXT) {
        u32 exc_size = 0;
        while (1) {
            CellSaveDataFileSet fileSet;
            cbResult.result = dispatch_func_file((u32)(uintptr_t)funcFile,
                                                 &callback_userdata, exc_size, &fileSet);
            if (cbResult.result != CELL_SAVEDATA_CBRESULT_OK_NEXT) break;
            s32 exc = process_file_op(work, &fileSet, &files, &dirty);
            printf("[cellSaveData] file op=%u type=%u name='%s' off=%u size=%u buf=%u -> %d\n",
                   fileSet.fileOperation, fileSet.fileType,
                   fileSet.fileName ? fileSet.fileName : "", fileSet.fileOffset,
                   fileSet.fileSize, fileSet.fileBufSize, exc);
            if (exc < 0) {
                if (staged) remove_save_dir(stage);
                free(fileList);
                return exc;
            }
            exc_size = (u32)exc;
        }
    }

    free(fileList);

    if (cbResult.result < 0) {
        printf("[cellSaveData] file callback returned error %d%s\n", cbResult.result,
               staged ? "; the previous save is kept" : "");
        if (staged) remove_save_dir(stage);
        if (cbResult.result == CELL_SAVEDATA_CBRESULT_ERR_NODATA)
            return CELL_SAVEDATA_ERROR_NODATA;
        return CELL_SAVEDATA_ERROR_CBRESULT;
    }

    int wrote = 0;
    if (staged && !dirty) {
        remove_save_dir(stage);
    } else if (staged) {
        const CellSaveDataSystemFileParam* p =
            have_params ? &params : (is_new ? NULL : &statGet.getParam);
        if (p && savedata_write_sfo(stage, p, dirName, &files) != 0) {
            printf("[cellSaveData] cannot write PARAM.SFO for '%s'\n", dirName);
            remove_save_dir(stage);
            return CELL_SAVEDATA_ERROR_ACCESS_ERROR;
        }
        s32 rc = savedata_commit(dirName, stage, save_path, &wrote);
        if (rc != CELL_OK) return rc;
    }

    /* The text the save carries now: what the title set, else (unchanged,
     * recreated, or loaded) what its PARAM.SFO held. */
    {
        const CellSaveDataSystemFileParam* t =
            have_params ? &params : (is_new ? NULL : &statGet.getParam);
        if (t) savedata_note_text(dirName, t, wrote);
    }
    savedata_note_op(dirName, wrote);
    printf("[cellSaveData] %s complete for '%s'%s\n",
           is_save ? "SAVE" : "LOAD", dirName, is_save ? (dirty ? "" : " (unchanged)") : "");
    return CELL_OK;
}

static s32 savedata_execute(const char* dirName, int is_save,
                             CellSaveDataSetBuf* setBuf,
                             CellSaveDataStatCallback funcStat,
                             CellSaveDataFileCallback funcFile,
                             void* userdata)
{
    savedata_busy(1);
    const s32 r = savedata_execute_body(dirName, is_save, setBuf, funcStat, funcFile, userdata);
    savedata_busy(-1);
    return r;
}

/* ---------------------------------------------------------------------------
 * API implementations
 * -----------------------------------------------------------------------*/

/* List{Save,Load}2: offer the saves, let funcList choose, then run the
 * stat/file sequence on the choice.
 *
 * Nothing to choose -- no fixedList entry and, saving, no new-data slot -- is
 * the firmware's empty list closed by the user: CELL_SAVEDATA_RET_CANCEL.
 * It used to be CELL_SAVEDATA_ERROR_NODATA, and inFamous 2 answers any error
 * from these two with "There was an error loading." (or saving) and calls
 * again, forever; CANCEL takes it back to its menu. */
static s32 savedata_list_body(const char* fn, int is_save, CellSaveDataSetList* setList,
                              CellSaveDataSetBuf* setBuf, CellSaveDataListCallback funcList,
                              CellSaveDataStatCallback funcStat, CellSaveDataFileCallback funcFile,
                              void* userdata)
{
    if (!setList || !setBuf || !funcList || !funcStat)
        return CELL_SAVEDATA_ERROR_PARAM;

    /* CellSaveDataSetList is { u32 sortType; u32 sortOrder; char* dirNamePrefix; }
     * and CellSaveDataSetBuf starts with u32 dirListMax -- guest layout, so the
     * prefix EA is the word at +8 and needs translating before it is used as a
     * host string. The host structs put dirNamePrefix at +8 as an 8-byte
     * pointer, so a cast would have read half of it plus padding. */
    const u32 sl = (u32)(uintptr_t)setList;
    const char* prefix = savedata_host_str((const char*)(uintptr_t)vm_read32(sl + 8));
    savedata_dirs dirs;
    savedata_scan(prefix ? prefix : "", vm_read32(sl + 0), vm_read32(sl + 4), &dirs);
    CellSaveDataDirList* dirList = (CellSaveDataDirList*)calloc(dirs.n ? dirs.n : 1,
                                                                sizeof(CellSaveDataDirList));
    if (!dirList) { savedata_dirs_free(&dirs); return CELL_SAVEDATA_ERROR_INTERNAL; }
    for (u32 i = 0; i < dirs.n; i++) dirList[i] = dirs.e[i].list;

    char selectedDir[64];
    u32 ud = (u32)(uintptr_t)userdata;
    s32 result = dispatch_func_select((uint32_t)(uintptr_t)funcList, dirList, dirs.n,
                                      (uint32_t)(uintptr_t)setBuf, is_save, &ud, &dirs,
                                      "funcList", selectedDir);
    free(dirList);
    savedata_dirs_free(&dirs);

    if (result < 0)
        return CELL_SAVEDATA_ERROR_CBRESULT;
    if (result == CELL_SAVEDATA_CBRESULT_OK_LAST ||
        result == CELL_SAVEDATA_CBRESULT_OK_LAST_NOCONFIRM)
        return CELL_OK;
    if (!selectedDir[0]) {
        printf("[cellSaveData] %s: nothing to select -> CELL_SAVEDATA_RET_CANCEL\n", fn);
        return CELL_SAVEDATA_RET_CANCEL;
    }
    return savedata_execute(selectedDir, is_save, setBuf, funcStat, funcFile,
                            (void*)(uintptr_t)ud);
}

static s32 savedata_list(const char* fn, int is_save, CellSaveDataSetList* setList,
                         CellSaveDataSetBuf* setBuf, CellSaveDataListCallback funcList,
                         CellSaveDataStatCallback funcStat, CellSaveDataFileCallback funcFile,
                         void* userdata)
{
    savedata_busy(1);
    const s32 r = savedata_list_body(fn, is_save, setList, setBuf, funcList, funcStat, funcFile, userdata);
    savedata_busy(-1);
    return r;
}

s32 cellSaveDataListSave2(u32 version, CellSaveDataSetList* setList,
                           CellSaveDataSetBuf* setBuf,
                           CellSaveDataListCallback funcList,
                           CellSaveDataStatCallback funcStat,
                           CellSaveDataFileCallback funcFile,
                           u32 container, void* userdata)
{
    (void)container;
    printf("[cellSaveData] ListSave2(version=%u)\n", version);
    return savedata_list("ListSave2", 1, setList, setBuf, funcList, funcStat, funcFile, userdata);
}

s32 cellSaveDataListLoad2(u32 version, CellSaveDataSetList* setList,
                           CellSaveDataSetBuf* setBuf,
                           CellSaveDataListCallback funcList,
                           CellSaveDataStatCallback funcStat,
                           CellSaveDataFileCallback funcFile,
                           u32 container, void* userdata)
{
    (void)container;
    printf("[cellSaveData] ListLoad2(version=%u)\n", version);
    return savedata_list("ListLoad2", 0, setList, setBuf, funcList, funcStat, funcFile, userdata);
}

/* Fixed callbacks have CellSaveDataFixedSet, not CellSaveDataListSet.
 * Marshal the PS3 layouts (32-bit pointers, big endian) and enter the guest
 * through its OPD bridge. Layout reference: RPCS3 cellSaveData.h. */
/* savedata_fixed's early returns were all silent, so a title whose save-data
 * load never completes produced exactly one log line ("FixedLoad2") and no hint
 * which of a dozen validation branches rejected it. Virtua Fighter 5 sits in
 * cellSaveDataFixedLoad2 and repeatedly offers to cancel the load; naming the
 * branch is the difference between that and a day of bisecting. Diagnostic
 * only -- the value returned is unchanged. */
static void savedata_reject_log(const char* fn, const char* why, int rc)
{
    printf("[cellSaveData] %s: %s (rc=0x%08X)\n", fn, why, (unsigned)rc);
}
#define SAVEDATA_REJECT(rc, why) \
    do { savedata_reject_log(__func__, (why), (rc)); return (rc); } while (0)

static s32 savedata_fixed_body(int is_save, CellSaveDataSetList* setList,
                              CellSaveDataSetBuf* setBuf, CellSaveDataFixedCallback funcFixed,
                              CellSaveDataStatCallback funcStat, CellSaveDataFileCallback funcFile,
                              void* userdata)
{
    if (!setList || !setBuf || !funcFixed)
        SAVEDATA_REJECT(CELL_SAVEDATA_ERROR_PARAM, "setList/setBuf/funcFixed is NULL");
    if (!g_ps3_guest_caller)
        SAVEDATA_REJECT(CELL_SAVEDATA_ERROR_INTERNAL, "no guest caller installed");
    const char* root = save_root();
    if (!root || !*root)
        SAVEDATA_REJECT(CELL_SAVEDATA_ERROR_ACCESS_ERROR, "no absolute savedata root");
    u32 dir_max = vm_read32((u32)(uintptr_t)setBuf);
    if (dir_max > CELL_SAVEDATA_DIRLIST_MAX)
        SAVEDATA_REJECT(CELL_SAVEDATA_ERROR_PARAM, "dirListMax over CELL_SAVEDATA_DIRLIST_MAX");
    u32 prefix = vm_read32((u32)(uintptr_t)setList + 8);
    savedata_dirs dirs;
    u32 count = savedata_scan(prefix ? (char*)vm_base + prefix : "",
                              vm_read32((u32)(uintptr_t)setList),
                              vm_read32((u32)(uintptr_t)setList + 4), &dirs);
    u32 listed = count < dir_max ? count : dir_max;
    scratch_reset();
    u32 cb = scratch_alloc(SAVEDATA_CBRESULT_SIZE);
    u32 get = scratch_alloc(0x4C); /* dirNum, dirListNum, dirList, reserved[64] */
    u32 set = scratch_alloc(12);   /* dirName, newIcon, option */
    u32 list = listed ? scratch_alloc(listed * 48) : 0;
    if (!cb || !get || !set || (listed && !list)) {
        savedata_dirs_free(&dirs); return CELL_SAVEDATA_ERROR_INTERNAL;
    }
    marshal_cbresult_init(cb, CELL_SAVEDATA_CBRESULT_OK_NEXT, (u32)(uintptr_t)userdata);
    vm_write32(get, count); vm_write32(get + 4, listed); vm_write32(get + 8, list);
    for (u32 i = 0; i < listed; i++) memcpy(vm_base + list + i * 48, &dirs.e[i].list, 48);
    savedata_dirs_free(&dirs);
    g_ps3_guest_caller((u32)(uintptr_t)funcFixed, cb, get, set, 0, 0, 0, 0, 0);
    s32 result = marshal_cbresult_read_result(cb);
    if (result == CELL_SAVEDATA_CBRESULT_OK_LAST ||
        result == CELL_SAVEDATA_CBRESULT_OK_LAST_NOCONFIRM) return CELL_OK;
    if (result != CELL_SAVEDATA_CBRESULT_OK_NEXT) {
        /* Name the value: the title chose this, so it says WHY it refused --
         * ERR_NODATA on a load means the dirList we handed it was empty or
         * held nothing it recognised, which is a different bug from a broken
         * save or a marshalling mistake. */
        const char* w = "funcFixed returned an unknown cbresult";
        switch (result) {
        case CELL_SAVEDATA_CBRESULT_ERR_NOSPACE: w = "funcFixed: ERR_NOSPACE"; break;
        case CELL_SAVEDATA_CBRESULT_ERR_FAILURE: w = "funcFixed: ERR_FAILURE"; break;
        case CELL_SAVEDATA_CBRESULT_ERR_BROKEN:  w = "funcFixed: ERR_BROKEN";  break;
        case CELL_SAVEDATA_CBRESULT_ERR_NODATA:  w = "funcFixed: ERR_NODATA -- it found nothing it wanted in our dirList"; break;
        case CELL_SAVEDATA_CBRESULT_ERR_INVALID: w = "funcFixed: ERR_INVALID"; break;
        }
        printf("[cellSaveData] savedata_fixed: cbresult=%d listed=%u/%u prefix='%s' root='%s'\n",
               result, listed, count,
               prefix ? (const char*)(vm_base + prefix) : "", save_root());
        SAVEDATA_REJECT(CELL_SAVEDATA_ERROR_CBRESULT, w);
    }
    if (!funcStat)
        SAVEDATA_REJECT(CELL_SAVEDATA_ERROR_PARAM, "funcStat is NULL");
    u32 selected = vm_read32(set);
    if (!selected || vm_read32(set + 8) > 1)
        SAVEDATA_REJECT(CELL_SAVEDATA_ERROR_PARAM, "funcFixed set no dirName, or an out-of-range option");
    const char* name = (const char*)vm_base + selected;
    size_t len = strnlen(name, CELL_SAVEDATA_DIRNAME_SIZE);
    if (!len || len == CELL_SAVEDATA_DIRNAME_SIZE || strchr(name, '/') ||
        strchr(name, '\\') || strcmp(name, ".") == 0 || strcmp(name, "..") == 0)
        SAVEDATA_REJECT(CELL_SAVEDATA_ERROR_PARAM, "funcFixed set an unusable dirName");
    /* The selected string may be inside callback scratch, reused by funcStat. */
    char directory[CELL_SAVEDATA_DIRNAME_SIZE];
    memcpy(directory, name, len + 1);
    printf("[cellSaveData] %s: proceeding with dir='%s' (%u listed)\n",
           __func__, directory, listed);
    return savedata_execute(directory, is_save, setBuf, funcStat, funcFile,
                            (void*)(uintptr_t)vm_read32(cb + 16));
}

static s32 savedata_fixed(int is_save, CellSaveDataSetList* setList,
                         CellSaveDataSetBuf* setBuf, CellSaveDataFixedCallback funcFixed,
                         CellSaveDataStatCallback funcStat, CellSaveDataFileCallback funcFile,
                         void* userdata)
{
    savedata_busy(1);
    const s32 r = savedata_fixed_body(is_save, setList, setBuf, funcFixed, funcStat, funcFile, userdata);
    savedata_busy(-1);
    return r;
}

s32 cellSaveDataFixedSave2(u32 version, CellSaveDataSetList* setList,
                            CellSaveDataSetBuf* setBuf,
                            CellSaveDataFixedCallback funcFixed,
                            CellSaveDataStatCallback funcStat,
                            CellSaveDataFileCallback funcFile,
                            u32 container, void* userdata)
{
    (void)container;
    printf("[cellSaveData] FixedSave2(version=%u)\n", version);
    return savedata_fixed(1, setList, setBuf, funcFixed, funcStat, funcFile, userdata);
}

s32 cellSaveDataFixedLoad2(u32 version, CellSaveDataSetList* setList,
                            CellSaveDataSetBuf* setBuf,
                            CellSaveDataFixedCallback funcFixed,
                            CellSaveDataStatCallback funcStat,
                            CellSaveDataFileCallback funcFile,
                            u32 container, void* userdata)
{
    (void)container;
    printf("[cellSaveData] FixedLoad2(version=%u)\n", version);
    return savedata_fixed(0, setList, setBuf, funcFixed, funcStat, funcFile, userdata);
}

s32 cellSaveDataListAutoLoad(u32 version, u32 errDialog,
                            CellSaveDataSetList* setList, CellSaveDataSetBuf* setBuf,
                            CellSaveDataFixedCallback funcFixed,
                            CellSaveDataStatCallback funcStat,
                            CellSaveDataFileCallback funcFile,
                            u32 container, void* userdata)
{
    (void)container;
    if (errDialog > 2) return CELL_SAVEDATA_ERROR_PARAM;
    printf("[cellSaveData] ListAutoLoad(version=%u)\n", version);
    return savedata_fixed(0, setList, setBuf, funcFixed, funcStat, funcFile, userdata);
}

s32 cellSaveDataAutoSave2(u32 version, const char* dirName,
                           u32 errDialog,
                           CellSaveDataSetBuf* setBuf,
                           CellSaveDataStatCallback funcStat,
                           CellSaveDataFileCallback funcFile,
                           u32 container, void* userdata)
{
    dirName = savedata_host_str(dirName);
    printf("[cellSaveData] AutoSave2(version=%u, dir='%s')\n",
           version, dirName ? dirName : "<null>");

    /* Delegate to the non-_2 entry, which marshals. This used to call
     * savedata_execute(), which invokes funcStat as a HOST function pointer
     * with HOST struct addresses -- but funcStat is a guest OPD and the structs
     * must live in guest memory, so the callback wrote nothing the caller could
     * read and the first dereference faulted. The Simpsons Arcade Game crashed
     * exactly here on its first boot, creating its profile right after
     * AutoLoad2 had correctly reported ERR_NODATA. The two entries take
     * identical arguments; _2 is just the newer SDK name.
     *
     * savedata_execute() is still behind the List* and Fixed* entries and
     * carries the same defect for each of them. Fixing those needs list/file
     * marshalling that dispatch_func_stat does not do yet, so they are left
     * alone until a title actually reaches one. */
    return cellSaveDataAutoSave(version, dirName, errDialog, setBuf,
                                funcStat, funcFile, container, userdata);
}

s32 cellSaveDataAutoLoad2(u32 version, const char* dirName,
                           u32 errDialog,
                           CellSaveDataSetBuf* setBuf,
                           CellSaveDataStatCallback funcStat,
                           CellSaveDataFileCallback funcFile,
                           u32 container, void* userdata)
{
    dirName = savedata_host_str(dirName);
    (void)version; (void)errDialog; (void)setBuf; (void)funcFile;
    (void)container;
    printf("[cellSaveData] AutoLoad2(version=%u, dir='%s')\n",
           version, dirName ? dirName : "<null>");

    if (!dirName || !setBuf || !funcStat)
        return CELL_SAVEDATA_ERROR_PARAM;

    /* funcStat is the GAME's guest-OPD address. Marshal StatGet/Set/CB
     * into guest BE memory and dispatch through g_ps3_guest_caller.
     * Even on first-run-no-data, the game observes funcStat fire with
     * isNewData=1 so its title state machine can advance. */
    char save_path[1024];
    build_save_path(save_path, sizeof(save_path), dirName);
    int is_new = !dir_has_save(save_path);

    (void)is_new;
    /* Full sequence: funcStat, then the funcFile loop that reads the files.
     * Stopping after funcStat (OK_NEXT) left a title with a save on disk
     * waiting for its data forever -- GH3's second boot sat on "Checking HDD".
     *
     * flОw first-boot: its funcStat returns ERR_NODATA on a new profile
     * (isNewData=1). The callback already ran and told the game "no save",
     * so report AutoLoad as CELL_OK -- an ERROR return leaves the title
     * parked in MODE_AUTO_LOAD (no app loop, no flips).
     * Per the SDK the correct return here is CELL_SAVEDATA_ERROR_NODATA,
     * and a real title handles it; that flОw does not is a bug somewhere in
     * its MODE_AUTO_LOAD state machine we have not tracked down. Keep the
     * compat return until that is understood -- it was dropped once already
     * in the fold merge and cost a boot regression. */
    s32 r = savedata_execute(dirName, 0, setBuf, funcStat, funcFile, userdata);
    return r == CELL_SAVEDATA_ERROR_NODATA ? CELL_OK : r;
}

s32 cellSaveDataDelete2(u32 container)
{
    printf("[cellSaveData] Delete2(container=%u)\n", container);

    /* Without a directory name we can't delete anything meaningful.
       This variant typically shows a UI for deletion - just succeed. */
    return CELL_OK;
}

/* ---------------------------------------------------------------------------
 * Old / non-_2 variants — same wrapper pattern as the _2 versions, with
 * the same guest-callback caveat.
 *
 * Older PS3 SDK builds (e.g. our flOw NPUA80001 dump) link the original
 * cellSaveDataAutoSave / AutoLoad / Delete instead of the _2 variants
 * RPCS3's flOw build uses. Same semantics, different NID.
 * -----------------------------------------------------------------------*/
/* The pre-3.00 List/Fixed entry points. Identical to their "2" forms except
 * that v2 added a trailing `userdata` the callbacks echo back; RPCS3 forwards
 * v1 with userdata = NULL and so do we. Registering only the "2" forms left a
 * title on the older API getting the unresolved-NID default, so its save-data
 * callbacks never fired and whatever it was loading never completed. Virtua
 * Fighter 5 calls FixedLoad during its boot and stops there.
 *
 * Same shape as cellMsgDialogOpen vs Open2 and cellGameDataCheckCreate vs
 * Create2 -- three of the four v1/v2 pairs in this tree had the same gap. */
s32 cellSaveDataListSave(u32 version, CellSaveDataSetList* setList,
                         CellSaveDataSetBuf* setBuf,
                         CellSaveDataListCallback funcList,
                         CellSaveDataStatCallback funcStat,
                         CellSaveDataFileCallback funcFile, u32 container)
{
    return cellSaveDataListSave2(version, setList, setBuf, funcList, funcStat,
                                 funcFile, container, NULL);
}

s32 cellSaveDataListLoad(u32 version, CellSaveDataSetList* setList,
                         CellSaveDataSetBuf* setBuf,
                         CellSaveDataListCallback funcList,
                         CellSaveDataStatCallback funcStat,
                         CellSaveDataFileCallback funcFile, u32 container)
{
    return cellSaveDataListLoad2(version, setList, setBuf, funcList, funcStat,
                                 funcFile, container, NULL);
}

s32 cellSaveDataFixedSave(u32 version, CellSaveDataSetList* setList,
                          CellSaveDataSetBuf* setBuf,
                          CellSaveDataFixedCallback funcFixed,
                          CellSaveDataStatCallback funcStat,
                          CellSaveDataFileCallback funcFile, u32 container)
{
    return cellSaveDataFixedSave2(version, setList, setBuf, funcFixed, funcStat,
                                  funcFile, container, NULL);
}

s32 cellSaveDataFixedLoad(u32 version, CellSaveDataSetList* setList,
                          CellSaveDataSetBuf* setBuf,
                          CellSaveDataFixedCallback funcFixed,
                          CellSaveDataStatCallback funcStat,
                          CellSaveDataFileCallback funcFile, u32 container)
{
    return cellSaveDataFixedLoad2(version, setList, setBuf, funcFixed, funcStat,
                                  funcFile, container, NULL);
}

s32 cellSaveDataAutoSave(u32 version, const char* dirName,
                          u32 errDialog,
                          CellSaveDataSetBuf* setBuf,
                          CellSaveDataStatCallback funcStat,
                          CellSaveDataFileCallback funcFile,
                          u32 container, void* userdata)
{
    dirName = savedata_host_str(dirName);
    (void)errDialog; (void)funcFile; (void)container;
    printf("[cellSaveData] AutoSave(version=%u, dir='%s')\n",
           version, dirName ? dirName : "<null>");
    if (!dirName || !setBuf || !funcStat)
        return CELL_SAVEDATA_ERROR_PARAM;

    /* This used to return CELL_OK WITHOUT running funcStat -- the game believed
     * its profile saved while nothing happened (silent data loss). Run the
     * guest funcStat callback the same proven way cellSaveDataAutoLoad does
     * (dispatch_func_stat marshals through g_ps3_guest_caller). The callback
     * fires and returns a real result the game can act on. (Persisting the file
     * bytes needs the funcFile marshalling loop; the stat callback running is
     * the correct, honest first step and matches the load path's behaviour.) */
    char save_path[1024];
    build_save_path(save_path, sizeof(save_path), dirName);
    int is_new = !dir_has_save(save_path);

    (void)is_new;
    /* Run the whole sequence: funcStat, then the funcFile loop that writes the
     * files. Stopping after funcStat left the title waiting for file callbacks
     * that never came -- GH3 sat on "Saving..." forever after its first
     * autosave. savedata_execute marshals both callbacks through guest memory
     * (dispatch_func_stat_full / dispatch_func_file). */
    return savedata_execute(dirName, 1, setBuf, funcStat, funcFile, userdata);
}

s32 cellSaveDataAutoLoad(u32 version, const char* dirName,
                          u32 errDialog,
                          CellSaveDataSetBuf* setBuf,
                          CellSaveDataStatCallback funcStat,
                          CellSaveDataFileCallback funcFile,
                          u32 container, void* userdata)
{
    dirName = savedata_host_str(dirName);
    (void)version; (void)errDialog; (void)setBuf; (void)funcFile;
    (void)container;
    printf("[cellSaveData] AutoLoad(version=%u, dir='%s')\n",
           version, dirName ? dirName : "<null>");
    if (!dirName || !setBuf || !funcStat)
        return CELL_SAVEDATA_ERROR_PARAM;

    char save_path[1024];
    build_save_path(save_path, sizeof(save_path), dirName);
    int is_new = !dir_has_save(save_path);

    (void)is_new;
    /* Same as cellSaveDataAutoLoad2 above, including flОw's first-boot compat
     * return (it calls this old non-_2 variant). */
    s32 r = savedata_execute(dirName, 0, setBuf, funcStat, funcFile, userdata);
    return r == CELL_SAVEDATA_ERROR_NODATA ? CELL_OK : r;
}

s32 cellSaveDataDelete(u32 version, const char* dirName,
                        u32 container)
{
    (void)version;
    dirName = savedata_host_str(dirName);
    printf("[cellSaveData] Delete(dir='%s', container=%u)\n",
           dirName ? dirName : "<null>", container);
    return CELL_OK;
}

/* ---------------------------------------------------------------------------
 * User variants (cellSaveDataUserAutoSave/Load): same as the non-User forms
 * with a userId inserted after version. The trailing userdata is the guest's
 * NINTH argument (on the guest stack, not in r3-r10) — the generic adapter
 * only passes 8 registers, so declare 8 params and pass NULL through.
 * LittleBigPlanet auto-loads its profile through UserAutoLoad at boot.
 * -----------------------------------------------------------------------*/
s32 cellSaveDataUserAutoSave(u32 version, u32 userId, const char* dirName,
                             u32 errDialog, CellSaveDataSetBuf* setBuf,
                             CellSaveDataStatCallback funcStat,
                             CellSaveDataFileCallback funcFile, u32 container)
{
    (void)userId;
    printf("[cellSaveData] UserAutoSave(user=%u)\n", userId);
    return cellSaveDataAutoSave(version, dirName, errDialog, setBuf,
                                funcStat, funcFile, container, NULL);
}

/* NOTE: the User* entry points take NINE arguments -- cellSaveDataUserAutoLoad
 * inserts `userId` ahead of dirName, which pushes `userdata` into the ninth
 * slot. The generic HLE adapter only forwards r3..r10 (eight), so the ninth
 * argument is unreachable here and MUST come from the caller's parameter save
 * area. That is what hle_cellSaveDataUserAutoLoad (below) is for; this plain-C
 * entry only sees eight and cannot know userdata. It stays for direct/internal
 * callers, and the ctx handler overrides it on the NID path. */
/* ---------------------------------------------------------------------------
 * Nine-argument entry points
 *
 * cellSaveDataUserAutoLoad/UserAutoSave take nine arguments; the generic HLE
 * adapter forwards only r3..r10, so the ninth (userdata) never arrives and used
 * to be hardcoded to NULL. That is fatal: a funcStat callback typically recovers
 * its own object from cbResult->userdata. LBP's is
 *     v = cbResult->userdata;  r = sub(v + 104, cbResult, get, set);
 * so a NULL made it work off guest address 104, read the VM's zero-fill, and
 * return CELL_SAVEDATA_CBRESULT_ERR_NODATA (-4) -- it never reached its handler.
 *
 * Take the full context and read the ninth argument from the caller's parameter
 * save area. SAVEDATA_ARG9_SP_OFF can be overridden at runtime
 * (PS3_SAVEDATA_ARG9_OFF) and the surrounding window is dumped once, so the
 * offset is confirmed from a real call rather than assumed.
 * -----------------------------------------------------------------------*/
#include "../../runtime/ppu/ppu_context.h"

extern void ps3_hle_register_ctx(uint32_t nid, const char* name, void (*fn)(ppu_context*));

/* PPC64 ELFv1: back chain, CR, LR, 2 reserved, TOC = 48 bytes, then the
 * parameter save area shadowing r3.. one doubleword each -> arg9 at SP+112. */
#define SAVEDATA_ARG9_SP_OFF 112u

static uint32_t savedata_arg9(ppu_context* ctx)
{
    uint32_t sp = (uint32_t)ctx->gpr[1];
    static int off = -1;
    if (off < 0) {
        const char* e = getenv("PS3_SAVEDATA_ARG9_OFF");
        off = e ? (int)strtol(e, NULL, 0) : (int)SAVEDATA_ARG9_SP_OFF;
    }
    { static int dumped = 0;
      if (!dumped) { dumped = 1;
        printf("[cellSaveData] caller SP=0x%08X param-save-area window:\n", sp);
        for (uint32_t o = 48; o <= 136; o += 8)
            printf("    SP+%3u = 0x%016llX%s\n", o,
                   (unsigned long long)vm_read64(sp + o),
                   o == (uint32_t)off ? "   <- taking as arg9 (userdata)" : "");
      } }
    return (uint32_t)vm_read64(sp + (uint32_t)off);
}

static void hle_cellSaveDataUserAutoLoad(ppu_context* ctx)
{
    u32   version   = (u32)ctx->gpr[3];
    u32   userId    = (u32)ctx->gpr[4];
    const char* dir = (const char*)(uintptr_t)(u32)ctx->gpr[5];
    u32   errDialog = (u32)ctx->gpr[6];
    void* setBuf    = (void*)(uintptr_t)(u32)ctx->gpr[7];
    void* funcStat  = (void*)(uintptr_t)(u32)ctx->gpr[8];
    void* funcFile  = (void*)(uintptr_t)(u32)ctx->gpr[9];
    u32   container = (u32)ctx->gpr[10];
    uint32_t userdata = savedata_arg9(ctx);

    printf("[cellSaveData] UserAutoLoad(user=%u, userdata=0x%08X)\n", userId, userdata);
    ctx->gpr[3] = (uint64_t)(int64_t)(s32)
        cellSaveDataAutoLoad2(version, dir, errDialog,
                              (CellSaveDataSetBuf*)setBuf,
                              (CellSaveDataStatCallback)funcStat,
                              (CellSaveDataFileCallback)funcFile,
                              container, (void*)(uintptr_t)userdata);
}

/* ListAutoLoad's ninth argument is in the guest parameter save area. */
void ps3_savedata_list_auto_load(ppu_context* ctx)
{
    ctx->gpr[3] = (uint64_t)(int64_t)cellSaveDataListAutoLoad(
        (u32)ctx->gpr[3], (u32)ctx->gpr[4],
        (CellSaveDataSetList*)(uintptr_t)(u32)ctx->gpr[5],
        (CellSaveDataSetBuf*)(uintptr_t)(u32)ctx->gpr[6],
        (CellSaveDataFixedCallback)(uintptr_t)(u32)ctx->gpr[7],
        (CellSaveDataStatCallback)(uintptr_t)(u32)ctx->gpr[8],
        (CellSaveDataFileCallback)(uintptr_t)(u32)ctx->gpr[9],
        (u32)ctx->gpr[10], (void*)(uintptr_t)savedata_arg9(ctx));
}

void cellSaveData_register_ctx_handlers(void)
{
    /* Overrides the generated 8-arg registration: ctx handlers are dispatched
     * before the generic table. */
    ps3_hle_register_ctx(0xCDC6AEFDu, "cellSaveDataUserAutoLoad",
                         hle_cellSaveDataUserAutoLoad);
}

s32 cellSaveDataUserAutoLoad(u32 version, u32 userId, const char* dirName,
                             u32 errDialog, CellSaveDataSetBuf* setBuf,
                             CellSaveDataStatCallback funcStat,
                             CellSaveDataFileCallback funcFile, u32 container)
{
    (void)userId;
    printf("[cellSaveData] UserAutoLoad(user=%u) [8-arg path: userdata unavailable]\n", userId);
    return cellSaveDataAutoLoad(version, dirName, errDialog, setBuf,
                                funcStat, funcFile, container, NULL);
}

/* ---------------------------------------------------------------------------
 * Save states: cellSaveData's part of the MISC section (runtime/savestate/
 * ss_state.h), written by cellSysmodule.c, which registers the section.
 *
 * A strict save is refused while an operation runs (it calls guest callbacks
 * and stages files; cellSaveData_ss_check, the same rule ppu_loader.cpp adds
 * with ss_add_check before the stop). Outside one, the only state a title
 * can observe again is the text of its last save (s_last_text above); the
 * scratch window, the sort keys and the savedata root are per operation or
 * host configuration, and the saves themselves are files on disk, which a
 * state never rewrites (engine design 6.2).
 * -----------------------------------------------------------------------*/
static const ss_field k_savedata_ss_fields[] = {
    SS_FIELD_AS("count", s_last_text.count), SS_FIELD_AS("wrote", s_last_text.wrote),
    SS_FIELD_AS("dir", s_last_text.dir), SS_FIELD_AS("title", s_last_text.title),
    SS_FIELD_AS("subTitle", s_last_text.subTitle), SS_FIELD_AS("detail", s_last_text.detail),
};
const ss_list cellSaveData_ss_list = SS_LIST("savedata", k_savedata_ss_fields);

int cellSaveData_ss_check(char* why, size_t n)
{
    if (!ps3_savedata_busy()) return 0;
    snprintf(why, n, "a cellSaveData operation is in progress");
    return SS_REASON_GAME_SAVING;
}

/* A load (M4c; cellSysmodule.c reads the image). Teardown, every guest
 * thread gone: no operation is in progress any more -- a lenient load may
 * have discarded a thread inside one, whose count would refuse every later
 * save -- and no text recorded, the boot state. */
void cellSaveData_ss_text_write(int end);
void cellSaveData_ss_teardown(void)
{
    __atomic_store_n(&s_savedata_busy, 0, __ATOMIC_SEQ_CST);
    cellSaveData_ss_text_write(0);
    s_last_text.count = 0;
    s_last_text.wrote = 0;
    s_last_text.dir[0] = s_last_text.title[0] = s_last_text.subTitle[0] = s_last_text.detail[0] = '\0';
    cellSaveData_ss_text_write(1);
}

/* Around a write of s_last_text that is not savedata_note_text's (the
 * teardown above, ss_read_fields in the restore): end = 0 before it (seq odd:
 * a reader retries), end = 1 after it, which also ends each string inside
 * its buffer. */
void cellSaveData_ss_text_write(int end)
{
    if (end) {
        s_last_text.dir[sizeof s_last_text.dir - 1] = '\0';
        s_last_text.title[sizeof s_last_text.title - 1] = '\0';
        s_last_text.subTitle[sizeof s_last_text.subTitle - 1] = '\0';
        s_last_text.detail[sizeof s_last_text.detail - 1] = '\0';
    }
    __atomic_add_fetch(&s_last_text.seq, 1, __ATOMIC_SEQ_CST);
}
