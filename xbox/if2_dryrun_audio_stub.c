/* Round 1 dry-run audio lifecycle stub.
 *
 * The public UWP target deliberately does not compile cellAudio.c or link
 * XAudio2.  The shell still has the same PLM call sites as the guest-runtime
 * target; these two no-op hooks keep that guest-free package linkable.  They
 * do not initialize audio or claim an audio device test.
 */
#include "../ps3recomp/libs/audio/cellAudio.h"

/* This file is listed only by the guest-free dry-run target. */
void cellAudio_host_suspend(void) {}
void cellAudio_host_resume(void) {}
