/*
 * Host stat spelling shared by the filesystem adapters.
 *
 * The UCRT's POSIX stat() uses a 32-bit st_size (stat64i32), while PS3 files
 * and disc images can exceed 2 GiB.  UWP therefore uses uwp_stat's own
 * 64-bit result type instead of casting a native struct stat.  Desktop keeps
 * the translation unit's existing stat spelling; sys_fs.c's desktop _stat64
 * compatibility macro still applies when these macros are expanded.
 */
#pragma once

#include <sys/stat.h>
#include <stdio.h>
#include <stdint.h>
#include <limits.h>
#include <errno.h>

/* Large PS3 files must not pass through the UCRT's 32-bit long/off_t stream
 * interface.  The checked POSIX fallback also rejects an offset that cannot
 * be represented by long instead of truncating it. */
static inline int if2_host_seek64(FILE* stream, int64_t offset, int whence)
{
#if defined(_WIN32)
    return _fseeki64(stream, offset, whence);
#else
    if (offset < (int64_t)LONG_MIN || offset > (int64_t)LONG_MAX) {
        errno = EINVAL;
        return -1;
    }
    return fseek(stream, (long)offset, whence);
#endif
}

static inline int64_t if2_host_tell64(FILE* stream)
{
#if defined(_WIN32)
    return (int64_t)_ftelli64(stream);
#else
    return (int64_t)ftell(stream);
#endif
}

#ifdef PS3RECOMP_UWP
#  include "uwp_fs.h"
#  define IF2_STAT_T struct uwp_stat
#  define IF2_STAT(path, result) uwp_stat((path), (result))
#  define IF2_FSTAT(fd, result) uwp_fstat((fd), (result))
#else
#  define IF2_STAT_T struct stat
#  define IF2_STAT(path, result) stat((path), (result))
#  define IF2_FSTAT(fd, result) fstat((fd), (result))
#endif

#if !defined(_WIN32)
#include <sys/types.h>
#include <unistd.h>

/* POSIX off_t is not necessarily 64-bit on every host.  Reject an
 * unrepresentable length rather than silently truncating it. */
static inline int if2_host_truncate64(const char* path, uint64_t length)
{
    if (length > (uint64_t)INT64_MAX) { errno = EINVAL; return -1; }
    const off_t converted = (off_t)length;
    if (converted < 0 || (uint64_t)converted != length) { errno = EINVAL; return -1; }
    return truncate(path, converted);
}

static inline int if2_host_ftruncate64(int fd, uint64_t length)
{
    if (length > (uint64_t)INT64_MAX) { errno = EINVAL; return -1; }
    const off_t converted = (off_t)length;
    if (converted < 0 || (uint64_t)converted != length) { errno = EINVAL; return -1; }
    return ftruncate(fd, converted);
}
#endif
