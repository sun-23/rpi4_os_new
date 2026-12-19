# Ethernet, the OSI Model, and the Static Web Browser

Status: **Implemented and verified.** The driver and full stack were tested
under QEMU `raspi4b` with the `bcm2838-genet` device and a Python socket peer
(DHCP, ICMP, TCP and HTTP), and the same driver runs on physical Pi 4B
hardware. This document maps the OSI layers to the code, describes the
BCM2711 GENET/BCM54213PE driver (`src/kernel/genet.c`), the IPv4/TCP/HTTP
stack (`src/kernel/net.c`), and the shell and Wayland front ends. For the
windowed browser see **`docs/browser.md`**; for terminal scrolling and resize
see **`docs/terminal.md`**.

## OSI model mapping

| OSI layer | What this OS implements | Main code |
|-----------|-------------------------|-----------|
| 7 Application | `ping`, DHCP, DNS, HTTP GET, terminal `browse`, Web panel browser | `src/usr/sh.c`, `src/usr/wl_browser.c`, `src/kernel/net.c` |
| 6 Presentation | HTML tag/entity stripping, script/style skipping, text wrapping | `browser_render()` in `sh.c`, `parse_doc()` in `wl_browser.c` |
| 5 Session | One TCP connection at a time | `tcp_connect()` / `tcp_input()` |
| 4 Transport | UDP, TCP client (SYN/ACK/FIN, sequence numbers) | `udp_send()`, `tcp_*` |
| 3 Network | IPv4, ICMP echo, routing through the default gateway | `ip_send()`, `ip_input()`, `icmp_input()`, `dst_mac_for()` |
| 2 Data link | Ethernet II, ARP cache, GENET DMA rings | `eth_input()`, `arp_*`, `genet_send()`, `genet_recv()` |
| 1 Physical | BCM54213PE PHY, RGMII, MDIO, 10/100/1000 link | `src/kernel/genet.c` |

```mermaid
flowchart TD
    A[browse / wl_browser / ping / dhcp] --> B[HTTP / DNS / DHCP]
    B --> C[UDP / TCP]
    C --> D[IPv4 / ICMP / ARP]
    D --> E[Ethernet II]
    E --> F[GENET DMA + BCM54213PE PHY]
```

## GENET driver

The Pi 4 on-board Ethernet is the Broadcom GENET v5 controller with a
BCM54213PE PHY. It is not a PCIe device; it is memory-mapped at the high
peripheral alias `0xFD580000` and is accessed through the kernel direct map.

- **MAC address:** read from the firmware mailbox tag `GET_BOARD_MAC`
  (`0x00010003`); a locally administered fallback is used if the firmware
  does not answer.
- **PHY:** MDIO address 1. The firmware performs PHY reset and
  autonegotiation; the driver reads BMSR/LPA/1000BASE-T status and programs
  the UniMAC speed, duplex, pause and RGMII link bits.
- **DMA:** polling, no interrupts. Descriptors are 12 bytes (3 words) and
  live in the controller's descriptor RAM: RX at `0x2000`, TX at `0x4000`.
  TX uses default ring 16 with 128 descriptors; RX uses ring 16 with 256
  descriptors. Frame buffers are `kalloc_dma()` non-cacheable pages.
- **Status blocks:** `TBUF_64B_EN` prefixes every TX buffer with a 64-byte
  Transmit Status Block; `RBUF_64B_EN | RBUF_ALIGN_2B` puts a 64-byte Receive
  Status Block plus a 2-byte pad before every received frame, so the Ethernet
  frame starts at RX offset 66. The descriptor's length/status word holds the
  DMA flags and length; `genet_recv()` copies the frame after the RSB/pad.
- **Filtering:** promiscuous mode (`CMD_PROMISC`) for simplicity.
- **Reason for polling:** the two GENET interrupt lines are not wired into
  this kernel's interrupt model, and HTTP/DHCP traffic does not need
  interrupt latency.

Boot output when the interface is brought up:

```text
genet: MAC b8:27:eb:xx:xx:xx
genet: ready link=1 speed=1000 duplex=1
```

## Minimal stack behavior

- **Bring-up:** on the first network command, `net_autoload()` reads
  `/NET.CFG`. If it provides an address, that static configuration is used.
  Otherwise `genet_init()` initializes GENET, waits up to 3 seconds for the
  link, and DHCP runs for up to 20 seconds (real switches can still be in STP
  learning for the first several seconds).
- **ARP:** 8-entry cache, 60-second timeout. The source MAC of every received
  IPv4 frame is cached so replies and TCP ACKs do not need a new ARP request.
- **IPv4:** no fragmentation or reassembly. Frames larger than the Ethernet
  MTU are rejected; TCP chunks outgoing data at 1400 bytes.
- **DHCP:** DISCOVER/OFFER/REQUEST/ACK, options 1 (mask), 3 (router),
  6 (DNS) and 54 (server id). The broadcast flag is set, and unicast ACKs
  are also accepted.
- **UDP:** used by DHCP and DNS. The client generates a checksum for every
  datagram; received checksums are not verified.
- **DNS:** UDP A-record queries with name-compression support. The DHCP DNS
  server is used; `8.8.8.8` is the fallback.
- **TCP:** the kernel's simple HTTP client uses one connection at a time, while
  `src/kernel/net.c` also provides a user socket API with multiple TCP/UDP
  sockets, per-socket receive queues and retransmission timers. SYN, SYN/ACK,
  ACK, PSH/ACK data and FIN are handled.
- **HTTP:** the kernel path is a simple HTTP/1.0 GET with `Connection: close`.
  The response body is returned with headers removed. The user-space TLS
  client (`src/usr/tls/http_client.c`) adds HTTPS 1.2/1.3, chunked decoding,
  gzip/deflate and redirects for `testhttps.elf`.

## Commands

Run these from the compositor terminal:

```text
net
dhcp
ifconfig 192.168.1.50/24 192.168.1.1 8.8.8.8
ping 1.1.1.1
ping example.com
browse http://example.com/
browse http://neverssl.com/
```

- `net` prints link state, speed/duplex, MAC, IP/mask, gateway, DNS and
  DMA TX/RX counters. The counters distinguish an RX/DMA problem from a
  DHCP, DNS or HTTP problem.
- `dhcp` requests a lease and prints the resulting configuration, then the
  same `net` output (including counters and live DMA indices) whether it
  succeeded or not.
- `ifconfig <ip>[/prefix] [gateway] [dns]` sets a static address for networks
  without DHCP. The prefix defaults to `/24`; the DNS default is 8.8.8.8.
- `ping` sends four ICMP echo requests and reports RTT or timeouts.
- `browse` fetches the URL and renders the HTML body as plain terminal text.
- **Web** in the top panel launches `wl_browser.elf`, a windowed static-HTML
  browser with an address bar, page scrolling and a right-hand scrollbar. It
  uses the same `net_http_get()` path. See **`docs/browser.md`**.

**Auto configuration:** the image contains `NET.CFG` with
`192.168.1.50/24 192.168.1.1 8.8.8.8`. `net`, `ping`, `browse` and the Web
browser call `net_autoload()` on first use, so the address is applied without
typing `ifconfig`. Edit `NET.CFG` on the SD root partition to match another
LAN; remove it to fall back to DHCP and the 20-second retry. A manual
`ifconfig` still overrides the file.

If `browse` returns `-13`, DHCP did not complete. On a network without a DHCP
server (or before the switch port starts forwarding), set a static address and
retry:

```text
ifconfig 192.168.1.50/24 192.168.1.1 8.8.8.8
net
browse http://example.com/
```

The kernel also logs `dhcp: discover`, `dhcp: offer`, `dhcp: ack` and
`dhcp: timeout` so the serial console shows where the exchange stopped.

`net` also prints:

- a `dma:` line with the producer/consumer indices and the DMA
  control/status registers;
- an `rxreg:` line with the live UMAC command, RBUF control, RDMA ring
  config/size/start/end and the first RX descriptor word;
- an `mib:` line with the UMAC receive counters (`pkt`, `bca` broadcast,
  `pok` good packets) and the RBUF overflow/error counts;
- a `loop:` line with the result of the boot-time MAC loopback self-test;
- a `build:` line with the compile date of the GENET driver.

Use `build:` to confirm the running kernel matches the one that was just
built.

The `loop:` test runs once, on the first `net`/`dhcp`/`ping`/`browse`:
the driver enables internal MAC loopback (`CMD_LCL_LOOP_EN`), transmits one
broadcast ARP probe, polls the RX ring for up to 100 ms, then disables
loopback. Reading it:

| `loop:` | Meaning |
|---------|---------|
| `tx=1 rx=1` | UMAC, RBUF and RX DMA are working; the fault is external (PHY, cable, switch or no traffic). |
| `tx=1 rx=0` | TX works but internal RX does not; the fault is in the RX ring/RBUF setup. |
| `tx=0` | The TX descriptor was never consumed; the fault is in TX DMA. |

If `loop: tx=1 rx=1` but `mib: pkt=0` after real network traffic, the MAC is
not seeing frames at all (PHY/RGMII receive path or cabling). If `mib: pkt`
grows while `rprod` stays `0`, frames reach the MAC but the RX ring is not
producing descriptors.

`browse`/`net_http_get()` return stage-specific codes on failure:

| Code | Meaning |
|------|---------|
| `-10` | malformed URL |
| `-11` | GENET driver init failed |
| `-12` | link never came up |
| `-13` | DHCP failed |
| `-14` | DNS failed |
| `-15` | TCP connect failed |
| `-16` | TCP send failed |
| `-17` | server returned no data |

`dhcp` returns `-1` (driver), `-2` (link), `-3` (timeout) or `-4` (busy).

`browse` is a text browser: it drops tags, decodes `&amp;`, `&lt;`, `&gt;`,
`&quot;`, `&#39;` and `&nbsp;`, collapses whitespace, and wraps at 100
columns. It does not render images, CSS or JavaScript, and it does not follow
links.

## Limits and next steps

- QEMU `raspi4b` does emulate GENET as `bcm2838-genet`; the machine attaches
  its built-in NIC to the default `-nic` configuration. The custom QEMU build
  in `tools/` has no slirp `user` backend, so use `-nic socket,...` with a
  peer, `passt`, or a tap bridge. Example with a host socket peer:

  ```sh
  qemu-system-aarch64 -M raspi4b -cpu cortex-a72 -m 2G -smp 4 \
      -kernel build/kernel.img -dtb bcm2711-rpi-4-b.dtb \
      -drive file=build/sd2.img,if=sd,format=raw \
      -nic socket,connect=127.0.0.1:12345 -display none -serial stdio
  ```

  The peer must speak the 4-byte-length-prefixed QEMU socket framing. Do not
  add `-device bcm2838-genet`; the type is not user-creatable and the machine
  already owns it.
- HTTP only in the kernel path. HTTPS, chunked decoding and redirects are
  implemented by the user-space TLS client (`src/usr/tls/http_client.c`) used
  by `testhttps.elf`; the terminal `browse` and GUI browser still use the
  simple kernel HTTP path.
- No IPv6, no IP fragmentation/reassembly, no TCP options negotiation, no
  retransmission timers, no multiple simultaneous TCP sockets.
- Both front ends are static HTML text renderers: `browse` in the terminal and
  `wl_browser.elf` in a window. Neither interprets CSS layout or executes
  JavaScript. YouTube cannot run: it needs HTTPS/TLS, HTTP/2, a full
  JS/DOM/CSS engine, MSE/DRM and video codecs. See `docs/browser.md`.
- `net_info`/`ping`/`browse` are blocking syscalls that poll the DMA rings.
  Other user processes continue to run, but a second network command returns
  `-4` (busy) while one is active.

## Code map

| File | Role |
|------|------|
| `src/kernel/genet.c` / `genet.h` | GENET/PHY driver, DMA rings, MAC, link |
| `src/kernel/net.c` / `net.h` | ARP/IPv4/ICMP/UDP/DHCP/DNS/TCP/HTTP |
| `src/kernel/mbox.c` | `mbox_get_mac()` firmware MAC request |
| `src/kernel/syscall.c` | `SYS_net_info` (416), `SYS_net_dhcp` (417), `SYS_net_ping` (418), `SYS_net_http` (419), `SYS_net_config` (420), `SYS_net_configured` (421) |
| `src/usr/os_lib.c` / `os_lib.h` | `net_info()`, `net_dhcp()`, `net_config()`, `net_autoload()`, `net_ping()`, `net_http_get()` |
| `src/usr/sh.c` | `net`, `dhcp`, `ifconfig`, `ping`, `browse` built-ins and terminal HTML renderer |
| `src/usr/wl_browser.c` | windowed static-HTML browser (address bar, text layout, scrollbar) |
| `src/usr/compositor.c` | **Web** panel button |
| `NET.CFG` | default static network configuration, loaded by `net_autoload()` |

## Full TCP/IP vs the current compact stack

The current `src/kernel/net.c` is a compact polled IPv4 stack, not a full
production stack like Circle's `lib/net` or lwIP. Recent hardening added:

- parallel DNS to the configured server, gateway, 1.1.1.1 and 8.8.8.8;
- four out-of-order TCP receive slots per socket;
- receive-window update ACKs when the application drains data;
- three HTTP attempts for transient DNS/connect/timeout/TLS/IO/protocol errors.

It still lacks SACK, congestion control, IPv6, IP reassembly and full TCP
recovery. Circle's stack is C++ and tied to Circle's scheduler/timers/tasks;
Onyx uses that stack plus Mbed TLS and a ~100 MB WebKit browser (`Jet`). A
practical full replacement for this kernel is **lwIP** (C, `NO_SYS=1`) behind
the GENET netif, keeping the existing Mbed TLS client.

Even a full TCP/IP stack does not make YouTube work: YouTube additionally
needs WebKit/Chromium-class JS/DOM/CSS, HTTP/2, media codecs and DRM/MSE.
