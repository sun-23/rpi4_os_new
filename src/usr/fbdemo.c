#include "os_lib.h"

static inline void put_pixel(u8 *fb, u32 pitch, u32 x, u32 y, u32 argb)
{
    *(u32 *)(fb + y * pitch + x * 4) = argb;
}

/* Clamp bx/by and clamp fill_rect
if bx + box_sz == info.width (bx = 944, box_sz = 80 -> 1024) or by + box_sz == info.height (by = 688, box_sz = 80 -> 768),
or if by + vy steps slightly past info.height - box_sz (by = 685 + 5 = 690, 690 + 80 = 770 >= 768
on the exact frame before if (by + box_sz >= info.height) vy = -vy; flips vy!), fill_rect draws rows 768 and 769 (0x40300000 .. 0x40301FFF)
!Look at that math:
    by starts at 100, vy = 5.
    At by = 685: by += 5 -> by = 690.
    by + box_sz = 690 + 80 = 770 >= 768, so vy flips to -5, but by is still 690
    for that frame, so fill_rect writes y = 768 (0x40300000 + 808 * 4 = 0x40300ca0)
*/
static void fill_rect(u8 *fb, const FbInfo *info, int x0, int y0, int w, int h, u32 argb)
{
    int x1 = x0 + w;
    int y1 = y0 + h;
    if (x0 < 0)
        x0 = 0;
    if (y0 < 0)
        y0 = 0;
    if (x1 > (int)info->width)
        x1 = (int)info->width;
    if (y1 > (int)info->height)
        y1 = (int)info->height;

    for (int y = y0; y < y1; y++)
    {
        u32 *row = (u32 *)(fb + (u32)y * info->pitch);
        for (int x = x0; x < x1; x++)
        {
            row[x] = argb;
        }
    }
}

void _start(void)
{
    int fd = open("/dev/fb0", O_RDONLY);
    if (fd < 0)
    {
        printf("fbdemo: failed to open /dev/fb0\n");
        exit(1);
    }

    FbInfo info;
    if (fb_info(&info) < 0)
    {
        printf("fbdemo: fb_info failed\n");
        close(fd);
        exit(1);
    }

    printf("fbdemo: %ux%u (%u bpp, pitch=%u, size=%u bytes)\n",
           info.width, info.height, info.depth, info.pitch, info.size);

    u8 *fb = (u8 *)mmap(0, info.size, PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0);
    if (fb == (u8 *)-1)
    {
        printf("fbdemo: mmap failed\n");
        close(fd);
        exit(1);
    }

    // Draw dark slate background + animated bouncing square directly from EL0
    fill_rect(fb, &info, 0, 0, info.width, info.height, 0xFF0F172A);
    fb_flush(0, 0, (int)info.width, (int)info.height);

    int bx = 100, by = 100;
    int vx = 6, vy = 5;
    const int box_sz = 80;

    for (int frame = 0; frame < 600; frame++)
    {
        int old_bx = bx;
        int old_by = by;

        // Erase old box
        fill_rect(fb, &info, (int)bx, (int)by, box_sz, box_sz, 0xFF0F172A);

        bx += vx;
        by += vy;
        if (bx < 0)
        {
            bx = 0;
            vx = -vx;
        }
        if (by < 0)
        {
            by = 0;
            vy = -vy;
        }
        if (bx + box_sz > (int)info.width)
        {
            bx = (int)info.width - box_sz;
            vx = -vx;
        }
        if (by + box_sz > (int)info.height)
        {
            by = (int)info.height - box_sz;
            vy = -vy;
        }

        // Draw new box with shifting accent color
        u32 color = 0xFF38BDF8 ^ ((u32)frame << 10);
        fill_rect(fb, &info, (u32)bx, (u32)by, box_sz, box_sz, color);

        fb_flush(old_bx, old_by, box_sz, box_sz);
        fb_flush(bx, by, box_sz, box_sz);

        for (volatile int d = 0; d < 400000; d++)
        {
        }
    }

    printf("fbdemo: animation complete!\n");
    close(fd);
    exit(0);
}