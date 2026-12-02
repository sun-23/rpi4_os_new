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
    bool caps_lock;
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
    u8 *intr_buf; // DMA buffer for HID reports or USB-audio packet pool

    // USB Audio Class 1.0 isochronous OUT state. The intr_ring/intr_buf
    // fields above are reused as the isochronous ring and packet pool.
    bool is_audio;
    u8 audio_iface;
    u8 audio_alt;
    u8 audio_ep_num; // DCI (2 * endpoint number for OUT)
    u16 audio_mps;
    u8 audio_interval;
    u32 audio_rate;
    u32 audio_packet_size;
    u32 audio_done_idx;
    bool audio_started;
} UsbHidDevice;

void xhci_audio_start(void);

bool xhci_init(void);
void xhci_poll(void);