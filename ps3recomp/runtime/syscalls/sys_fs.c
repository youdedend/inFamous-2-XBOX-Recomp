/*
 * ps3recomp - Filesystem syscalls (implementation)
 */

#if defined(_WIN32) && defined(PS3RECOMP_UWP)
#  include <winapifamily.h>
#  if !defined(WINAPI_FAMILY) || WINAPI_FAMILY != WINAPI_FAMILY_APP
#    undef WINAPI_FAMILY
#    define WINAPI_FAMILY WINAPI_FAMILY_APP
#  endif
#endif

#include "sys_fs.h"
#include "../../libs/filesystem/edat.h"
#include "../savestate/ss_core.h"   /* save states: no snapshot with a file open for writing */
#include "fsfd_ss.inc"              /* save states: FSFD, the open files of all three fd tables */
#include "../memory/vm.h"
#include <string.h>
#include <stdio.h>
#include <stdlib.h>
#include <errno.h>
#include <sys/types.h>
#include <sys/stat.h>
#include "../platform/if2_host_stat.h"

#if defined(_WIN32) && !defined(PS3RECOMP_UWP)
  #include <direct.h>
  #include <io.h>
  #define stat _stat64
  #define S_ISDIR(m) (((m) & _S_IFDIR) != 0)
  #define S_ISREG(m) (((m) & _S_IFREG) != 0)
#elif defined(PS3RECOMP_UWP)
  #if defined(_WIN32)
    #include "uwp_include/unistd.h"
  #else
    #include <unistd.h>
  #endif
  #include "uwp_vfs_paths.h"
  #include "ps3emu/boot_log.h"
  #include <time.h>
  /* if2_host_stat.h selects the 64-bit UWP result type and installs the
   * function-like path routes.  Stat/fstat calls below use IF2_STAT/IF2_FSTAT
   * explicitly so their result type always matches the adapter. */
#else
  #include <unistd.h>
  #include <dirent.h>
  #include <time.h>     /* nanosleep: the delay in the open-retry loop */
#endif

/* ---------------------------------------------------------------------------
 * Globals
 * -----------------------------------------------------------------------*/
sys_fs_fd_info  g_sys_fs_fds[SYS_FS_FD_MAX];
sys_fs_dir_info g_sys_fs_dirs[SYS_FS_DIR_MAX];
char            g_sys_fs_root[512] = ".";

/* Save states (FSFD, at the end): what a load needs to reopen each slot that
 * the tables above do not keep -- the guest path it was opened with (they
 * keep the host path), whether that open was served from the EDAT cache, and
 * per directory the entries the guest was given (FindFirstFile / readdir keep
 * the cursor in a host object). Valid while the slot is active. */
static char     s_fd_gpath[SYS_FS_FD_MAX][FSFD_PATH_MAX];
static uint8_t  s_fd_edat[SYS_FS_FD_MAX];
static char     s_dir_gpath[SYS_FS_DIR_MAX][FSFD_PATH_MAX];
static uint32_t s_dir_read[SYS_FS_DIR_MAX];

static void write_be32(uint32_t addr, uint32_t val)
{
    uint32_t* p = (uint32_t*)vm_to_host(addr);
#if __BYTE_ORDER__ == __ORDER_LITTLE_ENDIAN__ || defined(_WIN32)
    val = ((val >> 24) & 0xFF) | ((val >> 8) & 0xFF00) |
          ((val <<  8) & 0xFF0000) | ((val << 24) & 0xFF000000u);
#endif
    *p = val;
}

static void write_be64(uint32_t addr, uint64_t val)
{
    uint64_t* p = (uint64_t*)vm_to_host(addr);
#if __BYTE_ORDER__ == __ORDER_LITTLE_ENDIAN__ || defined(_WIN32)
    val = ((val >> 56) & 0xFFULL) |
          ((val >> 40) & 0xFF00ULL) |
          ((val >> 24) & 0xFF0000ULL) |
          ((val >>  8) & 0xFF000000ULL) |
          ((val <<  8) & 0xFF00000000ULL) |
          ((val << 24) & 0xFF0000000000ULL) |
          ((val << 40) & 0xFF000000000000ULL) |
          ((val << 56) & 0xFF00000000000000ULL);
#endif
    *p = val;
}

/* ---------------------------------------------------------------------------
 * Path translation
 *
 * Maps PS3 virtual paths to host filesystem paths:
 *   /dev_hdd0/...  -> <root>/dev_hdd0/...
 *   /dev_bdvd/...  -> <root>/dev_bdvd/...
 *   /dev_flash/... -> <root>/dev_flash/...
 *   /app_home/...  -> <root>/app_home/...
 *   /dev_usb000/.. -> <root>/dev_usb000/...
 *   Others         -> <root>/<path>
 * -----------------------------------------------------------------------*/
static void fs_normalize_sep(char* p) {
#ifdef _WIN32
    for (char* c = p; *c; c++) if (*c == '/') *c = '\\';
#else
    (void)p;
#endif
}

/* Extracted game trees come in two shapes: the disc layout (<root>/PS3_GAME/
 * USRDIR/...) and a flattened one (<root>/USRDIR/...). cellGame hands the title
 * disc-style paths either way -- cellGameContentPermit reports
 * /dev_bdvd/PS3_GAME/USRDIR -- so on a flattened tree every path that came from
 * cellGame misses. flOw opendir'd /dev_bdvd/PS3_GAME/USRDIR, got ENOENT, and
 * read that as "no disc".
 *
 * Additive and last-resort: if the translated path does not exist but dropping
 * a PS3_GAME component yields one that does, use that. When neither exists the
 * original is kept, so failure messages still name the path the guest asked for.
 *
 * All three path translators call this -- sys_fs, cellFs and ppu_fs each do
 * their own translation (see docs), and a guest path can arrive at any of them. */
void ps3_vfs_ps3game_fallback(char* path, size_t cap)
{
    IF2_STAT_T st;
    if (!path || !*path || IF2_STAT(path, &st) == 0)
        return;
    char* p = strstr(path, "/PS3_GAME/");
    if (!p) {
        /* The reverse: sys_fs flattens any "USRDIR/" path to <root>/USRDIR/...,
         * which misses on a disc-layout tree. GH3's Bink movies (ATVI, INTRO --
         * the attract loop) opened as <root>/USRDIR/DATA/MOVIES and failed. */
        char* u = strstr(path, "/USRDIR/");
        if (!u) u = strstr(path, "\\USRDIR\\");
        if (!u) return;
        char alt[1024];
        size_t head = (size_t)(u - path);
        if (head + 10 + strlen(u) >= sizeof alt) return;
        memcpy(alt, path, head);
        snprintf(alt + head, sizeof alt - head, "/PS3_GAME%s", u);
        fs_normalize_sep(alt);
        if (IF2_STAT(alt, &st) == 0) snprintf(path, cap, "%s", alt);
        return;
    }
    char alt[1024];
    size_t head = (size_t)(p - path);
    if (head + 1 >= sizeof alt)
        return;
    memcpy(alt, path, head);
    snprintf(alt + head, sizeof alt - head, "/%s", p + 10);
    if (IF2_STAT(alt, &st) != 0)
        return;
    snprintf(path, cap, "%s", alt);
}

/* 1 if `path` exists, or if the directory that would hold it does (so a create
 * there can succeed). Used to keep /dev_hdd0 on the cellFs layer's tree. */
static int fs_path_or_parent_exists(const char* path)
{
    IF2_STAT_T st;
    if (IF2_STAT(path, &st) == 0)
        return 1;
    char dir[1024];
    snprintf(dir, sizeof dir, "%s", path);
    char* cut = NULL;
    for (char* c = dir; *c; c++)
        if (*c == '/' || *c == '\\') cut = c;
    if (!cut || cut == dir)
        return 0;
    while (cut > dir + 1 && (cut[-1] == '/' || cut[-1] == '\\'))
        cut--;                                /* "USRDIR//ne.bv": stat() rejects "USRDIR\" */
    *cut = '\0';
    return IF2_STAT(dir, &st) == 0 && S_ISDIR(st.st_mode);
}

void sys_fs_translate_path(const char* ps3_path, char* host_path, int host_path_size)
{
#ifdef PS3RECOMP_UWP
    If2UwpVfsRoots roots;
    roots.disc = getenv("PS3_VFS_ROOT");
    roots.hdd0 = getenv("PS3_HDD0_ROOT");
    roots.hdd1 = getenv("PS3_HDD1_ROOT");
    roots.local_state = getenv("IF2_LOCAL_STATE_ROOT");
    roots.flash = getenv("PS3_DEV_FLASH");
    roots.usb = getenv("PS3_USB_ROOT");
    if (!host_path || host_path_size <= 0) return;
    if (if2_uwp_vfs_map(&roots, ps3_path, host_path, (size_t)host_path_size) != 0) {
        host_path[0] = '\0';
        ds_boot_log_c("[vfs] rejected syscall guest path %s", ps3_path ? ps3_path : "<null>");
        return;
    }
    fs_normalize_sep(host_path);
    if (strncmp(ps3_path, "/dev_bdvd", 9) == 0 || strncmp(ps3_path, "/app_home", 9) == 0 ||
        strncmp(ps3_path, "/PS3_GAME", 9) == 0)
        ps3_vfs_ps3game_fallback(host_path, (size_t)host_path_size);
    return;
#else
    /* Lazily adopt PS3_VFS_ROOT if the root is still the default ".", so this
     * sys_fs layer points at the same place as the cellFs layer (ppu_vfs_root). */
    if (g_sys_fs_root[0] == '.' && g_sys_fs_root[1] == '\0') {
        const char* env = getenv("PS3_VFS_ROOT");
        if (env && *env) { strncpy(g_sys_fs_root, env, sizeof(g_sys_fs_root) - 1); g_sys_fs_root[sizeof(g_sys_fs_root)-1] = 0; }
    }

    /* /dev_hdd0 overlays the installed game-update dir (patchN.farc live there
     * for a disc title patched to e.g. v1.30) -- mirror ppu_fs.cpp host_path.
     * PS3_HDD0_ROOT = host dir that /dev_hdd0 maps into (contains game/<title>/). */
    {
        static const char* hdd0_root = NULL; static int hdd0_init = 0;
        if (!hdd0_init) { hdd0_root = getenv("PS3_HDD0_ROOT"); hdd0_init = 1; }
        if (hdd0_root && strncmp(ps3_path, "/dev_hdd0/", 10) == 0) {
            snprintf(host_path, (size_t)host_path_size, "%s/%s", hdd0_root, ps3_path + 10);
            fs_normalize_sep(host_path);
            return;
        }
    }

    /* /dev_flash is FIRMWARE, not game data. ppu_fs.cpp serves it from a real
     * dev_flash tree ($PS3_DEV_FLASH); this layer was missing the same branch, so
     * a firmware path opened through the raw syscall resolved to <root>/... and
     * missed. ps1_netemu loads its PS1 BIOS as /dev_flash/ps1emu/ps1_rom.bin and
     * refuses to boot without it. Keep both halves of the split filesystem agreed. */
    {
        static const char* fw = NULL; static int fw_init = 0;
        if (!fw_init) { fw = getenv("PS3_DEV_FLASH"); fw_init = 1; }
        if (fw && *fw && strncmp(ps3_path, "/dev_flash/", 11) == 0) {
            snprintf(host_path, (size_t)host_path_size, "%s/%s", fw, ps3_path + 11);
            fs_normalize_sep(host_path);
            return;
        }
    }

    /* /dev_hdd0 without PS3_HDD0_ROOT: resolve it exactly as cellFsOpen does
     * (ppu_fs.cpp host_path strips the mount, /dev_hdd0/<rest> -> <root>/<rest>;
     * cellGame creates the game-data dirs in the same tree) whenever the file,
     * or the directory that would hold it, exists there. The "USRDIR/"
     * flattening below sent every hdd0 game-data path to <root>/USRDIR/...
     * instead -- a different directory from the one cellFs reads and writes.
     *
     * inFamous 2 copies 2.5 GB (cache/psarc, movies/tv, ugc templates) into
     * /dev_hdd0/game/BCUS98125_INSTALL/USRDIR through cellFs, then records the
     * install in USRDIR/ne.bv with fopen(), i.e. these raw syscalls. Flattened
     * to <root>/USRDIR/ne.bv (no such directory) that write failed, the next
     * boot found no stamp, and the title reinstalled everything on every boot.
     * A path missing from the cellFs tree keeps the old resolution below.
     *
     * Only with a configured root (PS3_VFS_ROOT): left at ".", this layer's
     * root is the working directory while ppu_vfs_root is derived from the
     * EBOOT, so "<root>/<rest>" would not be the cellFs tree -- cellGame's
     * content_root() refuses "." for the same reason. */
    if (strncmp(ps3_path, "/dev_hdd0/", 10) == 0 && ps3_path[10] &&
        strcmp(g_sys_fs_root, ".") != 0) {
        char cand[1024];
        int n = snprintf(cand, sizeof cand, "%s/%s", g_sys_fs_root, ps3_path + 10);
        fs_normalize_sep(cand);
        if (n > 0 && (size_t)n < sizeof cand && fs_path_or_parent_exists(cand)) {
            snprintf(host_path, (size_t)host_path_size, "%s", cand);
            return;
        }
    }

    /* Strip a known mount prefix so this sys_fs layer resolves to the SAME host
     * tree as the cellFs layer (ppu_fs.cpp host_path). Previously /dev_bdvd/X
     * mapped to <root>/dev_bdvd/X -- a directory that doesn't exist -- so a title
     * that opens disc content through the raw sys_fs path (LBP's Bink videos,
     * e.g. gamedata/videos/localisation_test.bik) failed even though the file is
     * present, stalling the loader waiting on the resource. /app_home/ is the
     * game's install dir (== the USRDIR root); the title also opens it in
     * non-leading spellings ("app_home/...", "e:/app_home/..."). */
    static const char* const mounts[] = {
        "/dev_bdvd/", "/app_home/", "/dev_hdd0/", "/dev_hdd1/",
        "/dev_flash/", "/host_root/", "/dev_usb000/", "/dev_usb/"
    };
    const char* rel = ps3_path;
    /* flОw first: map anything from a "USRDIR/" component onward to <root>/USRDIR/...
     * directly, bypassing the full /dev_hdd0/game/<ID>/USRDIR install tree (which we
     * normally provide via a filesystem junction) -- concurrent opens THROUGH a
     * Windows junction intermittently fail (the nondeterministic Cg shader "could
     * not be read" abort). The real assets live under <root>/USRDIR. flОw's failing
     * paths carry "USRDIR/"; LBP's raw-sys_fs disc paths (/dev_bdvd Bink videos) do
     * not, so they fall through to sagemono's mount-prefix stripping below. */
    const char* usrp = strstr(ps3_path, "USRDIR/");
    if (usrp) {
        /* PS3_USRDIR_BASE: a title installed as a full /dev_hdd0/game/<ID> tree
         * keeps its USRDIR there, not at the vfs root, so the flattening above
         * sends it to a directory that does not exist. ps1_netemu writes its
         * settings with a bare "/USRDIR/CONFIG" and read them back the same way;
         * both missed, and it printed "save config file: /USRDIR/CONFIG" /
         * "failed" on every boot. Opt-in so flattened trees keep the old path. */
        const char* ub = getenv("PS3_USRDIR_BASE");
        if (ub && *ub) {
            snprintf(host_path, (size_t)host_path_size, "%s/%s", ub, usrp);
            fs_normalize_sep(host_path);
            return;
        }
        rel = usrp;                        /* "USRDIR/..." */
    } else {
        /* Otherwise strip a known mount prefix so this sys_fs layer resolves to the
         * SAME host tree as the cellFs layer (ppu_fs.cpp). /dev_bdvd/X previously
         * mapped to <root>/dev_bdvd/X -- a dir that doesn't exist -- stalling titles
         * that open disc content through raw sys_fs. */
        int matched = 0;
        for (size_t i = 0; i < sizeof(mounts) / sizeof(mounts[0]); i++) {
            size_t n = strlen(mounts[i]);
            if (strncmp(ps3_path, mounts[i], n) == 0) { rel = ps3_path + n; matched = 1; break; }
        }
        if (!matched) {
            const char* ah = strstr(ps3_path, "app_home/");
            if (ah) rel = ah + 9;          /* non-leading app_home spelling */
            else if (rel[0] == '/') rel++; /* otherwise just strip leading slash */
        }
    }

    snprintf(host_path, (size_t)host_path_size, "%s/%s", g_sys_fs_root, rel);
    fs_normalize_sep(host_path);
    /* NOTE: do NOT stat() the direct path and fall back to the dev_hdd0 junction
     * on failure. stat() intermittently returns ENOENT for an existing file here
     * (a Windows transient), and the junction fallback made it WORSE -- the flaky
     * stat sent a real open to a path that doesn't exist. The direct <root>/USRDIR
     * layout holds the assets; a genuinely-missing direct path is handled by the
     * caller's open retry + the extracted-dump fallback below. */

    /* Extracted-dump fallback: our test setups often hold a title's data at
     * <root>/extracted/USRDIR/... rather than the full /dev_hdd0/game/<ID>/USRDIR
     * install tree the guest opens. If the primary path doesn't exist but a
     * USRDIR-relative path under <root>/extracted does, use that. Additive: only
     * affects paths unresolved at the primary location. */
    IF2_STAT_T st;
    if (IF2_STAT(host_path, &st) != 0) {
        const char* usr = strstr(ps3_path, "/USRDIR/");
        if (usr) {
            char alt[1024];
            snprintf(alt, sizeof(alt), "%s/extracted/USRDIR/%s", g_sys_fs_root, usr + 8);
            fs_normalize_sep(alt);
            if (IF2_STAT(alt, &st) == 0)
                snprintf(host_path, (size_t)host_path_size, "%s", alt);
        }
    }

    /* Working-directory fallback: a PS3 title runs with its USRDIR as the
     * working directory, so a RELATIVE open resolves there -- not at the vfs
     * root. flOw opens "Data/Resources/first.xml" that way (it prints
     * "Command Line: /dev_bdvd/PS3_GAME/USRDIR/" and "Working Path: /"), and
     * resolving it against the root looked for <root>/Data/... while the file
     * sits at <root>/USRDIR/Data/... . Missing it left the engine without its
     * render config, which is what produced
     *   PCoreGcmRenderInterface::setScreenRenderTargetInternal(): No config
     * and therefore no draw calls at all.
     *
     * Additive and last-resort: only when the primary path does not exist and
     * the guest path is relative, so nothing that already resolves changes. */
    /* Use the STRIPPED path and do not require a relative spelling: the title
     * reports Working Path "/" and opens "/Data/Resources/first.xml", which is
     * absolute but still means "relative to my USRDIR". */
    if (IF2_STAT(host_path, &st) != 0) {
        char alt2[1024];
        snprintf(alt2, sizeof(alt2), "%s/USRDIR/%s", g_sys_fs_root, rel);
        fs_normalize_sep(alt2);
        if (IF2_STAT(alt2, &st) == 0)
            snprintf(host_path, (size_t)host_path_size, "%s", alt2);
    }
    ps3_vfs_ps3game_fallback(host_path, (size_t)host_path_size);
#endif
}

#include "../ppu/ppu_iso.h"

static ppu_iso s_sys_fs_iso;
static int     s_sys_fs_iso_state = 0; /* 0 = untried, 1 = mounted, -1 = unavailable */

static const ppu_iso* sys_fs_iso_get(void)
{
    if (s_sys_fs_iso_state != 0)
        return s_sys_fs_iso_state > 0 ? &s_sys_fs_iso : NULL;
    const char* path = getenv("PS3_ISO_PATH");
    if (!path || !*path) {
        s_sys_fs_iso_state = -1;
        return NULL;
    }
    const char* dkey = getenv("PS3_ISO_DKEY");
    int rc = ppu_iso_open_file(&s_sys_fs_iso, path, (dkey && *dkey) ? dkey : NULL);
    if (rc != 0) {
        fprintf(stderr, "[sys_fs] PS3_ISO_PATH mount failed (rc=%d): %s\n", rc, path);
        ppu_iso_close(&s_sys_fs_iso);
        s_sys_fs_iso_state = -1;
        return NULL;
    }
    fprintf(stderr, "[sys_fs] mounted PS3_ISO_PATH: %s\n", path);
    s_sys_fs_iso_state = 1;
    return &s_sys_fs_iso;
}

static int sys_fs_iso_resolve(const char* ps3_path, const ppu_iso_entry** out_entry)
{
    if (!ps3_path || !out_entry) return 0;
    const char* rel = NULL;
    if (strncmp(ps3_path, "/dev_bdvd/", 10) == 0)      rel = ps3_path + 9;
    else if (strcmp(ps3_path, "/dev_bdvd") == 0)       rel = "/";
    else if (strncmp(ps3_path, "/app_home/", 10) == 0) rel = ps3_path + 9;
    else if (strcmp(ps3_path, "/app_home") == 0)       rel = "/";
    else return 0;

    const ppu_iso* iso = sys_fs_iso_get();
    if (!iso) return 0;
    char norm[512];
    if (!ppu_iso_normalize(rel, norm, sizeof(norm))) return 0;
    const ppu_iso_entry* e = ppu_iso_find(iso, norm);
    if (!e) return 0;
    *out_entry = e;
    return 1;
}

static void fill_cell_stat_iso(uint32_t stat_addr, const ppu_iso_entry* e)
{
    uint32_t mode = CELL_FS_S_IRUSR | CELL_FS_S_IRGRP | CELL_FS_S_IROTH;
    if (e->is_dir) mode |= CELL_FS_S_IFDIR | CELL_FS_S_IXUSR;
    else           mode |= CELL_FS_S_IFREG;
    write_be32(stat_addr + 0x00, mode);
    write_be32(stat_addr + 0x04, 0);
    write_be32(stat_addr + 0x08, 0);
    write_be64(stat_addr + 0x0C, 0);
    write_be64(stat_addr + 0x14, 0);
    write_be64(stat_addr + 0x1C, 0);
    write_be64(stat_addr + 0x24, (uint64_t)e->size);
    write_be64(stat_addr + 0x2C, 4096ULL);
}

extern int cellPad_host_skip_requested(void);

static int sys_fs_path_is_bik(const char* p)
{
    if (!p) return 0;
    size_t n = strlen(p);
    if (n < 4) return 0;
    const char* ext = p + (n - 4);
    return (ext[0] == '.' &&
            (ext[1] == 'b' || ext[1] == 'B') &&
            (ext[2] == 'i' || ext[2] == 'I') &&
            (ext[3] == 'k' || ext[3] == 'K'));
}

/* ---------------------------------------------------------------------------
 * sys_fs_open
 *
 * r3 = path (guest string pointer)
 * r4 = flags
 * r5 = pointer to receive fd (s32*)
 * r6 = mode (permissions, ignored on Windows)
 * r7 = arg (unused)
 * -----------------------------------------------------------------------*/
void (*g_sys_fs_movie_open_hook)(int fd, const char* gpath, const char* hpath) = NULL;
void (*g_sys_fs_movie_close_hook)(int fd) = NULL;

static int sys_fs_movie_skip_match(const char* ps3_path, char* matched, size_t matched_sz)
{
    const char* ms = getenv("MOVIE_SKIP");
    if (!ms || !*ms || !ps3_path) return 0;
    const char* p = ms;
    while (*p) {
        while (*p == ',' || *p == ' ') p++;
        if (!*p) break;
        const char* end = p;
        while (*end && *end != ',') end++;
        size_t len = (size_t)(end - p);
        while (len > 0 && p[len - 1] == ' ') len--;
        if (len > 0 && len < matched_sz) {
            memcpy(matched, p, len);
            matched[len] = '\0';
            if (strstr(ps3_path, matched) != NULL) return 1;
        }
        p = (*end == ',') ? end + 1 : end;
    }
    return 0;
}

int64_t sys_fs_open(ppu_context* ctx)
{
    uint32_t path_addr  = LV2_ARG_PTR(ctx, 0);
    int32_t  flags      = LV2_ARG_S32(ctx, 1);
    uint32_t fd_out     = LV2_ARG_PTR(ctx, 2);
    /* uint32_t mode    = LV2_ARG_U32(ctx, 3); */

    if (path_addr == 0 || fd_out == 0)
        return (int64_t)(int32_t)CELL_EINVAL;

    const char* ps3_path = (const char*)vm_to_host(path_addr);

    /* MOVIE_SKIP=<sub1,sub2,...>: return ENOENT for matching movie paths. */
    {
        char tok[128];
        if (sys_fs_movie_skip_match(ps3_path, tok, sizeof(tok))) {
            fprintf(stderr, "[sys_fs] open '%s' -> ENOENT (MOVIE_SKIP '%s')\n", ps3_path, tok);
            return (int64_t)(int32_t)CELL_ENOENT;
        }
    }

    /* Direct ISO mount (PS3_ISO_PATH) for /dev_bdvd/* and /app_home/* */
    {
        const ppu_iso_entry* iso_e = NULL;
        if (sys_fs_iso_resolve(ps3_path, &iso_e)) {
            if (iso_e->is_dir)
                return (int64_t)(int32_t)CELL_EISDIR;
            int slot = -1;
            for (int i = 0; i < SYS_FS_FD_MAX; i++) {
                if (!g_sys_fs_fds[i].active) { slot = i; break; }
            }
            if (slot < 0)
                return (int64_t)(int32_t)CELL_EMFILE;
            sys_fs_fd_info* f = &g_sys_fs_fds[slot];
            f->active    = 1;
            f->fp        = NULL;
            f->iso_entry = iso_e;
            f->iso_pos   = 0;
            f->flags     = flags;
            f->is_bik    = sys_fs_path_is_bik(ps3_path);
            f->bik_skip  = 0;
            strncpy(f->path, ps3_path, sizeof(f->path) - 1);
            f->path[sizeof(f->path) - 1] = '\0';
            strncpy(s_fd_gpath[slot], ps3_path, FSFD_PATH_MAX - 1);
            s_fd_gpath[slot][FSFD_PATH_MAX - 1] = '\0';
            s_fd_edat[slot] = 0;
            int32_t fd = slot + 3;
            if (g_sys_fs_movie_open_hook) g_sys_fs_movie_open_hook(fd, ps3_path, NULL);
            write_be32(fd_out, (uint32_t)fd);
            return CELL_OK;
        }
    }

    char host_path[1024];
    sys_fs_translate_path(ps3_path, host_path, sizeof(host_path));
    if (!host_path[0]) return (int64_t)(int32_t)CELL_ENOENT;

    { extern char* getenv(const char*); if (getenv("FLOW_TITLEOPEN") && ps3_path && strstr(ps3_path, "Titles")) {
        size_t _l = strlen(ps3_path);
        fprintf(stderr, "[TITLEOPEN] path='%s' (len=%zu, ends_slash=%d) guest_lr=0x%08X\n",
                ps3_path, _l, (_l && ps3_path[_l-1]=='/')?1:0, (uint32_t)ctx->lr); fflush(stderr);
#if SYS_FS_DESKTOP_WIN32
        { char* mb=(char*)GetModuleHandleA(0); void* bt[30]; unsigned short fr=RtlCaptureStackBackTrace(0,30,bt,0);
          char ln[820]; int p=snprintf(ln,sizeof ln,"[TITLEOPEN-bt] rva:");
          for(unsigned short i=0;i<fr;i++) p+=snprintf(ln+p,sizeof(ln)-p," %llX",(unsigned long long)((char*)bt[i]-mb));
          fprintf(stderr,"%s\n",ln); fflush(stderr); }
#endif
    } }
    /* DIAGNOSTIC (FLOW_TITLEFIX): the game builds the title path with an EMPTY filename
     * (a stale-lift string-construction bug) -> opens the dir. Redirect a bare
     * ".../Data/Titles/" open to the language file so we can confirm the render path. */
    { extern char* getenv(const char*); if (getenv("FLOW_TITLEFIX")) {
        size_t hl = strlen(host_path);
        if (hl >= 8 && (strcmp(host_path + hl - 8, "Titles\\") == 0 || strcmp(host_path + hl - 8, "Titles/") == 0
                        || strcmp(host_path + hl - 7, "Titles\\") == 0 || strcmp(host_path + hl - 7, "Titles/") == 0)) {
            if (hl + 20 < sizeof(host_path)) { strcat(host_path, "Titles_English.xml");
                fprintf(stderr, "[TITLEFIX] redirected empty-filename title open -> %s\n", host_path); fflush(stderr); }
        }
    } }

    /* NPDRM: a file that begins "NPD\0" is an EDAT, and on hardware the guest never
     * sees its ciphertext -- sceNpDrmIsAvailable primes the kernel and cellFsOpen
     * returns plaintext. Decrypt once into a cache file and open that instead, so
     * every read/seek/stat path below stays unchanged. (libs/filesystem/edat.c) */
    int edat = 0;
    { char dec_path[1200];
      const char* use = edat_resolve(host_path, dec_path, sizeof dec_path);
      if (use != host_path) { snprintf(host_path, sizeof host_path, "%s", use); edat = 1; } }

    /* Find free fd slot */
    int slot = -1;
    for (int i = 0; i < SYS_FS_FD_MAX; i++) {
        if (!g_sys_fs_fds[i].active) { slot = i; break; }
    }
    if (slot < 0)
        return (int64_t)(int32_t)CELL_ENOMEM;

    /* Determine fopen mode from PS3 flags */
    const char* mode;
    int access = flags & CELL_FS_O_ACCMODE;

    if (flags & CELL_FS_O_CREAT) {
        if (flags & CELL_FS_O_TRUNC) {
            if (access == CELL_FS_O_RDWR)
                mode = "w+b";
            else
                mode = "wb";
        } else if (flags & CELL_FS_O_APPEND) {
            if (access == CELL_FS_O_RDWR)
                mode = "a+b";
            else
                mode = "ab";
        } else {
            /* Create but don't truncate: open for read/write, create if not exist */
            if (access == CELL_FS_O_RDWR)
                mode = "r+b";
            else if (access == CELL_FS_O_WRONLY)
                mode = "r+b";
            else
                mode = "rb";
        }
    } else if (flags & CELL_FS_O_TRUNC) {
        if (access == CELL_FS_O_RDWR)
            mode = "w+b";
        else
            mode = "wb";
    } else if (flags & CELL_FS_O_APPEND) {
        if (access == CELL_FS_O_RDWR)
            mode = "a+b";
        else
            mode = "ab";
    } else {
        if (access == CELL_FS_O_RDWR)
            mode = "r+b";
        else if (access == CELL_FS_O_WRONLY)
            mode = "r+b";
        else
            mode = "rb";
    }

    FILE* fp = fopen(host_path, mode);

    /* Transient open failures: on Windows an existing, correctly-pathed file can
     * intermittently fail to open (AV/indexer holding a share lock, or momentary
     * handle pressure) -- which surfaced as a NONDETERMINISTIC "Cg shader file
     * could not be read" abort. Retry a few times with a brief backoff for a
     * read-only open of a file that exists; deterministic and cheap. */
    /* ...but ONLY when the failure could plausibly be transient. ENOENT is not:
     * the path does not exist and never will within this open. Retrying it cost
     * 3000 x Sleep(1) = tens of seconds of dead wall-clock PER probe, which is
     * what made the Rubber Ducky demo look wedged at "Loading cviewer scene" --
     * libxml2 probes /etc/xml/catalog there, and that file is absent by design.
     * A share-lock/handle-pressure failure (the case this retry exists for)
     * reports EACCES/EBUSY, not ENOENT, so the recovery still works. */
    if (!fp && errno != ENOENT &&
        !(flags & (CELL_FS_O_CREAT | CELL_FS_O_WRONLY | CELL_FS_O_TRUNC))) {
        for (int _r = 0; !fp && _r < 3000; _r++) {
#ifdef _WIN32
            Sleep(1);
#else
            /* The delay is the retry. 3000 iterations is meant to be about
             * three seconds of waiting for a transient share lock or handle
             * pressure to clear; without it the loop spends microseconds
             * calling fopen 3000 times on a condition that has not changed,
             * and the recovery this exists for never happens. */
            { struct timespec _d = { 0, 1000 * 1000 }; nanosleep(&_d, NULL); }
#endif
            fp = fopen(host_path, mode);
        }
        if (fp) fprintf(stderr, "[sys_fs] open recovered after retry: %s\n", host_path);
    }

    /* If CREAT flag set and file doesn't exist, try creating it */
    if (!fp && (flags & CELL_FS_O_CREAT)) {
        fp = fopen(host_path, "w+b");
    }

    /* A DIRECTORY open is not a failure. fopen() cannot open one on Windows,
     * but real cellFsOpen answers CELL_EISDIR and titles branch on it -- flOw
     * opens Data/Titles/ (its localisation XML dir) and a generic ENOENT tells
     * it the content is missing rather than "that is a directory".
     * libs/filesystem/cellFs.c and runtime/ppu/ppu_fs.cpp already answer this
     * correctly; sys_fs is the third filesystem path and never got it. */
    if (!fp) {
        IF2_STAT_T _sd;
        if (IF2_STAT(host_path, &_sd) == 0 && (_sd.st_mode & S_IFMT) == S_IFDIR) {
            fprintf(stderr, "[sys_fs] open -> EISDIR (directory): %s\n", host_path);
            return (int64_t)(int32_t)CELL_EISDIR;
        }
    }

    if (!fp) {
        { IF2_STAT_T _s2; int _ex = (IF2_STAT(host_path,&_s2)==0);
          fprintf(stderr, "[sys_fs] open FAILED: %s (errno=%d %s, exists=%d, size=%lld) guest='%s' flags=0x%X\n",
                  host_path, errno, strerror(errno), _ex, _ex?(long long)_s2.st_size:-1LL,
                  ps3_path, (unsigned)flags); }
        return (int64_t)(int32_t)CELL_ENOENT;
    }

    fprintf(stderr, "[sys_fs] open OK: %s\n", host_path);

    sys_fs_fd_info* f = &g_sys_fs_fds[slot];
    f->active    = 1;
    f->fp        = fp;
    f->iso_entry = NULL;
    f->iso_pos   = 0;
    f->flags     = flags;
    f->is_bik   = sys_fs_path_is_bik(host_path);
    f->bik_skip = 0;
    strncpy(f->path, host_path, sizeof(f->path) - 1);
    f->path[sizeof(f->path) - 1] = '\0';
    strncpy(s_fd_gpath[slot], ps3_path, FSFD_PATH_MAX - 1);   /* zero-filled: no tail of an older path */
    s_fd_gpath[slot][FSFD_PATH_MAX - 1] = '\0';
    s_fd_edat[slot] = (uint8_t)edat;

    /* FD is slot + 3 (reserve 0=stdin, 1=stdout, 2=stderr) */
    int32_t fd = slot + 3;
    if (g_sys_fs_movie_open_hook) g_sys_fs_movie_open_hook(fd, ps3_path, host_path);
    write_be32(fd_out, (uint32_t)fd);

    return CELL_OK;
}

/* ---------------------------------------------------------------------------
 * sys_fs_read
 *
 * r3 = fd
 * r4 = buffer (guest pointer)
 * r5 = size
 * r6 = pointer to receive bytes read (u64*)
 * -----------------------------------------------------------------------*/
int64_t sys_fs_read(ppu_context* ctx)
{
    int32_t  fd         = LV2_ARG_S32(ctx, 0);
    uint32_t buf_addr   = LV2_ARG_PTR(ctx, 1);
    uint64_t size       = LV2_ARG_U64(ctx, 2);
    uint32_t nread_addr = LV2_ARG_PTR(ctx, 3);

    int slot = fd - 3;
    if (slot < 0 || slot >= SYS_FS_FD_MAX)
        return (int64_t)(int32_t)CELL_EBADF;

    sys_fs_fd_info* f = &g_sys_fs_fds[slot];
    if (!f->active || (!f->fp && !f->iso_entry))
        return (int64_t)(int32_t)CELL_EBADF;

    /* Instant cutscene / Bink skip: when a .bik fd is active and port 0
     * requests a skip (L1+R1+START or hold START >= 500ms), return 0 bytes
     * (clean EOF) so Bink terminates playback and exits its threads cleanly. */
    if (f->is_bik) {
        if (!f->bik_skip && cellPad_host_skip_requested()) {
            f->bik_skip = 1;
            fprintf(stderr, "[bink-skip] triggered on fd=%d (%s) -> returning EOF\n",
                    fd, f->path);
            fflush(stderr);
        }
        if (f->bik_skip) {
            if (nread_addr != 0)
                write_be64(nread_addr, 0);
            return CELL_OK;
        }
    }

    if (f->iso_entry) {
        void* buf = vm_to_host(buf_addr);
        if (size) vm_commit(buf_addr, (uint32_t)size);
        int64_t got = size ? ppu_iso_read(&s_sys_fs_iso, (const ppu_iso_entry*)f->iso_entry,
                                          f->iso_pos, buf, (size_t)size) : 0;
        if (got < 0) return (int64_t)(int32_t)CELL_EIO;
        f->iso_pos += (uint64_t)got;
        if (nread_addr != 0)
            write_be64(nread_addr, (uint64_t)got);
        return CELL_OK;
    }

    void* buf = vm_to_host(buf_addr);
    const int64_t pos_before = if2_host_tell64(f->fp);
    /* The VM commits pages on first user-mode touch; a read the CRT hands to
     * the kernel (anything past its 4 KB buffer) into a still-reserved page
     * fails instead, and fread comes back short. GH3's Bink reader saw that
     * as a read error on every movie and never decoded a frame -- solid green
     * video. ppu_fs.cpp fs_prefault is the same fix for cellFs. */
    if (size) vm_commit(buf_addr, (uint32_t)size);
    size_t nread = fread(buf, 1, (size_t)size, f->fp);

    /* PS3_FSTRACE=<n>: every nth read, the fd and the file offset it came from.
     *
     * The PS1 title under test streams its intro movie off the disc image and
     * never stops -- 560 s undriven and the blit counter is still climbing. If
     * the offsets here keep advancing, the stream is progressing and the movie
     * genuinely has not reached its end; if they repeat, the disc read is stuck
     * and the movie is looping over the same sectors forever. Those need
     * opposite fixes and nothing else distinguishes them. */
    { static int s_ft = -1;
      if (s_ft < 0) { const char* e = getenv("PS3_FSTRACE");
                      s_ft = e ? (atoi(e) > 0 ? atoi(e) : 200) : 0; }
      if (s_ft) { static unsigned long fn;
          if ((++fn % (unsigned long)s_ft) == 0)
              fprintf(stderr, "[fs] n=%lu fd=%d off=%lld size=%llu -> %llu\n",
                      fn, fd, (long long)pos_before, (unsigned long long)size,
                      (unsigned long long)nread); } }

    if (nread_addr != 0) {
        write_be64(nread_addr, (uint64_t)nread);
    }

    /* FLOW_FSDBG: the lv2 path is what PhyreEngine titles actually use (they do
     * not go through the cellFs HLE), so PS3_FSLOG in ppu_fs.cpp never fires. */
    { extern char* getenv(const char*);
      if (getenv("FLOW_FSDBG")) {
        const unsigned char* b = (const unsigned char*)buf;
        fprintf(stderr, "[FSDBG] read fd=%d '%s' pos=%lld want=%llu got=%zu"
                        " head=%02X%02X%02X%02X lr=0x%08X\n",
                fd, f->path, (long long)pos_before, (unsigned long long)size, nread,
                nread > 0 ? b[0] : 0, nread > 1 ? b[1] : 0,
                nread > 2 ? b[2] : 0, nread > 3 ? b[3] : 0,
                (uint32_t)ctx->lr);
      } }

    return CELL_OK;
}

/* ---------------------------------------------------------------------------
 * sys_fs_write
 *
 * r3 = fd
 * r4 = buffer (guest pointer)
 * r5 = size
 * r6 = pointer to receive bytes written (u64*)
 * -----------------------------------------------------------------------*/
int64_t sys_fs_write(ppu_context* ctx)
{
    int32_t  fd           = LV2_ARG_S32(ctx, 0);
    uint32_t buf_addr     = LV2_ARG_PTR(ctx, 1);
    uint64_t size         = LV2_ARG_U64(ctx, 2);
    uint32_t nwritten_addr = LV2_ARG_PTR(ctx, 3);

    int slot = fd - 3;
    if (slot < 0 || slot >= SYS_FS_FD_MAX) {
        /* Invalid fd — pretend write succeeded (CRT stdio uses corrupted fds) */
        if (nwritten_addr != 0)
            write_be64(nwritten_addr, size);
        return CELL_OK;
    }

    sys_fs_fd_info* f = &g_sys_fs_fds[slot];
    if (!f->active || !f->fp) {
        if (nwritten_addr != 0)
            write_be64(nwritten_addr, size);
        return CELL_OK;
    }

    const void* buf = vm_to_host(buf_addr);
    size_t nwritten = fwrite(buf, 1, (size_t)size, f->fp);
    fflush(f->fp);

    if (nwritten_addr != 0) {
        write_be64(nwritten_addr, (uint64_t)nwritten);
    }

    return CELL_OK;
}

/* ---------------------------------------------------------------------------
 * sys_fs_close
 *
 * r3 = fd
 * -----------------------------------------------------------------------*/
int64_t sys_fs_close(ppu_context* ctx)
{
    int32_t fd = LV2_ARG_S32(ctx, 0);

    int slot = fd - 3;
    if (slot < 0 || slot >= SYS_FS_FD_MAX)
        return (int64_t)(int32_t)CELL_EBADF;

    sys_fs_fd_info* f = &g_sys_fs_fds[slot];
    if (!f->active)
        return (int64_t)(int32_t)CELL_EBADF;

    if (g_sys_fs_movie_close_hook) g_sys_fs_movie_close_hook(fd);
    if (f->fp) {
        fclose(f->fp);
        f->fp = NULL;
    }
    f->iso_entry = NULL;
    f->iso_pos   = 0;
    f->active    = 0;

    return CELL_OK;
}

/* ---------------------------------------------------------------------------
 * sys_fs_lseek
 *
 * r3 = fd
 * r4 = offset (s64)
 * r5 = whence
 * r6 = pointer to receive new position (u64*)
 * -----------------------------------------------------------------------*/
int64_t sys_fs_lseek(ppu_context* ctx)
{
    int32_t  fd        = LV2_ARG_S32(ctx, 0);
    int64_t  offset    = LV2_ARG_S64(ctx, 1);
    int32_t  whence    = LV2_ARG_S32(ctx, 2);
    uint32_t pos_addr  = LV2_ARG_PTR(ctx, 3);

    int slot = fd - 3;
    if (slot < 0 || slot >= SYS_FS_FD_MAX) {
        /* Invalid fd — return position 0 instead of EBADF.
         * The CRT may call lseek on uninitialized FILE structures. */
        if (pos_addr)
            write_be64(pos_addr, 0);
        return 0;
    }

    sys_fs_fd_info* f = &g_sys_fs_fds[slot];
    if (!f->active || (!f->fp && !f->iso_entry)) {
        if (pos_addr)
            write_be64(pos_addr, 0);
        return 0;
    }

    if (f->iso_entry) {
        const ppu_iso_entry* e = (const ppu_iso_entry*)f->iso_entry;
        int64_t base = 0;
        switch (whence) {
            case CELL_FS_SEEK_SET: base = 0; break;
            case CELL_FS_SEEK_CUR: base = (int64_t)f->iso_pos; break;
            case CELL_FS_SEEK_END: base = (int64_t)e->size; break;
            default: return (int64_t)(int32_t)CELL_EINVAL;
        }
        int64_t next = base + offset;
        if (next < 0) return (int64_t)(int32_t)CELL_EINVAL;
        f->iso_pos = (uint64_t)next;
        if (pos_addr != 0)
            write_be64(pos_addr, f->iso_pos);
        return CELL_OK;
    }

    int origin;
    switch (whence) {
        case CELL_FS_SEEK_SET: origin = SEEK_SET; break;
        case CELL_FS_SEEK_CUR: origin = SEEK_CUR; break;
        case CELL_FS_SEEK_END: origin = SEEK_END; break;
        default: return (int64_t)(int32_t)CELL_EINVAL;
    }

    if (if2_host_seek64(f->fp, offset, origin) != 0)
        return (int64_t)(int32_t)CELL_EIO;
    const int64_t pos = if2_host_tell64(f->fp);
    if (pos < 0)
        return (int64_t)(int32_t)CELL_EIO;

    if (pos_addr != 0) {
        write_be64(pos_addr, (uint64_t)pos);
    }

    return CELL_OK;
}

/* ---------------------------------------------------------------------------
 * Helper: fill CellFsStat from host stat
 * -----------------------------------------------------------------------*/
static void fill_cell_stat(uint32_t stat_addr, IF2_STAT_T* st)
{
    uint32_t mode = CELL_FS_S_IRUSR | CELL_FS_S_IRGRP | CELL_FS_S_IROTH;
    if (S_ISDIR(st->st_mode)) {
        mode |= CELL_FS_S_IFDIR | CELL_FS_S_IXUSR;
    } else {
        mode |= CELL_FS_S_IFREG;
    }
#if !defined(_WIN32) || defined(PS3RECOMP_UWP)
    if (st->st_mode & S_IWUSR) mode |= CELL_FS_S_IWUSR;
    if (st->st_mode & S_IXUSR) mode |= CELL_FS_S_IXUSR;
#else
    mode |= CELL_FS_S_IWUSR; /* assume writable on Windows */
#endif

    /* CellFsStat is 0x34 (52) bytes, 4-byte aligned: the s64/u64 members are
     * be_t<...,4> so there is NO pad after gid (RPCS3: CHECK_SIZE_ALIGN(...,52,4)).
     * mode@0 uid@4 gid@8 atime@0x0C mtime@0x14 ctime@0x1C size@0x24 blksize@0x2C.
     * The old 8-byte-aligned 0x38 layout overran the struct by 4 bytes and, for
     * a stat embedded inside a larger object, clobbered the field after it. */
    write_be32(stat_addr + 0x00, mode);
    write_be32(stat_addr + 0x04, 0);  /* uid */
    write_be32(stat_addr + 0x08, 0);  /* gid */
    write_be64(stat_addr + 0x0C, (uint64_t)st->st_atime);
    write_be64(stat_addr + 0x14, (uint64_t)st->st_mtime);
    write_be64(stat_addr + 0x1C, (uint64_t)st->st_ctime);
    write_be64(stat_addr + 0x24, (uint64_t)st->st_size);
    write_be64(stat_addr + 0x2C, 4096ULL);  /* blksize */
}

/* ---------------------------------------------------------------------------
 * sys_fs_stat
 *
 * r3 = path (guest pointer)
 * r4 = pointer to CellFsStat
 * -----------------------------------------------------------------------*/
int64_t sys_fs_stat(ppu_context* ctx)
{
    uint32_t path_addr = LV2_ARG_PTR(ctx, 0);
    uint32_t stat_addr = LV2_ARG_PTR(ctx, 1);

    if (path_addr == 0 || stat_addr == 0)
        return (int64_t)(int32_t)CELL_EINVAL;

    const char* ps3_path = (const char*)vm_to_host(path_addr);
    {
        const ppu_iso_entry* iso_e = NULL;
        if (sys_fs_iso_resolve(ps3_path, &iso_e)) {
            fill_cell_stat_iso(stat_addr, iso_e);
            return CELL_OK;
        }
    }
    char host_path[1024];
    sys_fs_translate_path(ps3_path, host_path, sizeof(host_path));
    if (!host_path[0]) return (int64_t)(int32_t)CELL_ENOENT;

    IF2_STAT_T st;
#if SYS_FS_DESKTOP_WIN32
    if (_stat64(host_path, (struct _stat64*)&st) != 0)
#else
    if (IF2_STAT(host_path, &st) != 0)
#endif
    {
        return (int64_t)(int32_t)CELL_ENOENT;
    }

    fill_cell_stat(stat_addr, &st);
    return CELL_OK;
}

/* ---------------------------------------------------------------------------
 * sys_fs_fstat
 *
 * r3 = fd
 * r4 = pointer to CellFsStat
 * -----------------------------------------------------------------------*/
int64_t sys_fs_fstat(ppu_context* ctx)
{
    int32_t  fd        = LV2_ARG_S32(ctx, 0);
    uint32_t stat_addr = LV2_ARG_PTR(ctx, 1);

    int slot = fd - 3;
    if (slot < 0 || slot >= SYS_FS_FD_MAX)
        return (int64_t)(int32_t)CELL_EBADF;

    sys_fs_fd_info* f = &g_sys_fs_fds[slot];
    if (!f->active || (!f->fp && !f->iso_entry))
        return (int64_t)(int32_t)CELL_EBADF;

    if (f->iso_entry) {
        fill_cell_stat_iso(stat_addr, (const ppu_iso_entry*)f->iso_entry);
        return CELL_OK;
    }

    IF2_STAT_T st;
#if SYS_FS_DESKTOP_WIN32
    int fno = _fileno(f->fp);
    if (_fstat64(fno, (struct _stat64*)&st) != 0)
#else
    int fno = fileno(f->fp);
    if (IF2_FSTAT(fno, &st) != 0)
#endif
    {
        return (int64_t)(int32_t)CELL_EBADF;
    }

    fill_cell_stat(stat_addr, &st);
    return CELL_OK;
}

/* ---------------------------------------------------------------------------
 * sys_fs_opendir
 *
 * r3 = path (guest pointer)
 * r4 = pointer to receive dir fd (s32*)
 * -----------------------------------------------------------------------*/
int64_t sys_fs_opendir(ppu_context* ctx)
{
    uint32_t path_addr = LV2_ARG_PTR(ctx, 0);
    uint32_t fd_out    = LV2_ARG_PTR(ctx, 1);

    if (path_addr == 0 || fd_out == 0)
        return (int64_t)(int32_t)CELL_EINVAL;

    const char* ps3_path = (const char*)vm_to_host(path_addr);
    char host_path[1024];
    sys_fs_translate_path(ps3_path, host_path, sizeof(host_path));
    if (!host_path[0]) return (int64_t)(int32_t)CELL_ENOENT;

    int slot = -1;
    for (int i = 0; i < SYS_FS_DIR_MAX; i++) {
        if (!g_sys_fs_dirs[i].active) { slot = i; break; }
    }
    if (slot < 0)
        return (int64_t)(int32_t)CELL_ENOMEM;

    sys_fs_dir_info* d = &g_sys_fs_dirs[slot];
    memset(d, 0, sizeof(*d));

#if SYS_FS_DESKTOP_WIN32
    char search_path[1024];
    snprintf(search_path, sizeof(search_path), "%s\\*", host_path);
    d->find_handle = FindFirstFileA(search_path, &d->find_data);
    if (d->find_handle == INVALID_HANDLE_VALUE)
        return (int64_t)(int32_t)CELL_ENOENT;
    d->first_read = 1;
#else
    d->dp = opendir(host_path);
    if (!d->dp)
        return (int64_t)(int32_t)CELL_ENOENT;
#endif

    d->active = 1;
    strncpy(d->path, host_path, sizeof(d->path) - 1);
    strncpy(s_dir_gpath[slot], ps3_path, FSFD_PATH_MAX - 1);
    s_dir_gpath[slot][FSFD_PATH_MAX - 1] = '\0';
    s_dir_read[slot] = 0;

    int32_t dir_fd = slot + 1;
    write_be32(fd_out, (uint32_t)dir_fd);

    return CELL_OK;
}

/* ---------------------------------------------------------------------------
 * sys_fs_readdir
 *
 * r3 = dir_fd
 * r4 = pointer to CellFsDirent (guest memory)
 *      struct { u8 d_type; u8 d_namlen; char d_name[256]; }
 * r5 = pointer to receive bytes read (u64*), 0 = end
 * -----------------------------------------------------------------------*/
int64_t sys_fs_readdir(ppu_context* ctx)
{
    int32_t  dir_fd     = LV2_ARG_S32(ctx, 0);
    uint32_t dirent_addr = LV2_ARG_PTR(ctx, 1);
    uint32_t nread_addr  = LV2_ARG_PTR(ctx, 2);

    if (dir_fd <= 0 || dir_fd > SYS_FS_DIR_MAX)
        return (int64_t)(int32_t)CELL_EBADF;

    sys_fs_dir_info* d = &g_sys_fs_dirs[dir_fd - 1];
    if (!d->active)
        return (int64_t)(int32_t)CELL_EBADF;

    const char* name = NULL;
    int is_dir = 0;

#if SYS_FS_DESKTOP_WIN32
    if (d->first_read) {
        d->first_read = 0;
        name = d->find_data.cFileName;
        is_dir = (d->find_data.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) ? 1 : 0;
    } else {
        if (!FindNextFileA(d->find_handle, &d->find_data)) {
            /* End of directory */
            if (nread_addr != 0) write_be64(nread_addr, 0);
            return CELL_OK;
        }
        name = d->find_data.cFileName;
        is_dir = (d->find_data.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) ? 1 : 0;
    }
#else
    struct dirent* entry = readdir(d->dp);
    if (!entry) {
        if (nread_addr != 0) write_be64(nread_addr, 0);
        return CELL_OK;
    }
    name = entry->d_name;
    is_dir = (entry->d_type == DT_DIR) ? 1 : 0;
#endif

    if (dirent_addr != 0 && name != NULL) {
        uint8_t* out = (uint8_t*)vm_to_host(dirent_addr);
        uint8_t namlen = (uint8_t)strlen(name);
        if (namlen > 255) namlen = 255;

        out[0] = is_dir ? 1 : 2;  /* d_type: 1=dir, 2=regular */
        out[1] = namlen;
        memcpy(out + 2, name, namlen);
        out[2 + namlen] = '\0';
    }
    s_dir_read[dir_fd - 1]++;   /* FSFD: a load skips this many entries */

    if (nread_addr != 0) {
        /* Non-zero means success */
        write_be64(nread_addr, (uint64_t)(name ? strlen(name) + 2 : 0));
    }

    return CELL_OK;
}

/* ---------------------------------------------------------------------------
 * sys_fs_closedir
 *
 * r3 = dir_fd
 * -----------------------------------------------------------------------*/
int64_t sys_fs_closedir(ppu_context* ctx)
{
    int32_t dir_fd = LV2_ARG_S32(ctx, 0);

    if (dir_fd <= 0 || dir_fd > SYS_FS_DIR_MAX)
        return (int64_t)(int32_t)CELL_EBADF;

    sys_fs_dir_info* d = &g_sys_fs_dirs[dir_fd - 1];
    if (!d->active)
        return (int64_t)(int32_t)CELL_EBADF;

#if SYS_FS_DESKTOP_WIN32
    if (d->find_handle != INVALID_HANDLE_VALUE)
        FindClose(d->find_handle);
#else
    if (d->dp) closedir(d->dp);
#endif

    d->active = 0;
    return CELL_OK;
}

/* ---------------------------------------------------------------------------
 * sys_fs_mkdir
 *
 * r3 = path (guest pointer)
 * r4 = mode
 * -----------------------------------------------------------------------*/
int64_t sys_fs_mkdir(ppu_context* ctx)
{
    uint32_t path_addr = LV2_ARG_PTR(ctx, 0);
    /* uint32_t mode   = LV2_ARG_U32(ctx, 1); */

    if (path_addr == 0)
        return (int64_t)(int32_t)CELL_EINVAL;

    const char* ps3_path = (const char*)vm_to_host(path_addr);
    char host_path[1024];
    sys_fs_translate_path(ps3_path, host_path, sizeof(host_path));
    if (!host_path[0]) return (int64_t)(int32_t)CELL_ENOENT;

#if SYS_FS_DESKTOP_WIN32
    int rc = _mkdir(host_path);
#else
    int rc = mkdir(host_path, 0755);
#endif

    if (rc != 0) {
        /* Check if it already exists */
        IF2_STAT_T st;
#if SYS_FS_DESKTOP_WIN32
        if (_stat64(host_path, (struct _stat64*)&st) == 0 && S_ISDIR(st.st_mode))
#else
        if (IF2_STAT(host_path, &st) == 0 && S_ISDIR(st.st_mode))
#endif
            return (int64_t)(int32_t)CELL_EEXIST;
        return (int64_t)(int32_t)CELL_ENOENT;
    }

    return CELL_OK;
}

/* ---------------------------------------------------------------------------
 * sys_fs_rename
 *
 * r3 = old path (guest pointer)
 * r4 = new path (guest pointer)
 * -----------------------------------------------------------------------*/
int64_t sys_fs_rename(ppu_context* ctx)
{
    uint32_t old_addr = LV2_ARG_PTR(ctx, 0);
    uint32_t new_addr = LV2_ARG_PTR(ctx, 1);

    if (old_addr == 0 || new_addr == 0)
        return (int64_t)(int32_t)CELL_EINVAL;

    const char* old_ps3 = (const char*)vm_to_host(old_addr);
    const char* new_ps3 = (const char*)vm_to_host(new_addr);

    char old_host[1024], new_host[1024];
    sys_fs_translate_path(old_ps3, old_host, sizeof(old_host));
    sys_fs_translate_path(new_ps3, new_host, sizeof(new_host));
    if (!old_host[0] || !new_host[0]) return (int64_t)(int32_t)CELL_ENOENT;

    if (rename(old_host, new_host) != 0)
        return (int64_t)(int32_t)CELL_ENOENT;

    return CELL_OK;
}

/* ---------------------------------------------------------------------------
 * sys_fs_unlink
 *
 * r3 = path (guest pointer)
 * -----------------------------------------------------------------------*/
int64_t sys_fs_unlink(ppu_context* ctx)
{
    uint32_t path_addr = LV2_ARG_PTR(ctx, 0);

    if (path_addr == 0)
        return (int64_t)(int32_t)CELL_EINVAL;

    const char* ps3_path = (const char*)vm_to_host(path_addr);
    char host_path[1024];
    sys_fs_translate_path(ps3_path, host_path, sizeof(host_path));
    if (!host_path[0]) return (int64_t)(int32_t)CELL_ENOENT;

#if SYS_FS_DESKTOP_WIN32
    if (_unlink(host_path) != 0)
#else
    if (unlink(host_path) != 0)
#endif
        return (int64_t)(int32_t)CELL_ENOENT;

    return CELL_OK;
}

/* ---------------------------------------------------------------------------
 * sys_fs_rmdir
 *
 * r3 = path (guest pointer)
 * -----------------------------------------------------------------------*/
int64_t sys_fs_rmdir(ppu_context* ctx)
{
    uint32_t path_addr = LV2_ARG_PTR(ctx, 0);

    if (path_addr == 0)
        return (int64_t)(int32_t)CELL_EINVAL;

    const char* ps3_path = (const char*)vm_to_host(path_addr);
    char host_path[1024];
    sys_fs_translate_path(ps3_path, host_path, sizeof(host_path));
    if (!host_path[0]) return (int64_t)(int32_t)CELL_ENOENT;

#if SYS_FS_DESKTOP_WIN32
    if (_rmdir(host_path) != 0)
#else
    if (rmdir(host_path) != 0)
#endif
        return (int64_t)(int32_t)CELL_ENOENT;

    return CELL_OK;
}

/* ---------------------------------------------------------------------------
 * sys_fs_ftruncate
 *
 * r3 = fd
 * r4 = size
 * -----------------------------------------------------------------------*/
int64_t sys_fs_ftruncate(ppu_context* ctx)
{
    int32_t  fd   = LV2_ARG_S32(ctx, 0);
    uint64_t size = LV2_ARG_U64(ctx, 1);

    int slot = fd - 3;
    if (slot < 0 || slot >= SYS_FS_FD_MAX)
        return (int64_t)(int32_t)CELL_EBADF;

    sys_fs_fd_info* f = &g_sys_fs_fds[slot];
    if (!f->active || !f->fp)
        return (int64_t)(int32_t)CELL_EBADF;

    fflush(f->fp);

#if defined(PS3RECOMP_UWP)
    int fno = fileno(f->fp);
    if (size > (uint64_t)INT64_MAX || uwp_ftruncate(fno, (int64_t)size) != 0)
        return (int64_t)(int32_t)CELL_EINVAL;
#elif SYS_FS_DESKTOP_WIN32
    int fno = _fileno(f->fp);
    if (size > (uint64_t)INT64_MAX || _chsize_s(fno, (long long)size) != 0)
        return (int64_t)(int32_t)CELL_EINVAL;
#else
    int fno = fileno(f->fp);
    if (if2_host_ftruncate64(fno, size) != 0)
        return (int64_t)(int32_t)CELL_EINVAL;
#endif

    return CELL_OK;
}

/* ---------------------------------------------------------------------------
 * Registration
 * -----------------------------------------------------------------------*/
/* Save states (runtime/savestate/ss_core.h, M4a): no snapshot while a file is
 * open for writing (the first-boot install writes through these syscalls):
 * its contents would not match the snapshot of its writer. Read by the
 * coordinator with every guest thread parked. */
static int sys_fs_ss_write_open(char* what, unsigned n)
{
    for (int i = 0; i < SYS_FS_FD_MAX; i++) {
        const sys_fs_fd_info* f = &g_sys_fs_fds[i];
        if (f->active && f->fp && (f->flags & CELL_FS_O_ACCMODE) != CELL_FS_O_RDONLY) {
            snprintf(what, n, "%s", f->path);
            return 1;
        }
    }
    return 0;
}

void sys_fs_init(lv2_syscall_table* tbl)
{
    memset(g_sys_fs_fds,  0, sizeof(g_sys_fs_fds));
    memset(g_sys_fs_dirs, 0, sizeof(g_sys_fs_dirs));
    { static int added; if (!added) { added = 1; ss_add_check(SS_REASON_FILE_WRITE, sys_fs_ss_write_open); } }

    lv2_syscall_register(tbl, SYS_FS_OPEN,      sys_fs_open);
    lv2_syscall_register(tbl, SYS_FS_READ,       sys_fs_read);
    lv2_syscall_register(tbl, SYS_FS_WRITE,      sys_fs_write);
    lv2_syscall_register(tbl, SYS_FS_CLOSE,      sys_fs_close);
    lv2_syscall_register(tbl, SYS_FS_OPENDIR,    sys_fs_opendir);
    lv2_syscall_register(tbl, SYS_FS_READDIR,    sys_fs_readdir);
    lv2_syscall_register(tbl, SYS_FS_CLOSEDIR,   sys_fs_closedir);
    lv2_syscall_register(tbl, SYS_FS_STAT,       sys_fs_stat);
    lv2_syscall_register(tbl, SYS_FS_FSTAT,      sys_fs_fstat);
    lv2_syscall_register(tbl, SYS_FS_MKDIR,      sys_fs_mkdir);
    lv2_syscall_register(tbl, SYS_FS_RENAME,     sys_fs_rename);
    lv2_syscall_register(tbl, SYS_FS_RMDIR,      sys_fs_rmdir);
    lv2_syscall_register(tbl, SYS_FS_UNLINK,     sys_fs_unlink);
    lv2_syscall_register(tbl, SYS_FS_LSEEK,      sys_fs_lseek);
    lv2_syscall_register(tbl, SYS_FS_FTRUNCATE,  sys_fs_ftruncate);
}

/* ---------------------------------------------------------------------------
 * Save states: FSFD (fsfd_ss.inc) -- the open files and directories of all
 * three fd tables: this one, and the two cellFs layers that add their parts
 * (ppu_fs.cpp at ppu_fs_register, cellFs.c at static init).
 *
 * check(), everything parked (engine design 4.2): no file open for writing
 * -- its contents would not match the snapshot of its writer; the tables'
 * ss_add_check functions apply the same rule before every stop and to a
 * load, this is the last word at the stop -- and every open file
 * representable: a guest path to reopen it by and a position that reads.
 *
 * capture(): two RECS arrays, "files" and "dirs", keyed table << 16 | fd,
 * then each part's own statics (FIELDS, named by the part's list). The
 * position, size and last write come from the open stream: no allocation,
 * no stream lock (_ftelli64_nolock). The per-handle lowio lock the seek
 * inside it takes is free, as the stream is: a guest thread parks only at a
 * call's entry or in a kernel wait, never inside a stdio call on one of
 * these streams, and no host thread uses them.
 *
 * A LOAD (M4c, at the end): check_image() before the stop -- every record
 * resolved again by its table's own translator (and the EDAT step) and
 * found unchanged: the file's size and last write, the directory at least
 * `consumed` entries long --; teardown() closes everything all three tables
 * hold; restore() reopens every record read-only at the same fd of the same
 * table, sought to pos (sdata 2 decrypted again into a new tmpfile), every
 * directory with `consumed` entries skipped, and reads the parts' FIELDS
 * back. host_path is the one host-only field (SS_FF_HOST): a load opens
 * what the guest path resolves to now.
 * -----------------------------------------------------------------------*/
#define FSFD_PART_MAX 4

typedef struct fsfd_file_rec {
    uint32_t table, fd;             /* FSFD_T_*, the fd the guest holds */
    uint32_t flags;                 /* the guest's open flags, as passed */
    uint32_t sdata, edat;           /* FSFD_SD_*; 1 = served from the EDAT cache */
    uint64_t pos;                   /* the next read's offset */
    uint64_t size, mtime;           /* of what is open (mtime: unix s, 0 for a tmpfile): the same file? */
    char     path[FSFD_PATH_MAX];   /* the guest path: a load resolves it again */
    char     host_path[FSFD_PATH_MAX];
} fsfd_file_rec;
static const ss_field k_fsfd_file_fields[] = {
    SS_MEMBER(fsfd_file_rec, table), SS_MEMBER(fsfd_file_rec, fd), SS_MEMBER(fsfd_file_rec, flags),
    SS_MEMBER(fsfd_file_rec, sdata), SS_MEMBER(fsfd_file_rec, edat), SS_MEMBER(fsfd_file_rec, pos),
    SS_MEMBER(fsfd_file_rec, size), SS_MEMBER(fsfd_file_rec, mtime), SS_MEMBER(fsfd_file_rec, path),
    SS_MEMBER_F(fsfd_file_rec, host_path, SS_FF_HOST),   /* a load opens what path resolves to now */
};
static const ss_list k_fsfd_file_list = SS_LIST("files", k_fsfd_file_fields);

typedef struct fsfd_dir_rec {
    uint32_t table, fd;
    uint32_t consumed;              /* entries the guest was given: a load skips as many */
    char     path[FSFD_PATH_MAX];
    char     host_path[FSFD_PATH_MAX];
} fsfd_dir_rec;
static const ss_field k_fsfd_dir_fields[] = {
    SS_MEMBER(fsfd_dir_rec, table), SS_MEMBER(fsfd_dir_rec, fd), SS_MEMBER(fsfd_dir_rec, consumed),
    SS_MEMBER(fsfd_dir_rec, path), SS_MEMBER_F(fsfd_dir_rec, host_path, SS_FF_HOST),
};
static const ss_list k_fsfd_dir_list = SS_LIST("dirs", k_fsfd_dir_fields);

/* This table's part: files are slots [0, SYS_FS_FD_MAX), directories follow. */
static int sys_fs_ss_slot(int i, fsfd_ent* e)
{
    if (i < SYS_FS_FD_MAX) {
        const sys_fs_fd_info* f = &g_sys_fs_fds[i];
        if (!f->active || !f->fp) return 0;
        e->fd = i + 3;                              /* FD is slot + 3 (sys_fs_open) */
        e->wr = (f->flags & CELL_FS_O_ACCMODE) != CELL_FS_O_RDONLY;
        e->flags = (uint32_t)f->flags;
        e->edat = s_fd_edat[i];
        e->fp = f->fp;
        e->path = s_fd_gpath[i];
        e->host_path = f->path;
        return 1;
    }
    i -= SYS_FS_FD_MAX;
    const sys_fs_dir_info* d = &g_sys_fs_dirs[i];
    if (!d->active) return 0;
    e->fd = i + 1;                                  /* dir fd is slot + 1 (sys_fs_opendir) */
    e->dir = 1;
    e->consumed = s_dir_read[i];
    e->path = s_dir_gpath[i];
    e->host_path = d->path;
    return 1;
}

/* A LOAD (fsfd_ss.inc): where sys_fs_open / sys_fs_opendir resolve a guest
 * path (their 1024-byte buffer), the fds they hand out, the table emptied,
 * one record put back. */
static int sys_fs_ss_translate(const char* path, char* host, size_t cap)
{
    char h[1024];
    sys_fs_translate_path(path, h, sizeof h);
    if (!h[0]) return -1;
    snprintf(host, cap, "%s", h);
    return 0;
}
static int sys_fs_ss_fd_ok(int fd, int dir)
{
    return dir ? fd >= 1 && fd <= SYS_FS_DIR_MAX : fd >= 3 && fd < SYS_FS_FD_MAX + 3;
}
static void sys_fs_ss_teardown(void)
{
    for (int i = 0; i < SYS_FS_FD_MAX; i++)
        if (g_sys_fs_fds[i].active && g_sys_fs_fds[i].fp) fclose(g_sys_fs_fds[i].fp);
    for (int i = 0; i < SYS_FS_DIR_MAX; i++) {
        sys_fs_dir_info* d = &g_sys_fs_dirs[i];
        if (!d->active) continue;
#if SYS_FS_DESKTOP_WIN32
        if (d->find_handle && d->find_handle != INVALID_HANDLE_VALUE) FindClose(d->find_handle);
#else
        if (d->dp) closedir(d->dp);
#endif
    }
    memset(g_sys_fs_fds, 0, sizeof g_sys_fs_fds);
    memset(g_sys_fs_dirs, 0, sizeof g_sys_fs_dirs);
    memset(s_fd_gpath, 0, sizeof s_fd_gpath);
    memset(s_fd_edat, 0, sizeof s_fd_edat);
    memset(s_dir_gpath, 0, sizeof s_dir_gpath);
    memset(s_dir_read, 0, sizeof s_dir_read);
}
static int sys_fs_ss_put(const fsfd_put* p, FILE* fp, char* why, size_t n)
{
    if (!p->dir) {
        const int slot = p->fd - 3;
        sys_fs_fd_info* f = &g_sys_fs_fds[slot];
        if (f->active) { fclose(fp); snprintf(why, n, "fd %d is taken", p->fd); return -1; }
        memset(f, 0, sizeof *f);
        f->active = 1;
        f->fp     = fp;
        f->flags  = (int)p->flags;
        strncpy(f->path, p->host, sizeof(f->path) - 1);
        strncpy(s_fd_gpath[slot], p->path, FSFD_PATH_MAX - 1);
        s_fd_gpath[slot][FSFD_PATH_MAX - 1] = '\0';
        s_fd_edat[slot] = (uint8_t)p->edat;
        return 0;
    }
    const int slot = p->fd - 1;
    sys_fs_dir_info* d = &g_sys_fs_dirs[slot];
    if (d->active) { snprintf(why, n, "dir fd %d is taken", p->fd); return -1; }
    memset(d, 0, sizeof *d);
#if SYS_FS_DESKTOP_WIN32
    char search_path[1024];
    snprintf(search_path, sizeof(search_path), "%s\\*", p->host);
    d->find_handle = FindFirstFileA(search_path, &d->find_data);
    if (d->find_handle == INVALID_HANDLE_VALUE) { snprintf(why, n, "the directory does not open"); return -1; }
    d->first_read = 1;
    /* sys_fs_readdir's walk over the entries the guest was given: the first
     * is FindFirstFile's, each later one a FindNextFile */
    for (uint32_t k = 0; k < p->consumed; k++) {
        if (d->first_read) d->first_read = 0;
        else if (!FindNextFileA(d->find_handle, &d->find_data)) break;   /* (at its end, as the guest was) */
    }
#else
    d->dp = opendir(p->host);
    if (!d->dp) { snprintf(why, n, "the directory does not open"); return -1; }
    for (uint32_t k = 0; k < p->consumed && readdir(d->dp); k++) {}
#endif
    d->active = 1;
    strncpy(d->path, p->host, sizeof(d->path) - 1);
    strncpy(s_dir_gpath[slot], p->path, FSFD_PATH_MAX - 1);
    s_dir_gpath[slot][FSFD_PATH_MAX - 1] = '\0';
    s_dir_read[slot] = p->consumed;
    return 0;
}
static const fsfd_part k_sys_fs_part = {
    FSFD_T_SYS_FS, SYS_FS_FD_MAX + SYS_FS_DIR_MAX, sys_fs_ss_slot, NULL,
    sys_fs_ss_translate, 1, sys_fs_ss_fd_ok, 0, NULL, sys_fs_ss_teardown, sys_fs_ss_put,
};

/* The parts by table, and the section's lists: the two arrays, then the
 * parts' own fields in table order (the layout hash). Set at static init and
 * boot, read at a save. */
static const fsfd_part* s_fsfd_part[FSFD_PART_MAX] = { &k_sys_fs_part };
static int s_fsfd_nparts = 1;
static const ss_list* s_fsfd_lists[2 + FSFD_PART_MAX + 1] = { &k_fsfd_file_list, &k_fsfd_dir_list };

int fsfd_ss_add_part(const fsfd_part* p)
{
    if (!p || !p->slot) return 0;
    int i = 0;
    while (i < s_fsfd_nparts && s_fsfd_part[i]->table < p->table) i++;
    if (i < s_fsfd_nparts && s_fsfd_part[i]->table == p->table) {
        s_fsfd_part[i] = p;
    } else {
        if (s_fsfd_nparts >= FSFD_PART_MAX) return 0;
        for (int j = s_fsfd_nparts; j > i; j--) s_fsfd_part[j] = s_fsfd_part[j - 1];
        s_fsfd_part[i] = p;
        s_fsfd_nparts++;
    }
    int n = 2;
    for (int j = 0; j < s_fsfd_nparts; j++)
        if (s_fsfd_part[j]->fields) s_fsfd_lists[n++] = s_fsfd_part[j]->fields;
    s_fsfd_lists[n] = NULL;
    return 1;
}

static const char* fsfd_table_name(uint32_t t)
{
    return t == FSFD_T_SYS_FS ? "sys_fs" : t == FSFD_T_PPU_FS ? "cellFs" : t == FSFD_T_CELLFS ? "libs cellFs" : "?";
}

/* Every open slot of every part, in table order. */
typedef struct fsfd_it { int k, i; } fsfd_it;
static int fsfd_next(fsfd_it* it, const fsfd_part** p, fsfd_ent* e)
{
    for (; it->k < s_fsfd_nparts; it->k++, it->i = 0) {
        const fsfd_part* q = s_fsfd_part[it->k];
        while (it->i < q->nslots) {
            memset(e, 0, sizeof *e);
            if (q->slot(it->i++, e) == 1) { *p = q; return 1; }
        }
    }
    return 0;
}

/* An open stream's position: 0, or -1 if it does not read. */
static int fsfd_tell(FILE* fp, uint64_t* pos)
{
    *pos = 0;
    if (!fp) return -1;
#if defined(_MSC_VER) && !defined(PS3RECOMP_UWP)
    const __int64 p = _ftelli64_nolock(fp);         /* no stream lock (see above) */
#else
    const int64_t p = if2_host_tell64(fp);
#endif
    if (p < 0) return -1;
    *pos = (uint64_t)p;
    return 0;
}

/* Its size and last write (unix s; none for a tmpfile, whose time means
 * nothing): what a load compares to tell the same file from a changed one. */
static void fsfd_file_stat(FILE* fp, int tmp, uint64_t* size, uint64_t* mtime)
{
    *size = *mtime = 0;
    if (!fp) return;
#if SYS_FS_DESKTOP_WIN32
    HANDLE h = (HANDLE)_get_osfhandle(_fileno(fp));
    if (h == INVALID_HANDLE_VALUE) return;
    LARGE_INTEGER sz;
    FILETIME wt;
    if (GetFileSizeEx(h, &sz)) *size = (uint64_t)sz.QuadPart;
    if (!tmp && GetFileTime(h, NULL, NULL, &wt)) {
        const uint64_t t = ((uint64_t)wt.dwHighDateTime << 32) | wt.dwLowDateTime;   /* 100 ns since 1601 */
        *mtime = t > 116444736000000000ull ? (t - 116444736000000000ull) / 10000000ull : 0;
    }
#else
    IF2_STAT_T st;
    if (IF2_FSTAT(fileno(fp), &st) == 0) {
        *size = (uint64_t)st.st_size;
        if (!tmp) *mtime = (uint64_t)st.st_mtime;
    }
#endif
}

static void fsfd_copy_path(char* dst, const char* src)   /* dst: FSFD_PATH_MAX bytes, zeroed */
{
    for (size_t k = 0; src && k < FSFD_PATH_MAX - 1 && src[k]; k++) dst[k] = src[k];
}

static int fsfd_check(char* why, size_t n)
{
    fsfd_it it;
    const fsfd_part* p;
    fsfd_ent e;
    /* a file open for writing first: the reason the user is told */
    for (it.k = it.i = 0; fsfd_next(&it, &p, &e);)
        if (!e.dir && e.wr) {
            snprintf(why, n, "%s", e.path && e.path[0] ? e.path : e.host_path ? e.host_path : "?");
            return SS_REASON_FILE_WRITE;
        }
    for (it.k = it.i = 0; fsfd_next(&it, &p, &e);) {
        uint64_t pos;
        if (!e.path || !e.path[0]) {
            snprintf(why, n, "%s %s %d has no guest path to reopen it by", fsfd_table_name(p->table),
                     e.dir ? "dir fd" : "fd", e.fd);
            return SS_REASON_SECTION;
        }
        if (!e.dir && fsfd_tell(e.fp, &pos) != 0) {
            snprintf(why, n, "%s fd %d: no file position (%s)", fsfd_table_name(p->table), e.fd, e.path);
            return SS_REASON_SECTION;
        }
    }
    return 0;
}

static int fsfd_capture(ss_writer* w)
{
    fsfd_it it;
    const fsfd_part* p;
    fsfd_ent e;
    fsfd_file_rec f;
    fsfd_dir_rec d;
    ss_recs_begin(w, &k_fsfd_file_list);
    for (it.k = it.i = 0; fsfd_next(&it, &p, &e);) {
        if (e.dir) continue;
        memset(&f, 0, sizeof f);
        f.table = p->table;
        f.fd = (uint32_t)e.fd;
        f.flags = e.flags;
        f.sdata = (uint32_t)e.sdata;
        f.edat = (uint32_t)e.edat;
        fsfd_tell(e.fp, &f.pos);                    /* check() refused one that does not read */
        fsfd_file_stat(e.fp, e.sdata == FSFD_SD_TMPFILE, &f.size, &f.mtime);
        fsfd_copy_path(f.path, e.path);
        fsfd_copy_path(f.host_path, e.host_path);
        ss_recs_add(w, p->table << 16 | ((uint32_t)e.fd & 0xFFFFu), &f);
    }
    ss_recs_end(w);
    ss_recs_begin(w, &k_fsfd_dir_list);
    for (it.k = it.i = 0; fsfd_next(&it, &p, &e);) {
        if (!e.dir) continue;
        memset(&d, 0, sizeof d);
        d.table = p->table;
        d.fd = (uint32_t)e.fd;
        d.consumed = e.consumed;
        fsfd_copy_path(d.path, e.path);
        fsfd_copy_path(d.host_path, e.host_path);
        ss_recs_add(w, p->table << 16 | ((uint32_t)e.fd & 0xFFFFu), &d);
    }
    ss_recs_end(w);
    for (int k = 0; k < s_fsfd_nparts; k++)
        if (s_fsfd_part[k]->fields) ss_write_fields(w, s_fsfd_part[k]->fields);
    return ss_writer_error(w);
}

/* Outside a stop: a record per open slot now, and slack for opens racing it. */
static uint64_t fsfd_size_hint(void)
{
    fsfd_it it = { 0, 0 };
    const fsfd_part* p;
    fsfd_ent e;
    uint64_t n = 16;
    while (fsfd_next(&it, &p, &e)) n++;
    return n * (sizeof(fsfd_file_rec) + 64) + 64u * 1024u;
}

/* ---- a LOAD (M4c): check_image, teardown, restore --------------------------
 * Every record is checked against this build before it is used: in
 * check_image (before the stop, so a refusal stops nothing) and again in
 * restore (a SELFTEST's image has no check_image, and an image is never
 * trusted). A record is named by its table and fd, "cellFs fd 3", then its
 * guest path. */
#define FSFD_HOST_MAX 1200                          /* a host path, an EDAT cache's ".dec" included */

static const fsfd_part* fsfd_part_of(uint32_t table)
{
    for (int k = 0; k < s_fsfd_nparts; k++)
        if (s_fsfd_part[k]->table == table) return s_fsfd_part[k];
    return NULL;
}

/* A record as a part's put() takes it (the strings stay in the record). */
static void fsfd_file_put(const fsfd_file_rec* f, fsfd_put* q)
{
    memset(q, 0, sizeof *q);
    q->fd = (int)f->fd;
    q->flags = f->flags;
    q->sdata = (int)f->sdata;
    q->edat = (int)f->edat;
    q->pos = f->pos;
    q->size = f->size;
    q->path = f->path;
}
static void fsfd_dir_put(const fsfd_dir_rec* d, fsfd_put* q)
{
    memset(q, 0, sizeof *q);
    q->fd = (int)d->fd;
    q->dir = 1;
    q->consumed = d->consumed;
    q->path = d->path;
}

/* One record against this build: its key, a table here that can put it
 * back, an fd that table hands out, a guest path that ends, and -- a file
 * -- a read-only open with known sdata / EDAT values (a save refuses a
 * write-open fd). 0 and *pp, its name in who; or an error naming it. */
static int fsfd_rec_ok(ss_reader* r, const char* list, uint32_t key, uint32_t table, const fsfd_put* q,
                       const fsfd_part** pp, char* who, size_t who_n)
{
    const fsfd_part* p = fsfd_part_of(table);
    *pp = NULL;
    snprintf(who, who_n, "%s %s %d", fsfd_table_name(table), q->dir ? "dir fd" : "fd", q->fd);
    if (key != (table << 16 | ((uint32_t)q->fd & 0xFFFFu)))
        return ss_reader_fail(r, SS_E_CORRUPT, "%s[0x%X]: the key is not table %u, fd %d", list, key, table, q->fd);
    if (!p || !p->translate || !p->fd_ok || !p->put)
        return ss_reader_fail(r, SS_E_STATE, "%s[0x%X]: this build cannot reopen table %u's fds", list, key, table);
    if (q->fd < 0 || q->fd > 0xFFFF || !p->fd_ok(q->fd, q->dir))
        return ss_reader_fail(r, SS_E_CORRUPT, "%s: not an fd this table hands out", who);
    if (!memchr(q->path, 0, FSFD_PATH_MAX) || !q->path[0])
        return ss_reader_fail(r, SS_E_CORRUPT, "%s: no guest path, or one that does not end", who);
    if (!q->dir) {
        if (q->flags & CELL_FS_O_ACCMODE)
            return ss_reader_fail(r, SS_E_STATE, "%s %s: open for writing (flags 0x%X)", who, q->path, q->flags);
        if (q->sdata < FSFD_SD_NONE || q->sdata > FSFD_SD_TMPFILE || (q->sdata != FSFD_SD_NONE && !p->check_sdata))
            return ss_reader_fail(r, SS_E_CORRUPT, "%s %s: sdata %d", who, q->path, q->sdata);
        if (q->edat < 0 || q->edat > 1 || (q->edat && !p->edat_opens))
            return ss_reader_fail(r, SS_E_CORRUPT, "%s %s: edat %d", who, q->path, q->edat);
    }
    *pp = p;
    return SS_OK;
}

/* check_image: no slot named twice. One bit per part, kind (files,
 * directories; one kind for a table whose kinds share the numbers) and fd. */
static int fsfd_once(ss_reader* r, uint8_t* seen, const fsfd_part* p, const fsfd_put* q, const char* who)
{
    int k = 0;
    while (k < s_fsfd_nparts && s_fsfd_part[k] != p) k++;
    const size_t bit = ((size_t)k * 2u + (size_t)(p->shared_fds ? 0 : q->dir)) * 65536u + (size_t)q->fd;
    if (seen[bit / 8] & (1u << (bit % 8)))
        return ss_reader_fail(r, SS_E_CORRUPT, "%s: two records for it", who);
    seen[bit / 8] |= (uint8_t)(1u << (bit % 8));
    return SS_OK;
}

/* What edat_resolve (edat.c) answers for host, without decrypting: 1 and
 * the cache's path when host is an NPD file whose "<host>.dec" exists and
 * is not older than it, else 0 -- also where edat_resolve would decrypt
 * now: a check before the stop must not, and a cache made again is another
 * file anyway (its last write). Mirrors edat.c, PS3_EDAT=0 included. */
static int fsfd_edat_cached(const char* host, char* cache, size_t cap)
{
    const char* off = getenv("PS3_EDAT");
    if ((off && off[0] == '0') || !edat_is_npd(host)) return 0;
    if ((size_t)snprintf(cache, cap, "%s.dec", host) >= cap) return 0;
    IF2_STAT_T ss, ds;
    return IF2_STAT(host, &ss) == 0 && IF2_STAT(cache, &ds) == 0 && ds.st_mtime >= ss.st_mtime;
}

/* A record's host path now: its table's translator, then -- a file of a
 * table whose opens take it -- the EDAT step, which must agree with the
 * record's (served from the cache then, or not). 0, or an error naming it. */
static int fsfd_host(ss_reader* r, const fsfd_part* p, const fsfd_put* q, const char* who, char* host, size_t cap)
{
    if (p->translate(q->path, host, cap) != 0 || !host[0])
        return ss_reader_fail(r, SS_E_STATE, "%s %s: no host path for it in this session", who, q->path);
    if (q->dir || !p->edat_opens) return SS_OK;
    char cache[FSFD_HOST_MAX];
    const int c = fsfd_edat_cached(host, cache, sizeof cache);
    if (c != q->edat)
        return ss_reader_fail(r, SS_E_STATE, "%s %s: %s", who, q->path,
                              q->edat ? "its EDAT cache is gone or older than the file"
                                      : "served from an EDAT cache now, not when it was saved");
    if (c) snprintf(host, cap, "%s", cache);
    return SS_OK;
}

static int fsfd_seek(FILE* fp, uint64_t pos)
{
    if (pos > (uint64_t)INT64_MAX) return -1;
    return if2_host_seek64(fp, (int64_t)pos, SEEK_SET);
}

/* A record's file opened read-only at q->host and found to be the one that
 * was open -- its size and last write as the capture reads them; an sdata
 * tmpfile's container checked by its table --, and (seek) at q->pos. The
 * stream (an sdata tmpfile's container at 0), or NULL after ss_reader_fail. */
static FILE* fsfd_open_file(ss_reader* r, const fsfd_part* p, const fsfd_put* q, uint64_t mtime, const char* who,
                            int seek)
{
    FILE* fp = fopen(q->host, "rb");
    if (!fp) {
        ss_reader_fail(r, SS_E_STATE, "%s %s: gone, or it cannot be read (%s)", who, q->path, strerror(errno));
        return NULL;
    }
    if (q->sdata == FSFD_SD_TMPFILE) {
        char why[96] = "";
        if (p->check_sdata(q->host, q->size, why, sizeof why) == 0) return fp;
        fclose(fp);
        ss_reader_fail(r, SS_E_STATE, "%s %s: %s", who, q->path, why);
        return NULL;
    }
    uint64_t size = 0, mt = 0;
    fsfd_file_stat(fp, 0, &size, &mt);
    if (size != q->size || mt != mtime) {
        fclose(fp);
        ss_reader_fail(r, SS_E_STATE, "%s %s: changed on disk since the save (size %llu, now %llu; written %llu, now %llu)",
                       who, q->path, (unsigned long long)q->size, (unsigned long long)size,
                       (unsigned long long)mtime, (unsigned long long)mt);
        return NULL;
    }
    if (seek && fsfd_seek(fp, q->pos) != 0) {
        fclose(fp);
        ss_reader_fail(r, SS_E_STATE, "%s %s: no seek to %llu", who, q->path, (unsigned long long)q->pos);
        return NULL;
    }
    return fp;
}

/* The entries a directory enumerates now (the readdir of every table: "."
 * and ".." included), counted up to `upto`; -1 if it does not open. */
static long fsfd_dir_len(const char* host, uint32_t upto)
{
    long k = 0;
#if SYS_FS_DESKTOP_WIN32
    char pat[FSFD_HOST_MAX + 4];
    size_t n = strlen(host);
    while (n && (host[n - 1] == '/' || host[n - 1] == '\\')) n--;
    snprintf(pat, sizeof pat, "%.*s\\*", (int)n, host);
    WIN32_FIND_DATAA fd;
    HANDLE h = FindFirstFileA(pat, &fd);
    if (h == INVALID_HANDLE_VALUE) return -1;
    for (k = 1; (uint32_t)k < upto && FindNextFileA(h, &fd); k++) {}
    FindClose(h);
#else
    DIR* d = opendir(host);
    if (!d) return -1;
    while ((uint32_t)k < upto && readdir(d)) k++;
    closedir(d);
#endif
    return k;
}

/* Before the LOAD's stop, the world running (the tables untouched): can
 * every record be put back here? Its table and fd, its path resolved again,
 * the file unchanged on disk (an sdata container still decrypting to the
 * same size), the directory at least as long as the guest has read. */
static int fsfd_check_image(ss_reader* r)
{
    uint8_t* seen = (uint8_t*)calloc((size_t)FSFD_PART_MAX * 2u, 65536u / 8u);
    if (!seen) return ss_reader_fail(r, SS_E_NOMEM, "no memory to check the records");
    char host[FSFD_HOST_MAX], who[48];
    fsfd_file_rec f;
    fsfd_dir_rec d;
    fsfd_put q;
    const fsfd_part* p;
    ss_recs_it it;
    uint32_t key;
    int k, e;
    if ((e = ss_recs_open(r, &k_fsfd_file_list, &it)) != 0) goto out;
    while ((k = ss_recs_next(&it, &key, &f)) == 1) {
        fsfd_file_put(&f, &q);
        if ((e = fsfd_rec_ok(r, "files", key, f.table, &q, &p, who, sizeof who)) != 0 ||
            (e = fsfd_once(r, seen, p, &q, who)) != 0 || (e = fsfd_host(r, p, &q, who, host, sizeof host)) != 0)
            goto out;
        q.host = host;
        FILE* fp = fsfd_open_file(r, p, &q, f.mtime, who, 0);
        if (!fp) { e = r->err ? r->err : SS_E_STATE; goto out; }
        fclose(fp);
    }
    if ((e = k) < 0) goto out;
    if ((e = ss_recs_open(r, &k_fsfd_dir_list, &it)) != 0) goto out;
    while ((k = ss_recs_next(&it, &key, &d)) == 1) {
        fsfd_dir_put(&d, &q);
        if ((e = fsfd_rec_ok(r, "dirs", key, d.table, &q, &p, who, sizeof who)) != 0 ||
            (e = fsfd_once(r, seen, p, &q, who)) != 0 || (e = fsfd_host(r, p, &q, who, host, sizeof host)) != 0)
            goto out;
        const long n = fsfd_dir_len(host, q.consumed);
        if (n < 0) { e = ss_reader_fail(r, SS_E_STATE, "%s %s: gone, or not a directory", who, q.path); goto out; }
        if ((uint64_t)n < q.consumed) {
            e = ss_reader_fail(r, SS_E_STATE, "%s %s: %ld entries now, the guest had read %u", who, q.path, n, q.consumed);
            goto out;
        }
    }
    e = k < 0 ? k : SS_OK;
out:
    free(seen);
    return e;
}

/* After the discard: every table closes what it holds and is empty. */
static void fsfd_teardown(void)
{
    for (int k = 0; k < s_fsfd_nparts; k++)
        if (s_fsfd_part[k]->teardown) s_fsfd_part[k]->teardown();
}

/* Every record back at its fd of its table (the tables are empty: teardown
 * ran), then the parts' FIELDS. Checked as check_image checks (the file
 * still the one that was open), as a SELFTEST's image has no check_image;
 * a failure here ends the process (the coordinator's point of no return). */
static int fsfd_restore(ss_reader* r)
{
    char host[FSFD_HOST_MAX], who[48], why[128];
    fsfd_file_rec f;
    fsfd_dir_rec d;
    fsfd_put q;
    const fsfd_part* p;
    ss_recs_it it;
    uint32_t key;
    int k, e, nf = 0, nd = 0;
    if ((e = ss_recs_open(r, &k_fsfd_file_list, &it)) != 0) return e;
    while ((k = ss_recs_next(&it, &key, &f)) == 1) {
        fsfd_file_put(&f, &q);
        if ((e = fsfd_rec_ok(r, "files", key, f.table, &q, &p, who, sizeof who)) != 0 ||
            (e = fsfd_host(r, p, &q, who, host, sizeof host)) != 0)
            return e;
        q.host = host;
        FILE* fp = fsfd_open_file(r, p, &q, f.mtime, who, 1);
        if (!fp) return r->err ? r->err : SS_E_STATE;
        why[0] = 0;
        if (p->put(&q, fp, why, sizeof why) != 0) return ss_reader_fail(r, SS_E_STATE, "%s %s: %s", who, q.path, why);
        nf++;
    }
    if (k < 0) return k;
    if ((e = ss_recs_open(r, &k_fsfd_dir_list, &it)) != 0) return e;
    while ((k = ss_recs_next(&it, &key, &d)) == 1) {
        fsfd_dir_put(&d, &q);
        if ((e = fsfd_rec_ok(r, "dirs", key, d.table, &q, &p, who, sizeof who)) != 0 ||
            (e = fsfd_host(r, p, &q, who, host, sizeof host)) != 0)
            return e;
        q.host = host;
        why[0] = 0;
        if (p->put(&q, NULL, why, sizeof why) != 0) return ss_reader_fail(r, SS_E_STATE, "%s %s: %s", who, q.path, why);
        nd++;
    }
    if (k < 0) return k;
    for (int i = 0; i < s_fsfd_nparts; i++)
        if (s_fsfd_part[i]->fields && (e = ss_read_fields(r, s_fsfd_part[i]->fields)) != 0) return e;
    fprintf(stderr, "[ss] load: open files: %d file(s) and %d directory(ies) reopened at their fds\n", nf, nd);
    return SS_OK;
}

static const ss_section_ops k_fsfd_ops = {
    SS_FOURCC('F', 'S', 'F', 'D'), 1, 0, SS_ORDER_FS,
    fsfd_check, fsfd_capture, fsfd_teardown, fsfd_restore, NULL,
    "open files", s_fsfd_lists, fsfd_size_hint,
    NULL, fsfd_check_image,                         /* verify: the generic compare (host_path skipped) */
};
SS_SECTION_REGISTER(k_fsfd_ops)
