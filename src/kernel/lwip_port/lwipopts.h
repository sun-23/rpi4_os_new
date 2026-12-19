#pragma once

/* lwIP options for the xv6-rpi4 kernel: NO_SYS polled raw API. */

#define NO_SYS                          1
#define LWIP_SOCKET                     0
#define LWIP_NETCONN                    0
#define LWIP_NETIF_API                  0
#define SYS_LIGHTWEIGHT_PROT            0

#define MEM_ALIGNMENT                   8
#define MEM_SIZE                        (512 * 1024)
#define MEMP_NUM_PBUF                   64
#define MEMP_NUM_UDP_PCB                16
#define MEMP_NUM_TCP_PCB                16
#define MEMP_NUM_TCP_PCB_LISTEN         4
#define MEMP_NUM_TCP_SEG                64
#define MEMP_NUM_SYS_TIMEOUT            16
#define MEMP_NUM_NETBUF                 16

#define PBUF_POOL_SIZE                  64
#define PBUF_POOL_BUFSIZE               1536

#define LWIP_TCP                        1
#define LWIP_UDP                        1
#define LWIP_RAW                        1
#define LWIP_ICMP                       1
#define LWIP_IGMP                       0
#define LWIP_DNS                        1
#define LWIP_DHCP                       1
#define LWIP_ARP                        1
#define LWIP_ETHERNET                   1
#define LWIP_IPV4                       1
#define LWIP_IPV6                       0
#define LWIP_AUTOIP                     0
#define LWIP_ACD                        0
#define LWIP_HAVE_LOOPIF                0
#define LWIP_NETIF_LOOPBACK             0
#define LWIP_STATS                      0
#define LWIP_DEBUG                      0
#define LWIP_TCPIP_CORE_LOCKING         0
#define LWIP_CALLBACK_API               1
#define LWIP_TIMERS                     1
#define LWIP_ALTCP                      0

#define TCP_MSS                         1460
#define TCP_WND                         (16 * 1024)
#define TCP_SND_BUF                     (16 * 1024)
#define TCP_SND_QUEUELEN                32
#define TCP_QUEUE_OOSEQ                 1
#define TCP_LISTEN_BACKLOG              0
#define LWIP_TCP_KEEPALIVE              0
#define LWIP_TCP_TIMESTAMPS             0
#define LWIP_WND_SCALE                  0

#define LWIP_NETIF_STATUS_CALLBACK      1
#define LWIP_NETIF_LINK_CALLBACK        1
#define LWIP_NETIF_TX_SINGLE_PBUF       1
#define LWIP_DHCP_DOES_ACD_CHECK        0
#define LWIP_DHCP_GET_NTP_SRV           0
#define LWIP_DNS_SUPPORT_MDNS_QUERIES   0
#define LWIP_DNS_SECURE                 0
#define DNS_MAX_SERVERS                 4
#define LWIP_RANDOMIZE_INITIAL_LOCAL_PORTS 1
#define LWIP_CHECKSUM_ON_COPY           0
#define LWIP_SO_RCVTIMEO                0
#define LWIP_SO_SNDTIMEO                0
#define LWIP_SO_RCVBUF                  0
#define LWIP_NETIF_HOSTNAME             0
#define LWIP_BROADCAST_PING             1
#define LWIP_MULTICAST_PING             0
#define LWIP_DHCP_MAX_DNS_SERVERS       2
