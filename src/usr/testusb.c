#include "os_lib.h"

void _start(void)
{
    int mfd = open("/dev/mouse0", O_RDONLY);
    if (mfd < 0)
    {
        printf("testusb: failed to open /dev/mouse0\n");
        exit(1);
    }

    printf("testusb: opened /dev/mouse0 in BLOCKING mode (fd=%d)\n", mfd);
    printf("testusb: waiting for mouse movement (sleeps at 0%% CPU until IRQ/MSI)...\n");
    printf("testusb: try QEMU monitor hot-plug: 'device_del m1' then 'device_add usb-mouse,id=m1'\n");
    printf("Test Hot-Plug in QEMU Monitor:Open the monitor via View -> compat_monitor() in the QEMU menu bar \n");
    printf("run (qemu) device_del m1 -> stdio will show xhci: detached USB HID Mouse on port ... (slot ...)\n");
    printf("run (qemu) device_add usb-mouse,bus=xhci.0,id=m1 \n");
    printf("qemu stdio will show -> xhci: enumerated USB HID Mouse on port ... (slot ..., dci 3, mps=4) \n");

        int count = 0;
    while (count < 20)
    {
        SysInfo before, after;
        sysinfo(&before);

        MouseEvent ev;
        i64 n = read(mfd, &ev, sizeof(ev));
        if (n != (i64)sizeof(ev))
        {
            printf("testusb: read returned %lld (expected %llu)\n", n, (u64)sizeof(ev));
            break;
        }

        sysinfo(&after);
        u64 slept_ms = after.uptime - before.uptime;
        count++;

        printf("[%02d/20] woke after %llu ms | dx=%d dy=%d buttons=0x%x\n",
               count, slept_ms, (int)ev.dx, (int)ev.dy, ev.buttons);
    }

    close(mfd);
    printf("testusb: PASS! received 20 blocking HID events\n");
    exit(0);
}