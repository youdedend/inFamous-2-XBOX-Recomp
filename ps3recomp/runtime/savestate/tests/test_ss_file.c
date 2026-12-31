/*
 * test_ss_file -- the save-state slot file (runtime/savestate/ss_file.c, P3SS
 * v1) and the window menu's slot reader (ss_slots.c), with no game: ss_state.c
 * for real images of a fake arena and two fake sections, ss_ui.c for the
 * folder and the labels, and stand-ins for the four ss_core.c calls the slot
 * glue makes.
 *
 *   clang-cl /nologo /O2 /MD -D_CRT_SECURE_NO_WARNINGS -Iinclude
 *            runtime/savestate/tests/test_ss_file.c runtime/savestate/ss_file.c
 *            runtime/savestate/ss_slots.c runtime/savestate/ss_state.c runtime/savestate/ss_ui.c
 *            /Fe:test_ss_file.exe && test_ss_file.exe <scratch dir>
 *
 * Checks: the header layout (4096 bytes, the section table at 448); a write /
 * read round trip with each codec (none, xpress, xpress_huff) on 1 and 4
 * threads: every section's bytes equal, the image valid, the metadata and the
 * thumbnail back, incompressible chunks stored as they are, compressible ones
 * smaller; .tmp / .bak / rename (a second write keeps the first as .bak, no
 * .tmp left, a failed write leaves the slot as it was); every refusal, with
 * its user-facing reason and the menu's short one: not a save state, a
 * header CRC, a cut-short file, another game, another EBOOT, another build
 * (build id), an unknown mandatory section, a section laid out differently,
 * another SPU table, a damaged chunk table, a damaged chunk (CRC and
 * decompression), crafted offsets past the end; the slot reader (label
 * notes, damaged / incompatible / empty slots, the cache following a
 * rewrite); the play-time text.
 * M7b, the build policy: a state of another build id whose layouts, sections
 * and SPU table agree loads with SS_COMPAT_OTHER_BUILD (ss_file_load and
 * ss_file_check_compat_ex), and is refused only with check_build = 1; a
 * changed layout, an unknown or a missing section and another SPU table are
 * refused for another build too, each with its short reason; the reader tags
 * a loadable other-build slot "(older build)" / "(newer build)" / "(another
 * build)" by the link stamps (ss_file_build_order) and greys a mismatched one
 * with its reason. The undo point (ss_slots_undo_write / _settle): the first
 * one, a refused load putting the previous one back (or removing a first
 * one), a done load dropping the previous, and an undo of an undo swapping.
 */
#include "../ss_file.h"
#include "../ss_slots.h"
#include "../ss_core.h"
#include "../ss_state.h"
#include "../ss_ui.h"

#include <windows.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static int g_fail, g_checks;
#define CHECK(c, ...) do { g_checks++; if (!(c)) { g_fail++; printf("FAIL %s:%d: ", __FILE__, __LINE__); \
                                                     printf(__VA_ARGS__); printf("\n"); } } while (0)
#define MB_ (1024u * 1024u)
#define FOURCC_A SS_FOURCC('F', 'K', 'A', '1')
#define FOURCC_B SS_FOURCC('F', 'K', 'B', '1')

/* ---- stand-ins for ss_core.c (the slot glue's calls) --------------------- */
volatile int g_ss_armed = 0;
unsigned ss_flip_count(void) { return 0; }
void ss_add_check(int reason, ss_check_fn fn) { (void)reason; (void)fn; }
void ss_set_save_at_sink(ss_save_at_sink_fn fn) { (void)fn; }
int  ss_request_submit(const ss_request* r) { (void)r; return SS_R_OFF; }
void ss_last_request(ss_request_result* out) { memset(out, 0, sizeof *out); }
const char* ss_reason_text(int r) { (void)r; return "refused"; }
const char* ss_reason_name(int r) { (void)r; return "refused"; }

/* ---- the fake arena and sections ----------------------------------------- */
#define ARENA_SIZE (16u * MB_)
static uint8_t* g_arena;
static uint32_t g_rng = 12345;
static uint32_t rnd(void) { g_rng = g_rng * 1664525u + 1013904223u; return g_rng >> 8; }

static void build_arena(void)
{
    g_arena = (uint8_t*)VirtualAlloc(NULL, ARENA_SIZE, MEM_RESERVE, PAGE_READWRITE);
    if (!g_arena || !VirtualAlloc(g_arena, 7u * MB_, MEM_COMMIT, PAGE_READWRITE)) { printf("no arena\n"); exit(2); }
    for (uint32_t i = 0; i < 3u * MB_; i++) g_arena[i] = (uint8_t)("save states, slot files "[i % 24] + (i / 4096) % 3);
    for (uint32_t i = 3u * MB_; i < 5u * MB_; i++) g_arena[i] = (uint8_t)rnd();    /* incompressible */
    /* 5..7 MB stays zero (committed, no non-zero page) */
}

static int      a_int = 77;
static char     a_name[24] = "fake kernel";
static uint64_t a_arr[8] = { 1, 2, 3, 4, 5, 6, 7, 8 };
static const ss_field k_a_fields[] = { SS_FIELD(a_int), SS_FIELD(a_name), SS_FIELD(a_arr) };
static const ss_list k_a_list = SS_LIST("fake_a", k_a_fields);
static const ss_list* const k_a_lists[] = { &k_a_list, NULL };
static int a_capture(ss_writer* w) { ss_write_fields(w, &k_a_list); return ss_writer_error(w); }
static const ss_section_ops k_a_ops = {
    FOURCC_A, 1, 0, SS_ORDER_KERNEL, NULL, a_capture, NULL, NULL, NULL, "fake kernel", k_a_lists, NULL,
};
SS_SECTION_REGISTER(k_a_ops)

static uint8_t* g_bblob;
#define BBLOB (2u * MB_ + 12345u)
static int b_capture(ss_writer* w)
{
    ss_write_blob(w, "blob", g_bblob, BBLOB);
    ss_write_u64(w, "image_table", 0);                     /* (not SPUC: never read as one) */
    return ss_writer_error(w);
}
static uint64_t b_hint(void) { return BBLOB + 64u * 1024u; }
static const ss_section_ops k_b_ops = {
    FOURCC_B, 3, 0, SS_ORDER_GCM, NULL, b_capture, NULL, NULL, NULL, "fake blobs", NULL, b_hint,
};
SS_SECTION_REGISTER(k_b_ops)

static uint64_t fake_tb(void) { return 79800000ull * 42 + 798ull; }

static const ss_image* capture(void)
{
    ss_capture_info ci;
    memset(&ci, 0, sizeof ci);
    ci.seq = 1; ci.purpose = 2; ci.flip_count = 4321; ci.play_ms = 3723000; ci.unix_ms = 1792512191000ull;
    char why[200] = "";
    uint32_t fc = 0;
    if (ss_state_prepare(why, sizeof why) != SS_OK) { printf("prepare: %s\n", why); return NULL; }
    if (ss_state_capture(&ci, why, sizeof why, &fc) != SS_OK) { printf("capture: %s\n", why); return NULL; }
    ss_state_seal();
    return ss_image_last();
}

/* ---- helpers -------------------------------------------------------------- */
static char g_dir[MAX_PATH];
static void path_of(char* b, size_t n, const char* name) { snprintf(b, n, "%s\\%s", g_dir, name); }
static int exists(const char* p) { return GetFileAttributesA(p) != INVALID_FILE_ATTRIBUTES; }
static uint8_t* read_all(const char* p, size_t* n)
{
    FILE* f = fopen(p, "rb");
    if (!f) return NULL;
    fseek(f, 0, SEEK_END);
    *n = (size_t)ftell(f);
    fseek(f, 0, SEEK_SET);
    uint8_t* b = (uint8_t*)malloc(*n ? *n : 1);
    if (b && fread(b, 1, *n, f) != *n) { free(b); b = NULL; }
    fclose(f);
    return b;
}
static void write_all(const char* p, const void* b, size_t n)
{
    FILE* f = fopen(p, "wb");
    if (f) { fwrite(b, 1, n, f); fclose(f); }
}
/* a header field changed, its CRC (and, when asked, its layout hash) made right again */
static void fix_header(uint8_t* file, int relayout)
{
    p3ss_hdr* h = (p3ss_hdr*)file;
    if (relayout) {
        uint64_t lh = 1469598103934665603ull;
        for (uint32_t i = 0; i < h->img_nsections; i++) {
            if (h->sec[i].flags & SS_SEC_INFO) continue;
            const uint8_t* b = (const uint8_t*)&h->sec[i].fourcc;
            for (int k = 0; k < 4; k++) { lh ^= b[k]; lh *= 1099511628211ull; }
            b = (const uint8_t*)&h->sec[i].layout_hash;
            for (int k = 0; k < 8; k++) { lh ^= b[k]; lh *= 1099511628211ull; }
        }
        h->layout_hash = lh;
    }
    h->header_crc32c = 0;
    h->header_crc32c = ss_crc32c(0, h, sizeof *h);
}

static const uint8_t k_png[] = { 0x89, 'P', 'N', 'G', '\r', '\n', 0x1a, '\n', 1, 2, 3, 4, 5, 6, 7, 8, 9 };
static int g_thumb_calls;
static int thumb(void* user, const void** png, size_t* n)
{
    (void)user;
    g_thumb_calls++;
    *png = k_png;
    *n = sizeof k_png;
    return 1;
}

static ss_file_meta meta(void)
{
    ss_file_meta m;
    memset(&m, 0, sizeof m);
    snprintf(m.title_id, sizeof m.title_id, "BCUS98125");
    snprintf(m.disc_ver, sizeof m.disc_ver, "01.04");
    for (int i = 0; i < 20; i++) m.eboot_sha1[i] = (uint8_t)(i * 13 + 1);
    snprintf(m.build_id, sizeof m.build_id, "test build 1 | 00000001");
    snprintf(m.mission, sizeof m.mission, "3. Forward Momentum");
    m.spu_table_hash = 0x5150ull;
    m.cont_hash = 0xC047ull;
    m.aspect = 64.0 / 27.0;
    m.game_mode = P3SS_MODE_GAMEPLAY;
    m.slot = 3;
    m.pause_us = 123456;
    return m;
}

static ss_file_identity ident(void)
{
    ss_file_identity id;
    memset(&id, 0, sizeof id);
    snprintf(id.title_id, sizeof id.title_id, "BCUS98125");
    snprintf(id.disc_ver, sizeof id.disc_ver, "01.04");
    for (int i = 0; i < 20; i++) id.eboot_sha1[i] = (uint8_t)(i * 13 + 1);
    id.have_sha1 = 1;
    snprintf(id.build_id, sizeof id.build_id, "test build 1 | 00000001");
    id.spu_table_hash = 0x5150ull;
    id.check_build = 1;
    return id;
}

/* every section of b equals a's, byte for byte */
static void check_same(const ss_image* a, const ss_image* b, const char* what)
{
    CHECK(a->hdr.nsections == b->hdr.nsections && a->hdr.data_size == b->hdr.data_size &&
          a->hdr.layout_hash == b->hdr.layout_hash, "%s: header differs", what);
    for (uint32_t i = 0; i < a->hdr.nsections && i < b->hdr.nsections; i++) {
        const ss_sec_ent* x = &a->sec[i];
        const ss_sec_ent* y = &b->sec[i];
        char f[5];
        CHECK(x->fourcc == y->fourcc && x->size == y->size && !memcmp(a->data + x->offset, b->data + y->offset, x->size),
              "%s: section %s differs", what, ss_fourcc_str(x->fourcc, f));
    }
    char why[200];
    CHECK(ss_image_validate(b, why, sizeof why) == SS_OK, "%s: validate: %s", what, why);
}

/* the mission text in a slot file's header ("(none)" if it cannot be read) */
static const char* mission_of(const char* p)
{
    static char out[4][96];
    static int k;
    char* o = out[k++ & 3];
    p3ss_hdr h;
    char why[200];
    if (ss_file_read_header(p, &h, why, sizeof why, NULL) != SS_OK) snprintf(o, 96, "(none)");
    else snprintf(o, 96, "%s", h.mission);
    return o;
}

static void expect_refused(const char* path, const ss_file_identity* id, int err, const char* short_want,
                           const char* why_has, const char* what)
{
    ss_file_image fi;
    char why[300] = "";
    const char* sw = "";
    const int e = ss_file_load(path, id, 2, &fi, NULL, why, sizeof why, &sw);
    CHECK(e != SS_OK && (!err || e == err) && sw && !strcmp(sw, short_want) && strstr(why, why_has),
          "%s: got %d '%s' (%s); wanted %d '%s' with '%s'", what, e, sw ? sw : "", why, err, short_want, why_has);
    if (e == SS_OK) ss_file_image_free(&fi);
}

int main(int argc, char** argv)
{
    snprintf(g_dir, sizeof g_dir, "%s", argc > 1 ? argv[1] : ".\\test_ss_file");
    CreateDirectoryA(g_dir, NULL);
    printf("test_ss_file in %s\n", g_dir);
    CHECK(sizeof(p3ss_hdr) == 4096 && offsetof(p3ss_hdr, sec) == 448 && sizeof(p3ss_sec) == 56 &&
          sizeof(p3ss_chunk) == 24, "layout: hdr %zu sec@%zu", sizeof(p3ss_hdr), offsetof(p3ss_hdr, sec));
    CHECK(ss_file_codec_parse("xpress_huff") == P3SS_CODEC_XPRESS_HUFF && ss_file_codec_parse("NONE") == 0 &&
          ss_file_codec_parse("xpress") == 1 && ss_file_codec_parse("zip") == -1, "codec names");
    char pt[32];
    ss_slots_fmt_play(3723000, pt, sizeof pt);
    CHECK(!strcmp(pt, "1:02:03"), "play %s", pt);
    ss_slots_fmt_play(42500, pt, sizeof pt);
    CHECK(!strcmp(pt, "0:42"), "play %s", pt);

    build_arena();
    g_bblob = (uint8_t*)malloc(BBLOB);
    for (uint32_t i = 0; i < BBLOB; i++) g_bblob[i] = i < MB_ ? (uint8_t)(i % 251) : (uint8_t)rnd();
    ss_state_set_arena(g_arena, ARENA_SIZE);
    ss_time_set_guest_clock(fake_tb, 79800000ull);
    ss_state_set_margin(4u * MB_);
    CHECK(ss_state_enable(), "enable");
    const ss_image* img = capture();
    CHECK(img != NULL, "capture");
    if (!img) return 1;
    printf("image: %.1f MB, %u sections, %u chunks\n", (double)img->hdr.file_size / MB_, img->hdr.nsections,
           img->hdr.nchunks);

    /* ---- round trips ---------------------------------------------------- */
    const ss_file_identity id = ident();
    char path[MAX_PATH], tmp[MAX_PATH + 8], bak[MAX_PATH + 8];
    path_of(path, sizeof path, "rt.p3ss");
    snprintf(tmp, sizeof tmp, "%s.tmp", path);
    snprintf(bak, sizeof bak, "%s.bak", path);
    DeleteFileA(path); DeleteFileA(bak);
    const int codecs[3] = { P3SS_CODEC_NONE, P3SS_CODEC_XPRESS, P3SS_CODEC_XPRESS_HUFF };
    uint64_t size_none = 0, size_huff = 0;
    for (int c = 0; c < 3; c++)
        for (int th = 1; th <= 4; th += 3) {
            ss_file_meta m = meta();
            ss_file_wopts o;
            memset(&o, 0, sizeof o);
            o.codec = codecs[c];
            o.threads = th;
            o.thumb = thumb;
            o.keep_bak = 1;
            ss_file_stats st;
            char why[300] = "", what[64];
            snprintf(what, sizeof what, "%s x%d", ss_file_codec_name(codecs[c]), th);
            const int e = ss_file_write(path, img, &m, &o, &st, why, sizeof why);
            CHECK(e == SS_OK, "%s: write: %s", what, why);
            CHECK(!exists(tmp), "%s: .tmp left", what);
            printf("%-15s %.2f MB (%.1f%%), %u of %u chunks stored, %.0f ms (codec %.0f ms)\n", what,
                   (double)st.file_bytes / MB_, 100.0 * st.ratio, st.stored_none, st.chunks, st.ms_total, st.ms_codec);
            if (codecs[c] == P3SS_CODEC_NONE) { size_none = st.file_bytes; CHECK(st.stored_none == st.chunks, "%s", what); }
            else CHECK(st.stored_none >= 3 && st.stored_none < st.chunks, "%s: %u of %u stored", what, st.stored_none,
                       st.chunks);   /* the random MBs stay as they are, the rest shrinks */
            if (codecs[c] == P3SS_CODEC_XPRESS_HUFF) size_huff = st.file_bytes;
            ss_file_image fi;
            ss_file_stats rs;
            const char* sw = "";
            CHECK(ss_file_load(path, &id, th, &fi, &rs, why, sizeof why, &sw) == SS_OK, "%s: load: %s", what, why);
            if (fi.buf) {
                check_same(img, &fi.img, what);
                CHECK(!strcmp(fi.hdr.mission, "3. Forward Momentum") && fi.hdr.slot == 3 && fi.hdr.flip_count == 4321 &&
                      fi.hdr.play_time_ms == 3723000 && fi.hdr.created_unix_ms == 1792512191000ull &&
                      fi.hdr.game_mode == P3SS_MODE_GAMEPLAY && fi.hdr.pause_us == 123456 &&
                      fi.hdr.guest_time_ns == 42000010000ull && fi.hdr.spu_table_hash == 0x5150ull,
                      "%s: metadata (mission '%s' play %llu tns %llu)", what, fi.hdr.mission,
                      (unsigned long long)fi.hdr.play_time_ms, (unsigned long long)fi.hdr.guest_time_ns);
                CHECK(fi.thumb_n == sizeof k_png && !memcmp(fi.thumb, k_png, sizeof k_png), "%s: thumbnail", what);
                ss_file_image_free(&fi);
            }
            CHECK(exists(bak) == !(c == 0 && th == 1), "%s: .bak", what);
        }
    CHECK(size_huff && size_huff < size_none * 3 / 4, "compression: %llu vs %llu", (unsigned long long)size_huff,
          (unsigned long long)size_none);
    /* .bak holds the previous version */
    {
        size_t n1 = 0, n2 = 0;
        uint8_t* cur = read_all(path, &n1);
        ss_file_meta m = meta();
        snprintf(m.mission, sizeof m.mission, "second");
        ss_file_wopts o;
        memset(&o, 0, sizeof o);
        o.codec = P3SS_CODEC_XPRESS_HUFF;
        o.keep_bak = 1;
        char why[300];
        CHECK(ss_file_write(path, img, &m, &o, NULL, why, sizeof why) == SS_OK, "rewrite: %s", why);
        uint8_t* old = read_all(bak, &n2);
        CHECK(cur && old && n1 == n2 && !memcmp(cur, old, n1), ".bak is the previous file");
        p3ss_hdr h;
        CHECK(ss_file_read_header(path, &h, why, sizeof why, NULL) == SS_OK && !strcmp(h.mission, "second"),
              "the new file is in place");
        free(cur); free(old);
        /* a write that cannot happen (a directory in the way of .tmp) leaves the slot */
        CreateDirectoryA(tmp, NULL);
        CHECK(ss_file_write(path, img, &m, &o, NULL, why, sizeof why) == SS_E_IO, "a failed write: %s", why);
        CHECK(ss_file_read_header(path, &h, why, sizeof why, NULL) == SS_OK && !strcmp(h.mission, "second"),
              "a failed write leaves the slot as it was");
        RemoveDirectoryA(tmp);
    }

    /* ---- refusals -------------------------------------------------------- */
    size_t n = 0;
    uint8_t* good = read_all(path, &n);
    CHECK(good && n > 4096, "read back");
    char bad[MAX_PATH];
    path_of(bad, sizeof bad, "bad.p3ss");
    uint8_t* b = (uint8_t*)malloc(n);
#define CRAFT(stmt) do { memcpy(b, good, n); stmt; write_all(bad, b, n); } while (0)
    CRAFT(b[0] = 'X');
    expect_refused(bad, &id, SS_E_CORRUPT, "not a save state", "not a save-state file", "magic");
    CRAFT(b[300] ^= 1);
    expect_refused(bad, &id, SS_E_CORRUPT, "damaged", "header fails its CRC", "header CRC");
    memcpy(b, good, n);
    write_all(bad, b, n - 100);
    expect_refused(bad, &id, SS_E_CORRUPT, "damaged", "cut short", "truncated");
    write_all(bad, b, 2000);
    expect_refused(bad, &id, SS_E_CORRUPT, "damaged", "cut short", "truncated in the header");
    CRAFT(((p3ss_hdr*)b)->title_id[4] = '7'; fix_header(b, 0));
    expect_refused(bad, &id, SS_E_STATE, "another game", "another game", "title");
    CRAFT(((p3ss_hdr*)b)->eboot_sha1[7] ^= 0x40; fix_header(b, 0));
    expect_refused(bad, &id, SS_E_STATE, "another game version", "another EBOOT", "EBOOT");
    CRAFT(((p3ss_hdr*)b)->build_id[5] = 'X'; fix_header(b, 0));
    expect_refused(bad, &id, SS_E_STATE, "made by another build", "another build of the game's port", "build id");
    {   /* the build policy (M7b): the same file loads with a warning when the build is not checked */
        ss_file_identity loose = id;
        loose.check_build = 0;
        ss_file_image fi;
        char why[300];
        CHECK(ss_file_load(bad, &loose, 2, &fi, NULL, why, sizeof why, NULL) == SS_OK, "build not checked: %s", why);
        CHECK(fi.compat_warn == SS_COMPAT_OTHER_BUILD, "another build's state carries the warning (%u)", fi.compat_warn);
        ss_file_image_free(&fi);
        CHECK(ss_file_load(path, &loose, 2, &fi, NULL, why, sizeof why, NULL) == SS_OK && fi.compat_warn == 0,
              "this build's own state: no warning (%u) %s", fi.compat_warn, why);
        ss_file_image_free(&fi);
        p3ss_hdr h;
        uint32_t warn = 99;
        const char* sw = "x";
        CHECK(ss_file_read_header(bad, &h, why, sizeof why, NULL) == SS_OK &&
              ss_file_check_compat_ex(&h, &loose, why, sizeof why, &sw, &warn) == SS_OK &&
              warn == SS_COMPAT_OTHER_BUILD && !*sw, "check_compat_ex: warn %u '%s'", warn, sw);
        warn = 99;
        CHECK(ss_file_check_compat_ex(&h, &id, why, sizeof why, &sw, &warn) == SS_E_STATE && warn == 0 &&
              !strcmp(sw, "made by another build") && strstr(why, "build_check = 1"),
              "strict: refused, no warning (%u) '%s' %s", warn, sw, why);
        CHECK(ss_file_check_compat(&h, &loose, why, sizeof why, NULL) == SS_OK, "the plain check agrees");
    }
    /* which build was linked first: the link stamps */
    CHECK(ss_file_build_order("1.04 Oct 26 2026 21:32:47 | 6AE05CDA-0A5A3000",
                              "1.04 Oct 26 2026 21:32:47 | 6AE06214-0A5BC000") == -1, "older");
    CHECK(ss_file_build_order("x | 6AE06214-0A5BC000", "y | 6AE05CDA-0A5A3000") == 1, "newer");
    CHECK(ss_file_build_order("x | 6AE06214-0A5BC000", "y | 6AE06214-0A5A3000") == 0, "the same stamp");
    CHECK(ss_file_build_order("an older build", "y | 6AE06214-0A5A3000") == 0, "no stamp: unknown");
    CHECK(ss_file_build_order("a | b | 00000002-1", "c | 00000003-1") == -1, "the last ' | ' counts");
    CHECK(ss_file_build_order("a | zz", "c | 00000003-1") == 0 && ss_file_build_order(NULL, "c | 1") == 0, "junk");
    {   /* an unknown mandatory section / a section laid out differently */
        const p3ss_hdr* gh = (const p3ss_hdr*)good;
        uint32_t ia = 0;
        while (ia < gh->img_nsections && gh->sec[ia].fourcc != FOURCC_A) ia++;
        CHECK(ia < gh->img_nsections, "FKA1 in the header");
        CRAFT(((p3ss_hdr*)b)->sec[ia].fourcc = SS_FOURCC('Z', 'Z', 'Z', 'Z'); fix_header(b, 1));
        expect_refused(bad, &id, SS_E_LAYOUT, "another build: unknown data", "section ZZZZ this build does not know",
                       "unknown");
        CRAFT(((p3ss_hdr*)b)->sec[ia].layout_hash ^= 1; fix_header(b, 1));
        expect_refused(bad, &id, SS_E_LAYOUT, "another build: layout changed", "FKA1 (fake kernel) is laid out differently",
                       "layout");
        CRAFT(((p3ss_hdr*)b)->sec[ia].layout_hash ^= 1; fix_header(b, 0));
        expect_refused(bad, &id, SS_E_CORRUPT, "damaged", "section layouts", "layout hash inconsistent");
        /* another SPU table */
        ss_file_identity other = id;
        other.spu_table_hash = 0x9999;
        expect_refused(path, &other, SS_E_LAYOUT, "another build: SPU code changed", "SPU program table", "SPU table");
        /* M7b: a NEWER build reading these files under the policy (check_build 0, another build id): the good
         * file loads with the warning; every guard still refuses, with no warning */
        ss_file_identity nb = id;
        nb.check_build = 0;
        snprintf(nb.build_id, sizeof nb.build_id, "test build 2 | 00000002-00000000");
        {
            ss_file_image fi;
            char why[300];
            CHECK(ss_file_load(path, &nb, 2, &fi, NULL, why, sizeof why, NULL) == SS_OK &&
                  fi.compat_warn == SS_COMPAT_OTHER_BUILD, "policy: another build, layouts agree -> loads, warn %u: %s",
                  fi.compat_warn, why);
            if (fi.buf) check_same(img, &fi.img, "policy load");
            ss_file_image_free(&fi);
            ss_file_identity strict = nb;
            strict.check_build = 1;
            expect_refused(path, &strict, SS_E_STATE, "made by another build", "build_check = 1", "strict, another build");
        }
        CRAFT(((p3ss_hdr*)b)->sec[ia].layout_hash ^= 1; fix_header(b, 1));
        expect_refused(bad, &nb, SS_E_LAYOUT, "another build: layout changed", "FKA1 (fake kernel) is laid out"
                       " differently", "policy: a layout changed");
        CRAFT(((p3ss_hdr*)b)->sec[ia].version += 1; fix_header(b, 1));
        expect_refused(bad, &nb, SS_E_LAYOUT, "another build: layout changed", "(version 2, layout", "policy: a version");
        CRAFT(((p3ss_hdr*)b)->sec[ia].fourcc = SS_FOURCC('Z', 'Z', 'Z', 'Z'); fix_header(b, 1));
        expect_refused(bad, &nb, SS_E_LAYOUT, "another build: unknown data", "section ZZZZ this build does not know",
                       "policy: an unknown section");
        {
            ss_file_identity nbs = nb;
            nbs.spu_table_hash = 0x9999;
            expect_refused(path, &nbs, SS_E_LAYOUT, "another build: SPU code changed", "SPU program table",
                           "policy: another SPU table");
            p3ss_hdr h;
            char why[300];
            uint32_t warn = 7;
            CHECK(ss_file_read_header(path, &h, why, sizeof why, NULL) == SS_OK &&
                  ss_file_check_compat_ex(&h, &nbs, why, sizeof why, NULL, &warn) == SS_E_LAYOUT && warn == 0,
                  "a refusal carries no warning (%u)", warn);
        }
        /* the game is still checked first: another EBOOT under the policy */
        CRAFT(((p3ss_hdr*)b)->eboot_sha1[3] ^= 0x10; fix_header(b, 0));
        expect_refused(bad, &nb, SS_E_STATE, "another game version", "another EBOOT", "policy: another EBOOT");
        /* a damaged chunk table, a damaged chunk, an offset past the end */
        uint32_t ib = 0;
        while (ib < gh->img_nsections && gh->sec[ib].fourcc != FOURCC_B) ib++;
        const uint64_t toff = gh->sec[ib].offset;
        CRAFT(b[toff + 3] ^= 0x10);
        expect_refused(bad, &id, SS_E_CORRUPT, "damaged", "chunk table fails its CRC", "chunk table");
        const p3ss_chunk* c0 = (const p3ss_chunk*)(good + toff);
        CRAFT(b[c0->off + c0->stored / 2] ^= 0x5A);
        expect_refused(bad, &id, SS_E_CORRUPT, "damaged", "section FKB1, chunk 0", "chunk bytes");
        CRAFT({ p3ss_chunk* c = (p3ss_chunk*)(b + toff); c->off = n - 10; p3ss_hdr* h = (p3ss_hdr*)b;
                h->sec[ib].crc32c = ss_crc32c(0, b + toff, (size_t)h->sec[ib].nchunks * sizeof(p3ss_chunk));
                fix_header(b, 0); });
        expect_refused(bad, &id, SS_E_CORRUPT, "damaged", "section FKB1, chunk 0", "chunk past the end");
        CRAFT(((p3ss_hdr*)b)->img_meta_off = n - 8; fix_header(b, 0));
        expect_refused(bad, &id, SS_E_CORRUPT, "damaged", "out of bounds", "image tables past the end");
    }
    free(b);
    free(good);

    /* ---- the slot reader ------------------------------------------------- */
    CHECK(g_thumb_calls == 6, "thumbnail asked for %d times", g_thumb_calls);
    char sp[MAX_PATH];
    ss_slots_host host;
    memset(&host, 0, sizeof host);
    host.title_id = "BCUS98125";
    host.disc_ver = "01.04";
    host.build_text = "reader test";
    ss_slots_init(&host);                                  /* (save states off here: the reader and the folder) */
    CHECK(strstr(ss_ui_dir(), "savestates\\BCUS98125") != NULL, "the default folder: %s", ss_ui_dir());
    ss_ui_set_dir(g_dir);
    CHECK(ss_slots_path(3, NULL, sp, sizeof sp) && strstr(sp, "\\slot03.p3ss"), "slot path %s", sp);
    CHECK(ss_slots_path(0, ".png", sp, sizeof sp) && strstr(sp, "\\quick.png"), "quick path %s", sp);
    ss_file_identity sid;
    ss_slots_identity(&sid);
    CHECK(!strcmp(sid.title_id, "BCUS98125") && strstr(sid.build_id, "reader test |") && !sid.check_build,
          "identity: '%s' '%s' (the build policy is the default: check_build 0)", sid.title_id, sid.build_id);
    char why[300];
    ss_file_meta m = meta();
    snprintf(m.build_id, sizeof m.build_id, "%s", sid.build_id);
    m.spu_table_hash = 0;
    ss_file_wopts o;
    memset(&o, 0, sizeof o);
    o.codec = P3SS_CODEC_XPRESS;
    for (int s = 1; s <= 4; s++) {
        ss_slots_path(s, NULL, sp, sizeof sp);
        DeleteFileA(sp);
    }
    ss_slots_path(1, NULL, sp, sizeof sp);
    CHECK(ss_file_write(sp, img, &m, &o, NULL, why, sizeof why) == SS_OK, "slot 1: %s", why);
    ss_slots_path(2, NULL, sp, sizeof sp);
    snprintf(m.build_id, sizeof m.build_id, "reader test | 00000001-00001000");    /* linked long ago */
    CHECK(ss_file_write(sp, img, &m, &o, NULL, why, sizeof why) == SS_OK, "slot 2: %s", why);
    for (int s = 6; s <= 8; s++) {
        ss_slots_path(s, NULL, sp, sizeof sp);
        DeleteFileA(sp);
    }
    ss_slots_path(6, NULL, sp, sizeof sp);
    snprintf(m.build_id, sizeof m.build_id, "reader test | FFFFFFF0-00001000");    /* linked later */
    CHECK(ss_file_write(sp, img, &m, &o, NULL, why, sizeof why) == SS_OK, "slot 6: %s", why);
    ss_slots_path(7, NULL, sp, sizeof sp);
    snprintf(m.build_id, sizeof m.build_id, "an unknown build");                     /* no stamp */
    CHECK(ss_file_write(sp, img, &m, &o, NULL, why, sizeof why) == SS_OK, "slot 7: %s", why);
    {   /* slot 8: another build whose FKA1 is laid out differently */
        ss_slots_path(8, NULL, sp, sizeof sp);
        CHECK(ss_file_write(sp, img, &m, &o, NULL, why, sizeof why) == SS_OK, "slot 8: %s", why);
        size_t n8 = 0;
        uint8_t* f8 = read_all(sp, &n8);
        p3ss_hdr* h8 = (p3ss_hdr*)f8;
        for (uint32_t i = 0; f8 && i < h8->img_nsections; i++)
            if (h8->sec[i].fourcc == FOURCC_A) h8->sec[i].layout_hash ^= 0x100;
        if (f8) { fix_header(f8, 1); write_all(sp, f8, n8); }
        free(f8);
    }
    ss_slots_path(4, NULL, sp, sizeof sp);
    write_all(sp, "P3SS\r\n\x1a\ngarbage", 16);
    ss_ui_set_slot_reader(ss_slots_read_info, NULL);
    ss_slot_info in;
    CHECK(ss_ui_slot_info(1, &in) == 1 && strstr(in.label, "3. Forward Momentum - 1:02:03") && in.time == 1792512191,
          "slot 1: %s", in.label);
    CHECK(ss_ui_slot_info(2, &in) == 1 && strstr(in.label, "3. Forward Momentum - 1:02:03  (older build)") &&
          !strcmp(in.tag, "older build"), "slot 2: %s", in.label);
    CHECK(ss_ui_slot_info(6, &in) == 1 && strstr(in.label, "(newer build)"), "slot 6: %s", in.label);
    CHECK(ss_ui_slot_info(7, &in) == 1 && strstr(in.label, "(another build)"), "slot 7: %s", in.label);
    CHECK(ss_ui_slot_info(8, &in) == 0 && strstr(in.label, "(another build: layout changed)") && !in.tag[0],
          "slot 8 (a layout changed): %s", in.label);
    CHECK(ss_ui_slot_info(1, &in) == 1 && !in.tag[0] && !strstr(in.label, "build)"), "slot 1, this build: %s",
          in.label);
    for (int s = 6; s <= 8; s++) {
        ss_slots_path(s, NULL, sp, sizeof sp);
        DeleteFileA(sp);
    }
    CHECK(ss_ui_slot_info(3, &in) == 0 && strstr(in.label, "(empty)"), "slot 3: %s", in.label);
    CHECK(ss_ui_slot_info(4, &in) == 0 && strstr(in.label, "(damaged)"), "slot 4: %s", in.label);
    /* the cache follows a rewrite */
    snprintf(m.build_id, sizeof m.build_id, "%s", sid.build_id);
    snprintf(m.mission, sizeof m.mission, "Prologue - approach");
    Sleep(20);
    ss_slots_path(2, NULL, sp, sizeof sp);
    CHECK(ss_file_write(sp, img, &m, &o, NULL, why, sizeof why) == SS_OK, "slot 2 again: %s", why);
    CHECK(ss_ui_slot_info(2, &in) == 1 && strstr(in.label, "Prologue - approach"), "slot 2 rewritten: %s", in.label);
    /* the window says why it cannot (save states are off in this test) */
    char aw[160];
    CHECK(!ss_ui_available(SS_UI_OP_SAVE, aw, sizeof aw) && strstr(aw, "turned off"), "availability: %s", aw);
    CHECK(ss_ui_request_save(1) == SS_UI_UNAVAILABLE, "a save while off is refused with the reason");
    CHECK(ss_slots_wait_written(100) == 1, "quitting with nothing being written does not wait");

    /* ---- what a write cut short left (ss_slots_sweep) -------------------- */
    {
        char s1[MAX_PATH], p5[MAX_PATH], t5[MAX_PATH], t6[MAX_PATH], t7[MAX_PATH], t1[MAX_PATH];
        ss_slots_path(1, NULL, s1, sizeof s1);
        ss_slots_path(5, NULL, p5, sizeof p5);
        ss_slots_path(5, ".p3ss.tmp", t5, sizeof t5);
        ss_slots_path(6, ".p3ss.tmp", t6, sizeof t6);
        ss_slots_path(7, ".png.tmp", t7, sizeof t7);
        ss_slots_path(1, ".p3ss.tmp", t1, sizeof t1);
        DeleteFileA(p5);
        size_t n1 = 0;
        uint8_t* whole = read_all(s1, &n1);
        write_all(t5, whole, n1);                         /* a complete file, its slot file gone */
        write_all(t6, "P3SS\r\n\x1a\nhalf", 12);          /* an unfinished one, old */
        write_all(t7, "png", 3);                          /* a thumbnail's, young */
        write_all(t1, whole, n1);                         /* a complete one beside its slot file, young */
        HANDLE f = CreateFileA(t6, FILE_WRITE_ATTRIBUTES, FILE_SHARE_READ | FILE_SHARE_WRITE, NULL, OPEN_EXISTING, 0, NULL);
        FILETIME ft;
        GetSystemTimeAsFileTime(&ft);
        ULARGE_INTEGER u;
        u.LowPart = ft.dwLowDateTime; u.HighPart = ft.dwHighDateTime;
        u.QuadPart -= 600ull * 10000000ull;               /* ten minutes ago */
        ft.dwLowDateTime = u.LowPart; ft.dwHighDateTime = u.HighPart;
        CHECK(f != INVALID_HANDLE_VALUE && SetFileTime(f, NULL, NULL, &ft), "age the unfinished .tmp");
        if (f != INVALID_HANDLE_VALUE) CloseHandle(f);
        const int k = ss_slots_sweep();
        p3ss_hdr h;
        CHECK(k == 2, "sweep: %d file(s)", k);
        CHECK(!exists(t5) && ss_file_read_header(p5, &h, why, sizeof why, NULL) == SS_OK, "a complete .tmp is the slot again");
        CHECK(!exists(t6), "an old unfinished .tmp is removed");
        CHECK(exists(t7) && exists(t1), "young .tmp files are left (another instance may be writing them)");
        DeleteFileA(t7); DeleteFileA(t1); DeleteFileA(p5);
        free(whole);
    }

    /* ---- the undo point (M7b: backup_before_load) ---------------------- */
    {
        char up[MAX_PATH], ub[MAX_PATH + 8];
        CHECK(ss_slots_path(SS_UI_UNDO, NULL, up, sizeof up) && strstr(up, "\\undo.p3ss"), "undo path %s", up);
        snprintf(ub, sizeof ub, "%s.bak", up);
        DeleteFileA(up);
        DeleteFileA(ub);
        ss_slot_info u;
        CHECK(ss_ui_slot_info(SS_UI_UNDO, &u) == 0 && strstr(u.label, "Undo last load  -  (nothing to undo)"), "%s",
              u.label);
        ss_file_meta um = meta();
        snprintf(um.build_id, sizeof um.build_id, "%s", sid.build_id);
        um.spu_table_hash = 0;
        um.slot = SS_UI_UNDO;
#define UNDO_KEEP(tag) do { snprintf(um.mission, sizeof um.mission, "%s", tag); \
        CHECK(ss_slots_undo_write(img, &um, NULL, why, sizeof why) == SS_OK, "undo write %s: %s", tag, why); } while (0)
        /* 1. the first load: its undo point A, no previous one */
        UNDO_KEEP("A");
        CHECK(!exists(ub), "a first undo point leaves no .bak");
        ss_slots_undo_settle(1);
        CHECK(!strcmp(mission_of(up), "A") && !exists(ub), "loaded: undo = A (%s)", mission_of(up));
        CHECK(ss_ui_slot_info(SS_UI_UNDO, &u) == 1 && strstr(u.label, "Undo last load  -  ") && strstr(u.label, "A"),
              "the menu: %s", u.label);
        /* 2. a load refused before its stop: B is written, then A comes back */
        UNDO_KEEP("B");
        CHECK(!strcmp(mission_of(up), "B") && !strcmp(mission_of(ub), "A"), "B written, A kept as .bak (%s, %s)",
              mission_of(up), mission_of(ub));
        ss_slots_undo_settle(0);
        CHECK(!strcmp(mission_of(up), "A") && !exists(ub), "refused: undo = A again (%s)", mission_of(up));
        /* 3. a load done: C replaces A for good */
        UNDO_KEEP("C");
        ss_slots_undo_settle(1);
        CHECK(!strcmp(mission_of(up), "C") && !exists(ub), "loaded: undo = C (%s)", mission_of(up));
        /* 4. Undo last load: undo.p3ss (C) is read into memory, then its own undo point D is written over it;
         * the load done, undo = D -- a second undo goes back to D (the two moments swap) */
        {
            ss_file_image fi;
            ss_file_identity me;
            ss_slots_identity(&me);
            CHECK(ss_file_load(up, &me, 2, &fi, NULL, why, sizeof why, NULL) == SS_OK &&
                  !strcmp(fi.hdr.mission, "C") && fi.compat_warn == 0, "the undo point read: %s", why);
            UNDO_KEEP("D");
            CHECK(!strcmp(mission_of(ub), "C"), "C waits as .bak while the load runs");
            ss_slots_undo_settle(1);
            CHECK(!strcmp(mission_of(up), "D") && !exists(ub), "undo of an undo: undo = D (%s)", mission_of(up));
            if (fi.buf) check_same(img, &fi.img, "the undo point read back");
            ss_file_image_free(&fi);
        }
        /* 5. the very first load refused: no undo point is left behind */
        DeleteFileA(up);
        UNDO_KEEP("E");
        ss_slots_undo_settle(0);
        CHECK(!exists(up) && !exists(ub), "a refused first load leaves nothing to undo");
        CHECK(ss_ui_slot_info(SS_UI_UNDO, &u) == 0 && strstr(u.label, "(nothing to undo)"), "%s", u.label);
#undef UNDO_KEEP
    }

    /* ---- a section this build needs is not in the file (build_check = 0) -- */
    {
        static const ss_section_ops k_c_ops = {
            SS_FOURCC('F', 'K', 'C', '1'), 1, 0, SS_ORDER_GCM + 1, NULL, a_capture, NULL, NULL, NULL, "fake late", NULL, NULL,
        };
        CHECK(ss_section_register(&k_c_ops), "register a section after the capture");
        ss_file_identity loose = id;
        loose.check_build = 0;
        expect_refused(path, &loose, SS_E_LAYOUT, "another build: data missing", "no section FKC1 (fake late)", "missing");
        snprintf(loose.build_id, sizeof loose.build_id, "test build 2 | 00000002-00000000");
        expect_refused(path, &loose, SS_E_LAYOUT, "another build: data missing", "no section FKC1 (fake late)",
                       "policy: a missing section");
        CHECK(ss_image_validate(img, why, sizeof why) == SS_E_LAYOUT && strstr(why, "FKC1 (fake late) is missing"),
              "the image is refused too: %s", why);
    }

    printf("%s: %d checks, %d failed\n", g_fail ? "FAIL" : "PASS", g_checks, g_fail);
    return g_fail ? 1 : 0;
}
