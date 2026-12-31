/*
 * xbox/uwp_fs.h -- AppContainer filesystem adapters.
 *
 * All path-based operations in the UWP runtime go through CreateFile2FromAppW
 * and the other FromAppW file APIs.  The desktop CRT is not a fallback for a
 * USB or DevelopmentFiles path.
 *
 * uwp_stat uses its own 64-bit result type.  The UCRT's POSIX struct stat has
 * a 32-bit st_size (stat64i32), which cannot represent the large PS3 files
 * this port has to inspect.  Callers select IF2_STAT_T from if2_host_stat.h;
 * no object-like `stat` macro is used, so `struct stat` declarations remain
 * valid C and C++.
 */
#pragma once

#include <stddef.h>
#include <stdint.h>
#include <stdio.h>
#include <sys/types.h>
#include <sys/stat.h>

/* glibc may expose these as macros for st_*tim fields.  The UWP result type
 * deliberately has plain scalar timestamps, just like the UCRT type. */
#ifdef st_atime
#  undef st_atime
#endif
#ifdef st_mtime
#  undef st_mtime
#endif
#ifdef st_ctime
#  undef st_ctime
#endif

struct uwp_stat
{
    uint64_t st_dev;
    uint64_t st_ino;
    unsigned short st_mode;
    short st_nlink;
    short st_uid;
    short st_gid;
    uint64_t st_rdev;
    int64_t st_size;
    int64_t st_atime;
    int64_t st_mtime;
    int64_t st_ctime;
    int64_t st_blksize;
};

#ifdef __cplusplus
extern "C" {
#endif

void uwp_fs_probe_usb(const char* subdir, char* out_buf, size_t cap);
FILE* uwp_fopen(const char* path, const char* mode);
/* The optional third argument is the mode only when _O_CREAT is present.
 * Keeping it variadic lets both open(path, flags) and open(path, flags, mode)
 * call sites use the same FromApp implementation. */
int uwp_open(const char* path, int flags, ...);
int uwp_stat(const char* path, struct uwp_stat* result);
int uwp_fstat(int fd, struct uwp_stat* result);
char* uwp_getcwd(char* buffer, size_t size);
int uwp_rename(const char* old_path, const char* new_path);
int uwp_unlink(const char* path);
int uwp_rmdir(const char* path);
int uwp_remove(const char* path);
int uwp_mkdir(const char* path, int mode);
/* 64-bit truncation entry points.  UCRT off_t is 32-bit on Windows, while
 * the PS3 filesystem APIs accept 64-bit file sizes. */
int uwp_truncate(const char* path, int64_t length);
int uwp_ftruncate(int fd, int64_t length);
int uwp_probe_file(const char* path);
/* Query free space without the desktop A-path/CRT namespace.  Returns 0 on
 * success and stores bytes available to the caller in out_bytes. */
int uwp_disk_free_bytes(const char* path, uint64_t* out_bytes);

int usleep(unsigned int usec);
int setenv(const char* name, const char* value, int overwrite);
int unsetenv(const char* name);

#ifdef __cplusplus
} /* extern "C" */
#endif

#if defined(PS3RECOMP_UWP)
/* Pull in the declarations before installing the routes.  In particular,
 * <direct.h> declares the one-argument UCRT mkdir before the POSIX two-
 * argument route is installed. */
#  if defined(_WIN32)
#    include <io.h>
#    include <direct.h>
#    include "uwp_include/unistd.h"
#    include "uwp_include/dirent.h"
#  else
/* Useful for host syntax checks of the UWP branches.  These are the host's
 * declarations; the route macros below still select the UWP adapters. */
#    include <unistd.h>
#    include <dirent.h>
#  endif

/* Function-like routes do not rewrite type names such as struct stat.  Stat
 * and fstat are intentionally not routed here: their result type is selected
 * explicitly by IF2_STAT_T/IF2_FSTAT so a 64-bit result cannot be mistaken for
 * the UCRT's 32-bit-size layout. */
#  ifdef fopen
#    undef fopen
#  endif
#  define fopen(path, mode) uwp_fopen((path), (mode))
#  ifdef rename
#    undef rename
#  endif
#  define rename(old_path, new_path) uwp_rename((old_path), (new_path))
#  ifdef unlink
#    undef unlink
#  endif
#  define unlink(path) uwp_unlink(path)
#  ifdef rmdir
#    undef rmdir
#  endif
#  define rmdir(path) uwp_rmdir(path)
#  ifdef remove
#    undef remove
#  endif
#  define remove(path) uwp_remove(path)
#  ifdef mkdir
#    undef mkdir
#  endif
#  define mkdir(path, mode) uwp_mkdir((path), (mode))
/* uwp_open is variadic, so an object-like alias supports both two- and
 * three-argument calls without a non-portable variadic-macro extension. */
#  ifdef open
#    undef open
#  endif
#  define open uwp_open
#endif
