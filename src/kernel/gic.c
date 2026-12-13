#include <stdint.h>
#include "gic.h"
#include "aarch64.h"
#include "pcie.h"
#include "proc.h"
#include "xhci.h"
#include "printf.h"
#include "uart.h"

static uint64_t timer_interval = 0;

void gic_enable_irq(uint32_t irq, uint8_t cpu_mask)
{
    GICD_IPRIORITYR[irq] = 0xA0;
    if (irq >= 32)
    {
        // SPIs (IDs 32+) require explicit target CPU mask
        GICD_ITARGETSR[irq] = cpu_mask;
    }
    device_put_u32(GICD_ISENABLER + (irq / 32) * 4, 1U << (irq % 32));
}

void gic_init_distributor(void)
{
    device_put_u32(GICD_CTLR, 0);

    u32 lines = ((device_get_u32(GICD_TYPER) & 0x1F) + 1) * 32;

    for (u32 i = 32; i < lines; i += 32)
    {
        device_put_u32(GICD_ICENABLER + (i / 32) * 4, 0xFFFFFFFF);
        device_put_u32(GICD_ICPENDR + (i / 32) * 4, 0xFFFFFFFF);
    }
    for (u32 i = 32; i < lines; i++)
    {
        GICD_IPRIORITYR[i] = 0xA0;
        GICD_ITARGETSR[i] = 0x01; // Default route SPIs to Core 0
    }

    // Configure every interrupt as level-sensitive (ICFGR bit[1] = 0 per IRQ).
    // The BCM2711 PCIe INTA line and PL011 UART are level-triggered. If the
    // GIC keeps an edge-triggered reset value, the first click/mouse report can
    // consume the only edge and later reports are never delivered.
    for (u32 i = 0; i < (lines + 15) / 16; i++)
        device_put_u32(GICD_ICFGR + i * 4, 0);
    arch_dsb_sy();

    gic_enable_irq(IRQ_UART0, 0x01);     // Route PL011 UART0 RX/RT IRQ (SPI 121) to Core 0
    gic_enable_irq(IRQ_PCIE_INTA, 0x01); // Route PCIe legacy INTA (SPI 143, QEMU) to Core 0
    gic_enable_irq(IRQ_PCIE_MSI, 0x01);  // Route BCM2711 PCIe MSI (SPI 148, real Pi 4B) to Core 0
    device_put_u32(GICD_CTLR, 1);        // Enable Group 0 forwarding
    arch_dsb_sy();
}

void gic_init_cpu(void)
{
    // Clear and disable private SGIs/PPIs (0..31) on this core
    device_put_u32(GICD_ICENABLER, 0xFFFFFFFF);
    device_put_u32(GICD_ICPENDR, 0xFFFFFFFF);
    for (u32 i = 0; i < 32; i++)
        GICD_IPRIORITYR[i] = 0xA0;

    arch_dsb_sy();
    device_put_u32(GICC_PMR, 0xFF); // Allow all priority levels
    device_put_u32(GICC_BPR, 0x0);
    device_put_u32(GICC_CTLR, 1); // Enable CPU interface
    arch_dsb_sy();
}

void timer_init(uint32_t hz)
{
    timer_interval = get_clock_frequency() / hz;

    asm volatile("msr cntp_tval_el0, %0" ::"r"(timer_interval));
    asm volatile("msr cntp_ctl_el0, %0" ::"r"(1UL)); // ENABLE=1, IMASK=0

    gic_enable_irq(IRQ_TIMER_PPI, 0x01);
}

static bool msi_logged = false;

void handle_irq_c(void)
{
    u32 iar = device_get_u32(GICC_IAR);
    u32 irq = iar & 0x3FF;

    if (irq == IRQ_UART0)
    {
        uart_handle_irq();
    }

    if (irq == IRQ_MINI_UART)
    {
        uart_handle_mini_irq();
    }

    if (irq == IRQ_PCIE_MSI || irq == IRQ_PCIE_INTA)
    {
        if (!msi_logged)
        {
            kprintf("gic: received PCIe IRQ (intid=%u)\n", irq);
            msi_logged = true;
        }
        if (irq == IRQ_PCIE_MSI)
            pcie_msi_ack();
        xhci_poll();
    }

    if (irq < 1020)
    {
        device_put_u32(GICC_EOIR, iar);
    }

    if (irq == IRQ_TIMER_PPI)
    {
        asm volatile("msr cntp_tval_el0, %0" ::"r"(timer_interval));
        if (myproc() != NULL)
        {
            yield();
        }
    }
}