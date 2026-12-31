/*
 * ps3recomp - PPU continuations: the continuation table, chain validation and
 * the resume dispatcher (save states, M3). See ppu_resume.h.
 *
 * Part of the PPU boot scaffold: a port compiles it beside ppu_loader.cpp
 * (the game's CMakeLists lists it in PS3RECOMP_SCAFFOLD). The scaffold does
 * not depend on it -- ppu_loader.cpp / ppu_hle.cpp only call the optional
 * g_ppu_resume_probe hook, which stays null unless this file installs it --
 * but a lift made with --cont-list registers its table here, so such a lift
 * needs this file in the build.
 *
 * Diagnostic (off by default):
 *   PPU_RESUME_CHECK_EVERY=<n>   every n-th HLE call / syscall a guest thread
 *                                makes, walk its guest chain as a resume would
 *                                (nothing is resumed) and tally the verdicts;
 *                                logs the first chains that validate, every
 *                                return address that has no continuation (in
 *                                --cont-list form, ready to paste into the
 *                                list), the first refusals with their chains,
 *                                and a summary every 10 s and at exit.
 *   PPU_RESUME_LOG=1             also print the table registrations.
 *
 * The regression test (runtime/ppu/tests/test_cont_resume.cpp) #includes this
 * file after defining PPU_RESUME_HAVE_CONTEXT and its own ppu_context.
 */
#ifndef PPU_RESUME_HAVE_CONTEXT
#  include "ppu_tls.h"      /* PPU_THREAD_LOCAL */
#  include "ppu_recomp.h"   /* ppu_context, function_table (the generated header) */
#  define PPU_RESUME_HAVE_FUNCTION_TABLE 1
#endif
#include "ppu_resume.h"

#include <stdarg.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <atomic>
#include <chrono>
#include <mutex>
#ifdef _WIN32
#  ifndef WIN32_LEAN_AND_MEAN
#    define WIN32_LEAN_AND_MEAN
#  endif
#  include <windows.h>
#endif

extern "C" uint8_t* vm_base;
extern "C" uint32_t ppu_vm_size;                 /* 0 = the whole 32-bit space is backed */
extern "C" PPU_THREAD_LOCAL void (*g_trampoline_fn)(void*);
extern "C" void ps3_hle_call(uint32_t nid, ppu_context* ctx);
extern "C" void lv2_syscall(ppu_context* ctx);
/* The scaffold's optional hook at the entry of ps3_hle_call (kind 1) and
 * lv2_syscall (kind 2); null = off. Defined in ppu_loader.cpp. */
extern "C" void (*g_ppu_resume_probe)(ppu_context* ctx, int kind, uint32_t nid);
/* Depth of ps3_hle_call's libsre r1-isolation bridge on this thread
 * (ppu_hle.cpp): a chain walked from inside it crosses a host-made frame
 * slice no continuation can rebuild. */
extern "C" PPU_THREAD_LOCAL int g_ppu_bridge_depth;

/* ------------------------------------------------------------------------ */
/* Guest memory reads that cannot fault                                      */
/* ------------------------------------------------------------------------ */
static int guest_copy(uint32_t ea, void* out, unsigned n)
{
    if (ea < 0x10000u) return 0;
    const uint64_t lim = ppu_vm_size ? (uint64_t)ppu_vm_size : 0x100000000ull;
    if ((uint64_t)ea + n > lim || !vm_base) return 0;
#ifdef _WIN32
    __try { memcpy(out, vm_base + ea, n); }
    __except (EXCEPTION_EXECUTE_HANDLER) { return 0; }
#else
    memcpy(out, vm_base + ea, n);
#endif
    return 1;
}

static int rd64(uint32_t ea, uint64_t* v)
{
    uint8_t b[8];
    if (!guest_copy(ea, b, 8)) return 0;
    uint64_t x = 0;
    for (int i = 0; i < 8; i++) x = (x << 8) | b[i];
    *v = x;
    return 1;
}

static int rd32(uint32_t ea, uint32_t* v)
{
    uint8_t b[4];
    if (!guest_copy(ea, b, 4)) return 0;
    *v = ((uint32_t)b[0] << 24) | ((uint32_t)b[1] << 16) | ((uint32_t)b[2] << 8) | b[3];
    return 1;
}

/* ------------------------------------------------------------------------ */
/* The table                                                                 */
/* ------------------------------------------------------------------------ */
/* Registered at static-init time by each generated <base>_cont.cpp (one per
 * lifted image: the title, libsre_). Plain zero-initialized storage, so a
 * registration that runs before this file's own dynamic initializers is safe. */
enum { MAX_IMAGES = 8 };
struct ContImage { const ppu_cont_entry* t; uint32_t n; const char* name; };
static ContImage s_img[MAX_IMAGES];
static int s_nimg;

extern "C" int ppu_cont_register(const ppu_cont_entry* t, uint32_t n, uint32_t entry_size,
                                 uint32_t abi, const char* image)
{
    if (abi != PPU_CONT_ABI || entry_size != (uint32_t)sizeof(ppu_cont_entry)) {
        fprintf(stderr, "[resume] %s: continuation table ABI %u / %u-byte entries, runtime "
                        "wants %u / %u -- ignored (relift with this toolkit's ppu_lifter.py)\n",
                image ? image : "?", abi, entry_size, (unsigned)PPU_CONT_ABI,
                (unsigned)sizeof(ppu_cont_entry));
        return 0;
    }
    if (!t || !n) return 0;
    for (uint32_t i = 1; i < n; i++)
        if (t[i - 1].ra >= t[i].ra) {
            fprintf(stderr, "[resume] %s: continuation table not sorted at 0x%08X -- ignored\n",
                    image ? image : "?", t[i].ra);
            return 0;
        }
    if (s_nimg >= MAX_IMAGES) return 0;
    s_img[s_nimg].t = t;
    s_img[s_nimg].n = n;
    s_img[s_nimg].name = image ? image : "?";
    s_nimg++;
    const char* lg = getenv("PPU_RESUME_LOG");
    if (lg && *lg && *lg != '0')
        fprintf(stderr, "[resume] %s: %u continuations, 0x%08X..0x%08X\n",
                image ? image : "?", n, t[0].ra, t[n - 1].ra);
    return 1;
}

extern "C" const ppu_cont_entry* ppu_cont_lookup(uint32_t ra)
{
    for (int k = 0; k < s_nimg; k++) {
        const ppu_cont_entry* t = s_img[k].t;
        uint32_t lo = 0, hi = s_img[k].n;
        if (ra < t[0].ra || ra > t[hi - 1].ra) continue;
        while (lo < hi) {
            uint32_t mid = (lo + hi) / 2;
            if (t[mid].ra < ra) lo = mid + 1;
            else hi = mid;
        }
        if (lo < s_img[k].n && t[lo].ra == ra) return &t[lo];
    }
    return nullptr;
}

extern "C" uint32_t ppu_cont_count(void)
{
    uint32_t n = 0;
    for (int k = 0; k < s_nimg; k++) n += s_img[k].n;
    return n;
}

/* FNV-1a over every continuation's return address and exit kind, image by
 * image: a save-state file records the saving build's (informational). */
extern "C" uint64_t ppu_cont_hash(void)
{
    uint64_t h = 1469598103934665603ull;
    for (int k = 0; k < s_nimg; k++)
        for (uint32_t i = 0; i < s_img[k].n; i++) {
            const uint32_t v[2] = { s_img[k].t[i].ra, s_img[k].t[i].exit_kind };
            const uint8_t* b = (const uint8_t*)v;
            for (size_t j = 0; j < sizeof v; j++) { h ^= b[j]; h *= 1099511628211ull; }
        }
    return h;
}

extern "C" void ppu_cont_bad_entry(ppu_context* ctx, uint32_t owner, uint32_t ra)
{
    fprintf(stderr, "[resume] FATAL: continuation of func_%08X entered at 0x%08X, which is not "
                    "one of its return sites (table and clones out of step; relift) tid=%llu\n",
            owner, ra, ctx ? (unsigned long long)ctx->thread_id : 0ull);
    fflush(stderr);
    abort();
}

/* ------------------------------------------------------------------------ */
/* Guest code decoding (the call at ra-4, a callee's prologue)               */
/* ------------------------------------------------------------------------ */
static int decode_call(uint32_t w, uint32_t addr, uint32_t* target)
{
    const uint32_t op = w >> 26;
    *target = 0;
    if (w == 0x44000002u) return PPU_CONT_CALL_SC;
    if (op == 18 && (w & 1)) {                                   /* bl / bla */
        int32_t li = (int32_t)(w & 0x03FFFFFCu);
        if (li & 0x02000000) li -= 0x04000000;
        *target = (w & 2) ? (uint32_t)li : addr + (uint32_t)li;
        return PPU_CONT_CALL_BL;
    }
    if (op == 16 && (w & 1)) {                                   /* bcl */
        int32_t bd = (int16_t)(w & 0xFFFCu);
        *target = (w & 2) ? (uint32_t)bd : addr + (uint32_t)bd;
        return PPU_CONT_CALL_BCL;
    }
    if (op == 19 && (w & 1)) {
        const uint32_t xo = (w >> 1) & 0x3FF;
        if (xo == 528 || xo == 16) return PPU_CONT_CALL_INDIRECT; /* bcctrl / bclrl */
    }
    return 0;
}

/* The frame a call to `fn` allocates: its `stdu|stwu r1,-N(r1)` within the
 * first instructions, through up to two unconditional branches (thunks).
 * -1 = a leaf: it reaches an unconditional blr with no frame and no other
 * branch, so it cannot have made (or tail-called into the maker of) any
 * frame. 0 = undecidable (a conditional branch, a call, an indirect jump
 * first, or too far). */
static int32_t callee_frame_size(uint32_t fn)
{
    uint32_t a = fn;
    for (int hops = 0, i = 0; i < 16; i++, a += 4) {
        uint32_t w;
        if (!rd32(a, &w)) return 0;
        const uint32_t op = w >> 26;
        if ((op == 62 && (w & 3) == 1) || op == 37) {            /* stdu / stwu */
            if (((w >> 21) & 31) == 1 && ((w >> 16) & 31) == 1) {
                int32_t d = (int16_t)(w & (op == 62 ? 0xFFFCu : 0xFFFFu));
                return d < 0 ? -d : 0;
            }
        }
        if (op == 18 && !(w & 1) && hops < 2) {                  /* b thunk */
            int32_t li = (int32_t)(w & 0x03FFFFFCu);
            if (li & 0x02000000) li -= 0x04000000;
            a = ((w & 2) ? (uint32_t)li : a + (uint32_t)li) - 4;
            hops++;
            continue;
        }
        if (op == 19 && ((w >> 1) & 0x3FF) == 16 && !(w & 1) && (((w >> 21) & 0x14) == 0x14))
            return -1;                                           /* blr */
        if (op == 16 || op == 18 || op == 19 || op == 17) return 0;
    }
    return 0;
}

/* ------------------------------------------------------------------------ */
/* Chain validation                                                          */
/* ------------------------------------------------------------------------ */
extern "C" uint32_t ppu_resume_first_ra(const ppu_context* ctx, int kind)
{
    if (!ctx) return 0;
    return kind == PPU_PARK_SC ? (uint32_t)ctx->sc_ra : (uint32_t)ctx->lr;
}

static int fail(ppu_resume_chain* c, int err, uint32_t ra, uint32_t sp, const char* fmt, ...)
{
    c->err = err;
    c->err_ra = ra;
    c->err_sp = sp;
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(c->why, sizeof c->why, fmt, ap);
    va_end(ap);
    return err;
}

/* Walk the chain a resume of ctx would run, checking at each frame what the
 * resume relies on:
 *   - the return address has a continuation;
 *   - the guest code at ra-4 is the call the lifter saw there (a bl to the
 *     same target, an indirect call, an sc) -- the image in memory is the
 *     image that was lifted, and the saved LR really is a return address;
 *   - r1 is word aligned, inside the stack bounds if given, and never goes
 *     down from one frame to the next;
 *   - FRAME SHAPE: the continuation's exit model -- how its epilogue pops the
 *     frame and where it reloads LR, found by the lifter from the guest code
 *     after ra -- agrees with the stack: for a static frame of N bytes, the
 *     back chain word at r1 must be exactly r1 + N. The model is the frame
 *     the return address RUNS in, not the frame of the lifted function that
 *     holds it: a tail fragment's model is its owner's frame (the critic's
 *     correction -- "the callee at ra-4 owns the next frame" is wrong for
 *     fragments), so fragments validate like any other frame;
 *   - the next return address is read from the slot that epilogue reloads LR
 *     from, the next r1 is what it leaves in r1.
 * The walk ends at park->root_lr (the LR the thread entry was called with),
 * at a continuation that never returns (a thread's main loop), or at the
 * process's first frame (back chain 0) when that continuation never returns.
 * A soft check is reported, not refused: when the next frame was entered by
 * `bl T`, T's prologue should allocate the frame we just left (a sibling
 * tail call legitimately breaks it). */
static int walk_impl(const ppu_context* ctx, const ppu_resume_park* park, ppu_resume_chain* c,
                     int census)
{
    memset(c, 0, sizeof *c);
    uint32_t ra = ppu_resume_first_ra(ctx, park->kind);
    uint32_t sp = (uint32_t)ctx->gpr[1];
    /* (An HLE call whose LR is the root's -- an import stub tail-called by a
     * thread's frameless entry -- returns straight to the root: a chain of no
     * frames, accepted below. An `sc` never returns to the root, so a zero
     * sc_ra means the code that issued it did not record one.) */
    if (!ra && park->kind == PPU_PARK_SC)
        return fail(c, PPU_RESUME_ERR_NO_RA, 0, sp,
                    "the parked syscall recorded no return address (code lifted without sc_ra?)");
    const uint32_t lo = park->stack_lo, hi = park->stack_hi;
    uint32_t prev_frame = 0;            /* static frame size of the frame just left */
    for (;;) {
        if (ra == park->root_lr) {
            /* The root's return address must come with the root's r1: a saved
             * LR that merely happens to hold the same value (0) deeper in the
             * stack would end the resume early -- the thread would "return"
             * from its entry with frames still on its stack. */
            if (park->root_sp && sp != park->root_sp)
                return fail(c, PPU_RESUME_ERR_ROOT, ra, sp,
                            "the chain reaches the root's return address 0x%08X with r1 0x%08X,"
                            " not the root's 0x%08X", ra, sp, park->root_sp);
            c->root = PPU_RESUME_ROOT_LR;
            return PPU_RESUME_OK;
        }
        if (c->n >= PPU_RESUME_MAX_FRAMES)
            return fail(c, PPU_RESUME_ERR_DEPTH, ra, sp, "more than %d frames", PPU_RESUME_MAX_FRAMES);
        if ((sp & 7) || sp < 0x10000u || (hi && (sp < lo || sp >= hi)))
            return fail(c, PPU_RESUME_ERR_SP, ra, sp, "r1 0x%08X out of range or misaligned", sp);
        const ppu_cont_entry* e = ppu_cont_lookup(ra);
        if (!e && !census)
            return fail(c, PPU_RESUME_ERR_NO_CONT, ra, sp,
                        "no continuation for return address 0x%08X (frame %d)", ra, c->n);
        if (!e) {
            /* Census (the probe): note the frame, step over it with the ABI
             * back chain (its function's frame is at r1, its saved LR at
             * back chain + 0x10), and keep checking the frames above. */
            ppu_resume_frame* m = &c->f[c->n++];
            m->ra = ra; m->sp = sp; m->e = nullptr; m->link = 0;
            c->missing++;
            uint64_t b64 = 0, l64 = 0;
            const uint32_t b = rd64(sp, &b64) ? (uint32_t)b64 : 1u;
            if (!b) { c->root = PPU_RESUME_ROOT_ZERO_BC; return PPU_RESUME_OK; }
            if (b <= sp || (b & 7) || !rd64(b + 0x10, &l64)) { c->cut = 1; return PPU_RESUME_OK; }
            sp = b;
            ra = (uint32_t)l64;
            prev_frame = 0;
            continue;
        }
        ppu_resume_frame* f = &c->f[c->n++];
        f->ra = ra; f->sp = sp; f->e = e; f->link = 0;

        /* An `sc` leaves LR alone and pushes no frame, so only the parked call
         * itself can be one, and a parked syscall's first return address must
         * be one: a SAVED LR that follows an `sc`, or an HLE park whose LR
         * does, is stale. (By the table's call kind, which the check below
         * holds to the guest code when that is in memory.) */
        {
            const int want_sc = c->n == 1 && park->kind == PPU_PARK_SC;
            if ((e->call_kind == PPU_CONT_CALL_SC) != want_sc)
                return fail(c, PPU_RESUME_ERR_CALL_MISMATCH, ra, sp,
                            want_sc ? "the parked syscall's return address 0x%08X does not follow an `sc`"
                            : c->n == 1 ? "the parked HLE call's return address 0x%08X follows an `sc`"
                                        : "the saved LR 0x%08X follows an `sc` (a stale LR: an `sc` pushes"
                                          " no frame)", ra);
        }
        uint32_t w = 0, tgt = 0;
        if (rd32(ra - 4, &w) && w) {
            const int k = decode_call(w, ra - 4, &tgt);
            if (k != e->call_kind ||
                ((k == PPU_CONT_CALL_BL || k == PPU_CONT_CALL_BCL) && tgt != e->callee))
                return fail(c, PPU_RESUME_ERR_CALL_MISMATCH, ra, sp,
                            "guest code at 0x%08X is 0x%08X, not the call the continuation "
                            "follows (kind %u -> 0x%08X)", ra - 4, w, e->call_kind, e->callee);
            /* The frame just left was entered by this call. A leaf callee
             * cannot have made it (a stale saved LR): refuse. A callee with a
             * frame of another size: report (a sibling tail call does that). */
            if (c->n >= 2 && k == PPU_CONT_CALL_BL && prev_frame) {
                const int32_t n = callee_frame_size(tgt);
                ppu_resume_frame* callee = &c->f[c->n - 2];
                if (n < 0)
                    return fail(c, PPU_RESUME_ERR_LINK, ra, sp,
                                "the 0x%X-byte frame at 0x%08X returns to 0x%08X, after a call to "
                                "the leaf 0x%08X: a stale saved LR", prev_frame, callee->sp, ra, tgt);
                if (n > 0) {
                    callee->link = ((uint32_t)n == prev_frame) ? 1 : 2;
                    if ((uint32_t)n != prev_frame) c->soft++;
                }
            }
        }

        uint64_t bc64;
        if (!rd64(sp, &bc64))
            return fail(c, PPU_RESUME_ERR_READ, ra, sp, "back chain at 0x%08X unreadable", sp);
        const uint32_t bc = (uint32_t)bc64;
        if (e->exit_kind == PPU_CONT_EXIT_NORETURN) {
            c->root = bc ? PPU_RESUME_ROOT_NORETURN : PPU_RESUME_ROOT_ZERO_BC;
            return PPU_RESUME_OK;
        }
        if (e->exit_kind != PPU_CONT_EXIT_RETURNS)
            return fail(c, PPU_RESUME_ERR_EXIT_UNKNOWN, ra, sp,
                        "the continuation at 0x%08X has no exit model (the lifter could not "
                        "follow its epilogue)", ra);
        if (e->exit_flags & PPU_CONT_F_PARTIAL) c->partial++;

        uint32_t base_r1 = sp;
        if (e->exit_flags & PPU_CONT_F_R1_BC) {
            if (bc <= sp || (bc & 7))
                return fail(c, PPU_RESUME_ERR_SP, ra, sp,
                            "back chain 0x%08X at r1 0x%08X does not point up the stack", bc, sp);
            base_r1 = bc;
            prev_frame = 0;
        } else if (e->r1_off > 0) {
            if (bc != sp + (uint32_t)e->r1_off)
                return fail(c, PPU_RESUME_ERR_FRAME_SHAPE, ra, sp,
                            "back chain 0x%08X != r1 0x%08X + frame 0x%X of the continuation at "
                            "0x%08X", bc, sp, (unsigned)e->r1_off, ra);
            prev_frame = (uint32_t)e->r1_off;
        } else {
            prev_frame = 0;                       /* frameless: r1 unchanged */
        }
        const uint32_t next_sp = base_r1 + (uint32_t)e->r1_off;
        const uint32_t lr_base = (e->exit_flags & PPU_CONT_F_LR_BC) ? bc : sp;
        uint32_t next_ra;
        if (e->exit_flags & PPU_CONT_F_LR_W32) {
            if (!rd32(lr_base + (uint32_t)e->lr_off, &next_ra))
                return fail(c, PPU_RESUME_ERR_READ, ra, sp, "LR slot unreadable");
        } else {
            uint64_t v;
            if (!rd64(lr_base + (uint32_t)e->lr_off, &v))
                return fail(c, PPU_RESUME_ERR_READ, ra, sp, "LR slot unreadable");
            next_ra = (uint32_t)v;
        }
        if (next_sp < sp)
            return fail(c, PPU_RESUME_ERR_SP, ra, sp, "the next frame 0x%08X is below r1 0x%08X",
                        next_sp, sp);
        sp = next_sp;
        ra = next_ra;
    }
}

extern "C" int ppu_resume_walk(const ppu_context* ctx, const ppu_resume_park* park,
                               ppu_resume_chain* c)
{
    return walk_impl(ctx, park, c, 0);
}

extern "C" int ppu_resume_walk_census(const ppu_context* ctx, const ppu_resume_park* park,
                                      ppu_resume_chain* c)
{
    return walk_impl(ctx, park, c, 1);
}

extern "C" const char* ppu_resume_strerror(int err)
{
    switch (err) {
    case PPU_RESUME_OK:                return "ok";
    case PPU_RESUME_ERR_NO_RA:         return "no-ra";
    case PPU_RESUME_ERR_NO_CONT:       return "no-continuation";
    case PPU_RESUME_ERR_CALL_MISMATCH: return "call-mismatch";
    case PPU_RESUME_ERR_SP:            return "bad-sp";
    case PPU_RESUME_ERR_FRAME_SHAPE:   return "frame-shape";
    case PPU_RESUME_ERR_EXIT_UNKNOWN:  return "exit-unknown";
    case PPU_RESUME_ERR_DEPTH:         return "too-deep";
    case PPU_RESUME_ERR_READ:          return "unreadable";
    case PPU_RESUME_ERR_LINK:          return "stale-lr";
    case PPU_RESUME_ERR_ROOT:          return "root-sp";
    }
    return "?";
}

extern "C" void ppu_resume_format_chain(const ppu_resume_chain* c, char* buf, size_t n)
{
    size_t p = 0;
    if (!n) return;
    buf[0] = 0;
    for (int i = 0; i < c->n && p + 1 < n; i++) {
        const ppu_resume_frame* f = &c->f[i];
        int k = f->e ? snprintf(buf + p, n - p, " func_%08X+0x%X", f->e->owner, f->ra - f->e->owner)
                     : snprintf(buf + p, n - p, " 0x%08X(no-continuation)", f->ra);
        if (k < 0) break;
        p += (size_t)k;
        if (f->link == 2 && p + 1 < n) { k = snprintf(buf + p, n - p, "(link?)"); if (k > 0) p += (size_t)k; }
    }
    if (c->err && p + 1 < n)
        snprintf(buf + p, n - p, " | %s at 0x%08X: %s", ppu_resume_strerror(c->err), c->err_ra, c->why);
    else if (p + 1 < n)
        snprintf(buf + p, n - p, " | root=%s",
                 c->root == PPU_RESUME_ROOT_LR ? "lr" : c->root == PPU_RESUME_ROOT_ZERO_BC ? "zero-bc"
                                                                                        : "noreturn");
}

/* ------------------------------------------------------------------------ */
/* The dispatcher                                                            */
/* ------------------------------------------------------------------------ */
extern "C" uint32_t ppu_resume_dispatch(ppu_context* ctx, uint32_t ra, uint32_t root_lr)
{
    uint32_t steps = 0;
    g_trampoline_fn = 0;
    while (ra != root_lr) {
        const ppu_cont_entry* e = ppu_cont_lookup(ra);
        if (!e) {
            fprintf(stderr, "[resume] FATAL: tid=%llu returned to 0x%08X after %u continuation(s), "
                            "and there is no continuation for it (validate the chain first; add "
                            "it to the --cont-list)\n",
                    (unsigned long long)ctx->thread_id, ra, steps);
            fflush(stderr);
            abort();
        }
        e->fn(ctx);                                   /* the rest of that function, to its blr */
        while (g_trampoline_fn) {                     /* ...or into its tail fragments */
            void (*tf)(void*) = g_trampoline_fn;
            g_trampoline_fn = 0;
            tf(ctx);
        }
        steps++;
        ra = (uint32_t)ctx->lr;                       /* blr */
    }
    return steps;
}

extern "C" uint32_t ppu_resume_park_ra(const ppu_context* ctx, const ppu_resume_park* park)
{
    if (!ctx || !park) return 0;
    const int sc = park->kind == PPU_PARK_SC || (park->kind == PPU_PARK_WAIT && park->wait_sc);
    return sc ? (uint32_t)ctx->sc_ra : (uint32_t)ctx->lr;
}

extern "C" uint32_t ppu_resume_run(ppu_context* ctx, const ppu_resume_park* park)
{
    /* (read before the call: lv2_syscall consumes sc_ra on its way out) */
    const uint32_t ra = ppu_resume_park_ra(ctx, park);
    const int sc = park->kind == PPU_PARK_SC || (park->kind == PPU_PARK_WAIT && park->wait_sc);
    g_trampoline_fn = 0;
    if (park->kind == PPU_PARK_WAIT && park->resume) {
        park->resume(ctx, park);                  /* the rest of the call */
        if (sc) ctx->sc_ra = 0;                   /* consumed, as lv2_syscall's exit does */
    }
    else if (!sc) ps3_hle_call(park->nid, ctx);   /* the import stub's body */
    else          lv2_syscall(ctx);               /* the inline sc */
    return ppu_resume_dispatch(ctx, ra, park->root_lr);
}

/* ------------------------------------------------------------------------ */
/* PPU_RESUME_CHECK_EVERY: validate live chains, resume nothing              */
/* ------------------------------------------------------------------------ */
static int s_every;
static std::atomic<uint64_t> s_n_samples, s_n_ok, s_n_err[16], s_n_root[4], s_n_soft,
    s_n_partial, s_n_bridge, s_n_cov, s_n_cut, s_n_frames, s_n_frames_cont;
static std::mutex s_log_mx;
static uint32_t s_missing[1024];
static int s_nmissing;
static uint32_t s_bad_ra[64];
static int s_nbad;
static uint64_t s_ok_sig[32];
static int s_nok_sig;
static PPU_THREAD_LOCAL uint32_t t_probe_n;

static const char* func_name(uint32_t ra, char* buf, size_t n)
{
#ifdef PPU_RESUME_HAVE_FUNCTION_TABLE
    uint32_t best = 0, top = 0;
    for (uint64_t k = 0; k < function_table_count; k++) {
        const uint32_t a = (uint32_t)function_table[k].addr;
        if (a <= ra && a > best) best = a;
        if (a > top) top = a;
    }
    /* (a return address past the title's last function is another image's: libsre_) */
    if (best && ra < top + 0x10000u) { snprintf(buf, n, "func_%08X+0x%X", best, ra - best); return buf; }
#endif
    snprintf(buf, n, "0x%08X", ra);
    return buf;
}

extern "C" const char* ppu_resume_name(uint32_t addr, char* buf, size_t n)
{
    return func_name(addr, buf, n);
}

static void probe_summary(const char* when)
{
    fprintf(stderr, "[resume-check] %s: samples=%llu resumable=%llu (root lr=%llu zero-bc=%llu"
                    " noreturn=%llu soft-link=%llu partial-model=%llu) not-yet-listed=%llu"
                    " (missing return addresses: %d distinct) bridge=%llu cut=%llu | frames=%llu"
                    " with-continuation=%llu checked-ok | REFUSED: no-ra=%llu call-mismatch=%llu"
                    " bad-sp=%llu frame-shape=%llu exit-unknown=%llu too-deep=%llu unreadable=%llu"
                    " stale-lr=%llu | %u continuations registered\n",
            when, (unsigned long long)s_n_samples.load(), (unsigned long long)s_n_ok.load(),
            (unsigned long long)s_n_root[PPU_RESUME_ROOT_LR].load(),
            (unsigned long long)s_n_root[PPU_RESUME_ROOT_ZERO_BC].load(),
            (unsigned long long)s_n_root[PPU_RESUME_ROOT_NORETURN].load(),
            (unsigned long long)s_n_soft.load(), (unsigned long long)s_n_partial.load(),
            (unsigned long long)s_n_cov.load(), s_nmissing,
            (unsigned long long)s_n_bridge.load(), (unsigned long long)s_n_cut.load(),
            (unsigned long long)s_n_frames.load(), (unsigned long long)s_n_frames_cont.load(),
            (unsigned long long)s_n_err[PPU_RESUME_ERR_NO_RA].load(),
            (unsigned long long)s_n_err[PPU_RESUME_ERR_CALL_MISMATCH].load(),
            (unsigned long long)s_n_err[PPU_RESUME_ERR_SP].load(),
            (unsigned long long)s_n_err[PPU_RESUME_ERR_FRAME_SHAPE].load(),
            (unsigned long long)s_n_err[PPU_RESUME_ERR_EXIT_UNKNOWN].load(),
            (unsigned long long)s_n_err[PPU_RESUME_ERR_DEPTH].load(),
            (unsigned long long)s_n_err[PPU_RESUME_ERR_READ].load(),
            (unsigned long long)s_n_err[PPU_RESUME_ERR_LINK].load(), ppu_cont_count());
    fflush(stderr);
}

/* One sample: a census walk (frames with no continuation are stepped over with
 * the ABI back chain, so every frame that HAS one is still checked against
 * the stack, and every missing return address of the chain is reported, not
 * just the first). Verdicts:
 *   resumable        every frame has a continuation and checks out -- a resume
 *                    of this thread here would be accepted;
 *   not-yet-listed   frames without a continuation (logged once each, in a
 *                    form that pastes into the --cont-list), the rest check out;
 *   REFUSED          a frame WITH a continuation failed a check (frame shape,
 *                    call at ra-4, stale LR, ...): the thing that must stay 0;
 *   bridge / cut     inside the libsre r1-isolation bridge (not walked), or the
 *                    ABI step over an unlisted frame found no sane back chain. */
static void probe(ppu_context* ctx, int kind, uint32_t nid)
{
    /* sc_ra is only meaningful for a syscall issued by code lifted with the
     * store; an older lift (libsre_ns before its relift) leaves the previous
     * one. Consume it so such a syscall reads 0 and is skipped. */
    uint32_t sc_ra = 0;
    if (kind == PPU_PARK_SC) { sc_ra = ctx->sc_ra; ctx->sc_ra = 0; }
    if (++t_probe_n % (uint32_t)s_every) return;
    if (kind == PPU_PARK_SC && !sc_ra) return;
    s_n_samples++;
    if (g_ppu_bridge_depth > 0) { s_n_bridge++; return; }

    ppu_context tmp;
    const ppu_context* c = ctx;
    if (kind == PPU_PARK_SC) { memcpy(&tmp, ctx, sizeof tmp); tmp.sc_ra = sc_ra; c = &tmp; }
    ppu_resume_park park = { kind, nid, 0, 0, 0, 0 };
    static thread_local ppu_resume_chain ch;
    const int err = walk_impl(c, &park, &ch, 1);
    char line[1400], nm[48];
    int with_cont = 0;
    for (int i = 0; i < ch.n; i++) with_cont += ch.f[i].e != nullptr;
    s_n_frames += (uint64_t)ch.n;
    if (err) {
        s_n_err[err & 15]++;
        std::lock_guard<std::mutex> lk(s_log_mx);
        for (int i = 0; i < s_nbad; i++) if (s_bad_ra[i] == ch.err_ra) return;
        if (s_nbad < 64) {
            s_bad_ra[s_nbad++] = ch.err_ra;
            ppu_resume_format_chain(&ch, line, sizeof line);
            fprintf(stderr, "[resume-check] REFUSED tid=%llu %s nid/sc=0x%X:%s\n",
                    (unsigned long long)ctx->thread_id, kind == PPU_PARK_SC ? "sc" : "hle", nid,
                    line);
        }
        return;
    }
    s_n_frames_cont += (uint64_t)with_cont;
    if (ch.cut) s_n_cut++;
    if (ch.soft) s_n_soft++;
    if (ch.partial) s_n_partial++;
    std::lock_guard<std::mutex> lk(s_log_mx);
    if (ch.missing || ch.cut) {
        s_n_cov++;
        for (int i = 0; i < ch.n; i++) {
            if (ch.f[i].e) continue;
            int seen = 0;
            for (int j = 0; j < s_nmissing && !seen; j++) seen = s_missing[j] == ch.f[i].ra;
            if (seen || s_nmissing >= 1024) continue;
            s_missing[s_nmissing++] = ch.f[i].ra;
            /* Pastes into the --cont-list as is: its parser keeps the 0x
             * address and skips the other tokens. */
            fprintf(stderr, "[resume-check] missing 0x%08X (%s) tid=%llu depth=%d\n", ch.f[i].ra,
                    func_name(ch.f[i].ra, nm, sizeof nm), (unsigned long long)ctx->thread_id, i);
        }
        return;
    }
    s_n_ok++;
    s_n_root[ch.root & 3]++;
    uint64_t sig = 1469598103934665603ull;
    for (int i = 0; i < ch.n; i++) sig = (sig ^ ch.f[i].ra) * 1099511628211ull;
    for (int i = 0; i < s_nok_sig; i++) if (s_ok_sig[i] == sig) return;
    if (s_nok_sig < 32) {
        s_ok_sig[s_nok_sig++] = sig;
        ppu_resume_format_chain(&ch, line, sizeof line);
        fprintf(stderr, "[resume-check] RESUMABLE tid=%llu %s nid/sc=0x%X frames=%d:%s\n",
                (unsigned long long)ctx->thread_id, kind == PPU_PARK_SC ? "sc" : "hle", nid, ch.n,
                line);
    }
}

static void probe_hook(ppu_context* ctx, int kind, uint32_t nid)
{
    probe(ctx, kind, nid);
    /* A summary every 10 s of wall time (whichever thread gets there). */
    static std::atomic<int64_t> s_next{0};
    const int64_t now = std::chrono::duration_cast<std::chrono::milliseconds>(
        std::chrono::steady_clock::now().time_since_epoch()).count();
    int64_t nx = s_next.load(std::memory_order_relaxed);
    if (nx == 0) { s_next.compare_exchange_strong(nx, now + 10000); return; }
    if (now >= nx && s_next.compare_exchange_strong(nx, now + 10000)) probe_summary("periodic");
}

static void probe_atexit(void) { probe_summary("exit"); }

static int probe_init(void)
{
    const char* e = getenv("PPU_RESUME_CHECK_EVERY");
    const int every = e ? atoi(e) : 0;
    if (every <= 0) return 0;
    s_every = every;
    g_ppu_resume_probe = probe_hook;
    atexit(probe_atexit);
    fprintf(stderr, "[resume-check] PPU_RESUME_CHECK_EVERY=%d: validating guest chains at every "
                    "%d-th HLE call / syscall per thread (nothing is resumed)\n", every, every);
    return 1;
}
static const int s_probe_installed = probe_init();
