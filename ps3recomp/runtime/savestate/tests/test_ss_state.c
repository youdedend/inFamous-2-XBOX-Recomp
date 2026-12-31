/*
 * test_ss_state -- the save-state image (runtime/savestate/ss_state.c) with
 * no game and no rest of the runtime: ss_state.c alone, a fake guest arena
 * and three fake sections.
 *
 *   clang-cl /nologo /O2 /MD -D_CRT_SECURE_NO_WARNINGS
 *            runtime/savestate/tests/test_ss_state.c runtime/savestate/ss_state.c
 *            /Fe:test_ss_state.exe && test_ss_state.exe [scratch-dir]
 *
 * The fake arena is 64 MB reserved with a few committed regions: patterned
 * pages, an all-zero region, a PAGE_NOACCESS guard page between two non-zero
 * pages, a page whose only non-zero byte is its last. The sections:
 *   FAKA  (C, static init, SS_SECTION_REGISTER) the statics of a "kernel" as
 *         FIELDS and its object table as RECS (a host pointer in the struct
 *         is not in the list); a check() that refuses on demand
 *   FAKB  (registered at run time) a blob, a u64, a text, a TLV of its own
 *         type, and on demand a 64 MB blob its size_hint does not announce
 *   FAKC  (non-const ops) misuse on demand: a record left open, a member
 *         list written as statics, an error returned, a write after the
 *         capture; its version is changed under the image
 * Checks: registration (static init and later, a duplicate refused, capture
 * order by `order`); CRC32C (the standard check value, chained); a check()
 * refusal returns the section's reason, blocker and fourcc; the capture of
 * TIME / MAPS / GMEM / FAKA / FAKB: committed, non-zero and unreadable bytes,
 * the regions, both bitmaps, GMEM's pages equal the arena's non-zero pages
 * in address order, the guard page never read; the reader round trip
 * (statics, records with their keys, blob, u64, text, TLV, TIME with the
 * guest clock, play time, flips and an anchor, and its host instant the one
 * a later section was handed); layout changes detected by
 * name (a size, a field dropped, a field added; SS_FF_OPTIONAL accepted;
 * nothing written on a refused read; the section layout hash moves); CRC
 * (an in-RAM byte flipped, a file byte flipped, a header byte flipped); the
 * raw file round trip; image validation (a version changed under it, an
 * unknown mandatory section); crafted files whose offsets wrap a u64 sum
 * (the section table, the data region, a section, a chunk past its
 * section, a bogus chunk size) refused; the compression estimate; misuse refused
 * with SS_E_STATE / SS_E_ARG and no image; overflow: counted, refused with
 * the section named, grown by the next prepare, then captured; the capture
 * order under concurrent first use (SS1): 8 threads released at once after
 * each of 40 registrations all see every section once, by order, and
 * ss_state_order_check agrees; ss_state_order_check_list refuses an order
 * with a section missing, twice, out of order or not registered.
 */
#include "../ss_state.h"

#include <windows.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static int g_fail;
#define CHECK(c, ...) do { if (!(c)) { g_fail++; printf("FAIL %s:%d: ", __FILE__, __LINE__); \
                                         printf(__VA_ARGS__); printf("\n"); } } while (0)

/* ---- the capture order under concurrent first use (SS1) -----------------------
 * The order is built on its first use. At a launch with SS_LOAD that use came
 * from two threads at once -- the state's reader (ss_file_load) and the window
 * menu's slot reader (ss_slots_read_info), both released by the EBOOT hash --
 * and the in-place sort of the one left the other's order with a section twice
 * and others missing: the load then tore down and restored without PPUT / SPUC
 * and died past its point of no return. Each racing thread checks the order it
 * is handed: the count it expects, every section once, by `order`. */
#define RACE_THREADS 8
static volatile LONG g_race_go, g_race_in, g_race_bad;
static int  g_race_want;
static char g_race_what[160];
static DWORD WINAPI race_thread(LPVOID p)
{
    (void)p;
    InterlockedIncrement(&g_race_in);
    while (!g_race_go) YieldProcessor();
    const int n = ss_section_count();
    uint32_t seen[SS_SECTION_MAX];
    int prev = -2147483647 - 1, bad = n != g_race_want ? 1 : 0, at = -1;
    for (int i = 0; !bad && i < n && i < SS_SECTION_MAX; i++) {
        const ss_section_ops* o = ss_section_at(i);
        if (!o || o->order < prev) { bad = 2; at = i; break; }
        prev = o->order;
        for (int k = 0; k < i; k++) if (seen[k] == o->fourcc) { bad = 3; at = i; }
        seen[i] = o->fourcc;
    }
    if (bad && InterlockedIncrement(&g_race_bad) == 1)
        snprintf(g_race_what, sizeof g_race_what, "%s at %d (%d sections, %d expected)",
                 bad == 1 ? "a wrong count" : bad == 2 ? "out of order" : "a section twice", at, n, g_race_want);
    return 0;
}

#define MB_ (1024u * 1024u)
#define FOURCC_A SS_FOURCC('F', 'A', 'K', 'A')
#define FOURCC_B SS_FOURCC('F', 'A', 'K', 'B')
#define FOURCC_C SS_FOURCC('F', 'A', 'K', 'C')
#define FOURCC_GMEM SS_FOURCC('G', 'M', 'E', 'M')
#define FOURCC_MAPS SS_FOURCC('M', 'A', 'P', 'S')

/* ---- the fake arena ------------------------------------------------------ */
#define ARENA_SIZE (64u * MB_)
static uint8_t* g_arena;
static uint32_t g_nz[16];                 /* the non-zero pages, in address order */
static int      g_nnz;

static void commit(uint32_t off, uint32_t n)
{
    if (!VirtualAlloc(g_arena + off, n, MEM_COMMIT, PAGE_READWRITE)) { printf("commit failed\n"); exit(2); }
}
static void mark(uint32_t off, uint8_t v, uint32_t at) { g_arena[off + at] = v; }

static void build_arena(void)
{
    g_arena = (uint8_t*)VirtualAlloc(NULL, ARENA_SIZE, MEM_RESERVE, PAGE_READWRITE);
    if (!g_arena) { printf("no arena\n"); exit(2); }
    commit(0, 1u * MB_);                                   /* 1 MB: four patterned pages */
    for (int i = 0; i < 4096; i++) g_arena[i] = (uint8_t)(i * 7 + 1);
    mark(0x1000, 0x5A, 17);
    mark(0x5000, 0x01, 0);
    mark(0xFF000, 0x80, 2048);
    commit(16u * MB_, 256u * 1024u);                       /* 256 KB, all zero */
    commit(32u * MB_, 128u * 1024u);                       /* non-zero, guard, non-zero */
    mark(32u * MB_, 0x11, 100);
    mark(32u * MB_ + 0x1000, 0x22, 5);                     /* (non-zero, but protected below) */
    mark(32u * MB_ + 0x2000, 0x33, 4095);
    DWORD old;
    VirtualProtect(g_arena + 32u * MB_ + 0x1000, 0x1000, PAGE_NOACCESS, &old);
    commit(48u * MB_ + 0x10000, 0x1000);                   /* one page, its last byte set */
    mark(48u * MB_ + 0x10000, 0x44, 4095);
    const uint32_t nz[] = { 0x0, 0x1000, 0x5000, 0xFF000, 32u * MB_, 32u * MB_ + 0x2000, 48u * MB_ + 0x10000 };
    for (unsigned i = 0; i < sizeof nz / sizeof nz[0]; i++) g_nz[g_nnz++] = nz[i];
}
#define COMMITTED (1u * MB_ + 256u * 1024u + 128u * 1024u + 0x1000u)

/* ---- FAKA: a "kernel": statics and an object table ------------------------ */
static int      a_int;
static double   a_dbl;
static char     a_name[16];
static uint64_t a_arr[4];
static const ss_field k_a_fields[] = { SS_FIELD(a_int), SS_FIELD(a_dbl), SS_FIELD(a_name), SS_FIELD(a_arr) };
static const ss_list k_a_list = SS_LIST("fake_a", k_a_fields);
typedef struct obj { uint32_t id; int32_t value; uint8_t used; char tag[8]; void* host; } obj;
static obj g_objs[8];
static const ss_field k_obj_fields[] = { SS_MEMBER(obj, id), SS_MEMBER(obj, value), SS_MEMBER(obj, tag) };
static const ss_list k_obj_list = SS_LIST("objects", k_obj_fields);
static const ss_list* const k_a_lists[] = { &k_a_list, &k_obj_list, NULL };
static int g_a_refuse;
static uint64_t g_a_qpc;                  /* the capture's instant as FAKA's capture saw it */

static int a_check(char* why, size_t n)
{
    if (!g_a_refuse) return 0;
    snprintf(why, n, "object 3 is being created");
    return 9;                                              /* "a reason of its own" */
}
static int a_capture(ss_writer* w)
{
    g_a_qpc = ss_writer_info(w)->qpc;
    ss_write_fields(w, &k_a_list);
    ss_recs_begin(w, &k_obj_list);
    for (int i = 0; i < 8; i++) if (g_objs[i].used) ss_recs_add(w, g_objs[i].id, &g_objs[i]);
    ss_recs_end(w);
    return ss_writer_error(w);
}
static const ss_section_ops k_a_ops = {
    FOURCC_A, 1, 0, SS_ORDER_KERNEL, a_check, a_capture, NULL, NULL, NULL, "fake kernel", k_a_lists, NULL,
};
SS_SECTION_REGISTER(k_a_ops)

/* ---- FAKB: blobs, text, a TLV, an unannounced big blob --------------------- */
static uint8_t  g_ring[3000];
static uint64_t g_big;                    /* bytes of the "big" blob; 0 none */
static int b_capture(ss_writer* w)
{
    ss_write_blob(w, "ring", g_ring, sizeof g_ring);
    ss_write_u64(w, "head", 1234567890123ull);
    ss_text_begin(w, "log");
    ss_text_printf(w, "hello %d", 42);
    ss_text_printf(w, " world %s\n", "x");
    ss_text_end(w);
    ss_write_tlv(w, SS_FOURCC('X', 'Y', 'Z', 'W'), "custom", "abc", 3);
    if (g_big) {
        ss_blob_begin(w, "big", 4096);
        for (uint64_t k = 0; k < g_big; k += MB_) {
            void* d = ss_blob_reserve(w, MB_);            /* NULL once full: keep going (it counts) */
            if (d) memset(d, 0xA5, MB_);
        }
        ss_blob_end(w);
    }
    return ss_writer_error(w);
}
static uint64_t b_hint(void) { return 64u * 1024u; }      /* (does not announce the big blob) */
static const ss_section_ops k_b_ops = {
    FOURCC_B, 2, SS_SEC_OPTIONAL, SS_ORDER_GCM, NULL, b_capture, NULL, NULL, NULL, "fake blobs", NULL, b_hint,
};
static const ss_section_ops k_b_dup = {
    FOURCC_B, 3, 0, SS_ORDER_GCM, NULL, b_capture, NULL, NULL, NULL, "fake blobs again", NULL, NULL,
};

/* ---- FAKC: misuse on demand ---------------------------------------------- */
static int g_c_mode;
static ss_writer* g_c_saved;
static int c_capture(ss_writer* w)
{
    g_c_saved = w;
    switch (g_c_mode) {
    case 1: ss_blob_begin(w, "open", 0); ss_blob_put(w, "x", 1); return 0;      /* left open */
    case 2: return ss_write_fields(w, &k_obj_list);                               /* member offsets as statics */
    case 3: ss_write_u64(w, "v", 1); return SS_E_CORRUPT;                         /* its own error */
    default: return ss_write_u64(w, "v", 7);
    }
}
static ss_section_ops k_c_ops = {
    FOURCC_C, 1, 0, SS_ORDER_SYSUTIL, NULL, c_capture, NULL, NULL, NULL, "fake misuse", NULL, NULL,
};

/* ---- guest clock and an anchor -------------------------------------------- */
static uint64_t fake_tb(void) { return 79800000ull * 5 + 7980ull; }   /* 5 s + 100 us */
static uint64_t g_anchor_v = 0xC0FFEEull;
static uint64_t anchor_read(void) { return g_anchor_v; }
static const ss_time_anchor k_anchor = { "test.anchor", anchor_read, NULL };

static const ss_capture_info* info(unsigned seq)
{
    static ss_capture_info ci;
    memset(&ci, 0, sizeof ci);
    ci.seq = seq;
    ci.purpose = 2;
    ci.flip_count = 1234;
    ci.play_ms = 98765;
    ci.unix_ms = 1792512191000ull;
    return &ci;
}

static int capture(unsigned seq, char* why, size_t n, uint32_t* fc)
{
    if (ss_state_prepare(why, n) != SS_OK) return SS_E_NOMEM;
    const int r = ss_state_capture(info(seq), why, n, fc);
    if (r == SS_OK) ss_state_seal();
    return r;
}

/* ---- checks ------------------------------------------------------------- */
static void check_memory(const ss_image* img)
{
    ss_mem_stats m;
    ss_state_mem_stats(&m);
    CHECK(m.arena == ARENA_SIZE && m.committed == COMMITTED && m.unreadable == 0x1000 && m.pages == (uint32_t)g_nnz &&
          m.nonzero == (uint64_t)g_nnz * 4096u && m.regions == 6,
          "mem stats: arena %llu committed %llu unreadable %llu pages %u regions %u", (unsigned long long)m.arena,
          (unsigned long long)m.committed, (unsigned long long)m.unreadable, m.pages, m.regions);
    ss_reader r;
    CHECK(ss_reader_open(&r, img, FOURCC_GMEM) == SS_OK, "no GMEM");
    const void* p = NULL;
    uint64_t n = 0;
    CHECK(ss_find_blob(&r, "pages", &p, &n) == SS_OK && n == (uint64_t)g_nnz * 4096u, "GMEM pages: %llu bytes",
          (unsigned long long)n);
    CHECK(p && ((uintptr_t)p & 4095u) == 0, "GMEM pages not 4096-aligned in the image");
    for (int i = 0; p && i < g_nnz; i++)
        CHECK(!memcmp((const uint8_t*)p + (size_t)i * 4096u, g_arena + g_nz[i], 4096), "GMEM page %d (0x%X) differs",
              i, g_nz[i]);
    CHECK(ss_reader_open(&r, img, FOURCC_MAPS) == SS_OK, "no MAPS");
    static uint8_t bits[(ARENA_SIZE / 4096u) / 8u];
    uint64_t bl = 0;
    CHECK(ss_read_blob(&r, "nonzero_4k", bits, sizeof bits, &bl) == SS_OK && bl == sizeof bits, "nonzero_4k: %s",
          ss_reader_what(&r));
    int nset = 0;
    for (uint32_t pg = 0; pg < ARENA_SIZE / 4096u; pg++) {
        const int set = (bits[pg / 8] >> (pg % 8)) & 1;
        nset += set;
        int want = 0;
        for (int i = 0; i < g_nnz; i++) want |= g_nz[i] / 4096u == pg;
        if (set != want) { CHECK(0, "nonzero_4k bit for page 0x%X is %d", pg * 4096u, set); break; }
    }
    CHECK(nset == g_nnz, "nonzero_4k: %d bits", nset);
    uint8_t blk[(ARENA_SIZE / 0x10000u) / 8u];
    CHECK(ss_read_blob(&r, "committed_64k", blk, sizeof blk, &bl) == SS_OK, "committed_64k");
    int nblk = 0;
    for (unsigned b = 0; b < ARENA_SIZE / 0x10000u; b++) nblk += (blk[b / 8] >> (b % 8)) & 1;
    CHECK(nblk == 16 + 4 + 2 + 1 && (blk[0] & 1) && ((blk[769 / 8] >> (769 % 8)) & 1), "committed_64k: %d blocks", nblk);
    typedef struct region { uint64_t guest, size; uint32_t protect, type; } region;
    static const ss_field k_rf[] = {
        SS_MEMBER(region, guest), SS_MEMBER(region, size), SS_MEMBER(region, protect), SS_MEMBER(region, type),
    };
    static const ss_list k_rl = SS_LIST("regions", k_rf);
    ss_recs_it it;
    CHECK(ss_recs_open(&r, &k_rl, &it) == SS_OK && it.count == 6, "regions: %s (%u)", ss_reader_what(&r), it.count);
    region g;
    uint32_t key;
    int guard = 0;
    while (ss_recs_next(&it, &key, &g) == 1)
        guard |= g.guest == 32u * MB_ + 0x1000 && g.size == 0x1000 && g.protect == PAGE_NOACCESS;
    CHECK(guard, "the guard page is not a region of its own");
}

static void check_round_trip(const ss_image* img)
{
    ss_reader r;
    CHECK(ss_reader_open(&r, img, FOURCC_A) == SS_OK, "no FAKA");
    const int ai = a_int;
    const double ad = a_dbl;
    a_int = 0; a_dbl = 0; memset(a_name, 0, sizeof a_name); memset(a_arr, 0, sizeof a_arr);
    CHECK(ss_read_fields(&r, &k_a_list) == SS_OK, "read FAKA: %s", ss_reader_what(&r));
    CHECK(a_int == ai && a_dbl == ad && !strcmp(a_name, "kernel-a") && a_arr[3] == 0xDEADBEEFCAFEull,
          "FAKA statics back: %d %f '%s' %llx", a_int, a_dbl, a_name, (unsigned long long)a_arr[3]);
    ss_recs_it it;
    CHECK(ss_recs_open(&r, &k_obj_list, &it) == SS_OK && it.count == 3, "objects: %s count %u", ss_reader_what(&r),
          it.count);
    obj o;
    uint32_t key;
    int seen = 0;
    for (;;) {
        memset(&o, 0, sizeof o);
        o.host = (void*)&o;                               /* not in the list: must stay */
        if (ss_recs_next(&it, &key, &o) != 1) break;
        const obj* src = NULL;
        for (int i = 0; i < 8; i++) if (g_objs[i].used && g_objs[i].id == key) src = &g_objs[i];
        CHECK(src && o.id == src->id && o.value == src->value && !strcmp(o.tag, src->tag) && o.host == (void*)&o &&
              o.used == 0, "object %u back wrong (host %p)", key, o.host);
        seen++;
    }
    CHECK(seen == 3, "objects: %d seen", seen);
    CHECK(ss_reader_open(&r, img, FOURCC_B) == SS_OK, "no FAKB");
    uint8_t ring[3000];
    uint64_t n = 0;
    CHECK(ss_read_blob(&r, "ring", ring, sizeof ring, &n) == SS_OK && n == 3000 && !memcmp(ring, g_ring, 3000),
          "ring back: %s", ss_reader_what(&r));
    uint8_t shortbuf[100];
    CHECK(ss_read_blob(&r, "ring", shortbuf, sizeof shortbuf, &n) == SS_E_SIZE && n == 3000,
          "a short buffer not refused");
    uint64_t v = 0;
    CHECK(ss_read_u64(&r, "head", &v) == SS_OK && v == 1234567890123ull, "u64 head: %llu", (unsigned long long)v);
    const char* t = NULL;
    CHECK(ss_find_text(&r, "log", &t, &n) == SS_OK && n == 17 && !memcmp(t, "hello 42 world x\n", 17),
          "text: %.*s", (int)n, t ? t : "");
    ss_rec rec;
    CHECK(ss_rec_find(&r, SS_FOURCC('X', 'Y', 'Z', 'W'), "custom", &rec) == SS_OK && rec.len == 3 &&
          !memcmp(rec.data, "abc", 3), "tlv");
    CHECK(ss_rec_find(&r, SS_REC_BLOB, "nope", &rec) == SS_E_NOT_FOUND, "a missing record found");
    ss_time_info ti;
    CHECK(ss_time_read(img, &ti) == SS_OK && ti.guest_tb == fake_tb() && ti.tb_freq == 79800000ull &&
          ti.guest_ns == 5000100000ull && ti.flip_count == 1234 && ti.play_ms == 98765 &&
          ti.unix_ms == 1792512191000ull, "TIME: tb %llu ns %llu flips %u play %llu", (unsigned long long)ti.guest_tb,
          (unsigned long long)ti.guest_ns, ti.flip_count, (unsigned long long)ti.play_ms);
    typedef struct anc { char name[32]; uint64_t value; } anc;
    static const ss_field k_af[] = { SS_MEMBER(anc, name), SS_MEMBER(anc, value) };
    static const ss_list k_al = SS_LIST("anchors", k_af);
    CHECK(ss_reader_open(&r, img, SS_FOURCC('T', 'I', 'M', 'E')) == SS_OK && ss_recs_open(&r, &k_al, &it) == SS_OK &&
          it.count == 1, "anchors: %s", ss_reader_what(&r));
    anc a;
    CHECK(ss_recs_next(&it, NULL, &a) == 1 && !strcmp(a.name, "test.anchor") && a.value == 0xC0FFEEull, "anchor back");
    /* TIME's host instant is the one every later section was handed (FAKA's,
     * 300 orders later): one instant for every time source in the image */
    typedef struct hst { uint64_t qpc, qpc_freq; } hst;
    static const ss_field k_hf[] = { SS_MEMBER(hst, qpc), SS_MEMBER(hst, qpc_freq) };   /* (no NO_RESTORE: read back) */
    static const ss_list k_hl = SS_LIST("host", k_hf);
    hst hq = { 0, 0 };
    CHECK(ss_read_fields_at(&r, &k_hl, &hq) == SS_OK && hq.qpc && hq.qpc == g_a_qpc && hq.qpc_freq,
          "TIME host.qpc %llu, FAKA saw %llu (%s)", (unsigned long long)hq.qpc, (unsigned long long)g_a_qpc,
          ss_reader_what(&r));
    uint64_t cur = 0;
    int nrec = 0;
    while (ss_rec_next(&r, &cur, &rec) == 1) nrec++;
    CHECK(nrec == 3, "TIME: %d records", nrec);
}

static void check_layouts(const ss_image* img)
{
    ss_reader r;
    ss_reader_open(&r, img, FOURCC_A);
    int64_t wide = 0;                                      /* a_int grew to 8 bytes */
    const ss_field f1[] = { SS_FIELD_AS("a_int", wide), SS_FIELD(a_dbl), SS_FIELD(a_name), SS_FIELD(a_arr) };
    const ss_list l1 = SS_LIST("fake_a", f1);
    a_dbl = -1.0;
    CHECK(ss_read_fields(&r, &l1) == SS_E_LAYOUT && strstr(ss_reader_what(&r), "fake_a.a_int: 4 bytes in the image, 8"),
          "a size change: %s", ss_reader_what(&r));
    CHECK(a_dbl == -1.0, "a refused read wrote a field");
    ss_reader_open(&r, img, FOURCC_A);
    const ss_field f2[] = { SS_FIELD(a_int), SS_FIELD(a_dbl), SS_FIELD(a_name) };   /* a_arr dropped */
    const ss_list l2 = SS_LIST("fake_a", f2);
    CHECK(ss_read_fields(&r, &l2) == SS_E_LAYOUT && strstr(ss_reader_what(&r), "fake_a.a_arr: in the image, not in"),
          "a dropped field: %s", ss_reader_what(&r));
    static int a_new;
    ss_reader_open(&r, img, FOURCC_A);
    const ss_field f3[] = { SS_FIELD(a_int), SS_FIELD(a_dbl), SS_FIELD(a_name), SS_FIELD(a_arr), SS_FIELD(a_new) };
    const ss_list l3 = SS_LIST("fake_a", f3);
    CHECK(ss_read_fields(&r, &l3) == SS_E_LAYOUT && strstr(ss_reader_what(&r), "fake_a.a_new: not in the image"),
          "an added field: %s", ss_reader_what(&r));
    ss_reader_open(&r, img, FOURCC_A);
    a_new = 77;
    const ss_field f4[] = { SS_FIELD(a_int), SS_FIELD(a_dbl), SS_FIELD(a_name), SS_FIELD(a_arr),
                            SS_FIELD_F(a_new, SS_FF_OPTIONAL) };
    const ss_list l4 = SS_LIST("fake_a", f4);
    CHECK(ss_read_fields(&r, &l4) == SS_OK && a_new == 77 && a_dbl == 2.5, "an optional field: %s",
          ss_reader_what(&r));
    CHECK(ss_list_hash(&l1) != ss_list_hash(&k_a_list) && ss_list_hash(&l2) != ss_list_hash(&k_a_list),
          "the list hash did not move");
    ss_section_ops changed = k_a_ops;
    const ss_list* const lists[] = { &l1, &k_obj_list, NULL };
    changed.lists = lists;
    CHECK(ss_section_layout_hash(&changed) != ss_section_layout_hash(&k_a_ops), "the section layout hash did not move");
    ss_reader_open(&r, img, FOURCC_A);
    const ss_field f5[] = { SS_MEMBER(obj, id), SS_MEMBER(obj, value) };   /* a record list lost "tag" */
    const ss_list l5 = SS_LIST("objects", f5);
    ss_recs_it it;
    CHECK(ss_recs_open(&r, &l5, &it) == SS_E_LAYOUT && strstr(ss_reader_what(&r), "objects.tag"),
          "a record layout change: %s", ss_reader_what(&r));
}

static void* read_file(const char* p, uint64_t* n)
{
    FILE* f = fopen(p, "rb");
    if (!f) return NULL;
    fseek(f, 0, SEEK_END);
    const long k = ftell(f);
    fseek(f, 0, SEEK_SET);
    void* b = malloc((size_t)k);
    if (b && fread(b, 1, (size_t)k, f) != (size_t)k) { free(b); b = NULL; }
    fclose(f);
    *n = (uint64_t)k;
    return b;
}

/* The header CRC recomputed (header with hdr_crc 0, then both tables), as a
 * hand-edited file would carry it. The tables must be inside the file. */
static void reseal_file(uint8_t* fb)
{
    ss_img_hdr h;
    memcpy(&h, fb, sizeof h);
    h.hdr_crc = 0;
    uint32_t crc = ss_crc32c(0, &h, sizeof h);
    crc = ss_crc32c(crc, fb + h.sec_off, (size_t)h.nsections * sizeof(ss_sec_ent));
    crc = ss_crc32c(crc, fb + h.chunk_off, (size_t)h.nchunks * sizeof(ss_chunk_ent));
    memcpy(fb + offsetof(ss_img_hdr, hdr_crc), &crc, 4);
}

/* Crafted files whose offsets wrap a u64 sum: each passed the old bound
 * checks and then read outside the file. Refused, nothing read out of it. */
static void check_crafted(uint8_t* fb, uint64_t fn)
{
    char why[256];
    ss_image fi;
    ss_img_hdr h0;
    memcpy(&h0, fb, sizeof h0);
    uint8_t* save = (uint8_t*)malloc((size_t)h0.data_off);   /* header and both tables */
    if (!save) return;
    memcpy(save, fb, (size_t)h0.data_off);
    ss_img_hdr h;
    /* the section table "before" the file: sec_off + nsections * 64 wraps to 0 */
    h = h0;
    h.sec_off = 0 - (uint64_t)h.nsections * sizeof(ss_sec_ent);
    memcpy(fb, &h, sizeof h);
    CHECK(ss_image_parse(&fi, fb, fn, why, sizeof why) == SS_E_CORRUPT && strstr(why, "table bounds"),
          "a wrapping section table: %s", why);
    /* the data region: data_off + data_size wraps to 0 (CRC fixed) */
    h = h0;
    h.data_off = 0x100000000000ull;
    h.data_size = 0 - h.data_off;
    memcpy(fb, &h, sizeof h);
    reseal_file(fb);
    CHECK(ss_image_parse(&fi, fb, fn, why, sizeof why) == SS_E_CORRUPT && strstr(why, "table bounds"),
          "a wrapping data region: %s", why);
    /* a chunk size the format does not have */
    h = h0;
    h.chunk_bytes = 0xFFFFFFFFu;
    memcpy(fb, &h, sizeof h);
    reseal_file(fb);
    CHECK(ss_image_parse(&fi, fb, fn, why, sizeof why) == SS_E_CORRUPT && strstr(why, "table bounds"),
          "chunk_bytes 0xFFFFFFFF: %s", why);
    /* a section (and its chunks, so the coverage agrees) near 2^64: offset +
     * size wraps to size - 64, below data_size (CRC fixed) */
    memcpy(fb, save, (size_t)h0.data_off);
    ss_sec_ent* se = (ss_sec_ent*)(fb + h0.sec_off);
    ss_chunk_ent* ce = (ss_chunk_ent*)(fb + h0.chunk_off);
    const uint64_t hi_off = 0 - (uint64_t)64;       /* (TIME is far larger than 64 bytes) */
    for (uint32_t c = se[0].chunk0; c < se[0].chunk0 + se[0].nchunks; c++) ce[c].offset += hi_off - se[0].offset;
    se[0].offset = hi_off;
    reseal_file(fb);
    CHECK(ss_image_parse(&fi, fb, fn, why, sizeof why) == SS_E_CORRUPT && strstr(why, "out of bounds"),
          "a section whose offset + size wraps: %s", why);
    /* a chunk running past its section (the next chunk starting inside it) */
    memcpy(fb, save, (size_t)h0.data_off);
    for (uint32_t i = 0; i < h0.nsections; i++) {
        if (se[i].nchunks < 1 || se[i].size < 2) continue;
        ce[se[i].chunk0 + se[i].nchunks - 1].size += 1;
        break;
    }
    reseal_file(fb);
    CHECK(ss_image_parse(&fi, fb, fn, why, sizeof why) == SS_E_CORRUPT && strstr(why, "misplaced"),
          "a chunk past its section: %s", why);
    memcpy(fb, save, (size_t)h0.data_off);
    CHECK(ss_image_parse(&fi, fb, fn, why, sizeof why) == SS_OK, "parse once restored: %s", why);
    free(save);
}

int main(int argc, char** argv)
{
    setvbuf(stdout, NULL, _IONBF, 0);
    char dir[MAX_PATH];
    if (argc > 1) snprintf(dir, sizeof dir, "%s", argv[1]);
    else GetTempPathA(sizeof dir, dir);
    build_arena();
    a_int = -42; a_dbl = 2.5; strcpy(a_name, "kernel-a"); a_arr[3] = 0xDEADBEEFCAFEull;
    for (int i = 0; i < 8; i++) {
        g_objs[i].id = 0x100 + (uint32_t)i;
        g_objs[i].value = i * 1000 - 3;
        g_objs[i].used = (i == 1 || i == 4 || i == 6);
        snprintf(g_objs[i].tag, sizeof g_objs[i].tag, "obj%d", i);
        g_objs[i].host = &g_objs[i];
    }
    for (int i = 0; i < 3000; i++) g_ring[i] = (uint8_t)(i ^ 0x5C);

    /* ---- registration ---------------------------------------------------- */
    CHECK(ss_section_register(&k_b_ops) == 1, "FAKB not registered");
    CHECK(ss_section_register(&k_b_ops) == 0, "FAKB registered twice");
    CHECK(ss_section_register(&k_b_dup) == 0, "another FAKB registered");
    CHECK(ss_section_register(&k_c_ops) == 1, "FAKC not registered");
    CHECK(ss_section_register(NULL) == 0, "NULL registered");
    CHECK(ss_section_count() == 6, "%d sections (TIME MAPS GMEM FAKA FAKB FAKC)", ss_section_count());
    {   static const uint32_t want[] = { SS_FOURCC('T', 'I', 'M', 'E'), FOURCC_MAPS, FOURCC_GMEM, FOURCC_A, FOURCC_B,
                                         FOURCC_C };
        for (int i = 0; i < 6; i++) {
            char b[5], c[5];
            const ss_section_ops* o = ss_section_at(i);
            CHECK(o && o->fourcc == want[i], "capture order %d: %s, want %s", i, o ? ss_fourcc_str(o->fourcc, b) : "-",
                  ss_fourcc_str(want[i], c));
        } }
    CHECK(ss_section_find(FOURCC_A) == &k_a_ops && !ss_section_find(SS_FOURCC('N', 'O', 'P', 'E')), "find");

    /* ---- CRC32C ----------------------------------------------------------- */
    CHECK(ss_crc32c(0, "123456789", 9) == 0xE3069283u, "CRC32C check value %08X", ss_crc32c(0, "123456789", 9));
    {   static uint8_t big[100003];
        for (unsigned i = 0; i < sizeof big; i++) big[i] = (uint8_t)(i * 31 + (i >> 7));
        const uint32_t one = ss_crc32c(0, big, sizeof big);
        CHECK(ss_crc32c(ss_crc32c(0, big, 777), big + 777, sizeof big - 777) == one, "CRC32C does not chain"); }

    /* ---- a check() refuses -------------------------------------------------- */
    ss_state_set_arena(g_arena, ARENA_SIZE);
    ss_time_set_guest_clock(fake_tb, 79800000ull);
    CHECK(ss_time_anchor_add(&k_anchor) == 1, "anchor");
    ss_state_set_margin(8u * MB_);
    CHECK(ss_state_enable(), "enable");
    char why[256];
    uint32_t fc = 0;
    g_a_refuse = 1;
    CHECK(ss_state_check(why, sizeof why, &fc) == 9 && fc == FOURCC_A && strstr(why, "object 3"),
          "check: fourcc %08X why %s", fc, why);
    g_a_refuse = 0;
    CHECK(ss_state_check(why, sizeof why, &fc) == 0 && fc == 0, "check after the refusal");

    /* ---- capture ----------------------------------------------------------- */
    int r = capture(1, why, sizeof why, &fc);
    CHECK(r == SS_OK, "capture 1: %s", why);
    const ss_image* img = ss_image_last();
    CHECK(img && img->hdr.nsections == 6 && img->hdr.flags == 0 && img->hdr.seq == 1, "image 1");
    if (!img) { printf("test_ss_state: FAIL (no image)\n"); return 1; }
    printf("capture 1: %.1f KB in %u sections, %u chunks, %.2f ms (staging %.0f MB)\n",
           (double)img->hdr.file_size / 1024.0, img->hdr.nsections, img->hdr.nchunks, ss_state_capture_ms(),
           (double)ss_state_staging_bytes() / MB_);
    CHECK(ss_image_verify(img, why, sizeof why) == SS_OK, "verify: %s", why);
    CHECK(ss_image_validate(img, why, sizeof why) == SS_OK, "validate: %s", why);
    for (uint32_t i = 0; i < img->hdr.nsections; i++) CHECK((img->sec[i].offset & 4095u) == 0, "section %u unaligned", i);
    check_memory(img);
    check_round_trip(img);
    check_layouts(img);

    /* ---- CRC in RAM ---------------------------------------------------------- */
    {   const ss_sec_ent* e = ss_image_section(img, FOURCC_B);
        uint8_t* p = (uint8_t*)img->data + e->offset + 100;
        *p ^= 0x10;
        CHECK(ss_image_verify(img, why, sizeof why) == SS_E_CORRUPT && strstr(why, "FAKB"), "a flipped byte: %s", why);
        *p ^= 0x10;
        CHECK(ss_image_verify(img, why, sizeof why) == SS_OK, "verify after the repair: %s", why); }

    /* ---- the raw file ------------------------------------------------------------ */
    char path[MAX_PATH + 32];
    snprintf(path, sizeof path, "%stest_ss_state.p3ssraw", dir);
    double ms = 0;
    CHECK(ss_image_write_file(img, path, &ms, why, sizeof why) == SS_OK, "write: %s", why);
    uint64_t fn = 0;
    uint8_t* fb = (uint8_t*)read_file(path, &fn);
    CHECK(fb && fn == img->hdr.file_size, "file of %llu bytes, header says %llu", (unsigned long long)fn,
          (unsigned long long)img->hdr.file_size);
    if (fb) {
        ss_image fi;
        CHECK(ss_image_parse(&fi, fb, fn, why, sizeof why) == SS_OK, "parse: %s", why);
        CHECK(ss_image_verify(&fi, why, sizeof why) == SS_OK, "verify the file: %s", why);
        CHECK(ss_image_validate(&fi, why, sizeof why) == SS_OK, "validate the file: %s", why);
        check_round_trip(&fi);
        const ss_sec_ent* e = ss_image_section(&fi, FOURCC_GMEM);
        fb[fi.hdr.data_off + e->offset + 4096 * 2 + 7] ^= 1;
        CHECK(ss_image_verify(&fi, why, sizeof why) == SS_E_CORRUPT && strstr(why, "GMEM"), "a file byte: %s", why);
        fb[fi.hdr.data_off + e->offset + 4096 * 2 + 7] ^= 1;
        fb[offsetof(ss_img_hdr, build) + 3] ^= 1;          /* a byte no bound check looks at */
        CHECK(ss_image_parse(&fi, fb, fn, why, sizeof why) == SS_E_CORRUPT && strstr(why, "header CRC"),
              "a header byte: %s", why);
        fb[offsetof(ss_img_hdr, build) + 3] ^= 1;
        CHECK(ss_image_parse(&fi, fb, fn - 1, why, sizeof why) == SS_E_CORRUPT, "a truncated file parsed");
        CHECK(ss_image_parse(&fi, fb, fn, why, sizeof why) == SS_OK, "parse again: %s", why);
        /* an unknown mandatory section: FAKA's fourcc renamed in the table --
         * which the header CRC covers, so first refused as corrupt, then
         * (the CRC recomputed: header with hdr_crc 0, then both tables)
         * refused by name */
        ss_sec_ent* se = (ss_sec_ent*)(fb + fi.hdr.sec_off);
        for (uint32_t i = 0; i < fi.hdr.nsections; i++) if (se[i].fourcc == FOURCC_A) se[i].fourcc = SS_FOURCC('Z', 'Z', 'Z', 'Z');
        CHECK(ss_image_parse(&fi, fb, fn, why, sizeof why) == SS_E_CORRUPT, "a section table change parsed");
        ss_img_hdr h;
        memcpy(&h, fb, sizeof h);
        h.hdr_crc = 0;
        uint32_t crc = ss_crc32c(0, &h, sizeof h);
        crc = ss_crc32c(crc, fb + h.sec_off, (size_t)h.nsections * sizeof(ss_sec_ent));
        crc = ss_crc32c(crc, fb + h.chunk_off, (size_t)h.nchunks * sizeof(ss_chunk_ent));
        memcpy(fb + offsetof(ss_img_hdr, hdr_crc), &crc, 4);
        CHECK(ss_image_parse(&fi, fb, fn, why, sizeof why) == SS_OK, "parse after the CRC fix: %s", why);
        CHECK(ss_image_validate(&fi, why, sizeof why) == SS_E_LAYOUT && strstr(why, "ZZZZ is unknown"),
              "an unknown section: %s", why);
        check_crafted(fb, fn);
        free(fb);
    }
    DeleteFileA(path);

    /* ---- validation: a version changed under the image ---------------------- */
    k_c_ops.version = 2;
    CHECK(ss_image_validate(img, why, sizeof why) == SS_E_LAYOUT && strstr(why, "FAKC"), "version change: %s", why);
    k_c_ops.version = 1;

    /* ---- compression estimate --------------------------------------------------- */
    {   ss_compress_est e;
        CHECK(ss_image_estimate_compressed(img, FOURCC_GMEM, 32, &e) == SS_OK && e.chunks == 1 && e.of == 1 &&
              e.ratio > 0.0 && e.ratio <= 1.0, "estimate: %u of %u chunks ratio %.3f", e.chunks, e.of, e.ratio);
        printf("estimate: GMEM %u of %u chunk(s), %.1f%% (%.0f MB/s)\n", e.chunks, e.of, 100.0 * e.ratio, e.mb_s); }

    /* ---- misuse ---------------------------------------------------------------- */
    {   static const int modes[] = { 1, 2, 3 };
        static const int errs[] = { SS_E_STATE, SS_E_ARG, SS_E_CORRUPT };
        static const char* const what[] = { "left open", "member offset", "returned" };
        for (int k = 0; k < 3; k++) {
            g_c_mode = modes[k];
            r = capture(10 + (unsigned)k, why, sizeof why, &fc);
            CHECK(r == errs[k] && fc == FOURCC_C && strstr(why, what[k]) && !ss_image_last(),
                  "misuse %d: %d (%s) fourcc %08X", modes[k], r, why, fc);
        }
        g_c_mode = 0;
        CHECK(ss_write_u64(g_c_saved, "late", 1) == SS_E_STATE, "a write after the capture was taken"); }

    /* ---- overflow ------------------------------------------------------------- */
    g_big = 64u * MB_;
    const uint64_t cap0 = ss_state_staging_bytes();
    r = capture(20, why, sizeof why, &fc);
    CHECK(r == SS_E_OVERFLOW && fc == FOURCC_B && strstr(why, "full") && !ss_image_last() &&
          ss_state_need() > 64u * MB_, "overflow: %d (%s) fourcc %08X need %llu", r, why, fc,
          (unsigned long long)ss_state_need());
    r = capture(21, why, sizeof why, &fc);                 /* prepare grew to what was counted */
    img = ss_image_last();
    CHECK(r == SS_OK && img && ss_state_staging_bytes() > cap0 && ss_state_staging_bytes() >= ss_state_need(),
          "after the growth: %d (%s), staging %llu -> %llu", r, why, (unsigned long long)cap0,
          (unsigned long long)ss_state_staging_bytes());
    if (img) {
        ss_reader rd;
        const void* p = NULL;
        uint64_t n = 0;
        ss_reader_open(&rd, img, FOURCC_B);
        CHECK(ss_find_blob(&rd, "big", &p, &n) == SS_OK && n == 64u * MB_ && ((const uint8_t*)p)[n - 1] == 0xA5,
              "the big blob");
        CHECK(ss_image_verify(img, why, sizeof why) == SS_OK, "verify the big image: %s", why);
        check_memory(img);
        printf("capture 21: %.1f MB, %u chunks, %.2f ms, staging %.0f MB\n", (double)img->hdr.file_size / MB_,
               img->hdr.nchunks, ss_state_capture_ms(), (double)ss_state_staging_bytes() / MB_);
        if (argc > 2) {                                    /* "keep": an image for tools/ss_inspect.py */
            snprintf(path, sizeof path, "%stest_ss_state_keep.p3ssraw", dir);
            CHECK(ss_image_write_file(img, path, &ms, why, sizeof why) == SS_OK, "keep: %s", why);
            printf("kept %s\n", path);
        }
    }

    /* ---- no arena ---------------------------------------------------------------- */
    g_big = 0;
    ss_state_set_arena(NULL, 0);
    r = capture(30, why, sizeof why, &fc);
    img = ss_image_last();
    CHECK(r == SS_OK && img && (img->hdr.flags & SS_IMG_NO_ARENA), "no arena: %d flags %u", r, img ? img->hdr.flags : 0);

    /* ---- the capture order under concurrent first use (SS1; last: it adds sections) ----
     * Each registration makes the order be built again at its next use, as at
     * boot; 8 threads then ask for it at once. Orders spread over the bands, in
     * no relation to the registration order, so the sort moves entries. */
    {   static ss_section_ops race_ops[40];
        const int n0 = ss_section_count();
        int rounds = 0;
        CHECK(ss_state_order_check(why, sizeof why) == 0, "the order before the race: %s", why);
        for (int k = 0; k < 40 && n0 + k + 1 <= SS_SECTION_MAX; k++) {
            ss_section_ops* o = &race_ops[k];
            memset(o, 0, sizeof *o);
            o->fourcc = SS_FOURCC('R', 'C', (char)('0' + k / 10), (char)('0' + k % 10));
            o->version = 1;
            o->order = (int)((unsigned)(k * 7919) % 1600u);
            o->name = "race";
            if (ss_section_register(o) != 1) { CHECK(0, "race section %d not registered", k); break; }
            g_race_want = n0 + k + 1;                        /* (no ss_section_count here: it would sort) */
            InterlockedExchange(&g_race_go, 0);
            InterlockedExchange(&g_race_in, 0);
            HANDLE th[RACE_THREADS];
            int nt = 0;
            for (int t = 0; t < RACE_THREADS; t++)
                if ((th[nt] = CreateThread(NULL, 0, race_thread, NULL, 0, NULL)) != NULL) nt++;
            while (g_race_in < nt) YieldProcessor();
            InterlockedExchange(&g_race_go, 1);
            WaitForMultipleObjects((DWORD)nt, th, TRUE, INFINITE);
            for (int t = 0; t < nt; t++) CloseHandle(th[t]);
            rounds++;
        }
        CHECK(g_race_bad == 0, "%ld thread(s) of %d rounds x %d were handed a broken capture order (first: %s)",
              g_race_bad, rounds, RACE_THREADS, g_race_what);
        CHECK(ss_section_count() == n0 + rounds, "%d sections after the race, want %d", ss_section_count(), n0 + rounds);
        CHECK(ss_state_order_check(why, sizeof why) == 0, "the order after the race: %s", why);
        printf("capture order under concurrent first use: %d rounds x %d threads, %ld broken\n", rounds, RACE_THREADS,
               g_race_bad);
    }

    /* ---- the order check refuses a broken order (the SS1 review) ---- */
    {   const ss_section_ops* ord[SS_SECTION_MAX];
        static ss_section_ops stranger;
        stranger.fourcc = SS_FOURCC('S', 'T', 'R', 'G');
        const int n = ss_section_count();
        for (int i = 0; i < n; i++) ord[i] = ss_section_at(i);
        CHECK(n >= 3 && ss_state_order_check_list(ord, n, why, sizeof why) == 0, "the order as built (%d): %s", n, why);
        CHECK(ss_state_order_check_list(ord, n - 1, why, sizeof why) && strstr(why, "holds"), "one missing: '%s'", why);
        const ss_section_ops* keep = ord[1];
        ord[1] = ord[0];
        CHECK(ss_state_order_check_list(ord, n, why, sizeof why) && strstr(why, "twice"), "one twice: '%s'", why);
        ord[1] = &stranger;
        CHECK(ss_state_order_check_list(ord, n, why, sizeof why) && strstr(why, "no registered"), "unknown: '%s'", why);
        ord[1] = keep;
        int i = 1;
        while (i < n && ord[i - 1]->order == ord[i]->order) i++;
        CHECK(i < n, "no two sections of different order");
        if (i < n) {
            const ss_section_ops* t = ord[i - 1];
            ord[i - 1] = ord[i];
            ord[i] = t;
            CHECK(ss_state_order_check_list(ord, n, why, sizeof why) && strstr(why, "out of"), "swapped: '%s'", why);
            ord[i] = ord[i - 1];
            ord[i - 1] = t;
        }
        CHECK(ss_state_order_check_list(ord, n, why, sizeof why) == 0, "restored: %s", why);
        CHECK(ss_state_order_check(why, sizeof why) == 0, "the live order after the refusals: %s", why);
        printf("capture order check: a section missing, twice, unknown and out of order refused\n");
    }

    printf("test_ss_state: %s\n", g_fail ? "FAIL" : "PASS");
    return g_fail ? 1 : 0;
}
