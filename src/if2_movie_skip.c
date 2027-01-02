/*
 * src/if2_movie_skip.c -- instant in-game Bink cutscene cancel (Layer 3) for inFAMOUS 2.
 *
 * Adapted from MIT-licensed code:
 *   SamiEnazi/infamous2-port (engine/libs/game/inf2_movie_skip.c)
 *   Copyright (c) 2026 the infamous2-recomp contributors
 *
 * Permission is hereby granted, free of charge, to any person obtaining a copy
 * of this software and associated documentation files (the "Software"), to deal
 * in the Software without restriction, including without limitation the rights
 * to use, copy, modify, merge, publish, distribute, sublicense, and/or sell
 * copies of the Software, and to permit persons to whom the Software is
 * furnished to do so, subject to the following conditions:
 * The above copyright notice and this permission notice shall be included in
 * all copies or substantial portions of the Software.
 * THE SOFTWARE IS PROVIDED "AS IS", WITHOUT WARRANTY OF ANY KIND, EXPRESS OR
 * IMPLIED, INCLUDING BUT NOT LIMITED TO THE WARRANTIES OF MERCHANTABILITY,
 * FITNESS FOR A PARTICULAR PURPOSE AND NONINFRINGEMENT. IN NO EVENT SHALL THE
 * AUTHORS OR COPYRIGHT HOLDERS BE LIABLE FOR ANY CLAIM, DAMAGES OR OTHER
 * LIABILITY, WHETHER IN AN ACTION OF CONTRACT, TORT OR OTHERWISE, ARISING FROM,
 * OUT OF OR IN CONNECTION WITH THE SOFTWARE OR THE USE OR OTHER DEALINGS IN THE
 * SOFTWARE.
 */
#include "ppu_context.h"

#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#ifdef _WIN32
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <windows.h>
#else
#include <time.h>
#endif

extern uint8_t* vm_base;

/* Optional live host pad poller (provided by cellPad.c / pad_uwp.c). */
typedef struct {
    uint16_t buttons;
    uint8_t  lx, ly, rx, ry;
    uint8_t  l2, r2;
    int      connected;
} if2_padhost_state_t;

/* Match padhost_get signature if linked; weak/optional on non-Windows. */
#ifdef _WIN32
extern int padhost_get(int port, void* out_state);
#endif

/* Hooks registered into sys_fs.c and ppu_fs.cpp. */
extern void (*g_sys_fs_movie_open_hook)(int fd, const char* gpath, const char* hpath);
extern void (*g_sys_fs_movie_close_hook)(int fd);
extern void (*g_ppu_fs_movie_open_hook)(int fd, const char* gpath, const char* hpath);
extern void (*g_ppu_fs_movie_close_hook)(int fd);

#define MS_MAX 8
#define MS_HOLD_MS 500ull   /* hold Menu >= 500ms to cancel */

typedef struct {
    int fd;                 /* -1 = free */
    char name[96];          /* file name without the directory */
    uint32_t w, h, frames;  /* from the .bik header (0 if opened from ISO) */
    uint32_t rate, rate_div;
    unsigned long long t_open_us;
    int done;               /* already cancelled */
} ms_movie;

static ms_movie s_mv[MS_MAX] = {
    { -1 }, { -1 }, { -1 }, { -1 }, { -1 }, { -1 }, { -1 }, { -1 }
};
static volatile int s_nopen = 0;
static volatile long s_lock = 0;

static void ms_lock(void)
{
#ifdef _WIN32
    while (_InterlockedExchange(&s_lock, 1) != 0) { YieldProcessor(); }
#else
    while (__atomic_test_and_set(&s_lock, __ATOMIC_ACQUIRE)) { }
#endif
}

static void ms_unlock(void)
{
#ifdef _WIN32
    _ReadWriteBarrier();
    s_lock = 0;
#else
    __atomic_clear(&s_lock, __ATOMIC_RELEASE);
#endif
}

static unsigned long long ms_now_us(void)
{
#ifdef _WIN32
    static LARGE_INTEGER f;
    LARGE_INTEGER c;
    if (!f.QuadPart) QueryPerformanceFrequency(&f);
    QueryPerformanceCounter(&c);
    return (unsigned long long)(c.QuadPart / f.QuadPart) * 1000000ull +
           (unsigned long long)(c.QuadPart % f.QuadPart) * 1000000ull / (unsigned long long)f.QuadPart;
#else
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (unsigned long long)ts.tv_sec * 1000000ull + (unsigned long long)ts.tv_nsec / 1000ull;
#endif
}

static int ms_enabled(void)
{
    static int on = -1;
    if (on < 0) {
        const char* e = getenv("PS3_MOVIE_SKIP");
        on = (e && e[0] == '0') ? 0 : 1;
    }
    return on;
}

static uint32_t ms_le32(const unsigned char* p)
{
    return (uint32_t)p[0] | ((uint32_t)p[1] << 8) | ((uint32_t)p[2] << 16) | ((uint32_t)p[3] << 24);
}

static int ms_guest_ok(uint32_t a)
{
    return a >= 0x10000u && a < 0xE0000000u && (a & 3u) == 0u;
}

static uint32_t ms_rd_be32(uint32_t a)
{
    uint32_t v;
    memcpy(&v, vm_base + a, 4);
    return __builtin_bswap32(v);
}

int if2_movie_open_now(void) { return s_nopen > 0 && ms_enabled(); }
int if2_movie_playing(void)  { return s_nopen > 0; }

void if2_movie_note_open(int fd, const char* gpath, const char* hpath)
{
    if (!gpath) return;
    if (strstr(gpath, "movies/tv")) return;
    if (!strstr(gpath, "movies/cutscene/")) return;
    const size_t n = strlen(gpath);
    if (n < 4 || strcmp(gpath + n - 4, ".bik") != 0) return;

    unsigned char hd[44];
    memset(hd, 0, sizeof(hd));
    if (hpath && hpath[0]) {
        FILE* f = fopen(hpath, "rb");
        if (f) {
            if (fread(hd, 1, sizeof(hd), f) != sizeof(hd))
                memset(hd, 0, sizeof(hd));
            fclose(f);
        }
    }

    ms_lock();
    for (int i = 0; i < MS_MAX; i++) {
        if (s_mv[i].fd != -1) continue;
        ms_movie* m = &s_mv[i];
        memset(m, 0, sizeof(*m));
        m->fd = fd;
        const char* b = strrchr(gpath, '/');
        snprintf(m->name, sizeof(m->name), "%s", b ? b + 1 : gpath);
        m->frames   = ms_le32(hd + 8);
        m->w        = ms_le32(hd + 20);
        m->h        = ms_le32(hd + 24);
        m->rate     = ms_le32(hd + 28);
        m->rate_div = ms_le32(hd + 32);
        m->t_open_us = ms_now_us();
        m->done = 0;
        s_nopen++;
        break;
    }
    ms_unlock();
}

void if2_movie_note_close(int fd)
{
    if (fd < 0 || s_nopen == 0) return;
    ms_lock();
    for (int i = 0; i < MS_MAX; i++) {
        if (s_mv[i].fd == fd) {
            s_mv[i].fd = -1;
            if (s_nopen > 0) s_nopen--;
            break;
        }
    }
    ms_unlock();
}

/* Cancel any active cutscene request matching m (or fallback when m->frames==0). */
static int ms_cancel_movie(ms_movie* m)
{
#ifdef IF2_EBOOT_V104
    if (!vm_base || !m || m->done) return 0;
    static const uint32_t kMgrPtr[2] = { 0x0099FE4Cu, 0x009AC698u };
    const uint32_t cancel_be = __builtin_bswap32((uint32_t)-132);

    for (int p = 0; p < 2; p++) {
        const uint32_t mgr = ms_rd_be32(kMgrPtr[p]);
        if (!ms_guest_ok(mgr)) continue;
        const uint32_t arr = ms_rd_be32(mgr + 64u);
        const uint32_t cnt = ms_rd_be32(mgr + 68u);
        if (!ms_guest_ok(arr) || cnt == 0u || cnt > 4096u) continue;

        for (uint32_t k = 0; k < cnt; k++) {
            const uint32_t rq = arr + k * 140u;
            if (!ms_guest_ok(rq)) break;
            const uint32_t state = ms_rd_be32(rq + 28u);
            if (state > 4u) continue;
            const uint32_t hbink = ms_rd_be32(rq + 68u);
            if (!ms_guest_ok(hbink)) continue;

            const uint32_t bw      = ms_rd_be32(hbink + 0u);
            const uint32_t bh      = ms_rd_be32(hbink + 4u);
            const uint32_t bframes = ms_rd_be32(hbink + 8u);
            const uint32_t bcur    = ms_rd_be32(hbink + 12u);

            int match = 0;
            if (m->frames > 0) {
                match = (bw == m->w && bh == m->h && bframes == m->frames);
            } else {
                /* ISO fallback: fopen failed so header is 0; match any active HD/SD Bink stream. */
                match = (bw >= 640u && bh >= 360u && bframes > 0u);
            }
            if (!match) continue;

            volatile uint32_t* err_ptr = (volatile uint32_t*)(vm_base + rq + 88u);
#ifdef _WIN32
            if ((uint32_t)_InterlockedCompareExchange((volatile LONG*)err_ptr, (LONG)cancel_be, 0) == 0u)
#else
            uint32_t expected = 0u;
            if (__atomic_compare_exchange_n(err_ptr, &expected, cancel_be, 0, __ATOMIC_ACQ_REL, __ATOMIC_RELAXED))
#endif
            {
                m->done = 1;
                fprintf(stderr, "[movie] skipped %s (frame %u/%u)\n",
                        m->name, bcur, bframes);
                fflush(stderr);
                return 1;
            }
        }
    }
#else
    (void)m;
#endif
    return 0;
}

static void ms_cancel_all_open(void)
{
    ms_lock();
    for (int i = 0; i < MS_MAX; i++) {
        if (s_mv[i].fd != -1 && !s_mv[i].done) {
            ms_cancel_movie(&s_mv[i]);
        }
    }
    ms_unlock();
}

/* Evaluate skip trigger from PS3/Xbox button mask:
 *   - LB + RB + Menu (Start): instant cancel
 *   - Hold Menu (Start) >= 500ms: cancel
 * Bit masks match cellPad digital[0]/digital[1] or XInput standard bits:
 *   START=0x0008 (PS3) / 0x0010 (XInput), L1=0x0400 / LB=0x0100, R1=0x0800 / RB=0x0200. */
static void ms_eval_buttons(int menu_held, int lb_rb_menu)
{
    static unsigned long long s_hold_start_us = 0;
    static int s_was_held_at_open = 0;
    static int s_last_nopen = 0;

    if (s_nopen == 0) {
        s_hold_start_us = 0;
        s_was_held_at_open = 0;
        s_last_nopen = 0;
        return;
    }
    if (s_last_nopen == 0 && s_nopen > 0) {
        s_last_nopen = s_nopen;
        s_was_held_at_open = (menu_held || lb_rb_menu) ? 1 : 0;
        s_hold_start_us = 0;
    }
    if (s_was_held_at_open) {
        if (!menu_held && !lb_rb_menu) s_was_held_at_open = 0;
        return;
    }
    if (lb_rb_menu) {
        ms_cancel_all_open();
        s_hold_start_us = 0;
        return;
    }
    if (menu_held) {
        unsigned long long now = ms_now_us();
        if (s_hold_start_us == 0) s_hold_start_us = now;
        else if ((now - s_hold_start_us) >= MS_HOLD_MS * 1000ull) {
            ms_cancel_all_open();
            s_hold_start_us = 0;
        }
    } else {
        s_hold_start_us = 0;
    }
}

/* Called from frame_clock (src/main.cpp) even when unskippable cutscenes stop polling cellPadGetData. */
void if2_movie_skip_tick(void)
{
    if (!if2_movie_open_now()) {
        ms_eval_buttons(0, 0);
        return;
    }
    int menu_held = 0;
    int lb_rb_menu = 0;

#if defined(_WIN32) && !defined(PS3RECOMP_UWP)
    if (GetForegroundWindow() != NULL) {
        if ((GetAsyncKeyState(VK_RETURN) & 0x8000) || (GetAsyncKeyState(VK_ESCAPE) & 0x8000))
            menu_held = 1;
    }
#endif

    ms_eval_buttons(menu_held, lb_rb_menu);
}

/* Called from cellPadGetData when the guest polls the pad. */
void if2_movie_skip_on_pad(uint16_t d0, uint16_t d1)
{
    if (!if2_movie_open_now()) {
        ms_eval_buttons(0, 0);
        return;
    }
    /* PS3 CellPad: d0 bit 3 = START (0x08); d1 bit 2 = L1 (0x04), bit 3 = R1 (0x08). */
    const int menu_held  = (d0 & 0x0008u) != 0;
    const int lb_rb_menu = menu_held && ((d1 & 0x000Cu) == 0x000Cu);
    ms_eval_buttons(menu_held, lb_rb_menu);
}

void if2_movie_skip_configure(void)
{
    g_sys_fs_movie_open_hook  = if2_movie_note_open;
    g_sys_fs_movie_close_hook = if2_movie_note_close;
    g_ppu_fs_movie_open_hook  = if2_movie_note_open;
    g_ppu_fs_movie_close_hook = if2_movie_note_close;
}
