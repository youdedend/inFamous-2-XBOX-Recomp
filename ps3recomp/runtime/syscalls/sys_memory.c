/*
 * ps3recomp - Memory management syscalls (implementation)
 */

#include "sys_memory.h"
#include "../savestate/ss_state.h"   /* save-state KMEM records (M4b) */
#include <stdio.h>
#include <string.h>

/* ---------------------------------------------------------------------------
 * Globals
 * -----------------------------------------------------------------------*/
sys_mem_alloc_info       g_sys_mem_allocs[SYS_MEMORY_ALLOC_MAX];
sys_mem_container_info   g_sys_mem_containers[SYS_MEMORY_CONTAINER_MAX];
sys_mmapper_shared_info  g_sys_mmapper_shared[SYS_MMAPPER_SHARED_MAX];

/* Bump allocator for main memory pool.
 * Starts after a reasonable offset to avoid the low addresses used by ELF. */
uint32_t g_sys_mem_bump_ptr = 0;

/* Total user memory size (default 213 MB, after kernel reservation) */
#define SYS_MEM_USER_TOTAL  (213 * 1024 * 1024)

/* Guest window handed out by sys_memory_allocate / sys_mmapper.
 * 0x40000000+ matches where the real lv2 places these allocations (verified
 * against an RPCS3 boot log of Yakuza: Dead Souls); the window is outside
 * the pre-committed main region, so pages are committed on demand. */
#define SYS_MEM_ALLOC_BASE  0x40000000u
#define SYS_MEM_ALLOC_END   0x50000000u

static uint32_t s_total_allocated = 0;

/* Guest threads are real host threads; serialize the bump allocator. */
#ifdef _WIN32
static SRWLOCK s_bump_lock = SRWLOCK_INIT;
static void bump_lock(void)   { AcquireSRWLockExclusive(&s_bump_lock); }
static void bump_unlock(void) { ReleaseSRWLockExclusive(&s_bump_lock); }
#else
#include <pthread.h>
static pthread_mutex_t s_bump_mtx = PTHREAD_MUTEX_INITIALIZER;
static void bump_lock(void)   { pthread_mutex_lock(&s_bump_mtx); }
static void bump_unlock(void) { pthread_mutex_unlock(&s_bump_mtx); }
#endif

static void write_be32(uint32_t addr, uint32_t val)
{
    uint32_t* p = (uint32_t*)vm_to_host(addr);
#if __BYTE_ORDER__ == __ORDER_LITTLE_ENDIAN__ || defined(_WIN32)
    val = ((val >> 24) & 0xFF) | ((val >> 8) & 0xFF00) |
          ((val <<  8) & 0xFF0000) | ((val << 24) & 0xFF000000u);
#endif
    *p = val;
}

/* ---------------------------------------------------------------------------
 * sys_memory_allocate
 *
 * r3 = size
 * r4 = flags (page size)
 * r5 = pointer to receive allocated address (u32*)
 * -----------------------------------------------------------------------*/
int64_t sys_memory_allocate(ppu_context* ctx)
{
    uint32_t size      = LV2_ARG_U32(ctx, 0);
    uint32_t flags     = LV2_ARG_U32(ctx, 1);
    uint32_t addr_out  = LV2_ARG_PTR(ctx, 2);

    fprintf(stderr, "[sys_memory] allocate(size=0x%X, flags=0x%X)\n",
            size, flags);

    /* Determine alignment based on page size flags */
    uint32_t alignment;
    if (flags & SYS_MEMORY_PAGE_SIZE_1M) {
        alignment = 0x100000; /* 1 MB */
    } else {
        alignment = 0x10000;  /* 64 KB */
    }

    size = VM_ALIGN_UP(size, alignment);

    if (size == 0)
        return (int64_t)(int32_t)CELL_EINVAL;

    bump_lock();

    /* Initialize bump pointer on first call */
    if (g_sys_mem_bump_ptr == 0)
        g_sys_mem_bump_ptr = SYS_MEM_ALLOC_BASE;

    /* Align bump pointer */
    g_sys_mem_bump_ptr = VM_ALIGN_UP(g_sys_mem_bump_ptr, alignment);

    /* Check if we have room */
    if (g_sys_mem_bump_ptr + size > SYS_MEM_ALLOC_END) {
        bump_unlock();
        return (int64_t)(int32_t)CELL_ENOMEM;
    }

    /* Find a free allocation slot */
    int slot = -1;
    for (int i = 0; i < SYS_MEMORY_ALLOC_MAX; i++) {
        if (!g_sys_mem_allocs[i].active) { slot = i; break; }
    }
    if (slot < 0) {
        bump_unlock();
        return (int64_t)(int32_t)CELL_ENOMEM;
    }

    uint32_t alloc_addr = g_sys_mem_bump_ptr;
    g_sys_mem_bump_ptr += size;
    s_total_allocated += size;

    sys_mem_alloc_info* a = &g_sys_mem_allocs[slot];
    a->active       = 1;       /* claim the slot before unlocking */
    a->addr         = alloc_addr;
    a->size         = size;
    a->container_id = 0;
    a->page_size    = alignment;  /* 0x100000 (1M) or 0x10000 (64K) */

    bump_unlock();

    /* Commit the pages (window is outside the pre-committed main region);
     * fresh commits are already zeroed by the OS */
    if (vm_commit(alloc_addr, size) != CELL_OK) {
        a->active = 0;
        return (int64_t)(int32_t)CELL_ENOMEM;
    }

    fprintf(stderr, "[sys_memory] allocate -> 0x%08X\n", alloc_addr);

    if (addr_out != 0) {
        write_be32(addr_out, alloc_addr);
    }

    return CELL_OK;
}

/* ---------------------------------------------------------------------------
 * sys_memory_free
 *
 * r3 = address
 * -----------------------------------------------------------------------*/
int64_t sys_memory_free(ppu_context* ctx)
{
    uint32_t addr = LV2_ARG_U32(ctx, 0);

    for (int i = 0; i < SYS_MEMORY_ALLOC_MAX; i++) {
        if (g_sys_mem_allocs[i].active && g_sys_mem_allocs[i].addr == addr) {
            s_total_allocated -= g_sys_mem_allocs[i].size;
            g_sys_mem_allocs[i].active = 0;
            return CELL_OK;
        }
    }

    return (int64_t)(int32_t)CELL_EINVAL;
}

/* ---------------------------------------------------------------------------
 * sys_memory_get_user_memory_size
 *
 * r3 = pointer to output struct: { u32 total, u32 available }
 * -----------------------------------------------------------------------*/
int64_t sys_memory_get_user_memory_size(ppu_context* ctx)
{
    uint32_t out_addr = LV2_ARG_PTR(ctx, 0);

    fprintf(stderr, "[sys_memory] get_user_memory_size()\n");
    if (out_addr != 0) {
        uint32_t total = SYS_MEM_USER_TOTAL;
        uint32_t avail = total - s_total_allocated;
        write_be32(out_addr + 0, total);
        write_be32(out_addr + 4, avail);
    }

    return CELL_OK;
}

/* ---------------------------------------------------------------------------
 * sys_memory_get_page_attribute (syscall 351 / 0x15F)
 *
 * r3 = address to query
 * r4 = pointer to sys_page_attribute_t:
 *        +0x00 attribute   (u64)
 *        +0x08 access_right(u64)
 *        +0x10 page_size   (u32)   <- the field titles actually check
 *        +0x14 pad         (u32)
 *
 * Was unimplemented (fell through to the return-0 stub), so the output struct
 * was never filled -> callers reading page_size got stack garbage. Dantelion2's
 * graphics init (func_009F6D40) queries a 1MB-page buffer and only proceeds to
 * construct a sub-object when page_size == 0x100000; the stub made it take the
 * failure path, leaving that sub-object NULL -> later null-deref crash.
 * -----------------------------------------------------------------------*/
int64_t sys_memory_get_page_attribute(ppu_context* ctx)
{
    uint32_t addr     = LV2_ARG_U32(ctx, 0);
    uint32_t attr_out = LV2_ARG_PTR(ctx, 1);

    /* Report the page size of the allocation containing addr. */
    uint32_t page_size = 0x10000;  /* default 64K */
    for (int i = 0; i < SYS_MEMORY_ALLOC_MAX; i++) {
        if (g_sys_mem_allocs[i].active &&
            addr >= g_sys_mem_allocs[i].addr &&
            addr <  g_sys_mem_allocs[i].addr + g_sys_mem_allocs[i].size) {
            page_size = g_sys_mem_allocs[i].page_size ? g_sys_mem_allocs[i].page_size : 0x10000;
            break;
        }
    }

    if (attr_out != 0) {
        write_be32(attr_out + 0x00, 0);          /* attribute    (hi) */
        write_be32(attr_out + 0x04, 0x00040000); /* attribute    (lo) PROT_READ_WRITE-ish */
        write_be32(attr_out + 0x08, 0);          /* access_right (hi) */
        write_be32(attr_out + 0x0C, 0x00000008); /* access_right (lo) PPU_THREAD-ish */
        write_be32(attr_out + 0x10, page_size);  /* page_size */
        write_be32(attr_out + 0x14, 0);          /* pad */
    }
    return CELL_OK;
}

/* ---------------------------------------------------------------------------
 * sys_memory_container_create
 *
 * r3 = pointer to receive container ID (u32*)
 * r4 = size
 * -----------------------------------------------------------------------*/
int64_t sys_memory_container_create(ppu_context* ctx)
{
    uint32_t id_out_addr = LV2_ARG_PTR(ctx, 0);
    uint32_t size        = LV2_ARG_U32(ctx, 1);

    int slot = -1;
    for (int i = 0; i < SYS_MEMORY_CONTAINER_MAX; i++) {
        if (!g_sys_mem_containers[i].active) { slot = i; break; }
    }
    if (slot < 0)
        return (int64_t)(int32_t)CELL_EAGAIN;

    sys_mem_container_info* c = &g_sys_mem_containers[slot];
    c->active     = 1;
    c->total_size = size;
    c->used_size  = 0;

    uint32_t container_id = (uint32_t)(slot + 1);
    if (id_out_addr != 0) {
        write_be32(id_out_addr, container_id);
    }

    return CELL_OK;
}

/* ---------------------------------------------------------------------------
 * sys_memory_container_destroy
 *
 * r3 = container_id
 * -----------------------------------------------------------------------*/
int64_t sys_memory_container_destroy(ppu_context* ctx)
{
    uint32_t container_id = LV2_ARG_U32(ctx, 0);

    if (container_id == 0 || container_id > SYS_MEMORY_CONTAINER_MAX)
        return (int64_t)(int32_t)CELL_ESRCH;

    sys_mem_container_info* c = &g_sys_mem_containers[container_id - 1];
    if (!c->active)
        return (int64_t)(int32_t)CELL_ESRCH;

    c->active = 0;
    return CELL_OK;
}

/* ---------------------------------------------------------------------------
 * sys_memory_container_get_size
 *
 * r3 = container_id
 * r4 = pointer to output struct: { u32 total, u32 used }
 * -----------------------------------------------------------------------*/
int64_t sys_memory_container_get_size(ppu_context* ctx)
{
    uint32_t container_id = LV2_ARG_U32(ctx, 0);
    uint32_t out_addr     = LV2_ARG_PTR(ctx, 1);

    if (container_id == 0 || container_id > SYS_MEMORY_CONTAINER_MAX)
        return (int64_t)(int32_t)CELL_ESRCH;

    sys_mem_container_info* c = &g_sys_mem_containers[container_id - 1];
    if (!c->active)
        return (int64_t)(int32_t)CELL_ESRCH;

    if (out_addr != 0) {
        write_be32(out_addr + 0, c->total_size);
        write_be32(out_addr + 4, c->used_size);
    }

    return CELL_OK;
}

/* ---------------------------------------------------------------------------
 * sys_mmapper_allocate_address
 *
 * r3 = size
 * r4 = flags
 * r5 = alignment
 * r6 = pointer to receive address (u32*)
 * -----------------------------------------------------------------------*/
int64_t sys_mmapper_allocate_address(ppu_context* ctx)
{
    uint32_t size      = LV2_ARG_U32(ctx, 0);
    /* uint32_t flags  = LV2_ARG_U32(ctx, 1); */
    uint32_t alignment = LV2_ARG_U32(ctx, 2);
    uint32_t addr_out  = LV2_ARG_PTR(ctx, 3);

    if (alignment == 0) alignment = 0x10000;
    size = VM_ALIGN_UP(size, alignment);

    bump_lock();

    if (g_sys_mem_bump_ptr == 0)
        g_sys_mem_bump_ptr = SYS_MEM_ALLOC_BASE;

    g_sys_mem_bump_ptr = VM_ALIGN_UP(g_sys_mem_bump_ptr, alignment);

    if (g_sys_mem_bump_ptr + size > SYS_MEM_ALLOC_END) {
        bump_unlock();
        return (int64_t)(int32_t)CELL_ENOMEM;
    }

    uint32_t alloc_addr = g_sys_mem_bump_ptr;
    g_sys_mem_bump_ptr += size;

    bump_unlock();

    /* Commit the reserved region */
    vm_commit(alloc_addr, size);

    if (addr_out != 0) {
        write_be32(addr_out, alloc_addr);
    }

    return CELL_OK;
}

/* ---------------------------------------------------------------------------
 * sys_mmapper_free_address
 *
 * r3 = address
 * -----------------------------------------------------------------------*/
int64_t sys_mmapper_free_address(ppu_context* ctx)
{
    /* uint32_t addr = LV2_ARG_U32(ctx, 0); */
    (void)ctx;
    /* In our bump allocator we don't actually free, just acknowledge */
    return CELL_OK;
}

/* ---------------------------------------------------------------------------
 * sys_mmapper_allocate_shared_memory
 *
 * r3 = key
 * r4 = size
 * r5 = flags
 * r6 = pointer to receive shared mem ID (u32*)
 * -----------------------------------------------------------------------*/
int64_t sys_mmapper_allocate_shared_memory(ppu_context* ctx)
{
    uint64_t key      = LV2_ARG_U64(ctx, 0);
    uint32_t size     = LV2_ARG_U32(ctx, 1);
    /* uint32_t flags = LV2_ARG_U32(ctx, 2); */
    uint32_t id_out   = LV2_ARG_PTR(ctx, 3);

    int slot = -1;
    for (int i = 0; i < SYS_MMAPPER_SHARED_MAX; i++) {
        if (!g_sys_mmapper_shared[i].active) { slot = i; break; }
    }
    if (slot < 0)
        return (int64_t)(int32_t)CELL_EAGAIN;

    sys_mmapper_shared_info* s = &g_sys_mmapper_shared[slot];
    s->active = 1;
    s->size   = VM_ALIGN_UP(size, VM_PAGE_SIZE);
    s->key    = key;
    s->addr   = 0;

    uint32_t shm_id = (uint32_t)(slot + 1);
    if (id_out != 0) {
        write_be32(id_out, shm_id);
    }

    return CELL_OK;
}

/* ---------------------------------------------------------------------------
 * sys_mmapper_allocate_memory (lv2 341)
 *
 * r3 = pointer to receive the allocated address (u32*)
 * r4 = size
 *
 * The ABI here was read off the caller rather than a header. GT5P's PDI device
 * worker calls this the moment it starts -- func_00941808 loads r3 with a
 * pointer and r4 with 0x300000, issues the syscall, retries on any non-zero
 * result, and on success immediately does `lwz r29, 0(r29)`, reading back
 * through the pointer it passed in r3.
 *
 * Answering CELL_OK without writing anything is the worst of both worlds: the
 * worker believes it has three megabytes, reads a null buffer back, and exits
 * on the spot -- which leaves the packed-filesystem device with no worker at
 * all and stalls asset loading. Answering an error is worse still, because the
 * caller retries forever.
 *
 * The flat VM has no distinction between reserving and mapping, so this hands
 * back committed guest memory directly and sys_mmapper_allocate_memory_from_
 * container below accepts it as already mapped.
 * -----------------------------------------------------------------------*/
int64_t sys_mmapper_allocate_memory(ppu_context* ctx)
{
    uint32_t addr_out = LV2_ARG_PTR(ctx, 0);
    uint32_t size     = LV2_ARG_U32(ctx, 1);

    if (size == 0)
        return (int64_t)(int32_t)CELL_EINVAL;

    size = VM_ALIGN_UP(size, VM_PAGE_SIZE);

    bump_lock();
    if (g_sys_mem_bump_ptr == 0)
        g_sys_mem_bump_ptr = SYS_MEM_ALLOC_BASE;
    g_sys_mem_bump_ptr = VM_ALIGN_UP(g_sys_mem_bump_ptr, VM_PAGE_SIZE);
    if (g_sys_mem_bump_ptr + size > SYS_MEM_ALLOC_END) {
        bump_unlock();
        return (int64_t)(int32_t)CELL_ENOMEM;
    }
    uint32_t addr = g_sys_mem_bump_ptr;
    g_sys_mem_bump_ptr += size;
    bump_unlock();

    vm_commit(addr, size);

    if (addr_out != 0)
        write_be32(addr_out, addr);

    { static int n = 0; if (n++ < 4)
        fprintf(stderr, "[sys_memory] mmapper_allocate_memory size=0x%X -> 0x%08X\n",
                size, addr); }

    return CELL_OK;
}

/* ---------------------------------------------------------------------------
 * sys_mmapper_allocate_memory_from_container (lv2 342)
 *
 * The same allocation charged to a container. GT5P calls it straight after 341
 * with the address 341 handed back, so with a flat VM there is nothing further
 * to do -- the memory is already committed and addressable.
 * -----------------------------------------------------------------------*/
int64_t sys_mmapper_allocate_memory_from_container(ppu_context* ctx)
{
    (void)ctx;
    return CELL_OK;
}

/* ---------------------------------------------------------------------------
 * sys_mmapper_map_shared_memory
 *
 * r3 = address (where to map)
 * r4 = shared mem ID
 * r5 = flags
 * -----------------------------------------------------------------------*/
int64_t sys_mmapper_map_shared_memory(ppu_context* ctx)
{
    uint32_t addr   = LV2_ARG_U32(ctx, 0);
    uint32_t shm_id = LV2_ARG_U32(ctx, 1);
    /* uint32_t flags = LV2_ARG_U32(ctx, 2); */

    if (shm_id == 0 || shm_id > SYS_MMAPPER_SHARED_MAX)
        return (int64_t)(int32_t)CELL_ESRCH;

    sys_mmapper_shared_info* s = &g_sys_mmapper_shared[shm_id - 1];
    if (!s->active)
        return (int64_t)(int32_t)CELL_ESRCH;

    /* Commit the memory at the specified address */
    int32_t rc = vm_commit(addr, s->size);
    if (rc != CELL_OK)
        return (int64_t)(int32_t)rc;

    s->addr = addr;
    memset(vm_to_host(addr), 0, s->size);

    return CELL_OK;
}

/* ---------------------------------------------------------------------------
 * Save states: sys_memory's records of the KMEM section (M4b; engine design
 * 5.2, 6.2). The section is ppu_sysprx.cpp's -- it gathers the guest address
 * space's allocators from four files -- and calls sys_memory_ss_capture with
 * every guest thread parked. The pages themselves are GMEM's; what comes back
 * from here is the bookkeeping that hands out the next ones and answers the
 * queries about the old ones:
 *   allocations  every live sys_memory_allocate block, keyed by its slot
 *   containers   every live container, keyed by its id (slot + 1)
 *   shared       every live mmapper shared block, keyed by its id
 *   sys_memory   the bump pointer and the total the guest has been handed
 *                (get_user_memory_size reports what is left of it)
 * The lists are exported for the section's layout hash.
 * -----------------------------------------------------------------------*/
static const ss_field k_ss_alloc_fields[] = {
    SS_MEMBER(sys_mem_alloc_info, addr), SS_MEMBER(sys_mem_alloc_info, size),
    SS_MEMBER(sys_mem_alloc_info, container_id), SS_MEMBER(sys_mem_alloc_info, page_size),
};
const ss_list g_ss_list_kmem_allocs = SS_LIST("allocations", k_ss_alloc_fields);
static const ss_field k_ss_container_fields[] = {
    SS_MEMBER(sys_mem_container_info, total_size), SS_MEMBER(sys_mem_container_info, used_size),
};
const ss_list g_ss_list_kmem_containers = SS_LIST("containers", k_ss_container_fields);
static const ss_field k_ss_shared_fields[] = {
    SS_MEMBER(sys_mmapper_shared_info, size), SS_MEMBER(sys_mmapper_shared_info, addr),
    SS_MEMBER(sys_mmapper_shared_info, key),
};
const ss_list g_ss_list_kmem_shared = SS_LIST("shared", k_ss_shared_fields);
static const ss_field k_ss_sysmem_fields[] = {
    SS_FIELD(g_sys_mem_bump_ptr), SS_FIELD(s_total_allocated),
};
const ss_list g_ss_list_kmem_sysmem = SS_LIST("sys_memory", k_ss_sysmem_fields);

/* Everything parked: plain reads of the tables (the bump lock is free -- an
 * allocation holds it only around its own bookkeeping, with no park point). */
int sys_memory_ss_capture(ss_writer* w)
{
    ss_recs_begin(w, &g_ss_list_kmem_allocs);
    for (int i = 0; i < SYS_MEMORY_ALLOC_MAX; i++)
        if (g_sys_mem_allocs[i].active) ss_recs_add(w, (uint32_t)i, &g_sys_mem_allocs[i]);
    ss_recs_end(w);
    ss_recs_begin(w, &g_ss_list_kmem_containers);
    for (int i = 0; i < SYS_MEMORY_CONTAINER_MAX; i++)
        if (g_sys_mem_containers[i].active) ss_recs_add(w, (uint32_t)i + 1, &g_sys_mem_containers[i]);
    ss_recs_end(w);
    ss_recs_begin(w, &g_ss_list_kmem_shared);
    for (int i = 0; i < SYS_MMAPPER_SHARED_MAX; i++)
        if (g_sys_mmapper_shared[i].active) ss_recs_add(w, (uint32_t)i + 1, &g_sys_mmapper_shared[i]);
    ss_recs_end(w);
    ss_write_fields(w, &g_ss_list_kmem_sysmem);
    return ss_writer_error(w);
}

/* The load (M4c; KMEM's restore and check_image, ppu_sysprx.cpp): the tables
 * as the image has them -- every slot it does not list free, every listed
 * one at its key -- and the bump pointer with the total handed out. No host
 * object is involved (the pages are MAPS / GMEM's), so there is no teardown;
 * the restore replaces the whole tables. Every guest thread is gone, so the
 * bump lock is free and not needed. apply 0 checks the keys only (the world
 * running; the statics record needs no check beyond its layout). */
int sys_memory_ss_restore(ss_reader* r, int apply)
{
    uint32_t seen[(SYS_MEMORY_ALLOC_MAX + 31) / 32];
    ss_recs_it it;
    uint32_t key;
    int k, e;
    memset(seen, 0, sizeof seen);
    if (apply) {
        memset(g_sys_mem_allocs,     0, sizeof(g_sys_mem_allocs));
        memset(g_sys_mem_containers, 0, sizeof(g_sys_mem_containers));
        memset(g_sys_mmapper_shared, 0, sizeof(g_sys_mmapper_shared));
    }
    if ((e = ss_recs_open(r, &g_ss_list_kmem_allocs, &it)) != 0) return e;
    for (;;) {
        sys_mem_alloc_info t;
        memset(&t, 0, sizeof t);
        if ((k = ss_recs_next(&it, &key, &t)) != 1) break;
        if (key >= SYS_MEMORY_ALLOC_MAX)                  /* (keyed by slot, from 0) */
            return ss_reader_fail(r, SS_E_CORRUPT, "allocations[%u]: no such slot", key);
        if (seen[key >> 5] & (1u << (key & 31u)))
            return ss_reader_fail(r, SS_E_CORRUPT, "allocations[%u]: listed twice", key);
        seen[key >> 5] |= 1u << (key & 31u);
        if (!apply) continue;
        t.active = 1;
        g_sys_mem_allocs[key] = t;
    }
    if (k < 0) return k;
    memset(seen, 0, sizeof seen);
    if ((e = ss_recs_open(r, &g_ss_list_kmem_containers, &it)) != 0) return e;
    for (;;) {
        sys_mem_container_info t;
        memset(&t, 0, sizeof t);
        if ((k = ss_recs_next(&it, &key, &t)) != 1) break;
        if (key < 1 || key > SYS_MEMORY_CONTAINER_MAX)
            return ss_reader_fail(r, SS_E_CORRUPT, "containers[%u]: no such container id", key);
        if (seen[(key - 1) >> 5] & (1u << ((key - 1) & 31u)))
            return ss_reader_fail(r, SS_E_CORRUPT, "containers[%u]: listed twice", key);
        seen[(key - 1) >> 5] |= 1u << ((key - 1) & 31u);
        if (!apply) continue;
        t.active = 1;
        g_sys_mem_containers[key - 1] = t;
    }
    if (k < 0) return k;
    memset(seen, 0, sizeof seen);
    if ((e = ss_recs_open(r, &g_ss_list_kmem_shared, &it)) != 0) return e;
    for (;;) {
        sys_mmapper_shared_info t;
        memset(&t, 0, sizeof t);
        if ((k = ss_recs_next(&it, &key, &t)) != 1) break;
        if (key < 1 || key > SYS_MMAPPER_SHARED_MAX)
            return ss_reader_fail(r, SS_E_CORRUPT, "shared[%u]: no such shared block id", key);
        if (seen[(key - 1) >> 5] & (1u << ((key - 1) & 31u)))
            return ss_reader_fail(r, SS_E_CORRUPT, "shared[%u]: listed twice", key);
        seen[(key - 1) >> 5] |= 1u << ((key - 1) & 31u);
        if (!apply) continue;
        t.active = 1;
        g_sys_mmapper_shared[key - 1] = t;
    }
    if (k < 0) return k;
    return apply ? ss_read_fields(r, &g_ss_list_kmem_sysmem) : SS_OK;
}

/* ---------------------------------------------------------------------------
 * Registration
 * -----------------------------------------------------------------------*/
void sys_memory_init(lv2_syscall_table* tbl)
{
    memset(g_sys_mem_allocs,     0, sizeof(g_sys_mem_allocs));
    memset(g_sys_mem_containers, 0, sizeof(g_sys_mem_containers));
    memset(g_sys_mmapper_shared, 0, sizeof(g_sys_mmapper_shared));
    g_sys_mem_bump_ptr = 0;
    s_total_allocated  = 0;

    lv2_syscall_register(tbl, SYS_MEMORY_ALLOCATE,             sys_memory_allocate);
    lv2_syscall_register(tbl, SYS_MEMORY_FREE,                 sys_memory_free);
    lv2_syscall_register(tbl, SYS_MEMORY_GET_USER_MEMORY_SIZE, sys_memory_get_user_memory_size);
    lv2_syscall_register(tbl, SYS_MEMORY_GET_PAGE_ATTRIBUTE,   sys_memory_get_page_attribute);
    lv2_syscall_register(tbl, SYS_MEMORY_CONTAINER_CREATE,     sys_memory_container_create);
    lv2_syscall_register(tbl, SYS_MEMORY_CONTAINER_DESTROY,    sys_memory_container_destroy);
    lv2_syscall_register(tbl, SYS_MEMORY_CONTAINER_GET_SIZE,   sys_memory_container_get_size);
    lv2_syscall_register(tbl, SYS_MMAPPER_ALLOCATE_ADDRESS,    sys_mmapper_allocate_address);
    lv2_syscall_register(tbl, SYS_MMAPPER_FREE_ADDRESS,        sys_mmapper_free_address);
    lv2_syscall_register(tbl, SYS_MMAPPER_ALLOCATE_SHARED_MEMORY, sys_mmapper_allocate_shared_memory);
    lv2_syscall_register(tbl, SYS_MMAPPER_MAP_SHARED_MEMORY,  sys_mmapper_map_shared_memory);
    lv2_syscall_register(tbl, 341, sys_mmapper_allocate_memory);
    lv2_syscall_register(tbl, 342, sys_mmapper_allocate_memory_from_container);
}
