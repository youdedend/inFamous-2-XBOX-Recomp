/*
 * ps3recomp - save-state image: sections, field lists, the writer and the
 * reader (milestone M4b, the capture to RAM; engine design sections 4.2, 5, 6)
 *
 * A save state is an IMAGE held in RAM: a header, a section table, a chunk
 * table and the data. Every subsystem that owns guest-visible state adds one
 * SECTION, registered at static init in its own file (ss_section_register).
 * At a SAVE the coordinator (ss_core.c) stops the world, flushes the renderer
 * and waits for the GPU, runs every section's check(), then calls every
 * section's capture() in `order` -- on the frame-clock thread, with every
 * guest PPU thread, SPU thread and the audio mixer parked -- and releases.
 * Nothing is written to disk here: SS_DUMP writes the raw image for
 * tools/ss_inspect.py, the slot file is M5, the restore M4c.
 *
 * A SECTION's bytes are a stream of RECORDS, each self-describing:
 *   FIELDS  named variables (a field list), e.g. a file's statics
 *   RECS    an array of structs, one field list for all of them, each with a
 *           u32 key (an id, a table index)
 *   BLOB    raw bytes (a ring, a bitmap, guest pages), bounds-checked on read
 *   TEXT    printf'd text (the census chains)
 *   U64     one named number
 *   or a type of the section's own (ss_write_tlv)
 * Every record carries its name; FIELDS and RECS carry their fields' names,
 * name hashes and sizes too, so the reader finds a field by NAME and refuses
 * with that name when this build's list differs from the image's (a struct
 * that grew, a field renamed or dropped) instead of misreading it; and
 * tools/ss_inspect.py can print any section without knowing it.
 *
 * WHAT GOES IN A SECTION. Guest-visible values and ids only: never a host
 * pointer, HANDLE, lock, condition variable or cache (engine design 6.1). A
 * kernel object is saved as its plain fields and recreated on load; a pointer
 * becomes the id or guest address it stands for. Every static of an owning
 * file is classified SAVE / RESET / KEEP / DIAG / BOOT in
 * config/ss_manifest.txt (tools/ss_manifest_check.py, a gate).
 *
 * THREADS AND MEMORY. check() and capture() run on the frame-clock thread,
 * everything parked. capture() must not allocate: a parked thread may have
 * stopped anywhere a safepoint is, and anything the capture shares a lock
 * with -- the CRT heap first of all -- must not be needed. Write into the
 * writer only (it is the preallocated staging buffer); keep scratch in
 * statics. No logging inside capture (stderr's lock): return an error, the
 * coordinator logs it after the release. size_hint() and everything marked
 * "outside a stop" may allocate.
 *
 * ERRORS. Writer errors are sticky: after the first one every later write is
 * a no-op that returns it, so a capture() may write everything and return
 * ss_writer_error(w) at the end. SS_E_OVERFLOW (the staging buffer is full)
 * keeps counting what the capture would have needed: the coordinator refuses
 * that stop, grows the buffer outside the next one (ss_state_prepare) and
 * retries.
 *
 * C and C++: plain C structs and functions; SS_SECTION_REGISTER works in both
 * (a constructor function in C, a static object in C++). A worked example:
 * the TIME section at the end of ss_state.c (FIELDS of a struct, RECS of the
 * anchors other owners add); CHNS in ss_core.c is a TEXT-only one.
 */
#ifndef PS3RECOMP_SS_STATE_H
#define PS3RECOMP_SS_STATE_H

#include <stdarg.h>
#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

/* "GMEM" as it reads in a hex dump of the image (little-endian bytes). */
#define SS_FOURCC(a, b, c, d) \
    ((uint32_t)(uint8_t)(a) | ((uint32_t)(uint8_t)(b) << 8) | \
     ((uint32_t)(uint8_t)(c) << 16) | ((uint32_t)(uint8_t)(d) << 24))

/* ---- errors -------------------------------------------------------------- */
enum ss_err {
    SS_OK          = 0,
    SS_E_OVERFLOW  = -1,   /* the staging buffer (or the chunk table) is full */
    SS_E_NOT_FOUND = -2,   /* no such section or record */
    SS_E_LAYOUT    = -3,   /* a field list differs from the image's (ss_reader_what names the field) */
    SS_E_SIZE      = -4,   /* a record or blob is larger than the destination */
    SS_E_CORRUPT   = -5,   /* bad magic, CRC, or a record running past its section */
    SS_E_STATE     = -6,   /* misuse: a record left open, a write outside a capture, ... */
    SS_E_ARG       = -7,   /* a bad argument */
    SS_E_IO        = -8,   /* a file could not be written or read */
    SS_E_NOMEM     = -9    /* the staging buffer could not grow (outside a stop) */
};
const char* ss_strerror(int err);

/* ---- field lists ----------------------------------------------------------- */
/* One field: a static (SS_FIELD: `at` is its address) or a struct member
 * (SS_MEMBER: `at` is its offset, read against a base pointer). Names are
 * unique within their list; the image stores each name, its FNV-1a hash and
 * the size. Keep the variable's own name: renaming it in the source makes
 * old images refuse with that name (an honest refusal), which is the point.
 * An .inc file of SS_F(var) lines (the gcm_ss.inc style) keeps a long list
 * next to the code it describes:
 *     static const ss_field k_gcm_fields[] = {
 *     #define SS_F(v) SS_FIELD(v),
 *     #include "gcm_ss.inc"
 *     #undef SS_F
 *     };
 *     static const ss_list k_gcm_list = SS_LIST("gcm", k_gcm_fields); */
typedef struct ss_field {
    const char* name;
    void*       at;          /* &variable, or (void*)offsetof(type, member) */
    uint32_t    size;
    uint32_t    flags;       /* SS_FF_* */
} ss_field;
enum {
    SS_FF_NO_RESTORE = 1u,   /* captured (inspection, M4c's fidelity check), never written back */
    SS_FF_OPTIONAL   = 2u,   /* added later: an image without it leaves the variable as it is */
    /* A host value: a statistic, a time a capture took, a host instant -- it
     * differs from one capture of the same guest state to the next. Captured
     * and (unless also NO_RESTORE) restored like any field, but M4c's
     * fidelity check (SS_VERIFY: capture(restore(S)) == S) skips it. A
     * NO_RESTORE field without this flag IS compared: a value a load does not
     * write but must come back by itself (an lwmutex owner word read from
     * guest memory). */
    SS_FF_HOST       = 4u
};
#define SS_FIELD(var)            { #var, (void*)&(var), (uint32_t)sizeof(var), 0u }
#define SS_FIELD_AS(name, var)   { name, (void*)&(var), (uint32_t)sizeof(var), 0u }
#define SS_FIELD_F(var, flags)   { #var, (void*)&(var), (uint32_t)sizeof(var), (uint32_t)(flags) }
#define SS_MEMBER(type, m) \
    { #m, (void*)(uintptr_t)offsetof(type, m), (uint32_t)sizeof(((type*)0)->m), 0u }
#define SS_MEMBER_F(type, m, flags) \
    { #m, (void*)(uintptr_t)offsetof(type, m), (uint32_t)sizeof(((type*)0)->m), (uint32_t)(flags) }

/* A named field list: the record's name in its section ("gcm", "semaphores"). */
typedef struct ss_list {
    const char*     name;
    const ss_field* f;
    uint32_t        n;
} ss_list;
#define SS_LIST(name, arr) { name, arr, (uint32_t)(sizeof(arr) / sizeof((arr)[0])) }

uint32_t ss_name_hash(const char* s);      /* FNV-1a, 32 bit */
/* The layout hash of a list: its name, then every field's name and size, in
 * order. Two builds agree on a list iff they agree on this. */
uint64_t ss_list_hash(const ss_list* l);

/* ---- sections -------------------------------------------------------------- */
enum {
    SS_SEC_OPTIONAL  = 1u,   /* a build without this section still loads the image (skips it) */
    SS_SEC_INFO      = 2u,   /* inspection only: never restored, not in the image's layout hash */
    SS_SEC_NO_VERIFY = 4u    /* M4c's capture(restore(S)) == S check skips it (it holds the time) */
};
/* Restore order (engine design 4.3 step 3); capture runs in the same order. */
enum ss_order {
    SS_ORDER_TIME    = 100,  /* TIME */
    SS_ORDER_MEMORY  = 200,  /* MAPS 200, GMEM 210 */
    SS_ORDER_ALLOC   = 300,  /* KMEM */
    SS_ORDER_KERNEL  = 400,  /* KOBJ */
    SS_ORDER_PPU     = 500,  /* PPUT */
    SS_ORDER_SPU     = 600,  /* SPUG, SPUC, SPUH */
    SS_ORDER_PORTS   = 700,
    SS_ORDER_FS      = 800,  /* FSFD */
    SS_ORDER_GCM     = 900,  /* GCM_ */
    SS_ORDER_GPU     = 1000, /* GPUP */
    SS_ORDER_AUDIO   = 1100, /* AUDI */
    SS_ORDER_PAD     = 1200, /* PAD_ */
    SS_ORDER_SYSUTIL = 1300, /* SUTL, MISC */
    SS_ORDER_TITLE   = 1400, /* TITL */
    SS_ORDER_INFO    = 1500  /* THMB, CHNS */
};

struct ss_writer;
struct ss_reader;
typedef struct ss_section_ops {
    uint32_t fourcc, version, flags;   /* SS_FOURCC('S','E','M','A'), 1, SS_SEC_* */
    int      order;                    /* SS_ORDER_* (+ a small offset within a band) */
    /* Strict save eligibility, everything parked, the GPU idle: 0 = fine; else an
     * ss_reason (ss_core.h, e.g. SS_REASON_FILE_WRITE) -- anything else reads
     * SS_REASON_SECTION -- with the blocker in why ("fd 7 open for writing").
     * The save is refused at this stop and retried at a later one (M4a's
     * retry window). Read your own state only, no lock: like ss_add_check.
     * NULL: always fine. */
    int  (*check)(char* why, size_t n);
    /* Everything parked, the GPU idle: write the section (FIELDS, RECS,
     * BLOBs ...) into w. Return 0, or an SS_E_* (ss_writer_error(w) at the
     * end is the usual return). No allocation, no logging (see the top). */
    int  (*capture)(struct ss_writer* w);
    /* M4c, a LOAD after every thread was discarded: drop the old state's
     * host objects (close handles, free contexts). NULL: none. The contract
     * (what holds when it runs, what it may do) is "THE LOAD" below. */
    void (*teardown)(void);
    /* M4c: rebuild from the image (ss_reader_open'ed on this section). 0, or
     * an SS_E_* with ss_reader_what(r) naming the field -- after the point of
     * no return, so a failure ends the process (never a half state). */
    int  (*restore)(struct ss_reader* r);
    /* After the world is released again, e.g. restart a device stream. */
    void (*after_release)(void);
    /* -- appended (positional initialisers above stay valid) -- */
    const char*           name;        /* for logs ("guest memory"); NULL: the fourcc */
    /* The static field lists capture() writes, NULL-terminated: they make up
     * the section's layout hash (ss_section_layout_hash), which a load checks
     * before it stops anything. NULL: the version alone. */
    const ss_list* const* lists;
    /* The most bytes capture() could write now (staging sizing; outside a
     * stop). NULL: SS_SECTION_SMALL. */
    uint64_t (*size_hint)(void);
    /* M4c's fidelity check for this section: `a` is the image that was
     * loaded, `b` the capture taken right after the restore, both opened on
     * this section. 0 = equal; else the number of differences, the first
     * one in why ("pages: 0x30001000 +0x18: 0x00 vs 0x7F"). NULL: the
     * generic check (ss_state_verify: record by record, field by field by
     * name, SS_FF_HOST fields skipped, BLOB / TEXT / U64 / other records
     * byte for byte). */
    int (*verify)(struct ss_reader* a, struct ss_reader* b, char* why, size_t why_n);
    /* M4c, before a LOAD stops anything (the world running, nothing
     * discarded yet): can this section of the image be restored here? The
     * reader is open on it. 0 = yes; else an SS_E_* with ss_reader_fail
     * saying why ("files[2:4]: /dev_hdd0/x.psarc changed on disk since the
     * save") -- the load is refused with nothing stopped, which a failure in
     * restore() (past the point of no return) can no longer do. May
     * allocate, log and stat files. NULL: always. */
    int (*check_image)(struct ss_reader* r);
} ss_section_ops;
#define SS_SECTION_MAX   64
#define SS_SECTION_SMALL (256u * 1024u)

/* Register a section (static init, in the owning file). Returns 1, or 0 for
 * NULL, a fourcc already taken (logged) or a full table. The ops are kept by
 * pointer: make them static. One registered after the capture order's first
 * use makes it be built again in place: safe only while no other thread can
 * save, load or walk the order (a single-threaded test; logged once).
 * The runtime is a static library: a section must live in a file the program
 * already links for another reason, or its registration is dropped with it. */
int ss_section_register(const ss_section_ops* ops);
int ss_section_count(void);
const ss_section_ops* ss_section_at(int i);           /* in capture order */
/* The capture order is whole: every registered section in it once, by
 * `order` (it is built on first use by one thread, from any thread). A load
 * tears down and restores exactly these sections, so it checks this before
 * its point of no return (ss_core.c load_checks). 0, or non-zero with why. */
int ss_state_order_check(char* why, size_t why_n);
/* The same check over a given order (the unit test's way in). */
int ss_state_order_check_list(const ss_section_ops* const* ord, long n, char* why, size_t why_n);
const ss_section_ops* ss_section_find(uint32_t fourcc);
uint64_t ss_section_layout_hash(const ss_section_ops* ops);   /* fourcc, version, lists */
const char* ss_fourcc_str(uint32_t fourcc, char b[5]);        /* "GMEM" into b; returns b */

#define SS_CAT_(a, b) a##b
#define SS_CAT(a, b)  SS_CAT_(a, b)
/* SS_SECTION_REGISTER(k_my_ops); at file scope, after the ops (a plain
 * name: in C++ the static-init object is ss_section_reg_<ops>, the name the
 * linker map and the manifest give it). */
#if defined(__cplusplus)
#  define SS_SECTION_REGISTER(ops) \
    namespace { const int SS_CAT(ss_section_reg_, ops) = ss_section_register(&(ops)); }
#elif defined(__GNUC__) || defined(__clang__)
#  define SS_SECTION_REGISTER(ops) \
    __attribute__((constructor)) static void SS_CAT(ss_section_reg_, __LINE__)(void) \
    { ss_section_register(&(ops)); }
#elif defined(_MSC_VER)
#  pragma section(".CRT$XCU", read)
#  define SS_SECTION_REGISTER(ops) \
    static void SS_CAT(ss_section_reg_, __LINE__)(void) { ss_section_register(&(ops)); } \
    __declspec(allocate(".CRT$XCU")) static void (*SS_CAT(ss_section_regp_, __LINE__))(void) = \
        SS_CAT(ss_section_reg_, __LINE__)
#endif

/* ---- the writer (inside capture) ------------------------------------------- */
typedef struct ss_writer ss_writer;
/* What the coordinator knows about the capture (also for TIME). */
typedef struct ss_capture_info {
    unsigned seq;              /* the request number ("request #N" in the log) */
    int      purpose;          /* SS_P_SAVE, ... (ss_core.h) */
    unsigned flip_count;       /* the guest's flips so far */
    uint64_t play_ms;          /* play time: wall time since the first flip, stops excluded */
    uint64_t unix_ms;          /* wall clock, ms since 1970 UTC */
    double   t_s;              /* process time (s) */
    /* The capture's one instant (appended): the GUEST QPC (guest_clock.h:
     * QueryPerformanceCounter + the guest clock's bias), read by
     * ss_state_capture just before the first section (0: read it there).
     * The coordinator freezes the guest clock for a save's capture, so every
     * guest clock reads this instant until the release. TIME records it as
     * host.qpc and samples the guest clock and its anchors right after it; a
     * later section that saves a value of a guest clock (an SPU
     * decrementer) computes it at this instant, not at its own turn -- MAPS
     * and GMEM run in between, ~20 ms -- so every time source in the image
     * agrees (critique H12). */
    uint64_t qpc, qpc_freq;
} ss_capture_info;
const ss_capture_info* ss_writer_info(const ss_writer* w);

/* Record types (ss_write_tlv takes any other fourcc). */
#define SS_REC_FIELDS SS_FOURCC('F', 'L', 'D', 'S')
#define SS_REC_RECS   SS_FOURCC('R', 'E', 'C', 'S')
#define SS_REC_BLOB   SS_FOURCC('B', 'L', 'O', 'B')
#define SS_REC_TEXT   SS_FOURCC('T', 'E', 'X', 'T')
#define SS_REC_U64    SS_FOURCC('U', '6', '4', ' ')

/* Every write returns 0 or the writer's (sticky) error. */
int ss_write_fields(ss_writer* w, const ss_list* l);                     /* statics (SS_FIELD) */
int ss_write_fields_at(ss_writer* w, const ss_list* l, const void* base);  /* one struct (SS_MEMBER) */
/* An array of structs: begin, one add per element you keep (a live table
 * slot; key = its id or index, the reader gets it back), end. */
int ss_recs_begin(ss_writer* w, const ss_list* l);
int ss_recs_add(ss_writer* w, uint32_t key, const void* base);
int ss_recs_end(ss_writer* w);
int ss_write_blob(ss_writer* w, const char* name, const void* p, uint64_t n);
/* A blob written in pieces; `align` (power of 2, up to 4096; 0 = 8) aligns
 * its payload in the image (GMEM's pages are 4096-aligned). */
int   ss_blob_begin(ss_writer* w, const char* name, uint32_t align);
int   ss_blob_put(ss_writer* w, const void* p, uint64_t n);
void* ss_blob_reserve(ss_writer* w, uint64_t n);   /* n bytes to fill in place; NULL after an error
                                                    * (the bytes are still counted: keep going) */
int   ss_blob_end(ss_writer* w);
int ss_write_u64(ss_writer* w, const char* name, uint64_t v);
int ss_write_tlv(ss_writer* w, uint32_t type, const char* name, const void* p, uint64_t n);
/* TEXT: begin, any number of printfs (formatted straight into the staging
 * buffer; vsnprintf, no allocation), end. */
int ss_text_begin(ss_writer* w, const char* name);
int ss_text_printf(ss_writer* w, const char* fmt, ...)
#if defined(__GNUC__) || defined(__clang__)
    __attribute__((format(printf, 2, 3)))
#endif
    ;
int ss_text_vprintf(ss_writer* w, const char* fmt, va_list ap);
int ss_text_end(ss_writer* w);
int ss_writer_error(const ss_writer* w);
const char* ss_writer_what(const ss_writer* w);    /* the first error, in words */
uint64_t ss_writer_size(const ss_writer* w);       /* bytes of the current section so far */

/* ---- the image ------------------------------------------------------------- */
/* Raw image layout (the SS_DUMP file, little-endian; M5's P3SS file adds
 * compression around the same sections):
 *   ss_img_hdr (256 B) | ss_sec_ent[nsections] | ss_chunk_ent[nchunks] |
 *   zero padding to data_off (4096-aligned) | data (data_size bytes)
 * A section's bytes are data[offset, offset+size), cut into chunks of at most
 * SS_CHUNK_BYTES, each with a CRC32C (Castagnoli) of its bytes. */
#define SS_RAW_MAGIC   "P3SSRAW\x1a"
#define SS_RAW_VERSION 1u
#define SS_CHUNK_BYTES (1u << 20)
#define SS_CHUNK_MAX   4800u          /* 4.5 GB of data */
enum { SS_IMG_NO_ARENA = 1u };        /* no guest arena was declared: MAPS / GMEM are empty */
typedef struct ss_img_hdr {
    char     magic[8];
    uint32_t version, hdr_size;       /* SS_RAW_VERSION, 256 */
    uint64_t file_size;
    uint32_t nsections, nchunks;
    uint64_t sec_off, chunk_off, data_off, data_size;
    uint64_t layout_hash;             /* every section's (not SS_SEC_INFO) */
    uint64_t created_unix_ms;
    uint32_t chunk_bytes, flags;      /* SS_CHUNK_BYTES, SS_IMG_* */
    uint32_t seq, hdr_crc;            /* request number; CRC32C of the header (hdr_crc 0), then
                                       * of the section table and the chunk table */
    char     build[64];               /* informational */
    uint8_t  reserved[256 - 160];
} ss_img_hdr;
typedef struct ss_sec_ent {
    uint32_t fourcc, version, flags;
    int32_t  order;
    uint64_t layout_hash;
    uint64_t offset, size;            /* in data */
    uint32_t chunk0, nchunks;         /* its chunks in the chunk table */
    uint32_t records, capture_us;     /* top-level records; how long capture() took */
    uint32_t reserved[2];
} ss_sec_ent;
typedef struct ss_chunk_ent {
    uint64_t offset;                  /* in data */
    uint32_t size, crc;               /* CRC32C of the chunk's bytes */
} ss_chunk_ent;

/* A parsed image: the last capture (ss_image_last) or a raw file read into
 * memory (ss_image_parse). Points into the bytes it was made from; fields
 * read-only. */
typedef struct ss_image {
    ss_img_hdr          hdr;
    const ss_sec_ent*   sec;
    const ss_chunk_ent* chunk;
    const uint8_t*      data;
    int                 sealed;       /* CRCs computed (ss_state_seal / a file) */
} ss_image;
/* The last capture, sealed; NULL if none. Valid until the next capture
 * starts (the staging buffer is reused). */
const ss_image* ss_image_last(void);
/* A raw image in memory (n bytes): checks magic, version, header CRC and
 * every table bound. 0, or SS_E_CORRUPT with why. */
int ss_image_parse(ss_image* img, const void* buf, uint64_t n, char* why, size_t why_n);
/* Every chunk's CRC32C; 0, or SS_E_CORRUPT naming the section and chunk. */
int ss_image_verify(const ss_image* img, char* why, size_t why_n);
/* In-process validation before a load (M4c), with the world running: CRCs,
 * every record well-formed, and every section this build registers agrees
 * on its layout hash; an unknown mandatory section refuses with its name,
 * an unknown optional one is skipped. */
int ss_image_validate(const ss_image* img, char* why, size_t why_n);
/* The same, with check_crc 0: every chunk's CRC32C is NOT checked again (a
 * slot file's reader checked them as it decompressed: SS_RQ_CRC_CHECKED);
 * the header's and the tables' CRC still is. */
int ss_image_validate_ex(const ss_image* img, int check_crc, char* why, size_t why_n);
const ss_sec_ent* ss_image_section(const ss_image* img, uint32_t fourcc);
/* Write the raw image to path (a .tmp, then renamed over it). Outside a stop. */
int ss_image_write_file(const ss_image* img, const char* path, double* ms, char* why, size_t why_n);
uint32_t ss_crc32c(uint32_t crc, const void* p, size_t n);   /* SSE4.2 when the CPU has it */

/* XPRESS_HUFF (Windows Compression API, cabinet.dll, raw 1 MB chunks) on up
 * to `max_chunks` chunks of a section spread evenly over it, to estimate
 * what the slot file will weigh. Outside a stop (it allocates). */
typedef struct ss_compress_est {
    uint32_t chunks, of;              /* sampled, out of */
    uint64_t raw, stored;             /* bytes of the sample in and out */
    double   ratio;                   /* stored / raw (1.0: nothing measured) */
    double   ms, mb_s;                /* time, single-thread throughput */
} ss_compress_est;
int ss_image_estimate_compressed(const ss_image* img, uint32_t fourcc, uint32_t max_chunks,
                                 ss_compress_est* out);

/* ---- the reader ------------------------------------------------------------ */
/* One section of an image. A plain struct (on the stack is fine); fields
 * private. No allocation anywhere in the reader. */
typedef struct ss_reader {
    const ss_image* img;
    uint32_t        fourcc, version, flags;
    const uint8_t*  data;
    uint64_t        size;
    uint64_t        pos;              /* where the next search starts */
    int             err;
    char            what[128];        /* the first error: "semaphores.value: 4 bytes in the image, 8 here" */
} ss_reader;
int ss_reader_open(ss_reader* r, const ss_image* img, uint32_t fourcc);   /* 0 / SS_E_NOT_FOUND */
const char* ss_reader_what(const ss_reader* r);
/* A restore's own refusal, the way the readers report theirs: the first
 * error sticks (err, and what -- name the field: "semaphores[3].value: 9
 * above its max 4"); returns err, so `return ss_reader_fail(r, SS_E_STATE,
 * ...);`. The coordinator prints what with the section's fourcc. */
int ss_reader_fail(ss_reader* r, int err, const char* fmt, ...)
#if defined(__GNUC__) || defined(__clang__)
    __attribute__((format(printf, 3, 4)))
#endif
    ;

typedef struct ss_rec {
    uint32_t       type, flags;
    char           name[64];          /* truncated copy (the image has the whole name) */
    const uint8_t* data;              /* payload */
    uint64_t       len;
    uint64_t       off;               /* the record's offset in the section */
} ss_rec;
/* Every record in order: *cursor 0 to start; 1 = got one, 0 = the end, < 0 an error. */
int ss_rec_next(ss_reader* r, uint64_t* cursor, ss_rec* out);
/* The record of this type and name (searched from where the last one was found). */
int ss_rec_find(ss_reader* r, uint32_t type, const char* name, ss_rec* out);

/* Fields by name: every field of l must be in the image with the same size,
 * and every field in the image must be in l (else SS_E_LAYOUT naming it --
 * SS_FF_OPTIONAL fields may be missing). Nothing is written unless all
 * match. SS_FF_NO_RESTORE fields are checked, not written. */
int ss_read_fields(ss_reader* r, const ss_list* l);
int ss_read_fields_at(ss_reader* r, const ss_list* l, void* base);
typedef struct ss_recs_it {
    ss_reader*     r;
    const ss_list* l;
    uint32_t       count, i;          /* records in the image; the next one */
    const uint8_t* p;                 /* private */
    uint32_t       rec_size, nfields;
    const uint8_t* desc;
    const uint8_t* names;
    uint32_t       map[128];          /* list field -> image field (private) */
} ss_recs_it;
int ss_recs_open(ss_reader* r, const ss_list* l, ss_recs_it* it);   /* checks the layout */
int ss_recs_next(ss_recs_it* it, uint32_t* key, void* base);        /* 1 / 0 the end / < 0 */
/* A blob into dst: SS_E_SIZE if it holds more than cap (*len = its size). */
int ss_read_blob(ss_reader* r, const char* name, void* dst, uint64_t cap, uint64_t* len);
int ss_find_blob(ss_reader* r, const char* name, const void** p, uint64_t* len);   /* in place */
int ss_read_u64(ss_reader* r, const char* name, uint64_t* v);
int ss_find_text(ss_reader* r, const char* name, const char** p, uint64_t* len);  /* not NUL-terminated */

/* ---- time (TIME section) ----------------------------------------------------- */
/* TIME holds the guest clock at capture, the play time and every ANCHOR: a
 * time value another owner keeps (a start time, a deadline base, an elapsed
 * count) that a load must re-anchor (M4c: one guest clock, engine design 6.4).
 * An owner adds its anchor at static init. */
typedef struct ss_time_info {
    uint64_t guest_tb;                /* the guest time base at capture (ticks) */
    uint64_t tb_freq;                 /* its frequency (PS3: 79.8 MHz) */
    uint64_t guest_ns;                /* the same in ns */
    uint64_t play_ms, unix_ms;
    uint32_t flip_count;
} ss_time_info;
typedef struct ss_time_anchor {
    const char* name;                 /* unique, < 32 chars: "sys_time.base", "gcm.flip_time" */
    uint64_t  (*capture)(void);       /* its value now (everything parked), in its own unit */
    void      (*restore)(uint64_t saved, const ss_time_info* at);   /* M4c; NULL: nothing to do */
} ss_time_anchor;
int ss_time_anchor_add(const ss_time_anchor* a);   /* up to 32; returns 1 */
/* The host's guest clock (main.cpp: ppu_timebase_now, PS3_TIMEBASE_FREQ). */
void ss_time_set_guest_clock(uint64_t (*tb_now)(void), uint64_t tb_freq);
int  ss_time_read(const ss_image* img, ss_time_info* out);   /* the image's TIME */
/* An anchor's value in the image (what its capture returned), by name: 0,
 * or SS_E_NOT_FOUND. For a section whose restore re-bases a clock itself
 * (anchor restores run inside TIME's restore, before every other section's:
 * a field list written later would undo theirs). */
int  ss_time_anchor_read(const ss_image* img, const char* name, uint64_t* value);
/* The one guest clock's controls (guest_clock.h; sys_timer.c registers them
 * at its init): freeze guest time now, go on from the frozen instant, and
 * freeze it at the instant the time base reads guest_tb. Any member NULL. */
typedef struct ss_guest_clock_ops {
    void (*freeze)(void);
    void (*thaw)(void);
    void (*set)(uint64_t guest_tb);
    /* (appended, M5) frozen at the guest QPC guest_qpc (counted at qpc_freq:
     * converted if this host's differs), with the time base re-anchored to
     * read guest_tb there: the snapshot's QPC epoch comes back, so a slot
     * saved by another process loads with every absolute guest-clock value
     * it holds consistent. TIME's restore prefers it to set. */
    void (*set_qpc)(uint64_t guest_qpc, uint64_t qpc_freq, uint64_t guest_tb);
} ss_guest_clock_ops;
void ss_time_set_clock_ops(const ss_guest_clock_ops* ops);
/* The coordinator's calls: a SAVE freezes before its capture and thaws at
 * its release (the game sees no jump); a LOAD's TIME restore sets the clock
 * to the snapshot's time base and the release thaws it. No-ops without ops. */
void ss_time_freeze(void);
void ss_time_thaw(void);

/* ---- guest memory (MAPS, GMEM) -------------------------------------------- */
/* The host declares the guest arena (main.cpp: vm_base, 4 GB). Without it
 * MAPS and GMEM are empty and the image is flagged SS_IMG_NO_ARENA. */
void ss_state_set_arena(void* base, uint64_t size);
typedef struct ss_mem_stats {
    uint64_t arena;                   /* bytes declared */
    uint64_t committed;               /* committed (VirtualQuery) */
    uint64_t nonzero;                 /* in 4 KB pages that are not all zero: what GMEM holds */
    uint64_t unreadable;              /* committed, no access / guard (not read, not saved) */
    uint32_t regions, pages;          /* committed regions; non-zero pages */
    double   scan_ms, copy_ms;        /* MAPS's scan, GMEM's copy */
} ss_mem_stats;
void ss_state_mem_stats(ss_mem_stats* out);   /* of the last capture */
uint64_t ss_state_committed_now(void);        /* a fresh VirtualQuery walk (outside a stop) */

/* ---- the coordinator's side (ss_core.c) ------------------------------------ */
/* ss_enable: reserve the staging buffer's address range and commit its
 * initial size (the committed arena, if declared, plus the margin). */
int  ss_state_enable(void);
/* Outside a stop, the world running: sort the sections, and grow the staging
 * buffer to what a capture can need now (committed arena + every
 * size_hint + the margin, or what the last overflowed capture counted),
 * touching the new pages so the capture takes no page fault. 0, or
 * SS_E_NOMEM with why. */
int  ss_state_prepare(char* why, size_t why_n);
/* Everything parked: every section's check(). 0, or the first one's reason
 * (and its section in *fourcc, the blocker in why). */
int  ss_state_check(char* why, size_t why_n, uint32_t* fourcc);
/* Everything parked, the GPU idle: every capture() into the staging buffer.
 * 0, or an SS_E_* with why (and the section in *fourcc). */
int  ss_state_capture(const ss_capture_info* info, char* why, size_t why_n, uint32_t* fourcc);
/* After the release: the CRC32C of every chunk and of the header; the image
 * is then ss_image_last(). Returns ms spent. */
double ss_state_seal(void);
uint64_t ss_state_staging_bytes(void);      /* committed staging */
uint64_t ss_state_need(void);               /* bytes the last capture needed (or counted) */
double   ss_state_capture_ms(void);         /* the last capture */
/* For tests: the margin over the committed arena (default 32 MB). */
void ss_state_set_margin(uint64_t bytes);

/* ---- held images (M4c) ----------------------------------------------------- */
/* The staging memory is two BANKS of the same reserve: a capture writes into
 * the current one. ss_image_hold() keeps the last (sealed) capture as THE
 * HELD IMAGE -- a selftest's state A, the image a LOAD request carries -- and
 * switches captures to the other bank, so a later save, or the fidelity
 * check's capture right after a load, does not overwrite it. One held image
 * at a time: a second hold replaces the first. Outside a stop, or on the
 * coordinator inside one (a selftest captures and holds in the same stop). */
const ss_image* ss_image_hold(void);     /* NULL if there is no sealed capture */
const ss_image* ss_image_held(void);     /* NULL if none */
void ss_image_release(void);
/* The last capture as it stands, sealed or not (the fidelity check reads its
 * capture in the stop, before any seal); NULL before the first. Valid until
 * the next capture starts. */
const ss_image* ss_image_captured(void);
/* Outside a stop: grow the bank captures use to what a capture can need
 * (ss_state_prepare's sizing) -- before a stop whose load runs the fidelity
 * check, which captures into it. 0, or SS_E_NOMEM with why. */
int  ss_state_prepare_spare(char* why, size_t why_n);

/* ---- THE LOAD (M4c; engine design 4.3; the full contract is in the
 * engine's design notes) ------------------------------------------------
 * The coordinator (ss_core.c) runs a LOAD request -- and a SELFTEST, which
 * captures state A and loads it in the same stop -- on the frame-clock
 * thread, the only thread that does anything from DISCARD to RELEASE:
 *   stop (lenient) -> GPU idle -> DISCARD: every guest PPU thread but main
 *   and every SPU host thread is gone (its host thread has returned), main
 *   waits at the load gate, the mixer stays parked; the old state is gone
 *   (the point of no return: from here a failure ends the process)
 *   -> TEARDOWN: every section's teardown(), in `order`
 *   -> RESTORE: every section's restore(), in `order`, from the image
 *   -> VERIFY (SS_VERIFY): every section captured again (into the other
 *   bank) and compared with the image (ss_state_verify)
 *   -> RECREATE: PPU and SPU threads in resume mode, held at the gate
 *   -> RELEASE: guest clock thawed, gate opened, mixer released, frame clock
 *   resynced, every section's after_release().
 * So when teardown() and restore() run: no guest PPU / SPU thread exists
 * (none can hold a lock, wait on a handle or touch guest memory), the mixer
 * is parked, the walker is the caller, the GPU is idle (the batch executed,
 * the fence waited for), the guest clock is frozen. teardown() runs with the
 * OLD guest memory still in place (TIME, MAPS, GMEM restore first); restore()
 * of every section after GMEM (order > SS_ORDER_MEMORY + 10) sees the
 * snapshot's guest memory. Both may allocate, free, log and take their own
 * locks; neither may start a thread, wait for a guest thread or call guest
 * code. A section absent from the image keeps its state (an OPTIONAL one);
 * a section with no restore keeps its state (logged once: not restored). */
int  ss_state_teardown(void);           /* every teardown(), in order; returns how many ran */
/* Before a LOAD's stop: every section's check_image() on its part of img. 0,
 * or the first refusal's SS_E_* with the section in *fourcc (may be NULL)
 * and "section XXXX: <its reason>" in why. */
int  ss_state_check_image(const ss_image* img, char* why, size_t why_n, uint32_t* fourcc);
/* Every restore(), in order. 0, or the first failure's SS_E_* with the
 * section in *fourcc and the reader's message in why. *norestore (may be
 * NULL) gets the sections in the image this build cannot restore yet. */
int  ss_state_restore(const ss_image* img, char* why, size_t why_n, uint32_t* fourcc,
                      unsigned* norestore);
void ss_state_after_release(void);      /* every after_release(), in order */
/* The fidelity check: section by section, a against b (ops->verify or the
 * generic compare: records in order, FIELDS / RECS field by field by name
 * with SS_FF_HOST fields skipped, everything else byte for byte). Sections
 * flagged SS_SEC_NO_VERIFY or SS_SEC_INFO are skipped, a section missing
 * from b is a difference. Returns the sections that differ. */
#define SS_VERIFY_MAX 64
typedef struct ss_verify_sec {
    uint32_t fourcc;
    unsigned diffs;              /* fields / bytes / records that differ (0: equal) */
    char     first[192];         /* the first difference, by field name */
} ss_verify_sec;
typedef struct ss_verify_result {
    unsigned n, compared, differ;    /* sections listed, compared, differing */
    double   ms;
    ss_verify_sec sec[SS_VERIFY_MAX];
} ss_verify_result;
int  ss_state_verify(const ss_image* a, const ss_image* b, ss_verify_result* out);
/* The generic compare of one section (what a verify hook may fall back to). */
int  ss_verify_generic(ss_reader* a, ss_reader* b, char* why, size_t why_n);

#ifdef __cplusplus
}
#endif

#endif /* PS3RECOMP_SS_STATE_H */
