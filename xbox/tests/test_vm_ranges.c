#include <stdint.h>
#include <stdio.h>
#include <sys/mman.h>
#include <unistd.h>

#include "../../ps3recomp/runtime/memory/vm.h"

uint8_t* vm_base = 0;
uint32_t ppu_vm_size = 0;
uint32_t ppu_hle_inject_base = 0x20000000u;

#define CHECK(c) do { const int _ok = !!(c); if (!_ok) { \
    fprintf(stderr, "vm_ranges: check failed at line %d: %s\n", __LINE__, #c); \
    return 1; } } while (0)

int main(void)
{
    const size_t mapping_size = 2u * 1024u * 1024u;
    void* mapping = mmap(0, mapping_size, PROT_READ | PROT_WRITE,
                         MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
    CHECK(mapping != MAP_FAILED);
    vm_base = (uint8_t*)mapping;
    ppu_vm_size = (uint32_t)mapping_size;

    CHECK(vm_commit(0, 0) == (int32_t)CELL_EINVAL);
    CHECK(vm_commit(UINT32_MAX, 2) == (int32_t)CELL_EINVAL);
    CHECK(vm_commit(0x1000, 0x1000) == CELL_OK);
    CHECK(vm_protect(0x1000, 0x1000, 1, 0, 0) == CELL_OK);
    CHECK(vm_protect(0x1000, 0x1000, 1, 1, 0) == CELL_OK);

    vm_stack_alloc alloc;
    vm_stack_alloc_init(&alloc);
    alloc.next_addr = 0x4000;
    alloc.region_end = 0x8000;
    CHECK(vm_stack_allocate(&alloc, 0x1000) == 0x5000);
    CHECK(alloc.next_addr == 0x6000);
    CHECK(vm_stack_allocate(&alloc, 0x10000) == 0);
    CHECK(alloc.next_addr == 0x6000);

    CHECK(munmap(mapping, mapping_size) == 0);
    vm_base = 0;
    ppu_vm_size = 0;
    puts("vm_ranges: PASS (bounds, protection, stack accounting)");
    return 0;
}
