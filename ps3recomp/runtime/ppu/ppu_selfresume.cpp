/*
 * ps3recomp - save states, P0: per-thread self-resume, the PPU half.
 *
 * runtime/savestate/ss_core.c runs the protocol (SS_SELFRESUME; see the P0
 * section of ss_core.h): requests, eligibility at the S1/S2 entries, the
 * longjmp to the thread root, the restore, the counters. This file is what it
 * asks of the PPU side, through ss_sr_ops:
 *
 *   check  may this thread, parked at the entry of an HLE call / syscall, be
 *          resumed from its guest stack? Walks its chain with
 *          ppu_resume_walk_census (runtime/ppu/ppu_resume.cpp): every frame
 *          must have a continuation and agree with the stack (call at ra-4,
 *          frame shape, saved LR, r1 range), and the chain must reach the
 *          thread root's return address with the root's r1. Logs, once each,
 *          the return addresses that have no continuation (for
 *          config/ss_cont_list.txt) and the chains that HAVE continuations
 *          but fail a check (REFUSED -- a finding, never expected).
 *   run    at the root: re-issue the parked call and run continuations to the
 *          root (ppu_resume_run): the hardware's blr, done in software.
 *   run_wait  (M4c) the same for a thread a save-state load resumes from a
 *          park INSIDE a blocking wait: the wait kind's resumer or a re-issue
 *          (PPU_PARK_WAIT), then the continuations.
 *   walk   the strict walk a census / a save runs (no side effects).
 *
 * Registered at static init; the scaffold does not otherwise depend on it.
 * check / run run only under SS_SELFRESUME; walk at a census or a save;
 * run / run_wait at a load (ss_root_load_run).
 *
 * runtime/savestate/tests/test_ss_selfresume.cpp #includes this file after
 * defining PPU_RESUME_HAVE_CONTEXT and its own ppu_context.
 */
#ifndef PPU_RESUME_HAVE_CONTEXT
#  include "ppu_tls.h"      /* PPU_THREAD_LOCAL */
#  include "ppu_recomp.h"   /* ppu_context (the generated header) */
#endif
#include "ppu_resume.h"
#include "../savestate/ss_core.h"

#include <mutex>
#include <stdio.h>
#include <string.h>

extern "C" PPU_THREAD_LOCAL void (*g_trampoline_fn)(void*);
extern "C" PPU_THREAD_LOCAL ppu_context* g_active_ctx;

namespace {

/* Return addresses already reported as missing (open addressing, 0 = empty).
 * Inserts under the mutex; lookups lock-free (aligned 32-bit slots). */
enum { SR_SEEN_N = 8192, SR_REFUSED_N = 64 };
uint32_t   s_seen[SR_SEEN_N];
int        s_nseen;
std::mutex s_mx;
uint64_t   s_refused_key[SR_REFUSED_N];
int        s_nrefused;
PPU_THREAD_LOCAL unsigned t_fast;

unsigned seen_slot(uint32_t ra) { return (ra * 2654435761u) % SR_SEEN_N; }

bool seen_has(uint32_t ra)
{
    if (!ra) return false;
    for (unsigned i = seen_slot(ra), n = 0; n < SR_SEEN_N; n++, i = (i + 1) % SR_SEEN_N) {
        const uint32_t v = ((volatile uint32_t*)s_seen)[i];
        if (v == ra) return true;
        if (!v) return false;
    }
    return false;
}

/* Insert; true if it was new (the caller logs it). */
bool seen_add(uint32_t ra)
{
    if (!ra) return false;
    std::lock_guard<std::mutex> lk(s_mx);
    if (s_nseen >= SR_SEEN_N * 3 / 4) return false;
    for (unsigned i = seen_slot(ra), n = 0; n < SR_SEEN_N; n++, i = (i + 1) % SR_SEEN_N) {
        if (s_seen[i] == ra) return false;
        if (!s_seen[i]) {
            ((volatile uint32_t*)s_seen)[i] = ra;
            s_nseen++;
            return true;
        }
    }
    return false;
}

void report_missing(const ppu_context* ctx, const ppu_resume_chain* ch)
{
    char nm[64];
    for (int i = 0; i < ch->n; i++) {
        if (ch->f[i].e || !seen_add(ch->f[i].ra)) continue;
        /* Pastes into the --cont-list as is: its parser keeps the 0x address
         * and skips the other tokens (tools/ss_selfresume.py collects them). */
        fprintf(stderr, "[ss-resume] missing 0x%08X (%s) tid=%llu depth=%d\n", ch->f[i].ra,
                ppu_resume_name(ch->f[i].ra, nm, sizeof nm), (unsigned long long)ctx->thread_id, i);
    }
}

void report_unmodelled(const ppu_context* ctx, const ppu_resume_chain* ch)
{
    if (!seen_add(ch->err_ra)) return;
    char nm[64];
    fprintf(stderr, "[ss-resume] unmodelled 0x%08X (%s) tid=%llu: %s (%s) -- not resumable from"
                    " here; nothing to list\n", ch->err_ra, ppu_resume_name(ch->err_ra, nm, sizeof nm),
            (unsigned long long)ctx->thread_id, ppu_resume_strerror(ch->err), ch->why);
}

void report_refused(const ppu_context* ctx, int at, uint32_t num, const ppu_resume_chain* ch)
{
    const uint64_t key = ((uint64_t)(uint32_t)ch->err << 32) | ch->err_ra;
    {
        std::lock_guard<std::mutex> lk(s_mx);
        for (int i = 0; i < s_nrefused; i++) if (s_refused_key[i] == key) return;
        if (s_nrefused >= SR_REFUSED_N) return;
        s_refused_key[s_nrefused++] = key;
    }
    static thread_local char line[1400];
    ppu_resume_format_chain(ch, line, sizeof line);
    fprintf(stderr, "[ss-resume] REFUSED tid=%llu %s 0x%X:%s\n", (unsigned long long)ctx->thread_id,
            at == SS_AT_SC ? "sc" : "hle", num, line);
}

/* A PARTIAL exit model (the lifter could not follow every path from that
 * return address, and modelled the frame from the paths it could) is fine for
 * the census probe, but a resume would TRUST it: if the run takes one of the
 * unfollowed paths and leaves the frame another way, the dispatcher reads a
 * return address the walk never checked -- an abort mid-resume, or a wrong
 * continuation. Not resumable from here; reported once like an unmodelled one. */
void report_partial(const ppu_context* ctx, const ppu_resume_chain* ch)
{
    for (int i = 0; i < ch->n; i++) {
        const ppu_cont_entry* e = ch->f[i].e;
        if (!e || !(e->exit_flags & PPU_CONT_F_PARTIAL) || !seen_add(ch->f[i].ra)) continue;
        char nm[64];
        fprintf(stderr, "[ss-resume] unmodelled 0x%08X (%s) tid=%llu: partial exit model (some paths"
                        " from this return address were not followed by the lifter) -- not resumable"
                        " through it\n", ch->f[i].ra, ppu_resume_name(ch->f[i].ra, nm, sizeof nm),
                (unsigned long long)ctx->thread_id);
    }
}

/* The last not-covered verdict on this thread, by the call's own return
 * address: while a thread stays requested every S1/S2 entry it makes asks
 * again, and a chain whose FIRST return address is covered but a deeper one
 * is not would be walked in full at each of them (thousands a second on the
 * main thread). The same first return address is taken to lead to the same
 * verdict for the next 63 asks; then it is walked again. */
PPU_THREAD_LOCAL uint32_t t_nc_ra;
PPU_THREAD_LOCAL unsigned t_nc_skip;

int sr_check(const ppu_context* ctx, int at, uint32_t num, const ss_sr_root* root, int* frames)
{
    const int kind = at == SS_AT_SC ? PPU_PARK_SC : PPU_PARK_HLE;
    const uint32_t ra = ppu_resume_first_ra(ctx, kind);
    if (kind == PPU_PARK_SC && !ra) return SS_SR_NO_RA;
    /* Fast path: the call's own return address is known to have no
     * continuation. Walk anyway every 64th time, so the missing return
     * addresses further up the chains through it get reported too. */
    if (ra != root->root_lr && seen_has(ra) && (++t_fast & 63) != 0) return SS_SR_NOT_COVERED;
    if (ra && ra == t_nc_ra && t_nc_skip) { t_nc_skip--; return SS_SR_NOT_COVERED; }
    ppu_resume_park park;
    memset(&park, 0, sizeof park);
    park.kind = kind;
    park.nid = num;
    park.root_lr = root->root_lr;
    park.stack_lo = root->stack_lo;
    park.stack_hi = root->stack_hi;
    park.root_sp = root->root_sp;
    static thread_local ppu_resume_chain ch;
    const int err = ppu_resume_walk_census(ctx, &park, &ch);
    int verdict;
    if (ch.missing) {                 /* (an error after a missing frame may be the ABI step's) */
        report_missing(ctx, &ch);
        verdict = SS_SR_NOT_COVERED;
    } else if (err == PPU_RESUME_ERR_NO_RA) {
        return SS_SR_NO_RA;
    } else if (err == PPU_RESUME_ERR_EXIT_UNKNOWN || err == PPU_RESUME_ERR_DEPTH) {
        /* Not a disagreement with the stack: the lifter could not model this
         * continuation's exit (or the chain is deeper than a walk goes). */
        report_unmodelled(ctx, &ch);
        verdict = SS_SR_NOT_COVERED;
    } else if (err) {
        report_refused(ctx, at, num, &ch);
        return SS_SR_REFUSED_BASE + err;
    } else if (ch.partial) {
        report_partial(ctx, &ch);
        verdict = SS_SR_NOT_COVERED;
    } else {
        t_nc_ra = 0;
        *frames = ch.n;
        return SS_SR_OK;
    }
    t_nc_ra = ra;
    t_nc_skip = 63;
    return verdict;
}

uint32_t sr_run(ppu_context* ctx, int at, uint32_t num, const ss_sr_root* root)
{
    g_active_ctx = ctx;               /* what ps3_indirect_call and the diagnostics read */
    g_trampoline_fn = 0;
    ppu_resume_park park;
    memset(&park, 0, sizeof park);
    park.kind = at == SS_AT_SC ? PPU_PARK_SC : PPU_PARK_HLE;
    park.nid = num;
    park.root_lr = root->root_lr;
    park.root_sp = root->root_sp;
    return ppu_resume_run(ctx, &park);
}

/* A load's resume of a thread parked INSIDE a wait (an S3 park, M4c): the
 * wait kind's resumer -- the rest of the call, registered by the wait's
 * owner in ss_core's table -- or, for a kind that re-issues, the call again
 * from its entry; then the continuations, from sc_ra for a syscall's wait
 * and lr for an HLE call's. */
struct WaitResume { ss_wait_resume_fn fn; uint32_t obj; ss_wait_rec rec; };
void wait_resume_thunk(ppu_context* ctx, const ppu_resume_park* park)
{
    const WaitResume* w = (const WaitResume*)park->user;
    w->fn(ctx, w->obj, &w->rec);
}

uint32_t sr_run_wait(ppu_context* ctx, int kind, uint32_t obj, const ss_wait_rec* rec, const ss_sr_root* root)
{
    g_active_ctx = ctx;
    g_trampoline_fn = 0;
    ppu_resume_park park;
    memset(&park, 0, sizeof park);
    park.kind = PPU_PARK_WAIT;
    park.wait_sc = ss_wait_is_syscall(kind);
    park.root_lr = root->root_lr;
    park.root_sp = root->root_sp;
    WaitResume w;
    memset(&w, 0, sizeof w);
    if (rec) w.rec = *rec;
    w.obj = obj;
    w.fn = ss_wait_resumer(kind);
    park.nid = w.rec.nid_or_sc;
    /* a syscall wait re-issues with r11 as it parked (the payload's copy) */
    if (park.wait_sc && w.rec.nid_or_sc) ctx->gpr[11] = w.rec.nid_or_sc;
    if (w.fn) {
        park.resume = wait_resume_thunk;
        park.user = &w;
    } else if (!ss_wait_resumable(kind)) {
        fprintf(stderr, "[ss-resume] FATAL: tid=%llu parked in a %s wait, and nothing in this build resumes"
                        " that kind\n", (unsigned long long)ctx->thread_id, ss_wait_name(kind));
        fflush(stderr);
        abort();
    }
    return ppu_resume_run(ctx, &park);
}

uint32_t sr_count(void) { return ppu_cont_count(); }
const char* sr_strerror(int err) { return ppu_resume_strerror(err); }

/* The census's strict walk (ss_sr_ops.walk): sr_check's verdict for a thread
 * parked anywhere -- at an S1/S2 entry or inside a blocking wait, whose first
 * return address is sc_ra (a syscall) or lr (an HLE call) all the same -- with
 * no side effects: nothing logged, no memo, no seen-set. Every return address
 * of the chain with no continuation is collected (the census walk steps over
 * such a frame by the ABI back chain and checks the frames above it). Runs on
 * the coordinator with the thread parked, so its stack holds still. */
void sr_walk(const ppu_context* ctx, int at, const ss_sr_root* root, ss_sr_walk_out* o)
{
    memset(o, 0, sizeof *o);
    ppu_resume_park park;
    memset(&park, 0, sizeof park);
    park.kind = at == SS_AT_SC ? PPU_PARK_SC : PPU_PARK_HLE;
    if (root) {
        park.root_lr = root->root_lr;
        park.root_sp = root->root_sp;
        park.stack_lo = root->stack_lo;
        park.stack_hi = root->stack_hi;
    }
    static thread_local ppu_resume_chain ch;
    const int err = ppu_resume_walk_census(ctx, &park, &ch);
    o->frames = ch.n;
    for (int i = 0; i < ch.n; i++) {
        if (ch.f[i].e) continue;
        if (!o->err_ra) o->err_ra = ch.f[i].ra;
        if (o->nmiss < SS_SRW_MAXMISS) o->miss[o->nmiss] = ch.f[i].ra;
        o->nmiss++;
    }
    if (o->nmiss > SS_SRW_MAXMISS) o->nmiss = SS_SRW_MAXMISS;
    if (ch.missing) {
        o->verdict = SS_SR_NOT_COVERED;
        o->why = SS_SRW_MISSING;
    } else if (err == PPU_RESUME_ERR_NO_RA) {
        o->verdict = SS_SR_NO_RA;
    } else if (err == PPU_RESUME_ERR_EXIT_UNKNOWN || err == PPU_RESUME_ERR_DEPTH) {
        o->verdict = SS_SR_NOT_COVERED;
        o->why = SS_SRW_UNMODELLED;
        o->err_ra = ch.err_ra;
    } else if (err) {
        o->verdict = SS_SR_REFUSED_BASE + err;
        o->err_ra = ch.err_ra;
    } else if (ch.partial) {
        o->verdict = SS_SR_NOT_COVERED;
        o->why = SS_SRW_PARTIAL;
        for (int i = 0; i < ch.n; i++)
            if (ch.f[i].e && (ch.f[i].e->exit_flags & PPU_CONT_F_PARTIAL)) { o->err_ra = ch.f[i].ra; break; }
    } else {
        o->verdict = SS_SR_OK;
        o->root = ch.root;
    }
}

/* ss_sr_ops.cont_lookup (M5): a load's check that every return address of
 * the image's chains has a continuation here (sys_ppu_thread.c). */
int sr_cont_lookup(uint32_t ra, int* noreturn)
{
    const ppu_cont_entry* e = ppu_cont_lookup(ra);
    if (noreturn) *noreturn = e && e->exit_kind == PPU_CONT_EXIT_NORETURN;
    return e != nullptr;
}

int sr_install(void)
{
    static const ss_sr_ops ops = { sr_check, sr_run, sr_count, sr_strerror, sr_walk, sr_run_wait, sr_cont_lookup };
    ss_set_sr_ops(&ops);
    return 1;
}
const int s_sr_installed = sr_install();

}  /* namespace */
