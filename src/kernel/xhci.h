#pragma once

#include "define.h"

#define XHCI_MAX_SLOTS 16
#define XHCI_RING_TRBS 64

typedef struct __attribute__((packed))
{
    u64 param;
    u32 status;
    u32 control;
} XhciTrb;

typedef struct
{
    bool active;
    u8 slot_id;
    u8 port_id;
    u8 speed;
    u8 protocol; // 1 = HID Boot Keyboard, 2 = HID Boot Mouse
    u8 iface_num;
    u8 intr_ep_num; // DCI (e.g., 3 for EP1 IN)
    u16 intr_mps;
    u8 intr_interval;
    XhciTrb *ep0_ring;
    u32 ep0_enq;
    u8 ep0_ccs;
    XhciTrb *intr_ring;
    u32 intr_enq;
    u8 intr_ccs;
    u8 *intr_buf; // DMA buffer for 8-byte HID reports
} UsbHidDevice;

bool xhci_init(void);
void xhci_poll(void);