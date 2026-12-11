#include "aarch64.h"
#include "fb.h"
#include "kalloc.h"
#include "mbox.h"
#include "printf.h"
#include "spinlock.h"
#include "vm.h"

static Framebuffer fb_state;
static Spinlock fb_lock;
static u32 __attribute__((aligned(16))) mbox_buf[64];

#define BUS_ADDRESS(addr) ((u32)((addr) & ~0xC0000000U))

// Query the display mode the firmware actually configures. The SET_* tags
// request a mode; the GET_* tags read back what was accepted (which may be
// clipped by the firmware/QEMU).
static bool fb_query_mode(u32 width, u32 height, u32 depth,
                          u32 *out_w, u32 *out_h, u32 *out_depth, u32 *out_pitch)
{
    u32 virt_h = height * 2U;

    mbox_buf[0] = 39 * 4;
    mbox_buf[1] = MBOX_REQUEST;

    mbox_buf[2] = TAG_SET_PIXEL_ORDER;
    mbox_buf[3] = 4;
    mbox_buf[4] = 4;
    mbox_buf[5] = 1; // RGB

    mbox_buf[6] = TAG_SET_DEPTH;
    mbox_buf[7] = 4;
    mbox_buf[8] = 4;
    mbox_buf[9] = depth;

    mbox_buf[10] = TAG_SET_PHYS_WH;
    mbox_buf[11] = 8;
    mbox_buf[12] = 8;
    mbox_buf[13] = width;
    mbox_buf[14] = height;

    mbox_buf[15] = TAG_SET_VIRT_WH;
    mbox_buf[16] = 8;
    mbox_buf[17] = 8;
    mbox_buf[18] = width;
    mbox_buf[19] = virt_h;

    mbox_buf[20] = TAG_GET_PHYS_WH;
    mbox_buf[21] = 8;
    mbox_buf[22] = 8;
    mbox_buf[23] = 0;
    mbox_buf[24] = 0;

    mbox_buf[25] = TAG_GET_VIRT_WH;
    mbox_buf[26] = 8;
    mbox_buf[27] = 8;
    mbox_buf[28] = 0;
    mbox_buf[29] = 0;

    mbox_buf[30] = TAG_GET_DEPTH;
    mbox_buf[31] = 4;
    mbox_buf[32] = 4;
    mbox_buf[33] = 0;

    mbox_buf[34] = TAG_GET_PITCH;
    mbox_buf[35] = 4;
    mbox_buf[36] = 4;
    mbox_buf[37] = 0;

    mbox_buf[38] = TAG_LAST;

    if (!mbox_call(mbox_buf, MBOX_CH_PROP))
        return false;

    *out_w = mbox_buf[23];
    *out_h = mbox_buf[24];
    *out_depth = mbox_buf[33];
    *out_pitch = mbox_buf[37];
    return true;
}

static bool fb_alloc(u32 virt_w, u32 virt_h, u32 *bus_addr, u32 *size)
{
    mbox_buf[0] = 13 * 4;
    mbox_buf[1] = MBOX_REQUEST;

    mbox_buf[2] = TAG_SET_VIRT_WH;
    mbox_buf[3] = 8;
    mbox_buf[4] = 8;
    mbox_buf[5] = virt_w;
    mbox_buf[6] = virt_h;

    mbox_buf[7] = TAG_ALLOC_BUFFER;
    mbox_buf[8] = 8;
    mbox_buf[9] = 8;
    mbox_buf[10] = 4096; // alignment on request, base address on response
    mbox_buf[11] = 0;    // size on response

    mbox_buf[12] = TAG_LAST;

    if (!mbox_call(mbox_buf, MBOX_CH_PROP))
        return false;

    *bus_addr = mbox_buf[10];
    *size = mbox_buf[11];
    return *bus_addr != 0 && *size != 0;
}

static bool fb_apply_offset(u32 yoff)
{
    mbox_buf[0] = 8 * 4;
    mbox_buf[1] = MBOX_REQUEST;

    mbox_buf[2] = TAG_SET_VIRT_OFFSET;
    mbox_buf[3] = 8;
    mbox_buf[4] = 8;
    mbox_buf[5] = 0;
    mbox_buf[6] = yoff;

    mbox_buf[7] = TAG_LAST;

    return mbox_call(mbox_buf, MBOX_CH_PROP);
}

bool fb_init(u32 width, u32 height, u32 depth)
{
    initlock(&fb_lock, "fb");

    u32 phys_w, phys_h, act_depth, pitch;
    if (!fb_query_mode(width, height, depth, &phys_w, &phys_h, &act_depth, &pitch))
    {
        kprintf("fb: mailbox mode query failed\n");
        return false;
    }

    if (phys_w == 0 || phys_h == 0 || act_depth != depth || pitch == 0)
    {
        kprintf("fb: invalid mode %ux%u depth=%u pitch=%u (asked %ux%u depth=%u)\n",
                phys_w, phys_h, act_depth, pitch, width, height, depth);
        return false;
    }

    // Ask for two stacked frames and page-flip between them with the
    // VideoCore virtual display offset, like RedactedOS.
    u32 virt_h = phys_h * 2U;
    u32 bus_addr, fb_size;
    if (!fb_alloc(phys_w, virt_h, &bus_addr, &fb_size))
    {
        kprintf("fb: mailbox allocation failed\n");
        return false;
    }

    u32 frame_bytes = pitch * phys_h;
    if (fb_size < frame_bytes)
    {
        kprintf("fb: allocation too small (%u < %u)\n", fb_size, frame_bytes);
        return false;
    }

    u64 fb_phys = BUS_ADDRESS(bus_addr);

    fb_state.width = phys_w;
    fb_state.height = phys_h;
    fb_state.pitch = pitch;
    fb_state.depth = act_depth;
    fb_state.addr = (u8 *)P2V(fb_phys);
    fb_state.size = fb_size;
    fb_state.frame_bytes = frame_bytes;
    fb_state.displayed = 0;
    fb_state.double_buffered = (fb_size >= frame_bytes * 2U);

    // The framebuffer normally lives above PHYSTOP and is therefore mapped
    // Normal Non-Cacheable by kvm_init(). Re-map the whole allocation as
    // Normal Cacheable so the compositor can draw with cached stores and flush
    // only the dirty rectangle with SYS_fb_flush().
    u64 fb_map_size = PGROUNDUP(fb_size);
    if (fb_phys + fb_map_size > RAM_END)
        fb_map_size = PGROUNDUP(RAM_END) - fb_phys;
    if (fb_map_size > 0)
        kvm_remap_ram(fb_phys, fb_map_size);

    kprintf("fb: %ux%u (%u-bit), pitch=%u, addr=%p, size=%u (cacheable, %s)\n",
            fb_state.width, fb_state.height, fb_state.depth,
            fb_state.pitch, fb_state.addr, fb_state.size,
            fb_state.double_buffered ? "double buffered" : "single buffer");
    return true;
}

bool fb_flip(void)
{
    if (!fb_state.addr || !fb_state.double_buffered)
        return false;

    static bool logged;
    bool ok = false;
    acquire(&fb_lock);
    u32 next = fb_state.displayed ? 0U : 1U;
    u32 yoff = next ? fb_state.height : 0U;
    if (fb_apply_offset(yoff))
    {
        fb_state.displayed = next;
        ok = true;
        if (!logged)
        {
            kprintf("fb: page flip active (yoffset=%u)\n", yoff);
            logged = true;
        }
    }
    release(&fb_lock);
    return ok;
}

void fb_reset_offset(void)
{
    if (!fb_state.addr || !fb_state.double_buffered)
        return;

    acquire(&fb_lock);
    if (fb_apply_offset(0))
        fb_state.displayed = 0;
    release(&fb_lock);
}

void fb_put_pixel(u32 x, u32 y, u32 argb)
{
    if (!fb_state.addr || x >= fb_state.width || y >= fb_state.height)
        return;
    u32 *row = (u32 *)(fb_state.addr + (usize)y * fb_state.pitch);
    row[x] = argb;
}

void fb_fill_rect(u32 x, u32 y, u32 w, u32 h, u32 argb)
{
    if (!fb_state.addr)
        return;
    u32 x_end = MIN(x + w, fb_state.width);
    u32 y_end = MIN(y + h, fb_state.height);

    for (u32 py = y; py < y_end; py++)
    {
        u32 *row = (u32 *)(fb_state.addr + (usize)py * fb_state.pitch);
        for (u32 px = x; px < x_end; px++)
        {
            row[px] = argb;
        }
    }
}

static u64 fb_cache_line_size(void)
{
    u64 ctr;
    asm volatile("mrs %0, ctr_el0" : "=r"(ctr));
    return 4ULL << ((ctr >> 16) & 0xF);
}

// Clean the cached framebuffer pixels for a rectangle to the point of
// coherency so VideoCore scanout observes them. Both halves are cleaned
// because both are kept in sync by the compositor. Coordinates are in pixels.
void fb_flush_rect(u32 x, u32 y, u32 w, u32 h)
{
    if (!fb_state.addr || w == 0 || h == 0)
        return;

    if (x >= fb_state.width || y >= fb_state.height)
        return;

    u32 x1 = x + w;
    u32 y1 = y + h;
    if (x1 > fb_state.width)
        x1 = fb_state.width;
    if (y1 > fb_state.height)
        y1 = fb_state.height;

    u64 line = fb_cache_line_size();
    u64 bytes_per_px = (fb_state.depth + 7U) / 8U;
    if (bytes_per_px == 0)
        bytes_per_px = 4;

    u32 halves = fb_state.double_buffered ? 2U : 1U;

    arch_dsb_sy();
    for (u32 half = 0; half < halves; half++)
    {
        u8 *base = fb_state.addr + (u64)half * fb_state.frame_bytes;
        for (u32 py = y; py < y1; py++)
        {
            u64 start = (u64)(base + (usize)py * fb_state.pitch + (usize)x * bytes_per_px);
            u64 end = start + (u64)(x1 - x) * bytes_per_px;
            u64 first = start & ~(line - 1);

            for (u64 p = first; p < end; p += line)
                asm volatile("dc cvac, %0" : : "r"(p) : "memory");
        }
    }
    arch_dsb_sy();
}

void fb_flush_all(void)
{
    fb_flush_rect(0, 0, fb_state.width, fb_state.height);
}

void fb_draw_test_pattern(void)
{
    if (!fb_state.addr)
        return;

    // Dark slate background
    fb_fill_rect(0, 0, fb_state.width, fb_state.height, 0xFF0F172A);

    // Top status bar + RGB test swatches
    fb_fill_rect(0, 0, fb_state.width, 36, 0xFF1E293B);
    fb_fill_rect(24, 60, 120, 80, 0xFFEF4444);  // Red
    fb_fill_rect(164, 60, 120, 80, 0xFF22C55E); // Green
    fb_fill_rect(304, 60, 120, 80, 0xFF3B82F6); // Blue
    fb_flush_all();
}

const Framebuffer *fb_get_info(void)
{
    return &fb_state;
}
