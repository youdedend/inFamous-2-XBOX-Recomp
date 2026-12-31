/*
 * ss_test_world.inc -- the world test_ss_roundtrip.cpp and test_ss_resumers.cpp
 * share (save states M4c). Both run guest threads on the REAL runtime, linked
 * as the game links it:
 *   runtime/syscalls/sys_{semaphore,event,mutex,cond,timer,ppu_thread}.c  the
 *       lv2 kernel objects, the PPU thread table (PPUT's capture / teardown /
 *       restore, resume-mode thread creation)
 *   runtime/ppu/ppu_sysprx.cpp   lwmutex / lwcond / spinlock / net HLE, the
 *       KOBJ and KMEM sections, the lwcond resumers
 *   runtime/savestate/ss_{core,state,ui}.c   the coordinator, the image, TIME,
 *       MAPS and GMEM
 * and the PPU resume path, #included here: runtime/ppu/ppu_resume.cpp and
 * ppu_selfresume.cpp (the strict walk, the re-issue / resumer runs).
 *
 * This file stands in for the game's loader: a 4 GB guest arena with a main
 * memory and a stack region committed (vm_init's layout, smaller), the
 * lv2_syscall / ps3_hle_call entries with their S1 / S2 safepoints (as
 * ppu_loader.cpp / ppu_hle.cpp have them), the HLE registry ppu_sysprx_register
 * fills, the thread entry trampoline, a frame clock that ticks the coordinator,
 * a fake walker that is always idle, and inert stand-ins for the libraries the
 * linked files call into that the tests do not link (gcm, SPU, diagnostics).
 *
 * GUEST CODE. A test thread runs a hand-written guest function in the lifter's
 * shape (runtime/ppu/tests/test_cont_resume.cpp): a 0x80-byte frame, its back
 * chain at r1, the caller's LR at r1+0x90 (the caller frame's LR slot),
 * callee-saved r28..r31 at r1+0x60..0x78; every call site's return address
 * has a continuation -- the same function entered at that label -- so a
 * parked thread resumes from its guest stack alone. Syscalls go through G_SC,
 * a generic `sc` stub with its own 0x80-byte frame (r11 = the call), HLE
 * calls through an import stub (frameless: the call site's own LR is the
 * first return address). Code addresses are labels in zeroed guest memory, so
 * the walk's call-at-ra-4 check has nothing to read; state that lives across
 * a call is in r28..r31 or in guest memory, never in host locals.
 */
#define _CRT_SECURE_NO_WARNINGS 1
#include "../../ppu/ppu_context.h"
#define PPU_RESUME_HAVE_CONTEXT 1
#include "../../ppu/ppu_resume.cpp"
#include "../../ppu/ppu_selfresume.cpp"
#include "../../syscalls/sys_ppu_thread.h"   /* lv2_syscall_table.h, vm.h, ppu_thread_info */
#include "../ss_core.h"
#include "../ss_state.h"

#include <windows.h>
#include <process.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

/* ---------------- what the game's loader defines ---------------- */
extern "C" uint8_t* vm_base = nullptr;
extern "C" uint32_t ppu_vm_size = 0;                          /* the whole 4 GB is reserved */
extern "C" uint32_t ppu_hle_inject_base = 0x0FF00000u;
extern "C" PPU_THREAD_LOCAL void (*g_trampoline_fn)(void*) = nullptr;
extern "C" void (*g_ppu_resume_probe)(ppu_context*, int, uint32_t) = nullptr;
extern "C" PPU_THREAD_LOCAL int g_ppu_bridge_depth = 0;
extern "C" PPU_THREAD_LOCAL ppu_context* g_active_ctx = nullptr;
extern "C" lv2_syscall_table g_lv2_syscalls;
lv2_syscall_table g_lv2_syscalls;

static uint64_t be(uint64_t a, unsigned w) { uint64_t v = 0; for (unsigned i = 0; i < w; i++) v = (v << 8) | vm_base[(uint32_t)a + i]; return v; }
static void wbe(uint64_t a, uint64_t v, unsigned w) { for (unsigned i = 0; i < w; i++) vm_base[(uint32_t)a + i] = (uint8_t)(v >> (8 * (w - 1 - i))); }
extern "C" uint8_t  vm_read8 (uint64_t a) { return (uint8_t)be(a, 1); }
extern "C" uint16_t vm_read16(uint64_t a) { return (uint16_t)be(a, 2); }
extern "C" uint32_t vm_read32(uint64_t a) { return (uint32_t)be(a, 4); }
extern "C" uint64_t vm_read64(uint64_t a) { return be(a, 8); }
extern "C" void vm_write8 (uint64_t a, uint8_t  v) { wbe(a, v, 1); }
extern "C" void vm_write16(uint64_t a, uint16_t v) { wbe(a, v, 2); }
extern "C" void vm_write32(uint64_t a, uint32_t v) { wbe(a, v, 4); }
extern "C" void vm_write64(uint64_t a, uint64_t v) { wbe(a, v, 8); }

/* The handlers the tests call directly (their headers clash in one C++ TU). */
extern "C" {
int64_t sys_semaphore_create(ppu_context*);  int64_t sys_semaphore_post(ppu_context*);
int64_t sys_semaphore_get_value(ppu_context*);
int64_t sys_event_queue_create(ppu_context*); int64_t sys_event_port_create(ppu_context*);
int64_t sys_event_port_connect_local(ppu_context*); int64_t sys_event_port_send(ppu_context*);
int64_t sys_event_flag_create(ppu_context*);  int64_t sys_event_flag_set(ppu_context*);
int64_t sys_event_flag_get(ppu_context*);
int64_t sys_mutex_create(ppu_context*);  int64_t sys_mutex_lock(ppu_context*);  int64_t sys_mutex_unlock(ppu_context*);
int64_t sys_cond_create(ppu_context*);   int64_t sys_cond_signal(ppu_context*);
void sys_semaphore_init(lv2_syscall_table*); void sys_event_init(lv2_syscall_table*);
void sys_mutex_init(lv2_syscall_table*);     void sys_cond_init(lv2_syscall_table*);
void sys_timer_init(lv2_syscall_table*);
uint64_t ppu_timebase_now(void);
void ppu_sysprx_register(void);
extern ppu_context* g_ppu_main_ctx;          /* sys_ppu_thread.c: main's live context (PPUT) */
}

/* ---------------- inert stand-ins (gcm, SPU, diagnostics) ---------------- */
extern "C" {
volatile long long g_gcm_ref_pub_count = 0;
uint32_t g_spu_pending_evt[3];
int      g_spu_pending_evt_valid = 0;
unsigned int cellGcmSetupContext(unsigned int, unsigned int, unsigned int, unsigned int,
                                 unsigned int (*)(unsigned int, unsigned int), void (*)(unsigned int, unsigned int))
{ return 0; }
void cellGcm_fifo_recycle(unsigned int) {}
int  cellSpurs_ss_live(char*, size_t) { return 0; }
int  sys_rwlock_ss_live(char*, size_t) { return 0; }
int  sys_vm_ss_live(char*, size_t) { return 0; }
int  ppu_loader_ss_kmem(ss_writer*) { return 0; }
int  sys_memory_ss_capture(ss_writer*) { return 0; }
void sys_rwlock_ss_teardown(void) {}                  /* KOBJ's teardown (sys_rwlock.c) */
int  sys_memory_ss_restore(ss_reader*, int) { return 0; }        /* KMEM's restore: nothing captured, */
int  ppu_loader_ss_kmem_restore(ss_reader*, int) { return 0; }   /* nothing to read back */
void ppu_register_function(uint64_t, void (*)(ppu_context*)) {}
int  ps3_intr_is_handler(unsigned long long) { return 0; }
int  ps3_intr_wait(unsigned long long) { return 0; }
void ps3_net_host_register(unsigned int (*)(unsigned int, unsigned int)) {}
void spu_raw_note_image(uint32_t, uint32_t) {}
void lbp_breadcrumb_dump(const char*) {}
void ppu_dump_guest_stack(ppu_context*, const char*) {}
void ppu_log_host_chain(const char*) {}
void ps3_spu_job_complete_pending(void) {}
int  spu_dispatch_frame_by_queue(uint32_t, uint32_t) { return 0; }
size_t spu_elf_image_size(const uint8_t*, size_t) { return 0; }
int  spu_workload_dispatch_async(const uint8_t*, uint32_t, uint32_t) { return 0; }
void ppu_resv_register(ppu_context*) {}
}
/* KMEM's lists owned by sys_memory.c, sys_vm.c and ppu_loader.cpp (not linked:
 * their captures above write nothing) */
extern "C" const ss_list g_ss_list_kmem_allocs = { "allocations", nullptr, 0 };
extern "C" const ss_list g_ss_list_kmem_containers = { "containers", nullptr, 0 };
extern "C" const ss_list g_ss_list_kmem_shared = { "shared", nullptr, 0 };
extern "C" const ss_list g_ss_list_kmem_sysmem = { "sysmem", nullptr, 0 };
extern "C" const ss_list g_ss_list_kmem_vm = { "vm", nullptr, 0 };
extern "C" const ss_list g_ss_list_kmem_loader = { "loader", nullptr, 0 };
/* (KMEM's restore reads sys_vm's record itself: an empty one, written) */
extern "C" int sys_vm_ss_capture(ss_writer* w) { return ss_write_fields(w, &g_ss_list_kmem_vm); }
extern "C" {
unsigned long long ps3_qpc_us(void)
{
    LARGE_INTEGER f, c;
    QueryPerformanceFrequency(&f); QueryPerformanceCounter(&c);
    return (unsigned long long)(c.QuadPart / f.QuadPart) * 1000000ull +
           (unsigned long long)(c.QuadPart % f.QuadPart) * 1000000ull / (unsigned long long)f.QuadPart;
}
}

/* ---------------- checks ---------------- */
static int g_fail;
#define CHECK(c, ...) do { if (!(c)) { g_fail++; printf("FAIL line %d: %s -- ", __LINE__, #c); \
                                       printf(__VA_ARGS__); printf("\n"); fflush(stdout); } } while (0)
static uint64_t now_ms(void) { return ps3_qpc_us() / 1000ull; }

/* ---------------- the guest arena ---------------- */
enum : uint32_t {
    MAIN_MEM = 0x00010000u, MAIN_MEM_SIZE = 0x01000000u,     /* 16 MB at vm_init's main-memory base */
    STACKS_SIZE = 0x01000000u,                               /* 16 MB of VM_STACK_BASE's region */
    G_SC = 0x00100000u, G_SC_RA = 0x00100010u,               /* the generic `sc` stub, its sc's return */
    G_HLE = 0x00100100u,                                     /* import stubs, 0x10 apart */
    G_BODY = 0x00110000u,                                    /* bodies, 0x1000 apart */
    DATA = 0x00800000u,                                      /* results, objects, parameters */
    MAIN_STACK_LO = 0x00E00000u, MAIN_SP = 0x00F00000u - 48, /* main's guest stack (no table range) */
};
static void arena_init(void)
{
    vm_base = (uint8_t*)VirtualAlloc(NULL, (SIZE_T)VM_TOTAL_SIZE, MEM_RESERVE, PAGE_NOACCESS);
    if (!vm_base || !VirtualAlloc(vm_base + MAIN_MEM, MAIN_MEM_SIZE, MEM_COMMIT, PAGE_READWRITE) ||
        !VirtualAlloc(vm_base + VM_STACK_BASE, STACKS_SIZE, MEM_COMMIT, PAGE_READWRITE)) {
        printf("no guest arena\n");
        exit(2);
    }
    vm_stack_alloc_init(&g_vm_stack_alloc);
    g_vm_stack_alloc.region_end = VM_STACK_BASE + STACKS_SIZE;
    ss_state_set_arena(vm_base, VM_TOTAL_SIZE);
}

/* ---------------- lv2_syscall / ps3_hle_call (the scaffold's shape) ---------------- */
extern "C" void lv2_syscall(ppu_context* ctx)
{
    SS_SAFEPOINT(ctx, SS_AT_SC, (uint32_t)ctx->gpr[11], g_trampoline_fn != nullptr);
    struct ScGuard { ppu_context* c; ~ScGuard() { if (g_ss_sr_on || g_ss_armed) c->sc_ra = 0; } } g{ ctx };
    lv2_syscall_dispatch(&g_lv2_syscalls, ctx);
}

struct HleFn { uint32_t nid; const char* name; void (*fn)(ppu_context*); };
static HleFn s_hle[512];
static int s_nhle;
static PPU_THREAD_LOCAL uint32_t t_hle_nid;
extern "C" void ps3_hle_register_ctx(uint32_t nid, const char* name, void (*fn)(ppu_context*))
{
    if (s_nhle < (int)(sizeof s_hle / sizeof s_hle[0])) s_hle[s_nhle++] = { nid, name, fn };
}
static const HleFn* hle_by_name(const char* name)
{
    for (int i = 0; i < s_nhle; i++) if (!strcmp(s_hle[i].name, name)) return &s_hle[i];
    printf("no HLE function %s\n", name);
    exit(2);
}
extern "C" void ps3_hle_call(uint32_t nid, ppu_context* ctx)
{
    SS_SAFEPOINT(ctx, SS_AT_HLE, nid, g_trampoline_fn != nullptr);
    t_hle_nid = nid;
    for (int i = 0; i < s_nhle; i++)
        if (s_hle[i].nid == nid) { s_hle[i].fn(ctx); return; }
    printf("unregistered NID 0x%08X\n", nid);
    abort();
}
static uint32_t hle_nid_now(void) { return t_hle_nid; }

/* ---------------- guest code: frames, stubs, continuations ---------------- */
#define R(n) ctx->gpr[n]
static void drain(ppu_context* ctx) { while (g_trampoline_fn) { auto f = g_trampoline_fn; g_trampoline_fn = 0; f(ctx); } }
static void frame_push(ppu_context* ctx)
{
    vm_write64(R(1) - 0x80, R(1));
    R(1) -= 0x80;
    vm_write64(R(1) + 0x90, ctx->lr);
    for (int k = 0; k < 4; k++) vm_write64(R(1) + 0x60 + 8 * k, R(28 + k));
}
static void frame_pop(ppu_context* ctx)
{
    for (int k = 0; k < 4; k++) R(28 + k) = vm_read64(R(1) + 0x60 + 8 * k);
    ctx->lr = vm_read64(R(1) + 0x90);
    R(1) += 0x80;
}
/* G_SC: `sc` in a frame of its own; its continuation is the epilogue. */
static void gsc_tail(ppu_context* ctx) { ctx->lr = vm_read64(R(1) + 0x90); R(1) += 0x80; }
static void gsc(ppu_context* ctx)
{
    vm_write64(R(1) - 0x80, R(1));
    R(1) -= 0x80;
    vm_write64(R(1) + 0x90, ctx->lr);
    ctx->sc_ra = G_SC_RA;
    lv2_syscall(ctx);
    gsc_tail(ctx);
}
/* a call site: SC(num, ra) / HLE(name, ra), each followed by its label */
#define SC(num, ra)     do { R(11) = (num); ctx->lr = (ra); gsc(ctx); } while (0)
#define HLE(fnp, ra)    do { ctx->lr = (ra); ps3_hle_call((fnp)->nid, ctx); } while (0)

/* The continuation table, built before the first thread starts (sorted). */
static ppu_cont_entry s_ct[256];
static int s_nct;
static void ct_add(uint32_t ra, uint32_t owner, void (*fn)(ppu_context*), uint32_t callee, int sc)
{
    ppu_cont_entry e;
    memset(&e, 0, sizeof e);
    e.ra = ra; e.owner = owner; e.fn = fn; e.callee = callee;
    e.r1_off = 0x80; e.lr_off = 0x90;
    e.call_kind = sc ? PPU_CONT_CALL_SC : PPU_CONT_CALL_BL;
    e.exit_kind = PPU_CONT_EXIT_RETURNS;
    s_ct[s_nct++] = e;
}
template <void (*B)(ppu_context*, uint32_t), uint32_t RA> void cont_at(ppu_context* c) { B(c, RA); }
static void ct_register(void)
{
    ct_add(G_SC_RA, G_SC, gsc_tail, 0, 1);
    for (int i = 1; i < s_nct; i++)                       /* insertion sort by ra */
        for (int j = i; j > 0 && s_ct[j - 1].ra > s_ct[j].ra; j--) { ppu_cont_entry t = s_ct[j]; s_ct[j] = s_ct[j - 1]; s_ct[j - 1] = t; }
    if (!ppu_cont_register(s_ct, (uint32_t)s_nct, (uint32_t)sizeof(ppu_cont_entry), PPU_CONT_ABI, "test")) {
        printf("continuation table refused\n");
        exit(2);
    }
}
/* Guest entry points -> host functions (the thread trampoline's table). */
struct Entry { uint32_t addr; void (*fn)(ppu_context*); };
static Entry s_entry[64];
static int s_nentry;
static void entry_add(uint32_t addr, void (*fn)(ppu_context*)) { s_entry[s_nentry++] = { addr, fn }; }
static void test_trampoline(ppu_context* ctx)
{
    for (int i = 0; i < s_nentry; i++)
        if (s_entry[i].addr == (uint32_t)ctx->cia) { g_active_ctx = ctx; s_entry[i].fn(ctx); drain(ctx); return; }
    printf("no entry 0x%08X\n", (uint32_t)ctx->cia);
    abort();
}

/* ---------------- host-side calls (setup and producers: tid 80, never parks) ---------------- */
enum : uint32_t { HOST_TID = 80 };
static int64_t hsc(int64_t (*fn)(ppu_context*), uint64_t a0 = 0, uint64_t a1 = 0, uint64_t a2 = 0,
                   uint64_t a3 = 0, uint64_t a4 = 0, uint64_t a5 = 0, uint64_t a6 = 0)
{
    ppu_context c;
    memset(&c, 0, sizeof c);
    c.thread_id = HOST_TID;
    c.gpr[3] = a0; c.gpr[4] = a1; c.gpr[5] = a2; c.gpr[6] = a3; c.gpr[7] = a4; c.gpr[8] = a5; c.gpr[9] = a6;
    return fn(&c);
}
static uint64_t hhle(const HleFn* f, uint64_t a0 = 0, uint64_t a1 = 0, uint64_t a2 = 0)
{
    ppu_context c;
    memset(&c, 0, sizeof c);
    c.thread_id = HOST_TID;
    c.gpr[3] = a0; c.gpr[4] = a1; c.gpr[5] = a2;
    f->fn(&c);
    return c.gpr[3];
}
enum : uint32_t { ID_OUT = DATA + 0x7F00, TID_OUT = DATA + 0x7F08, NAMES = DATA + 0x7000, ATTR = DATA + 0x7E00 };
static uint32_t mk(int64_t (*create)(ppu_context*), uint64_t a1 = 0, uint64_t a2 = 0, uint64_t a3 = 0)
{
    vm_write32(ID_OUT, 0);
    const int64_t r = hsc(create, ID_OUT, a1, a2, a3);
    if (r != 0) { printf("create failed: 0x%llX\n", (unsigned long long)r); exit(2); }
    return vm_read32(ID_OUT);
}
static unsigned spawn(uint32_t entry, uint64_t arg, const char* name)
{
    static int n;
    const uint32_t nm = NAMES + 32u * (uint32_t)(n++ % 64);
    memset(vm_base + nm, 0, 32);
    for (int i = 0; i < 31 && name[i]; i++) vm_write8(nm + i, (uint8_t)name[i]);
    vm_write64(TID_OUT, 0);
    const int64_t r = hsc(sys_ppu_thread_create, TID_OUT, entry, arg, 1000, 0x10000, 0, nm);
    if (r != 0) { printf("thread create failed: 0x%llX\n", (unsigned long long)r); exit(2); }
    return (unsigned)vm_read64(TID_OUT);
}
static int thread_state(unsigned tid) { return g_ppu_threads[tid - 1].state; }
/* Wait for tid to finish (its slot FINISHED), then join it (the slot is freed). */
static int finish(unsigned tid, unsigned ms)
{
    const uint64_t end = now_ms() + ms;
    while (thread_state(tid) != PPU_THREAD_STATE_FINISHED) {
        if (now_ms() > end) return 0;
        Sleep(2);
    }
    hsc(sys_ppu_thread_join, tid, 0);
    return 1;
}

/* ---------------- the frame clock (the coordinator's thread) ---------------- */
static HANDLE g_wake, g_done_ev;
static volatile LONG g_quit_clock;
static unsigned g_flip;
static int  fake_walker_pass(void) { return 0; }
static void fake_walker_info(ss_walker_info* w)
{
    memset(w, 0, sizeof *w);
    w->get = w->put = 0x1000; w->park_off = 0xFFFFFFFFu; w->acq_pos = 0xFFFFFFFFu;
}
static void fake_rebase(unsigned long long) {}
static void fake_wake(void) { SetEvent(g_wake); }
static unsigned __stdcall clock_proc(void*)
{
    while (!g_quit_clock) {
        WaitForSingleObject(g_wake, 2);
        ss_frame_tick(++g_flip);
    }
    return 0;
}
static volatile LONG g_done_ok, g_done_reason;
static void on_done(int ok, int reason, void*) { g_done_ok = ok; g_done_reason = reason; SetEvent(g_done_ev); }
/* One request, waited for: 0 if it was done ok, else its reason (negative:
 * not taken / no answer). out: ss_last_request's result. */
static int request(int purpose, unsigned flags, const ss_image* img, double give_up_s, ss_request_result* out)
{
    ss_request r;
    memset(&r, 0, sizeof r);
    r.purpose = purpose; r.slot = -1; r.flags = flags; r.image = img; r.done = on_done; r.give_up_s = give_up_s;
    ResetEvent(g_done_ev);
    const int q = ss_request_submit(&r);
    if (q != SS_R_QUEUED) return -100 + q;
    if (WaitForSingleObject(g_done_ev, 30000) != WAIT_OBJECT_0) return -200;
    if (out) ss_last_request(out);
    return g_done_ok ? 0 : (int)g_done_reason;
}

/* ---------------- park records seen at a stop (the coordinator's hook) ---------------- */
struct SeenPark { int valid, at; uint32_t num, obj; ppu_context ctx; ss_wait_rec rec; ss_sr_root root; int rv; };
static SeenPark g_seen[PPU_THREAD_MAX + 1];
static void on_capture(void*)
{
    for (unsigned tid = 1; tid <= PPU_THREAD_MAX && g_ppu_ss_park_of; tid++) {
        SeenPark* s = &g_seen[tid];
        int at = 0, tier = 0, rv = 0;
        uint32_t num = 0, obj = 0;
        const ppu_context* c = nullptr;
        ss_sr_root root;
        memset(&root, 0, sizeof root);
        if (!g_ppu_ss_park_of(tid, &at, &tier, &num, &obj, &c, &root, &rv) || !c) continue;
        s->at = at; s->num = num; s->obj = obj; s->ctx = *c; s->root = root; s->rv = rv;
        memset(&s->rec, 0, sizeof s->rec);
        if (at == SS_IN_WAIT) ss_ppu_wait_rec(tid, &s->rec);
        s->valid = 1;
    }
}
static void seen_clear(void) { memset(g_seen, 0, sizeof g_seen); }

/* ---------------- start the world ---------------- */
static HANDLE g_clock;
/* The PPU ops the scaffold registers (ppu_loader.cpp): S2's NID, and the host
 * thread that runs guest main (0: none -- every guest thread is created). */
static void set_ppu_ops(unsigned long main_host_tid)
{
    ss_ppu_ops o;
    memset(&o, 0, sizeof o);
    o.hle_nid = hle_nid_now;
    o.main_host_tid = main_host_tid;
    ss_set_ppu_ops(&o);
}
static void world_start(void)
{
    arena_init();
    lv2_syscall_table_init(&g_lv2_syscalls);
    sys_semaphore_init(&g_lv2_syscalls);
    sys_event_init(&g_lv2_syscalls);
    sys_mutex_init(&g_lv2_syscalls);
    sys_cond_init(&g_lv2_syscalls);
    sys_timer_init(&g_lv2_syscalls);
    sys_ppu_thread_init(&g_lv2_syscalls);
    ppu_sysprx_register();
    g_ppu_thread_entry_trampoline = test_trampoline;
    ct_register();
    ss_time_set_guest_clock(ppu_timebase_now, 79800000ull);

    ss_config c;
    if (!ss_config_from_env(&c)) { printf("SAVESTATES is off in this environment -- nothing to test\n"); exit(2); }
    c.tier1_ms = 150; c.timeout_ms = 2000; c.spu_expect = 0; c.verify = 1; c.fatal_box = 0;
    c.discard_ms = 3000; c.selftest_every_s = 0; c.selftest_ab_s = 0;
    c.chains_path[0] = 0;                 /* no chains file (SS_CHAINS=- reads as this) */
    ss_configure(&c);
    if (!g_ss_armed) { printf("not armed\n"); exit(2); }
    { static const ss_host_ops h = { fake_walker_pass, fake_walker_info, fake_rebase, fake_wake };
      ss_set_host_ops(&h); }
    set_ppu_ops(0);
    g_ss_on_capture = on_capture;
    g_wake = CreateEventA(NULL, FALSE, FALSE, NULL);
    g_done_ev = CreateEventA(NULL, TRUE, FALSE, NULL);
    g_clock = (HANDLE)_beginthreadex(NULL, 0, clock_proc, NULL, 0, NULL);
}
static void world_stop(void)
{
    InterlockedExchange(&g_quit_clock, 1);
    WaitForSingleObject(g_clock, 5000);
}
