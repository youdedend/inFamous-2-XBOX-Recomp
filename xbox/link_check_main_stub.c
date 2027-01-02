/* Minimal link-check stub for if2_uwp_runtime_link_check.exe.
 * Supplies ps3_app_main and the PPU-scaffold symbols (normally provided by
 * ppu_loader.cpp / ppu_fs.cpp in a full-lift build) so ps3recomp_runtime can
 * be linked and PE-audited without a lifted EBOOT. */
#include <stdint.h>
#include <stddef.h>

uint8_t* vm_base = NULL;
uint32_t ppu_vm_size = 0;
char ppu_vfs_root[512] = "";
uint32_t g_ww_lo = 0;
uint32_t g_ww_hi = 0;
int g_resv_store_active = 0;
void* g_active_ctx = NULL;
uint32_t g_barrier_sync_watch = 0;
uint32_t g_spu_image_src_ea = 0;
uint32_t g_spu_image_span = 0;
uint32_t g_spu_image_ls_start = 0;

void ps3_ww_report_inline(uint32_t addr, uint32_t size, uint64_t val) {
    (void)addr; (void)size; (void)val;
}
void ppu_resv_break_store(uint32_t addr) { (void)addr; }
void ppu_dump_guest_stack(void* ctx) { (void)ctx; }
void ppu_dump_bctrl_ring(void) {}
void ppu_log_host_chain(void) {}
int  ppu_guest_callstack(void* ctx, uint32_t* out, int max) {
    (void)ctx; (void)out; (void)max; return 0;
}
void ppu_guard_page(uint32_t ea) { (void)ea; }
uint32_t ps3_spu_image_source_ea(uint32_t ls_ea) { (void)ls_ea; return 0; }
uint32_t ppu_guest_caller(void) { return 0; }
void ps3_hle_register_ctx(void* ctx) { (void)ctx; }
void ppu_resv_register(void* ctx) { (void)ctx; }
void lbp_breadcrumb_dump(void) {}

uint8_t  vm_read8(uint32_t addr)  { (void)addr; return 0; }
uint16_t vm_read16(uint32_t addr) { (void)addr; return 0; }
uint32_t vm_read32(uint32_t addr) { (void)addr; return 0; }
uint64_t vm_read64(uint32_t addr) { (void)addr; return 0; }
void vm_write8(uint32_t addr, uint8_t v)   { (void)addr; (void)v; }
void vm_write16(uint32_t addr, uint16_t v) { (void)addr; (void)v; }
void vm_write32(uint32_t addr, uint32_t v) { (void)addr; (void)v; }
void vm_write64(uint32_t addr, uint64_t v) { (void)addr; (void)v; }

extern int cellAudioInit(void);
extern int rsx_d3d12_backend_init(uint32_t w, uint32_t h);

int ps3_app_main(int argc, char** argv) {
    (void)argv;
    if (argc == -999) {
        (void)cellAudioInit();
        (void)rsx_d3d12_backend_init(1280, 720);
    }
    return 0;
}
