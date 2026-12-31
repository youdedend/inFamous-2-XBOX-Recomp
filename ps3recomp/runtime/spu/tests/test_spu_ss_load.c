/*
 * A save-state load of the SPU sections -- SPUG, SPUC, SPUH (M4c) -- through
 * the real engine (runtime/savestate/ss_state.c) and the real section code:
 * lv2_register.c compiled in, so the test can build its tables directly;
 * spu_channels.c and spu_workload.c linked.
 *
 * The world is a group of three SPU threads. One runs on its lifted context
 * and is parked mid-run: a lock-line reservation held, the decrementer armed
 * for a while, an MFC engine with a tag held by a list parked at a stall,
 * words queued in its inbound mailbox, interrupt and residency state, its
 * host frames' depth -- and a host thread and finish event of its own. One
 * has ended, its context kept (lv2 keeps it until the group is destroyed),
 * its decrementer never armed, no engine. The third is a workload-registry
 * worker between runs, with a lazily allocated local store and a mailbox word
 * waiting for its next run. Plus the taskset HLE's tables: event bits owed to
 * a wait object, a latched wake, a parked task.
 *
 * That is captured and held (state A), then everything is changed: registers,
 * local stores, mailboxes, a group and a thread added, a handler dropped, the
 * counters, the HLE tables. A load follows -- TEARDOWN and then RESTORE, as
 * the coordinator runs them, with the guest clock frozen at A's instant -- and
 * then the fidelity check, capture(restore(A)) == A, and the values one by one:
 * what a load copies, what it rebuilds (ls, the locks, host_depth, the dispatch
 * cache, the decrementer's anchor, the MFC engine), what it drops (handles,
 * the parked list), and what RECREATE does to the resumed context before its
 * thread runs (spu_channels_ss_resume). Last, what check_image refuses before a
 * load stops anything: a running thread with no context, a local store that
 * was a guest window, a fallback handler or SPU image tables this build does
 * not have.
 *
 * No game code, and no SPU program runs: RECREATE's host threads and the
 * resume itself are the coordinator's (test_ss_roundtrip.cpp, and in game).
 *
 * Build (Windows, clang-cl; from the toolkit root):
 *   clang-cl /O1 /std:c17 -MD -msse4.1 -fno-strict-aliasing -ffp-contract=off /w \
 *       -D_CRT_SECURE_NO_WARNINGS -I include -I runtime/spu -I runtime/platform \
 *       runtime/spu/tests/test_spu_ss_load.c \
 *       runtime/spu/spu_channels.c runtime/spu/spu_drain.c runtime/spu/spu_lockstep.c \
 *       runtime/spu/spu_coherency.c runtime/spu/spu_workload.c runtime/spu/spurs_policy.c \
 *       runtime/spu/spurs_job.c runtime/spu/spu_tsp_weak.c runtime/spu/spu_vm_pagemap.c \
 *       runtime/spu/spurs_policy_blob_weak.c runtime/spu/spu_interp.c \
 *       runtime/spu/spu_lifted_thread.c runtime/syscalls/spu_fallback.c \
 *       runtime/syscalls/sdk_version_weak.c runtime/savestate/ss_state.c \
 *       runtime/platform/win32_compat.c /Fe:test_spu_ss_load.exe
 *
 * Exit code: 0 if all passed, 1 if any failed. Final line prints a summary.
 */

#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

/* Guest memory: what lv2_register.c's helpers and the taskset HLE's signal
 * path index through. The SPU sections keep nothing in it. */
static uint8_t g_guest[1u << 20];
uint8_t* vm_base = g_guest;
uint32_t ppu_vm_size = sizeof g_guest;

/* The unit under test. */
#include "../../syscalls/lv2_register.c"
#include "../../platform/guest_clock.h"

/* spu_channels.c and spu_workload.c (linked): the parts this test drives. */
uint32_t spu_channels_ss_dec(const spu_context* c, uint64_t now, uint32_t* armed);
uint64_t spu_channels_ss_now(uint64_t qpc, uint64_t qpc_freq);
void     spu_channels_ss_set_dec(spu_context* c, uint32_t value, int armed);
void     spu_channels_ss_set_mfc(spu_context* c, uint32_t tags);
void     spu_begin_image(int image_id);
void     spu_register_function(uint32_t addr, void (*fn)(spu_context*));
void     spu_coh_reserve(spu_context* ctx, uint32_t ea);
void     spu_ef_bits_post(uint32_t obj, uint16_t bits);
uint16_t spu_ef_bits_take(uint32_t obj);
void     spu_taskset_latch_wake(uint32_t taskset_ea);
int      spu_taskset_consume_wake(uint32_t taskset_ea);
void     spu_taskset_parked_add(uint32_t taskset_ea, uint32_t taskId, uint32_t wait_obj);
int      spu_taskset_signal_parked_obj(uint32_t taskset_ea, uint32_t wait_obj);

/* ---------------------------------------------------------------------------
 * Harness
 * -----------------------------------------------------------------------*/
static int g_pass, g_fail;
static const char* g_current = "(none)";

#define TEST(name) g_current = (name)
#define CHECK(cond) do {                                          \
    if (cond) { g_pass++; }                                       \
    else {                                                        \
        g_fail++;                                                 \
        fprintf(stderr, "FAIL: %s\n  at %s:%d: %s\n",             \
                g_current, __FILE__, __LINE__, #cond);            \
    }                                                             \
} while (0)

/* ---------------------------------------------------------------------------
 * The world
 * -----------------------------------------------------------------------*/
#define G_SLOT     2u              /* the group's table slot (not 0: keys are slots) */
#define G_ID       0x1005u
#define T_RUN      3u              /* slots: the running lifted thread, */
#define T_END      4u              /* the ended one, */
#define T_WRK      7u              /* the registry worker */
#define TID_RUN    0x2003u
#define TID_END    0x2004u
#define TID_WRK    0x2007u
#define LINE       0x00040080u     /* the reserved line */
#define WRK_FP     0x5A5A0123456789A5ull
#define TS_A       0x00032000u     /* tasksets / wait objects of the HLE tables */
#define TS_B       0x00031000u
#define OBJ_A      0x00030000u

static void fake_entry(spu_context* c) { (void)c; }
static int32_t fake_fallback(uint32_t tid, uint32_t a, uint32_t s, void* u)
{ (void)tid; (void)a; (void)s; (void)u; return 0; }

static spu_context* new_ctx(uint32_t tid, uint8_t seed)
{
    spu_context* c = (spu_context*)calloc(1, sizeof *c);
    if (!c) { fprintf(stderr, "out of memory\n"); exit(2); }
    spu_context_init(c, tid);
    c->spu_group_id = G_ID;
    for (int r = 0; r < 128; r++)
        for (int k = 0; k < 4; k++) c->gpr[r]._u32[k] = (uint32_t)(seed << 24) ^ (uint32_t)(r * 0x10001 + k);
    for (uint32_t i = 0; i < SPU_LS_SIZE; i++) c->ls_store[i] = (uint8_t)(i * 7u + seed);
    c->image_id = seed & 0x3F;
    return c;
}

static HANDLE g_run_thread_h, g_run_event_h, g_end_event_h;

static void build_world(void)
{
    s_spu_next_group_id = G_ID + 1;
    s_spu_next_thread_id = 0x2008;
    s_spu_initialized = 1;
    s_spu_seg_bump = 0x0D000180u;
    s_spu_img_bump = SPU_IMAGE_STAGE_BASE + 0x400u;

    spu_group_t* g = &s_spu_groups[G_SLOT];
    memset(g, 0, sizeof *g);
    g->in_use = 1;
    g->id = G_ID;
    g->state = SPU_GROUP_STATE_RUNNING;
    g->num_threads = 3;
    for (int k = 0; k < 8; k++) g->thread_indices[k] = 0xFFFFFFFFu;
    g->thread_indices[0] = T_RUN;
    g->thread_indices[1] = T_END;
    g->thread_indices[5] = T_WRK;
    strcpy(g->name, "ss_test_group");
    g->event_queue_id = 9;
    g->user_event_ports[3] = 77;

    /* the running lifted thread, parked in an Lr wait (as SPURS kernels park) */
    spu_thread_t* t = &s_spu_threads[T_RUN];
    memset(t, 0, sizeof *t);
    t->in_use = 1; t->tid = TID_RUN; t->group_id = G_ID; t->index = 0;
    t->entry_point = 0x818; t->args_ea = 0x10000; t->img_ea = 0x10100; t->spu_cfg = 1;
    for (int a = 0; a < 4; a++) t->args[a] = 0x1111111100000000ull * (uint64_t)(a + 1) + (uint64_t)a;
    t->running = 1;
    t->connected_queue = 5; t->connect_spup = 0x2A;
    t->evt_bind[0].spup = 0x2A; t->evt_bind[0].queue = 5;
    t->evt_bind[1].spup = 0x01; t->evt_bind[1].queue = 6;
    t->evt_bind_n = 2;
    t->q_bind[0].spuq_num = 0x10; t->q_bind[0].queue = 8;
    t->q_bind_n = 1;
    spu_context* c = t->sctx = new_ctx(TID_RUN, 0x31);
    c->pc = 0x1178;
    c->status = SPU_STATUS_WAITING_CHANNEL;
    c->event_mask = SPU_EVENT_LR;
    c->ch_in_mbox.q[0] = 0xAAAA0001u; c->ch_in_mbox.q[1] = 0xAAAA0002u;
    c->ch_in_mbox.count = 2; c->ch_in_mbox.head = 0; c->ch_in_mbox.value = 0xAAAA0001u;
    c->ch_out_mbox.value = 0x55;
    c->rcv_evt[0] = 0; c->rcv_evt[1] = 0x77; c->rcv_evt_n = 3; c->rcv_evt_i = 1;
    c->mfc_tag_mask = 0x9; c->mfc_tag_status = 0x1; c->mfc_lsa = 0x2000; c->mfc_size = 0x80;
    c->resv_ea = LINE; c->resv_valid = 1; memset(c->resv_line, 0xC3, sizeof c->resv_line); c->atomic_stat = 2;
    c->resident_ovl = 7;
    c->resident_code[1].lsa = 0x4000; c->resident_code[1].size = 0x800; c->resident_code[1].image_id = 12;
    c->steps = 12345; c->module_img_a00 = 3; c->int_enable = 1;
    c->list_stall_mask = 1u << 3; c->list_stall_elem_lsa[3] = 0x2000; c->list_stall_remaining[3] = 4;
    c->list_stall_ea_base[3] = 0x100000000ull; c->list_stall_cmd[3] = MFC_GETL_CMD;
    c->irq_resume_pc = 0x880; c->irq_gpr[5]._u32[1] = 0xABCDEF;
    c->pic_bias = 0x100;
    /* host state a load must not carry over */
    c->host_depth = 3; c->drain_ret_pc = 0x1200; c->dbg_getllar = 99;
    c->ib_dep = 2; c->ib_ret = 0x40; c->ibc_ggen = 7; c->res_gen = 5;
    c->irq_frame = (void*)c;                 /* a host frame: any non-NULL */
    c->ibc[3].pc = 0x1178; c->ibc[3].fn = fake_entry;
    spu_channels_ss_set_dec(c, 0x00100000u, 1);
    c->dec_base_ns -= 2000000u;              /* armed 2 ms ago */
    spu_channels_ss_set_mfc(c, 0xFFFFFFF7u); /* tag 3: the list parked at a stall */
    spu_coh_reserve(c, LINE);                /* in the lock-line notify registry */
    t->host_thread = g_run_thread_h = CreateEventA(NULL, TRUE, FALSE, NULL);   /* stand-in handles */
    t->finish_event = g_run_event_h = CreateEventA(NULL, TRUE, FALSE, NULL);

    /* the ended lifted thread */
    t = &s_spu_threads[T_END];
    memset(t, 0, sizeof *t);
    t->in_use = 1; t->tid = TID_END; t->group_id = G_ID; t->index = 1;
    t->entry_point = 0x818; t->exit_status = 7;
    c = t->sctx = new_ctx(TID_END, 0x52);
    c->pc = 0x2F0; c->status = SPU_STATUS_STOPPED_BY_STOP; c->stop_code = 0x102;
    c->decrementer = 0x777;                  /* written, never armed */
    t->finish_event = g_end_event_h = CreateEventA(NULL, TRUE, TRUE, NULL);

    /* the registry worker between runs */
    t = &s_spu_threads[T_WRK];
    memset(t, 0, sizeof *t);
    t->in_use = 1; t->tid = TID_WRK; t->group_id = G_ID; t->index = 5;
    t->entry_point = 0x4444; t->pending_inmbox = 0xBEEF;
    t->fb_handler = spu_registry_fallback;
    t->fb_user = (void*)(uintptr_t)WRK_FP;
    t->local_store = (uint8_t*)calloc(1, SPU_LS_SIZE);
    for (uint32_t i = 0; i < SPU_LS_SIZE; i++) t->local_store[i] = (uint8_t)(i * 13u + 1u);
    spu_workload_register_img(WRK_FP, fake_entry, 12, "ss_test_worker");

    /* the taskset HLE */
    spu_ef_bits_post(OBJ_A, 0x5);
    spu_taskset_latch_wake(TS_B);
    spu_taskset_parked_add(TS_A, 4, OBJ_A);
}

/* Everything changed, the way playing on from A changes it. */
static void change_world(void)
{
    spu_context* c = s_spu_threads[T_RUN].sctx;
    c->gpr[3]._u32[0] ^= 0xFFFFu;
    c->pc = 0x2000;
    c->ls_store[0x100] ^= 0xFF;
    c->ch_in_mbox.count = 0;
    c->resv_valid = 0;
    c->event_status = SPU_EVENT_LR;
    c->list_stall_mask = 0;
    spu_channels_ss_set_dec(c, 0x42, 1);
    spu_channels_ss_set_mfc(c, 0xFFFFFFFFu);
    s_spu_threads[T_END].exit_status = 9;
    s_spu_threads[T_END].sctx->pc = 0x10;
    s_spu_threads[T_WRK].fb_handler = NULL;
    s_spu_threads[T_WRK].local_store[0x20] ^= 0xFF;
    s_spu_threads[T_WRK].pending_inmbox = 0;

    spu_thread_t* t = &s_spu_threads[9];      /* a thread A never had */
    memset(t, 0, sizeof *t);
    t->in_use = 1; t->tid = 0x2009; t->group_id = 0x1006; t->running = 1;
    t->sctx = new_ctx(0x2009, 0x77);
    t->local_store = NULL;
    spu_group_t* g = &s_spu_groups[5];        /* ...and a group */
    memset(g, 0, sizeof *g);
    g->in_use = 1; g->id = 0x1006; g->num_threads = 1;
    for (int k = 0; k < 8; k++) g->thread_indices[k] = 0xFFFFFFFFu;
    g->thread_indices[0] = 9;
    s_spu_next_group_id = 0x1007;
    s_spu_next_thread_id = 0x200A;
    s_spu_seg_bump = 0x0D000300u;

    spu_ef_bits_post(OBJ_A, 0x30);
    spu_ef_bits_post(OBJ_A + 0x3000u, 0x1);
    (void)spu_taskset_consume_wake(TS_B);
    spu_taskset_parked_add(TS_A + 0x2000u, 1, 0);
}

static int handle_open(HANDLE h)
{
    DWORD f = 0;
    return GetHandleInformation(h, &f) != 0;
}

static const ss_image* capture(char* why, size_t n)
{
    uint32_t fc = 0;
    ss_capture_info ci;
    memset(&ci, 0, sizeof ci);
    if (ss_state_prepare(why, n) != SS_OK) return NULL;
    if (ss_state_capture(&ci, why, n, &fc) != SS_OK) return NULL;
    ss_state_seal();
    return ss_image_last();
}

/* check_image on a fresh capture of the world as it stands now: 0, or the
 * refusal with its words in why. */
static int check_now(char* why, size_t n)
{
    const ss_image* img = capture(why, n);
    if (!img) return -100;
    uint32_t fc = 0;
    why[0] = 0;
    const int r = ss_state_check_image(img, why, n, &fc);
    if (r) printf("  refused: %s\n", why);
    return r;
}

int main(void)
{
    char why[256];
    { LARGE_INTEGER q; QueryPerformanceCounter(&q); g_guest_qpc_frozen = q.QuadPart; }   /* as a stop freezes it */
    ss_state_set_arena(NULL, 0);
    ss_state_set_margin(8u << 20);
    TEST("the save-state engine starts");
    CHECK(ss_state_enable());

    build_world();
    const uint64_t now = spu_channels_ss_now(0, 0);
    uint32_t armed = 0;
    const uint32_t dec_a = spu_channels_ss_dec(s_spu_threads[T_RUN].sctx, now, &armed);
    spu_context* run_a = (spu_context*)malloc(sizeof(spu_context));
    spu_context* end_a = (spu_context*)malloc(sizeof(spu_context));
    uint8_t* wls_a = (uint8_t*)malloc(SPU_LS_SIZE);
    spu_group_t grp_a = s_spu_groups[G_SLOT];
    spu_thread_t thr_a[3] = { s_spu_threads[T_RUN], s_spu_threads[T_END], s_spu_threads[T_WRK] };
    if (!run_a || !end_a || !wls_a) return 2;
    memcpy(run_a, s_spu_threads[T_RUN].sctx, sizeof *run_a);
    memcpy(end_a, s_spu_threads[T_END].sctx, sizeof *end_a);
    memcpy(wls_a, s_spu_threads[T_WRK].local_store, SPU_LS_SIZE);

    TEST("state A captures, holds and passes check_image");
    why[0] = 0;
    CHECK(capture(why, sizeof why) != NULL);
    if (why[0]) fprintf(stderr, "  capture: %s\n", why);
    const ss_image* a = ss_image_hold();
    CHECK(a != NULL);
    if (!a) return 1;
    uint32_t fc = 0;
    CHECK(ss_state_check_image(a, why, sizeof why, &fc) == SS_OK);
    if (fc) fprintf(stderr, "  check_image: %s\n", why);

    change_world();

    /* ---- the load: teardown, restore (the coordinator's order) ---- */
    TEST("teardown leaves the boot state and closes every handle");
    ss_state_teardown();
    int empty = 1;
    for (int i = 0; i < MAX_SPU_THREADS; i++) empty &= !s_spu_threads[i].in_use && !s_spu_threads[i].sctx;
    for (int i = 0; i < MAX_SPU_GROUPS; i++) empty &= !s_spu_groups[i].in_use;
    CHECK(empty);
    CHECK(s_spu_next_group_id == 0x1000 && s_spu_next_thread_id == 0x2000 && !s_spu_initialized);
    CHECK(s_spu_seg_bump == 0x0D000000u && s_spu_img_bump == SPU_IMAGE_STAGE_BASE);
    CHECK(!handle_open(g_run_thread_h) && !handle_open(g_run_event_h) && !handle_open(g_end_event_h));
    CHECK(spu_ef_bits_take(OBJ_A + 0x3000u) == 0);

    TEST("A restores");
    unsigned norestore = 0;
    why[0] = 0;
    CHECK(ss_state_restore(a, why, sizeof why, &fc, &norestore) == SS_OK);
    if (why[0]) fprintf(stderr, "  restore: %s\n", why);

    TEST("the fidelity check: capture(restore(A)) == A, section by section");
    const ss_image* b = capture(why, sizeof why);
    CHECK(b != NULL);
    ss_verify_result v;
    memset(&v, 0, sizeof v);
    if (b) ss_state_verify(a, ss_image_captured(), &v);
    CHECK(v.compared >= 3 && v.differ == 0);
    printf("  fidelity check: %u section(s) compared, %u differ\n", v.compared, v.differ);
    for (unsigned i = 0; i < v.n; i++)
        if (v.sec[i].diffs) {
            char f4[5];
            fprintf(stderr, "  verify %s: %u difference(s), first: %s\n", ss_fourcc_str(v.sec[i].fourcc, f4),
                    v.sec[i].diffs, v.sec[i].first);
        }

    TEST("SPUG: the statics, the group and the threads at their slots");
    CHECK(s_spu_next_group_id == G_ID + 1 && s_spu_next_thread_id == 0x2008 && s_spu_initialized == 1);
    CHECK(s_spu_seg_bump == 0x0D000180u && s_spu_img_bump == SPU_IMAGE_STAGE_BASE + 0x400u);
    CHECK(s_spu_groups[G_SLOT].in_use && !memcmp(&s_spu_groups[G_SLOT], &grp_a, sizeof grp_a));
    CHECK(!s_spu_groups[5].in_use && !s_spu_threads[9].in_use);
    const uint32_t slots[3] = { T_RUN, T_END, T_WRK };
    for (int k = 0; k < 3; k++) {
        const spu_thread_t* t = &s_spu_threads[slots[k]];
        const spu_thread_t* o = &thr_a[k];
        CHECK(t->in_use && t->tid == o->tid && t->group_id == o->group_id && t->index == o->index);
        CHECK(t->exit_status == o->exit_status && t->entry_point == o->entry_point && t->running == o->running);
        CHECK(!memcmp(t->args, o->args, sizeof t->args) && t->img_ea == o->img_ea && t->spu_cfg == o->spu_cfg);
        CHECK(t->pending_inmbox == o->pending_inmbox && t->connected_queue == o->connected_queue);
        CHECK(t->evt_bind_n == o->evt_bind_n && !memcmp(t->evt_bind, o->evt_bind, sizeof t->evt_bind));
        CHECK(t->q_bind_n == o->q_bind_n && !memcmp(t->q_bind, o->q_bind, sizeof t->q_bind));
        CHECK(!t->host_thread && !t->finish_event && !t->live_ctx);   /* RECREATE's */
    }
    CHECK(s_spu_threads[T_WRK].fb_handler == spu_registry_fallback);
    CHECK(s_spu_threads[T_WRK].fb_user == (void*)(uintptr_t)WRK_FP);
    CHECK(!s_spu_threads[T_WRK].sctx && s_spu_threads[T_WRK].local_store &&
          !memcmp(s_spu_threads[T_WRK].local_store, wls_a, SPU_LS_SIZE));
    CHECK(!s_spu_threads[T_RUN].fb_handler && !s_spu_threads[T_RUN].local_store);
    CHECK(lv2_spu_bound_queue(s_spu_threads[T_RUN].sctx, 0x10) == 8);   /* follows the new context */

    TEST("SPUC: the running context, copied where it is guest state");
    const spu_context* c = s_spu_threads[T_RUN].sctx;
    CHECK(c != NULL);
    if (!c) return 1;
    CHECK(!memcmp(c->gpr, run_a->gpr, sizeof c->gpr) && !memcmp(c->ls_store, run_a->ls_store, SPU_LS_SIZE));
    CHECK(c->pc == 0x1178 && c->status == SPU_STATUS_WAITING_CHANNEL && c->image_id == run_a->image_id);
    CHECK(c->spu_id == TID_RUN && c->spu_group_id == G_ID);
    CHECK(c->ch_in_mbox.count == 2 && c->ch_in_mbox.head == 0 && c->ch_in_mbox.value == 0xAAAA0001u &&
          !memcmp(c->ch_in_mbox.q, run_a->ch_in_mbox.q, sizeof c->ch_in_mbox.q));
    CHECK(c->ch_out_mbox.value == 0x55 && c->rcv_evt_n == 3 && c->rcv_evt_i == 1 && c->rcv_evt[1] == 0x77);
    CHECK(c->mfc_tag_mask == 0x9 && c->mfc_tag_status == 0x1 && c->mfc_lsa == 0x2000 && c->mfc_size == 0x80);
    CHECK(c->resv_valid == 1 && c->resv_ea == LINE && !memcmp(c->resv_line, run_a->resv_line, 128));
    CHECK(c->event_mask == SPU_EVENT_LR && c->event_status == 0 && c->atomic_stat == 2);
    CHECK(c->resident_ovl == 7 && !memcmp(c->resident_code, run_a->resident_code, sizeof c->resident_code));
    CHECK(c->steps == 12345 && c->module_img_a00 == 3 && c->int_enable == 1 && c->pic_bias == 0x100);
    CHECK(c->list_stall_mask == (1u << 3) && c->list_stall_elem_lsa[3] == 0x2000 &&
          c->list_stall_remaining[3] == 4 && c->list_stall_ea_base[3] == 0x100000000ull &&
          c->list_stall_cmd[3] == MFC_GETL_CMD);
    CHECK(c->irq_resume_pc == 0x880 && !memcmp(c->irq_gpr, run_a->irq_gpr, sizeof c->irq_gpr));

    TEST("SPUC: ...and rebuilt where it is the host's");
    CHECK(c->ls == c->ls_store);
    CHECK(c->host_depth == 0 && c->drain_ret_pc == 0 && c->dbg_getllar == 0);
    CHECK(c->ib_dep == 0 && c->ib_ret == 0 && c->ibc_ggen == 0 && c->res_gen == 0 && c->ibc[3].fn == NULL);
    CHECK(c->irq_frame == NULL && c->ch_wait_cv == NULL && c->ch_wait_lock == NULL && c->ch_in_mbox.lock == 0);
    CHECK(spu_channels_ss_dec(c, now, &armed) == dec_a && armed == 1);   /* what A's read returned */
    CHECK(spu_channels_ss_dec(c, now + 1000000u, &armed) == dec_a - 79800u);   /* and counting at 79.8 MHz */
    uint32_t tags = 0, queued = 0;
    CHECK(spu_channels_ss_mfc(c, &tags, &queued) >= 0 && tags == 0xFFFFFFF7u && queued == 0);
    CHECK(!spu_coh_is_registered(c));        /* its next GETLLAR registers it */

    TEST("SPUC: the ended context");
    const spu_context* e = s_spu_threads[T_END].sctx;
    CHECK(e != NULL);
    if (!e) return 1;
    CHECK(e->pc == 0x2F0 && e->stop_code == 0x102 && !memcmp(e->ls_store, end_a->ls_store, SPU_LS_SIZE));
    CHECK(spu_channels_ss_dec(e, now + 5000000u, &armed) == 0x777 && armed == 0 && e->dec_base_ns == 0);
    CHECK(spu_channels_ss_mfc(e, &tags, &queued) == -1 && tags == 0xFFFFFFFFu);

    TEST("SPUH: the HLE tables, the parked list empty");
    CHECK(spu_ef_bits_take(OBJ_A) == 0x5);
    CHECK(spu_ef_bits_take(OBJ_A + 0x3000u) == 0);
    CHECK(spu_taskset_consume_wake(TS_B) == 1);
    CHECK(spu_taskset_signal_parked_obj(TS_A, 0) == 0 && spu_taskset_signal_parked_obj(TS_A + 0x2000u, 0) == 0);

    TEST("RECREATE: the resumed context's reservation dropped, Lr raised");
    spu_channels_ss_resume(s_spu_threads[T_RUN].sctx);
    CHECK(c->resv_valid == 0 && (c->event_status & SPU_EVENT_LR));

    /* ---- what check_image refuses, before a load stops anything ---- */
    TEST("check_image: the world as restored passes");
    s_spu_threads[T_RUN].sctx->resv_valid = 1;
    CHECK(check_now(why, sizeof why) == SS_OK);

    TEST("check_image: a running thread with no context (a fallback run) is refused");
    s_spu_threads[T_WRK].running = 1;
    CHECK(check_now(why, sizeof why) != SS_OK && strstr(why, "SPUG") && strstr(why, "not resumable"));
    s_spu_threads[T_WRK].running = 0;

    TEST("check_image: a context on a guest local-store window is refused");
    s_spu_threads[T_END].sctx->ls = g_guest;
    CHECK(check_now(why, sizeof why) != SS_OK && strstr(why, "SPUC") && strstr(why, "ls_saved"));
    s_spu_threads[T_END].sctx->ls = s_spu_threads[T_END].sctx->ls_store;

    TEST("check_image: a PPU fallback this build does not have is refused");
    s_spu_threads[T_WRK].fb_handler = fake_fallback;
    CHECK(check_now(why, sizeof why) != SS_OK && strstr(why, "no PPU fallback"));
    spu_register_ppu_fallback(0x4444, fake_fallback, NULL);
    CHECK(check_now(why, sizeof why) == SS_OK);

    TEST("check_image: an image from other SPU image tables is refused");
    {   const ss_image* img = capture(why, sizeof why);
        CHECK(img != NULL);
        spu_begin_image(63);
        spu_register_function(0x3000, fake_entry);   /* the registry moves under the image */
        CHECK(img && ss_state_check_image(img, why, sizeof why, &fc) != SS_OK && strstr(why, "image_table"));
        printf("  refused: %s\n", why); }

    printf("SPU save-state load (SPUG, SPUC, SPUH): %d passed, %d failed\n", g_pass, g_fail);
    return g_fail ? 1 : 0;
}

/* ---------------------------------------------------------------------------
 * The runtime beyond the SPU, lv2 SPU and save-state engine layers, stubbed:
 * the other syscall families, the PPU's helpers, the save-state coordinator's
 * SPU side (no stop, no gate, no recreate here), WAIT_EVENTS, and the
 * title-specific SPURS hooks. None of them is on the paths this test drives.
 * -----------------------------------------------------------------------*/
void sys_ppu_thread_init(lv2_syscall_table* t) { (void)t; }
void sys_mutex_init(lv2_syscall_table* t)      { (void)t; }
void sys_cond_init(lv2_syscall_table* t)       { (void)t; }
void sys_semaphore_init(lv2_syscall_table* t)  { (void)t; }
void sys_rwlock_init(lv2_syscall_table* t)     { (void)t; }
void sys_event_init(lv2_syscall_table* t)      { (void)t; }
void sys_timer_init(lv2_syscall_table* t)      { (void)t; }
void sys_memory_init(lv2_syscall_table* t)     { (void)t; }
void sys_vm_init(lv2_syscall_table* t)         { (void)t; }
void sys_fs_init(lv2_syscall_table* t)         { (void)t; }
void sys_raw_spu_init(lv2_syscall_table* t)    { (void)t; }
void sys_rsx_init(lv2_syscall_table* t)        { (void)t; }
int sys_event_queue_push_by_id(uint32_t q, uint64_t d0, uint64_t d1, uint64_t d2, uint64_t d3)
{ (void)q; (void)d0; (void)d1; (void)d2; (void)d3; return 0; }
int sys_event_queue_receive_for_spu(uint32_t q, int b, void* o) { (void)q; (void)b; (void)o; return 0; }
int64_t sys_event_flag_set(ppu_context* ctx)   { (void)ctx; return 0; }
/* The lifter's PPU function table, which the image-import diagnostic's
 * backtrace reads (never on these paths). Its element type is a struct that
 * diagnostic declares in its own block, which no definition here can name,
 * so the table is bound at link time instead. */
const uint64_t ss_test_function_table[3] = { 0, 0, 0 };
#pragma comment(linker, "/alternatename:function_table=ss_test_function_table")
const uint64_t function_table_count = 0;
void sys_fs_translate_path(const char* ps3_path, char* host, int size)
{ (void)ps3_path; if (host && size > 0) host[0] = 0; }
void sys_process_exit(int32_t status)          { exit((int)status); }
int32_t sys_process_getpid(void)               { return 1; }

void ppu_dump_guest_stack(ppu_context* c, const char* tag) { (void)c; (void)tag; }
void ppu_guard_page(uint32_t ea)               { (void)ea; }
void ppu_guest_caller(char* out, size_t n)     { if (out && n) out[0] = 0; }
void ppu_guest_callstack(const char* tag)      { (void)tag; }
void ppu_log_host_chain(const char* tag)       { (void)tag; }
void ps3_hle_register_ctx(uint32_t nid, const char* name, void (*fn)(ppu_context*))
{ (void)nid; (void)name; (void)fn; }
void ppu_resv_break_store(uint64_t ea)         { (void)ea; }
void ps3_ww_report_inline(uint32_t a, uint64_t v, int w) { (void)a; (void)v; (void)w; }
unsigned long long ps3_ms_now(void)            { return 0; }
uint64_t ps3_guest_dilate_ns(uint64_t a, uint64_t b) { return b - a; }   /* GUEST_TIME_SCALE 1 */
uint32_t g_ww_lo = 0xFFFFFFFFu, g_ww_hi = 0;
int      g_resv_store_active = 0;
uint32_t g_barrier_sync_watch = 0;

volatile long g_ss_spu_req = 0;
void ss_spu_park_point(const void* ctx, int where) { (void)ctx; (void)where; }
void ss_spu_thread_begin(const void* ctx, uint32_t tid, uint32_t group, int kind, const ss_spu_ops* ops)
{ (void)ctx; (void)tid; (void)group; (void)kind; (void)ops; }
void ss_spu_thread_end(void)                   { }
void ss_spu_set_root(void* jmpbuf)             { (void)jmpbuf; }
void ss_load_gate_wait(void)                   { }
void ss_set_spu_recreate(ss_spu_recreate_fn fn) { (void)fn; }
void ss_set_load_session_check(ss_load_session_fn fn) { (void)fn; }
void ss_transition_begin(int what)             { (void)what; }
void ss_transition_end(int what)               { (void)what; }
unsigned long ss_wait_handle_ex(struct ppu_context* ctx, void* handle, unsigned long ms, int kind, uint32_t obj,
                                const ss_wait_rec* rec)
{ (void)ctx; (void)kind; (void)obj; (void)rec; return WaitForSingleObject((HANDLE)handle, ms); }
volatile uint32_t g_wev_any = 0;
void wev_poke(uint32_t src, uint32_t ea, uint32_t size) { (void)src; (void)ea; (void)size; }

void (*g_spurs_kernel_hook)(uint32_t) = 0;
uint32_t g_ydkj_spurs_ctx_ea = 0;
uint32_t g_ydkj_real_spurs_ea = 0;
uint32_t g_ydkj_real_taskset_ea = 0;
uint32_t g_ydkj_real_taskid = 0;
void spurs_ef_set_from_spu(uint32_t ea, uint16_t bits) { (void)ea; (void)bits; }
void ydkj_wake_all_event_flags(void)           { }
void spurs_pm_build_context(spu_context* c, uint32_t a, uint32_t b, uint32_t d)
{ (void)c; (void)a; (void)b; (void)d; }
uint32_t g_spu_image_src_ea, g_spu_image_ls_start, g_spu_image_span;
uint32_t ps3_spu_image_source_ea(uint32_t ea)  { return ea; }
uint32_t spurs_port_queue(uint32_t port)       { (void)port; return 0; }
void spu_raw_note_image(uint32_t ea, uint32_t src) { (void)ea; (void)src; }
int32_t spu_registry_fallback(uint32_t tid, uint32_t args, uint32_t size, void* user)
{ (void)tid; (void)args; (void)size; (void)user; return -1; }
