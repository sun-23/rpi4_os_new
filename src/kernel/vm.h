#pragma once

#include "define.h"

// High-half kernel direct-map base (48-bit VA: T1SZ = 16 -> 0xFFFF000000000000)
#define KERNBASE 0xFFFF000000000000ULL
#define P2V(pa) ((u64)(pa) + KERNBASE)
#define V2P(va) ((u64)(va) >= KERNBASE ? ((u64)(va) - KERNBASE) : (u64)(va))

// BCM2711 Physical Address Map
#define RAM_END 0x40000000ULL         // First 1 GB SDRAM (covers kernel, kalloc, FB)
#define PERIPH_START 0xFC000000ULL    // Legacy/Main peripherals + GIC-400
#define PERIPH_END 0x100000000ULL     // Up to 4 GB boundary (0xFF850000)
#define PCIE_MMIO_BASE 0x600000000ULL // BCM2711 PCIe Outbound Window 0 (VL805 xHCI)
#define PCIE_MMIO_SIZE 0x00100000ULL  // 1 MB outbound BAR window

// MAIR_EL1 Attribute Indices
#define MT_DEVICE_nGnRnE 0ULL
#define MT_NORMAL_NC 1ULL
#define MT_NORMAL 2ULL

// AArch64 Stage 1 Page Table Entry (PTE) Flags (4 KB granule)
#define PTE_VALID (1ULL << 0)
#define PTE_TABLE (1ULL << 1) // Levels 0, 1, 2
#define PTE_PAGE (1ULL << 1)  // Level 3 (4 KB page)
#define PTE_ATTR_IDX(idx) ((idx) << 2)
#define PTE_NS (1ULL << 5)
#define PTE_AP_RW_EL1 (0ULL << 6) // EL1 RW, EL0 None
#define PTE_AP_RW_ALL (1ULL << 6) // EL1 RW, EL0 RW
#define PTE_AP_RO_EL1 (2ULL << 6) // EL1 RO, EL0 None
#define PTE_AP_RO_ALL (3ULL << 6) // EL1 RO, EL0 RO
#define PTE_SH_NONE (0ULL << 8)
#define PTE_SH_OUTER (2ULL << 8)
#define PTE_SH_INNER (3ULL << 8)
#define PTE_AF (1ULL << 10)  // Access Flag (must be 1)
#define PTE_NG (1ULL << 11)  // Non-Global (for ASID user pages)
#define PTE_PXN (1ULL << 53) // Privileged Execute Never
#define PTE_UXN (1ULL << 54) // Unprivileged Execute Never

// Standard Composite Permissions
#define PTE_KERN_RAM (PTE_VALID | PTE_PAGE | PTE_AF | PTE_SH_INNER | \
                      PTE_AP_RW_EL1 | PTE_ATTR_IDX(MT_NORMAL))
#define PTE_KERN_DMA (PTE_VALID | PTE_PAGE | PTE_AF | PTE_SH_OUTER | \
                      PTE_AP_RW_EL1 | PTE_PXN | PTE_UXN | PTE_ATTR_IDX(MT_NORMAL_NC))
#define PTE_KERN_DEV (PTE_VALID | PTE_PAGE | PTE_AF | PTE_SH_NONE | \
                      PTE_AP_RW_EL1 | PTE_PXN | PTE_UXN | PTE_ATTR_IDX(MT_DEVICE_nGnRnE))
#define PTE_USER_RWX (PTE_VALID | PTE_PAGE | PTE_AF | PTE_SH_INNER | \
                      PTE_AP_RW_ALL | PTE_NG | PTE_ATTR_IDX(MT_NORMAL))
#define PTE_USER_RW (PTE_VALID | PTE_PAGE | PTE_AF | PTE_SH_INNER | \
                     PTE_AP_RW_ALL | PTE_NG | PTE_PXN | PTE_UXN | PTE_ATTR_IDX(MT_NORMAL))

#define PTE_USER_DMA (PTE_VALID | PTE_PAGE | PTE_AF | PTE_SH_OUTER | \
                      PTE_AP_RW_ALL | PTE_NG | PTE_PXN | PTE_UXN | PTE_ATTR_IDX(MT_NORMAL_NC))

#define PTE_ADDR_MASK 0x0000FFFFFFFFF000ULL

#define PTE_COW (1ULL << 55) // Software-defined Copy-on-Write marker

typedef u64 *pagetable_t;

int uvm_cow_fault(pagetable_t pt, u64 va);
u64 walkaddr_write(pagetable_t pt, u64 va);
void uvm_unmap(pagetable_t pt, u64 va);
int uvm_unmap_phys(pagetable_t pt, u64 va, u64 pa);

void kvm_init(void);
void kvm_init_hart(void);
void mmu_enable_secondary(void);

pagetable_t uvm_create(void);
void uvm_free(pagetable_t pt, u64 sz);
int mappages(pagetable_t pt, u64 va, u64 size, u64 pa, u64 perm);
u64 *walk(pagetable_t pt, u64 va, bool alloc);
u64 walkaddr(pagetable_t pt, u64 va);
void kvm_remap_nocache(u64 pa, u64 size);
void kvm_remap_ram(u64 pa, u64 size);