#include "aarch64.h"
#include "cpu.h"
#include "gic.h"
#include "printf.h"
#include "proc.h"
#include "vm.h"

// BCM2711 firmware spin-table addresses for Cores 1, 2, 3 (via TTBR1_EL1)
static volatile u64 *const spin_table[NCPU] = {
    (volatile u64 *)P2V(0x00ULL),
    (volatile u64 *)P2V(0xE0ULL),
    (volatile u64 *)P2V(0xE8ULL),
    (volatile u64 *)P2V(0xF0ULL),
};

static volatile u32 cpu_online[NCPU] = {1, 0, 0, 0};

extern void _start(void);

void smp_init(void)
{
    u64 entry_phys = V2P((u64)_start);

    for (usize id = 1; id < NCPU; id++)
    {
        *spin_table[id] = entry_phys;
        asm volatile("dc civac, %0" : : "r"(spin_table[id]) : "memory");
    }

    arch_dsb_sy();
    arch_sev();

    for (usize id = 1; id < NCPU; id++)
    {
        // Do not hang the whole boot on a secondary core that the firmware
        // failed to release; core 0 can still run the desktop.
        u64 start = get_timestamp();
        u64 timeout = get_clock_frequency(); // ~1 second
        while (!cpu_online[id])
        {
            if (get_timestamp() - start > timeout)
            {
                kprintf("smp: core %llu did not come online, continuing on core 0\n",
                        (u64)id);
                break;
            }
            arch_yield();
        }
        if (cpu_online[id])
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