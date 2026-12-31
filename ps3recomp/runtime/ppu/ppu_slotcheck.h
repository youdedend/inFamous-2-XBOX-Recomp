/*
 * ps3recomp - runtime half of the PPU lifter's --slotcheck diagnostic.
 *
 * A save-state resume (re-entering a parked thread's frames from guest memory)
 * reloads the saved LR, the callee-saved registers and the back chain from the
 * guest stack. The lifter stopped trusting those slots once -- the _cs_ host
 * copies in tools/ppu_lifter.py exist because a frame-drift bug overwrote them
 * in an earlier title -- so before any resume code is built on them, a
 * --slotcheck lift measures whether they hold up in the title at hand: after
 * every call a checked function makes returns, ppu_slotcheck() re-reads the
 * slots and compares them with what the host still holds. This file counts and
 * reports the mismatches; it costs nothing in a normal lift (no checks are
 * emitted, so nothing here is ever called).
 *
 * Descriptor (static, one per checked lifted function; tools/ppu_lifter.py
 * _slotcheck_decls):
 *     d[0] = guest entry address, d[1] = n slots,
 *     d[2 + 2i] = kind << 8 | reg, d[3 + 2i] = (int32_t) offset from the entry r1
 * Values (on the host stack of that function, filled at its entry):
 *     v[0] = entry r1, v[1 + i] = the value slot i must hold
 * Kinds:
 *     LR   the slot the prologue saved LR to (entry_sp+0x10 for a normal frame)
 *                                         vs ctx->lr at entry
 *     CS   callee-save slot of rN             vs the _cs_N copy
 *     BC   back chain at the frame (64-bit)   vs the entry r1
 *     BC32 same, for a 32-bit stwu frame
 *     FBC  a frameless fragment's back-chain word at entry_sp   vs its value at fragment entry
 *     FLR  that fragment's owner LR slot (FBC value + 0x10)     vs its value at fragment entry
 *     SP   (not a slot) r1 after the call     vs entry_sp + the call's sp_delta
 *
 * Environment, read at the first check:
 *     SLOTCHECK=0              disarm (an instrumented build then only pays the calls)
 *     SLOTCHECK_LOG=<path>     where reports go (default: stderr), truncated at start
 *     SLOTCHECK_DETAILS=<n>    detailed mismatch reports in total (default 64)
 *     SLOTCHECK_PER_KEY=<n>    detailed reports per function+slot (default 1)
 *     SLOTCHECK_EVERY=<sec>    summary interval (default 60; 0 = only at exit)
 *     SLOTCHECK_TOP=<n>        function+slot rows per summary (default 40)
 *     SLOTCHECK_STACK=<n>      guest frames walked in a detailed report (default 12)
 *     SLOTCHECK_FUNCS=<path>   rewritten at each summary: every checked function
 *                              that ran, with its check count
 *
 * Every line starts with "[slotcheck]". The verdict is the summary's
 * "mismatches=N"; a nonzero N names the function and slot in the rows below.
 *
 * The includer (runtime/ppu/ppu_loader.cpp; runtime/ppu/tests/test_slotcheck.cpp)
 * defines, before including this file:
 *     static int ppu_sc_guest_read(uint32_t ea, unsigned width, uint64_t* out);
 * which reads 4 or 8 big-endian guest bytes WITHOUT side effects (no hot-read
 * counters, no watchpoints) and returns 0 for an address it will not touch.
 * It also needs ppu_context (gpr[1], thread_id), PPU_THREAD_LOCAL,
 * GetTickCount64 and SRWLOCK (win32_compat.h off Windows).
 */
#ifndef PS3RECOMP_PPU_SLOTCHECK_H
#define PS3RECOMP_PPU_SLOTCHECK_H

#include <atomic>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

enum {
    PPU_SC_LR = 1, PPU_SC_CS = 2, PPU_SC_BC = 3, PPU_SC_BC32 = 4,
    PPU_SC_FBC = 5, PPU_SC_FLR = 6, PPU_SC_SP = 7
};
#ifndef PPU_SC_NOSP
#define PPU_SC_NOSP 0x7FFFFFFF
#endif
/* An FBC/FLR value ppu_slotcheck_enter could not read: that slot is skipped. */
#define PPU_SC_SKIP 0xFFFFFFFFFFFFFFFFull
#define PPU_SC_KEYS  4096          /* distinct function+slot keys tracked */
#define PPU_SC_FUNCS 65536         /* distinct checked functions tracked (power of 2) */

static const char* ppu_sc_kind_name(unsigned k)
{
    switch (k) {
    case PPU_SC_LR: return "LR";   case PPU_SC_CS: return "CS";
    case PPU_SC_BC: return "BC";   case PPU_SC_BC32: return "BC32";
    case PPU_SC_FBC: return "FBC"; case PPU_SC_FLR: return "FLR";
    case PPU_SC_SP: return "SP";   default: return "?";
    }
}

struct ppu_sc_key {
    uint64_t key, count, want, got;
    uint32_t func, ra_first, ra_last, tid, details;
    int32_t  off;
    uint8_t  kind, reg, readable;
};

static ppu_sc_key        s_sc_keys[PPU_SC_KEYS];
static uint32_t          s_sc_nkeys, s_sc_key_overflow, s_sc_details;
static SRWLOCK           s_sc_lock = SRWLOCK_INIT;
static FILE*             s_sc_out;
static std::atomic<int>  s_sc_state{0};          /* 0 new, 1 starting, 2 armed, 3 off */
static std::atomic<uint64_t> s_sc_checks{0}, s_sc_mismatches{0}, s_sc_next_ms{0};
static std::atomic<uint32_t> s_sc_func[PPU_SC_FUNCS];
static uint32_t          s_sc_func_hits[PPU_SC_FUNCS];   /* racy counts: diagnostics */
static std::atomic<uint32_t> s_sc_nfuncs{0};
static uint64_t          s_sc_t0_ms;
static uint32_t          s_sc_details_max = 64, s_sc_per_key = 1, s_sc_every_s = 60,
                         s_sc_top = 40, s_sc_stack = 12;
static char              s_sc_funcs_path[512];
static PPU_THREAD_LOCAL uint32_t t_sc_batch;     /* checks not yet added to s_sc_checks */
static PPU_THREAD_LOCAL uint32_t t_sc_last_func, t_sc_last_slot;

static uint32_t ppu_sc_env_u32(const char* name, uint32_t dflt)
{
    const char* e = getenv(name);
    return (e && *e) ? (uint32_t)strtoul(e, 0, 0) : dflt;
}

static void ppu_sc_summary(const char* why);
static void ppu_sc_atexit(void) { ppu_sc_summary("exit"); }

/* Arm on first use. Returns 1 when checks are on. */
static int ppu_sc_ready(void)
{
    int st = s_sc_state.load(std::memory_order_acquire);
    if (__builtin_expect(st >= 2, 1)) return st == 2;
    int expect = 0;
    if (s_sc_state.compare_exchange_strong(expect, 1)) {
        const char* on = getenv("SLOTCHECK");
        const int armed = !(on && on[0] == '0' && on[1] == 0);
        s_sc_details_max = ppu_sc_env_u32("SLOTCHECK_DETAILS", 64);
        s_sc_per_key     = ppu_sc_env_u32("SLOTCHECK_PER_KEY", 1);
        s_sc_every_s     = ppu_sc_env_u32("SLOTCHECK_EVERY", 60);
        s_sc_top         = ppu_sc_env_u32("SLOTCHECK_TOP", 40);
        s_sc_stack       = ppu_sc_env_u32("SLOTCHECK_STACK", 12);
        const char* fp = getenv("SLOTCHECK_FUNCS");
        snprintf(s_sc_funcs_path, sizeof s_sc_funcs_path, "%s", fp ? fp : "");
        const char* lp = getenv("SLOTCHECK_LOG");
        s_sc_out = (lp && *lp) ? fopen(lp, "w") : NULL;
        if (!s_sc_out) s_sc_out = stderr;
        s_sc_t0_ms = GetTickCount64();
        s_sc_next_ms.store(s_sc_every_s ? s_sc_t0_ms + 1000ull * s_sc_every_s : ~0ull);
        fprintf(s_sc_out, "[slotcheck] %s: details=%u per-key=%u summary every %us log=%s\n",
                armed ? "armed" : "disarmed (SLOTCHECK=0)", s_sc_details_max, s_sc_per_key,
                s_sc_every_s, (lp && *lp && s_sc_out != stderr) ? lp : "stderr");
        fflush(s_sc_out);
        static int s_atexit_set;
        if (armed && !s_atexit_set) { s_atexit_set = 1; atexit(ppu_sc_atexit); }
        s_sc_state.store(armed ? 2 : 3, std::memory_order_release);
        return armed;
    }
    while ((st = s_sc_state.load(std::memory_order_acquire)) == 1) { /* another thread arms */ }
    return st == 2;
}

static int ppu_sc_rd(uint64_t a, unsigned w, uint64_t* out)
{
    return ppu_sc_guest_read((uint32_t)a, w, out);
}

/* Count a check against its function (the coverage list). A per-thread
 * one-entry cache skips the probe for the common back-to-back case. */
static void ppu_sc_cover(uint32_t func)
{
    if (t_sc_last_func == func) { s_sc_func_hits[t_sc_last_slot]++; return; }
    uint32_t h = ((func >> 2) * 2654435761u) & (PPU_SC_FUNCS - 1);
    for (uint32_t n = 0; n < PPU_SC_FUNCS; n++, h = (h + 1) & (PPU_SC_FUNCS - 1)) {
        uint32_t cur = s_sc_func[h].load(std::memory_order_relaxed);
        if (cur == 0) {
            if (s_sc_func[h].compare_exchange_strong(cur, func)) { s_sc_nfuncs++; cur = func; }
        }
        if (cur == func) {
            t_sc_last_func = func; t_sc_last_slot = h;
            s_sc_func_hits[h]++;
            return;
        }
    }
}

/* Walk the guest back chain from sp: "sp:return-address" per frame. */
static void ppu_sc_stack(uint64_t sp)
{
    char ln[1024];
    int p = snprintf(ln, sizeof ln, "[slotcheck]   guest stack:");
    for (uint32_t i = 0; i < s_sc_stack && p < (int)sizeof ln - 40; i++) {
        uint64_t bc, ra;
        if (!ppu_sc_rd(sp, 8, &bc)) { p += snprintf(ln + p, sizeof ln - p, " 0x%08X:?", (uint32_t)sp); break; }
        if (!bc || bc <= sp || bc - sp > 0x100000) {
            p += snprintf(ln + p, sizeof ln - p, " 0x%08X:end(bc=0x%llX)", (uint32_t)sp, (unsigned long long)bc);
            break;
        }
        if (!ppu_sc_rd(bc + 16, 8, &ra)) ra = 0;
        p += snprintf(ln + p, sizeof ln - p, " 0x%08X:0x%08X", (uint32_t)sp, (uint32_t)ra);
        sp = bc;
    }
    fprintf(s_sc_out, "%s\n", ln);
}

static void ppu_sc_mismatch(ppu_context* ctx, const uint32_t* d, unsigned kind, unsigned reg,
                            int32_t off, uint64_t addr, uint64_t want, uint64_t got,
                            int readable, uint32_t ra, uint64_t sp0)
{
    s_sc_mismatches.fetch_add(1, std::memory_order_relaxed);
    const uint32_t func = d[0];
    const uint32_t tid = ctx ? (uint32_t)ctx->thread_id : 0u;
    const uint64_t key = ((uint64_t)func << 32) | ((uint64_t)kind << 24) | ((uint64_t)reg << 16)
                       | (uint16_t)off;
    AcquireSRWLockExclusive(&s_sc_lock);
    ppu_sc_key* e = NULL;
    uint32_t h = (uint32_t)((key * 0x9E3779B97F4A7C15ull) >> 52) & (PPU_SC_KEYS - 1);
    for (uint32_t n = 0; n < PPU_SC_KEYS; n++, h = (h + 1) & (PPU_SC_KEYS - 1)) {
        if (s_sc_keys[h].count && s_sc_keys[h].key == key) { e = &s_sc_keys[h]; break; }
        if (!s_sc_keys[h].count) {
            if (s_sc_nkeys >= PPU_SC_KEYS * 3 / 4) break;     /* keep probes short */
            e = &s_sc_keys[h];
            memset(e, 0, sizeof *e);
            e->key = key; e->func = func; e->kind = (uint8_t)kind; e->reg = (uint8_t)reg;
            e->off = off; e->ra_first = ra; e->tid = tid; e->want = want; e->got = got;
            e->readable = (uint8_t)readable;
            s_sc_nkeys++;
            break;
        }
    }
    if (!e) {
        s_sc_key_overflow++;
    } else {
        e->count++;
        e->ra_last = ra;
    }
    if (e && e->details < s_sc_per_key && s_sc_details < s_sc_details_max) {
        e->details++;
        uint32_t n = ++s_sc_details;
        if (kind == PPU_SC_SP) {
            fprintf(s_sc_out, "[slotcheck] MISMATCH #%u func_%08X SP after call ra=0x%08X: "
                    "r1=0x%08llX want entry_sp%+d=0x%08llX tid=%u\n",
                    n, func, ra, (unsigned long long)got, off, (unsigned long long)want, tid);
        } else {
            char what[16] = "";
            if (kind == PPU_SC_CS) snprintf(what, sizeof what, " r%u", reg);
            fprintf(s_sc_out, "[slotcheck] MISMATCH #%u func_%08X %s%s slot=%s%+d (0x%08X) "
                    "want=0x%016llX got=%s0x%016llX after call ra=0x%08X tid=%u entry_sp=0x%08X "
                    "sp=0x%08X\n",
                    n, func, ppu_sc_kind_name(kind), what,
                    kind == PPU_SC_FLR ? "owner_sp" : "entry_sp", off, (uint32_t)addr,
                    (unsigned long long)want, readable ? "" : "UNREADABLE ",
                    (unsigned long long)got, ra, tid, (uint32_t)sp0,
                    ctx ? (uint32_t)ctx->gpr[1] : 0u);
        }
        if (ctx) ppu_sc_stack(ctx->gpr[1]);
        fflush(s_sc_out);
    }
    ReleaseSRWLockExclusive(&s_sc_lock);
}

static int ppu_sc_cmp_count(const void* a, const void* b)
{
    const ppu_sc_key* x = (const ppu_sc_key*)a;
    const ppu_sc_key* y = (const ppu_sc_key*)b;
    return (x->count < y->count) - (x->count > y->count);
}

static void ppu_sc_write_funcs(void)
{
    if (!s_sc_funcs_path[0]) return;
    FILE* f = fopen(s_sc_funcs_path, "w");
    if (!f) return;
    for (uint32_t h = 0; h < PPU_SC_FUNCS; h++) {
        uint32_t fn = s_sc_func[h].load(std::memory_order_relaxed);
        if (fn) fprintf(f, "func_%08X %u\n", fn, s_sc_func_hits[h]);
    }
    fclose(f);
}

static void ppu_sc_summary(const char* why)
{
    if (s_sc_state.load(std::memory_order_acquire) != 2) return;
    static ppu_sc_key rows[PPU_SC_KEYS];
    AcquireSRWLockExclusive(&s_sc_lock);
    uint32_t n = 0;
    for (uint32_t h = 0; h < PPU_SC_KEYS; h++)
        if (s_sc_keys[h].count) rows[n++] = s_sc_keys[h];
    qsort(rows, n, sizeof rows[0], ppu_sc_cmp_count);
    const uint64_t now = GetTickCount64();
    fprintf(s_sc_out, "[slotcheck] summary (%s) t=%llus checks~%llu functions=%u mismatches=%llu "
            "keys=%u%s details=%u/%u\n",
            why, (unsigned long long)((now - s_sc_t0_ms) / 1000),
            (unsigned long long)(s_sc_checks.load() + t_sc_batch), s_sc_nfuncs.load(),
            (unsigned long long)s_sc_mismatches.load(), n,
            s_sc_key_overflow ? " (table full, more not tracked)" : "",
            s_sc_details, s_sc_details_max);
    for (uint32_t i = 0; i < n && i < s_sc_top; i++) {
        const ppu_sc_key* e = &rows[i];
        char what[16] = "";
        if (e->kind == PPU_SC_CS) snprintf(what, sizeof what, " r%u", e->reg);
        fprintf(s_sc_out, "[slotcheck]   %10llu  func_%08X %-4s%-4s off=%+d first ra=0x%08X "
                "tid=%u want=0x%016llX got=%s0x%016llX\n",
                (unsigned long long)e->count, e->func, ppu_sc_kind_name(e->kind), what, e->off,
                e->ra_first, e->tid, (unsigned long long)e->want,
                e->readable ? "" : "UNREADABLE ", (unsigned long long)e->got);
    }
    fflush(s_sc_out);
    ppu_sc_write_funcs();
    ReleaseSRWLockExclusive(&s_sc_lock);
}

static void ppu_sc_tick(void)
{
    s_sc_checks.fetch_add(t_sc_batch, std::memory_order_relaxed);
    t_sc_batch = 0;
    uint64_t due = s_sc_next_ms.load(std::memory_order_relaxed);
    const uint64_t now = GetTickCount64();
    if (now >= due && s_sc_next_ms.compare_exchange_strong(due, now + 1000ull * s_sc_every_s))
        ppu_sc_summary("periodic");
}

#ifdef __cplusplus
extern "C" {
#endif

/* Fragment entry: snapshot the FBC / FLR slots (everything else in v[] is a
 * host value the lifted code already stored). */
void ppu_slotcheck_enter(const uint32_t* d, uint64_t* v)
{
    if (!ppu_sc_ready()) return;
    const uint32_t n = d[1];
    for (uint32_t i = 0; i < n; i++) {
        const unsigned kind = d[2 + 2 * i] >> 8;
        const int32_t off = (int32_t)d[3 + 2 * i];
        uint64_t x;
        if (kind == PPU_SC_FBC)
            v[1 + i] = ppu_sc_rd(v[0] + (int64_t)off, 8, &x) ? x : PPU_SC_SKIP;
        else if (kind == PPU_SC_FLR)
            v[1 + i] = (i && v[i] != PPU_SC_SKIP && ppu_sc_rd(v[i] + (int64_t)off, 8, &x))
                     ? x : PPU_SC_SKIP;
    }
}

void ppu_slotcheck(ppu_context* ctx, const uint32_t* d, const uint64_t* v, uint32_t ra,
                   int32_t sp_delta)
{
    if (!ppu_sc_ready()) return;
    ppu_sc_cover(d[0]);
    const uint64_t sp0 = v[0];
    const uint32_t n = d[1];
    for (uint32_t i = 0; i < n; i++) {
        const unsigned kind = d[2 + 2 * i] >> 8, reg = d[2 + 2 * i] & 0xFF;
        const int32_t off = (int32_t)d[3 + 2 * i];
        uint64_t want = v[1 + i], got = 0, addr;
        unsigned w = 8;
        if (kind == PPU_SC_FBC || kind == PPU_SC_FLR) {
            if (want == PPU_SC_SKIP) continue;
            addr = (kind == PPU_SC_FLR ? v[i] : sp0) + (int64_t)off;
        } else {
            addr = sp0 + (int64_t)off;
            if (kind == PPU_SC_BC32) { w = 4; want &= 0xFFFFFFFFull; }
        }
        const int ok = ppu_sc_rd(addr, w, &got);
        if (!ok || got != want)
            ppu_sc_mismatch(ctx, d, kind, reg, off, addr, want, got, ok, ra, sp0);
    }
    if (sp_delta != PPU_SC_NOSP && ctx && ctx->gpr[1] != sp0 + (int64_t)sp_delta)
        ppu_sc_mismatch(ctx, d, PPU_SC_SP, 1, sp_delta, 0, sp0 + (int64_t)sp_delta,
                        ctx->gpr[1], 1, ra, sp0);
    if (__builtin_expect(++t_sc_batch >= 1024, 0)) ppu_sc_tick();
}

/* Print a summary now (e.g. from a shutdown path); also runs at exit. */
void ppu_slotcheck_summary(const char* why)
{
    ppu_sc_summary(why ? why : "request");
}

#ifdef __cplusplus
}
#endif

#ifdef PPU_SC_TESTING
/* Unit tests only: forget everything so the next check re-reads the env. */
static void ppu_sc_test_reset(void)
{
    if (s_sc_out && s_sc_out != stderr) fclose(s_sc_out);
    s_sc_out = NULL;
    memset(s_sc_keys, 0, sizeof s_sc_keys);
    s_sc_nkeys = s_sc_key_overflow = s_sc_details = 0;
    for (uint32_t h = 0; h < PPU_SC_FUNCS; h++) { s_sc_func[h].store(0); s_sc_func_hits[h] = 0; }
    s_sc_nfuncs.store(0); s_sc_checks.store(0); s_sc_mismatches.store(0);
    t_sc_batch = 0; t_sc_last_func = 0; t_sc_last_slot = 0;
    s_sc_state.store(0);
}
#endif

#endif /* PS3RECOMP_PPU_SLOTCHECK_H */
