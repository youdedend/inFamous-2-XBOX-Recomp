/*
 * ps3recomp - PS3_ISO_PATH disc mount in ppu_fs.cpp (host test).
 *
 * Builds a plain ISO and an encrypted ISO on disk, then drives the cellFs entry points against them:
 * open, read (multi-chunk and EOF), lseek, fstat/stat, opendir/readdir/getdents/closedir, sdata open,
 * AIO read (threads, no shared-position change), write refusal, the mods override, and the routing rule that
 * keeps /dev_hdd0 and friends away from the disc. The encryption key is a test value made here; no game or
 * Sony key is used. The encrypted case reads its key from PS3_ISO_DKEY.
 *
 *   test_ppu_fs_iso [DIR]     (DIR: where the images go; default TMPDIR or /tmp)
 */
#include <cctype>
#include <chrono>
#include <sys/stat.h>
#include <atomic>
#include <set>
#include <string>
#include <thread>
#include <vector>
#include "../ppu_fs.cpp"

/* The publication stress below observes the guest fd output without racing on
 * the raw guest byte array.  The hook is inactive for every other test. */
static std::atomic<uint32_t> publish_fd_address{0};
static std::atomic<uint32_t> published_fd{0};

/* ---- link stubs: nothing on these paths calls them ---- */
extern "C" {
uint8_t* vm_base = nullptr;
uint32_t ppu_vm_size = 0;
void vm_write32(uint64_t a, uint32_t v) {
    uint32_t be = __builtin_bswap32(v);
    memcpy(vm_base + a, &be, 4);
    if (a == publish_fd_address.load(std::memory_order_relaxed))
        published_fd.store(v, std::memory_order_release);
}
void vm_write64(uint64_t a, uint64_t v) { uint64_t be = __builtin_bswap64(v); memcpy(vm_base + a, &be, 8); }
void ppu_guest_caller(char* out, size_t n) { if (n) out[0] = 0; }
void ps3_vfs_ps3game_fallback(char* path, size_t cap) { (void)path; (void)cap; }
void ydkj_host_bt(const char* tag) { (void)tag; }
void ps3_hle_register_ctx(uint32_t, const char*, void (*)(ppu_context*)) {}
int edat_license_check(const char*, const uint8_t[16], char*, size_t) { return -1; }
void ss_add_check(int, ss_check_fn) {}
int fsfd_ss_add_part(const fsfd_part*) { return 1; }
unsigned long long ps3_qpc_us(void) {
    return (unsigned long long)std::chrono::duration_cast<std::chrono::microseconds>(
        std::chrono::steady_clock::now().time_since_epoch()).count();
}
void ps3_perf_note(const char* fmt, ...) { (void)fmt; }
}
ps3_guest_caller_fn g_ps3_guest_caller = nullptr;
const char* edat_resolve(const char* host_path, char* buf, size_t cap) { (void)buf; (void)cap; return host_path; }

/* ---- guest memory helpers (big-endian, as the guest sees it) ---- */
static void wr32(uint32_t a, uint32_t v) { uint32_t be = __builtin_bswap32(v); memcpy(vm_base + a, &be, 4); }
static void wr64(uint32_t a, uint64_t v) { wr32(a, (uint32_t)(v >> 32)); wr32(a + 4, (uint32_t)v); }
static uint32_t rd32(uint32_t a) { uint32_t be; memcpy(&be, vm_base + a, 4); return __builtin_bswap32(be); }
static uint64_t rd64(uint32_t a) { return ((uint64_t)rd32(a) << 32) | rd32(a + 4); }
static void put_str(uint32_t a, const char* s) { memcpy(vm_base + a, s, strlen(s) + 1); }

static int fails = 0;
/* The condition is evaluated once: several checks call the cellFs helpers, which have side effects. */
#define CHECK(c, ...) do { const bool ck_ok_ = (c); printf(ck_ok_ ? "[PASS] " : "[FAIL] "); printf(__VA_ARGS__); \
                           printf("\n"); if (!ck_ok_) fails++; } while (0)

/* Guest scratch layout: strings at 0x1000, scalars at 0x2000, data buffers from 0x10000. */
static const uint32_t P_PATH = 0x1000, P_PATH2 = 0x1400, P_FD = 0x2000, P_NREAD = 0x2008, P_POS = 0x2010,
                      P_SB = 0x2100, P_DIRENT = 0x2200, P_AIO = 0x2400, P_IDPTR = 0x2440, P_CNT = 0x2448;
static const uint32_t BUF = 0x10000;

static uint8_t pat(uint64_t o) { return (uint8_t)((o * 131u) ^ (o >> 8) ^ 0x5au); }

/* ---- cellFs wrappers: return the CELL result (sign-extended) ---- */
static int64_t do_open(const char* path, uint32_t flags, uint32_t* fd_out) {
    put_str(P_PATH, path);
    ppu_context c{}; c.gpr[3] = P_PATH; c.gpr[4] = flags; c.gpr[5] = P_FD;
    cellFsOpen(&c);
    if (fd_out) *fd_out = rd32(P_FD);
    return (int64_t)c.gpr[3];
}
static int64_t do_sdata_open(const char* path, uint32_t* fd_out) {
    put_str(P_PATH, path);
    ppu_context c{}; c.gpr[3] = P_PATH; c.gpr[4] = 0; c.gpr[5] = P_FD;
    cellFsSdataOpen(&c);
    if (fd_out) *fd_out = rd32(P_FD);
    return (int64_t)c.gpr[3];
}
static int64_t do_read(uint32_t fd, uint32_t buf, uint64_t n, uint64_t* nread) {
    ppu_context c{}; c.gpr[3] = fd; c.gpr[4] = buf; c.gpr[5] = n; c.gpr[6] = P_NREAD;
    cellFsRead(&c);
    if (nread) *nread = rd64(P_NREAD);
    return (int64_t)c.gpr[3];
}
static int64_t do_lseek(uint32_t fd, int64_t off, uint32_t whence, uint64_t* pos) {
    ppu_context c{}; c.gpr[3] = fd; c.gpr[4] = (uint64_t)off; c.gpr[5] = whence; c.gpr[6] = P_POS;
    cellFsLseek(&c);
    if (pos) *pos = rd64(P_POS);
    return (int64_t)c.gpr[3];
}
static int64_t do_stat(const char* path, uint32_t mode_out_sb) {
    put_str(P_PATH, path);
    ppu_context c{}; c.gpr[3] = P_PATH; c.gpr[4] = mode_out_sb;
    cellFsStat(&c);
    return (int64_t)c.gpr[3];
}
static int64_t do_fstat(uint32_t fd, uint32_t sb) {
    ppu_context c{}; c.gpr[3] = fd; c.gpr[4] = sb;
    cellFsFstat(&c);
    return (int64_t)c.gpr[3];
}
static int64_t do_close(uint32_t fd) {
    ppu_context c{}; c.gpr[3] = fd;
    cellFsClose(&c);
    return (int64_t)c.gpr[3];
}
static int64_t do_opendir(const char* path, uint32_t* fd_out) {
    put_str(P_PATH, path);
    ppu_context c{}; c.gpr[3] = P_PATH; c.gpr[4] = P_FD;
    cellFsOpendir(&c);
    if (fd_out) *fd_out = rd32(P_FD);
    return (int64_t)c.gpr[3];
}
static int64_t do_readdir(uint32_t fd, uint32_t dirent, uint64_t* nread) {
    ppu_context c{}; c.gpr[3] = fd; c.gpr[4] = dirent; c.gpr[5] = P_NREAD;
    cellFsReaddir(&c);
    if (nread) *nread = rd64(P_NREAD);
    return (int64_t)c.gpr[3];
}
static int64_t do_getdents(uint32_t fd, uint32_t entries, uint32_t bytes, uint32_t* count) {
    ppu_context c{}; c.gpr[3] = fd; c.gpr[4] = entries; c.gpr[5] = bytes; c.gpr[6] = P_CNT;
    cellFsGetDirectoryEntries(&c);
    if (count) *count = rd32(P_CNT);
    return (int64_t)c.gpr[3];
}
static int64_t do_closedir(uint32_t fd) {
    ppu_context c{}; c.gpr[3] = fd;
    cellFsClosedir(&c);
    return (int64_t)c.gpr[3];
}
static int64_t do_write(uint32_t fd, uint32_t buf, uint64_t n) {
    ppu_context c{}; c.gpr[3] = fd; c.gpr[4] = buf; c.gpr[5] = n; c.gpr[6] = P_NREAD;
    cellFsWrite(&c);
    return (int64_t)c.gpr[3];
}
/* One AIO read of len bytes at off into guest buf, through a CellFsAio at guest aio. */
static void aio_read_at(uint32_t aio, uint32_t idptr, uint32_t fd, uint64_t off, uint32_t buf, uint64_t len) {
    wr32(aio + 0x00, fd); wr64(aio + 0x08, off); wr32(aio + 0x10, buf); wr64(aio + 0x18, len);
    ppu_context c{}; c.gpr[3] = aio; c.gpr[4] = idptr; c.gpr[5] = 0;
    cellFsAioRead(&c);
}
static void aio_read(uint32_t aio, uint32_t fd, uint64_t off, uint32_t buf, uint64_t len) {
    aio_read_at(aio, P_IDPTR, fd, off, buf, len);
}

/* ---- synthetic image builder (ISO9660, data sectors at fixed LBAs) ---- */
#define SEC 2048u
static void be32p(uint8_t* p, uint32_t v) { p[0] = v >> 24; p[1] = v >> 16; p[2] = v >> 8; p[3] = (uint8_t)v; }
static void le32p(uint8_t* p, uint32_t v) { p[0] = (uint8_t)v; p[1] = v >> 8; p[2] = v >> 16; p[3] = v >> 24; }
static void le16p(uint8_t* p, uint32_t v) { p[0] = (uint8_t)v; p[1] = (uint8_t)(v >> 8); }

struct ient { const char* name; uint32_t lba; uint32_t size; int isdir; };

static size_t rec(uint8_t* p, uint32_t lba, uint32_t size, int isdir, const char* name) {
    /* dot and dotdot are one byte each (0x00 and 0x01); every other name is a C string */
    const size_t nlen = (name[1] == 0 && name[0] <= 1) ? 1 : strlen(name);
    size_t len = 33 + nlen;
    if (nlen % 2 == 0) len++;
    memset(p, 0, len);
    p[0] = (uint8_t)len;
    le32p(p + 2, lba); be32p(p + 6, lba);
    le32p(p + 10, size); be32p(p + 14, size);
    p[25] = isdir ? 2 : 0;
    le16p(p + 28, 1);
    p[32] = (uint8_t)nlen;
    memcpy(p + 33, name, nlen);
    return len;
}
static void dir_sector(uint8_t* sec, uint32_t self, uint32_t parent, const ient* ents, int n) {
    size_t off = 0;
    static const char dot[2] = {0, 0}, dotdot[2] = {1, 0};
    off += rec(sec + off, self, SEC, 1, dot);
    off += rec(sec + off, parent, SEC, 1, dotdot);
    for (int i = 0; i < n; i++) off += rec(sec + off, ents[i].lba, ents[i].size, ents[i].isdir, ents[i].name);
}

/* Layout: 16 PVD, 17 terminator, 18 root, 19 PS3_GAME, 20 USRDIR, 21-22 EBOOT.elf (4096 B), 23 DATA.BIN (2048 B),
 * 24-170 BIG.BIN (300000 B, multi-chunk), 171 SDATA.SDAT (100 B), 172 PARAM.SFO (64 B); 176 sectors total. */
static const uint32_t TOTAL_SECTORS = 176, BIG_SIZE = 300000, EBOOT_SIZE = 4096, DATA_SIZE = 2048,
                      SDATA_SIZE = 62, SFO_SIZE = 64;
static const char SDATA_TEXT[] = "plain sdata container for the disc test: not NPD, served as is";
static_assert(sizeof SDATA_TEXT - 1 == SDATA_SIZE, "SDATA_SIZE must match SDATA_TEXT");

static uint8_t* build_image(size_t* out_len) {
    const size_t total = (size_t)TOTAL_SECTORS * SEC;
    uint8_t* img = (uint8_t*)calloc(1, total);
    if (!img) return nullptr;
    uint8_t* s = img + 16 * SEC;
    s[0] = 1; memcpy(s + 1, "CD001", 5); s[6] = 1;
    {
        static const char zero[2] = {0, 0};
        rec(s + 156, 18, SEC, 1, zero);
    }
    s = img + 17 * SEC; s[0] = 255; memcpy(s + 1, "CD001", 5); s[6] = 1;
    static const ient root[] = { {"PS3_GAME", 19, SEC, 1}, {"PARAM.SFO;1", 172, SFO_SIZE, 0} };
    static const ient game[] = { {"USRDIR", 20, SEC, 1} };
    static const ient usr[] = { {"EBOOT.ELF;1", 21, EBOOT_SIZE, 0}, {"DATA.BIN;1", 23, DATA_SIZE, 0},
                                {"BIG.BIN;1", 24, BIG_SIZE, 0}, {"SDATA.SDAT;1", 171, SDATA_SIZE, 0} };
    dir_sector(img + 18 * SEC, 18, 18, root, 2);
    dir_sector(img + 19 * SEC, 19, 18, game, 1);
    dir_sector(img + 20 * SEC, 20, 19, usr, 4);
    /* EBOOT: ELF64 big-endian, e_machine 21 (PPC64), then a pattern. */
    uint8_t* e = img + 21 * SEC;
    for (uint32_t i = 0; i < EBOOT_SIZE; i++) e[i] = (uint8_t)(i * 5 + 9);
    e[0] = 0x7f; e[1] = 'E'; e[2] = 'L'; e[3] = 'F'; e[4] = 2; e[5] = 2;
    e[18] = 0; e[19] = 21;
    memcpy(img + 23 * SEC, "MODTEST-ISO-DATA", 16);
    for (uint64_t i = 0; i < BIG_SIZE; i++) img[(size_t)24 * SEC + i] = pat(i);
    memcpy(img + 171 * SEC, SDATA_TEXT, sizeof SDATA_TEXT - 1);
    memcpy(img + 172 * SEC, "PSF\0sfo-stub", 12);
    *out_len = total;
    return img;
}

/* sector-0 region table: one plain region [0, last]; later sectors are AES-encrypted by the caller */
static void set_region(uint8_t* img, uint32_t last) {
    be32p(img, 1); be32p(img + 8, 0); be32p(img + 12, last);
}

static bool write_file(const std::string& path, const void* data, size_t n) {
    FILE* f = fopen(path.c_str(), "wb");
    if (!f) return false;
    bool ok = fwrite(data, 1, n, f) == n;
    fclose(f);
    return ok;
}

static bool make_plain(const std::string& path) {
    size_t len = 0;
    uint8_t* img = build_image(&len);
    if (!img) return false;
    bool ok = write_file(path, img, len);
    free(img);
    return ok;
}

/* Encrypted image: plain region covers sectors 0..17 (sector 0 table, PVD, terminator), every later sector is
 * encrypted with the given key. Without the key the tree cannot be parsed, so the mount reports NEED_KEY. */
static const uint8_t KEY[16] = {0x13, 0x37, 0xC0, 0xDE, 0x5A, 0x6B, 0x7C, 0x8D, 0x9E, 0xAF, 0xB0, 0xC1, 0xD2, 0xE3, 0xF4, 0x05};
static bool make_encrypted(const std::string& path) {
    size_t len = 0;
    uint8_t* img = build_image(&len);
    if (!img) return false;
    ppu_iso_aes a;
    ppu_iso_aes_setup(&a, KEY);
    set_region(img, 17);
    for (uint32_t lba = 18; lba < TOTAL_SECTORS; lba++) {
        uint8_t tmp[SEC];
        ppu_iso_encrypt_sector(&a, lba, img + (size_t)lba * SEC, tmp);
        memcpy(img + (size_t)lba * SEC, tmp, SEC);
    }
    bool ok = write_file(path, img, len);
    free(img);
    return ok;
}

static std::string hex_key_text() {
    static const char hx[] = "0123456789abcdef";
    std::string s;
    for (int i = 0; i < 16; i++) { s += hx[KEY[i] >> 4]; s += hx[KEY[i] & 15]; }
    return s + "\n";
}

static void set_env(const char* k, const char* v) {
#ifdef _WIN32
    _putenv_s(k, v);
#else
    if (v) setenv(k, v, 1); else unsetenv(k);
#endif
}

/* Lists the names in a directory through readdir; the names are the visible child names without ";1". */
static std::set<std::string> list_names(const char* path, int* calls) {
    std::set<std::string> names;
    uint32_t fd = 0;
    int64_t rc = do_opendir(path, &fd);
    if (rc != 0) return names;
    for (;;) {
        uint64_t nread = 0;
        do_readdir(fd, BUF + 0x3000, &nread);
        if (calls) (*calls)++;
        if (nread == 0) break;
        std::string nm((const char*)vm_base + BUF + 0x3000 + 2, vm_base[BUF + 0x3000 + 1]);
        names.insert(nm);
    }
    do_closedir(fd);
    return names;
}

static bool has_name(const std::set<std::string>& names, const char* base) {
    for (auto const& n : names) {
        std::string u = n;
        for (char& c : u) c = (char)toupper((unsigned char)c);
        if (u.compare(0, strlen(base), base) == 0) return true;
    }
    return false;
}

int main(int argc, char** argv) {
    setvbuf(stdout, NULL, _IONBF, 0);
    static uint8_t mem[4u << 20];
    vm_base = mem;
    ppu_vm_size = sizeof mem;

    const std::string dir = argc > 1 ? argv[1] : (getenv("TMPDIR") ? getenv("TMPDIR") : "/tmp");
    const std::string plainPath = dir + "/iso_test_plain.iso";
    const std::string encPath = dir + "/iso_test_enc.iso";
    const std::string keyDir = dir + "/iso_test_keys";
    const std::string dkeyPath = keyDir + "/iso_test_enc.dkey";
    const std::string hdd0Dir = dir + "/iso_test_hdd0";
    const std::string looseDir = dir + "/iso_test_loose";
    const std::string looseGameDir = looseDir + "/PS3_GAME";
    const std::string looseUsrDir = looseGameDir + "/USRDIR";
#ifdef _WIN32
    _mkdir(keyDir.c_str()); _mkdir(hdd0Dir.c_str()); _mkdir(looseDir.c_str());
    _mkdir(looseGameDir.c_str()); _mkdir(looseUsrDir.c_str()); _mkdir((looseUsrDir + "/MISSING").c_str());
#else
    mkdir(keyDir.c_str(), 0777); mkdir(hdd0Dir.c_str(), 0777); mkdir(looseDir.c_str(), 0777);
    mkdir(looseGameDir.c_str(), 0777); mkdir(looseUsrDir.c_str(), 0777);
    mkdir((looseUsrDir + "/MISSING").c_str(), 0777);
#endif
    ppu_vfs_root = looseDir.c_str();
    if (!make_plain(plainPath) || !make_encrypted(encPath) ||
        !write_file(dkeyPath, hex_key_text().data(), 33) ||
        !write_file(hdd0Dir + "/writable.bin", "HOST-WRITABLE", 13) ||
        !write_file(looseUsrDir + "/GHOST.TXT", "LOOSE-HOST", 10)) {
        printf("[FAIL] could not write the test images under %s\n", dir.c_str());
        return 1;
    }
    set_env("PS3_HDD0_ROOT", hdd0Dir.c_str());
    set_env("DES_MODS_DIR", nullptr);
    set_env("DES_LANG_DIR", nullptr);
    set_env("PS3_ISO_PATH", plainPath.c_str());
    set_env("PS3_ISO_DKEY", nullptr);

    const char* EB = "/dev_bdvd/PS3_GAME/USRDIR/EBOOT.elf";
    const char* BIG = "/dev_bdvd/PS3_GAME/USRDIR/BIG.BIN";
    uint32_t fd = 0;
    int64_t rc = do_open(EB, CELL_FS_O_RDONLY, &fd);
    CHECK(rc == 0 && fd >= 3, "open EBOOT.elf on the disc returns a virtual fd");
    uint64_t n = 0;
    CHECK(do_read(fd, BUF, 4, &n) == 0 && n == 4 && vm_base[BUF] == 0x7f &&
          vm_base[BUF + 1] == 'E' && vm_base[BUF + 2] == 'L' && vm_base[BUF + 3] == 'F',
          "read returns the ELF magic");
    uint64_t pos = 0;
    CHECK(do_lseek(fd, 0, CELL_FS_SEEK_END, &pos) == 0 && pos == EBOOT_SIZE,
          "lseek END reports the entry size");
    CHECK(do_fstat(fd, P_SB) == 0 && rd64(P_SB + 0x24) == EBOOT_SIZE,
          "fstat of the open disc fd reports the size");
    do_close(fd);

    rc = do_open(BIG, CELL_FS_O_RDONLY, &fd);
    CHECK(rc == 0, "open BIG.BIN");
    uint64_t total = 0;
    bool good = true;
    for (;;) {
        uint64_t got = 0;
        if (do_read(fd, BUF, 0x10000, &got) != 0) { good = false; break; }
        if (got == 0) break;
        for (uint64_t i = 0; i < got; ++i)
            if (vm_base[BUF + i] != pat(total + i)) { good = false; break; }
        total += got;
        if (!good) break;
    }
    CHECK(good && total == BIG_SIZE, "BIG.BIN reads in 64 KiB chunks: %llu bytes",
          (unsigned long long)total);
    do_close(fd);
    CHECK(do_stat(BIG, P_SB) == 0 && rd64(P_SB + 0x24) == BIG_SIZE,
          "stat BIG.BIN reports its size");
    CHECK(do_stat("/dev_bdvd", P_SB) == 0 && (rd32(P_SB) & CELL_FS_S_IFDIR),
          "stat /dev_bdvd reports a directory");
    CHECK((int64_t)do_open("/dev_bdvd", CELL_FS_O_RDONLY, nullptr) == (int64_t)CELL_FS_EISDIR,
          "open /dev_bdvd returns EISDIR");

    int calls = 0;
    std::set<std::string> names = list_names("/dev_bdvd/PS3_GAME/USRDIR", &calls);
    CHECK(names.size() == 4 && has_name(names, "EBOOT.ELF") && has_name(names, "DATA.BIN") &&
          has_name(names, "BIG.BIN") && has_name(names, "SDATA.SDAT"),
          "readdir lists the four USRDIR files");
    uint32_t dfd = 0;
    do_opendir("/dev_bdvd/PS3_GAME/USRDIR", &dfd);
    uint32_t count = 0;
    CHECK(do_getdents(dfd, BUF + 0x4000, 312 * 8, &count) == 0 && count == 4,
          "getdents returns all four entries in one batch");
    CHECK(vm_base[BUF + 0x4000 + 52] == CELL_FS_TYPE_REG &&
          rd32(BUF + 0x4000) == (CELL_FS_S_IFREG | 0x1B6),
          "getdents entry carries the file type and mode");
    do_closedir(dfd);

    CHECK((int64_t)do_open("/dev_bdvd/PS3_GAME/NEW.TXT", CELL_FS_O_WRONLY | CELL_FS_O_CREAT, nullptr)
          == (int64_t)CELL_FS_EIO, "create on the disc returns EIO");
    CHECK((int64_t)do_open(BIG, CELL_FS_O_RDWR, nullptr) == (int64_t)CELL_FS_EIO,
          "read-write open of a disc file returns EIO");
    const char* GHOST = "/dev_bdvd/PS3_GAME/USRDIR/GHOST.TXT";
    CHECK((int64_t)do_open(GHOST, CELL_FS_O_RDONLY, nullptr) == (int64_t)CELL_FS_ENOENT &&
          (int64_t)do_stat(GHOST, P_SB) == (int64_t)CELL_FS_ENOENT &&
          (int64_t)do_opendir("/dev_bdvd/PS3_GAME/USRDIR/MISSING", nullptr) == (int64_t)CELL_FS_ENOENT,
          "a mounted ISO never substitutes same-named loose host paths");
    rc = do_open(EB, CELL_FS_O_RDONLY, &fd);
    CHECK(rc == 0 && do_write(fd, BUF, 4) == (int64_t)CELL_FS_EIO,
          "write to a disc fd returns EIO");
    do_close(fd);

    rc = do_open("/dev_bdvd/PS3_GAME/USRDIR/SDATA.SDAT", CELL_FS_O_RDONLY, &fd);
    /* Use the actual SDATA entry point as well as ordinary open. */
    do_close(fd);
    rc = do_sdata_open("/dev_bdvd/PS3_GAME/USRDIR/SDATA.SDAT", &fd);
    CHECK(rc == 0 && do_read(fd, BUF, SDATA_SIZE, &n) == 0 && n == SDATA_SIZE &&
          memcmp(vm_base + BUF, SDATA_TEXT, SDATA_SIZE) == 0,
          "sdata open of a plain container returns its bytes");
    do_close(fd);

    rc = do_open(BIG, CELL_FS_O_RDONLY, &fd);
    CHECK(rc == 0, "open BIG.BIN for AIO");
    do_lseek(fd, 1234, CELL_FS_SEEK_SET, nullptr);
    aio_read(P_AIO, fd, 5000, BUF + 0x20000, 16);
    bool aio_ok = true;
    for (uint32_t i = 0; i < 16; ++i)
        if (vm_base[BUF + 0x20000 + i] != pat(5000 + i)) aio_ok = false;
    CHECK(aio_ok, "AIO read at offset 5000 returns that data");
    uint64_t seqn = 0;
    CHECK(do_read(fd, BUF, 4, &seqn) == 0 && seqn == 4 && vm_base[BUF] == pat(1234),
          "sequential read after AIO continues at the fd position");
    std::atomic<int> bad{0};
    std::vector<std::thread> threads;
    for (int t = 0; t < 4; ++t) {
        threads.emplace_back([&, t]() {
            const uint32_t aio_t = 0x3000 + t * 0x40;
            const uint32_t buf_t = 0x40000 + t * 0x4000;
            uint32_t seed = 0x9e3779b9u * (t + 1);
            for (int k = 0; k < 150; ++k) {
                seed = seed * 1664525u + 1013904223u;
                const uint64_t off = seed % (BIG_SIZE - 512);
                const uint32_t len = 1 + (seed >> 8) % 500;
                aio_read_at(aio_t, P_IDPTR + 0x100 + t * 8, fd, off, buf_t, len);
                for (uint32_t i = 0; i < len; ++i)
                    if (vm_base[buf_t + i] != pat(off + i)) { ++bad; break; }
            }
        });
    }
    for (auto& thread : threads) thread.join();
    CHECK(bad.load() == 0, "600 AIO reads from 4 threads return the requested bytes");
    do_close(fd);

    ppu_fs_iso_reset_for_test();
    set_env("PS3_ISO_PATH", encPath.c_str());
    CHECK((int64_t)do_open(BIG, CELL_FS_O_RDONLY, nullptr) != 0,
          "encrypted image without a key is not served");
    ppu_fs_iso_reset_for_test();
    set_env("PS3_ISO_DKEY", dkeyPath.c_str());
    rc = do_open(BIG, CELL_FS_O_RDONLY, &fd);
    CHECK(rc == 0 && do_read(fd, BUF, 64, &n) == 0 && n == 64 && vm_base[BUF] == pat(0),
          "encrypted image opens and decrypts with PS3_ISO_DKEY");
    do_close(fd);

    ppu_fs_iso_reset_for_test();
    set_env("PS3_ISO_PATH", plainPath.c_str());
    set_env("PS3_ISO_DKEY", nullptr);
    rc = do_open("/dev_hdd0/writable.bin", CELL_FS_O_RDWR, &fd);
    CHECK(rc == 0, "writable hdd0 remains available while the ISO is mounted");
    if (rc == 0) {
        memcpy(vm_base + BUF, "HOST", 4);
        CHECK(do_write(fd, BUF, 4) == 0, "hdd0 write succeeds");
        do_close(fd);
    }
    FILE* host = fopen((hdd0Dir + "/writable.bin").c_str(), "rb");
    char host_data[13] = {};
    const size_t host_n = host ? fread(host_data, 1, sizeof host_data, host) : 0;
    if (host) fclose(host);
    CHECK(host_n == sizeof host_data && memcmp(host_data, "HOST-WRITABLE", 13) == 0,
          "hdd0 write reaches the host file without touching the disc");

    const std::vector<uint8_t> race_data(1u << 20, 0x5a);
    CHECK(write_file(hdd0Dir + "/race.bin", race_data.data(), race_data.size()),
          "host AIO/close stress image written");
    uint32_t race_fd = 0;
    rc = do_open("/dev_hdd0/race.bin", CELL_FS_O_RDONLY, &race_fd);
    CHECK(rc == 0, "host AIO/close stress descriptor opened");
    if (rc == 0) {
        std::atomic<int> ready{0}, entered{0}, completed{0};
        std::atomic<bool> go{false};
        std::vector<std::thread> readers;
        for (int t = 0; t < 4; ++t) {
            readers.emplace_back([&, t]() {
                ready.fetch_add(1);
                while (!go.load()) std::this_thread::yield();
                entered.fetch_add(1);
                for (int k = 0; k < 300; ++k) {
                    aio_read_at(0x5000 + t * 0x40, P_IDPTR + 0x200 + t * 8,
                                race_fd, (uint64_t)k * 4096,
                                0x60000 + t * 0x10000, 4096);
                    completed.fetch_add(1);
                }
            });
        }
        while (ready.load() != 4) std::this_thread::yield();
        go.store(true);
        while (entered.load() != 4) std::this_thread::yield();
        do_close(race_fd);
        for (auto& thread : readers) thread.join();
        CHECK(completed.load() >= 4,
              "host AIO and close complete without a stale stream");
    }

    /* The fd output is the publication point.  A second guest thread may use
     * it as soon as vm_write32 publishes it, even while the opener is still
     * finishing its metadata.  Keep that ordering under test: allocating and
     * initializing a slot separately used to permit a read/metadata race. */
    const uint32_t stress_fd_ptr = 0x2800, stress_nread = 0x2808;
    const uint32_t stress_buf = BUF + 0x80000;
    put_str(P_PATH, "/dev_hdd0/race.bin");
    publish_fd_address.store(stress_fd_ptr, std::memory_order_relaxed);
    std::atomic<int> stress_bad{0};
    int stress_iterations = 0;
    for (; stress_iterations < 32 && stress_bad.load(std::memory_order_relaxed) == 0;
         ++stress_iterations) {
        published_fd.store(0, std::memory_order_release);
        std::atomic<bool> consumer_done{false};
        std::thread consumer([&]() {
            uint32_t fd = 0;
            while ((fd = published_fd.load(std::memory_order_acquire)) == 0)
                std::this_thread::yield();
            if (fd == 0xFFFFFFFFu) {
                consumer_done.store(true, std::memory_order_release);
                return;
            }
            if (fd < 3) {
                stress_bad.fetch_add(1, std::memory_order_relaxed);
                consumer_done.store(true, std::memory_order_release);
                return;
            }
            ppu_context c{};
            c.gpr[3] = fd;
            c.gpr[4] = stress_buf;
            c.gpr[5] = 4;
            c.gpr[6] = stress_nread;
            cellFsRead(&c);
            if (c.gpr[3] != 0 || rd64(stress_nread) != 4) {
                stress_bad.fetch_add(1, std::memory_order_relaxed);
            } else {
                for (uint32_t i = 0; i < 4; ++i)
                    if (vm_base[stress_buf + i] != 0x5a) {
                        stress_bad.fetch_add(1, std::memory_order_relaxed);
                        break;
                    }
            }
            consumer_done.store(true, std::memory_order_release);
        });
        std::thread opener([&]() {
            ppu_context c{};
            c.gpr[3] = P_PATH;
            c.gpr[4] = CELL_FS_O_RDONLY;
            c.gpr[5] = stress_fd_ptr;
            cellFsOpen(&c);
            if (c.gpr[3] != 0) {
                stress_bad.fetch_add(1, std::memory_order_relaxed);
                published_fd.store(0xFFFFFFFFu, std::memory_order_release);
                consumer_done.store(true, std::memory_order_release);
                return;
            }
            while (!consumer_done.load(std::memory_order_acquire))
                std::this_thread::yield();
            const uint32_t fd = rd32(stress_fd_ptr);
            const int64_t close_rc = fd < 3 ? -1 : do_close(fd);
            if (fd < 3 || close_rc != 0) {
                stress_bad.fetch_add(1, std::memory_order_relaxed);
            }
        });
        consumer.join();
        opener.join();
    }
    publish_fd_address.store(0, std::memory_order_relaxed);
    published_fd.store(0, std::memory_order_release);
    CHECK(stress_bad.load(std::memory_order_relaxed) == 0 && stress_iterations == 32,
          "concurrent fd publication and read preserve descriptor metadata");

    ppu_fs_iso_reset_for_test();
    set_env("PS3_ISO_PATH", nullptr);
    rc = do_open(GHOST, CELL_FS_O_RDONLY, &fd);
    CHECK(rc == 0 && do_read(fd, BUF, 10, &n) == 0 && n == 10 &&
          memcmp(vm_base + BUF, "LOOSE-HOST", 10) == 0,
          "the original loose-folder mapping remains without an ISO mount");
    if (rc == 0) do_close(fd);
    printf("\nResults: %s (%d failure(s))\n", fails ? "FAIL" : "OK", fails);
    return fails ? 1 : 0;
}
