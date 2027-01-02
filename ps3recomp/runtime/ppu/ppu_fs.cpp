/*
 * ps3recomp - cellFs VFS (sys_fs HLE)
 *
 * Backs the game's file I/O with the real host filesystem so it can load its
 * data/config/assets. Guest PS3 paths (/dev_bdvd/..., /app_home/..., /dev_hdd0,
 * etc.) are translated to a host root (the game directory that contains
 * PS3_GAME), set by the boot harness from the EBOOT path (or $PS3_VFS_ROOT).
 *
 * Only the calls the boot actually imports are implemented:
 *   cellFsOpen/Close/Read/Write/Lseek/Stat/Fstat/Opendir/Readdir/Closedir/
 *   Mkdir/Rmdir/Unlink/Fsync.
 *
 * Context-aware HLE: guest pointers (path, buffers, out params) are read/written
 * through vm_base in big-endian.
 */
#include "ppu_iso.h"         /* read-only ISO9660/Joliet/UDF disc images */
#include "ppu_recomp.h"      /* ppu_context */
#include "../../libs/filesystem/edat.h"
#include "ps3emu/nid.h"      /* ps3_compute_nid */
#include "ps3emu/guest_call.h" /* ps3_invoke_guest: AIO completion is a guest OPD */
#include "sdata_decrypt.h"   /* SDATA/EDAT (NPD) decryption for cellFsSdataOpen */
#include "../savestate/ss_core.h"   /* save states: no snapshot with a file open for writing */
#include "../syscalls/fsfd_ss.inc"  /* save states: FSFD, this table's part */
#include <stdint.h>
#include <stdio.h>
#include <string.h>
#include <stdlib.h>
#include <atomic>
#include <mutex>
#include <sys/stat.h>
#include "../platform/if2_host_stat.h"
#include "../platform/win32_dirent.h"   /* <dirent.h>, or a Win32 stand-in */

/* Guest-resolving host backtrace (ppu_loader.cpp). Must be declared at file scope:
 * `extern "C"` inside a function body is ill-formed in C++. */
extern "C" void ydkj_host_bt(const char* tag);
#include <fcntl.h>
#ifdef _WIN32
#include <io.h>          /* open/close on MinGW */
#else
#include <unistd.h>
#endif
#ifndef O_BINARY
#define O_BINARY 0       /* POSIX has no text/binary distinction */
#endif

/* Use the same checked 64-bit stream operations in every filesystem table.
 * In particular, UWP must not pass a 64-bit guest offset through UCRT long. */
#define IF2_FS_SEEK64(f, o, w) if2_host_seek64((f), (int64_t)(o), (w))
#define IF2_FS_TELL64(f)       if2_host_tell64((f))
#if defined(_WIN32)
#  define IF2_FS_LOCKFILE(f)   _lock_file(f)
#  define IF2_FS_UNLOCKFILE(f) _unlock_file(f)
#else
#  define IF2_FS_LOCKFILE(f)   flockfile(f)
#  define IF2_FS_UNLOCKFILE(f) funlockfile(f)
#endif

extern "C" uint8_t* vm_base;
extern "C" void ppu_guest_caller(char* out, size_t n);
extern "C" uint32_t ppu_vm_size;
extern "C" void     ps3_hle_register_ctx(uint32_t nid, const char* name, void (*fn)(ppu_context*));
extern "C" void     vm_write32(uint64_t a, uint32_t v);
extern "C" void     vm_write64(uint64_t a, uint64_t v);
#if !defined(PS3RECOMP_UWP)
#include "../platform/win32_backtrace.h"   /* desktop diagnostics only */
#endif
#ifdef PS3RECOMP_UWP
#include "ps3emu/boot_log.h"
#include "uwp_fs.h"
#include "uwp_vfs_paths.h"
#define IF2_HOST_FOPEN uwp_fopen
#define IF2_HOST_OPEN uwp_open
#define IF2_HOST_STAT(path, result) IF2_STAT((path), (result))
#define IF2_HOST_RMDIR uwp_rmdir
#define IF2_HOST_UNLINK uwp_unlink
#else
#define IF2_HOST_FOPEN fopen
#define IF2_HOST_OPEN open
#define IF2_HOST_STAT(path, result) IF2_STAT((path), (result))
#ifdef _WIN32
#define IF2_HOST_RMDIR _rmdir
#define IF2_HOST_UNLINK _unlink
#else
#define IF2_HOST_RMDIR rmdir
#define IF2_HOST_UNLINK unlink
#endif
#endif

/* Host root that the PS3 mount points map into (dir containing PS3_GAME). */
extern "C" {
const char* ppu_vfs_root = ".";
}

/* CELL_FS return / mode / flag constants. */
#define CELL_OK              0
#define CELL_FS_ENOENT       (-2147418106)   /* 0x80010006 -- was -2147418090, which is 0x80010016 = CELL_ENOTCONN, not ENOENT */
#define CELL_FS_EISDIR       (-2147418094)   /* 0x80010012 */
#define CELL_FS_EIO          (-2147418111)
#define CELL_FS_S_IFDIR      0x4000u
#define CELL_FS_S_IFREG      0x8000u
#define CELL_FS_O_RDONLY     0
#define CELL_FS_O_WRONLY     1
#define CELL_FS_O_RDWR       2
#define CELL_FS_O_CREAT      000100   /* PS3 SDK octal values; keep in sync with cellFs.h */
#define CELL_FS_O_EXCL       000200
#define CELL_FS_O_TRUNC      001000
#define CELL_FS_O_APPEND     002000
#define CELL_FS_SEEK_SET     0
#define CELL_FS_SEEK_CUR     1
#define CELL_FS_SEEK_END     2
#define CELL_FS_TYPE_DIR     1
#define CELL_FS_TYPE_REG     2

/* ---- guest memory string helpers ---- */
static void guest_strcpy(char* dst, uint32_t gaddr, size_t cap)
{
    size_t i = 0;
    for (; i < cap - 1; i++) {
        if (ppu_vm_size && gaddr + i >= ppu_vm_size) break;
        char c = (char)vm_base[gaddr + i];
        if (!c) break;
        dst[i] = c;
    }
    dst[i] = 0;
}

/* Defined in runtime/syscalls/sys_fs.c -- shared by all three path
 * translators. (extern "C" is ill-formed at block scope.) */
extern "C" void ps3_vfs_ps3game_fallback(char* path, size_t cap);

/* Translate a guest path to a host path under ppu_vfs_root. Known PS3 mount
 * prefixes are stripped; the rest is appended to the root. */
static int host_path(char* out, size_t cap, const char* guest)
{
    if (!out || cap == 0 || !guest) return -1;
#ifdef PS3RECOMP_UWP
    /* AppContainer paths are an allow-list, not a prefix-stripping exercise.
     * In particular, never borrow /dev_flash or an unknown device from the
     * game folder.  The shell supplies LocalFolder through this explicit
     * variable; writable durable roots otherwise come from the environment. */
    If2UwpVfsRoots roots;
    roots.disc = getenv("PS3_VFS_ROOT");
    roots.hdd0 = getenv("PS3_HDD0_ROOT");
    roots.hdd1 = getenv("PS3_HDD1_ROOT");
    roots.local_state = getenv("IF2_LOCAL_STATE_ROOT");
    roots.flash = getenv("PS3_DEV_FLASH");
    roots.usb = getenv("PS3_USB_ROOT");
    const int rc = if2_uwp_vfs_map(&roots, guest, out, cap);
    if (rc != 0) {
        if (cap) out[0] = '\0';
        ds_boot_log_c("[vfs] rejected guest path %s", guest ? guest : "<null>");
        return rc;
    }
    for (char* p = out; *p; ++p) if (*p == '\\') *p = '/';
    /* Preserve the disc/flattened PS3_GAME fallback without ever rewriting
     * firmware or removable-device paths into the game tree. */
    if (strncmp(guest, "/dev_bdvd", 9) == 0 || strncmp(guest, "/app_home", 9) == 0 ||
        strncmp(guest, "/PS3_GAME", 9) == 0)
        ps3_vfs_ps3game_fallback(out, cap);
    return 0;
#else
    const char* rel = guest;
    /* /dev_hdd0 overlays the installed game-update dir (a disc title patched to
     * e.g. v1.30 runs the update's EBOOT and reads its patchN.farc from
     * /dev_hdd0/game/<title>/), mirroring the PS3/RPCS3 layout: base data on
     * /dev_bdvd (disc), update data on /dev_hdd0. Set PS3_HDD0_ROOT to the host
     * dir that /dev_hdd0 maps into (the one containing game/<title>/). */
    static const char* hdd0_root = nullptr; static int hdd0_init = 0;
    if (!hdd0_init) { hdd0_root = getenv("PS3_HDD0_ROOT"); hdd0_init = 1; }
    if (hdd0_root && strncmp(guest, "/dev_hdd0/", 10) == 0) {
        snprintf(out, cap, "%s/%s", hdd0_root, guest + 10);
        for (char* p = out; *p; p++) if (*p == '\\') *p = '/';
        return 0;
    }

    /* /dev_flash is FIRMWARE, not game data — mapping it into the game root (the
     * old behaviour) makes every firmware lookup miss. YDKJ's FMOD asks for
     * /dev_flash/sys/external/flashMP3.pic and, on a miss, prints "mp3 failed to
     * load MP3 codec (are you using the correct flash?)" and then crashes.
     * Serve it from a real dev_flash tree instead ($PS3_DEV_FLASH, else RPCS3's). */
    if (strncmp(guest, "/dev_flash/", 11) == 0) {
        const char* fw = getenv("PS3_DEV_FLASH");
        if (!fw || !*fw) fw = "D:/recomp/tools/rpcs3/dev_flash";
        snprintf(out, cap, "%s/%s", fw, guest + 11);
        for (char* p = out; *p; p++) if (*p == '\\') *p = '/';
        return 0;
    }

    static const char* mounts[] = {
        "/dev_bdvd/", "/app_home/", "/dev_hdd0/", "/dev_hdd1/",
        "/dev_flash/", "/host_root/", "/dev_usb000/", "/dev_usb/"
    };
    for (size_t i = 0; i < sizeof(mounts)/sizeof(mounts[0]); i++) {
        size_t n = strlen(mounts[i]);
        if (strncmp(guest, mounts[i], n) == 0) { rel = guest + n; break; }
        /* Every mount above ends in '/', so a BARE device root never matched
         * its own mount: "/dev_bdvd" is not a prefix-match for "/dev_bdvd/".
         * It fell through to the strip-leading-slash case and resolved to
         * <root>/dev_bdvd, which does not exist -- so a title that opendirs or
         * stats the device to check the medium is present reads it as "no
         * disc". YDKJ does exactly that, 27 times a boot, and consequently
         * loaded none of its Scaleform UI or FMOD banks: no logos, no legal
         * screen, just a clear colour.
         *
         * libs/filesystem/cellFs.c already carries this fix (Tokyo Jungle hit
         * the same wall and retried forever); ppu_fs is the other half of the
         * split filesystem and never got it. Map the bare root to the mount
         * directory itself. */
        if (n > 1 && strncmp(guest, mounts[i], n - 1) == 0 && guest[n - 1] == '\0') {
            rel = guest + n - 1;   /* points at the NUL -> <root>/ */
            break;
        }
    }
    if (rel == guest && guest[0] == '/') rel = guest + 1;   /* strip leading '/' */
    snprintf(out, cap, "%s/%s", ppu_vfs_root, rel);
    for (char* p = out; *p; p++) if (*p == '\\') *p = '/';
    ps3_vfs_ps3game_fallback(out, cap);
    return 0;
#endif
}

/* ---- fd / dir handle tables ---- */
#define FS_MAX 256
static FILE* g_files[FS_MAX];
static uint8_t g_fd_usm[FS_MAX];         /* 1 if this fd is an open .usm movie (read tracker) */
/* Per fd, file or directory (they share the numbers): the guest path it was
 * opened with, whole (FSFD_PATH_MAX is the PS3's own limit; it was 192), and
 * the host path that was opened -- the file, or the directory readdir stats
 * its entries under. The logs read them; a save state reopens the fd by them. */
static char    g_fd_path[FS_MAX][FSFD_PATH_MAX];
static char    g_fd_hpath[FS_MAX][FSFD_PATH_MAX];
static DIR*  g_dirs[FS_MAX];

/* Save states (FSFD, runtime/syscalls/fsfd_ss.inc): what reopening an fd
 * needs that the stream cannot say -- the guest's open flags as passed, where
 * the bytes come from (an sdata plaintext, FSFD_SD_*; the EDAT cache), and per
 * directory the entries the guest was given. Valid while the fd is open. */
static uint32_t g_fd_flags[FS_MAX];
static uint8_t  g_fd_sdata[FS_MAX];
static uint8_t  g_fd_edat[FS_MAX];
static uint32_t g_dir_read[FS_MAX];
/* g_fd_wr: 1 = this fd was opened write-only or read-write. */
static uint8_t  g_fd_wr[FS_MAX];

/* Host streams and disc entries share one descriptor number space.  The
 * lock makes allocation, metadata publication, and close atomic with respect
 * to a concurrent reader; the ISO entry itself remains owned by the
 * process-lifetime mount. */
static std::mutex g_fd_lock;
struct iso_file_slot { const ppu_iso_entry* entry; uint64_t pos; };
struct iso_dir_slot {
    const ppu_iso_entry** items;
    size_t count;
    size_t idx;
    int used;
};
static iso_file_slot g_iso_files[FS_MAX];
static iso_dir_slot g_iso_dirs[FS_MAX];
static std::mutex g_iso_pos_lock[FS_MAX];

static int iso_slot_busy(int i)
{
    return g_iso_files[i].entry != nullptr || g_iso_dirs[i].used;
}

/* Record a new fd's paths and origin (strncpy zero-fills: no tail of an older
 * path is left behind for a save state to copy).  The locked form is used by
 * allocation so a descriptor cannot become visible with partial metadata. */
static void fd_note_open_locked(int fd, const char* gpath, const char* hpath,
                                uint32_t flags, int sdata, int edat)
{
    strncpy(g_fd_path[fd], gpath, FSFD_PATH_MAX - 1);   g_fd_path[fd][FSFD_PATH_MAX - 1] = 0;
    strncpy(g_fd_hpath[fd], hpath, FSFD_PATH_MAX - 1);  g_fd_hpath[fd][FSFD_PATH_MAX - 1] = 0;
    g_fd_flags[fd] = flags;
    g_fd_sdata[fd] = (uint8_t)sdata;
    g_fd_edat[fd]  = (uint8_t)edat;
}

/* Save-state restoration runs with the guest stopped.  Keep this wrapper for
 * that path; normal opens use fd_alloc_* below and hold the lock throughout. */
static void fd_note_open(int fd, const char* gpath, const char* hpath,
                         uint32_t flags, int sdata, int edat)
{
    std::lock_guard<std::mutex> hold(g_fd_lock);
    fd_note_open_locked(fd, gpath, hpath, flags, sdata, edat);
}

static int fd_alloc_file(FILE* f, const char* gpath, const char* hpath,
                         uint32_t flags, int sdata, int edat, int usm, int wr)
{
    std::lock_guard<std::mutex> hold(g_fd_lock);
    for (int i = 3; i < FS_MAX; i++)
        if (!g_files[i] && !g_dirs[i] && !iso_slot_busy(i)) {
            g_files[i] = f;
            g_fd_usm[i] = (uint8_t)(usm != 0);
            g_fd_wr[i] = (uint8_t)(wr != 0);
            g_dir_read[i] = 0;
            fd_note_open_locked(i, gpath, hpath, flags, sdata, edat);
            return i;
        }
    return -1;
}
static int fd_alloc_dir(DIR* d, const char* gpath, const char* hpath,
                        uint32_t consumed)
{
    std::lock_guard<std::mutex> hold(g_fd_lock);
    for (int i = 3; i < FS_MAX; i++)
        if (!g_files[i] && !g_dirs[i] && !iso_slot_busy(i)) {
            g_dirs[i] = d;
            g_fd_usm[i] = 0;
            g_fd_wr[i] = 0;
            g_dir_read[i] = consumed;
            fd_note_open_locked(i, gpath, hpath, 0, FSFD_SD_NONE, 0);
            return i;
        }
    return -1;
}

static void write_stat(uint32_t sb, uint32_t mode, uint64_t size);
static inline void fs_prefault(uint32_t buf, uint64_t len);

/* Save states (runtime/savestate/ss_core.h, M4a): a file the guest has open
 * for writing would not match a snapshot of its writer (the first-boot HDD
 * install, a settings file), so a save waits until it is closed. Read by the
 * coordinator with every guest thread parked. */
static int ppu_fs_ss_write_open(char* what, unsigned n)
{
    for (int i = 3; i < FS_MAX; i++)
        if (g_files[i] && g_fd_wr[i]) { snprintf(what, n, "%s", g_fd_path[i]); return 1; }
    return 0;
}

/* ---- read-only disc images (PS3_ISO_PATH) ----
 * The image is mounted once, on the first disc-path access.  A missing or
 * keyless image leaves the old loose-folder VFS in charge; a mounted image is
 * read-only and never changes the writable hdd0/LocalState mapping. */
static std::mutex g_iso_mount_lock;
static std::atomic<int> g_iso_state{0}; /* 0 untried, 1 mounted, 2 unavailable */
static ppu_iso g_iso;

static const char* iso_image_name(void)
{
    const char* path = getenv("PS3_ISO_PATH");
    return path && *path ? path : "(mounted disc)";
}

static const ppu_iso* iso_mount_slow(void)
{
    std::lock_guard<std::mutex> hold(g_iso_mount_lock);
    const int state = g_iso_state.load(std::memory_order_acquire);
    if (state != 0) return state == 1 ? &g_iso : nullptr;
    const char* path = getenv("PS3_ISO_PATH");
    if (!path || !*path) {
        g_iso_state.store(2, std::memory_order_release);
        return nullptr;
    }
    const char* dkey = getenv("PS3_ISO_DKEY");
    const int status = ppu_iso_open_file(&g_iso, path, (dkey && *dkey) ? dkey : nullptr);
    if (status != PPU_ISO_OK) {
        fprintf(stderr, "[fs] ISO mount unavailable '%s' (status %d)\n", path, status);
        ppu_iso_close(&g_iso);
        g_iso_state.store(2, std::memory_order_release);
        return nullptr;
    }
    size_t files = 0;
    for (size_t i = 0; i < g_iso.n_entries; ++i)
        if (!g_iso.entries[i].is_dir) ++files;
    fprintf(stderr, "[fs] ISO mounted %s files=%zu encrypted=%d\n",
            path, files, g_iso.encrypted);
    g_iso_state.store(1, std::memory_order_release);
    return &g_iso;
}

static const ppu_iso* iso_get(void)
{
    const int state = g_iso_state.load(std::memory_order_acquire);
    if (state == 1) return &g_iso;
    if (state == 2) return nullptr;
    return iso_mount_slow();
}

/* Test hook: close the mount and forget every virtual slot.  Production never
 * calls it while guest threads are using the image. */
extern "C" void ppu_fs_iso_reset_for_test(void)
{
    std::lock_guard<std::mutex> mount_hold(g_iso_mount_lock);
    std::lock_guard<std::mutex> fd_hold(g_fd_lock);
    for (int i = 3; i < FS_MAX; ++i) {
        if (g_iso_dirs[i].used) free((void*)g_iso_dirs[i].items);
        g_iso_files[i] = iso_file_slot{nullptr, 0};
        g_iso_dirs[i] = iso_dir_slot{nullptr, 0, 0, 0};
        g_dir_read[i] = 0;
    }
    ppu_iso_close(&g_iso);
    g_iso_state.store(0, std::memory_order_release);
}

/* Return a normalized /... path only for disc mount points.  Other devices,
 * especially /dev_hdd0 and /dev_hdd1, are never redirected to the image. */
static int iso_disc_path(const char* gpath, char* out, size_t cap)
{
    if (!gpath) return 0;
    const char* rel = nullptr;
    if (strncmp(gpath, "/dev_bdvd", 9) == 0 && (gpath[9] == '\0' || gpath[9] == '/')) rel = gpath + 9;
    else if (strncmp(gpath, "/app_home", 9) == 0 && (gpath[9] == '\0' || gpath[9] == '/')) rel = gpath + 9;
    else if (strncmp(gpath, "PS3_GAME", 8) == 0 && (gpath[8] == '\0' || gpath[8] == '/')) rel = gpath;
    else if (strncmp(gpath, "/PS3_GAME", 9) == 0 && (gpath[9] == '\0' || gpath[9] == '/')) rel = gpath + 8;
    else return 0;
    return ppu_iso_normalize(rel, out, cap);
}

/* 0: not a disc path, or no mounted image; 1: resolved; -1: a disc path
 * absent from the mounted image.  Once mounted, the host tree must not fill
 * the gap: that would serve a different disc and bypass the read-only boundary. */
static int iso_resolve(const char* gpath, const ppu_iso_entry** entry, int* is_dir,
                       char* norm, size_t cap)
{
    char tmp[PPU_ISO_PATH_MAX];
    if (!iso_disc_path(gpath, tmp, sizeof tmp)) return 0;
    const ppu_iso* iso = iso_get();
    if (!iso) return 0;
    if (norm && cap) snprintf(norm, cap, "%s", tmp);
    *entry = nullptr;
    *is_dir = 0;
    if (tmp[1] == '\0') { *is_dir = 1; return 1; }
    const ppu_iso_entry* found = ppu_iso_find(iso, tmp);
    if (!found) return -1;
    *entry = found;
    *is_dir = found->is_dir;
    return 1;
}

static int fd_alloc_iso_file(const ppu_iso_entry* entry, const char* gpath,
                             const char* hpath, uint32_t flags, int sdata,
                             int edat, int usm, int wr)
{
    std::lock_guard<std::mutex> hold(g_fd_lock);
    for (int i = 3; i < FS_MAX; ++i)
        if (!g_files[i] && !g_dirs[i] && !iso_slot_busy(i)) {
            g_iso_files[i].pos = 0;
            g_iso_files[i].entry = entry;
            g_fd_usm[i] = (uint8_t)(usm != 0);
            g_fd_wr[i] = (uint8_t)(wr != 0);
            g_dir_read[i] = 0;
            fd_note_open_locked(i, gpath, hpath, flags, sdata, edat);
            return i;
        }
    return -1;
}

static int fd_alloc_iso_dir(const ppu_iso* iso, const char* norm,
                            const char* gpath, const char* hpath)
{
    const size_t cap = iso->n_entries ? iso->n_entries : 1;
    if (cap > SIZE_MAX / sizeof(const ppu_iso_entry*)) return -1;
    const ppu_iso_entry** items = (const ppu_iso_entry**)malloc(cap * sizeof *items);
    if (!items) return -1;
    size_t count = ppu_iso_list_dir(iso, norm, items, cap);
    if (count > cap) count = cap;
    std::lock_guard<std::mutex> hold(g_fd_lock);
    for (int i = 3; i < FS_MAX; ++i)
        if (!g_files[i] && !g_dirs[i] && !iso_slot_busy(i)) {
            g_iso_dirs[i].items = items;
            g_iso_dirs[i].count = count;
            g_iso_dirs[i].idx = 0;
            g_iso_dirs[i].used = 1;
            g_fd_usm[i] = 0;
            g_fd_wr[i] = 0;
            g_dir_read[i] = 0;
            fd_note_open_locked(i, gpath, hpath, 0, FSFD_SD_NONE, 0);
            return i;
        }
    free(items);
    return -1;
}

/* g_fd_lock is held by these two release helpers. */
static void iso_dir_release_locked(int fd)
{
    if (fd < 3 || fd >= FS_MAX || !g_iso_dirs[fd].used) return;
    free((void*)g_iso_dirs[fd].items);
    g_iso_dirs[fd] = iso_dir_slot{nullptr, 0, 0, 0};
    g_dir_read[fd] = 0;
}
static void iso_file_release_locked(int fd)
{
    if (fd < 3 || fd >= FS_MAX) return;
    g_iso_files[fd].entry = nullptr;
    g_iso_files[fd].pos = 0;
}

static void iso_sdata_open(ppu_context* ctx, const char* gpath,
                           const ppu_iso_entry* entry, uint32_t fd_ptr)
{
    uint8_t magic[4] = {0, 0, 0, 0};
    const int64_t got = ppu_iso_read(&g_iso, entry, 0, magic, sizeof magic);
    if (got == 4 && magic[0] == 'N' && magic[1] == 'P' && magic[2] == 'D') {
        if (entry->size > (uint64_t)SIZE_MAX) {
            ctx->gpr[3] = (uint64_t)(int64_t)CELL_FS_EIO;
            return;
        }
        const size_t encoded_size = (size_t)entry->size;
        uint8_t* encoded = (uint8_t*)malloc(encoded_size ? encoded_size : 1);
        const int64_t read = encoded ? ppu_iso_read(&g_iso, entry, 0, encoded, encoded_size) : -1;
        size_t decrypted_size = 0;
        uint8_t* decrypted = read == (int64_t)encoded_size
                           ? sdata_decrypt(encoded, encoded_size, &decrypted_size) : nullptr;
        free(encoded);
        if (!decrypted) {
            /* Never return ciphertext as plaintext.  Match cellFsSdataOpen's
             * existing unsupported-NPD behaviour: success without a handle. */
            fprintf(stderr, "[fs] SdataOpen '%s' NPD decrypt failed; no handle returned\n", gpath);
            ctx->gpr[3] = CELL_OK;
            return;
        }
        FILE* temporary = tmpfile();
        if (!temporary || fwrite(decrypted, 1, decrypted_size, temporary) != decrypted_size) {
            if (temporary) fclose(temporary);
            free(decrypted);
            ctx->gpr[3] = (uint64_t)(int64_t)CELL_FS_EIO;
            return;
        }
        free(decrypted);
        rewind(temporary);
        const int fd = fd_alloc_file(temporary, gpath, iso_image_name(), 0,
                                     FSFD_SD_TMPFILE, 0, 0, 0);
        if (fd < 0) { fclose(temporary); ctx->gpr[3] = (uint64_t)(int64_t)CELL_FS_EIO; return; }
        if (fd_ptr) vm_write32(fd_ptr, (uint32_t)fd);
        ctx->gpr[3] = CELL_OK;
        return;
    }
    const int fd = fd_alloc_iso_file(entry, gpath, iso_image_name(), 0,
                                     FSFD_SD_PLAIN, 0, 0, 0);
    if (fd < 0) { ctx->gpr[3] = (uint64_t)(int64_t)CELL_FS_EIO; return; }
    if (fd_ptr) vm_write32(fd_ptr, (uint32_t)fd);
    ctx->gpr[3] = CELL_OK;
}

/* Return 1 when this call was answered by the disc, 0 to use the host VFS. */
static int iso_open_route(ppu_context* ctx, const char* gpath, uint32_t flags,
                          uint32_t fd_ptr, int sdata)
{
    const int write_intent = (flags & 0x3) != CELL_FS_O_RDONLY ||
                             (flags & (CELL_FS_O_CREAT | CELL_FS_O_TRUNC | CELL_FS_O_APPEND));
    const ppu_iso_entry* entry = nullptr;
    int is_dir = 0;
    const int resolved = iso_resolve(gpath, &entry, &is_dir, nullptr, 0);
    if (resolved == 0) return 0;
    if (write_intent) { ctx->gpr[3] = (uint64_t)(int64_t)CELL_FS_EIO; return 1; }
    if (resolved < 0) { ctx->gpr[3] = (uint64_t)(int64_t)CELL_FS_ENOENT; return 1; }
    if (is_dir) { ctx->gpr[3] = (uint64_t)(int64_t)CELL_FS_EISDIR; return 1; }
    if (sdata) { iso_sdata_open(ctx, gpath, entry, fd_ptr); return 1; }
    const int fd = fd_alloc_iso_file(entry, gpath, iso_image_name(), flags,
                                     FSFD_SD_NONE, 0,
                                     strstr(gpath, ".usm") != nullptr, 0);
    if (fd < 0) { ctx->gpr[3] = (uint64_t)(int64_t)CELL_FS_EIO; return 1; }
    if (fd_ptr) vm_write32(fd_ptr, (uint32_t)fd);
    ctx->gpr[3] = CELL_OK;
    return 1;
}

static int iso_write_refused(const char* gpath)
{
    char normalized[PPU_ISO_PATH_MAX];
    return iso_disc_path(gpath, normalized, sizeof normalized) && iso_get() != nullptr;
}

/* ---- handlers ---- */
extern "C" {
void (*g_ppu_fs_movie_open_hook)(int fd, const char* gpath, const char* hpath) = nullptr;
void (*g_ppu_fs_movie_close_hook)(int fd) = nullptr;
}

static void cellFsOpen(ppu_context* ctx)
{
    char gpath[1024], hpath[1100];
    guest_strcpy(gpath, (uint32_t)ctx->gpr[3], sizeof gpath);
    uint32_t flags  = (uint32_t)ctx->gpr[4];
    uint32_t fd_ptr = (uint32_t)ctx->gpr[5];
    if (iso_open_route(ctx, gpath, flags, fd_ptr, 0)) return;
    if (host_path(hpath, sizeof hpath, gpath) != 0) {
        ctx->gpr[3] = (uint64_t)(int64_t)CELL_FS_ENOENT;
        return;
    }

    /* NPDRM: see the note in sys_fs.c -- an EDAT is decrypted once into a cache
     * file and that is opened in its place. */
    int edat = 0;
    { char dec_path[1200];
      const char* use = edat_resolve(hpath, dec_path, sizeof dec_path);
      if (use != hpath) { snprintf(hpath, sizeof hpath, "%s", use); edat = 1; } }

    /* fopen() mode strings can't express the PS3/POSIX open semantics (e.g.
     * O_WRONLY without create+truncate, or O_CREAT without O_TRUNC), so build
     * real open() flags from the access mode (low 2 bits) + the modifiers, then
     * wrap the fd in a FILE* with fdopen() (which neither creates nor truncates
     * -- that was already decided by open()). */
    int acc = flags & 0x3;
    int oflags = (acc == CELL_FS_O_RDWR)   ? O_RDWR
               : (acc == CELL_FS_O_WRONLY) ? O_WRONLY : O_RDONLY;
    if (flags & CELL_FS_O_CREAT)  oflags |= O_CREAT;
    if (flags & CELL_FS_O_EXCL)   oflags |= O_EXCL;
    if (flags & CELL_FS_O_TRUNC)  oflags |= O_TRUNC;
    if (flags & CELL_FS_O_APPEND) oflags |= O_APPEND;

    /* A bare device root ("/dev_bdvd") resolves to a DIRECTORY, and open() on a
     * directory fails on Windows. Real cellFsOpen answers EISDIR there, and a
     * title reads that as "the medium is mounted" -- YDKJ probes the disc this
     * way before loading its Scaleform UI and FMOD banks, so the ENOENT it got
     * instead read as "no disc" and it drew nothing but a clear colour.
     * S_IFMT/S_IFDIR rather than S_ISDIR: MSVC's CRT does not define the macro. */
    /* MOVIE_SKIP=<substr>[,<substr>...]: answer ENOENT for files whose guest path
     * contains one of the substrings, as a missing optional file would be. A
     * movie the title cannot open is skipped; inFamous 2's 109 s intro montage
     * (Bink, 1280x720) decodes at a frame per tens of seconds on the lifted
     * SPU decoder, which keeps a new game from ever reaching gameplay. */
    { const char* ms = getenv("MOVIE_SKIP");
      if (ms && *ms) {
          char tok[128]; const char* p = ms;
          while (*p) {
              size_t n = strcspn(p, ",");
              if (n && n < sizeof tok) {
                  memcpy(tok, p, n); tok[n] = 0;
                  if (strstr(gpath, tok)) {
                      fprintf(stderr, "[fs] open '%s' -> ENOENT (MOVIE_SKIP '%s')\n", gpath, tok);
                      ctx->gpr[3] = (uint64_t)(int64_t)CELL_FS_ENOENT;
                      return;
                  }
              }
              p += n; if (*p == ',') p++;
          }
      } }
    {
        IF2_STAT_T _dst;
        if (IF2_HOST_STAT(hpath, &_dst) == 0 && (_dst.st_mode & S_IFMT) == S_IFDIR) {
            ctx->gpr[3] = (uint64_t)(int64_t)CELL_FS_EISDIR;
            return;
        }
    }
    int hfd = IF2_HOST_OPEN(hpath, oflags | O_BINARY, 0666);
    if (hfd < 0) {
        fprintf(stderr, "[fs] open FAIL '%s' -> '%s'\n", gpath, hpath);
        ctx->gpr[3] = (uint64_t)(int64_t)CELL_FS_ENOENT; return;
    }
    const char* fmode = (acc == CELL_FS_O_RDWR)
                        ? ((flags & CELL_FS_O_APPEND) ? "ab+" : "rb+")
                        : (acc == CELL_FS_O_WRONLY)
                          ? ((flags & CELL_FS_O_APPEND) ? "ab" : "wb")
                          : "rb";
    FILE* f = fdopen(hfd, fmode);
    if (!f) {
        close(hfd);
        ctx->gpr[3] = (uint64_t)(int64_t)CELL_FS_EIO; return;
    }
    int fd = fd_alloc_file(f, gpath, hpath, flags, FSFD_SD_NONE, edat,
                           strstr(gpath, ".usm") != nullptr,
                           acc != CELL_FS_O_RDONLY);
    if (fd < 0) { fclose(f); ctx->gpr[3] = (uint64_t)(int64_t)CELL_FS_EIO; return; }
    if (fd_ptr) vm_write32(fd_ptr, (uint32_t)fd);
    /* FS_CALLER=1: name the guest function that opened each file. A title whose
     * streaming layer opens a file and never reads it (You Don't Know Jack's
     * movies) is diagnosed from the opener: its sibling read path is the one
     * that is not running. */
    { char who[64] = "?";
      if (getenv("FS_CALLER")) { ppu_guest_caller(who, sizeof who);
          fprintf(stderr, "[fs] open '%s' -> fd %d  (opened by %s)\n", gpath, fd, who);
          /* FS_STACK=<substr>: every open funnels through one guest wrapper, so
           * one caller level says nothing about WHICH subsystem wanted the file.
           * Dump the guest call chain for the opens that matter. */
          { const char* want = getenv("FS_STACK");
            if (want && *want && strstr(gpath, want)) ydkj_host_bt("fs-open");
          } }
      else fprintf(stderr, "[fs] open '%s' -> fd %d\n", gpath, fd); }
    if (getenv("PS3_FSLOG_BT") && strstr(gpath, ".usm")) {
        /* Resolve to GUEST functions (raw host RVAs are useless here): this tells us
         * which criMv/criFs function opened the movie, so the reader-attach path
         * (stream+0x10, never wired => movie opened but never read) can be found. */
        fprintf(stderr,"[USMBT] open '%s' -> fd %d\n", gpath, fd); fflush(stderr);
        ydkj_host_bt("usm-open");
    }
    if (g_ppu_fs_movie_open_hook) g_ppu_fs_movie_open_hook(fd, gpath, hpath);
    ctx->gpr[3] = CELL_OK;
}

/* An NPD container open at 0 in f (closed here, either way) decrypted whole
 * into an anonymous tmpfile, at 0: the stream cellFsSdataOpen serves, and
 * what a save-state load builds again. 0 and *out (*dec_sz bytes; dmagic,
 * if not NULL, their first four); -1 it does not decrypt (unsupported, or
 * a short read); -2 the tmpfile could not be written. */
static int sdata_to_tmpfile(FILE* f, FILE** out, size_t* dec_sz, char* dmagic)
{
    *out = nullptr;
    *dec_sz = 0;
    if (IF2_FS_SEEK64(f, 0, SEEK_END) != 0) { fclose(f); return -1; }
    const int64_t enc_size = IF2_FS_TELL64(f);
    if (enc_size <= 0 || (uint64_t)enc_size > (uint64_t)SIZE_MAX ||
        IF2_FS_SEEK64(f, 0, SEEK_SET) != 0) {
        fclose(f);
        return -1;
    }
    const size_t enc_sz = (size_t)enc_size;
    uint8_t* enc = (uint8_t*)malloc(enc_sz);
    size_t rd = enc ? fread(enc, 1, enc_sz, f) : 0;
    fclose(f);
    uint8_t* dec = (enc && rd == (size_t)enc_sz) ? sdata_decrypt(enc, rd, dec_sz) : nullptr;
    free(enc);
    if (!dec) return -1;
    if (dmagic && *dec_sz >= 4) memcpy(dmagic, dec, 4);
    FILE* tf = tmpfile();
    if (!tf || fwrite(dec, 1, *dec_sz, tf) != *dec_sz) {
        if (tf) fclose(tf);
        free(dec);
        return -2;
    }
    free(dec);
    rewind(tf);
    *out = tf;
    return 0;
}

/* cellFsSdataOpen(path, flags, fd*, arg*, size): opens a PS3 SDATA/EDAT
 * encrypted-data file and returns an fd whose reads yield the DECRYPTED
 * plaintext. LBP 1.30 stores its SPU job code modules inside patch.sdat (an
 * FSHb container, zlib-compressed C0DEC0DE modules) and opens it via this call;
 * leaving it faked (default CELL_OK, no handle) meant the container was never
 * read -> zero job modules loaded -> every SPU physics job dispatched into an
 * empty code buffer -> the loading freeze.
 *
 * Our run env's PS3_HDD0_ROOT (RPCS3 dev_hdd0) already holds patch.sdat in
 * DECRYPTED form (magic "FSHb", not "NPD"), so we just open it read-only --
 * no EDAT decryption needed. (A title supplying a still-encrypted NPD .sdat
 * would need the SDATA block cipher; not required here.) The license `arg`
 * (gpr[6]) and its size (gpr[7]) are ignored. */
static void cellFsSdataOpen(ppu_context* ctx)
{
    char gpath[1024], hpath[1100];
    guest_strcpy(gpath, (uint32_t)ctx->gpr[3], sizeof gpath);
    uint32_t flags  = (uint32_t)ctx->gpr[4];   /* (opened read-only whatever it says; kept for FSFD) */
    uint32_t fd_ptr = (uint32_t)ctx->gpr[5];
    if (iso_open_route(ctx, gpath, flags, fd_ptr, 1)) return;
    if (host_path(hpath, sizeof hpath, gpath) != 0) {
        ctx->gpr[3] = (uint64_t)(int64_t)CELL_FS_ENOENT;
        return;
    }

    /* Same NPDRM step cellFsOpen does: an encrypted container is decrypted once
     * into a cache file and that is opened in its place. This used to be a
     * second, weaker decryptor local to this function (sdata_decrypt below),
     * which handled the self-keyed SDATA form only and refused every real EDAT
     * -- so a title whose data file was EDAT rather than SDATA got "success
     * without a handle" here while the very same file opened fine through
     * cellFsOpen. One decryptor, reached from both doors. */
    int edat = 0;
    { char dec_path[1200];
      const char* use = edat_resolve(hpath, dec_path, sizeof dec_path);
      if (use != hpath) { snprintf(hpath, sizeof hpath, "%s", use); edat = 1; } }

    int hfd = IF2_HOST_OPEN(hpath, O_RDONLY | O_BINARY, 0666);
    if (hfd < 0) {
        fprintf(stderr, "[fs] SdataOpen FAIL '%s' -> '%s'\n", gpath, hpath);
        ctx->gpr[3] = (uint64_t)(int64_t)CELL_FS_ENOENT; return;
    }
    FILE* f = fdopen(hfd, "rb");
    if (!f) { close(hfd); ctx->gpr[3] = (uint64_t)(int64_t)CELL_FS_EIO; return; }
    /* If the file IS still NPD-encrypted, we can't serve it plaintext here --
     * warn loudly rather than hand back ciphertext the title will choke on.
     * Use portable fread/fseek (POSIX read()/ssize_t aren't available under the
     * exe's compiler). */
    unsigned char magic[4] = {0};
    size_t got = fread(magic, 1, 4, f);
    fseek(f, 0, SEEK_SET);
    if (got == 4 && magic[0]=='N' && magic[1]=='P' && magic[2]=='D') {
        /* NPD-encrypted SDATA: decrypt it in full and serve the plaintext from
         * an anonymous tmpfile so the title's reads see the real container. */
        size_t dec_sz = 0;
        char dmagic[4] = {0};
        FILE* tf = nullptr;
        const int dr = sdata_to_tmpfile(f, &tf, &dec_sz, dmagic);   /* (closes f) */
        if (dr == -1) {
            fprintf(stderr, "[fs] SdataOpen '%s' NPD decrypt FAILED (unsupported "
                    "EDAT/needs license); returning success without a handle\n", gpath);
            ctx->gpr[3] = CELL_OK; return;   /* don't feed the title ciphertext */
        }
        if (dr != 0) { ctx->gpr[3] = (uint64_t)(int64_t)CELL_FS_EIO; return; }
        int fd = fd_alloc_file(tf, gpath, hpath, flags, FSFD_SD_TMPFILE, edat,
                               strstr(gpath, ".usm") != nullptr, 0); /* hpath: NPD decrypted */
        if (fd < 0) { fclose(tf); ctx->gpr[3] = (uint64_t)(int64_t)CELL_FS_EIO; return; }
        if (fd_ptr) vm_write32(fd_ptr, (uint32_t)fd);
        fprintf(stderr, "[fs] SdataOpen '%s' -> fd %d (NPD decrypted, 0x%zX bytes, magic '%c%c%c%c')\n",
                gpath, fd, dec_sz,
                dmagic[0]?dmagic[0]:'?', dmagic[1]?dmagic[1]:'?',
                dmagic[2]?dmagic[2]:'?', dmagic[3]?dmagic[3]:'?');
        ctx->gpr[3] = CELL_OK;
        return;
    }
    int fd = fd_alloc_file(f, gpath, hpath, flags, FSFD_SD_PLAIN, edat,
                           strstr(gpath, ".usm") != nullptr, 0);
    if (fd < 0) { fclose(f); ctx->gpr[3] = (uint64_t)(int64_t)CELL_FS_EIO; return; }
    if (fd_ptr) vm_write32(fd_ptr, (uint32_t)fd);
    fprintf(stderr, "[fs] SdataOpen '%s' -> fd %d (magic %c%c%c%c)\n", gpath, fd,
            magic[0]?magic[0]:'?', magic[1]?magic[1]:'?', magic[2]?magic[2]:'?', magic[3]?magic[3]:'?');
    ctx->gpr[3] = CELL_OK;
}

static void cellFsClose(ppu_context* ctx)
{
    const int fd = (int)(uint32_t)ctx->gpr[3];
    if (g_ppu_fs_movie_close_hook) g_ppu_fs_movie_close_hook(fd);
    if (getenv("FS_CALLER")) { char w[64]="?"; ppu_guest_caller(w,sizeof w);
        fprintf(stderr, "[fs] close fd=%d  (by %s)\n", fd, w); }
    FILE* file = nullptr;
    DIR* directory = nullptr;
    if (fd >= 3 && fd < FS_MAX) {
        /* Keep the same pos -> descriptor lock order as ISO read/seek. */
        std::lock_guard<std::mutex> pos_hold(g_iso_pos_lock[fd]);
        std::lock_guard<std::mutex> fd_hold(g_fd_lock);
        file = g_files[fd];
        directory = g_dirs[fd];
        if (file) {
            if (g_fd_usm[fd] && getenv("PS3_FSLOG_READS")) fprintf(stderr, "[USMRD] CLOSE usm fd=%d\n", fd);
            g_files[fd] = nullptr;
        } else {
            iso_file_release_locked(fd);
        }
        if (directory) g_dirs[fd] = nullptr;
        iso_dir_release_locked(fd);
        g_fd_usm[fd] = 0;
        g_fd_wr[fd] = 0;
        g_fd_flags[fd] = 0;
        g_fd_sdata[fd] = 0;
        g_fd_edat[fd] = 0;
        g_fd_path[fd][0] = 0;
        g_fd_hpath[fd][0] = 0;
    }
    if (file) fclose(file);
    if (directory) closedir(directory);
    ctx->gpr[3] = CELL_OK;
}

/* Pre-fault a guest range so the kernel can write into it.
 *
 * The flat VM is MEM_RESERVEd and each page is committed on FIRST ACCESS by a
 * vectored exception handler. That covers CPU access from lifted code, but
 * fread/fwrite move data through the kernel, and a kernel write to a reserved
 * page does not raise a user-mode exception -- the I/O just fails, returning 0
 * with ferror set. Twisted Metal hit this on every read whose destination the
 * guest had not touched yet: read 1 of a file succeeded, read 2 into a fresh
 * page came back n=0 eof=0 err=1, and the title logged its own
 * "Short read ... Possible reasons include disc eject" and gave up.
 *
 * Touch each page read-then-write so the fault happens here, in user mode,
 * where the handler can commit it. Read-then-write rather than a plain store so
 * nothing already in the buffer is disturbed. */
static inline void fs_prefault(uint32_t buf, uint64_t len)
{
    if (!vm_base || !len) return;
    volatile uint8_t* p = (volatile uint8_t*)(vm_base + buf);
    for (uint64_t o = 0; o < len; o += 0x1000) p[o] = p[o];
    p[len - 1] = p[len - 1];
}

/* Return 1 for an ISO descriptor, 0 when the caller should use a host FILE*. */
static int iso_read_fd(ppu_context* ctx, int fd, uint32_t buf, uint64_t nbytes,
                       uint32_t nread_ptr)
{
    if (fd < 3 || fd >= FS_MAX) return 0;
    std::lock_guard<std::mutex> pos_hold(g_iso_pos_lock[fd]);
    std::lock_guard<std::mutex> fd_hold(g_fd_lock);
    const ppu_iso_entry* entry = g_iso_files[fd].entry;
    if (!entry) return 0;
    if (ppu_vm_size) {
        if (buf >= ppu_vm_size) nbytes = 0;
        else if (nbytes > (uint64_t)ppu_vm_size - buf) nbytes = (uint64_t)ppu_vm_size - buf;
    }
    if (nbytes > (uint64_t)SIZE_MAX) nbytes = (uint64_t)SIZE_MAX;
    fs_prefault(buf, nbytes);
    const uint64_t pos = g_iso_files[fd].pos;
    const int64_t result = nbytes ? ppu_iso_read(&g_iso, entry, pos, vm_base + buf, (size_t)nbytes) : 0;
    const uint64_t count = result > 0 ? (uint64_t)result : 0;
    g_iso_files[fd].pos = pos + count;
    if (nread_ptr) vm_write64(nread_ptr, count);
    ctx->gpr[3] = result < 0 ? (uint64_t)(int64_t)CELL_FS_EIO : CELL_OK;
    return 1;
}

static void cellFsRead(ppu_context* ctx)
{
    int fd          = (int)(uint32_t)ctx->gpr[3];
    uint32_t buf    = (uint32_t)ctx->gpr[4];
    uint64_t nbytes = ctx->gpr[5];
    uint32_t nread_ptr = (uint32_t)ctx->gpr[6];
    if (iso_read_fd(ctx, fd, buf, nbytes, nread_ptr)) return;
    if (fd < 0 || fd >= FS_MAX) { ctx->gpr[3] = (uint64_t)(int64_t)CELL_FS_EIO; return; }
    std::unique_lock<std::mutex> hold(g_fd_lock);
    FILE* file = g_files[fd];
    if (!file) { ctx->gpr[3] = (uint64_t)(int64_t)CELL_FS_EIO; return; }
    uint64_t raw_nbytes = ctx->gpr[5];
    const int64_t fpos_before = IF2_FS_TELL64(file);
    if (ppu_vm_size && (uint64_t)buf + nbytes > ppu_vm_size) nbytes = ppu_vm_size - buf;
    fs_prefault(buf, nbytes);
    size_t n = fread(vm_base + buf, 1, (size_t)nbytes, file);   /* raw bytes, no swap */
    /* PS3_FSLOG_EOF=<fd>,<bytes>: report end-of-file past <bytes> on one descriptor.
     * The intro cinematic is 28 seconds and this port renders it at a few frames
     * a second, so it cannot be watched to its end -- truncating the stream makes
     * the demuxer see EOF and the movie finish, which is what advances the title
     * to whatever follows the intro. Deliberately a testing knob, not a fix. */
    { static int efd = -2; static int64_t elim = 0;
      if (efd == -2) { const char* e = getenv("PS3_FSLOG_EOF");
          if (e) { efd = atoi(e); const char* c = strchr(e, 44); elim = c ? strtoll(c + 1, NULL, 10) : 0; }
          else efd = -1; }
      if (efd >= 0 && fd == efd && elim > 0 && fpos_before >= elim) {
          static int once = 0;
          if (!once++) fprintf(stderr, "[fs] PS3_FSLOG_EOF: fd=%d truncated at %lld bytes\n", fd, (long long)elim);
          n = 0;
      } }
    if (g_fd_usm[fd] && getenv("PS3_FSLOG_READS")) fprintf(stderr, "[USMRD] READ usm fd=%d nbytes=%llu -> %zu magic=%02X%02X%02X%02X pos=%lld lr=0x%08X\n", fd, (unsigned long long)nbytes, n, vm_base[buf], vm_base[buf+1], vm_base[buf+2], vm_base[buf+3], (long long)fpos_before, (uint32_t)ctx->lr);
    /* PS3_FSLOG_READS=<fd>: log every read on one descriptor. PS3_FSLOG caps at 20
     * lines and they are all spent before a movie ever opens, so it cannot
     * answer "is the streamer reading the .avi". */
    { static int wfd = -2;
      if (wfd == -2) { const char* e = getenv("PS3_FSLOG_READS"); wfd = e ? atoi(e) : -1; }
      if (wfd >= 0 && fd == wfd)
          fprintf(stderr, "[fsread] fd=%d want=%llu got=%zu pos=%lld\n",
                  fd, (unsigned long long)nbytes, n, (long long)fpos_before); }
    if (getenv("PS3_FSLOG")) { static int _fd=0; if(_fd++<20) fprintf(stderr,"[FSDBG] fd=%d raw_nbytes=0x%llX clamped=0x%llX buf=0x%08X fpos_before=%lld n=%zu eof=%d err=%d\n", fd,(unsigned long long)raw_nbytes,(unsigned long long)nbytes,buf,(long long)fpos_before,n,feof(file),ferror(file)); }
#if defined(_WIN32) && !defined(PS3RECOMP_UWP)
    if (getenv("PS3_FSLOG") && buf==0 && raw_nbytes>0x10000) { static int _b=0; if(_b++<2){ void* fr[30]; unsigned short nn=RtlCaptureStackBackTrace(0,30,fr,0); uintptr_t mb=(uintptr_t)GetModuleHandleA(0); fprintf(stderr,"[FSBT] null-buf read caller rvas:"); for(unsigned short i=0;i<nn&&i<16;i++) fprintf(stderr," %llX",(unsigned long long)((uintptr_t)fr[i]-mb)); fprintf(stderr,"\n"); } }
#endif
    /* Per-fd totals, not just the first 50 lines. The flat cap made "this file is
     * opened and never read" unfalsifiable: reads on a later-opened fd fall off
     * the end of the log and look identical to reads that never happen.
     * FS_READ_ALL=1 logs every read; otherwise a per-fd first-read line plus a
     * periodic summary is enough to tell the two apart. */
    { static uint64_t tot=0; static int _n=0;
      static uint64_t per_fd[64]; static uint32_t cnt_fd[64];
      tot+=n;
      if (fd>=0 && fd<64) { per_fd[fd]+=n; cnt_fd[fd]++; }
      int first_for_fd = (fd>=0 && fd<64 && cnt_fd[fd]==1);
      if(_n++<50 || first_for_fd || getenv("FS_READ_ALL"))
        fprintf(stderr,"[fs] read fd=%d nbytes=%llu -> %zu (magic=%02X%02X%02X%02X, total=%llu)%s\n",
                fd,(unsigned long long)nbytes,n,vm_base[buf],vm_base[buf+1],vm_base[buf+2],vm_base[buf+3],
                (unsigned long long)tot, first_for_fd?"  <= FIRST READ ON THIS FD":"");
      if (getenv("FS_READ_PATH") && fd>=0 && fd<64 && g_fd_path[fd][0])
          fprintf(stderr, "        from %s\n", g_fd_path[fd]);
      if ((_n % 2000)==0) { fprintf(stderr,"[fs] read summary after %d reads:",_n);
          for (int i=0;i<64;i++) if (cnt_fd[i]) fprintf(stderr," fd%d=%ux/%lluB",i,cnt_fd[i],(unsigned long long)per_fd[i]);
          fprintf(stderr,"\n"); } }
    if (getenv("PS3_FSLOG_TOC") && nbytes >= 50000) {  /* data.toc read -> who parses it? */
        fprintf(stderr, "[TOC] data.toc read into buf=0x%08X n=%zu; lr=0x%08llX; guest-stack RAs:\n", buf, n, (unsigned long long)ctx->lr);
        uint32_t sp = (uint32_t)ctx->gpr[1];
        for (uint32_t i = 0; i < 128 && sp + i*4 + 4 <= ppu_vm_size; i++) {
            uint32_t a = sp + i*4; uint32_t w = (vm_base[a]<<24)|(vm_base[a+1]<<16)|(vm_base[a+2]<<8)|vm_base[a+3];
            if (w >= 0x10000u && w < 0x600000u) fprintf(stderr, "[TOC]   ra 0x%08X (@sp+0x%X)\n", w, i*4);
        }
    }
    if (nread_ptr) vm_write64(nread_ptr, n);
    ctx->gpr[3] = CELL_OK;
}

static void cellFsWrite(ppu_context* ctx)
{
    int fd          = (int)(uint32_t)ctx->gpr[3];
    uint32_t buf    = (uint32_t)ctx->gpr[4];
    uint64_t nbytes = ctx->gpr[5];
    uint32_t nwr_ptr = (uint32_t)ctx->gpr[6];
    if (fd < 0 || fd >= FS_MAX) { ctx->gpr[3] = (uint64_t)(int64_t)CELL_FS_EIO; return; }
    std::unique_lock<std::mutex> hold(g_fd_lock);
    if (g_iso_files[fd].entry) {
        if (nwr_ptr) vm_write64(nwr_ptr, 0);
        ctx->gpr[3] = (uint64_t)(int64_t)CELL_FS_EIO;
        return;
    }
    FILE* file = g_files[fd];
    if (!file) { ctx->gpr[3] = (uint64_t)(int64_t)CELL_FS_EIO; return; }
    fs_prefault(buf, nbytes);   /* kernel READS the buffer; same reserved-page trap */
    size_t n = fwrite(vm_base + buf, 1, (size_t)nbytes, file);
    /* DIAGNOSTIC (PS3_FSLOG_BT=1): dump the guest back-chain when the game logs the
     * render-config failure, to locate setScreenRenderTargetInternal & the config obj. */
    if (getenv("PS3_FSLOG_BT") && buf && nbytes > 0 && nbytes < 4096 && vm_base) {
        char tmp[256]; uint32_t nn = (uint32_t)(nbytes < 255 ? nbytes : 255);
        memcpy(tmp, vm_base + buf, nn); tmp[nn] = 0;
        if (strstr(tmp,"config") || strstr(tmp,"Config") || strstr(tmp,"Mystery") ||
            strstr(tmp,"downsample") || strstr(tmp,"RenderTarget")) {
            uint32_t sp = (uint32_t)ctx->gpr[1];
            fprintf(stderr, "[cfgbt] write \"%.60s\" lr=0x%08X sp=0x%08X\n", tmp, (uint32_t)ctx->lr, sp);
            for (int i = 0; i < 24 && sp && sp < 0x10000000u; i++) {
                uint32_t nsp; memcpy(&nsp, vm_base + sp, 4);
                nsp = ((nsp>>24)&0xFF)|((nsp>>8)&0xFF00)|((nsp<<8)&0xFF0000)|((nsp<<24)&0xFF000000);
                if (nsp <= sp || nsp >= 0x10000000u) break;
                uint32_t lr; memcpy(&lr, vm_base + nsp + 0x10, 4);
                lr = ((lr>>24)&0xFF)|((lr>>8)&0xFF00)|((lr<<8)&0xFF0000)|((lr<<24)&0xFF000000);
                fprintf(stderr, "[cfgbt]   #%d lr=0x%08X\n", i, lr);
                sp = nsp;
            }
            fflush(stderr);
        }
    }
    if (nwr_ptr) vm_write64(nwr_ptr, n);
    ctx->gpr[3] = CELL_OK;
}

/* cellFsFGetBlockSize(int fd, u64* sector_size, u64* block_size)
 * cellFsGetBlockSize(const char* path, u64* sector_size, u64* block_size)
 *
 * Titles ask the filesystem what granularity it wants and then size and ALIGN
 * their reads to the answer. Left unregistered, the call fell through to the
 * unresolved-NID path: the out-params were never written, so the title read
 * whatever was already in them.
 *
 * The Orange Box's chooser does exactly this. With no answer it re-seeks to
 * offset 0 and re-reads the same 64 KB of APP_CHOOSER.GRP forever -- 241,997
 * reads and 15.86 GB of I/O against a 4 MB file in one run -- because the
 * offset arithmetic it derives from the block size collapses to zero.
 *
 * Both out-params are u64 and big-endian, so they go through vm_write64.
 * PS3_FS_BLOCK_SIZE overrides the value for a title that wants a different
 * granularity. */
static void fs_report_block_size(ppu_context* ctx, uint32_t sec_ptr, uint32_t blk_ptr)
{
    static uint64_t bs = 0;
    if (!bs) {
        const char* e = getenv("PS3_FS_BLOCK_SIZE");
        bs = (e && *e) ? (uint64_t)strtoull(e, nullptr, 0) : 4096ull;
        if (!bs) bs = 4096ull;
    }
    if (sec_ptr) vm_write64(sec_ptr, bs);
    if (blk_ptr) vm_write64(blk_ptr, bs);
    ctx->gpr[3] = CELL_OK;
}

static void cellFsFGetBlockSize(ppu_context* ctx)
{
    int fd = (int)(uint32_t)ctx->gpr[3];
    if (fd < 0 || fd >= FS_MAX) { ctx->gpr[3] = (uint64_t)(int64_t)CELL_FS_EIO; return; }
    {
        std::lock_guard<std::mutex> hold(g_fd_lock);
        if (!g_iso_files[fd].entry && !g_files[fd]) {
            ctx->gpr[3] = (uint64_t)(int64_t)CELL_FS_EIO;
            return;
        }
    }
    fs_report_block_size(ctx, (uint32_t)ctx->gpr[4], (uint32_t)ctx->gpr[5]);
}

static void cellFsGetBlockSize(ppu_context* ctx)
{
    /* Path variant: the answer does not depend on the file, only the device,
     * and every mount we serve is backed by the same host filesystem. */
    fs_report_block_size(ctx, (uint32_t)ctx->gpr[4], (uint32_t)ctx->gpr[5]);
}

static int iso_lseek_fd(ppu_context* ctx, int fd, int64_t off, uint32_t wh,
                        uint32_t pos_ptr)
{
    if (fd < 3 || fd >= FS_MAX) return 0;
    std::lock_guard<std::mutex> pos_hold(g_iso_pos_lock[fd]);
    std::lock_guard<std::mutex> fd_hold(g_fd_lock);
    const ppu_iso_entry* entry = g_iso_files[fd].entry;
    if (!entry) return 0;
    const uint64_t base = wh == CELL_FS_SEEK_END ? entry->size
                        : wh == CELL_FS_SEEK_CUR ? g_iso_files[fd].pos : 0;
    uint64_t next;
    if (off < 0) {
        const uint64_t magnitude = (uint64_t)(-(off + 1)) + 1;
        next = magnitude > base ? 0 : base - magnitude;
    } else {
        const uint64_t amount = (uint64_t)off;
        next = amount > UINT64_MAX - base ? UINT64_MAX : base + amount;
    }
    g_iso_files[fd].pos = next;
    if (pos_ptr) vm_write64(pos_ptr, next);
    ctx->gpr[3] = CELL_OK;
    return 1;
}

static void cellFsLseek(ppu_context* ctx)
{
    int fd        = (int)(uint32_t)ctx->gpr[3];
    int64_t off   = (int64_t)ctx->gpr[4];
    uint32_t wh   = (uint32_t)ctx->gpr[5];
    uint32_t pos_ptr = (uint32_t)ctx->gpr[6];
    if (iso_lseek_fd(ctx, fd, off, wh, pos_ptr)) return;
    if (getenv("FS_CALLER")) { char w[64]="?"; ppu_guest_caller(w,sizeof w);
        fprintf(stderr, "[fs] lseek fd=%d off=%lld whence=%u  (by %s)\n", fd, (long long)off, wh, w); }
    int worigin = (wh == CELL_FS_SEEK_END) ? SEEK_END : (wh == CELL_FS_SEEK_CUR) ? SEEK_CUR : SEEK_SET;
    int64_t p;
    {
        std::unique_lock<std::mutex> hold(g_fd_lock);
        if (fd < 0 || fd >= FS_MAX || !g_files[fd]) { ctx->gpr[3] = (uint64_t)(int64_t)CELL_FS_EIO; return; }
        FILE* file = g_files[fd];
        IF2_FS_SEEK64(file, off, worigin);
        p = IF2_FS_TELL64(file);
    }
    if (pos_ptr) vm_write64(pos_ptr, (uint64_t)p);
    ctx->gpr[3] = CELL_OK;
}

/* CellFsStat is 0x34 (52) bytes, 4-byte aligned -- the s64/u64 members are
 * be_t<...,4> so there is NO 4-byte pad after gid (verified vs RPCS3:
 * CHECK_SIZE_ALIGN(CellFsStat, 52, 4)). Laying it out 8-byte-aligned (0x38,
 * pad@0x0C) shifts size/blksize +4 and overruns the struct by 4 bytes -- games
 * that embed a CellFsStat inside a larger object (e.g. Dantelion's
 * DLFileDeviceStream, stat@obj+0xD8) then have the trailing blksize clobber the
 * field right after the stat (the fd at obj+0x10c), which later fails lseek.
 * Layout: mode@0 uid@4 gid@8 atime@0x0C mtime@0x14 ctime@0x1C size@0x24 blksize@0x2C. */
static void write_stat(uint32_t sb, uint32_t mode, uint64_t size)
{
    vm_write32(sb + 0x00, mode);
    vm_write32(sb + 0x04, 0);            /* uid */
    vm_write32(sb + 0x08, 0);            /* gid */
    vm_write64(sb + 0x0C, 0);            /* atime */
    vm_write64(sb + 0x14, 0);            /* mtime */
    vm_write64(sb + 0x1C, 0);            /* ctime */
    vm_write64(sb + 0x24, size);         /* size */
    vm_write64(sb + 0x2C, 0x200);        /* blksize */
}

static void cellFsStat(ppu_context* ctx)
{
    char gpath[1024], hpath[1100];
    guest_strcpy(gpath, (uint32_t)ctx->gpr[3], sizeof gpath);
    uint32_t sb = (uint32_t)ctx->gpr[4];
    {
        const ppu_iso_entry* entry = nullptr;
        int is_dir = 0;
        const int resolved = iso_resolve(gpath, &entry, &is_dir, nullptr, 0);
        if (resolved > 0) {
            if (sb) write_stat(sb, is_dir ? (CELL_FS_S_IFDIR | 0x1FF)
                                          : (CELL_FS_S_IFREG | 0x1B6),
                               is_dir ? 0 : entry->size);
            ctx->gpr[3] = CELL_OK;
            return;
        }
        if (resolved < 0) { ctx->gpr[3] = (uint64_t)(int64_t)CELL_FS_ENOENT; return; }
    }
    if (host_path(hpath, sizeof hpath, gpath) != 0) {
        ctx->gpr[3] = (uint64_t)(int64_t)CELL_FS_ENOENT;
        return;
    }
    IF2_STAT_T st;
    if (IF2_HOST_STAT(hpath, &st) != 0) {
        if (getenv("PS3_FSLOG")) fprintf(stderr, "[fs] stat '%s' -> ENOENT\n", gpath);
        ctx->gpr[3] = (uint64_t)(int64_t)CELL_FS_ENOENT; return;
    }
    if (getenv("PS3_FSLOG")) fprintf(stderr, "[fs] stat '%s' -> OK (size=%lld)\n", gpath, (long long)st.st_size);
    uint32_t mode = (st.st_mode & S_IFDIR) ? (CELL_FS_S_IFDIR | 0x1FF)
                                           : (CELL_FS_S_IFREG | 0x1B6);
    if (sb) write_stat(sb, mode, (uint64_t)st.st_size);
    if (getenv("PS3_FSLOG") && strstr(gpath,".toc")) fprintf(stderr,"[FSDBG] cellFsStat('%s') -> size=0x%llX\n",gpath,(unsigned long long)st.st_size);
    ctx->gpr[3] = CELL_OK;
}

static int iso_fstat_fd(ppu_context* ctx, int fd, uint32_t sb)
{
    if (fd < 3 || fd >= FS_MAX) return 0;
    std::lock_guard<std::mutex> hold(g_fd_lock);
    const ppu_iso_entry* entry = g_iso_files[fd].entry;
    if (!entry) return 0;
    if (sb) write_stat(sb, CELL_FS_S_IFREG | 0x1B6, entry->size);
    ctx->gpr[3] = CELL_OK;
    return 1;
}

static void cellFsFstat(ppu_context* ctx)
{
    int fd      = (int)(uint32_t)ctx->gpr[3];
    uint32_t sb = (uint32_t)ctx->gpr[4];
    if (iso_fstat_fd(ctx, fd, sb)) return;
    if (getenv("FS_CALLER")) { char w[64]="?"; ppu_guest_caller(w,sizeof w);
        fprintf(stderr, "[fs] fstat fd=%d  (by %s)\n", fd, w); }
    if (fd < 0 || fd >= FS_MAX) { ctx->gpr[3] = (uint64_t)(int64_t)CELL_FS_EIO; return; }
    std::unique_lock<std::mutex> hold(g_fd_lock);
    FILE* file = g_files[fd];
    if (!file) { ctx->gpr[3] = (uint64_t)(int64_t)CELL_FS_EIO; return; }
    IF2_FS_LOCKFILE(file);
    int64_t cur = IF2_FS_TELL64(file);
    IF2_FS_SEEK64(file, 0, SEEK_END);
    int64_t sz = IF2_FS_TELL64(file);
    IF2_FS_SEEK64(file, cur, SEEK_SET);
    IF2_FS_UNLOCKFILE(file);
    /* FS_FSTAT_CAP=<bytes>: DIAGNOSTIC. Report a smaller size than the file
     * has. You Don't Know Jack reads a 100 KB archive whole but only probes
     * (open/fstat/close) its 500 KB and 2.4 MB ones; if that branch is driven
     * by the size it just asked for, capping it makes the title take the read
     * path. Answers whether the split is size-based -- nothing more. */
    { const char* cap = getenv("FS_FSTAT_CAP");
      const char* only = getenv("FS_FSTAT_CAP_PATH");
      if (cap && only && *only && !(g_fd_path[fd][0] && strstr(g_fd_path[fd], only))) cap = 0;
      if (cap) { long long c = strtoll(cap, 0, 0);
          if (c > 0 && sz > c) {
              fprintf(stderr, "[fs] fstat fd=%d size %lld -> capped %lld (FS_FSTAT_CAP)\n", fd, (long long)sz, c);
              sz = c; } } }
    if (sb) write_stat(sb, CELL_FS_S_IFREG | 0x1B6, (uint64_t)sz);
    if (getenv("PS3_FSLOG")) { static int _n=0; if(_n++<12) fprintf(stderr,"[FSDBG] cellFsFstat(fd=%d) -> size=0x%llX\n",fd,(unsigned long long)sz); }
    ctx->gpr[3] = CELL_OK;
}

static void cellFsOpendir(ppu_context* ctx)
{
    char gpath[1024], hpath[1100];
    guest_strcpy(gpath, (uint32_t)ctx->gpr[3], sizeof gpath);
    uint32_t fd_ptr = (uint32_t)ctx->gpr[4];
    {
        const ppu_iso_entry* entry = nullptr;
        int is_dir = 0;
        char normalized[PPU_ISO_PATH_MAX];
        const int resolved = iso_resolve(gpath, &entry, &is_dir, normalized, sizeof normalized);
        if (resolved > 0) {
            if (!is_dir) { ctx->gpr[3] = (uint64_t)(int64_t)CELL_FS_ENOENT; return; }
            const int fd = fd_alloc_iso_dir(iso_get(), normalized, gpath, iso_image_name());
            if (fd < 0) { ctx->gpr[3] = (uint64_t)(int64_t)CELL_FS_EIO; return; }
            if (fd_ptr) vm_write32(fd_ptr, (uint32_t)fd);
            ctx->gpr[3] = CELL_OK;
            return;
        }
        if (resolved < 0) { ctx->gpr[3] = (uint64_t)(int64_t)CELL_FS_ENOENT; return; }
    }
    if (host_path(hpath, sizeof hpath, gpath) != 0) {
        ctx->gpr[3] = (uint64_t)(int64_t)CELL_FS_ENOENT;
        return;
    }
    DIR* d = opendir(hpath);
    if (getenv("PS3_FSLOG")) fprintf(stderr, "[fs] opendir '%s' -> %s\n", gpath, d ? "OK" : "ENOENT");
    if (!d) { ctx->gpr[3] = (uint64_t)(int64_t)CELL_FS_ENOENT; return; }
    int fd = fd_alloc_dir(d, gpath, hpath, 0);
    if (fd < 0) { closedir(d); ctx->gpr[3] = (uint64_t)(int64_t)CELL_FS_EIO; return; }
    if (fd_ptr) vm_write32(fd_ptr, (uint32_t)fd);
    ctx->gpr[3] = CELL_OK;
}

/* Write one CellFsDirent for an ISO entry. */
static int iso_fill_dirent(uint32_t out, const ppu_iso_entry* entry)
{
    if (!vm_base || !entry || (ppu_vm_size && (uint64_t)out + 0x102 > ppu_vm_size)) return 0;
    const char* name = strrchr(entry->path, '/');
    name = name ? name + 1 : entry->path;
    size_t length = strlen(name);
    if (length > 255) length = 255;
    vm_base[out] = entry->is_dir ? CELL_FS_TYPE_DIR : CELL_FS_TYPE_REG;
    vm_base[out + 1] = (uint8_t)length;
    memcpy(vm_base + out + 2, name, length);
    vm_base[out + 2 + length] = 0;
    return 1;
}

/* g_fd_lock is held by the caller for both ISO and host directory iteration. */
static int iso_readdir(ppu_context* ctx, int fd, uint32_t dirent, uint32_t nread_ptr)
{
    iso_dir_slot& slot = g_iso_dirs[fd];
    if (!slot.used) {
        if (nread_ptr) vm_write64(nread_ptr, 0);
        ctx->gpr[3] = (uint64_t)(int64_t)CELL_FS_EIO;
        return 1;
    }
    if (slot.idx >= slot.count) {
        if (nread_ptr) vm_write64(nread_ptr, 0);
        ctx->gpr[3] = CELL_OK;
        return 1;
    }
    if (!iso_fill_dirent(dirent, slot.items[slot.idx])) {
        if (nread_ptr) vm_write64(nread_ptr, 0);
        ctx->gpr[3] = (uint64_t)(int64_t)CELL_FS_EIO;
        return 1;
    }
    ++slot.idx;
    ++g_dir_read[fd];
    if (nread_ptr) vm_write64(nread_ptr, 0x102);
    ctx->gpr[3] = CELL_OK;
    return 1;
}

/* CellFsDirent: d_type(1) d_namlen(1) d_name[256]; total 0x102. */
static void cellFsReaddir(ppu_context* ctx)
{
    int fd          = (int)(uint32_t)ctx->gpr[3];
    uint32_t dirent = (uint32_t)ctx->gpr[4];
    uint32_t nread_ptr = (uint32_t)ctx->gpr[5];
    if (fd < 0 || fd >= FS_MAX) { ctx->gpr[3] = (uint64_t)(int64_t)CELL_FS_EIO; return; }
    std::unique_lock<std::mutex> hold(g_fd_lock);
    if (g_iso_dirs[fd].used) { iso_readdir(ctx, fd, dirent, nread_ptr); return; }
    DIR* directory = g_dirs[fd];
    if (!directory) { ctx->gpr[3] = (uint64_t)(int64_t)CELL_FS_EIO; return; }
    struct dirent* e = readdir(directory);
    if (!e) { if (nread_ptr) vm_write64(nread_ptr, 0); ctx->gpr[3] = CELL_OK; return; }
    char full[1300]; IF2_STAT_T st;
    snprintf(full, sizeof full, "%s/%s", g_fd_hpath[fd], e->d_name);
    uint8_t type = (IF2_HOST_STAT(full, &st) == 0 && (st.st_mode & S_IFDIR))
                   ? CELL_FS_TYPE_DIR : CELL_FS_TYPE_REG;
    size_t nl = strlen(e->d_name); if (nl > 255) nl = 255;
    vm_base[dirent + 0] = type;
    vm_base[dirent + 1] = (uint8_t)nl;
    for (size_t i = 0; i < nl; i++) vm_base[dirent + 2 + i] = (uint8_t)e->d_name[i];
    vm_base[dirent + 2 + nl] = 0;
    g_dir_read[fd]++;   /* FSFD: a load skips this many entries */
    if (nread_ptr) vm_write64(nread_ptr, 0x102);
    ctx->gpr[3] = CELL_OK;
}

/* g_fd_lock is held by the caller. */
static int iso_getdents(ppu_context* ctx, int fd, uint32_t entries,
                        uint32_t bytes, uint32_t count_ptr)
{
    iso_dir_slot& slot = g_iso_dirs[fd];
    if (!slot.used) {
        if (count_ptr) vm_write32(count_ptr, 0);
        ctx->gpr[3] = (uint64_t)(int64_t)CELL_FS_EIO;
        return 1;
    }
    uint32_t count = 0;
    int failed = 0;
    while (count < bytes / 0x138 && slot.idx < slot.count) {
        const uint64_t out64 = (uint64_t)entries + (uint64_t)count * 0x138;
        if (out64 > UINT32_MAX || !vm_base ||
            (ppu_vm_size && out64 + 0x138 > ppu_vm_size)) { failed = 1; break; }
        const uint32_t out = (uint32_t)out64;
        const ppu_iso_entry* entry = slot.items[slot.idx];
        memset(vm_base + out, 0, 0x138);
        write_stat(out, entry->is_dir ? (CELL_FS_S_IFDIR | 0x1FF)
                                      : (CELL_FS_S_IFREG | 0x1B6),
                   entry->is_dir ? 0 : entry->size);
        if (!iso_fill_dirent(out + 0x34, entry)) { failed = 1; break; }
        ++slot.idx;
        ++g_dir_read[fd];
        ++count;
    }
    if (count_ptr) vm_write32(count_ptr, count);
    ctx->gpr[3] = failed ? (uint64_t)(int64_t)CELL_FS_EIO : CELL_OK;
    return 1;
}

/* cellFsGetDirectoryEntries(fd, CellFsDirectoryEntry* entries, u32 entries_size, u32* data_count): the
 * next entries_size / 0x138 entries of an open directory, each a CellFsStat (0x34, write_stat's layout)
 * then a CellFsDirent (0x102) padded to 0x138; *data_count = how many were written, 0 at the end.
 * Unregistered, it "succeeded" with nothing written: inFamous 2 lists its DLC unlock files (dlc/ulf)
 * with it, one entry per call, and never saw an installed DLC. */
#define CELL_FS_EBADF        (-2147418103)   /* 0x80010009 */
static void cellFsGetDirectoryEntries(ppu_context* ctx)
{
    int fd             = (int)(uint32_t)ctx->gpr[3];
    uint32_t entries   = (uint32_t)ctx->gpr[4];
    uint32_t size      = (uint32_t)ctx->gpr[5];
    uint32_t count_ptr = (uint32_t)ctx->gpr[6];
    if (fd < 0 || fd >= FS_MAX) { ctx->gpr[3] = (uint64_t)(int64_t)CELL_FS_EBADF; return; }
    std::unique_lock<std::mutex> hold(g_fd_lock);
    if (g_iso_dirs[fd].used) { iso_getdents(ctx, fd, entries, size, count_ptr); return; }
    DIR* directory = g_dirs[fd];
    if (!directory) { ctx->gpr[3] = (uint64_t)(int64_t)CELL_FS_EBADF; return; }
    const uint32_t kEntry = 0x138, max = size / kEntry;
    uint32_t n = 0;
    while (n < max) {
        struct dirent* e = readdir(directory);
        if (!e) break;
        char full[1300]; IF2_STAT_T st;
        snprintf(full, sizeof full, "%s/%s", g_fd_hpath[fd], e->d_name);
        const bool ok  = IF2_HOST_STAT(full, &st) == 0;
        const bool dir = ok && (st.st_mode & S_IFDIR);
        const uint32_t ent = entries + n * kEntry;
        write_stat(ent, dir ? (CELL_FS_S_IFDIR | 0x1FF) : (CELL_FS_S_IFREG | 0x1B6),
                   (ok && !dir) ? (uint64_t)st.st_size : 0);
        size_t nl = strlen(e->d_name); if (nl > 255) nl = 255;
        vm_base[ent + 0x34] = dir ? CELL_FS_TYPE_DIR : CELL_FS_TYPE_REG;
        vm_base[ent + 0x35] = (uint8_t)nl;
        for (size_t i = 0; i < nl; i++) vm_base[ent + 0x36 + i] = (uint8_t)e->d_name[i];
        vm_base[ent + 0x36 + nl] = 0;
        n++;
    }
    g_dir_read[fd] += n;   /* FSFD: a load skips this many entries */
    if (getenv("PS3_FSLOG")) fprintf(stderr, "[fs] getdirentries fd=%d -> %u entr%s\n", fd, n, n == 1 ? "y" : "ies");
    if (count_ptr) vm_write32(count_ptr, n);
    ctx->gpr[3] = CELL_OK;
}

/* sceNpDrmIsAvailable(k_licensee, path) / sceNpDrmIsAvailable2(k_licensee, path): may this console use a
 * licensed file? On hardware the check also primes the kernel so later opens of the EDAT read plaintext;
 * here every open of an NPD file decrypts (edat.h). edat_license_check: the NPD header must authenticate
 * under the title's klicensee and the licence -- the RIF key for its content id -- must be supplied;
 * otherwise the title gets the PS3's "no licence" answer and treats the content as not owned.
 * inFamous 2 checks each DLC unlock file this way before opening it. Unregistered, both "succeeded". */
#define SCE_NP_DRM_ERROR_LICENSE_NOT_FOUND ((int32_t)0x80029521u)
static void npdrm_is_available(ppu_context* ctx, const char* who)
{
    const uint32_t klic_ea = (uint32_t)ctx->gpr[3];
    char gpath[1024], hpath[1100], cid[0x31];
    guest_strcpy(gpath, (uint32_t)ctx->gpr[4], sizeof gpath);
    if (host_path(hpath, sizeof hpath, gpath) != 0) {
        ctx->gpr[3] = (uint64_t)(int64_t)CELL_FS_ENOENT;
        return;
    }
    uint8_t klic[16];
    for (int i = 0; i < 16; i++) klic[i] = klic_ea ? vm_base[klic_ea + i] : 0;
    const int r = edat_license_check(hpath, klic, cid, sizeof cid);
    const int32_t ret = (r == 0 || r == 1) ? CELL_OK : (r == -1) ? CELL_FS_ENOENT : SCE_NP_DRM_ERROR_LICENSE_NOT_FOUND;
    fprintf(stderr, "[npdrm] %s('%s') %s -> 0x%08X%s\n", who, gpath, cid, (uint32_t)ret,
            r == 1  ? " (not an NPD file: read as is)" :
            r == -2 ? " (the header does not authenticate under the title's klicensee)" :
            r == -3 ? " (no RIF key for this content id: not licensed here)" : "");
    ctx->gpr[3] = (uint64_t)(int64_t)ret;
}
static void sceNpDrmIsAvailable(ppu_context* ctx)  { npdrm_is_available(ctx, "sceNpDrmIsAvailable"); }
static void sceNpDrmIsAvailable2(ppu_context* ctx) { npdrm_is_available(ctx, "sceNpDrmIsAvailable2"); }

static void cellFsClosedir(ppu_context* ctx)
{
    const int fd = (int)(uint32_t)ctx->gpr[3];
    DIR* directory = nullptr;
    if (fd >= 3 && fd < FS_MAX) {
        std::lock_guard<std::mutex> hold(g_fd_lock);
        directory = g_dirs[fd];
        g_dirs[fd] = nullptr;
        iso_dir_release_locked(fd);
        g_fd_path[fd][0] = 0;
        g_fd_hpath[fd][0] = 0;
        g_dir_read[fd] = 0;
    }
    if (directory) closedir(directory);
    ctx->gpr[3] = CELL_OK;
}

#ifdef PS3RECOMP_UWP
#define HOST_MKDIR(p) uwp_mkdir((p), 0777)
#elif defined(_WIN32)
#include <direct.h>
#define HOST_MKDIR(p) _mkdir(p)
#else
#define HOST_MKDIR(p) mkdir((p), 0777)
#endif

/* Create `path` and any missing parent dirs on the host. Returns 0 on
 * success or if the directory already exists. */
static int host_mkdir_p(const char* path)
{
    if (!path || !*path) return -1;
    char tmp[1100];
    snprintf(tmp, sizeof tmp, "%s", path);
    size_t len = strlen(tmp);
    while (len > 1 && (tmp[len-1] == '/' || tmp[len-1] == '\\')) tmp[--len] = 0;
    for (char* p = tmp + 1; *p; p++) {
        if (*p == '/' || *p == '\\') { char c = *p; *p = 0; HOST_MKDIR(tmp); *p = c; }
    }
    int r = HOST_MKDIR(tmp);
    if (r != 0) { IF2_STAT_T st; if (IF2_HOST_STAT(tmp, &st) == 0 && (st.st_mode & S_IFDIR)) r = 0; }
    return r;
}

/* cellFsMkdir(path, mode): create the guest directory on the host. A no-op stub
 * here silently breaks games that create then poll a dir (e.g. LBP's boot waits
 * for /dev_hdd0/game/<title>/USRDIR to appear). Create parents too. */
static void cellFsMkdir(ppu_context* ctx)
{
    char gpath[1024], hpath[1100];
    guest_strcpy(gpath, (uint32_t)ctx->gpr[3], sizeof gpath);
    if (iso_write_refused(gpath)) { ctx->gpr[3] = (uint64_t)(int64_t)CELL_FS_EIO; return; }
    if (host_path(hpath, sizeof hpath, gpath) != 0) {
        ctx->gpr[3] = (uint64_t)(int64_t)CELL_FS_EIO;
        return;
    }
    int r = host_mkdir_p(hpath);
    if (getenv("PS3_FSLOG")) fprintf(stderr, "[fs] mkdir '%s' -> '%s' (%s)\n", gpath, hpath, r == 0 ? "OK" : "FAIL");
    ctx->gpr[3] = r == 0 ? CELL_OK : (uint64_t)(int64_t)CELL_FS_EIO;
}
static void cellFsRmdir(ppu_context* ctx)
{
    char gpath[1024], hpath[1100];
    guest_strcpy(gpath, (uint32_t)ctx->gpr[3], sizeof gpath);
    if (iso_write_refused(gpath)) { ctx->gpr[3] = (uint64_t)(int64_t)CELL_FS_EIO; return; }
    if (host_path(hpath, sizeof hpath, gpath) != 0 || IF2_HOST_RMDIR(hpath) != 0) {
        ctx->gpr[3] = (uint64_t)(int64_t)CELL_FS_EIO;
        return;
    }
    ctx->gpr[3] = CELL_OK;
}
static void cellFsUnlink(ppu_context* ctx)
{
    char gpath[1024], hpath[1100];
    guest_strcpy(gpath, (uint32_t)ctx->gpr[3], sizeof gpath);
    if (iso_write_refused(gpath)) { ctx->gpr[3] = (uint64_t)(int64_t)CELL_FS_ENOENT; return; }
    if (host_path(hpath, sizeof hpath, gpath) != 0 || IF2_HOST_UNLINK(hpath) != 0) {
        ctx->gpr[3] = (uint64_t)(int64_t)CELL_FS_ENOENT;
        return;
    }
    ctx->gpr[3] = CELL_OK;
}
static void cellFsFsync(ppu_context* ctx)
{
    int fd = (int)(uint32_t)ctx->gpr[3];
    if (fd >= 0 && fd < FS_MAX) {
        std::lock_guard<std::mutex> hold(g_fd_lock);
        if (g_files[fd]) fflush(g_files[fd]);
    }
    ctx->gpr[3] = CELL_OK;
}
/* File-area preallocation (LBP cache warm-up spams this): host filesystems
 * grow files on write, so accepting is correct -- no preallocation needed. */
static void cellFsAllocateFileAreaWithoutZeroFill(ppu_context* ctx) { ctx->gpr[3] = CELL_OK; }

/* ---- cellFs AIO -----------------------------------------------------------
 *
 * Scott Pilgrim loads everything through cellFsAioRead: it opens gamedata.fat
 * with cellFsOpen and then never calls cellFsRead again. With the AIO NIDs
 * unresolved, its loader thread submitted requests that nothing ever completed
 * and the whole boot parked -- one open, no reads, and the main thread spinning.
 *
 * CellFsAio, big-endian, 0x28 bytes:
 *   0x00 u32 fd    0x08 u64 offset    0x10 u32 buf    0x18 u64 size    0x20 u64 user_data
 *
 * The completion callback is (CellFsAio* aio, s32 error, s32 id, u64 size).
 *
 * ponytail: the read runs synchronously and the callback fires before the
 * submit call returns. A title that submits, THEN arms the thing the callback
 * signals, would miss it -- move completion to a worker thread if one shows up.
 */
#define HOST_FSEEK64(f,off) if2_host_seek64((f), (int64_t)(off), SEEK_SET)

static uint32_t guest_be32(uint32_t a)
{
    if (ppu_vm_size && (uint64_t)a + 4 > ppu_vm_size) return 0;
    return ((uint32_t)vm_base[a] << 24) | ((uint32_t)vm_base[a+1] << 16) |
           ((uint32_t)vm_base[a+2] << 8) | (uint32_t)vm_base[a+3];
}
static uint64_t guest_be64(uint32_t a)
{
    return ((uint64_t)guest_be32(a) << 32) | guest_be32(a + 4);
}

/* The id the next AIO request is handed (the guest holds the ids; FSFD saves it). */
static int32_t s_aio_next_id = 1;
static std::mutex g_aio_id_lock;

static void cellFsAioInit(ppu_context* ctx)   { ctx->gpr[3] = CELL_OK; }
static void cellFsAioFinish(ppu_context* ctx) { ctx->gpr[3] = CELL_OK; }
/* Nothing is ever outstanding, so a cancel has nothing to find. Real cellFs
 * answers CELL_FS_ENOENT for an unknown id and callers treat that as "already
 * done", which is exactly true here. */
static void cellFsAioCancel(ppu_context* ctx) { ctx->gpr[3] = CELL_OK; }

/* Absolute read on an ISO descriptor.  The mount owns the entry for the whole
 * process lifetime; g_fd_lock also keeps close from clearing the slot during
 * the read.  The sequential position is deliberately not touched. */
static int iso_aio_read(int fd, uint32_t buf, uint64_t offset, uint64_t* size,
                        size_t* count, int32_t* error)
{
    if (fd < 3 || fd >= FS_MAX) return 0;
    std::lock_guard<std::mutex> hold(g_fd_lock);
    const ppu_iso_entry* entry = g_iso_files[fd].entry;
    if (!entry) return 0;
    if (ppu_vm_size) {
        if (buf >= ppu_vm_size) *size = 0;
        else if (*size > (uint64_t)ppu_vm_size - buf) *size = (uint64_t)ppu_vm_size - buf;
    }
    if (*size > (uint64_t)SIZE_MAX) *size = (uint64_t)SIZE_MAX;
    fs_prefault(buf, *size);
    const int64_t result = *size ? ppu_iso_read(&g_iso, entry, offset, vm_base + buf, (size_t)*size) : 0;
    *count = result > 0 ? (size_t)result : 0;
    *error = result < 0 ? CELL_FS_EIO : CELL_OK;
    return 1;
}

static void cellFsAioRead(ppu_context* ctx)
{
    uint32_t aio    = (uint32_t)ctx->gpr[3];
    uint32_t id_ptr = (uint32_t)ctx->gpr[4];
    uint32_t cb_opd = (uint32_t)ctx->gpr[5];

    const int fd = (int)guest_be32(aio + 0x00);
    const uint64_t offset = guest_be64(aio + 0x08);
    const uint32_t buf = guest_be32(aio + 0x10);
    uint64_t size = guest_be64(aio + 0x18);

    int32_t id;
    { std::lock_guard<std::mutex> hold(g_aio_id_lock); id = s_aio_next_id++; }
    if (id_ptr) vm_write32(id_ptr, (uint32_t)id);

    size_t n = 0;
    int32_t err = CELL_FS_ENOENT;
    if (!iso_aio_read(fd, buf, offset, &size, &n, &err)) {
        std::unique_lock<std::mutex> hold(g_fd_lock);
        FILE* file = (fd >= 0 && fd < FS_MAX) ? g_files[fd] : nullptr;
        if (file) {
            if (ppu_vm_size) {
                if (buf >= ppu_vm_size) size = 0;
                else if (size > (uint64_t)ppu_vm_size - buf) size = (uint64_t)ppu_vm_size - buf;
            }
            if (size > (uint64_t)SIZE_MAX) size = (uint64_t)SIZE_MAX;
            fs_prefault(buf, size);
            /* The descriptor lock keeps close from freeing the stream; the
             * stream lock covers the whole seek/read/restore sequence. */
            IF2_FS_LOCKFILE(file);
            const int64_t position = IF2_FS_TELL64(file);
            if (HOST_FSEEK64(file, offset) == 0)
                n = fread(vm_base + buf, 1, (size_t)size, file);
            if (position >= 0) IF2_FS_SEEK64(file, position, SEEK_SET);
            IF2_FS_UNLOCKFILE(file);
            err = CELL_OK;
        }
    }
    if (getenv("PS3_FSLOG"))
        fprintf(stderr, "[fs] aio read id=%d fd=%d off=%llu size=%llu -> %zu\n",
                id, fd, (unsigned long long)offset, (unsigned long long)size, n);

    ctx->gpr[3] = CELL_OK;
    if (cb_opd) ps3_invoke_guest(cb_opd, aio, (uint64_t)(int64_t)err,
                                 (uint64_t)(int64_t)id, (uint64_t)n, 0, 0, 0, 0);
}

/* ---- save states: this table's FSFD part (runtime/syscalls/fsfd_ss.inc) ----
 * Slot i is fd i, a file or a directory. sys_fs.c's FSFD check() and capture()
 * read it with every guest thread parked -- no handler is running, so the
 * arrays are consistent. Nothing in flight to save: AIO completes inline. */
static int ppu_fs_ss_slot(int i, fsfd_ent* e)
{
    /* ISO entries need the mount and entry identity, not a host FILE*.  The
     * eligibility check below refuses a snapshot while one is open. */
    if (iso_slot_busy(i)) return 0;
    if (g_files[i]) {
        e->wr    = g_fd_wr[i];
        e->flags = g_fd_flags[i];
        e->sdata = g_fd_sdata[i];
        e->edat  = g_fd_edat[i];
        e->fp    = g_files[i];
    } else if (g_dirs[i]) {
        e->dir      = 1;
        e->consumed = g_dir_read[i];
    } else {
        return 0;
    }
    e->fd        = i;
    e->path      = g_fd_path[i];
    e->host_path = g_fd_hpath[i];
    return 1;
}

static int ppu_fs_ss_iso_open(char* what, unsigned n)
{
    for (int i = 3; i < FS_MAX; ++i) {
        if (iso_slot_busy(i)) {
            snprintf(what, n, "%s", g_fd_path[i][0] ? g_fd_path[i] : "disc image descriptor");
            return 1;
        }
    }
    return 0;
}

/* A LOAD (fsfd_ss.inc): where cellFsOpen / cellFsOpendir resolve a guest
 * path (their 1100-byte buffer), the fds they hand out (files and
 * directories share them), an sdata container checked, the table emptied,
 * one record put back. */
static int ppu_fs_ss_translate(const char* path, char* host, size_t cap)
{
    char h[1100];
    if (host_path(h, sizeof h, path) != 0) return -1;
    snprintf(host, cap, "%s", h);
    return 0;
}
static int ppu_fs_ss_fd_ok(int fd, int dir) { (void)dir; return fd >= 3 && fd < FS_MAX; }

/* sdata 2: the container must decrypt again to the plaintext the guest was
 * reading -- sdata_decrypt's own conditions, read off its header (the last
 * block inside the file), and the same size. */
static int ppu_fs_ss_check_sdata(const char* host, uint64_t size, char* why, size_t n)
{
    FILE* f = IF2_HOST_FOPEN(host, "rb");
    if (!f) { snprintf(why, n, "its NPD container is gone"); return -1; }
    uint8_t h[0x100];
    const size_t got = fread(h, 1, sizeof h, f);
    if (IF2_FS_SEEK64(f, 0, SEEK_END) != 0) {
        fclose(f);
        snprintf(why, n, "its NPD container size cannot be read");
        return -1;
    }
    const int64_t len = IF2_FS_TELL64(f);           /* (sdata_to_tmpfile's measure) */
    fclose(f);
    if (got != sizeof h || h[0] != 'N' || h[1] != 'P' || h[2] != 'D') {
        snprintf(why, n, "no longer an NPD container");
        return -1;
    }
    const uint32_t flags = sd_be32(h + 0x80), bs = sd_be32(h + 0x84);
    const uint64_t fsz = sd_be64(h + 0x88);
    if (!(flags & 0x01000000u) || (flags & 0x01u) || !bs || !fsz || len <= 0 || fsz > (uint64_t)len) {
        snprintf(why, n, "its NPD container no longer decrypts (flags 0x%X)", flags);
        return -1;
    }
    const uint64_t nb = (fsz + bs - 1) / bs, last_len = (fsz % bs) ? fsz % bs : bs;
    const uint64_t last = (flags & 0x20u) ? 0x100 + (nb - 1) * (0x20 + (uint64_t)bs) + 0x20
                                          : 0x100 + nb * 0x10 + (nb - 1) * bs;
    if (last + ((last_len + 15) & ~15ull) > (uint64_t)len) {
        snprintf(why, n, "its NPD container is cut short");
        return -1;
    }
    if (fsz != size) {
        snprintf(why, n, "decrypts to %llu bytes now, %llu when it was saved", (unsigned long long)fsz,
                 (unsigned long long)size);
        return -1;
    }
    return 0;
}

static void ppu_fs_ss_teardown(void)
{
    for (int i = 0; i < FS_MAX; i++) {
        if (g_files[i]) fclose(g_files[i]);
        if (g_dirs[i]) closedir(g_dirs[i]);
        if (g_iso_dirs[i].used) free((void*)g_iso_dirs[i].items);
        g_iso_files[i] = iso_file_slot{nullptr, 0};
        g_iso_dirs[i] = iso_dir_slot{nullptr, 0, 0, 0};
    }
    memset(g_files, 0, sizeof g_files);
    memset(g_dirs, 0, sizeof g_dirs);
    memset(g_fd_usm, 0, sizeof g_fd_usm);
    memset(g_fd_wr, 0, sizeof g_fd_wr);
    memset(g_fd_path, 0, sizeof g_fd_path);
    memset(g_fd_hpath, 0, sizeof g_fd_hpath);
    memset(g_fd_flags, 0, sizeof g_fd_flags);
    memset(g_fd_sdata, 0, sizeof g_fd_sdata);
    memset(g_fd_edat, 0, sizeof g_fd_edat);
    memset(g_dir_read, 0, sizeof g_dir_read);
    s_aio_next_id = 1;                              /* (the FIELDS bring the image's back) */
}

static int ppu_fs_ss_put(const fsfd_put* p, FILE* fp, char* why, size_t n)
{
    const int fd = p->fd;
    if (g_files[fd] || g_dirs[fd] || iso_slot_busy(fd)) {
        if (fp) fclose(fp);
        snprintf(why, n, "fd %d is taken", fd);
        return -1;
    }
    if (p->dir) {
        DIR* d = opendir(p->host);
        if (!d) { snprintf(why, n, "the directory does not open"); return -1; }
        for (uint32_t k = 0; k < p->consumed && readdir(d); k++) {}   /* the entries the guest was given */
        g_dirs[fd] = d;
        fd_note_open(fd, p->path, p->host, 0, FSFD_SD_NONE, 0);
        g_dir_read[fd] = p->consumed;
        return 0;
    }
    FILE* f = fp;
    if (p->sdata == FSFD_SD_TMPFILE) {
        size_t dec_sz = 0;
        const int dr = sdata_to_tmpfile(fp, &f, &dec_sz, nullptr);   /* (closes fp) */
        if (dr != 0 || dec_sz != p->size || HOST_FSEEK64(f, p->pos) != 0) {
            if (f) fclose(f);
            snprintf(why, n, dr == -1 ? "its NPD container no longer decrypts"
                             : dr ? "no tmpfile for its plaintext" : "its plaintext is not the saved one, or no seek");
            return -1;
        }
    }
    g_files[fd]  = f;
    g_fd_usm[fd] = strstr(p->path, ".usm") != nullptr ? 1 : 0;
    g_fd_wr[fd]  = 0;                               /* read-only: a save refuses any other */
    fd_note_open(fd, p->path, p->host, p->flags, p->sdata, p->edat);
    return 0;
}

static const ss_field  k_ppu_fs_fields[] = { SS_FIELD(s_aio_next_id) };
static const ss_list   k_ppu_fs_list = SS_LIST("ppu_fs", k_ppu_fs_fields);
static const fsfd_part k_ppu_fs_part = {
    FSFD_T_PPU_FS, FS_MAX, ppu_fs_ss_slot, &k_ppu_fs_list,
    ppu_fs_ss_translate, 1, ppu_fs_ss_fd_ok, 1, ppu_fs_ss_check_sdata, ppu_fs_ss_teardown, ppu_fs_ss_put,
};
/* The part's fields are in FSFD's layout hash, so the part is added at static
 * init, with every section (SS_SECTION_REGISTER) and cellFs.c's part: a
 * SS_LOAD at launch checks the state's layouts on its reader thread while main
 * is still booting, and when that ran before ppu_fs_register the state was
 * refused as another build's ("section FSFD is laid out differently"; SS1). */
namespace { const int ppu_fs_ss_part_reg = fsfd_ss_add_part(&k_ppu_fs_part); }

extern "C" void ppu_fs_register(void)
{
    { static int added; if (!added) {
        added = 1;
        ss_add_check(SS_REASON_FILE_WRITE, ppu_fs_ss_write_open);
        ss_add_check(SS_REASON_SECTION, ppu_fs_ss_iso_open);
    } }
    ps3_hle_register_ctx(ps3_compute_nid("cellFsOpen"),     "cellFsOpen",     cellFsOpen);
    /* Register by the literal import NID: LBP imports 0xB1840B53 for
     * cellFsSdataOpen, which ps3_compute_nid("cellFsSdataOpen") does NOT match
     * (the real exported symbol name differs from the friendly name). */
    ps3_hle_register_ctx(0xB1840B53u, "cellFsSdataOpen", cellFsSdataOpen);
    ps3_hle_register_ctx(ps3_compute_nid("cellFsClose"),    "cellFsClose",    cellFsClose);
    ps3_hle_register_ctx(ps3_compute_nid("cellFsRead"),     "cellFsRead",     cellFsRead);
    ps3_hle_register_ctx(ps3_compute_nid("cellFsWrite"),    "cellFsWrite",    cellFsWrite);
    ps3_hle_register_ctx(ps3_compute_nid("cellFsLseek"),    "cellFsLseek",    cellFsLseek);
    ps3_hle_register_ctx(ps3_compute_nid("cellFsFGetBlockSize"), "cellFsFGetBlockSize", cellFsFGetBlockSize);
    ps3_hle_register_ctx(ps3_compute_nid("cellFsGetBlockSize"),  "cellFsGetBlockSize",  cellFsGetBlockSize);
    ps3_hle_register_ctx(ps3_compute_nid("cellFsStat"),     "cellFsStat",     cellFsStat);
    ps3_hle_register_ctx(ps3_compute_nid("cellFsFstat"),    "cellFsFstat",    cellFsFstat);
    ps3_hle_register_ctx(ps3_compute_nid("cellFsOpendir"),  "cellFsOpendir",  cellFsOpendir);
    ps3_hle_register_ctx(ps3_compute_nid("cellFsReaddir"),  "cellFsReaddir",  cellFsReaddir);
    ps3_hle_register_ctx(ps3_compute_nid("cellFsClosedir"), "cellFsClosedir", cellFsClosedir);
    ps3_hle_register_ctx(ps3_compute_nid("cellFsGetDirectoryEntries"), "cellFsGetDirectoryEntries",
                         cellFsGetDirectoryEntries);
    ps3_hle_register_ctx(0xAD218FAFu, "sceNpDrmIsAvailable",  sceNpDrmIsAvailable);
    ps3_hle_register_ctx(0xF042B14Fu, "sceNpDrmIsAvailable2", sceNpDrmIsAvailable2);
    ps3_hle_register_ctx(ps3_compute_nid("cellFsMkdir"),    "cellFsMkdir",    cellFsMkdir);
    ps3_hle_register_ctx(ps3_compute_nid("cellFsRmdir"),    "cellFsRmdir",    cellFsRmdir);
    ps3_hle_register_ctx(ps3_compute_nid("cellFsUnlink"),   "cellFsUnlink",   cellFsUnlink);
    ps3_hle_register_ctx(ps3_compute_nid("cellFsFsync"),    "cellFsFsync",    cellFsFsync);
    ps3_hle_register_ctx(ps3_compute_nid("cellFsAllocateFileAreaWithoutZeroFill"),
                         "cellFsAllocateFileAreaWithoutZeroFill", cellFsAllocateFileAreaWithoutZeroFill);
    /* AIO by literal import NID -- ps3_compute_nid() of the friendly name does
     * not match the exported symbols. */
    ps3_hle_register_ctx(0xDB869F20u, "cellFsAioInit",   cellFsAioInit);
    ps3_hle_register_ctx(0x9F951810u, "cellFsAioFinish", cellFsAioFinish);
    ps3_hle_register_ctx(0xC1C507E7u, "cellFsAioRead",   cellFsAioRead);
    ps3_hle_register_ctx(0x7F13FC8Cu, "cellFsAioCancel", cellFsAioCancel);
}
