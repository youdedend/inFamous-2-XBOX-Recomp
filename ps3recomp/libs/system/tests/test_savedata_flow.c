/* clang -std=gnu17 -I include libs/system/tests/test_savedata_flow.c
 * -Wl,-dead_strip -o /tmp/test_savedata_flow && /tmp/test_savedata_flow
 * (Windows: clang-cl /std:c17 -Iinclude libs\system\tests\test_savedata_flow.c)
 *
 * Drives the save-data service through a fake guest callback set shaped like
 * inFamous 2's (BCUS98125): ListAutoLoad at boot whose funcFixed loads
 * dirList[0]; AutoSave2 whose funcStat edits getParam in place, asks for
 * RECREATE_YES and writes ICON0 + a SECUREFILE "STATE"; Load/Save Game menus
 * through ListLoad2 (focus LATEST) and ListSave2 (a new-data slot). Checks the
 * PARAM.SFO against RPCS3's layout, the stat data a reload hands back, list
 * order, recreate modes, failure atomicity, the legacy text format, the
 * PS3_SAVEDATA_* testing knobs and what host tooling is told
 * (ps3_savedata_root, ps3_savedata_last_op). */
#include "../cellSaveData.c"
#include <assert.h>
#ifdef _WIN32
#  include <sys/utime.h>
static char* mkdtemp(char* t)
{
    size_t n = strlen(t);
    for (unsigned s = 0; s < 1000; s++) {
        snprintf(t + n - 6, 7, "%06u", (unsigned)(GetCurrentProcessId() * 7u + s) % 1000000u);
        if (_mkdir(t) == 0) return t;
    }
    return NULL;
}
static void set_env(const char* k, const char* v) { _putenv_s(k, v ? v : ""); }
static void set_mtime(const char* p, long long t)
{
    struct __utimbuf64 u = { t, t };
    assert(_utime64(p, &u) == 0);
}
#  define TMP_TEMPLATE ".\\ps3recomp-savedata-flow-XXXXXX"
#else
#  include <utime.h>
static void set_env(const char* k, const char* v) { if (v) setenv(k, v, 1); else unsetenv(k); }
static void set_mtime(const char* p, long long t)
{
    struct utimbuf u = { (time_t)t, (time_t)t };
    assert(utime(p, &u) == 0);
}
#  define TMP_TEMPLATE "/tmp/ps3recomp-savedata-flow-XXXXXX"
#endif

uint8_t* vm_base;
uint32_t ppu_vm_size;
int g_resv_store_active;
uint32_t g_ww_lo, g_ww_hi;
void ppu_resv_break_store(uint64_t ea) { (void)ea; }
void ps3_ww_report_inline(uint32_t a, uint64_t v, int w) { (void)a; (void)v; (void)w; }
int spu_coh_is_reserved(uint32_t a) { (void)a; return 0; }
void spu_coh_notify_write(uint32_t a) { (void)a; }
void spu_lockline_lock(void) {}
void spu_lockline_unlock(void) {}
void ps3_hle_register_ctx(uint32_t nid, const char* name, void (*fn)(ppu_context*))
{ (void)nid; (void)name; (void)fn; }
ps3_guest_caller_fn g_ps3_guest_caller;

/* Guest memory used by the test (the service's scratch is 0x100000..0x120000). */
enum {
    SET_LIST = 0x100, SET_BUF = 0x200, PREFIX = 0x300, DIR0 = 0x340, DIR1 = 0x360,
    NAME_STATE = 0x380, NEW_DIR = 0x3C0, NEW_DATA = 0x3E0, BAD_DIR = 0x400,
    DIR5 = 0x420, LIST_BUF = 0x8000, ICON_BUF = 0x9000, STATE_BUF = 0xA000,
    READ_BUF = 0xB000, USERDATA = 0xCAFE,
};
enum { CB_FIXED = 0x800, CB_LIST_LOAD = 0x810, CB_LIST_SAVE = 0x820,
       CB_STAT_SAVE = 0x900, CB_STAT_LOAD = 0x910, CB_FILE_SAVE = 0xA00, CB_FILE_LOAD = 0xA10 };

typedef struct { u32 op, type, name, buf, size; } file_op;

static struct {
    /* what the title does */
    u32 recreate;
    const char* subtitle;
    file_op plan[4];
    u32 nplan, fail_at;
    int offer_new;
    u32 parental;            /* written to getParam.reserved2 (RPCS3: parental_level) */
    /* what the title saw */
    u32 fixed_calls, stat_calls, file_calls, list_calls;
    u32 dir_num, dir_listed;
    char first_listed[32], stat_dir[32];
    u32 is_new, size_kb, sys_kb, file_num, file_list_num, parental_seen;
    char title[128], subtitle_seen[128], detail[1024];
    struct { char name[16]; u32 type; u64 size; } files[8];
    u32 exc_seen[8];
} g;

static void clear_seen(void)
{
    g.fixed_calls = g.stat_calls = g.file_calls = g.list_calls = 0;
    g.dir_num = g.dir_listed = 0;
    g.first_listed[0] = g.stat_dir[0] = 0;
}

static void callback(u32 opd, u64 cb64, u64 get64, u64 set64,
                     u64 a, u64 b, u64 c, u64 d, u64 e)
{
    const u32 cb = (u32)cb64, get = (u32)get64, set = (u32)set64;
    assert(!a && !b && !c && !d && !e);
    assert(vm_read32(cb + 16) == USERDATA);       /* userdata echoed back */
    switch (opd) {
    case CB_FIXED: {      /* inFamous 2 0x123D18: nothing listed -> OK_LAST, else dirList[0] */
        g.fixed_calls++;
        g.dir_num = vm_read32(get); g.dir_listed = vm_read32(get + 4);
        u32 list = vm_read32(get + 8);
        vm_write32(set, 0); vm_write32(set + 4, 0); vm_write32(set + 8, 0);
        if (!g.dir_listed) { vm_write32(cb, CELL_SAVEDATA_CBRESULT_OK_LAST); return; }
        snprintf(g.first_listed, sizeof g.first_listed, "%s", (char*)vm_base + list);
        vm_write32(set, list);
        return;
    }
    case CB_LIST_LOAD:    /* inFamous 2 0x123378: everything, focused on the newest */
    case CB_LIST_SAVE:
        g.list_calls++;
        g.dir_num = vm_read32(get); g.dir_listed = vm_read32(get + 4);
        if (g.dir_listed)
            snprintf(g.first_listed, sizeof g.first_listed, "%s", (char*)vm_base + vm_read32(get + 8));
        vm_write32(set + 0, CELL_SAVEDATA_FOCUSPOS_LATEST);
        vm_write32(set + 8, g.dir_listed);
        vm_write32(set + 12, vm_read32(get + 8));
        vm_write32(set + 16, opd == CB_LIST_SAVE && g.offer_new ? NEW_DATA : 0);
        return;
    case CB_STAT_SAVE:
    case CB_STAT_LOAD: {
        g.stat_calls++;
        snprintf(g.stat_dir, sizeof g.stat_dir, "%s", (char*)vm_base + get + 32);
        g.is_new = vm_read32(get + 4);
        memcpy(g.title, vm_base + get + 64, 128);
        memcpy(g.subtitle_seen, vm_base + get + 64 + 128, 128);
        memcpy(g.detail, vm_base + get + 64 + 256, 1024);
        g.parental_seen = vm_read32(get + 64 + 1284);
        g.size_kb = vm_read32(get + 1620); g.sys_kb = vm_read32(get + 1624);
        g.file_num = vm_read32(get + 1628); g.file_list_num = vm_read32(get + 1632);
        u32 list = vm_read32(get + 1636);
        for (u32 i = 0; i < g.file_list_num && i < 8; i++) {
            snprintf(g.files[i].name, sizeof g.files[i].name, "%s", (char*)vm_base + list + i * 56 + 40);
            g.files[i].type = vm_read32(list + i * 56);
            g.files[i].size = vm_read64(list + i * 56 + 8);
        }
        if (opd == CB_STAT_LOAD) return;
        /* 0x129744: the title edits getParam in place and hands it back. */
        const u32 p = get + 64;
        memset(vm_base + p, 0, 1552);
        strcpy((char*)vm_base + p, "inFAMOUS 2");
        strcpy((char*)vm_base + p + 128, g.subtitle);
        strcpy((char*)vm_base + p + 256, "Completion: 1%\nPowers and Upgrades: 13\n");
        vm_write32(p + 1280, 0);
        vm_write32(p + 1284, g.parental);
        vm_write32(set + 0, p);
        vm_write32(set + 4, g.recreate);
        vm_write32(set + 8, 0);
        return;
    }
    case CB_FILE_SAVE:
    case CB_FILE_LOAD: {
        const u32 step = g.file_calls++;
        g.exc_seen[step < 8 ? step : 7] = vm_read32(get);
        if (step == g.fail_at) { vm_write32(cb, (u32)CELL_SAVEDATA_CBRESULT_ERR_FAILURE); return; }
        if (step >= g.nplan) { vm_write32(cb, CELL_SAVEDATA_CBRESULT_OK_LAST); return; }
        const file_op* f = &g.plan[step];
        vm_write32(set + 0, f->op);
        vm_write32(set + 8, f->type);
        vm_write32(set + 28, f->name);
        vm_write32(set + 32, 0);
        vm_write32(set + 36, f->size);
        vm_write32(set + 40, f->size);
        vm_write32(set + 44, f->buf);
        return;
    }
    default:
        assert(!"unexpected callback");
    }
}

static char root[260];

static void path_of(char* out, const char* dir, const char* file)
{
    if (file) snprintf(out, 1024, "%s/%s/%s", root, dir, file);
    else      snprintf(out, 1024, "%s/%s", root, dir);
}

static long file_size(const char* dir, const char* file)
{
    char p[1024];
    path_of(p, dir, file);
    FILE* f = fopen(p, "rb");
    if (!f) return -1;
    fseek(f, 0, SEEK_END);
    long n = ftell(f);
    fclose(f);
    return n;
}

static int file_is(const char* dir, const char* file, u32 ea, u32 size)
{
    char p[1024];
    path_of(p, dir, file);
    FILE* f = fopen(p, "rb");
    if (!f) return 0;
    u8 buf[1024];
    size_t n = fread(buf, 1, sizeof buf, f);
    fclose(f);
    return n == size && !memcmp(buf, vm_base + ea, size);
}

/* No ".NAME.tmp" / ".NAME.old" work directory left behind. */
static void assert_no_work_dirs(void)
{
    savedata_names s;
    assert(list_dir(root, &s) == 0);
    for (u32 i = 0; i < s.n; i++) assert(s.v[i][0] != '.');
    names_free(&s);
}

/* Independent PSF reader: key, format, len, max, value. */
typedef struct { char key[32]; u32 fmt, len, max; u8 v[1024]; } sfo_entry;

static u32 read_sfo(const char* dir, sfo_entry* out, u32 cap, long* size)
{
    char p[1024];
    path_of(p, dir, "PARAM.SFO");
    FILE* f = fopen(p, "rb");
    assert(f);
    static u8 d[8192];
    *size = (long)fread(d, 1, sizeof d, f);
    fclose(f);
    assert(*size >= 20 && !memcmp(d, "\0PSF", 4));
    assert(d[4] == 1 && d[5] == 1);                     /* version 1.1 */
    const u32 ks = psf_le32(d + 8), ds = psf_le32(d + 12), n = psf_le32(d + 16);
    assert(n <= cap && ks == 0x14 + n * 0x10);
    for (u32 i = 0; i < n; i++) {
        const u8* e = d + 0x14 + i * 0x10;
        snprintf(out[i].key, sizeof out[i].key, "%s", (const char*)d + ks + psf_le16(e));
        out[i].fmt = psf_le16(e + 2); out[i].len = psf_le32(e + 4); out[i].max = psf_le32(e + 8);
        assert(out[i].len <= out[i].max && out[i].max <= sizeof out[i].v);
        memcpy(out[i].v, d + ds + psf_le32(e + 12), out[i].len);
    }
    return n;
}

static const sfo_entry* sfo_get(const sfo_entry* e, u32 n, const char* key)
{
    for (u32 i = 0; i < n; i++) if (!strcmp(e[i].key, key)) return &e[i];
    return NULL;
}

static void set_plan(const file_op* ops, u32 n)
{
    for (u32 i = 0; i < n; i++) g.plan[i] = ops[i];
    g.nplan = n;
    g.fail_at = 99;
    g.file_calls = 0;
}
#define PLAN(...) do { const file_op ops_[] = { __VA_ARGS__ }; \
        set_plan(ops_, (u32)(sizeof ops_ / sizeof ops_[0])); } while (0)
#define NO_FILES() set_plan(NULL, 0)

static s32 auto_save(u32 dir)
{
    return cellSaveDataAutoSave2(0, (const char*)(uintptr_t)dir, 2, (CellSaveDataSetBuf*)SET_BUF,
                                 (CellSaveDataStatCallback)CB_STAT_SAVE,
                                 (CellSaveDataFileCallback)CB_FILE_SAVE, 0xFFFFFFFFu,
                                 (void*)(uintptr_t)USERDATA);
}

static s32 list_auto_load(void)
{
    return cellSaveDataListAutoLoad(0, 2, (CellSaveDataSetList*)SET_LIST,
                                    (CellSaveDataSetBuf*)SET_BUF,
                                    (CellSaveDataFixedCallback)CB_FIXED,
                                    (CellSaveDataStatCallback)CB_STAT_LOAD,
                                    (CellSaveDataFileCallback)CB_FILE_LOAD, 0xFFFFFFFFu,
                                    (void*)(uintptr_t)USERDATA);
}

/* ps3_savedata_last_op: exactly one more completed operation, on `dir`, or none. */
static u32 g_ops;
static void expect_op(const char* dir, int wrote)
{
    char d[CELL_SAVEDATA_DIRNAME_SIZE];
    int w = -1;
    const u32 n = ps3_savedata_last_op(d, &w);
    assert(n == g_ops + 1 && !strcmp(d, dir) && w == wrote);
    g_ops = n;
}
static void expect_no_op(void) { assert(ps3_savedata_last_op(NULL, NULL) == g_ops); }

#define ICON(n)   ((file_op){ CELL_SAVEDATA_FILEOP_WRITE, CELL_SAVEDATA_FILETYPE_CONTENT_ICON0, 0, ICON_BUF, n })
#define STATE(n)  ((file_op){ CELL_SAVEDATA_FILEOP_WRITE, CELL_SAVEDATA_FILETYPE_SECUREFILE, NAME_STATE, STATE_BUF, n })
#define READ(n)   ((file_op){ CELL_SAVEDATA_FILEOP_READ, CELL_SAVEDATA_FILETYPE_SECUREFILE, NAME_STATE, READ_BUF, n })

int main(void)
{
    snprintf(root, sizeof root, "%s", TMP_TEMPLATE);
    assert(mkdtemp(root));
    vm_base = calloc(1, 0x200000); assert(vm_base);
    assert(cellSaveData_set_scratch_region(0x100000, 0x20000) == CELL_OK);
    g_ps3_guest_caller = callback;

    /* PS3_SAVEDATA_DIR picks the savedata directory (read once, at first use),
     * and host tooling can ask for it; nothing has completed yet. */
    char last[CELL_SAVEDATA_DIRNAME_SIZE];
    int wrote = -1;
    assert(ps3_savedata_last_op(last, &wrote) == 0 && !last[0] && wrote == 0);
    set_env("PS3_SAVEDATA_DIR", root);
    assert(!strcmp(save_root(), root) && !strcmp(ps3_savedata_root(), root));
    set_env("PS3_SAVEDATA_DIR", "elsewhere");          /* a running title's saves do not move */
    assert(!strcmp(ps3_savedata_root(), root));
    {
        char p0[1024], want[1024];
        build_save_path(p0, sizeof p0, "TEST00000_SAVE_0");
        snprintf(want, sizeof want, "%s/TEST00000_SAVE_0", root);
#ifdef _WIN32
        for (char* q = want; *q; q++) if (*q == '/') *q = '\\';
#endif
        assert(!strcmp(p0, want));
    }

    /* inFamous 2's SetList/SetBuf (0x123454 / 0x123410): MODIFIEDTIME,
     * DESCENT, prefix "<title>_INFAMOUS2_"; 10 dirs into a 480-byte buffer. */
    strcpy((char*)vm_base + PREFIX, "TEST00000_SAVE_");
    vm_write32(SET_LIST + 0, CELL_SAVEDATA_SORTTYPE_MODIFIEDTIME);
    vm_write32(SET_LIST + 4, CELL_SAVEDATA_SORTORDER_DESCENT);
    vm_write32(SET_LIST + 8, PREFIX);
    vm_write32(SET_BUF + 0, 10);
    vm_write32(SET_BUF + 4, 4);
    vm_write32(SET_BUF + 32, 480);
    vm_write32(SET_BUF + 36, LIST_BUF);
    strcpy((char*)vm_base + DIR0, "TEST00000_SAVE_0");
    strcpy((char*)vm_base + DIR1, "TEST00000_SAVE_1");
    strcpy((char*)vm_base + DIR5, "TEST00000_SAVE_5");
    strcpy((char*)vm_base + NAME_STATE, "STATE");
    strcpy((char*)vm_base + NEW_DIR, "TEST00000_SAVE_3");
    vm_write32(NEW_DATA + 4, NEW_DIR);
    strcpy((char*)vm_base + BAD_DIR, "../escape");
    for (u32 i = 0; i < 512; i++) {
        vm_base[ICON_BUF + i] = (u8)(i * 7 + 1);
        vm_base[STATE_BUF + i] = (u8)(i * 13 + 5);
    }

    /* 1. Boot with no saves: funcFixed sees an empty list and ends the load. */
    clear_seen();
    assert(list_auto_load() == CELL_OK);
    expect_no_op();
    assert(g.fixed_calls == 1 && g.dir_num == 0 && g.stat_calls == 0);

    /* 2. First autosave: a new save, written in RPCS3's layout. */
    clear_seen();
    g.recreate = CELL_SAVEDATA_RECREATE_YES; g.subtitle = "(Autosave) 3. Forward Momentum";
    PLAN(ICON(100), STATE(300));
    assert(auto_save(DIR0) == CELL_OK);
    expect_op("TEST00000_SAVE_0", 1);
    assert(g.stat_calls == 1 && g.is_new == 1 && g.size_kb == 0 && g.sys_kb == 35);
    assert(g.file_calls == 3 && g.exc_seen[0] == 0 && g.exc_seen[1] == 100 && g.exc_seen[2] == 300);
    assert(file_is("TEST00000_SAVE_0", "ICON0.PNG", ICON_BUF, 100));
    assert(file_is("TEST00000_SAVE_0", "STATE", STATE_BUF, 300));
    assert(file_size("TEST00000_SAVE_0", "PARAM.PFD") < 0);
    assert_no_work_dirs();
    {
        sfo_entry e[24];
        long size;
        u32 n = read_sfo("TEST00000_SAVE_0", e, 24, &size);
        static const char* keys[] = {
            "*ICON0.PNG", "*STATE", "ACCOUNT_ID", "ATTRIBUTE", "CATEGORY", "DETAIL",
            "PARAMS", "PARAMS2", "PARENTAL_LEVEL", "RPCS3_BLIST", "SAVEDATA_DIRECTORY",
            "SAVEDATA_LIST_PARAM", "SUB_TITLE", "TITLE" };
        assert(n == 14);
        for (u32 i = 0; i < n; i++) assert(!strcmp(e[i].key, keys[i]));
        /* Same keys, formats and slot sizes as an RPCS3 save of ICON0.PNG +
         * STATE, so the same file size (BCUS98125's is 2804 bytes). */
        assert(size == 2804);
        assert(e[0].fmt == 0x0404 && psf_le32(e[0].v) == 0);       /* ICON0: normal */
        assert(e[1].fmt == 0x0404 && psf_le32(e[1].v) == 1);       /* STATE: secure */
        assert(e[2].fmt == 0x0004 && e[2].len == 16 && !memcmp(e[2].v, "0000000000000000", 16));
        const sfo_entry* x;
        x = sfo_get(e, n, "CATEGORY");   assert(x->fmt == 0x0204 && x->len == 3 && x->max == 4 && !strcmp((const char*)x->v, "SD"));
        x = sfo_get(e, n, "DETAIL");     assert(x->max == 1024 && !strcmp((const char*)x->v, "Completion: 1%\nPowers and Upgrades: 13\n"));
        x = sfo_get(e, n, "PARAMS");     assert(x->fmt == 0x0204 && x->len == 1 && x->max == 1024);
        x = sfo_get(e, n, "PARAMS2");    assert(x->len == 1 && x->max == 12);
        x = sfo_get(e, n, "RPCS3_BLIST"); assert(x->len == 16 && x->max == 16 && !strcmp((const char*)x->v, "ICON0.PNG/STATE"));
        x = sfo_get(e, n, "SAVEDATA_DIRECTORY"); assert(x->max == 32 && !strcmp((const char*)x->v, "TEST00000_SAVE_0"));
        x = sfo_get(e, n, "SAVEDATA_LIST_PARAM"); assert(x->len == 1 && x->max == 8);
        x = sfo_get(e, n, "SUB_TITLE");  assert(x->max == 128 && !strcmp((const char*)x->v, "(Autosave) 3. Forward Momentum"));
        x = sfo_get(e, n, "TITLE");      assert(x->max == 128 && !strcmp((const char*)x->v, "inFAMOUS 2"));
    }

    /* 3. Autosave over it: the stat callback gets the save back (multi-line
     * DETAIL intact, files typed from PARAM.SFO, sizes), and RECREATE_YES
     * drops what this save does not write again. */
    clear_seen();
    g.subtitle = "(Autosave) 4. Next";
    g.parental = 7;
    memset(vm_base + STATE_BUF, 0x5A, 200);
    PLAN(STATE(200));
    assert(auto_save(DIR0) == CELL_OK);
    expect_op("TEST00000_SAVE_0", 1);
    assert(g.is_new == 0 && !strcmp(g.title, "inFAMOUS 2"));
    assert(!strcmp(g.subtitle_seen, "(Autosave) 3. Forward Momentum"));
    assert(!strcmp(g.detail, "Completion: 1%\nPowers and Upgrades: 13\n"));
    assert(g.file_num == 2 && g.file_list_num == 2 && g.size_kb == 1 + 1 + 35);
    for (u32 i = 0; i < 2; i++) {
        if (!strcmp(g.files[i].name, "STATE"))
            assert(g.files[i].type == CELL_SAVEDATA_FILETYPE_SECUREFILE && g.files[i].size == 300);
        else
            assert(!strcmp(g.files[i].name, "ICON0.PNG") &&
                   g.files[i].type == CELL_SAVEDATA_FILETYPE_CONTENT_ICON0 && g.files[i].size == 100);
    }
    assert(file_size("TEST00000_SAVE_0", "ICON0.PNG") < 0);
    assert(file_is("TEST00000_SAVE_0", "STATE", STATE_BUF, 200));
    {
        sfo_entry e[24];
        long size;
        u32 n = read_sfo("TEST00000_SAVE_0", e, 24, &size);
        assert(!sfo_get(e, n, "*ICON0.PNG") && psf_le32(sfo_get(e, n, "*STATE")->v) == 1);
        assert(!strcmp((const char*)sfo_get(e, n, "RPCS3_BLIST")->v, "STATE"));
        assert(!strcmp((const char*)sfo_get(e, n, "SUB_TITLE")->v, "(Autosave) 4. Next"));
        /* getParam.reserved2 is RPCS3's parental_level: written as PARENTAL_LEVEL... */
        assert(psf_le32(sfo_get(e, n, "PARENTAL_LEVEL")->v) == 7);
    }

    /* 4. RECREATE_NO keeps the files it does not touch. */
    clear_seen();
    g.recreate = CELL_SAVEDATA_RECREATE_NO;
    PLAN(ICON(100));
    g.parental = 0;
    assert(auto_save(DIR0) == CELL_OK);
    expect_op("TEST00000_SAVE_0", 1);
    assert(g.file_num == 1 && g.file_list_num == 1);
    assert(g.parental_seen == 7);                /* ...and handed back in getParam */
    assert(file_is("TEST00000_SAVE_0", "STATE", STATE_BUF, 200));
    assert(file_is("TEST00000_SAVE_0", "ICON0.PNG", ICON_BUF, 100));

    /* 5. A save whose callback fails half way leaves the old save as it was.
     * (inFamous 2's fileListMax is 1: fileNum still counts every file.) */
    clear_seen();
    g.recreate = CELL_SAVEDATA_RECREATE_YES;
    vm_write32(SET_BUF + 4, 1);
    PLAN(STATE(50));
    g.fail_at = 1;
    memset(vm_base + STATE_BUF, 0x11, 50);
    assert(auto_save(DIR0) == CELL_SAVEDATA_ERROR_CBRESULT);
    expect_no_op();
    assert(g.file_num == 2 && g.file_list_num == 1);
    vm_write32(SET_BUF + 4, 4);
    memset(vm_base + STATE_BUF, 0x5A, 200);
    assert(file_is("TEST00000_SAVE_0", "STATE", STATE_BUF, 200));
    assert(file_size("TEST00000_SAVE_0", "ICON0.PNG") == 100);
    assert_no_work_dirs();

    /* ...and an unusable directory name is refused before anything is made. */
    assert(auto_save(BAD_DIR) == CELL_SAVEDATA_ERROR_PARAM);
    expect_no_op();

    /* 6. Boot with two saves: ListAutoLoad lists the newest first, which is
     * the one inFamous 2's funcFixed loads ("Continue"). */
    g.subtitle = "Manual 1";
    PLAN(STATE(64));
    assert(auto_save(DIR1) == CELL_OK);
    expect_op("TEST00000_SAVE_1", 1);
    char p[1024];
    path_of(p, "TEST00000_SAVE_0", "PARAM.SFO"); set_mtime(p, 2000000000LL);
    path_of(p, "TEST00000_SAVE_1", "PARAM.SFO"); set_mtime(p, 1900000000LL);
    clear_seen();
    PLAN(READ(200));
    memset(vm_base + READ_BUF, 0, 512);
    assert(list_auto_load() == CELL_OK);
    expect_op("TEST00000_SAVE_0", 0);
    assert(g.dir_num == 2 && g.dir_listed == 2 && !strcmp(g.first_listed, "TEST00000_SAVE_0"));
    assert(g.stat_calls == 1 && !strcmp(g.stat_dir, "TEST00000_SAVE_0") && g.is_new == 0);
    assert(!memcmp(vm_base + READ_BUF, vm_base + STATE_BUF, 200));

    vm_write32(SET_LIST + 4, CELL_SAVEDATA_SORTORDER_ASCENT);
    clear_seen();
    NO_FILES();
    assert(list_auto_load() == CELL_OK && !strcmp(g.first_listed, "TEST00000_SAVE_1"));
    expect_op("TEST00000_SAVE_1", 0);

    /* PS3_SAVEDATA_PICK puts a named save first, so a test run can choose
     * which checkpoint "Continue" loads. */
    vm_write32(SET_LIST + 4, CELL_SAVEDATA_SORTORDER_DESCENT);
    set_env("PS3_SAVEDATA_PICK", "TEST00000_SAVE_1");
    clear_seen();
    assert(list_auto_load() == CELL_OK && !strcmp(g.stat_dir, "TEST00000_SAVE_1"));
    expect_op("TEST00000_SAVE_1", 0);
    set_env("PS3_SAVEDATA_PICK", NULL);

    /* 7. Load Game menu: focus LATEST picks the newest whatever the order. */
    vm_write32(SET_LIST + 4, CELL_SAVEDATA_SORTORDER_ASCENT);
    clear_seen();
    PLAN(READ(200));
    assert(cellSaveDataListLoad2(0, (CellSaveDataSetList*)SET_LIST, (CellSaveDataSetBuf*)SET_BUF,
                                 (CellSaveDataListCallback)CB_LIST_LOAD,
                                 (CellSaveDataStatCallback)CB_STAT_LOAD,
                                 (CellSaveDataFileCallback)CB_FILE_LOAD, 0xFFFFFFFFu,
                                 (void*)(uintptr_t)USERDATA) == CELL_OK);
    expect_op("TEST00000_SAVE_0", 0);
    assert(g.list_calls == 1 && g.dir_listed == 2 && !strcmp(g.first_listed, "TEST00000_SAVE_1"));
    assert(!strcmp(g.stat_dir, "TEST00000_SAVE_0"));
    /* the list went to the title's own buffer, CellSaveDataSetBuf.buf */
    assert(!strcmp((char*)vm_base + LIST_BUF, "TEST00000_SAVE_1"));
    vm_write32(SET_LIST + 4, CELL_SAVEDATA_SORTORDER_DESCENT);

    /* 8. Save Game menu: an offered new-data slot is used before anything is
     * overwritten -- PS3_SAVEDATA_PICK only chooses what is loaded. */
    clear_seen();
    g.offer_new = 1; g.subtitle = "3. Slot";
    set_env("PS3_SAVEDATA_PICK", "TEST00000_SAVE_1");
    PLAN(ICON(100), STATE(300));
    assert(cellSaveDataListSave2(0, (CellSaveDataSetList*)SET_LIST, (CellSaveDataSetBuf*)SET_BUF,
                                 (CellSaveDataListCallback)CB_LIST_SAVE,
                                 (CellSaveDataStatCallback)CB_STAT_SAVE,
                                 (CellSaveDataFileCallback)CB_FILE_SAVE, 0xFFFFFFFFu,
                                 (void*)(uintptr_t)USERDATA) == CELL_OK);
    expect_op("TEST00000_SAVE_3", 1);
    assert(!strcmp(g.stat_dir, "TEST00000_SAVE_3") && g.is_new == 1);
    assert(file_size("TEST00000_SAVE_3", "STATE") == 300);
    assert(file_size("TEST00000_SAVE_1", "STATE") == 64);
    set_env("PS3_SAVEDATA_PICK", NULL);
    g.offer_new = 0;

    /* 9. Nothing to choose from is the user backing out of the dialog --
     * CELL_SAVEDATA_RET_CANCEL, not an error (inFamous 2 answers an error
     * with "There was an error loading." and asks again). */
    strcpy((char*)vm_base + PREFIX, "NOSUCH_");
    clear_seen();
    assert(cellSaveDataListLoad2(0, (CellSaveDataSetList*)SET_LIST, (CellSaveDataSetBuf*)SET_BUF,
                                 (CellSaveDataListCallback)CB_LIST_LOAD,
                                 (CellSaveDataStatCallback)CB_STAT_LOAD,
                                 (CellSaveDataFileCallback)CB_FILE_LOAD, 0xFFFFFFFFu,
                                 (void*)(uintptr_t)USERDATA) == CELL_SAVEDATA_RET_CANCEL);
    expect_no_op();
    assert(g.list_calls == 1 && g.dir_num == 0 && g.stat_calls == 0);
    strcpy((char*)vm_base + PREFIX, "TEST00000_SAVE_");

    /* 10. PS3_SAVEDATA_READONLY: the title's save runs to completion and
     * succeeds, and the checkpoint on disk stays as it was. */
    set_env("PS3_SAVEDATA_READONLY", "1");
    clear_seen();
    g.recreate = CELL_SAVEDATA_RECREATE_YES; g.subtitle = "should not land";
    PLAN(STATE(10));
    assert(auto_save(DIR0) == CELL_OK && g.file_calls == 2);
    expect_op("TEST00000_SAVE_0", 0);   /* completed, nothing written */
    assert(file_is("TEST00000_SAVE_0", "STATE", STATE_BUF, 200));
    assert(file_size("TEST00000_SAVE_0", "ICON0.PNG") == 100);
    assert_no_work_dirs();
    set_env("PS3_SAVEDATA_READONLY", NULL);

    /* 11. A save in the text format this service used to write still loads,
     * secure flags included, and is converted the next time it is saved. */
    path_of(p, "TEST00000_SAVE_5", NULL); ensure_dirs(p);
    path_of(p, "TEST00000_SAVE_5", "PARAM.SFO");
    FILE* f = fopen(p, "wb"); assert(f);
    fputs("TITLE=Old title\nSUB_TITLE=Legacy\nDETAIL=line one\nATTRIBUTE=0\nLIST_PARAM=\n", f);
    fclose(f);
    path_of(p, "TEST00000_SAVE_5", "PARAM.PFD");
    f = fopen(p, "wb"); assert(f); fputs("STATE\n", f); fclose(f);
    path_of(p, "TEST00000_SAVE_5", "STATE");
    f = fopen(p, "wb"); assert(f); fwrite(vm_base + STATE_BUF, 1, 200, f); fclose(f);
    clear_seen();
    g.recreate = CELL_SAVEDATA_RECREATE_NO; g.subtitle = "Converted";
    PLAN(ICON(100));
    assert(auto_save(DIR5) == CELL_OK);
    expect_op("TEST00000_SAVE_5", 1);
    assert(g.is_new == 0 && !strcmp(g.title, "Old title") && !strcmp(g.subtitle_seen, "Legacy"));
    assert(g.file_num == 1 && !strcmp(g.files[0].name, "STATE") &&
           g.files[0].type == CELL_SAVEDATA_FILETYPE_SECUREFILE);
    assert(file_size("TEST00000_SAVE_5", "PARAM.PFD") < 0);
    assert(file_is("TEST00000_SAVE_5", "STATE", STATE_BUF, 200));
    {
        sfo_entry e[24];
        long size;
        u32 n = read_sfo("TEST00000_SAVE_5", e, 24, &size);
        assert(psf_le32(sfo_get(e, n, "*STATE")->v) == 1 && psf_le32(sfo_get(e, n, "*ICON0.PNG")->v) == 0);
        assert(size == 2804);
    }

    /* 12. A crash between the two renames of a commit leaves ".NAME.old";
     * the next look at the directory puts the save back. */
    char from[1024], to[1024];
    path_of(from, "TEST00000_SAVE_1", NULL);
    path_of(to, ".TEST00000_SAVE_1.old", NULL);
    assert(host_rename(from, to) == 0);
    clear_seen();
    NO_FILES();
    assert(list_auto_load() == CELL_OK && g.dir_num == 4);
    expect_op("TEST00000_SAVE_0", 0);
    assert(dir_has_save(from) && !dir_exists(to));

    /* clean up */
    savedata_names s;
    assert(list_dir(root, &s) == 0);
    for (u32 i = 0; i < s.n; i++) {
        path_of(p, s.v[i], NULL);
        remove_save_dir(p);
    }
    names_free(&s);
#ifdef _WIN32
    assert(_rmdir(root) == 0);
#else
    assert(rmdir(root) == 0);
#endif
    free(vm_base);
    puts("Save-data flow (inFamous 2 shaped): RPCS3 PARAM.SFO, reload stat data, list order, "
         "recreate, atomic commit, cancel, legacy format, test knobs and last-op checks passed");
    return 0;
}
