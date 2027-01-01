/*
 * UWP shim for <unistd.h>
 *
 * MSVC's UCRT ships no POSIX <unistd.h>, and the filesystem sources
 * (ps3recomp/libs/filesystem/cellFs.c, libs/filesystem/cellFsUtility.c,
 * libs/system/cellGame.c, libs/network/sceNpTrophy.c,
 * ps3recomp/runtime/ppu/ppu_fs.cpp) take their POSIX branch under
 * PS3RECOMP_UWP. This shim supplies exactly what those branches use.
 *
 * What the UCRT already provides, and is therefore pulled in rather than
 * reimplemented:
 *
 *   open / read / write / lseek / close / eof
 *       <io.h>  (the _open family, declared under their POSIX names)
 *   getcwd
 *       read-only xbox/uwp_fs.c adapter for absolute config-path formation;
 *       no access/chdir route or process-wide directory mutation is provided
 *   O_RDONLY / O_WRONLY / O_RDWR / O_CREAT / O_TRUNC / O_APPEND / O_EXCL /
 *   O_BINARY
 *       <fcntl.h>
 *   struct stat / stat / fstat / _stat64 / S_IFDIR / S_IFREG / S_IFMT
 *       <sys/stat.h>
 *   off_t, _off_t, ino_t
 *       <sys/types.h>
 *   _mkdir
 *       <direct.h>
 *   FILE / remove / rename / fdopen
 *       <stdio.h>
 *
 * What the UCRT does NOT provide, and this port does (xbox/uwp_fs.c):
 *
 *   fseeko / ftello       _fseeki64 / _ftelli64 wrappers
 *   truncate              path-based; _open + _chsize_s
 *   ftruncate             fd-based;   _chsize_s on _fileno(stream)
 *   mkdir(path, mode)     see the note below -- the one case where a name the
 *                         UCRT *does* declare has to be taken over
 *   fileno                <stdio.h> declares it only when the non-ANSI names
 *                         are on; declared here so nothing depends on that
 *
 * The mkdir() problem, and why it is solved with a macro rather than a
 * declaration: <direct.h> declares
 *
 *     int __cdecl mkdir(char const* _Path);        // ONE argument
 *
 * because that is the UCRT's non-ANSI spelling of _mkdir. The POSIX callers
 * here spell it with the mode (cellFs.c's HOST_MKDIR(p) is mkdir(p, 0755),
 * cellFsUtility.c's mkdir_p(path, mode), ppu_fs.cpp's mkdir((p), 0777),
 * cellGame.c and sceNpTrophy.c likewise), and a second declaration with a
 * different prototype is ill-formed C. So the UCRT's name is moved aside
 * (uwp_mkdir_1arg) before this header declares the two-argument shim, and
 * every mkdir( ... ) in a translation unit that includes this header reaches
 * xbox/uwp_fs.c's uwp_mkdir(path, mode), which honours the mode and reports
 * POSIX errno. Nothing in this port used the one-argument form; the alias
 * exists so a future call site can ask for it explicitly.
 *
 * The S_IS* classifiers: the UCRT's <sys/stat.h> defines the S_IF* type bits
 * but not the S_IS* macros the POSIX callers use, and it has no S_IFLNK at all
 * (NTFS links are not reported by _stat). They are supplied here.
 *
 * This header is only ever found under PS3RECOMP_UWP (the UWP build puts
 * xbox/uwp_include on the include path); desktop builds use the real
 * MinGW/MSVC/clang POSIX headers and never see it.
 */
#pragma once

#include <sys/types.h>   /* off_t, _off_t (long: 32-bit on Windows) */
#include <stdint.h>      /* int64_t for the 64-bit truncation adapters */
#include <sys/stat.h>    /* struct stat, stat, fstat, _stat64, S_IFMT/S_IFDIR/S_IFREG */
#include <stdio.h>       /* FILE, fclose, remove, rename, fdopen; fileno below */
#include <io.h>          /* _open/_read/_write/_lseek/_close, _chsize_s */
#include <fcntl.h>       /* _O_* and the POSIX O_* names */
#include <process.h>     /* _getpid */
#include <direct.h>      /* _mkdir, and the UCRT's one-argument mkdir() */

/* UCRT defines the individual access values but not the POSIX mask. */
#ifndef _O_ACCMODE
#  define _O_ACCMODE (_O_RDONLY | _O_WRONLY | _O_RDWR)
#endif
#ifndef O_ACCMODE
#  define O_ACCMODE _O_ACCMODE
#endif

/*
 * Move the UCRT's one-argument mkdir() aside, then let `mkdir` be the
 * two-argument POSIX shim. The token in the UCRT's own declaration is a macro
 * now, but that declaration has already been parsed by <direct.h> above, so
 * the object file still calls _mkdir for it; nothing here redeclares it.
 */
#ifndef UWP_MKDIR_IS_SHIM
#  define UWP_MKDIR_IS_SHIM 1
#  ifndef uwp_mkdir_1arg
#    define uwp_mkdir_1arg _mkdir
#  endif
#  define mkdir uwp_mkdir
#endif

/*
 * S_IFLNK is absent from the UCRT (it has S_IFDIR/S_IFCHR/S_IFIFO/S_IFREG
 * only). Define it so the POSIX-mode classifier code compiles; _stat never
 * reports it, so the branch is unreachable on this host, which is the correct
 * behaviour: an AppContainer process cannot create a symlink either.
 */
#ifndef S_IFLNK
#  define S_IFLNK 0xA000
#endif

#ifndef S_IFMT
#  define S_IFMT _S_IFMT
#endif
#ifndef S_IFDIR
#  define S_IFDIR _S_IFDIR
#endif
#ifndef S_IFREG
#  define S_IFREG _S_IFREG
#endif
#ifndef S_IFCHR
#  define S_IFCHR _S_IFCHR
#endif
#ifndef S_IFIFO
#  define S_IFIFO _S_IFIFO
#endif
#ifndef S_IFBLK
#  define S_IFBLK 0x6000
#endif
#ifndef S_IFSOCK
#  define S_IFSOCK 0xC000
#endif

/*
 * POSIX permission bits. The UCRT has the _S_IREAD/_S_IWRITE/_S_IEXEC subset
 * only; cellFs.c classifies the host mode with the full POSIX set
 * (owner/group/other), so build that set here. The values are the POSIX ones
 * so the classification means what it says on every other host.
 */
#ifndef F_OK
#  define F_OK 0
#endif
#ifndef X_OK
#  define X_OK 1
#endif
#ifndef W_OK
#  define W_OK 2
#endif
#ifndef R_OK
#  define R_OK 4
#endif

#ifndef S_IRUSR
#  define S_IRUSR 0x0100   /* read, owner */
#endif
#ifndef S_IWUSR
#  define S_IWUSR 0x0080   /* write, owner */
#endif
#ifndef S_IXUSR
#  define S_IXUSR 0x0040   /* execute/search, owner */
#endif
#ifndef S_IRGRP
#  define S_IRGRP (S_IRUSR >> 3)
#endif
#ifndef S_IWGRP
#  define S_IWGRP (S_IWUSR >> 3)
#endif
#ifndef S_IXGRP
#  define S_IXGRP (S_IXUSR >> 3)
#endif
#ifndef S_IROTH
#  define S_IROTH (S_IRGRP >> 3)
#endif
#ifndef S_IWOTH
#  define S_IWOTH (S_IWGRP >> 3)
#endif
#ifndef S_IXOTH
#  define S_IXOTH (S_IXGRP >> 3)
#endif

#ifndef S_ISDIR
#  define S_ISDIR(m)  (((m) & S_IFMT) == S_IFDIR)
#endif
#ifndef S_ISLNK
#  define S_ISLNK(m)  (((m) & S_IFMT) == S_IFLNK)
#endif
#ifndef S_ISREG
#  define S_ISREG(m)  (((m) & S_IFMT) == S_IFREG)
#endif
#ifndef S_ISSOCK
#  define S_ISSOCK(m) (((m) & S_IFMT) == S_IFSOCK)
#endif
#ifndef S_ISFIFO
#  define S_ISFIFO(m) (((m) & S_IFMT) == S_IFIFO)
#endif
#ifndef S_ISBLK
#  define S_ISBLK(m)  (((m) & S_IFMT) == S_IFBLK)
#endif
#ifndef S_ISCHR
#  define S_ISCHR(m)  (((m) & S_IFMT) == S_IFCHR)
#endif

#ifdef __cplusplus
extern "C" {
#endif

/* UCRT off_t is 32-bit on Windows.  Route the POSIX names to 64-bit UCRT
 * operations instead of exposing a narrowing off_t signature.  The macros
 * are function-like so they do not rewrite type names or declarations. */
#define fseeko(stream, offset, whence) \
    _fseeki64((stream), (int64_t)(offset), (whence))
#define ftello(stream) _ftelli64((stream))

/* The PS3 APIs carry 64-bit sizes even though UCRT off_t is 32-bit. */
int    uwp_truncate(const char* path, int64_t length);
int    uwp_ftruncate(int fd, int64_t length);
#define truncate(path, length) uwp_truncate((path), (int64_t)(length))
#define ftruncate(fd, length) uwp_ftruncate((fd), (int64_t)(length))

/*
 * The two-argument POSIX mkdir (the name is macro-mapped to uwp_mkdir above).
 * Spells the definition in xbox/uwp_fs.c, where the mode is turned into a
 * directory and the AppContainer-compatible creation path is taken.
 */
int    uwp_mkdir(const char* path, int mode);

/*
 * fileno: <stdio.h> declares it only under the non-ANSI names, and the shim's
 * ftruncate needs it. Declared here so the shape is fixed once. It is a macro
 * in the shim, not a function: _fileno is what <stdio.h> actually declares
 * outside <io.h>, and re-declaring the same signature in a second header is
 * how the mkdir conflict above happened.
 */
#define fileno _fileno

/* The UCRT exposes the underscore spellings.  The runtime's POSIX branch uses
 * the other names, so map the complete small family rather than leaving a
 * mixture of CRT and FromApp-backed descriptors.  These are function-like
 * routes; no structure or declaration is rewritten. */
#ifdef _WIN32
#  ifndef close
#    define close(fd) _close(fd)
#  endif
#  ifndef read
#    define read(fd, buffer, count) _read((fd), (buffer), (count))
#  endif
#  ifndef write
#    define write(fd, buffer, count) _write((fd), (buffer), (count))
#  endif
#  ifndef lseek
#    define lseek(fd, offset, whence) _lseeki64((fd), (int64_t)(offset), (whence))
#  endif
#  ifndef fdopen
#    define fdopen(fd, mode) _fdopen((fd), (mode))
#  endif
  char* uwp_getcwd(char* buffer, size_t size);
#  ifndef getcwd
#    define getcwd(buffer, size) uwp_getcwd((buffer), (size))
#  endif
#  ifndef eof
#    define eof(fd) _eof(fd)
#  endif
#endif

/* open is supplied by uwp_fs.h as well; declaring it here keeps translation
 * units that include only this POSIX shim from accidentally using the UCRT's
 * path-based _open. */
int uwp_open(const char* path, int flags, ...);
#ifndef open
#  define open uwp_open
#endif

#ifdef __cplusplus
}
#endif

/* getpid: the UCRT spells it _getpid (<process.h>). */
#ifndef getpid
#  define getpid _getpid
#endif

/*
 * These three are DEFINED in a C file (xbox/uwp_fs.c) and also declared in
 * uwp_fs.h inside that header's own extern "C" block. Declaring them here at
 * C++ linkage made them "a different language linkage" to that C definition,
 * so a C++ TU that sees both headers (ppu_fs.cpp) would not compile.
 */
#ifdef __cplusplus
extern "C" {
#endif

/*
 * usleep(3). Declared, not macro'd: xbox/uwp_fs.c defines it (rounding up to
 * whole milliseconds, which is what every call site in this tree wants -- they
 * are all "yield to the other thread for a tick" pauses). A macro here would
 * both shadow that definition inside uwp_fs.c and stop working the moment a
 * caller takes its address.
 */
#ifndef UWP_USLEEP_DECLARED
#  define UWP_USLEEP_DECLARED 1
int usleep(unsigned int usec);
#endif

/* setenv/unsetenv: implemented in xbox/uwp_fs.c over _putenv_s; np_psnr.c
 * takes the POSIX branch under UWP and calls them. */
#ifndef UWP_SETENV_DECLARED
#  define UWP_SETENV_DECLARED 1
int setenv(const char* name, const char* value, int overwrite);
int unsetenv(const char* name);
#endif

#ifdef __cplusplus
}
#endif
