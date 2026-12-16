#pragma once

#include "define.h"

#define MBOX_CH_PROP 8
#define MBOX_REQUEST 0x00000000
#define MBOX_RESPONSE_OK 0x80000000

// Property tags
#define TAG_ALLOC_BUFFER 0x00040001
#define TAG_GET_PHYS_WH 0x00040003
#define TAG_GET_VIRT_WH 0x00040004
#define TAG_GET_DEPTH 0x00040005
#define TAG_GET_PIXEL_ORDER 0x00040006
#define TAG_GET_PITCH 0x00040008
#define TAG_SET_PHYS_WH 0x00048003
#define TAG_SET_VIRT_WH 0x00048004
#define TAG_SET_DEPTH 0x00048005
#define TAG_SET_PIXEL_ORDER 0x00048006
#define TAG_SET_VIRT_OFFSET 0x00048009
#define TAG_GET_CLOCK_RATE 0x00030002
#define TAG_GET_BOARD_MAC 0x00010003
#define TAG_LAST 0x00000000

bool mbox_call(u32 *buf, u8 channel);
u32 mbox_get_clock_rate(u32 clock_id);
bool mbox_get_mac(u8 mac[6]);

#define TAG_NOTIFY_XHCI_RESET 0x00030058U
bool mbox_notify_xhci_reset(u32 bdf_addr);