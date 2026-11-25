#include "aarch64.h"
#include "define.h"
#include "gic.h"
#include "printf.h"
#include "fb.h"
#include "uart.h"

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

    gic_init_distributor();
    gic_init_cpu();
    timer_init(100);

    arch_enable_irq();
    kprintf("xv6-rpi4: GIC-400 & 100Hz timer online\n");

    while (1)
    {
        arch_wfi();
    }
}