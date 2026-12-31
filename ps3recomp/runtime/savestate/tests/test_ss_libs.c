/*
 * test_ss_libs -- save states M4c: the HLE libraries' sections (AUDI, PAD_,
 * SUTL, MISC) through a LOAD, on the real library files (libs/), the real
 * pad host (no physical controller: PAD_NO_HOST) and ss_state.c, each
 * library driven through its own guest calls on a fake guest arena:
 *
 *   Z   nothing initialised yet: SAVE, held. cellAudio initialised and a port
 *       opened; LOAD Z: the library is not initialised again, its mixer
 *       (the session's) still the only one, and the guest's own
 *       cellAudioInit afterwards succeeds without starting a second.
 *   A   every library holds state: two audio ports and a notify key; the pad
 *       (port settings, a motor request), a keyboard in packet mode with a
 *       packet unread, a mouse with motion unread; sysutil callbacks, three
 *       events and two completions queued, a disc-change callback; a
 *       no-button dialog with its grace period running; a trophy context and
 *       handle; an HTTP client and transaction; a NetCtl handler; the video-
 *       out gamma; cellResc's display mode; a game-data check session; two
 *       modules loaded. SAVE, held.
 *   B   all of it changed: a port started, one closed, another opened; more
 *       packets and motion; callbacks swapped, events and completions added;
 *       the dialog closed; contexts and transactions replaced; the handler
 *       removed; gamma, display mode, check session and module set changed.
 *   LOAD A  check_image, teardown (every library at its boot state: checked
 *       by a capture), restore; the fidelity check (capture again, compare:
 *       the four sections equal); then each library answers its guest calls
 *       as at A -- the ports' status, the packet, the callbacks and
 *       completions delivered in A's order to A's OPDs, the dialog open, the
 *       gamma, the display mode, the modules -- and the mixer is still one.
 *   Q   cellAudioQuit (the host side gone: no device, no mixer), then LOAD A
 *       again: the device made at the restore, the mixer at the release.
 *   refusals  the parts' puts without apply -- what check_image runs before
 *       anything stops -- on A's own records made to lie: a port number no
 *       port has, a port record with another port's windows, an event out of
 *       the ring's order or past its 31 entries; each refused, naming it.
 *
 * The coordinator is not linked: the guest clock is frozen by hand around
 * each capture and load (the coordinator's freeze), the mixer is not parked
 * (its ports are stopped whenever an image is taken or compared, so its
 * reads change nothing), and the four sections' ops are called in their
 * order. GCM_ is registered by cellSysmodule.c too: an empty part stands in
 * for cellGcmSys.c.
 *
 * Build and run from external/ps3recomp (a local libstest.sh wrapper):
 *   clang-cl /nologo /O1 /MD /std:c17 -D_CRT_SECURE_NO_WARNINGS -Iinclude -Ilibs/system -Ilibs/input
 *            -Ilibs/audio -Ilibs/video -Ilibs/network -Ilibs/misc -Ilibs/hardware -Iruntime/ppu
 *            runtime/savestate/tests/test_ss_libs.c runtime/savestate/ss_state.c
 *            libs/audio/cellAudio.c libs/input/cellPad.c libs/input/cellKb.c libs/input/cellMouse.c
 *            libs/input/pad_host_win.c libs/input/pad_hid_generic.c libs/input/pad_hid_sony.c
 *            libs/input/pad_hid_switch.c libs/system/options.c libs/system/cellSysmodule.c
 *            libs/system/cellSysutil.c libs/system/cellGame.c libs/system/cellMsgDialog.c
 *            libs/system/cellSaveData.c libs/network/sceNpTrophy.c libs/network/cellHttp.c
 *            libs/network/cellNetCtl.c libs/network/cellSsl.c libs/network/cellHttps.c libs/network/sceNp.c
 *            libs/video/cellVideoOut.c libs/video/cellResc.c libs/video/rsx_videoout_gamma.c
 *            libs/misc/cellOskDialog.c libs/hardware/cellCamera.c libs/hardware/cellGem.c
 *            /Fe:test_ss_libs.exe /link /FORCE:UNRESOLVED
 *   test_ss_libs.exe <an empty scratch directory: the trophy files go there>
 * (/FORCE:UNRESOLVED: the libraries reach more of the runtime than any path
 * here calls.) Exit status 0 = pass.
 */
#include "../ss_state.h"
#include "../ss_core.h"
#include "../../platform/guest_clock.h"
#include <windows.h>
#include <direct.h>
#include <stdarg.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static int g_fail;
#define CHECK(c, ...) do { if (!(c)) { g_fail = 1; printf("FAIL %s:%d: ", __FILE__, __LINE__); \
                                         printf(__VA_ARGS__); printf("\n"); } } while (0)

/* ---- what the libraries link against, kept small ---- */
uint8_t* vm_base;
uint32_t ppu_vm_size;
int g_resv_store_active;
uint32_t g_ww_lo, g_ww_hi;
const char* ppu_vfs_root = ".";
void ppu_resv_break_store(uint64_t ea) { (void)ea; }
void ps3_ww_report_inline(uint32_t a, uint64_t v, int w) { (void)a; (void)v; (void)w; }
int  spu_coh_is_reserved(uint32_t a) { (void)a; return 0; }
void spu_coh_notify_write(uint32_t a) { (void)a; }
void spu_coh_ppu_atomic_note(uint32_t a) { (void)a; }
void spu_lockline_lock(void) {}
void spu_lockline_unlock(void) {}
/* the out-of-line guest writers cellKb.c / cellMouse.c declare (big-endian) */
void vm_write8(unsigned long long a, unsigned char v) { vm_base[(uint32_t)a] = v; }
void vm_write16(unsigned long long a, unsigned short v) { v = _byteswap_ushort(v); memcpy(vm_base + (uint32_t)a, &v, 2); }
void vm_write32(unsigned long long a, unsigned int v) { v = _byteswap_ulong(v); memcpy(vm_base + (uint32_t)a, &v, 4); }
void ps3_hle_register_ctx(uint32_t nid, const char* name, void* fn) { (void)nid; (void)name; (void)fn; }
/* sys_event.c: the notify queues (none exists here: the mixer posts nothing) */
int sys_event_queue_push_by_id(uint32_t q, uint64_t s, uint64_t d1, uint64_t d2, uint64_t d3)
{ (void)q; (void)s; (void)d1; (void)d2; (void)d3; return 0; }
uint32_t sys_event_find_queue_by_key(uint64_t key) { (void)key; return 0; }
uint32_t sys_event_queue_create_direct(uint64_t key, int32_t size) { (void)key; (void)size; return 0x40; }
int sys_event_queue_fill_by_id(uint32_t q, int* cap) { (void)q; *cap = 0; return 0; }
/* ss_core.c: the mixer's park point, never asked here; the mixers counted */
volatile long g_ss_mix_req;
static volatile LONG s_mixers;
void ss_mixer_present(int on) { InterlockedExchangeAdd(&s_mixers, on ? 1 : -1); }
void ss_mixer_park_point(int fill, int cap) { (void)fill; (void)cap; }
void ss_ui_notify(unsigned ms, const char* fmt, ...) { (void)ms; (void)fmt; }
/* GCM_ (registered by cellSysmodule.c): an empty cellGcmSys / rsx_report part */
static uint32_t s_gcm_dummy;
static const ss_field k_gcm_f[] = { SS_FIELD_AS("dummy", s_gcm_dummy) };
const ss_list cellGcmSys_ss_list = SS_LIST("gcm", k_gcm_f);
typedef struct { uint32_t dummy; } gcm_report_rec;
static gcm_report_rec s_report;
static const ss_field k_report_f[] = { SS_MEMBER(gcm_report_rec, dummy) };
const ss_list g_ss_list_gcm_report = SS_LIST("rsx_report", k_report_f);
int  cellGcmSys_ss_check(char* why, size_t n) { (void)why; (void)n; return 0; }
void cellGcmSys_ss_ref_queue(const void** a, uint32_t* na, const void** b, uint32_t* nb)
{ *a = *b = &s_gcm_dummy; *na = *nb = 0; }
const void* cellGcmSys_ss_imm_verts(uint64_t* n, uint64_t* cap) { *n = 0; if (cap) *cap = 0; return &s_gcm_dummy; }
uint64_t cellGcmSys_ss_size(void) { return 0; }
uint64_t cellGcmSys_ss_acq_age(void) { return 0; }
uint64_t cellGcmSys_ss_park_age(void) { return 0; }
int  rsx_report_ss_check(char* why, size_t n) { (void)why; (void)n; return 0; }
const void* rsx_report_ss_record(void) { return &s_report; }

/* ---- the guest calls used (guest addresses in pointer parameters) ---- */
typedef int32_t s32;
#define EA(x) ((void*)(uintptr_t)(x))
s32 cellAudioInit(void);
s32 cellAudioQuit(void);
s32 cellAudioPortOpen(const void* param, void* portNum);
s32 cellAudioPortClose(uint32_t port);
s32 cellAudioPortStart(uint32_t port);
s32 cellAudioPortGetStatus(uint32_t port, void* status);
s32 cellAudioSetNotifyEventQueue(uint64_t key);
s32 cellPadInit(uint32_t max_connect);
s32 cellPadSetPortSetting(uint32_t port, uint32_t setting);
s32 cellPadSetActDirect(uint32_t port, void* param);
s32 cellKbInit(uint32_t max_connect);
s32 cellKbSetReadMode(uint32_t port, uint32_t rmode);
s32 cellKbGetData(uint32_t port, void* data);
void cellKb_keyEvent(uint32_t port, uint16_t keycode, int pressed);
s32 cellMouseInit(uint32_t max_connect);
void cellMouse_moveEvent(uint32_t port, int8_t dx, int8_t dy);
s32 cellSysmoduleLoadModule(uint16_t id);
s32 cellSysmoduleUnloadModule(uint16_t id);
s32 cellSysmoduleIsLoaded(uint16_t id);
s32 cellSysutilRegisterCallback(s32 slot, void* func, void* userdata);
s32 cellSysutilUnregisterCallback(s32 slot);
void cellSysutilQueueEvent(int slot, uint32_t status, uint32_t param);
s32 cellSysutilQueueGuestCallback(uint32_t opd, uint64_t a0, uint64_t a1);
s32 cellSysutilCheckCallback(void);
s32 cellDiscGameRegisterDiscChangeCallback(void (*cb)(void*), void* arg);
typedef void (*guest_caller_fn)(uint32_t opd, uint64_t, uint64_t, uint64_t, uint64_t, uint64_t, uint64_t,
                                uint64_t, uint64_t);
extern guest_caller_fn g_ps3_guest_caller;
s32 cellMsgDialogOpen2(uint32_t type, const char* msg, void* cb, void* userdata, void* ext);
s32 cellMsgDialogClose(float delay);
s32 cellMsgDialogProgressBarInc(uint32_t bar, uint32_t delta);
s32 sceNpTrophyInit(void* pool, uint32_t size, uint32_t container, uint64_t options);
s32 sceNpTrophyCreateContext(void* ctx, const void* commId, const void* sign, uint64_t options);
s32 sceNpTrophyDestroyContext(s32 ctx);
s32 sceNpTrophyCreateHandle(void* handle);
void sceNpTrophySetStoragePath(const char* path);
s32 cellHttpInit(void* pool, uint32_t size);
s32 cellHttpCreateClient(void* id);
s32 cellHttpCreateTransaction(void* id, uint32_t client, const char* method, const void* uri);
s32 cellHttpDestroyTransaction(uint32_t id);
s32 cellNetCtlInit(void);
s32 cellNetCtlAddHandler(void* handler, void* arg, void* hid);
s32 cellNetCtlDelHandler(s32 hid);
void  rsx_videoout_gamma_set(float g);
float rsx_videoout_gamma_get(void);
s32 cellRescInit(const void* config);
s32 cellRescSetDisplayMode(uint32_t mode);
s32 cellRescGetDisplayMode(void* mode);
s32 cellGameDataCheck(uint32_t type, const char* dir, void* size);

/* ---- guest memory: a 4 GB reservation, the low 16 MB committed ---- */
enum {
    G_PARAM = 0x1000, G_OUT = 0x1100, G_ACT = 0x1200, G_KB = 0x1300, G_COMM = 0x1400, G_STR = 0x1500,
    G_URI = 0x1600, G_RESC = 0x1700,
};
static uint32_t rd32(uint32_t a) { uint32_t v; memcpy(&v, vm_base + a, 4); return _byteswap_ulong(v); }
static void wr32(uint32_t a, uint32_t v) { v = _byteswap_ulong(v); memcpy(vm_base + a, &v, 4); }
static void wr64(uint32_t a, uint64_t v) { v = _byteswap_uint64(v); memcpy(vm_base + a, &v, 8); }
static void str(uint32_t a, const char* s) { memcpy(vm_base + a, s, strlen(s) + 1); }

static int port_open(uint64_t nch, uint64_t nblk)
{
    wr64(G_PARAM, nch);
    wr64(G_PARAM + 8, nblk);
    wr32(G_OUT, 0xFFFFFFFFu);
    return cellAudioPortOpen(EA(G_PARAM), EA(G_OUT)) == 0 ? (int)rd32(G_OUT) : -1;
}
/* CELL_AUDIO_STATUS_*: 0 closed, 1 ready, 2 run (as the guest reads them) */
static uint32_t port_status(uint32_t p)
{
    cellAudioPortGetStatus(p, EA(G_OUT));
    return rd32(G_OUT);
}

/* ---- the guest callbacks the sysutil pump runs, recorded ---- */
static uint32_t s_called[16][2];
static int s_ncalled;
static void recorder(uint32_t opd, uint64_t a0, uint64_t a1, uint64_t a2, uint64_t a3, uint64_t a4, uint64_t a5,
                     uint64_t a6, uint64_t a7)
{
    (void)a1; (void)a2; (void)a3; (void)a4; (void)a5; (void)a6; (void)a7;
    if (s_ncalled < 16) { s_called[s_ncalled][0] = opd; s_called[s_ncalled][1] = (uint32_t)a0; }
    s_ncalled++;
}

/* ---- the image, the guest clock frozen as the coordinator freezes it ---- */
static void freeze(int on)
{
    if (on) { LARGE_INTEGER q; QueryPerformanceCounter(&q); g_guest_qpc_frozen = q.QuadPart; }
    else g_guest_qpc_frozen = 0;
}
static int capture(char* why, size_t n)
{
    static unsigned seq;
    ss_capture_info ci;
    memset(&ci, 0, sizeof ci);
    ci.seq = ++seq;
    ci.purpose = SS_P_SAVE;
    uint32_t fc = 0;
    if (ss_state_prepare(why, n) != SS_OK) return SS_E_NOMEM;
    const int r = ss_state_capture(&ci, why, n, &fc);
    if (r == SS_OK) ss_state_seal();
    return r;
}
static const uint32_t k_mine[4] = {
    SS_FOURCC('A', 'U', 'D', 'I'), SS_FOURCC('P', 'A', 'D', '_'), SS_FOURCC('S', 'U', 'T', 'L'),
    SS_FOURCC('M', 'I', 'S', 'C'),
};
/* records of a RECS list (any field list of that name will do: count only) */
static int nrecs(const ss_image* img, uint32_t fourcc, const char* list)
{
    const ss_section_ops* o = ss_section_find(fourcc);
    for (int i = 0; o && o->lists && o->lists[i]; i++) {
        if (strcmp(o->lists[i]->name, list)) continue;
        ss_reader r;
        ss_recs_it it;
        if (ss_reader_open(&r, img, fourcc) != SS_OK || ss_recs_open(&r, o->lists[i], &it) != SS_OK) return -1;
        return (int)it.count;
    }
    return -2;
}
/* LOAD img through the four sections' ops: check_image, every teardown
 * (then a capture: every library at its boot state), every restore, the
 * fidelity check, every after_release */
static void load(const ss_image* img, const char* tag)
{
    char why[256] = "";
    const ss_section_ops* ops[4];
    for (int i = 0; i < 4; i++) {
        ops[i] = ss_section_find(k_mine[i]);
        ss_reader r;
        int e = ss_reader_open(&r, img, k_mine[i]);
        if (!e) e = ops[i]->check_image(&r);
        CHECK(e == SS_OK, "%s: check_image %.4s: %d %s", tag, (const char*)&k_mine[i], e, ss_reader_what(&r));
    }
    freeze(1);
    for (int i = 0; i < 4; i++) ops[i]->teardown();
    CHECK(capture(why, sizeof why) == SS_OK, "%s: capture after teardown: %s", tag, why);
    const ss_image* t = ss_image_captured();
    CHECK(nrecs(t, k_mine[0], "ports") == 0 && nrecs(t, k_mine[0], "notify_queues") == 0 &&
          nrecs(t, k_mine[1], "keyboards") == 0 && nrecs(t, k_mine[1], "mice") == 0 &&
          nrecs(t, k_mine[2], "callbacks") == 0 && nrecs(t, k_mine[2], "events") == 0 &&
          nrecs(t, k_mine[2], "completions") == 0 && nrecs(t, k_mine[3], "trophy_contexts") == 0 &&
          nrecs(t, k_mine[3], "http_transactions") == 0 && nrecs(t, k_mine[3], "netctl_handlers") == 0,
          "%s: teardown leaves every table empty", tag);
    for (int i = 0; i < 4; i++) {
        ss_reader r;
        int e = ss_reader_open(&r, img, k_mine[i]);
        if (!e) e = ops[i]->restore(&r);
        CHECK(e == SS_OK, "%s: restore %.4s: %d %s", tag, (const char*)&k_mine[i], e, ss_reader_what(&r));
    }
    CHECK(capture(why, sizeof why) == SS_OK, "%s: the fidelity check's capture: %s", tag, why);
    static ss_verify_result v;
    ss_state_verify(img, ss_image_captured(), &v);
    int compared = 0;
    for (unsigned i = 0; i < v.n; i++)
        for (int k = 0; k < 4; k++)
            if (v.sec[i].fourcc == k_mine[k]) {
                compared++;
                CHECK(v.sec[i].diffs == 0, "%s: verify %.4s: %u difference(s), first: %s", tag,
                      (const char*)&k_mine[k], v.sec[i].diffs, v.sec[i].first);
            }
    CHECK(compared == 4, "%s: the four sections compared (%d)", tag, compared);
    freeze(0);
    for (int i = 0; i < 4; i++) if (ops[i]->after_release) ops[i]->after_release();
    printf("%s: loaded; verify: %u section(s) compared, %u differ (GCM_ / TIME are not this test's)\n", tag,
           v.compared, v.differ);
}

int main(int argc, char** argv)
{
    if (argc < 2) { printf("usage: test_ss_libs <an empty scratch directory>\n"); return 2; }
    setvbuf(stdout, NULL, _IONBF, 0);
    _putenv("PAD_NO_HOST=1");
    _putenv("PAD_NO_KEYBOARD=1");
    _putenv("PAD_CONFIG=none");
    _putenv("OPTIONS_CONFIG=none");
    _putenv("MSGDIALOG_NOBUTTON_WAITS=1");
    vm_base = (uint8_t*)VirtualAlloc(NULL, 1ull << 32, MEM_RESERVE, PAGE_READWRITE);
    CHECK(vm_base && VirtualAlloc(vm_base, 16u << 20, MEM_COMMIT, PAGE_READWRITE), "the guest arena");
    ppu_vm_size = 0xFFFFFFFFu;
    char trophies[MAX_PATH];
    snprintf(trophies, sizeof trophies, "%s\\trophies", argv[1]);
    for (int i = 0; i < 4; i++) {
        const ss_section_ops* o = ss_section_find(k_mine[i]);
        CHECK(o && o->teardown && o->restore && o->check_image, "%.4s has teardown, restore and check_image",
              (const char*)&k_mine[i]);
        if (!o || !o->teardown || !o->restore || !o->check_image) return 1;
    }
    ss_state_set_arena(NULL, 0);
    CHECK(ss_state_enable(), "enable");
    char why[256];

    /* ================= Z: nothing initialised ================= */
    freeze(1);
    CHECK(capture(why, sizeof why) == SS_OK, "Z: capture: %s", why);
    freeze(0);
    const ss_image* Z = ss_image_hold();
    CHECK(cellAudioInit() == 0, "Z: cellAudioInit");
    CHECK(port_open(2, 8) == 0, "Z: a port");
    Sleep(20);
    CHECK(s_mixers == 1, "Z: one mixer (%ld)", (long)s_mixers);
    load(Z, "LOAD Z");
    CHECK(cellAudioPortGetStatus(0, EA(G_OUT)) != 0 && s_mixers == 1,
          "LOAD Z: cellAudio not initialised, the session's mixer kept (%ld)", (long)s_mixers);
    CHECK(cellAudioInit() == 0, "LOAD Z: the guest's cellAudioInit succeeds (the state had none)");
    Sleep(20);
    CHECK(s_mixers == 1, "LOAD Z: still one mixer after the guest's init (%ld)", (long)s_mixers);

    /* ================= A ================= */
    CHECK(port_open(2, 8) == 0 && port_open(8, 16) == 1, "A: ports 0 and 1");
    CHECK(cellAudioSetNotifyEventQueue(0x77) == 0, "A: a notify key");
    CHECK(cellPadInit(2) == 0, "A: cellPadInit");
    CHECK(cellPadSetPortSetting(0, 2 | 4) == 0, "A: pad 0 press + sensor modes");
    memset(vm_base + G_ACT, 0, 8);
    vm_base[G_ACT] = 1; vm_base[G_ACT + 1] = 200;
    CHECK(cellPadSetActDirect(0, EA(G_ACT)) == 0, "A: a motor request");
    CHECK(cellKbInit(2) == 0 && cellKbSetReadMode(1, 1) == 0, "A: keyboard 1 in packet mode");
    cellKb_keyEvent(1, 0x04, 1);
    CHECK(cellMouseInit(1) == 0, "A: mouse");
    cellMouse_moveEvent(0, 5, -3);
    cellSysmoduleLoadModule(0x0001);
    cellSysmoduleLoadModule(0xF035);
    cellSysutilRegisterCallback(1, EA(0x10001234), EA(0x2000));
    cellSysutilQueueEvent(1, 0x0101, 7);
    cellSysutilQueueEvent(1, 0x0102, 8);
    cellSysutilQueueEvent(0, 0x0103, 9);
    cellSysutilQueueGuestCallback(0x3000, 1, 2);
    cellSysutilQueueGuestCallback(0x3004, 3, 4);
    cellDiscGameRegisterDiscChangeCallback((void (*)(void*))(uintptr_t)0x4444, EA(0x5555));
    CHECK(cellMsgDialogOpen2(0x01, NULL, EA(0x6000), EA(0x7000), NULL) == 0, "A: a no-button dialog");
    str(G_STR + 0x200, trophies);                     /* (a guest path: GUEST_PTR) */
    sceNpTrophySetStoragePath((const char*)EA(G_STR + 0x200));
    CHECK(sceNpTrophyInit(NULL, 0, 0, 0) == 0, "A: trophy init");
    memset(vm_base + G_COMM, 0, 16);
    memcpy(vm_base + G_COMM, "NPWR01234", 9);
    CHECK(sceNpTrophyCreateContext(EA(G_OUT), EA(G_COMM), EA(G_COMM + 0x20), 0) == 0 && rd32(G_OUT) == 1,
          "A: trophy context 1");
    CHECK(sceNpTrophyCreateHandle(EA(G_OUT)) == 0, "A: trophy handle");
    CHECK(cellHttpInit(NULL, 0) == 0 && cellHttpCreateClient(EA(G_OUT)) == 0, "A: http client");
    str(G_STR, "GET");
    str(G_STR + 0x10, "http");
    str(G_STR + 0x20, "example.invalid");
    str(G_STR + 0x40, "/a");
    memset(vm_base + G_URI, 0, 24);
    wr32(G_URI, G_STR + 0x10); wr32(G_URI + 4, G_STR + 0x20); wr32(G_URI + 8, G_STR + 0x40); wr32(G_URI + 20, 80);
    CHECK(cellHttpCreateTransaction(EA(G_OUT), 0, (const char*)EA(G_STR), EA(G_URI)) == 0 && rd32(G_OUT) == 0,
          "A: http transaction 0");
    CHECK(cellNetCtlInit() == 0 && cellNetCtlAddHandler(EA(0x8000), EA(0x9000), EA(G_OUT)) == 0, "A: netctl handler");
    rsx_videoout_gamma_set(1.1f);
    memset(vm_base + G_RESC, 0, 32);
    CHECK(cellRescInit(EA(G_RESC)) == 0 && cellRescSetDisplayMode(4) == 0, "A: resc");
    str(G_STR + 0x80, "BCUS98125DATA");
    cellGameDataCheck(1, (const char*)EA(G_STR + 0x80), NULL);
    freeze(1);
    why[0] = 0;
    for (int i = 0; i < 4; i++) {
        const ss_section_ops* o = ss_section_find(k_mine[i]);
        CHECK(!o->check || o->check(why, sizeof why) == 0, "A: check %.4s: %s", (const char*)&k_mine[i], why);
    }
    CHECK(capture(why, sizeof why) == SS_OK, "A: capture: %s", why);
    freeze(0);
    const ss_image* A = ss_image_hold();
    CHECK(A != NULL, "A held");
    CHECK(nrecs(A, k_mine[0], "ports") == 2 && nrecs(A, k_mine[2], "completions") == 2 &&
          nrecs(A, k_mine[2], "events") == 3 && nrecs(A, k_mine[3], "http_transactions") == 1,
          "A: the records A expects");

    /* ================= B ================= */
    CHECK(cellAudioPortStart(0) == 0 && cellAudioPortClose(1) == 0 && port_open(2, 32) == 1 &&
          port_open(8, 8) == 2, "B: port 0 runs, 1 reopened, 2 opened");
    CHECK(cellPadSetPortSetting(0, 0) == 0, "B: pad modes off");
    cellKb_keyEvent(1, 0x05, 1);
    cellKb_keyEvent(1, 0x06, 1);
    cellMouse_moveEvent(0, -20, 20);
    cellSysmoduleUnloadModule(0x0001);
    cellSysmoduleLoadModule(0x0010);
    cellSysutilUnregisterCallback(1);
    cellSysutilRegisterCallback(2, EA(0x10005678), EA(0x2100));
    cellSysutilQueueEvent(2, 0x0201, 1);
    cellSysutilQueueGuestCallback(0x3008, 5, 6);
    CHECK(cellMsgDialogClose(0.0f) == 0, "B: the dialog closed");   /* (queues its completion) */
    CHECK(sceNpTrophyDestroyContext(1) == 0, "B: trophy context 1 gone");
    memcpy(vm_base + G_COMM, "NPWR05678", 9);
    CHECK(sceNpTrophyCreateContext(EA(G_OUT), EA(G_COMM), EA(G_COMM + 0x20), 0) == 0, "B: another context");
    CHECK(cellHttpDestroyTransaction(0) == 0, "B: transaction 0 gone");
    str(G_STR + 0x40, "/b");
    CHECK(cellHttpCreateTransaction(EA(G_OUT), 0, (const char*)EA(G_STR), EA(G_URI)) == 0, "B: another transaction");
    CHECK(cellNetCtlDelHandler(0) == 0, "B: the handler removed");
    rsx_videoout_gamma_set(0.9f);
    cellRescSetDisplayMode(1);
    str(G_STR + 0x80, "OTHERDATA");
    cellGameDataCheck(2, (const char*)EA(G_STR + 0x80), NULL);
    Sleep(30);                                        /* the mixer runs port 0 */
    CHECK(port_status(0) == 2, "B: port 0 runs");

    /* ================= LOAD A ================= */
    load(A, "LOAD A");
    CHECK(port_status(0) == 1 && port_status(1) == 1 && port_status(2) == 0, "LOAD A: ports 0, 1 ready, 2 closed");
    CHECK(cellAudioInit() != 0, "LOAD A: cellAudio initialised (ALREADY_INIT)");
    Sleep(20);
    CHECK(s_mixers == 1, "LOAD A: one mixer (%ld)", (long)s_mixers);
    memset(vm_base + G_KB, 0, 0x100);
    CHECK(cellKbGetData(1, EA(G_KB)) == 0 && rd32(G_KB + 8) == 1, "LOAD A: keyboard 1 has A's one packet (%u)",
          rd32(G_KB + 8));
    CHECK(cellSysmoduleIsLoaded(0x0001) == 0 && cellSysmoduleIsLoaded(0x0010) != 0, "LOAD A: A's modules");
    CHECK(rsx_videoout_gamma_get() == 1.1f, "LOAD A: A's gamma (%g)", (double)rsx_videoout_gamma_get());
    CHECK(cellMsgDialogProgressBarInc(0, 0) == 0, "LOAD A: A's dialog is open again");
    CHECK(cellRescGetDisplayMode(EA(G_OUT)) == 0 && rd32(G_OUT) == 4, "LOAD A: A's display mode");
    g_ps3_guest_caller = recorder;
    s_ncalled = 0;
    cellSysutilCheckCallback();
    CHECK(s_ncalled == 4 && s_called[0][0] == 0x3000 && s_called[1][0] == 0x3004 &&
          s_called[2][0] == 0x10001234 && s_called[2][1] == 0x0101 && s_called[3][1] == 0x0102,
          "LOAD A: A's completions, then A's events to A's callback (%d calls)", s_ncalled);
    g_ps3_guest_caller = NULL;

    /* ================= Q: the host side gone, LOAD A again ================= */
    CHECK(cellAudioQuit() == 0, "Q: cellAudioQuit");
    CHECK(s_mixers == 0, "Q: no mixer (%ld)", (long)s_mixers);
    load(A, "LOAD A (no host side)");
    Sleep(20);
    CHECK(s_mixers == 1 && port_status(1) == 1, "LOAD A (no host side): the mixer started at the release (%ld)",
          (long)s_mixers);

    /* ================= refusals ================= */
    /* the puts check_image runs (apply 0), on A's own records made to lie */
    {
        extern const ss_list cellAudio_ss_ports_list, cellSysutil_ss_events_list;
        extern const uint32_t cellAudio_ss_port_size, cellSysutil_ss_event_size;
        extern int cellAudio_ss_port_put(uint32_t, uint32_t, const void*, int, char*, size_t);
        extern int cellSysutil_ss_event_put(uint32_t, uint32_t, const void*, int, char*, size_t);
        static uint8_t rec[1024];
        uint32_t key = 0, off = 0;
        ss_reader r;
        ss_recs_it it;
        memset(rec, 0, sizeof rec);
        CHECK(cellAudio_ss_port_size <= sizeof rec && ss_reader_open(&r, A, k_mine[0]) == SS_OK &&
              ss_recs_open(&r, &cellAudio_ss_ports_list, &it) == SS_OK && ss_recs_next(&it, &key, rec) == 1,
              "A's first port record");
        why[0] = 0;
        CHECK(cellAudio_ss_port_put(0, key, rec, 0, why, sizeof why) == 0, "A's port record passes: %s", why);
        CHECK(cellAudio_ss_port_put(0, 9, rec, 0, why, sizeof why) != 0 && strstr(why, "no port 9"),
              "a port number no port has is refused: %s", why);
        for (uint32_t i = 0; i < cellAudio_ss_ports_list.n; i++)
            if (!strcmp(cellAudio_ss_ports_list.f[i].name, "port_addr")) off = (uint32_t)(uintptr_t)cellAudio_ss_ports_list.f[i].at;
        uint64_t ea;
        memcpy(&ea, rec + off, 8);
        ea += 0x200000u;                                  /* the next port's windows */
        memcpy(rec + off, &ea, 8);
        why[0] = 0;
        CHECK(cellAudio_ss_port_put(0, key, rec, 0, why, sizeof why) != 0 && strstr(why, "port_addr"),
              "a port record whose windows are another port's is refused: %s", why);
        memset(rec, 0, sizeof rec);
        CHECK(ss_reader_open(&r, A, k_mine[2]) == SS_OK && ss_recs_open(&r, &cellSysutil_ss_events_list, &it) == SS_OK &&
              ss_recs_next(&it, &key, rec) == 1 && key == 0, "A's first event");
        why[0] = 0;
        CHECK(cellSysutil_ss_event_put(1, key, rec, 0, why, sizeof why) != 0 && strstr(why, "not the ring in order"),
              "an event out of the ring's order is refused: %s", why);
        CHECK(cellSysutil_ss_event_put(31, 31, rec, 0, why, sizeof why) != 0,
              "an event past the ring's 31 entries is refused");
    }

    ss_image_release();
    printf("test_ss_libs: %s\n", g_fail ? "FAIL" : "PASS");
    fflush(stdout);
    ExitProcess(g_fail);   /* (the pad host's threads, the mixer: not joined) */
}
