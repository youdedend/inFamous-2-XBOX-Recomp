/*
 * ps3recomp - PPU continuations: resume a parked guest thread from its guest
 * stack (save states, M3).
 *
 * A guest thread parked at an HLE call or a syscall is resumed -- in a new
 * host thread, even in a new process -- by re-issuing the parked call and then
 * doing what `blr` does on the hardware: continue the guest function that LR
 * names, at that return address, until the thread's root. Lifted functions
 * return to their HOST caller, which does not exist any more after a restore,
 * so `ppu_lifter.py --cont-list` emits the rest of every function that can sit
 * on a parked chain a second time, as a continuation entered at a return
 * address (generated <base>_cont.cpp). Each continuation reloads r14-r31 and
 * LR from the guest frame on its way out, exactly as the guest does, and
 * returns to us with ctx->lr naming the next frame to continue.
 *
 * This file is that runtime half:
 *   - the continuation table, registered by every generated _cont.cpp at
 *     static-init time and keyed by guest return address;
 *   - chain validation: walk a parked thread's guest back chain and refuse,
 *     with a reason, anything a resume could not rebuild exactly;
 *   - the dispatcher: re-issue the parked call, then run continuations until
 *     the thread's root.
 * Nothing here runs unless a caller asks for it (or PPU_RESUME_CHECK_EVERY is
 * set -- a diagnostic that validates live chains without resuming anything).
 *
 * The parked context is the thread's ppu_context at the ENTRY of the HLE call
 * (ps3_hle_call) or of the syscall (lv2_syscall): nothing done yet, so
 * re-issuing it is exactly the call the thread was about to make.
 */
#ifndef PPU_RESUME_H
#define PPU_RESUME_H

#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

struct ppu_context;

/* One continuation. MUST stay layout-identical to the copy ppu_lifter.py
 * emits into <base>_cont.cpp (CONT_PREAMBLE); ppu_cont_register refuses a
 * table whose ABI number or entry size differs. */
#define PPU_CONT_ABI 1
typedef struct ppu_cont_entry {
    uint32_t ra;          /* guest return address */
    uint32_t owner;       /* guest start of the lifted function it is cloned from */
    void   (*fn)(struct ppu_context* ctx);
    uint32_t callee;      /* call_kind BL/BCL: the branch target at ra-4 */
    int32_t  r1_off;      /* exit model: r1 = (r1 at ra | back chain) + r1_off */
    int32_t  lr_off;      /* exit model: LR = mem[(r1 at ra | back chain) + lr_off] */
    uint8_t  call_kind;   /* PPU_CONT_CALL_* */
    uint8_t  exit_kind;   /* PPU_CONT_EXIT_* */
    uint8_t  exit_flags;  /* PPU_CONT_F_* */
    uint8_t  reserved;
} ppu_cont_entry;

/* The call at ra-4 (checked against the guest code in memory). */
enum { PPU_CONT_CALL_BL = 1, PPU_CONT_CALL_INDIRECT = 2, PPU_CONT_CALL_SC = 3,
       PPU_CONT_CALL_BCL = 4 };
/* How the continuation leaves the frame it runs in (the lifter's exit model:
 * a dataflow over the guest code from ra to every return). */
enum { PPU_CONT_EXIT_UNKNOWN = 0,   /* not modelled: a chain through it is refused */
       PPU_CONT_EXIT_RETURNS = 1,   /* every return agrees on r1_off / lr_off */
       PPU_CONT_EXIT_NORETURN = 2 }; /* never returns (a thread's main loop, exit) */
enum { PPU_CONT_F_R1_BC = 1,        /* r1 at return = back chain word + r1_off (alloca, `ld r1,0(r1)`) */
       PPU_CONT_F_LR_BC = 2,        /* LR slot is back chain + lr_off, else r1 at ra + lr_off */
       PPU_CONT_F_LR_W32 = 4,       /* LR slot is a 32-bit word */
       PPU_CONT_F_PARTIAL = 8 };    /* some paths could not be followed (model from the rest) */

/* Called by generated code (static init). Returns 1 if the table was taken. */
int  ppu_cont_register(const ppu_cont_entry* table, uint32_t count, uint32_t entry_size,
                       uint32_t abi, const char* image);
/* A generated continuation was entered with a return address it does not
 * hold: a table/clone mismatch. Fatal. */
void ppu_cont_bad_entry(struct ppu_context* ctx, uint32_t owner, uint32_t ra);

const ppu_cont_entry* ppu_cont_lookup(uint32_t ra);
uint32_t ppu_cont_count(void);
/* A hash of the table (every return address and exit kind): what a
 * save-state slot file records of the build that made it. */
uint64_t ppu_cont_hash(void);

/* ---- a parked thread ---------------------------------------------------- */
/* PPU_PARK_WAIT (save states M4c): a thread parked INSIDE a blocking wait of
 * an HLE call or a syscall (an S3 park), not at its entry. Its context holds
 * the call's entry arguments still (each wait site is audited for it), so
 * the call is either re-issued from its entry, as for HLE / SC, or finished
 * by a RESUMER -- the rest of the call from the park point, the wait owner's
 * code (runtime/savestate/ss_core.h's resumer table) -- and then the
 * continuations run from sc_ra (wait_sc) or lr, as for HLE / SC. */
enum { PPU_PARK_NONE = 0, PPU_PARK_HLE = 1, PPU_PARK_SC = 2, PPU_PARK_WAIT = 3 };

struct ppu_resume_park;
typedef void (*ppu_resume_wait_fn)(struct ppu_context* ctx, const struct ppu_resume_park* park);

typedef struct ppu_resume_park {
    int      kind;        /* PPU_PARK_HLE (ctx = ps3_hle_call entry) / PPU_PARK_SC (lv2_syscall entry) /
                           * PPU_PARK_WAIT (ctx = inside the call's wait) */
    uint32_t nid;         /* PPU_PARK_HLE, a WAIT in an HLE call: the NID to re-issue */
    uint32_t root_lr;     /* LR the thread's entry function was called with (0 for lv2 threads and main) */
    uint32_t stack_lo;    /* optional bounds of the thread's guest stack, [lo, hi); 0/0 = unchecked */
    uint32_t stack_hi;
    uint32_t root_sp;     /* optional: r1 the entry function was called with; the chain must
                           * reach root_lr with exactly this r1 (0 = unchecked) */
    /* PPU_PARK_WAIT (appended, M4c) */
    int      wait_sc;     /* 1: a syscall's wait (first return address sc_ra; re-issue lv2_syscall),
                           * 0: an HLE call's (lr; re-issue ps3_hle_call(nid)) */
    ppu_resume_wait_fn resume;   /* the rest of the call from the park; NULL: re-issue */
    void*    user;        /* for resume */
} ppu_resume_park;
/* The first return address of a parked call: sc_ra for a syscall (or a
 * syscall's wait), lr for an HLE call. */
uint32_t ppu_resume_park_ra(const struct ppu_context* ctx, const ppu_resume_park* park);

/* ---- chain validation --------------------------------------------------- */
#define PPU_RESUME_MAX_FRAMES 64

enum { PPU_RESUME_OK = 0,
       PPU_RESUME_ERR_NO_RA,          /* the parked call has no return address (sc_ra 0: unrelifted code) */
       PPU_RESUME_ERR_NO_CONT,        /* a return address with no continuation: list it, relift */
       PPU_RESUME_ERR_CALL_MISMATCH,  /* the guest code at ra-4 is not the call the table says */
       PPU_RESUME_ERR_SP,             /* r1 / back chain out of range, misaligned or not increasing */
       PPU_RESUME_ERR_FRAME_SHAPE,    /* back chain != r1 + the continuation's static frame size */
       PPU_RESUME_ERR_EXIT_UNKNOWN,   /* the continuation's exit is not modelled */
       PPU_RESUME_ERR_DEPTH,          /* more than PPU_RESUME_MAX_FRAMES frames */
       PPU_RESUME_ERR_READ,           /* a stack word outside guest memory */
       PPU_RESUME_ERR_LINK,           /* a frame returns into a call to a leaf, which
                                       * cannot have made it: a stale saved LR */
       PPU_RESUME_ERR_ROOT };         /* the chain reaches root_lr at an r1 other than
                                       * park->root_sp (a 0 saved LR that is not the root's) */

/* How the walk reached the end of the chain. */
enum { PPU_RESUME_ROOT_LR = 1,        /* the next return address is park->root_lr */
       PPU_RESUME_ROOT_ZERO_BC = 2,   /* a frame whose back chain is 0 (the process's first frame) */
       PPU_RESUME_ROOT_NORETURN = 3 }; /* a continuation that never returns */

typedef struct ppu_resume_frame {
    uint32_t ra;                 /* return address continued at */
    uint32_t sp;                 /* r1 at ra */
    const ppu_cont_entry* e;     /* its continuation */
    uint8_t  link;               /* 0 not checked, 1 consistent, 2 SOFT mismatch (see .c) */
} ppu_resume_frame;

typedef struct ppu_resume_chain {
    int      n;                  /* frames in f[] */
    int      err;                /* PPU_RESUME_OK or PPU_RESUME_ERR_* */
    int      root;               /* PPU_RESUME_ROOT_* when err == OK */
    int      soft;               /* soft link mismatches (reported, not refused) */
    int      partial;            /* frames whose exit model is PARTIAL */
    int      missing;            /* census walks (the probe) only: frames with no continuation */
    int      cut;                /* census: an unlisted frame's back chain did not lead on */
    uint32_t err_ra, err_sp;     /* where it failed */
    ppu_resume_frame f[PPU_RESUME_MAX_FRAMES];
    char     why[200];
} ppu_resume_chain;

/* The first return address of a thread parked with this context. */
uint32_t ppu_resume_first_ra(const struct ppu_context* ctx, int kind);

/* Walk and validate the chain a resume of `ctx` would run. 0 = resumable. */
int ppu_resume_walk(const struct ppu_context* ctx, const ppu_resume_park* park,
                    ppu_resume_chain* out);
/* The same walk, but a frame with no continuation is stepped over with the
 * ABI back chain (counted in out->missing, the walk goes on) so that every
 * missing return address of the chain is found, not just the first; a chain
 * is resumable only when the result is 0 AND out->missing == 0. An error
 * after a missing frame may come from that ABI step, not from the stack. */
int ppu_resume_walk_census(const struct ppu_context* ctx, const ppu_resume_park* park,
                           ppu_resume_chain* out);
/* "func_XXXXXXXX+0xOFF" for a guest address (the lifted function table), or
 * "0xXXXXXXXX". For logs: a linear scan of the table. */
const char* ppu_resume_name(uint32_t addr, char* buf, size_t n);

/* One line per frame into buf (for logs). */
void ppu_resume_format_chain(const ppu_resume_chain* c, char* buf, size_t n);
const char* ppu_resume_strerror(int err);

/* ---- the dispatcher ----------------------------------------------------- */
/* The hardware's `blr`, done in software: run the continuation for `ra`,
 * drain its trampolines, continue at ctx->lr, ... until ra == root_lr.
 * Returns the number of continuations run; never returns if one of them
 * never returns (a thread's main loop). A return address with no
 * continuation is fatal (validate first). */
uint32_t ppu_resume_dispatch(struct ppu_context* ctx, uint32_t ra, uint32_t root_lr);

/* Resume a parked thread on the calling host thread: *ctx = the parked
 * context, re-issue the parked call (ps3_hle_call / lv2_syscall) -- or, for
 * PPU_PARK_WAIT with a resumer, finish it with park->resume --, then
 * ppu_resume_dispatch from its return address to park->root_lr. The caller
 * provides the thread root (the host thread proc's setjmp / exit handling)
 * and must have validated the chain. */
uint32_t ppu_resume_run(struct ppu_context* ctx, const ppu_resume_park* park);

#ifdef __cplusplus
}
#endif

#endif /* PPU_RESUME_H */
