#include "aarch64.h"
#include "emmc.h"
#include "kalloc.h"
#include "mbox.h"
#include "printf.h"
#include "spinlock.h"
#include "string.h"
#include "vm.h"

#define SDHCI_EMMC2_BASE P2V(0xFE340000ULL)
#define SDHCI_SDIO_BASE P2V(0xFE300000ULL)

#ifdef EMBEDDED_SD
// Self-contained boot: the build links a complete, valid FAT32 disk image
// here, so the kernel does not need the SD card or any extra boot files.
extern const u8 _binary_embedded_payload_start[];
extern const u8 _binary_embedded_payload_end[];

static bool emmc_embedded_mode;

void emmc_use_embedded_image(void)
{
    emmc_embedded_mode = true;
}

static bool emmc_read_embedded(u32 lba, u32 count, void *buf)
{
    u64 off = (u64)lba * SECTOR_SIZE;
    u64 bytes = (u64)count * SECTOR_SIZE;
    u64 total = (u64)(_binary_embedded_payload_end - _binary_embedded_payload_start);

    if (off > total || bytes > total - off)
        return false;

    memcpy(buf, _binary_embedded_payload_start + off, (usize)bytes);
    return true;
}
#endif

// Selected at runtime by emmc_init(): EMMC2 on Pi 4, or the legacy
// EMMC/SDIO controller when EMMC2 is not present (e.g. QEMU).
u64 emmc_base = 0;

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
#define EMMC_CONTROL2 (emmc_base + 0x3C)
#define EMMC_INTERRUPT (emmc_base + 0x30)
#define EMMC_IRPT_MASK (emmc_base + 0x34)
#define EMMC_IRPT_EN (emmc_base + 0x38)
#define EMMC_CAPABILITIES (emmc_base + 0x40)
#define EMMC_ADMA_ADDR (emmc_base + 0x58)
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
#define C1_SRST_CMD (1U << 25)
#define C1_SRST_DAT (1U << 26)

// Host Control 1 (EMMC_CONTROL0) bits
#define C0_DMA_MASK (3U << 3)
#define C0_ADMA2_32 (2U << 3)
#define C0_4BIT (1U << 1)

// Capabilities
#define CAP_ADMA2 (1U << 19)

// Transfer Mode bits
#define CMD_DMA_EN (1U << 0)
#define CMD_AC12_EN (1U << 2)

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

// ADMA2 descriptor (8 bytes, 32-bit addressing)
// typedef struct
// {
//     u32 addr;
//     u16 len;
//     u16 attr;
// } __attribute__((packed)) Adma2Desc;
/*this is wrong. The ADMA2 32-bit descriptor field order is wrong.

Per the SDHCI spec and every working driver (Linux sdhci_adma2_32_desc, U-Boot sdhci_adma_desc), the 8-byte descriptor is:

offset 0: attribute (16-bit)
offset 2: length    (16-bit)
offset 4: address   (32-bit)

So when the controller fetched your first descriptor, it interpreted:

attribute = the low 16 bits of mbr's physical address (usually 0x…0, so VALID bit 0 is clear → invalid descriptor),
length = the high 16 bits of that address,
address = (attr << 16) | len, i.e. garbage.
That is why lba=0 count=1 fails immediately with data_irpt=0x2008000 (bit 25 = ADMA error, bit 19 = command-index error as a side effect of the abort) even though the command itself completed (cmd_irpt=0x1), and why the driver permanently disables ADMA.

Fix is to match the spec layout:
*/

typedef struct
{
    u16 attr;
    u16 len;
    u32 addr;
} __attribute__((packed)) Adma2Desc;   // 8 bytes, addr at offset 4

#define ADMA2_VALID (1U << 0)
#define ADMA2_END (1U << 1)
#define ADMA2_INT (1U << 2)
#define ADMA2_ACT_TRAN (2U << 4)
#define ADMA2_MAX_DESC 512

static Spinlock emmc_lock;
static u32 card_rca = 0;
static bool is_sdhc = false;
static bool use_adma = false;
static Adma2Desc *adma_desc = NULL;
static u32 emmc_last_cmd_irpt;
static u32 emmc_last_data_irpt;
static u32 emmc_base_clock;
static int emmc_speed_step;

static const u32 emmc_speed_rates[] = {25000000, 12500000, 400000};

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

static bool emmc_wait_data_done(u32 timeout)
{
    while (timeout--)
    {
        u32 irpt = device_get_u32(EMMC_INTERRUPT);
        emmc_last_data_irpt = irpt;
        if (irpt & INT_ERROR_MASK)
            return false;
        if (irpt & INT_DATA_DONE)
            return true;
        delay_cycles(50);
    }
    return false;
}

static bool emmc_send_cmd(u32 cmd, u32 arg, u32 *resp0)
{
    if (!emmc_wait_mask(EMMC_STATUS, SR_CMD_INHIBIT, false, 100000))
        return false;

    emmc_last_cmd_irpt = 0;
    device_put_u32(EMMC_INTERRUPT, 0xFFFFFFFFU);
    device_put_u32(EMMC_ARG1, arg);
    device_put_u32(EMMC_CMDTM, cmd);

    u32 timeout = 200000;
    while (timeout--)
    {
        u32 irpt = device_get_u32(EMMC_INTERRUPT);
        emmc_last_cmd_irpt = irpt;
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

// Abort an in-flight data transfer so the host and the card can be re-used
// for another command. Used when a DMA read fails and we retry with PIO.
static void emmc_reset_data(void)
{
    // Best-effort CMD12: after a mid-transfer error the card may still be in
    // data state, which would make the next command time out.
    emmc_send_cmd(CMD_STOP_TRANS, 0, NULL);

    u32 c1 = device_get_u32(EMMC_CONTROL1);
    device_put_u32(EMMC_CONTROL1, c1 | C1_SRST_CMD | C1_SRST_DAT);
    emmc_wait_mask(EMMC_CONTROL1, C1_SRST_CMD | C1_SRST_DAT, false, 100000);

    device_put_u32(EMMC_INTERRUPT, 0xFFFFFFFFU);
    emmc_wait_mask(EMMC_STATUS, SR_CMD_INHIBIT | SR_DAT_INHIBIT, false, 100000);
}

static void emmc_log_read_failure(const char *what, u32 lba, u32 count, bool dma)
{
    kprintf("emmc: %s failed lba=%u count=%u dma=%d status=0x%x irpt=0x%x "
            "cmd_irpt=0x%x data_irpt=0x%x\n",
            what, lba, count, dma ? 1 : 0,
            device_get_u32(EMMC_STATUS), device_get_u32(EMMC_INTERRUPT),
            emmc_last_cmd_irpt, emmc_last_data_irpt);
}

// Step the data clock down if a read keeps failing. Identification runs at
// 400 kHz, so that rate always works; 12.5 MHz is a useful middle ground for
// cards that dislike the full 25 MHz default-speed timing.
static u32 emmc_clock_div(u32 base_clock, u32 target_rate);
static bool emmc_set_clock(u32 div);

static bool emmc_next_speed(void)
{
    if (emmc_speed_step + 1 >= (int)(sizeof(emmc_speed_rates) / sizeof(emmc_speed_rates[0])) ||
        !emmc_base_clock)
        return false;

    emmc_speed_step++;
    u32 rate = emmc_speed_rates[emmc_speed_step];
    emmc_set_clock(emmc_clock_div(emmc_base_clock, rate));
    kprintf("emmc: lowering SD clock to %u Hz\n", rate);
    return true;
}

static void emmc_delay_us(u32 us)
{
    u64 freq = get_clock_frequency();
    u64 ticks = (freq / 1000000ULL) * (u64)us;
    u64 start = get_timestamp();

    while ((get_timestamp() - start) < ticks)
        asm volatile("nop");
}

/*That pause is the WAD slurp, and the real cause is the SD clock divider.
emmc_clock_div() was returning an already-encoded CONTROL1 field, and emmc_set_clock() encoded it again. With a 100 MHz base clock, the "25 MHz" setting became:

intended divider N = 2 → 25 MHz
double-encoded N = 512 → ~97.7 kHz
At ~98 kHz a 4 MB WAD takes roughly 85 seconds to transfer, which is exactly the stall you see at adding DOOM1.WAD. All the earlier command-count fixes helped, but they could not overcome a bus running ~250× slower than requested.

Fixed emmc_clock_div() now returns the raw divider (2 for 25 MHz from 100 MHz); emmc_set_clock() does the single CONTROL1 encoding.
Added actual clock logs so this is visible.
On the Pi 4 with the EMMC2 base at 100 MHz you should now see:
emmc2: ident clock 390625 Hz (div=128)
emmc2: data clock 25000000 Hz (div=2)*/
// Convert a target SD clock into the SDHCI 10-bit divider field. This matches
// the power-of-two divider selection used by Circle, which is required for the
// BCM2711 EMMC2 controller (base clock is commonly 100 MHz, not 200 MHz).
static u32 emmc_clock_div(u32 base_clock, u32 target_rate)
{
    u32 target_div = 1;

    if (target_rate == 0)
        target_rate = 1;

    if (target_rate <= base_clock)
    {
        target_div = base_clock / target_rate;
        if (base_clock % target_rate)
            target_div--;
    }

    int first_bit = -1;
    for (int b = 31; b >= 0; b--)
    {
        if (target_div & (1U << b))
        {
            first_bit = b;
            target_div &= ~(1U << b);
            if (target_div)
                first_bit++;
            break;
        }
    }

    if (first_bit < 0)
        first_bit = 31;
    if (first_bit > 31)
        first_bit = 31;

    u32 divisor = (first_bit == 0) ? 0 : (1U << (first_bit - 1));
    if (divisor > 0x3FFU)
        divisor = 0x3FFU;

    // Return the raw divider. emmc_set_clock() encodes the low 8 bits into
    // CONTROL1[15:8] and the upper 2 bits into CONTROL1[7:6]; the resulting
    // clock is base / (2 * divisor).
    return divisor;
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
    c1 &= ~(0xFFE0U | (0xFU << 16));
    c1 |= d_lo | d_hi | C1_CLK_INTLEN | (11U << 16);
    device_put_u32(EMMC_CONTROL1, c1);

    if (!emmc_wait_mask(EMMC_CONTROL1, C1_CLK_STABLE, true, 100000))
        return false;

    device_put_u32(EMMC_CONTROL1, c1 | C1_CLK_EN);
    // Let the card see at least 74 clock cycles at the new rate before the
    // next command. Circle waits ~2 ms here; without it a real SD card can
    // miss the first data command issued right after a clock change.
    emmc_delay_us(2000);
    return true;
}

static u64 emmc_cache_line_size(void)
{
    u64 ctr;
    asm volatile("mrs %0, ctr_el0" : "=r"(ctr));
    return 4ULL << ((ctr >> 16) & 0xF);
}

// Clean the range to the point of coherency before the controller reads it.
static void emmc_cache_clean(const void *buf, u32 bytes)
{
    u64 line = emmc_cache_line_size();
    u64 start = (u64)buf & ~(line - 1);
    u64 end = (u64)buf + bytes;

    for (u64 p = start; p < end; p += line)
        asm volatile("dc cvac, %0" : : "r"(p) : "memory");
    arch_dsb_sy();
}

// Drop any dirty/stale lines before DMA overwrites the buffer, then discard
// the lines the CPU may have prefetched while the transfer was in flight.
static void emmc_cache_clean_inval(const void *buf, u32 bytes)
{
    u64 line = emmc_cache_line_size();
    u64 start = (u64)buf & ~(line - 1);
    u64 end = (u64)buf + bytes;

    for (u64 p = start; p < end; p += line)
        asm volatile("dc civac, %0" : : "r"(p) : "memory");
    arch_dsb_sy();
}

static void emmc_cache_inval(const void *buf, u32 bytes)
{
    u64 line = emmc_cache_line_size();
    u64 start = (u64)buf & ~(line - 1);
    u64 end = (u64)buf + bytes;

    for (u64 p = start; p < end; p += line)
        asm volatile("dc ivac, %0" : : "r"(p) : "memory");
    arch_dsb_sy();
}

static bool emmc_adma_build(const void *buf, u32 bytes)
{
    u64 va = (u64)buf;
    u32 done = 0;
    u32 n = 0;

    while (done < bytes && n < ADMA2_MAX_DESC)
    {
        u64 cur = va + done;
        u32 chunk = bytes - done;
        u32 page_left = (u32)(PGSIZE - (cur & (PGSIZE - 1)));

        if (chunk > page_left)
            chunk = page_left;
        if (chunk > 0x10000U)
            chunk = 0x10000U;

        u64 pa = V2P(cur);
        if (pa > 0xFFFFFFFFULL)
            return false;

        adma_desc[n].addr = (u32)pa;
        adma_desc[n].len = (u16)(chunk == 0x10000U ? 0U : chunk);
        adma_desc[n].attr = ADMA2_VALID | ADMA2_ACT_TRAN;
        done += chunk;
        n++;
    }

    if (done != bytes || n == 0)
        return false;

    adma_desc[n - 1].attr |= ADMA2_END | ADMA2_INT;
    arch_dsb_sy();
    return true;
}

// One programmed-I/O read. Used for the reset-time warm-up transfer and as
// the DMA fallback inside emmc_read_blocks().
static bool emmc_read_pio(u32 addr, u32 count, void *buf)
{
    device_put_u32(EMMC_BLKSIZECNT, (count << 16) | SECTOR_SIZE);

    u32 cmd = (count == 1) ? CMD_READ_SINGLE : (CMD_READ_MULTI | CMD_AC12_EN);
    if (!emmc_send_cmd(cmd, addr, NULL))
        return false;

    bool aligned = (((u64)buf & 3U) == 0);

    for (u32 blk = 0; blk < count; blk++)
    {
        if (!emmc_wait_mask(EMMC_INTERRUPT, INT_READ_RDY, true, 2000000))
            return false;
        device_put_u32(EMMC_INTERRUPT, INT_READ_RDY);

        if (aligned)
        {
            u32 *dst = (u32 *)buf + blk * (SECTOR_SIZE / 4);
            for (u32 w = 0; w < SECTOR_SIZE / 4; w++)
                dst[w] = device_get_u32(EMMC_DATA);
        }
        else
        {
            u8 *dst = (u8 *)buf + blk * SECTOR_SIZE;
            for (u32 w = 0; w < SECTOR_SIZE; w += 4)
            {
                u32 word = device_get_u32(EMMC_DATA);
                dst[w + 0] = (u8)(word);
                dst[w + 1] = (u8)(word >> 8);
                dst[w + 2] = (u8)(word >> 16);
                dst[w + 3] = (u8)(word >> 24);
            }
        }
    }

    return emmc_wait_data_done(2000000);
}

static u32 emmc_scratch[128] __attribute__((aligned(64)));

static bool emmc_try_init(u64 base)
{
    emmc_base = base;
    use_adma = false;
    arch_dsb_sy();

    // Reset Host Controller and clear Host Control 2 (1.8V signalling etc.)
    device_put_u32(EMMC_CONTROL0, 0);
    device_put_u32(EMMC_CONTROL2, 0);
    device_put_u32(EMMC_CONTROL1, C1_SRST_HC);
    if (!emmc_wait_mask(EMMC_CONTROL1, C1_SRST_HC, false, 100000))
    {
        kprintf("emmc2: host reset timeout\n");
        return false;
    }

    // Power the SD interface: SD Bus Power on, 3.3V voltage select.
    u32 c0 = device_get_u32(EMMC_CONTROL0);
    device_put_u32(EMMC_CONTROL0, c0 | (0x0FU << 8));
    emmc_delay_us(2000);

    u32 caps = device_get_u32(EMMC_CAPABILITIES);
    u32 status = device_get_u32(EMMC_STATUS);
    if (!(status & (1U << 16)))
        kprintf("emmc2: card detect is not asserted (continuing)\n");

    // The BCM2711 EMMC2 base clock is normally 100 MHz. Query the firmware
    // clock manager instead of assuming 200 MHz, falling back to the SDHCI
    // capability field and then to 100 MHz.
    u32 clock_id = (base == SDHCI_EMMC2_BASE) ? 12U : 1U;
    u32 base_clock = mbox_get_clock_rate(clock_id);
    if (!base_clock)
    {
        u32 mhz = (caps >> 8) & 0xFFU;
        base_clock = mhz ? mhz * 1000000U : 100000000U;
    }

    // The EMMC/EMMC2 base clock is no faster than 200 MHz. Reject obviously
    // bogus mailbox answers instead of programming an unusable divider.
    if (base_clock < 25000000U || base_clock > 250000000U)
    {
        kprintf("emmc2: ignoring implausible base clock %u Hz\n", base_clock);
        base_clock = 100000000U;
    }

    kprintf("emmc2: base clock=%u Hz, caps=0x%x\n", base_clock, caps);
    emmc_base_clock = base_clock;
    emmc_speed_step = 0;

    // Set 400 kHz identification clock.
    u32 ident_div = emmc_clock_div(base_clock, 400000);
    if (!emmc_set_clock(ident_div))
    {
        kprintf("emmc2: clock stabilization failed\n");
        return false;
    }
    kprintf("emmc2: ident clock %u Hz (div=%u)\n",
            base_clock / (2U * (ident_div ? ident_div : 1U)), ident_div);

    device_put_u32(EMMC_IRPT_EN, 0);
    device_put_u32(EMMC_IRPT_MASK, 0xFFFFFFFFU);
    device_put_u32(EMMC_INTERRUPT, 0xFFFFFFFFU);

    // Enable ADMA2 when the controller advertises it. A 4 KB descriptor page
    // covers 32 MB of transfers (one descriptor per 4 KB page).
    if (caps & CAP_ADMA2)
    {
        if (!adma_desc)
            adma_desc = (Adma2Desc *)kalloc_dma(1);
        if (adma_desc)
        {
            u32 c0 = device_get_u32(EMMC_CONTROL0);
            device_put_u32(EMMC_CONTROL0, (c0 & ~C0_DMA_MASK) | C0_ADMA2_32);
            use_adma = true;
        }
    }
    kprintf("emmc2: caps=0x%x adma2=%s\n", caps, use_adma ? "on" : "off");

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
        device_put_u32(EMMC_CONTROL0, c0 | C0_4BIT);
    }

    if (!is_sdhc)
        emmc_send_cmd(CMD_SET_BLOCKLEN, SECTOR_SIZE, NULL);

    // Warm-up transfer at the identification clock. If this works but the
    // 25 MHz transfer does not, the problem is signal timing rather than
    // wiring. It also primes the controller's data path before FAT32 runs.
    if (emmc_read_pio(0, 1, emmc_scratch))
    {
        kprintf("emmc2: scratch read ok at 400 kHz (4-bit)\n");
    }
    else
    {
        emmc_reset_data();

        // Some cards/boards accept commands in 4-bit mode but cannot move
        // data on DAT1..3. Fall back to the single DAT0 line if that fails.
        bool one_bit = false;
        if (emmc_send_acmd(ACMD_SET_BUS_WIDTH, 0, NULL))
        {
            u32 c0 = device_get_u32(EMMC_CONTROL0);
            device_put_u32(EMMC_CONTROL0, c0 & ~C0_4BIT);
            one_bit = true;
        }

        if (one_bit && emmc_read_pio(0, 1, emmc_scratch))
            kprintf("emmc2: scratch read ok at 400 kHz (1-bit fallback)\n");
        else
        {
            kprintf("emmc2: scratch read failed at 400 kHz\n");
            emmc_reset_data();
        }
    }

    u32 data_div = emmc_clock_div(base_clock, 25000000);
    emmc_set_clock(data_div);
    kprintf("emmc2: data clock %u Hz (div=%u)\n",
            base_clock / (2U * (data_div ? data_div : 1U)), data_div);

    kprintf("emmc2: SD card ready (RCA=0x%x, %s)\n",
            card_rca, is_sdhc ? "SDHC/SDXC" : "SDSC");
    return true;
}

bool emmc_init(void)
{
#ifdef EMBEDDED_SD
    if (emmc_embedded_mode)
    {
        kprintf("emmc: using embedded payload image (%llu bytes)\n",
                (u64)(_binary_embedded_payload_end - _binary_embedded_payload_start));
        return true;
    }
#endif

    initlock(&emmc_lock, "emmc2");

    // Pi 4 uses the dedicated EMMC2 controller. Select it before the first
    // attempt so every EMMC_* register access targets that base.
    emmc_base = SDHCI_EMMC2_BASE;
    kprintf("emmc: trying EMMC2 at phys 0xFE340000\n");
    if (emmc_try_init(emmc_base))
    {
        kprintf("emmc: using EMMC2 base 0x%llx\n", emmc_base);
        return true;
    }

    // Fallback for QEMU/older boards where EMMC2 is absent.
    kprintf("emmc: EMMC2 failed, trying legacy EMMC/SDIO at phys 0xFE300000\n");
    emmc_base = SDHCI_SDIO_BASE;
    if (emmc_try_init(emmc_base))
    {
        kprintf("emmc: using legacy EMMC/SDIO base 0x%llx\n", emmc_base);
        return true;
    }

    return false;
}

bool emmc_read_blocks(u32 lba, u32 count, void *buf)
{
#ifdef EMBEDDED_SD
    if (emmc_embedded_mode)
        return emmc_read_embedded(lba, count, buf);
#endif

    if (count == 0)
        return true;

    acquire(&emmc_lock);
    bool ok = false;
    u32 addr = is_sdhc ? lba : (lba * SECTOR_SIZE);
    u32 bytes = count * SECTOR_SIZE;

    // First attempt uses ADMA2 when available. Real Pi 4 cards occasionally
    // reject the first DMA transfer after a clock/bus-width switch, so fall
    // back to programmed I/O (the path Circle uses) and then to a slower
    // clock instead of panicking.
    for (int attempt = 0; attempt < 4 && !ok; attempt++)
    {
        if (!emmc_wait_mask(EMMC_STATUS, SR_CMD_INHIBIT | SR_DAT_INHIBIT, false, 100000))
        {
            emmc_log_read_failure("wait idle before read", lba, count, false);
            if (emmc_next_speed())
                continue;
            break;
        }

        device_put_u32(EMMC_BLKSIZECNT, (count << 16) | SECTOR_SIZE);

        bool dma = (attempt == 0) && use_adma && adma_desc &&
                   emmc_adma_build(buf, bytes);

        if (dma)
        {
            u32 cmd = (count == 1) ? CMD_READ_SINGLE
                                   : (CMD_READ_MULTI | CMD_AC12_EN);
            emmc_cache_clean_inval(buf, bytes);
            device_put_u32(EMMC_ADMA_ADDR, (u32)V2P((u64)adma_desc));
            cmd |= CMD_DMA_EN;

            if (!emmc_send_cmd(cmd, addr, NULL))
            {
                emmc_log_read_failure("ADMA2 read command", lba, count, true);
                emmc_reset_data();
                use_adma = false;
                continue;
            }

            if (emmc_wait_data_done(500000))
            {
                emmc_cache_inval(buf, bytes);
                ok = true;
                break;
            }

            emmc_log_read_failure("ADMA2 read", lba, count, true);
            emmc_reset_data();
            use_adma = false;
            kprintf("emmc: ADMA2 read failed, retrying with PIO\n");
            continue;
        }

        // Programmed I/O: emmc_read_pio() issues the command itself.
        if (!emmc_read_pio(addr, count, buf))
        {
            emmc_log_read_failure("PIO read", lba, count, false);
            emmc_reset_data();

            // Some cards/controllers reject a long CMD_READ_MULTI. A
            // single-sector CMD_READ_SINGLE is the transfer that always
            // works, so degrade to it before sacrificing the bus clock.
            if (count > 1)
            {
                u32 step = is_sdhc ? 1U : SECTOR_SIZE;
                bool all = true;
                for (u32 b = 0; b < count; b++)
                {
                    if (!emmc_read_pio(addr + b * step, 1,
                                       (u8 *)buf + b * SECTOR_SIZE))
                    {
                        all = false;
                        break;
                    }
                }
                if (all)
                {
                    ok = true;
                    break;
                }
                emmc_reset_data();
            }

            if (emmc_next_speed())
                continue;
            break;
        }

        ok = true;
    }

    if (ok)
        device_put_u32(EMMC_INTERRUPT, 0xFFFFFFFFU);

    release(&emmc_lock);
    return ok;
}

bool emmc_write_blocks(u32 lba, u32 count, const void *buf)
{
#ifdef EMBEDDED_SD
    if (emmc_embedded_mode)
        return false; // embedded payload is read-only
#endif

    if (count == 0)
        return true;

    acquire(&emmc_lock);
    bool ok = false;
    u32 addr = is_sdhc ? lba : (lba * SECTOR_SIZE);
    u32 bytes = count * SECTOR_SIZE;

    if (!emmc_wait_mask(EMMC_STATUS, SR_CMD_INHIBIT | SR_DAT_INHIBIT, false, 100000))
        goto out;

    device_put_u32(EMMC_BLKSIZECNT, (count << 16) | SECTOR_SIZE);

    bool dma = use_adma && adma_desc && emmc_adma_build(buf, bytes);
    u32 cmd = (count == 1) ? CMD_WRITE_SINGLE : (CMD_WRITE_MULTI | CMD_AC12_EN);

    if (dma)
    {
        emmc_cache_clean(buf, bytes);
        device_put_u32(EMMC_ADMA_ADDR, (u32)V2P((u64)adma_desc));
        cmd |= CMD_DMA_EN;
    }

    if (!emmc_send_cmd(cmd, addr, NULL))
        goto out;

    if (dma)
    {
        if (!emmc_wait_data_done(500000))
            goto out;
    }
    else
    {
        bool aligned = (((u64)buf & 3U) == 0);

        for (u32 blk = 0; blk < count; blk++)
        {
            if (!emmc_wait_mask(EMMC_INTERRUPT, INT_WRITE_RDY, true, 200000))
                goto out;
            device_put_u32(EMMC_INTERRUPT, INT_WRITE_RDY);

            if (aligned)
            {
                const u32 *src = (const u32 *)buf + blk * (SECTOR_SIZE / 4);
                for (u32 w = 0; w < SECTOR_SIZE / 4; w++)
                    device_put_u32(EMMC_DATA, src[w]);
            }
            else
            {
                const u8 *p = (const u8 *)buf + blk * SECTOR_SIZE;
                for (u32 w = 0; w < SECTOR_SIZE; w += 4)
                {
                    u32 word = (u32)p[w + 0] |
                               ((u32)p[w + 1] << 8) |
                               ((u32)p[w + 2] << 16) |
                               ((u32)p[w + 3] << 24);
                    device_put_u32(EMMC_DATA, word);
                }
            }
        }

        if (!emmc_wait_data_done(200000))
            goto out;
    }

    device_put_u32(EMMC_INTERRUPT, 0xFFFFFFFFU);
    ok = true;

out:
    release(&emmc_lock);
    return ok;
}
