/*
 * C half of test_ss_selfresume.cpp: the guest thread table ss_core.c reads
 * (g_ppu_threads). The C++ half cannot declare it -- its ppu_context may come
 * from a lifter-generated header, which cannot share a TU with
 * runtime/syscalls/sys_ppu_thread.h.
 */
#include "../../syscalls/sys_ppu_thread.h"
#include <string.h>

ppu_thread_info g_ppu_threads[PPU_THREAD_MAX];
/* sys_ppu_thread.c's PPUT hook (arming sets it) */
int (*g_ppu_ss_park_of)(unsigned tid, int* at, int* tier, uint32_t* num, uint32_t* obj,
                        const ppu_context** ctx, struct ss_sr_root* root, int* root_valid);

void ss_test_thread(unsigned tid, unsigned stack_lo, unsigned stack_hi, const char* name)
{
    if (tid == 0 || tid > PPU_THREAD_MAX) return;
    ppu_thread_info* t = &g_ppu_threads[tid - 1];
    t->state = PPU_THREAD_STATE_RUNNING;
    t->stack_addr = stack_lo;
    t->stack_size = stack_hi - stack_lo;
    strncpy(t->name, name, sizeof t->name - 1);
}
