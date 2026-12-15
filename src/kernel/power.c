#include "aarch64.h"
#include "power.h"
#include "printf.h"
#include "vm.h"

// BCM2711 power-management block (high peripheral alias).
//
// There is no board-wide "power off" register. The documented mechanism
// (also used by the Linux bcm2835_wdt driver) is to put the firmware into
// its halt partition in PM_RSTS and then trigger a watchdog hard reset.
// bootcode.bin sees the halt marker and powers down most of the SoC instead
// of rebooting. A normal reboot is the same watchdog reset without PM_RSTS.
#define PM_BASE P2V(0xFE100000ULL)
#define PM_RSTC (PM_BASE + 0x1C)
#define PM_RSTS (PM_BASE + 0x20)
#define PM_WDOG (PM_BASE + 0x24)

#define PM_PASSWORD 0x5A000000U
#define PM_WDOG_TIME 10U                 // ~150 us (tick rate is 65536 Hz)
#define PM_RSTC_WRCFG_CLR 0xFFFFFFCFU
#define PM_RSTC_WRCFG_FULL_RESET 0x00000020U
#define PM_RSTS_RASPBERRYPI_HALT 0x00000555U

static void pm_watchdog_reset(void)
{
    u32 rstc = device_get_u32(PM_RSTC);
    rstc &= PM_RSTC_WRCFG_CLR;
    rstc |= PM_PASSWORD | PM_RSTC_WRCFG_FULL_RESET;

    device_put_u32(PM_WDOG, PM_PASSWORD | PM_WDOG_TIME);
    device_put_u32(PM_RSTC, rstc);
    asm volatile("dsb sy" ::: "memory");
}

void power_off(void)
{
    kprintf("power: halting\n");

    // Tell bootcode.bin to halt rather than reboot after the reset.
    u32 rsts = device_get_u32(PM_RSTS);
    device_put_u32(PM_RSTS, rsts | PM_PASSWORD | PM_RSTS_RASPBERRYPI_HALT);

    pm_watchdog_reset();

    for (;;)
        asm volatile("wfi");
}

void reboot(void)
{
    kprintf("power: rebooting\n");

    // Leave PM_RSTS alone so the firmware performs a normal reboot.
    pm_watchdog_reset();

    for (;;)
        asm volatile("wfi");
}
