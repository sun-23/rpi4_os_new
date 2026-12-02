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
} xhci;

static inline void device_put_u64(u64 addr, u64 val)
{
    *(volatile u64 *)addr = val;
    arch_dsb_sy();
}

// Forward hook into Stage 3 HID report decoder
extern void usbhid_handle_report(UsbHidDevice *dev, const u8 *data, u32 len);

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

static void ring_enqueue(XhciTrb *ring, u32 *enq, u8 *ccs, u64 param, u32 status, u32 ctrl)
{
    u32 idx = *enq;
    ring[idx].param = param;
    ring[idx].status = status;
    arch_dsb_sy();
    ring[idx].control = (ctrl & ~TRB_CYCLE) | (*ccs ? TRB_CYCLE : 0);

    idx++;
    if (idx == XHCI_RING_TRBS - 1)
    {
        // Update Link TRB cycle bit and toggle producer cycle state
        u32 link_ctrl = TRB_TYPE(TRB_TYPE_LINK) | TRB_TC | (*ccs ? TRB_CYCLE : 0);
        ring[idx].param = V2P((u64)ring);
        ring[idx].status = 0;
        arch_dsb_sy();
        ring[idx].control = link_ctrl;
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
}

static bool xhci_wait_event(u8 expected_type, u8 expected_slot, u8 *out_slot, u8 *out_cc, u32 timeout_ms)
{
    u64 ir0 = xhci.rt_base + 0x20UL;
    for (u32 t = 0; t < timeout_ms; t++)
    {
        arch_dsb_sy();
        XhciTrb *ev = &xhci.evt_ring[xhci.evt_deq];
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
            device_put_u64(ir0 + 0x18UL, deq_pa | (1ULL << 3));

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
    ring_enqueue(xhci.cmd_ring, &xhci.cmd_enq, &xhci.cmd_ccs, param, status, ctrl);
    ring_doorbell(0, 0);
    return xhci_wait_event(TRB_TYPE_CMD_COMP_EVT, 0, out_slot, out_cc, 500);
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
    return xhci_wait_event(TRB_TYPE_TRANSFER_EVT, dev->slot_id, NULL, &cc, 500);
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

static void xhci_setup_hid_device(u8 port_idx, u8 speed)
{
    u8 slot_id = 0, cc = 0;
    if (!xhci_send_cmd(0, 0, TRB_TYPE(TRB_TYPE_ENABLE_SLOT), &slot_id, &cc) || slot_id == 0 || slot_id > XHCI_MAX_SLOTS)
    {
        kprintf("xhci: Enable Slot failed on port %u (cc=%u)\n", port_idx + 1, cc);
        return;
    }

    // Allocate (or reuse on hot-plug) DMA pages for Device Output Context + EP0 Ring
    if (!xhci.dev_ctx[slot_id])
    {
        xhci.dev_ctx[slot_id] = kalloc_dma(1);
        if (!xhci.dev_ctx[slot_id])
            return;
    }
    else
    {
        zero_page(xhci.dev_ctx[slot_id]);
    }

    UsbHidDevice *dev = &xhci.hid_devs[slot_id - 1];
    XhciTrb *ep0_ring = dev->ep0_ring ? dev->ep0_ring : (XhciTrb *)kalloc_dma(1);
    XhciTrb *intr_ring = dev->intr_ring ? dev->intr_ring : (XhciTrb *)kalloc_dma(1);
    u8 *intr_buf = dev->intr_buf ? dev->intr_buf : (u8 *)kalloc_dma(1);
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
    u8 *desc_buf = xhci.desc_buf;

    xhci.dcbaa[slot_id] = V2P((u64)out_ctx);
    arch_dsb_sy();

    // Populate Input Control Context (index 0): Add Slot Context (bit 0) + EP0 Context (bit 1)
    u32 *icc = (u32 *)in_ctx;
    icc[1] = (1U << 0) | (1U << 1);

    // Slot Context (index 1 * ctx_size): Route=0, Speed, Context Entries=1, Root Hub Port = port_idx + 1
    u32 *sc = (u32 *)(in_ctx + xhci.ctx_size);
    sc[0] = (1U << 27) | ((u32)speed << 20);
    sc[1] = ((u32)(port_idx + 1) << 16);

    // EP0 Context (index 2 * ctx_size): EP Type = Control (4), MPS, CErr = 3, Dequeue Ptr | DCS=1
    u16 mps = default_ep0_mps(speed);
    u32 *ep0 = (u32 *)(in_ctx + 2 * xhci.ctx_size);
    ep0[1] = ((u32)mps << 16) | (4U << 3) | (3U << 1);
    u64 ep0_pa = V2P((u64)ep0_ring) | 1ULL;
    ep0[2] = (u32)ep0_pa;
    ep0[3] = (u32)(ep0_pa >> 32);
    ep0[4] = 8; // Average TRB length

    if (!xhci_send_cmd(V2P((u64)in_ctx), 0,
                       TRB_TYPE(TRB_TYPE_ADDRESS_DEV) | ((u32)slot_id << 24),
                       NULL, &cc))
    {
        kprintf("xhci: Address Device failed slot %u (cc=%u)\n", slot_id, cc);
        return;
    }

    // Fetch Configuration Descriptor (first 64 bytes) to find HID Boot Keyboard/Mouse
    if (!xhci_control_xfer(dev, 0x80, 6, (2U << 8) | 0, 0, 64, desc_buf))
    {
        kprintf("xhci: GET_DESCRIPTOR(Config) failed slot %u\n", slot_id);
        return;
    }

    u16 total_len = (u16)desc_buf[2] | ((u16)desc_buf[3] << 8);
    if (total_len > 256)
        total_len = 256;
    if (!xhci_control_xfer(dev, 0x80, 6, (2U << 8) | 0, 0, total_len, desc_buf))
    {
        kprintf("xhci: full GET_DESCRIPTOR(Config) failed slot %u\n", slot_id);
        return;
    }

    u8 config_val = desc_buf[5];

    // USB Audio Class 1.0 devices are handled by a separate isochronous path.
    if (xhci_setup_audio(dev, desc_buf, total_len, config_val))
        return;

    // Parse descriptors for bInterfaceClass == 0x03 (HID), bInterfaceSubClass == 0x01 (Boot)
    bool found_hid = false;
    u8 cur_iface = 0, cur_proto = 0;

    for (u16 off = 0; off + 2 <= total_len;)
    {
        u8 dlen = desc_buf[off];
        u8 dtype = desc_buf[off + 1];
        if (dlen < 2 || off + dlen > total_len)
            break;

        if (dtype == 4 && dlen >= 9) // Interface Descriptor
        {
            if (desc_buf[off + 5] == 0x03 && desc_buf[off + 6] == 0x01 &&
                (desc_buf[off + 7] == 1 || desc_buf[off + 7] == 2))
            {
                cur_iface = desc_buf[off + 2];
                cur_proto = desc_buf[off + 7];
                found_hid = true;
            }
            else if (found_hid)
            {
                break;
            }
        }
        else if (dtype == 5 && dlen >= 7 && found_hid) // Endpoint Descriptor
        {
            u8 ep_addr = desc_buf[off + 2];
            u8 ep_attr = desc_buf[off + 3];
            if ((ep_addr & 0x80U) && ((ep_attr & 0x03U) == 3)) // Interrupt IN
            {
                u8 ep_num = ep_addr & 0x0FU;
                dev->iface_num = cur_iface;
                dev->protocol = cur_proto;
                dev->intr_ep_num = ep_num * 2 + 1; // xHCI Device Context Index (DCI)
                dev->intr_mps = (u16)desc_buf[off + 4] | ((u16)desc_buf[off + 5] << 8);
                dev->intr_interval = desc_buf[off + 6];
                break;
            }
        }
        off += dlen;
    }

    if (!found_hid || dev->intr_ep_num == 0)
    {
        kprintf("xhci: slot %u is not a HID Boot device (class=0x%x)\n", slot_id, desc_buf[14]);
        return;
    }

    // SET_CONFIGURATION(config_val) and SET_PROTOCOL(0 = Boot Protocol), and SET_IDLE(0)
    if (!xhci_control_xfer(dev, 0x00, 9, config_val, 0, 0, NULL))
    {
        kprintf("xhci: SET_CONFIGURATION failed slot %u\n", slot_id);
        return;
    }
    if (!xhci_control_xfer(dev, 0x21, 11, 0, dev->iface_num, 0, NULL))
        kprintf("xhci: SET_PROTOCOL(boot) failed slot %u\n", slot_id);
    if (!xhci_control_xfer(dev, 0x21, 10, 0, dev->iface_num, 0, NULL))
        kprintf("xhci: SET_IDLE failed slot %u\n", slot_id);

    // Configure Interrupt IN Endpoint via Configure Endpoint Command
    for (usize i = 0; i < 2048; i++)
        in_ctx[i] = 0;

    icc[1] = (1U << 0) | (1U << dev->intr_ep_num);
    sc[0] = ((u32)dev->intr_ep_num << 27) | ((u32)speed << 20);
    sc[1] = ((u32)(port_idx + 1) << 16);

    u8 interval = xhci_convert_interval(dev->intr_interval, speed);
    u32 *iep = (u32 *)(in_ctx + (u32)(dev->intr_ep_num + 1) * xhci.ctx_size);
    iep[0] = ((u32)interval << 16);
    iep[1] = ((u32)dev->intr_mps << 16) | (7U << 3) | (3U << 1); // EP Type = Interrupt IN (7)
    u64 iring_pa = V2P((u64)dev->intr_ring) | 1ULL;
    iep[2] = (u32)iring_pa;
    iep[3] = (u32)(iring_pa >> 32);
    iep[4] = 16 | ((u32)dev->intr_mps << 16); // Average TRB length + Max ESIT payload

    if (!xhci_send_cmd(V2P((u64)in_ctx), 0,
                       TRB_TYPE(TRB_TYPE_CONFIG_EP) | ((u32)slot_id << 24),
                       NULL, &cc))
    {
        kprintf("xhci: Configure Endpoint failed slot %u (cc=%u)\n", slot_id, cc);
        return;
    }

    dev->active = true;
    kprintf("xhci: enumerated USB HID %s on port %u (slot %u, dci %u, mps=%u)\n",
            dev->protocol == 1 ? "Keyboard" : "Mouse",
            dev->port_id, slot_id, dev->intr_ep_num, dev->intr_mps);

    u32 xfer_len = dev->intr_mps ? dev->intr_mps : 8;
    ring_enqueue(dev->intr_ring, &dev->intr_enq, &dev->intr_ccs,
                 V2P((u64)dev->intr_buf), xfer_len,
                 TRB_TYPE(TRB_TYPE_NORMAL) | TRB_ISP | TRB_IOC);
    ring_doorbell(dev->slot_id, dev->intr_ep_num);
}

bool xhci_init(void)
{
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

    kprintf("xhci: max_slots=%u max_ports=%u ctx_size=%u\n",
            xhci.max_slots, xhci.max_ports, xhci.ctx_size);

    xhci_handoff_bios(hccparams1);

    // Halt controller (USBCMD.RS = 0) and wait for USBSTS.HCH == 1
    u32 cmd = device_get_u32(xhci.op_base + XHCI_OP_USBCMD);
    device_put_u32(xhci.op_base + XHCI_OP_USBCMD, cmd & ~USBCMD_RS);
    for (int i = 0; i < 100; i++)
    {
        if (device_get_u32(xhci.op_base + XHCI_OP_USBSTS) & USBSTS_HCH)
            break;
        delay_ms(1);
    }

    // Host Controller Reset (USBCMD.HCRST = 1)
    device_put_u32(xhci.op_base + XHCI_OP_USBCMD, USBCMD_HCRST);
    for (int i = 0; i < 200; i++)
    {
        u32 c = device_get_u32(xhci.op_base + XHCI_OP_USBCMD);
        u32 s = device_get_u32(xhci.op_base + XHCI_OP_USBSTS);
        if ((c & USBCMD_HCRST) == 0 && (s & USBSTS_CNR) == 0)
            break;
        delay_ms(1);
    }

    // Program MaxSlotsEn
    device_put_u32(xhci.op_base + XHCI_OP_CONFIG, xhci.max_slots);

    // Allocate DCBAA + Scratchpad Buffers (required by VL805!)
    xhci.dcbaa = (u64 *)kalloc_dma(1);
    u32 max_sp = ((hcsparams2 >> 21) & 0x1FU) | (((hcsparams2 >> 27) & 0x1FU) << 5);
    if (max_sp > 0)
    {
        u32 sp_pages = (max_sp * sizeof(u64) + PGSIZE - 1) / PGSIZE;
        if (sp_pages == 0)
            sp_pages = 1;

        u64 *sp_arr = (u64 *)kalloc_dma(sp_pages);
        if (sp_arr)
        {
            for (u32 i = 0; i < max_sp; i++)
            {
                void *sp_buf = kalloc_dma(1);
                if (!sp_buf)
                    break;
                sp_arr[i] = V2P((u64)sp_buf);
            }
            xhci.dcbaa[0] = V2P((u64)sp_arr);
        }
    }
    device_put_u64(xhci.op_base + XHCI_OP_DCBAAP, V2P((u64)xhci.dcbaa));

    // Allocate shared scratch Input Context & Descriptor DMA pages
    xhci.in_ctx_buf = (u8 *)kalloc_dma(1);
    xhci.desc_buf = (u8 *)kalloc_dma(1);

    // Allocate Command Ring (64 TRBs)
    xhci.cmd_ring = (XhciTrb *)kalloc_dma(1);
    xhci.cmd_enq = 0;
    xhci.cmd_ccs = 1;
    device_put_u64(xhci.op_base + XHCI_OP_CRCR, V2P((u64)xhci.cmd_ring) | 1ULL);

    // Allocate Event Ring + ERST on Interrupter 0
    xhci.evt_ring = (XhciTrb *)kalloc_dma(1);
    xhci.erst = (XhciErstEntry *)kalloc_dma(1);
    xhci.evt_deq = 0;
    xhci.evt_ccs = 1;

    xhci.erst[0].ring_seg_base = V2P((u64)xhci.evt_ring);
    xhci.erst[0].ring_seg_size = XHCI_RING_TRBS;
    xhci.erst[0].rsvd = 0;

    u64 ir0 = xhci.rt_base + 0x20UL;
    device_put_u32(ir0 + 0x08UL, 1);                       // ERSTSZ = 1
    device_put_u64(ir0 + 0x18UL, V2P((u64)xhci.evt_ring)); // ERDP
    device_put_u64(ir0 + 0x10UL, V2P((u64)xhci.erst));     // ERSTBA
    device_put_u32(ir0 + 0x00UL, (1U << 1) | 1U);          // IMAN: IE=1, clear IP

    // Start xHCI Controller (USBCMD.RS = 1)
    device_put_u32(xhci.op_base + XHCI_OP_USBCMD, USBCMD_RS | USBCMD_INTE);
    delay_ms(50);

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
        if (sc & PORTSC_CCS)
        {
            u8 speed = (u8)((sc & PORTSC_SPEED_MASK) >> PORTSC_SPEED_SHIFT);
            kprintf("xhci: port %u connected (PORTSC=0x%x, speed=%u)\n", p + 1, sc, speed);

            if (!(sc & PORTSC_PED))
            {
                // USB 2.0 port requires Port Reset (PR) before it enters Enabled state
                u32 rst = (sc & PORTSC_PRESERVE_MASK) | PORTSC_PR;
                device_put_u32(xhci.op_base + XHCI_OP_PORTSC(p), rst);

                // Wait until the controller clears PR (reset complete).
                for (int w = 0; w < 100; w++)
                {
                    sc = device_get_u32(xhci.op_base + XHCI_OP_PORTSC(p));
                    if (!(sc & PORTSC_PR))
                        break;
                    delay_ms(1);
                }

                if (sc & PORTSC_PRC)
                    device_put_u32(xhci.op_base + XHCI_OP_PORTSC(p),
                                   (sc & PORTSC_PRESERVE_MASK) | PORTSC_PRC);

                sc = device_get_u32(xhci.op_base + XHCI_OP_PORTSC(p));
                speed = (u8)((sc & PORTSC_SPEED_MASK) >> PORTSC_SPEED_SHIFT);

                // SuperSpeed links must reach U0 before the device is addressed.
                if (speed == 4)
                {
                    for (int w = 0; w < 100; w++)
                    {
                        sc = device_get_u32(xhci.op_base + XHCI_OP_PORTSC(p));
                        if (((sc & PORTSC_PLS_MASK) >> PORTSC_PLS_SHIFT) == PORTSC_PLS_U0)
                            break;
                        delay_ms(1);
                    }
                }

                // Give the device time to settle after reset (Circle uses 100 ms).
                delay_ms(100);
                sc = device_get_u32(xhci.op_base + XHCI_OP_PORTSC(p));
                speed = (u8)((sc & PORTSC_SPEED_MASK) >> PORTSC_SPEED_SHIFT);
            }

            if (sc & PORTSC_PED)
            {
                xhci_setup_hid_device(p, speed);
            }
        }
    }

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
            device_put_u64(ir0 + 0x18UL, deq_pa | (1ULL << 3));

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
                        // Device attached: issue Port Reset (PR) if not yet enabled
                        if (!(sc & PORTSC_PED))
                        {
                            u32 rst = (sc & PORTSC_PRESERVE_MASK) | PORTSC_PR;
                            device_put_u32(xhci.op_base + XHCI_OP_PORTSC(p), rst);
                        }
                        else
                        {
                            // Port Reset completed (PRC -> PED=1): enumerate device
                            bool already_active = false;
                            for (u32 i = 0; i < XHCI_MAX_SLOTS; i++)
                            {
                                if (xhci.hid_devs[i].active && xhci.hid_devs[i].port_id == port_id)
                                    already_active = true;
                            }
                            if (!already_active)
                            {
                                // Let the device settle after the reset before
                                // issuing Enable Slot / Address Device.
                                delay_ms(100);
                                sc = device_get_u32(xhci.op_base + XHCI_OP_PORTSC(p));
                                u8 speed = (u8)((sc & PORTSC_SPEED_MASK) >> PORTSC_SPEED_SHIFT);
                                xhci_setup_hid_device(p, speed);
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