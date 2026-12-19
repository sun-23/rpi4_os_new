#include "aarch64.h"
#include "define.h"
#include "fb.h"
#include "fbcon.h"
#include "gic.h"
#include "kalloc.h"
#include "printf.h"
#include "proc.h"
#include "uart.h"
#include "vm.h"

#include "elf.h"
#include "emmc.h"
#include "fat32.h"
#include "file.h"
#include "trap.h"
#include "shm.h"
#include "syscall.h"

#include "usbhid.h"
#include "xhci.h"
#include "pcie.h"
#include "pwm_audio.h"
#include "usb_audio.h"
#include "rng.h"

extern void trapret(void);

static void init_boot_thread(void)
{
#ifdef EMBEDDED_SD
    // Self-contained kernel8.img: the user ELFs are inside the kernel image.
    emmc_use_embedded_image();
#endif
    if (!emmc_init())
        PANIC();
    if (!fat32_init())
        PANIC();

    fat32_list_root();
    console_init_stdio();

    // Diagnostic: a full-screen white frame proves the scheduler ran this
    // init thread. The compositor repaints over it when it starts.
    kprintf("init: scheduler running in init_boot_thread\n");

    kprintf("init: loading /INIT.ELF...\n");
    const char *argv[] = {"/INIT.ELF", NULL};
    int rc = kexec("/INIT.ELF", argv);
    kprintf("init: kexec rc=%d, entry=0x%llx, sp_el0=0x%llx, ttbr0=0x%llx\n",
            rc, myproc()->tf->elr_el1, myproc()->tf->sp_el0, arch_get_ttbr0());
    if (rc < 0)
        PANIC();

    // Hand the screen to the compositor; stop mirroring kernel logs.
    fbcon_disable();

    // Jump into EL0 via trapret (restores p->tf at top of kstack)
    Proc *p = myproc();
    asm volatile(
        "mov sp, %0\n"
        "b   trapret\n"
        :
        : "r"(p->tf)
        : "memory");
    __builtin_unreachable();
}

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

void kmain(void)
{
    uart_init();
    kprintf("xv6-rpi4: booted at EL1 (cpu %d, clock %llu Hz)\n",
            (int)cpuid(), get_clock_frequency());

    kinit();
    kvm_init();
    kvm_init_hart(); // Enable MMU + L1/L2 caches on Core 0

    if (fb_init(1920, 1080, 32))
    {
        // fb_init() enables the framebuffer text console and prints the mode.
    }

    proc_init();

    file_init();
    shm_init();

    gic_init_distributor();
    gic_init_cpu();
    timer_init(100);
    kprintf("xv6-rpi4: GIC-400 & 100Hz timer online\n");
    fb_boot_stage(1);

    // Wake up Cortex-A72 Cores 1, 2, and 3
    smp_init();
    fb_boot_stage(2);

    usbhid_init();
    usb_audio_init();
    uart_enable_rx_irq(); // Call uart_enable_rx_irq() during kernel startup right after gic_init_distributor() and usbhid_init()
    fb_boot_stage(3);

    bool pcie_ok = pcie_init();
    rng_init();

    // Hardware diagnostics without dtoverlay=disable-bt: the firmware routes
    // GPIO14/15 to the AUX mini UART by default. Switch to it *before* xHCI
    // init, otherwise the GPIO change garbles the last xHCI log lines.
    if (!pcie_is_qemu())
    {
        uart_enable_mini();
        kprintf("uart: mini UART on GPIO14/15 at 115200\n");
    }

    if (pcie_ok)
    {
        xhci_init();
    }

    if (!pcie_is_qemu())
    {
        const Framebuffer *fi = fb_get_info();
        if (fi && fi->addr)
            kprintf("fb: final %ux%u pitch=%u size=%u %s\n",
                    fi->width, fi->height, fi->pitch, fi->size,
                    fi->double_buffered ? "double" : "single");
    }
    fb_boot_stage(4);

    /* Make sure kthread_create("init", init_boot_thread) is the first process
     * created in kmain() so it gets procs[0] and pid == 1 */
    kthread_create("init", init_boot_thread);
    fb_boot_stage(5);

    // Bring up the PWM fallback after init gets procs[0]/pid 1. PWM
    // creates its own kernel thread; USB audio was initialized before xHCI.
    pwm_audio_init();

    // kthread_create("worker_a", worker_a);
    // kthread_create("worker_b", worker_b);
    // kthread_create("worker_0", smp_worker);
    // kthread_create("worker_1", smp_worker);
    // kthread_create("worker_2", smp_worker);
    // kthread_create("worker_3", smp_worker);

    kprintf("xv6-rpi4: all 4 cores entering scheduler!\n");
    scheduler();
}
