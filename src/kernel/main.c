#include "aarch64.h"
#include "define.h"
#include "fb.h"
#include "gic.h"
#include "kalloc.h"
#include "printf.h"
#include "proc.h"
#include "uart.h"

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

void handle_sync_c(u64 esr, u64 far, u64 elr)
{
    kprintf("\n[SYNC EXCEPTION] cpu=%d\n", (int)cpuid());
    kprintf("  ESR_EL1 = 0x%llx (EC=0x%x)\n", esr, (u32)(esr >> 26));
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
    proc_init();

    gic_init_distributor();
    gic_init_cpu();
    timer_init(100);

    arch_enable_irq();
    kprintf("xv6-rpi4: GIC-400 & 100Hz timer online\n");

    kthread_create("worker_a", worker_a);
    kthread_create("worker_b", worker_b);

    kprintf("xv6-rpi4: entering scheduler...\n");
    scheduler();
}