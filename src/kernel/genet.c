#include "genet.h"

#include "aarch64.h"
#include "kalloc.h"
#include "mbox.h"
#include "printf.h"
#include "string.h"
#include "vm.h"

// GENET register blocks (high peripheral alias of 0x7D580000).
#define GENET_BASE P2V(0xFD580000ULL)

#define G_SYS_REV 0x0000
#define G_SYS_PORT 0x0004
#define G_SYS_RBUF_FLUSH 0x0008
#define G_EXT_RGMII 0x008C
#define G_INTRL2_0 0x0200
#define G_INTRL2_1 0x0240
#define G_RBUF 0x0300
#define G_TBUF 0x0600
#define G_UMAC 0x0800
#define G_RDMA 0x2000
#define G_TDMA 0x4000
#define G_HFB 0x8000
#define G_HFB_REG 0xFC00

#define GR(off) device_get_u32(GENET_BASE + (off))
#define GW(off, val) device_put_u32(GENET_BASE + (off), (val))

// UMAC registers.
#define UMAC_CMD 0x0008
#define UMAC_MAC0 0x000C
#define UMAC_MAC1 0x0010
#define UMAC_MAX_FRAME 0x0014
#define UMAC_MIB_CTRL 0x0580
#define UMAC_TX_FLUSH 0x0334
#define UMAC_MDIO_CMD 0x0614
#define UMAC_MDF_CTRL 0x0650
#define RBUF_CTRL 0x0000
#define RBUF_64B_EN (1U << 0)
#define RBUF_CHK_CTRL 0x0014
#define RBUF_RXCHK_EN (1U << 0)
#define RBUF_SKIP_FCS (1U << 4)
#define RBUF_L3_PARSE_DIS (1U << 5)
#define RBUF_TBUF_SIZE 0x00B4
#define TBUF_CTRL 0x0000
#define TBUF_64B_EN (1U << 0)

// Hardware filter block (HFB), GENET v3+.
#define HFB_CTRL 0x00
#define HFB_FLT_ENABLE_V3PLUS 0x04
#define HFB_FLT_LEN_V3PLUS 0x1C
#define HFB_FILTER_CNT 48U
#define HFB_FILTER_SIZE 128U

#define CMD_TX_EN (1U << 0)
#define CMD_RX_EN (1U << 1)
#define CMD_SPEED_SHIFT 2
#define CMD_SPEED_MASK 3U
#define CMD_PROMISC (1U << 4)
#define CMD_PAD_EN (1U << 5)
#define CMD_CRC_FWD (1U << 6)
#define CMD_RX_PAUSE_IGNORE (1U << 8)
#define CMD_HD_EN (1U << 10)
#define CMD_SW_RESET (1U << 13)
#define CMD_LCL_LOOP_EN (1U << 15)
#define CMD_TX_PAUSE_IGNORE (1U << 28)
#define CMD_TX_RX_EN (1U << 29)

#define UMAC_SPEED_10 0U
#define UMAC_SPEED_100 1U
#define UMAC_SPEED_1000 2U

#define MIB_RESET_RX (1U << 0)
#define MIB_RESET_RUNT (1U << 1)
#define MIB_RESET_TX (1U << 2)

#define RBUF_ALIGN_2B (1U << 1)

#define MDIO_START_BUSY (1U << 29)
#define MDIO_READ_FAIL (1U << 28)
#define MDIO_RD (2U << 26)
#define MDIO_WR (1U << 26)
#define MDIO_PMD_SHIFT 21
#define MDIO_REG_SHIFT 16

#define RGMII_LINK (1U << 4)
#define OOB_DISABLE (1U << 5)
#define RGMII_MODE_EN (1U << 6)
#define ID_MODE_DIS (1U << 16)

// DMA blocks: 256 descriptors (3 words each) precede the ring registers.
#define DMA_DESC_SIZE 12U
#define DMA_DESC_WORDS 3U
#define TDMA_DESC_BASE G_TDMA
#define RDMA_DESC_BASE G_RDMA
#define TDMA_REG_BASE (G_TDMA + 256U * DMA_DESC_SIZE)
#define RDMA_REG_BASE (G_RDMA + 256U * DMA_DESC_SIZE)
#define DMA_RING_SIZE 0x40U
#define DMA_RINGS_SIZE (DMA_RING_SIZE * 17U)

#define TDMA_G(r) (TDMA_REG_BASE + DMA_RINGS_SIZE + dma_global_regs[r])
#define RDMA_G(r) (RDMA_REG_BASE + DMA_RINGS_SIZE + dma_global_regs[r])
#define TDMA_R(ring, r) (TDMA_REG_BASE + DMA_RING_SIZE * (ring) + dma_ring_regs[r])
#define RDMA_R(ring, r) (RDMA_REG_BASE + DMA_RING_SIZE * (ring) + dma_ring_regs[r])

#define DMA_RING_CFG 0
#define DMA_CTRL 1
#define DMA_STATUS 2
#define DMA_SCB_BURST_SIZE 3
#define DMA_ARB_CTRL 4
#define DMA_PRIORITY_0 5
#define DMA_PRIORITY_1 6
#define DMA_PRIORITY_2 7

#define RING_READ_PTR 0
#define RING_READ_PTR_HI 1
#define RING_CONS_INDEX 2
#define RING_PROD_INDEX 3
#define RING_BUF_SIZE 4
#define RING_START_ADDR 5
#define RING_START_ADDR_HI 6
#define RING_END_ADDR 7
#define RING_END_ADDR_HI 8
#define RING_MBUF_DONE 9
#define RING_FLOW_PERIOD 10
#define RING_WRITE_PTR 11
#define RING_WRITE_PTR_HI 12

// RX and TX swap the meaning of the index registers.
#define RDMA_PROD_INDEX 2
#define RDMA_CONS_INDEX 3

#define DMA_EN (1U << 0)
#define DMA_DISABLED (1U << 0)
#define DMA_RING_BUF_EN_SHIFT 1
#define DMA_INDEX2RING_0 0x70U
#define DMA_MAX_BURST_LENGTH 8U
#define DMA_BUFLENGTH_SHIFT 16
#define DMA_QTAG_MASK 0x3FU
#define DMA_TX_QTAG_SHIFT 7
#define DMA_TX_APPEND_CRC 0x0040U
#define DMA_SOP 0x2000U
#define DMA_EOP 0x4000U
#define DMA_OWN 0x8000U

#define RX_BUF_LENGTH 2048U
#define RX_BD_COUNT 256U
#define TX_BD_COUNT 128U
#define TX_BD_START 128U
#define ENET_MAX_MTU_SIZE 1536U
#define MAX_FRAME 2048U
#define ETH_ZLEN 60U

static const u8 dma_global_regs[] = {
    0x00, 0x04, 0x08, 0x0C, 0x2C, 0x30, 0x34, 0x38,
};

static const u8 dma_ring_regs[] = {
    0x00, 0x04, 0x08, 0x0C, 0x10, 0x14, 0x18, 0x1C,
    0x20, 0x24, 0x28, 0x2C, 0x30,
};

static bool inited;
static bool link_up;
static bool crc_fwd;
static u32 phy_speed;
static u32 phy_duplex;
static u32 phy_pause;
static u32 u64_freq;

static u8 mac[6];
static u8 *rx_buf[RX_BD_COUNT];
static u32 rx_cons;
static u8 *tx_buf;
static u32 tx_index;
static u32 stat_tx_ok;
static u32 stat_tx_err;
static u32 stat_rx_ok;
static u32 stat_rx_bad;

// MAC loopback self-test results (see loopback_test()).
static u32 loop_tx;
static u32 loop_rx;
static u32 loop_len;
static bool loop_done;
static void loopback_test(void);

// Compile-time stamp so the running kernel can be identified from the shell.
static const char build_stamp[] = __DATE__ " " __TIME__;

static void genet_udelay(u32 us)
{
    u64 start = get_timestamp();
    u64 ticks = (u64_freq / 1000000ULL) * us;
    while (get_timestamp() - start < ticks)
        arch_yield();
}

static u32 mdio_read(u32 reg)
{
    u32 cmd = MDIO_RD | (1U << MDIO_PMD_SHIFT) | (reg << MDIO_REG_SHIFT);
    GW(G_UMAC + UMAC_MDIO_CMD, cmd);
    GW(G_UMAC + UMAC_MDIO_CMD, cmd | MDIO_START_BUSY);

    for (u32 i = 0; i < 100000; i++)
    {
        if (!(GR(G_UMAC + UMAC_MDIO_CMD) & MDIO_START_BUSY))
            break;
        genet_udelay(1);
    }

    u32 v = GR(G_UMAC + UMAC_MDIO_CMD);
    if (v & (MDIO_START_BUSY | MDIO_READ_FAIL))
        return 0xFFFFFFFFU;
    return v & 0xFFFFU;
}

static void dma_desc_set_addr(u64 desc, u64 pa)
{
    device_put_u32(desc + 4, (u32)pa);
    device_put_u32(desc + 8, (u32)(pa >> 32));
}

static void reset_umac(void)
{
    GW(G_SYS_RBUF_FLUSH, 0);
    genet_udelay(10);
    GW(G_UMAC + UMAC_CMD, 0);
    GW(G_UMAC + UMAC_CMD, CMD_SW_RESET | CMD_LCL_LOOP_EN);
    genet_udelay(2);
    GW(G_UMAC + UMAC_CMD, 0);
}

static void umac_reset2(void)
{
    u32 reg = GR(G_SYS_RBUF_FLUSH);
    GW(G_SYS_RBUF_FLUSH, reg | (1U << 1));
    genet_udelay(10);
    GW(G_SYS_RBUF_FLUSH, reg & ~(1U << 1));
    genet_udelay(10);
}

static void init_umac(void)
{
    reset_umac();

    GW(G_UMAC + UMAC_MIB_CTRL, MIB_RESET_RX | MIB_RESET_TX | MIB_RESET_RUNT);
    GW(G_UMAC + UMAC_MIB_CTRL, 0);
    GW(G_UMAC + UMAC_MAX_FRAME, ENET_MAX_MTU_SIZE);

    u32 reg = GR(G_RBUF + RBUF_CTRL);
    reg |= RBUF_ALIGN_2B | RBUF_64B_EN; // 64-byte RSB + 2-byte alignment pad
    GW(G_RBUF + RBUF_CTRL, reg);
    GW(G_RBUF + RBUF_TBUF_SIZE, 1);

    // Match Linux: enable receive checksum/status handling and make the
    // checksum engine skip the forwarded FCS when UniMAC forwards it.
    u32 chk = GR(G_RBUF + RBUF_CHK_CTRL);
    chk |= RBUF_RXCHK_EN | RBUF_L3_PARSE_DIS;
    if (GR(G_UMAC + UMAC_CMD) & CMD_CRC_FWD)
        chk |= RBUF_SKIP_FCS;
    else
        chk &= ~RBUF_SKIP_FCS;
    GW(G_RBUF + RBUF_CHK_CTRL, chk);

    // Enable the 64-byte Transmit Status Block at the start of TX buffers.
    reg = GR(G_TBUF + TBUF_CTRL);
    reg |= TBUF_64B_EN;
    GW(G_TBUF + TBUF_CTRL, reg);

    // No individual MAC-address filters; promiscuous mode handles receive.
    GW(G_UMAC + UMAC_MDF_CTRL, 0);

    // Mask both GENET interrupt blocks; the driver polls.
    GW(G_INTRL2_0 + 0x10, 0xFFFFFFFFU);
    GW(G_INTRL2_0 + 0x08, 0xFFFFFFFFU);
    GW(G_INTRL2_1 + 0x10, 0xFFFFFFFFU);
    GW(G_INTRL2_1 + 0x08, 0xFFFFFFFFU);
}

// Clear the hardware filter block so only the default descriptor ring (16)
// receives traffic. The driver runs the MAC in promiscuous mode.
static void hfb_init(void)
{
    GW(G_HFB_REG + HFB_CTRL, 0);
    GW(G_HFB_REG + HFB_FLT_ENABLE_V3PLUS, 0);
    GW(G_HFB_REG + HFB_FLT_ENABLE_V3PLUS + 4, 0);

    for (u32 i = 0; i < 8; i++)
        GW(RDMA_REG_BASE + DMA_RINGS_SIZE + DMA_INDEX2RING_0 + i * 4, 0);

    for (u32 i = 0; i < HFB_FILTER_CNT / 4; i++)
        GW(G_HFB_REG + HFB_FLT_LEN_V3PLUS + i * 4, 0);

    for (u32 i = 0; i < HFB_FILTER_CNT * HFB_FILTER_SIZE; i++)
        GW(G_HFB + i * 4, 0);
}

static bool get_mac(void)
{
    if (mbox_get_mac(mac))
    {
        bool zero = true;
        bool bcast = true;
        for (u32 i = 0; i < 6; i++)
        {
            if (mac[i])
                zero = false;
            if (mac[i] != 0xFF)
                bcast = false;
        }
        // A firmware MAC with the multicast bit set cannot be used as a
        // station address. Clear the bit and keep the rest of the address
        // rather than discarding a valid Raspberry Pi OUI.
        if (mac[0] & 1)
            mac[0] &= (u8)~1U;
        if (!zero && !bcast)
            return true;
    }

    // Locally administered fallback.
    mac[0] = 0x02;
    mac[1] = 0x00;
    mac[2] = 0x00;
    mac[3] = 0x00;
    mac[4] = 0x00;
    mac[5] = 0x02;
    return false;
}

static void set_hw_addr(void)
{
    GW(G_UMAC + UMAC_MAC0,
       ((u32)mac[0] << 24) | ((u32)mac[1] << 16) |
       ((u32)mac[2] << 8) | mac[3]);
    GW(G_UMAC + UMAC_MAC1,
       ((u32)mac[4] << 8) | mac[5]);
}

static u32 dma_disable(void)
{
    u32 en = (1U << (16 + DMA_RING_BUF_EN_SHIFT)) | DMA_EN;
    u32 tx_en = en | (0xFU << DMA_RING_BUF_EN_SHIFT);

    u32 v = GR(TDMA_G(DMA_CTRL));
    GW(TDMA_G(DMA_CTRL), v & ~tx_en);
    v = GR(RDMA_G(DMA_CTRL));
    GW(RDMA_G(DMA_CTRL), v & ~en);

    for (u32 i = 0; i < 1000; i++)
    {
        if ((GR(TDMA_G(DMA_STATUS)) & DMA_DISABLED) &&
            (GR(RDMA_G(DMA_STATUS)) & DMA_DISABLED))
            break;
        genet_udelay(1);
    }

    GW(G_UMAC + UMAC_TX_FLUSH, 1);
    genet_udelay(10);
    GW(G_UMAC + UMAC_TX_FLUSH, 0);

    u32 flush = GR(G_SYS_RBUF_FLUSH);
    GW(G_SYS_RBUF_FLUSH, flush | 1U);
    genet_udelay(10);
    GW(G_SYS_RBUF_FLUSH, flush & ~1U);
    genet_udelay(10);

    return en;
}

static void enable_dma(u32 ctrl)
{
    u32 v = GR(RDMA_G(DMA_CTRL));
    GW(RDMA_G(DMA_CTRL), v | ctrl);
    v = GR(TDMA_G(DMA_CTRL));
    GW(TDMA_G(DMA_CTRL), v | ctrl);
}

static void tx_ring_init(u32 ring, u32 size, u32 start, u32 end)
{
    // Rate control is only configured for the priority rings, not ring 16.
    u32 flow_period = (ring == 16) ? 0 : (ENET_MAX_MTU_SIZE << 16);
    GW(TDMA_R(ring, RING_PROD_INDEX), 0);
    GW(TDMA_R(ring, RING_CONS_INDEX), 0);
    GW(TDMA_R(ring, RING_MBUF_DONE), 10);
    GW(TDMA_R(ring, RING_FLOW_PERIOD), flow_period);
    GW(TDMA_R(ring, RING_BUF_SIZE), (size << 16) | RX_BUF_LENGTH);
    GW(TDMA_R(ring, RING_START_ADDR), start * DMA_DESC_WORDS);
    GW(TDMA_R(ring, RING_READ_PTR), start * DMA_DESC_WORDS);
    GW(TDMA_R(ring, RING_WRITE_PTR), start * DMA_DESC_WORDS);
    GW(TDMA_R(ring, RING_END_ADDR), end * DMA_DESC_WORDS - 1);
}

static bool init_tx(void)
{
    tx_buf = kalloc_dma(1);
    if (!tx_buf)
        return false;

    u32 ctrl = GR(TDMA_G(DMA_CTRL));
    u32 was_enabled = ctrl & DMA_EN;
    GW(TDMA_G(DMA_CTRL), ctrl & ~DMA_EN);
    GW(TDMA_G(DMA_SCB_BURST_SIZE), DMA_MAX_BURST_LENGTH);
    GW(TDMA_G(DMA_ARB_CTRL), 2); // strict priority

    u32 prio[3] = {0, 0, 0};
    u32 ring_cfg = 0;
    u32 dma_ctrl = 0;

    // Four 32-descriptor priority rings.
    for (u32 i = 0; i < 4; i++)
    {
        tx_ring_init(i, 32, i * 32, (i + 1) * 32);
        ring_cfg |= 1U << i;
        dma_ctrl |= 1U << (i + DMA_RING_BUF_EN_SHIFT);
        prio[i / 6] |= (i << ((i % 6) * 5));
    }

    // Default ring 16: the one the driver actually transmits on.
    tx_ring_init(16, TX_BD_COUNT, TX_BD_START, TX_BD_START + TX_BD_COUNT);
    ring_cfg |= 1U << 16;
    dma_ctrl |= 1U << (16 + DMA_RING_BUF_EN_SHIFT);
    prio[16 / 6] |= (4U << ((16 % 6) * 5));

    GW(TDMA_G(DMA_PRIORITY_0), prio[0]);
    GW(TDMA_G(DMA_PRIORITY_1), prio[1]);
    GW(TDMA_G(DMA_PRIORITY_2), prio[2]);
    GW(TDMA_G(DMA_RING_CFG), ring_cfg);
    GW(TDMA_G(DMA_CTRL), dma_ctrl | (was_enabled ? DMA_EN : 0));

    tx_index = 0;
    return true;
}

static bool init_rx(void)
{
    u32 ctrl = GR(RDMA_G(DMA_CTRL));
    u32 was_enabled = ctrl & DMA_EN;
    GW(RDMA_G(DMA_CTRL), ctrl & ~DMA_EN);
    GW(RDMA_G(DMA_SCB_BURST_SIZE), DMA_MAX_BURST_LENGTH);

    for (u32 i = 0; i < RX_BD_COUNT; i++)
    {
        rx_buf[i] = kalloc_dma(1);
        if (!rx_buf[i])
        {
            for (u32 j = 0; j < i; j++)
            {
                kfree(rx_buf[j]);
                rx_buf[j] = NULL;
            }
            return false;
        }
        u64 desc = GENET_BASE + RDMA_DESC_BASE + i * DMA_DESC_SIZE;
        // Match Linux: descriptor word 0 is cleared before the buffer address
        // is installed. Stale firmware values here can confuse the RX DMA.
        device_put_u32(desc + 0, 0);
        dma_desc_set_addr(desc, V2P((u64)rx_buf[i]));
    }

    GW(RDMA_R(16, RDMA_PROD_INDEX), 0);
    GW(RDMA_R(16, RDMA_CONS_INDEX), 0);
    GW(RDMA_R(16, RING_BUF_SIZE), (RX_BD_COUNT << 16) | RX_BUF_LENGTH);
    GW(RDMA_R(16, RING_FLOW_PERIOD), (5U << 16) | (RX_BD_COUNT >> 4));
    GW(RDMA_R(16, RING_START_ADDR), 0);
    GW(RDMA_R(16, RING_WRITE_PTR), 0);
    GW(RDMA_R(16, RING_READ_PTR), 0);
    GW(RDMA_R(16, RING_END_ADDR), RX_BD_COUNT * DMA_DESC_WORDS - 1);

    GW(RDMA_G(DMA_RING_CFG), 1U << 16);
    GW(RDMA_G(DMA_CTRL),
       (was_enabled ? DMA_EN : 0) |
       (1U << (16 + DMA_RING_BUF_EN_SHIFT)));

    rx_cons = 0;
    return true;
}

static void phy_status(void)
{
    u32 bmsr = mdio_read(0x01);
    if (bmsr == 0xFFFFFFFFU || !(bmsr & 0x0004))
    {
        link_up = false;
        return;
    }
    link_up = true;

    u32 lpagb = mdio_read(0x0A);
    u32 ctrl1000 = mdio_read(0x09);
    u32 lpa = mdio_read(0x05);
    u32 adv = mdio_read(0x04);
    if (lpagb == 0xFFFFFFFFU || ctrl1000 == 0xFFFFFFFFU ||
        lpa == 0xFFFFFFFFU || adv == 0xFFFFFFFFU)
        return;

    u32 common_gb = lpagb & (ctrl1000 << 2);
    u32 common = lpa & adv;

    phy_speed = 10;
    phy_duplex = 0;
    phy_pause = 0;

    if (common_gb & (0x0800 | 0x0400))
    {
        phy_speed = 1000;
        if (common_gb & 0x0800)
            phy_duplex = 1;
    }
    else if (common & (0x0100 | 0x0080))
    {
        phy_speed = 100;
        if (common & 0x0100)
            phy_duplex = 1;
    }
    else if (common & 0x0040)
    {
        phy_duplex = 1;
    }

    if (phy_duplex && (lpa & 0x0400))
        phy_pause = 1;
}

static void mii_setup(void)
{
    if (!link_up)
        return;

    u32 bits;
    if (phy_speed == 1000)
        bits = UMAC_SPEED_1000;
    else if (phy_speed == 100)
        bits = UMAC_SPEED_100;
    else
        bits = UMAC_SPEED_10;
    bits <<= CMD_SPEED_SHIFT;

    if (!phy_duplex)
        bits |= CMD_HD_EN;
    if (!phy_pause)
        bits |= CMD_RX_PAUSE_IGNORE | CMD_TX_PAUSE_IGNORE;

    u32 reg = GR(G_EXT_RGMII);
    reg &= ~OOB_DISABLE;
    reg |= RGMII_LINK;
    GW(G_EXT_RGMII, reg);

    reg = GR(G_UMAC + UMAC_CMD);
    reg &= ~((CMD_SPEED_MASK << CMD_SPEED_SHIFT) | CMD_HD_EN |
             CMD_RX_PAUSE_IGNORE | CMD_TX_PAUSE_IGNORE);
    reg |= bits;
    GW(G_UMAC + UMAC_CMD, reg);
}

static void mii_config(void)
{
    GW(G_SYS_PORT, 3); // PORT_MODE_EXT_GPHY

    u32 reg = GR(G_EXT_RGMII);
    reg |= RGMII_MODE_EN | ID_MODE_DIS;
    GW(G_EXT_RGMII, reg);
}

static void mii_probe(void)
{
    // Dummy read works around the integrated PHY's first-transaction issue.
    (void)mdio_read(0x01);
    phy_status();
    mii_setup();
    mii_config();
}

static void umac_enable(u32 mask)
{
    u32 reg = GR(G_UMAC + UMAC_CMD);
    reg |= mask;
    GW(G_UMAC + UMAC_CMD, reg);
}

bool genet_init(void)
{
    if (inited)
        return true;

    u64_freq = get_clock_frequency();
    if (!u64_freq)
        u64_freq = 54000000ULL;

    u32 rev = GR(G_SYS_REV);
    u32 major = (rev >> 24) & 0xF;
    u32 ver = (major == 6) ? 5 : (major == 5) ? 4 : (major == 0) ? 1 : major;
    if (ver != 5)
    {
        kprintf("genet: unsupported revision 0x%x\n", rev);
        return false;
    }

    reset_umac();
    umac_reset2();
    init_umac();

    u32 cmd = GR(G_UMAC + UMAC_CMD);
    crc_fwd = (cmd & CMD_CRC_FWD) != 0;

    if (!get_mac())
        kprintf("genet: no MAC from firmware, using fallback\n");
    kprintf("genet: MAC %x:%x:%x:%x:%x:%x\n",
            mac[0], mac[1], mac[2], mac[3], mac[4], mac[5]);
    set_hw_addr();

    u32 ctrl = dma_disable();
    if (!init_rx())
    {
        kprintf("genet: RX allocation failed\n");
        return false;
    }
    if (!init_tx())
    {
        for (u32 i = 0; i < RX_BD_COUNT; i++)
        {
            kfree(rx_buf[i]);
            rx_buf[i] = NULL;
        }
        kprintf("genet: TX allocation failed\n");
        return false;
    }
    enable_dma(ctrl);
    hfb_init();

    mii_probe();

    umac_enable(CMD_TX_EN | CMD_RX_EN | CMD_PROMISC | CMD_PAD_EN);

    inited = true;
    genet_update_link();
    loopback_test();
    kprintf("genet: ready [%s] link=%u speed=%u duplex=%u loop=%u/%u\n",
            build_stamp, link_up ? 1 : 0, phy_speed, phy_duplex, loop_tx, loop_rx);
    return true;
}

bool genet_is_ready(void)
{
    return inited;
}

void genet_update_link(void)
{
    if (!inited)
        return;

    static u64 last;
    u64 now = get_timestamp();
    if (last && (now - last) < u64_freq / 2)
        return;
    last = now;

    phy_status();
    mii_setup();
}

bool genet_link_up(void)
{
    genet_update_link();
    if (link_up)
        loopback_test();
    return inited && link_up;
}

void genet_get_link(u32 *speed, u32 *duplex)
{
    if (speed)
        *speed = phy_speed;
    if (duplex)
        *duplex = phy_duplex;
}

void genet_get_mac(u8 out[6])
{
    for (u32 i = 0; i < 6; i++)
        out[i] = mac[i];
}

void genet_get_stats(u32 *tx_ok, u32 *tx_err, u32 *rx_ok, u32 *rx_bad)
{
    if (tx_ok)
        *tx_ok = stat_tx_ok;
    if (tx_err)
        *tx_err = stat_tx_err;
    if (rx_ok)
        *rx_ok = stat_rx_ok;
    if (rx_bad)
        *rx_bad = stat_rx_bad;
}

const char *genet_build(void)
{
    return build_stamp;
}

void genet_get_dma(u32 *tprod, u32 *tcons, u32 *rprod, u32 *rcons,
                   u32 *tctrl, u32 *tstat, u32 *rctrl, u32 *rstat)
{
    if (tprod)
        *tprod = GR(TDMA_R(16, RING_PROD_INDEX)) & 0xFFFF;
    if (tcons)
        *tcons = GR(TDMA_R(16, RING_CONS_INDEX)) & 0xFFFF;
    if (rprod)
        *rprod = GR(RDMA_R(16, RDMA_PROD_INDEX)) & 0xFFFF;
    if (rcons)
        *rcons = GR(RDMA_R(16, RDMA_CONS_INDEX)) & 0xFFFF;
    if (tctrl)
        *tctrl = GR(TDMA_G(DMA_CTRL));
    if (tstat)
        *tstat = GR(TDMA_G(DMA_STATUS));
    if (rctrl)
        *rctrl = GR(RDMA_G(DMA_CTRL));
    if (rstat)
        *rstat = GR(RDMA_G(DMA_STATUS));
}

// Extra RX state used to tell "frames never reach the MAC" apart from
// "MAC receives but the RX DMA ring is misconfigured".
void genet_get_rxdbg(u32 *umac, u32 *rbuf, u32 *rcfg, u32 *rsz,
                     u32 *st, u32 *en, u32 *mibpkt, u32 *bca,
                     u32 *pok, u32 *ovfl, u32 *err, u32 *rxd0)
{
    if (umac)
        *umac = GR(G_UMAC + UMAC_CMD);
    if (rbuf)
        *rbuf = GR(G_RBUF + RBUF_CTRL);
    if (rcfg)
        *rcfg = GR(RDMA_G(DMA_RING_CFG));
    if (rsz)
        *rsz = GR(RDMA_R(16, RING_BUF_SIZE));
    if (st)
        *st = GR(RDMA_R(16, RING_START_ADDR));
    if (en)
        *en = GR(RDMA_R(16, RING_END_ADDR));
    if (mibpkt)
        *mibpkt = GR(G_UMAC + 0x428); // UMAC MIB RX packet count
    if (bca)
        *bca = GR(G_UMAC + 0x434); // UMAC MIB RX broadcast count
    if (pok)
        *pok = GR(G_UMAC + 0x464); // UMAC MIB RX good packet count
    if (ovfl)
        *ovfl = GR(G_RBUF + 0x94); // RBUF overflow count (v3+)
    if (err)
        *err = GR(G_RBUF + 0x98); // RBUF error count (v3+)
    if (rxd0)
        *rxd0 = device_get_u32(GENET_BASE + RDMA_DESC_BASE);
}

// ------------------------------------------------------------- loopback test
//
// Internal (MAC level) loopback: the transmitter output is fed straight back
// into the receiver, bypassing the PHY. If the looped frame is seen, the
// UMAC RBUF and the RX DMA ring are working and the fault is external
// (PHY/RGMII/cable/switch). If not, the RX path inside GENET is at fault.

static void loopback_test(void)
{
    if (loop_done || !inited || !link_up)
        return;
    loop_done = true;

    u32 cmd = GR(G_UMAC + UMAC_CMD);
    GW(G_UMAC + UMAC_CMD, cmd | CMD_LCL_LOOP_EN);
    arch_dsb_sy();
    genet_udelay(200);

    // 42-byte ARP probe: broadcast destination, own source address.
    u8 frame[42];
    memset(frame, 0, sizeof(frame));
    memset(frame, 0xFF, 6);
    memcpy(frame + 6, mac, 6);
    frame[12] = 0x08;
    frame[13] = 0x06;
    u8 *a = frame + 14;
    a[0] = 0;
    a[1] = 1; // Ethernet
    a[2] = 0x08;
    a[3] = 0; // IPv4
    a[4] = 6;
    a[5] = 4;
    a[6] = 0;
    a[7] = 1; // request
    memcpy(a + 8, mac, 6);

    loop_tx = genet_send(frame, sizeof(frame)) ? 1 : 0;

    u8 tmp[64];
    loop_rx = 0;
    loop_len = 0;
    for (u32 i = 0; i < 200; i++)
    {
        int n = genet_recv(tmp, sizeof(tmp));
        if (n > 0)
        {
            loop_rx = 1;
            loop_len = (u32)n;
            break;
        }
        genet_udelay(500);
    }

    GW(G_UMAC + UMAC_CMD, GR(G_UMAC + UMAC_CMD) & ~CMD_LCL_LOOP_EN);
    arch_dsb_sy();
    genet_udelay(200);
}

void genet_get_loop(u32 *tx, u32 *rx, u32 *len)
{
    if (tx)
        *tx = loop_tx;
    if (rx)
        *rx = loop_rx;
    if (len)
        *len = loop_len;
}

// Read-only PHY status, to tell a MAC-side problem from a PHY/RGMII one.
void genet_get_phy(u32 *bmcr, u32 *bmsr, u32 *adv, u32 *lpa, u32 *c1000,
                   u32 *s1000)
{
    if (bmcr)
        *bmcr = mdio_read(0x00);
    if (bmsr)
        *bmsr = mdio_read(0x01);
    if (adv)
        *adv = mdio_read(0x04);
    if (lpa)
        *lpa = mdio_read(0x05);
    if (c1000)
        *c1000 = mdio_read(0x09);
    if (s1000)
        *s1000 = mdio_read(0x0A);
}

// Recover from a TX descriptor that never completed. The timed-out
// descriptor still points at tx_buf, so the buffer must not be reused while
// the hardware could still be reading it. Stop the TX DMA engines and wait
// for them to acknowledge the stop; only then recycle tx_buf and reset the
// TX rings/indices.
static bool tx_dma_reset(void)
{
    u32 ctrl = GR(TDMA_G(DMA_CTRL));
    u32 tx_mask = DMA_EN | (0xFU << DMA_RING_BUF_EN_SHIFT) |
                  (1U << (16 + DMA_RING_BUF_EN_SHIFT));

    GW(TDMA_G(DMA_CTRL), ctrl & ~tx_mask);
    arch_dsb_sy();

    bool stopped = false;
    for (u32 i = 0; i < 1000; i++)
    {
        if (GR(TDMA_G(DMA_STATUS)) & DMA_DISABLED)
        {
            stopped = true;
            break;
        }
        genet_udelay(1);
    }

    if (!stopped)
    {
        // Hardware may still own the old buffer; allocate a fresh one and
        // leave the old page untouched rather than corrupting an in-flight
        // descriptor.
        u8 *fresh = kalloc_dma(1);
        if (!fresh)
        {
            tx_buf = NULL;
            return false;
        }
        tx_buf = fresh;
    }

    GW(G_UMAC + UMAC_TX_FLUSH, 1);
    genet_udelay(10);
    GW(G_UMAC + UMAC_TX_FLUSH, 0);

    for (u32 i = 0; i < 4; i++)
        tx_ring_init(i, 32, i * 32, (i + 1) * 32);
    tx_ring_init(16, TX_BD_COUNT, TX_BD_START, TX_BD_START + TX_BD_COUNT);
    tx_index = 0;

    u32 ring_cfg = GR(TDMA_G(DMA_RING_CFG));
    ring_cfg |= 0xFU | (1U << 16);
    GW(TDMA_G(DMA_RING_CFG), ring_cfg);

    u32 new_ctrl = (0xFU << DMA_RING_BUF_EN_SHIFT) |
                   (1U << (16 + DMA_RING_BUF_EN_SHIFT));
    GW(TDMA_G(DMA_CTRL), new_ctrl);
    arch_dsb_sy();
    GW(TDMA_G(DMA_CTRL), new_ctrl | DMA_EN);
    arch_dsb_sy();
    return true;
}

bool genet_send(const void *data, u32 len)
{
    if (!inited || !tx_buf || len == 0 || len > MAX_FRAME)
    {
        stat_tx_err++;
        return false;
    }

    // GENET TX buffers begin with a 64-byte Transmit Status Block.
    u8 *frame = tx_buf + 64;
    memset(tx_buf, 0, 64);
    memcpy(frame, data, len);
    if (len < ETH_ZLEN)
    {
        memset(frame + len, 0, ETH_ZLEN - len);
        len = ETH_ZLEN;
    }
    u32 total = len + 64;

    u32 slot = tx_index & (TX_BD_COUNT - 1);
    u64 desc = GENET_BASE + TDMA_DESC_BASE + (TX_BD_START + slot) * DMA_DESC_SIZE;
    dma_desc_set_addr(desc, V2P((u64)tx_buf));
    device_put_u32(desc + 0,
                   (total << DMA_BUFLENGTH_SHIFT) |
                   (DMA_QTAG_MASK << DMA_TX_QTAG_SHIFT) |
                   DMA_TX_APPEND_CRC | DMA_SOP | DMA_EOP);
    arch_dsb_sy();

    // Producer index space is 16 bits; the upper half carries discard counts.
    tx_index = (tx_index + 1) & 0xFFFF;
    GW(TDMA_R(16, RING_PROD_INDEX), tx_index);
    arch_dsb_sy();

    u64 start = get_timestamp();
    u64 timeout = u64_freq / 10; // 100 ms
    while ((GR(TDMA_R(16, RING_CONS_INDEX)) & 0xFFFF) != tx_index)
    {
        if (get_timestamp() - start > timeout)
        {
            stat_tx_err++;
            kprintf("genet: TX timeout\n");
            tx_dma_reset();
            return false;
        }
        genet_udelay(50);
    }

    stat_tx_ok++;
    return true;
}

int genet_recv(void *buf, u32 cap)
{
    if (!inited)
        return 0;

    u32 prod = GR(RDMA_R(16, RDMA_PROD_INDEX)) & 0xFFFF;
    if (prod == rx_cons)
        return 0;

    arch_dsb_sy();
    int result = 0;
    while (prod != rx_cons)
    {
        u32 slot = rx_cons & (RX_BD_COUNT - 1);
        // With RBUF_64B_EN the hardware writes the 64-byte Receive Status
        // Block at the start of the buffer; the descriptor length/status
        // word is not used for RX in that mode.
        u32 status = device_get_u32((u64)rx_buf[slot]);
        u32 len = (status >> DMA_BUFLENGTH_SHIFT) & 0xFFF;
        u32 flags = status & 0xFFFF;
        u32 next_cons = (rx_cons + 1) & 0xFFFF;

        bool bad = !(flags & DMA_SOP) || !(flags & DMA_EOP) ||
                   (flags & (0x0001 | 0x0002 | 0x0004 | 0x0008 | 0x0010));
        if (bad || len < 66 || len > RX_BUF_LENGTH)
        {
            // Release a rejected descriptor only after reading its status.
            arch_dsb_sy();
            rx_cons = next_cons;
            GW(RDMA_R(16, RDMA_CONS_INDEX), rx_cons);
            stat_rx_bad++;
            continue;
        }

        // 64-byte Receive Status Block + 2-byte IP alignment pad.
        len -= 66;
        if (crc_fwd && len >= 4)
            len -= 4;
        if (len > cap)
            len = cap;
        memcpy(buf, rx_buf[slot] + 66, len);
        // Copy the frame out before returning the descriptor to the RX DMA
        // ring; otherwise a new arriving frame can overwrite the buffer.
        arch_dsb_sy();
        rx_cons = next_cons;
        GW(RDMA_R(16, RDMA_CONS_INDEX), rx_cons);
        stat_rx_ok++;
        result = (int)len;
        break;
    }
    return result;
}
