#include "aarch64.h"
#include "emmc.h"
#include "printf.h"
#include "spinlock.h"
#include "vm.h"

#define SDHCI_EMMC2_BASE P2V(0xFE340000ULL)
#define SDHCI_SDIO_BASE P2V(0xFE300000ULL)

// In src/kernel/emmc.c: replace hardcoded EMMC2_BASE with a dynamic base
u64 emmc_base = SDHCI_SDIO_BASE;

#define EMMC_ARG2 (emmc_base + 0x00)
#define EMMC_BLKSIZECNT (emmc_base + 0x04)
#define EMMC_ARG1 (emmc_base + 0x08)
#define EMMC_CMDTM (emmc_base + 0x0C)
#define EMMC_RESP0 (emmc_base + 0x10)
#define EMMC_RESP1 (emmc_base + 0x14)
#define EMMC_RESP2 (emmc_base + 0x18)
#define EMMC_RESP3 (emmc_base + 0x1C)
#define EMMC_DATA (emmc_base + 0x20)
#define EMMC_STATUS (emmc_base + 0x24)
#define EMMC_CONTROL0 (emmc_base + 0x28)
#define EMMC_CONTROL1 (emmc_base + 0x2C)
#define EMMC_INTERRUPT (emmc_base + 0x30)
#define EMMC_IRPT_MASK (emmc_base + 0x34)
#define EMMC_IRPT_EN (emmc_base + 0x38)
#define EMMC_SLOTISR_VER (emmc_base + 0xFC)

// Status bits
#define SR_CMD_INHIBIT (1U << 0)
#define SR_DAT_INHIBIT (1U << 1)
#define SR_READ_AVAILABLE (1U << 11)
#define SR_WRITE_AVAILABLE (1U << 10)

// Interrupt flags
#define INT_CMD_DONE (1U << 0)
#define INT_DATA_DONE (1U << 1)
#define INT_WRITE_RDY (1U << 4)
#define INT_READ_RDY (1U << 5)
#define INT_ERROR_MASK 0xFFFF8000U

// Control1 bits
#define C1_CLK_INTLEN (1U << 0)
#define C1_CLK_STABLE (1U << 1)
#define C1_CLK_EN (1U << 2)
#define C1_SRST_HC (1U << 24)

// SD Commands (Index << 24 | Response Type | Data Flags)
#define CMD_GO_IDLE (0U << 24)
#define CMD_ALL_SEND_CID ((2U << 24) | (1U << 16))
#define CMD_SEND_REL_ADDR ((3U << 24) | (2U << 16))
#define CMD_SELECT_CARD ((7U << 24) | (3U << 16))
#define CMD_SEND_IF_COND ((8U << 24) | (2U << 16))
#define CMD_STOP_TRANS ((12U << 24) | (3U << 16))
#define CMD_SET_BLOCKLEN ((16U << 24) | (2U << 16))
#define CMD_READ_SINGLE ((17U << 24) | (2U << 16) | (1U << 21) | (1U << 4))
#define CMD_READ_MULTI ((18U << 24) | (2U << 16) | (1U << 21) | (1U << 4) | (1U << 5) | (1U << 1))
#define CMD_WRITE_SINGLE ((24U << 24) | (2U << 16) | (1U << 21))
#define CMD_WRITE_MULTI ((25U << 24) | (2U << 16) | (1U << 21) | (1U << 5) | (1U << 1))
#define CMD_APP_CMD ((55U << 24) | (2U << 16))
#define ACMD_SET_BUS_WIDTH ((6U << 24) | (2U << 16))
#define ACMD_SEND_OP_COND ((41U << 24) | (2U << 16))

static Spinlock emmc_lock;
static u32 card_rca = 0;
static bool is_sdhc = false;

static void delay_cycles(u32 count)
{
    for (volatile u32 i = 0; i < count; i++)
        asm volatile("nop");
}

static bool emmc_wait_mask(u64 reg, u32 mask, bool set, u32 timeout)
{
    while (timeout--)
    {
        u32 val = device_get_u32(reg);
        if (set ? ((val & mask) == mask) : ((val & mask) == 0))
            return true;
        delay_cycles(100);
    }
    return false;
}

static bool emmc_send_cmd(u32 cmd, u32 arg, u32 *resp0)
{
    if (!emmc_wait_mask(EMMC_STATUS, SR_CMD_INHIBIT, false, 100000))
        return false;

    device_put_u32(EMMC_INTERRUPT, 0xFFFFFFFFU);
    device_put_u32(EMMC_ARG1, arg);
    device_put_u32(EMMC_CMDTM, cmd);

    u32 timeout = 200000;
    while (timeout--)
    {
        u32 irpt = device_get_u32(EMMC_INTERRUPT);
        if (irpt & INT_ERROR_MASK)
        {
            device_put_u32(EMMC_INTERRUPT, 0xFFFFFFFFU);
            return false;
        }
        if (irpt & INT_CMD_DONE)
        {
            device_put_u32(EMMC_INTERRUPT, INT_CMD_DONE);
            if (resp0)
                *resp0 = device_get_u32(EMMC_RESP0);
            return true;
        }
        delay_cycles(50);
    }
    return false;
}

static bool emmc_send_acmd(u32 acmd, u32 arg, u32 *resp0)
{
    if (!emmc_send_cmd(CMD_APP_CMD, card_rca << 16, NULL))
        return false;
    return emmc_send_cmd(acmd, arg, resp0);
}

static bool emmc_set_clock(u32 div)
{
    u32 c1 = device_get_u32(EMMC_CONTROL1);
    c1 &= ~C1_CLK_EN;
    device_put_u32(EMMC_CONTROL1, c1);
    delay_cycles(2000);

    // Encode 10-bit divider into CONTROL1 bits [15:8] (low 8) and [7:6] (high 2)
    u32 d_lo = (div & 0xFFU) << 8;
    u32 d_hi = ((div >> 8) & 0x3U) << 6;
    c1 = (c1 & ~0xFFE0U) | d_lo | d_hi | C1_CLK_INTLEN | (0xEU << 16);
    device_put_u32(EMMC_CONTROL1, c1);

    if (!emmc_wait_mask(EMMC_CONTROL1, C1_CLK_STABLE, true, 100000))
        return false;

    device_put_u32(EMMC_CONTROL1, c1 | C1_CLK_EN);
    delay_cycles(2000);
    return true;
}

static bool emmc_try_init(u64 base)
{
    emmc_base = base;
    arch_dsb_sy();

    // Reset Host Controller
    device_put_u32(EMMC_CONTROL0, 0);
    device_put_u32(EMMC_CONTROL1, C1_SRST_HC);
    if (!emmc_wait_mask(EMMC_CONTROL1, C1_SRST_HC, false, 100000))
    {
        kprintf("emmc2: host reset timeout\n");
        return false;
    }

    // Set 400 kHz identification clock (assuming 200 MHz base clock -> div = 250)
    if (!emmc_set_clock(250))
    {
        kprintf("emmc2: clock stabilization failed\n");
        return false;
    }

    device_put_u32(EMMC_IRPT_EN, 0);
    device_put_u32(EMMC_IRPT_MASK, 0xFFFFFFFFU);
    device_put_u32(EMMC_INTERRUPT, 0xFFFFFFFFU);

    // CMD0: Reset card to idle
    if (!emmc_send_cmd(CMD_GO_IDLE, 0, NULL))
        return false;

    // CMD8: Check SD v2.0 voltage range (0x1AA)
    u32 resp = 0;
    bool v2 = emmc_send_cmd(CMD_SEND_IF_COND, 0x1AA, &resp) && ((resp & 0xFFF) == 0x1AA);

    // ACMD41: Initialize card and query HCS (SDHC/SDXC capacity)
    u32 ocr = 0;
    u32 arg = 0x00FF8000U | (v2 ? (1U << 30) : 0);
    for (int tries = 0; tries < 1000; tries++)
    {
        if (!emmc_send_acmd(ACMD_SEND_OP_COND, arg, &ocr))
            return false;
        if (ocr & (1U << 31))
            break;
        delay_cycles(5000);
    }
    if (!(ocr & (1U << 31)))
    {
        kprintf("emmc2: card power-up timeout\n");
        return false;
    }
    is_sdhc = (ocr & (1U << 30)) != 0;

    // CMD2 & CMD3: Get CID and Relative Card Address (RCA)
    if (!emmc_send_cmd(CMD_ALL_SEND_CID, 0, NULL))
        return false;
    if (!emmc_send_cmd(CMD_SEND_REL_ADDR, 0, &resp))
        return false;
    card_rca = (resp >> 16) & 0xFFFFU;

    // CMD7: Select card into Transfer State
    if (!emmc_send_cmd(CMD_SELECT_CARD, card_rca << 16, NULL))
        return false;

    // Switch to 4-bit bus width (ACMD6 arg=2) and 25 MHz data clock (div=4)
    if (emmc_send_acmd(ACMD_SET_BUS_WIDTH, 2, NULL))
    {
        u32 c0 = device_get_u32(EMMC_CONTROL0);
        device_put_u32(EMMC_CONTROL0, c0 | (1U << 1));
    }
    emmc_set_clock(4);

    if (!is_sdhc)
        emmc_send_cmd(CMD_SET_BLOCKLEN, SECTOR_SIZE, NULL);

    kprintf("emmc2: SD card ready (RCA=0x%x, %s)\n",
            card_rca, is_sdhc ? "SDHC/SDXC" : "SDSC");
    return true;
}

bool emmc_init(void)
{
    initlock(&emmc_lock, "emmc2");
    if (emmc_try_init(SDHCI_EMMC2_BASE))
    {
        return true;
    }
    kprintf("emmc: 0xFE340000 failed, trying 0xFE300000 (QEMU SDHCI)...\n");
    emmc_base = SDHCI_SDIO_BASE;
    return emmc_try_init(SDHCI_SDIO_BASE);
}

bool emmc_read_blocks(u32 lba, u32 count, void *buf)
{
    if (count == 0)
        return true;

    acquire(&emmc_lock);
    bool ok = false;
    u32 *dst = (u32 *)buf;
    u32 addr = is_sdhc ? lba : (lba * SECTOR_SIZE);

    if (!emmc_wait_mask(EMMC_STATUS, SR_CMD_INHIBIT | SR_DAT_INHIBIT, false, 100000))
        goto out;

    device_put_u32(EMMC_BLKSIZECNT, (count << 16) | SECTOR_SIZE);
    u32 cmd = (count == 1) ? CMD_READ_SINGLE : CMD_READ_MULTI;

    if (!emmc_send_cmd(cmd, addr, NULL))
        goto out;

    for (u32 blk = 0; blk < count; blk++)
    {
        if (!emmc_wait_mask(EMMC_INTERRUPT, INT_READ_RDY, true, 200000))
            goto out;
        device_put_u32(EMMC_INTERRUPT, INT_READ_RDY);

        for (u32 w = 0; w < SECTOR_SIZE / 4; w++)
        {
            dst[blk * (SECTOR_SIZE / 4) + w] = device_get_u32(EMMC_DATA);
        }
    }

    emmc_wait_mask(EMMC_INTERRUPT, INT_DATA_DONE, true, 100000);
    device_put_u32(EMMC_INTERRUPT, 0xFFFFFFFFU);
    ok = true;

out:
    release(&emmc_lock);
    return ok;
}

bool emmc_write_blocks(u32 lba, u32 count, const void *buf)
{
    if (count == 0)
        return true;

    acquire(&emmc_lock);
    bool ok = false;
    const u32 *src = (const u32 *)buf;
    u32 addr = is_sdhc ? lba : (lba * SECTOR_SIZE);

    if (!emmc_wait_mask(EMMC_STATUS, SR_CMD_INHIBIT | SR_DAT_INHIBIT, false, 100000))
        goto out;

    device_put_u32(EMMC_BLKSIZECNT, (count << 16) | SECTOR_SIZE);
    u32 cmd = (count == 1) ? CMD_WRITE_SINGLE : CMD_WRITE_MULTI;

    if (!emmc_send_cmd(cmd, addr, NULL))
        goto out;

    // แก้ให้อ่านคำขนาด 32-bit จาก buf แบบไม่พึ่ง 4-byte alignment (กัน Alignment Fault เวลารับ pointer ที่ offset ไม่ลงตัวด้วย 4) และเช็กผลลัพธ์ของ INT_DATA_DONE
    for (u32 blk = 0; blk < count; blk++)
    {
        if (!emmc_wait_mask(EMMC_INTERRUPT, INT_WRITE_RDY, true, 200000))
            goto out;
        device_put_u32(EMMC_INTERRUPT, INT_WRITE_RDY);

        const u8 *p = (const u8 *)buf + blk * SECTOR_SIZE;
        for (u32 w = 0; w < SECTOR_SIZE; w += 4)
        {
            u32 word = (u32)p[w] |
                       ((u32)p[w + 1] << 8) |
                       ((u32)p[w + 2] << 16) |
                       ((u32)p[w + 3] << 24);
            device_put_u32(EMMC_DATA, word);
        }
    }

    if (!emmc_wait_mask(EMMC_INTERRUPT, INT_DATA_DONE, true, 200000))
        goto out;
    device_put_u32(EMMC_INTERRUPT, 0xFFFFFFFFU);
    ok = true;

out:
    release(&emmc_lock);
    return ok;
}