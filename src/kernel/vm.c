#include "aarch64.h"
#include "kalloc.h"
#include "printf.h"
#include "proc.h"
#include "vm.h"

// Level 0 page tables:
// kernel_pt_high -> TTBR1_EL1 (0xFFFF000000000000+ high-half direct map + PCIe)
// kernel_pt_low  -> TTBR0_EL1 (1:1 identity map used during boot & kernel threads)
static pagetable_t kernel_pt_high = NULL;
pagetable_t kernel_pt_low = NULL;

// Extract 9-bit table index for level 0, 1, 2, or 3
static inline usize px_index(int level, u64 va)
{
    int shift = 12 + (3 - level) * 9;
    return (va >> shift) & 0x1FFULL;
}

u64 *walk(pagetable_t pt, u64 va, bool alloc)
{
    for (int level = 0; level < 3; level++)
    {
        u64 *pte = &pt[px_index(level, va)];
        if (*pte & PTE_VALID)
        {
            pt = (pagetable_t)P2V(*pte & PTE_ADDR_MASK);
        }
        else
        {
            if (!alloc)
                return NULL;
            pt = (pagetable_t)kalloc();
            if (!pt)
                return NULL;
            *pte = (V2P((u64)pt) & PTE_ADDR_MASK) | PTE_TABLE | PTE_VALID;
        }
    }
    return &pt[px_index(3, va)];
}

u64 walkaddr(pagetable_t pt, u64 va)
{
    u64 *pte = walk(pt, va, false);
    if (!pte || !(*pte & PTE_VALID))
        return 0;
    return (*pte & PTE_ADDR_MASK) | (va & 0xFFFULL);
}

int mappages(pagetable_t pt, u64 va, u64 size, u64 pa, u64 perm)
{
    if ((va % PGSIZE) != 0 || (pa % PGSIZE) != 0 || (size % PGSIZE) != 0 || size == 0)
        PANIC();

    u64 a = va;
    u64 last = va + size - PGSIZE;

    while (1)
    {
        u64 *pte = walk(pt, a, true);
        if (!pte)
            return -1;
        *pte = (pa & PTE_ADDR_MASK) | perm | PTE_VALID | PTE_PAGE;

        if (a == last)
            break;
        a += PGSIZE;
        pa += PGSIZE;
    }
    return 0;
}

// Re-maps a physical range as Normal Non-Cacheable (MT_NORMAL_NC) in both
// low identity and high direct maps (used by kalloc_dma for xHCI/USB rings)
void kvm_remap_nocache(u64 pa, u64 size)
{
    u64 start = PGROUNDDOWN(pa);
    u64 end = PGROUNDUP(pa + size);
    u64 len = end - start;

    // Clean and invalidate any stale cache lines before switching attributes
    u64 ctr;
    asm volatile("mrs %0, ctr_el0" : "=r"(ctr));
    u64 dline = 4ULL << ((ctr >> 16) & 0xF);
    for (u64 a = P2V(start) & ~(dline - 1); a < P2V(end); a += dline)
    {
        asm volatile("dc civac, %0" : : "r"(a) : "memory");
    }
    arch_dsb_sy();

    mappages(kernel_pt_high, P2V(start), len, start, PTE_KERN_DMA);
    arch_tlbi_vmalle1is();
}

// Re-map a physical range as Normal Cacheable. Used for the framebuffer so
// the CPU can write pixels through the cache and clean only the dirty rect
// with dc cvac before VideoCore scanout.
void kvm_remap_ram(u64 pa, u64 size)
{
    u64 start = PGROUNDDOWN(pa);
    u64 end = PGROUNDUP(pa + size);
    u64 len = end - start;

    // Drop stale lines from the previous non-cacheable mapping.
    u64 ctr;
    asm volatile("mrs %0, ctr_el0" : "=r"(ctr));
    u64 dline = 4ULL << ((ctr >> 16) & 0xF);
    for (u64 a = P2V(start) & ~(dline - 1); a < P2V(end); a += dline)
        asm volatile("dc civac, %0" : : "r"(a) : "memory");
    arch_dsb_sy();

    mappages(kernel_pt_high, P2V(start), len, start, PTE_KERN_RAM);
    arch_tlbi_vmalle1is();
}

void kvm_init(void)
{
    kernel_pt_high = (pagetable_t)kalloc();
    kernel_pt_low = (pagetable_t)kalloc();
    if (!kernel_pt_high || !kernel_pt_low)
        PANIC();

    // 1. Map 0x00000000 .. 0x3B000000 as Normal Inner-Shareable Cacheable RAM in TTBR1
    mappages(kernel_pt_high, P2V(0x0), PHYSTOP, 0x0, PTE_KERN_RAM);

    // 2. Map 0x3B000000 .. 0x40000000 (VideoCore GPU split & Framebuffer) as Non-Cacheable
    // so framebuffer writes hit HDMI scanout immediately without manual cache flushes
    mappages(kernel_pt_high, P2V(PHYSTOP), RAM_END - PHYSTOP, PHYSTOP, PTE_KERN_DMA);

    // 3. Map BCM2711 Peripherals + GIC-400 + PCIe Root Complex (0xFC000000 .. 0xFFFFFFFF)
    mappages(kernel_pt_high, P2V(PERIPH_START), PERIPH_END - PERIPH_START, PERIPH_START, PTE_KERN_DEV);

    // 4. Map VL805 xHCI PCIe Outbound Window 0 (0x600000000 .. 0x600100000) in high map
    mappages(kernel_pt_high, P2V(PCIE_MMIO_BASE), PCIE_MMIO_SIZE, PCIE_MMIO_BASE, PTE_KERN_DEV);

    kprintf("vm: kernel page tables built (TTBR0=%p, TTBR1=%p)\n",
            (void *)V2P((u64)kernel_pt_low), (void *)V2P((u64)kernel_pt_high));
}

static void enable_mmu_hardware(void)
{
    // MAIR_EL1:
    //   Attr0 = 0x00 (Device-nGnRnE)
    //   Attr1 = 0x44 (Normal Non-Cacheable)
    //   Attr2 = 0xFF (Normal Inner/Outer Write-Back Read/Write-Allocate)
    u64 mair = (0x00ULL << 0) | (0x44ULL << 8) | (0xFFULL << 16);
    asm volatile("msr mair_el1, %0" : : "r"(mair));

    // TCR_EL1:
    //   T0SZ = 16 (48-bit TTBR0 VA), TG0 = 0b00 (4KB), SH0 = 0b11 (Inner), ORGN0/IRGN0 = 0b01 (WB-WA)
    //   T1SZ = 16 (48-bit TTBR1 VA), TG1 = 0b10 (4KB), SH1 = 0b11 (Inner), ORGN1/IRGN1 = 0b01 (WB-WA)
    //   IPS  = 0b010 (40-bit PA = 1 TB, required for 0x600000000 PCIe window)
    u64 tcr = (16ULL << 0) | (1ULL << 8) | (1ULL << 10) | (3ULL << 12) | (0ULL << 14) |
              (16ULL << 16) | (1ULL << 24) | (1ULL << 26) | (3ULL << 28) | (2ULL << 30) |
              (2ULL << 32);
    asm volatile("msr tcr_el1, %0" : : "r"(tcr));
    arch_fence();

    // Load physical addresses into TTBR0_EL1 (empty for kernel threads) and TTBR1_EL1
    asm volatile("msr ttbr0_el1, %0" : : "r"(V2P((u64)kernel_pt_low)));
    asm volatile("msr ttbr1_el1, %0" : : "r"(V2P((u64)kernel_pt_high)));
    arch_tlbi_vmalle1is();

    // Enable MMU (M=1), Data Cache (C=1), Instruction Cache (I=1),
    // and clear Alignment Check (A=0) so unaligned Normal RAM accesses work cleanly
    u64 sctlr;
    asm volatile("mrs %0, sctlr_el1" : "=r"(sctlr));
    sctlr |= (1ULL << 0) | (1ULL << 2) | (1ULL << 12);
    sctlr &= ~(1ULL << 1);
    asm volatile("msr sctlr_el1, %0" : : "r"(sctlr));
    arch_fence();
}

void kvm_init_hart(void)
{
    enable_mmu_hardware();
    kprintf("vm: MMU + L1/L2 caches online on cpu %d\n", (int)cpuid());
}

void mmu_enable_secondary(void)
{
    enable_mmu_hardware();
}

pagetable_t uvm_create(void)
{
    return (pagetable_t)kalloc();
}

static void freewalk(pagetable_t pt, int level)
{
    for (int i = 0; i < 512; i++)
    {
        u64 pte = pt[i];
        if (pte & PTE_VALID)
        {
            u64 child = pte & PTE_ADDR_MASK;
            if (level < 3 && (pte & PTE_TABLE))
            {
                if (kref_get(child) == 0)
                {
                    int dup = 0;
                    for (int j = 0; j < 512; j++)
                        if (pt[j] == pte)
                            dup++;
                    kprintf("[dbg] freewalk TABLE already free: pt=%p lvl=%d i=%d child=0x%llx pte=0x%llx dup=%d pid=%d\n",
                            pt, level, i, child, pte, dup, myproc() ? myproc()->pid : -1);
                }
                freewalk((pagetable_t)P2V(child), level + 1);
            }
            else if (level == 3)
            {
                if (child < PHYSTOP)
                {
                    if (kref_get(child) == 0)
                        kprintf("[dbg] freewalk PAGE already free: pt=%p i=%d child=0x%llx pid=%d\n",
                                pt, i, child, myproc() ? myproc()->pid : -1);
                    kfree((void *)P2V(child));
                }
                /* When fbdemo.elf exits, uvm_free() calls freewalk() on p->pagetable. 
                Because /dev/fb0 pages belong to the VideoCore GPU memory split 
                (0x3B00_0000–0x4000_0000, outside kalloc's [PGROUNDUP(__stack_top), P2V(PHYSTOP)) pool), 
                freewalk() must not call kfree((void *)P2V(child)) 
                on physical addresses >= PHYSTOP! */
            }
            pt[i] = 0;
        }
    }
    if (kref_get(V2P((u64)pt)) == 0)
        kprintf("[dbg] freewalk SELF already free: pt=%p lvl=%d pid=%d\n",
                pt, level, myproc() ? myproc()->pid : -1);
    kfree((void *)pt);
}

void uvm_free(pagetable_t pt, u64 sz)
{
    (void)sz;
    if (pt)
    {
        kprintf("[dbg] uvm_free pt=%p pid=%d free=%llu\n",
                pt, myproc() ? myproc()->pid : -1, (u64)kfree_pages_count());
        freewalk(pt, 0);
    }
}

int uvm_cow_fault(pagetable_t pt, u64 va)
{
    if (va >= KERNBASE)
    {
        kprintf("cow: pid=%d va=0x%llx >= KERNBASE\n", myproc() ? myproc()->pid : -1, va);
        return -1;
    }

    u64 *pte = walk(pt, va, false);
    if (!pte || !(*pte & PTE_VALID) || !(*pte & PTE_COW))
    {
        kprintf("cow: pid=%d va=0x%llx pte=%p val=0x%llx (not COW)\n",
                myproc() ? myproc()->pid : -1, va, pte, pte ? *pte : 0);
        return -1;
    }

    u64 pa = *pte & PTE_ADDR_MASK;
    if (pa >= PHYSTOP)
    {
        kprintf("cow: pid=%d va=0x%llx pa=0x%llx >= PHYSTOP\n",
                myproc() ? myproc()->pid : -1, va, pa);
        return -1;
    }

    // Strip PTE_COW and restore EL0 Read-Write (PTE_AP_RW_ALL = 0b01 << 6)
    u64 perm = (*pte & ~PTE_ADDR_MASK & ~PTE_COW & ~(3ULL << 6)) | PTE_AP_RW_ALL;

    if (kref_get(pa) == 1)
    {
        *pte = pa | perm;
        arch_tlbi_vmalle1is();
        return 0;
    }

    void *mem = kalloc();
    if (!mem)
    {
        kprintf("cow: pid=%d va=0x%llx kalloc failed (ref=%u free=%llu)\n",
                myproc() ? myproc()->pid : -1, va, (unsigned)kref_get(pa),
                (u64)kfree_pages_count());
        return -1;
    }

    u64 *src = (u64 *)P2V(pa);
    u64 *dst = (u64 *)mem;
    for (usize i = 0; i < PGSIZE / 8; i++)
        dst[i] = src[i];

    if (!(*pte & PTE_UXN))
        arch_sync_icache(mem, PGSIZE);

    *pte = (V2P((u64)mem) & PTE_ADDR_MASK) | perm;
    arch_tlbi_vmalle1is();
    kfree((void *)P2V(pa));
    return 0;
}

// Drop a user mapping and release the reference its page table entry holds.
// Used when a shared-memory region is unmapped/replaced so that pages are not
// left mapped after their last reference is gone.
void uvm_unmap(pagetable_t pt, u64 va)
{
    u64 *pte = walk(pt, va, false);
    if (!pte || !(*pte & PTE_VALID))
        return;

    u64 pa = *pte & PTE_ADDR_MASK;
    *pte = 0;
    arch_tlbi_vmalle1is();

    if (pa < PHYSTOP)
        kfree((void *)P2V(pa));
}

// Same as uvm_unmap(), but only if the entry maps exactly `pa`.
int uvm_unmap_phys(pagetable_t pt, u64 va, u64 pa)
{
    u64 *pte = walk(pt, va, false);
    if (!pte || !(*pte & PTE_VALID) || (*pte & PTE_ADDR_MASK) != pa)
        return -1;

    *pte = 0;
    arch_tlbi_vmalle1is();

    if (pa < PHYSTOP)
        kfree((void *)P2V(pa));
    return 0;
}

u64 walkaddr_write(pagetable_t pt, u64 va)
{
    u64 *pte = walk(pt, va, false);
    if (!pte || !(*pte & PTE_VALID))
        return 0;

    if (*pte & PTE_COW)
    {
        if (uvm_cow_fault(pt, va) < 0)
            return 0;
        pte = walk(pt, va, false);
    }
    return (*pte & PTE_ADDR_MASK) | (va & 0xFFFULL);
}