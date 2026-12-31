/*
 * UWP shim for <dirent.h>.
 *
 * The UCRT has no dirent API.  xbox/uwp_fs.c implements this interface with
 * FindFirstFileExFromAppW for the initial search and FindNextFileW/FindClose
 * for the resulting search handle.  The FromApp entry point is required for
 * paths outside the package's ordinary file namespace; desktop CRT fallback
 * is deliberately not used.
 *
 * Win32 does not guarantee that a wildcard search returns "." and "..", or
 * their order.  The shim synthesizes those two POSIX entries and suppresses
 * duplicates from the native search so callers see deterministic behavior.
 * Names that cannot be represented as a NUL-terminated UTF-8 string in the
 * fixed-size d_name buffer are skipped rather than truncated in the middle of
 * a multibyte sequence.  d_type is informational; callers may stat the entry.
 */
#pragma once

#include <sys/types.h>

/* The DT_* constants, which the UCRT does not define. Only used to fill
 * d_type; the values are the POSIX ones. */
#ifndef DT_UNKNOWN
#  define DT_UNKNOWN 0
#endif
#ifndef DT_FIFO
#  define DT_FIFO 1
#endif
#ifndef DT_CHR
#  define DT_CHR  2
#endif
#ifndef DT_DIR
#  define DT_DIR  4
#endif
#ifndef DT_BLK
#  define DT_BLK  6
#endif
#ifndef DT_REG
#  define DT_REG  8
#endif
#ifndef DT_LNK
#  define DT_LNK 10
#endif
#ifndef DT_SOCK
#  define DT_SOCK 12
#endif

#ifdef __cplusplus
extern "C" {
#endif

typedef struct DIR DIR;

struct dirent
{
    long           d_ino;       /* inode (not populated by the UWP shim) */
    unsigned char  d_type;      /* DT_REG / DT_DIR from the find data */
    char           d_name[256]; /* file name (the field callers read) */
};

DIR*           opendir(const char* path);
struct dirent* readdir(DIR* dirp);
void           rewinddir(DIR* dirp);
int            closedir(DIR* dirp);

#ifdef __cplusplus
}
#endif
