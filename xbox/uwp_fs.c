/*
 * xbox/uwp_fs.c -- UWP POSIX filesystem shim implementation.
 *
 * Under PS3RECOMP_UWP the filesystem sources (cellFs.c, ppu_fs.cpp,
 * cellFsUtility.c, cellGame.c, cellSaveData.c, sceNpTrophy.c) take their POSIX
 * branch, which calls a small set of POSIX-named functions that MSVC's UCRT
 * does not provide:
 *
 *   - fseeko / ftello : the UCRT has only _fseeki64 / _ftelli64
 *   - truncate        : the UCRT has no path-based truncate
 *   - ftruncate       : the UCRT has only _chsize_s, which takes a CRT fd
 *   - mkdir(path, mode)
 *                     : <direct.h> declares mkdir() with ONE argument (the
 *                       POSIX name of _mkdir), so a POSIX call is a compile
 *                       error; xbox/uwp_include/unistd.h macro-maps the name
 *                       to uwp_mkdir() here so the mode is honoured
 *   - opendir / readdir / rewinddir / closedir + DIR / struct dirent
 *                       : not in the UCRT at all
 *   - usleep / setenv / unsetenv
 *
 * WHICH WINDOWS APIS ARE LEGAL HERE, and why this file got it wrong once.
 *
 * An AppContainer process (Dev Mode, WINAPI_FAMILY_APP) may import only what
 * the SDK declares inside WINAPI_FAMILY_PARTITION(WINAPI_PARTITION_APP ...).
 * Checked against the real SDK headers (winnt.h, libloaderapi.h, fileapi.h,
 * profilapi.h, fileapifromapp.h):
 *
 *   FromApp family: CreateFile2FromAppW, GetFileAttributesExFromAppW,
 *     FindFirstFileExFromAppW, CreateDirectoryFromAppW, MoveFileFromAppW,
 *     ReplaceFileFromAppW, DeleteFileFromAppW, RemoveDirectoryFromAppW.
 *     FindNextFileW and FindClose operate on the handle returned by the
 *     FromApp search.  There is no FindFirstFileFromAppW pair.
 *
 *   Also used: GetDiskFreeSpaceExW, QueryPerformanceCounter, Sleep,
 *     MultiByteToWideChar/WideCharToMultiByte, and the Store CRT descriptor
 *     adapters (_open_osfhandle, _fdopen, _chsize_s).
 *
 *   DESKTOP family (not importable): LoadLibrary*, GetProcAddress, FreeLibrary,
 *     MoveFileW/A, ReplaceFileW/A, CreateFileW/A, GetModuleHandle*,
 *     GetSystemDirectoryA, GetWindowsDirectoryA.  No desktop CRT fallback is
 *     used for path-based operations.
 *
 * File paths are the app-local paths the shell sets PS3_VFS_ROOT to, or USB
 * paths reached through the ...FromApp APIs.
 *
 * The directory scan synthesizes "." and ".." because Win32 does not guarantee
 * their presence or order; native duplicates are suppressed.
 */
#include <windows.h>
#include <fileapi.h>         /* FindFirstFileW / FindNextFileW / FindClose /
                              * CreateDirectoryW / GetFileAttributesExW */
#include <fileapifromapp.h>  /* CreateFile2FromAppW / GetFileAttributesExFromAppW */
#include <wchar.h>           /* WideCharToMultiByte / MultiByteToWideChar */
#include <string.h>
#include <stdlib.h>
#include <errno.h>
#include <io.h>              /* _open_osfhandle, _close */
#include <fcntl.h>           /* _O_RDONLY etc. */

#include "uwp_include/dirent.h"
#include "uwp_include/unistd.h"
#include "uwp_fs.h"
#include "ps3emu/boot_log.h"
#include <stdint.h>   /* int64_t: not something <stdio.h> is obliged to bring in */
#include <stdarg.h>   /* va_list for the variadic uwp_open */
#include <time.h>

static int uwp_wide_path(const char* path, WCHAR* wide, size_t cap);

static int uwp_errno_from_win32(DWORD error)
{
    switch (error) {
    case ERROR_FILE_NOT_FOUND:
    case ERROR_PATH_NOT_FOUND:
    case ERROR_INVALID_NAME:
    case ERROR_BAD_PATHNAME:
        return ENOENT;
    case ERROR_DIRECTORY:
        return ENOTDIR;
    case ERROR_ACCESS_DENIED:
    case ERROR_WRITE_PROTECT:
        return EACCES;
    case ERROR_ALREADY_EXISTS:
    case ERROR_FILE_EXISTS:
        return EEXIST;
    case ERROR_DISK_FULL:
    case ERROR_HANDLE_DISK_FULL:
        return ENOSPC;
    case ERROR_FILENAME_EXCED_RANGE:
    case ERROR_BUFFER_OVERFLOW:
        return ENAMETOOLONG;
    case ERROR_DIR_NOT_EMPTY:
        return ENOTEMPTY;
    default:
        return EIO;
    }
}

/* fseeko/ftello/lseek are routed to the 64-bit UCRT operations by the
 * shim's <unistd.h>; do not define narrowing off_t versions here. */

int uwp_ftruncate(int fd, int64_t length)
{
    if (fd < 0) {
        errno = EBADF;
        return -1;
    }
    if (length < 0) {
        errno = EINVAL;
        return -1;
    }
    errno_t rc = _chsize_s(fd, length);
    if (rc != 0) {
        /* _chsize_s returns the errno it would have set; make the POSIX
         * contract hold so callers reading errno see the reason. */
        errno = (int)rc;
        return -1;
    }
    return 0;
}

int uwp_truncate(const char* path, int64_t length)
{
    if (length < 0) {
        errno = EINVAL;
        return -1;
    }
    int fd = uwp_open(path, _O_RDWR, 0);
    if (fd < 0)
        return -1;
    const int rc = uwp_ftruncate(fd, length);
    const int saved_errno = errno;
    _close(fd);
    errno = saved_errno;
    return rc;
}

/*
 * mkdir(path, mode): the two-argument POSIX form (see the header -- the name
 * is macro-mapped here because <direct.h>'s mkdir() is the one-argument
 * UCRT spelling of _mkdir).
 *
 * POSIX mkdir(2) semantics the callers in cellFs.c / cellFsUtility.c /
 * ppu_fs.cpp / cellGame.c / sceNpTrophy.c rely on:
 *   - 0 on success, -1 on failure with errno set;
 *   - EEXIST when the directory is already there (cellFsMkdir maps that to
 *     CELL_FS_S_EEXIST; ensure_parent_dirs/host_mkdir_p call it on every
 *     component and only care that it exists afterwards);
 *   - ENOENT when a parent is missing (host_mkdir_p then treats the stat
 *     failure as "not a directory").
 *
 * The mode itself is not meaningful on NTFS through the CRT; the directory is
 * created with CreateDirectoryFromAppW.  There is deliberately no desktop CRT
 * or desktop CreateDirectory fallback: a path that the AppContainer cannot
 * reach must fail with the mapped Win32 error instead of appearing to succeed
 * in a different namespace.
 */
int uwp_mkdir(const char* path, int mode)
{
    (void)mode;   /* no POSIX permission bits on this host */

    if (!path || !*path) {
        errno = EINVAL;
        return -1;
    }

    /* A trailing separator (cellFs passes "…/dev_hdd0/" through in places)
     * makes the Win32 calls report ERROR_INVALID_NAME. Strip it. */
    char clean[4096];
    size_t n = strlen(path);
    if (n >= sizeof clean) {
        errno = ENAMETOOLONG;
        return -1;
    }
    memcpy(clean, path, n + 1);
    while (n > 3 && (clean[n - 1] == '\\' || clean[n - 1] == '/'))
        clean[--n] = '\0';   /* keep "X:\" intact */

    int wlen = MultiByteToWideChar(CP_UTF8, 0, clean, -1, NULL, 0);
    if (wlen <= 0) {
        errno = EINVAL;
        return -1;
    }
    WCHAR* wpath = (WCHAR*)malloc((size_t)wlen * sizeof(WCHAR));
    if (!wpath) {
        errno = ENOMEM;
        return -1;
    }
    MultiByteToWideChar(CP_UTF8, 0, clean, -1, wpath, wlen);

    DWORD err;

    /* Use the AppContainer variant for LocalState as well as USB and
     * DevelopmentFiles.  Do not use a desktop CRT path as a fallback. */
    if (CreateDirectoryFromAppW(wpath, NULL)) {
        free(wpath);
        return 0;
    }
    err = GetLastError();
    free(wpath);

    /* Map the Win32 reason onto the errno the callers distinguish. */
    errno = uwp_errno_from_win32(err);
    return -1;
}

/* ------------------------------------------------------------------- dirent */

struct DIR
{
    HANDLE          find_handle;   /* FromApp search handle; INVALID when exhausted */
    WIN32_FIND_DATAW fd;           /* current entry from the FromApp search / FindNextFileW */
    int             pending;       /* 1 if the first native entry is not yet returned */
    int             dot_state;     /* 0: ".", 1: "..", 2: native entries */
    char            pattern[4096]; /* search pattern (dir + "\\*") for rewinddir */
    struct dirent   ent;           /* the entry readdir returns (per-DIR, thread-safe) */
};

/* Convert a WIN32_FIND_DATAW file name to a narrow name in dest.  The return
 * value includes the terminating NUL, so n == cap is a valid exact fit. */
static int wide_to_name(const WCHAR* w, char* dest, size_t cap)
{
    if (!w || !dest || !cap || cap > 0x7FFFFFFFU) {
        errno = EINVAL;
        return -1;
    }
    dest[0] = '\0';
    const int n = WideCharToMultiByte(CP_UTF8, 0, w, -1, dest, (int)cap, NULL, NULL);
    if (n <= 0 || (size_t)n > cap) {
        dest[0] = '\0';
        errno = GetLastError() == ERROR_INSUFFICIENT_BUFFER ? ENAMETOOLONG : EILSEQ;
        return -1;
    }
    dest[cap - 1] = '\0';
    return 0;
}

/* Widen a narrow path into wbuf; 1 on success. */
static int widen(const char* narrow, WCHAR* wbuf, size_t wcap)
{
    int wlen = MultiByteToWideChar(CP_UTF8, 0, narrow, -1, wbuf, (int)wcap);
    return (wlen > 0 && (size_t)wlen < wcap) ? 1 : 0;
}

DIR* opendir(const char* path)
{
    if (!path || !*path) {
        errno = EINVAL;
        return NULL;
    }

    /* A wildcard search can report ERROR_FILE_NOT_FOUND both for an empty
     * directory and for a directory that does not exist.  Validate the path
     * separately before treating that search result as an empty directory. */
    WCHAR wdir[4096];
    WIN32_FILE_ATTRIBUTE_DATA dir_data;
    if (!uwp_wide_path(path, wdir, 4096)) return NULL;
    if (!GetFileAttributesExFromAppW(wdir, GetFileExInfoStandard, &dir_data)) {
        errno = uwp_errno_from_win32(GetLastError());
        return NULL;
    }
    if ((dir_data.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) == 0) {
        errno = ENOTDIR;
        return NULL;
    }

    DIR* d = (DIR*)calloc(1, sizeof(DIR));
    if (!d) {
        errno = ENOMEM;
        return NULL;
    }

    /* Do not produce a doubled separator for an already terminated path or
     * for a drive root such as E:\\. */
    const size_t n = strlen(path);
    const char* separator = (path[n - 1] == '\\' || path[n - 1] == '/') ? "" : "\\";
    const int written = snprintf(d->pattern, sizeof d->pattern, "%s%s*", path, separator);
    if (written < 0 || (size_t)written >= sizeof d->pattern) {
        free(d);
        errno = ENAMETOOLONG;
        return NULL;
    }

    WCHAR wpat[4200];
    if (!widen(d->pattern, wpat, sizeof wpat / sizeof wpat[0])) {
        free(d);
        errno = ENAMETOOLONG;
        return NULL;
    }

    d->find_handle = FindFirstFileExFromAppW(wpat, FindExInfoBasic, &d->fd,
        FindExSearchNameMatch, NULL, 0);
    if (d->find_handle == INVALID_HANDLE_VALUE) {
        const DWORD error = GetLastError();
        if (error == ERROR_FILE_NOT_FOUND) {
            /* A valid empty directory has no native wildcard match.  Keep the
             * DIR object so readdir can still return its synthetic dot entries. */
            d->pending = 0;
            d->dot_state = 0;
            return d;
        }
        free(d);
        errno = uwp_errno_from_win32(error);
        return NULL;
    }
    d->pending = 1;
    d->dot_state = 0;
    return d;
}

struct dirent* readdir(DIR* dirp)
{
    if (!dirp) {
        errno = EINVAL;
        return NULL;
    }
    errno = 0;

    /* Do not rely on Win32's unspecified ordering of dot entries. */
    if (dirp->dot_state < 2) {
        const char* name = dirp->dot_state == 0 ? "." : "..";
        dirp->dot_state++;
        memset(&dirp->ent, 0, sizeof dirp->ent);
        memcpy(dirp->ent.d_name, name, strlen(name) + 1);
        dirp->ent.d_type = DT_DIR;
        return &dirp->ent;
    }
    dirp->dot_state = 2;

    for (;;) {
        if (dirp->find_handle == INVALID_HANDLE_VALUE)
            return NULL;
        if (dirp->pending) {
            dirp->pending = 0;
        } else if (!FindNextFileW(dirp->find_handle, &dirp->fd)) {
            const DWORD error = GetLastError();
            if (error != ERROR_NO_MORE_FILES)
                errno = uwp_errno_from_win32(error);
            return NULL;
        }

        if (wide_to_name(dirp->fd.cFileName, dirp->ent.d_name,
                         sizeof dirp->ent.d_name) != 0)
            continue; /* Never expose a truncated UTF-8 guest filename. */
        if (!strcmp(dirp->ent.d_name, ".") || !strcmp(dirp->ent.d_name, ".."))
            continue; /* The synthetic entries above are the only ones returned. */

        dirp->ent.d_ino = 0;
        dirp->ent.d_type = (unsigned char)
            ((dirp->fd.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) ? DT_DIR : DT_REG);
        errno = 0;
        return &dirp->ent;
    }
}

void rewinddir(DIR* dirp)
{
    if (!dirp)
        return;
    if (dirp->find_handle != INVALID_HANDLE_VALUE) {
        FindClose(dirp->find_handle);
        dirp->find_handle = INVALID_HANDLE_VALUE;
    }
    dirp->pending = 0;
    dirp->dot_state = 0;
    /* Re-widen the pattern stored at opendir (already "dir\*"); do NOT append
     * another "\*" here. */
    WCHAR wpat[4200];
    if (!widen(dirp->pattern, wpat, sizeof wpat / sizeof wpat[0])) {
        dirp->dot_state = 2;
        errno = ENAMETOOLONG;
        return;
    }
    dirp->find_handle = FindFirstFileExFromAppW(wpat, FindExInfoBasic, &dirp->fd,
        FindExSearchNameMatch, NULL, 0);
    if (dirp->find_handle == INVALID_HANDLE_VALUE) {
        const DWORD error = GetLastError();
        dirp->pending = 0;
        if (error != ERROR_FILE_NOT_FOUND) {
            dirp->dot_state = 2;
            errno = uwp_errno_from_win32(error);
        }
        return;
    }
    dirp->pending = 1;
}

int closedir(DIR* dirp)
{
    if (!dirp)
        return -1;
    if (dirp->find_handle != INVALID_HANDLE_VALUE)
        FindClose(dirp->find_handle);
    free(dirp);
    return 0;
}

static int64_t uwp_filetime_seconds(const FILETIME* value)
{
    ULARGE_INTEGER ticks;
    ticks.LowPart = value->dwLowDateTime;
    ticks.HighPart = value->dwHighDateTime;
    const uint64_t windows_epoch = 116444736000000000ULL;
    if (ticks.QuadPart < windows_epoch) return 0;
    /* uwp_stat uses int64_t timestamps; do not narrow through a possibly
     * 32-bit UCRT time_t when _USE_32BIT_TIME_T is selected. */
    return (int64_t)((ticks.QuadPart - windows_epoch) / 10000000ULL);
}

int uwp_stat(const char* path, struct uwp_stat* result)
{
    if (!path || !*path || !result) {
        errno = EINVAL;
        return -1;
    }
    WCHAR wide[4096];
    if (!MultiByteToWideChar(CP_UTF8, 0, path, -1, wide, 4096)) {
        errno = GetLastError() == ERROR_INSUFFICIENT_BUFFER ? ENAMETOOLONG : EINVAL;
        return -1;
    }
    WIN32_FILE_ATTRIBUTE_DATA data;
    if (!GetFileAttributesExFromAppW(wide, GetFileExInfoStandard, &data)) {
        errno = uwp_errno_from_win32(GetLastError());
        return -1;
    }

    memset(result, 0, sizeof(*result));
    const int is_dir = (data.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) != 0;
    const int writable = (data.dwFileAttributes & FILE_ATTRIBUTE_READONLY) == 0;
    result->st_mode = is_dir ? _S_IFDIR : _S_IFREG;
    result->st_mode |= S_IRUSR | S_IRGRP | S_IROTH;
    if (writable) result->st_mode |= S_IWUSR | S_IWGRP | S_IWOTH;
    if (is_dir) result->st_mode |= S_IXUSR | S_IXGRP | S_IXOTH;
    result->st_nlink = 1;
    result->st_size = (int64_t)(((uint64_t)data.nFileSizeHigh << 32) | data.nFileSizeLow);
    result->st_atime = (int64_t)uwp_filetime_seconds(&data.ftLastAccessTime);
    result->st_mtime = (int64_t)uwp_filetime_seconds(&data.ftLastWriteTime);
    result->st_ctime = (int64_t)uwp_filetime_seconds(&data.ftCreationTime);
    result->st_blksize = 4096;
    return 0;
}

/* fstat has no path namespace to bypass: the descriptor already owns the
 * FromApp-created handle.  Use the UCRT's 64-bit descriptor query, then copy
 * into the port's 64-bit-size result type rather than the UCRT's 32-bit-size
 * POSIX struct stat. */
int uwp_fstat(int fd, struct uwp_stat* result)
{
    if (fd < 0 || !result) {
        errno = EINVAL;
        return -1;
    }
    struct _stat64 native;
    if (_fstat64(fd, &native) != 0)
        return -1;

    memset(result, 0, sizeof(*result));
    result->st_dev = (uint64_t)native.st_dev;
    result->st_ino = (uint64_t)native.st_ino;
    result->st_mode = native.st_mode;
    result->st_mode |= S_IRUSR | S_IRGRP | S_IROTH;
    if (native.st_mode & _S_IWRITE)
        result->st_mode |= S_IWUSR | S_IWGRP | S_IWOTH;
    if (S_ISDIR(native.st_mode))
        result->st_mode |= S_IXUSR | S_IXGRP | S_IXOTH;
    result->st_nlink = native.st_nlink;
    result->st_uid = native.st_uid;
    result->st_gid = native.st_gid;
    result->st_rdev = (uint64_t)native.st_rdev;
    result->st_size = (int64_t)native.st_size;
    result->st_atime = (int64_t)native.st_atime;
    result->st_mtime = (int64_t)native.st_mtime;
    result->st_ctime = (int64_t)native.st_ctime;
    result->st_blksize = 4096;
    return 0;
}

static int uwp_wide_path(const char* path, WCHAR* wide, size_t cap)
{
    if (!path || !*path || !wide || cap > 0x7FFFFFFFu) {
        errno = EINVAL;
        return 0;
    }
    if (!MultiByteToWideChar(CP_UTF8, 0, path, -1, wide, (int)cap)) {
        errno = GetLastError() == ERROR_INSUFFICIENT_BUFFER ? ENAMETOOLONG : EINVAL;
        return 0;
    }
    return 1;
}

char* uwp_getcwd(char* buffer, size_t size)
{
    if (!buffer || !size || size > 0x7FFFFFFFu) {
        errno = EINVAL;
        return NULL;
    }
    WCHAR wide[4096];
    const DWORD needed = GetCurrentDirectoryW(4096, wide);
    if (!needed) {
        errno = uwp_errno_from_win32(GetLastError());
        return NULL;
    }
    if (needed >= 4096) {
        errno = ERANGE;
        return NULL;
    }
    const int written = WideCharToMultiByte(CP_UTF8, 0, wide, -1,
                                            buffer, (int)size, NULL, NULL);
    if (!written) {
        errno = GetLastError() == ERROR_INSUFFICIENT_BUFFER ? ERANGE : EILSEQ;
        return NULL;
    }
    return buffer;
}

int uwp_disk_free_bytes(const char* path, uint64_t* out_bytes)
{
    WCHAR wide[4096];
    ULARGE_INTEGER available;
    if (!out_bytes || !uwp_wide_path(path, wide, 4096)) return -1;
    if (!GetDiskFreeSpaceExW(wide, &available, NULL, NULL)) {
        errno = uwp_errno_from_win32(GetLastError());
        return -1;
    }
    *out_bytes = (uint64_t)available.QuadPart;
    return 0;
}

int uwp_rename(const char* old_path, const char* new_path)
{
    WCHAR old_wide[4096], new_wide[4096];
    if (!uwp_wide_path(old_path, old_wide, 4096) ||
        !uwp_wide_path(new_path, new_wide, 4096)) return -1;

    WIN32_FILE_ATTRIBUTE_DATA source, destination;
    if (!GetFileAttributesExFromAppW(old_wide, GetFileExInfoStandard, &source)) {
        errno = uwp_errno_from_win32(GetLastError());
        return -1;
    }
    if (wcscmp(old_wide, new_wide) == 0) return 0;

    const int source_is_dir = (source.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) != 0;
    if (GetFileAttributesExFromAppW(new_wide, GetFileExInfoStandard, &destination)) {
        const int destination_is_dir = (destination.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) != 0;
        if (source_is_dir != destination_is_dir) {
            errno = source_is_dir ? ENOTDIR : EISDIR;
            return -1;
        }
        if (source_is_dir) {
            /* MoveFileFromAppW requires a new name not to exist and cannot
             * replace a directory.  There is no directory equivalent of
             * ReplaceFileFromAppW.  Refuse the replacement rather than
             * removing the destination and risking data loss if the move
             * then fails.  Save commits rename the old directory aside first. */
            errno = EEXIST;
            return -1;
        }
        /* ReplaceFileFromAppW takes the destination first: the file to be
         * replaced is new_path, and the file supplying the replacement is
         * old_path.  Passing them in rename() order would swap the files. */
        if (ReplaceFileFromAppW(new_wide, old_wide, NULL, 0, NULL, NULL)) return 0;
    } else {
        const DWORD destination_error = GetLastError();
        if (destination_error != ERROR_FILE_NOT_FOUND &&
            destination_error != ERROR_PATH_NOT_FOUND) {
            errno = uwp_errno_from_win32(destination_error);
            return -1;
        }
        /* A missing destination is the normal rename case for both files and
         * directories.  MoveFileFromAppW does not overwrite an existing name. */
        if (MoveFileFromAppW(old_wide, new_wide)) return 0;
    }
    errno = uwp_errno_from_win32(GetLastError());
    return -1;
}

int uwp_unlink(const char* path)
{
    WCHAR wide[4096];
    if (!uwp_wide_path(path, wide, 4096)) return -1;
    if (DeleteFileFromAppW(wide)) return 0;
    errno = uwp_errno_from_win32(GetLastError());
    return -1;
}

int uwp_rmdir(const char* path)
{
    WCHAR wide[4096];
    if (!uwp_wide_path(path, wide, 4096)) return -1;
    if (RemoveDirectoryFromAppW(wide)) return 0;
    errno = uwp_errno_from_win32(GetLastError());
    return -1;
}

/* POSIX remove(3) accepts either a file or an empty directory.  Query through
 * FromAppW first so the choice does not depend on the desktop CRT path
 * namespace. */
int uwp_remove(const char* path)
{
    WCHAR wide[4096];
    if (!uwp_wide_path(path, wide, 4096)) return -1;
    WIN32_FILE_ATTRIBUTE_DATA data;
    if (!GetFileAttributesExFromAppW(wide, GetFileExInfoStandard, &data)) {
        errno = uwp_errno_from_win32(GetLastError());
        return -1;
    }
    const BOOL ok = (data.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY)
        ? RemoveDirectoryFromAppW(wide) : DeleteFileFromAppW(wide);
    if (ok) return 0;
    errno = uwp_errno_from_win32(GetLastError());
    return -1;
}

/* ====================================================================
 * USB root probing + ...FromApp file opening
 * ====================================================================
 * Under UWP the app-local folder is always accessible, but the game's disc
 * (EBOOT.elf) and saves may live on a USB drive mounted by the Xbox Dev Mode
 * host. The AppContainer token does NOT grant the UCRT's fopen/open access
 * to USB drives, so those fail on a USB path. CreateFile2FromAppW is the
 * AppContainer-compatible open that CAN reach USB -- it returns a HANDLE that
 * _open_osfhandle wraps into an fd, which _fdopen turns into a FILE*.
 *
 * The shell calls uwp_fs_probe_usb() during setup to find a USB drive with
 * the game's folder; if found, PS3_VFS_ROOT / PS3_HDD0_ROOT point there,
 * with the LocalFolder as fallback. The filesystem sources then open via
 * uwp_fopen / uwp_open, which use CreateFile2FromAppW for both app-local and
 * USB paths. No desktop CRT retry is permitted.
 */

/* Check whether a path is reachable from the AppContainer token -- app-local
 * or a mounted USB drive. GetFileAttributesExFromAppW is the query form of
 * the same reachability. */
static int path_reachable_from_app(const char* narrow_path)
{
    if (!narrow_path)
        return 0;
    int wlen = MultiByteToWideChar(CP_UTF8, 0, narrow_path, -1, NULL, 0);
    if (wlen <= 0)
        return 0;
    WCHAR* wpath = (WCHAR*)malloc((size_t)wlen * sizeof(WCHAR));
    if (!wpath)
        return 0;
    MultiByteToWideChar(CP_UTF8, 0, narrow_path, -1, wpath, wlen);

    WIN32_FILE_ATTRIBUTE_DATA fdata;
    const BOOL ok = GetFileAttributesExFromAppW(wpath, GetFileExInfoStandard, &fdata);
    free(wpath);
    return ok && (fdata.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) != 0;
}

/* Probe USB drives (E:, F:, G:, ...) for a subfolder (e.g. "DemonsSouls").
 * Returns the full path (e.g. "E:\\DemonsSouls") in out_buf, or "" if none
 * found. The caller provides the fallback (LocalFolder) separately. */
void uwp_fs_probe_usb(const char* subdir, char* out_buf, size_t cap)
{
    if (!out_buf || cap == 0)
        return;
    out_buf[0] = '\0';

    if (!subdir || !*subdir)
        return;

    /* Try drive letters E through Z (USB drives on Xbox Dev Mode are typically
     * E: or later; C:/D: are system/optical). */
    for (WCHAR drive = L'E'; drive <= L'Z'; drive++) {
        char probe[512];
        snprintf(probe, sizeof probe, "%c:\\%s", (char)drive, subdir);

        if (!path_reachable_from_app(probe))
            continue;

        snprintf(out_buf, cap, "%c:\\%s", (char)drive, subdir);
        return;
    }
}

/* fopen that works for both app-local and USB paths. Tries CreateFile2FromAppW
 * first (AppContainer-compatible, reaches USB), wraps the HANDLE into a FILE*
 * via _open_osfhandle + _fdopen. There is deliberately no standard CRT fopen
 * fallback: a desktop namespace retry could bypass AppContainer policy. */
/* The FromApp path is required for D:\DevelopmentFiles as well as USB.
 * Never classify reachability by drive letter or silently retry desktop CRT. */
static HANDLE uwp_file_handle(const char* path, DWORD access, DWORD creation)
{
    WCHAR wide[4096];
    if (!path || !MultiByteToWideChar(CP_UTF8, 0, path, -1, wide, 4096)) {
        errno = EINVAL;
        ds_boot_log_c("[fs] ERROR invalid/oversized file path");
        return INVALID_HANDLE_VALUE;
    }
    HANDLE h = CreateFile2FromAppW(wide, access,
        FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE, creation, NULL);
    if (h == INVALID_HANDLE_VALUE) {
        DWORD err = GetLastError();
        errno = uwp_errno_from_win32(err);
        static LONG failures;
        if (InterlockedIncrement(&failures) <= 32)
            ds_boot_log_c("[fs] CreateFile2FromAppW path=%s access=0x%lX creation=%lu win32=%lu errno=%d",
                          path, access, creation, err, errno);
    }
    return h;
}

FILE* uwp_fopen(const char* path, const char* mode)
{
    if (!path || !mode || !*mode) { errno = EINVAL; return NULL; }
    DWORD access;
    DWORD creation;
    int oflags;
    switch (*mode) {
    case 'r': access = GENERIC_READ; creation = OPEN_EXISTING; oflags = _O_RDONLY; break;
    case 'w': access = GENERIC_WRITE; creation = CREATE_ALWAYS; oflags = _O_WRONLY; break;
    case 'a': access = FILE_APPEND_DATA; creation = OPEN_ALWAYS; oflags = _O_WRONLY | _O_APPEND; break;
    default: errno = EINVAL; return NULL;
    }
    if (strchr(mode, '+')) {
        access |= GENERIC_READ | GENERIC_WRITE;
        oflags = (oflags & ~_O_WRONLY) | _O_RDWR;
    }
    oflags |= strchr(mode, 'b') ? _O_BINARY : _O_TEXT;
    HANDLE h = uwp_file_handle(path, access, creation);
    if (h == INVALID_HANDLE_VALUE) return NULL;
    int fd = _open_osfhandle((intptr_t)h, oflags);
    if (fd < 0) {
        int err = errno; CloseHandle(h); errno = err;
        ds_boot_log_c("[fs] ERROR _open_osfhandle path=%s errno=%d", path, err);
        return NULL;
    }
    FILE* result = _fdopen(fd, mode);
    if (!result) {
        int err = errno; _close(fd); errno = err;
        ds_boot_log_c("[fs] ERROR _fdopen path=%s mode=%s errno=%d", path, mode, err);
    }
    return result;
}

int uwp_open(const char* path, int flags, ...)
{
    int mode = 0;
    va_list ap;
    va_start(ap, flags);
    if (flags & _O_CREAT) mode = va_arg(ap, int);
    va_end(ap);
    (void)mode; /* NTFS does not apply POSIX permission bits. */

    if (!path || !*path) { errno = EINVAL; return -1; }
    DWORD access = (flags & _O_ACCMODE) == _O_RDWR ? GENERIC_READ | GENERIC_WRITE :
                   (flags & _O_ACCMODE) == _O_WRONLY ? GENERIC_WRITE : GENERIC_READ;
    if (flags & _O_APPEND) access |= FILE_APPEND_DATA;
    /* Create/truncate operations need write access even when the resulting
     * descriptor is read-only. */
    if (flags & (_O_CREAT | _O_TRUNC)) access |= GENERIC_WRITE;
    DWORD creation = (flags & _O_CREAT) ? ((flags & _O_EXCL) ? CREATE_NEW :
                     (flags & _O_TRUNC) ? CREATE_ALWAYS : OPEN_ALWAYS) :
                     (flags & _O_TRUNC) ? TRUNCATE_EXISTING : OPEN_EXISTING;
    HANDLE h = uwp_file_handle(path, access, creation);
    if (h == INVALID_HANDLE_VALUE) return -1;
    /* _open_osfhandle accepts descriptor state, not CreateFile creation
     * dispositions.  Keep only the access/text/binary/append bits. */
    int crt_flags = flags & (_O_ACCMODE | _O_APPEND | _O_TEXT | _O_BINARY);
    if (!(crt_flags & (_O_TEXT | _O_BINARY))) crt_flags |= _O_BINARY; /* POSIX default */
    int result = _open_osfhandle((intptr_t)h, crt_flags);
    if (result < 0) {
        int err = errno; CloseHandle(h); errno = err;
        ds_boot_log_c("[fs] ERROR _open_osfhandle path=%s errno=%d", path, err);
    }
    return result;
}

/* Quiet existence probe for a regular file (the mods override check). Same route as uwp_open, but a miss is not
 * logged: the override asks for many paths that do not exist, and those misses are expected. Returns 1 when the
 * file opens for reading (a directory does not open without backup semantics), else 0. */
int uwp_probe_file(const char* path)
{
    WCHAR wide[4096];
    if (!path || !MultiByteToWideChar(CP_UTF8, 0, path, -1, wide, 4096)) return 0;
    HANDLE h = CreateFile2FromAppW(wide, GENERIC_READ,
        FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE, OPEN_EXISTING, NULL);
    if (h == INVALID_HANDLE_VALUE) return 0;
    CloseHandle(h);
    return 1;
}

/* --------------------------------------------------------------- POSIX time */

/*
 * usleep(3) over Sleep(2). A handful of runtime sources take their POSIX
 * branch under UWP (libs/system/cellSysutil.c's quit-wait loop,
 * libs/codec/cellVdec.c's idle-drain thread, libs/spurs/cellSpurs.c's join
 * spin) and those spell their pause usleep(); the UCRT has no such function
 * and <unistd.h> is this port's own. Sleep's granularity is the timer tick
 * (and on Xbox Dev Mode about a millisecond), which is what every one of
 * those call sites asks for: they are all "give the other thread a chance"
 * pauses of a millisecond or more, not sub-tick delays.
 */
int usleep(unsigned int usec)
{
    Sleep((DWORD)((usec + 999u) / 1000u));
    return 0;
}

/* ------------------------------------------------------------------- environ
 *
 * setenv / unsetenv are not in the UCRT; np_psnr.c takes the POSIX branch
 * under UWP and calls setenv. These are thin wrappers over the UCRT's
 * _putenv_s / _wputenv_s ecosystem, with the POSIX contract (overwrite must
 * be honoured -- this port only ever passes overwrite non-zero).
 */
int setenv(const char* name, const char* value, int overwrite)
{
    if (!name || !*name || strchr(name, '=')) {
        errno = EINVAL;
        return -1;
    }
    if (!overwrite && getenv(name))
        return 0;
    return _putenv_s(name, value ? value : "") == 0 ? 0 : -1;
}

int unsetenv(const char* name)
{
    if (!name || !*name || strchr(name, '=')) {
        errno = EINVAL;
        return -1;
    }
    return _putenv_s(name, "") == 0 ? 0 : -1;
}
