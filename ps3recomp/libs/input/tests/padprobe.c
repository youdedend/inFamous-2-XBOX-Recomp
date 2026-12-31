/*
 * padprobe - the host controllers as cellPad will see them
 *
 * Links pad_host_win.c plus whichever driver files exist (a missing driver
 * resolves to an empty one), runs the real device manager and prints the
 * device list and every port's state as the game would read it.
 *
 *   padprobe [seconds]            stream port state (default 10 s, 0 = until Ctrl+C)
 *   padprobe --list               device list only
 *   padprobe --readonly           never write to a controller (no LEDs, no rumble)
 *   padprobe --raw[=VID:PID]      claim game controllers with a dump driver instead of
 *                                 the real ones: prints caps, feature reports and the
 *                                 first input reports, sends nothing
 *   padprobe --feature=ID[:LEN],..  feature reports read by --raw (e.g. 0x05:41,0x20:64)
 *   padprobe --rumble=PORT[:MS[:STRENGTH[:SMALL]]]
 *                                 one rumble after 1 s (default 250 ms, large motor 80)
 *   padprobe --log                PAD_LOG=1 (per-device detail, first reports in hex)
 *   padprobe --quiet              print a port line only when its buttons/sticks change
 *
 * Build (Windows, from external/ps3recomp; the drivers are optional):
 *   clang-cl /std:c17 /O2 /MD -D_CRT_SECURE_NO_WARNINGS -I include -I libs/input -I libs/system
 *            libs/input/tests/padprobe.c libs/input/pad_host_win.c libs/input/pad_hid_*.c /Fe:padprobe.exe
 */

#include "../pad_host.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#ifdef _WIN32
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <windows.h>

static volatile LONG s_quit;

static BOOL WINAPI on_ctrl(DWORD type)
{
    (void)type;
    InterlockedExchange(&s_quit, 1);
    return TRUE;
}

/* ---- the --raw dump driver ----------------------------------------------*/

static int s_raw_on;
static unsigned s_raw_vid, s_raw_pid;
static struct { int id, len; } s_feat[16];
static int s_nfeat;

static void hexdump(const char* what, const unsigned char* p, int n)
{
    printf("    %s (%d bytes):", what, n);
    for (int i = 0; i < n; i++) {
        if (i % 32 == 0) printf("\n     ");
        printf(" %02X", p[i]);
    }
    printf("\n");
}

static int raw_match(const PadHostDevice* d)
{
    if (!s_raw_on) return 0;
    if (s_raw_vid && d->vid != s_raw_vid) return 0;
    if (s_raw_pid && d->pid != s_raw_pid) return 0;
    return 1000;
}

static int raw_open(PadHostDevice* d)
{
    printf("[raw] %s  %s %04X:%04X ver %04X  usage %02X:%02X  in/out/feature %d/%d/%d  serial \"%s\"\n"
           "      %s\n", d->name, padhost_bus_name(d->bus), d->vid, d->pid, d->version,
           d->usage_page, d->usage, d->in_len, d->out_len, d->feat_len, d->serial, d->path);
    unsigned char buf[1024];
    for (int i = 0; i < s_nfeat; i++) {
        int len = s_feat[i].len > 0 ? s_feat[i].len : d->feat_len;
        if (len <= 0 || len > (int)sizeof buf) len = 64;
        memset(buf, 0, sizeof buf);
        buf[0] = (unsigned char)s_feat[i].id;
        int n = padhost_dev_get_feature(d, buf, len);
        char what[64];
        snprintf(what, sizeof what, "feature 0x%02X, asked %d", s_feat[i].id, len);
        if (n < 0) printf("    %s: failed\n", what);
        else       hexdump(what, buf, n);
    }
    memset(buf, 0, sizeof buf);
    int n = padhost_dev_read(d, buf, (int)sizeof buf, 500);
    if (n < 0) printf("    padhost_dev_read: nothing within 500 ms\n");
    else       hexdump("padhost_dev_read (open-time sync read)", buf, n);
    fflush(stdout);
    return 0;
}

static int raw_parse(PadHostDevice* d, const unsigned char* rep, int len, PadHostPortState* st)
{
    (void)st;
    unsigned* count = (unsigned*)(void*)d->priv;
    if (*count < 3) {
        char what[48];
        snprintf(what, sizeof what, "input report #%u", *count);
        hexdump(what, rep, len);
        fflush(stdout);
    }
    (*count)++;
    return 1;          /* publish (neutral) so the stream shows the report rate */
}

static const PadHostDriver raw_drv = { "raw-dump", PADHOST_KIND_GENERIC, raw_match, raw_open, raw_parse, NULL, NULL };

/* ---- main ----------------------------------------------------------------*/

static void print_port(int p, const PadHostPortState* st, double rate)
{
    char batt[8];
    if (st->battery == 255) snprintf(batt, sizeof batt, "-");
    else                    snprintf(batt, sizeof batt, "%u%%", st->battery);
    printf("p%d %-11s %-3s %04X:%04X btn=%04X ps=%u L(%3u,%3u) R(%3u,%3u) L2=%3u R2=%3u "
           "pr[%3u %3u %3u %3u|%3u %3u %3u %3u|%3u %3u] %s acc(%4u,%4u,%4u) g=%4u bat=%-4s %6.1f/s seq=%u\n",
           p, padhost_kind_name(st->kind), padhost_bus_name(st->bus), st->vid, st->pid,
           st->buttons, st->ps, st->lx, st->ly, st->rx, st->ry,
           st->press[PADHOST_PRESS_L2], st->press[PADHOST_PRESS_R2],
           st->press[0], st->press[1], st->press[2], st->press[3],
           st->press[4], st->press[5], st->press[6], st->press[7], st->press[8], st->press[9],
           st->has_pressure ? "P" : "-", st->sensor_x, st->sensor_y, st->sensor_z, st->sensor_g,
           batt, rate, st->seq);
}

int main(int argc, char** argv)
{
    double seconds = 10;
    int list = 0, quiet = 0;
    int rumble_port = -1, rumble_ms = 250, rumble_large = 80, rumble_small = 0;

    for (int i = 1; i < argc; i++) {
        const char* a = argv[i];
        if (!strcmp(a, "--list")) list = 1;
        else if (!strcmp(a, "--readonly")) padhost_config_set("readonly", "1");
        else if (!strcmp(a, "--log")) padhost_config_set("log", "1");
        else if (!strcmp(a, "--quiet")) quiet = 1;
        else if (!strncmp(a, "--raw", 5)) {
            s_raw_on = 1;
            if (a[5] == '=') sscanf(a + 6, "%x:%x", &s_raw_vid, &s_raw_pid);
        } else if (!strncmp(a, "--feature=", 10)) {
            const char* p = a + 10;
            while (*p && s_nfeat < 16) {
                char* e;
                s_feat[s_nfeat].id = (int)strtol(p, &e, 0);
                s_feat[s_nfeat].len = 0;
                if (*e == ':') s_feat[s_nfeat].len = (int)strtol(e + 1, &e, 0);
                s_nfeat++;
                p = *e == ',' ? e + 1 : e;
                if (e == p && *p != ',') break;
            }
        } else if (!strncmp(a, "--rumble=", 9)) {
            sscanf(a + 9, "%d:%d:%d:%d", &rumble_port, &rumble_ms, &rumble_large, &rumble_small);
        } else if (a[0] >= '0' && a[0] <= '9') {
            seconds = atof(a);
        } else {
            fprintf(stderr, "unknown argument %s (see the comment at the top of padprobe.c)\n", a);
            return 2;
        }
    }
    if (s_raw_on && !s_nfeat) printf("[raw] no --feature list: only caps and input reports\n");
    if (s_raw_on) padhost_register_driver(&raw_drv);
    SetConsoleCtrlHandler(on_ctrl, TRUE);

    {
        const PadHostDriver* dl[16];
        int nd = padhost_drivers(dl, 16);
        printf("HID drivers linked:");
        for (int i = 0; i < nd; i++) printf(" %s", dl[i]->name);
        printf("%s\n", nd ? "" : " none (game controllers show as unclaimed)");
    }
    ULONGLONG t0 = GetTickCount64();
    padhost_init();
    printf("padhost_init: %llu ms, generation %u\n", (unsigned long long)(GetTickCount64() - t0), padhost_generation());

    {
        PadHostDeviceInfo info[64];
        int n = padhost_enum_devices(info, 64);
        printf("padhost_enum_devices: %d\n", n);
        for (int i = 0; i < n && i < 64; i++)
            printf("  [%s] port %d %-12s %-3s %04X:%04X usage %02X:%02X driver/why \"%s\" name \"%s\"%s%s%s\n    %s\n",
                   info[i].claimed ? (info[i].hidden ? "hidden" : "claimed") : "seen", info[i].port,
                   padhost_kind_name(info[i].kind), padhost_bus_name(info[i].bus), info[i].vid, info[i].pid,
                   info[i].usage_page, info[i].usage, info[i].driver, info[i].name,
                   info[i].virt[0] ? " virtual \"" : "", info[i].virt, info[i].virt[0] ? "\"" : "", info[i].path);
        char p1[96];
        int r = padhost_port_describe(0, p1, (int)sizeof p1);
        printf("player 1 (port 0): %s\n", r > 0 ? p1 : r < 0 ? "(busy)" : "no controller");
    }
    fflush(stdout);

    if (!list) {
        u32 last_seq[PADHOST_MAX_PORTS] = { 0 }, rate_seq[PADHOST_MAX_PORTS] = { 0 };
        ULONGLONG last_print[PADHOST_MAX_PORTS] = { 0 }, rate_t[PADHOST_MAX_PORTS] = { 0 };
        double rate[PADHOST_MAX_PORTS] = { 0 };
        PadHostPortState prev[PADHOST_MAX_PORTS];
        memset(prev, 0, sizeof prev);
        unsigned gen = padhost_generation();
        int rumble_state = rumble_port >= 0 ? 1 : 0;
        ULONGLONG start = GetTickCount64();
        while (!s_quit) {
            ULONGLONG now = GetTickCount64();
            double el = (double)(now - start) / 1000.0;
            if (seconds > 0 && el >= seconds) break;
            if (rumble_state == 1 && el >= 1.0) {
                printf("rumble port %d: large %d small %d for %d ms\n", rumble_port, rumble_large, rumble_small, rumble_ms);
                padhost_set_actuator(rumble_port, (u8)rumble_small, (u8)rumble_large);
                rumble_state = 2;
            } else if (rumble_state == 2 && el >= 1.0 + rumble_ms / 1000.0) {
                padhost_set_actuator(rumble_port, 0, 0);
                printf("rumble port %d: off\n", rumble_port);
                rumble_state = 3;
            }
            if (padhost_generation() != gen) {
                gen = padhost_generation();
                printf("generation %u (port assignment changed)\n", gen);
            }
            for (int p = 0; p < PADHOST_MAX_PORTS; p++) {
                PadHostPortState st;
                if (!padhost_get(p, &st)) continue;
                if (now - rate_t[p] >= 1000) {
                    if (rate_t[p]) rate[p] = (double)(st.seq - rate_seq[p]) * 1000.0 / (double)(now - rate_t[p]);
                    rate_t[p] = now;
                    rate_seq[p] = st.seq;
                }
                PadHostPortState a = st, b = prev[p];
                a.seq = b.seq = 0;
                int changed = memcmp(&a, &b, sizeof a) != 0;
                if ((!quiet && (st.seq != last_seq[p] && now - last_print[p] >= 250)) ||
                    (changed && now - last_print[p] >= 50)) {
                    print_port(p, &st, rate[p]);
                    last_print[p] = now;
                }
                last_seq[p] = st.seq;
                prev[p] = st;
            }
            fflush(stdout);
            Sleep(10);
        }
        if (rumble_state == 2) padhost_set_actuator(rumble_port, 0, 0);
    }
    t0 = GetTickCount64();
    padhost_shutdown();
    printf("padhost_shutdown: %llu ms\n", (unsigned long long)(GetTickCount64() - t0));
    return 0;
}

#else
int main(void) { printf("padprobe: Windows only\n"); return 0; }
#endif
