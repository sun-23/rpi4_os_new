#include "aarch64.h"
#include "kalloc.h"
#include "pcie.h"
#include "printf.h"
#include "spinlock.h"
#include "vm.h"
#include "xhci.h"
#include "usb_audio.h"

// Capability Register Offsets
#define XHCI_CAP_CAPLENGTH 0x00UL
#define XHCI_CAP_HCSPARAMS1 0x04UL
#define XHCI_CAP_HCSPARAMS2 0x08UL
#define XHCI_CAP_HCCPARAMS1 0x10UL
#define XHCI_CAP_DBOFF 0x14UL
#define XHCI_CAP_RTSOFF 0x18UL

// Operational Register Offsets (relative to op_base)
#define XHCI_OP_USBCMD 0x00UL
#define XHCI_OP_USBSTS 0x04UL
#define XHCI_OP_PAGESIZE 0x08UL
#define XHCI_OP_DNCTRL 0x14UL
#define XHCI_OP_CRCR 0x18UL
#define XHCI_OP_DCBAAP 0x30UL
#define XHCI_OP_CONFIG 0x38UL
#define XHCI_OP_PORTSC(p) (0x400UL + (u64)(p) * 0x10UL)

// USBCMD / USBSTS Bits
#define USBCMD_RS (1U << 0)
#define USBCMD_HCRST (1U << 1)
#define USBCMD_INTE (1U << 2)
#define USBSTS_HCH (1U << 0)
#define USBSTS_EINT (1U << 3)
#define USBSTS_CNR (1U << 11)
#define USBSTS_HCE (1U << 12)

// PORTSC Bits
#define PORTSC_CCS (1U << 0)
#define PORTSC_PED (1U << 1)
#define PORTSC_PR (1U << 4)
#define PORTSC_PP (1U << 9)
#define PORTSC_PLS_SHIFT 5
#define PORTSC_PLS_MASK (0xFU << PORTSC_PLS_SHIFT)
#define PORTSC_PLS_U0 0U
#define PORTSC_SPEED_SHIFT 10
#define PORTSC_SPEED_MASK (0xFU << PORTSC_SPEED_SHIFT)
#define PORTSC_CSC (1U << 17)
#define PORTSC_PEC (1U << 18)
#define PORTSC_PRC (1U << 21)
#define PORTSC_W1C_MASK (PORTSC_CSC | PORTSC_PEC | (1U << 19) | (1U << 20) | PORTSC_PRC | (1U << 22) | (1U << 23))
#define PORTSC_PRESERVE_MASK (~(PORTSC_W1C_MASK | PORTSC_PED))

// TRB Types
#define TRB_TYPE_NORMAL 1U
#define TRB_TYPE_SETUP 2U
#define TRB_TYPE_DATA 3U
#define TRB_TYPE_STATUS 4U
#define TRB_TYPE_LINK 6U
#define TRB_TYPE_ENABLE_SLOT 9U
#define TRB_TYPE_ADDRESS_DEV 11U
#define TRB_TYPE_CONFIG_EP 12U
#define TRB_TYPE_NO_OP_CMD 23U
#define TRB_TYPE_TRANSFER_EVT 32U
#define TRB_TYPE_CMD_COMP_EVT 33U
#define TRB_TYPE_PORT_CHG_EVT 34U

#define TRB_CYCLE (1U << 0)
#define TRB_TC (1U << 1)
#define TRB_ISP (1U << 2)
#define TRB_IOC (1U << 5)
#define TRB_SIA (1U << 31) // Start Isoch ASAP (isochronous TRBs)
#define TRB_IDT (1U << 6)
#define TRB_DIR_IN (1U << 16)
#define TRB_TRT_IN (3U << 16)
#define TRB_TRT_NO_DATA (0U << 16)
#define TRB_TYPE(t) ((u32)(t) << 10)
#define TRB_GET_TYPE(ctrl) (((ctrl) >> 10) & 0x3FU)
#define TRB_GET_COMP_CODE(st) (((st) >> 24) & 0xFFU)

#define TRB_TYPE_DISABLE_SLOT 10U

#define AUDIO_ISO_BUFFERS 8U

typedef struct __attribute__((packed))
{
    u64 ring_seg_base;
    u32 ring_seg_size;
    u32 rsvd;
} XhciErstEntry;

// State of a USB 2.0 hub that has been enumerated. The xHCI Slot Context of a
// device behind a hub must carry the hub's slot ID and downstream port number
// (TT fields) for split transactions to full/low-speed devices.
typedef struct
{
    bool active;
    u8 slot_id;
    u8 port_id;
    u8 nports;
    u8 mtt; // multiple transaction translators
    u8 ttt; // TT think time
} XhciHub;

static struct
{
    Spinlock lock;

    bool initialized;
    u64 cap_base;
    u64 op_base;
    u64 rt_base;
    u64 db_base;
    u32 max_slots;
    u32 max_ports;
    u32 ctx_size; // 32 or 64 bytes (HCCPARAMS1.CSZ)

    u64 *dcbaa;
    void *dev_ctx[XHCI_MAX_SLOTS + 1];
    u8 *in_ctx_buf;
    u8 *desc_buf;

    XhciTrb *cmd_ring;
    u32 cmd_enq;
    u8 cmd_ccs;

    XhciTrb *evt_ring;
    XhciErstEntry *erst;
    u32 evt_deq;
    u8 evt_ccs;

    UsbHidDevice hid_devs[XHCI_MAX_SLOTS];
    XhciHub hubs[XHCI_MAX_SLOTS];
    u8 port_usb2[256];
    bool protocol_caps;
} xhci;

// 64-bit xHCI registers are written as two 32-bit accesses, lower dword then
// upper dword, exactly like Circle's CXHCIMMIOSpace::op_write64(). The VL805
// mishandles a single 64-bit store to these registers.
static inline void xhci_write64(u64 addr, u64 val)
{
    device_put_u32(addr, (u32)val);
    device_put_u32(addr + 4, (u32)(val >> 32));
    arch_dsb_sy();
}

static inline u64 xhci_read64(u64 addr)
{
    u32 lo = device_get_u32(addr);
    u32 hi = device_get_u32(addr + 4);
    return ((u64)hi << 32) | lo;
}

// Program the Command Ring Control Register. The lower dword carries the ring
// pointer (bits 63:6) and the Run/Stop bit, the upper dword the address above
// 32 bits. The xHCI spec only allows the pointer to be changed while the
// command ring is stopped (CRCR.CRR == 0).
static void xhci_set_cmd_ring(u64 ring_pa)
{
    u64 crcr = ring_pa | 1ULL;
    xhci_write64(xhci.op_base + XHCI_OP_CRCR, crcr);
}

static void xhci_dump64(const char *name, u64 addr)
{
    u32 lo = device_get_u32(addr);
    u32 hi = device_get_u32(addr + 4);
    kprintf("%s hi=0x%x lo=0x%x", name, hi, lo);
}

// Print the page-table entry of a DMA buffer, so a real-hardware log shows
// whether the buffer is really mapped Normal Non-cacheable (AttrIndx 1).
static void xhci_dump_pte(const char *name, void *va)
{
    u64 ttbr1;
    asm volatile("mrs %0, ttbr1_el1" : "=r"(ttbr1));
    pagetable_t pt = (pagetable_t)P2V(ttbr1 & 0x0000FFFFFFFFF000ULL);
    u64 *pte = walk(pt, (u64)va, false);
    u64 val = pte ? *pte : 0;
    u64 attr = (val >> 2) & 0x7ULL;
    kprintf("xhci: %s pte=0x%llx attr_idx=%llu%s\n", name,
            (unsigned long long)val, (unsigned long long)attr,
            attr == 1 ? " (non-cacheable)" : " (NOT non-cacheable)");
}

// Forward hook into Stage 3 HID report decoder
extern void usbhid_handle_report(UsbHidDevice *dev, const u8 *data, u32 len);

// ---------------------------------------------------------------------------
// DMA cache maintenance
//
// The xHCI rings, contexts and buffers come from xhci_dma_alloc(), which is meant
// to be mapped Normal Non-cacheable. On a real Pi 4 the CPU can still hold
// cache lines for them, so every hand-off to or from the controller is fenced
// explicitly. These operations are no-ops if the mapping really is
// non-cacheable, so they are safe in both cases (QEMU has no cache model).
// ---------------------------------------------------------------------------
static u64 xhci_cache_line(void)
{
    u64 ctr;
    asm volatile("mrs %0, ctr_el0" : "=r"(ctr));
    return 4ULL << ((ctr >> 16) & 0xF);
}

// Push CPU writes out to the point of coherency (device will read).
static void dma_clean(const void *buf, u32 bytes)
{
    u64 line = xhci_cache_line();
    u64 start = (u64)buf & ~(line - 1);
    u64 end = (u64)buf + bytes;

    for (u64 p = start; p < end; p += line)
        asm volatile("dc cvac, %0" : : "r"(p) : "memory");
    arch_dsb_sy();
}

// Discard stale lines before the CPU reads what the device wrote.
static void dma_invalidate(const void *buf, u32 bytes)
{
    u64 line = xhci_cache_line();
    u64 start = (u64)buf & ~(line - 1);
    u64 end = (u64)buf + bytes;

    for (u64 p = start; p < end; p += line)
        asm volatile("dc ivac, %0" : : "r"(p) : "memory");
    arch_dsb_sy();
}

// Drop dirty/stale lines and hand the buffer to the device.
static void dma_clean_invalidate(const void *buf, u32 bytes)
{
    u64 line = xhci_cache_line();
    u64 start = (u64)buf & ~(line - 1);
    u64 end = (u64)buf + bytes;

    for (u64 p = start; p < end; p += line)
        asm volatile("dc civac, %0" : : "r"(p) : "memory");
    arch_dsb_sy();
}

// ---------------------------------------------------------------------------
// xHCI DMA pool
//
// Like Circle's coherent memory region, all xHCI rings, contexts and buffers
// live at a low physical address inside the kernel image, not in the heap.
// The PCIe inbound window has to cover this memory for the controller's DMA.
// ---------------------------------------------------------------------------
#define XHCI_DMA_POOL_PAGES 128
static u8 xhci_dma_pool[XHCI_DMA_POOL_PAGES * PGSIZE]
    __attribute__((section(".dma_low"), aligned(PGSIZE)));
static u32 xhci_dma_used;

static void *xhci_dma_alloc(u32 npages)
{
    if (npages == 0 || xhci_dma_used + npages > XHCI_DMA_POOL_PAGES)
        return NULL;

    u8 *p = &xhci_dma_pool[(usize)xhci_dma_used * PGSIZE];
    xhci_dma_used += npages;
    for (usize i = 0; i < (usize)npages * PGSIZE; i++)
        p[i] = 0;

    // Drop the zero lines from the cache (the device owns the buffer next).
    dma_clean_invalidate(p, npages * PGSIZE);

    return p;
}

static void delay_ms(u32 ms)
{
    u64 freq = get_clock_frequency();
    u64 ticks = (freq / 1000ULL) * (u64)ms;
    u64 start = get_timestamp();
    while ((get_timestamp() - start) < ticks)
        asm volatile("nop");
}

static inline void ring_doorbell(u32 slot, u32 target)
{
    arch_dsb_sy();
    device_put_u32(xhci.db_base + (u64)slot * 4ULL, target);
    // Flush the posted write (the doorbell register reads back as zero).
    (void)device_get_u32(xhci.db_base + (u64)slot * 4ULL);
}

static void xhci_handoff_bios(u32 hccparams1)
{
    u32 xecp = (hccparams1 >> 16) & 0xFFFFU;
    if (xecp == 0)
        return;

    u64 ext_addr = xhci.cap_base + ((u64)xecp << 2);
    while (1)
    {
        u32 cap = device_get_u32(ext_addr);
        u8 cap_id = (u8)(cap & 0xFFU);
        u8 next = (u8)((cap >> 8) & 0xFFU);

        if (cap_id == 1) // USB Legacy Support
        {
            device_put_u32(ext_addr, cap | (1U << 24)); // Set OS Owned Semaphore
            for (int i = 0; i < 100; i++)
            {
                if ((device_get_u32(ext_addr) & (1U << 16)) == 0)
                    break;
                delay_ms(1);
            }
            // Disable SMI interrupts in USBLEGCTLSTS (offset + 4)
            device_put_u32(ext_addr + 4, 0);
            break;
        }
        if (next == 0)
            break;
        ext_addr += ((u64)next << 2);
    }
}

static void xhci_detect_protocols(u32 hccparams1)
{
    xhci.protocol_caps = false;
    for (u32 i = 0; i < 256; i++)
        xhci.port_usb2[i] = 0;

    u32 xecp = (hccparams1 >> 16) & 0xFFFFU;
    if (xecp == 0)
        return;

    u64 ext_addr = xhci.cap_base + ((u64)xecp << 2);
    for (int guard = 0; guard < 64; guard++)
    {
        u32 cap = device_get_u32(ext_addr);
        u8 cap_id = (u8)(cap & 0xFFU);
        u8 next = (u8)((cap >> 8) & 0xFFU);

        if (cap_id == 2) // Supported Protocol
        {
            // bcdUSB is stored in bits 31:16; the major revision is the high
            // byte. Port Offset (1-based) and Port Count follow at +8.
            u8 major = (u8)(cap >> 24);
            u32 ports = device_get_u32(ext_addr + 8);
            u8 start = (u8)(ports & 0xFFU);
            u8 count = (u8)((ports >> 8) & 0xFFU);

            xhci.protocol_caps = true;
            for (u32 i = 0; i < count; i++)
            {
                u32 port = (u32)start + i;
                if (port >= 1 && port <= xhci.max_ports)
                    xhci.port_usb2[port - 1] = (major == 2);
            }
        }

        if (next == 0)
            break;
        ext_addr += ((u64)next << 2);
    }
}

static void ring_enqueue(XhciTrb *ring, u32 *enq, u8 *ccs, u64 param, u32 status, u32 ctrl)
{
    u32 idx = *enq;
    ring[idx].param = param;
    ring[idx].status = status;
    arch_dsb_sy();
    ring[idx].control = (ctrl & ~TRB_CYCLE) | (*ccs ? TRB_CYCLE : 0);
    dma_clean(&ring[idx], sizeof(XhciTrb));

    idx++;
    if (idx == XHCI_RING_TRBS - 1)
    {
        // Update Link TRB cycle bit and toggle producer cycle state
        u32 link_ctrl = TRB_TYPE(TRB_TYPE_LINK) | TRB_TC | (*ccs ? TRB_CYCLE : 0);
        ring[idx].param = V2P((u64)ring);
        ring[idx].status = 0;
        arch_dsb_sy();
        ring[idx].control = link_ctrl;
        dma_clean(&ring[idx], sizeof(XhciTrb));
        idx = 0;
        *ccs ^= 1;
    }
    *enq = idx;
}

static void zero_page(void *p)
{
    u64 *q = (u64 *)p;
    for (usize i = 0; i < PGSIZE / 8; i++)
        q[i] = 0;
}

static inline void xhci_ack_interrupts(void)
{
    u64 ir0 = xhci.rt_base + 0x20UL;

    // USBSTS contains several RW1C sources besides EINT (PCD, HSE, HCE, ...).
    // INTA is level-triggered and stays asserted while *any* enabled source is
    // set, so write back every set bit to clear them all (matches Circle's
    // xhcidevice interrupt handler). Clearing only EINT can leave PCD set and
    // cause an interrupt storm after a port-change event.
    u32 status = device_get_u32(xhci.op_base + XHCI_OP_USBSTS);
    device_put_u32(xhci.op_base + XHCI_OP_USBSTS, status | USBSTS_EINT);
    device_put_u32(ir0 + 0x00UL, (1U << 1) | 1U); // IE=1, clear IP (RW1C)
    arch_dsb_sy();
}

static void xhci_handle_hid_transfer(UsbHidDevice *dev, u32 status)
{
    u32 xfer_len = dev->intr_mps ? dev->intr_mps : 8;
    u32 rem = status & 0xFFFFFFU;
    u32 actual_len = (xfer_len >= rem) ? (xfer_len - rem) : xfer_len;

    // The controller wrote the report: drop stale CPU lines before decoding.
    dma_invalidate(dev->intr_buf, xfer_len);
    usbhid_handle_report(dev, dev->intr_buf, actual_len);

    // Re-arm next Interrupt IN transfer
    ring_enqueue(dev->intr_ring, &dev->intr_enq, &dev->intr_ccs,
                 V2P((u64)dev->intr_buf), xfer_len,
                 TRB_TYPE(TRB_TYPE_NORMAL) | TRB_ISP | TRB_IOC);
    ring_doorbell(dev->slot_id, dev->intr_ep_num);
}

static void xhci_audio_submit_packet(UsbHidDevice *dev, u32 idx)
{
    u8 *pkt = dev->intr_buf + idx * dev->audio_packet_size;
    usb_audio_fill_packet(pkt, dev->audio_packet_size);
    dma_clean(pkt, dev->audio_packet_size);
    ring_enqueue(dev->intr_ring, &dev->intr_enq, &dev->intr_ccs,
                 V2P((u64)pkt), dev->audio_packet_size,
                 TRB_TYPE(TRB_TYPE_NORMAL) | TRB_SIA | TRB_IOC);
}

void xhci_audio_start(void)
{
    if (!xhci.initialized)
        return;

    acquire(&xhci.lock);
    for (u32 i = 0; i < XHCI_MAX_SLOTS; i++)
    {
        UsbHidDevice *dev = &xhci.hid_devs[i];
        if (!dev->active || !dev->is_audio || dev->audio_started)
            continue;
        if (dev->audio_packet_size == 0 || !dev->intr_buf)
            continue;
        if (dev->audio_packet_size * AUDIO_ISO_BUFFERS > PGSIZE)
            continue;

        dev->audio_started = true;
        dev->audio_done_idx = 0;
        for (u32 n = 0; n < AUDIO_ISO_BUFFERS; n++)
            xhci_audio_submit_packet(dev, n);
        ring_doorbell(dev->slot_id, dev->audio_ep_num);
    }
    release(&xhci.lock);
}

static void xhci_handle_audio_transfer(UsbHidDevice *dev, u32 status)
{
    (void)status;
    if (!dev->is_audio || dev->audio_packet_size == 0 || !dev->intr_buf)
        return;
    if (dev->audio_packet_size * AUDIO_ISO_BUFFERS > PGSIZE)
        return;

    u32 idx = dev->audio_done_idx;
    dev->audio_done_idx = (idx + 1U) % AUDIO_ISO_BUFFERS;
    xhci_audio_submit_packet(dev, idx);
    ring_doorbell(dev->slot_id, dev->audio_ep_num);

}

static void xhci_handle_transfer(UsbHidDevice *dev, u32 status)
{
    if (dev->is_audio)
        xhci_handle_audio_transfer(dev, status);
    else
        xhci_handle_hid_transfer(dev, status);
}

static void xhci_teardown_port(u8 port_id)
{
    for (u32 i = 0; i < XHCI_MAX_SLOTS; i++)
    {
        UsbHidDevice *dev = &xhci.hid_devs[i];
        if (dev->active && dev->port_id == port_id)
        {
            u8 slot_id = dev->slot_id;
            bool was_audio = dev->is_audio;
            if (was_audio)
                usb_audio_set_device(false, 0, 0);
            dev->active = false;
            dev->is_audio = false;
            arch_dsb_sy();

            // Queue Disable Slot command without blocking inside IRQ context
            ring_enqueue(xhci.cmd_ring, &xhci.cmd_enq, &xhci.cmd_ccs,
                         0, 0, TRB_TYPE(TRB_TYPE_DISABLE_SLOT) | ((u32)slot_id << 24));
            ring_doorbell(0, 0);

            kprintf("xhci: detached USB %s on port %u (slot %u)\n",
                    was_audio ? "Audio" : (dev->protocol == 1 ? "Keyboard" : "Mouse"),
                    port_id, slot_id);
        }
    }

    for (u32 i = 0; i < XHCI_MAX_SLOTS; i++)
    {
        XhciHub *hub = &xhci.hubs[i];
        if (hub->active && hub->port_id == port_id)
        {
            u8 slot_id = hub->slot_id;
            hub->active = false;
            ring_enqueue(xhci.cmd_ring, &xhci.cmd_enq, &xhci.cmd_ccs,
                         0, 0, TRB_TYPE(TRB_TYPE_DISABLE_SLOT) | ((u32)slot_id << 24));
            ring_doorbell(0, 0);
            kprintf("xhci: detached USB2 Hub on port %u (slot %u)\n", port_id, slot_id);
        }
    }
}

static bool xhci_wait_event(u8 expected_type, u8 expected_slot, u8 *out_slot, u8 *out_cc, u32 timeout_ms)
{
    u64 ir0 = xhci.rt_base + 0x20UL;
    for (u32 t = 0; t < timeout_ms; t++)
    {
        arch_dsb_sy();
        XhciTrb *ev = &xhci.evt_ring[xhci.evt_deq];
        dma_invalidate(ev, sizeof(XhciTrb));
        u32 ctrl = ev->control;
        if ((ctrl & TRB_CYCLE) == xhci.evt_ccs)
        {
            u8 type = (u8)TRB_GET_TYPE(ctrl);
            u32 status = ev->status;
            u8 cc = (u8)TRB_GET_COMP_CODE(status);
            u8 slot = (u8)((ctrl >> 24) & 0xFFU);

            xhci.evt_deq++;
            if (xhci.evt_deq == XHCI_RING_TRBS)
            {
                xhci.evt_deq = 0;
                xhci.evt_ccs ^= 1;
            }

            // Advance Event Ring Dequeue Pointer (ERDP) & clear EHB (bit 3)
            u64 deq_pa = V2P((u64)&xhci.evt_ring[xhci.evt_deq]);
            xhci_write64(ir0 + 0x18UL, deq_pa | (1ULL << 3));

            if (type == TRB_TYPE_PORT_CHG_EVT)
            {
                continue;
            }
            if (type == TRB_TYPE_TRANSFER_EVT && slot >= 1 && slot <= XHCI_MAX_SLOTS)
            {
                UsbHidDevice *other = &xhci.hid_devs[slot - 1];
                if (other->active && (expected_type != TRB_TYPE_TRANSFER_EVT || slot != expected_slot))
                {
                    xhci_handle_transfer(other, status);
                    t = 0;
                    continue;
                }
            }
            if (type == expected_type && (expected_slot == 0 || slot == expected_slot))
            {
                if (out_slot)
                    *out_slot = slot;
                if (out_cc)
                    *out_cc = cc;
                return (cc == 1 || cc == 13); // 1 = Success, 13 = Short Packet
            }
            // Re-check immediately if another event is already queued
            t = (t > 0) ? (t - 1) : 0;
            continue;
        }
        delay_ms(1);
    }
    return false;
}

static bool xhci_send_cmd(u64 param, u32 status, u32 ctrl, u8 *out_slot, u8 *out_cc)
{
    // Commands that carry an Input Context let the controller read it.
    if (param != 0)
        dma_clean((const void *)P2V(param), PGSIZE);

    ring_enqueue(xhci.cmd_ring, &xhci.cmd_enq, &xhci.cmd_ccs, param, status, ctrl);
    ring_doorbell(0, 0);
    return xhci_wait_event(TRB_TYPE_CMD_COMP_EVT, 0, out_slot, out_cc, 500);
}

// Diagnostic: try to get the controller to consume a single No-Op command
// using several ways to program CRCR. Returns true as soon as one works.
static bool xhci_cmd_probe(u8 variant)
{
    u64 pa = V2P((u64)xhci.cmd_ring);
    u32 lo = (u32)(pa | 1ULL);
    u32 hi = (u32)(pa >> 32);

    // Keep a single No-Op TRB at index 0 and always point the ring at it.
    xhci.cmd_ring[0].param = 0;
    xhci.cmd_ring[0].status = 0;
    arch_dsb_sy();
    xhci.cmd_ring[0].control = TRB_TYPE(TRB_TYPE_NO_OP_CMD) | TRB_CYCLE;
    dma_clean(&xhci.cmd_ring[0], sizeof(XhciTrb));

    switch (variant)
    {
    case 0: // low, high, low
        device_put_u32(xhci.op_base + XHCI_OP_CRCR, lo);
        device_put_u32(xhci.op_base + XHCI_OP_CRCR + 4, hi);
        device_put_u32(xhci.op_base + XHCI_OP_CRCR, lo);
        break;
    case 1: // high, low (spec order)
        device_put_u32(xhci.op_base + XHCI_OP_CRCR + 4, hi);
        device_put_u32(xhci.op_base + XHCI_OP_CRCR, lo);
        break;
    case 2: // low only
        device_put_u32(xhci.op_base + XHCI_OP_CRCR, lo);
        break;
    case 3: // stop the ring first, then low, high, low
        device_put_u32(xhci.op_base + XHCI_OP_CRCR,
                       device_get_u32(xhci.op_base + XHCI_OP_CRCR) | 2U);
        for (int w = 0; w < 100; w++)
        {
            if (!(device_get_u32(xhci.op_base + XHCI_OP_CRCR) & 8U))
                break;
            delay_ms(1);
        }
        device_put_u32(xhci.op_base + XHCI_OP_CRCR, lo);
        device_put_u32(xhci.op_base + XHCI_OP_CRCR + 4, hi);
        device_put_u32(xhci.op_base + XHCI_OP_CRCR, lo);
        break;
    default: // make sure the controller runs, then low, high, low
        device_put_u32(xhci.op_base + XHCI_OP_USBCMD, USBCMD_RS | USBCMD_INTE);
        delay_ms(5);
        device_put_u32(xhci.op_base + XHCI_OP_CRCR, lo);
        device_put_u32(xhci.op_base + XHCI_OP_CRCR + 4, hi);
        device_put_u32(xhci.op_base + XHCI_OP_CRCR, lo);
        break;
    }

    ring_doorbell(0, 0);
    u8 cc = 0;
    bool ok = xhci_wait_event(TRB_TYPE_CMD_COMP_EVT, 0, NULL, &cc, 100);

    u32 db = device_get_u32(xhci.db_base);
    kprintf("xhci: cmd probe %u %s (cc=%u, evt=0x%x, db=0x%x, ", variant,
            ok ? "ok" : "FAILED", cc, xhci.evt_ring[0].control, db);
    xhci_dump64("CRCR", xhci.op_base + XHCI_OP_CRCR);
    kprintf(")\n");

    if (ok)
        xhci.cmd_enq = 1; // the controller consumed TRB 0
    return ok;
}

static bool xhci_control_xfer(UsbHidDevice *dev, u8 bmReqType, u8 bReq, u16 wVal, u16 wIdx, u16 wLen, void *data_dma)
{
    u64 setup_pkt = (u64)bmReqType |
                    ((u64)bReq << 8) |
                    ((u64)wVal << 16) |
                    ((u64)wIdx << 32) |
                    ((u64)wLen << 48);

    bool dir_in = (bmReqType & 0x80U) != 0;
    u32 trt = (wLen == 0) ? TRB_TRT_NO_DATA : (dir_in ? TRB_TRT_IN : (2U << 16));

    // Make the data buffer coherent with the controller before the transfer.
    if (wLen > 0 && data_dma)
    {
        if (dir_in)
            dma_clean_invalidate(data_dma, wLen);
        else
            dma_clean(data_dma, wLen);
    }

    ring_enqueue(dev->ep0_ring, &dev->ep0_enq, &dev->ep0_ccs,
                 setup_pkt, 8, TRB_TYPE(TRB_TYPE_SETUP) | TRB_IDT | trt);

    if (wLen > 0 && data_dma)
    {
        ring_enqueue(dev->ep0_ring, &dev->ep0_enq, &dev->ep0_ccs,
                     V2P((u64)data_dma), wLen,
                     TRB_TYPE(TRB_TYPE_DATA) | (dir_in ? TRB_DIR_IN : 0));
    }

    // Status stage direction is opposite of Data stage (or IN if no data stage)
    u32 status_dir = (wLen > 0 && dir_in) ? 0 : TRB_DIR_IN;
    ring_enqueue(dev->ep0_ring, &dev->ep0_enq, &dev->ep0_ccs,
                 0, 0, TRB_TYPE(TRB_TYPE_STATUS) | TRB_IOC | status_dir);

    ring_doorbell(dev->slot_id, 1); // DCI 1 = EP0
    u8 cc = 0;
    bool ok = xhci_wait_event(TRB_TYPE_TRANSFER_EVT, dev->slot_id, NULL, &cc, 500);

    // Drop any stale line the CPU may have cached while the device wrote the
    // IN data, so the caller reads what the controller actually transferred.
    if (ok && wLen > 0 && data_dma && dir_in)
        dma_invalidate(data_dma, wLen);

    return ok;
}

static u16 default_ep0_mps(u8 speed)
{
    if (speed == 4)
        return 512; // SuperSpeed
    if (speed == 3)
        return 64; // High-Speed
    return 8;      // Full-Speed (1) or Low-Speed (2)
}

// Convert a USB endpoint bInterval to the xHCI endpoint context interval
// encoding (2^(Interval-1) microframes for HS/SS, 125us units for FS/LS).
static u8 xhci_convert_interval(u8 bInterval, u8 speed)
{
    if (bInterval == 0)
        bInterval = 1;

    if (speed >= 3)
    {
        if (bInterval > 16)
            bInterval = 16;
        return (u8)(bInterval - 1);
    }

    unsigned i;
    for (i = 3; i < 11; i++)
    {
        if (125U * (1U << i) >= 1000U * bInterval)
            break;
    }
    return (u8)i;
}

static bool xhci_setup_audio(UsbHidDevice *dev, const u8 *desc, u16 total_len,
                            u8 config_val)
{
    u8 iface = 0, alt = 0;
    u8 ep_addr = 0, ep_interval = 0;
    u16 mps = 0, channels = 0;
    u8 subframe = 0, bits = 0;
    u32 rate = 0;
    bool recognized = false, have_ep = false;
    bool in_as = false;
    u8 cur_iface = 0, cur_alt = 0;

    for (u16 off = 0; off + 2 <= total_len;)
    {
        u8 dlen = desc[off];
        u8 dtype = desc[off + 1];
        if (dlen < 2 || off + dlen > total_len)
            break;

        if (dtype == 4 && dlen >= 9) // Interface
        {
            cur_iface = desc[off + 2];
            cur_alt = desc[off + 3];
            u8 cls = desc[off + 5];
            u8 sub = desc[off + 6];
            in_as = (cls == 0x01 && sub == 0x02 && cur_alt > 0);
            if (in_as)
            {
                recognized = true;
                iface = cur_iface;
                alt = cur_alt;
            }
        }
        else if (dtype == 0x24 && dlen >= 8 && in_as && desc[off + 2] == 0x02)
        {
            // Class-specific AS Format Type I descriptor.
            if (desc[off + 3] == 1)
            {
                channels = desc[off + 4];
                subframe = desc[off + 5];
                bits = desc[off + 6];
                u8 nfreq = desc[off + 7];

                if (nfreq > 0)
                {
                    u32 first = 0;
                    bool has48000 = false;
                    for (u8 fi = 0; fi < nfreq; fi++)
                    {
                        u16 p = (u16)(off + 8 + fi * 3);
                        if (p + 3 > off + dlen)
                            break;
                        u32 r = (u32)desc[p] |
                                ((u32)desc[p + 1] << 8) |
                                ((u32)desc[p + 2] << 16);
                        if (fi == 0)
                            first = r;
                        if (r == 48000)
                            has48000 = true;
                    }
                    rate = has48000 ? 48000 : first;
                }
                else if (dlen >= 14)
                {
                    // Continuous range: tSamFreq1 (min) and tSamFreq2 (max).
                    u32 lo = (u32)desc[off + 8] |
                             ((u32)desc[off + 9] << 8) |
                             ((u32)desc[off + 10] << 16);
                    u32 hi = (u32)desc[off + 11] |
                             ((u32)desc[off + 12] << 8) |
                             ((u32)desc[off + 13] << 16);
                    if (48000 >= lo && 48000 <= hi)
                        rate = 48000;
                }
            }
        }
        else if (dtype == 5 && dlen >= 7 && in_as) // Endpoint
        {
            u8 addr = desc[off + 2];
            u8 attr = desc[off + 3];
            u16 epmps = (u16)(((u16)desc[off + 4] |
                               ((u16)desc[off + 5] << 8)) & 0x7FFU);
            if ((addr & 0x80U) == 0 && (attr & 0x03U) == 1) // Isoch OUT
            {
                ep_addr = addr;
                mps = epmps;
                ep_interval = desc[off + 6];
                have_ep = true;
            }
        }
        off += dlen;
    }

    if (!recognized)
        return false;

    if (!have_ep || channels != 2 || subframe != 2 || bits != 16)
    {
        kprintf("xhci: audio slot %u unsupported format (ch=%u sub=%u bits=%u ep=%d)\n",
                dev->slot_id, channels, subframe, bits, have_ep);
        return true;
    }
    if (rate == 0)
        rate = 48000;
    if (rate != 48000)
    {
        kprintf("xhci: audio slot %u unsupported rate %u\n", dev->slot_id, rate);
        return true;
    }
    if (mps == 0)
    {
        kprintf("xhci: audio slot %u invalid packet size %u\n", dev->slot_id, mps);
        return true;
    }

    // wMaxPacketSize is an upper bound. The payload per service interval is
    // determined by the sample rate and interval; use that for TRB length so
    // devices with padded max packets do not play extra samples.
    u32 bytes_per_frame = (u32)channels * subframe;
    u32 frames_per_interval;
    if (dev->speed >= 3)
    {
        u32 microframes = 1U << (ep_interval ? (ep_interval - 1U) : 0U);
        frames_per_interval = (rate / 8000U) * microframes;
    }
    else
    {
        u32 ms_interval = ep_interval ? ep_interval : 1U;
        frames_per_interval = (rate / 1000U) * ms_interval;
    }
    u32 packet_bytes = frames_per_interval * bytes_per_frame;
    if (packet_bytes == 0 || packet_bytes > mps)
        packet_bytes = mps;
    if (packet_bytes * AUDIO_ISO_BUFFERS > PGSIZE)
    {
        kprintf("xhci: audio slot %u packet pool too small (%u x %u)\n",
                dev->slot_id, packet_bytes, AUDIO_ISO_BUFFERS);
        return true;
    }

    u8 cc = 0;
    if (!xhci_control_xfer(dev, 0x00, 9, config_val, 0, 0, NULL))
    {
        kprintf("xhci: audio SET_CONFIGURATION failed slot %u\n", dev->slot_id);
        return true;
    }
    if (!xhci_control_xfer(dev, 0x01, 11, alt, iface, 0, NULL))
    {
        kprintf("xhci: audio SET_INTERFACE(%u,%u) failed slot %u\n",
                iface, alt, dev->slot_id);
        return true;
    }

    // Ask UAC1 devices to run at 48 kHz. QEMU's usb-audio does not implement
    // the class-specific endpoint request and is already 48 kHz, so skip it
    // there. Try the endpoint first, then the interface form.
    if (!pcie_is_qemu())
    {
        u8 *freq = xhci.desc_buf;
        freq[0] = (u8)(rate & 0xFF);
        freq[1] = (u8)((rate >> 8) & 0xFF);
        freq[2] = (u8)((rate >> 16) & 0xFF);
        if (!xhci_control_xfer(dev, 0x22, 0x01, 0x0100, ep_addr, 3, freq))
        {
            if (!xhci_control_xfer(dev, 0x22, 0x01, 0x0100, iface, 3, freq))
                kprintf("xhci: audio slot %u did not accept 48 kHz SET_CUR\n",
                        dev->slot_id);
        }
    }

    // Configure the isochronous OUT endpoint. DCI = endpoint_number * 2.
    u8 dci = (u8)((ep_addr & 0x0FU) * 2U);
    u8 *in_ctx = xhci.in_ctx_buf;
    zero_page(in_ctx);
    u32 *icc = (u32 *)in_ctx;
    icc[1] = (1U << 0) | (1U << dci);

    u32 *sc = (u32 *)(in_ctx + xhci.ctx_size);
    sc[0] = ((u32)dci << 27) | ((u32)dev->speed << 20);
    sc[1] = ((u32)dev->port_id << 16);

    u8 interval = xhci_convert_interval(ep_interval, dev->speed);
    u32 *iep = (u32 *)(in_ctx + ((u32)dci + 1U) * xhci.ctx_size);
    iep[0] = ((u32)interval << 16);
    iep[1] = ((u32)mps << 16) | (1U << 3); // Isoch OUT (type 1), CErr=0
    u64 ring_pa = V2P((u64)dev->intr_ring) | 1ULL;
    iep[2] = (u32)ring_pa;
    iep[3] = (u32)(ring_pa >> 32);
    iep[4] = (u32)packet_bytes | ((u32)mps << 16); // Avg TRB length + Max ESIT payload

    if (!xhci_send_cmd(V2P((u64)in_ctx), 0,
                       TRB_TYPE(TRB_TYPE_CONFIG_EP) | ((u32)dev->slot_id << 24),
                       NULL, &cc))
    {
        kprintf("xhci: audio Configure Endpoint failed slot %u (cc=%u)\n",
                dev->slot_id, cc);
        return true;
    }

    dev->is_audio = true;
    dev->active = true;
    dev->audio_iface = iface;
    dev->audio_alt = alt;
    dev->audio_ep_num = dci;
    dev->audio_mps = mps;
    dev->audio_interval = ep_interval;
    dev->audio_rate = rate;
    dev->audio_packet_size = packet_bytes;
    dev->audio_done_idx = 0;
    dev->audio_started = false;

    usb_audio_set_device(true, rate, packet_bytes);

    kprintf("xhci: enumerated USB Audio on port %u (slot %u, dci %u, %u Hz, %u B/pkt)\n",
            dev->port_id, dev->slot_id, dci, rate, packet_bytes);
    return true;
}

// ---------------------------------------------------------------------------
// Device enumeration
//
// On a real Raspberry Pi 4 all USB 2.0 traffic goes through an on-board VIA
// Labs 4-port USB 2.0 hub that sits on root port 1 (lsusb -t: 1-1, with the
// keyboard/mouse at 1-1.x). A keyboard or mouse is therefore never a direct
// child of a root port, so the driver must be able to enumerate a hub and then
// address the devices behind it. QEMU has no such hub, which is why direct
// root-port enumeration alone worked there.
// ---------------------------------------------------------------------------

#define USB_DESC_DEVICE 1
#define USB_DESC_CONFIG 2
#define USB_DESC_HUB    0x29

// Hub class requests / port feature selectors
#define HUB_SET_FEATURE        3
#define HUB_CLEAR_FEATURE      1
#define HUB_FEAT_PORT_POWER    8
#define HUB_FEAT_PORT_RESET    4
#define HUB_FEAT_C_PORT_CONN   16
#define HUB_FEAT_C_PORT_RESET  20

#define TRB_TYPE_EVALUATE_CONTEXT 13U

static void xhci_setup_hub(UsbHidDevice *hub, u8 slot_id, u8 port_idx,
                           u8 speed, u8 mtt, u8 tier, u32 route,
                           u8 tt_slot, u8 tt_port, u8 tt_mtt, u8 tt_ttt);
static void xhci_enumerate_device(u8 port_idx, u8 speed, u32 route,
                                  u8 tt_slot, u8 tt_port, u8 tt_mtt, u8 tt_ttt,
                                  u8 tier);

// Fill the Slot Context.
//
// RouteString tells the controller how to reach a device that is behind one or
// more hubs: four bits per tier, tier 0 in bits 3:0. It is required for every
// device behind a hub, including full-speed devices on a full-speed hub.
//
// The transaction-translator fields (TTHubSlotID/TTPortNumber/MTT) are only
// valid for a full/low-speed device behind a high-speed hub, where the
// controller has to issue split transactions. The TTT (TT think time) field is
// only valid in the *hub's* slot context, so it is deliberately left zero here
// and programmed by xhci_setup_hub() with Evaluate Context. For everything
// else all TT fields stay zero.
static void xhci_fill_slot_ctx(u32 *sc, u8 port_idx, u8 speed, u8 entries,
                               u32 route, u8 tt_slot, u8 tt_port, u8 tt_mtt,
                               u8 tt_ttt)
{
    (void)tt_ttt;
    sc[0] = (route & 0xFFFFFU) | ((u32)entries << 27) | ((u32)speed << 20);
    if (tt_slot && tt_mtt)
        sc[0] |= (1U << 25); // MTT
    sc[1] = ((u32)(port_idx + 1) << 16);
    if (tt_slot)
        sc[2] = (u32)tt_slot | ((u32)tt_port << 8);
}

// Update EP0's max packet size with Evaluate Context. Full-speed devices may
// advertise 8/16/32/64 bytes in bMaxPacketSize0, which differs from the
// initial guess used for Address Device.
static bool xhci_set_ep0_mps(UsbHidDevice *dev, u16 mps)
{
    u8 *in_ctx = xhci.in_ctx_buf;
    u8 *out_ctx = (u8 *)xhci.dev_ctx[dev->slot_id];
    if (!in_ctx || !out_ctx)
        return false;

    // The controller owns the output context: drop any stale CPU line first.
    dma_invalidate(out_ctx, PGSIZE);
    zero_page(in_ctx);

    usize copy = (usize)xhci.ctx_size * 31U;
    if (copy > PGSIZE - xhci.ctx_size)
        copy = PGSIZE - xhci.ctx_size;
    for (usize i = 0; i < copy; i++)
        in_ctx[xhci.ctx_size + i] = out_ctx[i];

    u32 *icc = (u32 *)in_ctx;
    icc[0] = 0;         // no contexts dropped
    icc[1] = (1U << 1); // add EP0 context

    u32 *ep0 = (u32 *)(in_ctx + 2 * xhci.ctx_size);
    ep0[1] = (ep0[1] & ~(0xFFFFU << 16)) | ((u32)mps << 16);

    u8 cc = 0;
    return xhci_send_cmd(V2P((u64)in_ctx), 0,
                         TRB_TYPE(TRB_TYPE_EVALUATE_CONTEXT) | ((u32)dev->slot_id << 24),
                         NULL, &cc);
}

static void xhci_setup_hub(UsbHidDevice *hub, u8 slot_id, u8 port_idx,
                           u8 speed, u8 mtt, u8 tier, u32 route,
                           u8 tt_slot, u8 tt_port, u8 tt_mtt, u8 tt_ttt)
{
    u8 *buf = xhci.desc_buf;

    // Standard hub descriptor: 9 bytes are enough to read bNbrPorts (offset 2)
    // and bPwrOn2PwrGood (offset 5).
    if (!xhci_control_xfer(hub, 0xA0, 6, (USB_DESC_HUB << 8) | 0, 0, 9, buf))
    {
        kprintf("xhci: hub slot %u GET_DESCRIPTOR(Hub) failed\n", slot_id);
        return;
    }

    u8 nports = buf[2];
    u16 chars = (u16)buf[3] | ((u16)buf[4] << 8);
    // wHubCharacteristics bits 6:5 are the TT think time.
    u8 ttt = (u8)((chars >> 5) & 0x3U);
    if (nports == 0 || nports > 15)
    {
        kprintf("xhci: hub slot %u invalid port count %u\n", slot_id, nports);
        return;
    }

    // Mark this slot as a hub (Hub=1, NumberOfPorts) so its downstream ports
    // can act as transaction translators for split transactions.
    u8 *in_ctx = xhci.in_ctx_buf;
    u8 *out_ctx = (u8 *)xhci.dev_ctx[slot_id];
    if (!in_ctx || !out_ctx)
        return;

    dma_invalidate(out_ctx, PGSIZE);
    zero_page(in_ctx);
    usize copy = (usize)xhci.ctx_size * 31U;
    if (copy > PGSIZE - xhci.ctx_size)
        copy = PGSIZE - xhci.ctx_size;
    for (usize i = 0; i < copy; i++)
        in_ctx[xhci.ctx_size + i] = out_ctx[i];

    u32 *icc = (u32 *)in_ctx;
    // Circle re-evaluates the slot context with both Drop (D0) and Add (A0)
    // set. An Add-only Evaluate Context may leave Hub/TTT unset on the VL805.
    icc[0] = 1; // drop slot context
    icc[1] = 1; // add (update) slot context

    u32 *sc = (u32 *)(in_ctx + xhci.ctx_size);
    sc[0] |= (1U << 26); // Hub
    if (speed == 3)
    {
        sc[0] = (sc[0] & ~(1U << 25)) | ((mtt ? 1U : 0U) << 25);
        sc[2] = (sc[2] & ~(3U << 16)) | ((u32)ttt << 16);
    }
    sc[1] = (sc[1] & 0x00FFFFFFU) | ((u32)nports << 24); // NumberOfPorts

    u8 cc = 0;
    if (!xhci_send_cmd(V2P((u64)in_ctx), 0,
                       TRB_TYPE(TRB_TYPE_EVALUATE_CONTEXT) | ((u32)slot_id << 24),
                       NULL, &cc))
    {
        kprintf("xhci: hub slot %u Evaluate Context failed (cc=%u)\n", slot_id, cc);
        return;
    }

    xhci.hubs[slot_id - 1].active = true;
    xhci.hubs[slot_id - 1].slot_id = slot_id;
    xhci.hubs[slot_id - 1].port_id = port_idx + 1;
    xhci.hubs[slot_id - 1].nports = nports;
    xhci.hubs[slot_id - 1].mtt = mtt;
    xhci.hubs[slot_id - 1].ttt = ttt;

    // Confirm the controller really latched the Hub/TT slot context.
    dma_invalidate(out_ctx, PGSIZE);
    u32 *osc = (u32 *)out_ctx;
    kprintf("xhci: enumerated USB2 Hub on port %u (slot %u, %u ports, speed=%u, "
            "mtt=%u, ttt=%u, ctx hub=%u ports=%u ttt=%u)\n",
            port_idx + 1, slot_id, nports, speed, mtt, ttt,
            (osc[0] >> 26) & 1U, (osc[1] >> 24) & 0xFFU, (osc[2] >> 16) & 3U);

    // Power all downstream ports, then let them settle.
    for (u8 p = 1; p <= nports; p++)
        xhci_control_xfer(hub, 0x23, HUB_SET_FEATURE, HUB_FEAT_PORT_POWER, p, 0, NULL);
    delay_ms(510);

    for (u8 p = 1; p <= nports; p++)
    {
        u8 st[4];
        if (!xhci_control_xfer(hub, 0xA3, 0, 0, p, 4, st))
            continue;
        u16 ps = (u16)st[0] | ((u16)st[1] << 8);
        u16 pc = (u16)st[2] | ((u16)st[3] << 8);

        if (!(ps & 0x0001U)) // no connection
        {
            if (pc & 0x0001U)
                xhci_control_xfer(hub, 0x23, HUB_CLEAR_FEATURE,
                                  HUB_FEAT_C_PORT_CONN, p, 0, NULL);
            continue;
        }

        // Reset the downstream port and wait for PORT_ENABLE.
        xhci_control_xfer(hub, 0x23, HUB_SET_FEATURE, HUB_FEAT_PORT_RESET, p, 0, NULL);
        bool enabled = false;
        for (int w = 0; w < 500; w++)
        {
            delay_ms(1);
            if (!xhci_control_xfer(hub, 0xA3, 0, 0, p, 4, st))
                continue;
            ps = (u16)st[0] | ((u16)st[1] << 8);
            if (ps & 0x0002U) // PORT_ENABLE
            {
                enabled = true;
                break;
            }
        }
        if (!enabled)
        {
            kprintf("xhci: hub slot %u port %u did not enable (status=0x%x)\n",
                    slot_id, p, ps);
            xhci_control_xfer(hub, 0x23, HUB_CLEAR_FEATURE,
                              HUB_FEAT_C_PORT_RESET, p, 0, NULL);
            continue;
        }

        delay_ms(100); // settle after reset (Circle uses 100 ms)

        // The port speed is only valid once the port is enabled.
        xhci_control_xfer(hub, 0xA3, 0, 0, p, 4, st);
        ps = (u16)st[0] | ((u16)st[1] << 8);
        u8 cspeed;
        if (ps & (1U << 9))
            cspeed = 2; // low speed
        else if (ps & (1U << 10))
            cspeed = 3; // high speed
        else
            cspeed = 1; // full speed

        if (pc & 0x0001U)
            xhci_control_xfer(hub, 0x23, HUB_CLEAR_FEATURE,
                              HUB_FEAT_C_PORT_CONN, p, 0, NULL);
        xhci_control_xfer(hub, 0x23, HUB_CLEAR_FEATURE,
                          HUB_FEAT_C_PORT_RESET, p, 0, NULL);

        kprintf("xhci: hub slot %u port %u connected (status=0x%x speed=%u)\n",
                slot_id, p, ps, cspeed);

        if (tier >= 5)
        {
            kprintf("xhci: hub nesting too deep, skipping\n");
            continue;
        }

        // Route string nibble for this tier. Devices behind a high-speed hub
        // use that hub as their transaction translator; a full-speed hub can
        // only repeat traffic, so it inherits the translator (if any) from
        // further up the tree.
        u32 child_route = route | ((u32)p << (4 * tier));
        u8 child_tt_slot = tt_slot;
        u8 child_tt_port = tt_port;
        u8 child_tt_mtt = tt_mtt;
        u8 child_tt_ttt = tt_ttt;
        if (speed == 3 && cspeed < 3)
        {
            child_tt_slot = slot_id;
            child_tt_port = p;
            child_tt_mtt = mtt;
            child_tt_ttt = ttt;
        }
        else if (cspeed == 3)
        {
            // A high-speed device never goes through a translator.
            child_tt_slot = 0;
            child_tt_port = 0;
            child_tt_mtt = 0;
            child_tt_ttt = 0;
        }

        xhci_enumerate_device(port_idx, cspeed, child_route,
                              child_tt_slot, child_tt_port, child_tt_mtt,
                              child_tt_ttt, tier + 1);
    }
}

static void xhci_enumerate_device(u8 port_idx, u8 speed, u32 route,
                                  u8 tt_slot, u8 tt_port, u8 tt_mtt, u8 tt_ttt,
                                  u8 tier)
{
    u8 slot_id = 0, cc = 0;
    bool slot_ok = false;
    for (int attempt = 0; attempt < 3 && !slot_ok; attempt++)
    {
        slot_id = 0;
        slot_ok = xhci_send_cmd(0, 0, TRB_TYPE(TRB_TYPE_ENABLE_SLOT), &slot_id, &cc);
        if (!slot_ok)
        {
            kprintf("xhci: Enable Slot failed on port %u (attempt %d, cc=%u, USBSTS=0x%x)\n",
                    port_idx + 1, attempt + 1, cc,
                    device_get_u32(xhci.op_base + XHCI_OP_USBSTS));
            kprintf("xhci: evt ring: ctl=%x %x %x %x (ccs=%u deq=%u)\n",
                    xhci.evt_ring[0].control, xhci.evt_ring[1].control,
                    xhci.evt_ring[2].control, xhci.evt_ring[3].control,
                    xhci.evt_ccs, xhci.evt_deq);
            delay_ms(10);
        }
    }
    if (!slot_ok || slot_id == 0 || slot_id > XHCI_MAX_SLOTS)
    {
        return;
    }

    if (!xhci.dev_ctx[slot_id])
    {
        xhci.dev_ctx[slot_id] = xhci_dma_alloc(1);
        if (!xhci.dev_ctx[slot_id])
            return;
    }
    else
        zero_page(xhci.dev_ctx[slot_id]);

    UsbHidDevice *dev = &xhci.hid_devs[slot_id - 1];
    XhciTrb *ep0_ring = dev->ep0_ring ? dev->ep0_ring : (XhciTrb *)xhci_dma_alloc(1);
    XhciTrb *intr_ring = dev->intr_ring ? dev->intr_ring : (XhciTrb *)xhci_dma_alloc(1);
    u8 *intr_buf = dev->intr_buf ? dev->intr_buf : (u8 *)xhci_dma_alloc(1);
    if (!ep0_ring || !intr_ring || !intr_buf || !xhci.in_ctx_buf || !xhci.desc_buf)
        return;

    zero_page(ep0_ring);
    zero_page(intr_ring);
    zero_page(intr_buf);
    zero_page(xhci.in_ctx_buf);
    zero_page(xhci.desc_buf);

    dev->active = false;
    dev->is_audio = false;
    dev->slot_id = slot_id;
    dev->port_id = port_idx + 1;
    dev->speed = speed;
    dev->protocol = 0;
    dev->caps_lock = false;
    dev->iface_num = 0;
    dev->audio_iface = 0;
    dev->audio_alt = 0;
    dev->audio_ep_num = 0;
    dev->audio_mps = 0;
    dev->audio_interval = 0;
    dev->audio_rate = 0;
    dev->audio_packet_size = 0;
    dev->audio_done_idx = 0;
    dev->audio_started = false;
    dev->intr_ep_num = 0;
    dev->intr_mps = 0;
    dev->intr_interval = 0;
    dev->ep0_ring = ep0_ring;
    dev->ep0_enq = 0;
    dev->ep0_ccs = 1;
    dev->intr_ring = intr_ring;
    dev->intr_enq = 0;
    dev->intr_ccs = 1;
    dev->intr_buf = intr_buf;

    u8 *out_ctx = (u8 *)xhci.dev_ctx[slot_id];
    u8 *in_ctx = xhci.in_ctx_buf;
    u8 *desc = xhci.desc_buf;

    xhci.dcbaa[slot_id] = V2P((u64)out_ctx);
    dma_clean(&xhci.dcbaa[slot_id], sizeof(u64));
    arch_dsb_sy();

    u32 *icc = (u32 *)in_ctx;
    icc[1] = (1U << 0) | (1U << 1); // add slot + EP0 context

    u32 *sc = (u32 *)(in_ctx + xhci.ctx_size);
    xhci_fill_slot_ctx(sc, port_idx, speed, 1, route, tt_slot, tt_port,
                       tt_mtt, tt_ttt);

    u16 mps = default_ep0_mps(speed);
    u32 *ep0 = (u32 *)(in_ctx + 2 * xhci.ctx_size);
    ep0[1] = ((u32)mps << 16) | (4U << 3) | (3U << 1);
    u64 ep0_pa = V2P((u64)ep0_ring) | 1ULL;
    ep0[2] = (u32)ep0_pa;
    ep0[3] = (u32)(ep0_pa >> 32);
    ep0[4] = 8;

    bool addr_ok = false;
    for (int attempt = 0; attempt < 3 && !addr_ok; attempt++)
    {
        addr_ok = xhci_send_cmd(V2P((u64)in_ctx), 0,
                                TRB_TYPE(TRB_TYPE_ADDRESS_DEV) | ((u32)slot_id << 24),
                                NULL, &cc);
        if (!addr_ok)
        {
            kprintf("xhci: Address Device failed slot %u port %u (attempt %d, cc=%u, "
                    "sc=0x%x 0x%x 0x%x speed=%u route=0x%x tt=%u/%u)\n",
                    slot_id, port_idx + 1, attempt + 1, cc,
                    sc[0], sc[1], sc[2], speed, route, tt_slot, tt_port);
            delay_ms(50);
        }
    }
    if (!addr_ok)
        return;

    // First read 8 bytes of the device descriptor to learn bMaxPacketSize0.
    if (!xhci_control_xfer(dev, 0x80, 6, (USB_DESC_DEVICE << 8) | 0, 0, 8, desc))
    {
        kprintf("xhci: GET_DESCRIPTOR(Device,8) failed slot %u\n", slot_id);
        return;
    }
    u8 real_mps = desc[7];
    if ((real_mps == 8 || real_mps == 16 || real_mps == 32 || real_mps == 64) &&
        real_mps != mps)
    {
        if (xhci_set_ep0_mps(dev, real_mps))
            mps = real_mps;
        else
            kprintf("xhci: slot %u Evaluate Context (EP0 mps=%u) failed\n",
                    slot_id, real_mps);
    }

    if (!xhci_control_xfer(dev, 0x80, 6, (USB_DESC_DEVICE << 8) | 0, 0, 18, desc))
    {
        kprintf("xhci: GET_DESCRIPTOR(Device) failed slot %u\n", slot_id);
        return;
    }
    u8 dev_class = desc[4];
    u16 id_vid = (u16)desc[8] | ((u16)desc[9] << 8);
    u16 id_pid = (u16)desc[10] | ((u16)desc[11] << 8);

    if (!xhci_control_xfer(dev, 0x80, 6, (USB_DESC_CONFIG << 8) | 0, 0, 9, desc))
    {
        kprintf("xhci: GET_DESCRIPTOR(Config,9) failed slot %u\n", slot_id);
        return;
    }
    u16 total_len = (u16)desc[2] | ((u16)desc[3] << 8);
    u8 config_val = desc[5];
    if (total_len < 9 || total_len > 512)
    {
        kprintf("xhci: slot %u invalid config length %u\n", slot_id, total_len);
        return;
    }
    if (!xhci_control_xfer(dev, 0x80, 6, (USB_DESC_CONFIG << 8) | 0, 0, total_len, desc))
    {
        kprintf("xhci: GET_DESCRIPTOR(Config) failed slot %u\n", slot_id);
        return;
    }

    kprintf("xhci: slot %u VID=0x%x PID=0x%x class=%u mps=%u%s\n",
            slot_id, id_vid, id_pid, dev_class, mps,
            route ? " behind-hub" : "");

    bool is_hub = (dev_class == 0x09);
    bool found_hid = false;
    u8 cur_iface = 0, cur_proto = 0;
    u8 hub_mtt2 = 0;

    for (u16 off = 0; off + 2 <= total_len;)
    {
        u8 dlen = desc[off];
        u8 dtype = desc[off + 1];
        if (dlen < 2 || off + dlen > total_len)
            break;

        if (dtype == 4 && dlen >= 9) // Interface descriptor
        {
            u8 cls = desc[off + 5];
            u8 sub = desc[off + 6];
            u8 proto = desc[off + 7];
            if (cls == 0x09)
            {
                is_hub = true;
                hub_mtt2 = (proto == 2) ? 1 : 0;
            }
            if (cls == 0x03 && sub == 0x01 && (proto == 1 || proto == 2))
            {
                cur_iface = desc[off + 2];
                cur_proto = proto;
                found_hid = true;
            }
            else if (found_hid)
            {
                break;
            }
        }
        else if (dtype == 5 && dlen >= 7 && found_hid) // Endpoint descriptor
        {
            u8 ep_addr = desc[off + 2];
            u8 ep_attr = desc[off + 3];
            if ((ep_addr & 0x80U) && ((ep_attr & 0x03U) == 3)) // Interrupt IN
            {
                u8 ep_num = ep_addr & 0x0FU;
                dev->iface_num = cur_iface;
                dev->protocol = cur_proto;
                dev->intr_ep_num = ep_num * 2 + 1;
                dev->intr_mps = (u16)desc[off + 4] | ((u16)desc[off + 5] << 8);
                dev->intr_interval = desc[off + 6];
                break;
            }
        }
        off += dlen;
    }

    if (is_hub)
    {
        if (!xhci_control_xfer(dev, 0x00, 9, config_val, 0, 0, NULL))
        {
            kprintf("xhci: hub slot %u SET_CONFIGURATION failed\n", slot_id);
            return;
        }
        xhci_setup_hub(dev, slot_id, port_idx, speed, hub_mtt2 ? 1 : 0, tier,
                       route, tt_slot, tt_port, tt_mtt, tt_ttt);
        return;
    }

    if (xhci_setup_audio(dev, desc, total_len, config_val))
        return;

    if (!found_hid || dev->intr_ep_num == 0)
    {
        kprintf("xhci: slot %u is not a supported HID device (class=0x%x)\n",
                slot_id, dev_class);
        return;
    }

    // SET_CONFIGURATION, SET_PROTOCOL(boot) and SET_IDLE(0)
    if (!xhci_control_xfer(dev, 0x00, 9, config_val, 0, 0, NULL))
    {
        kprintf("xhci: SET_CONFIGURATION failed slot %u\n", slot_id);
        return;
    }
    if (!xhci_control_xfer(dev, 0x21, 11, 0, dev->iface_num, 0, NULL))
        kprintf("xhci: SET_PROTOCOL(boot) failed slot %u\n", slot_id);
    if (!xhci_control_xfer(dev, 0x21, 10, 0, dev->iface_num, 0, NULL))
        kprintf("xhci: SET_IDLE failed slot %u\n", slot_id);

    // Configure the Interrupt IN endpoint. The Slot Context carries the TT
    // fields again for split transactions.
    zero_page(in_ctx);
    icc = (u32 *)in_ctx;
    icc[1] = (1U << 0) | (1U << dev->intr_ep_num);

    sc = (u32 *)(in_ctx + xhci.ctx_size);
    xhci_fill_slot_ctx(sc, port_idx, dev->speed, dev->intr_ep_num,
                       route, tt_slot, tt_port, tt_mtt, tt_ttt);

    u8 interval = xhci_convert_interval(dev->intr_interval, speed);
    u32 *iep = (u32 *)(in_ctx + (u32)(dev->intr_ep_num + 1) * xhci.ctx_size);
    iep[0] = ((u32)interval << 16);
    iep[1] = ((u32)dev->intr_mps << 16) | (7U << 3) | (3U << 1); // Interrupt IN
    u64 iring_pa = V2P((u64)dev->intr_ring) | 1ULL;
    iep[2] = (u32)iring_pa;
    iep[3] = (u32)(iring_pa >> 32);
    iep[4] = 16 | ((u32)dev->intr_mps << 16);

    if (!xhci_send_cmd(V2P((u64)in_ctx), 0,
                       TRB_TYPE(TRB_TYPE_CONFIG_EP) | ((u32)slot_id << 24),
                       NULL, &cc))
    {
        kprintf("xhci: Configure Endpoint failed slot %u (cc=%u)\n", slot_id, cc);
        return;
    }

    dev->active = true;
    kprintf("xhci: enumerated USB HID %s on port %u (slot %u, dci %u, mps=%u)%s\n",
            dev->protocol == 1 ? "Keyboard" : "Mouse",
            dev->port_id, slot_id, dev->intr_ep_num, dev->intr_mps,
            route ? (tt_slot ? " behind-hub via TT" : " behind-hub") : "");

    u32 xfer_len = dev->intr_mps ? dev->intr_mps : 8;
    // The device owns the buffer: drop the zero lines the allocator cached.
    dma_clean_invalidate(dev->intr_buf, xfer_len);
    ring_enqueue(dev->intr_ring, &dev->intr_enq, &dev->intr_ccs,
                 V2P((u64)dev->intr_buf), xfer_len,
                 TRB_TYPE(TRB_TYPE_NORMAL) | TRB_ISP | TRB_IOC);
    ring_doorbell(dev->slot_id, dev->intr_ep_num);
}


static void xhci_dump_state(const char *when)
{
    u64 ir0 = xhci.rt_base + 0x20UL;
    kprintf("xhci: %s USBCMD=0x%x USBSTS=0x%x CONFIG=0x%x", when,
            device_get_u32(xhci.op_base + XHCI_OP_USBCMD),
            device_get_u32(xhci.op_base + XHCI_OP_USBSTS),
            device_get_u32(xhci.op_base + XHCI_OP_CONFIG));
    xhci_dump64(" CRCR", xhci.op_base + XHCI_OP_CRCR);
    xhci_dump64(" DCBAAP", xhci.op_base + XHCI_OP_DCBAAP);
    xhci_dump64(" ERSTBA", ir0 + 0x10UL);
    xhci_dump64(" ERDP", ir0 + 0x18UL);
    kprintf("\n");
}

// Diagnostic: a port reset must make the controller write a Port Status
// Change Event. Point the event ring at a buffer inside the kernel image (low
// physical address) and check whether the event lands there. If it does, but
// never in the heap-allocated ring, the PCIe inbound window does not cover the
// heap.
static u8 low_evt_probe_buf[3 * PGSIZE]
    __attribute__((section(".dma_low"), aligned(PGSIZE)));
static int dbg_noop = -1;
static int dbg_port_probe = -1;
static int dbg_cmd_probe = -1;

static void xhci_low_event_probe(void)
{
    XhciTrb *cmd = (XhciTrb *)low_evt_probe_buf;
    XhciTrb *evt = (XhciTrb *)(low_evt_probe_buf + PGSIZE);
    XhciErstEntry *erst = (XhciErstEntry *)(low_evt_probe_buf + 2 * PGSIZE);

    zero_page(cmd);
    zero_page(evt);
    zero_page(erst);
    dma_clean_invalidate(low_evt_probe_buf, sizeof(low_evt_probe_buf));

    erst[0].ring_seg_base = V2P((u64)evt);
    erst[0].ring_seg_size = XHCI_RING_TRBS;
    erst[0].rsvd = 0;
    dma_clean(erst, sizeof(XhciErstEntry));

    u64 ir0 = xhci.rt_base + 0x20UL;
    device_put_u32(ir0 + 0x08UL, 1);
    xhci_write64(ir0 + 0x10UL, V2P((u64)erst));
    xhci_write64(ir0 + 0x18UL, V2P((u64)evt));
    device_put_u32(ir0 + 0x00UL, (1U << 1) | 1U);

    // Clear all sticky port-change state first. PCD is already set from boot,
    // and the controller reports a port change only on a 0->1 transition.
    u32 st = device_get_u32(xhci.op_base + XHCI_OP_USBSTS);
    device_put_u32(xhci.op_base + XHCI_OP_USBSTS, st | (1U << 4) | (1U << 3));
    for (u8 p = 0; p < xhci.max_ports; p++)
    {
        u32 sc = device_get_u32(xhci.op_base + XHCI_OP_PORTSC(p));
        device_put_u32(xhci.op_base + XHCI_OP_PORTSC(p),
                       (sc & PORTSC_PRESERVE_MASK) | PORTSC_W1C_MASK);
    }
    delay_ms(5);

    // Force a port status change on root port 0 (USB2 on the Pi 4).
    u32 sc = device_get_u32(xhci.op_base + XHCI_OP_PORTSC(0));
    device_put_u32(xhci.op_base + XHCI_OP_PORTSC(0), (sc | PORTSC_PR) & ~PORTSC_PED);
    for (int w = 0; w < 200; w++)
    {
        sc = device_get_u32(xhci.op_base + XHCI_OP_PORTSC(0));
        if (!(sc & PORTSC_PR))
            break;
        delay_ms(1);
    }

    bool port_evt = false;
    for (int t = 0; t < 200; t++)
    {
        arch_dsb_sy();
        dma_invalidate(evt, sizeof(XhciTrb));
        if (evt->control & TRB_CYCLE)
        {
            port_evt = true;
            break;
        }
        delay_ms(1);
    }
    kprintf("xhci: low-address port-change probe (evt=0x%llx) %s (ctl=0x%x)\n",
            (unsigned long long)V2P((u64)evt), port_evt ? "ok" : "FAILED",
            evt->control);
    dbg_port_probe = port_evt ? 1 : 0;

    // Same test for the command ring: program CRCR to a low ring and run a
    // No-Op, then look for a command completion event in the low event ring.
    zero_page(evt);
    dma_clean_invalidate(evt, PGSIZE);
    cmd[0].param = 0;
    cmd[0].status = 0;
    arch_dsb_sy();
    cmd[0].control = TRB_TYPE(TRB_TYPE_NO_OP_CMD) | TRB_CYCLE;
    dma_clean(&cmd[0], sizeof(XhciTrb));

    xhci_set_cmd_ring(V2P((u64)cmd));
    ring_doorbell(0, 0);

    bool cmd_evt = false;
    for (int t = 0; t < 200; t++)
    {
        arch_dsb_sy();
        dma_invalidate(evt, sizeof(XhciTrb));
        if (evt->control & TRB_CYCLE)
        {
            cmd_evt = true;
            break;
        }
        delay_ms(1);
    }
    kprintf("xhci: low-address command probe (cmd=0x%llx) %s (ctl=0x%x)\n",
            (unsigned long long)V2P((u64)cmd), cmd_evt ? "ok" : "FAILED",
            evt->control);
    dbg_cmd_probe = cmd_evt ? 1 : 0;

    // Restore the heap rings.
    device_put_u32(ir0 + 0x08UL, 1);
    xhci_write64(ir0 + 0x10UL, V2P((u64)xhci.erst));
    xhci_write64(ir0 + 0x18UL, V2P((u64)xhci.evt_ring));
    device_put_u32(ir0 + 0x00UL, (1U << 1) | 1U);
    xhci_set_cmd_ring(V2P((u64)xhci.cmd_ring));
}

bool xhci_init(void)
{
    // All rings, contexts and buffers live in .dma_low. The VL805 is not
    // coherent with the Cortex-A72 caches, so map that region Normal
    // Non-cacheable before the controller ever touches it.
    kvm_remap_nocache(V2P((u64)xhci_dma_pool), sizeof(xhci_dma_pool));
    kvm_remap_nocache(V2P((u64)low_evt_probe_buf), sizeof(low_evt_probe_buf));

    xhci.cap_base = VL805_MMIO_KVA;
    u32 cap0 = device_get_u32(xhci.cap_base + XHCI_CAP_CAPLENGTH);
    if (cap0 == 0xFFFFFFFFU || cap0 == 0)
        return false;

    u8 cap_len = (u8)(cap0 & 0xFFU);
    u32 hcsparams1 = device_get_u32(xhci.cap_base + XHCI_CAP_HCSPARAMS1);
    u32 hcsparams2 = device_get_u32(xhci.cap_base + XHCI_CAP_HCSPARAMS2);
    u32 hccparams1 = device_get_u32(xhci.cap_base + XHCI_CAP_HCCPARAMS1);
    u32 dboff = device_get_u32(xhci.cap_base + XHCI_CAP_DBOFF) & ~0x3U;
    u32 rtsoff = device_get_u32(xhci.cap_base + XHCI_CAP_RTSOFF) & ~0x1FU;

    xhci.op_base = xhci.cap_base + cap_len;
    xhci.db_base = xhci.cap_base + dboff;
    xhci.rt_base = xhci.cap_base + rtsoff;
    xhci.max_slots = hcsparams1 & 0xFFU;
    if (xhci.max_slots > XHCI_MAX_SLOTS)
        xhci.max_slots = XHCI_MAX_SLOTS;
    xhci.max_ports = (hcsparams1 >> 24) & 0xFFU;
    xhci.ctx_size = (hccparams1 & (1U << 2)) ? 64U : 32U;

    kprintf("xhci: max_slots=%u max_ports=%u ctx_size=%u dboff=0x%x rtsoff=0x%x\n",
            xhci.max_slots, xhci.max_ports, xhci.ctx_size, dboff, rtsoff);
    xhci_dump_state("power-on:");

    xhci_handoff_bios(hccparams1);
    xhci_detect_protocols(hccparams1);

    // Wait until the controller is ready before touching any register. After
    // the VideoCore mailbox reset the VL805 firmware boots and holds
    // USBSTS.CNR (Controller Not Ready) set; USBCMD/CRCR/DCBAAP writes are
    // ignored while CNR is set. Skipping this wait was why the command ring
    // ended up running at address 0 (CRCR = 0x8, CRR set, pointer 0).
    bool hc_ready = false;
    for (int i = 0; i < 2000; i++)
    {
        if (!(device_get_u32(xhci.op_base + XHCI_OP_USBSTS) & USBSTS_CNR))
        {
            hc_ready = true;
            break;
        }
        delay_ms(1);
    }

    // Host Controller Reset (USBCMD.HCRST = 1), preserving the other USBCMD
    // bits as Circle's CXHCIDevice::HWReset() does. Then wait for the reset to
    // complete (HCRST clears) and the controller to become ready (CNR == 0).
    u32 cmd = device_get_u32(xhci.op_base + XHCI_OP_USBCMD);
    device_put_u32(xhci.op_base + XHCI_OP_USBCMD, cmd | USBCMD_HCRST);
    arch_dsb_sy();

    bool reset_done = false;
    for (int i = 0; i < 2000; i++)
    {
        u32 c = device_get_u32(xhci.op_base + XHCI_OP_USBCMD);
        u32 s = device_get_u32(xhci.op_base + XHCI_OP_USBSTS);
        if ((c & USBCMD_HCRST) == 0 && (s & USBSTS_CNR) == 0)
        {
            reset_done = true;
            break;
        }
        delay_ms(1);
    }

    kprintf("xhci: ready=%d reset_done=%d USBCMD=0x%x USBSTS=0x%x\n",
            hc_ready ? 1 : 0, reset_done ? 1 : 0,
            device_get_u32(xhci.op_base + XHCI_OP_USBCMD),
            device_get_u32(xhci.op_base + XHCI_OP_USBSTS));

    xhci_dump_state("after-reset:");

    // Program MaxSlotsEn
    device_put_u32(xhci.op_base + XHCI_OP_CONFIG, xhci.max_slots);
    kprintf("xhci: post-reset USBCMD=0x%x USBSTS=0x%x hccparams1=0x%x hcsparams2=0x%x\n",
            device_get_u32(xhci.op_base + XHCI_OP_USBCMD),
            device_get_u32(xhci.op_base + XHCI_OP_USBSTS),
            hccparams1, hcsparams2);

    // Allocate DCBAA + Scratchpad Buffers (required by VL805!)
    xhci.dcbaa = (u64 *)xhci_dma_alloc(1);
    // Max Scratchpad Bufs is bits 31:27 on xHCI 1.0 controllers; xHCI 1.1
    // added a low field at bits 25:21. The VL805 is a 1.0 controller, so use
    // the high field only there (this is what Circle does).
    u32 max_sp = (hcsparams2 >> 27) & 0x1FU;
    if (((cap0 >> 16) & 0xFFFFU) >= 0x110U)
        max_sp |= ((hcsparams2 >> 21) & 0x1FU) << 5;
    if (max_sp > 0)
    {
        u32 sp_pages = (max_sp * sizeof(u64) + PGSIZE - 1) / PGSIZE;
        if (sp_pages == 0)
            sp_pages = 1;

        u64 *sp_arr = (u64 *)xhci_dma_alloc(sp_pages);
        if (sp_arr)
        {
            for (u32 i = 0; i < max_sp; i++)
            {
                void *sp_buf = xhci_dma_alloc(1);
                if (!sp_buf)
                    break;
                sp_arr[i] = V2P((u64)sp_buf);
            }
            xhci.dcbaa[0] = V2P((u64)sp_arr);
            dma_clean(sp_arr, max_sp * sizeof(u64));
        }
    }
    xhci_write64(xhci.op_base + XHCI_OP_DCBAAP, V2P((u64)xhci.dcbaa));
    dma_clean(xhci.dcbaa, PGSIZE);

    // Allocate shared scratch Input Context & Descriptor DMA pages
    xhci.in_ctx_buf = (u8 *)xhci_dma_alloc(1);
    xhci.desc_buf = (u8 *)xhci_dma_alloc(1);

    // Allocate Command Ring (64 TRBs). CRCR is programmed below, after the
    // event ring, matching Circle's initialization order (slot manager, then
    // event manager, then command manager).
    xhci.cmd_ring = (XhciTrb *)xhci_dma_alloc(1);
    xhci.cmd_enq = 0;
    xhci.cmd_ccs = 1;
    // Push the zeroed ring to memory: the controller must not read stale
    // garbage beyond the TRBs we program.
    dma_clean_invalidate(xhci.cmd_ring, PGSIZE);

    // Allocate Event Ring + ERST on Interrupter 0
    xhci.evt_ring = (XhciTrb *)xhci_dma_alloc(1);
    xhci.erst = (XhciErstEntry *)xhci_dma_alloc(1);
    xhci.evt_deq = 0;
    xhci.evt_ccs = 1;
    // The controller writes the event ring, so drop any dirty zero lines the
    // allocator left behind (a later write-back would overwrite the events).
    dma_clean_invalidate(xhci.evt_ring, PGSIZE);

    xhci.erst[0].ring_seg_base = V2P((u64)xhci.evt_ring);
    xhci.erst[0].ring_seg_size = XHCI_RING_TRBS;
    xhci.erst[0].rsvd = 0;
    dma_clean(&xhci.erst[0], sizeof(XhciErstEntry));

    u64 ir0 = xhci.rt_base + 0x20UL;
    device_put_u32(ir0 + 0x08UL, 1);                       // ERSTSZ = 1
    xhci_write64(ir0 + 0x10UL, V2P((u64)xhci.erst));     // ERSTBA
    xhci_write64(ir0 + 0x18UL, V2P((u64)xhci.evt_ring)); // ERDP
    device_put_u32(ir0 + 0x04UL, 0);                       // IMOD = 0
    device_put_u32(ir0 + 0x00UL, (1U << 1) | 1U);          // IMAN: IE=1, clear IP

    u64 cmd_ring_pa = V2P((u64)xhci.cmd_ring);
    xhci_set_cmd_ring(cmd_ring_pa);

    // Verify that the pointer stuck. If the command ring is still running at
    // the reset value (CRCR.CRR == 1, pointer 0) no command will ever execute.
    u64 crcr_rd = xhci_read64(xhci.op_base + XHCI_OP_CRCR);
    if ((crcr_rd & ~0x3FULL) != (cmd_ring_pa & ~0x3FULL))
    {
        // Stop the command ring first, wait for CRR to clear, then retry.
        device_put_u32(xhci.op_base + XHCI_OP_CRCR, (u32)(crcr_rd | 2U));
        for (int i = 0; i < 100; i++)
        {
            if (!(device_get_u32(xhci.op_base + XHCI_OP_CRCR) & 8U))
                break;
            delay_ms(1);
        }
        xhci_set_cmd_ring(cmd_ring_pa);
        crcr_rd = xhci_read64(xhci.op_base + XHCI_OP_CRCR);
    }
    kprintf("xhci: CRCR programmed hi=0x%x lo=0x%x (want 0x%llx)\n",
            (u32)(crcr_rd >> 32), (u32)crcr_rd,
            (unsigned long long)cmd_ring_pa);

    // All DMA blocks must be inside the PCIe inbound window. Print them once
    // so a real-hardware log can prove the addresses are sane.
    kprintf("xhci: dma dcbaa=0x%llx cmd=0x%llx evt=0x%llx erst=0x%llx scratchpad_bufs=%u\n",
            (unsigned long long)V2P((u64)xhci.dcbaa),
            (unsigned long long)V2P((u64)xhci.cmd_ring),
            (unsigned long long)V2P((u64)xhci.evt_ring),
            (unsigned long long)V2P((u64)xhci.erst), max_sp);
    xhci_dump_pte("cmd", xhci.cmd_ring);
    xhci_dump_pte("evt", xhci.evt_ring);

    // Start xHCI Controller, matching Circle: enable interrupts first, then
    // set RUN/STOP. Both are read-modify-write so other USBCMD bits survive.
    device_put_u32(xhci.op_base + XHCI_OP_USBCMD,
                   device_get_u32(xhci.op_base + XHCI_OP_USBCMD) | USBCMD_INTE);
    device_put_u32(xhci.op_base + XHCI_OP_USBCMD,
                   device_get_u32(xhci.op_base + XHCI_OP_USBCMD) | USBCMD_RS);
    delay_ms(50);

    // Report the controller state, then prove the command ring and event ring
    // actually work (DMA in both directions) with a No-Op command before any
    // port or slot work. If this fails, nothing below can succeed.
    u32 usbcmd_rd = device_get_u32(xhci.op_base + XHCI_OP_USBCMD);
    u32 usbsts_rd = device_get_u32(xhci.op_base + XHCI_OP_USBSTS);
    u32 iman_rd = device_get_u32(xhci.rt_base + 0x20UL);
    kprintf("xhci: started USBCMD=0x%x USBSTS=0x%x IMAN=0x%x\n",
            usbcmd_rd, usbsts_rd, iman_rd);
    if (!(usbcmd_rd & USBCMD_RS))
        kprintf("xhci: RUN/STOP bit did not stick (controller halted?)\n");
    if (usbsts_rd & USBSTS_HCE)
        kprintf("xhci: host controller error (USBSTS.HCE) is set\n");
    if (usbsts_rd & USBSTS_HCH)
        kprintf("xhci: host controller is halted (USBSTS.HCH)\n");

    u8 noop_cc = 0;
    bool noop_ok = xhci_send_cmd(0, 0, TRB_TYPE(TRB_TYPE_NO_OP_CMD), NULL, &noop_cc);
    kprintf("xhci: No-Op command %s (cc=%u, USBSTS=0x%x, evt[0].control=0x%x)\n",
            noop_ok ? "ok" : "FAILED", noop_cc,
            device_get_u32(xhci.op_base + XHCI_OP_USBSTS),
            xhci.evt_ring[0].control);
    dbg_noop = noop_ok ? 1 : 0;

    // Read back the ring registers, upper and lower dword separately. If the
    // controller ignored the writes, the command ring is not running and
    // nothing will ever complete.
    kprintf("xhci: readback");
    xhci_dump64(" CRCR", xhci.op_base + XHCI_OP_CRCR);
    xhci_dump64(" DCBAAP", xhci.op_base + XHCI_OP_DCBAAP);
    xhci_dump64(" ERSTBA", ir0 + 0x10UL);
    xhci_dump64(" ERDP", ir0 + 0x18UL);
    kprintf("\n");

    if (!noop_ok)
    {
        // Try alternative CRCR programming sequences to find one the
        // controller accepts.
        bool cmd_ok = false;
        for (u8 v = 1; v <= 4; v++)
        {
            if (xhci_cmd_probe(v))
            {
                cmd_ok = true;
                break;
            }
        }
        if (!cmd_ok)
            xhci_low_event_probe();
    }

    // Scan Root Hub Ports
    for (u8 p = 0; p < xhci.max_ports; p++)
    {
        u32 sc = device_get_u32(xhci.op_base + XHCI_OP_PORTSC(p));
        if (!(sc & PORTSC_PP))
        {
            device_put_u32(xhci.op_base + XHCI_OP_PORTSC(p), PORTSC_PP);
            delay_ms(20);
            sc = device_get_u32(xhci.op_base + XHCI_OP_PORTSC(p));
        }
        if (!(sc & PORTSC_CCS))
            continue;

        u8 speed = (u8)((sc & PORTSC_SPEED_MASK) >> PORTSC_SPEED_SHIFT);
        bool is_usb2 = !xhci.protocol_caps || xhci.port_usb2[p] != 0;
        kprintf("xhci: port %u connected (PORTSC=0x%x, speed=%u%s)\n",
                p + 1, sc, speed, is_usb2 ? ", usb2" : ", usb3");

        if (is_usb2)
        {
            // Circle's CXHCIRootPort::Initialize() resets every USB 2.0 root
            // port unconditionally: set PR and keep PED cleared.
            u32 rst = (sc | PORTSC_PR) & ~PORTSC_PED;
            device_put_u32(xhci.op_base + XHCI_OP_PORTSC(p), rst);

            // Wait until the controller clears PR (reset complete).
            for (int w = 0; w < 200; w++)
            {
                sc = device_get_u32(xhci.op_base + XHCI_OP_PORTSC(p));
                if (!(sc & PORTSC_PR))
                    break;
                delay_ms(1);
            }
            if (sc & PORTSC_PRC)
                device_put_u32(xhci.op_base + XHCI_OP_PORTSC(p),
                               (sc | PORTSC_PRC) & ~PORTSC_PED);

            // Wait for the port to become enabled.
            for (int w = 0; w < 100; w++)
            {
                sc = device_get_u32(xhci.op_base + XHCI_OP_PORTSC(p));
                if (sc & PORTSC_PED)
                    break;
                delay_ms(1);
            }
        }
        else
        {
            // USB 3.x links train automatically. Do NOT write PR here; just
            // wait until the link reaches U0, like Circle's WaitForU0State().
            for (int w = 0; w < 100; w++)
            {
                sc = device_get_u32(xhci.op_base + XHCI_OP_PORTSC(p));
                if ((sc & PORTSC_PED) &&
                    (((sc & PORTSC_PLS_MASK) >> PORTSC_PLS_SHIFT) == PORTSC_PLS_U0))
                    break;
                delay_ms(1);
            }
        }

        // Circle delays 100 ms after reset before addressing the device.
        delay_ms(100);
        sc = device_get_u32(xhci.op_base + XHCI_OP_PORTSC(p));

        speed = (u8)((sc & PORTSC_SPEED_MASK) >> PORTSC_SPEED_SHIFT);
        kprintf("xhci: port %u after reset PORTSC=0x%x (PED=%u, speed=%u)\n",
                p + 1, sc, (sc & PORTSC_PED) ? 1U : 0U, speed);
        if (sc & PORTSC_PED)
        {
            xhci_enumerate_device(p, speed, 0, 0, 0, 0, 0, 0);
        }
        else
        {
            kprintf("xhci: port %u not enabled (PORTSC=0x%x, speed=%u)\n",
                    p + 1, sc, speed);
        }
    }

    // Repeat the key results at the end, in case the serial capture only
    // keeps the tail of the log.
    kprintf("xhci: SUMMARY noop=%d port_probe=%d cmd_probe=%d CRCR=0x%x USBSTS=0x%x\n",
            dbg_noop, dbg_port_probe, dbg_cmd_probe,
            device_get_u32(xhci.op_base + XHCI_OP_CRCR),
            device_get_u32(xhci.op_base + XHCI_OP_USBSTS));

    xhci_ack_interrupts();
    initlock(&xhci.lock, "xhci");
    xhci.initialized = true;
    return true;
}

void xhci_poll(void)
{
    if (!xhci.initialized)
        return;

    acquire(&xhci.lock);
    u64 ir0 = xhci.rt_base + 0x20UL;

    // Process events in batches, then acknowledge. A mouse click normally
    // produces a button-press report and a button-release report back-to-back.
    // If the release event arrives after we finish draining the ring but
    // before we clear USBSTS.EINT, acknowledging once would strand that event
    // and leave the interrupt endpoint with no armed TRB. Re-check the ring
    // after the ack and process anything that arrived in that window.
    for (;;)
    {
        for (;;)
        {
            arch_dsb_sy();
            XhciTrb *ev = &xhci.evt_ring[xhci.evt_deq];
            dma_invalidate(ev, sizeof(XhciTrb));
            u32 ctrl = ev->control;
            if ((ctrl & TRB_CYCLE) != xhci.evt_ccs)
                break;

            u8 type = (u8)TRB_GET_TYPE(ctrl);
            u8 slot = (u8)((ctrl >> 24) & 0xFFU);
            u32 status = ev->status;
            u64 param = ev->param;

            xhci.evt_deq++;
            if (xhci.evt_deq == XHCI_RING_TRBS)
            {
                xhci.evt_deq = 0;
                xhci.evt_ccs ^= 1;
            }
            u64 deq_pa = V2P((u64)&xhci.evt_ring[xhci.evt_deq]);
            xhci_write64(ir0 + 0x18UL, deq_pa | (1ULL << 3));

            if (type == TRB_TYPE_TRANSFER_EVT && slot >= 1 && slot <= XHCI_MAX_SLOTS)
            {
                UsbHidDevice *dev = &xhci.hid_devs[slot - 1];
                if (dev->active)
                {
                    xhci_handle_transfer(dev, status);
                }
            }
            else if (type == TRB_TYPE_PORT_CHG_EVT)
            {
                u8 port_id = (u8)((param >> 24) & 0xFFU);
                if (port_id >= 1 && port_id <= xhci.max_ports)
                {
                    u8 p = port_id - 1;
                    u32 sc = device_get_u32(xhci.op_base + XHCI_OP_PORTSC(p));
                    // Clear change bits (W1C) without clearing RW1CS PORTSC_PED
                    device_put_u32(xhci.op_base + XHCI_OP_PORTSC(p),
                                   (sc & PORTSC_PRESERVE_MASK) | PORTSC_W1C_MASK);

                    if (sc & PORTSC_CCS)
                    {
                        bool is_usb2 = !xhci.protocol_caps || xhci.port_usb2[p] != 0;

                        // USB2 ports need a software reset. USB3 links train by
                        // themselves; writing PR there is wrong (Circle waits
                        // for U0 instead).
                        if (!(sc & PORTSC_PED) && is_usb2)
                        {
                            u32 rst = (sc & PORTSC_PRESERVE_MASK) | PORTSC_PR;
                            device_put_u32(xhci.op_base + XHCI_OP_PORTSC(p), rst);
                        }
                        else if (sc & PORTSC_PED)
                        {
                            // Port Reset completed (PRC -> PED=1): enumerate device.
                            bool already_active = false;
                            for (u32 i = 0; i < XHCI_MAX_SLOTS; i++)
                            {
                                if (xhci.hid_devs[i].active && xhci.hid_devs[i].port_id == port_id)
                                    already_active = true;
                                if (xhci.hubs[i].active && xhci.hubs[i].port_id == port_id)
                                    already_active = true;
                            }
                            if (!already_active)
                            {
                                // Let the device settle after the reset before
                                // issuing Enable Slot / Address Device.
                                delay_ms(100);
                                sc = device_get_u32(xhci.op_base + XHCI_OP_PORTSC(p));
                                u8 speed = (u8)((sc & PORTSC_SPEED_MASK) >> PORTSC_SPEED_SHIFT);
                                xhci_enumerate_device(p, speed, 0, 0, 0, 0, 0, 0);
                            }
                        }
                    }
                    else
                    {
                        // Device detached (CCS == 0)
                        xhci_teardown_port(port_id);
                    }
                }
            }
        }

        xhci_ack_interrupts();
        arch_dsb_sy();

        // If a new event landed before the ack, process it before returning.
        XhciTrb *next = &xhci.evt_ring[xhci.evt_deq];
        if ((next->control & TRB_CYCLE) != xhci.evt_ccs)
            break;
    }

    release(&xhci.lock);
}