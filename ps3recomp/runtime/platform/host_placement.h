/*
 * host_placement.h -- opting a host thread out of HOST_PLACEMENT's restriction.
 *
 * HOST_PLACEMENT (runtime/syscalls/lv2_register.c, NOTES 2026-10-27 PF1) gives
 * the frame clock and the SPU workers cores of their own and confines every
 * other thread of the process to the remaining cores (the process's default CPU
 * sets). A pool the game waits for -- the save-state codec workers (ss_file.c)
 * -- calls this at its start to run on every core again (its own CPU sets
 * override the default), so a load reads as fast as before. No default set
 * (placement off, or not decided yet): nothing to do. Placement only.
 */
#ifndef PS3_HOST_PLACEMENT_H
#define PS3_HOST_PLACEMENT_H

#ifdef _WIN32
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <windows.h>
#include <stdlib.h>

static inline void ps3_host_unplace_thread(void)
{
    ULONG n = 0;
    if (!GetProcessDefaultCpuSets(GetCurrentProcess(), NULL, 0, &n) && GetLastError() != ERROR_INSUFFICIENT_BUFFER)
        return;
    if (!n) return;                                  /* no default set: the thread runs anywhere already */
    ULONG len = 0;
    GetSystemCpuSetInformation(NULL, 0, &len, GetCurrentProcess(), 0);
    unsigned char* buf = len ? (unsigned char*)malloc(len) : NULL;
    if (!buf) return;
    if (GetSystemCpuSetInformation((PSYSTEM_CPU_SET_INFORMATION)buf, len, &len, GetCurrentProcess(), 0)) {
        ULONG ids[256]; ULONG k = 0;
        for (ULONG o = 0; o < len && k < 256; ) {
            const SYSTEM_CPU_SET_INFORMATION* si = (const SYSTEM_CPU_SET_INFORMATION*)(buf + o);
            if (!si->Size) break;
            if (si->Type == CpuSetInformation) ids[k++] = si->CpuSet.Id;
            o += si->Size;
        }
        if (k) SetThreadSelectedCpuSets(GetCurrentThread(), ids, k);
    }
    free(buf);
}
#else
static inline void ps3_host_unplace_thread(void) {}
#endif

#endif /* PS3_HOST_PLACEMENT_H */
