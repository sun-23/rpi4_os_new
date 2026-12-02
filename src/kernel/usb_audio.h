#pragma once

#include "define.h"

// USB Audio Class 1.0 output backend for /dev/audio.
// The device stream is 16-bit stereo; usb_audio_set_device() records the
// negotiated rate and packet size.

void usb_audio_init(void);
bool usb_audio_ready(void);
isize usb_audio_write_bytes(const void *buf, usize len);
void usb_audio_set_device(bool present, u32 rate, u32 packet_bytes);

// Called by the xHCI isochronous completion path to fill one packet.
// Returns zero-filled silence if the ring is empty.
void usb_audio_fill_packet(void *dst, u32 len);
