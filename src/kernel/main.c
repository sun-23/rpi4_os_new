#include "aarch64.h"
#include "define.h"
#include "fb.h"
#include "gic.h"
#include "kalloc.h"
#include "printf.h"
#include "proc.h"
#include "uart.h"
#include "vm.h"

static void worker_a(void)
{
    u64 count = 0;
    while (1)
    {
        if ((count++ % 20000000ULL) == 0)
        {
            kprintf("[thread A | pid %d] tick work %llu\n", myproc()->pid, count);
        }
    }
}

static void worker_b(void)
{
    u64 count = 0;
    while (1)
    {
        if ((count++ % 20000000ULL) == 0)
        {
            kprintf("[thread B | pid %d] tick work %llu\n", myproc()->pid, count);
        }
    }
}

static void smp_worker(void)
{
    u64 count = 0;
    while (1)
    {
        if ((count++ % 30000000ULL) == 0)
        {
            kprintf("[cpu %d | pid %d (%s)] iteration %llu\n",
                    (int)cpuid(), myproc()->pid, myproc()->name, count);
        }
    }
}

void handle_sync_c(u64 esr, u64 far, u64 elr)
{
    kprintf("\n[SYNC EXCEPTION] cpu=%d\n", (int)cpuid());
    kprintf("  ESR_EL1 = 0x%llx (EC=0x%x, ISS=0x%x)\n", esr, (u32)((esr >> 26) & 0x3F), (u32)(esr & 0x1FFFFFF));
    kprintf("  FAR_EL1 = 0x%llx\n", far);
    kprintf("  ELR_EL1 = 0x%llx\n", elr);
    PANIC();
}

void kmain(void)
{
    uart_init();
    kprintf("xv6-rpi4: booted at EL1 (cpu %d, clock %llu Hz)\n",
            (int)cpuid(), get_clock_frequency());

    if (fb_init(1024, 768, 32))
    {
        fb_draw_test_pattern();
    }

    kinit();
    kvm_init();
    kvm_init_hart(); // Enable MMU + L1/L2 caches on Core 0

    proc_init();
    gic_init_distributor();
    gic_init_cpu();
    timer_init(100);
    kprintf("xv6-rpi4: GIC-400 & 100Hz timer online\n");

    // Wake up Cortex-A72 Cores 1, 2, and 3
    smp_init();

    // kthread_create("worker_a", worker_a);
    // kthread_create("worker_b", worker_b);
    kthread_create("worker_0", smp_worker);
    kthread_create("worker_1", smp_worker);
    kthread_create("worker_2", smp_worker);
    kthread_create("worker_3", smp_worker);

    kprintf("xv6-rpi4: all 4 cores entering scheduler!\n");
    scheduler();
}