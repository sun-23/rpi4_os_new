#include "aarch64.h"
#include "mbox.h"
#include "vm.h"

#define MBOX_BASE P2V(0xFE00B880ULL)
#define MBOX_READ (MBOX_BASE + 0x00)
#define MBOX_STATUS (MBOX_BASE + 0x18)
#define MBOX_WRITE (MBOX_BASE + 0x20)

#define MBOX_FULL 0x80000000U
#define MBOX_EMPTY 0x40000000U

static void dcache_clean_inval(void *addr, usize len)
{
    u64 ctr;
    asm volatile("mrs %0, ctr_el0" : "=r"(ctr));
    u64 line = 4ULL << ((ctr >> 16) & 0xF);
    u64 start = (u64)addr & ~(line - 1);
    u64 end = (u64)addr + len;

    for (u64 p = start; p < end; p += line)
    {
        asm volatile("dc civac, %0" : : "r"(p) : "memory");
    }
    arch_dsb_sy();
}

bool mbox_call(u32 *buf, u8 channel)
{
    u64 phys = V2P((u64)buf);
    // Buffer must be 16-byte aligned and fit in lower 32 bits
    if ((phys & 0xFULL) != 0 || phys > 0xFFFFFFFFULL)
        return false;

    u32 msg = ((u32)phys & ~0xFU) | (channel & 0xFU);
    usize buf_bytes = buf[0];

    dcache_clean_inval(buf, buf_bytes);

    // Wait until Mailbox TX FIFO is not full
    while (device_get_u32(MBOX_STATUS) & MBOX_FULL)
    {
        arch_yield();
    }
    device_put_u32(MBOX_WRITE, msg);
    arch_dsb_sy();

    while (1)
    {
        while (device_get_u32(MBOX_STATUS) & MBOX_EMPTY)
        {
            arch_yield();
        }
        u32 resp = device_get_u32(MBOX_READ);
        if ((resp & 0xFU) == channel && (resp & ~0xFU) == (msg & ~0xFU))
        {
            dcache_clean_inval(buf, buf_bytes);
            return buf[1] == MBOX_RESPONSE_OK;
        }
    }
}

u32 mbox_get_clock_rate(u32 clock_id)
{
    u32 __attribute__((aligned(16))) buf[8];
    buf[0] = 8 * 4;
    buf[1] = MBOX_REQUEST;
    buf[2] = TAG_GET_CLOCK_RATE;
    buf[3] = 8;
    buf[4] = 4; // request parameter: clock_id
    buf[5] = clock_id;
    buf[6] = 0;
    buf[7] = TAG_LAST;

    if (!mbox_call(buf, MBOX_CH_PROP))
        return 0;
    return buf[6];
}

bool mbox_get_mac(u8 mac[6])
{
    u32 __attribute__((aligned(16))) buf[8];
    buf[0] = 8 * 4;
    buf[1] = MBOX_REQUEST;
    buf[2] = TAG_GET_BOARD_MAC;
    buf[3] = 8;
    buf[4] = 0;
    buf[5] = 0;
    buf[6] = 0;
    buf[7] = TAG_LAST;

    if (!mbox_call(buf, MBOX_CH_PROP))
        return false;
    u32 len = buf[4] & ~0x80000000U; // clear response marker if present
    if (len < 6)
        return false;

    u8 *p = (u8 *)&buf[5];
    for (u32 i = 0; i < 6; i++)
        mac[i] = p[i];
    return true;
}

bool mbox_notify_xhci_reset(u32 bdf_addr)
{
    u32 __attribute__((aligned(16))) buf[8];
    buf[0] = 8 * 4;
    buf[1] = MBOX_REQUEST;
    buf[2] = TAG_NOTIFY_XHCI_RESET;
    buf[3] = 4;
    buf[4] = 4; // request parameter: BDF
    buf[5] = bdf_addr; // (bus << 20) | (dev << 15) | (fn << 12) = 0x00100000
    buf[6] = TAG_LAST;
    buf[7] = 0;
    return mbox_call(buf, MBOX_CH_PROP);
}