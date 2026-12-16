#include "net.h"

#include "aarch64.h"
#include "genet.h"
#include "printf.h"
#include "spinlock.h"
#include "string.h"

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

#define ARP_CACHE_SIZE 8
#define ARP_TIMEOUT_MS 60000

#define TCP_RX_SIZE 65536
#define TCP_MSS 1400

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

    arp_send(ip, NULL, 1, NULL, ip);

    u64 end = now_ms() + 1000;
    while (now_ms() < end)
    {
        net_poll();
        if (arp_lookup(ip, mac) == 0)
            return 0;
        net_delay_ms(10);
    }
    return -1;
}

static void arp_input(const u8 *frame, u32 len)
{
    if (len < 14 + sizeof(arp_hdr))
        return;
    const arp_hdr *a = (const arp_hdr *)(frame + 14);
    if (NTOHS(a->htype) != 1 || NTOHS(a->ptype) != ETH_IP ||
        a->hlen != 6 || a->plen != 4)
        return;

    u32 spa, tpa;
    memcpy(&spa, a->spa, 4);
    memcpy(&tpa, a->tpa, 4);
    spa = NTOHL(spa);
    tpa = NTOHL(tpa);

    arp_cache_add(spa, a->sha);

    if (NTOHS(a->op) == 1 && have_ip && tpa == own_ip)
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

static void udp_send(u32 dst, u16 sport, u16 dport, const void *payload, u32 len)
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

    ip_send(dst, NET_IP_PROTO_UDP, udp_buf, 8 + len);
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
static u16 dns_sport = 53000;
static bool dns_got;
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
    dns_id = ++dns_counter;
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

    dns_got = false;
    udp_send(own_dns, dns_sport, 53, dns_buf, off);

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
        if (now_ms() - last > 1000)
        {
            udp_send(own_dns, dns_sport, 53, dns_buf, off);
            last = now_ms();
        }
        net_delay_ms(10);
    }
    return -1;
}

// ---------------------------------------------------------------- TCP

enum
{
    TCP_CLOSED = 0,
    TCP_SYN_SENT,
    TCP_ESTAB,
    TCP_CLOSE_WAIT,
};

static int tcp_state;
static u32 tcp_sip;
static u32 tcp_dip;
static u16 tcp_sport;
static u16 tcp_dport;
static u32 tcp_snd_nxt;
static u32 tcp_rcv_nxt;
static u8 tcp_rx[TCP_RX_SIZE];
static u32 tcp_rx_len;
static bool tcp_fin;

static bool tcp_send_seg(u8 flags, const void *data, u32 len)
{
    if (20 + len > 1480)
        return false;

    tcp_hdr *t = (tcp_hdr *)tcp_buf;
    t->sport = HTONS(tcp_sport);
    t->dport = HTONS(tcp_dport);
    t->seq = HTONL(tcp_snd_nxt);
    t->ack = HTONL(tcp_rcv_nxt);
    t->off = 5 << 4;
    t->flags = flags;
    t->win = HTONS(4096);
    t->csum = 0;
    t->urg = 0;
    if (len)
        memcpy(tcp_buf + 20, data, len);

    // Pseudo-header + TCP segment checksum.
    u8 pseudo[12];
    u32 s = HTONL(tcp_sip);
    u32 d = HTONL(tcp_dip);
    memcpy(pseudo, &s, 4);
    memcpy(pseudo + 4, &d, 4);
    pseudo[8] = 0;
    pseudo[9] = NET_IP_PROTO_TCP;
    u16 seglen = (u16)(20 + len);
    pseudo[10] = (u8)(seglen >> 8);
    pseudo[11] = (u8)seglen;

    u32 sum = sum16(pseudo, 12, 0);
    sum = sum16(tcp_buf, 20 + len, sum);
    t->csum = HTONS(finish_sum(sum));

    u32 advance = len;
    if (flags & (TCP_SYN | TCP_FIN))
        advance++;
    if (!ip_send(tcp_dip, NET_IP_PROTO_TCP, tcp_buf, 20 + len))
        return false;
    tcp_snd_nxt += advance;
    return true;
}

static void tcp_input(u32 src, const u8 *p, u32 len)
{
    if (len < 20 || tcp_state == TCP_CLOSED)
        return;
    const tcp_hdr *t = (const tcp_hdr *)p;
    if (NTOHS(t->sport) != tcp_dport || NTOHS(t->dport) != tcp_sport)
        return;
    if (src != tcp_dip)
        return;

    u32 doff = (u32)(t->off >> 4) * 4;
    if (doff < 20 || doff > len)
        return;

    // Verify the TCP checksum over the IPv4 pseudo-header and segment.
    u8 pseudo[12];
    u32 ps = HTONL(src);
    u32 pd = HTONL(tcp_sip);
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
    const u8 *data = p + doff;
    u32 dlen = len - doff;

    if (flags & TCP_RST)
    {
        tcp_state = TCP_CLOSED;
        tcp_fin = true;
        return;
    }

    if (tcp_state == TCP_SYN_SENT)
    {
        if ((flags & (TCP_SYN | TCP_ACK)) == (TCP_SYN | TCP_ACK) &&
            ack == tcp_snd_nxt)
        {
            tcp_rcv_nxt = seq + 1;
            tcp_state = TCP_ESTAB;
            tcp_send_seg(TCP_ACK, NULL, 0);
        }
        return;
    }

    if (tcp_state != TCP_ESTAB && tcp_state != TCP_CLOSE_WAIT)
        return;

    if (dlen)
    {
        if (seq == tcp_rcv_nxt)
        {
            u32 room = TCP_RX_SIZE - tcp_rx_len;
            u32 take = dlen < room ? dlen : room;
            if (take)
            {
                memcpy(tcp_rx + tcp_rx_len, data, take);
                tcp_rx_len += take;
            }
            tcp_rcv_nxt += dlen;
            tcp_send_seg(TCP_ACK, NULL, 0);
        }
        else
        {
            // Duplicate or out-of-order: repeat our ACK, the peer retries.
            tcp_send_seg(TCP_ACK, NULL, 0);
        }
    }

    if ((flags & TCP_FIN) && seq + dlen == tcp_rcv_nxt)
    {
        tcp_rcv_nxt++;
        tcp_fin = true;
        tcp_state = TCP_CLOSE_WAIT;
        tcp_send_seg(TCP_ACK, NULL, 0);
    }
}

static int tcp_connect(u32 ip, u16 port)
{
    u32 isn = (u32)get_timestamp();

    tcp_state = TCP_SYN_SENT;
    tcp_dip = ip;
    tcp_dport = port;
    tcp_sip = own_ip;
    tcp_sport = (u16)(40000 + (++dhcp_counter % 20000));
    tcp_snd_nxt = isn;
    tcp_rcv_nxt = 0;
    tcp_rx_len = 0;
    tcp_fin = false;

    if (!tcp_send_seg(TCP_SYN, NULL, 0))
    {
        tcp_state = TCP_CLOSED;
        return -1;
    }

    u64 last = now_ms();
    u64 end = last + 3000;
    while (now_ms() < end)
    {
        net_poll();
        if (tcp_state == TCP_ESTAB)
            return 0;
        if (tcp_state == TCP_CLOSED)
            return -1;
        if (now_ms() - last > 1000)
        {
            tcp_snd_nxt = isn; // retransmit the same SYN sequence number
            tcp_send_seg(TCP_SYN, NULL, 0);
            last = now_ms();
        }
        net_delay_ms(10);
    }
    tcp_state = TCP_CLOSED;
    return -1;
}

static int tcp_read(u8 *dst, u32 cap)
{
    u32 n = tcp_rx_len < cap ? tcp_rx_len : cap;
    if (!n)
        return 0;
    memcpy(dst, tcp_rx, n);
    memmove(tcp_rx, tcp_rx + n, tcp_rx_len - n);
    tcp_rx_len -= n;
    return (int)n;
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

    (void)src;
    if (dport == 68)
        dhcp_input(payload, plen);
    else if (sport == 53 && dport == dns_sport)
        dns_input(payload, plen);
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
    // Before DHCP completes, accept unicast replies too (some servers send
    // the ACK to the offered address even when the broadcast flag is set).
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

    // Cache the sender so replies do not need a fresh ARP exchange.
    const ip_hdr *ip = (const ip_hdr *)(frame + 14);
    if (len >= 34)
    {
        u32 src;
        memcpy(&src, ip->src, 4);
        arp_cache_add(NTOHL(src), e->src);
    }
    ip_input(frame + 14, len - 14);
}

static void net_poll(void)
{
    if (poll_depth)
        return;
    poll_depth = 1;

    genet_update_link();
    for (int i = 0; i < 8; i++)
    {
        int n = genet_recv(rx_frame, sizeof(rx_frame));
        if (n <= 0)
            break;
        eth_input(rx_frame, (u32)n);
    }

    poll_depth = 0;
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
    if (!net_enter())
        return -4;

    char host[128];
    char path[256];
    u16 port;
    u32 ip;
    int rc = -1;
    sbuf req;

    if (parse_url(url, host, sizeof(host), path, sizeof(path), &port) != 0)
    {
        net_leave();
        return -10;
    }

    if (!net_ensure_driver())
    {
        rc = -11; // driver init failed
        goto out;
    }
    {
        u64 end = now_ms() + 3000;
        while (now_ms() < end && !genet_link_up())
            net_delay_ms(20);
        if (!genet_link_up())
        {
            rc = -12; // link never came up
            goto out;
        }
    }
    if (!have_ip && dhcp_run() != 0)
    {
        rc = -13; // DHCP failed
        goto out;
    }
    if (dns_resolve(host, &ip) != 0)
    {
        rc = -14; // DNS failed
        goto out;
    }
    if (tcp_connect(ip, port) != 0)
    {
        rc = -15; // TCP connect failed
        goto out;
    }

    req.buf = (char *)tx_frame;
    req.cap = 512;
    req.len = 0;
    sb_puts(&req, "GET ");
    sb_puts(&req, path);
    sb_puts(&req, " HTTP/1.0\r\nHost: ");
    sb_puts(&req, host);
    sb_puts(&req, "\r\nUser-Agent: xv6-rpi4\r\nConnection: close\r\n\r\n");
    if (!tcp_send_seg(TCP_PSH | TCP_ACK, tx_frame, (u32)req.len))
    {
        rc = -16; // TCP send failed
        goto out;
    }

    int total = 0;
    u64 end = now_ms() + 10000;
    while (now_ms() < end && total < cap - 1)
    {
        net_poll();
        int n = tcp_read((u8 *)out + total, (u32)(cap - 1 - total));
        if (n > 0)
        {
            total += n;
            continue;
        }
        if (tcp_fin)
            break;
        net_delay_ms(10);
    }
    if (tcp_state == TCP_ESTAB || tcp_state == TCP_CLOSE_WAIT)
        tcp_send_seg(TCP_FIN | TCP_ACK, NULL, 0);
    tcp_state = TCP_CLOSED;

    out[total] = 0;
    if (total <= 0)
    {
        rc = -17; // connected but no response data
        goto out;
    }

    // Drop the HTTP headers; the browser only renders the body.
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
    rc = total;

out:
    if (tcp_state == TCP_ESTAB || tcp_state == TCP_CLOSE_WAIT)
    {
        tcp_send_seg(TCP_FIN | TCP_ACK, NULL, 0);
        tcp_state = TCP_CLOSED;
    }
    net_leave();
    return rc;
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
