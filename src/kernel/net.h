#pragma once

#include "define.h"

// Minimal IPv4 stack over the on-board GENET Ethernet controller.

#define NET_SOCK_TCP 1
#define NET_SOCK_UDP 2

#define NET_ERR_GENERIC -1
#define NET_ERR_TIMEOUT -2
#define NET_ERR_AGAIN   -3
#define NET_ERR_BUSY    -4
#define NET_ERR_RESET   -5

int net_info(char *out, int cap);
int net_dhcp(void);
int net_config(u32 ip, u32 mask, u32 gw, u32 dns);
int net_configured(void);
int net_ping(const char *host, char *out, int cap);

// Fetch an http:// URL and copy the response body (headers removed).
// Returns body length, or a negative error.
int net_http_get(const char *url, char *out, int cap);

// Reliable multi-socket TCP/UDP + DNS + SNTP API
int net_dns_resolve(const char *host, u32 *out_ip);
int net_sntp_sync(void);
int net_sock_open(int type, int owner_pid);
int net_sock_connect(int sock, u32 ip, u16 port, u32 timeout_ms);
int net_sock_send(int sock, const void *buf, u32 len, u32 timeout_ms);
int net_sock_recv(int sock, void *buf, u32 len, u32 timeout_ms);
int net_sock_close(int sock);
void net_close_pid(int pid);
