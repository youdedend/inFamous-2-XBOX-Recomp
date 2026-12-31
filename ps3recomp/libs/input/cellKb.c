/*
 * ps3recomp - cellKb HLE implementation
 *
 * Keyboard input. Tracks key state from host keyboard events and provides
 * data in PS3 CellKbData format.
 *
 * The host input layer (SDL2 event loop, etc.) should call cellKb_keyEvent()
 * whenever a key is pressed or released.
 */

#include "cellKb.h"
#include "cellPad.h"     /* CELL_PAD_MAX_PORT_NUM: PAD_'s load checks */
#include "cellMouse.h"   /* CELL_MOUSE_MAX_MICE: the same */
#include "../../runtime/savestate/ss_state.h"   /* save-state image: the PAD_ section */
#include <stdio.h>
#include <string.h>
#include <stdint.h>

/* HLE args are GUEST effective addresses; guest structs are BIG-ENDIAN. Write
 * through the vm accessors (cellPad.c idiom) -- dereferencing the "pointer"
 * as host memory faults (LBP: cellKbGetInfo memset at guest-stack EA
 * 0x0FEFF814 crashed the boot right after the loading phase). */
extern void vm_write8 (unsigned long long a, unsigned char  v);
extern void vm_write16(unsigned long long a, unsigned short v);
extern void vm_write32(unsigned long long a, unsigned int   v);

/* ---------------------------------------------------------------------------
 * Internal state
 * -----------------------------------------------------------------------*/

#define KB_MAX_TRACKED_KEYS 256

typedef struct {
    int  connected;
    u32  rmode;         /* CELL_KB_RMODE_INPUTCHAR or CELL_KB_RMODE_PACKET */
    u32  codetype;      /* CELL_KB_CODETYPE_RAW or CELL_KB_CODETYPE_ASCII */
    u32  mkey;          /* Current modifier flags */
    u32  led;           /* Current LED flags */
    u8   key_state[KB_MAX_TRACKED_KEYS]; /* 1 = pressed */
    /* Ring buffer for key events (PACKET mode) */
    u16  event_buf[CELL_KB_MAX_KEYCODES];
    s32  event_count;
} KbPortState;

static int         s_kb_initialized = 0;
static u32         s_kb_max_connect = 0;
static KbPortState s_kb_ports[CELL_KB_MAX_KEYBOARDS];

/* ---------------------------------------------------------------------------
 * Host key event injection
 * -----------------------------------------------------------------------*/

void cellKb_keyEvent(u32 port, u16 keycode, int pressed)
{
    if (!s_kb_initialized || port >= CELL_KB_MAX_KEYBOARDS)
        return;

    KbPortState* kb = &s_kb_ports[port];
    if (!kb->connected)
        kb->connected = 1;

    if (keycode < KB_MAX_TRACKED_KEYS)
        kb->key_state[keycode] = pressed ? 1 : 0;

    /* Update modifier flags */
    u32 mflag = 0;
    switch (keycode) {
        case 0xE0: mflag = CELL_KB_MKEY_L_CTRL;  break;
        case 0xE1: mflag = CELL_KB_MKEY_L_SHIFT;  break;
        case 0xE2: mflag = CELL_KB_MKEY_L_ALT;    break;
        case 0xE3: mflag = CELL_KB_MKEY_L_WIN;    break;
        case 0xE4: mflag = CELL_KB_MKEY_R_CTRL;   break;
        case 0xE5: mflag = CELL_KB_MKEY_R_SHIFT;  break;
        case 0xE6: mflag = CELL_KB_MKEY_R_ALT;    break;
        case 0xE7: mflag = CELL_KB_MKEY_R_WIN;    break;
    }
    if (mflag) {
        if (pressed) kb->mkey |= mflag;
        else         kb->mkey &= ~mflag;
    }

    /* In packet mode, buffer the keycode on press */
    if (kb->rmode == CELL_KB_RMODE_PACKET && pressed) {
        if (kb->event_count < CELL_KB_MAX_KEYCODES) {
            kb->event_buf[kb->event_count++] = keycode;
        }
    }
}

/* ---------------------------------------------------------------------------
 * Keycode conversion: RAW (USB HID) to ASCII
 * -----------------------------------------------------------------------*/

static u16 kb_raw_to_ascii(u16 raw, u32 mkey)
{
    int shifted = (mkey & (CELL_KB_MKEY_L_SHIFT | CELL_KB_MKEY_R_SHIFT)) != 0;

    /* Letters A-Z */
    if (raw >= CELL_KEYC_A && raw <= CELL_KEYC_Z) {
        u16 base = (u16)('a' + (raw - CELL_KEYC_A));
        if (shifted) base = (u16)(base - 32);
        return base;
    }
    /* Numbers 1-9,0 */
    if (raw >= CELL_KEYC_1 && raw <= CELL_KEYC_9) {
        if (shifted) {
            const char shifted_nums[] = "!@#$%^&*(";
            return (u16)shifted_nums[raw - CELL_KEYC_1];
        }
        return (u16)('1' + (raw - CELL_KEYC_1));
    }
    if (raw == CELL_KEYC_0) return shifted ? (u16)')' : (u16)'0';
    if (raw == CELL_KEYC_ENTER) return (u16)'\n';
    if (raw == CELL_KEYC_ESCAPE) return (u16)0x1B;
    if (raw == CELL_KEYC_BS) return (u16)'\b';
    if (raw == CELL_KEYC_TAB) return (u16)'\t';
    if (raw == CELL_KEYC_SPACE) return (u16)' ';

    return raw; /* fallback */
}

/* ---------------------------------------------------------------------------
 * API implementations
 * -----------------------------------------------------------------------*/

s32 cellKbInit(u32 max_connect)
{
    printf("[cellKb] Init(max_connect=%u)\n", max_connect);

    if (s_kb_initialized)
        return CELL_KB_ERROR_ALREADY_INITIALIZED;

    if (max_connect == 0 || max_connect > CELL_KB_MAX_KEYBOARDS)
        return CELL_KB_ERROR_INVALID_PARAMETER;

    s_kb_initialized = 1;
    s_kb_max_connect = max_connect;
    memset(s_kb_ports, 0, sizeof(s_kb_ports));

    /* Assume keyboard 0 is always connected on the host */
    s_kb_ports[0].connected = 1;
    s_kb_ports[0].rmode = CELL_KB_RMODE_INPUTCHAR;
    s_kb_ports[0].codetype = CELL_KB_CODETYPE_ASCII;

    return CELL_OK;
}

s32 cellKbEnd(void)
{
    printf("[cellKb] End()\n");

    if (!s_kb_initialized)
        return CELL_KB_ERROR_UNINITIALIZED;

    s_kb_initialized = 0;
    return CELL_OK;
}

/* Guest CellKbData layout (big-endian): +0x00 led u32, +0x04 mkey u32,
 * +0x08 len s32, +0x0C keycode[62] u16. */
s32 cellKbGetData(u32 port_no, CellKbData* data)
{
    unsigned long long ea = (unsigned int)(uintptr_t)data;

    if (!s_kb_initialized)
        return CELL_KB_ERROR_UNINITIALIZED;

    if (port_no >= s_kb_max_connect || !data)
        return CELL_KB_ERROR_INVALID_PARAMETER;

    KbPortState* kb = &s_kb_ports[port_no];

    if (!kb->connected) {
        vm_write32(ea + 0x00, 0);
        vm_write32(ea + 0x04, 0);
        vm_write32(ea + 0x08, 0);
        return CELL_KB_ERROR_NO_DEVICE;
    }

    vm_write32(ea + 0x00, kb->led);
    vm_write32(ea + 0x04, kb->mkey);

    if (kb->rmode == CELL_KB_RMODE_PACKET) {
        /* Return buffered key events */
        vm_write32(ea + 0x08, (u32)kb->event_count);
        for (s32 i = 0; i < kb->event_count && i < CELL_KB_MAX_KEYCODES; i++) {
            u16 code = kb->event_buf[i];
            if (kb->codetype == CELL_KB_CODETYPE_ASCII)
                code = kb_raw_to_ascii(code, kb->mkey);
            vm_write16(ea + 0x0C + (u32)i * 2, code);
        }
        /* Clear event buffer after reading */
        kb->event_count = 0;
    } else {
        /* INPUTCHAR mode: report currently held keys */
        s32 count = 0;
        for (int i = 0; i < KB_MAX_TRACKED_KEYS && count < CELL_KB_MAX_KEYCODES; i++) {
            if (kb->key_state[i]) {
                u16 code = (u16)i;
                if (kb->codetype == CELL_KB_CODETYPE_ASCII)
                    code = kb_raw_to_ascii(code, kb->mkey);
                vm_write16(ea + 0x0C + (u32)count * 2, code);
                count++;
            }
        }
        vm_write32(ea + 0x08, (u32)count);
    }

    return CELL_OK;
}

/* Guest CellKbInfo layout (big-endian): +0x00 max_connect u32, +0x04
 * now_connect u32, +0x08 info u32, +0x0C status[] u8 PER KEYBOARD (bytes,
 * not u32s -- SDK/RPCS3 layout). */
s32 cellKbGetInfo(CellKbInfo* info)
{
    unsigned long long ea = (unsigned int)(uintptr_t)info;

    if (!s_kb_initialized)
        return CELL_KB_ERROR_UNINITIALIZED;

    if (!info)
        return CELL_KB_ERROR_INVALID_PARAMETER;

    vm_write32(ea + 0x00, s_kb_max_connect);
    vm_write32(ea + 0x08, 0);                      /* system info flags */

    u32 connected = 0;
    for (u32 i = 0; i < s_kb_max_connect; i++) {
        int on = s_kb_ports[i].connected;
        vm_write8(ea + 0x0C + i, on ? CELL_KB_STATUS_CONNECTED : 0);
        if (on) connected++;
    }
    vm_write32(ea + 0x04, connected);              /* now_connect */

    return CELL_OK;
}

s32 cellKbSetReadMode(u32 port_no, u32 rmode)
{
    printf("[cellKb] SetReadMode(port=%u, rmode=%u)\n", port_no, rmode);

    if (!s_kb_initialized)
        return CELL_KB_ERROR_UNINITIALIZED;

    if (port_no >= CELL_KB_MAX_KEYBOARDS)
        return CELL_KB_ERROR_INVALID_PARAMETER;

    if (rmode != CELL_KB_RMODE_INPUTCHAR && rmode != CELL_KB_RMODE_PACKET)
        return CELL_KB_ERROR_INVALID_PARAMETER;

    s_kb_ports[port_no].rmode = rmode;
    return CELL_OK;
}

s32 cellKbSetCodeType(u32 port_no, u32 codetype)
{
    printf("[cellKb] SetCodeType(port=%u, codetype=%u)\n", port_no, codetype);

    if (!s_kb_initialized)
        return CELL_KB_ERROR_UNINITIALIZED;

    if (port_no >= CELL_KB_MAX_KEYBOARDS)
        return CELL_KB_ERROR_INVALID_PARAMETER;

    if (codetype != CELL_KB_CODETYPE_RAW && codetype != CELL_KB_CODETYPE_ASCII)
        return CELL_KB_ERROR_INVALID_PARAMETER;

    s_kb_ports[port_no].codetype = codetype;
    return CELL_OK;
}

s32 cellKbClearBuf(u32 port_no)
{
    if (!s_kb_initialized)
        return CELL_KB_ERROR_UNINITIALIZED;

    if (port_no >= CELL_KB_MAX_KEYBOARDS)
        return CELL_KB_ERROR_INVALID_PARAMETER;

    memset(s_kb_ports[port_no].key_state, 0, sizeof(s_kb_ports[port_no].key_state));
    s_kb_ports[port_no].event_count = 0;
    return CELL_OK;
}

/* ---------------------------------------------------------------------------
 * Save states: the PAD_ section (runtime/savestate/ss_state.h, engine design
 * 6.2) -- the guest state of cellPad, cellKb and cellMouse
 *
 * Registered here, not in cellPad.c: cellPad.c and cellMouse.c only describe
 * their parts (a field list, a record iterator) and call nothing of the
 * save-state engine, so they still build without it (cellPad's host test);
 * this file has no test of its own. Captured with every guest thread parked;
 * none of these tables has a lock. Records, in order:
 *   pad        cellPad: initialised, max_connect, the port settings (press /
 *              sensor modes), the title's last motor request per port
 *   kb         initialised, max_connect
 *   keyboards  per port (keyed by it): read mode, code type, modifier and
 *              LED state, the keys held and the packets not yet read
 *   mouse      initialised, max_connect
 *   mice       per port: mode, buttons, the motion not yet read, the ring
 * No strict-save blocker: none of the three libraries has anything in flight.
 * A load (M4c): check_image refuses, before anything stops, a port count or
 * a record no port has; teardown leaves the three libraries at their boot
 * state; restore writes the lists back (ss_read_fields: the statics as they
 * were) and every port record, then lets cellPad start its reports over
 * (cellPad_ss_restore_done: the latches, the motion, the motors). The host
 * side -- the controllers, the keyboard/mouse table, the capture -- is kept;
 * cellPad's backend is opened at the release if the loaded state needs it
 * and this session never initialised the pad. Nothing here is host-only:
 * every listed value comes back as it was, and the fidelity check compares
 * all of it.
 * -----------------------------------------------------------------------*/
extern const ss_list cellPad_ss_list;                    /* cellPad.c */
void cellPad_ss_teardown(void);
int  cellPad_ss_restore_done(char* why, size_t n);
void cellPad_ss_after_release(void);
extern const ss_list cellMouse_ss_list, cellMouse_ss_mice_list;   /* cellMouse.c */
int cellMouse_ss_mouse(uint32_t i, uint32_t* key, const void** rec);
extern const uint32_t cellMouse_ss_mouse_size;
void cellMouse_ss_teardown(void);
int  cellMouse_ss_mouse_put(uint32_t i, uint32_t key, const void* rec, int apply, char* why, size_t n);
int  cellMouse_ss_restore_done(char* why, size_t n);
/* libs/system/cellSysmodule.c: a part's records through its put(), a field
 * of a statics list as the image holds it (the load's shared helpers). */
typedef int (*sysmod_ss_put_fn)(uint32_t i, uint32_t key, const void* rec, int apply, char* why, size_t n);
int cellSysmodule_ss_recs_put(ss_reader* r, const ss_list* l, uint32_t size, sysmod_ss_put_fn put, int apply);
int cellSysmodule_ss_peek(ss_reader* r, const ss_list* l, const char* field, void* out, uint32_t size);

static const ss_field k_kb_ss_fields[] = {
    SS_FIELD(s_kb_initialized), SS_FIELD(s_kb_max_connect),
};
static const ss_list k_kb_ss_list = SS_LIST("kb", k_kb_ss_fields);
static const ss_field k_kb_ss_port_fields[] = {
    SS_MEMBER(KbPortState, connected), SS_MEMBER(KbPortState, rmode),
    SS_MEMBER(KbPortState, codetype), SS_MEMBER(KbPortState, mkey),
    SS_MEMBER(KbPortState, led), SS_MEMBER(KbPortState, key_state),
    SS_MEMBER(KbPortState, event_buf), SS_MEMBER(KbPortState, event_count),
};
static const ss_list k_kb_ss_port_list = SS_LIST("keyboards", k_kb_ss_port_fields);
static const ss_list* const k_pad_ss_lists[] = {
    &cellPad_ss_list, &k_kb_ss_list, &k_kb_ss_port_list, &cellMouse_ss_list,
    &cellMouse_ss_mice_list, NULL
};

static int pad_ss_capture(ss_writer* w)
{
    ss_write_fields(w, &cellPad_ss_list);
    ss_write_fields(w, &k_kb_ss_list);
    ss_recs_begin(w, &k_kb_ss_port_list);
    for (u32 i = 0; s_kb_initialized && i < CELL_KB_MAX_KEYBOARDS; i++)
        ss_recs_add(w, i, &s_kb_ports[i]);
    ss_recs_end(w);
    ss_write_fields(w, &cellMouse_ss_list);
    ss_recs_begin(w, &cellMouse_ss_mice_list);
    uint32_t key;
    const void* rec;
    for (uint32_t i = 0;; i++) {
        const int r = cellMouse_ss_mouse(i, &key, &rec);
        if (r < 0) break;
        if (r) ss_recs_add(w, key, rec);
    }
    ss_recs_end(w);
    return ss_writer_error(w);
}

/* A "keyboards" record for port `key` (a zeroed KbPortState with the listed
 * members, all of them): a port this library has, a read mode and code type
 * cellKbSetReadMode / SetCodeType accept, a packet count within the buffer;
 * with apply, stored. */
static int kb_ss_port_put(uint32_t i, uint32_t key, const void* rec, int apply, char* why, size_t n)
{
    const KbPortState* k = (const KbPortState*)rec;
    (void)i;
    if (key >= CELL_KB_MAX_KEYBOARDS) {
        snprintf(why, n, "no keyboard port %u (%d ports)", key, CELL_KB_MAX_KEYBOARDS);
        return -1;
    }
    if ((k->rmode != CELL_KB_RMODE_INPUTCHAR && k->rmode != CELL_KB_RMODE_PACKET) ||
        (k->codetype != CELL_KB_CODETYPE_RAW && k->codetype != CELL_KB_CODETYPE_ASCII)) {
        snprintf(why, n, "rmode %u / codetype %u: not a mode cellKb accepts", k->rmode, k->codetype);
        return -1;
    }
    if (k->event_count < 0 || k->event_count > CELL_KB_MAX_KEYCODES) {
        snprintf(why, n, "event_count %d outside the buffer's 0..%d", k->event_count, CELL_KB_MAX_KEYCODES);
        return -1;
    }
    if (apply) s_kb_ports[key] = *k;
    return 0;
}

/* Before the stop, the world running: what restore() will need, read from
 * the image only (the statics are the running game's). */
static int pad_ss_check_image(ss_reader* r)
{
    uint32_t v = 0;
    int e;
    if ((e = cellSysmodule_ss_peek(r, &cellPad_ss_list, "s_max_connect", &v, 4)) != 0) return e;
    if (v > CELL_PAD_MAX_PORT_NUM)
        return ss_reader_fail(r, SS_E_CORRUPT, "pad.s_max_connect: %u above the %d ports", v, CELL_PAD_MAX_PORT_NUM);
    if ((e = cellSysmodule_ss_peek(r, &k_kb_ss_list, "s_kb_max_connect", &v, 4)) != 0) return e;
    if (v > CELL_KB_MAX_KEYBOARDS)
        return ss_reader_fail(r, SS_E_CORRUPT, "kb.s_kb_max_connect: %u above the %d ports", v, CELL_KB_MAX_KEYBOARDS);
    if ((e = cellSysmodule_ss_peek(r, &cellMouse_ss_list, "s_mouse_max_connect", &v, 4)) != 0) return e;
    if (v > CELL_MOUSE_MAX_MICE)
        return ss_reader_fail(r, SS_E_CORRUPT, "mouse.s_mouse_max_connect: %u above the %d ports", v,
                              CELL_MOUSE_MAX_MICE);
    if ((e = cellSysmodule_ss_recs_put(r, &k_kb_ss_port_list, (uint32_t)sizeof(KbPortState), kb_ss_port_put, 0)))
        return e;
    return cellSysmodule_ss_recs_put(r, &cellMouse_ss_mice_list, cellMouse_ss_mouse_size, cellMouse_ss_mouse_put, 0);
}

/* Every guest thread gone: the three libraries at their boot state. */
static void pad_ss_teardown(void)
{
    cellPad_ss_teardown();
    s_kb_initialized = 0;
    s_kb_max_connect = 0;
    memset(s_kb_ports, 0, sizeof(s_kb_ports));
    cellMouse_ss_teardown();
}

static int pad_ss_restore(ss_reader* r)
{
    int e = ss_read_fields(r, &cellPad_ss_list);
    if (!e) e = ss_read_fields(r, &k_kb_ss_list);
    if (!e) e = cellSysmodule_ss_recs_put(r, &k_kb_ss_port_list, (uint32_t)sizeof(KbPortState), kb_ss_port_put, 1);
    if (!e) e = ss_read_fields(r, &cellMouse_ss_list);
    if (!e) e = cellSysmodule_ss_recs_put(r, &cellMouse_ss_mice_list, cellMouse_ss_mouse_size,
                                          cellMouse_ss_mouse_put, 1);
    if (e) return e;
    char why[160] = "";
    if (s_kb_max_connect > CELL_KB_MAX_KEYBOARDS)
        return ss_reader_fail(r, SS_E_CORRUPT, "kb.s_kb_max_connect: %u above the %d ports", s_kb_max_connect,
                              CELL_KB_MAX_KEYBOARDS);
    if (cellMouse_ss_restore_done(why, sizeof why) || cellPad_ss_restore_done(why, sizeof why))
        return ss_reader_fail(r, SS_E_CORRUPT, "%s", why);
    return SS_OK;
}

static const ss_section_ops k_pad_ss_ops = {
    SS_FOURCC('P', 'A', 'D', '_'), 1, 0, SS_ORDER_PAD,
    NULL, pad_ss_capture, pad_ss_teardown, pad_ss_restore, cellPad_ss_after_release,
    "cellPad, cellKb, cellMouse", k_pad_ss_lists, NULL,
    NULL, pad_ss_check_image,
};
SS_SECTION_REGISTER(k_pad_ss_ops)
