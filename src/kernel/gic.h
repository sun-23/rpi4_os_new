#pragma once

#include "define.h"
#include "vm.h"

#define GIC_BASE P2V(0xFF840000ULL)
#define GICD_BASE (GIC_BASE + 0x1000)
#define GICC_BASE (GIC_BASE + 0x2000)

// Distributor registers (raw u64 addresses for device_get/put_u32)
#define GICD_CTLR (GICD_BASE + 0x000)
#define GICD_TYPER (GICD_BASE + 0x004)
#define GICD_ISENABLER (GICD_BASE + 0x100)
#define GICD_ICENABLER (GICD_BASE + 0x180)
#define GICD_ICPENDR (GICD_BASE + 0x280)
#define GICD_IPRIORITYR ((volatile u8 *)(GICD_BASE + 0x400))
#define GICD_ITARGETSR ((volatile u8 *)(GICD_BASE + 0x800))
#define GICD_ICFGR (GICD_BASE + 0xC00)

// CPU Interface registers (raw u64 addresses for device_get/put_u32)
#define GICC_CTLR (GICC_BASE + 0x000)
#define GICC_PMR (GICC_BASE + 0x004)
#define GICC_BPR (GICC_BASE + 0x008)
#define GICC_IAR (GICC_BASE + 0x00C)
#define GICC_EOIR (GICC_BASE + 0x010)

#define IRQ_UART0 153U      // SPI 121 (32 + 121): BCM2711 PL011 UART0
#define IRQ_MINI_UART 125U  // SPI 93 (32 + 93): BCM2711 AUX mini UART (GPIO14/15)
#define IRQ_TIMER_PPI 30
#define IRQ_PCIE_INTA 175U // SPI 143 (32 + 143): QEMU raspi4b legacy PCIe INTA
#define IRQ_PCIE_MSI 180U  // SPI 148 (32 + 148): BCM2711 PCIe MSI controller

void gic_enable_irq(u32 irq, u8 cpu_mask);
void gic_init_distributor(void);
void gic_init_cpu(void);
void timer_init(u32 hz);