/*
 * ps3recomp - cellGcmSys HLE module implementation
 *
 * Manages RSX initialization, display buffer registration, flip control,
 * command buffer control, tile/zcull configuration, IO memory mapping,
 * report/label areas, and address-to-offset translation.
 *
 * Actual rendering is handled elsewhere -- this module just tracks state.
 */

#include "rsx_live_draw.h"
#include "rsx_draw_engine.h"
#include "cellGcmSys.h"
#include "../../runtime/platform/win32_compat.h"
#include "../../runtime/ppu/ppu_memory.h"   /* vm_write32 (translate + byte-swap, OOB-safe) */
#include "../../runtime/memory/vm.h"    /* VM_HLE_INJECT_BASE */
#include "../../runtime/savestate/ss_core.h"   /* ss_walker_info (save-state census) */
#include "../../runtime/savestate/ss_state.h"  /* its part of the GCM_ save-state section (end of file) */
#include "../../runtime/syscalls/wait_events.h"   /* WAIT_EVENTS: SPU-put / label pokes */
#include "../../runtime/platform/guest_clock.h"     /* the one guest clock (save states M4c) */
#include "../../runtime/platform/chain_trace.h"     /* CHAIN_TRACE: the walker's idle waits */
#include "rsx_commands.h"                    /* rsx_state, rsx_process_command_buffer */
#include "rsx_report.h"                      /* exact reports, zcull binding state */
#include "../../include/ps3emu/guest_call.h" /* g_ps3_guest_caller for direct handler dispatch */
#include "../../include/ps3emu/options.h"    /* fps_cap (the settings store) */

/* Guest EA of the GCM context (begin/end/current/callback) the title writes its
 * command stream into; recorded by cellGcmSetupContext, drained by the RSX. */
static u32 s_gcm_context_ea = 0;
#include <stdio.h>
#include <string.h>
#include <stdlib.h>
#include <stdint.h>

#ifdef _WIN32
#include <windows.h>
#else
#include <time.h>
#endif

/* ---------------------------------------------------------------------------
 * Timestamp helpers (same pattern as sys_timer)
 * -----------------------------------------------------------------------*/

#ifdef _WIN32
static LARGE_INTEGER s_qpc_freq;
static int           s_qpc_init = 0;

static void ensure_qpc_init(void)
{
    if (!s_qpc_init) {
        QueryPerformanceFrequency(&s_qpc_freq);
        s_qpc_init = 1;
    }
}

/* The one guest clock (runtime/platform/guest_clock.h; save states M4c):
 * the flip time and the report / cellGcmGetTimeStamp timestamps the guest
 * reads stand still across a save and go on from the snapshot after a load. */
static u64 get_timestamp_ns(void)
{
    ensure_qpc_init();
    const long long now = ps3_guest_qpc();
    /* Convert to nanoseconds: (count * 1e9) / freq */
    return (u64)((double)now * 1000000000.0 / (double)s_qpc_freq.QuadPart);
}
#else
static u64 get_timestamp_ns(void)
{
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (u64)ts.tv_sec * 1000000000ULL + (u64)ts.tv_nsec;
}
#endif

/* ---------------------------------------------------------------------------
 * Internal state
 * -----------------------------------------------------------------------*/

static int  s_gcm_initialized = 0;
static u32  s_flip_mode   = CELL_GCM_DISPLAY_VSYNC;
static u32  s_flip_status = CELL_GCM_FLIP_STATUS_DONE;

/* Count of guest flip requests (SetFlipCommand / SetPrepareFlip). The present
 * loop uses this as the frame boundary: presenting only when a flip arrived
 * keeps partially-drained frames off screen (the ticker otherwise presents on
 * a fixed 16ms clock, and a drain that catches the guest mid-frame -- e.g.
 * while it's blocked in the FIFO-wrap recycle callback -- would show a
 * clear+few-draws frame as a visible flicker). */
static volatile u32 s_flip_request_count = 0;
/* Flips counted when the title asked for them, not where they sit in the
 * command stream: cellGcmSetFlip / cellGcmSetFlipCommand called directly, a
 * _cellGcmSetFlipCommand that found no room for its marker, cellGcmSetPrepareFlip.
 * Such a count can run ahead of the drain. The backend's display-clear present
 * (rsx_present_gate.h, PRESENT_ORDERED) trusts the flips since its last present
 * as frame boundaries only while this has not moved. Monotonic for the process
 * (host state; a save-state load keeps it, as it keeps the backend's snapshot).
 * Incremented BEFORE s_flip_request_count, and the backend reads the request
 * count first: a reader that sees a call-time flip in the request count sees
 * it here too. Whether a flip is ordered is the caller's argument
 * (gcm_flip_request), never shared state: the walker's flip words and
 * FLIP_HEAD methods are ordered (gcm_flip_walker), every other path is not. */
static volatile u32 s_flip_unordered = 0;
unsigned cellGcm_flip_unordered_count(void) { return s_flip_unordered; }
static s32 gcm_flip_walker(u32 bufferId);

u32 cellGcm_flip_request_count(void)
{
    return s_flip_request_count;
}
/* FRAME_TRACE (rsx_d3d12_backend.c sets g_ftr_on): when the guest requested
 * each flip (QPC, ring of 64 by request number -- the game times its frame
 * right after the request), how many requests the walker has reached in the
 * FIFO, and the walker's idle time. Nothing is written while it is off. */
int g_ftr_on;
long long g_ftr_req_qpc[64];
volatile unsigned g_ftr_req_n, g_ftr_walk_n;
double g_ftr_idle_s;
/* ...and how often the drain went on past a flip (FIFO catch-up: that frame
 * is never presented) and the largest backlog it found at a flip. */
volatile unsigned g_ftr_fifo_catchup, g_ftr_backlog_max;
/* Set by the title's harness when it has them (src/if2_checkpoint.cpp): the QPC
 * of READY and the scripted right stick X (-1 none), for the rows' labels. */
long long g_ftr_ready_qpc;
volatile int g_ftr_pad_rx = -1;
static u32  s_debug_level = CELL_GCM_DEBUG_LEVEL0;

/* Display buffers */
static CellGcmDisplayInfo s_display_buffers[CELL_GCM_MAX_DISPLAY_BUFFER_NUM];
static int s_display_buffer_set[CELL_GCM_MAX_DISPLAY_BUFFER_NUM];
static u32 s_current_display_buffer_id = 0;
/* Set by the flip (guest thread, at a get==put frame boundary); consumed by
 * the ticker, which presents the accumulated batch BEFORE draining further --
 * presenting on a raw flip-count change raced the drain and showed empty or
 * mixed batches (wave: black flashes, layout flicker). */
static volatile int s_flip_pending = 0;
/* A flip _cellGcmSetFlipCommand queued in the FIFO: | bufferId, bit 8 = ours. */
#define GCM_FLIP_MARKER 0xFEAD0100u
/* ponytail: fixed headroom, far above one frame's commands (Simpsons ~10 KB);
 * derive it from the observed per-frame volume if a title outgrows it. */
#define GCM_FLIP_WRAP_BYTES 0x40000u

int cellGcm_take_flip_pending(void)
{
    int v = s_flip_pending;
    s_flip_pending = 0;
    return v;
}


/* Configuration */
static CellGcmConfig s_config;
/* Offset pages (1MB) known to be LOCAL-memory-derived (set by
 * cellGcmAddressToOffset when the guest converts a localAddress-range EA). */
static u8 s_local_offset_page[1024];

/* Command buffer control */
static CellGcmControl s_control;

/* Offset table storage
 *
 * set_offset_table/clear_offset_table keep these two host arrays in step with
 * the IO mappings, and that part was always fine. What was not: the tables
 * cellGcmGetOffsetTable hands out are indexed BY THE GUEST --
 * ioAddress[ea >> 20] and eaAddress[io >> 20] -- and it handed over 64-bit host
 * pointers through a struct whose guest form is two 4-byte fields, so the title
 * got two truncated addresses pointing at nothing it could read.
 *
 * The guest-visible copy lives in the reserved GCM window alongside the label
 * and control blocks, published on each call. 4096 pages covers the 4 GiB
 * address space at 1 MiB granularity, 8 KiB a side, and this is not a hot path.
 * 0xFFFF means "not mapped", as it does in the host tables. */
/* Default home for the HLE-visible GCM window; a port overrides it before
 * running guest code when its title claims this address range. */
uint32_t ppu_hle_inject_base = 0x20000000u;

static u16 s_io_address_table[65536];
static u16 s_ea_address_table[65536];

#define GCM_OFFSET_TABLE_PAGES   4096u                 /* 4 GiB / 1 MiB       */
#define GCM_OFFSET_TABLE_IO_ADDR (VM_HLE_INJECT_BASE + 0x3000u)           /* ea >> 20  -> io>>20 */
#define GCM_OFFSET_TABLE_EA_ADDR (VM_HLE_INJECT_BASE + 0x5000u)           /* io >> 20  -> ea>>20 */

/* Local memory bump allocator */
static u32 s_local_mem_allocated = 0;  /* next free offset in local memory */

/* IO memory mapping table */
typedef struct IoMapping {
    u32 ea;         /* effective address in main memory */
    u32 io;         /* IO offset (RSX-visible) */
    u32 size;       /* size of mapping */
    int active;     /* 1 if this slot is in use */
} IoMapping;

static IoMapping s_io_mappings[CELL_GCM_MAX_IO_MAPPINGS];
static int s_io_mapping_count = 0;

/* Callback handlers — these are GUEST OPD addresses passed by the
 * recompiled game, not host function pointers. Stored as uint32_t and
 * invoked through g_ps3_guest_caller (see ps3emu/guest_call.h). */

/* Handler mask exported for the RSX event delivery path. Bit layout matches
 * the RPCS3 SYS_RSX_EVENT enum (vblank=0x02, flip=0x04, user_cmd=0x80).
 * The runner's vblank tick reads this to decide which events to send to
 * the libgcm interrupt thread. Updated by Set*Handler below.
 *
 * If g_gcm_driver_info_ea is non-zero, the mask is also written to
 * driver_info + 0x12C0 so the game's own libgcm interrupt path can read it
 * directly from guest memory. The runner sets g_gcm_driver_info_ea during
 * RSX context allocation. */
uint32_t g_gcm_handler_mask = 0;
uint32_t g_gcm_driver_info_ea = 0;

static u32 s_flip_handler_opd     = 0;

/* GCM_FLIPCB_ONTICK=1: fire the guest flip handler only when the flip
 * completes (cellGcmTickFlip), not also when it is requested. */
static int gcm_flipcb_on_tick_only(void)
{
    static int v = -1;
    if (v < 0) v = getenv("GCM_FLIPCB_ONTICK") ? 1 : 0;
    return v;
}

static u32 s_vblank_handler_opd   = 0;
static u32 s_user_handler_opd     = 0;
static u32 s_second_v_handler_opd = 0;
/* YDKJ_HANDLERFIX: the handler OPD's code word (*(opd)) gets clobbered to 0 by a
 * mislifted store, so g_ps3_guest_caller reads code=0 -> "not registered" and the
 * game's per-flip/vblank callback never fires -> render/advance loop stalls. We
 * capture the code at Set*Handler time (OPD still valid) and restore the OPD word
 * before each invocation if it's been clobbered. */
extern u32 vm_read32(unsigned int);
static u32 s_flip_handler_code    = 0;
static u32 s_vblank_handler_code  = 0;
static void ydkj_restore_handler_opd(u32 opd, u32 code) {
    if (!getenv("YDKJ_HANDLERFIX") || !opd || !code) return;
    extern u8* vm_base; if (!vm_base) return;
    if (vm_read32(opd) == 0) {
        u8* p = vm_base + opd; p[0]=(u8)(code>>24); p[1]=(u8)(code>>16); p[2]=(u8)(code>>8); p[3]=(u8)code;
        static int _n=0; if(_n++<6) fprintf(stderr,"[HANDLERFIX] restored clobbered OPD 0x%08X code=0x%08X\n",opd,code);
    }
}
static void gcm_update_handler_mask(void)
{
    uint32_t m = 0;
    if (s_vblank_handler_opd) m |= 0x02;
    if (s_flip_handler_opd)   m |= 0x04;
    if (s_user_handler_opd)   m |= 0x80;
    g_gcm_handler_mask = m;
    if (g_gcm_driver_info_ea)
        vm_write32(g_gcm_driver_info_ea + 0x12C0, m);
}

/* Legacy host-typed slots kept around for any caller still treating
 * these as host pointers. New code should use the _opd slots. */
static CellGcmFlipHandler    s_flip_handler    = NULL;
static CellGcmVBlankHandler  s_vblank_handler  = NULL;
static CellGcmUserHandler    s_user_handler    = NULL;
static CellGcmSecondVHandler s_second_v_handler = NULL;

/* Flip timing */
static u64 s_last_flip_time = 0;

/* VBlank counter (incremented on each flip as approximation) */
static u32 s_vblank_count = 0;

/* IO map reservation tracking */
static u32 s_io_map_reserved = 0;  /* bytes reserved for IO mapping */

/* Default FIFO mode */
static s32 s_default_fifo_mode = 0;

/* Graphics / queue handlers */
static CellGcmGraphicsHandler s_graphics_handler = NULL;
static CellGcmQueueHandler    s_queue_handler    = NULL;

/* Second V / VBlank frequency */
static u32 s_second_v_frequency = 0;
static u32 s_vblank_frequency   = 0;

/* User command */
#ifdef _WIN32
static volatile LONG s_user_command = 0;
#define GCM_USER_STORE(cmd) InterlockedExchange(&s_user_command, (LONG)(cmd))
/* Pair the pending marker with its cause so a later producer cannot
 * overwrite a cause already claimed by the callback pump. */
static volatile LONG64 s_user_pending = 0;
#define GCM_USER_PENDING_STORE(value) InterlockedExchange64(&s_user_pending, (LONG64)(value))
#define GCM_USER_PENDING_TAKE() ((u64)InterlockedExchange64(&s_user_pending, 0))
#else
#include <stdatomic.h>
static atomic_uint s_user_command = 0;
#define GCM_USER_STORE(cmd) atomic_store(&s_user_command, (cmd))
static _Atomic(u64) s_user_pending = 0;
#define GCM_USER_PENDING_STORE(value) atomic_store(&s_user_pending, (value))
#define GCM_USER_PENDING_TAKE() atomic_exchange(&s_user_pending, 0)
#endif

/* Tile configuration (up to 15 tiles, 8 commonly used) */
static CellGcmTileInfo s_tiles[CELL_GCM_MAX_TILE_COUNT];

/* Zcull configuration (8 zcull regions) */
static CellGcmZcullInfo s_zcull[CELL_GCM_MAX_ZCULL_COUNT];

/* Report data area (256 slots, each 16 bytes) */
static CellGcmReportData s_report_data[CELL_GCM_MAX_REPORT_COUNT];

/* Label area (256 labels, each u32). Labels live in GUEST memory so the
 * recompiled game can poll them via vm_read32; cellGcmGetLabelAddress returns a
 * guest address into this window (16-byte spaced as on hardware). A host array
 * pointer would be read as a guest offset and land out of bounds. */
#define GCM_LABEL_GUEST_BASE  (VM_HLE_INJECT_BASE + 0x0000u)
#define GCM_LABEL_STRIDE      0x10u
static u32 s_labels[CELL_GCM_MAX_LABEL_COUNT];

/* GCM control register (put/get/ref). This MUST live in guest memory: the title
 * takes the pointer from cellGcmGetControlRegister, writes `put` when it kicks
 * the FIFO, and spins reading `get`/`ref` to know the RSX has caught up. A host
 * pointer would be read through vm_base as a guest address and never update, so
 * every FIFO-space / cellGcmFinish wait would hang. Placed just past the 256
 * label slots (0x03000000..0x03001000). Fields are big-endian (vm_write32). */
#define GCM_CONTROL_GUEST_ADDR (VM_HLE_INJECT_BASE + 0x2000u)

/* Synthetic guest code EA for the FIFO command-buffer-full callback. The title's
 * inline gcmReserve calls context->callback(context, count) when `current` nears
 * `end`; we point the context's callback OPD at this EA and register it in the
 * PPU function table (ppu_sysprx.cpp: hle_gcm_callback) so the indirect call
 * routes back into cellGcm_fifo_recycle(). Lives in the injected control page,
 * never real guest code. MUST match GCM_FIFO_CALLBACK_SENTINEL_EA there. */
#define GCM_FIFO_CALLBACK_SENTINEL_EA (VM_HLE_INJECT_BASE + 0x2F00u)

/* EA the ticker's RSX drain has consumed up to. Exposed so the wrap callback can
 * wait for the RSX to catch up before recycling the ring (else the frame's
 * just-written commands are lost). Updated in cellGcm_rsx_process_fifo. */
volatile u32 g_gcm_fifo_drained_ea = 0;

/* The guest variable cellGcmInit's ctx_out pointed at -- the title's own
 * gCellGcmCurrentContext. A title that switches to a command buffer of its own
 * does it by repointing this, and until something reads it back the runtime has
 * no way to notice. GCM_CTXDBG=1 reports it. */
static u32 s_gcm_ctx_out_ea = 0;

/* Set by cellGcm_syscall_bringup: this run reaches RSX through the lv2 sys_rsx_*
 * syscalls (libs/video/sys_rsx.c) rather than through the HLE cellGcm* imports. */
static int s_gcm_syscall_mode = 0;

/* ---------------------------------------------------------------------------
 * Internal helpers
 * -----------------------------------------------------------------------*/

/* Populate the offset table entries for an IO mapping */
static void populate_offset_table(u32 ea, u32 io, u32 size)
{
    /*
     * The offset table uses 1MB pages (20-bit shift).
     * ioAddress[ea >> 20] = io >> 20   (EA -> IO offset)
     * eaAddress[io >> 20] = ea >> 20   (IO offset -> EA)
     */
    /* Round UP: a mapping is described by whole 1MB table entries, so a size
     * that is not a multiple of 1MB still needs its final partial page mapped.
     * Truncating dropped that page -- and dropped the mapping ENTIRELY for any
     * size below 1MB (pages == 0) -- after which cellGcmResolveOffset finds no
     * IO entry and falls back to VRAM, where the guest never wrote anything. */
    u32 pages = (size + 0xFFFFFu) >> 20;  /* number of 1MB pages, rounded up */
    u32 ea_page = ea >> 20;
    u32 io_page = io >> 20;

    for (u32 i = 0; i < pages && (ea_page + i) < 65536 && (io_page + i) < 65536; i++) {
        s_io_address_table[ea_page + i] = (u16)(io_page + i);
        s_ea_address_table[io_page + i] = (u16)(ea_page + i);
    }
}

/* Clear offset table entries for an IO mapping */
static void clear_offset_table(u32 ea, u32 io, u32 size)
{
    u32 pages = size >> 20;
    u32 ea_page = ea >> 20;
    u32 io_page = io >> 20;

    for (u32 i = 0; i < pages && (ea_page + i) < 65536 && (io_page + i) < 65536; i++) {
        s_io_address_table[ea_page + i] = 0xFFFF;
        s_ea_address_table[io_page + i] = 0xFFFF;
    }
}

/* Find an IO mapping by EA */
static IoMapping* find_mapping_by_ea(u32 ea)
{
    for (int i = 0; i < CELL_GCM_MAX_IO_MAPPINGS; i++) {
        if (s_io_mappings[i].active && s_io_mappings[i].ea == ea)
            return &s_io_mappings[i];
    }
    return NULL;
}

/* Find an IO mapping by IO offset */
static IoMapping* find_mapping_by_io(u32 io)
{
    for (int i = 0; i < CELL_GCM_MAX_IO_MAPPINGS; i++) {
        if (s_io_mappings[i].active && s_io_mappings[i].io == io)
            return &s_io_mappings[i];
    }
    return NULL;
}

/* Find a free IO mapping slot */
static IoMapping* find_free_mapping(void)
{
    for (int i = 0; i < CELL_GCM_MAX_IO_MAPPINGS; i++) {
        if (!s_io_mappings[i].active)
            return &s_io_mappings[i];
    }
    return NULL;
}

/* Valid tiled pitch sizes (power-of-two aligned, common RSX values) */
static const u32 s_valid_pitches[] = {
    0x0200, 0x0300, 0x0400, 0x0500, 0x0600, 0x0700, 0x0800,
    0x0A00, 0x0C00, 0x0D00, 0x0E00, 0x1000, 0x1400, 0x1800,
    0x1A00, 0x1C00, 0x2000, 0x2800, 0x3000, 0x3400, 0x3800,
    0x4000, 0x5000, 0x6000, 0x6800, 0x7000, 0x8000, 0xA000,
    0xC000, 0xD000, 0xE000, 0x10000
};
static const int s_valid_pitch_count = sizeof(s_valid_pitches) / sizeof(s_valid_pitches[0]);

/* ---------------------------------------------------------------------------
 * API implementations -- Initialization
 * -----------------------------------------------------------------------*/

/* NID: 0xB2E761D4 */
s32 cellGcmInit(u32 cmdSize, u32 ioSize, u32 ioAddress)
{
    printf("[cellGcmSys] Init(cmdSize=0x%X, ioSize=0x%X, ioAddr=0x%08X)\n",
           cmdSize, ioSize, ioAddress);

    if (s_gcm_initialized) {
        printf("[cellGcmSys] WARNING: already initialized\n");
        return CELL_GCM_ERROR_FAILURE;
    }

    memset(s_display_buffers, 0, sizeof(s_display_buffers));
    memset(s_display_buffer_set, 0, sizeof(s_display_buffer_set));
    memset(&s_config, 0, sizeof(s_config));
    memset(&s_control, 0, sizeof(s_control));
    memset(s_io_mappings, 0, sizeof(s_io_mappings));
    memset(s_tiles, 0, sizeof(s_tiles));
    memset(s_zcull, 0, sizeof(s_zcull));
    memset(s_report_data, 0, sizeof(s_report_data));
    memset(s_labels, 0, sizeof(s_labels));
    memset(s_io_address_table, 0xFF, sizeof(s_io_address_table));
    memset(s_ea_address_table, 0xFF, sizeof(s_ea_address_table));

    /*
     * Populate a plausible configuration.
     * In a real implementation these would reflect actual allocated memory.
     */
    s_config.localAddress    = 0xC0000000;  /* typical RSX local mem base */
    s_config.localSize       = 256 * 1024 * 1024;  /* 256 MB */
    s_config.ioAddress       = ioAddress;
    s_config.ioSize          = ioSize;
    s_config.memoryFrequency = 650000000;   /* 650 MHz */
    s_config.coreFrequency   = 500000000;   /* 500 MHz */

    s_local_mem_allocated = 0;
    s_io_mapping_count = 0;
    /* Unmapped = 0xFFFF. The tables are static (zero-initialized), so without
     * this every unmapped EA page silently aliased io page 0 (and vice versa),
     * producing plausible-but-wrong offsets instead of a translation failure. */
    memset(s_io_address_table, 0xFF, sizeof(s_io_address_table));
    memset(s_ea_address_table, 0xFF, sizeof(s_ea_address_table));
    s_current_display_buffer_id = 0;
    s_flip_handler = NULL;
    s_vblank_handler = NULL;
    s_user_handler = NULL;
    s_second_v_handler = NULL;
    s_last_flip_time = get_timestamp_ns();
    s_flip_status = CELL_GCM_FLIP_STATUS_DONE;
    s_flip_mode = CELL_GCM_DISPLAY_VSYNC;
    s_debug_level = CELL_GCM_DEBUG_LEVEL0;
    s_vblank_count = 0;
    s_io_map_reserved = 0;
    s_default_fifo_mode = 0;
    s_graphics_handler = NULL;
    s_queue_handler = NULL;
    s_second_v_frequency = 0;
    s_vblank_frequency = 0;
    GCM_USER_STORE(0);
    GCM_USER_PENDING_STORE(0);

    /* Set up the initial IO mapping for the command buffer region */
    if (ioAddress != 0 && ioSize > 0) {
        populate_offset_table(ioAddress, 0, ioSize);

        s_io_mappings[0].ea     = ioAddress;
        s_io_mappings[0].io     = 0;
        s_io_mappings[0].size   = ioSize;
        s_io_mappings[0].active = 1;
        s_io_mapping_count = 1;
    }

    /* Zero the guest-visible control register (put/get/ref). */
    vm_write32(GCM_CONTROL_GUEST_ADDR + 0, 0);
    vm_write32(GCM_CONTROL_GUEST_ADDR + 4, 0);
    vm_write32(GCM_CONTROL_GUEST_ADDR + 8, 0);

    /* Watch SPU DMA for pushbuffers. A title that builds its command stream on
     * an SPU never tells libgcm where that stream is, so the write is the only
     * evidence of it -- see gcm_note_spu_put. Costs one NULL check per SPU DMA
     * for titles that do not. */
    { extern void (*g_spu_put_hook)(u32 ea, u32 size);
      void gcm_note_spu_put(u32 ea, u32 size);       /* defined with the walker */
      void gcm_forget_spu_blocks(void);
      gcm_forget_spu_blocks();
      g_spu_put_hook = gcm_note_spu_put; }
    /* Guest poll loops sleep in sys_timer_usleep: let them wake the FIFO
     * walker when what it is idling on has changed (cellGcm_fifo_poke). */
    { extern void (*g_lv2_usleep_hook)(void);
      void cellGcm_fifo_poke(void);
      g_lv2_usleep_hook = cellGcm_fifo_poke; }

    s_gcm_initialized = 1;
    return CELL_OK;
}

/* Reusable _cellGcmInitBody core (NID 0x15BAE46B). See cellGcmSys.h for why the
 * guest vm is injected as callbacks. The CellGcmContextData layout here is the
 * one proven in the shipping Simpsons port (begin@0/end@4/current@8/callback@C);
 * getting it wrong makes the game read `current` as the callback OPD and stall
 * in cellGcmFlush. The command buffer is the start of the game's IO region. */
u32 cellGcmSetupContext(u32 ctx_out_addr, u32 cmdSize, u32 ioSize, u32 ioAddress,
                        CellGcmGuestAlloc galloc, CellGcmGuestWrite32 gwrite32)
{
    if (cmdSize < 0x10000)
        cmdSize = 0x10000;

    /* PSL1GHT's gcmInitBody passes ioAddress = 0, expecting gcm to allocate the
     * IO region itself (the official SDK has the app allocate and pass it).
     * Taking the 0 literally put the FIFO command buffer at guest address 0 --
     * the guest then wrote its command stream over low memory and every offset
     * resolution failed. Allocate a guest region of ioSize instead. */
    if (ioAddress == 0 && galloc)
        ioAddress = galloc(ioSize ? ioSize : 0x100000, 0x100000);

    cellGcmInit(cmdSize, ioSize, ioAddress);

    u32 cmdbuf = ioAddress;                 /* FIFO lives at the IO region start */
    u32 cdata  = galloc ? galloc(16, 16) : 0;
    if (cdata && gwrite32) {
        gwrite32(cdata + 0x0, cmdbuf);              /* begin   */
        gwrite32(cdata + 0x4, cmdbuf + cmdSize);    /* end     */
        gwrite32(cdata + 0x8, cmdbuf);              /* current */
        /* Command-buffer-full callback: a guest OPD {func, toc} routed to
         * hle_gcm_callback -> cellGcm_fifo_recycle. Without a real callback the
         * ring never recycles and the FIFO wedges once `current` reaches `end`. */
        u32 opd = galloc ? galloc(8, 8) : 0;
        if (opd) {
            gwrite32(opd + 0x0, GCM_FIFO_CALLBACK_SENTINEL_EA);  /* func EA */
            gwrite32(opd + 0x4, 0);                              /* toc (unused) */
            gwrite32(cdata + 0xC, opd);                          /* callback OPD */
        } else {
            gwrite32(cdata + 0xC, 0);
        }
        if (ctx_out_addr)
            gwrite32(ctx_out_addr, cdata);          /* *context = &ctxdata */
        s_gcm_ctx_out_ea = ctx_out_addr;   /* the title's gCellGcmCurrentContext */
        s_gcm_context_ea = cdata;                   /* RSX drains commands from here */
    }
    return cdata;
}

s32 cellGcmGetConfiguration(CellGcmConfig* config)
{
    /* `config` is a GUEST address; write the 6 u32 fields big-endian via
     * vm_write32 (a raw *config = s_config faults / is host-endian). The game
     * reads localAddress/localSize from here to lay out VRAM framebuffers. */
    uint32_t cfg = (uint32_t)(uintptr_t)config;
    if (!cfg)
        return CELL_GCM_ERROR_INVALID_VALUE;

    vm_write32(cfg +  0, s_config.localAddress);
    vm_write32(cfg +  4, s_config.ioAddress);
    vm_write32(cfg +  8, s_config.localSize);
    vm_write32(cfg + 12, s_config.ioSize);
    vm_write32(cfg + 16, s_config.memoryFrequency);
    vm_write32(cfg + 20, s_config.coreFrequency);
    return CELL_OK;
}

/* ---------------------------------------------------------------------------
 * Command buffer control
 * -----------------------------------------------------------------------*/

/* NID: 0x8572A8E0 */
CellGcmControl* cellGcmGetControlRegister(void)
{
    /* Return the GUEST address of the control register (not &s_control, a host
     * pointer). The recompiled title reads/writes it through vm_base, so it must
     * be a guest EA for put/get/ref to actually flow. */
    return (CellGcmControl*)(uintptr_t)GCM_CONTROL_GUEST_ADDR;
}

/* ---------------------------------------------------------------------------
 * Display / flip
 * -----------------------------------------------------------------------*/

/* NID: 0xDB23E867 */
u32 cellGcmGetCurrentField(void)
{
    /* Returns 0 or 1 for interlaced; always 0 for progressive. */
    return 0;
}

/* NID: 0xA53D12AE */
void cellGcmSetFlipMode(u32 mode)
{
    printf("[cellGcmSys] SetFlipMode(mode=%u)\n", mode);
    s_flip_mode = mode;
}

/* NID: 0xC44D8F34 */
void cellGcmSetWaitFlip(void)
{
    /* Block until the pending flip completes (the present thread marks it done
     * via cellGcmTickFlip, ~once per display refresh). This throttles the title
     * to vsync; without it the guest loops unthrottled and many frames batch
     * into a single host present -> the console text stacks/duplicates. */
#ifdef _WIN32
    __declspec(dllimport) void __stdcall Sleep(unsigned long);
#endif  /* elsewhere: runtime/platform/win32_compat.h */
    for (int i = 0; i < 64 && s_flip_status == CELL_GCM_FLIP_STATUS_WAITING; i++)
        Sleep(1);
    s_flip_status = CELL_GCM_FLIP_STATUS_DONE;
}

/* NID: 0xDF6476BD. The same wait without libgcm's command-buffer space check;
 * this HLE writes no command, so it is the same call. GH3 makes it ~36 times
 * a boot and got a faked CELL_OK (no wait at all) before this was registered. */
void cellGcmSetWaitFlipUnsafe(void) { cellGcmSetWaitFlip(); }

/* NID: 0x51C9D62B */
void cellGcmResetFlipStatus(void)
{
    { static int n = 0;
      if (getenv("FLIP_DBG") && n++ < 12)
          fprintf(stderr, "[FLIP] ResetFlipStatus%c", 10); }
    s_flip_status = CELL_GCM_FLIP_STATUS_WAITING;
}

/* NID: 0xE315A0B2 */
u32 cellGcmGetFlipStatus(void)
{
    /* Avoid host-calling the guest OPDs directly (they're not valid host
     * function pointers). Use cellGcmTickVBlank() / TickFlip() instead,
     * which dispatch via g_ps3_guest_caller — see below. */
    /* Report the CURRENT status; cellGcmTickFlip (the ticker's 60Hz vblank
     * beat) completes pending flips. The old self-completing version made
     * every wait-for-flip loop exit on its first poll, so titles ran
     * completely unpaced (wave: 95 fps with a fixed-dt simulation). */
    { static int n = 0;
      if (getenv("FLIP_DBG") && n++ < 24)
          fprintf(stderr, "[FLIP] GetFlipStatus -> %u (0=DONE 1=WAITING)%c",
                  s_flip_status, 10); }
    return s_flip_status;
}

/* Host-side ticks. The game's host driver (e.g. flow main.cpp) calls
 * these periodically so registered guest handlers fire — that's what
 * drives the title-screen state machine for many games. */
#include "ps3emu/guest_call.h"

/* ---------------------------------------------------------------------------
 * Serialized vblank/flip/user handler delivery.
 *
 * Tick producers publish pending work. The runner pumps it at HLE boundaries
 * or on a dedicated callback thread. The pump serializes guest handlers with
 * one another; it does not stop unrelated guest execution on other threads.
 * -----------------------------------------------------------------------*/
#ifdef _WIN32
#include <windows.h>
static volatile LONG s_gcm_pending = 0;    /* bit0 = vblank, bit1 = flip */
#define GCM_PENDING_SET(bits)  InterlockedOr(&s_gcm_pending, (bits))
#define GCM_PENDING_TAKE()     InterlockedExchange(&s_gcm_pending, 0)
static volatile LONG s_gcm_pumping = 0;
#define GCM_PUMP_TRY_ENTER() (InterlockedCompareExchange(&s_gcm_pumping, 1, 0) == 0)
#define GCM_PUMP_LEAVE()     InterlockedExchange(&s_gcm_pumping, 0)
#else
#include <stdatomic.h>
static atomic_int s_gcm_pending = 0;
#define GCM_PENDING_SET(bits)  atomic_fetch_or(&s_gcm_pending, (bits))
#define GCM_PENDING_TAKE()     atomic_exchange(&s_gcm_pending, 0)
static atomic_flag s_gcm_pumping = ATOMIC_FLAG_INIT;
#define GCM_PUMP_TRY_ENTER() (!atomic_flag_test_and_set_explicit(&s_gcm_pumping, memory_order_acquire))
#define GCM_PUMP_LEAVE()     atomic_flag_clear_explicit(&s_gcm_pumping, memory_order_release)
#endif

/* Called by the vblank ticker thread. NO guest code -- advance the vblank count
 * and mark a vblank+flip tick pending for the main thread to deliver. */
static u32 s_fifo_getoff;   /* tentative: defined below */

void cellGcm_request_tick(void)
{
    s_vblank_count++;
    /* GCM_FLIP_NEEDS_FIFO=1: only mark a flip pending once the walker has
     * actually consumed up to `put`.
     *
     * A title's fifo-finish can use flip status as a fast path -- Twisted
     * Metal's reads it first and, if the flip is done, skips waiting for `get`
     * entirely. Completing a flip on the 60 Hz beat regardless of FIFO
     * progress therefore tells it the RSX has caught up when it has not, and
     * it recycles a FIFO block the walker is still inside, overwriting the
     * JUMP out of it. Off by default: a title whose FIFO never drains would
     * stop flipping entirely. */
    { static int need = -1;
      if (need < 0) { const char* e = getenv("GCM_FLIP_NEEDS_FIFO"); need = e ? atoi(e) : 0; }
      if (need) {
          u32 put = vm_read32(GCM_CONTROL_GUEST_ADDR + 0);
          GCM_PENDING_SET(s_fifo_getoff == put ? 3 : 1);
          return;
      } }
    GCM_PENDING_SET(3);
}

/* Deliver pending handlers on the calling host thread. Serialize the entire
 * claim-and-deliver sequence across threads: an HLE boundary and a host ticker
 * may both pump, and newer causes must not overtake already claimed callbacks.
 * A nonblocking guard also prevents nested callbacks from reentering. Leave
 * pending notifications untouched when another pump is active. */
void ppu_gcm_pump(void)
{
    /* Fast relaxed peek: avoid atomic RMW contention when no callbacks are pending. */
    if (!s_gcm_pending && !s_user_pending) return;
    if (!GCM_PUMP_TRY_ENTER()) return;
    long p = (long)GCM_PENDING_TAKE();
    u64 user = GCM_USER_PENDING_TAKE();
    /* GCM_PUMP_DBG=1: how often each guest handler is actually delivered. */
    { static int d = -1; static unsigned nv, nf, calls;
      if (d < 0) d = getenv("GCM_PUMP_DBG") ? 1 : 0;
      if (d) { calls++; if (p & 1) nv++; if (p & 2) nf++;
               if ((calls % 20000) == 0)
                   fprintf(stderr, "[gcm-pump] calls=%u vblank=%u flip=%u vcount=%u%c",
                           calls, nv, nf, s_vblank_count, 10); } }
    if ((p & 1) && s_vblank_handler_opd && g_ps3_guest_caller) {
        ydkj_restore_handler_opd(s_vblank_handler_opd, s_vblank_handler_code);
        g_ps3_guest_caller(s_vblank_handler_opd, (uint64_t)s_vblank_count,
                           0, 0, 0, 0, 0, 0, 0);
    }
    if (p & 2) {
        s_flip_status = CELL_GCM_FLIP_STATUS_DONE;
        if (s_flip_handler_opd && g_ps3_guest_caller) {
            ydkj_restore_handler_opd(s_flip_handler_opd, s_flip_handler_code);
            g_ps3_guest_caller(s_flip_handler_opd, 1, 0, 0, 0, 0, 0, 0, 0);
        }
    }
    if (user) {
        u32 cmd = (u32)user;
        if (s_user_handler_opd && g_ps3_guest_caller)
            g_ps3_guest_caller(s_user_handler_opd, (uint64_t)cmd, 0, 0, 0, 0, 0, 0, 0);
    }
    GCM_PUMP_LEAVE();
}

/* Back-compat: the old direct entry points now just mark a tick pending (so any
 * caller other than the ticker still works) -- delivery stays on the main thread. */
void cellGcmTickVBlank(void) { s_vblank_count++; GCM_PENDING_SET(1); }
/* Only deliver a flip completion when a flip is actually outstanding.
 *
 * Ticking unconditionally at 60 Hz fires the guest's flip handler even when
 * the guest never asked for a flip. A title whose handler touches the flip
 * status then livelocks: Tokyo Jungle's main loop is
 *
 *     do { usleep(100); } while (cellGcmGetFlipStatus() != DONE);
 *     cellGcmResetFlipStatus();
 *
 * and its handler runs code that puts the status back to WAITING, so the
 * poll never saw DONE and the game never rendered another frame. On hardware
 * the callback IS the flip interrupt -- no flip, no callback. */
void cellGcmTickFlip(void)
{
    if (s_flip_status == CELL_GCM_FLIP_STATUS_WAITING)
        GCM_PENDING_SET(2);
}

/* Drain the game's GCM FIFO into the RSX backend. Called from the present thread
 * (boot_main vblank_ticker). Not yet active: s_control.put stays 0 because
 * cellGcmGetControlRegister returns a HOST pointer, so the title's put writes
 * don't reach this struct (the control register must live in guest memory for
 * the recompiled code to update it via vm_write). Once that's fixed (+ the title
 * runs past its early self-exit to actually draw), parse get..put here with
 * rsx_process_command_buffer so the game's clears/draws render. */
/* Translate an RSX IO offset to a guest EA via the offset table (1MB pages,
 * populated by cellGcmInit / cellGcmMapMainMemory / MapEaIoAddress). */
static u32 gcm_io2ea(u32 io)
{
    u32 page = io >> 20;
    if (page >= 65536) return 0;
    u16 ea_page = s_ea_address_table[page];
    if (ea_page == 0xFFFF) return 0;
    return ((u32)ea_page << 20) | (io & 0xFFFFFu);
}

/* RSX get pointer (IO offset) + one-deep CALL return slot. The FIFO-wrap
 * recycle path teleports these when it resets a ring without a JUMP command. */
unsigned long long ps3_ms_now(void)
{
    /* GetTickCount64 off Windows comes from win32_compat.h (CLOCK_MONOTONIC):
     * returning 0 there made every timeout built on this clock infinite. */
    return (unsigned long long)GetTickCount64();
}

static u32 s_sema_offset = 0;   /* NV406E semaphore offset (label window) */
void rsx_vemit_sync(void);       /* rsx_vertex_fetch.c: a sync point for the converted-vertex cache */
/* The FIFO offset of the SEMAPHORE_ACQUIRE packet the walker is waiting at
 * (0xFFFFFFFF: none) and when that wait began. Every path that moves `get`
 * elsewhere forgets it, so a later acquire at the same offset starts fresh. */
static u32 s_acq_pos = 0xFFFFFFFFu;
static unsigned long long s_acq_t0;
/* The self-jump ("park") the walker is standing on (0xFFFFFFFF: none) and when
 * it stepped onto it. Same contract as s_acq_pos: the grace measures how long
 * the walker has stood on ONE park, so the moment `get` is anywhere else the
 * park is over, and the next park -- even at the same offset, which a title
 * that re-arms one side buffer every frame hits every frame -- starts fresh.
 * Keyed by offset alone, the timer ran from the FIRST park at that offset:
 * inFamous 2 re-parks at IO 0x14BC0 frame after frame, and 3 s after the first
 * one the next (fresh) park was resynced at once, dropping label 0x850. */
static u32 s_park_off = 0xFFFFFFFFu;
static unsigned long long s_park_t0;
/* What the walker's last pass stopped on, i.e. what has to change before the
 * next pass can get any further (see cellGcm_fifo_kick_wait):
 *   GCM_WAKE_NE    the word at s_wake.ea moving off s_wake.val: `put` once
 *                  the walker has caught up, or the self-jump of a park
 *   GCM_WAKE_EQ    the word at s_wake.ea becoming s_wake.val: the label a
 *                  SEMAPHORE_ACQUIRE waits for
 *   GCM_WAKE_NOW   nothing: a flip stopped the pass with commands behind it
 *   GCM_WAKE_NONE  unknown, or the walker is running (plain timed wait)
 * Written by the walker only -- NONE as a pass starts, the rest as it ends,
 * kind last and a new generation each time -- except `kicked`, which a poke
 * sets to the generation it kicked. Read by the idle wait on the same thread
 * and by guest-side pokes (cellGcm_fifo_poke) on every SPU DMA PUT and every
 * sys_timer_usleep, hence a cache line of its own: next to the walker's hot
 * globals every one of those reads would miss, and pull the line away from
 * the walker. A torn read costs one spurious kick or one late (next poke /
 * next slice) wake, never a lost one: the idle wait re-checks the condition
 * itself. */
enum { GCM_WAKE_NONE = 0, GCM_WAKE_EQ, GCM_WAKE_NE, GCM_WAKE_NOW };
typedef struct {
    volatile int  kind;
    volatile u32  ea, val;
    volatile LONG gen, kicked;
    char          pad[128 - 5 * 4];
} gcm_wake_t;
static _Alignas(128) gcm_wake_t s_wake;
/* Set by cellGcm_fifo_kick_wait when the watch ended its wait early (the
 * watched word changed, a poke, a flip with a backlog), for the drains of that
 * frame-clock iteration: their fence publication is paced (see the end of the
 * walker). Frame clock thread only. */
static int s_pass_early;
/* Backlog past which the drain stops honouring one-flip-per-tick and
 * catches up instead. Sized well above a frame's command list so a
 * title that keeps up never sees this path. */
#define GCM_FIFO_CATCHUP_BYTES 0x10000u
/* How close `current` must get to `end` before the runtime will recycle a ring
 * on the title's behalf. One gcmReserve is 8 bytes; a page of slack keeps a
 * title that is merely near the end from being touched. */
#define GCM_RECYCLE_SLACK 0x1000u
/* How far past the ring's start the walker must have read before the runtime
 * will recycle on the title's behalf. The guest resumes writing at `begin`, so
 * this is the amount of already-consumed head room it gets. */
#define GCM_RECYCLE_MARGIN 0x20000u
static u32 gcm_ea2io(u32 ea);   /* defined with the wrap callback below */
static u32 s_fifo_getoff  = 0;
static u32 s_last_ring_off = 0;   /* last offset the walker actually consumed */
static u32 s_fifo_calloff = 0;

/* ---------------------------------------------------------------------------
 * 2D transfer engines (FIFO subchannels != 0).
 *
 * libgcm binds: sub 1/6 = NV0039 (m2mf buffer copy), sub 2 = NV3062 (context
 * surface 2D), sub 3 = NV309E (swizzled surface), sub 4 = NV308A (image from
 * CPU / inline transfer), sub 5 = NV3089 (scaled image).
 *
 * cellGcmSetFragmentProgramParameter patches a fragment program's inline
 * constants by emitting NV3062 (destination surface) + NV308A (COLOR data
 * words) through the FIFO -- it does NOT CPU-write the ucode copy. Without
 * this engine the patched constants stay zero in local memory (demosaic: all
 * its texture-size constants -> UVs scaled by 0 -> uniform output).
 * -----------------------------------------------------------------------*/
extern u32 cellGcmResolveLocated(int local, u32 offset);

static struct {
    u32 dst_dma;      /* NV3062 0x0188 SET_CONTEXT_DMA_IMAGE_DESTIN */
    u32 color_fmt;    /* NV3062 0x0300 SET_COLOR_FORMAT             */
    u32 pitch;        /* NV3062 0x0304 SET_PITCH (dst in bits 16-31) */
    u32 dst_offset;   /* NV3062 0x030C SET_OFFSET_DESTIN            */
    u32 point;        /* NV308A 0x0304 SET_POINT ((y<<16)|x)        */
    u32 size_out;     /* NV308A 0x0308 SET_SIZE_OUT                 */
} s_gcm2d;

static struct {
    u32 src_dma, dst_surf, fmt, op, clip_pt, clip_sz, out_pt, out_sz;
    u32 ds_dx, dt_dy, in_sz, in_fmt, in_off, in_uv;
} s_nv3089;

/* NV309E "swizzled surface" -- the destination object for a scaled-image blit
 * whose target is a swizzled (Morton-ordered) texture rather than a linear
 * surface. Rubber Ducky binds it to the same subchannel this file previously
 * assumed was always NV308A (image-from-CPU), so its SET_OFFSET was being read
 * as an NV308A "point" and the blit destination was never picked up at all.
 * The two are told apart by method 0x0300: NV308A has no such method. */
static struct {
    u32 fmt;        /* 0x0300: (log2h << 24) | (log2w << 16) | format */
    u32 offset;     /* 0x0304: destination offset                     */
    int active;
    int subch;      /* which subchannel NV309E is bound to. Per-subchannel:
                     * this title has NV309E on 4 and NV308A on 5, and a global
                     * flag made 5's NV308A POINT (also 0x0304) be swallowed as
                     * an NV309E offset, breaking every inline transfer. */
} s_nv309e;

/* Execute one NV3089 blit into the currently-bound NV3062 destination surface.
 * Point-sampled: ds/dx and dt/dy are 20.12 fixed point and are 0x100000 (1.0)
 * for the straight uploads this exists for; a scaled blit still lands, just
 * without filtering. */
/* Morton/Z-order offset for an NV309E swizzled surface: interleave the low
 * min(l2w,l2h) bits of x and y, then append the remaining bits of the larger
 * dimension above them. */
static u32 nv309e_swz(u32 x, u32 y, u32 l2w, u32 l2h)
{
    u32 n = l2w < l2h ? l2w : l2h, off = 0;
    for (u32 i = 0; i < n; i++)
        off |= (((x >> i) & 1u) << (2 * i)) | (((y >> i) & 1u) << (2 * i + 1));
    if (l2w > l2h)      off |= (x >> n) << (2 * n);
    else if (l2h > l2w) off |= (y >> n) << (2 * n);
    return off;
}

/* Set by a renderer whose surfaces live only on the GPU (the D3D12 backend):
 * copies a rendered surface containing raw offset `off` back into guest
 * memory so a guest-side read of it sees the pixels. */
int (*g_gcm_rt_readback)(u32 off, u32 pitch, int local) = 0;
/* A 1:1 copy of a whole surface the backend consumes on the GPU (a title's GPU
 * job input, GL1): 1 = done there, no readback and no guest copy. */
int (*g_gcm_rt_capture)(u32 off, u32 pitch, u32 dst_ea, u32 w, u32 h) = 0;
/* Set by a renderer that wants to know which guest bytes the RSX copies below
 * write (the D3D12 backend's texture packs: such bytes are not the disc's). */
void (*g_gcm_rsx_write_note)(u32 ea, u32 len) = 0;

/* Pixels [xa, xb) of blit row y the per-word way: each one a guest store with
 * everything vm_write* does (lock-line coherence, the write-watch hook, PPU
 * reservation breaking), the 32-bit address arithmetic exactly as it was. */
static void nv3089_row_px(u32 src, u32 dst, u32 in_pitch, u32 dst_pitch, u32 bpp,
                          u32 u0, u32 sy, u32 dy, u32 out_x, u32 xa, u32 xb)
{
    for (u32 x = xa; x < xb; x++) {
        u32 dx = out_x + x;
        u64 su = ((u64)u0 << 8) + (u64)x * s_nv3089.ds_dx;
        u32 sx = (u32)(su >> 20);
        u32 s = src + sy * in_pitch + sx * bpp;
        u32 d = dst + dy * dst_pitch + dx * bpp;
        if (bpp == 4)      vm_write32(d, vm_read32(s));
        else if (bpp == 2) vm_write16(d, vm_read16(s));
        else               vm_write8(d, vm_read8(s));
    }
}

/* The linear NV3089 copy, clipped to [cx0,cx1) x [cy0,cy1) in destination
 * coordinates; returns the number of pixels copied.
 *
 * It used to be a vm_read32/vm_write32 per pixel: a lock-line test (a call
 * into spu_coherency.c) and two byte swaps that cancel, per word. inFamous 2
 * copies two 1280x720 surfaces (depth and a G-buffer plane) to main memory
 * this way every frame -- 1.8M words, ~5% of the render thread. Now a row is
 * moved as one block: contiguous in both memories when ds/dx is 1.0 (the
 * case that matters), gathered into a small buffer a chunk at a time when it
 * is not. The block goes through vm_memcpy_to, the block form of the same
 * guest store: the reservation test once per 128-byte line, and a block
 * touching a reserved line is written under the lock-line lock with each
 * reserved line notified. Pixel values, pixel order across rows and chunks,
 * and the bytes written are what the per-pixel loop produced.
 *
 * What a block cannot reproduce takes the per-pixel path: a block whose
 * source and destination ranges overlap (the forward pixel copy can read
 * pixels it has itself just written), one whose 32-bit address arithmetic
 * wraps, a destination not aligned to the pixel size (a store tests only the
 * line of its first byte, so a pixel straddling into a reserved line never
 * notified it; aligned, no pixel straddles a 128-byte line and the block's
 * lines are exactly the stores' lines), and -- for the whole blit -- the
 * per-word debug hooks (PPU_RESV_STORE, PPU_WWATCH), which must see every
 * word. */
static u32 nv3089_copy_linear(u32 src, u32 dst, u32 in_pitch, u32 dst_pitch, u32 bpp,
                              u32 u0, u32 v0, u32 out_x, u32 out_y, u32 out_w, u32 out_h,
                              u32 cx0, u32 cy0, u32 cx1, u32 cy1)
{
    /* the clip as blit coordinates: x in [x_lo,x_hi) <=> out_x + x in [cx0,cx1) */
    const u32 x_lo = cx0 > out_x ? cx0 - out_x : 0u;
    const u32 x_hi = cx1 <= out_x ? 0u : (cx1 - out_x < out_w ? cx1 - out_x : out_w);
    const u32 y_lo = cy0 > out_y ? cy0 - out_y : 0u;
    const u32 y_hi = cy1 <= out_y ? 0u : (cy1 - out_y < out_h ? cy1 - out_y : out_h);
    if (x_lo >= x_hi || y_lo >= y_hi) return 0;
    const u32 ds_dx = s_nv3089.ds_dx;
    const int per_word = g_resv_store_active > 0 || g_ww_lo < g_ww_hi;
    const u32 chunk = 4096u / bpp;                /* gather buffer, in pixels */
    u8 buf[4096];
    for (u32 y = y_lo; y < y_hi; y++) {
        const u32 dy = out_y + y;
        const u64 sv = ((u64)v0 << 8) + (u64)y * s_nv3089.dt_dy;     /* 20.12 */
        const u32 sy = (u32)(sv >> 20);
        if (per_word) {
            nv3089_row_px(src, dst, in_pitch, dst_pitch, bpp, u0, sy, dy, out_x, x_lo, x_hi);
            continue;
        }
        /* unit ds/dx: the whole row is one block; scaled: chunks of `chunk` */
        const u32 step = ds_dx == 0x100000u ? x_hi - x_lo : chunk;
        for (u32 xa = x_lo; xa < x_hi; ) {
            const u32 xb = x_hi - xa > step ? xa + step : x_hi;
            const u32 n = (xb - xa) * bpp;
            const u32 d0 = dst + dy * dst_pitch + (out_x + xa) * bpp;
            const u32 sxa = (u32)((((u64)u0 << 8) + (u64)xa * ds_dx) >> 20);
            const u32 sxb = (u32)((((u64)u0 << 8) + (u64)(xb - 1) * ds_dx) >> 20);
            const u32 s0 = src + sy * in_pitch + sxa * bpp;
            /* The source span these pixels read, [s0, s0 + slen): sx only
             * grows with x, and with no 32-bit wrap pixel x reads at
             * s0 + (sx - sxa) * bpp. */
            const u64 slen = (u64)(sxb - sxa) * bpp + bpp;
            if ((d0 & (bpp - 1u)) || (u64)d0 + n > 0x100000000ull || (u64)s0 + slen > 0x100000000ull ||
                ((u64)s0 < (u64)d0 + n && (u64)d0 < (u64)s0 + slen)) {
                nv3089_row_px(src, dst, in_pitch, dst_pitch, bpp, u0, sy, dy, out_x, xa, xb);
            } else if (ds_dx == 0x100000u) {
                vm_memcpy_to(d0, vm_base + s0, n);
            } else {
                const u8* srow = vm_base + s0;          /* pixel x at srow + (sx - sxa) * bpp */
                u64 su = ((u64)u0 << 8) + (u64)xa * ds_dx;
                for (u32 k = 0; k < xb - xa; k++, su += ds_dx) {
                    const u8* sp = srow + ((u32)(su >> 20) - sxa) * bpp;
                    if (bpp == 4)      memcpy(buf + k * 4u, sp, 4);
                    else if (bpp == 2) memcpy(buf + k * 2u, sp, 2);
                    else               buf[k] = *sp;
                }
                vm_memcpy_to(d0, buf, n);
            }
            xa = xb;
        }
    }
    return (x_hi - x_lo) * (y_hi - y_lo);
}

static void nv3089_blit(void)
{
    u32 out_w = s_nv3089.out_sz & 0xFFFF, out_h = s_nv3089.out_sz >> 16;
    u32 out_x = s_nv3089.out_pt & 0xFFFF, out_y = s_nv3089.out_pt >> 16;
    u32 in_pitch = s_nv3089.in_fmt & 0xFFFF;
    u32 dst_pitch = s_gcm2d.pitch >> 16;
    if (!out_w || !out_h || !in_pitch || !dst_pitch) return;
    /* PF6 REPORT_GPU: reports a consumer's planned texels left owed reach
     * guest memory before the copy reads or writes it, as before the plans */
    rsx_report_engine2d("2D engine");
    /* NV3089_GATE=<file>: log every blit's geometry while <file> exists, so a
     * capture covers the scene of interest instead of the first N since boot. */
    { static const char* gate = (const char*)-1; static unsigned poll; static int open_gate;
      if (gate == (const char*)-1) gate = getenv("NV3089_GATE");
      if (gate) {
          if ((poll++ & 63u) == 0) { FILE* g = fopen(gate, "rb"); open_gate = g != NULL; if (g) fclose(g); }
          if (open_gate) {
              int _sl = (s_nv3089.src_dma != 0xFEED0001u), _dl = (s_gcm2d.dst_dma != 0xFEED0001u);
              printf("[NV3089G] fmt=0x%X out=%ux%u at %u,%u in=%ux%u uv=0x%08X ds=0x%X dt=0x%X src=0x%08X/%u dst=0x%08X/%u swz=%d%c",
                     s_nv3089.fmt & 0xFF, out_w, out_h, out_x, out_y,
                     s_nv3089.in_sz & 0xFFFF, s_nv3089.in_sz >> 16, s_nv3089.in_uv,
                     s_nv3089.ds_dx, s_nv3089.dt_dy,
                     cellGcmResolveLocated(_sl, s_nv3089.in_off), in_pitch,
                     cellGcmResolveLocated(_dl, s_gcm2d.dst_offset), dst_pitch,
                     s_nv309e.active, 10);
          }
      } }
    /* The guest-memory copies below read the source from guest memory; a
     * surface the D3D12 backend rendered must be read back first (inFamous 2
     * copies each menu frame to main memory this way for SPU MLAA). */
    if (g_gcm_rt_capture && !rsx_live_draw_enabled() && s_nv3089.src_dma != 0xFEED0001u &&
        s_nv3089.ds_dx == 0x100000u && s_nv3089.dt_dy == 0x100000u && !s_nv309e.active &&
        (s_nv3089.fmt & 0xFF) != 7 && (s_nv3089.fmt & 0xFF) != 8) {
        const int dl = (s_gcm2d.dst_dma != 0xFEED0001u);
        const u32 cu0 = (s_nv3089.in_uv & 0xFFFF) >> 4, cv0 = (s_nv3089.in_uv >> 16) >> 4;
        if (g_gcm_rt_capture(s_nv3089.in_off + cv0 * in_pitch + cu0 * 4u, in_pitch,
                             cellGcmResolveLocated(dl, s_gcm2d.dst_offset + out_y * dst_pitch + out_x * 4u),
                             out_w, out_h)) {
            rsx_report_note_blit("2D copy out of local memory (on the GPU)");   /* RB_SEQ diagnostic */
            return;
        }
    }
    if (g_gcm_rt_readback && !rsx_live_draw_enabled() &&
        s_nv3089.src_dma != 0xFEED0001u /* surfaces are local */) {
        const u32 f0 = s_nv3089.fmt & 0xFF;
        const u32 sb = (f0 == 7) ? 2u : (f0 == 8) ? 1u : 4u;
        const u32 u0 = (s_nv3089.in_uv & 0xFFFF) >> 4, v0 = (s_nv3089.in_uv >> 16) >> 4;
        g_gcm_rt_readback(s_nv3089.in_off + v0 * in_pitch + u0 * sb, in_pitch, 1);
        rsx_report_note_blit("2D copy out of local memory");   /* RB_SEQ diagnostic */
    }
    /* A copy out of a surface the live renderer drew exists only on the GPU;
     * mirror 1:1 blits there too (the guest-memory copy below still runs). */
    if (s_nv3089.ds_dx == 0x100000u && s_nv3089.dt_dy == 0x100000u &&
        rsx_live_draw_enabled()) {
        const u32 u0 = (s_nv3089.in_uv & 0xFFFF) >> 4, v0 = (s_nv3089.in_uv >> 16) >> 4;
        const int sl = (s_nv3089.src_dma != 0xFEED0001u);
        const int dl = (s_gcm2d.dst_dma  != 0xFEED0001u);
        rsx_live_draw_blit(sl ? 0u : 1u, s_nv3089.in_off + v0 * in_pitch + u0 * 4u, in_pitch,
                           dl ? 0u : 1u, s_gcm2d.dst_offset + (s_nv3089.out_pt >> 16) * dst_pitch
                                         + (s_nv3089.out_pt & 0xFFFF) * 4u, dst_pitch,
                           out_w, out_h);
    } else if (rsx_live_draw_enabled()) {
        /* Scaled: a resolve. Copy it on the GPU into the display buffer; fall
         * back to presenting the source when that cannot be done. */
        const u32 sl = s_nv3089.src_dma != 0xFEED0001u ? 0u : 1u;
        const u32 dl = s_gcm2d.dst_dma  != 0xFEED0001u ? 0u : 1u;
        const u32 u0 = (s_nv3089.in_uv & 0xFFFF) >> 4, v0 = (s_nv3089.in_uv >> 16) >> 4;
        const int rok = rsx_live_draw_resolve_blit(sl, s_nv3089.in_off + v0 * in_pitch + u0 * 4u, in_pitch,
                                        s_nv3089.ds_dx, s_nv3089.dt_dy, dl, s_gcm2d.dst_offset,
                                        dst_pitch, out_x, out_y, out_w, out_h);
        if (!rok && s_nv3089.in_uv <= 0x00100010u && !s_nv3089.out_pt)
            rsx_live_draw_note_resolve(sl, s_nv3089.in_off, dl, s_gcm2d.dst_offset);
    }
    /* Only the 32-bit colour formats are handled; anything else would need a
     * per-format converter and is better skipped loudly than written wrong. */
    u32 f = s_nv3089.fmt & 0xFF;
    /* NOTE: format 0x3 appears here as a downsample chain (1024x512 -> 1024x256
     * -> 512x128 -> 256x64 -> 128x32, all into one destination) that builds a
     * mip/blur pyramid, and skipping it leaves that texture empty. Treating it
     * as 4-byte A8R8G8B8 like 7/8/0xD is WRONG -- it floods the scene blue
     * (flat-blue coverage 17k -> 537k pixels), so its pixel layout differs.
     * Decode it properly before enabling; do not just add it to this list. */
    /* NV309E swizzled destination. Colour format 0x3 is A8R8G8B8 in the
     * scaled-image enum; this title uses it to build a mip/blur pyramid into a
     * swizzled texture (1024x512 -> 1024x256 -> ... all through NV309E).
     * Writing it LINEARLY into the NV3062 destination is what flooded the scene
     * blue -- wrong destination and wrong layout. */
    { u32 l2w = (s_nv309e.fmt >> 16) & 0xFF, l2h = (s_nv309e.fmt >> 24) & 0xFF;
      static int en = -1;
      /* On by default: this is the mip/blur pyramid. Without it textures have
       * no mip levels, which shows up as aliased blocky tiles and a noise patch
       * where a minified surface should be, and the shell that samples the
       * pyramid draws untextured. NV309E_BLIT=0 disables. */
      if (en < 0) { const char* e = getenv("NV309E_BLIT"); en = e ? atoi(e) : 1; }
      if (en && f == 3 && s_nv309e.active && s_nv309e.offset &&
          (1u << l2w) == out_w && (1u << l2h) == out_h) {
        int sl = (s_nv3089.src_dma != 0xFEED0001u);
        u32 src2 = cellGcmResolveLocated(sl, s_nv3089.in_off);
        u32 dst2 = cellGcmResolveLocated(1, s_nv309e.offset);
        u32 u0b = s_nv3089.in_uv & 0xFFFF, v0b = s_nv3089.in_uv >> 16;
        /* Copy words verbatim through raw pointers rather than vm_read32/
         * vm_write32: this moves ~500k pixels per blit and several blits run per
         * frame, and the two byte swaps would cancel anyway. */
        { extern u8* vm_base;
          const u8* sbase = vm_base + src2;
          u8* dbase = vm_base + dst2;
          if (l2w <= 15 && l2h <= 15) {
              /* Same pixels in the same order, without the per-pixel bit loop:
               * x and y occupy disjoint bits of the swizzled offset, so it is
               * xpart | ypart with ypart once per row, and xpart -- x's bits
               * deposited into xmask -- steps to x+1 by the masked increment.
               * (Up to 2^15 a side: past that the shifts in nv309e_swz leave
               * the 32-bit range, and the loop below keeps whatever it does.) */
              const u32 xmask = nv309e_swz(out_w - 1, 0, l2w, l2h);
              for (u32 y = 0; y < out_h; y++) {
                  u64 sv = ((u64)v0b << 8) + (u64)y * s_nv3089.dt_dy;
                  const u8* srow = sbase + (u32)(sv >> 20) * in_pitch;
                  const u32 ypart = nv309e_swz(0, y, l2w, l2h);
                  u32 xpart = 0;
                  for (u32 x = 0; x < out_w; x++) {
                      u64 su = ((u64)u0b << 8) + (u64)x * s_nv3089.ds_dx;
                      memcpy(dbase + (u64)(xpart | ypart) * 4,
                             srow + (u32)(su >> 20) * 4, 4);
                      xpart = ((xpart | ~xmask) + 1u) & xmask;
                  }
              }
          } else
          for (u32 y = 0; y < out_h; y++) {
              u64 sv = ((u64)v0b << 8) + (u64)y * s_nv3089.dt_dy;
              const u8* srow = sbase + (u32)(sv >> 20) * in_pitch;
              for (u32 x = 0; x < out_w; x++) {
                  u64 su = ((u64)u0b << 8) + (u64)x * s_nv3089.ds_dx;
                  memcpy(dbase + (u64)nv309e_swz(x, y, l2w, l2h) * 4,
                         srow + (u32)(su >> 20) * 4, 4);
              }
          } }
        { static int _n = 0; static int cap = -1;
          if (cap < 0) { const char* e = getenv("NV3089_DBG"); cap = e ? atoi(e) : 0; }
          if (cap && _n < cap) { _n++;
            printf("[NV3089] swizzled %ux%u fmt=0x%X src=0x%08X -> NV309E dst=0x%08X%c",
                   out_w, out_h, f, src2, dst2, 10); } }
        if (g_gcm_rsx_write_note) g_gcm_rsx_write_note(dst2, out_w * out_h * 4u);
        return;
      } }
    /* 0x3 is A8R8G8B8 in the scaled-image format enum. This title uses it for
     * two different things: the swizzled mip/blur pyramid handled above, and
     * (with a LINEAR NV3062 destination) copies of the rendered scene surface
     * into the textures its water and effects sample -- e.g.
     * src=0xCE340000 (the scene) -> dst=0xC3746200, which is the single most
     * sampled blended texture in the frame. Skipping those left every one of
     * those textures empty. Same 4-byte pixel layout as the formats already
     * handled. */
    if (f != 3 /* A8R8G8B8 (scale-format enum) */ &&
        f != 7 /* A8R8G8B8 */ && f != 8 /* X8R8G8B8 */ && f != 0xD /* A8B8G8R8 */) {
        /* Log the GEOMETRY of a skipped blit, not just the format: a full-screen
         * copy from the scene surface to a registered display buffer is the
         * composite this title needs, and is worth telling apart from some
         * incidental small transfer. */
        { int _sl = (s_nv3089.src_dma != 0xFEED0001u);
          int _dl = (s_gcm2d.dst_dma  != 0xFEED0001u);
          printf("[NV3089] SKIPPED fmt=0x%X  %ux%u  src=0x%08X(pitch %u,%s) -> dst=0x%08X(pitch %u,%s) at %u,%u%c",
                 f, out_w, out_h,
                 cellGcmResolveLocated(_sl, s_nv3089.in_off), in_pitch, _sl?"LOCAL":"MAIN",
                 cellGcmResolveLocated(_dl, s_gcm2d.dst_offset), dst_pitch, _dl?"LOCAL":"MAIN",
                 out_x, out_y, 10); }
        static int _w = 0;
        if (_w++ < 4) printf("[NV3089] unsupported colour format 0x%X, blit skipped\n", f);
        return;
    }
    int src_local = (s_nv3089.src_dma != 0xFEED0001u);
    int dst_local = (s_gcm2d.dst_dma  != 0xFEED0001u);
    u32 src = cellGcmResolveLocated(src_local, s_nv3089.in_off);
    u32 dst = cellGcmResolveLocated(dst_local, s_gcm2d.dst_offset);
    u32 u0 = s_nv3089.in_uv & 0xFFFF, v0 = s_nv3089.in_uv >> 16;   /* 12.4 start */
    /* Clip to SET_CLIP_POINT/SIZE (destination coordinates). A title tiling a
     * resolve in 512x512 blocks relies on it to stop at the surface edge:
     * Tornado Outbreak's bottom band is 512 rows tall with 208 left in the
     * display buffer, and writing all 512 ran on into the VRAM after it --
     * where its full-screen quad's vertices were staged, so the quad drew with
     * all-zero positions. A zero clip size means unclipped. */
    u32 cx0 = s_nv3089.clip_pt & 0xFFFF, cy0 = s_nv3089.clip_pt >> 16;
    u32 cx1 = (s_nv3089.clip_sz & 0xFFFF) ? cx0 + (s_nv3089.clip_sz & 0xFFFF) : 0xFFFFFFFFu;
    u32 cy1 = (s_nv3089.clip_sz >> 16)    ? cy0 + (s_nv3089.clip_sz >> 16)    : 0xFFFFFFFFu;
    /* Bytes per pixel from the SDK enums (CELL_GCM_TRANSFER_SCALE_FORMAT_*:
     * 7 = R5G6B5, 8 = Y8 -- not 32-bit as they were once labelled). When the
     * destination surface format agrees it is a plain copy of that width; a
     * real format conversion keeps the old 4-byte copy rather than guess. */
    u32 sbpp = (f == 7) ? 2u : (f == 8) ? 1u : 4u;
    u32 dbpp = (s_gcm2d.color_fmt == 4u /* R5G6B5 */) ? 2u
             : (s_gcm2d.color_fmt == 1u /* Y8 */)     ? 1u : 4u;
    u32 bpp = (sbpp == dbpp) ? sbpp : 4u;
    u32 ncopied = nv3089_copy_linear(src, dst, in_pitch, dst_pitch, bpp, u0, v0,
                                     out_x, out_y, out_w, out_h, cx0, cy0, cx1, cy1);
    /* What the copy may have written: rows out_y.., the last one to its right
     * edge (past the pitch when the rectangle overhangs it); nothing when the
     * clip let nothing through. */
    if (g_gcm_rsx_write_note && ncopied && out_h) {
        const u32 tail = (out_x + out_w) * bpp;
        g_gcm_rsx_write_note(dst + out_y * dst_pitch,
                             (out_h - 1u) * dst_pitch + (tail > dst_pitch ? tail : dst_pitch));
    }
    /* NV3089_COPYLOG=<n>: the first n linear blits with their clip rectangle,
     * how many pixels the clip let through, and how many of the source words
     * along the middle row were non-zero. */
    { static int cl = -1; static int ncl = 0;
      if (cl < 0) { const char* e = getenv("NV3089_COPYLOG"); cl = e ? atoi(e) : 0; }
      if (cl && ncl < cl) { ncl++;
          u32 nz = 0, my = out_h / 2;
          u64 sv = ((u64)v0 << 8) + (u64)my * s_nv3089.dt_dy;
          for (u32 x = 0; x < out_w; x += 8) {
              u64 su = ((u64)u0 << 8) + (u64)x * s_nv3089.ds_dx;
              if (vm_read32(src + (u32)(sv >> 20) * in_pitch + (u32)(su >> 20) * bpp)) nz++; }
          fprintf(stderr, "[NV3089C] %ux%u at %u,%u clip=(%u,%u)+(%u,%u) copied=%u src=0x%08X dst=0x%08X "
                  "mid-row nonzero %u/%u%c", out_w, out_h, out_x, out_y, cx0, cy0,
                  s_nv3089.clip_sz & 0xFFFF, s_nv3089.clip_sz >> 16, ncopied, src, dst, nz, (out_w + 7) / 8, 10); } }
    { static int _n = 0; static int cap = -1;
      if (cap < 0) { const char* e = getenv("NV3089_DBG"); cap = e ? atoi(e) : 0; }
      if (cap && _n < cap) { _n++;
        printf("[NV3089] %ux%u fmt=0x%X src=0x%08X(pitch %u) -> dst=0x%08X(pitch %u) at %u,%u\n",
               out_w, out_h, f, src, in_pitch, dst, dst_pitch, out_x, out_y); } }
}

static void gcm_2d_method(u32 subch, u32 method, u32 data)
{
    /* GCM2D_TRACE=1: histogram of (subchannel, method) actually seen. The
     * subchannel a title binds each 2D object to is libgcm-version-specific and
     * SET_OBJECT binds are not tracked, so state landing on an unexpected
     * subchannel is silently dropped -- which looks like a blit using stale
     * destination state rather than like missing state. */
    { static int tr = -1;
      if (tr < 0) { const char* e = getenv("GCM2D_TRACE"); tr = e ? atoi(e) : 0; }
      if (tr) {
          static u8 seen[8][1024]; static u64 n = 0;
          u32 mi = (method >> 2) & 1023;
          if (subch < 8 && !seen[subch][mi]) {
              seen[subch][mi] = 1;
              printf("[GCM2D-TRACE] subch=%u method=0x%04X (first, data=0x%08X)%c",
                     subch, method, data, 10);
          }
          if (++n == 400000ull) {
              printf("[GCM2D-TRACE] --- subchannels used: ");
              for (u32 sc = 0; sc < 8; sc++) {
                  u32 c = 0; for (u32 m = 0; m < 1024; m++) c += seen[sc][m];
                  if (c) printf("%u(%u methods) ", sc, c);
              }
              printf("---%c", 10);
          }
      } }
    /* Subchannel bindings are libgcm-version-specific (SET_OBJECT binds are
     * not tracked): demosaic's SDK emits dest-surface on sub 3 and image-from-
     * CPU on sub 5 (cellGcmSetInlineTransfer: 0x4630C / 0xCA304 / 0xA400
     * headers); other versions use the classic 2 / 4. Accept both. */
    if (subch == 2 || subch == 3) {         /* NV3062 context surface 2D */
        switch (method) {
        case 0x0184: case 0x0188: s_gcm2d.dst_dma = data; return;
        case 0x0300: s_gcm2d.color_fmt  = data; return;
        case 0x0304: s_gcm2d.pitch      = data; return;
        case 0x030C: s_gcm2d.dst_offset = data; return;
        }
        return;
    }
    if (subch == 4 || subch == 5) {         /* NV308A image-from-CPU, or NV309E */
        /* NV309E swizzled-surface state. SET_FORMAT (0x0300) does not exist on
         * NV308A, so seeing it identifies the object bound here. */
        if (method == 0x0300) { s_nv309e.fmt = data; s_nv309e.active = 1;
                                s_nv309e.subch = (int)subch;
            { static int _n = 0; if (_n++ < 4)
                printf("[NV309E] format=0x%08X (log2 %ux%u fmt=0x%X)%c", data,
                       1u << ((data >> 16) & 0xFF), 1u << ((data >> 24) & 0xFF),
                       data & 0xFFFF, 10); }
            return; }
        if (method == 0x0304 && s_nv309e.active && s_nv309e.subch == (int)subch) {
            s_nv309e.offset = data; return; }
        switch (method) {
        case 0x0304: s_gcm2d.point    = data; return;
        case 0x0308: s_gcm2d.size_out = data; return;
        case 0x030C: return;                /* SIZE_IN */
        }
        if (method >= 0x0400 && method <= 0x07FC) {
            /* COLOR data word: write into the destination surface. Inline
             * transfers use format Y32 (4 bytes/px, one row per point.y).
             * DMA 0xFEED0000 = local memory, 0xFEED0001 = main memory. */
            u32 idx = (method - 0x0400) >> 2;
            u32 px  = (s_gcm2d.point & 0xFFFF) + idx;
            u32 py  = s_gcm2d.point >> 16;
            u32 dst_pitch = s_gcm2d.pitch >> 16;
            int local = (s_gcm2d.dst_dma != 0xFEED0001u);
            u32 base = cellGcmResolveLocated(local, s_gcm2d.dst_offset);
            rsx_report_engine2d("2D engine");   /* PF6 REPORT_GPU: owed reports first */
            { static int _it = 0;
              if (_it++ < 6)
                  printf("[GCM2D] inline write dst=0x%08X (off=0x%X dma=0x%X pt=%u,%u pitch=%u) = 0x%08X\n",
                         base + py * dst_pitch + px * 4, s_gcm2d.dst_offset,
                         s_gcm2d.dst_dma, px, py, dst_pitch, data); }
            vm_write32(base + py * dst_pitch + px * 4, data);
            if (g_gcm_rsx_write_note) g_gcm_rsx_write_note(base + py * dst_pitch + px * 4, 4);
            return;
        }
        return;
    }
    /* NV3089 "scaled image from memory" -- the blit PSGL uses to move a texture
     * it has assembled elsewhere into the VRAM the sampler reads. Without it a
     * title's textures stay whatever the destination was before (zero), so
     * geometry renders flat no matter how correct the sampler is.
     *
     * Registers: 0x0184 source DMA, 0x0198 destination surface (the NV3062
     * state above), 0x0300 colour format, 0x0304 operation, 0x0308/0x030C clip
     * point/size, 0x0310/0x0314 out point/size, 0x0318/0x031C ds/dx dt/dy in
     * 20.12 fixed point, 0x0400 in size, 0x0404 (origin<<16)|pitch, 0x0408 in
     * offset, 0x040C in u/v start -- which is also the trigger. */
    if (subch == 6 || subch == 7) {
        switch (method) {
        case 0x0184: s_nv3089.src_dma   = data; return;
        case 0x0198: s_nv3089.dst_surf  = data; return;
        case 0x0300: s_nv3089.fmt       = data; return;
        case 0x0304: s_nv3089.op        = data; return;
        case 0x0308: s_nv3089.clip_pt   = data; return;
        case 0x030C: s_nv3089.clip_sz   = data; return;
        case 0x0310: s_nv3089.out_pt    = data; return;
        case 0x0314: s_nv3089.out_sz    = data; return;
        case 0x0318: s_nv3089.ds_dx     = data; return;
        case 0x031C: s_nv3089.dt_dy     = data; return;
        case 0x0400: s_nv3089.in_sz     = data; return;
        case 0x0404: s_nv3089.in_fmt    = data; return;
        case 0x0408: s_nv3089.in_off    = data; return;
        case 0x040C: s_nv3089.in_uv     = data; nv3089_blit(); return;
        }
        return;
    }
    /* NV0039 / NV309E: not implemented yet -- log first sightings. */
    /* GCM2D_DBG=<N> raises the cap and adds the data word: the fixed 8 showed
     * only that SOMETHING was unhandled, not enough to implement it. */
    static int warned = 0, wcap = -1;
    if (wcap < 0) { const char* e = getenv("GCM2D_DBG"); wcap = e ? atoi(e) : 8; }
    if (warned < wcap) { warned++;
        printf("[GCM2D-UNH] subch %u method 0x%04X data=0x%08X\n", subch, method, data); }
    if (0)
        printf("[cellGcmSys] FIFO subch %u method 0x%04X (unhandled 2D engine)\n",
               subch, method);
}

/* Present gate for the ticker: a flip is ready once the drain has consumed
 * everything up to put. The guest blocks in its own WaitFlip right after
 * flipping, so the FIFO holds EXACTLY the completed frame -- no guest-side
 * blocking needed (the old spin serialized two vsync-class waits per frame
 * and halved the frame rate). Call AFTER draining. */
int cellGcm_take_flip_pending_synced(void)
{
    if (!s_flip_pending) return 0;
    u32 put = vm_read32(GCM_CONTROL_GUEST_ADDR + 0);
    u32 get = vm_read32(GCM_CONTROL_GUEST_ADDR + 4);
    if (get != put) return 0;   /* frame not fully drained yet */
    s_flip_pending = 0;
    return 1;
}

/* ---- fence (SET_REFERENCE) observability ---------------------------------
 * cellGcmFinish waits for ctrl->ref with EQUALITY. On hardware every fence
 * value persists in the register for the RSX-time until the next fence
 * (~a frame), so an equality poll cannot miss it. Our drain consumes a whole
 * backlog in microseconds; publishing only the final value made intermediate
 * fences invisible -- LBP's boot deadlocked with a thread spinning on a fence
 * the counter had already passed (waiting 0x13 while ref climbed 0x51->0x1F4).
 * Queue every fence as it is drained and publish ONE per tick: the GPU work
 * is never throttled (draw/recycle proceed at full speed), only the ref
 * register advances at most one fence per tick, so every value is observable
 * for >= 16 ms, like hardware. (Throttling the DRAIN at fence boundaries
 * instead starved wrap recycles and wedged the backend -- don't.) */
#define GCM_REF_QLEN 4096
static u32 s_ref_q[GCM_REF_QLEN];
static volatile u32 s_ref_qhead = 0, s_ref_qtail = 0;   /* single producer+consumer: the ticker */

/* A JUMP/CALL whose target has no IO mapping must not be taken. Taking one
 * teleports the walker into unmapped space, where it can never reach `put`
 * again: the FIFO silently stops being processed, no fences are published, and
 * a title spinning on ctrl->ref waits forever with no indication why. Tokyo
 * Jungle did exactly this -- get left the 1 MB ring for IO 0x00F00000, which it
 * never mapped, while put sat at 0x604. Stop at the bad word and say so. */
static void gcm_fifo_bad_branch(const char* kind, u32 target, u32 word)
{
    static int n = 0;
    if (n++ < 8)
        fprintf(stderr, "[cellGcmSys] FIFO %s to unmapped IO 0x%08X (word 0x%08X) "
                "-- not taken, drain stops here\n", kind, target, word);
}

/* A bad branch nearly always means the walker mis-counted a method batch a few
 * dwords back and is now reading vertex data -- a float 1.0f is 0x3F800000,
 * which decodes as JUMP 0x1F800000. Dump the run-up: the command that consumed
 * the wrong count is in here. */
/* Last words the walker actually consumed, so a bad branch can show the decode
 * chain that led there rather than raw memory around it. */
#define GCM_TRACE_N 64
static u32 s_tr_off[GCM_TRACE_N], s_tr_w[GCM_TRACE_N];
static u32 s_tr_i = 0;

/* A branch we cannot take leaves the walker pointing at whatever it
 * mis-decoded, and it never recovers -- get freezes for the rest of the
 * run and nothing renders. Resynchronise to `put` instead, the same trade
 * the unmapped-get path already makes: the commands between here and put
 * are lost, but the next frame is written from a clean boundary and the
 * FIFO lives. */
static void gcm_ref_push_at(u32 v, u32 getoff);

/* ---- SPU-built pushbuffers ------------------------------------------------
 * Some titles do not build the RSX command stream on the PPU at all. The
 * Orange Box is one: its libgcm context points at a 64 KB buffer in the
 * binary's own .bss that is never mapped into IO space, because that buffer is
 * where the PPU records draw commands for an SPU to consume. CB.SPU reads it
 * and DMAs the real pushbuffer into mapped main memory, then `put` is set past
 * the end of what it wrote.
 *
 * So libgcm is never told where the stream is, and the walker -- which starts
 * at IO 0 and has no JUMP to follow, because the SPU side did the binding --
 * scans tens of megabytes of unrelated memory, NOPs through the zeros (a zero
 * word is a valid NOP) and dies on the first vertex float it meets.
 *
 * The DMA is the only evidence there is, so record it. Each PUT that lands in
 * a mapped IO range is a candidate pushbuffer; the one that ends just short of
 * `put` is the block the RSX is actually being pointed at. */
#define GCM_SPU_BLK_N 16
static struct { u32 io_start, io_end; } s_spu_blk[GCM_SPU_BLK_N];
static int s_spu_blk_w = 0;

/* EA -> IO through the mapping list (range lookup; the by-ea helper is exact). */
static u32 gcm_ea2io_range(u32 ea, u32* room)
{
    for (int i = 0; i < CELL_GCM_MAX_IO_MAPPINGS; i++) {
        IoMapping* m = &s_io_mappings[i];
        if (!m->active || !m->size) continue;
        if (ea >= m->ea && ea < m->ea + m->size) {
            if (room) *room = m->ea + m->size - ea;
            return m->io + (ea - m->ea);
        }
    }
    return 0xFFFFFFFFu;
}

void gcm_forget_spu_blocks(void)
{
    memset(s_spu_blk, 0, sizeof s_spu_blk);
    s_spu_blk_w = 0;
}

void cellGcm_fifo_poke(void);   /* defined with the FIFO kick event below */

void gcm_note_spu_put(u32 ea, u32 size)
{
    /* WAIT_EVENTS: a blocked guest poll loop watching this range (two loads
     * while nobody waits). The PUT has already landed. */
    wev_note(WEV_SRC_SPU, ea, size);
    /* An SPU DMA that lands on the word the walker is idling on -- the label
     * its SEMAPHORE_ACQUIRE waits for (inFamous 2's SPU lighting jobs release
     * 0x870 / 0x890 that way every frame), a park's self-jump, `put` -- wakes
     * it now rather than at its next idle tick. Every SPU PUT comes through
     * here (g_spu_put_hook): one load and a compare while the walker is busy,
     * a range test while it waits. */
    { const int k = s_wake.kind;
      if ((k == GCM_WAKE_EQ || k == GCM_WAKE_NE) &&
          (u32)(s_wake.ea + 3u - ea) < size + 3u)        /* overlaps the word */
          cellGcm_fifo_poke(); }
    if (!size || size > 0x40000u) return;
    u32 room = 0;
    u32 io = gcm_ea2io_range(ea, &room);
    if (io == 0xFFFFFFFFu || size > room) return;   /* not in RSX-visible memory */

    /* Coalesce with the previous block when an SPU emits one buffer in several
     * transfers -- otherwise only the last fragment is remembered and the
     * walker still starts in the middle of the stream. */
    int prev = (s_spu_blk_w + GCM_SPU_BLK_N - 1) % GCM_SPU_BLK_N;
    if (s_spu_blk[prev].io_end == io) { s_spu_blk[prev].io_end = io + size; return; }

    s_spu_blk[s_spu_blk_w].io_start = io;
    s_spu_blk[s_spu_blk_w].io_end   = io + size;
    s_spu_blk_w = (s_spu_blk_w + 1) % GCM_SPU_BLK_N;
}

/* The recorded block the RSX is being pointed at, or 0xFFFFFFFF.
 *
 * `put` sits at or just past the end of the block the title wants executed --
 * the gap is whatever libgcm appended after the SPU's data, a fence and its
 * argument in this title's case. Require the block to END within a small window
 * before `put` and to START before it, so an older double-buffered block (the
 * SPU alternates between two) is not chosen over the current one. */
static u32 gcm_spu_block_for_put(u32 put)
{
    u32 best = 0xFFFFFFFFu, best_end = 0;
    for (int i = 0; i < GCM_SPU_BLK_N; i++) {
        u32 s = s_spu_blk[i].io_start, e = s_spu_blk[i].io_end;
        if (!e || s >= put || e > put) continue;
        if (put - e > 0x40u) continue;              /* too far back to be current */
        if (e >= best_end) { best_end = e; best = s; }
    }
    return best;
}

/* A resync jumps `get` straight to `put`, which is what keeps the FIFO alive
 * when the walker cannot make progress -- but everything in between is
 * dropped, and if a SET_REFERENCE is in there the cellGcmFinish waiting on it
 * never wakes. Tokyo Jungle lost exactly one that way: two fences in the ring
 * (arg 0 at io 0x09A0, arg 1 at io 0x19E8), the walker parked before the
 * second, and the resync to put=0x19F0 stepped straight over it -- ref stayed
 * 0 while the title spun for ref==1 forever.
 *
 * Dropping DRAWS on a resync is survivable: a frame is lost. Dropping a FENCE
 * is not, it deadlocks the title. Sweep the skipped range first. */
static void gcm_fifo_resync_why(const char* why, u32* getoff, u32 put)
{
    static int n = 0;
    s_acq_pos = 0xFFFFFFFFu;
    if (n++ < 8)
        fprintf(stderr, "[cellGcmSys] FIFO resync (%s) 0x%08X -> put 0x%08X\n",
                why, *getoff, put);
    /* If an SPU DMA'd a pushbuffer that ends just short of `put`, that is the
     * stream the RSX is being pointed at -- land at its START and walk it,
     * instead of landing on `put` and skipping it. Resyncing to `put` keeps the
     * FIFO alive but drops every command in between, and SET_BEGIN_END is one
     * of them: the draws still arrive, with no primitive type, and are dropped
     * by the backend as prim=0. */
    u32 land = gcm_spu_block_for_put(put);
    if (land == 0xFFFFFFFFu) land = put;
    else { static int b = 0; if (b++ < 8)
        fprintf(stderr, "[cellGcmSys] resync landing on SPU pushbuffer "
                "0x%08X (put 0x%08X) instead of skipping to put\n", land, put); }

    /* Sweep only the range still being skipped; the walker will consume the
     * fences inside the block itself, and pushing them here too would publish
     * every one twice. */
    u32 from = (*getoff <= land) ? *getoff : s_last_ring_off;
    if (from < land) {
        unsigned rescued = 0;
        for (u32 io = from; io + 8 <= land; io += 4) {
            u32 ea = gcm_io2ea(io); if (!ea) continue;
            u32 w = vm_read32(ea);
            if ((w >> 29) != 0 || (w & 0x1FFCu) != 0x0050u) continue;
            u32 dea = gcm_io2ea(io + 4); if (!dea) continue;
            /* TX1 TEX_FENCE: a rescued reference becomes visible like a walked
             * one -- the texture cache fixes what the pending draws read first */
            if (!rescued && g_rsx_tex_fence_hook) g_rsx_tex_fence_hook(0);
            gcm_ref_push_at(vm_read32(dea), io);
            rescued++;
        }
        if (rescued) { static int m = 0; if (m++ < 8)
            fprintf(stderr, "[cellGcmSys] resync rescued %u fence(s) from"
                    " 0x%08X..0x%08X\n", rescued, from, land); }
    }
    *getoff = land;
}

static void gcm_fifo_dump_around(u32 getoff)
{
    static int d = 0;
    if (!getenv("GCM_RECDBG") || d++ >= 3) return;
    for (u32 t = 0; t < GCM_TRACE_N; t++) {
        u32 k = (s_tr_i + t) % GCM_TRACE_N;
        if (!s_tr_w[k]) continue;
        u32 w = s_tr_w[k];
        fprintf(stderr, "[FIFOSTEP] io=%08X w=%08X  type=%u method=0x%04X count=%u\n",
                s_tr_off[k], w, w >> 29, w & 0x1FFCu, (w >> 18) & 0x7FFu);
    }
    for (int k = -20; k <= 2; k++) {
        u32 io = getoff + (u32)(k * 4);
        u32 ea = gcm_io2ea(io);
        if (!ea) continue;
        fprintf(stderr, "[FIFODUMP] %+3d io=%08X w=%08X%s\n",
                k, io, vm_read32(ea), k ? "" : "   <-- bad word");
    }
}


static void gcm_ref_push_at(u32 v, u32 getoff)
{
    { static int _d = -1; if (_d < 0) _d = getenv("GCM_REFLOG") ? 1 : 0;
      if (_d) fprintf(stderr, "[refq] drained fence 0x%X at getoff=%08X\n", v, getoff); }
    u32 t = s_ref_qtail;
    if (t - s_ref_qhead >= GCM_REF_QLEN) {   /* overflow: drop oldest (keeps liveness) */
        s_ref_qhead++;
        static int _o = 0;
        if (_o++ < 4) fprintf(stderr, "[cellGcmSys] fence queue overflow -- oldest dropped\n");
    }
    s_ref_q[t % GCM_REF_QLEN] = v;
    s_ref_qtail = t + 1;
}

/* Global fence-publication counter: lets the lwmutex convoy trace correlate a
 * long lock hold with the number of paced fence publications inside it (the
 * 200us pacing x hundreds of one-ahead fences = the ~156ms holds). */
volatile long long g_gcm_ref_pub_count = 0;
/* Absolute microseconds from the QPC hardware counter -- the SAME origin in every
 * translation unit, so two probes in different files can be compared directly.
 * That is the whole point: every wrong conclusion about this stall came from
 * comparing orderings instead of times. */
unsigned long long ps3_qpc_us(void)
{
    static LARGE_INTEGER f; if (!f.QuadPart) QueryPerformanceFrequency(&f);
    LARGE_INTEGER n; QueryPerformanceCounter(&n);
    return (unsigned long long)(n.QuadPart / (f.QuadPart / 1000000));
}

static void gcm_ref_publish_one(void)
{
    u32 h = s_ref_qhead;
    if (h == s_ref_qtail) return;
    vm_write32(GCM_CONTROL_GUEST_ADDR + 8, s_ref_q[h % GCM_REF_QLEN]);
    /* stderr, deliberately: [DRAIN] uses printf and stdout is block-buffered
     * when redirected, so its interleaving with an stderr probe is not a
     * timeline. Same stream = same ordering. */
    { static int _rd = -1; if (_rd < 0) _rd = getenv("GCM_REFPUB") ? 1 : 0;
      if (_rd) { static unsigned long _n = 0; if (++_n <= 24)
        fprintf(stderr, "[refpub] t=%lluus #%lu wrote 0x%08X -> readback 0x%08X\n", ps3_qpc_us(), _n,
                s_ref_q[h % GCM_REF_QLEN], vm_read32(GCM_CONTROL_GUEST_ADDR + 8)); } }
    s_ref_qhead = h + 1;
    g_gcm_ref_pub_count++;
}

/* Read-driven fence publication. cellGcmFinish / FIFO-space waits spin-read the
 * ref register (GCM_CONTROL+8). The 60 Hz present-thread ticker publishes only
 * one queued fence per frame, so when present overruns during heavy boot load
 * the tick rate -- and thus fence publication -- collapses and an equality-
 * waiter stalls seconds per fence (the [finspin] boot crawl; the game is not
 * deadlocked, just starved). Let the spinning reader drive publication too:
 * this is called from vm_read32 on each ref read, advancing one queued fence,
 * globally paced to at most one per millisecond so every value stays visible
 * >= 1 ms to any equality-waiter (no skip-past). Decoupled from present, so a
 * wait makes progress even when the ticker is starved. Idempotent + additive:
 * it only ever publishes fences the ticker would eventually publish anyway. */
/* Serializes the FIFO walker between the 60 Hz present thread and the
 * poll-path below. TryAcquire on the poll path avoids re-entrancy (the walker
 * itself performs guest reads) and never blocks a spinning game thread. */
static SRWLOCK s_gcm_fifo_lock = SRWLOCK_INIT;
static void gcm_rsx_process_fifo_unlocked(void);

/* Kick event: a game thread whose fence wait finds the queue DRY signals the
 * present thread to run the FIFO walker NOW instead of on its next 16 ms
 * tick. A movie frame issues ~46 one-ahead cellGcmFinish waits; paying a
 * 16 ms tick per fence was ~0.75 s/frame (the 2 FPS intro). The walker (and
 * the D3D12 backend it feeds) stays on the present thread -- running it from
 * the polling game thread killed the process silently. */
static HANDLE s_gcm_kick_ev = NULL;
void* cellGcm_fifo_kick_event(void)
{
    if (!s_gcm_kick_ev) s_gcm_kick_ev = CreateEventA(NULL, FALSE, FALSE, NULL);
    return (void*)s_gcm_kick_ev;
}

/* The present thread's idle wait. It used to be a flat Sleep(4), which meant
 * the kick above was created, signalled -- and waited on by nobody, so a
 * starved guest still paid the full tick. Waiting here instead costs nothing
 * when no one kicks (the timeout is the old sleep) and drains immediately when
 * someone does.
 *
 * Only a dry fence poll kicked, though, and most of the walker's idle waits
 * end on something else: `put` moving after it caught up (a plain guest
 * store), the label a SEMAPHORE_ACQUIRE waits for (an SPU DMA in inFamous 2),
 * a park's self-jump being patched, or nothing at all -- a flip that stopped
 * the pass with the next frame already queued behind it. Each of those sat
 * out the rest of the idle tick, ~2 ms on average, at every hand-off between
 * the RSX and the CPUs in a frame that is one serial chain (PPU -> SPU jobs ->
 * RSX -> labels -> SPU lighting -> RSX). So the walker now says what it
 * stopped on (s_wake.kind) and the wait ends as soon as that changes:
 *   - a flip stop with a backlog does not wait at all (the caller has already
 *     presented the flip, as it always did, before the next pass);
 *   - an SPU DMA landing on the watched word kicks (gcm_note_spu_put);
 *   - a guest thread entering sys_timer_usleep kicks if the watched word has
 *     changed (cellGcm_fifo_poke): that is where guest poll loops sleep --
 *     the SPU Light Task Kicker polling labels 0x850 / 0x860, the main thread
 *     waiting for the kicker right after it moved `put` -- so the PPU store
 *     path itself stays free of hooks;
 *   - and the wait re-reads the watched word every slice (GCM_FIFO_WATCH_US,
 *     default 250 us, which Windows rounds up to its timer granularity --
 *     0.5 ms on a test machine; 0 = no slices), for a store nobody pokes about.
 * The timeout and the dry-poll kick are unchanged, and a pass that stopped
 * for any other reason (budget, resync, ...) waits exactly as before. Passes
 * that start early this way publish a queued fence only once the previous
 * publication is ~200 us old (see the end of the walker), so no fence value
 * is visible for less time than the poll path already guarantees.
 * GCM_FIFO_WATCH=0 turns all of it off. */
#ifdef _WIN32
#ifndef CREATE_WAITABLE_TIMER_HIGH_RESOLUTION
#define CREATE_WAITABLE_TIMER_HIGH_RESOLUTION 0x00000002
#endif
#endif

/* Has the word the walker's last pass stopped on changed? */
static int gcm_wake_ready(int kind, u32 ea, u32 val)
{
    if (kind == GCM_WAKE_NOW) return 1;
    if (kind != GCM_WAKE_EQ && kind != GCM_WAKE_NE) return 0;
    const u32 cur = vm_read32(ea);
    return kind == GCM_WAKE_EQ ? cur == val : cur != val;
}

/* Wake the walker if what it is idling on has changed. Cheap enough for any
 * guest wait path: a load and a compare while the walker runs, one guest load
 * more while it waits, and at most one SetEvent per watch. */
void cellGcm_fifo_poke(void)
{
    const int kind = s_wake.kind;
    if (kind != GCM_WAKE_EQ && kind != GCM_WAKE_NE) return;
    const LONG gen = s_wake.gen;
    if (s_wake.kicked == gen) return;                 /* already kicked */
    if (!gcm_wake_ready(kind, s_wake.ea, s_wake.val)) return;
    if (InterlockedExchange(&s_wake.kicked, gen) != gen && s_gcm_kick_ev)
        SetEvent(s_gcm_kick_ev);
}

/* The idle wait for a pass that stopped on a watch. Returns 0 when there is
 * no watch (the caller waits plainly on the kick event); otherwise it has
 * waited, and returns 2 when the wait ended early because of the watch
 * (nothing to wait for, the watched word changed, a poke), 1 when it ended
 * the way the plain wait would have (`ms` gone by, or a kick that was not a
 * poke -- a dry fence poll). The frame clock thread is its only caller (the
 * timer below is not shared). */
static int gcm_wake_wait(HANDLE ev, unsigned ms)
{
    const int kind = s_wake.kind;
    if (kind == GCM_WAKE_NOW) return 2;
    if (kind != GCM_WAKE_EQ && kind != GCM_WAKE_NE) return 0;
    const u32 ea = s_wake.ea, val = s_wake.val;
    /* A store that landed before the watch was published was poked about
     * before there was anything to poke: look once first. */
    MemoryBarrier();
    if (gcm_wake_ready(kind, ea, val)) return 2;
#ifdef _WIN32
    /* sliced: re-read the watched word every slice */
    static int slice_us = -1;
    static HANDLE timer;
    static LARGE_INTEGER freq;
    if (slice_us < 0) {
        const char* e = getenv("GCM_FIFO_WATCH_US");
        int us = e ? atoi(e) : 250;
        if (us > 0) {
            timer = CreateWaitableTimerExW(NULL, NULL, CREATE_WAITABLE_TIMER_HIGH_RESOLUTION,
                                           TIMER_ALL_ACCESS);
            if (!timer)      /* before Windows 10 1803: timeBeginPeriod granularity */
                timer = CreateWaitableTimerExW(NULL, NULL, 0, TIMER_ALL_ACCESS);
            if (!timer) us = 0;
        }
        QueryPerformanceFrequency(&freq);
        slice_us = us > 0 ? us : 0;
    }
    if (slice_us) {
        LARGE_INTEGER t;
        QueryPerformanceCounter(&t);
        const LONGLONG end = t.QuadPart + (LONGLONG)ms * freq.QuadPart / 1000;
        HANDLE hs[2] = { ev, timer };
        for (;;) {
            QueryPerformanceCounter(&t);
            const LONGLONG left = end - t.QuadPart;
            if (left <= 0) return 1;                              /* timed out */
            LONGLONG due = (LONGLONG)slice_us * 10;                /* 100 ns units */
            const LONGLONG left100 = left * 10000000 / freq.QuadPart;
            if (due > left100) due = left100;
            if (due < 1) due = 1;
            LARGE_INTEGER d; d.QuadPart = -due;
            if (!SetWaitableTimer(timer, &d, 0, NULL, NULL, FALSE)) break;
            const DWORD r = WaitForMultipleObjects(2, hs, FALSE, ms + 1u);
            if (r == WAIT_OBJECT_0)                /* kicked: by a poke of this watch? */
                return s_wake.kicked == s_wake.gen ? 2 : 1;
            if (r != WAIT_OBJECT_0 + 1) return 1;  /* failed: never spin */
            if (gcm_wake_ready(kind, ea, val)) return 2;
        }
    }
#endif
    /* unsliced: one plain wait, which only a kick ends early */
    { const DWORD r = WaitForSingleObject(ev, ms);
      return (r == WAIT_OBJECT_0 && s_wake.kicked == s_wake.gen) ? 2 : 1; }
}

static void gcm_fifo_kick_wait_inner(unsigned ms);
/* WALKER_STATS=1: once a second, how the frame-clock thread's idle waits
 * split by what the last pass stopped on -- a SEMAPHORE_ACQUIRE (an SPU or
 * CPU producer the RSX waits for: inFamous 2's lighting labels), `put`
 * (caught up: the PPU/SPU command producers are behind), a park (a side
 * buffer still being built), or nothing known (plain timed wait) -- and the
 * walker's busy share. The busy share is the answer to "is the RSX thread the
 * bottleneck": HOST_SAMPLE's per-thread "busy" counts only samples whose leaf
 * is in the exe and misses the driver/CRT/OS time under render_frame. Also the
 * SET_REFERENCE fences published in the window and still queued: publication
 * is paced (~200 us apart), so a title that waits on several fences a frame
 * pays that pacing on its critical path. */
/* Idle work the renderer may hook in (rsx_d3d12_backend.c sl_idle: the
 * shader-list prewarm): run on the walker thread where it would sleep; a
 * nonzero return means it worked (~1 ms), and the walker goes back to the
 * FIFO instead of sleeping. */
int (*volatile g_gcm_idle_hook)(void);
/* PASSLOG (rsx_d3d12_backend.c): told of each flip word the walker reaches. */
void (*volatile g_gcm_flip_note)(unsigned flip_count);
void cellGcm_fifo_kick_wait(unsigned ms)
{
    { int (*h)(void) = g_gcm_idle_hook; if (h && h()) return; }
    static int ws = -1;
    static LARGE_INTEGER f, t_win;
    static double idle[5]; static unsigned nw[5], early;
    static long long ref_pub0;
    if (ws < 0) { const char* e = getenv("WALKER_STATS"); ws = (e && *e != '0') ? 1 : 0;
                  QueryPerformanceFrequency(&f); }
    if (!ws) {
        if (!g_ftr_on) { gcm_fifo_kick_wait_inner(ms); return; }
        const int ck = !ps3_chain_on() ? -1                       /* CHAIN_TRACE: what it waits on */
                     : s_wake.kind == GCM_WAKE_EQ ? 0
                     : (s_wake.kind == GCM_WAKE_NE && s_wake.ea == GCM_CONTROL_GUEST_ADDR + 0) ? 1 : 2;
        LARGE_INTEGER a0, b0;
        QueryPerformanceCounter(&a0);
        gcm_fifo_kick_wait_inner(ms);
        QueryPerformanceCounter(&b0);
        g_ftr_idle_s += (double)(b0.QuadPart - a0.QuadPart) / (double)f.QuadPart;
        if (ck >= 0) ps3_chain_idle_ms(ck, 1e3 * (double)(b0.QuadPart - a0.QuadPart) / (double)f.QuadPart);
        return;
    }
    int k = s_wake.kind == GCM_WAKE_EQ ? 0
          : s_wake.kind == GCM_WAKE_NE ? (s_wake.ea == GCM_CONTROL_GUEST_ADDR + 0 ? 1 : 2)
          : s_wake.kind == GCM_WAKE_NOW ? 3 : 4;
    LARGE_INTEGER a, b;
    QueryPerformanceCounter(&a);
    if (!t_win.QuadPart) { t_win = a; ref_pub0 = g_gcm_ref_pub_count; }
    gcm_fifo_kick_wait_inner(ms);
    QueryPerformanceCounter(&b);
    idle[k] += (double)(b.QuadPart - a.QuadPart) / (double)f.QuadPart;
    if (g_ftr_on) g_ftr_idle_s += (double)(b.QuadPart - a.QuadPart) / (double)f.QuadPart;
    nw[k]++;
    if (s_pass_early) early++;
    const double win = (double)(b.QuadPart - t_win.QuadPart) / (double)f.QuadPart;
    if (win >= 1.0) {
        const double tot = idle[0] + idle[1] + idle[2] + idle[3] + idle[4];
        const long long rp = g_gcm_ref_pub_count;
        fprintf(stderr, "[walker] %.2fs: busy %.1f%% | idle ms/s: sema %.1f (%u) put %.1f (%u) park %.1f (%u)"
                        " flip %.1f (%u) other %.1f (%u) | early wakes %u | ref fences published %lld,"
                        " queued %u%c",
                win, 100.0 * (1.0 - tot / win),
                1e3 * idle[0] / win, nw[0], 1e3 * idle[1] / win, nw[1], 1e3 * idle[2] / win, nw[2],
                1e3 * idle[3] / win, nw[3], 1e3 * idle[4] / win, nw[4], early,
                rp - ref_pub0, (unsigned)(s_ref_qtail - s_ref_qhead), 10);
        ref_pub0 = rp;
        for (int i = 0; i < 5; i++) { idle[i] = 0.0; nw[i] = 0; }
        early = 0; t_win = b;
    }
}

static void gcm_fifo_kick_wait_inner(unsigned ms)
{
    static int on = -1;
    if (on < 0) { const char* e = getenv("GCM_FIFO_KICK"); on = (e && *e == '0') ? 0 : 1; }
    HANDLE ev = on ? (HANDLE)cellGcm_fifo_kick_event() : NULL;
    s_pass_early = 0;
    if (ev && ms) {
        const int r = gcm_wake_wait(ev, ms);
        if (r == 2) {
            /* A watch ends one wait: the pass that follows publishes the next
             * one. Without a pass in between -- main.cpp's frame clock stops
             * draining once the window is closed (rsx_ok = 0) and keeps
             * looping -- a watch that has fired (or GCM_WAKE_NOW) would end
             * every later wait at once and spin the thread at 100%. The
             * walker runs on this thread, so nothing races this store; pokes
             * only read `kind`. */
            s_wake.kind = GCM_WAKE_NONE;
            s_pass_early = 1;
            return;
        }
        if (r) return;
    }
    if (ev) WaitForSingleObject(ev, ms);
    else    Sleep(ms);
}


/* Serializes fence publication between the present ticker and every guest
 * thread poll-reading the ref register (REFPOLL default-on made this path
 * multi-threaded; the SPSC queue head raced and publication order broke --
 * boot froze with all threads parked on fences that were never published in
 * order). TryAcquire: a contended poll just reads the current ref. */
static SRWLOCK s_ref_pub_lock = SRWLOCK_INIT;

/* Publication times, under s_ref_pub_lock: the last read-driven one (the
 * poll path's own pacing below) and the last one the walker made at the end
 * of a pass (read only by the pacing of early passes, at the walker's end). */
static LARGE_INTEGER s_ref_freq;
static volatile LONGLONG s_ref_poll_pub;
static LONGLONG s_ref_walk_pub;

void cellGcm_ref_on_poll(void)
{
    /* Pace: leave each published value observable for >= ~200us of spins
     * (equality-waiters at any poll rate see every value; still ~5000/s so
     * loading's fence storms clear in seconds, not minutes). */
    if (!TryAcquireSRWLockExclusive(&s_ref_pub_lock))
        return;
    if (!s_ref_freq.QuadPart) QueryPerformanceFrequency(&s_ref_freq);
    LARGE_INTEGER now; QueryPerformanceCounter(&now);
    LONGLONG min_gap = s_ref_freq.QuadPart / 5000;      /* ~200us */
    int dry = 0;
    if (now.QuadPart - s_ref_poll_pub >= min_gap) {
        gcm_ref_publish_one();
        s_ref_poll_pub = now.QuadPart;
        dry = (s_ref_qhead == s_ref_qtail);
    }
    ReleaseSRWLockExclusive(&s_ref_pub_lock);
    if (dry && s_gcm_kick_ev)
        SetEvent(s_gcm_kick_ev);       /* dry: ask the present thread to walk */
}

void cellGcm_rsx_process_fifo(void)
{
    AcquireSRWLockExclusive(&s_gcm_fifo_lock);
    gcm_rsx_process_fifo_unlocked();
    ReleaseSRWLockExclusive(&s_gcm_fifo_lock);
}

/* Save-state census (runtime/savestate): where the walker stands, for the
 * frame clock's stop. Frame-clock thread; plain reads. */
void cellGcm_ss_walker_info(ss_walker_info* w)
{
    w->get = s_fifo_getoff;
    w->put = vm_read32(GCM_CONTROL_GUEST_ADDR + 0);
    w->park_off = s_park_off;
    w->acq_pos = s_acq_pos;
    w->ref_q = s_ref_qtail - s_ref_qhead;
    w->pending = (uint32_t)s_gcm_pending;
    w->flip_status = s_flip_status;
    w->vblank = s_vblank_count;
    w->wake_kind = (uint32_t)s_wake.kind;
#ifdef _WIN32
    w->pumping = (uint32_t)s_gcm_pumping;
#else
    w->pumping = 0;
#endif
}

/* The walker did not run for `ms` (a save-state stop): a park or acquire it
 * already stood at must not be charged for that time, or its grace
 * (GCM_PARK_GRACE_MS, GCM_SEMA_ACQUIRE) could run out on the next pass and
 * resync past a label the guest still waits for. Clamped to now: the acquire
 * timer is compared unsigned. */
void cellGcm_ss_walker_rebase(unsigned long long ms)
{
    const unsigned long long now = ps3_ms_now();
    if (s_park_off != 0xFFFFFFFFu) s_park_t0 = (s_park_t0 + ms > now) ? now : s_park_t0 + ms;
    if (s_acq_pos != 0xFFFFFFFFu)  s_acq_t0  = (s_acq_t0 + ms > now)  ? now : s_acq_t0 + ms;
}

/* The walker's per-pass diagnostic switches. They are environment variables,
 * and nothing changes the environment under a running title, but five of them
 * were getenv()'d on every pass -- each a locked scan of the whole environment
 * block, ~1 us -- and the idle wait now ends at every hand-off, so there are
 * more passes. Read once, on the first pass. */
static struct { int init, rate, ctxdbg, draindbg, scanref, recdbg, watch; } s_wdbg;
static void gcm_walker_dbg_init(void)
{
    s_wdbg.rate     = getenv("GCM_RATE")     ? 1 : 0;
    s_wdbg.ctxdbg   = getenv("GCM_CTXDBG")   ? 1 : 0;
    s_wdbg.draindbg = getenv("GCM_DRAINDBG") ? 1 : 0;
    s_wdbg.scanref  = getenv("GCM_SCANREF")  ? 1 : 0;
    s_wdbg.recdbg   = getenv("GCM_RECDBG")   ? 1 : 0;
    /* GCM_FIFO_WATCH=0: publish no watch -- every idle wait is the plain
     * timed one again and nothing pokes the walker (cellGcm_fifo_kick_wait). */
    { const char* e = getenv("GCM_FIFO_WATCH");
      s_wdbg.watch = (e && *e == '0') ? 0 : 1; }
    s_wdbg.init = 1;
}

/* The per-word switches of the method loop below, at file scope so that its
 * fast path can see them. Each is still decided lazily, in the loop, at the
 * moment it always was; s_wk_fast turns on once all of them have been decided
 * and every one is off. */
static int s_wk_sd = -1, s_wk_od = -1, s_wk_s1_2d = -1, s_wk_live = -1,
           s_wk_eng = -1, s_wk_fdbg = -1, s_wk_fast = 0;
static const char* s_wk_sg = (const char*)-1;
static u32 s_wk_vw = 1;

/* NV4097_GET_REPORT: (type << 24) | offset into the report area. Sample counts
 * are not measured, so a ZPASS query reports "visible" -- the conservative
 * answer; reading 0 tells the title every queried object is occluded. */
static void gcm_get_report(u32 v)
{
    /* rsx_process_method already wrote it into guest memory (rsx_report.c);
     * REPORT_EXACT=0 keeps this host-array path. */
    if (rsx_report_exact_on()) return;
    const u32 idx = (v & 0xFFFFFFu) / 16u;
    { static int rn = 0; if (rn++ < 6) printf("[GET_REPORT] type=%u idx=%u%c", v >> 24, idx, 10); }
    if (idx < CELL_GCM_MAX_REPORT_COUNT) {
        s_report_data[idx].timestamp = get_timestamp_ns();
        s_report_data[idx].value = (v >> 24) == 1u ? 0xFFFFu : 0u;
    }
}

/* The command processor's register file -- every method the walker decodes
 * lands here -- and what the walker's watchdogs remember from one pass to the
 * next. At file scope (they were the walker's function statics) so that the
 * GCM_ save-state section at the end of this file can capture them. */
static rsx_state s_rsx_state;
static int s_rsx_inited = 0;
static int s_catchup_run;               /* flips in a row that found the backlog (GCM_FIFO_CATCHUP_RUN) */
static int s_circle_burned;             /* passes in a row that burned the whole budget */
static u32 s_stuck_last = 0xFFFFFFFFu;  /* `get` after the last pass (stuck-get) */
static int s_stuck_n;                   /* passes in a row `get` did not move */
/* The title has been SEEN to overrun its ring: near-end recycling is on from
 * then on (see the recycle at the end of the walker). */
static int s_title_overran = 0;

static void gcm_rsx_process_fifo_unlocked(void)
{
    if (!s_wdbg.init) gcm_walker_dbg_init();
    s_wake.kind = GCM_WAKE_NONE;            /* running: nothing to poke about */
    { static unsigned _n = 0; static unsigned long long _t0 = 0;
      extern unsigned long long ps3_ms_now(void);
      _n++;
      if (s_wdbg.rate) {
          unsigned long long now = ps3_ms_now();
          if (_t0 == 0) _t0 = now;
          if (now - _t0 >= 2000) {
              fprintf(stderr, "[RATE] drains/sec=%.0f\n", _n * 1000.0 / (now - _t0));
              _n = 0; _t0 = now;
          }
      } }
    extern u32 g_rsx_last_reference;

    /* A statically-linked libgcm (PS3 firmware modules -- ps1_netemu) never calls
     * cellGcmSetupContext, so there is no CellGcmContextData EA to gate on: it gets
     * its ring through sys_rsx_context_allocate instead. The walk below only needs
     * `put` and the IO table, both of which the syscall layer fills; the one part
     * that does read the context (the ring-recycle heuristic) is separately guarded
     * by s_gcm_ctx_out_ea, which stays 0 on that path. */
    if (!s_gcm_context_ea && !s_gcm_syscall_mode) return;
    if (!s_rsx_inited) { rsx_state_init(&s_rsx_state); s_rsx_inited = 1; }

    /* Walk the FIFO exactly like the RSX: chase the guest-written `put` (an IO
     * offset in the control register), decoding method headers and following
     * JUMP/CALL/RET control words. The old linear drain copied context->current
     * onward and treated a JUMP as end-of-buffer -- fine for titles that write
     * one flat ring (cellmark), but PSL1GHT/Tiny3D immediately JUMPs into its
     * own command ring, so everything after the jump (including the reference
     * writes its waits spin on) silently never executed. */
    u32 put = vm_read32(GCM_CONTROL_GUEST_ADDR + 0);
    /* The words behind `put` were stored by another thread (the title, or the
     * recycle below) before it stored `put`. On x86 the hardware keeps loads
     * in order; on arm64 it does not, so without an acquire here the ring
     * word can be fetched before `put` was and come back stale -- the walker
     * then runs off the end of the previous frame's bytes until it meets a
     * word that is not a command, and parks there forever. */
    atomic_thread_fence(memory_order_acquire);

    /* GCM_CTXDBG=1: which context the title is actually driving. Ours is written
     * once at init; if the title repoints gCellGcmCurrentContext at a buffer of
     * its own, every field below moves with it and the FIFO the runtime walks
     * stops being the one the title fills. Reported on change, not per tick. */
    if (s_wdbg.ctxdbg && s_gcm_ctx_out_ea) {
        static u32 last_ptr = 0xFFFFFFFFu, last_cur = 0xFFFFFFFFu;
        u32 ptr = vm_read32(s_gcm_ctx_out_ea);
        u32 cur = ptr ? vm_read32(ptr + 0x8) : 0;
        if (ptr != last_ptr || cur != last_cur) {
            last_ptr = ptr; last_cur = cur;
            fprintf(stderr, "[CTX] gCellGcmCurrentContext@0x%08X -> 0x%08X  "
                    "begin=%08X end=%08X current=%08X callback=%08X  (ours=0x%08X)\n",
                    s_gcm_ctx_out_ea, ptr,
                    ptr ? vm_read32(ptr + 0x0) : 0, ptr ? vm_read32(ptr + 0x4) : 0,
                    cur, ptr ? vm_read32(ptr + 0xC) : 0, s_gcm_context_ea);
            fflush(stderr);
        }
    }

    u32 start_off = s_fifo_getoff;
    if (s_wdbg.draindbg) {
        static int n = 0;
        if (n++ % 60 == 0)
            printf("[DRAIN] getoff=%08X put=%08X ref=%08X ctx.current=%08X\n",
                   s_fifo_getoff, put, vm_read32(GCM_CONTROL_GUEST_ADDR + 8),
                   vm_read32(s_gcm_context_ea + 0x8));
    }

    /* GCM_SCANREF=1 (one-shot): list every NV406E_SET_REFERENCE actually
     * present in 0..put. "The title waits for a fence we never published" has
     * two very different causes -- we missed the command, or it was never
     * submitted -- and only a direct scan of the ring separates them. */
    { static int scanned = 0;
      if (!scanned && s_wdbg.scanref && put >= 0x19F0) { scanned = 1;
        unsigned found = 0;
        for (u32 io = 0; io + 8 <= put; io += 4) {
            u32 ea = gcm_io2ea(io); if (!ea) continue;
            u32 w = vm_read32(ea);
            if ((w & 0x1FFCu) == 0x0050u && (w >> 29) == 0) {
                u32 dea = gcm_io2ea(io + 4);
                fprintf(stderr, "[SCANREF] io=%08X w=%08X count=%u arg=%08X\n",
                        io, w, (w >> 18) & 0x7FFu, dea ? vm_read32(dea) : 0xDEADu);
                found++;
            }
        }
        fprintf(stderr, "[SCANREF] %u SET_REFERENCE in 0..%08X\n", found, put);
      } }

    /* GCM_FIFO_SNAP=N: dump N snapshots of the raw words at both ends of the
     * ring -- what `get` is about to decode, and what the title just wrote at
     * `put`. When get and put drift apart, the two windows say immediately
     * whether get is grinding through NOPs/garbage or the title is writing
     * somewhere get can never reach. The [FIFOSTEP] trace only ever fired on a
     * bad branch, which is exactly the case where the drift is silent. */
    { static int snap = -1;
      if (snap < 0) { const char* e = getenv("GCM_FIFO_SNAP"); snap = e ? atoi(e) : 0; }
      if (snap > 0 && put) {
          snap--;
          fprintf(stderr, "[SNAP] get=%08X put=%08X\n", s_fifo_getoff, put);
          for (int k = 0; k < 16; k++) {
              u32 gio = s_fifo_getoff + (u32)(k * 4), pio = put + (u32)(k * 4);
              u32 gea = gcm_io2ea(gio), pea = gcm_io2ea(pio);
              fprintf(stderr, "[SNAP]  get+%-3d io=%08X w=%08X   put+%-3d io=%08X w=%08X\n",
                      k * 4, gio, gea ? vm_read32(gea) : 0xDEADDEADu,
                      k * 4, pio, pea ? vm_read32(pea) : 0xDEADDEADu);
          }
          fflush(stderr);
      } }

    int budget = 0x100000;                    /* words per tick cap */
    /* GCM_DRAINDBG also reports WHY each pass stopped. A drain that ends far
     * short of `put` every tick is the signature of a FIFO that can never
     * catch up, and the reason is the whole diagnosis. */
    const char* why = "caught-up";
    u32 wake_ea = 0, wake_val = 0;        /* the word a "park" / "sema" stop waits on */
    while (s_fifo_getoff != put && budget-- > 0) {
        if (s_park_off != 0xFFFFFFFFu && s_fifo_getoff != s_park_off) {
            /* `get` moved off the park: the title patched it. GCM_PARKLOG=1
             * prints how long each park really stood. */
            { static int pl = -1; if (pl < 0) pl = getenv("GCM_PARKLOG") ? 1 : 0;
              if (pl) fprintf(stderr, "[park] io=0x%08X patched after %llu ms\n",
                              s_park_off, (unsigned long long)(GetTickCount64() - s_park_t0)); }
            s_park_off = 0xFFFFFFFFu;
        }
        u32 ea = gcm_io2ea(s_fifo_getoff);
        if (!ea) {
            /* get is sitting on an IO offset with no mapping -- the title
             * branched into a region and then unmapped it, or the offset was
             * never valid. Breaking silently (what this did) leaves get stuck
             * there FOREVER: it can never reach put, the FIFO stops draining,
             * no fences publish, and anything waiting on ctrl->ref hangs with
             * nothing logged. Resynchronise to put instead. Commands between
             * here and put are lost, which is bad, but a permanently dead FIFO
             * is worse -- and now it says so. */
            static u32 last_bad; static int n;
            if (s_fifo_getoff != last_bad || n < 4) {
                last_bad = s_fifo_getoff;
                if (n++ < 16)
                    fprintf(stderr, "[cellGcmSys] FIFO get=0x%08X has no IO "
                            "mapping -- resyncing to put=0x%08X\n",
                            s_fifo_getoff, put);
            }
            s_fifo_getoff = put;
            s_acq_pos = 0xFFFFFFFFu;
            why = "no-io-mapping";
            break;
        }
        u32 w = vm_read32(ea);
        /* Only remember offsets BELOW put -- those are positions in the
         * ring the title is writing. A park in another region is where the
         * walker gave up, not how far it got through the ring. */
        if (s_fifo_getoff < put) s_last_ring_off = s_fifo_getoff + 4;
        /* The decode trace is read by gcm_fifo_dump_around alone, and that
         * prints only under GCM_RECDBG. */
        if (s_wdbg.recdbg) {
            s_tr_off[s_tr_i % GCM_TRACE_N] = s_fifo_getoff;
            s_tr_w[s_tr_i % GCM_TRACE_N] = w;
            s_tr_i++;
        }
        u32 type = w >> 29;

        if ((w & 0xFFFF0000u) == 0xFEAD0000u) {
            /* lv1 driver flip: statically-linked libgcm cellGcmSetFlip writes
             * this word into the FIFO instead of calling any import. Fire the
             * flip (status/count/handler) and STOP this drain so the ticker's
             * flip-gated present shows exactly the completed frame -- draining
             * on would mix the next frame's head into the batch (wave: every
             * frame split across 4 presents, layout flashing/zooming). */
            extern s32 cellGcmSetFlipCommand(u32 bufferId);
            s_fifo_getoff += 4;
            /* Count the flip WORDS the title actually writes into the FIFO,
             * separately from the presents that result. When a title stops
             * appearing on screen the first question is which side stopped:
             * this counter still climbing while presents do not is a runtime
             * problem, both stopping together is the guest's. */
            { static unsigned long long flips = 0; static int dbg = -1;
              if (dbg < 0) dbg = getenv("GCM_FLIPCOUNT") ? 1 : 0;
              ++flips;
              if (dbg && (flips <= 8ull || (flips % 200ull) == 0))
                  fprintf(stderr, "[flipword] %llu FIFO flip words decoded%c",
                          flips, 10); }
            rsx_report_idle("flip");     /* REPORT_PRECISE: owed reports before the flip */
            if ((w & 0xFFFFFF00u) == GCM_FLIP_MARKER) {
                /* Queued by _cellGcmSetFlipCommand, which already did the
                 * guest-visible half of the request. */
                s_current_display_buffer_id = w & 7u;
                s_flip_pending = 1;
                s_flip_request_count++;
                if (g_ftr_on) g_ftr_walk_n++;    /* FRAME_TRACE: this request reached */
            } else {
                gcm_flip_walker(w & 0xFFu);      /* at its place in the stream: ordered */
            }
            { void (*fn)(unsigned) = g_gcm_flip_note; if (fn) fn(s_flip_request_count); }   /* PASSLOG */
            /* ...unless the FIFO is badly backlogged. One flip per drain is
             * right while `get` is keeping up with `put`; when it is megabytes
             * behind it is a deadlock, because the title's ring can only be
             * reclaimed as `get` advances. VF5 submits ~5x faster than one
             * flip per drain consumes, so its 4 MB ring fills, its own
             * buffer-full callback can never free space, and AMGL prints
             * "Command Buffer Overflow" forever. Past the threshold keep
             * draining -- the intermediate presents are frames we are too far
             * behind to show anyway. No-op for a title that is keeping up.
             * GCM_FIFO_CATCHUP_RUN=<k> (default 1 = as before): catch up only
             * at the k-th flip in a row that finds the backlog, so a title that
             * is now and then a frame ahead (inFamous 2's walker runs a frame
             * behind the PPU, and every ~1.7 s the next frame's head is past
             * 64 KB when the walker reaches the flip) keeps every frame instead
             * of losing one; a title that stays behind still catches up. */
            { static int run_need = -1;
              if (run_need < 0) { const char* e = getenv("GCM_FIFO_CATCHUP_RUN");
                                  run_need = (e && *e) ? atoi(e) : 1; if (run_need < 1) run_need = 1; }
              const int behind = put >= s_fifo_getoff && put - s_fifo_getoff >= GCM_FIFO_CATCHUP_BYTES;
              if (g_ftr_on && put >= s_fifo_getoff && put - s_fifo_getoff > g_ftr_backlog_max)
                  g_ftr_backlog_max = put - s_fifo_getoff;      /* FRAME_TRACE */
              s_catchup_run = behind ? s_catchup_run + 1 : 0;
              if (!behind || s_catchup_run < run_need) { why = "flip"; break; }
              if (g_ftr_on) g_ftr_fifo_catchup++; }          /* this frame will not be presented */
            continue;
        }

        if (type == 1) {                       /* JUMP: 0x20000000 | offset */
            rsx_vemit_sync();
            { static int _rd = -1; if (_rd < 0) _rd = getenv("GCM_RECDBG") ? 1 : 0;
              if (_rd) fprintf(stderr, "[JMP] %08X -> %08X (put=%08X)\n",
                               s_fifo_getoff, w & 0x1FFFFFFCu, put); }
            { u32 tgt = w & 0x1FFFFFFCu;
              if (!gcm_io2ea(tgt)) { gcm_fifo_bad_branch("JUMP", tgt, w); gcm_fifo_dump_around(s_fifo_getoff); gcm_fifo_resync_why("unmapped-JUMP", &s_fifo_getoff, put); break; }
              /* A JUMP to its own address is the "park the RSX here" idiom:
               * the title leaves it at the write head so the GPU stops if it
               * catches up, and overwrites it when the next segment is
               * appended. Taking it re-reads the same word forever -- 38.8 M
               * times in one Twisted Metal run, which is the drain burning the
               * CPU the guest needs. Stop this pass instead; the next one
               * re-reads the word, so a patched jump is still followed. */
              if (tgt == s_fifo_getoff) {
                  /* Parked. If the title has meanwhile moved `put` somewhere
                   * else, it may have switched to its other segment and left
                   * this park standing (Twisted Metal: it only patches a park
                   * when it reuses that block) -- waiting for a patch that will
                   * not come freezes the FIFO, so follow the write head.
                   *
                   * But a park is also how a title waits for a command buffer
                   * that is still being BUILT: inFamous 2 jumps into a side
                   * buffer (IO 0x529xxx) that ends in a self-jump, and patches
                   * it once the rest is ready -- with `put` back in its main
                   * ring all along. Resyncing at once threw away the rest of
                   * that frame, including the RSX label write (0x20000850) its
                   * SPU-lighting kicker waits on, and the game stopped flipping
                   * for good. So only give up on a park after it has stood for
                   * GCM_PARK_GRACE_MS (default 3000); every pass re-reads the
                   * word, so a patch inside the grace is followed. */
                  if (put != s_fifo_getoff) {
                      static long s_grace = -1;
                      if (s_grace < 0) { const char* e = getenv("GCM_PARK_GRACE_MS");
                                         s_grace = e ? atol(e) : 3000; }
                      ULONGLONG now = GetTickCount64();
                      if (s_park_off != s_fifo_getoff) { s_park_off = s_fifo_getoff; s_park_t0 = now; }
                      if ((long)(now - s_park_t0) >= s_grace) {
                          gcm_fifo_dump_around(s_fifo_getoff);
                          gcm_fifo_resync_why("jump-park", &s_fifo_getoff, put);
                          s_park_off = 0xFFFFFFFFu;
                      } else { why = "park"; wake_ea = ea; wake_val = w; }
                  }
                  break;
              }
              s_fifo_getoff = tgt; }
            continue;
        }
        if ((w & 3) == 2) {                    /* CALL: offset | 2 */
            rsx_vemit_sync();
            { u32 tgt = w & 0x1FFFFFFCu;
              if (!gcm_io2ea(tgt)) { gcm_fifo_bad_branch("CALL", tgt, w); gcm_fifo_resync_why("unmapped-CALL", &s_fifo_getoff, put); break; }
              s_fifo_calloff = s_fifo_getoff + 4;
              s_fifo_getoff  = tgt; }
            continue;
        }
        if (w == 0x00020000u) {                /* RET */
            rsx_vemit_sync();
            s_fifo_getoff = s_fifo_calloff;
            s_fifo_calloff = 0;
            continue;
        }
        if (type == 0 || type == 2) {          /* method (incrementing / NI) */
            u32 count  = (w >> 18) & 0x7FF;
            u32 method = w & 0x1FFCu;
            u32 subch  = (w >> 13) & 7;
            {   /* a sync point for the converted-vertex cache (rsx_vertex_fetch.h rsx_vemit_sync): another
                 * subchannel (copies, blits), the NV406E methods (reference, semaphores), labels, reports, and
                 * the driver range */
                const u32 mlast = (type == 0) ? method + 4u * (count ? count - 1u : 0u) : method;
                if (subch || method < 0x100u || method >= 0xE000u ||
                    (method <= 0x1D74u && mlast >= 0x1D6Cu) || (method <= 0x1800u && mlast >= 0x1800u))
                    rsx_vemit_sync();
            }
            /* TCONST_FIFO=1: how the title actually streams vertex constants.
             * NV4097_SET_TRANSFORM_CONSTANT is a 32-register window; if a block
             * arrives NON-INCREMENTING then every dword carries the same method
             * and any handler that derives the constant slot from the method
             * offset writes them all on top of each other. */
            { static int tf = -1;
              if (tf < 0) { const char* e = getenv("TCONST_FIFO"); tf = e ? atoi(e) : 0; }
              if (tf && subch == 0) {
                  static u32 hist[2048]; static u32 tot[2048]; static int dumped = 0;
                  u32 mi = (method >> 2) & 2047;
                  hist[mi]++; tot[mi] += count;
                  static u64 seen = 0;
                  if (++seen == 200000ull && !dumped) { dumped = 1;
                      fprintf(stderr, "[TCFIFO] method histogram (blocks, dwords):%c", 10);
                      for (u32 k = 0; k < 2048; k++) if (hist[k])
                          fprintf(stderr, "[TCFIFO]   0x%04X  %8u blocks %10u dwords%c",
                                  k << 2, hist[k], tot[k], 10);
                  }
              } }
            /* NV406E semaphore: OFFSET(0x64) / ACQUIRE(0x68) / RELEASE(0x6C).
             *
             * These were falling through to rsx_process_method as "unknown method" --
             * i.e. no-ops. A title that syncs with cellGcmSetFlipCommandWithWaitLabel and
             * cellGcmGetLabelAddress (Twisted Metal does both) then waits on a label the
             * RSX is supposed to write and never sees it move, so it never appends its
             * next FIFO segment and the GPU sits on a park forever.
             *
             * RELEASE writes the value; ACQUIRE stops this drain pass without consuming
             * the method, so the next pass re-reads it -- which is what the hardware does
             * while it waits. Semaphore offsets index the same label window
             * cellGcmGetLabelAddress hands out. */
            if (subch == 0 && (method == 0x64u || method == 0x68u || method == 0x6Cu)) {
                int sem_blocked = 0;
                for (u32 i = 0; i < count; i++) {
                    u32 dea = gcm_io2ea(s_fifo_getoff + 4 + i * 4);
                    if (!dea) break;
                    u32 m = (type == 0) ? method + i * 4 : method;
                    u32 v = vm_read32(dea);
                    u32 la = GCM_LABEL_GUEST_BASE + (s_sema_offset & 0xFFFFu);
                    { static int sn = 0; if (s_wdbg.recdbg && sn++ < 12)
                        fprintf(stderr, "[SEMA] m=0x%02X v=0x%08X off=0x%X\n", m, v, s_sema_offset); }
                    /* SEMA_TRACE=<n>: the first n acquires/releases (then every
                     * 256th acquire) with the label's value at that moment. */
                    { static int st = -1; static unsigned long na = 0, nl = 0;
                      if (st < 0) { const char* e = getenv("SEMA_TRACE"); st = e ? atoi(e) : 0; }
                      if (st && m == 0x68u) { na++;
                          if (na <= (unsigned long)st || (na & 255ul) == 0)
                              fprintf(stderr, "[SEMTR] acquire #%lu off=0x%X want=0x%X have=0x%X%c",
                                      na, s_sema_offset, v, vm_read32(la), 10); }
                      if (st && m == 0x6Cu && nl++ < (unsigned long)st)
                          fprintf(stderr, "[SEMTR] release off=0x%X val=0x%X%c", s_sema_offset, v, 10); }
                    if (m == 0x6Cu) rsx_report_sync("semaphore");   /* reports before the release land first */
                    if (m == 0x64u)      s_sema_offset = v;
                    else if (m == 0x6Cu) { vm_write32(la, v); wev_note(WEV_SRC_RSX, la, 4u); }
                    else if (m == 0x68u) {
            /* ACQUIRE waits, as the hardware does, but not forever: the drain
             * stops here and re-reads the label on later passes until it holds
             * the value or GCM_SEMA_ACQUIRE=<ms> (default 1500) runs out; then
             * the method is skipped as before. 0 never waits, -1 waits for good.
             * inFamous 2's SPU jobs release two labels the RSX acquires every
             * frame (0x890: its SPU lighting buffer, which the sun pass then
             * samples; 0x870) -- skipped, the sun pass read the buffer before
             * the SPU had written it: raw normals decoded as light, white and
             * red frames. An unbounded wait wedges the title's first frame,
             * whose producer only comes later, hence the bound. */
            static long tmo = -2;
            if (tmo == -2) { const char* e = getenv("GCM_SEMA_ACQUIRE"); tmo = e ? atol(e) : 1500; }
            static unsigned long n_wait, n_tmo, n_imm; static unsigned long long t_sum, t_max;
            extern unsigned long long ps3_ms_now(void);
            const int ok = vm_read32(la) == v;
            if (!ok && tmo != 0) {
                const unsigned long long now = ps3_ms_now();
                if (s_acq_pos != s_fifo_getoff) { s_acq_pos = s_fifo_getoff; s_acq_t0 = now; }
                if (tmo < 0 || now - s_acq_t0 < (unsigned long long)tmo) {
                    sem_blocked = 1; wake_ea = la; wake_val = v; break; }
                n_tmo++;
                if (n_tmo <= 8 || (n_tmo & 255ul) == 0)
                    fprintf(stderr, "[SEMA] acquire off=0x%X want=0x%X have=0x%X: gave up after %lld ms (#%lu)%c",
                            s_sema_offset, v, vm_read32(la), (long long)(now - s_acq_t0), n_tmo, 10);
            } else if (ok && s_acq_pos == s_fifo_getoff) {
                const unsigned long long w = ps3_ms_now() - s_acq_t0;
                n_wait++; t_sum += w; if (w > t_max) t_max = w;
                { static int st = -1; static unsigned long ns = 0;
                  if (st < 0) { const char* e = getenv("SEMA_TRACE"); st = e ? atoi(e) : 0; }
                  if (st && ns++ < (unsigned long)st)
                      fprintf(stderr, "[SEMTR] satisfied off=0x%X val=0x%X after %llu ms%c",
                              s_sema_offset, v, w, 10); }
                if ((n_wait & 127ul) == 0)
                    fprintf(stderr, "[SEMA] %lu waits satisfied (avg %llu ms, max %llu ms), %lu immediate, %lu timed out%c",
                            n_wait, t_sum / n_wait, t_max, n_imm, n_tmo, 10);
            } else if (ok) n_imm++;
            s_acq_pos = 0xFFFFFFFFu;
        }
                }
                if (sem_blocked) { why = "sema"; break; }
                s_fifo_getoff += 4 + count * 4;
                continue;
            }
            /* TCONST_PKT=<n>: the first n packets that write transform
             * constants (LOAD 0x1EFC .. 0x1F7C): increment mode, start, count.
             * TCONST_PKT_SKIP=<k> skips the first k such packets. */
            { static int tp = -1; static long tk = 0; static long tn = 0, tni = 0;
              if (tp < 0) { const char* e = getenv("TCONST_PKT"); tp = e ? atoi(e) : 0;
                            const char* k = getenv("TCONST_PKT_SKIP"); tk = k ? atol(k) : 0; }
              const u32 cm = method & 0x1FFCu;
              if (tp > 0 && subch == 0 && cm >= 0x1EFCu && cm < 0x1F80u) {
                  tn++; if (type != 0) tni++;
                  if (tk > 0) tk--;
                  else if (tp > 0) { tp--;
                      u32 d0 = 0, d1 = 0; u32 a0 = gcm_io2ea(s_fifo_getoff + 4), a1 = gcm_io2ea(s_fifo_getoff + 8);
                      if (a0) d0 = vm_read32(a0); if (a1 && count > 1) d1 = vm_read32(a1);
                      fprintf(stderr, "[TCPKT] %s method=0x%04X count=%u w0=0x%08X w1=0x%08X (pkts %ld, non-inc %ld)\n",
                              type == 0 ? "inc" : "NONINC", cm, count, d0, d1, tn, tni); } } }
            /* Fast path: the loop below with every per-word switch off
             * (s_wk_fast) and subchannels 0..5 -- subchannel 0 (and 1 unless
             * GCM_SUBCH1_2D) to rsx_process_method, the rest to the 2D
             * engines. 6 and 7 always take the loop: 7 carries USER_CMD, and
             * the driver methods it tests for (0xE920.., 0xEB00..) are
             * (subch << 13) | m with subch 7, or 6 with m >= 0x2000, which a
             * long incrementing packet on 6 reaches. Word for word this does
             * what the loop does -- each data word read right before it is
             * handled, SET_REFERENCE queueing its fence, GET_REPORT filling
             * its slot, a word without an IO mapping ending the packet --
             * minus the dozen switch tests per word, and it translates IO to
             * EA once per 1 MB IO page instead of once per word (inside a page
             * the translation is a constant offset). */
            if (s_wk_fast && subch < 6) {
                const int is3d = subch == 0 || (subch == 1 && !s_wk_s1_2d);
                u32 i = 0;
                while (i < count) {
                    const u32 io = s_fifo_getoff + 4 + i * 4;
                    const u32 dea0 = gcm_io2ea(io);
                    if (!dea0) break;
                    /* the words that start in this IO page (>= 1, even unaligned) */
                    u32 run = (0x100000u - (io & 0xFFFFFu) + 3u) >> 2;
                    if (run > count - i) run = count - i;
                    if (is3d) {
                        for (u32 k = 0; k < run; ) {
                            const u32 m = (type == 0) ? method + i * 4 : method;
                            if ((u32)(m - 0x1F00u) < 0x80u) {
                                /* transform constants, the bulk of a frame:
                                 * the words up to the end of the 32-register
                                 * window in one call (none of them is 0x50 or
                                 * 0x1800) */
                                u32 nk = type == 0 ? (0x1F80u - m) >> 2 : run - k;
                                if (nk > run - k) nk = run - k;
                                rsx_transform_constants_be(&s_rsx_state, m, type == 0 ? 4u : 0u,
                                                           vm_base + dea0 + k * 4, nk);
                                k += nk; i += nk;
                                continue;
                            }
                            rsx_process_method(&s_rsx_state, m, vm_read32(dea0 + k * 4));
                            if (m == 0x50) gcm_ref_push_at(g_rsx_last_reference, s_fifo_getoff);
                            if (m == 0x1800) gcm_get_report(vm_read32(dea0 + k * 4));
                            k++; i++;
                        }
                    } else {
                        for (u32 k = 0; k < run; k++, i++) {
                            const u32 m = (type == 0) ? method + i * 4 : method;
                            gcm_2d_method(subch, m, vm_read32(dea0 + k * 4));
                        }
                    }
                }
                s_fifo_getoff += 4 + count * 4;
                continue;
            }
            for (u32 i = 0; i < count; i++) {
                u32 dea = gcm_io2ea(s_fifo_getoff + 4 + i * 4);
                if (!dea) break;
                u32 m = (type == 0) ? method + i * 4 : method;
                /* GCM_SET_USER_COMMAND is method 0xEB00, which this decode
                 * splits into subchannel 7 / method 0x0B00 -- so it was landing
                 * in the 2D engine path and being dropped as unrecognised. It
                 * is not a 2D method at all: it tells the RSX to raise a
                 * USER_CMD interrupt, which is what ps1_netemu's flip path
                 * blocks on. */
                { static unsigned long s7 = 0;
                  if (s_wk_sd < 0) s_wk_sd = getenv("GCM_SUBCH7") ? 1 : 0;
                  if (s_wk_sd && subch == 7 && (s7++ < 16))
                      fprintf(stderr, "[subch7] method=0x%04X data=0x%08X\n",
                              m, vm_read32(dea)); }
                if (subch == 7 && m == 0x0B00u) {
                    extern void rsx_raise_user_cmd(u32 arg);
                    rsx_raise_user_cmd(vm_read32(dea));
                    continue;
                }
                /* GCM_SUBCH1_3D=1: treat subchannel 1 as the 3D object too.
                 * The title issues NV4097 methods on it -- 0x1A80..0x1AC0 is
                 * SET_TEXTURE_OFFSET for units 4-6 -- and the 2D path silently
                 * discards whatever it does not recognise, so that state never
                 * reaches the renderer. SET_OBJECT binds are not tracked, which
                 * is what makes the subchannel-to-engine mapping a guess. */
                /* GCM_OBJDBG=1: log every SET_OBJECT (method 0). The handle a
                 * title binds to a subchannel is what says which engine that
                 * subchannel drives; comparing subchannel 1 against subchannel 0
                 * turns the routing below from a guess into a reading. */
                { if (s_wk_od < 0) { const char* e = getenv("GCM_OBJDBG"); s_wk_od = e ? 1 : 0; }
                  if (s_wk_od && m == 0) {
                      static unsigned seen[8]; static int have[8];
                      const unsigned h = vm_read32(dea);
                      if (subch < 8 && (!have[subch] || seen[subch] != h)) {
                          have[subch] = 1; seen[subch] = h;
                          printf("[GCM-OBJ] subch=%u SET_OBJECT handle=0x%08X%c",
                                 subch, h, 10); fflush(stdout);
                      } } }
                /* The subchannel is a binding slot, not an engine selector: a
                 * title may bind NV4097 to something other than subchannel 0.
                 * Twisted Metal uses subchannel 1, and caner (canersaka) hit
                 * the same thing in Yakuza Dead Souls, where SPU-built command
                 * lists bind NV4097 elsewhere -- his rsx_live_draw.c masks the
                 * subchannel out of the method for exactly this reason.
                 *
                 * gcm_2d_method only ever handles subchannels 2..7 (NV3062,
                 * NV308A/NV309E, NV3089), so anything arriving on 1 was being
                 * dropped on the floor -- for this title that included
                 * SET_SHADER_PROGRAM, leaving one stale fragment program bound
                 * for every draw in the game. Treat the subchannels the 2D path
                 * does not claim as 3D. GCM_SUBCH1_2D=1 restores the old split.
                 */
                if (s_wk_s1_2d < 0) { const char* e = getenv("GCM_SUBCH1_2D"); s_wk_s1_2d = e ? atoi(e) : 0; }
                const int s1_2d = s_wk_s1_2d;
                /* GCM_SUBCH_GATE=<file>: while <file> exists, log every method on a
                 * non-zero subchannel -- what each binding slot actually carries. */
                { static unsigned poll; static int open_g;
                  if (s_wk_sg == (const char*)-1) s_wk_sg = getenv("GCM_SUBCH_GATE");
                  const char* sg = s_wk_sg;
                  const u32 cm3 = m & 0x1FFCu;
                  /* GCM_VAL_WATCH=<hex>: every FIFO word carrying that value, any method. */
                  { if (s_wk_vw == 1) { const char* e = getenv("GCM_VAL_WATCH"); s_wk_vw = e ? (u32)strtoul(e, 0, 16) : 0; }
                    const u32 vw = s_wk_vw;
                    if (vw && vm_read32(dea) == vw) {
                        static int vn; if (vn++ < 64)
                            printf("[valwatch] subch=%u method=0x%04X = 0x%08X get=0x%X%c", subch, m, vw, s_fifo_getoff, 10);
                    } }
                  /* ...and surface offsets (colour 0x210/0x218/0x288/0x28C, zeta 0x214) and texture 1 offset */
                  if (sg && !subch && (cm3 == 0x210 || cm3 == 0x214 || cm3 == 0x218 || cm3 == 0x288 || cm3 == 0x28C ||
                                       cm3 == 0x1A20)) {
                      if ((poll++ & 255u) == 0) { FILE* g = fopen(sg, "rb"); open_g = g != NULL; if (g) fclose(g); }
                      if (open_g) printf("[surfreg] 0x%04X = 0x%08X%c", cm3, vm_read32(dea), 10);
                  }
                  if (sg && subch) {
                      if ((poll++ & 255u) == 0) { FILE* g = fopen(sg, "rb"); open_g = g != NULL; if (g) fclose(g); }
                      if (open_g) printf("[subch] %u 0x%04X = 0x%08X%c", subch, m, vm_read32(dea), 10);
                  } }
                /* Mirror the whole method stream into the live NV4097->D3D12
                 * engine (caner / canersaka). Inert unless RSX_LIVE_DRAW is set.
                 * It wants the raw method with its subchannel bits -- it
                 * canonicalises with & 0x1FFC itself. */
                { if (s_wk_live < 0) s_wk_live = rsx_live_draw_enabled();
                  if (s_wk_live) rsx_live_draw_method((subch << 13) | m, vm_read32(dea)); }

                /* And into the platform-neutral register-file draw engine,
                 * which is the macOS path under PS3RECOMP_RSX_ENGINE=dispatch.
                 * It wants the raw method with its subchannel bits for the
                 * same reason the live engine does, and masks them itself. */
                { if (s_wk_eng < 0) s_wk_eng = rsx_draw_engine_enabled();
                  if (s_wk_eng) rsx_draw_engine_method((subch << 13) | m, vm_read32(dea)); }

                /* RSX_LIVE_FEED_DBG=1: what the FIFO actually carries. Counted
                 * for any run, live engine or not, so the method stream and the
                 * backend's draw callbacks can be compared in one measurement. */
                { if (s_wk_fdbg < 0) s_wk_fdbg = getenv("RSX_LIVE_FEED_DBG") ? 1 : 0;
                  const int fdbg = s_wk_fdbg;
                  if (fdbg) {
                      static long long n_be = 0, n_va = 0, n_ia = 0, tick = 0;
                      const u32 cm = m & 0x1FFCu;
                      if      (cm == 0x1808u) n_be++;
                      else if (cm == 0x1814u) n_va++;
                      else if (cm == 0x1824u) n_ia++;
                      if (((++tick) % 200000) == 0)
                          printf("[feed] begin_end=%lld draw_arrays=%lld draw_index=%lld\n",
                                 n_be, n_va, n_ia), fflush(stdout);
                  } }
                /* Every switch above is decided now: the fast path takes
                 * over from the next packet on if none of them is set. */
                if (!s_wk_fast)
                    s_wk_fast = !(s_wk_sd || s_wk_od || s_wk_sg || s_wk_vw ||
                                  s_wk_live || s_wk_eng || s_wk_fdbg);

                /* Driver methods (0xE9xx, 0xEBxx) occupy bits 2-15 of the
                 * FIFO word; the standard 11-bit extraction (w & 0x1FFC)
                 * truncates them.  Reconstruct the full address the same way
                 * the draw-engine call above does. */
                { const u32 mfull = (subch << 13) | m;
                if (mfull == 0xEB00u || mfull == 0xEB04u) {
                    rsx_report_idle("user command");
                    cellGcmQueueUserCommand(vm_read32(dea));
                } else if (mfull == 0xE920u || mfull == 0xE924u) {
                    rsx_report_idle("flip");
                    /* GCM_FLIPCOUNT: flips that arrive in FIFO order (the
                     * method), as opposed to call-time requests. */
                    { static int dbg = -1; static unsigned long long n = 0;
                      if (dbg < 0) dbg = getenv("GCM_FLIPCOUNT") ? 1 : 0;
                      if (dbg && (++n <= 8ull || (n % 100ull) == 0))
                          fprintf(stderr, "[flipfifo] %llu FLIP_HEAD methods%c", n, 10); }
                    gcm_flip_walker(vm_read32(dea) & 7u);   /* at its place in the stream: ordered */
                    { void (*fn)(unsigned) = g_gcm_flip_note; if (fn) fn(s_flip_request_count); }   /* PASSLOG */
                } else if (subch == 0 || (subch == 1 && !s1_2d)) {
                    rsx_process_method(&s_rsx_state, m, vm_read32(dea));
                    /* NV406E_SET_REFERENCE: queue the fence value for PACED
                     * publication (gcm_ref_publish below) instead of letting a
                     * later fence in the same batch overwrite it. */
                    if (m == 0x50) gcm_ref_push_at(g_rsx_last_reference, s_fifo_getoff);
                    /* NV4097_GET_REPORT: (type << 24) | offset into the report
                     * area. Sample counts are not measured, so a ZPASS query
                     * reports "visible" -- the conservative answer; reading 0
                     * tells the title every queried object is occluded. */
                    if (m == 0x1800) gcm_get_report(vm_read32(dea));
                } else
                    gcm_2d_method(subch, m, vm_read32(dea));
                }
            }
            s_fifo_getoff += 4 + count * 4;
            continue;
        }
        { static int _uw = 0; if (_uw++ < 16 && getenv("RTT_DUMP"))
            fprintf(stderr, "[FIFOUW] unknown word 0x%08X at getoff 0x%X\n", w, s_fifo_getoff); }
        s_fifo_getoff += 4;                    /* unknown word: skip */
    }

    /* Walker watchdog. Everything above recovers from a *recognised* stall --
     * a branch we cannot take, a park the title abandoned. A walker that stops
     * for any other reason simply freezes `get` for the rest of the run and
     * nothing renders again, and which of those happens is a race, so the same
     * boot renders one time in five. If `get` has not moved across several
     * passes while `put` is somewhere else, there is work the walker will
     * never reach: resynchronise to the write head. Same trade as the
     * unmapped-get path -- commands are lost, the FIFO lives. */
    /* The stuck-detector above only fires when `get` stops MOVING. A walker
     * going in circles moves plenty -- it just never arrives. Twisted Metal
     * and flOw both write one ring and their JUMPs lead to `put`; VF5 does
     * not. AMGL leaves libgcm's default ring at IO 0 parked on its own JUMP
     * loop and drives the RSX from a second buffer it mapped at IO 0xA00000,
     * so the walker circulates the default ring forever, `get` never reaches
     * `put`, the title's ring is never reclaimed, and AMGL prints "Command
     * Buffer Overflow" until it runs off the end of its own mapping.
     *
     * A drain that burns its ENTIRE word budget without arriving is that
     * signature: no legitimate frame leaves a million words pending, and a
     * genuine burst clears within a tick or two. Circling does not, so
     * require several passes in a row before following the write head.
     *
     * ponytail: consecutive-budget-burn is a heuristic, not a proof. The real
     * fix is knowing which buffer the RSX is bound to -- that needs the
     * SetQueueHandler / context-switch path modelled, not a walker rule. */
    { static int passes = -1;
      if (passes < 0) { const char* e = getenv("GCM_FIFO_CIRCLE_PASSES");
                        passes = e ? atoi(e) : 4; }
      if (passes && budget <= 0 && s_fifo_getoff != put) {
          if (++s_circle_burned >= passes) {
              static int n = 0;
              if (n++ < 8)
                  fprintf(stderr, "[cellGcmSys] FIFO walker circling (get=0x%08X, "
                          "put=0x%08X, full budget burned x%d) -- following the "
                          "write head\n", s_fifo_getoff, put, s_circle_burned);
              gcm_fifo_resync_why("circling", &s_fifo_getoff, put);
              s_circle_burned = 0;
          }
      } else s_circle_burned = 0; }

    {
      /* A park still inside its grace (the JUMP handler above set why="park")
       * is a deliberate wait for the title to patch the jump, not a stall --
       * the park's own grace decides when to give up on it. A semaphore
       * acquire likewise ("sema": its own timeout bounds it); resyncing there
       * skipped the rest of the frame, flip and labels included, and the
       * title waited for them for good. */
      if (why && why[0] == 'p' && why[1] == 'a' && why[2] == 'r') s_stuck_n = 0;
      else if (why && why[0] == 's' && why[1] == 'e' && why[2] == 'm') s_stuck_n = 0;
      else if (s_fifo_getoff == s_stuck_last && s_fifo_getoff != put) {
          if (++s_stuck_n >= 8) { gcm_fifo_dump_around(s_fifo_getoff);
                                  gcm_fifo_resync_why("stuck-get", &s_fifo_getoff, put); s_stuck_n = 0; }
      } else { s_stuck_n = 0; s_stuck_last = s_fifo_getoff; } }

    /* Publish progress: get chases put; ref advances at most ONE queued fence
     * per tick (gcm_ref_push/gcm_ref_publish_one above) so every SET_REFERENCE
     * value stays observable to equality-waiters. The wrap recycle path polls
     * the drained EA. */
    if (s_wdbg.draindbg) {
        static int n2 = 0;
        if (n2++ % 60 == 0)
            fprintf(stderr, "[DRAINEND] %s: %08X -> %08X (%u bytes), put=%08X\n",
                    why, start_off, s_fifo_getoff, s_fifo_getoff - start_off, put);
    }
    /* Recycle the TITLE'S OWN command buffer when its callback will not.
     *
     * gCellGcmCurrentContext points at the title's context, not the one
     * cellGcmInit handed back: Virtua Fighter 5's is a 512 KB ring at EA
     * 0x4AE00000, and the buffer-full callback AMGL installs (0x006A8030) only
     * prints "[AMGL]:[ERROR] Command Buffer Overflow!" and returns 0 -- which
     * libgcm's gcmReserve reads as "retry", so the title writes straight past
     * `end` into unmapped memory and never renders again.
     *
     * Hardware never reaches that state because the ring is recycled once the
     * RSX has consumed it. Do the same here, on the title's context, and only
     * when it is provably safe: the walker has drained everything the title
     * submitted (get == put) and `current` is within one reserve of `end`.
     * A title whose own callback recycles never reaches that state, so this is
     * inert for every port that works today.
     *
     * ponytail: append the JUMP at `current` the way the SDK's own callback
     * does, rather than tracking a second copy of the ring's geometry. */
    if (s_gcm_ctx_out_ea) {
        u32 ctx = vm_read32(s_gcm_ctx_out_ea);
        u32 begin = ctx ? vm_read32(ctx + 0x0) : 0;
        u32 end   = ctx ? vm_read32(ctx + 0x4) : 0;
        u32 cur   = ctx ? vm_read32(ctx + 0x8) : 0;
        /* `get == put` -- a fully drained FIFO -- was too strict. It holds
         * while a title is only clearing, and stops holding the moment its SPU
         * work starts producing real command volume: the walker then always has
         * a backlog, the recycle never fires, and the ring overflows again.
         * That is exactly where Virtua Fighter 5 stalls once its "SPU Delegate"
         * group starts feeding the renderer.
         *
         * Hardware does not need a drained FIFO either -- only that the bytes
         * about to be overwritten have already been read. So require the walker
         * to be a margin PAST `begin` instead: the head of the ring is consumed,
         * which is the region the guest is about to write. */
        u32 io_begin_chk = begin ? gcm_ea2io(begin) : 0xFFFFFFFFu;
        int head_consumed =
            (io_begin_chk != 0xFFFFFFFFu) &&
            (s_fifo_getoff == put ||
             (s_fifo_getoff > io_begin_chk &&
              s_fifo_getoff - io_begin_chk >= GCM_RECYCLE_MARGIN));
        /* Already overrun. gcmReserve writes past `end` when its callback
         * declines to recycle (AMGL's only prints), and once the guest is out
         * there the walker follows into memory that is not the ring: `get`
         * stops advancing, head_consumed can never become true again, and the
         * title is wedged for good -- which is exactly where Virtua Fighter 5
         * stops, at the same flip every run however long it is left.
         *
         * There is nothing left to protect at that point. Recycling loses
         * whatever was written past the end; not recycling loses the rest of
         * the run. */
        /* A pass that stopped at a flip has a backlog on purpose (the next
         * frame), and teleporting `get` to `begin` would drop it -- fence
         * writes included, so the title then waits on a reference that never
         * comes (The Simpsons Arcade Game froze at its 4th recycle). The next
         * pass drains to `put` and recycles then. */
        if (!strcmp(why, "flip") && s_fifo_getoff != put) head_consumed = 0;
        /* Likewise a pass stopped at a SEMAPHORE_ACQUIRE: the wait ends (label
         * or timeout) and a later pass drains to `put` and recycles then. */
        const int sema_wait = !strcmp(why, "sema");
        if (sema_wait) head_consumed = 0;
        /* Only once the title has been SEEN to overrun. Near `end` is also
         * where a title whose callback does recycle sits just before calling
         * it: Tornado Outbreak's steps its context through 64 KB segments of a
         * larger ring, and recycling under it from this thread rewound put/get
         * behind its callback's bookkeeping -- which then waited forever for a
         * GET that could not arrive. A callback that declines (AMGL's) always
         * overruns first, so the first overrun is recycled by the path above
         * and near-end recycling is enabled from then on (s_title_overran,
         * at file scope with the walker's other memory). */
        if (begin && end > begin && cur >= end && !sema_wait) { head_consumed = 1; s_title_overran = 1; }
        if (begin && end > begin && cur >= begin && cur + GCM_RECYCLE_SLACK >= end
                && head_consumed && s_title_overran) {
            u32 io_begin = gcm_ea2io(begin);
            if (io_begin != 0xFFFFFFFFu) {
                u32 jmp_at = (cur + 4 <= end) ? cur : end - 4;
                vm_write32(jmp_at, 0x20000000u | io_begin);   /* JUMP -> begin */
                vm_write32(ctx + 0x8, begin);                 /* current = begin */
                vm_write32(GCM_CONTROL_GUEST_ADDR + 0, io_begin);  /* put */
                s_fifo_getoff = io_begin;                          /* get */
                s_acq_pos = 0xFFFFFFFFu;
                put = io_begin;
                static int n = 0;
                if (n++ < 8)
                    fprintf(stderr, "[cellGcmSys] recycled the title's own ring "
                            "(ctx=0x%08X begin=0x%08X end=0x%08X) -- its callback "
                            "does not%c", ctx, begin, end, 10);
            }
        }
    }

    rsx_report_idle("walker stop");   /* REPORT_PRECISE: owed reports before GET moves */
    g_gcm_fifo_drained_ea = gcm_io2ea(s_fifo_getoff);
    /* GCM_GET_EQ_PUT=1: publish `get` as having reached `put` rather than where
     * the walker actually is. A probe, not a fix -- it removes the back-pressure
     * a title uses to avoid overwriting commands the GPU has not read. It exists
     * to answer one question for a title that reports its ring full while the
     * walker says it is drained: is the title reading `get`, or something else?
     * If the overflow survives this, `get` is not what it consults. */
    { static int eq = -1;
      if (eq < 0) { const char* e = getenv("GCM_GET_EQ_PUT"); eq = e ? atoi(e) : 0; }
      vm_write32(GCM_CONTROL_GUEST_ADDR + 4, eq ? put : s_fifo_getoff); }

    /* An equality-waiter has to see every fence value, and passes used to be
     * one idle tick apart; a pass the watch woke early can follow the last
     * publication by microseconds. So such a pass publishes only once the
     * last publication -- its own or the poll path's -- is as old as the
     * poll path's pacing (~200 us) requires; otherwise the fence stays queued
     * for the next poll or pass. Every other pass publishes as before. */
    AcquireSRWLockExclusive(&s_ref_pub_lock);                           /* ref */
    if (s_ref_qhead != s_ref_qtail) {
        LARGE_INTEGER now; QueryPerformanceCounter(&now);
        int pub = 1;
        if (s_pass_early) {
            if (!s_ref_freq.QuadPart) QueryPerformanceFrequency(&s_ref_freq);
            const LONGLONG last = s_ref_poll_pub > s_ref_walk_pub ? s_ref_poll_pub : s_ref_walk_pub;
            pub = now.QuadPart - last >= s_ref_freq.QuadPart / 5000;
        }
        if (pub) { gcm_ref_publish_one(); s_ref_walk_pub = now.QuadPart; }
    }
    ReleaseSRWLockExclusive(&s_ref_pub_lock);

    /* What the next pass is waiting for, for the idle wait and the pokes
     * (cellGcm_fifo_kick_wait): `put` to move once the walker has caught up,
     * the acquired label to arrive, the park to be patched -- or nothing, if a
     * flip stopped this pass with the next frame's commands already behind
     * it: the caller presents that flip before the next pass, as it always
     * did, and only the idle time in between goes. A pass that stopped for
     * any other reason (budget, resyncs) sets no watch and waits as before. The guards make sure the stop still stands after the
     * watchdogs and the recycle above, which may have moved `get`. */
    if (s_wdbg.watch) {
        int kind = GCM_WAKE_NONE; u32 kea = 0, kval = 0;
        if (s_fifo_getoff == put) {
            kind = GCM_WAKE_NE; kea = GCM_CONTROL_GUEST_ADDR + 0; kval = put;
        } else if (!strcmp(why, "sema") && s_acq_pos == s_fifo_getoff) {
            kind = GCM_WAKE_EQ; kea = wake_ea; kval = wake_val;
        } else if (!strcmp(why, "park") && s_park_off == s_fifo_getoff) {
            kind = GCM_WAKE_NE; kea = wake_ea; kval = wake_val;
        } else if (!strcmp(why, "flip")) {
            kind = GCM_WAKE_NOW;
        }
        if (kind != GCM_WAKE_NONE) {
            s_wake.ea = kea; s_wake.val = kval;
            s_wake.gen = (LONG)((ULONG)s_wake.gen + 1u);   /* only writer; wraps, no signed overflow */
            atomic_thread_fence(memory_order_release);
            s_wake.kind = kind;
        }
    }
}

/* FIFO command-buffer-full callback body. The title's inline gcmReserve calls
 * context->callback(context, count) (routed here via the synthetic OPD) when the
 * ring's `current` nears `end`. Real libgcm flushes, waits for the RSX `get` to
 * pass, then recycles `current` to `begin`. We mirror that: wait (bounded) for
 * the ticker drain to consume everything up to `current`, then reset current to
 * begin. Runs on the guest thread; the ticker owns all rendering, so we only
 * pointer-shuffle here (the drain's own wrap-detect handles s_get). Without this
 * the ring never recycles and the whole pipeline wedges once the FIFO wraps
 * (~200 frames at the 256KB default), which looked like a GPU/driver hang. */
static u32 gcm_ea2io(u32 ea)
{
    u32 page = ea >> 20;
    if (page >= 65536) return 0xFFFFFFFFu;
    u16 io_page = s_io_address_table[page];
    if (io_page == 0xFFFF) return 0xFFFFFFFFu;
    return ((u32)io_page << 20) | (ea & 0xFFFFFu);
}

void cellGcm_fifo_recycle(u32 ctx_ea)
{
    if (!ctx_ea) return;
    u32 begin   = vm_read32(ctx_ea + 0x0);
    u32 current = vm_read32(ctx_ea + 0x8);
    if (current <= begin) return;                       /* nothing to recycle */

    if (getenv("CELLMARK_BLINKDBG"))
        printf("[RECYCLE] ring wrap: current=0x%08X -> begin=0x%08X\n", current, begin);

    static int s_recdbg = -1;
    if (s_recdbg < 0) s_recdbg = getenv("GCM_RECDBG") ? 1 : 0;
    if (s_recdbg)
        fprintf(stderr, "[REC>] tid=%lu begin=%08X cur=%08X put=%08X get=%08X drained=%08X\n",
                GetCurrentThreadId(), begin, current,
                vm_read32(GCM_CONTROL_GUEST_ADDR + 0),
                vm_read32(GCM_CONTROL_GUEST_ADDR + 4),
                g_gcm_fifo_drained_ea);

    /* Do what the SDK's default command-buffer-full callback does: append a
     * JUMP-to-begin at the write head and move `put` to begin. The FIFO walker
     * consumes the tail, follows the jump, and idles at begin; then it's safe
     * for the guest to write from begin (that region was consumed long ago). */
    u32 io_begin = gcm_ea2io(begin);
    if (io_begin != 0xFFFFFFFFu) {
        vm_write32(current, 0x20000000u | io_begin);            /* JUMP begin  */
        /* The jump has to be in guest memory before `put` moves behind the
         * walker's `get`. Program order is not enough on arm64: the walker
         * may observe the new `put`, find `get` != `put`, and read the old
         * word at `current` before the jump lands there. */
        atomic_thread_fence(memory_order_release);
        vm_write32(GCM_CONTROL_GUEST_ADDR + 0, io_begin);        /* put = begin */
        /* A `put` store the runtime makes itself, so it can say so: the wait
         * below then ends once the walker has taken the jump, not after its
         * next idle tick as well. */
        cellGcm_fifo_poke();
    }

    /* Wait (bounded ~2s) for the walker to consume the tail + take the jump so
     * no commands are lost; a stalled ticker degrades to dropped commands. */
    int spins = 0;
    while (g_gcm_fifo_drained_ea != begin && spins < 2000) { Sleep(1); spins++; }
    if (spins >= 2000) {
        static int warned = 0;
        if (warned++ < 4)
            printf("[cellGcmSys] fifo recycle: drain stalled (drained=0x%08X begin=0x%08X)\n",
                   g_gcm_fifo_drained_ea, begin);
    }

    vm_write32(ctx_ea + 0x8, begin);                    /* recycle ring to base */

    if (s_recdbg)
        fprintf(stderr, "[REC<] tid=%lu cur-now=%08X put=%08X get=%08X drained=%08X spins=%d\n",
                GetCurrentThreadId(), vm_read32(ctx_ea + 0x8),
                vm_read32(GCM_CONTROL_GUEST_ADDR + 0),
                vm_read32(GCM_CONTROL_GUEST_ADDR + 4),
                g_gcm_fifo_drained_ea, spins);
}

/* NID: 0xDC09357E */
s32 cellGcmSetDisplayBuffer(u32 bufferId, u32 offset, u32 pitch,
                            u32 width, u32 height)
{
    printf("[cellGcmSys] SetDisplayBuffer(id=%u, offset=0x%X, pitch=%u, %ux%u)\n",
           bufferId, offset, pitch, width, height);

    if (bufferId >= CELL_GCM_MAX_DISPLAY_BUFFER_NUM)
        return CELL_GCM_ERROR_INVALID_VALUE;

    s_display_buffers[bufferId].offset = offset;
    s_display_buffers[bufferId].pitch  = pitch;
    s_display_buffers[bufferId].width  = width;
    s_display_buffers[bufferId].height = height;
    s_display_buffer_set[bufferId] = 1;

    /* Tell the live engine too, or it has no registered scanout to present and
     * falls back to whatever surface happens to be current. Display buffers are
     * always in RSX local memory (location 0). */
    if (rsx_live_draw_enabled())
        rsx_live_draw_set_display_buffer(bufferId, 0, offset, pitch, width, height);
    if (rsx_draw_engine_enabled())
        rsx_draw_engine_set_display_buffer(bufferId, 0, offset, pitch, width, height);

    return CELL_OK;
}

/* Backend query (not a guest API): is this raw RSX offset a registered
 * display buffer? Used to split display draws (-> backbuffer) from
 * offscreen render-to-texture passes. */
/* Offset of the display buffer the last flip (in FIFO order) selected, 0 when
 * none is registered: what a present at this point shows. */
u32 cellGcm_flipped_display_offset(void)
{
    const u32 id = s_current_display_buffer_id;
    if (id < CELL_GCM_MAX_DISPLAY_BUFFER_NUM && s_display_buffer_set[id]) return s_display_buffers[id].offset;
    return 0;
}

int cellGcmOffsetIsDisplay(u32 offset)
{
    for (int i = 0; i < CELL_GCM_MAX_DISPLAY_BUFFER_NUM; i++)
        if (s_display_buffer_set[i] && s_display_buffers[i].offset == offset)
            return 1;
    return 0;
}

/* NID: 0xEAA52F23 */
/* How many display buffers the title has actually registered. cellResc needs
 * it to know how far to rotate its flip target; nothing else about the set is
 * anyone else's business, so this stays a count rather than exposing the array. */
u32 cellGcm_display_buffer_count(void)
{
    u32 n = 0;
    for (u32 i = 0; i < CELL_GCM_MAX_DISPLAY_BUFFER_NUM; i++)
        if (s_display_buffer_set[i]) n++;
    return n;
}

/* FPS_CAP=<hz> (default 0 = off): at most <hz> flips a second. The guest
 * thread that requests a flip waits for a QPC deadline that advances one
 * period per flip; a flip later than one period resets it (no catch-up burst
 * after a hitch). inFamous 2 requests its flip on the main thread, once per
 * main-loop iteration, and times each frame with mftb right after it
 * (func_00085014), so the cap is exactly the game's frame period and its dt is
 * even. Use: a steady frame rate for A/B runs at fixed rates (30 / 60 / 120),
 * and on a fixed-refresh display a cap at (or, with VRR, just under) the
 * refresh rate. The wait sleeps on a high-resolution waitable timer to ~0.5 ms
 * before the deadline and spins the rest. FPS_CAP_AFTER_MS=<ms>: only from
 * then on (boot and the menu run free).
 * Without FPS_CAP the limit is the settings store's fps_cap (default 0 = off,
 * the old path; fractional rates such as 37.5 allowed), live: a change
 * re-bases the deadline at the next flip. */
static double gcm_fps_cap_hz(void)
{
    static int env = -2;                    /* -1: FPS_CAP not set */
    static opt_id id = -2;
    if (env == -2) {
        const char* e = getenv("FPS_CAP");
        int v = e ? atoi(e) : -1;
        if (e && (v < 0 || v > 2000)) v = 0;
        env = v;
    }
    if (env >= 0) return (double)env;
    if (id == -2) id = opt_find("fps_cap");
    const double v = id >= 0 ? opt_f(id) : 0.0;
    return v > 0.0 ? v : 0.0;
}

static void gcm_flip_pace(void)
{
#ifdef _WIN32
    static double hz = -1;
    static LONGLONG period, next, after_qpc, spin;
    static LARGE_INTEGER f;
    static HANDLE tmr;
    const double want = gcm_fps_cap_hz();
    if (want != hz) {
        const char* e = getenv("FPS_CAP");
        const double v = want;
        if (v && !tmr) {
            QueryPerformanceFrequency(&f);
            spin = f.QuadPart / 2000;                       /* 0.5 ms */
            tmr = CreateWaitableTimerExW(NULL, NULL, CREATE_WAITABLE_TIMER_HIGH_RESOLUTION,
                                         TIMER_ALL_ACCESS);
            if (!tmr) tmr = CreateWaitableTimerExW(NULL, NULL, 0, TIMER_ALL_ACCESS);
            LARGE_INTEGER n; QueryPerformanceCounter(&n);
            const char* a = getenv("FPS_CAP_AFTER_MS");
            after_qpc = n.QuadPart + (a ? (LONGLONG)atoll(a) * f.QuadPart / 1000 : 0);
        }
        if (v > 0.0) {
            period = (double)(LONGLONG)v == v ? f.QuadPart / (LONGLONG)v      /* whole rates: as before */
                                   : (LONGLONG)((double)f.QuadPart / v + 0.5);
            next = 0;                                       /* re-base at this flip */
            if (e) fprintf(stderr, "[gcm] FPS_CAP=%d: flips paced to %.3f ms%c", (int)v, 1000.0 / v, 10);
            else   fprintf(stderr, "[gcm] fps_cap %g: flips paced to %.3f ms%c", v, 1000.0 / v, 10);
        } else if (hz > 0) {
            fprintf(stderr, "[gcm] fps_cap 0: flips not paced%c", 10);
        }
        hz = v;
    }
    if (hz <= 0.0) return;
    LARGE_INTEGER now;
    QueryPerformanceCounter(&now);
    if (now.QuadPart < after_qpc) return;
    if (next == 0 || now.QuadPart - next > period) {
        next = now.QuadPart;                                /* first flip, or late: resync */
    } else if (now.QuadPart < next) {
        const LONGLONG left = next - now.QuadPart;
        if (tmr && left > spin) {
            LARGE_INTEGER due;
            due.QuadPart = -((left - spin) * 10000000 / f.QuadPart);   /* 100 ns, relative */
            if (SetWaitableTimer(tmr, &due, 0, NULL, NULL, FALSE))
                WaitForSingleObject(tmr, (DWORD)(left * 1000 / f.QuadPart) + 2u);
        }
        do { YieldProcessor(); QueryPerformanceCounter(&now); } while (now.QuadPart < next);
    }
    next += period;
#endif
}

/* FRAME_LIMIT=<hz> | auto[:<min hz>] | off (default off: flips are paced as
 * before, by FPS_CAP and vsync alone; unset, the settings store's frame_pacing row is read).
 * An even frame rate on a fixed-refresh display.
 * The guest's flip request -- inFamous 2 times its frame with mftb right after
 * it (func_00085014), so this is the game's dt -- is released on the display's
 * own vblank grid (DwmGetCompositionTimingInfo: the last vblank and the refresh
 * period, re-read every flip), once every k vblanks, 0.5 ms after the vblank;
 * the backend then presents with sync interval k from a frame-latency waitable
 * swap chain that queues at most one frame (rsx_d3d12_backend.c,
 * PRESENT_LATENCY). Every frame's dt is exactly k refresh periods, every frame
 * stays on screen for k vblanks, and nothing piles up in the present queue
 * between the game and the display (input lag). A rate within 0.5% of
 * refresh/k picks that k: 75, 37.5, 25 on a 75 Hz display. Any other
 * rate (60 on 75 Hz) is a plain QPC cadence, which a fixed-refresh display can
 * only show as a mix of 1- and 2-vblank frames (said once in the log; even
 * only with VRR). auto: k = the fewest vblanks the guest's frame fits with a
 * 1.5 ms margin, 1..3 (auto:<min hz>: down to refresh/k >= min hz, e.g. auto:30
 * = 75 or 37.5 on 75 Hz): one step up at once when 2 of the last 10 frames
 * missed k, one step down after 150 frames in a row that fitted k-1. A frame
 * that misses its vblank is released at the next one (dt one period longer,
 * as the display shows it; no catch-up burst). The pacer only ever waits.
 * FRAME_LIMIT_LOG=1: [pace] lines once a second (k, misses, waits). */
volatile int g_pace_k;                   /* vblanks per frame now (0: not vblank-locked) */
static int    s_pace_mode = -1;          /* -1 unparsed, 0 off, 1 fixed rate, 2 auto */
static double s_pace_hz;                 /* fixed: the rate; auto: the lowest rate (0: k <= 3) */
static void pace_parse(void)
{
    if (s_pace_mode >= 0) return;
    s_pace_mode = 0;
#ifdef PS3RECOMP_UWP
    /* dwmapi.dll is unavailable on UWP; keep frame pacing disabled so
     * options.ini frame_pacing=auto never forces PRESENT_LATENCY=1 or 30/12.6 FPS. */
    return;
#endif
    const char* e = getenv("FRAME_LIMIT");
    static char sv[32];
    if (!e || !*e) {                     /* the settings store's frame_pacing (options menu; restart) */
        const opt_id id = opt_find("frame_pacing");
        if (id >= 0 && opt_text(id, sv, sizeof sv) > 0) e = sv;
    }
    if (!e || !*e || !strcmp(e, "off") || !strcmp(e, "0")) return;
    char* end = NULL;
    if (!strncmp(e, "auto", 4) && (!e[4] || e[4] == ':')) {
        const double m = e[4] ? strtod(e + 5, &end) : 0.0;
        if (e[4] && (end == e + 5 || *end || m < 1.0 || m > 1000.0)) {
            fprintf(stderr, "[pace] FRAME_LIMIT=%s: auto:<min hz> wants a rate in 1..1000; auto%c", e, 10);
            s_pace_hz = 0.0;
        } else s_pace_hz = m;
        s_pace_mode = 2;
        return;
    }
    const double v = strtod(e, &end);
    if (end == e || *end || v < 1.0 || v > 1000.0) {
        fprintf(stderr, "[pace] FRAME_LIMIT=%s is not off | auto[:<min hz>] | <hz>: off%c", e, 10);
        return;
    }
    s_pace_hz = v; s_pace_mode = 1;
}
/* The backend asks at swap-chain creation (one queued frame when pacing). */
int cellGcm_frame_limit_on(void) { pace_parse(); return s_pace_mode > 0; }

#if defined(_WIN32) && !defined(PS3RECOMP_UWP)
#include <dwmapi.h>
typedef HRESULT (WINAPI *pace_dwm_fn)(HWND, DWM_TIMING_INFO*);
/* The last vblank and the refresh period (QPC ticks); 0 when DWM has none. */
static int pace_vblank(LONGLONG* vb, LONGLONG* per)
{
    static pace_dwm_fn fn; static int tried;
    if (!tried) {
        tried = 1;
        HMODULE m = LoadLibraryA("dwmapi.dll");
        if (m) fn = (pace_dwm_fn)(void*)GetProcAddress(m, "DwmGetCompositionTimingInfo");
    }
    if (!fn) return 0;
    DWM_TIMING_INFO ti; memset(&ti, 0, sizeof ti); ti.cbSize = sizeof ti;
    if (FAILED(fn(NULL, &ti)) || !ti.qpcRefreshPeriod || !ti.qpcVBlank) return 0;
    *vb = (LONGLONG)ti.qpcVBlank; *per = (LONGLONG)ti.qpcRefreshPeriod;
    return 1;
}
#elif defined(_WIN32)
static int pace_vblank(LONGLONG* vb, LONGLONG* per) { (void)vb; (void)per; return 0; }
#endif

static void gcm_vsync_pace(void)
{
#ifdef _WIN32
    pace_parse();
    if (s_pace_mode <= 0) return;
    static LARGE_INTEGER f;
    static HANDLE tmr;
    static LONGLONG next, last_rel, spin, ph, per_fb;
    static int k_auto = 1, warned, logon = -1, hist_n, fit1_run;
    static unsigned char miss_hist[10];
    static unsigned n_fr, n_miss, n_up, n_down; static double w_sum, wait_sum; static LONGLONG log_t0;
    if (!f.QuadPart) {
        QueryPerformanceFrequency(&f);
        spin = f.QuadPart / 2000;                                /* 0.5 ms */
        ph = f.QuadPart / 2000;                                  /* release 0.5 ms after the vblank */
        tmr = CreateWaitableTimerExW(NULL, NULL, CREATE_WAITABLE_TIMER_HIGH_RESOLUTION, TIMER_ALL_ACCESS);
        if (!tmr) tmr = CreateWaitableTimerExW(NULL, NULL, 0, TIMER_ALL_ACCESS);
#ifdef PS3RECOMP_UWP
        const DWORD hz = 60u;
#else
        DEVMODEA dm; memset(&dm, 0, sizeof dm); dm.dmSize = sizeof dm;
        const DWORD hz = (EnumDisplaySettingsA(NULL, ENUM_CURRENT_SETTINGS, &dm) && dm.dmDisplayFrequency > 1)
                         ? dm.dmDisplayFrequency : 60u;
#endif
        per_fb = f.QuadPart / (LONGLONG)hz;
        const char* e = getenv("FRAME_LIMIT_LOG");
        logon = (e && *e && *e != '0') ? 1 : 0;
    }
    LARGE_INTEGER now;
    QueryPerformanceCounter(&now);
    LONGLONG vb = 0, per = 0;
    const int have_vb = pace_vblank(&vb, &per);
    if (!have_vb) per = per_fb;
    const double refresh = (double)f.QuadPart / (double)per;
    /* the guest's busy time since its last release: what auto decides on */
    const LONGLONG work = last_rel ? now.QuadPart - last_rel : 0;
    int k;
    LONGLONG step;
    if (s_pace_mode == 1) {
        const double kk = refresh / s_pace_hz;
        const int ki = (int)(kk + 0.5);
        const double dk = kk - (double)ki;
        if (ki >= 1 && ki <= 8 && (dk < 0 ? -dk : dk) < 0.005 * kk) { k = ki; step = (LONGLONG)k * per; }
        else {
            k = 0; step = (LONGLONG)((double)f.QuadPart / s_pace_hz + 0.5);
            if (!warned++)
                fprintf(stderr, "[pace] FRAME_LIMIT=%g is not the refresh rate (%.3f Hz) over a whole number: a"
                                " plain %.3f ms cadence, shown as a mix of %d- and %d-vblank frames on a fixed-refresh"
                                " display (even only with VRR)%c", s_pace_hz, refresh, 1000.0 / s_pace_hz,
                        (int)kk, (int)kk + 1, 10);
        }
    } else {
        /* the most vblanks a frame may take: down to auto:<min hz>; plain auto never locks
         * below 30 fps (at most 3, and refresh/k >= 30: 60 or 75 Hz -> every 2nd refresh at
         * most, 144 Hz -> every 3rd). Locking at refresh/3 put 60 Hz players on 20 fps in heavy
         * scenes the game ran at 25-29; a frame that misses is shown a vblank later instead. */
        int kmax = s_pace_hz > 0.0 ? (int)(refresh / s_pace_hz + 0.005) : (int)(refresh / 30.0 + 0.005);
        if (s_pace_hz <= 0.0 && kmax > 3) kmax = 3;
        if (kmax < 1) kmax = 1; if (kmax > 8) kmax = 8;
        if (k_auto > kmax) k_auto = kmax;
        if (work) {
            const LONGLONG margin = f.QuadPart * 15 / 10000;     /* 1.5 ms */
            const int fit_lo = k_auto > 1 && work + margin <= (LONGLONG)(k_auto - 1) * per - ph;
            miss_hist[hist_n++ % 10] = (unsigned char)(work + margin > (LONGLONG)k_auto * per - ph);
            int nm = 0; for (int i = 0; i < 10; i++) nm += miss_hist[i];
            fit1_run = fit_lo ? fit1_run + 1 : 0;          /* frames in a row that fitted k-1 */
            if (k_auto < kmax && nm >= 2) { k_auto++; n_up++; fit1_run = 0; memset(miss_hist, 0, sizeof miss_hist); }
            else if (fit1_run >= 150) { k_auto--; n_down++; fit1_run = 0; memset(miss_hist, 0, sizeof miss_hist); }
        }
        k = k_auto; step = (LONGLONG)k * per;
    }
    g_pace_k = k;
    LONGLONG target = next ? next : now.QuadPart;
    if (k && have_vb) {                    /* onto the vblank grid, ph after a vblank */
        LONGLONG d = target - vb - ph, j = d >= 0 ? (d + per / 2) / per : -((-d + per / 2) / per);
        target = vb + ph + j * per;
    }
    if (now.QuadPart > target) {           /* missed: the next grid point, or now */
        n_miss++;
        if (k && have_vb) {
            const LONGLONG d = now.QuadPart - vb - ph;
            target = vb + ph + (d / per + 1) * per;
        } else target = now.QuadPart;
    }
    if (now.QuadPart < target) {
        const LONGLONG left = target - now.QuadPart;
        if (tmr && left > spin) {
            LARGE_INTEGER due;
            due.QuadPart = -((left - spin) * 10000000 / f.QuadPart);
            if (SetWaitableTimer(tmr, &due, 0, NULL, NULL, FALSE))
                WaitForSingleObject(tmr, (DWORD)(left * 1000 / f.QuadPart) + 2u);
        }
        do { YieldProcessor(); QueryPerformanceCounter(&now); } while (now.QuadPart < target);
        wait_sum += (double)left / (double)f.QuadPart;
    }
    last_rel = target;
    next = target + step;
    n_fr++; w_sum += (double)work / (double)f.QuadPart;
    if (logon) {
        if (!log_t0) log_t0 = now.QuadPart;
        if (now.QuadPart - log_t0 >= f.QuadPart) {
            fprintf(stderr, "[pace] %s k=%d (%.2f Hz of %.3f Hz%s) | %u frames, %u missed their vblank | guest busy"
                            " %.2f ms/frame, held %.2f ms/frame | auto steps up %u down %u%c",
                    s_pace_mode == 2 ? "auto" : "fixed", k, k ? refresh / k : s_pace_hz, refresh,
                    have_vb ? ", DWM vblank grid" : ", no DWM timing: QPC", n_fr, n_miss,
                    n_fr ? 1e3 * w_sum / n_fr : 0.0, n_fr ? 1e3 * wait_sum / n_fr : 0.0, n_up, n_down, 10);
            log_t0 = now.QuadPart; n_fr = n_miss = n_up = n_down = 0; w_sum = wait_sum = 0.0;
        }
    }
#endif
}

/* ordered: the walker reached this flip at its place in the command stream
 * (a FIFO flip word, a FLIP_HEAD method); 0 = counted at call time. */
static s32 gcm_flip_request(u32 bufferId, int in_fifo, int ordered)
{
    gcm_flip_pace();
    gcm_vsync_pace();      /* FRAME_LIMIT (off by default) */
#ifdef _WIN32
    if (g_ftr_on) {
        LARGE_INTEGER q; QueryPerformanceCounter(&q);
        g_ftr_req_qpc[g_ftr_req_n & 63u] = q.QuadPart;
        g_ftr_req_n++;
        if (!in_fifo) g_ftr_walk_n = g_ftr_req_n;   /* no marker: the walker is at it */
    }
#endif
    /* FLIP_SLEEP_MS=<ms>: the flipping thread sleeps that long per flip -- an
     * experiment: does the title behave differently when the SPUs get more
     * wall time per PPU frame (asynchronous job results ready in time)? */
    { static int fs = -1; static ULONGLONG fs_after = 0, fs_t0 = 0;
      if (fs < 0) { const char* e = getenv("FLIP_SLEEP_MS"); fs = e ? atoi(e) : 0;
                    e = getenv("FLIP_SLEEP_AFTER_MS"); fs_after = e ? (ULONGLONG)atoll(e) : 0;
                    fs_t0 = GetTickCount64(); }
      if (fs > 0 && GetTickCount64() - fs_t0 >= fs_after) Sleep((DWORD)fs); }
    /* GCM_FLIPCOUNT=1: every flip, with a timestamp. FLIP_DBG caps at 20 lines,
     * which answers "did it ever flip?" and not "is it still flipping, and how
     * fast?" -- the question that matters when a title stops appearing on
     * screen. Virtua Fighter 5 does not use the in-FIFO 0xFEADxxxx flip word at
     * all (that counter stays at zero for the whole run); it flips through
     * cellGcmSetFlip, so this is where its frame rate actually is. */
    { static int dbg = -1;
      if (dbg < 0) dbg = getenv("GCM_FLIPCOUNT") ? 1 : 0;
      if (dbg) {
          extern unsigned long long ps3_ms_now(void);
          static unsigned long long n = 0, t0 = 0;
          unsigned long long now = ps3_ms_now();
          if (!t0) t0 = now;
          ++n;
          if (n <= 400ull || (n % 10ull) == 0)
              fprintf(stderr, "[flip] %llu at %llu ms%c", n, now - t0, 10);
      } }

    /* GCM_FLIP_BT=<n>: dump the flipping thread's guest stack for the flips
     * around n. When a title renders correctly for a while and then stops
     * submitting -- no error, no unresolved import, no overflow -- the only
     * thing separating the last good frame from the first missing one is what
     * the render path was doing on each. This is the window onto that. */
    { static long long at = -2;
      if (at == -2) { const char* e = getenv("GCM_FLIP_BT"); at = e ? atoll(e) : -1; }
      if (at >= 0) {
          static unsigned long long m = 0;
          ++m;
          if ((long long)m >= at - 5 && (long long)m <= at + 5) {
              extern PPU_THREAD_LOCAL ppu_context* g_active_ctx;
              extern void ppu_dump_guest_stack(ppu_context*, const char*);
              if (g_active_ctx) {
                  char tag[48];
                  snprintf(tag, sizeof tag, "flip#%llu", m);
                  ppu_dump_guest_stack(g_active_ctx, tag);
                  { extern void ppu_dump_bctrl_ring(uint32_t, const char*);
                    ppu_dump_bctrl_ring((uint32_t)g_active_ctx->thread_id, tag); }
              }
          }
      } }

    { static int _n=0; if (getenv("FLIP_DBG") && _n++ < 20)
        fprintf(stderr, "[FLIP] SetFlipCommand(buf=%u) set=%d\n",
                bufferId, bufferId < CELL_GCM_MAX_DISPLAY_BUFFER_NUM ? s_display_buffer_set[bufferId] : -1); }
    if (bufferId >= CELL_GCM_MAX_DISPLAY_BUFFER_NUM)
        return CELL_GCM_ERROR_INVALID_VALUE;

    if (!s_display_buffer_set[bufferId])
        return CELL_GCM_ERROR_INVALID_VALUE;


    /* in_fifo: the flip sits in the command stream as a GCM_FLIP_MARKER, and
     * the drain does this half when it reaches it (see the 0xFEAD case). */
    if (!in_fifo) {
        s_current_display_buffer_id = bufferId;
        s_flip_pending = 1;   /* ticker: present BEFORE the next drain */
        if (!ordered) s_flip_unordered++;   /* counted at call time (first: see its note) */
        s_flip_request_count++;
    }
    /* Flip requested but not yet shown: a subsequent cellGcmSetWaitFlip blocks
     * until the present thread's cellGcmTickFlip marks it done (vsync). */
    s_flip_status = CELL_GCM_FLIP_STATUS_WAITING;
    s_last_flip_time = get_timestamp_ns();

    /* Invoke via OPD resolution, not a raw call into guest code.
     *
     * On hardware this callback fires when the flip COMPLETES, at vsync --
     * which is what cellGcmTickFlip does. Calling it again here, at request
     * time, is a compatibility wart: some titles need the early edge, but a
     * title that issues its first flip while still initialising then runs its
     * handler against half-built state. Tokyo Jungle faults that way, in
     * func_001F2D3C, dereferencing a singleton it has not constructed yet.
     * GCM_FLIPCB_ONTICK=1 leaves the callback to the tick alone. */
    if (s_flip_handler_opd && g_ps3_guest_caller && !gcm_flipcb_on_tick_only())
        g_ps3_guest_caller(s_flip_handler_opd, 0, 0, 0, 0, 0, 0, 0, 0);  /* head 0 = primary display */

    return CELL_OK;
}

s32 cellGcmSetFlipCommand(u32 bufferId) { return gcm_flip_request(bufferId, 0, 0); }
static s32 gcm_flip_walker(u32 bufferId) { return gcm_flip_request(bufferId, 0, 1); }

/* The real _cellGcmSetFlipCommand appends the flip to the command buffer, so
 * the RSX flips once it has executed everything queued before it. Firing it
 * at call time instead presented whatever the drain had reached by then --
 * and the title has not even flushed its frame's tail yet: The Simpsons Arcade
 * Game calls it with ctx->current ~2.4 KB past put, so frames showed without
 * their last draws (a dialog, a dimming overlay) for one flip. Write a marker
 * at ctx->current instead; the drain stops at it and fires the flip there,
 * exactly as it does for the 0xFEAD words a statically-linked libgcm emits.
 * Returns 0 when there is no room or ctx is not a mapped command buffer. */
static int gcm_flip_into_fifo(u32 ctx, u32 bufferId)
{
    if (!ctx || bufferId >= CELL_GCM_MAX_DISPLAY_BUFFER_NUM ||
        !s_display_buffer_set[bufferId]) return 0;
    const u32 end = vm_read32(ctx + 4), cur = vm_read32(ctx + 8);
    /* A small command buffer (not the ring): inFamous 2 flips through four 4 KB
     * contexts, one per frame, called from its main stream. The ring's reserve
     * and wrap below do not apply -- the reserve alone rejected every flip, so
     * they all fired at call time, ahead of the drain, and the screen showed
     * the display buffer mid-frame (G-buffer planes, depth in G). Put the
     * marker where the title's own flip command goes. GCM_FLIP_SMALLCTX=0
     * restores the old rejection. */
    { static int en = -1;
      if (en < 0) { const char* e = getenv("GCM_FLIP_SMALLCTX"); en = (e && *e == '0') ? 0 : 1; }
      const u32 beg = vm_read32(ctx);
      if (en && end > beg && end - beg <= 0x10000u) {
          if (cur < beg || cur + 4 > end || gcm_ea2io(cur) == 0xFFFFFFFFu) return 0;
          vm_write32(cur, GCM_FLIP_MARKER | bufferId);
          vm_write32(ctx + 8, cur + 4);
          return 1;
      } }
    /* Never near the end: those bytes are the title's reserve before its
     * ring wraps, and the recycle above keys on them. */
    if (cur + 8 + GCM_RECYCLE_SLACK > end || gcm_ea2io(cur) == 0xFFFFFFFFu) return 0;
    vm_write32(cur, GCM_FLIP_MARKER | bufferId);
    /* Wrap here, on the guest thread, once the ring is nearly used -- what the
     * SDK's buffer-full callback does. Otherwise the drain thread recycles it
     * (see "recycled the title's own ring"), rewriting ctx->current and put
     * while the guest may be between advancing current and flushing: put
     * then lands on begin, the guest's closing fence is never executed, and
     * it spins on `ref` for good. Safe when the walker has left the head of
     * the ring well behind, which is the region the guest writes next. */
    const u32 begin = vm_read32(ctx), io_begin = gcm_ea2io(begin);
    if (end - (cur + 4) < GCM_FLIP_WRAP_BYTES && io_begin != 0xFFFFFFFFu &&
        s_fifo_getoff >= io_begin + GCM_RECYCLE_MARGIN) {
        vm_write32(cur + 4, 0x20000000u | io_begin);   /* JUMP -> begin */
        vm_write32(ctx + 8, begin);
        return 1;
    }
    vm_write32(ctx + 8, cur + 4);
    return 1;
}

/* cellGcmSetFlip(context, buffer_id) — immediate flip request. PSL1GHT's
 * gcmSetFlip import (NID 0xDC09357E) lands here; without it vkcube's flip was
 * a no-op, GetFlipStatus never cleared, and init timed out into exit(-1). */
s32 cellGcmSetFlip(void* context, u32 bufferId)
{
    (void)context;   /* command context — flip is immediate in HLE */
    return cellGcmSetFlipCommand(bufferId);
}

/* NID: 0xD01B570F */
s32 cellGcmSetFlipCommandWithWaitLabel(u32 bufferId, u32 labelIndex, u32 labelValue)
{
    if (labelIndex >= CELL_GCM_MAX_LABEL_COUNT)
        return CELL_GCM_ERROR_INVALID_VALUE;

    /* Wait until the label reaches the expected value (instant in HLE). Labels
     * live in guest memory (see cellGcmGetLabelAddress) so the game can poll. */
    vm_write32(GCM_LABEL_GUEST_BASE + labelIndex * GCM_LABEL_STRIDE, labelValue);
    wev_note(WEV_SRC_RSX, GCM_LABEL_GUEST_BASE + labelIndex * GCM_LABEL_STRIDE, 4u);

    return cellGcmSetFlipCommand(bufferId);
}

/* NID: 0xA2478CA3 */
s32 cellGcmSetPrepareFlip(void* ctx, u32 bufferId)
{
    (void)ctx;  /* command buffer context -- not used in HLE */

    if (bufferId >= CELL_GCM_MAX_DISPLAY_BUFFER_NUM)
        return CELL_GCM_ERROR_INVALID_VALUE;

    if (!s_display_buffer_set[bufferId])
        return CELL_GCM_ERROR_INVALID_VALUE;

    printf("[cellGcmSys] SetPrepareFlip(bufferId=%u)\n", bufferId);

    s_current_display_buffer_id = bufferId;
    s_flip_status = CELL_GCM_FLIP_STATUS_DONE;
    s_flip_unordered++;                    /* counted at call time (first: see its note) */
    s_flip_request_count++;
    s_last_flip_time = get_timestamp_ns();

    /* Invoke the guest flip handler via OPD resolution -- s_flip_handler holds
     * the raw guest OPD (e.g. 0x530D70); calling it as a host function pointer
     * jumps into guest code and crashes. See cellGcmSetFlipCommand for why
     * GCM_FLIPCB_ONTICK exists. */
    if (s_flip_handler_opd && g_ps3_guest_caller && !gcm_flipcb_on_tick_only())
        g_ps3_guest_caller(s_flip_handler_opd, 0, 0, 0, 0, 0, 0, 0, 0);

    return CELL_OK;
}

/* NID: 0x1BFAB6EE */
CellGcmDisplayInfo* cellGcmGetDisplayBufferByFlipIndex(u32 index)
{
    u32 id = index % CELL_GCM_MAX_DISPLAY_BUFFER_NUM;
    return &s_display_buffers[id];
}

/* NID: 0x8BADE8BE */
u32 cellGcmGetCurrentDisplayBufferId(void)
{
    return s_current_display_buffer_id;
}

/* NID: 0xD9B7653E */
void cellGcmSetFlipHandler(CellGcmFlipHandler handler)
{
    /* `handler` is a guest OPD address — store as such and remember
     * the legacy host-typed value too for any callers still using
     * the old API style. Real dispatch goes through
     * cellGcmDispatchVBlank()/DispatchFlip() via g_ps3_guest_caller. */
    printf("[cellGcmSys] SetFlipHandler(opd=0x%08X)\n", (unsigned)(size_t)handler);
    s_flip_handler_opd = (u32)(size_t)handler;
    s_flip_handler = handler;
    { u32 c = s_flip_handler_opd ? vm_read32(s_flip_handler_opd) : 0; if (c) s_flip_handler_code = c; }
    gcm_update_handler_mask();
}

/* NID: 0xA547ADDE */
void cellGcmSetVBlankHandler(CellGcmVBlankHandler handler)
{
    printf("[cellGcmSys] SetVBlankHandler(opd=0x%08X)\n", (unsigned)(size_t)handler);
    s_vblank_handler_opd = (u32)(size_t)handler;
    s_vblank_handler = handler;
    { u32 c = s_vblank_handler_opd ? vm_read32(s_vblank_handler_opd) : 0; if (c) s_vblank_handler_code = c; }
    gcm_update_handler_mask();
}

/* NID: 0xF9BFCDA3 */
void cellGcmSetSecondVHandler(CellGcmSecondVHandler handler)
{
    printf("[cellGcmSys] SetSecondVHandler(opd=0x%08X)\n", (unsigned)(size_t)handler);
    s_second_v_handler_opd = (u32)(size_t)handler;
    s_second_v_handler = handler;
}

/* NID: 0x0B4B62D5 */
void cellGcmSetUserHandler(CellGcmUserHandler handler)
{
    printf("[cellGcmSys] SetUserHandler(opd=0x%08X)\n", (unsigned)(size_t)handler);
    s_user_handler_opd = (u32)(size_t)handler;
    s_user_handler = handler;
    gcm_update_handler_mask();
}

/* NID: 0x21AC3697 */
u64 cellGcmGetLastFlipTime(void)
{
    return s_last_flip_time;
}

/* ---------------------------------------------------------------------------
 * Address translation / IO mapping
 * -----------------------------------------------------------------------*/

/* NID: 0x0E6B0DFF */
/* Mirror the host tables into the guest window the title will index. */
static void gcm_publish_offset_tables(void)
{
    for (u32 i = 0; i < GCM_OFFSET_TABLE_PAGES; i++) {
        vm_write16(GCM_OFFSET_TABLE_IO_ADDR + i * 2, s_io_address_table[i]);
        vm_write16(GCM_OFFSET_TABLE_EA_ADDR + i * 2, s_ea_address_table[i]);
    }
}

s32 cellGcmGetOffsetTable(CellGcmOffsetTable* table)
{
    u32 ea = (u32)(uintptr_t)table;
    if (!ea)
        return CELL_GCM_ERROR_INVALID_VALUE;

    gcm_publish_offset_tables();

    /* The guest struct is two 4-byte EAs, not two host pointers. */
    vm_write32(ea + 0, GCM_OFFSET_TABLE_IO_ADDR);
    vm_write32(ea + 4, GCM_OFFSET_TABLE_EA_ADDR);
    return CELL_OK;
}

/* NID: 0xDB769B32 */
static u32 gcm_io_alloc(u32 size);   /* defined below */

s32 cellGcmAddressToOffset(u32 address, u32* offset)
{
    /* `offset` is a GUEST address; write big-endian via vm_write32. */
    uint32_t off_ea = (uint32_t)(uintptr_t)offset;
    if (!off_ea)
        return CELL_GCM_ERROR_INVALID_VALUE;
    /* A2O_DBG=<N>: the EA->offset conversions a title asks for. A texture bound
     * at an offset nothing ever writes usually means the offset came from an EA
     * in a space we classified wrongly, and that is only visible here. */
    { static int cap = -1, k = 0;
      if (cap < 0) { const char* e = getenv("A2O_DBG"); cap = e ? atoi(e) : 0; }
      if (cap && k < cap) { k++;
        u32 nz = 0;
        for (u32 i = 0; i < 0x400u; i += 13) if (vm_base && vm_base[address + i]) nz++;
        printf("[A2O] ea=0x%08X  (first 1KB nonzero=%u/79)\n", address, nz); } }

    /* Local memory: offset = address - localBase. Record the offset page as
     * LOCAL-derived so cellGcmResolveOffset can disambiguate it from an IO
     * (main-memory) offset with the same page number -- the two offset spaces
     * overlap, and a title with a large IO region (gcm/cube: 16MB) otherwise
     * gets its VRAM vertex/texture/FP reads resolved into the empty command
     * buffer. */
    if (address >= s_config.localAddress &&
        address < s_config.localAddress + s_config.localSize) {
        u32 loff = address - s_config.localAddress;
        if ((loff >> 20) < sizeof(s_local_offset_page)) s_local_offset_page[loff >> 20] = 1;
        vm_write32(off_ea, loff);
        return CELL_OK;
    }

    /* IO-mapped main memory: consult offset table */
    u32 page = address >> 20;
    if (page < 65536 && s_io_address_table[page] != 0xFFFF) {
        u32 io_page = s_io_address_table[page];
        vm_write32(off_ea, (io_page << 20) | (address & 0xFFFFF));
        return CELL_OK;
    }

    /* Legacy fallback for initial IO region */
    if (s_config.ioAddress != 0 && address >= s_config.ioAddress &&
        address < s_config.ioAddress + s_config.ioSize) {
        vm_write32(off_ea, address - s_config.ioAddress);
        return CELL_OK;
    }

    /* Auto-map unmapped main memory. On real hardware PSL1GHT pre-maps its
     * whole RSX heap in gcmInitBody, so its libraries never call MapMainMemory
     * before handing an EA to the RSX (Tiny3D's command ring lives in an
     * sys_mmapper region). Mirror that by mapping the 1MB page on first use.
     *
     * The bound used to be a flat `< 0x40000000`, which is not a description of
     * anything -- RSX local memory is already handled at the top of this
     * function against its real base, and the raw-SPU window at 0x30000000 sits
     * *below* the old bound, so it was not keeping that out either. What it did
     * do was exclude titles whose RSX-visible heap lives high: Virtua Fighter 5
     * maps 0x4A900000..0x4B400000 and then hands us 0x4B400040, which fell past
     * 0x40000000, skipped the auto-map, and failed -- 976 times a boot, leaving
     * the title with no offsets to draw with (20 draws in five minutes).
     *
     * So the test is now what it always meant: anything below RSX local memory
     * is main memory. Local is checked first and returns above, so reaching
     * here with an address under localAddress means an unmapped main-memory
     * page, which is exactly the case this fallback exists for. */
    /* NULL is not a buffer. Auto-mapping it costs an IO page and, worse, hands
     * the title a real-looking offset for guest address 0 -- so an EA the title
     * computed as NULL (a failed allocation, an out-param it never filled)
     * silently becomes a valid RSX offset instead of an error it could notice.
     * The Orange Box's chooser asks for exactly this, and the page it burned was
     * the one the following cellGcmMapMainMemory would otherwise have taken. */
    if (address < 0x100000u) {
        printf("[cellGcmSys] AddressToOffset REFUSED: ea 0x%08X is not a mappable "
               "address (page 0)\n", address);
        vm_write32(off_ea, 0);
        return CELL_GCM_ERROR_INVALID_VALUE;
    }

    u32 auto_map_limit = s_config.localAddress ? s_config.localAddress : 0x40000000u;
    if (address < auto_map_limit) {
        u32 ea_page = address & ~0xFFFFFu;
        u32 io      = gcm_io_alloc(0x100000u);
        populate_offset_table(ea_page, io, 0x100000u);
        /* Record it in the mapping list too, not just the offset table.
         *
         * These are two different structures answering two different questions,
         * and only the offset table was being filled in. The FIFO walker
         * resolves io -> ea through the MAPPING LIST (find_io_mapping_by_io),
         * so an auto-mapped range was invisible to it: a JUMP into one reported
         * "no IO mapping", the walker resynced straight to put, and every fence
         * in the skipped range was lost -- which strands a title spinning on
         * ctrl->ref with no way to see why. Both paths have to agree about what
         * is mapped. */
        IoMapping* m = find_free_mapping();
        if (m) {
            m->ea = ea_page; m->io = io; m->size = 0x100000u; m->active = 1;
            s_io_mapping_count++;
        } else {
            printf("[cellGcmSys] WARNING: auto-map has no free IO mapping slot; "
                   "the FIFO will not be able to walk io 0x%08X\n", io);
        }
        printf("[cellGcmSys] AddressToOffset: auto-mapped ea 0x%08X -> io 0x%08X\n",
               ea_page, io);
        vm_write32(off_ea, io | (address & 0xFFFFFu));
        return CELL_OK;
    }

    printf("[cellGcmSys] WARNING: AddressToOffset failed for 0x%08X\n", address);
    vm_write32(off_ea, 0);
    { static int _d = -1; if (_d < 0) _d = getenv("A2O_FAILDBG") ? 1 : 0;
      if (_d) { static int _n = 0; if (_n++ < 12)
          fprintf(stderr, "[A2O] FAILED ea=0x%08X (not in local or IO space)%c",
                  address, 10); } }
    return CELL_GCM_ERROR_FAILURE;
}

/* IO-offset space bump allocator for main-memory mappings. Starts PAST the
 * Init command-buffer region: handing out io 0 (the old s_local_mem_allocated
 * bump, which begins at 0) remapped the FIFO's own io page -- demosaic's
 * cellGcmMapMainMemory(sys heap) got offset 0, io2ea(0) then resolved into its
 * heap (all zeros) and the RSX walker consumed every frame's commands as
 * no-ops (no draws, label fence never written, guest waited forever). */
static u32 s_io_alloc_next = 0;
static u32 gcm_io_alloc(u32 size)
{
    if (s_io_alloc_next == 0)
        s_io_alloc_next = (s_config.ioSize + 0xFFFFFu) & ~0xFFFFFu;
    if (s_io_alloc_next < 0x100000u) s_io_alloc_next = 0x100000u;
    u32 io = s_io_alloc_next;
    s_io_alloc_next += (size + 0xFFFFFu) & ~0xFFFFFu;
    return io;
}

/* NID: 0x2A6FBA9C */
s32 cellGcmMapMainMemory(u32 ea, u32 size, u32* offset)
{
    /* Log the REQUEST before validating it. Every rejection below used to
     * happen before the only printf in this function, so a title whose
     * mapping we refused looked -- in the log -- like a title that never asked.
     * Virtua Fighter 5 then fails cellGcmAddressToOffset ~976 times a boot for
     * addresses immediately past the region it did get, draws 20 times instead
     * of thousands, and never flips; the refusal that would explain it was
     * invisible. Same lesson as the savedata early returns. */
    printf("[cellGcmSys] MapMainMemory(ea=0x%08X, size=0x%X)\n", ea, size);

    if (!offset) {
        printf("[cellGcmSys] MapMainMemory REFUSED: offset out-param is NULL\n");
        return CELL_GCM_ERROR_INVALID_VALUE;
    }
    /* Size and EA must both be 1MB aligned. */
    if (size == 0 || (size & 0xFFFFF) != 0) {
        printf("[cellGcmSys] MapMainMemory REFUSED: size 0x%X is not a non-zero multiple of 1MB\n", size);
        return CELL_GCM_ERROR_INVALID_ALIGNMENT;
    }
    if ((ea & 0xFFFFF) != 0) {
        printf("[cellGcmSys] MapMainMemory REFUSED: ea 0x%08X is not 1MB aligned\n", ea);
        return CELL_GCM_ERROR_INVALID_ALIGNMENT;
    }

    /* Allocate a fresh IO region past the Init command-buffer window. */
    u32 io_offset = gcm_io_alloc(size);

    IoMapping* mapping = find_free_mapping();
    if (!mapping) {
        printf("[cellGcmSys] WARNING: no free IO mapping slots\n");
        return CELL_GCM_ERROR_FAILURE;
    }

    mapping->ea     = ea;
    mapping->io     = io_offset;
    mapping->size   = size;
    mapping->active = 1;
    s_io_mapping_count++;

    populate_offset_table(ea, io_offset, size);

    vm_write32((uint32_t)(uintptr_t)offset, io_offset);   /* guest out-param */
    return CELL_OK;
}

/* NID: 0x5A41C10F */
s32 cellGcmMapEaIoAddress(u32 ea, u32 io, u32 size)
{
    /* Logged before validation, and every failure path named -- same reason as
     * cellGcmMapMainMemory above. Two of these returned silently AFTER the log
     * line as well, so even a call that got that far could vanish. */
    printf("[cellGcmSys] MapEaIoAddress(ea=0x%08X, io=0x%08X, size=0x%X)\n", ea, io, size);

    if ((ea & 0xFFFFF) != 0 || (io & 0xFFFFF) != 0) {
        printf("[cellGcmSys] MapEaIoAddress REFUSED: ea 0x%08X / io 0x%08X not 1MB aligned\n", ea, io);
        return CELL_GCM_ERROR_INVALID_ALIGNMENT;
    }
    if (size == 0 || (size & 0xFFFFF) != 0) {
        printf("[cellGcmSys] MapEaIoAddress REFUSED: size 0x%X is not a non-zero multiple of 1MB\n", size);
        return CELL_GCM_ERROR_INVALID_ALIGNMENT;
    }
    if (find_mapping_by_ea(ea) != NULL) {
        printf("[cellGcmSys] MapEaIoAddress REFUSED: ea 0x%08X is already mapped\n", ea);
        return CELL_GCM_ERROR_ADDRESS_OVERWRAP;
    }

    IoMapping* mapping = find_free_mapping();
    if (!mapping) {
        printf("[cellGcmSys] MapEaIoAddress REFUSED: no free IO mapping slots\n");
        return CELL_GCM_ERROR_FAILURE;
    }

    mapping->ea     = ea;
    mapping->io     = io;
    mapping->size   = size;
    mapping->active = 1;
    s_io_mapping_count++;

    populate_offset_table(ea, io, size);

    return CELL_OK;
}

/* NID: 0xDB23E867 (disambiguation by context) */
s32 cellGcmUnmapEaIoAddress(u32 ea)
{
    IoMapping* mapping = find_mapping_by_ea(ea);
    if (!mapping)
        return CELL_GCM_ERROR_FAILURE;

    printf("[cellGcmSys] UnmapEaIoAddress(ea=0x%08X)\n", ea);

    clear_offset_table(mapping->ea, mapping->io, mapping->size);
    mapping->active = 0;
    s_io_mapping_count--;

    return CELL_OK;
}

/* NID: 0x3B9BD5BD */
s32 cellGcmUnmapIoAddress(u32 io)
{
    IoMapping* mapping = find_mapping_by_io(io);
    if (!mapping)
        return CELL_GCM_ERROR_FAILURE;

    printf("[cellGcmSys] UnmapIoAddress(io=0x%08X)\n", io);

    clear_offset_table(mapping->ea, mapping->io, mapping->size);
    mapping->active = 0;
    s_io_mapping_count--;

    return CELL_OK;
}

/* NID: 0xC47D0812 */
s32 cellGcmIoOffsetToAddress(u32 ioOffset, u32* ea)
{
    uint32_t ea_ea = (uint32_t)(uintptr_t)ea;   /* guest out-param */
    if (!ea_ea)
        return CELL_GCM_ERROR_INVALID_VALUE;

    u32 page = ioOffset >> 20;
    if (page < 65536 && s_ea_address_table[page] != 0xFFFF) {
        u32 ea_page = s_ea_address_table[page];
        vm_write32(ea_ea, (ea_page << 20) | (ioOffset & 0xFFFFF));
        return CELL_OK;
    }

    printf("[cellGcmSys] WARNING: IoOffsetToAddress failed for 0x%08X\n", ioOffset);
    vm_write32(ea_ea, 0);
    return CELL_GCM_ERROR_FAILURE;
}

/* Resolve an RSX FIFO offset (from a vertex-array / texture / surface method)
 * to a guest effective address the backend can read via vm_base + addr.
 *
 * An RSX offset refers to either IO-mapped *main* memory or *local* video
 * memory, distinguished on hardware by a per-object location bit that the
 * command stream no longer carries by the time the backend sees it. Resolve by
 * table: if the offset's 1MB page is IO-mapped, it's main memory; otherwise it
 * is local video memory (localAddress + offset). IO mappings are sparse (the
 * command/IO window is a few MB) while local objects sit high in the local
 * heap, so this disambiguates every real case — only offsets inside the small
 * IO window are treated as main. */
u32 cellGcmResolveOffset(u32 offset)
{
    u32 page = offset >> 20;
    /* A page the guest derived from a LOCAL EA resolves to VRAM even when the
     * IO table also covers that page number (overlapping offset spaces). */
    if (page < sizeof(s_local_offset_page) && s_local_offset_page[page])
        return s_config.localAddress + offset;
    if (page < 65536) {
        u16 ea_page = s_ea_address_table[page];
        if (ea_page != 0 && ea_page != 0xFFFF)
            return ((u32)ea_page << 20) | (offset & 0xFFFFF);
    }
    return s_config.localAddress + offset;
}

/* IO-table-first resolve: skip the local-page shortcut and ask the IO offset
 * table, falling back to VRAM only if the page is unmapped. cellGcmResolveOffset
 * prefers local for any page the guest ever derived from a local EA, which is
 * right for a title that really does keep the data in VRAM but wrong for one
 * that builds its textures in main memory on pages whose numbers happen to
 * collide. Returns 0 when the IO table has no mapping, so a caller can tell
 * "not IO-mapped" from "IO-mapped at 0". */
u32 cellGcmResolveIO(u32 offset)
{
    u32 page = offset >> 20;
    if (page < 65536) {
        u16 ea_page = s_ea_address_table[page];
        if (ea_page != 0 && ea_page != 0xFFFF)
            return ((u32)ea_page << 20) | (offset & 0xFFFFF);
    }
    return 0;
}

/* Location-aware resolve. RSX offsets are TWO overlapping number spaces --
 * LOCAL (VRAM, ea = localAddress + offset) and MAIN (IO-mapped, via the
 * offset table). cellGcmResolveOffset guesses table-first, which breaks when
 * a title's IO region is large enough to cover the same page numbers as its
 * local allocations (gcm/cube: ioSize 16MB, FP ucode at local 0xB90000 --
 * table hit returned the empty command-buffer EA instead of VRAM). Callers
 * that KNOW the location (texture format bits, SET_SHADER_PROGRAM bits) must
 * use this. `local` != 0 -> local memory. */
u32 cellGcmResolveLocated(int local, u32 offset)
{
    if (local)
        return s_config.localAddress + offset;
    return cellGcmResolveOffset(offset);
}

/* ---------------------------------------------------------------------------
 * Label / report / timestamp
 * -----------------------------------------------------------------------*/

/* NID: 0xF80196C1 */
u32* cellGcmGetLabelAddress(u8 index)
{
    if (index >= CELL_GCM_MAX_LABEL_COUNT) {
        printf("[cellGcmSys] WARNING: GetLabelAddress index %u out of range\n", index);
        return NULL;
    }
    return (u32*)(uintptr_t)(GCM_LABEL_GUEST_BASE + (u32)index * GCM_LABEL_STRIDE);
}

/* NID: 0x8572ADE4 */
CellGcmReportData* cellGcmGetReportDataAddress(u32 index)
{
    if (index >= CELL_GCM_MAX_REPORT_COUNT) {
        printf("[cellGcmSys] WARNING: GetReportDataAddress index %u out of range\n", index);
        return NULL;
    }
    return &s_report_data[index];
}

/* NID: 0x97FC4B73 */
/* NID: 0x99D397AC. The value NV4097_GET_REPORT stored at this index (the
 * walker fills it). Unregistered, every call returned a faked 0. */
u32 cellGcmGetReport(u32 type, u32 index)
{
    { static int n = 0;
      if (n++ < 8 || (n % 2000) == 0) printf("[cellGcmSys] GetReport(type=%u, index=%u) -> %u%c", type, index,
                          index < CELL_GCM_MAX_REPORT_COUNT ? s_report_data[index].value : 0u, 10); }
    if (index >= CELL_GCM_MAX_REPORT_COUNT) return 0;
    return s_report_data[index].value;
}

u64 cellGcmGetTimeStamp(u32 index)
{
    if (index >= CELL_GCM_MAX_REPORT_COUNT)
        return 0;

    /*
     * On real hardware this reads the RSX timestamp for a given report index.
     * We return the host timestamp in nanoseconds as a reasonable approximation.
     */
    s_report_data[index].timestamp = get_timestamp_ns();
    return s_report_data[index].timestamp;
}

/* ---------------------------------------------------------------------------
 * Tile / Zcull configuration
 * -----------------------------------------------------------------------*/

/* NID: 0x0B4B62D5 */
s32 cellGcmSetTile(u8 index, u8 location, u32 offset, u32 size,
                   u32 pitch, u8 comp, u16 base, u8 bank)
{
    if (index >= CELL_GCM_MAX_TILE_COUNT)
        return CELL_GCM_ERROR_INVALID_VALUE;

    printf("[cellGcmSys] SetTile(index=%u, loc=%u, offset=0x%X, size=0x%X, pitch=%u)\n",
           index, location, offset, size, pitch);

    s_tiles[index].offset = offset;
    s_tiles[index].size   = size;
    s_tiles[index].pitch  = pitch;
    s_tiles[index].format = comp;
    s_tiles[index].base   = base;
    s_tiles[index].bank   = bank;
    s_tiles[index].bound  = 0;

    /* Build tile register value (simplified) */
    s_tiles[index].tile  = (location << 0) | (pitch << 8);
    s_tiles[index].limit = offset + size - 1;

    return CELL_OK;
}

/* NID: 0x06EDEA25 */
s32 cellGcmSetZcull(u8 index, u32 offset, u32 width, u32 height,
                    u32 cullStart, u32 zFormat, u32 aaFormat,
                    u32 zcullDir, u32 zcullFormat,
                    u32 sFunc, u32 sRef, u32 sMask)
{
    if (index >= CELL_GCM_MAX_ZCULL_COUNT)
        return CELL_GCM_ERROR_INVALID_VALUE;

    printf("[cellGcmSys] SetZcull(index=%u, offset=0x%X, %ux%u)\n",
           index, offset, width, height);

    s_zcull[index].offset      = offset;
    s_zcull[index].width       = width;
    s_zcull[index].height      = height;
    s_zcull[index].cullStart   = cullStart;
    s_zcull[index].zFormat     = zFormat;
    s_zcull[index].aaFormat    = aaFormat;
    s_zcull[index].zcullDir    = zcullDir;
    s_zcull[index].zcullFormat = zcullFormat;
    s_zcull[index].sFunc       = sFunc;
    s_zcull[index].sRef        = sRef;
    s_zcull[index].sMask       = sMask;
    s_zcull[index].bound       = 0;

    return CELL_OK;
}

/* NID: 0x2BB1F1E5 */
s32 cellGcmBindTile(u8 index)
{
    if (index >= CELL_GCM_MAX_TILE_COUNT)
        return CELL_GCM_ERROR_INVALID_VALUE;

    printf("[cellGcmSys] BindTile(index=%u)\n", index);
    s_tiles[index].bound = 1;
    return CELL_OK;
}

/* NID: 0x9DC04436 (the EBOOT's import; not 0x1F61F9D3). The whole zcull
 * region is bound here (T2: PSL1GHT rsx/gcm_sys.h gcmBindZcull, 12
 * parameters; T3: inFamous 2's call at 0x4EFC74 passes all twelve, the
 * 9th..12th at SP+0x70..0x88, which the generated ELFv1 thunk reads).
 * Declared with the index alone, the region it bound was never set. Zcull
 * itself is not modelled: as a conservative early reject it should change
 * neither the picture nor a ZPASS count (an inference, not a hardware
 * measurement; rsx_report.c). A binding outside libgcm's alignment rules is
 * logged and bound as given. */
s32 cellGcmBindZcull(u8 index, u32 offset, u32 width, u32 height,
                     u32 cullStart, u32 zFormat, u32 aaFormat,
                     u32 zcullDir, u32 zcullFormat,
                     u32 sFunc, u32 sRef, u32 sMask)
{
    if (index >= CELL_GCM_MAX_ZCULL_COUNT)
        return CELL_GCM_ERROR_INVALID_VALUE;

    const rsx_zcull_binding b = { offset, width, height, cullStart, zFormat, aaFormat,
                                  zcullDir, zcullFormat, sFunc, sRef, sMask, 1 };
    const u32 bad = rsx_zcull_bind(index, &b);
    printf("[cellGcmSys] BindZcull(index=%u, offset=0x%X, %ux%u, cullStart=0x%X, zFormat=%u, "
           "aaFormat=%u, dir=%u, format=%u, sFunc=%u, sRef=0x%X, sMask=0x%X)\n",
           index, offset, width, height, cullStart, zFormat, aaFormat, zcullDir,
           zcullFormat, sFunc, sRef, sMask);
    if (bad) printf("[cellGcmSys] BindZcull(index=%u): outside libgcm's rules, mask 0x%X (1 offset, "
                    "2 width, 4 height, 8 cullStart, 16 zFormat, 32 dir, 64 format, 128 sFunc): "
                    "bound as given\n", index, bad);
    s_zcull[index].offset      = offset;
    s_zcull[index].width       = width;
    s_zcull[index].height      = height;
    s_zcull[index].cullStart   = cullStart;
    s_zcull[index].zFormat     = zFormat;
    s_zcull[index].aaFormat    = aaFormat;
    s_zcull[index].zcullDir    = zcullDir;
    s_zcull[index].zcullFormat = zcullFormat;
    s_zcull[index].sFunc       = sFunc;
    s_zcull[index].sRef        = sRef;
    s_zcull[index].sMask       = sMask;
    s_zcull[index].bound       = 1;
    return CELL_OK;
}

/* NID: 0x75843042 */
s32 cellGcmUnbindTile(u8 index)
{
    if (index >= CELL_GCM_MAX_TILE_COUNT)
        return CELL_GCM_ERROR_INVALID_VALUE;

    printf("[cellGcmSys] UnbindTile(index=%u)\n", index);
    s_tiles[index].bound = 0;
    return CELL_OK;
}

/* NID: 0xA093BE1C */
s32 cellGcmUnbindZcull(u8 index)
{
    if (index >= CELL_GCM_MAX_ZCULL_COUNT)
        return CELL_GCM_ERROR_INVALID_VALUE;

    printf("[cellGcmSys] UnbindZcull(index=%u)\n", index);
    s_zcull[index].bound = 0;
    rsx_zcull_unbind(index);
    return CELL_OK;
}

/* ---------------------------------------------------------------------------
 * Misc
 * -----------------------------------------------------------------------*/

/* NID: 0x107BF789
 * SDK prototype (cell/gcm.h): uint32_t cellGcmGetTiledPitchSize(const uint32_t size)
 * -- returns the pitch BY VALUE in r3 (no out-pointer!). The old signature here
 * took (size, u32* pitch-out) and returned a status code, so every caller got 0
 * / an error code as its "pitch" -- gcm/cube's `bne` on the result then skipped
 * its entire config+framebuffer-alloc block (GetConfiguration never ran, local
 * memory base stayed 0, AddressToOffset(0) auto-mapped a bogus IO alias, and the
 * FIFO teleported into it). Returns 0 only for size > max, like hardware. */
u32 cellGcmGetTiledPitchSize(u32 size)
{
    u32 r = 0;
    /* Smallest valid tiled pitch >= size (RSX supports only specific pitches). */
    if (size) {
        for (int i = 0; i < s_valid_pitch_count; i++) {
            if (s_valid_pitches[i] >= size) { r = s_valid_pitches[i]; break; }
        }
    }
    { static int _n=0; if (_n++<4) fprintf(stderr, "[cellGcmSys] GetTiledPitchSize(0x%X) -> 0x%X\n", size, r); }
    return r;
}

/* NID: 0xBC982946 */
void cellGcmSetDebugOutputLevel(u32 level)
{
    printf("[cellGcmSys] SetDebugOutputLevel(level=%u)\n", level);
    s_debug_level = level;
}

/* ---------------------------------------------------------------------------
 * Additional functions needed by Tokyo Jungle
 * -----------------------------------------------------------------------*/

/* Notify data area — similar to report data, 16 bytes per slot */
static u8 s_notify_data[256 * 16];

void* cellGcmGetNotifyDataAddress(u32 index)
{
    if (index >= 256) return NULL;
    return &s_notify_data[index * 16];
}

/* Timestamp location — returns CELL_GCM_LOCATION_LOCAL or MAIN */
/* The Location suffix names an ARGUMENT, not an out-parameter: it is the
 * caller saying which memory the report lives in, CELL_GCM_LOCATION_LOCAL or
 * _MAIN, exactly as cellGcmGetReportDataLocation and
 * cellGcmGetReportDataAddressLocation take it three hundred lines below. This
 * one alone was declared u32* and treated the value as a guest address to
 * write the location INTO, which inverts the parameter and loses the return.
 *
 * A title passing CELL_GCM_LOCATION_MAIN therefore had a 1 taken for an
 * effective address, and vm_write32 stored four bytes at guest address 1.
 * Yakuza: Dead Souls does that during display setup and dies there.
 *
 * It returns the timestamp, like cellGcmGetTimeStamp, whose body this is with
 * a location the report table does not distinguish. */
u64 cellGcmGetTimeStampLocation(u32 index, u32 location)
{
    (void)location;

    if (index >= CELL_GCM_MAX_REPORT_COUNT)
        return 0;

    s_report_data[index].timestamp = get_timestamp_ns();
    return s_report_data[index].timestamp;
}

/* SetTileInfo — alternative to SetTile with same parameters */
s32 cellGcmSetTileInfo(u8 index, u8 location, u32 offset, u32 size,
                       u32 pitch, u8 comp, u16 base, u8 bank)
{
    /* Delegates to existing SetTile */
    return cellGcmSetTile(index, location, offset, size, pitch, comp, base, bank);
}

/* Default FIFO size — configures command buffer size before init */
static u32 s_default_fifo_size = 0x40000; /* 256KB default */

s32 cellGcmSetDefaultFifoSize(u32 size)
{
    printf("[cellGcmSys] SetDefaultFifoSize(0x%X)\n", size);
    s_default_fifo_size = size;
    return CELL_OK;
}

/* Internal flip commands — called directly by some games */
/* libgcm's internal exports pass the command context FIRST -- taking
 * bufferId as arg1 made the range check eat the context pointer, so the
 * flip counter never advanced (wave: presents free-ran 4x per frame,
 * layout flashing/zooming). */
/* NID 0x21397818 is gcmSetFlipCommand (PSL1GHT libgcm_sys exports.h) -- it
 * was misassigned to cellGcmGetLabelAddress (real NID 0xF80196C1), so every
 * import-based flip (LBP: cellGcmSetFlip -> stub 0x7482FC(ctx, id)) landed
 * in the label getter and no flip was EVER issued: the intro-movie pump ran,
 * drew, "flipped" into the wrong function, and the screen stayed black. */
/* NID: 0x21397818 */
s32 _cellGcmSetFlipCommand(void* ctx, u32 bufferId)
{
    const int f = gcm_flip_into_fifo((u32)(uintptr_t)ctx, bufferId);
    { static int dbg = -1; static unsigned long long n = 0;
      if (dbg < 0) dbg = getenv("GCM_FLIPCOUNT") ? 1 : 0;
      if (dbg && (++n <= 8ull || (n % 100ull) == 0))
          fprintf(stderr, "[flipsrc] _cellGcmSetFlipCommand #%llu ctx=0x%X fifo=%d begin=0x%X end=0x%X cur=0x%X io(cur)=0x%X%c",
                  n, (u32)(uintptr_t)ctx, f, vm_read32((u32)(uintptr_t)ctx), vm_read32((u32)(uintptr_t)ctx + 4),
                  vm_read32((u32)(uintptr_t)ctx + 8), gcm_ea2io(vm_read32((u32)(uintptr_t)ctx + 8)), 10); }
    if (f)
        return gcm_flip_request(bufferId, 1, 0);
    return cellGcmSetFlipCommand(bufferId);
}

/* NID: 0xD8F88E1A */
s32 _cellGcmSetFlipCommandWithWaitLabel(void* ctx, u32 bufferId,
                                        u32 labelIndex, u32 labelValue)
{
    { static int dbg = -1; static unsigned long long n = 0;
      if (dbg < 0) dbg = getenv("GCM_FLIPCOUNT") ? 1 : 0;
      if (dbg && (++n <= 8ull || (n % 100ull) == 0))
          fprintf(stderr, "[flipsrc] _cellGcmSetFlipCommandWithWaitLabel #%llu ctx=0x%X label=%u val=0x%X%c",
                  n, (u32)(uintptr_t)ctx, labelIndex, labelValue, 10); }
    return cellGcmSetFlipCommandWithWaitLabel(bufferId, labelIndex, labelValue);
}

/* ---------------------------------------------------------------------------
 * Additional functions (RPCS3 parity)
 * -----------------------------------------------------------------------*/

/* FIFO command buffer callback — called when put pointer wraps.
 * In recomp we don't have a real GPU consuming FIFO, so this is a no-op. */
s32 cellGcmCallback(void* context, u32 count)
{
    (void)context;
    (void)count;
    return CELL_OK;
}

/* Map RSX local memory — returns the base address and size of local VRAM */
s32 cellGcmMapLocalMemory(u32* address, u32* size)
{
    if (!address || !size)
        return CELL_GCM_ERROR_INVALID_VALUE;

    /* Guest out-params, like every other pointer parameter in this file. */
    vm_write32((uint32_t)(uintptr_t)address, s_config.localAddress);
    vm_write32((uint32_t)(uintptr_t)size,    s_config.localSize);

    printf("[cellGcmSys] MapLocalMemory(address=0x%08X, size=0x%X)\n",
           s_config.localAddress, s_config.localSize);
    return CELL_OK;
}

/* Shutdown RSX — clear all state */
void cellGcmTerminate(void)
{
    printf("[cellGcmSys] Terminate\n");

    s_gcm_initialized = 0;
    s_flip_mode   = CELL_GCM_DISPLAY_VSYNC;
    s_flip_status = CELL_GCM_FLIP_STATUS_DONE;
    s_debug_level = CELL_GCM_DEBUG_LEVEL0;
    s_vblank_count = 0;
    s_io_map_reserved = 0;
    s_default_fifo_mode = 0;
    GCM_USER_STORE(0);
    GCM_USER_PENDING_STORE(0);

    memset(s_display_buffers, 0, sizeof(s_display_buffers));
    memset(s_display_buffer_set, 0, sizeof(s_display_buffer_set));
    memset(&s_config, 0, sizeof(s_config));
    memset(&s_control, 0, sizeof(s_control));
    memset(s_io_mappings, 0, sizeof(s_io_mappings));
    memset(s_tiles, 0, sizeof(s_tiles));
    memset(s_zcull, 0, sizeof(s_zcull));
    memset(s_report_data, 0, sizeof(s_report_data));
    memset(s_labels, 0, sizeof(s_labels));
    memset(s_io_address_table, 0xFF, sizeof(s_io_address_table));
    memset(s_ea_address_table, 0xFF, sizeof(s_ea_address_table));

    s_flip_handler     = NULL;
    s_vblank_handler   = NULL;
    s_user_handler     = NULL;
    s_second_v_handler = NULL;
    s_graphics_handler = NULL;
    s_queue_handler    = NULL;
    s_local_mem_allocated = 0;
    s_io_mapping_count = 0;
    /* Unmapped = 0xFFFF. The tables are static (zero-initialized), so without
     * this every unmapped EA page silently aliased io page 0 (and vice versa),
     * producing plausible-but-wrong offsets instead of a translation failure. */
    memset(s_io_address_table, 0xFF, sizeof(s_io_address_table));
    memset(s_ea_address_table, 0xFF, sizeof(s_ea_address_table));
    s_current_display_buffer_id = 0;
    s_last_flip_time = 0;
}

/* Return remaining IO map space (256MB total IO space minus already mapped) */
u32 cellGcmGetMaxIoMapSize(void)
{
    /* RSX has a 256MB IO address window */
    u32 total_io = 256 * 1024 * 1024;
    u32 used = 0;

    for (int i = 0; i < CELL_GCM_MAX_IO_MAPPINGS; i++) {
        if (s_io_mappings[i].active)
            used += s_io_mappings[i].size;
    }

    return (used < total_io) ? (total_io - used) : 0;
}

/* Reserve IO map space (pre-allocation for future mappings) */
s32 cellGcmReserveIoMapSize(u32 size)
{
    u32 max_size = cellGcmGetMaxIoMapSize();
    if (size > max_size - s_io_map_reserved)
        return CELL_GCM_ERROR_FAILURE;

    s_io_map_reserved += size;
    return CELL_OK;
}

/* Unreserve IO map space */
s32 cellGcmUnreserveIoMapSize(u32 size)
{
    if (size > s_io_map_reserved)
        return CELL_GCM_ERROR_FAILURE;

    s_io_map_reserved -= size;
    return CELL_OK;
}

/* Return incrementing VBlank counter */
u32 cellGcmGetVBlankCount(void)
{
    /* Approximate: increment each time queried (games use this for timing) */
    return s_vblank_count++;
}

/* Return tile info for a given index */
CellGcmTileInfo* cellGcmGetTileInfo(u8 index)
{
    if (index >= CELL_GCM_MAX_TILE_COUNT) {
        printf("[cellGcmSys] WARNING: GetTileInfo index %u out of range\n", index);
        return NULL;
    }
    return &s_tiles[index];
}

/* Return zcull info for a given index */
CellGcmZcullInfo* cellGcmGetZcullInfo(u8 index)
{
    if (index >= CELL_GCM_MAX_ZCULL_COUNT) {
        printf("[cellGcmSys] WARNING: GetZcullInfo index %u out of range\n", index);
        return NULL;
    }
    return &s_zcull[index];
}

/* Return display buffer info by index */
CellGcmDisplayInfo* cellGcmGetDisplayInfo(u32 index)
{
    if (index >= CELL_GCM_MAX_DISPLAY_BUFFER_NUM) {
        printf("[cellGcmSys] WARNING: GetDisplayInfo index %u out of range\n", index);
        return NULL;
    }
    return &s_display_buffers[index];
}

/* Set default FIFO mode (before init) */
void cellGcmInitDefaultFifoMode(s32 mode)
{
    printf("[cellGcmSys] InitDefaultFifoMode(mode=%d)\n", mode);
    s_default_fifo_mode = mode;
}

/* Set command buffer to defaults (reset put/get pointers) */
void cellGcmSetDefaultCommandBuffer(void)
{
    printf("[cellGcmSys] SetDefaultCommandBuffer\n");
    s_control.put = 0;
    s_control.get = 0;
    s_control.ref = 0;

    /* On hardware this re-points gCellGcmCurrentContext at the default context
     * cellGcmInit built. Zeroing a host-side struct is not that: a title that
     * calls it to go back to the big default buffer stays on whatever smaller
     * segment it had switched to.
     *
     * GCM_DEFAULT_CTX_REPOINT=1 does the real thing -- write our context's EA
     * into the guest variable cellGcmInit's ctx_out pointed at, and rewind that
     * context. Off by default because a title managing its own segment chain
     * may hold pointers into the old one; this exists to be measured, not
     * assumed.
     *
     * Measured once now, on Virtua Fighter 5, which is the case this was
     * written for. VF5's AMGL keeps its own command buffers (it repoints
     * gCellGcmCurrentContext at a 512 KB segment of its own inside the 4 MB it
     * maps) and calls this entry to recover when one fills. Getting a host-side
     * struct zeroed instead leaves it on the exhausted segment, so it allocates
     * another, fills that, and asks again:
     *
     *     [AMGL]:[ERROR] Command Buffer Overflow!   x91, 636 calls to here
     *
     * With the repoint: **0 overflows**, and the command packets reaching the
     * draw engine go from 12,756 to 15,097 over the same five minutes. Still
     * one title's evidence, so still opt-in -- but it is no longer unmeasured,
     * and a port whose title manages its own segments should try it. */
    if (getenv("GCM_DEFAULT_CTX_REPOINT") && s_gcm_ctx_out_ea && s_gcm_context_ea) {
        vm_write32(s_gcm_context_ea + 0x8, vm_read32(s_gcm_context_ea + 0x0));
        vm_write32(s_gcm_ctx_out_ea, s_gcm_context_ea);
        printf("[cellGcmSys] SetDefaultCommandBuffer: repointed "
               "gCellGcmCurrentContext@0x%08X -> 0x%08X\n",
               s_gcm_ctx_out_ea, s_gcm_context_ea);
    }
}

/* Debug dump — no-op in recomp */
void cellGcmDumpGraphicsError(void)
{
    printf("[cellGcmSys] DumpGraphicsError (no-op)\n");
}

/* Default command word size: 0x400 (1024) words */
u32 cellGcmGetDefaultCommandWordSize(void)
{
    return 0x400;
}

/* Default segment word size: 0x100 (256) words */
u32 cellGcmGetDefaultSegmentWordSize(void)
{
    return 0x100;
}

/* Immediate flip — perform flip right now */
s32 cellGcmSetFlipImmediate(u32 bufferId)
{
    printf("[cellGcmSys] SetFlipImmediate(bufferId=%u)\n", bufferId);
    return cellGcmSetFlipCommand(bufferId);
}

/* Set flip status directly */
void cellGcmSetFlipStatus(u32 status)
{
    s_flip_status = status;
}

/* Store graphics handler callback */
void cellGcmSetGraphicsHandler(CellGcmGraphicsHandler handler)
{
    printf("[cellGcmSys] SetGraphicsHandler(%p)\n", (void*)(size_t)handler);
    s_graphics_handler = handler;
}

/* Store queue handler callback */
void cellGcmSetQueueHandler(CellGcmQueueHandler handler)
{
    printf("[cellGcmSys] SetQueueHandler(%p)\n", (void*)(size_t)handler);
    s_queue_handler = handler;
}

/* Set second V frequency */
void cellGcmSetSecondVFrequency(u32 freq)
{
    printf("[cellGcmSys] SetSecondVFrequency(%u)\n", freq);
    s_second_v_frequency = freq;
}

/* Set VBlank frequency */
void cellGcmSetVBlankFrequency(u32 freq)
{
    printf("[cellGcmSys] SetVBlankFrequency(%u)\n", freq);
    s_vblank_frequency = freq;
}

/* Store user command value */
void cellGcmSetUserCommand(u32 cmd)
{
    GCM_USER_STORE(cmd);
}

/* Called when a FIFO consumer retires a user-interrupt method. Publishing
 * the cause and pending marker is atomic; guest code runs later in the pump.
 * Like the driver cause register, multiple pending commands coalesce. */
void cellGcmQueueUserCommand(u32 cmd)
{
    GCM_USER_STORE(cmd);
    GCM_USER_PENDING_STORE((1ULL << 32) | cmd);
}

/* Invalidate a tile region (unbind + clear) */
s32 cellGcmSetInvalidateTile(u8 index)
{
    if (index >= CELL_GCM_MAX_TILE_COUNT)
        return CELL_GCM_ERROR_INVALID_VALUE;

    printf("[cellGcmSys] SetInvalidateTile(index=%u)\n", index);

    s_tiles[index].bound = 0;
    memset(&s_tiles[index], 0, sizeof(CellGcmTileInfo));
    return CELL_OK;
}

/* EA IO address remap — stub, sorting not needed in recomp */
void cellGcmSortRemapEaIoAddress(void)
{
    /* No-op: IO address remapping not required for recomp */
}

/* Report data with location parameter */
CellGcmReportData* cellGcmGetReportDataAddressLocation(u32 index, u32 location)
{
    (void)location;  /* We only have one report area */

    if (index >= CELL_GCM_MAX_REPORT_COUNT) {
        printf("[cellGcmSys] WARNING: GetReportDataAddressLocation index %u out of range\n", index);
        return NULL;
    }
    return &s_report_data[index];
}

/* Get report value at index with location */
u32 cellGcmGetReportDataLocation(u32 index, u32 location)
{
    (void)location;

    if (index >= CELL_GCM_MAX_REPORT_COUNT)
        return 0;

    return s_report_data[index].value;
}

/* ---------------------------------------------------------------------------
 * VRAM upload registry
 *
 * A title whose texture uploads land at an address that does not match the
 * offset it later programs into SET_TEXTURE_OFFSET leaves the sampler reading
 * untouched memory. Recording what was uploaded lets the texture path find the
 * real bytes by size instead of trusting the offset. Diagnostic bridge: it is
 * a lookup, not a fix for the offset bookkeeping itself.
 * -----------------------------------------------------------------------*/
#define RSX_UPLOAD_LOG 256
static struct { u32 dst, size; int claimed; } s_uploads[RSX_UPLOAD_LOG];
static u32 s_upload_n;

void rsx_note_vram_upload(u32 dst_ea, u32 size)
{
    if (!size) return;
    s_uploads[s_upload_n % RSX_UPLOAD_LOG].dst     = dst_ea;
    s_uploads[s_upload_n % RSX_UPLOAD_LOG].size    = size;
    s_uploads[s_upload_n % RSX_UPLOAD_LOG].claimed = 0;
    s_upload_n++;
}

/* OLDEST unclaimed upload of exactly `want` bytes, claimed on return. Matching
 * by size alone hands every same-sized surface the same image; consuming them in
 * order pairs the Nth bind of a size with the Nth upload of that size, which is
 * the order a title loads and then draws its materials in. Returns 0 if none. */
u32 rsx_find_vram_upload(u32 want)
{
    u32 n = s_upload_n < RSX_UPLOAD_LOG ? s_upload_n : RSX_UPLOAD_LOG;
    u32 first = s_upload_n > RSX_UPLOAD_LOG ? s_upload_n - RSX_UPLOAD_LOG : 0;
    for (u32 i = 0; i < n; i++) {
        u32 idx = (first + i) % RSX_UPLOAD_LOG;
        if (s_uploads[idx].size == want && !s_uploads[idx].claimed) {
            s_uploads[idx].claimed = 1;
            return s_uploads[idx].dst;
        }
    }
    return 0;
}

/* Let the same pairing repeat next frame. */
void rsx_reset_upload_claims(void)
{
    for (u32 i = 0; i < RSX_UPLOAD_LOG; i++) s_uploads[i].claimed = 0;
}

/* ---------------------------------------------------------------------------
 * sys_rsx_* bridge (libs/video/sys_rsx.c)
 *
 * A PS3 firmware module links libgcm statically and drives RSX through the lv2
 * syscalls instead of importing cellGcmSys, so none of the HLE entry points above
 * ever run. Everything the FIFO walker needs is still here -- it just has to be
 * reachable from the syscall layer. These four accessors are that surface; the
 * walker, the method decoder and rsx_live_draw are untouched.
 * -----------------------------------------------------------------------*/

/* Bring the GCM state up the way cellGcmInit would, minus the IO window (the
 * driver maps that itself with sys_rsx_context_iomap). Returns the guest base of
 * RSX local memory, which is what sys_rsx_memory_allocate hands back. */
u32 cellGcm_syscall_bringup(u32 local_size)
{
    if (!s_gcm_initialized)
        cellGcmInit(0x10000, 0, 0);
    if (local_size)
        s_config.localSize = local_size;
    s_gcm_syscall_mode = 1;
    return s_config.localAddress;
}

/* Guest EA of the put/get/ref triple. The driver gets this as
 * sys_rsx_context_allocate's lpar_dma_control + 0x40 (verified in the image:
 * `lwz r3,0x18(r9)` / `addi r3,r3,64`), so the syscall returns this minus 0x40
 * and the driver's own flushes land exactly where the walker reads. */
u32 cellGcm_control_guest_addr(void) { return GCM_CONTROL_GUEST_ADDR; }

/* sys_rsx_context_iomap / iounmap: the same 1MB-page offset table
 * cellGcmMapEaIoAddress fills, which is what gcm_io2ea() and every offset
 * resolution read. */
void cellGcm_syscall_iomap(u32 ea, u32 io, u32 size)
{
    populate_offset_table(ea, io, size);
    if (s_io_mapping_count < CELL_GCM_MAX_IO_MAPPINGS) {
        s_io_mappings[s_io_mapping_count].ea     = ea;
        s_io_mappings[s_io_mapping_count].io     = io;
        s_io_mappings[s_io_mapping_count].size   = size;
        s_io_mappings[s_io_mapping_count].active = 1;
        s_io_mapping_count++;
    }
    if (!s_config.ioSize) { s_config.ioAddress = ea; s_config.ioSize = size; }
}

void cellGcm_syscall_iounmap(u32 io, u32 size)
{
    u32 page = io >> 20;
    u32 ea = (page < 65536 && s_ea_address_table[page] != 0xFFFF)
             ? ((u32)s_ea_address_table[page] << 20) : 0;
    if (ea) clear_offset_table(ea, io, size);
}

/* sys_rsx_context_attribute(0x001): the driver's explicit FIFO reset. Move the
 * walker with it -- leaving s_fifo_getoff where it was makes the next drain walk
 * from a stale offset through whatever the driver has since overwritten. */
void cellGcm_syscall_set_fifo(u32 put, u32 get)
{
    vm_write32(GCM_CONTROL_GUEST_ADDR + 0, put);
    vm_write32(GCM_CONTROL_GUEST_ADDR + 4, get);
    s_fifo_getoff  = get;
    s_fifo_calloff = 0;
    s_acq_pos = 0xFFFFFFFFu;
}

/* ---------------------------------------------------------------------------
 * Save states: cellGcmSys's part of the GCM_ section (runtime/savestate/
 * ss_state.h; engine design 6.2)
 *
 * The section is registered in libs/system/cellSysmodule.c, with its TIME
 * anchors: this file only describes its part -- a field list, a check, the
 * fence queue's runs, the immediate-mode vertices, two ages, and the load's
 * teardown / restore / after-release steps -- and calls nothing of the
 * save-state engine (the glue there reads the image), so the test that
 * builds it alone (libs/video/tests/test_gcm_user_command.c) still links.
 *
 * What the guest can observe of cellGcm and the RSX, and everything that
 * decides what the FIFO walker does next, as plain values: the configuration
 * and IO maps, flips and the interrupts not yet delivered, the guest's
 * handlers, tiles / zcull / reports, the walker's position, park, acquire and
 * its watchdogs' memory, the 2D engines and the command processor's register
 * file -- gcm_ss.inc, one FIELDS record "gcm" -- then the fences queued for
 * paced publication (BLOB "ref_queue", u32s oldest first: the ring normalised
 * to head 0) and the vertices of an immediate-mode primitive the walker is
 * inside (BLOB "imm_verts", usually empty). Labels, the control register and
 * the offset tables the guest indexes are guest memory (GMEM). The walker's
 * two wait timers are TIME anchors (their ages, below).
 *
 * Everything here is read on the frame-clock thread -- the walker's own --
 * with every guest PPU thread and SPU parked and the GPU idle, so nothing
 * else touches these variables: no lock, no allocation, no logging.
 *
 * What a load (M4c) does with it is at the end of the file (the load's
 * part): "gcm" back with ss_read_fields, the queue as head 0 / tail n, the
 * vertices into rsx_imm_ss_verts(), the walker's watch and pacing reset, its
 * two timers re-anchored, a pending flip dropped, and after the release
 * every dirty flag of s_rsx_state set. The zcull bindings are rsx_report.c's
 * record (rsx_report_ss_restore). s_last_flip_time and the report timestamps
 * are get_timestamp_ns() values on the one guest clock (guest_clock.h): the
 * load sets that clock to the snapshot's instant, so they come back as raw
 * values -- within one process; a slot loaded into another one (M5) needs
 * the clock's epoch carried.
 * -------------------------------------------------------------------------*/
extern u32 g_rsx_last_reference;      /* rsx_commands.c: the last NV406E_SET_REFERENCE */
extern u32 g_rsx_sem_off;             /* rsx_commands.c: NV4097_SET_SEMAPHORE_OFFSET */
void* rsx_imm_ss_verts(u32* bytes);   /* rsx_commands.c: the immediate-mode vertices */

static const ss_field k_gcm_fields[] = {
#define SS_F(v)   SS_FIELD(v),
#define SS_FV(v)  { #v, (void*)(uintptr_t)&(v), (uint32_t)sizeof(v), 0u },
#define SS_FVH(v) { #v, (void*)(uintptr_t)&(v), (uint32_t)sizeof(v), (uint32_t)SS_FF_HOST },
#include "gcm_ss.inc"
#undef SS_FVH
#undef SS_FV
#undef SS_F
};
const ss_list cellGcmSys_ss_list = SS_LIST("gcm", k_gcm_fields);

/* Strict eligibility, the GCM part of engine design 4.2: nobody inside the
 * handler pump (it calls guest handlers; a thread there cannot park, so this
 * is the assertion that none is), and the walker at rest -- caught up with
 * `put`, or standing on a self-jump park or at a SEMAPHORE_ACQUIRE. A pass
 * that stopped at a flip with the next frame behind it is not at rest. (The
 * coordinator judges the same from cellGcm_ss_walker_info before it gets
 * here; this is the section's own word, after the GPU went idle.) 0, or
 * SS_REASON_GPU with the blocker in why. */
int cellGcmSys_ss_check(char* why, size_t n)
{
#ifdef _WIN32
    if (s_gcm_pumping) {
        snprintf(why, n, "a thread is delivering the vblank / flip / user handlers (ppu_gcm_pump)");
        return SS_REASON_GPU;
    }
#endif
    const u32 put = vm_read32(GCM_CONTROL_GUEST_ADDR + 0);
    if (s_fifo_getoff != put && s_park_off != s_fifo_getoff && s_acq_pos != s_fifo_getoff) {
        snprintf(why, n, "the FIFO walker is not at rest (get=0x%X put=0x%X park=0x%X acquire=0x%X)",
                 s_fifo_getoff, put, s_park_off, s_acq_pos);
        return SS_REASON_GPU;
    }
    return 0;
}

/* The fences queued for paced publication, oldest first, as the ring's two
 * runs: *a (*na bytes), then *b (*nb bytes). Head and tail count freely (the
 * overflow drops the oldest), so at most GCM_REF_QLEN are live, in at most
 * two runs of the ring. */
void cellGcmSys_ss_ref_queue(const void** a, uint32_t* na, const void** b, uint32_t* nb)
{
    const u32 h = s_ref_qhead, t = s_ref_qtail;
    const u32 q = t - h < GCM_REF_QLEN ? t - h : GCM_REF_QLEN;
    const u32 i0 = h % GCM_REF_QLEN;
    const u32 run = GCM_REF_QLEN - i0 < q ? GCM_REF_QLEN - i0 : q;
    *a = &s_ref_q[i0];
    *na = run * 4u;
    *b = &s_ref_q[0];
    *nb = (q - run) * 4u;
}

/* An immediate-mode primitive cut by `put`: the vertices it has so far
 * (imm_count is 0 outside SET_BEGIN_END, and never above the array), *n
 * bytes of them; *cap the array's size. Either pointer may be NULL. */
const void* cellGcmSys_ss_imm_verts(uint64_t* n, uint64_t* cap)
{
    u32 c = 0;
    const void* v = rsx_imm_ss_verts(&c);
    uint64_t nb = (uint64_t)s_rsx_state.imm_count * (RSX_MAX_VERTEX_ATTRIBS * 16u);
    if (nb > c) nb = c;
    if (n) *n = nb;
    if (cap) *cap = c;
    return v;
}

/* The most bytes this part can add: the fields (1.4 MB, s_report_data the
 * most of it, each with room for its name), a full fence queue and a full
 * immediate-mode primitive. Outside a stop. */
uint64_t cellGcmSys_ss_size(void)
{
    uint64_t n = 0, cap = 0;
    for (uint32_t i = 0; i < cellGcmSys_ss_list.n; i++)
        n += (uint64_t)cellGcmSys_ss_list.f[i].size + 64u;
    (void)cellGcmSys_ss_imm_verts(NULL, &cap);
    return n + GCM_REF_QLEN * 4u + cap;
}

/* The walker's two wait timers are ps3_ms_now() instants: host time, which
 * the guest never sees, so they are TIME anchors of their AGE at the capture
 * (0 when the walker stands at no acquire / park -- s_acq_pos / s_park_off
 * say which), turned back into instants on the load's clock (M4c: t0 = now -
 * age). Copied raw they would be the old session's instants, and the first
 * pass after a load would find a grace (GCM_SEMA_ACQUIRE, GCM_PARK_GRACE_MS)
 * long gone and skip past the label the guest waits for. The age includes
 * the part of the stop before the capture, which cellGcm_ss_walker_rebase
 * hands back only at the release: well under a tenth of either grace. */
uint64_t cellGcmSys_ss_acq_age(void)
{
    const unsigned long long now = ps3_ms_now();
    return (s_acq_pos != 0xFFFFFFFFu && now > s_acq_t0) ? now - s_acq_t0 : 0;
}
uint64_t cellGcmSys_ss_park_age(void)
{
    const unsigned long long now = ps3_ms_now();
    return (s_park_off != 0xFFFFFFFFu && now > s_park_t0) ? now - s_park_t0 : 0;
}

/* ---- the load (M4c) --------------------------------------------------------
 * cellSysmodule.c's GCM_ teardown / restore / after_release call these, on
 * the frame-clock thread -- the walker's own, so the walker cannot run in
 * between -- with every guest thread discarded (none inside ppu_gcm_pump,
 * none polling the ref register) and the GPU idle (ss_state.h "THE LOAD").
 * No lock: nothing else can touch these variables until the release. */

/* Teardown, the old state's guest memory still in place: the idle wait's
 * watch back to "none" (gen / kicked keep counting, so a poke never takes an
 * old generation for a new one), the fence queue emptied, the per-iteration
 * early flag and the publication pacing cleared, and the handler pump's busy
 * flag dropped -- a thread discarded inside ppu_gcm_pump (inside a guest
 * handler) never reached GCM_PUMP_LEAVE, and left set the flag would stop
 * every vblank / flip / user handler for good. The kick event and the locks
 * are kept. Everything else stays the session's until the restore. */
void cellGcmSys_ss_teardown(void)
{
    s_wake.kind = GCM_WAKE_NONE;
    s_pass_early = 0;
    s_ref_qhead = 0;
    s_ref_qtail = 0;
    s_ref_poll_pub = 0;
    s_ref_walk_pub = 0;
    GCM_PUMP_LEAVE();
}

/* The image's two blobs, by size alone (GCM_'s check_image, the world
 * running; and again in the restore): "ref_queue" whole fences, at most a
 * full queue; "imm_verts" whole vertices, at most the array. 0, or 1 with
 * the blob and its size in why. */
int cellGcmSys_ss_check_blobs(uint64_t nrefq, uint64_t nimm, char* why, size_t n)
{
    u32 cap = 0;
    (void)rsx_imm_ss_verts(&cap);
    const uint64_t vb = RSX_MAX_VERTEX_ATTRIBS * 16u;
    if (nrefq % 4u || nrefq > GCM_REF_QLEN * 4u) {
        if (why && n) snprintf(why, n, "ref_queue: %llu bytes (whole fences, at most %u)",
                               (unsigned long long)nrefq, GCM_REF_QLEN * 4u);
        return 1;
    }
    if (nimm % vb || nimm > cap) {
        if (why && n) snprintf(why, n, "imm_verts: %llu bytes (whole %llu-byte vertices, at most %u)",
                               (unsigned long long)nimm, (unsigned long long)vb, cap);
        return 1;
    }
    return 0;
}

/* Restore, right after the glue read "gcm" back into the statics
 * (ss_read_fields: every name and size checked). First the counts the walker
 * and the method decoder index host arrays with -- the image is not trusted
 * -- then what the record does not hold: the queued fences (refq, nrefq
 * bytes, oldest first) as head 0 / tail n; the immediate-mode vertices (imm,
 * nimm bytes: exactly s_rsx_state.imm_count of them); the watch, pacing and
 * pump flag as the teardown left them; the walker's two wait timers re-
 * anchored from their ages at the capture (the TIME anchors gcm.acq_age_ms /
 * gcm.park_age_ms) -- the release then adds the time from here to the
 * release (cellGcm_ss_walker_rebase), so a grace runs on from where the save
 * stopped it. And a pending flip is dropped: the frame clock would present
 * the reset renderer's batch, not the snapshot's frame. The next flip
 * presents; the guest sees nothing (s_flip_pending is host state, the
 * fidelity check skips it). 0, or 1 with the field and its value in why
 * (past the point of no return: the load then ends the process). */
int cellGcmSys_ss_restore(const void* refq, uint64_t nrefq, const void* imm, uint64_t nimm,
                          uint64_t acq_age, uint64_t park_age, char* why, size_t n)
{
    if (cellGcmSys_ss_check_blobs(nrefq, nimm, why, n)) return 1;
    u32 cap = 0;
    void* verts = rsx_imm_ss_verts(&cap);
    const uint64_t vb = RSX_MAX_VERTEX_ATTRIBS * 16u;
    if ((uint64_t)s_rsx_state.imm_count * vb != nimm) {
        if (why && n) snprintf(why, n, "gcm.s_rsx_state.imm_count: %u, but imm_verts holds %llu vertices",
                               s_rsx_state.imm_count, (unsigned long long)(nimm / vb));
        return 1;
    }
    const char* bad = NULL;
    long long v = 0, hi = 0;
#define GCM_SS_BAD(cond, name, val, max) \
    do { if (!bad && (cond)) { bad = (name); v = (long long)(val); hi = (long long)(max); } } while (0)
    GCM_SS_BAD(s_spu_blk_w < 0 || s_spu_blk_w >= GCM_SPU_BLK_N, "s_spu_blk_w", s_spu_blk_w, GCM_SPU_BLK_N - 1);
    GCM_SS_BAD(s_io_mapping_count < 0 || s_io_mapping_count > CELL_GCM_MAX_IO_MAPPINGS, "s_io_mapping_count",
               s_io_mapping_count, CELL_GCM_MAX_IO_MAPPINGS);
    GCM_SS_BAD(s_current_display_buffer_id >= CELL_GCM_MAX_DISPLAY_BUFFER_NUM, "s_current_display_buffer_id",
               s_current_display_buffer_id, CELL_GCM_MAX_DISPLAY_BUFFER_NUM - 1);
    GCM_SS_BAD(s_rsx_state.vp_ucode_bytes > sizeof s_rsx_state.vp_ucode, "s_rsx_state.vp_ucode_bytes",
               s_rsx_state.vp_ucode_bytes, sizeof s_rsx_state.vp_ucode);
    GCM_SS_BAD(s_rsx_state.vp_ucode_write > sizeof s_rsx_state.vp_ucode, "s_rsx_state.vp_ucode_write",
               s_rsx_state.vp_ucode_write, sizeof s_rsx_state.vp_ucode);
#undef GCM_SS_BAD
    if (bad) {
        if (why && n) snprintf(why, n, "gcm.%s: %lld (0..%lld)", bad, v, hi);
        return 1;
    }
    cellGcmSys_ss_teardown();             /* (the watch, the pacing, the pump flag; the queue head 0) */
    if (nrefq) memcpy(s_ref_q, refq, (size_t)nrefq);
    s_ref_qtail = (u32)(nrefq / 4u);
    if (nimm) memcpy(verts, imm, (size_t)nimm);
    s_flip_pending = 0;
    const unsigned long long now = ps3_ms_now();
    s_acq_t0  = (s_acq_pos  != 0xFFFFFFFFu && acq_age  < now) ? now - acq_age  : 0;
    s_park_t0 = (s_park_off != 0xFFFFFFFFu && park_age < now) ? now - park_age : 0;
    return 0;
}

/* After the release (the world runs again; the walker -- this thread -- has
 * not run since the restore): every dirty flag of the register file set, so
 * the next draw hands the backend the whole state again. The renderer
 * dropped everything it derived from the old state (rsx_d3d12_backend_ss_
 * reset), while the restored s_rsx_state carries the snapshot's flags,
 * mostly clear: a register the snapshot's frame had already pushed would
 * never reach the reset renderer (critique H9). The constants' dirty range
 * becomes all of them. Here and not in the restore: the fidelity check
 * compares s_rsx_state with the image, flags included. */
void cellGcmSys_ss_after_release(void)
{
    rsx_state* st = &s_rsx_state;
    st->surface_dirty = st->viewport_dirty = st->blend_dirty = st->depth_dirty = 1;
    st->stencil_dirty = st->texture_dirty = st->vertex_dirty = 1;
    st->color_mask_dirty = st->alpha_dirty = st->shader_dirty = 1;
    st->vp_dirty = 1;
    for (int i = 0; i < RSX_MAX_TEXTURES; i++) st->textures[i].dirty = 1;
    for (int i = 0; i < RSX_MAX_VERTEX_TEXTURES; i++) st->vertex_textures[i].dirty = 1;
    st->vertex_constants_dirty = 1;
    st->vertex_constants_lo = 0;
    st->vertex_constants_hi = RSX_MAX_VERTEX_CONSTANTS - 1;
}
