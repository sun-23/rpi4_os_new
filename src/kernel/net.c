#include "net.h"

#include "aarch64.h"
#include "genet.h"
#include "printf.h"
#include "spinlock.h"
#include "string.h"
#include "walltime.h"
#include "rng.h"

// A deliberately small, polled IPv4 stack: ARP, ICMP, UDP (DHCP + DNS),
// TCP client and HTTP/1.0. No TLS, no fragmentation, no retransmission
// timers beyond the simple request loops.
#define NET_FRAME_MAX 1600
#define NET_ETH_ALEN 6
#define NET_IP_PROTO_ICMP 1
#define NET_IP_PROTO_TCP 6
#define NET_IP_PROTO_UDP 17

typedef struct __attribute__((packed))
{
    u8 dst[6];
    u8 src[6];
    u16 type;
} eth_hdr;

typedef struct __attribute__((packed))
{
    u16 htype;
    u16 ptype;
    u8 hlen;
    u8 plen;
    u16 op;
    u8 sha[6];
    u8 spa[4];
    u8 tha[6];
    u8 tpa[4];
} arp_hdr;

typedef struct __attribute__((packed))
{
    u8 vihl;
    u8 tos;
    u16 len;
    u16 id;
    u16 frag;
    u8 ttl;
    u8 proto;
    u16 csum;
    u8 src[4];
    u8 dst[4];
} ip_hdr;

typedef struct __attribute__((packed))
{
    u8 type;
    u8 code;
    u16 csum;
    u16 id;
    u16 seq;
} icmp_hdr;

typedef struct __attribute__((packed))
{
    u16 sport;
    u16 dport;
    u16 len;
    u16 csum;
} udp_hdr;

typedef struct __attribute__((packed))
{
    u16 sport;
    u16 dport;
    u32 seq;
    u32 ack;
    u8 off;
    u8 flags;
    u16 win;
    u16 csum;
    u16 urg;
} tcp_hdr;

#define ETH_ARP 0x0806
#define ETH_IP 0x0800

#define TCP_FIN 0x01
#define TCP_SYN 0x02
#define TCP_RST 0x04
#define TCP_PSH 0x08
#define TCP_ACK 0x10

#define ARP_CACHE_SIZE 32
#define ARP_TIMEOUT_MS 60000

#define NET_MAX_SOCKETS 8
#define SOCK_RX_SIZE    32768
#define SOCK_TX_SIZE    16384
#define TCP_MSS         1400
#define SOCK_OOO_SLOTS  4

static u64 net_clk;
static u8 own_mac[6];
static u32 own_ip;
static u32 own_mask;
static u32 own_gw;
static u32 own_dns;
static bool have_ip;
static u16 ip_id;

// ICMP echo-reply capture for net_ping().
#define PING_ID 0x1234
static bool ping_armed;
static bool ping_got;
static u32 ping_src;
static u16 ping_id;
static u16 ping_seq;

static u8 tx_frame[NET_FRAME_MAX];
static u8 arp_frame[64];
static u8 rx_frame[NET_FRAME_MAX];
static u8 udp_buf[1500];
static u8 tcp_buf[1500];
static u8 icmp_buf[1500];
static u8 dhcp_buf[600];
static u8 dns_buf[512];

static bool ip_tx_busy;
static volatile int net_busy;
static volatile int poll_depth;
static struct spinlock net_lock = {0, "net", 0};

static void net_poll(void);

static bool net_enter(void)
{
    bool ok = true;
    acquire(&net_lock);
    if (net_busy)
        ok = false;
    else
        net_busy = 1;
    release(&net_lock);
    return ok;
}

static void net_leave(void)
{
    acquire(&net_lock);
    net_busy = 0;
    release(&net_lock);
}

// ---------------------------------------------------------------- helpers

static u16 bswap16(u16 v)
{
    return (u16)((v >> 8) | (v << 8));
}

static u32 bswap32(u32 v)
{
    return __builtin_bswap32(v);
}

#define HTONS(v) bswap16((u16)(v))
#define NTOHS(v) bswap16((u16)(v))
#define HTONL(v) bswap32((u32)(v))
#define NTOHL(v) bswap32((u32)(v))

static u32 sum16(const void *data, u32 len, u32 sum)
{
    const u8 *p = (const u8 *)data;
    while (len > 1)
    {
        sum += ((u32)p[0] << 8) | p[1];
        p += 2;
        len -= 2;
    }
    if (len)
        sum += (u32)p[0] << 8;
    return sum;
}

static u16 finish_sum(u32 sum)
{
    while (sum >> 16)
        sum = (sum & 0xFFFF) + (sum >> 16);
    return (u16)~sum;
}

static u64 now_ms(void)
{
    if (!net_clk)
    {
        net_clk = get_clock_frequency();
        if (!net_clk)
            net_clk = 54000000ULL;
    }
    return get_timestamp() * 1000ULL / net_clk;
}

static bool net_ensure_driver(void)
{
    if (!genet_init())
        return false;
    genet_get_mac(own_mac);
    return true;
}

static void net_delay_ms(u32 ms)
{
    u64 end = now_ms() + ms;
    while (now_ms() < end)
        arch_yield();
}

static int parse_ipv4(const char *s, u32 *out)
{
    u32 v = 0;
    for (u32 part = 0; part < 4; part++)
    {
        u32 n = 0;
        u32 digits = 0;
        while (*s >= '0' && *s <= '9')
        {
            n = n * 10 + (u32)(*s - '0');
            if (n > 255)
                return -1;
            s++;
            digits++;
        }
        if (!digits)
            return -1;
        v = (v << 8) | n;
        if (part != 3)
        {
            if (*s != '.')
                return -1;
            s++;
        }
    }
    if (*s)
        return -1;
    *out = v;
    return 0;
}

// Tiny string builder for the text APIs.
typedef struct
{
    char *buf;
    int cap;
    int len;
} sbuf;

static void sb_putc(sbuf *s, char c)
{
    if (s->len + 1 < s->cap)
        s->buf[s->len++] = c;
}

static void sb_puts(sbuf *s, const char *str)
{
    while (*str)
        sb_putc(s, *str++);
}

static void sb_putu(sbuf *s, u32 v)
{
    char tmp[12];
    int n = 0;
    if (!v)
    {
        sb_putc(s, '0');
        return;
    }
    while (v && n < (int)sizeof(tmp))
    {
        tmp[n++] = (char)('0' + v % 10);
        v /= 10;
    }
    while (n)
        sb_putc(s, tmp[--n]);
}

static void sb_puthex(sbuf *s, u32 v)
{
    static const char hex[] = "0123456789abcdef";
    char tmp[9];
    int n = 0;
    if (!v)
    {
        sb_putc(s, '0');
        return;
    }
    while (v && n < (int)sizeof(tmp))
    {
        tmp[n++] = hex[v & 0xF];
        v >>= 4;
    }
    while (n)
        sb_putc(s, tmp[--n]);
}

static void sb_ip(sbuf *s, u32 ip)
{
    sb_putu(s, (ip >> 24) & 0xFF);
    sb_putc(s, '.');
    sb_putu(s, (ip >> 16) & 0xFF);
    sb_putc(s, '.');
    sb_putu(s, (ip >> 8) & 0xFF);
    sb_putc(s, '.');
    sb_putu(s, ip & 0xFF);
}

// ---------------------------------------------------------------- ARP

typedef struct
{
    u32 ip;
    u8 mac[6];
    u64 ts;
    bool valid;
} arp_entry;

static arp_entry arp_cache[ARP_CACHE_SIZE];

static int arp_lookup(u32 ip, u8 mac[6])
{
    u64 now = now_ms();
    for (int i = 0; i < ARP_CACHE_SIZE; i++)
    {
        if (arp_cache[i].valid && arp_cache[i].ip == ip &&
            now - arp_cache[i].ts < ARP_TIMEOUT_MS)
        {
            memcpy(mac, arp_cache[i].mac, 6);
            return 0;
        }
    }
    return -1;
}

static void arp_cache_add(u32 ip, const u8 mac[6])
{
    int slot = -1;
    u64 oldest = (u64)-1;

    for (int i = 0; i < ARP_CACHE_SIZE; i++)
    {
        if (arp_cache[i].valid && arp_cache[i].ip == ip)
        {
            slot = i;
            break;
        }
        if (!arp_cache[i].valid)
        {
            slot = i;
            break;
        }
        if (arp_cache[i].ts < oldest)
        {
            oldest = arp_cache[i].ts;
            slot = i;
        }
    }
    if (slot < 0)
        return;

    arp_cache[slot].ip = ip;
    memcpy(arp_cache[slot].mac, mac, 6);
    arp_cache[slot].ts = now_ms();
    arp_cache[slot].valid = true;
}

static void arp_send(u32 tip, const u8 *target_mac, u16 op,
                     const u8 *tha, u32 tpa)
{
    // Keep ARP in its own buffer: it may be sent while ip_send() is
    // resolving a destination and polling for the ARP reply.
    eth_hdr *e = (eth_hdr *)arp_frame;
    arp_hdr *a = (arp_hdr *)(arp_frame + 14);

    memset(e->dst, 0xFF, 6);
    if (target_mac)
        memcpy(e->dst, target_mac, 6);
    memcpy(e->src, own_mac, 6);
    e->type = HTONS(ETH_ARP);

    a->htype = HTONS(1);
    a->ptype = HTONS(ETH_IP);
    a->hlen = 6;
    a->plen = 4;
    a->op = HTONS(op);
    memcpy(a->sha, own_mac, 6);
    u32 spa = HTONL(own_ip);
    memcpy(a->spa, &spa, 4);
    if (tha)
        memcpy(a->tha, tha, 6);
    else
        memset(a->tha, 0, 6);
    u32 t = HTONL(tip ? tip : tpa);
    memcpy(a->tpa, &t, 4);

    genet_send(arp_frame, 14 + sizeof(arp_hdr));
}

static int arp_resolve(u32 ip, u8 mac[6])
{
    if (arp_lookup(ip, mac) == 0)
        return 0;

    // Never recurse into net_poll() while a received frame is being parsed:
    // net_poll() uses shared rx_frame/poll_depth state. The request is on the
    // wire; callers (TCP retransmit/ACK pending) retry once the reply is in.
    if (poll_depth)
    {
        static u32 last_ip;
        static u64 last_ts;
        u64 now = now_ms();
        if (last_ip != ip || now - last_ts >= 250)
        {
            arp_send(ip, NULL, 1, NULL, ip);
            last_ip = ip;
            last_ts = now;
        }
        return -1;
    }

    arp_send(ip, NULL, 1, NULL, ip);
    u64 start = now_ms();
    u64 last_req = start;
    u64 end = start + 1000;
    while (now_ms() < end)
    {
        net_poll();
        if (arp_lookup(ip, mac) == 0)
            return 0;
        if (now_ms() - last_req >= 250)
        {
            arp_send(ip, NULL, 1, NULL, ip);
            last_req = now_ms();
        }
        net_delay_ms(2);
    }
    return -1;
}

static bool ip_is_onlink(u32 ip)
{
    if (!have_ip || !own_mask || !ip)
        return false;
    if (ip == 0xFFFFFFFFU || (ip >> 28) == 0xE)
        return false;
    return (ip & own_mask) == (own_ip & own_mask);
}

static void arp_input(const u8 *frame, u32 len)
{
    if (len < 14 + sizeof(arp_hdr))
        return;
    const arp_hdr *a = (const arp_hdr *)(frame + 14);
    if (NTOHS(a->htype) != 1 || NTOHS(a->ptype) != ETH_IP ||
        a->hlen != 6 || a->plen != 4)
        return;

    u16 op = NTOHS(a->op);
    if (op != 1 && op != 2)
        return;

    u32 spa, tpa;
    memcpy(&spa, a->spa, 4);
    memcpy(&tpa, a->tpa, 4);
    spa = NTOHL(spa);
    tpa = NTOHL(tpa);

    // Only learn on-link sender addresses. Accepting arbitrary ARP
    // senders lets spoofed/gratuitous frames poison the small cache.
    if (ip_is_onlink(spa) && spa != own_ip)
        arp_cache_add(spa, a->sha);

    if (op == 1 && have_ip && tpa == own_ip && ip_is_onlink(spa))
        arp_send(spa, a->sha, 2, a->sha, spa);
}

static int dst_mac_for(u32 ip, u8 mac[6])
{
    if (ip == 0xFFFFFFFFU || (ip >> 28) == 0xE)
    {
        memset(mac, 0xFF, 6);
        return 0;
    }

    u32 target = ip;
    if (have_ip && own_mask && own_gw && ((ip ^ own_ip) & own_mask) != 0)
        target = own_gw;

    return arp_resolve(target, mac);
}

// ---------------------------------------------------------------- IPv4

static bool ip_send(u32 dst, u8 proto, const void *payload, u32 len)
{
    if (len > 1480)
        return false;
    if (!have_ip && dst != 0xFFFFFFFFU)
        return false;
    // Reentrant sends are blocked while we poll for ARP: the shared stack
    // buffers are already occupied by the outer packet.
    if (ip_tx_busy)
        return false;
    ip_tx_busy = true;

    eth_hdr *e = (eth_hdr *)tx_frame;
    memcpy(e->src, own_mac, 6);
    e->type = HTONS(ETH_IP);

    ip_hdr *ip = (ip_hdr *)(tx_frame + 14);
    ip->vihl = 0x45;
    ip->tos = 0;
    ip->len = HTONS(20 + len);
    ip->id = HTONS(++ip_id);
    ip->frag = 0;
    ip->ttl = 64;
    ip->proto = proto;
    ip->csum = 0;

    u32 s = HTONL(own_ip);
    u32 d = HTONL(dst);
    memcpy(ip->src, &s, 4);
    memcpy(ip->dst, &d, 4);

    ip->csum = HTONS(finish_sum(sum16(ip, 20, 0)));
    memcpy(tx_frame + 34, payload, len);

    if (dst_mac_for(dst, e->dst) != 0)
    {
        ip_tx_busy = false;
        return false;
    }

    bool ok = genet_send(tx_frame, 14 + 20 + len);
    ip_tx_busy = false;
    return ok;
}

static void icmp_input(u32 src, const u8 *p, u32 len)
{
    if (len < sizeof(icmp_hdr))
        return;
    const icmp_hdr *ic = (const icmp_hdr *)p;

    if (ic->type == 0)
    {
        // Echo reply for net_ping(); it polls through net_poll() so ARP and
        // other traffic continues to be serviced while waiting.
        if (ping_armed && src == ping_src &&
            NTOHS(ic->id) == ping_id && NTOHS(ic->seq) == ping_seq)
            ping_got = true;
        return;
    }
    if (ic->type != 8)
        return;

    if (len > sizeof(icmp_buf))
        len = sizeof(icmp_buf);
    memcpy(icmp_buf, p, len);
    icmp_hdr *reply = (icmp_hdr *)icmp_buf;
    reply->type = 0;
    reply->code = 0;
    reply->csum = 0;
    reply->csum = HTONS(finish_sum(sum16(icmp_buf, len, 0)));

    ip_send(src, NET_IP_PROTO_ICMP, icmp_buf, len);
}

static bool udp_send(u32 dst, u16 sport, u16 dport, const void *payload, u32 len)
{
    udp_hdr *u = (udp_hdr *)udp_buf;
    u->sport = HTONS(sport);
    u->dport = HTONS(dport);
    u->len = HTONS(8 + len);
    u->csum = 0;
    memcpy(udp_buf + 8, payload, len);

    // DHCP/DNS through real switches: send a proper UDP checksum instead of
    // the optional zero, which some DHCP snooping paths discard.
    u8 pseudo[12];
    u32 s = HTONL(own_ip);
    u32 d = HTONL(dst);
    memcpy(pseudo, &s, 4);
    memcpy(pseudo + 4, &d, 4);
    pseudo[8] = 0;
    pseudo[9] = NET_IP_PROTO_UDP;
    u16 ulen = (u16)(8 + len);
    pseudo[10] = (u8)(ulen >> 8);
    pseudo[11] = (u8)ulen;
    u32 sum = sum16(pseudo, 12, 0);
    sum = sum16(udp_buf, 8 + len, sum);
    u16 c = finish_sum(sum);
    u->csum = HTONS(c ? c : 0xFFFF);

    return ip_send(dst, NET_IP_PROTO_UDP, udp_buf, 8 + len);
}

// ---------------------------------------------------------------- DHCP

static u32 dhcp_xid;
static u32 dhcp_offered;
static u32 dhcp_server;
static bool dhcp_offer;
static bool dhcp_done;
static u16 dhcp_counter;

static u32 get32(const u8 *p)
{
    u32 v;
    memcpy(&v, p, 4);
    return NTOHL(v);
}

static void dhcp_send(u8 type, u32 requested, u32 server)
{
    memset(dhcp_buf, 0, 300);
    dhcp_buf[0] = 1; // BOOTREQUEST
    dhcp_buf[1] = 1; // Ethernet
    dhcp_buf[2] = 6;
    u32 x = HTONL(dhcp_xid);
    memcpy(dhcp_buf + 4, &x, 4);
    u16 flags = HTONS(0x8000); // broadcast
    memcpy(dhcp_buf + 10, &flags, 2);
    memcpy(dhcp_buf + 28, own_mac, 6);

    u32 magic = 0x63825363U;
    memcpy(dhcp_buf + 236, &magic, 4);

    u32 o = 240;
    dhcp_buf[o++] = 53;
    dhcp_buf[o++] = 1;
    dhcp_buf[o++] = type;

    if (type == 3)
    {
        dhcp_buf[o++] = 50;
        dhcp_buf[o++] = 4;
        u32 n = HTONL(requested);
        memcpy(dhcp_buf + o, &n, 4);
        o += 4;
        if (server)
        {
            dhcp_buf[o++] = 54;
            dhcp_buf[o++] = 4;
            n = HTONL(server);
            memcpy(dhcp_buf + o, &n, 4);
            o += 4;
        }
    }

    // Parameter request list: mask, router, DNS, domain.
    dhcp_buf[o++] = 55;
    dhcp_buf[o++] = 4;
    dhcp_buf[o++] = 1;
    dhcp_buf[o++] = 3;
    dhcp_buf[o++] = 6;
    dhcp_buf[o++] = 15;
    dhcp_buf[o++] = 255;
    if (o < 300)
        o = 300; // BOOTP/DHCP minimum message length; buffer is zero padded

    udp_send(0xFFFFFFFFU, 68, 67, dhcp_buf, o);
}

static void dhcp_input(const u8 *p, u32 len)
{
    if (len < 240 || p[0] != 2)
        return;
    u32 xid = get32(p + 4);
    if (xid != dhcp_xid)
        return;
    if (get32(p + 236) != 0x63825363U)
        return;

    u32 yiaddr = get32(p + 16);
    u32 mask = 0, gw = 0, dns = 0, server = 0;
    u8 type = 0;

    u32 i = 240;
    while (i + 1 < len)
    {
        u8 code = p[i++];
        if (code == 0)
            continue;
        if (code == 255)
            break;
        u8 olen = p[i++];
        if (i + olen > len)
            break;

        if (code == 53 && olen >= 1)
            type = p[i];
        else if (code == 1 && olen >= 4)
            mask = get32(p + i);
        else if (code == 3 && olen >= 4)
            gw = get32(p + i);
        else if (code == 6 && olen >= 4)
            dns = get32(p + i);
        else if (code == 54 && olen >= 4)
            server = get32(p + i);
        i += olen;
    }

    if (!server)
        server = get32(p + 20); // fall back to the BOOTP siaddr field

    if (type == 2 && yiaddr)
    {
        dhcp_offered = yiaddr;
        dhcp_server = server;
        dhcp_offer = true;
        kprintf("dhcp: offer %x\n", yiaddr);
    }
    else if (type == 5 && yiaddr)
    {
        own_ip = yiaddr;
        own_mask = mask ? mask : 0xFFFFFF00U;
        own_gw = gw;
        own_dns = dns ? dns : 0x08080808U;
        have_ip = true;
        dhcp_done = true;
        kprintf("dhcp: ack ip=%x mask=%x gw=%x dns=%x\n",
                own_ip, own_mask, own_gw, own_dns);
    }
}

static int dhcp_run(void)
{
    if (have_ip)
        return 0;

    dhcp_xid = (u32)get_timestamp() ^ 0x5A5A0000U;
    dhcp_offer = false;
    dhcp_done = false;
    dhcp_offered = 0;
    dhcp_server = 0;

    dhcp_send(1, 0, 0); // DISCOVER
    kprintf("dhcp: discover\n");
    u64 last = now_ms();
    u64 end = last + 20000; // real switches may still be in STP learning
    bool requested = false;

    while (now_ms() < end)
    {
        net_poll();
        if (dhcp_done)
            return 0;
        if (dhcp_offer && !requested)
        {
            dhcp_send(3, dhcp_offered, dhcp_server);
            requested = true;
            last = now_ms();
        }
        else if (now_ms() - last > 1000)
        {
            if (dhcp_offer)
                dhcp_send(3, dhcp_offered, dhcp_server);
            else
                dhcp_send(1, 0, 0);
            last = now_ms();
        }
        net_delay_ms(10);
    }

    kprintf("dhcp: timeout\n");
    return -1;
}

int net_dhcp(void)
{
    if (!net_enter())
        return -4;
    int ret = -1;
    if (!net_ensure_driver())
        ret = -1;
    else
    {
        u64 end = now_ms() + 3000;
        while (now_ms() < end && !genet_link_up())
            net_delay_ms(20);
        if (genet_link_up())
            ret = dhcp_run() != 0 ? -3 : 0;
        else
            ret = -2;
    }
    net_leave();
    return ret;
}

// Manual configuration for networks without DHCP.
int net_config(u32 ip, u32 mask, u32 gw, u32 dns)
{
    if (!ip || !mask)
        return -1;
    if (!net_enter())
        return -4;
    if (!net_ensure_driver())
    {
        net_leave();
        return -11;
    }
    own_ip = ip;
    own_mask = mask;
    own_gw = gw;
    own_dns = dns ? dns : 0x08080808U;
    have_ip = true;
    net_leave();
    return 0;
}

int net_configured(void)
{
    return have_ip ? 1 : 0;
}

static u16 dns_id;
static u16 dns_counter;
static bool dns_seeded;
static u16 dns_sport = 53000;
static bool dns_got;
static bool dns_error;
static u32 dns_result;

static u32 dns_skip_name(const u8 *p, u32 len, u32 off)
{
    while (off < len)
    {
        u8 c = p[off];
        if (c == 0)
            return off + 1;
        if ((c & 0xC0) == 0xC0)
            return off + 2;
        off += 1 + c;
    }
    return len;
}

// A response is matched by transaction ID and source/destination port (the
// IPv4 destination was already checked in ip_input()). Do not require the
// source IP to equal own_dns: routers with transparent DNS redirection reply
// from their own address.
static void dns_input(const u8 *p, u32 len)
{
    if (len < 12)
        return;
    u16 id = ((u16)p[0] << 8) | p[1];
    if (id != dns_id)
        return;
    u16 flags = ((u16)p[2] << 8) | p[3];
    if (!(flags & 0x8000))
        return;
    if (flags & 0x0200) // truncated: ignore and let the query retry
        return;
    u16 rcode = flags & 0x000F;
    if (rcode == 3) // NXDOMAIN is a definitive answer
    {
        dns_error = true;
        return;
    }
    if (rcode != 0) // SERVFAIL/REFUSED/FORMERR: keep retrying
        return;

    u16 qd = ((u16)p[4] << 8) | p[5];
    u16 an = ((u16)p[6] << 8) | p[7];
    u32 off = 12;

    for (u16 i = 0; i < qd; i++)
    {
        off = dns_skip_name(p, len, off);
        if (off + 4 > len)
            return;
        off += 4;
    }

    for (u16 i = 0; i < an; i++)
    {
        off = dns_skip_name(p, len, off);
        if (off + 10 > len)
            return;
        u16 type = ((u16)p[off] << 8) | p[off + 1];
        u16 rdlen = ((u16)p[off + 8] << 8) | p[off + 9];
        off += 10;
        if (off + rdlen > len)
            return;
        if (type == 1 && rdlen == 4)
        {
            dns_result = get32(p + off);
            dns_got = true;
            return;
        }
        off += rdlen;
    }
}

static int dns_resolve(const char *host, u32 *out)
{
    if (parse_ipv4(host, out) == 0)
        return 0;
    if (!have_ip)
        return -1;
    if (!own_dns)
        own_dns = 0x08080808U;

    u32 off = 12;
    if (!dns_seeded)
    {
        u16 seed = 0;
        if (rng_bytes(&seed, sizeof(seed)) == 0)
            dns_counter = seed;
        dns_seeded = true;
    }
    dns_counter++;
    if (!dns_counter)
        dns_counter++;
    dns_id = dns_counter;
    u16 rp = 0;
    if (rng_bytes(&rp, sizeof(rp)) != 0)
        rp = (u16)now_ms();
    // Stay outside the TCP/UDP ephemeral range (41000..60000) so a DNS
    // response can never be claimed by an application UDP socket instead
    // of dns_input().
    dns_sport = (u16)(30000U + (rp % 10000U));
    memset(dns_buf, 0, sizeof(dns_buf));
    u16 idn = HTONS(dns_id);
    memcpy(dns_buf + 0, &idn, 2);
    dns_buf[2] = 0x01; // recursion desired
    dns_buf[5] = 1;    // QDCOUNT

    const char *s = host;
    while (*s)
    {
        const char *dot = s;
        while (*dot && *dot != '.')
            dot++;
        u32 n = (u32)(dot - s);
        if (n == 0 || n > 63 || off + 1 + n + 5 > sizeof(dns_buf))
            return -1;
        dns_buf[off++] = (u8)n;
        memcpy(dns_buf + off, s, n);
        off += n;
        if (!*dot)
            break;
        s = dot + 1;
    }
    dns_buf[off++] = 0;
    dns_buf[off++] = 0;
    dns_buf[off++] = 1; // A
    dns_buf[off++] = 0;
    dns_buf[off++] = 1; // IN

    // Query the configured resolver plus gateway/public fallbacks in
    // parallel. A single flaky resolver (or a network that filters 8.8.8.8)
    // then does not turn into a DNS failure on the first try.
    u32 servers[4];
    int nservers = 0;
    u32 candidates[4] = { own_dns, own_gw, 0x01010101U, 0x08080808U };
    for (int i = 0; i < 4; i++)
    {
        u32 srv = candidates[i];
        if (!srv)
            continue;
        bool dup = false;
        for (int j = 0; j < nservers; j++)
            if (servers[j] == srv)
                dup = true;
        if (!dup)
            servers[nservers++] = srv;
    }

    dns_got = false;
    dns_error = false;
    for (int i = 0; i < nservers; i++)
        udp_send(servers[i], dns_sport, 53, dns_buf, off);

    u64 last = now_ms();
    u64 end = last + 3000;
    while (now_ms() < end)
    {
        net_poll();
        if (dns_got)
        {
            *out = dns_result;
            return 0;
        }
        if (dns_error)
            return -1;
        if (now_ms() - last > 1000)
        {
            for (int i = 0; i < nservers; i++)
                udp_send(servers[i], dns_sport, 53, dns_buf, off);
            last = now_ms();
        }
        net_delay_ms(10);
    }
    return -1;
}

// ---------------------------------------------------------------- Sockets (TCP + UDP)

enum
{
    TCP_CLOSED = 0,
    TCP_SYN_SENT,
    TCP_ESTAB,
    TCP_FIN_WAIT_1,
    TCP_FIN_WAIT_2,
    TCP_CLOSE_WAIT,
    TCP_LAST_ACK,
};

typedef struct
{
    bool used;
    int type;       // NET_SOCK_TCP or NET_SOCK_UDP
    int owner_pid;
    int state;
    u32 sip;
    u32 dip;
    u16 sport;
    u16 dport;
    u32 snd_una;
    u32 snd_nxt;
    u32 snd_wnd;
    u32 rcv_nxt;
    bool peer_fin;
    bool peer_rst;
    u32 ack_gen;    // incremented whenever an ACK is requested
    u32 ack_done;   // ACKs up to this generation have been transmitted
    u32 adv_win;

    struct
    {
        bool used;
        u32 seq;
        u16 len;
        u8 data[TCP_MSS];
    } ooo[SOCK_OOO_SLOTS];

    u8 rx_buf[SOCK_RX_SIZE];
    u32 rx_head;
    u32 rx_tail;
    u32 rx_len;

    u8 tx_buf[SOCK_TX_SIZE];
    u32 tx_len;
    u64 tx_timer_ms;
    u32 tx_rto_ms;
    u8 tx_retries;
} NetSock;

static NetSock socks[NET_MAX_SOCKETS];
static u16 sock_ephemeral = 41000;

static u32 sock_rx_space(const NetSock *s)
{
    return SOCK_RX_SIZE - s->rx_len;
}

static void sock_rx_push(NetSock *s, const u8 *data, u32 len)
{
    for (u32 i = 0; i < len; i++)
    {
        s->rx_buf[s->rx_tail] = data[i];
        s->rx_tail = (s->rx_tail + 1) % SOCK_RX_SIZE;
    }
    s->rx_len += len;
}

static u32 sock_rx_pop(NetSock *s, u8 *dst, u32 cap)
{
    u32 n = s->rx_len < cap ? s->rx_len : cap;
    for (u32 i = 0; i < n; i++)
    {
        dst[i] = s->rx_buf[s->rx_head];
        s->rx_head = (s->rx_head + 1) % SOCK_RX_SIZE;
    }
    s->rx_len -= n;
    return n;
}

static bool tcp_send_raw(NetSock *s, u32 seq, u8 flags, const void *data, u32 len)
{
    if (20 + len > 1480)
        return false;

    // Remember which ACK requests this packet covers. Requests made while
    // ip_send() is polling (reentrant receive processing) have a newer
    // generation and stay pending until the flush path sends them.
    u32 ack_gen = s->ack_gen;

    tcp_hdr *t = (tcp_hdr *)tcp_buf;
    t->sport = HTONS(s->sport);
    t->dport = HTONS(s->dport);
    t->seq = HTONL(seq);
    t->ack = HTONL(s->rcv_nxt);
    t->off = 5 << 4;
    t->flags = flags;
    u32 win = sock_rx_space(s);
    if (win > 65535)
        win = 65535;
    t->win = HTONS((u16)win);
    t->csum = 0;
    t->urg = 0;
    if (len)
        memcpy(tcp_buf + 20, data, len);

    u8 pseudo[12];
    u32 ps = HTONL(s->sip);
    u32 pd = HTONL(s->dip);
    memcpy(pseudo, &ps, 4);
    memcpy(pseudo + 4, &pd, 4);
    pseudo[8] = 0;
    pseudo[9] = NET_IP_PROTO_TCP;
    u16 seglen = (u16)(20 + len);
    pseudo[10] = (u8)(seglen >> 8);
    pseudo[11] = (u8)seglen;

    u32 sum = sum16(pseudo, 12, 0);
    sum = sum16(tcp_buf, 20 + len, sum);
    t->csum = HTONS(finish_sum(sum));

    bool ok = ip_send(s->dip, NET_IP_PROTO_TCP, tcp_buf, 20 + len);
    if (ok)
    {
        s->adv_win = win;
        if ((flags & TCP_ACK) && s->state != TCP_SYN_SENT)
        {
            // Do not regress ack_done if a receive during the send
            // requested (and maybe transmitted) a newer ACK.
            if ((i32)(ack_gen - s->ack_done) > 0)
                s->ack_done = ack_gen;
        }
    }
    return ok;
}

static bool tcp_send_ack(NetSock *s)
{
    return tcp_send_raw(s, s->snd_nxt, TCP_ACK, NULL, 0);
}

static void tcp_request_ack(NetSock *s)
{
    s->ack_gen++;
    if (s->ack_gen == 0)
        s->ack_gen++;
    tcp_send_ack(s);
}

static bool tcp_flush_busy;

static void tcp_flush_pending(void)
{
    if (tcp_flush_busy)
        return;
    tcp_flush_busy = true;
    for (int i = 0; i < NET_MAX_SOCKETS; i++)
    {
        NetSock *s = &socks[i];
        if (s->used && s->type == NET_SOCK_TCP &&
            s->ack_done != s->ack_gen &&
            s->state != TCP_CLOSED && s->state != TCP_SYN_SENT)
            tcp_send_ack(s);
    }
    tcp_flush_busy = false;
}

static void tcp_retransmit_tick(void)
{
    if (ip_tx_busy)
        return;
    u64 now = now_ms();
    for (int i = 0; i < NET_MAX_SOCKETS; i++)
    {
        NetSock *s = &socks[i];
        if (!s->used || s->type != NET_SOCK_TCP)
            continue;
        if (s->state == TCP_ESTAB || s->state == TCP_CLOSE_WAIT ||
            s->state == TCP_FIN_WAIT_1 || s->state == TCP_LAST_ACK)
        {
            if (s->tx_len > 0 && (now - s->tx_timer_ms) >= s->tx_rto_ms)
            {
                if (s->tx_retries >= 6)
                {
                    s->peer_rst = true;
                    s->state = TCP_CLOSED;
                    s->tx_len = 0;
                    continue;
                }
                u32 chunk = s->tx_len < TCP_MSS ? s->tx_len : TCP_MSS;
                if (tcp_send_raw(s, s->snd_una, TCP_PSH | TCP_ACK, s->tx_buf, chunk))
                {
                    s->tx_retries++;
                    s->tx_rto_ms *= 2;
                    if (s->tx_rto_ms > 4000)
                        s->tx_rto_ms = 4000;
                }
                // Whether the transmit succeeded or not, wait one RTO before
                // trying again. Failed sends (ARP unresolved/busy) must not
                // consume retry budget or double the timeout.
                s->tx_timer_ms = now;
            }
        }
    }
}

static void tcp_input(u32 src, const u8 *p, u32 len)
{
    if (len < 20)
        return;
    const tcp_hdr *t = (const tcp_hdr *)p;
    u16 sport = NTOHS(t->sport);
    u16 dport = NTOHS(t->dport);

    NetSock *s = NULL;
    for (int i = 0; i < NET_MAX_SOCKETS; i++)
    {
        if (socks[i].used && socks[i].type == NET_SOCK_TCP &&
            socks[i].state != TCP_CLOSED &&
            socks[i].dip == src && socks[i].dport == sport && socks[i].sport == dport)
        {
            s = &socks[i];
            break;
        }
    }
    if (!s)
        return;

    u32 doff = (u32)(t->off >> 4) * 4;
    if (doff < 20 || doff > len)
        return;

    u8 pseudo[12];
    u32 ps = HTONL(src);
    u32 pd = HTONL(s->sip);
    memcpy(pseudo, &ps, 4);
    memcpy(pseudo + 4, &pd, 4);
    pseudo[8] = 0;
    pseudo[9] = NET_IP_PROTO_TCP;
    pseudo[10] = (u8)(len >> 8);
    pseudo[11] = (u8)len;
    if (finish_sum(sum16(pseudo, 12, sum16(p, len, 0))) != 0)
        return;

    u32 seq = NTOHL(t->seq);
    u32 ack = NTOHL(t->ack);
    u8 flags = t->flags;
    u16 win = NTOHS(t->win);
    const u8 *data = p + doff;
    u32 dlen = len - doff;

    if (flags & TCP_RST)
    {
        s->peer_rst = true;
        s->state = TCP_CLOSED;
        s->tx_len = 0;
        return;
    }

    if (s->state == TCP_SYN_SENT)
    {
        if ((flags & (TCP_SYN | TCP_ACK)) == (TCP_SYN | TCP_ACK) &&
            ack == s->snd_nxt)
        {
            s->snd_una = ack;
            s->snd_wnd = win;
            s->rcv_nxt = seq + 1;
            s->state = TCP_ESTAB;
            tcp_request_ack(s);
        }
        return;
    }

    // Retransmitted SYN/ACK after the handshake completed: repeat our ACK.
    if ((flags & TCP_SYN) && s->state == TCP_ESTAB)
    {
        tcp_request_ack(s);
        return;
    }

    if (flags & TCP_ACK)
    {
        // Ignore stale ACKs and ACKs of unsent sequence space. A stale ACK
        // must not shrink/replace our current peer receive window.
        bool acceptable = (i32)(ack - s->snd_una) >= 0 &&
                          (i32)(ack - s->snd_nxt) <= 0;
        if (acceptable)
            s->snd_wnd = win;
        i32 adv = (i32)(ack - s->snd_una);
        if (acceptable && adv > 0)
        {
            u32 acked = (u32)adv;
            u32 data_acked = acked;
            if (data_acked > s->tx_len)
                data_acked = s->tx_len;
            if (data_acked > 0)
            {
                if (data_acked < s->tx_len)
                    memmove(s->tx_buf, s->tx_buf + data_acked,
                            s->tx_len - data_acked);
                s->tx_len -= data_acked;
            }
            s->snd_una = ack;
            s->tx_retries = 0;
            s->tx_rto_ms = 500;
            s->tx_timer_ms = now_ms();
        }
        if (s->state == TCP_FIN_WAIT_1 && ack == s->snd_nxt)
            s->state = TCP_FIN_WAIT_2;
        else if (s->state == TCP_LAST_ACK && ack == s->snd_nxt)
            s->state = TCP_CLOSED;
    }

    if (dlen > 0 && (s->state == TCP_ESTAB || s->state == TCP_FIN_WAIT_1 || s->state == TCP_FIN_WAIT_2))
    {
        if (seq == s->rcv_nxt && dlen <= sock_rx_space(s))
        {
            sock_rx_push(s, data, dlen);
            s->rcv_nxt += dlen;
            // Drain any contiguous out-of-order segments that were waiting
            // for this gap to be filled.
            while (1)
            {
                int oi = -1;
                for (int k = 0; k < SOCK_OOO_SLOTS; k++)
                {
                    if (s->ooo[k].used && s->ooo[k].seq == s->rcv_nxt &&
                        s->ooo[k].len <= sock_rx_space(s))
                    {
                        oi = k;
                        break;
                    }
                }
                if (oi < 0)
                    break;
                sock_rx_push(s, s->ooo[oi].data, s->ooo[oi].len);
                s->rcv_nxt += s->ooo[oi].len;
                s->ooo[oi].used = false;
            }
        }
        else if ((i32)(seq - s->rcv_nxt) > 0 && dlen <= TCP_MSS &&
                 dlen <= sock_rx_space(s))
        {
            // Keep a future segment instead of dropping it. Internet paths
            // occasionally reorder TCP segments; without this, TLS handshakes
            // and large responses stall waiting for a retransmission.
            for (int k = 0; k < SOCK_OOO_SLOTS; k++)
            {
                if (s->ooo[k].used && s->ooo[k].seq == seq &&
                    s->ooo[k].len == (u16)dlen)
                    break;
                if (!s->ooo[k].used)
                {
                    s->ooo[k].used = true;
                    s->ooo[k].seq = seq;
                    s->ooo[k].len = (u16)dlen;
                    memcpy(s->ooo[k].data, data, dlen);
                    break;
                }
            }
        }
        tcp_request_ack(s);
    }

    if (flags & TCP_FIN)
    {
        if (seq + dlen == s->rcv_nxt)
        {
            s->rcv_nxt++;
            s->peer_fin = true;
            tcp_request_ack(s);
            if (s->state == TCP_ESTAB)
                s->state = TCP_CLOSE_WAIT;
            else if (s->state == TCP_FIN_WAIT_1 || s->state == TCP_FIN_WAIT_2)
                s->state = TCP_CLOSED;
        }
        else if (seq + dlen + 1 == s->rcv_nxt)
        {
            // Duplicate FIN: our previous ACK may have been lost.
            tcp_request_ack(s);
        }
    }
}

// ---------------------------------------------------------------- UDP/IP input

static void udp_input(u32 src, u32 dst, const u8 *p, u32 len)
{
    if (len < 8)
        return;
    const udp_hdr *u = (const udp_hdr *)p;
    u16 ulen = NTOHS(u->len);
    if (ulen < 8 || ulen > len)
        return;
    if (u->csum)
    {
        u8 pseudo[12];
        pseudo[0] = (u8)(src >> 24);
        pseudo[1] = (u8)(src >> 16);
        pseudo[2] = (u8)(src >> 8);
        pseudo[3] = (u8)src;
        pseudo[4] = (u8)(dst >> 24);
        pseudo[5] = (u8)(dst >> 16);
        pseudo[6] = (u8)(dst >> 8);
        pseudo[7] = (u8)dst;
        pseudo[8] = 0;
        pseudo[9] = NET_IP_PROTO_UDP;
        pseudo[10] = (u8)(ulen >> 8);
        pseudo[11] = (u8)ulen;
        u32 sum = sum16(pseudo, sizeof(pseudo), 0);
        sum = sum16(p, ulen, sum);
        if (finish_sum(sum) != 0)
            return;
    }
    u16 dport = NTOHS(u->dport);
    u16 sport = NTOHS(u->sport);
    const u8 *payload = p + 8;
    u32 plen = ulen - 8;

    if (dport == 68)
        dhcp_input(payload, plen);
    else if (sport == 53 && dport == dns_sport)
        dns_input(payload, plen);
    else
    {
        for (int i = 0; i < NET_MAX_SOCKETS; i++)
        {
            NetSock *s = &socks[i];
            if (s->used && s->type == NET_SOCK_UDP &&
                s->sport == dport && (s->dip == 0 || s->dip == src) &&
                (s->dport == 0 || s->dport == sport))
            {
                if (plen <= sock_rx_space(s))
                {
                    sock_rx_push(s, payload, plen);
                }
                break;
            }
        }
    }
}

static void ip_input(const u8 *p, u32 len)
{
    if (len < 20)
        return;
    const ip_hdr *ip = (const ip_hdr *)p;
    if ((ip->vihl >> 4) != 4)
        return;

    u32 ihl = (u32)(ip->vihl & 0xF) * 4;
    u32 total = NTOHS(ip->len);
    if (ihl < 20 || total < ihl || total > len)
        return;
    if (finish_sum(sum16(p, ihl, 0)) != 0)
        return;
    if (NTOHS(ip->frag) & 0x3FFF)
        return; // fragmented IPv4 is not reassembled

    u32 src, dst;
    memcpy(&src, ip->src, 4);
    memcpy(&dst, ip->dst, 4);
    src = NTOHL(src);
    dst = NTOHL(dst);

    u32 bcast = (own_mask && (dst | own_mask) == 0xFFFFFFFFU) ? 1 : 0;
    if (have_ip && dst != own_ip && dst != 0xFFFFFFFFU && !bcast)
        return;

    const u8 *payload = p + ihl;
    u32 plen = total - ihl;

    if (ip->proto == NET_IP_PROTO_ICMP)
        icmp_input(src, payload, plen);
    else if (ip->proto == NET_IP_PROTO_UDP)
        udp_input(src, dst, payload, plen);
    else if (ip->proto == NET_IP_PROTO_TCP)
        tcp_input(src, payload, plen);
}

static void eth_input(const u8 *frame, u32 len)
{
    if (len < 14)
        return;
    const eth_hdr *e = (const eth_hdr *)frame;
    u16 type = NTOHS(e->type);

    if (type == ETH_ARP)
    {
        arp_input(frame, len);
        return;
    }
    if (type != ETH_IP)
        return;

    const ip_hdr *ip = (const ip_hdr *)(frame + 14);
    if (len >= 34)
    {
        u32 src;
        memcpy(&src, ip->src, 4);
        src = NTOHL(src);
        // Only learn ARP entries for on-link IPv4 addresses. For off-link
        // traffic the Ethernet source is the router's MAC; caching that
        // under every remote server IP fills the cache and evicts the real
        // gateway entry.
        if (ip_is_onlink(src) && src != own_ip)
            arp_cache_add(src, e->src);
    }
    ip_input(frame + 14, len - 14);
}

static void net_poll(void)
{
    if (poll_depth)
        return;
    poll_depth = 1;

    genet_update_link();
    for (int i = 0; i < 256; i++)
    {
        int n = genet_recv(rx_frame, sizeof(rx_frame));
        if (n <= 0)
            break;
        eth_input(rx_frame, (u32)n);
    }

    // Keep poll_depth set: any transmissions triggered by timers or pending
    // ACKs must not recurse into net_poll() from inside ip_send()'s ARP
    // resolution. A missing ARP entry is requested and retried next poll.
    tcp_retransmit_tick();
    tcp_flush_pending();
    poll_depth = 0;
}

static int net_ensure_ready(void)
{
    if (!net_ensure_driver())
        return -11;
    u64 end = now_ms() + 3000;
    while (now_ms() < end && !genet_link_up())
        net_delay_ms(20);
    if (!genet_link_up())
        return -12;
    if (!have_ip && dhcp_run() != 0)
        return -13;
    return 0;
}

int net_dns_resolve(const char *host, u32 *out_ip)
{
    if (!host || !out_ip)
        return NET_ERR_GENERIC;
    if (!net_enter())
        return NET_ERR_BUSY;
    int rc = net_ensure_ready();
    if (rc == 0)
        rc = dns_resolve(host, out_ip);
    net_leave();
    return rc;
}

int net_sntp_sync(void)
{
    if (!net_enter())
        return NET_ERR_BUSY;
    int rc = net_ensure_ready();
    if (rc != 0)
    {
        net_leave();
        return rc;
    }

    u32 ntp_ip = 0;
    if (dns_resolve("time.google.com", &ntp_ip) != 0 &&
        dns_resolve("pool.ntp.org", &ntp_ip) != 0)
    {
        ntp_ip = (216U << 24) | (239U << 16) | (35U << 8) | 0U; // 216.239.35.0
    }
    net_leave();

    int sock = net_sock_open(NET_SOCK_UDP, 0);
    if (sock < 0)
        return sock;
    if (net_sock_connect(sock, ntp_ip, 123, 2000) < 0)
    {
        net_sock_close(sock);
        return -1;
    }

    u8 pkt[48];
    memset(pkt, 0, sizeof(pkt));
    pkt[0] = 0x23; // LI=0, VN=4, Mode=3 (client)

    int s = net_sock_send(sock, pkt, sizeof(pkt), 2000);
    if (s == (int)sizeof(pkt))
    {
        u8 resp[48];
        int r = net_sock_recv(sock, resp, sizeof(resp), 2000);
        if (r >= 48)
        {
            u32 sec1900 = ((u32)resp[40] << 24) | ((u32)resp[41] << 16) |
                          ((u32)resp[42] << 8) | (u32)resp[43];
            if (sec1900 > 2208988800U)
            {
                u64 unix_sec = (u64)(sec1900 - 2208988800U);
                walltime_set_utc(unix_sec);
                net_sock_close(sock);
                return 0;
            }
        }
    }
    net_sock_close(sock);
    return -1;
}

int net_sock_open(int type, int owner_pid)
{
    if (type != NET_SOCK_TCP && type != NET_SOCK_UDP)
        return NET_ERR_GENERIC;
    if (!net_enter())
        return NET_ERR_BUSY;
    int idx = -1;
    for (int i = 0; i < NET_MAX_SOCKETS; i++)
    {
        if (!socks[i].used)
        {
            memset(&socks[i], 0, sizeof(socks[i]));
            // Pick a local port not already held by another socket (the
            // 16-bit ephemeral counter can wrap on long-lived systems).
            u16 port = sock_ephemeral;
            for (int tries = 0; tries < 19000; tries++)
            {
                port++;
                if (port < 41000 || port >= 60000)
                    port = 41001;
                bool clash = false;
                for (int j = 0; j < NET_MAX_SOCKETS; j++)
                {
                    if (socks[j].used && socks[j].sport == port)
                    {
                        clash = true;
                        break;
                    }
                }
                if (!clash)
                    break;
            }
            sock_ephemeral = port;
            socks[i].used = true;
            socks[i].type = type;
            socks[i].owner_pid = owner_pid;
            socks[i].state = TCP_CLOSED;
            socks[i].sport = port;
            idx = i;
            break;
        }
    }
    net_leave();
    return idx;
}

int net_sock_connect(int sock, u32 ip, u16 port, u32 timeout_ms)
{
    if (sock < 0 || sock >= NET_MAX_SOCKETS)
        return NET_ERR_GENERIC;
    if (!net_enter())
        return NET_ERR_BUSY;

    int ready = net_ensure_ready();
    if (ready != 0)
    {
        net_leave();
        return ready;
    }

    NetSock *s = &socks[sock];
    if (!s->used)
    {
        net_leave();
        return NET_ERR_GENERIC;
    }

    s->sip = own_ip;
    s->dip = ip;
    s->dport = port;
    s->rx_head = s->rx_tail = s->rx_len = 0;
    s->tx_len = 0;
    s->peer_fin = false;
    s->peer_rst = false;
    s->ack_gen = 0;
    s->ack_done = 0;
    s->adv_win = 0;
    for (int i = 0; i < SOCK_OOO_SLOTS; i++)
        s->ooo[i].used = false;
    s->snd_wnd = 0;
    s->tx_timer_ms = 0;
    s->tx_rto_ms = 500;
    s->tx_retries = 0;

    if (s->type == NET_SOCK_UDP)
    {
        s->state = TCP_ESTAB;
        net_leave();
        return 0;
    }

    u32 isn = 0;
    if (rng_bytes(&isn, sizeof(isn)) != 0 || isn == 0)
        isn = (u32)get_timestamp();

    s->state = TCP_SYN_SENT;
    s->snd_una = isn;
    s->snd_nxt = isn + 1;
    s->rcv_nxt = 0;

    u64 start = now_ms();
    u64 last_syn = 0;
    bool syn_sent = false;
    u64 end = start + (timeout_ms ? timeout_ms : 5000);
    int rc = NET_ERR_TIMEOUT;
    while (now_ms() < end)
    {
        if (!syn_sent || now_ms() - last_syn >= 1000)
        {
            // A failed transmit (for example ARP still resolving) must not
            // abort the connect; keep retrying until the deadline.
            tcp_send_raw(s, isn, TCP_SYN, NULL, 0);
            last_syn = now_ms();
            syn_sent = true;
        }
        net_poll();
        if (s->state == TCP_ESTAB)
        {
            rc = 0;
            break;
        }
        if (s->peer_rst || s->state == TCP_CLOSED)
        {
            rc = NET_ERR_RESET;
            break;
        }
        net_delay_ms(5);
    }
    if (rc != 0)
    {
        s->state = TCP_CLOSED;
        s->tx_len = 0;
    }

    net_leave();
    return rc;
}

int net_sock_send(int sock, const void *buf, u32 len, u32 timeout_ms)
{
    if (sock < 0 || sock >= NET_MAX_SOCKETS || (!buf && len > 0))
        return NET_ERR_GENERIC;
    if (len == 0)
        return 0;
    if (!net_enter())
        return NET_ERR_BUSY;

    NetSock *s = &socks[sock];
    if (!s->used)
    {
        net_leave();
        return NET_ERR_GENERIC;
    }

    if (s->type == NET_SOCK_UDP)
    {
        u32 n = len > 1472 ? 1472 : len;
        bool ok = udp_send(s->dip, s->sport, s->dport, buf, n);
        net_leave();
        return ok ? (int)n : NET_ERR_GENERIC;
    }

    const u8 *src = (const u8 *)buf;
    u32 sent = 0;
    u64 end = now_ms() + (timeout_ms ? timeout_ms : 5000);

    while (sent < len)
    {
        net_poll();
        if (s->peer_rst || s->state == TCP_CLOSED)
        {
            net_leave();
            return sent ? (int)sent : NET_ERR_RESET;
        }
        if (s->state != TCP_ESTAB && s->state != TCP_CLOSE_WAIT)
        {
            net_leave();
            return sent ? (int)sent : NET_ERR_RESET;
        }

        u32 tx_space = SOCK_TX_SIZE - s->tx_len;
        u32 in_flight = s->snd_nxt - s->snd_una;
        u32 wnd_avail = (s->snd_wnd > in_flight) ?
                        (s->snd_wnd - in_flight) : 0;
        u32 chunk = len - sent;
        if (chunk > tx_space)
            chunk = tx_space;
        if (chunk > wnd_avail)
            chunk = wnd_avail;
        if (chunk > TCP_MSS)
            chunk = TCP_MSS;

        // Zero-window persist probe: with no unacked data and a closed peer
        // window, send one byte to elicit an ACK/window update. The byte is
        // tracked in tx_buf like ordinary sent data so retransmission and
        // ACK processing work unchanged.
        if (chunk == 0 && tx_space > 0 && s->tx_len == 0 && wnd_avail == 0)
            chunk = 1;

        if (chunk > 0)
        {
            memcpy(s->tx_buf + s->tx_len, src + sent, chunk);
            bool first = (s->tx_len == 0);
            if (first)
            {
                s->tx_timer_ms = now_ms();
                s->tx_rto_ms = 500;
                s->tx_retries = 0;
            }
            u32 seq = s->snd_nxt;
            s->tx_len += chunk;
            s->snd_nxt += chunk;
            bool ok = tcp_send_raw(s, seq, TCP_PSH | TCP_ACK, src + sent, chunk);
            // Start the retransmission timer when the first segment actually
            // leaves (ARP resolution inside ip_send() can take time).
            if (first && ok)
                s->tx_timer_ms = now_ms();
            sent += chunk;
            continue;
        }

        if (now_ms() >= end)
        {
            net_leave();
            return sent ? (int)sent : NET_ERR_TIMEOUT;
        }
        net_delay_ms(2);
    }

    net_leave();
    return (int)sent;
}

int net_sock_recv(int sock, void *buf, u32 len, u32 timeout_ms)
{
    if (sock < 0 || sock >= NET_MAX_SOCKETS || !buf || len == 0)
        return NET_ERR_GENERIC;
    if (!net_enter())
        return NET_ERR_BUSY;

    NetSock *s = &socks[sock];
    if (!s->used)
    {
        net_leave();
        return NET_ERR_GENERIC;
    }

    u64 end = now_ms() + (timeout_ms ? timeout_ms : 5000);
    while (1)
    {
        net_poll();
        if (s->rx_len > 0)
        {
            u32 n = sock_rx_pop(s, (u8 *)buf, len);
            // Tell the peer that receive buffer space opened up. Without
            // this a zero/small advertised window can stall forever when
            // the peer fills the window and waits for an update.
            if (s->type == NET_SOCK_TCP &&
                (s->state == TCP_ESTAB || s->state == TCP_FIN_WAIT_1 ||
                 s->state == TCP_FIN_WAIT_2 || s->state == TCP_CLOSE_WAIT))
            {
                u32 space = sock_rx_space(s);
                if (space >= s->adv_win + 2 * TCP_MSS ||
                    (s->adv_win < 2 * TCP_MSS && space >= 2 * TCP_MSS))
                    tcp_request_ack(s);
            }
            net_leave();
            return (int)n;
        }
        if (s->peer_fin || s->state == TCP_CLOSE_WAIT)
        {
            net_leave();
            return 0; // clean EOF
        }
        if (s->peer_rst || s->state == TCP_CLOSED)
        {
            net_leave();
            return NET_ERR_RESET;
        }
        if (now_ms() >= end)
        {
            net_leave();
            return NET_ERR_TIMEOUT;
        }
        net_delay_ms(2);
    }
}

int net_sock_close(int sock)
{
    if (sock < 0 || sock >= NET_MAX_SOCKETS)
        return NET_ERR_GENERIC;
    if (!net_enter())
        return NET_ERR_BUSY;

    NetSock *s = &socks[sock];
    if (!s->used)
    {
        net_leave();
        return 0;
    }

    if (s->type == NET_SOCK_TCP &&
        (s->state == TCP_ESTAB || s->state == TCP_CLOSE_WAIT))
    {
        u32 fin_seq = s->snd_nxt;
        s->snd_nxt++;
        s->state = (s->state == TCP_ESTAB) ? TCP_FIN_WAIT_1 : TCP_LAST_ACK;

        u64 end = now_ms() + 2000;
        u64 last_fin = 0;
        bool fin_sent = false;
        while (now_ms() < end && s->state != TCP_CLOSED)
        {
            // Let tcp_retransmit_tick() drain any queued data first; FIN
            // is retransmitted until its ACK arrives.
            net_poll();
            if ((s->state == TCP_FIN_WAIT_1 || s->state == TCP_LAST_ACK) &&
                s->tx_len == 0 &&
                (!fin_sent || now_ms() - last_fin >= 200))
            {
                tcp_send_raw(s, fin_seq, TCP_FIN | TCP_ACK, NULL, 0);
                last_fin = now_ms();
                fin_sent = true;
            }
            net_delay_ms(5);
        }
    }

    s->used = false;
    s->state = TCP_CLOSED;
    s->tx_len = 0;
    s->rx_len = 0;
    s->ack_gen = 0;
    s->ack_done = 0;
    s->peer_fin = false;
    s->peer_rst = false;
    net_leave();
    return 0;
}

void net_close_pid(int pid)
{
    if (pid <= 0)
        return;
    for (int i = 0; i < NET_MAX_SOCKETS; i++)
    {
        if (socks[i].used && socks[i].owner_pid == pid)
            net_sock_close(i);
    }
}

// ---------------------------------------------------------------- HTTP

static int parse_url(const char *url, char *host, int hcap,
                     char *path, int pcap, u16 *port)
{
    const char *p = url;
    if (!strncmp(p, "http://", 7))
        p += 7;
    else if (!strncmp(p, "https://", 8))
        return -1;

    const char *slash = p;
    while (*slash && *slash != '/')
        slash++;

    const char *colon = p;
    while (*colon && *colon != ':' && *colon != '/')
        colon++;

    int hlen = (int)((colon < slash ? colon : slash) - p);
    if (hlen <= 0 || hlen >= hcap)
        return -1;
    memcpy(host, p, (usize)hlen);
    host[hlen] = 0;

    *port = 80;
    if (colon < slash && *colon == ':')
    {
        u32 v = 0;
        const char *q = colon + 1;
        while (*q >= '0' && *q <= '9')
            v = v * 10 + (u32)(*q++ - '0');
        if (q != slash || v == 0 || v > 65535)
            return -1;
        *port = (u16)v;
    }

    const char *pp = *slash ? slash : "/";
    int plen = 0;
    while (pp[plen] && plen < pcap - 1)
        plen++;
    memcpy(path, pp, (usize)plen);
    path[plen] = 0;
    return 0;
}

int net_http_get(const char *url, char *out, int cap)
{
    if (cap <= 1)
        return -1;

    char host[128];
    char path[256];
    u16 port;
    u32 ip;

    if (parse_url(url, host, sizeof(host), path, sizeof(path), &port) != 0)
        return -10;
    if (net_dns_resolve(host, &ip) != 0)
        return -14;

    int sock = net_sock_open(NET_SOCK_TCP, 0);
    if (sock < 0)
        return -4;
    if (net_sock_connect(sock, ip, port, 5000) != 0)
    {
        net_sock_close(sock);
        return -15;
    }

    char reqbuf[512];
    sbuf req = {reqbuf, sizeof(reqbuf), 0};
    sb_puts(&req, "GET ");
    sb_puts(&req, path);
    sb_puts(&req, " HTTP/1.0\r\nHost: ");
    sb_puts(&req, host);
    sb_puts(&req, "\r\nUser-Agent: xv6-rpi4\r\nConnection: close\r\n\r\n");

    if (net_sock_send(sock, reqbuf, (u32)req.len, 5000) != req.len)
    {
        net_sock_close(sock);
        return -16;
    }

    int total = 0;
    while (total < cap - 1)
    {
        int n = net_sock_recv(sock, out + total, (u32)(cap - 1 - total), 10000);
        if (n <= 0)
            break;
        total += n;
    }
    net_sock_close(sock);

    out[total] = 0;
    if (total <= 0)
        return -17;

    int body = 0;
    for (int i = 0; i + 3 < total; i++)
    {
        if (out[i] == '\r' && out[i + 1] == '\n' &&
            out[i + 2] == '\r' && out[i + 3] == '\n')
        {
            body = i + 4;
            break;
        }
    }
    if (body)
    {
        int n = total - body;
        memmove(out, out + body, (usize)n);
        out[n] = 0;
        total = n;
    }
    return total;
}

// ---------------------------------------------------------------- info/ping

int net_info(char *out, int cap)
{
    if (cap <= 1)
        return -1;
    if (!net_enter())
        return -4;

    int rc = -1;
    if (!net_ensure_driver())
        goto out;

    sbuf s = {out, cap, 0};
    bool up = genet_link_up();
    u32 speed = 0;
    u32 duplex = 0;
    genet_get_link(&speed, &duplex);

    // Diagnostic: if no frame has been queued yet, send a single broadcast
    // ARP probe. Running `net` alone then proves whether the GENET TX/DMA
    // path works, independent of the DHCP/HTTP code.
    {
        u32 p_tx_ok, p_tx_err, p_rx_ok, p_rx_bad;
        genet_get_stats(&p_tx_ok, &p_tx_err, &p_rx_ok, &p_rx_bad);
        if (up && p_tx_ok == 0 && p_tx_err == 0)
            arp_send(0xFFFFFFFFU, NULL, 1, NULL, 0);
    }

    sb_puts(&s, "eth0: ");
    sb_puts(&s, up ? "link up" : "link down");
    if (up)
    {
        sb_puts(&s, ", ");
        sb_putu(&s, speed);
        sb_puts(&s, " Mbps ");
        sb_puts(&s, duplex ? "full-duplex" : "half-duplex");
    }
    sb_puts(&s, "\nmac: ");
    for (int i = 0; i < 6; i++)
    {
        if (i)
            sb_putc(&s, ':');
        static const char hex[] = "0123456789abcdef";
        sb_putc(&s, hex[own_mac[i] >> 4]);
        sb_putc(&s, hex[own_mac[i] & 0xF]);
    }
    sb_puts(&s, "\nip:  ");
    sb_ip(&s, own_ip);
    sb_putc(&s, '/');
    u32 bits = 0;
    for (u32 m = own_mask; m; m <<= 1)
        bits += (m & 0x80000000U) ? 1 : 0;
    sb_putu(&s, bits);
    sb_puts(&s, "\ngw:  ");
    sb_ip(&s, own_gw);
    sb_puts(&s, "\ndns: ");
    sb_ip(&s, own_dns);

    u32 tx_ok, tx_err, rx_ok, rx_bad;
    genet_get_stats(&tx_ok, &tx_err, &rx_ok, &rx_bad);
    sb_puts(&s, "\nrx: ");
    sb_putu(&s, rx_ok);
    sb_puts(&s, " ok, ");
    sb_putu(&s, rx_bad);
    sb_puts(&s, " bad; tx: ");
    sb_putu(&s, tx_ok);
    sb_puts(&s, " ok, ");
    sb_putu(&s, tx_err);
    sb_puts(&s, " err");

    u32 tprod, tcons, rprod, rcons, tctrl, tstat, rctrl, rstat;
    genet_get_dma(&tprod, &tcons, &rprod, &rcons,
                  &tctrl, &tstat, &rctrl, &rstat);
    sb_puts(&s, "\ndma: tprod=");
    sb_putu(&s, tprod);
    sb_puts(&s, " tcons=");
    sb_putu(&s, tcons);
    sb_puts(&s, " rprod=");
    sb_putu(&s, rprod);
    sb_puts(&s, " rcons=");
    sb_putu(&s, rcons);
    sb_puts(&s, " tctl=0x");
    sb_puthex(&s, tctrl);
    sb_puts(&s, " tst=0x");
    sb_puthex(&s, tstat);
    sb_puts(&s, " rctl=0x");
    sb_puthex(&s, rctrl);
    sb_puts(&s, " rst=0x");
    sb_puthex(&s, rstat);

    u32 umac, rbuf, rcfg, rsz, rstart, rend, mibpkt, bca, pok, ovfl, rerr, rxd0;
    genet_get_rxdbg(&umac, &rbuf, &rcfg, &rsz, &rstart, &rend,
                    &mibpkt, &bca, &pok, &ovfl, &rerr, &rxd0);
    sb_puts(&s, "\nrxreg: umac=0x");
    sb_puthex(&s, umac);
    sb_puts(&s, " rbuf=0x");
    sb_puthex(&s, rbuf);
    sb_puts(&s, " rcfg=0x");
    sb_puthex(&s, rcfg);
    sb_puts(&s, " rsz=0x");
    sb_puthex(&s, rsz);
    sb_puts(&s, " rstart=0x");
    sb_puthex(&s, rstart);
    sb_puts(&s, " rend=0x");
    sb_puthex(&s, rend);
    sb_puts(&s, " d0=0x");
    sb_puthex(&s, rxd0);
    sb_puts(&s, "\nmib: pkt=");
    sb_putu(&s, mibpkt);
    sb_puts(&s, " bca=");
    sb_putu(&s, bca);
    sb_puts(&s, " pok=");
    sb_putu(&s, pok);
    sb_puts(&s, " ovfl=");
    sb_putu(&s, ovfl);
    sb_puts(&s, " err=");
    sb_putu(&s, rerr);
    {
        u32 lt, lr, ll;
        genet_get_loop(&lt, &lr, &ll);
        sb_puts(&s, "\nloop: tx=");
        sb_putu(&s, lt);
        sb_puts(&s, " rx=");
        sb_putu(&s, lr);
        sb_puts(&s, " len=");
        sb_putu(&s, ll);
    }
    {
        u32 bmcr, bmsr, adv, lpa, c1000, s1000;
        genet_get_phy(&bmcr, &bmsr, &adv, &lpa, &c1000, &s1000);
        sb_puts(&s, "\nphy: bmcr=0x");
        sb_puthex(&s, bmcr);
        sb_puts(&s, " bmsr=0x");
        sb_puthex(&s, bmsr);
        sb_puts(&s, " adv=0x");
        sb_puthex(&s, adv);
        sb_puts(&s, " lpa=0x");
        sb_puthex(&s, lpa);
        sb_puts(&s, " c1000=0x");
        sb_puthex(&s, c1000);
        sb_puts(&s, " s1000=0x");
        sb_puthex(&s, s1000);
    }

    sb_puts(&s, "\nbuild: ");
    sb_puts(&s, genet_build());
    sb_putc(&s, '\n');
    out[s.len] = 0;
    rc = s.len;
out:
    net_leave();
    return rc;
}

int net_ping(const char *host, char *out, int cap)
{
    if (cap <= 1)
        return -1;
    if (!net_enter())
        return -4;

    u32 ip;
    int rc = -1;
    sbuf s = {out, cap, 0};

    if (!net_ensure_driver())
        goto out;
    {
        u64 end = now_ms() + 3000;
        while (now_ms() < end && !genet_link_up())
            net_delay_ms(20);
        if (!genet_link_up())
            goto out;
    }
    if (!have_ip && dhcp_run() != 0)
        goto out;
    if (dns_resolve(host, &ip) != 0)
        goto out;

    sb_puts(&s, "PING ");
    sb_puts(&s, host);
    sb_puts(&s, " (");
    sb_ip(&s, ip);
    sb_puts(&s, "): 56 data bytes\n");

    u32 sent = 0, received = 0;
    for (u32 seq = 0; seq < 4; seq++)
    {
        icmp_hdr *ic = (icmp_hdr *)icmp_buf;
        memset(icmp_buf, 0, 64);
        ic->type = 8;
        ic->code = 0;
        ic->id = HTONS(PING_ID);
        ic->seq = HTONS((u16)seq);
        memcpy(icmp_buf + 8, "xv6-rpi4-ping", 13);
        ic->csum = HTONS(finish_sum(sum16(icmp_buf, 64, 0)));

        ping_src = ip;
        ping_id = PING_ID;
        ping_seq = (u16)seq;
        ping_got = false;
        ping_armed = true;

        u64 start = now_ms();
        if (!ip_send(ip, NET_IP_PROTO_ICMP, icmp_buf, 64))
        {
            ping_armed = false;
            break;
        }
        sent++;

        bool got = false;
        u64 end = now_ms() + 1000;
        while (now_ms() < end)
        {
            net_poll();
            if (ping_got)
            {
                got = true;
                break;
            }
            net_delay_ms(5);
        }
        ping_armed = false;
        if (got)
        {
            received++;
            sb_putu(&s, 64);
            sb_puts(&s, " bytes from ");
            sb_ip(&s, ip);
            sb_puts(&s, ": icmp_seq=");
            sb_putu(&s, seq);
            sb_puts(&s, " time=");
            sb_putu(&s, (u32)(now_ms() - start));
            sb_puts(&s, " ms\n");
        }
        else
        {
            sb_puts(&s, "Request timeout for icmp_seq ");
            sb_putu(&s, seq);
            sb_putc(&s, '\n');
        }
        net_delay_ms(200);
    }

    sb_puts(&s, "\n--- ");
    sb_puts(&s, host);
    sb_puts(&s, " ping statistics ---\n");
    sb_putu(&s, sent);
    sb_puts(&s, " packets transmitted, ");
    sb_putu(&s, received);
    sb_puts(&s, " packets received\n");
    rc = s.len;

out:
    out[s.len] = 0;
    net_leave();
    return rc;
}
