/*
 * chain_trace.h -- the walker's side of CHAIN_TRACE (runtime/syscalls/sys_timer.c;
 * NOTES 2026-10-27, PF1): the frame's PPU -> RSX -> SPU chain, one CSV row per
 * main-thread kicker wait.
 *
 * The RSX walker (rsx_commands.c, cellGcmSys.c, rsx_d3d12_backend.c) stamps its
 * readback, the back-end label after it, its present and its idle waits through
 * this block, which sys_timer.c fills when CHAIN_TRACE is set. Header only: the
 * block is a __declspec(selectany) definition (as guest_clock.h), so any file can
 * include this without linking sys_timer.c (unit tests that build one file stay
 * unchanged); with nothing installed every stamp is one load. Windows only.
 */
#ifndef PS3RECOMP_CHAIN_TRACE_H
#define PS3RECOMP_CHAIN_TRACE_H

#ifdef _WIN32
#  ifdef __cplusplus
extern "C" {
#  endif
typedef struct {
    volatile int on;                     /* > 0: recording (set after the hooks) */
    void (*note)(int kind);              /* 1 readback begin, 2 readback end, 3 a back-end label, 4 a present */
    void (*idle)(int kind, double ms);   /* the walker's idle wait: 0 a semaphore acquire, 1 put, 2 other */
} ps3_chain_hooks;
__declspec(selectany) ps3_chain_hooks g_ps3_chain = { 0, 0, 0 };
#  ifdef __cplusplus
}
#  endif

static __inline int ps3_chain_on(void) { return g_ps3_chain.on > 0; }
static __inline void ps3_chain_stamp(int kind)
{
    if (g_ps3_chain.on > 0 && g_ps3_chain.note) g_ps3_chain.note(kind);
}
static __inline void ps3_chain_idle_ms(int kind, double ms)
{
    if (g_ps3_chain.on > 0 && g_ps3_chain.idle) g_ps3_chain.idle(kind, ms);
}
#else
static inline int ps3_chain_on(void) { return 0; }
static inline void ps3_chain_stamp(int kind) { (void)kind; }
static inline void ps3_chain_idle_ms(int kind, double ms) { (void)kind; (void)ms; }
#endif

#endif /* PS3RECOMP_CHAIN_TRACE_H */
