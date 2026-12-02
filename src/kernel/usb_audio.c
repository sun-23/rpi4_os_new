// Shared PCM ring for USB Audio Class 1.0 output. The xHCI completion
// handler calls usb_audio_fill_packet() once per isochronous packet; user
// writes enqueue S16_LE stereo frames here.

#include "define.h"
#include "printf.h"
#include "spinlock.h"
#include "usb_audio.h"
#include "xhci.h"

#define USB_AUDIO_RING_SIZE 65536U
#define USB_AUDIO_RING_MASK (USB_AUDIO_RING_SIZE - 1U)

static Spinlock usb_audio_lock;
static u8 usb_audio_ring[USB_AUDIO_RING_SIZE];
static u32 usb_audio_r;
static u32 usb_audio_w;
static bool usb_audio_present;
static bool usb_audio_logged;
static u32 usb_audio_rate;
static u32 usb_audio_packet;

void usb_audio_init(void)
{
    initlock(&usb_audio_lock, "usb_audio");
}

bool usb_audio_ready(void)
{
    return usb_audio_present;
}

void usb_audio_set_device(bool present, u32 rate, u32 packet_bytes)
{
    acquire(&usb_audio_lock);
    usb_audio_present = present;
    usb_audio_rate = rate;
    usb_audio_packet = packet_bytes;
    usb_audio_r = 0;
    usb_audio_w = 0;
    usb_audio_logged = false;
    release(&usb_audio_lock);
}

void usb_audio_fill_packet(void *dst, u32 len)
{
    u8 *out = (u8 *)dst;

    acquire(&usb_audio_lock);
    u32 copied = 0;
    while (copied < len && usb_audio_r != usb_audio_w)
    {
        u32 avail = usb_audio_w - usb_audio_r;
        u32 want = len - copied;
        if (want > avail)
            want = avail;

        for (u32 i = 0; i < want; i++)
            out[copied + i] = usb_audio_ring[(usb_audio_r + i) & USB_AUDIO_RING_MASK];

        usb_audio_r += want;
        copied += want;
    }

    while (copied < len)
        out[copied++] = 0;

    release(&usb_audio_lock);
}

isize usb_audio_write_bytes(const void *buf, usize len)
{
    if (!usb_audio_present)
        return -1;

    // Device format is S16_LE stereo; only complete frames are accepted.
    len &= ~(usize)3;
    if (len == 0)
        return 0;

    const u8 *p = (const u8 *)buf;
    usize total = 0;

    acquire(&usb_audio_lock);
    if (!usb_audio_present)
    {
        release(&usb_audio_lock);
        return -1;
    }

    // Never block Doom's main loop on audio. Fill the available ring space
    // and return a short write; real-time audio drops the excess instead of
    // stalling rendering, keyboard, and mouse handling.
    u32 space = USB_AUDIO_RING_SIZE - (usb_audio_w - usb_audio_r);
    usize chunk = MIN((usize)space, len);
    chunk &= ~(usize)3;
    if (chunk == 0)
    {
        release(&usb_audio_lock);
        return 0;
    }

    for (usize i = 0; i < chunk; i++)
        usb_audio_ring[(usb_audio_w + (u32)i) & USB_AUDIO_RING_MASK] = p[total + i];

    usb_audio_w += (u32)chunk;
    total += chunk;
    if (!usb_audio_logged)
    {
        usb_audio_logged = true;
        kprintf("usb_audio: first PCM write (%u bytes)\n", (u32)chunk);
    }
    release(&usb_audio_lock);

    // Start the isochronous stream lazily, only when an application has
    // actually produced PCM. Idle audio must not flood the xHCI event ring
    // and starve HID keyboard/mouse events.
    xhci_audio_start();

    return (isize)total;
}
