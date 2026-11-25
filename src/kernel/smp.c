#include "aarch64.h"
#include "cpu.h"
#include "gic.h"
#include "printf.h"
#include "proc.h"
#include "vm.h"

// BCM2711 firmware spin-table physical addresses for Cores 1, 2, 3
static volatile u64 *const spin_table[NCPU] = {
    (volatile u64 *)0x00,
    (volatile u64 *)0xE0,
    (volatile u64 *)0xE8,
    (volatile u64 *)0xF0,
};

static volatile u32 cpu_online[NCPU] = {1, 0, 0, 0};

extern void _start(void);

void smp_init(void)
{
    u64 entry_phys = (u64)_start;

    for (usize id = 1; id < NCPU; id++)
    {
        *spin_table[id] = entry_phys;
        asm volatile("dc civac, %0" : : "r"(spin_table[id]) : "memory");
    }

    arch_dsb_sy();
    arch_sev();

    for (usize id = 1; id < NCPU; id++)
    {
        while (!cpu_online[id])
        {
            arch_yield();
        }
        kprintf("smp: core %llu online\n", (u64)id);
    }
}

void secondary_main(void)
{
    usize id = cpuid();

    // 1. Enable MMU and L1/L2 caches using Core 0's page tables
    mmu_enable_secondary();

    // 2. Initialize this core's banked GIC-400 CPU interface & 100 Hz PPI timer
    gic_init_cpu();
    timer_init(100);

    // 3. Signal Core 0 that this core is ready
    arch_dsb_sy();
    cpu_online[id] = 1;
    arch_dsb_sy();
    arch_sev();

    // 4. Enter the shared preemptive scheduler
    scheduler();
}