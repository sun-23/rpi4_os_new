#include "kalloc.h"
#include "printf.h"
#include "spinlock.h"
#include "vm.h"

extern char __stack_top[];

#define MAX_PHYS_PAGES (PHYSTOP / PGSIZE)
static u16 page_ref[MAX_PHYS_PAGES];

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

void kref_inc(u64 pa)
{
    if (pa >= PHYSTOP)
        return;
    acquire(&kmem.lock);
    page_ref[pa >> PGSHIFT]++;
    release(&kmem.lock);
}

u16 kref_get(u64 pa)
{
    if (pa >= PHYSTOP)
        return 0;
    acquire(&kmem.lock);
    u16 ref = page_ref[pa >> PGSHIFT];
    release(&kmem.lock);
    return ref;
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
            for (usize k = 0; k < npages; k++)
                page_ref[(V2P((u64)scan) >> PGSHIFT) + k] = 1;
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

    u64 phys = V2P(addr);
    usize idx = phys >> PGSHIFT;

    acquire(&kmem.lock);
    if (page_ref[idx] == 0)
    {
        release(&kmem.lock);
        kprintf("[dbg] kfree DOUBLE FREE phys=0x%llx caller=%p\n",
                phys, __builtin_return_address(0));
        return;
    }
    if (page_ref[idx] > 1)
    {
        page_ref[idx]--;
        release(&kmem.lock);
        return;
    }
    page_ref[idx] = 0;
    release(&kmem.lock);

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
    for (usize i = 0; i < MAX_PHYS_PAGES; i++)
        page_ref[i] = 0;

    u64 start = PGROUNDUP((u64)__stack_top);
    u64 end = P2V(PHYSTOP);
    for (u64 p = start; p + PGSIZE <= end; p += PGSIZE)
    {
        page_ref[V2P(p) >> PGSHIFT] = 1;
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
        u64 idx = V2P((u64)r) >> PGSHIFT;
        if (page_ref[idx] != 0)
            kprintf("[dbg] kalloc: page on freelist already has ref=%u phys=0x%llx free=%llu caller=%p\n",
                    (unsigned)page_ref[idx], V2P((u64)r), (u64)kmem.free_pages,
                    __builtin_return_address(0));
        kmem.freelist = r->next;
        kmem.free_pages--;
        page_ref[idx] = 1;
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