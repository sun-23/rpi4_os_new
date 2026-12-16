#pragma once

#include "define.h"

// BCM2711 GENET (on-board Gigabit Ethernet, BCM54213PE PHY).
bool genet_init(void);
bool genet_is_ready(void);
bool genet_link_up(void);
void genet_update_link(void);
void genet_get_link(u32 *speed, u32 *duplex);

bool genet_send(const void *data, u32 len);
int genet_recv(void *buf, u32 cap);

void genet_get_mac(u8 mac[6]);
void genet_get_stats(u32 *tx_ok, u32 *tx_err, u32 *rx_ok, u32 *rx_bad);

// Build stamp of the GENET driver, used to verify which kernel is running.
const char *genet_build(void);

// Live DMA state of the default rings, for hardware diagnosis.
void genet_get_dma(u32 *tprod, u32 *tcons, u32 *rprod, u32 *rcons,
                   u32 *tctrl, u32 *tstat, u32 *rctrl, u32 *rstat);

// Register-level RX state, for hardware diagnosis.
void genet_get_rxdbg(u32 *umac, u32 *rbuf, u32 *rcfg, u32 *rsz,
                     u32 *rst, u32 *ren, u32 *mibpkt, u32 *bca,
                     u32 *pok, u32 *ovfl, u32 *err, u32 *rxd0);

// Result of the boot-time MAC loopback test: 1/0 for TX accepted, number of
// looped-back frames seen, and the length of the first one.
void genet_get_loop(u32 *tx, u32 *rx, u32 *len);

// Read-only PHY status registers (BMCR, BMSR, advertise, LPA, 1000BASE-T
// control/status) for hardware diagnosis.
void genet_get_phy(u32 *bmcr, u32 *bmsr, u32 *adv, u32 *lpa, u32 *c1000,
                   u32 *s1000);
