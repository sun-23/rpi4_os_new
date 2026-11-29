#include "aarch64.h"
#include "kalloc.h"
#include "proc.h"
#include "shm.h"
#include "spinlock.h"
#include "vm.h"

#define MAX_SHM_REGIONS 16
#define MAX_SHM_PAGES 512 // รองรับสูงสุด 2 MB ต่อ 1 surface (เช่น 800x600x4)
#define SHM_CLIENT_BASE 0x50000000ULL
#define SHM_SERVER_BASE 0x60000000ULL
#define SHM_STRIDE 0x00400000ULL // 4 MB slot ต่อ region

/*
 * Reference counting model
 * ------------------------
 * Every physical page has one reference for the region itself (taken by
 * kalloc() when the region is created) plus one reference for each process
 * page table that maps it.  A mapping is only released by uvm_unmap()/
 * uvm_free(), so a page can never be freed while some process still has it
 * mapped.  Previously sys_shm_create() did not account for the creator's
 * mapping and sys_shm_destroy() dropped a reference without unmapping, which
 * left dangling PTEs pointing at freed pages.  A later fork() then walked
 * those stale entries and resurrected the freed pages, corrupting the page
 * allocator and crashing user processes.
 */

typedef struct
{
    bool used;
    u32 npages;
    u64 pa[MAX_SHM_PAGES];
} ShmRegion;

static struct
{
    Spinlock lock;
    ShmRegion regions[MAX_SHM_REGIONS];
} shm_table;

void shm_init(void)
{
    initlock(&shm_table.lock, "shm");
    for (int i = 0; i < MAX_SHM_REGIONS; i++)
        shm_table.regions[i].used = false;
}

static u64 shm_va(u64 base, int id, u32 page)
{
    return base + (u64)id * SHM_STRIDE + (u64)page * PGSIZE;
}

// Drop every mapping of region `id` owned by `p` (both the creator slot and
// the server slot), then release the region's own page references.
static void shm_release(Proc *p, int id, u32 npages)
{
    for (u32 i = 0; i < npages; i++)
    {
        u64 pa = shm_table.regions[id].pa[i];
        shm_table.regions[id].pa[i] = 0;
        if (!pa)
            continue;

        if (p && p->pagetable)
        {
            uvm_unmap_phys(p->pagetable, shm_va(SHM_CLIENT_BASE, id, i), pa);
            uvm_unmap_phys(p->pagetable, shm_va(SHM_SERVER_BASE, id, i), pa);
        }

        // Drop the region's own reference; the page is freed when the last
        // process mapping it has been torn down.
        kfree((void *)P2V(pa));
    }
}

i64 sys_shm_create(u64 size)
{
    if (size == 0)
        return -1;

    u32 npages = (u32)(PGROUNDUP(size) / PGSIZE);
    if (npages > MAX_SHM_PAGES)
        return -1;

    acquire(&shm_table.lock);
    int id = -1;
    for (int i = 0; i < MAX_SHM_REGIONS; i++)
    {
        if (!shm_table.regions[i].used)
        {
            shm_table.regions[i].used = true;
            shm_table.regions[i].npages = npages;
            for (u32 j = 0; j < npages; j++)
                shm_table.regions[i].pa[j] = 0;
            id = i;
            break;
        }
    }
    release(&shm_table.lock);

    if (id < 0)
        return -1;

    Proc *p = myproc();

    for (u32 i = 0; i < npages; i++)
    {
        void *kva = kalloc();
        if (!kva)
        {
            shm_release(p, id, npages);
            goto bad;
        }

        // Zero-initialize shared buffer
        u64 *z = (u64 *)kva;
        for (usize k = 0; k < PGSIZE / 8; k++)
            z[k] = 0;

        u64 pa = V2P((u64)kva);
        shm_table.regions[id].pa[i] = pa;

        u64 va = shm_va(SHM_CLIENT_BASE, id, i);
        uvm_unmap(p->pagetable, va); // drop any stale mapping at this slot

        // One reference for the creator's mapping.
        kref_inc(pa);
        if (mappages(p->pagetable, va, PGSIZE, pa, PTE_USER_RW) < 0)
        {
            kfree(kva); // release the mapping reference we just took
            shm_release(p, id, npages);
            goto bad;
        }
    }

    arch_tlbi_vmalle1is();
    return (i64)id;

bad:
    acquire(&shm_table.lock);
    shm_table.regions[id].used = false;
    shm_table.regions[id].npages = 0;
    release(&shm_table.lock);
    return -1;
}

i64 sys_shm_map(int shm_id)
{
    if (shm_id < 0 || shm_id >= MAX_SHM_REGIONS)
        return -1;

    Proc *p = myproc();

    acquire(&shm_table.lock);
    if (!shm_table.regions[shm_id].used)
    {
        release(&shm_table.lock);
        return -1;
    }
    u32 npages = shm_table.regions[shm_id].npages;
    release(&shm_table.lock);

    // Do NOT copy the page list into a local array: a u64[MAX_SHM_PAGES] is
    // 512 * 8 = 4096 bytes, i.e. the whole 4 KB kernel stack, and it would
    // silently overflow into the adjacent page. Read one entry at a time.
    for (u32 i = 0; i < npages; i++)
    {
        acquire(&shm_table.lock);
        u64 pa = shm_table.regions[shm_id].pa[i];
        release(&shm_table.lock);

        if (!pa)
            continue;

        u64 va = shm_va(SHM_SERVER_BASE, shm_id, i);
        uvm_unmap(p->pagetable, va); // drop any stale mapping at this slot

        // One reference for this process's mapping.
        kref_inc(pa);
        if (mappages(p->pagetable, va, PGSIZE, pa, PTE_USER_RW) < 0)
        {
            kfree((void *)P2V(pa)); // release the mapping reference
            return -1;
        }
    }

    arch_tlbi_vmalle1is();
    return (i64)shm_va(SHM_SERVER_BASE, shm_id, 0);
}

i64 sys_shm_destroy(int shm_id)
{
    if (shm_id < 0 || shm_id >= MAX_SHM_REGIONS)
        return -1;

    acquire(&shm_table.lock);
    if (!shm_table.regions[shm_id].used)
    {
        release(&shm_table.lock);
        return -1;
    }
    u32 npages = shm_table.regions[shm_id].npages;
    shm_table.regions[shm_id].used = false;
    shm_table.regions[shm_id].npages = 0;
    release(&shm_table.lock);

    // Unmap the region from the caller and drop the region's own references.
    // Other processes that still map it keep their own references and will
    // release them when they unmap or exit.
    shm_release(myproc(), shm_id, npages);
    arch_tlbi_vmalle1is();
    return 0;
}
