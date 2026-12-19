// Full IPv4/TCP/UDP/DNS/DHCP stack via lwIP (NO_SYS polled raw API) over GENET.
// This replaces the old compact net.c while keeping the same kernel/public API.

#include "net.h"

#include "aarch64.h"
#include "genet.h"
#include "printf.h"
#include "rng.h"
#include "spinlock.h"
#include "string.h"
#include "walltime.h"

#include "lwip/init.h"
#include "lwip/netif.h"
#include "lwip/etharp.h"
#include "netif/ethernet.h"
#include "lwip/timeouts.h"
#include "lwip/dhcp.h"
#include "lwip/dns.h"
#include "lwip/tcp.h"
#include "lwip/udp.h"
#include "lwip/raw.h"
#include "lwip/icmp.h"
#include "lwip/ip4_addr.h"
#include "lwip/ip_addr.h"
#include "lwip/inet_chksum.h"
#include "lwip/pbuf.h"
#include "lwip/sys.h"

#define NET_MAX_SOCKETS 12
#define SOCK_RX_SIZE   32768
#define SOCK_TX_SIZE   16384
#define FRAME_MAX      1600
#define PING_ID        0x1234

static struct netif nif;
static bool lwip_inited;
static bool have_ip;
static u32 own_ip, own_mask, own_gw, own_dns;
static u8 own_mac[6];
static u64 clk_freq;
static bool link_state;

static volatile int net_busy;
static struct spinlock net_lock = {0, "net", 0};

static u8 rx_frame[FRAME_MAX];
static u8 tx_frame[FRAME_MAX];

static u64 now_ms(void)
{
    if (!clk_freq)
    {
        clk_freq = get_clock_frequency();
        if (!clk_freq)
            clk_freq = 54000000ULL;
    }
    return get_timestamp() * 1000ULL / clk_freq;
}

u32_t sys_now(void)
{
    return (u32_t)now_ms();
}

static void net_delay_ms(u32 ms)
{
    u64 end = now_ms() + ms;
    while (now_ms() < end)
        arch_yield();
}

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

static int parse_ipv4(const char *s, u32 *out)
{
    u32 v = 0;
    for (u32 part = 0; part < 4; part++)
    {
        u32 n = 0, digits = 0;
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

static void make_ip4(ip4_addr_t *a, u32 hostorder)
{
    IP4_ADDR(a, (hostorder >> 24) & 0xFF, (hostorder >> 16) & 0xFF,
             (hostorder >> 8) & 0xFF, hostorder & 0xFF);
}

static void make_ipaddr(ip_addr_t *a, u32 hostorder)
{
    ip_addr_set_zero(a);
    ip_2_ip4(a)->addr = lwip_htonl(hostorder);
}

// ---------------------------------------------------------------- netif

static err_t netif_linkoutput(struct netif *netif, struct pbuf *p)
{
    (void)netif;
    if (!p || p->tot_len > sizeof(tx_frame))
        return ERR_BUF;
    pbuf_copy_partial(p, tx_frame, p->tot_len, 0);
    return genet_send(tx_frame, p->tot_len) ? ERR_OK : ERR_IF;
}

static err_t netif_init_cb(struct netif *netif)
{
    netif->name[0] = 'e';
    netif->name[1] = 'n';
    netif->output = etharp_output;
    netif->linkoutput = netif_linkoutput;
    netif->mtu = 1500;
    netif->hwaddr_len = 6;
    genet_get_mac(netif->hwaddr);
    for (int i = 0; i < 6; i++)
        own_mac[i] = netif->hwaddr[i];
    netif->flags = NETIF_FLAG_BROADCAST | NETIF_FLAG_ETHARP;
    return ERR_OK;
}

static void netif_status_cb(struct netif *netif)
{
    const ip4_addr_t *a = netif_ip4_addr(netif);
    if (!a || ip4_addr_isany_val(*a))
    {
        have_ip = false;
        return;
    }
    own_ip = lwip_ntohl(ip4_addr_get_u32(a));
    own_mask = lwip_ntohl(ip4_addr_get_u32(netif_ip4_netmask(netif)));
    own_gw = lwip_ntohl(ip4_addr_get_u32(netif_ip4_gw(netif)));
    const ip_addr_t *d = dns_getserver(0);
    if (d && IP_IS_V4(d))
        own_dns = lwip_ntohl(ip4_addr_get_u32(ip_2_ip4(d)));
    have_ip = true;
}

static void lwip_poll_inner(void)
{
    if (!lwip_inited)
        return;

    genet_update_link();
    bool up = genet_link_up();
    if (up != link_state)
    {
        link_state = up;
        if (up)
            netif_set_link_up(&nif);
        else
            netif_set_link_down(&nif);
    }

    for (int i = 0; i < 128; i++)
    {
        int n = genet_recv(rx_frame, sizeof(rx_frame));
        if (n <= 0)
            break;
        struct pbuf *p = pbuf_alloc(PBUF_RAW, (u16_t)n, PBUF_POOL);
        if (!p)
            continue;
        pbuf_take(p, rx_frame, (u16_t)n);
        if (nif.input(p, &nif) != ERR_OK)
            pbuf_free(p);
    }

    sys_check_timeouts();
}

static bool lwip_ensure_init(void)
{
    if (lwip_inited)
        return true;
    if (!genet_init())
        return false;

    lwip_init();
    ip4_addr_t ip, mask, gw;
    IP4_ADDR(&ip, 0, 0, 0, 0);
    IP4_ADDR(&mask, 0, 0, 0, 0);
    IP4_ADDR(&gw, 0, 0, 0, 0);

    if (!netif_add(&nif, &ip, &mask, &gw, NULL, netif_init_cb, ethernet_input))
        return false;
    netif_set_default(&nif);
    netif_set_status_callback(&nif, netif_status_cb);
    netif_set_up(&nif);
    link_state = genet_link_up();
    if (link_state)
        netif_set_link_up(&nif);

    lwip_inited = true;
    return true;
}

static int wait_link(u32 timeout_ms)
{
    u64 end = now_ms() + timeout_ms;
    while (now_ms() < end)
    {
        lwip_poll_inner();
        if (genet_link_up())
            return 0;
        net_delay_ms(20);
    }
    return -1;
}

static int dhcp_run(u32 timeout_ms)
{
    if (have_ip)
        return 0;
    if (!link_state)
        return -1;
    if (dhcp_start(&nif) != ERR_OK)
        return -1;

    u64 end = now_ms() + timeout_ms;
    while (now_ms() < end)
    {
        lwip_poll_inner();
        if (have_ip)
            return 0;
        net_delay_ms(10);
    }
    return -1;
}

static int ensure_ready(void)
{
    if (!lwip_ensure_init())
        return NET_ERR_GENERIC;
    if (wait_link(3000) != 0)
        return NET_ERR_TIMEOUT;
    if (!have_ip && dhcp_run(20000) != 0)
        return NET_ERR_TIMEOUT;
    return 0;
}

int net_configured(void)
{
    return have_ip ? 1 : 0;
}

int net_config(u32 ip, u32 mask, u32 gw, u32 dns)
{
    if (!ip || !mask)
        return -1;
    if (!net_enter())
        return NET_ERR_BUSY;
    if (!lwip_ensure_init())
    {
        net_leave();
        return NET_ERR_GENERIC;
    }

    dhcp_stop(&nif);
    ip4_addr_t a, m, g;
    make_ip4(&a, ip);
    make_ip4(&m, mask);
    make_ip4(&g, gw);
    netif_set_addr(&nif, &a, &m, &g);

    own_ip = ip;
    own_mask = mask;
    own_gw = gw;
    own_dns = dns ? dns : 0x08080808U;
    have_ip = true;

    ip_addr_t d;
    make_ipaddr(&d, own_dns);
    dns_setserver(0, &d);
    make_ipaddr(&d, 0x01010101U);
    dns_setserver(1, &d);
    make_ipaddr(&d, 0x08080808U);
    dns_setserver(2, &d);

    net_leave();
    return 0;
}

int net_dhcp(void)
{
    if (!net_enter())
        return NET_ERR_BUSY;
    if (!lwip_ensure_init())
    {
        net_leave();
        return NET_ERR_GENERIC;
    }
    if (wait_link(3000) != 0)
    {
        net_leave();
        return NET_ERR_TIMEOUT;
    }
    int r = dhcp_run(20000) == 0 ? 0 : -1;
    net_leave();
    return r;
}

// ---------------------------------------------------------------- sockets

typedef struct
{
    bool used;
    int type;
    int owner_pid;
    struct tcp_pcb *tpcb;
    struct udp_pcb *upcb;
    bool connecting;
    bool connected;
    bool error;
    bool peer_fin;
    u32 dip;
    u16 dport;
    u32 sip;

    u8 rx[SOCK_RX_SIZE];
    u32 rx_head;
    u32 rx_tail;
    u32 rx_len;
} LwipSock;

static LwipSock socks[NET_MAX_SOCKETS];

static u32 sock_rx_space(const LwipSock *s)
{
    return SOCK_RX_SIZE - s->rx_len;
}

static void sock_rx_push(LwipSock *s, const u8 *data, u32 len)
{
    u32 first = SOCK_RX_SIZE - s->rx_tail;
    if (first > len)
        first = len;
    memcpy(s->rx + s->rx_tail, data, first);
    if (first < len)
        memcpy(s->rx, data + first, len - first);
    s->rx_tail = (s->rx_tail + len) % SOCK_RX_SIZE;
    s->rx_len += len;
}

static u32 sock_rx_pop(LwipSock *s, u8 *dst, u32 cap)
{
    u32 n = s->rx_len < cap ? s->rx_len : cap;
    u32 first = SOCK_RX_SIZE - s->rx_head;
    if (first > n)
        first = n;
    memcpy(dst, s->rx + s->rx_head, first);
    if (first < n)
        memcpy(dst + first, s->rx, n - first);
    s->rx_head = (s->rx_head + n) % SOCK_RX_SIZE;
    s->rx_len -= n;
    return n;
}

static err_t sock_tcp_recv(void *arg, struct tcp_pcb *pcb, struct pbuf *p, err_t err)
{
    LwipSock *s = (LwipSock *)arg;
    (void)pcb;
    if (!s)
    {
        if (p)
            pbuf_free(p);
        return ERR_OK;
    }
    if (!p)
    {
        s->peer_fin = true;
        return ERR_OK;
    }
    if (err != ERR_OK)
    {
        pbuf_free(p);
        return ERR_OK;
    }
    if (p->tot_len > sock_rx_space(s))
    {
        pbuf_free(p);
        return ERR_MEM;
    }
    u32 len = p->tot_len;
    u32 first = SOCK_RX_SIZE - s->rx_tail;
    if (first > len)
        first = len;
    pbuf_copy_partial(p, s->rx + s->rx_tail, (u16_t)first, 0);
    if (first < len)
        pbuf_copy_partial(p, s->rx, (u16_t)(len - first), (u16_t)first);
    s->rx_tail = (s->rx_tail + len) % SOCK_RX_SIZE;
    s->rx_len += len;
    pbuf_free(p);
    // Window is reopened by net_sock_recv() with tcp_recved().
    return ERR_OK;
}

static void sock_tcp_err(void *arg, err_t err)
{
    LwipSock *s = (LwipSock *)arg;
    (void)err;
    if (!s)
        return;
    s->tpcb = NULL;
    s->error = true;
    s->connected = false;
    s->peer_fin = true;
}

static err_t sock_tcp_connected(void *arg, struct tcp_pcb *pcb, err_t err)
{
    LwipSock *s = (LwipSock *)arg;
    (void)pcb;
    if (!s)
        return ERR_OK;
    s->connecting = false;
    if (err == ERR_OK)
        s->connected = true;
    else
        s->error = true;
    return ERR_OK;
}

static void sock_udp_recv(void *arg, struct udp_pcb *pcb, struct pbuf *p,
                          const ip_addr_t *addr, u16_t port)
{
    LwipSock *s = (LwipSock *)arg;
    (void)pcb;
    (void)addr;
    (void)port;
    if (!s || !p)
    {
        if (p)
            pbuf_free(p);
        return;
    }
    u32 len = p->tot_len;
    if (len <= sock_rx_space(s))
    {
        u32 first = SOCK_RX_SIZE - s->rx_tail;
        if (first > len)
            first = len;
        pbuf_copy_partial(p, s->rx + s->rx_tail, (u16_t)first, 0);
        if (first < len)
            pbuf_copy_partial(p, s->rx, (u16_t)(len - first), (u16_t)first);
        s->rx_tail = (s->rx_tail + len) % SOCK_RX_SIZE;
        s->rx_len += len;
    }
    pbuf_free(p);
}

int net_sock_open(int type, int owner_pid)
{
    if (type != NET_SOCK_TCP && type != NET_SOCK_UDP)
        return NET_ERR_GENERIC;
    if (!net_enter())
        return NET_ERR_BUSY;
    if (!lwip_ensure_init())
    {
        net_leave();
        return NET_ERR_GENERIC;
    }
    int idx = -1;
    for (int i = 0; i < NET_MAX_SOCKETS; i++)
    {
        if (!socks[i].used)
        {
            memset(&socks[i], 0, sizeof(socks[i]));
            socks[i].used = true;
            socks[i].type = type;
            socks[i].owner_pid = owner_pid;
            idx = i;
            break;
        }
    }
    net_leave();
    return idx;
}

static void sock_cleanup(LwipSock *s)
{
    if (s->tpcb)
    {
        tcp_arg(s->tpcb, NULL);
        tcp_recv(s->tpcb, NULL);
        tcp_err(s->tpcb, NULL);
        if (tcp_close(s->tpcb) != ERR_OK)
            tcp_abort(s->tpcb);
        s->tpcb = NULL;
    }
    if (s->upcb)
    {
        udp_remove(s->upcb);
        s->upcb = NULL;
    }
    s->used = false;
}

int net_sock_connect(int sock, u32 ip, u16 port, u32 timeout_ms)
{
    if (sock < 0 || sock >= NET_MAX_SOCKETS)
        return NET_ERR_GENERIC;
    if (!net_enter())
        return NET_ERR_BUSY;
    int ready = ensure_ready();
    if (ready != 0)
    {
        net_leave();
        return ready;
    }
    LwipSock *s = &socks[sock];
    if (!s->used)
    {
        net_leave();
        return NET_ERR_GENERIC;
    }

    s->dip = ip;
    s->dport = port;
    s->sip = own_ip;
    s->rx_head = s->rx_tail = s->rx_len = 0;
    s->peer_fin = false;
    s->error = false;
    s->connected = false;
    s->connecting = false;

    if (s->type == NET_SOCK_UDP)
    {
        if (!s->upcb)
        {
            s->upcb = udp_new();
            if (!s->upcb)
            {
                net_leave();
                return NET_ERR_GENERIC;
            }
            udp_recv(s->upcb, sock_udp_recv, s);
        }
        ip_addr_t a;
        make_ipaddr(&a, ip);
        if (udp_bind(s->upcb, IP_ADDR_ANY, 0) != ERR_OK ||
            udp_connect(s->upcb, &a, port) != ERR_OK)
        {
            net_leave();
            return NET_ERR_GENERIC;
        }
        s->connected = true;
        net_leave();
        return 0;
    }

    s->tpcb = tcp_new();
    if (!s->tpcb)
    {
        net_leave();
        return NET_ERR_GENERIC;
    }
    tcp_arg(s->tpcb, s);
    tcp_recv(s->tpcb, sock_tcp_recv);
    tcp_err(s->tpcb, sock_tcp_err);

    ip_addr_t a;
    make_ipaddr(&a, ip);
    s->connecting = true;
    if (tcp_connect(s->tpcb, &a, port, sock_tcp_connected) != ERR_OK)
    {
        sock_cleanup(s);
        net_leave();
        return NET_ERR_GENERIC;
    }

    u64 end = now_ms() + (timeout_ms ? timeout_ms : 10000);
    while (now_ms() < end)
    {
        lwip_poll_inner();
        if (s->connected)
        {
            net_leave();
            return 0;
        }
        if (s->error || !s->tpcb)
        {
            sock_cleanup(s);
            net_leave();
            return NET_ERR_RESET;
        }
        net_delay_ms(5);
    }

    sock_cleanup(s);
    net_leave();
    return NET_ERR_TIMEOUT;
}

int net_sock_send(int sock, const void *buf, u32 len, u32 timeout_ms)
{
    if (sock < 0 || sock >= NET_MAX_SOCKETS || (!buf && len > 0))
        return NET_ERR_GENERIC;
    if (!net_enter())
        return NET_ERR_BUSY;
    LwipSock *s = &socks[sock];
    if (!s->used || !s->connected)
    {
        net_leave();
        return NET_ERR_GENERIC;
    }

    if (s->type == NET_SOCK_UDP)
    {
        if (!s->upcb)
        {
            net_leave();
            return NET_ERR_GENERIC;
        }
        struct pbuf *p = pbuf_alloc(PBUF_TRANSPORT, (u16_t)len, PBUF_RAM);
        if (!p)
        {
            net_leave();
            return NET_ERR_GENERIC;
        }
        pbuf_take(p, buf, (u16_t)len);
        err_t e = udp_send(s->upcb, p);
        pbuf_free(p);
        net_leave();
        return e == ERR_OK ? (int)len : NET_ERR_GENERIC;
    }

    if (!s->tpcb)
    {
        net_leave();
        return NET_ERR_GENERIC;
    }

    u32 sent = 0;
    u64 end = now_ms() + (timeout_ms ? timeout_ms : 10000);
    while (sent < len)
    {
        u32 space = tcp_sndbuf(s->tpcb);
        if (space == 0)
        {
            if (now_ms() >= end)
                break;
            lwip_poll_inner();
            net_delay_ms(2);
            continue;
        }
        u32 chunk = len - sent;
        if (chunk > space)
            chunk = space;
        if (chunk > 1460)
            chunk = 1460;
        err_t e = tcp_write(s->tpcb, (const u8 *)buf + sent, (u16_t)chunk,
                            TCP_WRITE_FLAG_COPY);
        if (e == ERR_MEM)
        {
            if (now_ms() >= end)
                break;
            lwip_poll_inner();
            net_delay_ms(2);
            continue;
        }
        if (e != ERR_OK)
        {
            net_leave();
            return NET_ERR_GENERIC;
        }
        sent += chunk;
        tcp_output(s->tpcb);
    }

    net_leave();
    if (sent == 0)
        return NET_ERR_TIMEOUT;
    return (int)sent;
}

int net_sock_recv(int sock, void *buf, u32 len, u32 timeout_ms)
{
    if (sock < 0 || sock >= NET_MAX_SOCKETS || !buf || len == 0)
        return NET_ERR_GENERIC;
    if (!net_enter())
        return NET_ERR_BUSY;
    LwipSock *s = &socks[sock];
    if (!s->used)
    {
        net_leave();
        return NET_ERR_GENERIC;
    }

    u64 end = now_ms() + (timeout_ms ? timeout_ms : 10000);
    while (1)
    {
        lwip_poll_inner();
        if (s->rx_len > 0)
        {
            u32 n = sock_rx_pop(s, (u8 *)buf, len);
            if (s->type == NET_SOCK_TCP && s->tpcb)
            {
                // Reopen the advertised receive window once the app consumes.
                tcp_recved(s->tpcb, (u16_t)n);
                tcp_output(s->tpcb);
            }
            net_leave();
            return (int)n;
        }
        if (s->type == NET_SOCK_TCP && (s->peer_fin || s->error || !s->tpcb))
        {
            net_leave();
            return s->error ? NET_ERR_RESET : 0;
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
    LwipSock *s = &socks[sock];
    if (s->used)
        sock_cleanup(s);
    net_leave();
    return 0;
}

void net_close_pid(int pid)
{
    for (int i = 0; i < NET_MAX_SOCKETS; i++)
    {
        if (socks[i].used && socks[i].owner_pid == pid)
            net_sock_close(i);
    }
}

// ---------------------------------------------------------------- DNS / SNTP

static volatile bool dns_done;
static volatile bool dns_ok;
static ip_addr_t dns_ip;

static void dns_cb(const char *name, const ip_addr_t *ip, void *arg)
{
    (void)name;
    (void)arg;
    if (ip && IP_IS_V4(ip))
    {
        dns_ip = *ip;
        dns_ok = true;
    }
    else
    {
        dns_ok = false;
    }
    dns_done = true;
}

int net_dns_resolve(const char *host, u32 *out_ip)
{
    if (!host || !out_ip)
        return NET_ERR_GENERIC;
    u32 numeric;
    if (parse_ipv4(host, &numeric) == 0)
    {
        *out_ip = numeric;
        return 0;
    }
    if (!net_enter())
        return NET_ERR_BUSY;
    int ready = ensure_ready();
    if (ready != 0)
    {
        net_leave();
        return ready;
    }

    ip_addr_t addr;
    make_ipaddr(&addr, 0);
    dns_done = false;
    dns_ok = false;
    err_t e = dns_gethostbyname(host, &addr, dns_cb, NULL);
    if (e == ERR_OK && IP_IS_V4(&addr))
    {
        *out_ip = lwip_ntohl(ip4_addr_get_u32(ip_2_ip4(&addr)));
        net_leave();
        return 0;
    }
    if (e != ERR_INPROGRESS)
    {
        net_leave();
        return -1;
    }

    u64 end = now_ms() + 5000;
    while (now_ms() < end && !dns_done)
    {
        lwip_poll_inner();
        net_delay_ms(10);
    }
    int rc = -1;
    if (dns_done && dns_ok)
    {
        *out_ip = lwip_ntohl(ip4_addr_get_u32(ip_2_ip4(&dns_ip)));
        rc = 0;
    }
    net_leave();
    return rc;
}

int net_sntp_sync(void)
{
    int ready = ensure_ready();
    if (ready != 0)
        return ready;

    u32 ntp_ip = 0;
    if (net_dns_resolve("time.google.com", &ntp_ip) != 0 &&
        net_dns_resolve("pool.ntp.org", &ntp_ip) != 0)
        ntp_ip = (216U << 24) | (239U << 16) | (35U << 8) | 0U;

    int sock = net_sock_open(NET_SOCK_UDP, 0);
    if (sock < 0)
        return sock;
    if (net_sock_connect(sock, ntp_ip, 123, 2000) != 0)
    {
        net_sock_close(sock);
        return -1;
    }

    u8 pkt[48];
    memset(pkt, 0, sizeof(pkt));
    pkt[0] = 0x23;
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
                walltime_set_utc((u64)(sec1900 - 2208988800U));
                net_sock_close(sock);
                return 0;
            }
        }
    }
    net_sock_close(sock);
    return -1;
}

// ---------------------------------------------------------------- info / ping / HTTP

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

int net_info(char *out, int cap)
{
    if (cap <= 1)
        return -1;
    if (!net_enter())
        return NET_ERR_BUSY;
    if (!lwip_ensure_init())
    {
        net_leave();
        return -1;
    }
    lwip_poll_inner();

    sbuf s = {out, cap, 0};
    bool up = genet_link_up();
    u32 speed = 0, duplex = 0;
    genet_get_link(&speed, &duplex);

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
    static const char hex[] = "0123456789abcdef";
    for (int i = 0; i < 6; i++)
    {
        if (i)
            sb_putc(&s, ':');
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
    sb_puts(&s, "\nstack: lwIP 2.2.0\n");

    u32 tx_ok, tx_err, rx_ok, rx_bad;
    genet_get_stats(&tx_ok, &tx_err, &rx_ok, &rx_bad);
    sb_puts(&s, "rx: ");
    sb_putu(&s, rx_ok);
    sb_puts(&s, " ok, ");
    sb_putu(&s, rx_bad);
    sb_puts(&s, " bad; tx: ");
    sb_putu(&s, tx_ok);
    sb_puts(&s, " ok, ");
    sb_putu(&s, tx_err);
    sb_puts(&s, " err\n");
    out[s.len] = 0;
    int n = s.len;
    net_leave();
    return n;
}

static volatile bool ping_got;
static u16 ping_seq_seen;

static u8_t ping_recv_cb(void *arg, struct raw_pcb *pcb, struct pbuf *p,
                         const ip_addr_t *addr)
{
    (void)arg;
    (void)pcb;
    (void)addr;
    if (!p)
        return 0;
    if (p->len >= 8)
    {
        const u8 *ic = (const u8 *)p->payload;
        if (ic[0] == 0)
        {
            u16 id = ((u16)ic[4] << 8) | ic[5];
            u16 seq = ((u16)ic[6] << 8) | ic[7];
            if (id == PING_ID)
            {
                ping_got = true;
                ping_seq_seen = seq;
            }
        }
    }
    pbuf_free(p);
    return 1;
}

int net_ping(const char *host, char *out, int cap)
{
    if (cap <= 1)
        return -1;
    if (!net_enter())
        return NET_ERR_BUSY;
    int ready = ensure_ready();
    if (ready != 0)
    {
        net_leave();
        return ready;
    }

    // Resolve without re-entering the net lock (caller already holds it).
    u32 ip = 0;
    if (parse_ipv4(host, &ip) != 0)
    {
        ip_addr_t addr;
        make_ipaddr(&addr, 0);
        dns_done = false;
        dns_ok = false;
        err_t e = dns_gethostbyname(host, &addr, dns_cb, NULL);
        if (e == ERR_OK && IP_IS_V4(&addr))
            ip = lwip_ntohl(ip4_addr_get_u32(ip_2_ip4(&addr)));
        else if (e == ERR_INPROGRESS)
        {
            u64 dend = now_ms() + 5000;
            while (now_ms() < dend && !dns_done)
            {
                lwip_poll_inner();
                net_delay_ms(10);
            }
            if (dns_done && dns_ok)
                ip = lwip_ntohl(ip4_addr_get_u32(ip_2_ip4(&dns_ip)));
        }
    }
    if (!ip)
    {
        net_leave();
        return -1;
    }

    sbuf s = {out, cap, 0};
    sb_puts(&s, "PING ");
    sb_puts(&s, host);
    sb_puts(&s, " (");
    sb_ip(&s, ip);
    sb_puts(&s, "): 56 data bytes\n");

    struct raw_pcb *raw = raw_new(IP_PROTO_ICMP);
    if (!raw)
    {
        net_leave();
        return -1;
    }
    raw_recv(raw, ping_recv_cb, NULL);

    ip_addr_t dst;
    make_ipaddr(&dst, ip);
    u32 received = 0;
    for (u16 seq = 0; seq < 4; seq++)
    {
        u8 msg[64];
        memset(msg, 0, sizeof(msg));
        msg[0] = 8; // echo request
        msg[1] = 0;
        msg[4] = (PING_ID >> 8) & 0xFF;
        msg[5] = PING_ID & 0xFF;
        msg[6] = (seq >> 8) & 0xFF;
        msg[7] = seq & 0xFF;
        memcpy(msg + 8, "xv6-rpi4-ping", 13);
        u16 csum = inet_chksum(msg, 8 + 13);
        msg[2] = (csum >> 8) & 0xFF;
        msg[3] = csum & 0xFF;

        struct pbuf *p = pbuf_alloc(PBUF_IP, 8 + 13, PBUF_RAM);
        if (!p)
            break;
        pbuf_take(p, msg, 8 + 13);
        ping_got = false;
        raw_sendto(raw, p, &dst);
        pbuf_free(p);

        u64 start = now_ms();
        u64 end = start + 1000;
        while (now_ms() < end)
        {
            lwip_poll_inner();
            if (ping_got && ping_seq_seen == seq)
                break;
            net_delay_ms(5);
        }
        if (ping_got && ping_seq_seen == seq)
        {
            received++;
            sb_puts(&s, "64 bytes from ");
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

    raw_remove(raw);
    sb_puts(&s, "\n--- ");
    sb_puts(&s, host);
    sb_puts(&s, " ping statistics ---\n4 packets transmitted, ");
    sb_putu(&s, received);
    sb_puts(&s, " packets received\n");
    out[s.len] = 0;
    int n = s.len;
    net_leave();
    return n;
}

// Legacy kernel HTTP fetcher. The user-space browser/testhttps use the TLS
// client; this keeps the old SYS_net_http API for plain HTTP.
int net_http_get(const char *url, char *out, int cap)
{
    if (!url || !out || cap <= 1)
        return -1;
    if (strncmp(url, "http://", 7) != 0)
        return -1;
    const char *p = url + 7;
    char host[128];
    int hl = 0;
    while (*p && *p != ':' && *p != '/' && hl < (int)sizeof(host) - 1)
        host[hl++] = *p++;
    host[hl] = 0;
    u16 port = 80;
    if (*p == ':')
    {
        p++;
        port = 0;
        while (*p >= '0' && *p <= '9')
            port = (u16)(port * 10 + (*p++ - '0'));
    }
    const char *path = *p ? p : "/";

    u32 ip;
    if (net_dns_resolve(host, &ip) != 0)
        return -3;
    int sock = net_sock_open(NET_SOCK_TCP, 0);
    if (sock < 0)
        return -4;
    if (net_sock_connect(sock, ip, port, 10000) != 0)
    {
        net_sock_close(sock);
        return -4;
    }

    char req[512];
    int rl = 0;
    const char *a = "GET ";
    while (*a) req[rl++] = *a++;
    while (*path && rl < 400) req[rl++] = *path++;
    a = " HTTP/1.0\r\nHost: ";
    while (*a) req[rl++] = *a++;
    for (int i = 0; host[i] && rl < 490; i++) req[rl++] = host[i];
    a = "\r\nConnection: close\r\n\r\n";
    while (*a && rl < 510) req[rl++] = *a++;
    if (net_sock_send(sock, req, (u32)rl, 10000) != rl)
    {
        net_sock_close(sock);
        return -8;
    }

    int total = 0;
    while (total < cap - 1)
    {
        int n = net_sock_recv(sock, out + total, (u32)(cap - 1 - total), 10000);
        if (n == 0)
            break;
        if (n < 0)
        {
            net_sock_close(sock);
            return -8;
        }
        total += n;
    }
    net_sock_close(sock);
    out[total] = 0;

    for (int i = 0; i + 3 < total; i++)
    {
        if (out[i] == '\r' && out[i + 1] == '\n' &&
            out[i + 2] == '\r' && out[i + 3] == '\n')
        {
            int body = i + 4;
            int n = total - body;
            memmove(out, out + body, (usize)n);
            out[n] = 0;
            return n;
        }
    }
    return -9;
}
