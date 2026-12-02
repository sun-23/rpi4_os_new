// src/kernel/pcie.h
#pragma once

#include "define.h"

#define VL805_BAR0_PCI_ADDR 0xC0000000U
#define VL805_MMIO_KVA      P2V(PCIE_MMIO_BASE) // Maps 1:1 to PCIe 0xC0000000

bool pcie_init(void);
bool pcie_is_qemu(void);
u32 pci_cfg_read32(u32 bus, u32 dev, u32 fn, u32 reg);
void pci_cfg_write32(u32 bus, u32 dev, u32 fn, u32 reg, u32 val);
void pcie_msi_ack(void);