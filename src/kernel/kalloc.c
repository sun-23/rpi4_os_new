#include "kalloc.h"
#include "printf.h"
#include "spinlock.h"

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

void kfree(void *pa)
{
    u64 addr = (u64)pa;
    if ((addr % PGSIZE) != 0 || addr < PGROUNDUP((u64)__stack_top) || addr >= PHYSTOP)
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
    for (u64 p = start; p + PGSIZE <= PHYSTOP; p += PGSIZE)
    {
        kfree((void *)p);
    }

    kprintf("kalloc: initialized %llu pages (%llu MB) from 0x%llx to 0x%llx\n",
            kmem.free_pages, (kmem.free_pages * PGSIZE) / (1024 * 1024),
            start, PHYSTOP);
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