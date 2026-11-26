#include "aarch64.h"
#include "fb.h"
#include "mbox.h"
#include "printf.h"
#include "vm.h"

static Framebuffer fb_state;
static u32 __attribute__((aligned(16))) mbox_buf[36];

bool fb_init(u32 width, u32 height, u32 depth)
{
    mbox_buf[0] = 35 * 4; // Total buffer size in bytes
    mbox_buf[1] = MBOX_REQUEST;

    mbox_buf[2] = TAG_SET_PHYS_WH;
    mbox_buf[3] = 8;
    mbox_buf[4] = 8;
    mbox_buf[5] = width;
    mbox_buf[6] = height;

    mbox_buf[7] = TAG_SET_VIRT_WH;
    mbox_buf[8] = 8;
    mbox_buf[9] = 8;
    mbox_buf[10] = width;
    mbox_buf[11] = height;

    mbox_buf[12] = TAG_SET_DEPTH;
    mbox_buf[13] = 4;
    mbox_buf[14] = 4;
    mbox_buf[15] = depth;

    mbox_buf[16] = TAG_SET_PIXEL_ORDER;
    mbox_buf[17] = 4;
    mbox_buf[18] = 4;
    mbox_buf[19] = 1; // 1 = RGB, 0 = BGR

    mbox_buf[20] = TAG_ALLOC_BUFFER;
    mbox_buf[21] = 8;
    mbox_buf[22] = 8;
    mbox_buf[23] = 4096; // Alignment on request; FB addr on response
    mbox_buf[24] = 0;    // FB size on response

    mbox_buf[25] = TAG_GET_PITCH;
    mbox_buf[26] = 4;
    mbox_buf[27] = 4;
    mbox_buf[28] = 0;

    mbox_buf[29] = TAG_LAST;

    if (!mbox_call(mbox_buf, MBOX_CH_PROP))
    {
        kprintf("fb: mailbox allocation failed\n");
        return false;
    }

    u32 bus_addr = mbox_buf[23];
    if (bus_addr == 0)
    {
        kprintf("fb: VideoCore returned null framebuffer\n");
        return false;
    }

    fb_state.width = mbox_buf[5];
    fb_state.height = mbox_buf[6];
    fb_state.depth = mbox_buf[15];
    fb_state.addr = (u8 *)P2V((u64)(bus_addr & 0x3FFFFFFFU));
    u32 calc_size = fb_state.pitch * fb_state.height;
    fb_state.size = (mbox_buf[24] > calc_size) ? mbox_buf[24] : calc_size;
    fb_state.pitch = mbox_buf[28];

    kprintf("fb: %ux%u (%u-bit), pitch=%u, addr=%p, size=%u\n",
            fb_state.width, fb_state.height, fb_state.depth,
            fb_state.pitch, fb_state.addr, fb_state.size);
    return true;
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
    arch_dsb_sy();
}

const Framebuffer *fb_get_info(void)
{
    return &fb_state;
}