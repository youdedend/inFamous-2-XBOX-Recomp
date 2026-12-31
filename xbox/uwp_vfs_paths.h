/* Pure path policy for the Xbox UWP PS3 VFS.  No Windows or CRT dependency. */
#pragma once

#include <stddef.h>
#include <string.h>

#ifdef __cplusplus
extern "C" {
#endif

typedef struct If2UwpVfsRoots {
    const char* disc;         /* loose disc root containing PS3_GAME */
    const char* hdd0;         /* optional durable hdd0 root */
    const char* hdd1;         /* optional durable hdd1 root */
    const char* local_state;  /* writable ApplicationData LocalFolder */
    const char* flash;        /* explicit PS3 firmware root; never borrowed from disc */
    const char* usb;          /* explicit removable USB device root */
} If2UwpVfsRoots;

#define IF2_UWP_TITLE_US "BCUS98125"
#define IF2_UWP_UPDATE_104 "1.04"
#define IF2_UWP_INSTALL_SUFFIX "_INSTALL"

/* Normalize a guest path to an absolute, slash-separated path.  Parent
 * traversal, drive prefixes, empty components and non-absolute input are
 * rejected; repeated separators and a trailing separator are harmless. */
static inline int if2_uwp_normalize_guest(const char* guest, char* out, size_t cap)
{
    const char* p = guest;
    size_t n = 1;
    if (!guest || !out || cap < 2 || (*guest != '/' && *guest != '\\')) return -1;
    out[0] = '/';
    out[1] = 0;
    while (*p) {
        const char* start;
        size_t len, separator;
        while (*p == '/' || *p == '\\') ++p;
        if (!*p) break;
        start = p;
        while (*p && *p != '/' && *p != '\\') {
            if (*p == ':') return -1;
            ++p;
        }
        len = (size_t)(p - start);
        if (len == 2 && start[0] == '.' && start[1] == '.') return -1;
        if (len == 1 && start[0] == '.') continue;
        separator = n > 1 ? 1 : 0;
        if (n + separator + len + 1 > cap) return -1;
        if (separator) out[n++] = '/';
        memcpy(out + n, start, len);
        n += len;
        out[n] = 0;
    }
    return 0;
}

static inline int if2_uwp_join_root(const char* root, const char* relative,
                                    char* out, size_t cap)
{
    size_t rn, reln, separator;
    const char* scan;
    if (!root || !relative || !out || cap == 0) return -1;
    /* A suffix is always relative to the selected root.  Never allow a
     * caller-supplied '..' component to escape that root. */
    scan = relative;
    while (*scan) {
        const char* end;
        while (*scan == '/' || *scan == '\\') ++scan;
        end = scan;
        while (*end && *end != '/' && *end != '\\') ++end;
        if (end - scan == 2 && scan[0] == '.' && scan[1] == '.') return -1;
        scan = end;
    }
    rn = strlen(root);
    while (*relative == '/' || *relative == '\\') ++relative;
    reln = strlen(relative);
    separator = rn && root[rn - 1] != '/' && root[rn - 1] != '\\' ? 1 : 0;
    if (rn + separator + reln + 1 > cap) return -1;
    memcpy(out, root, rn);
    if (separator) out[rn++] = '/';
    memcpy(out + rn, relative, reln + 1);
    return 0;
}

/* Host roots must be absolute.  In particular, C:foo and a bare relative
 * folder are not roots: they would silently depend on the process working
 * directory, which is not a stable or authorized UWP storage location. */
static inline int if2_uwp_host_root_ok(const char* root)
{
    if (!root || !*root) return 0;
    if (root[0] == '/' || root[0] == '\\') return 1;
    return root[0] && root[1] == ':' && (root[2] == '/' || root[2] == '\\');
}

/* Return the part after a device component, or NULL when rel is another
 * device/path.  The component match is exact, so dev_hdd0x is not dev_hdd0. */
static inline const char* if2_uwp_device_suffix(const char* rel, const char* device)
{
    size_t n = strlen(device);
    if (strncmp(rel, device, n) != 0) return NULL;
    if (rel[n] != 0 && rel[n] != '/') return NULL;
    while (rel[n] == '/') ++n;
    return rel + n;
}

static inline int if2_uwp_map_durable(const char* base, const char* suffix,
                                      char* out, size_t cap)
{
    if (!if2_uwp_host_root_ok(base)) return -1;
    return if2_uwp_join_root(base, suffix, out, cap);
}

/* Map a PS3 guest path to a host path.  Disc paths are read-only consumers;
 * hdd0/hdd1 paths always resolve below the supplied writable roots. */
static inline int if2_uwp_vfs_map(const If2UwpVfsRoots* roots, const char* guest,
                                  char* out, size_t cap)
{
    char norm[1024];
    const char* rel, *suffix;
    char base[1024];
    if (!roots || if2_uwp_normalize_guest(guest, norm, sizeof norm) != 0) return -1;
    rel = norm + 1;

    suffix = if2_uwp_device_suffix(rel, "dev_hdd0");
    if (suffix) {
        if (roots->hdd0 && *roots->hdd0)
            return if2_uwp_map_durable(roots->hdd0, suffix, out, cap);
        if (!roots->local_state || !*roots->local_state) return -1;
        if (if2_uwp_join_root(roots->local_state, "hdd0", base, sizeof base) != 0)
            return -1;
        return if2_uwp_map_durable(base, suffix, out, cap);
    }
    suffix = if2_uwp_device_suffix(rel, "dev_hdd1");
    if (suffix) {
        if (roots->hdd1 && *roots->hdd1)
            return if2_uwp_map_durable(roots->hdd1, suffix, out, cap);
        if (!roots->local_state || !*roots->local_state) return -1;
        if (if2_uwp_join_root(roots->local_state, "hdd1", base, sizeof base) != 0)
            return -1;
        return if2_uwp_map_durable(base, suffix, out, cap);
    }
    suffix = if2_uwp_device_suffix(rel, "dev_flash");
    if (suffix) return if2_uwp_map_durable(roots->flash, suffix, out, cap);
    suffix = if2_uwp_device_suffix(rel, "dev_usb000");
    if (!suffix) suffix = if2_uwp_device_suffix(rel, "dev_usb");
    if (suffix) return if2_uwp_map_durable(roots->usb, suffix, out, cap);
    suffix = if2_uwp_device_suffix(rel, "dev_bdvd");
    if (!suffix) suffix = if2_uwp_device_suffix(rel, "app_home");
    if (suffix) {
        if (!if2_uwp_host_root_ok(roots->disc)) return -1;
        return if2_uwp_join_root(roots->disc, suffix, out, cap);
    }
    if (strncmp(rel, "PS3_GAME", 8) == 0 && (rel[8] == 0 || rel[8] == '/')) {
        if (!if2_uwp_host_root_ok(roots->disc)) return -1;
        return if2_uwp_join_root(roots->disc, rel, out, cap);
    }
    /* Firmware and unknown devices are never silently borrowed from a game
     * folder.  A caller that has firmware must provide it explicitly. */
    return -1;
}

/* The durable paths used by the 1.04 update and its install directory. */
static inline int if2_uwp_local_game_path(const char* local_state, int install,
                                          char* out, size_t cap)
{
    if (!if2_uwp_host_root_ok(local_state)) return -1;
    if (install)
        return if2_uwp_join_root(local_state,
            "hdd0/game/" IF2_UWP_TITLE_US IF2_UWP_INSTALL_SUFFIX, out, cap);
    return if2_uwp_join_root(local_state, "hdd0/game/" IF2_UWP_TITLE_US, out, cap);
}

/* Translate a disc guest path to the path used by the ISO reader. */
static inline int if2_uwp_disc_guest_path(const char* guest, char* out, size_t cap)
{
    char norm[1024];
    const char* rel, *suffix;
    if (!out || if2_uwp_normalize_guest(guest, norm, sizeof norm) != 0) return -1;
    rel = norm + 1;
    suffix = if2_uwp_device_suffix(rel, "dev_bdvd");
    if (!suffix) suffix = if2_uwp_device_suffix(rel, "app_home");
    if (!suffix) {
        if (strncmp(rel, "PS3_GAME", 8) != 0 || (rel[8] != 0 && rel[8] != '/')) return -1;
        suffix = rel;
    }
    return if2_uwp_join_root("", suffix, out, cap);
}

#ifdef __cplusplus
}
#endif
