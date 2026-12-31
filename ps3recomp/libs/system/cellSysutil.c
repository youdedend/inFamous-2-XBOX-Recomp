/*
 * ps3recomp - cellSysutil HLE implementation
 *
 * System callbacks, parameter queries, BGM control, system cache,
 * and disc game check.
 */

#include "cellSysutil.h"
#include "ps3emu/guest_call.h"
#include "../../runtime/savestate/ss_core.h"    /* SS_REASON_SECTION */
#include "../../runtime/savestate/ss_state.h"   /* field lists: this file's part of SUTL */
#include "ps3emu/options.h"                     /* the "language" row (the system language) */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <stdint.h>

/* Guest-memory stores — out-params from the recompiled title are guest VM
 * addresses, not host pointers. */
extern void vm_write8(uint64_t addr, uint8_t v);
extern void vm_write32(uint64_t addr, uint32_t v);
extern uint8_t* vm_base;

/* ---------------------------------------------------------------------------
 * Guest callback dispatch hook (set by the game's host code at startup).
 * -----------------------------------------------------------------------*/
ps3_guest_caller_fn g_ps3_guest_caller = NULL;

/* ---------------------------------------------------------------------------
 * Internal state
 * -----------------------------------------------------------------------*/

typedef struct {
    /* Stored as a guest OPD address rather than a host function pointer:
     * the recompiled game passes its OPD addr through Register, and the
     * dispatcher hook resolves the OPD when actually invoking. The
     * CellSysutilCallback typedef maps to a pointer, so we cast through
     * uintptr_t at the API boundary. */
    uint32_t            guest_opd;
    uint32_t            userdata;     /* guest pointer; opaque to the runtime */
    int                 registered;
} SysutilCallbackSlot;

static SysutilCallbackSlot s_callbacks[CELL_SYSUTIL_MAX_CALLBACKS];

/* ---------------------------------------------------------------------------
 * Sysutil event queue.
 *
 * The OS would deliver events asynchronously (XMB open/close, drawing
 * begin/end, save-data complete, etc.). Games drain them by calling
 * cellSysutilCheckCallback periodically. We accept queued events from
 * the host side via cellSysutilQueueEvent() and drain them here.
 * -----------------------------------------------------------------------*/

typedef struct {
    int      slot;
    uint32_t status;
    uint32_t param;
} SysutilEvent;

#define SYSUTIL_EVENT_QUEUE_SIZE 32
static SysutilEvent s_event_queue[SYSUTIL_EVENT_QUEUE_SIZE];
static int          s_event_head = 0;  /* next read */
static int          s_event_tail = 0;  /* next write */

void cellSysutilQueueEvent(int slot, uint32_t status, uint32_t param)
{
    int next = (s_event_tail + 1) % SYSUTIL_EVENT_QUEUE_SIZE;
    if (next == s_event_head) {
        printf("[cellSysutil] event queue full — dropping status=0x%X\n", status);
        return;
    }
    s_event_queue[s_event_tail].slot   = slot;
    s_event_queue[s_event_tail].status = status;
    s_event_queue[s_event_tail].param  = param;
    s_event_tail = next;
}

/* Dialog and other one-shot completions carry their own OPD, rather than a
 * registered sysutil slot. Detach one batch before invoking guest code so a
 * callback may safely enqueue another completion for the next poll. */
#ifdef _WIN32
#include <windows.h>
static SRWLOCK s_completion_lock = SRWLOCK_INIT;
#define COMPLETION_LOCK() AcquireSRWLockExclusive(&s_completion_lock)
#define COMPLETION_UNLOCK() ReleaseSRWLockExclusive(&s_completion_lock)
#define COMPLETION_TLS __declspec(thread)
#else
#include <pthread.h>
static pthread_mutex_t s_completion_lock = PTHREAD_MUTEX_INITIALIZER;
#define COMPLETION_LOCK() pthread_mutex_lock(&s_completion_lock)
#define COMPLETION_UNLOCK() pthread_mutex_unlock(&s_completion_lock)
#define COMPLETION_TLS _Thread_local
#endif

typedef struct GuestCompletion {
    struct GuestCompletion* next;
    u32 opd;
    u64 args[8];
} GuestCompletion;
static GuestCompletion* s_completion_head;
static GuestCompletion* s_completion_tail;

s32 cellSysutilQueueGuestCallbackArgs(u32 opd, const u64 args[8])
{
    if (!opd) return CELL_OK;
    GuestCompletion* item = malloc(sizeof(*item));
    if (!item) return (s32)CELL_ENOMEM;
    item->next = NULL; item->opd = opd; memcpy(item->args, args, sizeof(item->args));
    COMPLETION_LOCK();
    if (s_completion_tail) s_completion_tail->next = item;
    else s_completion_head = item;
    s_completion_tail = item;
    COMPLETION_UNLOCK();
    return CELL_OK;
}

s32 cellSysutilQueueGuestCallback(u32 opd, u64 arg0, u64 arg1)
{
    const u64 args[8] = {arg0, arg1, 0, 0, 0, 0, 0, 0};
    return cellSysutilQueueGuestCallbackArgs(opd, args);
}

static void drain_guest_completions(void)
{
    static COMPLETION_TLS int draining;
    if (draining || !g_ps3_guest_caller) return;
    draining = 1;
    COMPLETION_LOCK();
    GuestCompletion* item = s_completion_head;
    s_completion_head = s_completion_tail = NULL;
    COMPLETION_UNLOCK();
    while (item) {
        GuestCompletion* next = item->next;
        g_ps3_guest_caller(item->opd, item->args[0], item->args[1], item->args[2],
            item->args[3], item->args[4], item->args[5], item->args[6], item->args[7]);
        free(item);
        item = next;
    }
    draining = 0;
}

static s32 s_bgm_enabled = 1;
static s32 s_bgm_status = CELL_SYSUTIL_BGMPLAYBACK_STATUS_STOP;
static char s_cache_path[CELL_SYSCACHE_PATH_MAX];
static int s_cache_mounted = 0;

static void (*s_disc_change_cb)(void*) = NULL;
static void* s_disc_change_arg = NULL;

/* ---------------------------------------------------------------------------
 * Core callbacks & params
 * -----------------------------------------------------------------------*/

s32 cellSysutilRegisterCallback(s32 slot, CellSysutilCallback func, void* userdata)
{
    /* `func` and `userdata` are guest VM addresses; reinterpret without
     * touching them. NULL func means "unregister this slot" — some games
     * (notably flOw) call Register with func=NULL as a clear-on-poll. */
    uint32_t func_addr     = (uint32_t)(uintptr_t)func;
    uint32_t userdata_addr = (uint32_t)(uintptr_t)userdata;

    printf("[cellSysutil] RegisterCallback(slot=%d, func=0x%08X)\n",
           slot, func_addr);

    if (slot < 0 || slot >= CELL_SYSUTIL_MAX_CALLBACKS)
        return CELL_SYSUTIL_ERROR_NUM;

    if (func_addr == 0) {
        /* Treat as Unregister — matches observed game behaviour. */
        s_callbacks[slot].guest_opd  = 0;
        s_callbacks[slot].userdata   = 0;
        s_callbacks[slot].registered = 0;
        return CELL_OK;
    }

    s_callbacks[slot].guest_opd  = func_addr;
    s_callbacks[slot].userdata   = userdata_addr;
    s_callbacks[slot].registered = 1;

    return CELL_OK;
}

s32 cellSysutilUnregisterCallback(s32 slot)
{
    printf("[cellSysutil] UnregisterCallback(slot=%d)\n", slot);

    if (slot < 0 || slot >= CELL_SYSUTIL_MAX_CALLBACKS)
        return CELL_SYSUTIL_ERROR_NUM;

    s_callbacks[slot].guest_opd  = 0;
    s_callbacks[slot].userdata   = 0;
    s_callbacks[slot].registered = 0;

    return CELL_OK;
}

/* Whether the title actually pumps sysutil. cellMsgDialog needs to know: it
 * defers a dialog answer to this pump (which is where hardware delivers it) and
 * must not defer into a pump that never runs. */
static int s_pump_seen = 0;
int cellSysutil_pump_seen(void) { return s_pump_seen; }

s32 cellSysutilCheckCallback(void)
{
    /* Give a no-button dialog the title has left open past its grace period
     * its dismissal. Done before the drain so the callback it queues is
     * delivered on this same poll. */
    { extern void cellMsgDialog_tick(void); cellMsgDialog_tick(); }
    drain_guest_completions();
    /* No cellMsgDialog_pump() here: #155 replaced that mechanism with
     * drain_guest_completions() above, deferring a dialog answer to this poll
     * instead of pumping it separately. #156 branched before #155 landed, so its
     * context still names the old call. */
    {
      if (!s_pump_seen) {
          s_pump_seen = 1;
          printf("[cellSysutil] CheckCallback: the title pumps sysutil%c", 10);
      }
    }
    /* Drain the event queue, dispatching each event into guest code via
     * the registered ps3_guest_caller hook. Standard PS3 sysutil callback
     * signature is:
     *   void cb(uint64_t status, uint64_t param, void* userdata)
     * which maps to PPC r3=status, r4=param, r5=userdata; r6 is unused.
     *
     * Stops when the queue empties OR when no guest caller is installed
     * (in which case we drop pending events to avoid stalling).
     */
    while (s_event_head != s_event_tail) {
        SysutilEvent e = s_event_queue[s_event_head];
        s_event_head = (s_event_head + 1) % SYSUTIL_EVENT_QUEUE_SIZE;

        if (e.slot < 0 || e.slot >= CELL_SYSUTIL_MAX_CALLBACKS) continue;
        if (!s_callbacks[e.slot].registered) continue;
        if (!s_callbacks[e.slot].guest_opd) continue;

        if (g_ps3_guest_caller) {
            g_ps3_guest_caller(s_callbacks[e.slot].guest_opd,
                               (uint64_t)e.status,
                               (uint64_t)e.param,
                               (uint64_t)s_callbacks[e.slot].userdata,
                               0, 0, 0, 0, 0);
        }
    }
    return CELL_OK;
}

/* ---------------------------------------------------------------------------
 * The system language. A PS3 reports the language set in its System Settings;
 * a title picks its text and voice from it (inFamous 2 reads it once at boot).
 * Here a settings-store row "language" stands in for that setting (see
 * cellSysutil.h); the value is resolved once and kept, as on a PS3, where it
 * cannot change while a game runs.
 * -----------------------------------------------------------------------*/
static const char* const s_lang_keys[CELL_SYSUTIL_LANG_COUNT] = {
    "japanese", "english_us", "french", "spanish", "german", "italian", "dutch", "portuguese",
    "russian", "korean", "chinese_t", "chinese_s", "finnish", "swedish", "danish", "norwegian",
    "polish", "portuguese_br", "english_uk", "turkish",
};

const char* cellSysutil_lang_key(s32 lang)
{
    return lang >= 0 && lang < CELL_SYSUTIL_LANG_COUNT ? s_lang_keys[lang] : NULL;
}

s32 cellSysutil_lang_from_key(const char* key)
{
    if (!key) return -1;
    for (s32 i = 0; i < CELL_SYSUTIL_LANG_COUNT; i++)
        if (!strcmp(key, s_lang_keys[i])) return i;
    return -1;
}

/* Windows LANGID: low 10 bits the primary language, the rest the region. */
s32 cellSysutil_lang_from_windows(unsigned langid)
{
    const unsigned pri = langid & 0x3FF, sub = (langid >> 10) & 0x3F;
    switch (pri) {
    case 0x11: return CELL_SYSUTIL_LANG_JAPANESE;
    case 0x09:  /* English: the UK and the Commonwealth regions a PS3 sold as PAL */
        switch (langid) {
        case 0x0809: case 0x0C09: case 0x1409: case 0x1809: case 0x1C09: case 0x4009:
            return CELL_SYSUTIL_LANG_ENGLISH_GB;   /* GB, AU, NZ, IE, ZA, IN */
        default: return CELL_SYSUTIL_LANG_ENGLISH_US;
        }
    case 0x0C: return CELL_SYSUTIL_LANG_FRENCH;
    case 0x0A: return CELL_SYSUTIL_LANG_SPANISH;
    case 0x07: return CELL_SYSUTIL_LANG_GERMAN;
    case 0x10: return CELL_SYSUTIL_LANG_ITALIAN;
    case 0x13: return CELL_SYSUTIL_LANG_DUTCH;
    case 0x16: return sub == 1 ? CELL_SYSUTIL_LANG_PORTUGUESE_BR : CELL_SYSUTIL_LANG_PORTUGUESE_PT;
    case 0x19: return CELL_SYSUTIL_LANG_RUSSIAN;
    case 0x12: return CELL_SYSUTIL_LANG_KOREAN;
    case 0x04:  /* Chinese: Taiwan, Hong Kong, Macao and zh-Hant are Traditional */
        return (langid == 0x0404 || langid == 0x0C04 || langid == 0x1404 || langid == 0x7C04)
            ? CELL_SYSUTIL_LANG_CHINESE_T : CELL_SYSUTIL_LANG_CHINESE_S;
    case 0x0B: return CELL_SYSUTIL_LANG_FINNISH;
    case 0x1D: return CELL_SYSUTIL_LANG_SWEDISH;
    case 0x06: return CELL_SYSUTIL_LANG_DANISH;
    case 0x14: return CELL_SYSUTIL_LANG_NORWEGIAN;
    case 0x15: return CELL_SYSUTIL_LANG_POLISH;
    case 0x1F: return CELL_SYSUTIL_LANG_TURKISH;
    default:   return -1;
    }
}

/* key is one of the '|'-separated words of list */
static int lang_listed(const char* list, const char* key)
{
    const size_t n = strlen(key);
    for (const char* p = list; p && *p; ) {
        const char* e = strchr(p, '|');
        const size_t len = e ? (size_t)(e - p) : strlen(p);
        if (len == n && !strncmp(p, key, n)) return 1;
        p = e ? e + 1 : NULL;
    }
    return 0;
}

s32 cellSysutil_lang_auto(unsigned langid, const char* offered)
{
    const s32 w = cellSysutil_lang_from_windows(langid);
    if (w < 0 || !offered) return CELL_SYSUTIL_LANG_ENGLISH_US;
    if (lang_listed(offered, cellSysutil_lang_key(w))) return w;
    /* a title may offer only one of the two Portugueses, Englishes or Chineses */
    const s32 sib = w == CELL_SYSUTIL_LANG_PORTUGUESE_BR ? CELL_SYSUTIL_LANG_PORTUGUESE_PT
                  : w == CELL_SYSUTIL_LANG_PORTUGUESE_PT ? CELL_SYSUTIL_LANG_PORTUGUESE_BR
                  : w == CELL_SYSUTIL_LANG_ENGLISH_GB    ? CELL_SYSUTIL_LANG_ENGLISH_US
                  : w == CELL_SYSUTIL_LANG_ENGLISH_US    ? CELL_SYSUTIL_LANG_ENGLISH_GB
                  : w == CELL_SYSUTIL_LANG_CHINESE_T     ? CELL_SYSUTIL_LANG_CHINESE_S
                  : w == CELL_SYSUTIL_LANG_CHINESE_S     ? CELL_SYSUTIL_LANG_CHINESE_T : -1;
    if (sib >= 0 && lang_listed(offered, cellSysutil_lang_key(sib))) return sib;
    return CELL_SYSUTIL_LANG_ENGLISH_US;
}

static s32 s_sys_lang = -1;

s32 cellSysutil_system_language(void)
{
    if (s_sys_lang >= 0) return s_sys_lang;
    s32 lang = CELL_SYSUTIL_LANG_ENGLISH_US;
    const opt_id id = opt_find("language");
    const opt_def* d = id >= 0 ? opt_def_of(id) : NULL;
    if (!d) {
        printf("[cellSysutil] system language: english_us (the title has no language setting)\n");
    } else {
        char v[32] = "";
        opt_text(id, v, sizeof v);
        const char* where = NULL;
        int line = 0;
        const opt_source_kind src = opt_source(id, &where, &line);
        char from[160];
        if (src == OPT_SRC_ENV)       snprintf(from, sizeof from, "env %s", where ? where : "?");
        else if (src == OPT_SRC_FILE) snprintf(from, sizeof from, "%s:%d", where ? where : "options.ini", line);
        else                          snprintf(from, sizeof from, "default");
        if (!strcmp(v, "auto")) {
            unsigned wl = 0;
#ifdef _WIN32
            wl = GetUserDefaultUILanguage();
#endif
            const s32 w = cellSysutil_lang_from_windows(wl);
            lang = cellSysutil_lang_auto(wl, d->values);
            printf("[cellSysutil] system language: %s (language = auto (%s): Windows UI language 0x%04X = %s%s)\n",
                   cellSysutil_lang_key(lang), from, wl, w >= 0 ? cellSysutil_lang_key(w) : "no PS3 language",
                   w < 0 || lang == w ? "" : ", not offered by this title: the nearest it offers");
        } else {
            const s32 k = cellSysutil_lang_from_key(v);
            lang = k >= 0 ? k : CELL_SYSUTIL_LANG_ENGLISH_US;
            printf("[cellSysutil] system language: %s (language = %s, %s)\n", cellSysutil_lang_key(lang), v, from);
        }
    }
    fflush(stdout);
    s_sys_lang = lang;
    return lang;
}

/* value_ea is a GUEST address, and it is spelt as one. It used to be declared
 * s32* and immediately cast back to a guest EA, with a comment explaining that
 * dereferencing it as a host pointer faults -- true, and no help to a caller
 * who reads the declaration instead of the body. A host that translated the
 * argument first, which is what a pointer parameter asks for, handed this the
 * address of a host stack local; the cast truncated it to 32 bits and
 * vm_write32 stored four bytes at whatever guest address that spelt. It varies
 * with stack layout, so it lands somewhere different every run and nowhere
 * near the guest's variable, and nothing on the way says a word.
 *
 * A u32 cannot be passed a host pointer by accident. */
s32 cellSysutilGetSystemParamInt(s32 id, u32 value_ea)
{
    if (!value_ea)
        return CELL_SYSUTIL_ERROR_VALUE;

    s32 v = 0;
    switch (id) {
    case CELL_SYSUTIL_SYSTEMPARAM_ID_LANG:
        v = cellSysutil_system_language();
        printf("[cellSysutil] GetSystemParamInt(LANG) = %d (%s)\n", v, cellSysutil_lang_key(v));        break;
    case CELL_SYSUTIL_SYSTEMPARAM_ID_ENTER_BUTTON_ASSIGN:
        v = CELL_SYSUTIL_ENTER_BUTTON_ASSIGN_CROSS;
        break;
    case CELL_SYSUTIL_SYSTEMPARAM_ID_DATE_FORMAT:    v = 0; break; /* YYYYMMDD */
    case CELL_SYSUTIL_SYSTEMPARAM_ID_TIME_FORMAT:    v = 0; break; /* 24-hour */
    case CELL_SYSUTIL_SYSTEMPARAM_ID_TIMEZONE:       v = 0; break; /* UTC */
    case CELL_SYSUTIL_SYSTEMPARAM_ID_SUMMERTIME:     v = 0; break; /* No DST */
    case CELL_SYSUTIL_SYSTEMPARAM_ID_GAME_PARENTAL_LEVEL:           v = 0; break;
    case CELL_SYSUTIL_SYSTEMPARAM_ID_GAME_PARENTAL_LEVEL0_RESTRICT: v = 0; break;
    case CELL_SYSUTIL_SYSTEMPARAM_ID_CURRENT_USER_HAS_NP_ACCOUNT:   v = 1; break;
    case CELL_SYSUTIL_SYSTEMPARAM_ID_CAMERA_PLFREQ:  v = 0; break; /* 60Hz */
    case CELL_SYSUTIL_SYSTEMPARAM_ID_PAD_RUMBLE:     v = 1; break; /* Rumble on */
    case CELL_SYSUTIL_SYSTEMPARAM_ID_KEYBOARD_TYPE:  v = 0; break; /* US/101 */
    case CELL_SYSUTIL_SYSTEMPARAM_ID_PAD_AUTOOFF:    v = 0; break; /* Disabled */
    default:
        printf("[cellSysutil] GetSystemParamInt: unknown id 0x%04X\n", id);
        v = 0;
        break;
    }

    vm_write32(value_ea, (uint32_t)v);
    return CELL_OK;
}

/* buf_ea is a GUEST address, for the same reason and with the same history as
 * the Int form above: the body always treated it as one, and only the
 * declaration said otherwise. */
s32 cellSysutilGetSystemParamString(s32 id, u32 buf_ea, u32 bufsize)
{
    if (!buf_ea || bufsize == 0)
        return CELL_SYSUTIL_ERROR_VALUE;

    switch (id) {
    case CELL_SYSUTIL_SYSTEMPARAM_ID_NICKNAME: {
        const char* s = "ps3recomp_user";
        u32 i;
        for (i = 0; s[i] && i < bufsize - 1; i++) vm_write8(buf_ea + i, (uint8_t)s[i]);
        vm_write8(buf_ea + i, 0);
        break;
    }
    case CELL_SYSUTIL_SYSTEMPARAM_ID_CURRENT_USERNAME: {
        const char* s = "User";
        u32 i;
        for (i = 0; s[i] && i < bufsize - 1; i++) vm_write8(buf_ea + i, (uint8_t)s[i]);
        vm_write8(buf_ea + i, 0);
        break;
    }
    default:
        printf("[cellSysutil] GetSystemParamString: unknown id 0x%04X\n", id);
        vm_write8(buf_ea, 0);
        break;
    }

    return CELL_OK;
}

/* ---------------------------------------------------------------------------
 * BGM playback control
 * -----------------------------------------------------------------------*/

s32 cellSysutilEnableBgmPlayback(void)
{
    printf("[cellSysutil] EnableBgmPlayback()\n");
    s_bgm_enabled = 1;
    return CELL_OK;
}

s32 cellSysutilDisableBgmPlayback(void)
{
    printf("[cellSysutil] DisableBgmPlayback()\n");
    s_bgm_enabled = 0;
    s_bgm_status = CELL_SYSUTIL_BGMPLAYBACK_STATUS_STOP;
    return CELL_OK;
}

s32 cellSysutilGetBgmPlaybackStatus(s32* status)
{
    /* `status` is a GUEST address (YDKJ's "FMOD BGM status query thread" passes its
     * own stack, e.g. 0xD011FF00) -- the old `*status = ...` dereferenced it as a
     * HOST pointer and segfaulted (same bug the GetSystemParamInt comment above
     * describes). It is also NOT an s32 out-param: the real API fills a
     * CellSysutilBgmPlaybackStatus (guest, big-endian):
     *   +0x00 u8  playerState        +0x01 u8 reserved[7]
     *   +0x08 char contentId[16]     +0x18 u8 reserved2[8]
     *   +0x20 s32 currentFadeRatio   +0x24 u8 reserved3[4]     (0x28 bytes)
     */
    uint32_t out_ea = (uint32_t)(uintptr_t)status;
    if (!out_ea)
        return CELL_SYSUTIL_ERROR_VALUE;

    for (uint32_t o = 0; o < 0x28; o += 4)
        vm_write32(out_ea + o, 0);
    vm_write8(out_ea + 0x00, (uint8_t)s_bgm_status);   /* playerState */
    vm_write32(out_ea + 0x20, 0);                      /* currentFadeRatio */
    return CELL_OK;
}

s32 cellSysutilSetBgmPlaybackExtraParam(void* param)
{
    (void)param;
    printf("[cellSysutil] SetBgmPlaybackExtraParam()\n");
    return CELL_OK;
}

s32 cellSysutilEnableBgmPlaybackEx(s32 param)
{
    (void)param;
    printf("[cellSysutil] EnableBgmPlaybackEx(%d)\n", param);
    s_bgm_enabled = 1;
    return CELL_OK;
}

s32 cellSysutilDisableBgmPlaybackEx(void)
{
    printf("[cellSysutil] DisableBgmPlaybackEx()\n");
    s_bgm_enabled = 0;
    s_bgm_status = CELL_SYSUTIL_BGMPLAYBACK_STATUS_STOP;
    return CELL_OK;
}

/* ---------------------------------------------------------------------------
 * System cache
 * -----------------------------------------------------------------------*/

s32 cellSysCacheMount(char* param)
{
    /* The argument is a GUEST EA of CellSysCacheParam:
     *   +0x00 char cacheId[32]       (IN)
     *   +0x20 char getCachePath[136] (OUT)
     *   +0xA8 void* reserved
     * The old code strncpy'd through the raw EA as a host char* -> host AV
     * (LBP: write fault at 0xD00109F0, a guest thread-stack address). */
    uint32_t ea = (uint32_t)(uintptr_t)param;
    if (!ea)
        return CELL_EINVAL;

    char cache_id[33];
    memcpy(cache_id, vm_base + ea, 32);
    cache_id[32] = '\0';
    printf("[cellSysutil] SysCacheMount(id='%s')\n", cache_id);

    snprintf(s_cache_path, CELL_SYSCACHE_PATH_MAX, "/dev_hdd1/cache/%s", cache_id);
    size_t n = strlen(s_cache_path);
    if (n > 135) n = 135;
    memcpy(vm_base + ea + 0x20, s_cache_path, n);
    vm_base[ea + 0x20 + n] = '\0';
    s_cache_mounted = 1;

    return CELL_OK;   /* CELL_SYSCACHE_RET_OK_CLEARED */
}

s32 cellSysCacheClear(void)
{
    printf("[cellSysutil] SysCacheClear()\n");
    s_cache_mounted = 0;
    s_cache_path[0] = '\0';
    return CELL_OK;
}

/* ---------------------------------------------------------------------------
 * Disc game check
 * -----------------------------------------------------------------------*/

/* cellDiscGameGetBootDiscInfo(CellDiscGameSystemFileParam* getParam)
 *
 * ONE argument, not three. This was declared (u32* type, char* titleId, u32
 * size), so the adapter handed it whatever r4 and r5 happened to hold at the
 * call -- and it wrote a title-id string through r4. In GT5P r4 still holds an
 * unrelated global the guest loaded for the cellDiscGameRegisterDiscChangeCallback
 * call two instructions earlier, so every boot stamped a string into 0x01025510.
 *
 * The real shape is a single out-struct the caller pre-zeroes (this title zeroes
 * 0x20 bytes of it) whose first field is titleId[CELL_DISCGAME_SYSP_TITLEID_SIZE].
 * The return code is what carries disc-vs-HDD: CELL_OK means booted from disc,
 * CELL_DISCGAME_ERROR_NOT_DISCBOOT (0x8002BD02) means not -- GT5P branches on
 * exactly those two values and ignores everything else.
 */
s32 cellDiscGameGetBootDiscInfo(void* getParam)
{
    uint32_t ea = (uint32_t)(uintptr_t)getParam;
    printf("[cellSysutil] DiscGameGetBootDiscInfo(param=0x%08X)\n", ea);

    if (ea) {
        extern const char* cellGame_get_title_id(void);
        const char* tid = cellGame_get_title_id();
        if (!tid || !tid[0]) tid = "GAME00000";
        size_t n = strlen(tid);
        if (n > CELL_DISCGAME_SYSP_TITLEID_SIZE - 1)
            n = CELL_DISCGAME_SYSP_TITLEID_SIZE - 1;
        memcpy(vm_base + ea, tid, n);
        vm_base[ea + n] = '\0';
    }

    /* PS3_DISCGAME_BOOT=0 reports NOT_DISCBOOT instead, for a title that is
     * genuinely installed to HDD. Disc is the default because that is the tree
     * cellFs actually serves. */
    { static int s_disc = -1;
      if (s_disc < 0) { const char* e = getenv("PS3_DISCGAME_BOOT");
                        s_disc = e ? atoi(e) : 1; }
      if (!s_disc) {
          printf("[cellSysutil]   -> NOT_DISCBOOT\n");
          return (s32)CELL_DISCGAME_ERROR_NOT_DISCBOOT;
      } }
    printf("[cellSysutil]   -> disc boot, titleId='%s'\n",
           (const char*)(vm_base + ea));
    return CELL_OK;
}

s32 cellDiscGameRegisterDiscChangeCallback(void (*callback)(void*), void* arg)
{
    printf("[cellSysutil] DiscGameRegisterDiscChangeCallback()\n");
    s_disc_change_cb = callback;
    s_disc_change_arg = arg;
    return CELL_OK;
}

s32 cellDiscGameUnregisterDiscChangeCallback(void)
{
    printf("[cellSysutil] DiscGameUnregisterDiscChangeCallback()\n");
    s_disc_change_cb = NULL;
    s_disc_change_arg = NULL;
    return CELL_OK;
}

/* ---------------------------------------------------------------------------
 * Misc utilities
 * -----------------------------------------------------------------------*/

s32 cellSysutilGetLicenseArea(void)
{
    /* Return 'A' for America */
    return 'A';
}

s32 cellSysutilIsMeetingApp(void)
{
    return 0; /* Not a meeting app */
}

/* ---------------------------------------------------------------------------
 * Save states: cellSysutil's part of the SUTL section (runtime/savestate/
 * ss_state.h, engine design 6.2)
 *
 * cellSysmodule.c registers the section and writes it from what this file
 * describes -- field lists, record iterators, a check -- so this file calls
 * nothing of the save-state engine and the tests that link it alone (trophy
 * registration, dialog callbacks) still build. Records:
 *   sysutil      BGM enable / status, the system cache mount, whether the
 *                title pumps sysutil, the disc-change callback (OPD, arg)
 *   callbacks    each registered slot's OPD and userdata, keyed by slot
 *   events       the event ring from head to tail (restored at head 0)
 *   completions  the queued one-shot guest callbacks (dialog answers, the
 *                trophy registration's completion) in delivery order: OPD
 *                and arguments, by value
 * Every writer of these is a guest thread inside an HLE call, so with every
 * guest thread parked they hold still and are read without a lock. A batch
 * drain_guest_completions has detached lives only while its callbacks run,
 * and a thread inside a guest callback is never parked by a strict stop.
 * -----------------------------------------------------------------------*/
static uint32_t s_ss_disc_change_cb, s_ss_disc_change_arg;   /* capture scratch: the EAs */
static const ss_field k_sysutil_ss_fields[] = {
    SS_FIELD(s_bgm_enabled), SS_FIELD(s_bgm_status), SS_FIELD(s_cache_path),
    SS_FIELD(s_cache_mounted), SS_FIELD(s_pump_seen),
    SS_FIELD_AS("disc_change_cb", s_ss_disc_change_cb),
    SS_FIELD_AS("disc_change_arg", s_ss_disc_change_arg),
};
const ss_list cellSysutil_ss_list = SS_LIST("sysutil", k_sysutil_ss_fields);
static const ss_field k_sysutil_ss_cb_fields[] = {
    SS_MEMBER(SysutilCallbackSlot, guest_opd), SS_MEMBER(SysutilCallbackSlot, userdata),
};
const ss_list cellSysutil_ss_callbacks_list = SS_LIST("callbacks", k_sysutil_ss_cb_fields);
static const ss_field k_sysutil_ss_event_fields[] = {
    SS_MEMBER(SysutilEvent, slot), SS_MEMBER(SysutilEvent, status), SS_MEMBER(SysutilEvent, param),
};
const ss_list cellSysutil_ss_events_list = SS_LIST("events", k_sysutil_ss_event_fields);
static const ss_field k_sysutil_ss_completion_fields[] = {
    SS_MEMBER(GuestCompletion, opd), SS_MEMBER(GuestCompletion, args),
};
const ss_list cellSysutil_ss_completions_list = SS_LIST("completions", k_sysutil_ss_completion_fields);

/* Everything parked: the disc-change callback's guest values (the HLE
 * adapter hands them over in pointer-typed parameters) into the scratch the
 * "sysutil" list names. */
void cellSysutil_ss_prepare(void)
{
    s_ss_disc_change_cb  = (uint32_t)(uintptr_t)s_disc_change_cb;
    s_ss_disc_change_arg = (uint32_t)(uintptr_t)s_disc_change_arg;
}

/* The record iterators: called with i = 0, 1, 2, ... in order; -1 past the
 * end, 0 nothing at i, 1 = *rec is record i, keyed *key. */
int cellSysutil_ss_callback(uint32_t i, uint32_t* key, const void** rec)
{
    if (i >= CELL_SYSUTIL_MAX_CALLBACKS) return -1;
    if (!s_callbacks[i].registered) return 0;
    *key = i;
    *rec = &s_callbacks[i];
    return 1;
}

int cellSysutil_ss_event(uint32_t i, uint32_t* key, const void** rec)
{
    const int n = (s_event_tail - s_event_head + SYSUTIL_EVENT_QUEUE_SIZE) % SYSUTIL_EVENT_QUEUE_SIZE;
    if ((int)i >= n) return -1;
    *key = i;
    *rec = &s_event_queue[(s_event_head + (int)i) % SYSUTIL_EVENT_QUEUE_SIZE];
    return 1;
}

/* A cursor walks the list (i = 0 starts it), at most 4096 entries. */
static const GuestCompletion* s_ss_completion_at;
int cellSysutil_ss_completion(uint32_t i, uint32_t* key, const void** rec)
{
    s_ss_completion_at = i == 0 ? s_completion_head : s_ss_completion_at ? s_ss_completion_at->next : NULL;
    if (!s_ss_completion_at || i >= 4096) return -1;
    *key = i;
    *rec = s_ss_completion_at;
    return 1;
}

/* ---- the load (M4c): cellSysmodule.c reads the image, these put it back.
 * By value, all of it (engine design 6.2): nothing here is a host object
 * but the completion nodes, which are rebuilt. */

/* Teardown, every guest thread gone (a batch a discarded thread had detached
 * died with it): the completion list freed, the ring and the callback slots
 * empty, the rest at its boot value. */
void cellSysutil_ss_teardown(void)
{
    COMPLETION_LOCK();
    GuestCompletion* c = s_completion_head;
    s_completion_head = s_completion_tail = NULL;
    COMPLETION_UNLOCK();
    while (c) {
        GuestCompletion* next = c->next;
        free(c);
        c = next;
    }
    memset(s_callbacks, 0, sizeof(s_callbacks));
    memset(s_event_queue, 0, sizeof(s_event_queue));
    s_event_head = s_event_tail = 0;
    s_bgm_enabled = 1;
    s_bgm_status = CELL_SYSUTIL_BGMPLAYBACK_STATUS_STOP;
    s_cache_path[0] = '\0';
    s_cache_mounted = 0;
    s_pump_seen = 0;
    s_disc_change_cb = NULL;
    s_disc_change_arg = NULL;
}

/* After the "sysutil" record is back: the disc-change callback from the
 * guest values it carries; the cache path ends inside its buffer. */
void cellSysutil_ss_apply(void)
{
    s_disc_change_cb  = (void (*)(void*))(uintptr_t)s_ss_disc_change_cb;
    s_disc_change_arg = (void*)(uintptr_t)s_ss_disc_change_arg;
    s_cache_path[sizeof(s_cache_path) - 1] = '\0';
}

/* The records' puts: i = the record's place in its list, key its key, rec a
 * zeroed copy of the struct with the listed members; check, and with apply
 * store. 0, or -1 with why. */
const uint32_t cellSysutil_ss_callback_size   = (uint32_t)sizeof(SysutilCallbackSlot);
const uint32_t cellSysutil_ss_event_size      = (uint32_t)sizeof(SysutilEvent);
const uint32_t cellSysutil_ss_completion_size = (uint32_t)sizeof(GuestCompletion);

int cellSysutil_ss_callback_put(uint32_t i, uint32_t key, const void* rec, int apply, char* why, size_t n)
{
    const SysutilCallbackSlot* s = (const SysutilCallbackSlot*)rec;
    (void)i;
    if (key >= CELL_SYSUTIL_MAX_CALLBACKS || !s->guest_opd) {
        snprintf(why, n, "slot %u, OPD 0x%08X: not a registered callback (%d slots)", key, s->guest_opd,
                 CELL_SYSUTIL_MAX_CALLBACKS);
        return -1;
    }
    if (!apply) return 0;
    s_callbacks[key].guest_opd  = s->guest_opd;
    s_callbacks[key].userdata   = s->userdata;
    s_callbacks[key].registered = 1;
    return 0;
}

/* The ring comes back from head 0, in order: record i is entry i. */
int cellSysutil_ss_event_put(uint32_t i, uint32_t key, const void* rec, int apply, char* why, size_t n)
{
    if (key != i || i >= SYSUTIL_EVENT_QUEUE_SIZE - 1) {
        snprintf(why, n, "entry %u at place %u: not the ring in order (it holds %d)", key, i,
                 SYSUTIL_EVENT_QUEUE_SIZE - 1);
        return -1;
    }
    if (!apply) return 0;
    s_event_queue[i] = *(const SysutilEvent*)rec;
    s_event_tail = (int)i + 1;
    return 0;
}

/* In delivery order, each a new node at the tail. */
int cellSysutil_ss_completion_put(uint32_t i, uint32_t key, const void* rec, int apply, char* why, size_t n)
{
    const GuestCompletion* c = (const GuestCompletion*)rec;
    if (key != i || i >= 4096 || !c->opd) {
        snprintf(why, n, "completion %u at place %u, OPD 0x%08X: not the list in order", key, i, c->opd);
        return -1;
    }
    if (!apply) return 0;
    GuestCompletion* item = (GuestCompletion*)malloc(sizeof(*item));
    if (!item) {
        snprintf(why, n, "out of memory for completion %u", i);
        return -1;
    }
    item->next = NULL;
    item->opd = c->opd;
    memcpy(item->args, c->args, sizeof(item->args));
    COMPLETION_LOCK();
    if (s_completion_tail) s_completion_tail->next = item;
    else s_completion_head = item;
    s_completion_tail = item;
    COMPLETION_UNLOCK();
    return 0;
}

/* Strict save: refused while something holds the completion list's lock
 * (only a guest thread queueing or detaching holds it, for a few
 * instructions; a parked thread never does). A try, never a wait. */
int cellSysutil_ss_check(char* why, size_t n)
{
#ifdef _WIN32
    const int held = !TryAcquireSRWLockExclusive(&s_completion_lock);
#else
    const int held = pthread_mutex_trylock(&s_completion_lock) != 0;
#endif
    if (held) {
        snprintf(why, n, "the sysutil completion list is being changed");
        return SS_REASON_SECTION;
    }
    COMPLETION_UNLOCK();
    return 0;
}
