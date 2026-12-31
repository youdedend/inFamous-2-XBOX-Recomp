/*
 * ps3recomp - PPC64 ELFv1 float/double HLE marshalling test.
 *
 * Encodes the rule (64-bit PowerPC ELF ABI Supplement 1.9, 3.2.3 and 3.2.4,
 * T2) and checks both halves of the implementation:
 *   A. the argument cursor in include/ps3emu/hle_abi.h, directly;
 *   B. the thunks gen_hle_nids.py emits, end to end: the generator scans
 *      hle_abi_mock.c, its output is compiled in, and each mock handler is
 *      called through its thunk with a caller's register file and stack.
 * The dispatcher wiring (ps3_hle_call -> thunk, PS3_HLE_ABI=0) is
 * test_hle_abi_dispatch.cpp.
 *
 * run_test_hle_abi.py does all of it (and checks that the generator refuses
 * hle_abi_mock_bad.c):
 *   py runtime/ppu/tests/run_test_hle_abi.py [--lift <dir with ppu_recomp.h>]
 * By hand, from external/ps3recomp:
 *   py tools/gen_hle_nids.py --src runtime/ppu/tests/hle_abi_mock.c --out T/hle_abi_mock_gen.cpp
 *   clang-cl /nologo /EHsc -std:c++17 -I include runtime/ppu/tests/test_hle_abi.cpp
 *            runtime/ppu/tests/hle_abi_mock.c T/hle_abi_mock_gen.cpp /Fe:T/test_hle_abi.exe
 */
#include "ps3emu/hle_abi.h"
#include "ps3emu/nid.h"
#include <math.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>

extern "C" {
extern uint64_t g_mock_i[12];
extern double   g_mock_f[16];
extern int      g_mock_calls;
extern char     g_mock_last[48];
void ppu_hle_register_all(void);
}

static int s_fail = 0, s_pass = 0;
#define CHECK(c, ...) do { if (c) s_pass++; else { s_fail++; printf("[FAIL] %s:%d: ", __FILE__, __LINE__); \
                           printf(__VA_ARGS__); printf("\n"); } } while (0)

/* ---- a caller: register file + a sparse big-endian stack ------------------ */
struct Caller {
    uint64_t gpr[32];
    double   fpr[32];
    uint64_t sp;
};
static struct { uint64_t ea, val; } s_mem[32];
static int s_nmem = 0;
static uint64_t s_last_ea = 0;

static void mem_clear(void) { s_nmem = 0; }
static void mem_put(uint64_t ea, uint64_t v) { s_mem[s_nmem].ea = ea; s_mem[s_nmem].val = v; s_nmem++; }
static uint64_t mem_load64(uint64_t ea)
{
    s_last_ea = ea;
    for (int i = 0; i < s_nmem; i++) if (s_mem[i].ea == ea) return s_mem[i].val;
    return 0xBADBADBADBADBAD0ull;   /* a read of a doubleword nobody stored */
}
static uint64_t dbits(double d) { uint64_t b; memcpy(&b, &d, 8); return b; }
static uint32_t fbits(float f) { uint32_t b; memcpy(&b, &f, 4); return b; }

static void caller_init(Caller* c)
{
    /* Poison everything: a value read from the wrong place shows up. */
    for (int i = 0; i < 32; i++) {
        c->gpr[i] = 0xDEAD000000000000ull | (uint64_t)i;
        c->fpr[i] = -1000.0 - i;
    }
    c->sp = 0x0D000F00ull;
    c->gpr[1] = c->sp;
    mem_clear();
}
static void begin(ps3_abi_args* a, Caller* c) { ps3_abi_begin(a, c->gpr, c->fpr, c->sp, mem_load64); }

/* ---- the generated registration table, captured ---------------------------- */
struct Reg { uint32_t nid; const char* name; ps3_abi_thunk thunk; void* raw; };
static Reg s_regs[64];
static int s_nregs = 0;
extern "C" void ps3_hle_register(unsigned int nid, const char* name, void* handler)
{
    s_regs[s_nregs].nid = nid; s_regs[s_nregs].name = name;
    s_regs[s_nregs].thunk = nullptr; s_regs[s_nregs].raw = handler; s_nregs++;
}
extern "C" void ps3_hle_register_abi(unsigned int nid, const char* name, ps3_abi_thunk thunk,
                                     void* handler)
{
    s_regs[s_nregs].nid = nid; s_regs[s_nregs].name = name;
    s_regs[s_nregs].thunk = thunk; s_regs[s_nregs].raw = handler; s_nregs++;
}
static const Reg* reg(const char* name)
{
    for (int i = 0; i < s_nregs; i++) if (!strcmp(s_regs[i].name, name)) return &s_regs[i];
    return nullptr;
}
/* Call a mock through its generated thunk. Returns the save-area reads. */
static unsigned call(const char* name, Caller* c, ps3_abi_ret* r)
{
    const Reg* g = reg(name);
    r->kind = -1; r->gpr = 0x5555; r->fpr = -5555.0;
    if (!g || !g->thunk) { CHECK(0, "%s has no ABI thunk", name); return 0; }
    g_mock_calls = 0; memset(g_mock_i, 0, sizeof(uint64_t) * 12);
    for (int i = 0; i < 16; i++) g_mock_f[i] = -7777.0;
    ps3_abi_args a; begin(&a, c);
    g->thunk(&a, r);
    CHECK(g_mock_calls == 1 && !strcmp(g_mock_last, name), "%s: handler not called once (%d, %s)",
          name, g_mock_calls, g_mock_last);
    return a.mem_reads;
}

/* ---- A. the cursor ---------------------------------------------------------- */
static void test_cursor(void)
{
    Caller c; ps3_abi_args a;

    /* Figure 3-18: func(c, ff, d, ...) puts c in r3, ff in f1, d in r5. The
     * slot counter advances for every parameter, the FPR counter for floats. */
    caller_init(&c);
    c.gpr[3] = 11; c.fpr[1] = 2.5; c.gpr[5] = 33; c.fpr[2] = (double)0.75f; c.gpr[7] = 55;
    begin(&a, &c);
    CHECK(ps3_abi_int(&a) == 11, "c in r3");
    CHECK(ps3_abi_f64(&a) == 2.5, "ff in f1 (r4 skipped)");
    CHECK(ps3_abi_int(&a) == 33, "d in r5");
    CHECK(ps3_abi_f32(&a) == 0.75f, "gg in f2 (r6 skipped)");
    CHECK(ps3_abi_int(&a) == 55, "e in r7");
    CHECK(a.slot == 5 && a.nfpr == 2 && a.mem_reads == 0, "slot=%u nfpr=%u mem=%u", a.slot, a.nfpr, a.mem_reads);

    /* Ten integers: the 9th and 10th from the parameter save area at r1+48,
     * doublewords 8 and 9 = r1+0x70 and r1+0x78. */
    caller_init(&c);
    for (int i = 0; i < 8; i++) c.gpr[3 + i] = 100 + i;
    mem_put(c.sp + 0x70, 108); mem_put(c.sp + 0x78, 109);
    begin(&a, &c);
    for (int i = 0; i < 8; i++) CHECK(ps3_abi_int(&a) == (uint64_t)(100 + i), "int %d in r%d", i, 3 + i);
    CHECK(ps3_abi_int(&a) == 108 && s_last_ea == c.sp + 0x70, "9th int at r1+0x70 (read 0x%llX)",
          (unsigned long long)s_last_ea);
    CHECK(ps3_abi_int(&a) == 109 && s_last_ea == c.sp + 0x78, "10th int at r1+0x78");
    CHECK(a.mem_reads == 2, "two save-area reads, got %u", a.mem_reads);

    /* A float past slot 8 is still in its FPR (Figure 3-18's hh in f5). */
    caller_init(&c);
    for (int i = 0; i < 8; i++) c.gpr[3 + i] = i;
    mem_put(c.sp + 0x70, 8);
    c.fpr[1] = (double)1.25f;
    begin(&a, &c);
    for (int i = 0; i < 9; i++) (void)ps3_abi_int(&a);
    s_last_ea = 0;
    CHECK(ps3_abi_f32(&a) == 1.25f && s_last_ea == 0, "float in slot 9 comes from f1, not memory");

    /* Fourteen floats: f1..f13, then the 14th from doubleword 13 = r1+0x98;
     * a single is the second (low-order) word of its doubleword. */
    caller_init(&c);
    for (int i = 1; i <= 13; i++) c.fpr[i] = (double)(float)(i * 0.5);
    mem_put(c.sp + 0x98, 0xCAFEF00D00000000ull | fbits(-6.5f));
    begin(&a, &c);
    for (int i = 1; i <= 13; i++) CHECK(ps3_abi_f32(&a) == (float)(i * 0.5), "float %d in f%d", i, i);
    CHECK(ps3_abi_f32(&a) == -6.5f && s_last_ea == c.sp + 0x98, "14th float: low word at r1+0x98");
    caller_init(&c);
    mem_put(c.sp + 0x98, dbits(1e300));
    begin(&a, &c);
    for (int i = 1; i <= 13; i++) (void)ps3_abi_f64(&a);
    CHECK(ps3_abi_f64(&a) == 1e300, "14th double: whole doubleword at r1+0x98");

    /* Results: r3 widened by the declared signedness; f1 for floats. */
    ps3_abi_ret r;
    ps3_abi_ret_s64(&r, (int64_t)(int32_t)-5);
    CHECK(r.kind == PS3_ABI_RET_GPR && r.gpr == 0xFFFFFFFFFFFFFFFBull, "s32 -5 sign-extended");
    ps3_abi_ret_u64(&r, (uint64_t)(uint32_t)0xFFFFFFFFu);
    CHECK(r.kind == PS3_ABI_RET_GPR && r.gpr == 0x00000000FFFFFFFFull, "u32 zero-extended");
    ps3_abi_ret_f32(&r, 0.1f);
    CHECK(r.kind == PS3_ABI_RET_FPR && r.fpr == (double)0.1f, "float result in f1, single precision");
    ps3_abi_ret_none(&r);
    CHECK(r.kind == PS3_ABI_RET_NONE, "void result");
}

/* ---- B. the generated thunks ------------------------------------------------- */
static void test_generated(void)
{
    s_nregs = 0;
    ppu_hle_register_all();

    /* Which prototypes got thunks. */
    static const char* abi[] = { "cellMockSetGamma", "cellMockGlyph", "cellMockMixed",
        "cellMockTwoFloats", "cellMockTypedef", "cellMockEnumCb", "cellMockRetFloat",
        "cellMockRetDouble", "cellMockVoidFloat", "cellMockFourteen",
        "cellMockNinePlusFloat", "cellMockTwelve", "cellMockFnPtrFloat" };
    static const char* plain[] = { "cellMockIntOnly", "cellMockFloatPtr" };
    for (const char* n : abi) {
        const Reg* g = reg(n);
        CHECK(g && g->thunk && g->raw, "%s registered with an ABI thunk", n);
        if (g) CHECK(g->nid == ps3_compute_nid(n), "%s NID", n);
    }
    for (const char* n : plain) {
        const Reg* g = reg(n);
        CHECK(g && !g->thunk && g->raw, "%s registered on the integer adapter", n);
    }
    CHECK(s_nregs == 15, "15 registrations, got %d", s_nregs);

    Caller c; ps3_abi_ret r;

    /* A raw function-pointer parameter is one slot, whatever commas sit in
     * its own parameter list: cb r3, f f1 (r4 skipped), n r5. */
    caller_init(&c);
    c.gpr[3] = 0x00ABC0; c.fpr[1] = (double)0.5f; c.gpr[5] = 9;
    call("cellMockFnPtrFloat", &c, &r);
    CHECK(g_mock_i[0] == 0x00ABC0 && g_mock_f[0] == 0.5 && g_mock_i[1] == 9,
          "fn-ptr param: cb r3, f f1, n r5 (got 0x%llX %g %llu)", (unsigned long long)g_mock_i[0],
          g_mock_f[0], (unsigned long long)g_mock_i[1]);

    /* cellVideoOutSetGamma's shape, as inFamous 2's func_0013287C calls it:
     * r3 = 0, the brightness in f1, r4 never written. */
    caller_init(&c);
    c.gpr[3] = 0; c.fpr[1] = (double)1.15f;
    call("cellMockSetGamma", &c, &r);
    CHECK(g_mock_i[0] == 0 && g_mock_f[0] == (double)1.15f, "gamma: videoOut=%llu gamma=%.9g",
          (unsigned long long)g_mock_i[0], g_mock_f[0]);
    CHECK(r.kind == PS3_ABI_RET_GPR && r.gpr == 0xFFFFFFFFFFFFFFFBull, "gamma: s32 -5 -> r3 sign-extended");

    /* cellFontRenderCharGlyphImage: r3 r4 r5 f1 f2 r8 r9. */
    caller_init(&c);
    c.gpr[3] = 0x10000; c.gpr[4] = 0x41; c.gpr[5] = 0x20000; c.gpr[8] = 0x30000; c.gpr[9] = 0x40000;
    c.fpr[1] = 12.5; c.fpr[2] = -3.25;
    call("cellMockGlyph", &c, &r);
    CHECK(g_mock_i[0] == 0x10000 && g_mock_i[1] == 0x41 && g_mock_i[2] == 0x20000 &&
          g_mock_i[3] == 0x30000 && g_mock_i[4] == 0x40000, "glyph: integer args from r3 r4 r5 r8 r9");
    CHECK(g_mock_f[0] == 12.5 && g_mock_f[1] == -3.25, "glyph: x,y from f1,f2 (got %g,%g)",
          g_mock_f[0], g_mock_f[1]);

    /* Figure 3-18 order with mixed signed ints. */
    caller_init(&c);
    c.gpr[3] = (uint64_t)(int64_t)-7; c.fpr[1] = 2.5e10; c.gpr[5] = 42; c.fpr[2] = (double)0.75f;
    c.gpr[7] = (uint64_t)(int64_t)-1;
    call("cellMockMixed", &c, &r);
    CHECK((int64_t)g_mock_i[0] == -7 && g_mock_f[0] == 2.5e10 && g_mock_i[1] == 42 &&
          g_mock_f[1] == 0.75 && (int64_t)g_mock_i[2] == -1, "mixed: c,ff,d,gg,e = r3,f1,r5,f2,r7");

    caller_init(&c);
    c.fpr[1] = 0.5; c.fpr[2] = 2.0;
    call("cellMockTwoFloats", &c, &r);
    CHECK(g_mock_f[0] == 0.5 && g_mock_f[1] == 2.0, "two floats: f1, f2");

    caller_init(&c);
    c.gpr[3] = 3; c.fpr[1] = 0.25;
    call("cellMockTypedef", &c, &r);
    CHECK(g_mock_i[0] == 3 && g_mock_f[0] == 0.25, "typedef'd scalar in r3, float in f1");

    caller_init(&c);
    c.gpr[3] = 7; c.gpr[4] = 0x1234; c.fpr[1] = 9.0;
    call("cellMockEnumCb", &c, &r);
    CHECK(g_mock_i[0] == 7 && g_mock_i[1] == 0x1234 && g_mock_f[0] == 9.0, "enum r3, callback r4, float f1");

    caller_init(&c);
    c.fpr[1] = 1.5; c.fpr[2] = 4.0;
    call("cellMockRetFloat", &c, &r);
    CHECK(r.kind == PS3_ABI_RET_FPR && r.fpr == 6.0, "float result -> f1 (kind %d, %g)", r.kind, r.fpr);

    caller_init(&c);
    c.gpr[3] = 3; c.fpr[1] = 0.1;
    call("cellMockRetDouble", &c, &r);
    CHECK(r.kind == PS3_ABI_RET_FPR && r.fpr == 0.1 * 2.0 + 3, "double result -> f1");

    caller_init(&c);
    c.fpr[1] = -0.5;
    call("cellMockVoidFloat", &c, &r);
    CHECK(r.kind == PS3_ABI_RET_NONE && g_mock_f[0] == -0.5, "void result leaves r3 alone");

    caller_init(&c);
    for (int i = 1; i <= 13; i++) c.fpr[i] = (double)(float)(i + 0.25);
    mem_put(c.sp + 0x98, dbits(14.5));
    unsigned mr = call("cellMockFourteen", &c, &r);
    { int ok = 1; for (int i = 0; i < 13; i++) ok &= g_mock_f[i] == (double)(float)(i + 1 + 0.25);
      CHECK(ok, "fourteen: f1..f13"); }
    CHECK(g_mock_f[13] == 14.5 && mr == 1, "fourteen: 14th (double) from r1+0x98, %u memory read(s)", mr);

    caller_init(&c);
    for (int i = 0; i < 8; i++) c.gpr[3 + i] = 100 + i;
    mem_put(c.sp + 0x70, 0xAAAAAAAA000000FFull);   /* u32 = the low word */
    c.fpr[1] = 7.5;
    mr = call("cellMockNinePlusFloat", &c, &r);
    { int ok = 1; for (int i = 0; i < 8; i++) ok &= g_mock_i[i] == (uint64_t)(100 + i);
      CHECK(ok, "nine+float: r3..r10"); }
    CHECK(g_mock_i[8] == 0xFF && g_mock_f[0] == 7.5 && mr == 1,
          "nine+float: 9th from r1+0x70 (0x%llX), float from f1 (%g)", (unsigned long long)g_mock_i[8], g_mock_f[0]);

    caller_init(&c);
    c.gpr[3] = 0x1FF;   /* u8 index: 0xFF */
    for (int i = 1; i < 8; i++) c.gpr[3 + i] = (uint64_t)i;
    for (int i = 8; i < 12; i++) mem_put(c.sp + 48 + 8u * (unsigned)i, (uint64_t)i);
    mr = call("cellMockTwelve", &c, &r);
    { int ok = g_mock_i[0] == 0xFF; for (int i = 1; i < 12; i++) ok &= g_mock_i[i] == (uint64_t)i;
      CHECK(ok && mr == 4, "twelve ints: r3..r10 then r1+0x70..0x88 (%u memory reads)", mr); }
}

int main(void)
{
    test_cursor();
    test_generated();
    printf("test_hle_abi: %d passed, %d failed\n", s_pass, s_fail);
    return s_fail ? 1 : 0;
}
