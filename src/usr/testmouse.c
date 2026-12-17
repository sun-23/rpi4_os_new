#include "os_lib.h"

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

    const u32 bg_color = 0xFF0F172A;
    u32 cursor_color = 0xFFFF0000;

    // Clear screen and draw initial cursor at center
    fill_rect(fb, &info, 0, 0, (int)info.width, (int)info.height, bg_color);

    int mx = (int)info.width / 2;
    int my = (int)info.height / 2;
    fill_rect(fb, &info, mx - 2, my - 2, 10, 10, cursor_color);

    int mfd = open("/dev/mouse0", O_RDONLY | O_NONBLOCK);
    printf("mfd=%d\n", mfd);
    MouseEvent ev;

    int kfd = open("/dev/console", O_RDONLY | O_NONBLOCK);
    char c;

    printf("Move mouse (left-click to paint, 'c' to clear, 'q' to quit)\n");

    while (1)
    {
        // 1. Non-blocking keyboard poll (USB HID + UART0)
        while (kfd >= 0 && read(kfd, &c, 1) == 1)
        {
            if (c == 'q' || c == 0x03)
                goto done;
            if (c == 'c')
            {
                fill_rect(fb, &info, 0, 0, (int)info.width, (int)info.height, bg_color);
                fill_rect(fb, &info, mx - 2, my - 2, 10, 10, cursor_color);
            }
            printf("Key: '%c' (0x%x)\n", (c >= 32 && c < 127) ? c : '.', (u8)c);
        }

        // 2. Non-blocking USB mouse poll
        while (mfd >= 0 && read(mfd, &ev, sizeof(ev)) == sizeof(ev))
        {
            // Erase previous cursor unless left mouse button (bit 0) is held to paint
            if (!(ev.buttons & 0x01))
            {
                fill_rect(fb, &info, mx - 2, my - 2, 10, 10, bg_color);
            }

            mx += ev.dx;
            my += ev.dy;
            if (mx < 0)
                mx = 0;
            if (my < 0)
                my = 0;
            if (mx >= (int)info.width)
                mx = (int)info.width - 1;
            if (my >= (int)info.height)
                my = (int)info.height - 1;

            // Right-click (bit 1) cycles cursor color
            cursor_color = (ev.buttons & 0x02) ? 0xFF38BDF8 : 0xFFFF0000;
            fill_rect(fb, &info, mx - 2, my - 2, 10, 10, cursor_color);
        }
    }

done:
    printf("fbdemo: exiting cleanly!\n");
    if (kfd >= 0)
        close(kfd);
    if (mfd >= 0)
        close(mfd);
    close(fd);
    exit(0);
}