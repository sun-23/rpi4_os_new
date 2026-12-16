#pragma once

#include "define.h"

// Minimal IPv4 stack over the on-board GENET Ethernet controller.
// Text-oriented API used by the shell/browser.

int net_info(char *out, int cap);
int net_dhcp(void);
int net_config(u32 ip, u32 mask, u32 gw, u32 dns);
int net_configured(void);
int net_ping(const char *host, char *out, int cap);

// Fetch an http:// URL and copy the response body (headers removed).
// Returns body length, or a negative error.
int net_http_get(const char *url, char *out, int cap);
