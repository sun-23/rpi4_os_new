#include "kalloc.h"
#include "printf.h"
#include "spinlock.h"
#include "vm.h"

extern char __stack_top[];

struct run
{
    struct run *next;
};

static struct
{
    Spinlock lock;
    struct run *freelist;
    usize free_pages;
} kmem;

static void memset_zero(void *dst, usize n)
{
    u64 *p = (u64 *)dst;
    for (usize i = 0; i < n / 8; i++)
        p[i] = 0;
}

void *kalloc_contiguous(usize npages)
{
    if (npages == 0)
        return NULL;
    if (npages == 1)
        return kalloc();

    acquire(&kmem.lock);
    // Walk the free list looking for `npages` adjacent physical pages.
    // Because kinit() pushes pages in ascending order, adjacent pages sit next
    // to each other in descending order on the freelist.
    struct run **prev = &kmem.freelist;
    struct run *curr = kmem.freelist;

    while (curr)
    {
        struct run *scan = curr;
        usize count = 1;
        while (count < npages && scan->next &&
               ((u64)scan - (u64)scan->next) == PGSIZE)
        {
            scan = scan->next;
            count++;
        }

        if (count == npages)
        {
            // Unlink the entire contiguous run [curr .. scan]
            *prev = scan->next;
            kmem.free_pages -= npages;
            release(&kmem.lock);

            // Lowest physical address in the descending run is `scan`
            void *base = (void *)scan;
            memset_zero(base, npages * PGSIZE);
            return base;
        }

        prev = &curr->next;
        curr = curr->next;
    }

    release(&kmem.lock);
    return NULL;
}

void *kalloc_dma(usize npages)
{
    void *va = kalloc_contiguous(npages);
    if (!va)
        return NULL;
    kvm_remap_nocache(V2P((u64)va), npages * PGSIZE);
    return va;
}

void kfree(void *pa)
{
    u64 addr = (u64)pa;
    if ((addr % PGSIZE) != 0 || addr < PGROUNDUP((u64)__stack_top) || addr >= P2V(PHYSTOP))
        PANIC();

    // Poison freed page to catch use-after-free bugs early
    u64 *p = (u64 *)addr;
    for (usize i = 0; i < PGSIZE / 8; i++)
        p[i] = 0xDEADBEEFDEADBEEFULL;

    struct run *r = (struct run *)addr;

    acquire(&kmem.lock);
    r->next = kmem.freelist;
    kmem.freelist = r;
    kmem.free_pages++;
    release(&kmem.lock);
}

void kinit(void)
{
    initlock(&kmem.lock, "kmem");
    kmem.freelist = NULL;
    kmem.free_pages = 0;

    u64 start = PGROUNDUP((u64)__stack_top);
    u64 end = P2V(PHYSTOP);
    for (u64 p = start; p + PGSIZE <= end; p += PGSIZE)
    {
        kfree((void *)p);
    }

    kprintf("kalloc: initialized %llu pages (%llu MB) from 0x%llx to 0x%llx\n",
            kmem.free_pages, (kmem.free_pages * PGSIZE) / (1024 * 1024),
            V2P(start), PHYSTOP);
}

void *kalloc(void)
{
    acquire(&kmem.lock);
    struct run *r = kmem.freelist;
    if (r)
    {
        kmem.freelist = r->next;
        kmem.free_pages--;
    }
    release(&kmem.lock);

    if (r)
        memset_zero(r, PGSIZE);

    return (void *)r;
}

usize kfree_pages_count(void)
{
    acquire(&kmem.lock);
    usize n = kmem.free_pages;
    release(&kmem.lock);
    return n;
}