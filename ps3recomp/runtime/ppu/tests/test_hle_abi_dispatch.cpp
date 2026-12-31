/*
 * ps3recomp - ps3_hle_call with ELFv1 thunk handlers (the dispatcher wiring
 * of include/ps3emu/hle_abi.h; the rule itself is test_hle_abi.cpp).
 *
 * Links the real runtime/ppu/ppu_hle.cpp against stubs for everything else it
 * reaches, so it needs a lift's ppu_recomp.h (the ppu_context layout):
 *   clang-cl /nologo /EHsc -std:c++17 -I <lift> -I include -I runtime/ppu
 *            runtime/ppu/tests/test_hle_abi_dispatch.cpp runtime/ppu/ppu_hle.cpp /Fe:T/d.exe
 *   T/d.exe                          (thunk path)
 *   set PS3_HLE_ABI=0 && T/d.exe legacy   (A/B switch: integer adapter)
 * run_test_hle_abi.py --lift <dir> runs both.
 */
#include "ppu_recomp.h"
#include "ps3emu/hle_abi.h"
#include <stdarg.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>

extern "C" {
void ps3_hle_register(uint32_t nid, const char* name, void* handler);
void ps3_hle_register_abi(uint32_t nid, const char* name, ps3_abi_thunk thunk, void* handler);
void ps3_hle_register_ctx(uint32_t nid, const char* name, void (*fn)(ppu_context*));
void ps3_hle_call(uint32_t nid, ppu_context* ctx);

/* ---- what ppu_hle.cpp reaches, stubbed ---------------------------------- */
static uint8_t s_ram[0x10000];   /* guest 0x0000..0xFFFF: the test's stack */
uint8_t* vm_base = s_ram;
uint64_t vm_read64(uint64_t a)
{
    uint64_t v = 0;
    for (int i = 0; i < 8; i++) v = (v << 8) | s_ram[(a + (uint64_t)i) & 0xFFFF];
    return v;
}
uint32_t vm_read32(uint64_t a) { return (uint32_t)(vm_read64(a) >> 32); }
void vm_write64(uint64_t a, uint64_t v)
{
    for (int i = 7; i >= 0; i--) { s_ram[(a + (uint64_t)i) & 0xFFFF] = (uint8_t)v; v >>= 8; }
}
void vm_write32(uint64_t a, uint32_t v)
{
    for (int i = 3; i >= 0; i--) { s_ram[(a + (uint64_t)i) & 0xFFFF] = (uint8_t)v; v >>= 8; }
}
uint32_t prx_resolve_export(uint32_t nid) { (void)nid; return 0; }
void ps3_indirect_call(ppu_context* ctx) { (void)ctx; }
uint64_t ppu_guest_call(uint32_t opd, uint64_t, uint64_t, uint64_t, uint64_t,
                        uint64_t, uint64_t, uint64_t, uint64_t) { (void)opd; return 0; }
void ps3_msf(const char* fmt, ...) { (void)fmt; }
void ppu_prof_stamp(void* ctx, unsigned lr) { (void)ctx; (void)lr; }
uint32_t ppu_prof_resolve_host(void* ra) { (void)ra; return 0; }
PPU_THREAD_LOCAL void (*g_trampoline_fn)(void*) = nullptr;
void (*g_ppu_resume_probe)(ppu_context* ctx, int kind, uint32_t nid) = nullptr;
volatile long g_ss_req = 0;
volatile long long g_ss_sr_mask = 0;
void ss_ppu_safepoint(struct ppu_context* ctx, int at, uint32_t num, int tramp)
{ (void)ctx; (void)at; (void)num; (void)tramp; }
void ss_bridge_enter(uint32_t nid, uint32_t a, uint32_t b, uint32_t c) { (void)nid; (void)a; (void)b; (void)c; }
void ss_bridge_leave(void) {}
uint32_t g_ydkj_real_spurs_ea = 0, g_ydkj_real_taskset_ea = 0;
void ppu_dump_guest_stack(ppu_context* ctx, const char* tag) { (void)ctx; (void)tag; }
void ppu_dump_bctrl_ring(uint32_t tid, const char* tag) { (void)tid; (void)tag; }
void ppu_guest_callstack(const char* tag) { (void)tag; }
}

static int s_fail = 0, s_pass = 0;
#define CHECK(c, ...) do { if (c) s_pass++; else { s_fail++; printf("[FAIL] %s:%d: ", __FILE__, __LINE__); \
                           printf(__VA_ARGS__); printf("\n"); } } while (0)

/* ---- handlers, and thunks written the way gen_hle_nids.py emits them ------ */
static int      s_thunk_calls, s_raw_calls;
static uint32_t s_got_out;
static float    s_got_gamma;
static uint32_t s_got10[10];

extern "C" int32_t mock_set_gamma(uint32_t videoOut, float gamma)
{
    s_raw_calls++; s_got_out = videoOut; s_got_gamma = gamma;
    return -2;
}
static void hle_abi_mock_set_gamma(ps3_abi_args* a, ps3_abi_ret* r)
{
    s_thunk_calls++;
    uint32_t a0 = (uint32_t)ps3_abi_int(a);
    float a1 = ps3_abi_f32(a);
    ps3_abi_ret_s64(r, (int64_t)mock_set_gamma(a0, a1));
}

extern "C" float mock_scale(float x, uint32_t n)
{
    s_raw_calls++;
    return x * (float)n;
}
static void hle_abi_mock_scale(ps3_abi_args* a, ps3_abi_ret* r)
{
    s_thunk_calls++;
    float a0 = ps3_abi_f32(a);
    uint32_t a1 = (uint32_t)ps3_abi_int(a);
    ps3_abi_ret_f32(r, mock_scale(a0, a1));
}

extern "C" int32_t mock_ten(uint32_t a0, uint32_t a1, uint32_t a2, uint32_t a3, uint32_t a4,
                            uint32_t a5, uint32_t a6, uint32_t a7, uint32_t a8, uint32_t a9)
{
    s_raw_calls++;
    uint32_t v[10] = { a0, a1, a2, a3, a4, a5, a6, a7, a8, a9 };
    memcpy(s_got10, v, sizeof v);
    return 0;
}
static void hle_abi_mock_ten(ps3_abi_args* a, ps3_abi_ret* r)
{
    s_thunk_calls++;
    uint32_t v[10];
    for (int i = 0; i < 10; i++) v[i] = (uint32_t)ps3_abi_int(a);
    ps3_abi_ret_s64(r, (int64_t)mock_ten(v[0], v[1], v[2], v[3], v[4], v[5], v[6], v[7], v[8], v[9]));
}

extern "C" uint64_t mock_int(uint64_t a, uint64_t b) { s_raw_calls++; return a + b; }

static int s_ctx_calls;
static void mock_ctx_handler(ppu_context* ctx) { s_ctx_calls++; ctx->gpr[3] = 0x77; }

static void ctx_init(ppu_context* c)
{
    memset(c, 0, sizeof *c);
    for (int i = 0; i < 32; i++) { c->gpr[i] = 0xDEAD0000u + (unsigned)i; c->fpr[i] = -100.0 - i; }
    c->gpr[1] = 0x8000;   /* stack in s_ram */
    c->gpr[2] = 0x1234;   /* TOC */
    c->thread_id = 1;
}

int main(int argc, char** argv)
{
    const int legacy = argc > 1 && !strcmp(argv[1], "legacy");   /* run with PS3_HLE_ABI=0 */
    ps3_hle_register_abi(0x11110001u, "mock_set_gamma", hle_abi_mock_set_gamma, (void*)mock_set_gamma);
    ps3_hle_register_abi(0x11110002u, "mock_scale", hle_abi_mock_scale, (void*)mock_scale);
    ps3_hle_register_abi(0x11110003u, "mock_ten", hle_abi_mock_ten, (void*)mock_ten);
    ps3_hle_register(0x11110004u, "mock_int", (void*)mock_int);
    ps3_hle_register_abi(0x11110005u, "mock_ctx_wins", hle_abi_mock_set_gamma, (void*)mock_set_gamma);
    ps3_hle_register_ctx(0x11110005u, "mock_ctx_wins", mock_ctx_handler);

    ppu_context c;

    /* inFamous 2's call: r3 = 0, gamma in f1, r4 never written. */
    ctx_init(&c);
    c.gpr[3] = 0; c.fpr[1] = (double)1.1f;
    s_thunk_calls = s_raw_calls = 0;
    ps3_hle_call(0x11110001u, &c);
    if (!legacy) {
        CHECK(s_thunk_calls == 1 && s_raw_calls == 1, "gamma: through the thunk");
        CHECK(s_got_out == 0 && s_got_gamma == 1.1f, "gamma: videoOut=%u gamma=%.9g", s_got_out, (double)s_got_gamma);
        CHECK(c.gpr[3] == 0xFFFFFFFFFFFFFFFEull, "gamma: r3 = -2 sign-extended (0x%llX)", (unsigned long long)c.gpr[3]);
    } else {
        CHECK(s_thunk_calls == 0 && s_raw_calls == 1, "legacy: integer adapter, thunk bypassed");
    }
    CHECK(c.gpr[2] == 0x1234, "TOC restored");

    /* A float result goes to f1 and leaves r3 alone. */
    ctx_init(&c);
    c.fpr[1] = (double)2.5f; c.gpr[3] = 0xAAAA; c.gpr[4] = 4;
    s_thunk_calls = s_raw_calls = 0;
    ps3_hle_call(0x11110002u, &c);
    if (!legacy) {
        CHECK(s_thunk_calls == 1, "scale: through the thunk");
        CHECK(c.fpr[1] == 10.0 && c.gpr[3] == 0xAAAA, "scale: f1=%g r3=0x%llX", c.fpr[1],
              (unsigned long long)c.gpr[3]);
    }

    /* Ten integers: the 9th and 10th from the caller's save area at r1+0x70. */
    ctx_init(&c);
    for (int i = 0; i < 8; i++) c.gpr[3 + i] = 50 + (uint64_t)i;
    vm_write64(c.gpr[1] + 0x70, 58);
    vm_write64(c.gpr[1] + 0x78, 0xFFFFFFFF00000000ull | 59u);
    s_thunk_calls = s_raw_calls = 0;
    ps3_hle_call(0x11110003u, &c);
    if (!legacy) {
        int ok = 1;
        for (int i = 0; i < 10; i++) ok &= s_got10[i] == (uint32_t)(50 + i);
        CHECK(ok, "ten: r3..r10 then r1+0x70, r1+0x78 (got %u %u)", s_got10[8], s_got10[9]);
    }

    /* A ctx override for a NID that also has an ABI thunk still wins (what
     * cellSaveDataListAutoLoad relies on): the ctx handler runs, the thunk and
     * the raw handler do not. */
    ctx_init(&c);
    c.gpr[3] = 0; c.fpr[1] = (double)1.1f;
    s_thunk_calls = s_raw_calls = s_ctx_calls = 0;
    ps3_hle_call(0x11110005u, &c);
    CHECK(s_ctx_calls == 1 && s_thunk_calls == 0 && s_raw_calls == 0 && c.gpr[3] == 0x77,
          "ctx override wins over the thunk (ctx %d thunk %d raw %d)", s_ctx_calls, s_thunk_calls,
          s_raw_calls);

    /* An integer-only handler is untouched by any of this. */
    ctx_init(&c);
    c.gpr[3] = 40; c.gpr[4] = 2;
    s_raw_calls = 0;
    ps3_hle_call(0x11110004u, &c);
    CHECK(s_raw_calls == 1 && c.gpr[3] == 42, "integer adapter: r3 = %llu", (unsigned long long)c.gpr[3]);

    printf("test_hle_abi_dispatch%s: %d passed, %d failed\n", legacy ? " (PS3_HLE_ABI=0)" : "",
           s_pass, s_fail);
    return s_fail ? 1 : 0;
}
