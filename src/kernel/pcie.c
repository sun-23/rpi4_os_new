// src/kernel/pcie.c
#include "aarch64.h"
#include "mbox.h"
#include "pcie.h"
#include "printf.h"
#include "vm.h"

#define PCIE_BASE P2V(0xFD500000ULL)
#define PCIE_MISC_MISC_CTRL 0x4008UL
#define PCIE_MISC_CPU_2_PCIE_MEM_WIN0_LO 0x400CUL
#define PCIE_MISC_CPU_2_PCIE_MEM_WIN0_HI 0x4010UL
#define PCIE_MISC_RC_BAR1_CONFIG_LO 0x402CUL
#define PCIE_MISC_RC_BAR2_CONFIG_LO 0x4034UL
#define PCIE_MISC_RC_BAR2_CONFIG_HI 0x4038UL
#define PCIE_MISC_RC_BAR3_CONFIG_LO 0x403CUL
#define PCIE_MISC_PCIE_STATUS 0x4068UL
#define PCIE_MISC_CPU_2_PCIE_MEM_WIN0_BASE_LIMIT 0x4070UL
#define PCIE_MISC_CPU_2_PCIE_MEM_WIN0_BASE_HI 0x4080UL
#define PCIE_MISC_CPU_2_PCIE_MEM_WIN0_LIMIT_HI 0x4084UL
#define PCIE_MISC_HARD_PCIE_HARD_DEBUG 0x4204UL
#define PCIE_RC_CFG_VENDOR_VENDOR_SPECIFIC_REG1 0x0188UL
#define PCIE_RC_CFG_PRIV1_ID_VAL3 0x043CUL
#define BRCM_PCIE_CAP_REGS 0x00ACUL
#define PCI_EXP_LNKCAP 0x0CUL
#define PCI_EXP_LNKCTL2 0x30UL
#define PCIE_EXT_CFG_DATA 0x8000UL
#define PCIE_EXT_CFG_INDEX 0x9000UL
#define PCIE_RGR1_SW_INIT_1 0x9210UL

#define PCIE_STATUS_PHYLINKUP (1U << 4)
#define PCIE_STATUS_DL_ACTIVE (1U << 5)

#define PCIE_MISC_CTRL_SCB_ACCESS_EN (1U << 12)
#define PCIE_MISC_CTRL_CFG_READ_UR_MODE (1U << 13)
#define PCIE_MISC_CTRL_MAX_BURST_128 (0U << 20)
#define PCIE_MISC_CTRL_SCB0_SIZE_SHIFT 27
#define PCIE_MISC_CTRL_SCB0_SIZE_MASK (0x1FU << PCIE_MISC_CTRL_SCB0_SIZE_SHIFT)

#define PCIE_HARD_DEBUG_CLKREQ_DEBUG_ENABLE (1U << 1)
#define PCIE_HARD_DEBUG_SERDES_IDDQ (1U << 27)

#define PCIE_MISC_MSI_BAR_CONFIG_LO 0x4044UL
#define PCIE_MISC_MSI_BAR_CONFIG_HI 0x4048UL
#define PCIE_MISC_MSI_DATA_CONFIG 0x404CUL
#define PCIE_MSI_INTR2_STATUS 0x4500UL
#define PCIE_MSI_INTR2_CLR 0x4508UL
#define PCIE_MSI_INTR2_MASK_SET 0x4510UL
#define PCIE_MSI_INTR2_MASK_CLR 0x4514UL

#define PCIE_MSI_TARGET_ADDR 0xFFFFFFF0ULL

#define VL805_BUS 1U
#define VL805_DEV 0U
#define VL805_FN 0U
#define VL805_BDF_ADDR ((VL805_BUS << 20) | (VL805_DEV << 15) | (VL805_FN << 12))

static void delay_ms(u32 ms)
{
    u64 freq = get_clock_frequency();
    u64 ticks = (freq / 1000ULL) * (u64)ms;
    u64 start = get_timestamp();
    while ((get_timestamp() - start) < ticks)
    {
        asm volatile("nop");
    }
}

u32 pci_cfg_read32(u32 bus, u32 dev, u32 fn, u32 reg)
{
    if (bus == 0)
    {
        if (dev != 0)
            return 0xFFFFFFFFU;
        return device_get_u32(PCIE_BASE + (reg & ~3UL));
    }
    u32 idx = (bus << 20) | (dev << 15) | (fn << 12);
    device_put_u32(PCIE_BASE + PCIE_EXT_CFG_INDEX, idx);
    return device_get_u32(PCIE_BASE + PCIE_EXT_CFG_DATA + (reg & ~3UL));
}

void pci_cfg_write32(u32 bus, u32 dev, u32 fn, u32 reg, u32 val)
{
    if (bus == 0)
    {
        if (dev != 0)
            return;
        device_put_u32(PCIE_BASE + (reg & ~3UL), val);
        return;
    }
    u32 idx = (bus << 20) | (dev << 15) | (fn << 12);
    device_put_u32(PCIE_BASE + PCIE_EXT_CFG_INDEX, idx);
    device_put_u32(PCIE_BASE + PCIE_EXT_CFG_DATA + (reg & ~3UL), val);
}

static bool qemu_machine;

bool pcie_is_qemu(void)
{
    return qemu_machine;
}

bool pcie_init(void)
{
    kprintf("pcie: initializing BCM2711 PCIe Root Complex...\n");

    // 1. Assert bridge soft reset (bit 1) + downstream PERST# (bit 0)
    device_put_u32(PCIE_BASE + PCIE_RGR1_SW_INIT_1, 0x3U);
    delay_ms(10);

    // 2. Release bridge soft reset while holding VL805 in PERST#
    device_put_u32(PCIE_BASE + PCIE_RGR1_SW_INIT_1, 0x1U);
    delay_ms(10);

    // 3. Power up SerDes (clear SERDES_IDDQ) and enable CLKREQ# debug (rsta2/circle)
    u32 dbg = device_get_u32(PCIE_BASE + PCIE_MISC_HARD_PCIE_HARD_DEBUG);
    dbg &= ~PCIE_HARD_DEBUG_SERDES_IDDQ;
    device_put_u32(PCIE_BASE + PCIE_MISC_HARD_PCIE_HARD_DEBUG, dbg);
    delay_ms(10);

    // 4. Configure Inbound DMA Window (RC_BAR2): PCIe 0x0 .. 0xBFFFFFFF -> ARM RAM.
    // The Pi 4 DTB advertises a 3 GB inbound dma-range (0x0..0xC0000000); using
    // 4 GB here would swallow the outbound BAR0 window at 0xC0000000 and make
    // xHCI MMIO reads come back as inbound memory (USB dead on real hardware).
    device_put_u32(PCIE_BASE + PCIE_MISC_RC_BAR1_CONFIG_LO, 0);
    device_put_u32(PCIE_BASE + PCIE_MISC_RC_BAR2_CONFIG_LO, 0x10U);
    device_put_u32(PCIE_BASE + PCIE_MISC_RC_BAR2_CONFIG_HI, 0);
    device_put_u32(PCIE_BASE + PCIE_MISC_RC_BAR3_CONFIG_LO, 0);

    u32 mctrl = device_get_u32(PCIE_BASE + PCIE_MISC_MISC_CTRL);
    mctrl &= ~(PCIE_MISC_CTRL_SCB0_SIZE_MASK | (3U << 20));
    mctrl |= (0x10U << PCIE_MISC_CTRL_SCB0_SIZE_SHIFT) |
             PCIE_MISC_CTRL_MAX_BURST_128 |
             PCIE_MISC_CTRL_SCB_ACCESS_EN |
             PCIE_MISC_CTRL_CFG_READ_UR_MODE;
    device_put_u32(PCIE_BASE + PCIE_MISC_MISC_CTRL, mctrl);

    // 5. Configure Outbound Memory Window 0:
    // Maps CPU physical 0x600000000 .. 0x6000FFFFF (1 MB) -> PCIe 0xC0000000,
    // just above the 3 GB inbound window, so P2V(0x600000000) reaches VL805 BAR0.
    u32 cpu_base_mb = (u32)(PCIE_MMIO_BASE / 0x100000ULL);
    u32 cpu_limit_mb = (u32)((PCIE_MMIO_BASE + PCIE_MMIO_SIZE - 1ULL) / 0x100000ULL);
    device_put_u32(PCIE_BASE + PCIE_MISC_CPU_2_PCIE_MEM_WIN0_BASE_LIMIT,
                   ((cpu_limit_mb & 0xFFFU) << 20) | ((cpu_base_mb & 0xFFFU) << 4));
    device_put_u32(PCIE_BASE + PCIE_MISC_CPU_2_PCIE_MEM_WIN0_BASE_HI, cpu_base_mb >> 12);
    device_put_u32(PCIE_BASE + PCIE_MISC_CPU_2_PCIE_MEM_WIN0_LIMIT_HI, cpu_limit_mb >> 12);
    device_put_u32(PCIE_BASE + PCIE_MISC_CPU_2_PCIE_MEM_WIN0_HI, 0);
    device_put_u32(PCIE_BASE + PCIE_MISC_CPU_2_PCIE_MEM_WIN0_LO, VL805_BAR0_PCI_ADDR);
    kprintf("pcie: inbound BAR2 lo=0x%x hi=0x%x | misc_ctrl=0x%x outbound win0=0x%x\n",
            device_get_u32(PCIE_BASE + PCIE_MISC_RC_BAR2_CONFIG_LO),
            device_get_u32(PCIE_BASE + PCIE_MISC_RC_BAR2_CONFIG_HI),
            device_get_u32(PCIE_BASE + PCIE_MISC_MISC_CTRL),
            device_get_u32(PCIE_BASE + PCIE_MISC_CPU_2_PCIE_MEM_WIN0_BASE_LIMIT));

    // 6. Deassert PERST# and wait 100 ms per PCIe spec for link training
    device_put_u32(PCIE_BASE + PCIE_RGR1_SW_INIT_1, 0);
    delay_ms(100);

    bool link_up = false;
    for (int i = 0; i < 100; i++)
    {
        u32 st = device_get_u32(PCIE_BASE + PCIE_MISC_PCIE_STATUS);
        if ((st & (PCIE_STATUS_PHYLINKUP | PCIE_STATUS_DL_ACTIVE)) ==
            (PCIE_STATUS_PHYLINKUP | PCIE_STATUS_DL_ACTIVE))
        {
            link_up = true;
            break;
        }
        delay_ms(1);
    }

    if (!link_up)
    {
        kprintf("pcie: link down (no downstream endpoint detected)\n");
        return false;
    }

    // Enable CLKREQ# debug once link is up (matches rsta2/circle)
    dbg = device_get_u32(PCIE_BASE + PCIE_MISC_HARD_PCIE_HARD_DEBUG);
    dbg |= PCIE_HARD_DEBUG_CLKREQ_DEBUG_ENABLE;
    device_put_u32(PCIE_BASE + PCIE_MISC_HARD_PCIE_HARD_DEBUG, dbg);

    // The controller must be in Root Complex mode, not Endpoint mode.
    u32 pcie_status = device_get_u32(PCIE_BASE + PCIE_MISC_PCIE_STATUS);
    if (!(pcie_status & (1U << 7)))
    {
        kprintf("pcie: controller is in endpoint mode (status=0x%x)\n", pcie_status);
        return false;
    }

    // Present the RC as a PCIe-to-PCIe bridge (default class is endpoint).
    u32 id_val3 = device_get_u32(PCIE_BASE + PCIE_RC_CFG_PRIV1_ID_VAL3);
    id_val3 = (id_val3 & ~0xFFFFFFU) | 0x060400U;
    device_put_u32(PCIE_BASE + PCIE_RC_CFG_PRIV1_ID_VAL3, id_val3);

    // Inbound BAR2 must use little-endian data ordering.
    u32 endian = device_get_u32(PCIE_BASE + PCIE_RC_CFG_VENDOR_VENDOR_SPECIFIC_REG1);
    endian &= ~(3U << 2);
    device_put_u32(PCIE_BASE + PCIE_RC_CFG_VENDOR_VENDOR_SPECIFIC_REG1, endian);

    // Train the link at Gen2 (VL805 is a 5 GT/s device).
    u32 lnkcap = device_get_u32(PCIE_BASE + BRCM_PCIE_CAP_REGS + PCI_EXP_LNKCAP);
    lnkcap = (lnkcap & ~0xFU) | 2U;
    device_put_u32(PCIE_BASE + BRCM_PCIE_CAP_REGS + PCI_EXP_LNKCAP, lnkcap);
    u32 lnkctl2 = device_get_u32(PCIE_BASE + BRCM_PCIE_CAP_REGS + PCI_EXP_LNKCTL2);
    lnkctl2 = (lnkctl2 & ~0xFU) | 2U;
    device_put_u32(PCIE_BASE + BRCM_PCIE_CAP_REGS + PCI_EXP_LNKCTL2, lnkctl2);

    // 7. Configure Root Port (00:00.0) Bus Routing (0 -> 1) & Memory Window (0xC000..0xC000)
    pci_cfg_write32(0, 0, 0, 0x18, 0x00010100U);
    pci_cfg_write32(0, 0, 0, 0x20, 0xC000C000U);
    u32 rc_cmd = pci_cfg_read32(0, 0, 0, 0x04);
    pci_cfg_write32(0, 0, 0, 0x04, rc_cmd | 0x06U);

    // 8. Probe Endpoint 01:00.0 (Real Pi 4B: 0x1106:0x3483 | QEMU: 0x1b36:0x000d)
    u32 id = pci_cfg_read32(VL805_BUS, VL805_DEV, VL805_FN, 0x00);
    u16 vid = (u16)(id & 0xFFFFU);
    u16 did = (u16)((id >> 16) & 0xFFFFU);
    kprintf("pcie: link up! endpoint 01:00.0 VID=0x%x DID=0x%x\n", vid, did);
    if (vid == 0xFFFFU)
        return false;

    // QEMU's raspi4b uses qemu-xhci (0x1b36:0x000d); a real Pi 4B uses the
    // VL805 (0x1106:0x3483). QEMU does not implement the BCM2711 PWM block.
    qemu_machine = (vid == 0x1b36U && did == 0x000dU);

    // 9. Load/refresh the VL805 firmware through the VideoCore mailbox before
    //    programming its BARs. The firmware reset can clear endpoint config.
    if (vid == 0x1106U)
    {
        if (!mbox_notify_xhci_reset(VL805_BDF_ADDR))
            kprintf("pcie: mbox notify xhci reset returned false\n");
        delay_ms(100);

        id = pci_cfg_read32(VL805_BUS, VL805_DEV, VL805_FN, 0x00);
        vid = (u16)(id & 0xFFFFU);
        did = (u16)((id >> 16) & 0xFFFFU);
        kprintf("pcie: after xhci reset VID=0x%x DID=0x%x\n", vid, did);
        if (vid == 0xFFFFU)
            return false;
    }

    // 10. Assign 64-bit BAR0 = 0xC0000000 and enable Memory Space + Bus Master.
    //     Keep legacy INTx enabled (bit 10 = 0).
    pci_cfg_write32(VL805_BUS, VL805_DEV, VL805_FN, 0x10, VL805_BAR0_PCI_ADDR);
    pci_cfg_write32(VL805_BUS, VL805_DEV, VL805_FN, 0x14, 0);
    // 64-byte cache line, matching Circle's enable_device().
    pci_cfg_write32(VL805_BUS, VL805_DEV, VL805_FN, 0x0C, 64U / 4U);
    u32 cmd = pci_cfg_read32(VL805_BUS, VL805_DEV, VL805_FN, 0x04);
    pci_cfg_write32(VL805_BUS, VL805_DEV, VL805_FN, 0x04,
                    (cmd & ~(1U << 10)) | 0x06U | 0x40U | 0x100U);
    kprintf("pcie: endpoint command=0x%x status=0x%x (mem=%u master=%u)\n",
            pci_cfg_read32(VL805_BUS, VL805_DEV, VL805_FN, 0x04) & 0xFFFFU,
            pci_cfg_read32(VL805_BUS, VL805_DEV, VL805_FN, 0x04) >> 16,
            (pci_cfg_read32(VL805_BUS, VL805_DEV, VL805_FN, 0x04) >> 1) & 1U,
            (pci_cfg_read32(VL805_BUS, VL805_DEV, VL805_FN, 0x04) >> 2) & 1U);

    // 11. Ensure the endpoint advertises INTA. Circle's xHCI driver uses
    //     PCIe legacy INTA (GIC SPI 143 / INTID 175) on the Pi 4.
    u32 int_pin = pci_cfg_read32(VL805_BUS, VL805_DEV, VL805_FN, 0x3C);
    if (((int_pin >> 8) & 0xFFU) == 0)
        pci_cfg_write32(VL805_BUS, VL805_DEV, VL805_FN, 0x3C,
                        (int_pin & ~0xFF00U) | (1U << 8));

    // 12. Explicitly disable MSI so the VL805 uses INTA. The BCM2711 MSI
    //     target address must stay outside the inbound DMA window, and the
    //     reference driver avoids that setup for xHCI.
    u32 status_cap = pci_cfg_read32(VL805_BUS, VL805_DEV, VL805_FN, 0x04);
    if (status_cap & (1U << 20)) // Capabilities List supported
    {
        u8 cap_ptr = (u8)(pci_cfg_read32(VL805_BUS, VL805_DEV, VL805_FN, 0x34) & 0xFCU);
        while (cap_ptr != 0)
        {
            u32 cap_hdr = pci_cfg_read32(VL805_BUS, VL805_DEV, VL805_FN, cap_ptr);
            if ((cap_hdr & 0xFFU) == 0x05U) // PCI_CAP_ID_MSI
            {
                u16 msi_ctrl = (u16)(cap_hdr >> 16);
                msi_ctrl &= ~1U; // clear MSI Enable
                pci_cfg_write32(VL805_BUS, VL805_DEV, VL805_FN, cap_ptr,
                                (cap_hdr & 0xFFFFU) | ((u32)msi_ctrl << 16));
                break;
            }
            cap_ptr = (u8)((cap_hdr >> 8) & 0xFCU);
        }
    }

    // Verify xHCI Capability Registers are readable at VL805_MMIO_KVA
    u32 cap0 = device_get_u32(VL805_MMIO_KVA + 0x00);
    kprintf("pcie: BAR0=0x%x | xHCI CAPLENGTH=0x%x HCIVERSION=0x%x\n",
            pci_cfg_read32(VL805_BUS, VL805_DEV, VL805_FN, 0x10),
            cap0 & 0xFFU, (cap0 >> 16) & 0xFFFFU);

    return (cap0 != 0xFFFFFFFFU && cap0 != 0);
}

void pcie_msi_ack(void)
{
    u32 status = device_get_u32(PCIE_BASE + PCIE_MSI_INTR2_STATUS);
    if (status)
        device_put_u32(PCIE_BASE + PCIE_MSI_INTR2_CLR, status);
}