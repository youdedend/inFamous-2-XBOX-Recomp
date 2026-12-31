/*
 * Unit test for the --slotcheck reporter (runtime/ppu/ppu_slotcheck.h).
 *
 * The reporter is what turns ~80k instrumented call sites into one verdict
 * ("mismatches=N") plus the first few details, so it is tested on its own
 * here against a fake guest memory, with descriptors shaped the way
 * tools/ppu_lifter.py --slotcheck emits them: clean slots stay silent, each
 * slot kind is caught, details are rate-limited per function+slot and in
 * total, fragments snapshot their owner's slots at entry, unreadable slots are
 * reported (or skipped for an unreadable fragment snapshot), SLOTCHECK=0
 * disarms, and the summary / SLOTCHECK_FUNCS outputs carry the counts.
 * tools/test_ppu_slotcheck.py covers the lifter half end to end.
 *
 * Build and run from external/ps3recomp:
 *   Windows: clang-cl /nologo /std:c++20 /EHsc /O1 runtime\ppu\tests\test_slotcheck.cpp
 *                     /Fe:test_slotcheck.exe && test_slotcheck.exe [scratch-dir]
 *   POSIX:   c++ -std=c++20 -O1 runtime/ppu/tests/test_slotcheck.cpp -lpthread
 *                     -o test_slotcheck && ./test_slotcheck [scratch-dir]
 * Exit status 0 = pass.
 */
#define PPU_SC_TESTING 1
#ifdef _WIN32
#  include <windows.h>
#else
#  include "../../platform/win32_compat.h"   /* SRWLOCK, GetTickCount64 */
#endif
#include "../ppu_context.h"
#include <string>

/* Fake guest memory: 128 KB at 0xD0000000 (a guest stack region). */
static uint8_t g_mem[0x20000];
static const uint32_t MEM = 0xD0000000u;

static int ppu_sc_guest_read(uint32_t ea, unsigned width, uint64_t* out)
{
    if (ea < MEM || (uint64_t)ea + width > (uint64_t)MEM + sizeof g_mem) return 0;
    uint64_t v = 0;
    for (unsigned i = 0; i < width; i++) v = (v << 8) | g_mem[ea - MEM + i];
    *out = v;
    return 1;
}
#include "../ppu_slotcheck.h"

static void put(uint32_t ea, uint64_t v, unsigned w = 8)
{
    for (unsigned i = 0; i < w; i++) g_mem[ea - MEM + i] = (uint8_t)(v >> (8 * (w - 1 - i)));
}

static int g_fail;
#define CHECK(c) do { if (!(c)) { printf("FAIL %s:%d: %s\n", __FILE__, __LINE__, #c); g_fail++; } } while (0)

static void set_env(const char* k, const char* v)
{
#ifdef _WIN32
    _putenv_s(k, v ? v : "");
#else
    if (v) setenv(k, v, 1); else unsetenv(k);
#endif
}

static std::string slurp(const std::string& p)
{
    std::string s;
    FILE* f = fopen(p.c_str(), "rb");
    if (!f) return s;
    char buf[4096]; size_t n;
    while ((n = fread(buf, 1, sizeof buf, f)) > 0) s.append(buf, n);
    fclose(f);
    return s;
}

static int count(const std::string& hay, const char* needle)
{
    int n = 0;
    for (size_t p = hay.find(needle); p != std::string::npos; p = hay.find(needle, p + 1)) n++;
    return n;
}

static std::string g_dir = ".";
static std::string arm(const char* name, const char* details = "64", const char* on = "1")
{
    ppu_sc_test_reset();
    std::string log = g_dir + "/" + name + ".log";
    set_env("SLOTCHECK", on);
    set_env("SLOTCHECK_LOG", log.c_str());
    set_env("SLOTCHECK_DETAILS", details);
    set_env("SLOTCHECK_PER_KEY", "1");
    set_env("SLOTCHECK_EVERY", "0");
    set_env("SLOTCHECK_FUNCS", (g_dir + "/" + name + ".funcs").c_str());
    return log;
}

/* A framed function as the lifter describes it: stdu r1,-0x90; LR saved at
 * entry_sp+0x10; r30/r31 saved at entry_sp-0x10/-0x8; back chain at -0x90. */
static const uint32_t SP0 = 0xD0010000u, FUNC = 0x00012340u, RA = 0x00012388u;
static const uint32_t D_FRAMED[] = { FUNC, 4u,
    (PPU_SC_LR << 8) | 0, 0x10u,
    (PPU_SC_CS << 8) | 30, (uint32_t)-0x10,
    (PPU_SC_CS << 8) | 31, (uint32_t)-0x8,
    (PPU_SC_BC << 8) | 0, (uint32_t)-0x90 };

static void framed_memory(ppu_context* ctx, uint64_t* v)
{
    memset(g_mem, 0, sizeof g_mem);
    v[0] = SP0; v[1] = 0x00055554; v[2] = 0x2222222222222222ull; v[3] = 0x1111111111111111ull; v[4] = SP0;
    put(SP0 + 0x10, v[1]); put(SP0 - 0x10, v[2]); put(SP0 - 0x8, v[3]); put(SP0 - 0x90, SP0);
    ppu_context_init(ctx);
    ctx->gpr[1] = SP0 - 0x90;
    ctx->thread_id = 7;
}

int main(int argc, char** argv)
{
    if (argc > 1) g_dir = argv[1];
    ppu_context ctx;
    uint64_t v[5];

    /* 1. Clean frame: thousands of checks, no mismatch, coverage = 1. */
    std::string log = arm("clean");
    framed_memory(&ctx, v);
    for (int i = 0; i < 5000; i++) ppu_slotcheck(&ctx, D_FRAMED, v, RA, -0x90);
    CHECK(s_sc_mismatches.load() == 0);
    CHECK(s_sc_nfuncs.load() == 1);
    ppu_slotcheck_summary("test");
    std::string out = slurp(log);
    CHECK(count(out, "[slotcheck] armed") == 1);
    CHECK(count(out, "summary (test)") == 1);
    CHECK(count(out, "mismatches=0 ") == 1);
    CHECK(count(out, "checks~5000 ") == 1);
    CHECK(count(out, "MISMATCH") == 0);
    CHECK(count(slurp(g_dir + "/clean.funcs"), "func_00012340 5000") == 1);

    /* 2. Each kind is caught, keyed by function+slot, one detail per key. */
    log = arm("kinds");
    framed_memory(&ctx, v);
    put(SP0 - 0x8, 0xDEAD);                       /* r31's slot clobbered */
    for (int i = 0; i < 5; i++) ppu_slotcheck(&ctx, D_FRAMED, v, RA, -0x90);
    CHECK(s_sc_mismatches.load() == 5);
    CHECK(s_sc_nkeys == 1 && s_sc_details == 1);
    put(SP0 - 0x8, v[3]);
    put(SP0 + 0x10, 0x00099990);                  /* saved LR clobbered */
    ppu_slotcheck(&ctx, D_FRAMED, v, RA + 8, -0x90);
    put(SP0 + 0x10, v[1]);
    put(SP0 - 0x90, 0xD000FFF0);                  /* back chain clobbered */
    ppu_slotcheck(&ctx, D_FRAMED, v, RA + 16, -0x90);
    put(SP0 - 0x90, SP0);
    ctx.gpr[1] = SP0 - 0x80;                      /* the callee returned with r1 drifted */
    ppu_slotcheck(&ctx, D_FRAMED, v, RA + 24, -0x90);
    ppu_slotcheck(&ctx, D_FRAMED, v, RA + 24, PPU_SC_NOSP);   /* no r1 assertion here */
    ctx.gpr[1] = SP0 - 0x90;
    CHECK(s_sc_mismatches.load() == 8);
    CHECK(s_sc_nkeys == 4 && s_sc_details == 4);
    ppu_slotcheck_summary("test");
    out = slurp(log);
    CHECK(count(out, "MISMATCH #1 func_00012340 CS r31 slot=entry_sp-8 (0xD000FFF8) "
                     "want=0x1111111111111111 got=0x000000000000DEAD after call ra=0x00012388 tid=7") == 1);
    CHECK(count(out, "MISMATCH #2 func_00012340 LR slot=entry_sp+16") == 1);
    CHECK(count(out, "MISMATCH #3 func_00012340 BC slot=entry_sp-144") == 1);
    CHECK(count(out, "MISMATCH #4 func_00012340 SP after call ra=0x000123A0") == 1);
    CHECK(count(out, "guest stack:") == 4);
    CHECK(count(out, "mismatches=8 keys=4") == 1);
    /* rows sorted by count: the r31 key (5 hits) first */
    {
        size_t s = out.find("summary (test)");
        size_t r = out.find("[slotcheck]  ", s);
        const char* row = "[slotcheck]            5  func_00012340 CS   r31";
        CHECK(r != std::string::npos && out.compare(r, strlen(row), row) == 0);
    }

    /* 3. A 32-bit stwu frame compares only the low word. */
    arm("bc32");
    {
        const uint32_t d32[] = { 0x00020000u, 1u, (PPU_SC_BC32 << 8) | 0, (uint32_t)-0x40 };
        memset(g_mem, 0, sizeof g_mem);
        uint64_t v32[2] = { SP0, SP0 };
        put(SP0 - 0x40, SP0, 4);
        ppu_slotcheck(&ctx, d32, v32, RA, PPU_SC_NOSP);
        CHECK(s_sc_mismatches.load() == 0);
        put(SP0 - 0x40, 0x1234, 4);
        ppu_slotcheck(&ctx, d32, v32, RA, PPU_SC_NOSP);
        CHECK(s_sc_mismatches.load() == 1);
    }

    /* 4. A tail fragment: back chain and owner LR snapshotted at entry. */
    log = arm("fragment");
    {
        const uint32_t OWNER = SP0 + 0x100;
        const uint32_t df[] = { 0x00030000u, 3u,
            (PPU_SC_CS << 8) | 29, 0x78u,
            (PPU_SC_FBC << 8) | 0, 0u,
            (PPU_SC_FLR << 8) | 0, 0x10u };
        memset(g_mem, 0, sizeof g_mem);
        put(SP0, OWNER); put(OWNER + 0x10, 0x00077770); put(SP0 + 0x78, 0x2929);
        uint64_t vf[4] = { SP0, 0x2929, 0, 0 };
        ctx.gpr[1] = SP0;
        ppu_slotcheck_enter(df, vf);
        CHECK(vf[2] == OWNER && vf[3] == 0x00077770);
        ppu_slotcheck(&ctx, df, vf, RA, 0);
        CHECK(s_sc_mismatches.load() == 0);
        put(OWNER + 0x10, 0x00012345);             /* owner's saved LR clobbered */
        ppu_slotcheck(&ctx, df, vf, RA, 0);
        CHECK(s_sc_mismatches.load() == 1);
        out = slurp(log);
        CHECK(count(out, "FLR slot=owner_sp+16") == 1);
        /* unreadable snapshot (fragment entered on a stack we cannot read): skipped */
        uint64_t vs[4] = { 0x00001000, 0x2929, 0, 0 };
        ppu_slotcheck_enter(df, vs);
        CHECK(vs[2] == PPU_SC_SKIP && vs[3] == PPU_SC_SKIP);
        const uint32_t dfo[] = { 0x00030000u, 2u, (PPU_SC_FBC << 8) | 0, 0u, (PPU_SC_FLR << 8) | 0, 0x10u };
        uint64_t vo[3] = { 0x00001000, 0, 0 };
        ppu_slotcheck_enter(dfo, vo);
        ppu_slotcheck(&ctx, dfo, vo, RA, PPU_SC_NOSP);
        CHECK(s_sc_mismatches.load() == 1);
        /* an unreadable ordinary slot IS reported */
        const uint32_t du[] = { 0x00040000u, 1u, (PPU_SC_CS << 8) | 28, 0x10u };
        uint64_t vu[2] = { 0x00001000, 5 };
        ppu_slotcheck(&ctx, du, vu, RA, PPU_SC_NOSP);
        CHECK(s_sc_mismatches.load() == 2);
        out = slurp(log);
        CHECK(count(out, "got=UNREADABLE ") == 1);
        ctx.gpr[1] = SP0 - 0x90;
    }

    /* 5. The total detail budget holds across keys; counting goes on. */
    log = arm("budget", "3");
    framed_memory(&ctx, v);
    for (uint32_t f = 0; f < 10; f++) {
        uint32_t d[] = { 0x00050000u + 0x10 * f, 1u, (PPU_SC_CS << 8) | 31, (uint32_t)-0x8 };
        uint64_t vb[2] = { SP0, 0xBAD };
        ppu_slotcheck(&ctx, d, vb, RA, PPU_SC_NOSP);
    }
    CHECK(s_sc_mismatches.load() == 10 && s_sc_nkeys == 10 && s_sc_details == 3);
    ppu_slotcheck_summary("test");
    out = slurp(log);
    CHECK(count(out, "MISMATCH #") == 3);
    CHECK(count(out, "keys=10 details=3/3") == 1);

    /* 6. SLOTCHECK=0 disarms: no checks, no reports, even on bad slots. */
    log = arm("off", "64", "0");
    framed_memory(&ctx, v);
    put(SP0 - 0x8, 0xDEAD);
    ppu_slotcheck(&ctx, D_FRAMED, v, RA, -0x90);
    CHECK(s_sc_mismatches.load() == 0 && s_sc_nfuncs.load() == 0);
    out = slurp(log);
    CHECK(count(out, "disarmed (SLOTCHECK=0)") == 1);
    CHECK(count(out, "MISMATCH") == 0);

    ppu_sc_test_reset();
    printf("%s: test_slotcheck (%d failure%s)\n", g_fail ? "FAIL" : "PASS", g_fail, g_fail == 1 ? "" : "s");
    return g_fail ? 1 : 0;
}
