/*
 * ps3recomp - save-state slot files: the P3SS v1 container (engine design 5.1,
 * 5.4; milestone M5)
 *
 * A SAVE captures the game into an IMAGE in RAM (ss_state.h). This file puts
 * an image on disk and reads it back: what a slot file is, nothing else --
 * which slot, when and why is runtime/savestate/ss_slots.c.
 *
 * LAYOUT (little-endian, our own format):
 *   [ header: 4096 bytes, never compressed -- the window menu reads only this ]
 *     magic "P3SS\r\n\x1a\n", format version 1, header size, file size,
 *     CRC32C of the header (with that field 0), the game (title id, disc
 *     version, the EBOOT's SHA-1), the build (layout hash, SPU image table
 *     hash, continuation hash, build id), the display configuration, the
 *     metadata (created, play time, guest time, flips, game mode, mission
 *     text, label, slot) and the SECTION TABLE (p3ss_sec, up to 64)
 *   [ the image's metadata: its ss_img_hdr, section table and chunk table,
 *     exactly as ss_state.c made them (they carry their own CRC32C) ]
 *   [ per section: its chunks, then its CHUNK TABLE (p3ss_chunk per chunk) ]
 * Image sections are the image's, one for one and in its order; FILE
 * sections (P3SS_SF_FILE) exist only in the file -- THMB, the thumbnail PNG.
 * A chunk is up to 1 MB of raw section bytes compressed on its own (XPRESS_
 * HUFF or XPRESS through the Windows Compression API, raw mode, cabinet.dll:
 * an OS component), or stored as is ('none') when that would not save 2%.
 * Every chunk carries the CRC32C of its RAW bytes -- the same value as the
 * image's own chunk table, so an image read back is byte for byte the one
 * that was captured.
 *
 * WRITING (ss_file_write) runs outside any stop, on the caller's thread with
 * worker threads compressing ahead of it: <path>.tmp, FlushFileBuffers, the
 * old file renamed to <path>.bak, then <path>.tmp moved over <path>
 * (MOVEFILE_REPLACE_EXISTING | MOVEFILE_WRITE_THROUGH). A crash mid-save
 * leaves the old slot (or its .bak) as it was.
 *
 * READING (ss_file_load): the header and its CRC; the compatibility checks
 * (ss_file_check_compat, design 5.4) -- so a file the running build cannot
 * load is refused before anything is decompressed, let alone stopped; then
 * the file mapped, every chunk decompressed on worker threads straight into
 * an in-RAM raw image (the layout ss_image_parse reads) with its CRC
 * checked, and the image parsed: an ss_image the M4c LOAD takes
 * (ss_request.image, flag SS_RQ_CRC_CHECKED).
 *
 * REFUSALS, each with a user-facing reason (and a short one for the menu):
 * not a save state / damaged (magic, version, a CRC, a bound, a truncated
 * file); another game (title id); another version of the game (the EBOOT's
 * SHA-1); another build whose data this build reads differently (an unknown
 * mandatory section, a section whose version or layout differs, a section
 * this build needs and the file lacks, the SPU image table).
 * THE BUILD POLICY (M7b, engine design 5.4): a state made by ANOTHER BUILD of
 * the port (another build id) for the same EBOOT, which passes every check
 * above, is accepted with a warning -- SS_COMPAT_OTHER_BUILD in *warn
 * (ss_file_check_compat_ex, ss_file_image.compat_warn): the menu tags it
 * "(older build)" and the load says so. ss_file_identity.check_build = 1
 * (savestates.ini build_check = 1) refuses it instead, the first vertical
 * slice's rule. A return address with no continuation in this build, or a
 * wait kind it cannot resume, is the LOAD's own check (sys_ppu_thread.c,
 * before its stop: the game is never lost to it). Windows only (the
 * Compression API, file mapping); other hosts get SS_E_STATE.
 */
#ifndef PS3RECOMP_SS_FILE_H
#define PS3RECOMP_SS_FILE_H

#include <stddef.h>
#include <stdint.h>

#include "ss_state.h"

#ifdef __cplusplus
extern "C" {
#endif

#define P3SS_MAGIC      "P3SS\r\n\x1a\n"
#define P3SS_VERSION    1u
#define P3SS_HDR_SIZE   4096u
#define P3SS_SEC_MAX    64
#define P3SS_THMB       SS_FOURCC('T', 'H', 'M', 'B')

enum { P3SS_CODEC_NONE = 0, P3SS_CODEC_XPRESS = 1, P3SS_CODEC_XPRESS_HUFF = 2, P3SS_CODEC__N };
const char* ss_file_codec_name(int codec);       /* "none", "xpress", "xpress_huff" */
int         ss_file_codec_parse(const char* s);  /* the same names; -1 unknown */

/* p3ss_sec.flags: the image's SS_SEC_* in the low bits, and */
#define P3SS_SF_FILE 0x10000u   /* a section of the file only (THMB), not of the image */

typedef struct p3ss_sec {                /* 56 bytes */
    uint32_t fourcc, version;
    uint64_t layout_hash;                /* the section's (ss_section_layout_hash), checked */
    uint64_t offset;                     /* its chunk table in the file */
    uint64_t stored;                     /* its bytes in the file: chunks + chunk table */
    uint64_t raw;                        /* its raw size */
    uint32_t codec;                      /* the codec its chunks were offered (a chunk may be 'none') */
    uint32_t crc32c;                     /* CRC32C of its chunk table */
    uint32_t flags;                      /* SS_SEC_* | P3SS_SF_* */
    uint32_t nchunks;
} p3ss_sec;
typedef struct p3ss_chunk {              /* 24 bytes */
    uint64_t off;                        /* its stored bytes in the file */
    uint32_t stored, raw;                /* sizes */
    uint32_t crc32c;                     /* CRC32C of the RAW bytes */
    uint32_t codec;                      /* P3SS_CODEC_* */
} p3ss_chunk;

/* Game modes (p3ss_hdr.game_mode; the title's describe hook names them). */
enum { P3SS_MODE_UNKNOWN = 0, P3SS_MODE_GAMEPLAY, P3SS_MODE_PAUSE_MENU, P3SS_MODE_TITLE_MENU,
       P3SS_MODE_MOVIE, P3SS_MODE_POLYCUT, P3SS_MODE_LOADING, P3SS_MODE__N };
const char* ss_file_mode_name(uint32_t mode);    /* "gameplay", "pause menu", ... */

typedef struct p3ss_hdr {
    char     magic[8];
    uint32_t format_version, header_size;
    uint64_t file_size;
    uint32_t header_crc32c;              /* over the 4096 bytes with this field 0 */
    uint32_t flags;
    /* the game */
    char     title_id[12];               /* "BCUS98125" */
    char     disc_ver[8];                /* "02.00", or the update's "01.04" */
    uint8_t  eboot_sha1[20];             /* of the EBOOT the build runs (all zero: unknown) */
    /* the build */
    uint64_t layout_hash;                /* the image's (every section's field lists) */
    uint64_t spu_table_hash;             /* the SPU image table (SPUC's image_table) */
    uint64_t cont_hash;                  /* the saving build's continuation set (informational) */
    char     build_id[64];               /* checked: the first vertical slice loads its own build's states */
    /* the display configuration the state was taken with (design 5.6; informational) */
    double   aspect;                     /* the content aspect (0: stock 16:9) */
    uint8_t  hud, lod, fmv, pad1[5];
    double   guest_time_scale;
    /* metadata (design 5.5) */
    uint64_t created_unix_ms;
    int32_t  tz_min;                     /* the saving PC's offset from UTC, minutes */
    uint32_t pad2;
    uint64_t play_time_ms;               /* wall time of play, stops excluded (TIME) */
    uint64_t guest_time_ns;              /* the guest clock at the capture (TIME) */
    uint32_t flip_count, game_mode;      /* P3SS_MODE_* */
    char     mission[96];                /* UTF-8: "3. Forward Momentum", "Prologue - approach" */
    char     label[64];                  /* a user's label (later: "Rename slot...") */
    uint32_t slot;                       /* 0 quick, 1..10, 11 the undo point (SS_UI_UNDO); ~0 none */
    /* the image */
    uint32_t img_nsections, img_nchunks;
    uint32_t chunk_bytes;                /* SS_CHUNK_BYTES */
    uint64_t img_meta_off, img_meta_size;   /* its ss_img_hdr + tables, at this offset in the file */
    uint64_t img_data_off, img_data_size;   /* the raw image's data region (ss_img_hdr) */
    uint32_t codec;                      /* the codec asked for */
    /* timings of the save (informational) */
    uint32_t pause_us, write_ms;
    uint32_t nsections;                  /* entries of sec[] */
    p3ss_sec sec[P3SS_SEC_MAX];          /* at offset 448 */
    uint8_t  reserved[P3SS_HDR_SIZE - 448 - P3SS_SEC_MAX * 56];
} p3ss_hdr;

/* What the header says besides the image (the slot glue fills it). */
typedef struct ss_file_meta {
    char     title_id[12], disc_ver[8];
    uint8_t  eboot_sha1[20];
    uint64_t spu_table_hash, cont_hash;  /* spu 0: read from the image's SPUC (image_table) */
    char     build_id[64];
    double   aspect, guest_time_scale;
    uint8_t  hud, lod, fmv;
    uint64_t created_unix_ms;            /* 0: the image's */
    int32_t  tz_min;
    uint64_t play_time_ms, guest_time_ns;   /* 0: TIME's */
    uint32_t flip_count, game_mode;      /* flip 0: TIME's */
    char     mission[96], label[64];
    uint32_t slot;
    uint32_t pause_us;
} ss_file_meta;

/* What this build is, for the compatibility checks. Empty / zero members
 * are not checked (unknown here). */
typedef struct ss_file_identity {
    char     title_id[12], disc_ver[8];
    uint8_t  eboot_sha1[20];
    int      have_sha1;
    char     build_id[64];
    uint64_t spu_table_hash;             /* 0: unknown */
    int      check_build;                /* 1: refuse another build id (savestates.ini build_check = 1);
                                          * 0: accept it with SS_COMPAT_OTHER_BUILD (the M7b policy) */
} ss_file_identity;

/* Warnings of a header that passed the checks (ss_file_check_compat_ex). */
#define SS_COMPAT_OTHER_BUILD 0x1u       /* made by another build of the port, for the same EBOOT */

typedef struct ss_file_stats {
    uint64_t raw_bytes, file_bytes;      /* image bytes in, file bytes out (or the reverse) */
    uint32_t chunks, stored_none;        /* chunks; of them stored uncompressed */
    int      threads;
    double   ms_total, ms_codec, ms_io, ms_wait_thumb;   /* wall; codec busy (summed over threads); I/O */
    double   ratio;                      /* file / raw */
} ss_file_stats;

/* The thumbnail (or any late file section) a write asks for after the
 * image's sections are on disk: return 1 with *png / *n (kept until the
 * write returns), or 0 for none. May wait. */
typedef int (*ss_file_late_fn)(void* user, const void** png, size_t* n);

typedef struct ss_file_wopts {
    int             codec;               /* P3SS_CODEC_* */
    int             threads;             /* compressing workers (0: half the CPUs, at most 6) */
    int             below_normal;        /* workers at THREAD_PRIORITY_BELOW_NORMAL (the game runs on) */
    ss_file_late_fn thumb;               /* NULL: no THMB */
    void*           thumb_user;
    int             keep_bak;            /* rename an existing file to <path>.bak first (1) */
} ss_file_wopts;

/* Write a sealed image to path (the .tmp / .bak / rename dance above).
 * Returns 0, or an SS_E_* with why. Any thread; allocates. */
int ss_file_write(const char* path, const ss_image* img, const ss_file_meta* meta, const ss_file_wopts* o,
                  ss_file_stats* st, char* why, size_t why_n);

/* The 4096-byte header: magic, version, size, CRC (0 / SS_E_CORRUPT /
 * SS_E_IO with why; *short_why a few words for the menu: "damaged",
 * "not a save state"). */
int ss_file_read_header(const char* path, p3ss_hdr* h, char* why, size_t why_n, const char** short_why);
/* Check a header that read fine (ss_file_parse_header) against this build:
 * 0, or SS_E_LAYOUT / SS_E_STATE with a user-facing why ("made by another
 * build: section XXXX (...) is laid out differently (...)"), and a short
 * reason for the menu ("another build: layout changed"). Sections are
 * checked against the ones this build registers (ss_state.h): an unknown
 * mandatory one, a different version or layout hash refuses with its
 * fourcc, a mandatory one the file lacks with its fourcc; then the SPU
 * table. Another build id refuses ("made by another build") only with
 * id->check_build; else it is the warning SS_COMPAT_OTHER_BUILD in *warn
 * (may be NULL; 0 when there is none, or on a refusal). */
int ss_file_check_compat_ex(const p3ss_hdr* h, const ss_file_identity* id, char* why, size_t why_n,
                            const char** short_why, uint32_t* warn);
int ss_file_check_compat(const p3ss_hdr* h, const ss_file_identity* id, char* why, size_t why_n,
                         const char** short_why);
/* Which of two build ids ("<text> | <PE link stamp>-<image size>") was
 * linked first, by their link stamps: -1 a is older than b, 1 a is newer,
 * 0 the same stamp or one that cannot be read. */
int ss_file_build_order(const char* a, const char* b);
/* The same header checks on 4096 bytes already in memory. */
int ss_file_parse_header(const void* buf, uint64_t file_size, p3ss_hdr* h, char* why, size_t why_n,
                         const char** short_why);

/* A slot file read back: the raw image (ss_image_parse'd, every chunk's CRC
 * checked) and the file's thumbnail (if any). Free with ss_file_image_free
 * once the LOAD is done with it. */
typedef struct ss_file_image {
    ss_image  img;
    p3ss_hdr  hdr;
    void*     buf;                       /* the raw image (VirtualAlloc) */
    uint64_t  buf_size;
    void*     thumb;                     /* the THMB section's bytes (malloc), or NULL */
    size_t    thumb_n;
    uint32_t  compat_warn;               /* SS_COMPAT_* the compatibility checks warned of */
} ss_file_image;
/* Header, compatibility (id may be NULL: no checks), every chunk
 * decompressed and CRC-checked into a fresh raw image, parsed. threads 0:
 * the CPUs less two, at most 8. 0, or an SS_E_* with why (and short_why). */
int  ss_file_load(const char* path, const ss_file_identity* id, int threads, ss_file_image* out,
                  ss_file_stats* st, char* why, size_t why_n, const char** short_why);
void ss_file_image_free(ss_file_image* fi);

/* The image's SPU image table hash (its SPUC "image_table" u64), 0 if none. */
uint64_t ss_file_image_spu_table(const ss_image* img);
/* The layout hash of the sections this build registers that are in the
 * table (h), as ss_state.c computes an image's: equal to h->layout_hash iff
 * every one of them agrees. */
uint64_t ss_file_build_layout_hash(const p3ss_hdr* h);

/* SHA-1 of a file (BCrypt; Windows). 1 = done. */
int ss_file_sha1(const char* path, uint8_t out[20]);
void ss_file_sha1_hex(const uint8_t sha1[20], char out[41]);

#ifdef __cplusplus
}
#endif

#endif /* PS3RECOMP_SS_FILE_H */
