"""Synthetic Ethernet peer for the xv6-rpi4 QEMU lwIP/GENET test.

Run after copying build/sd2.img to /tmp/sd2.img and adding the temporary
net_config/net_http_get hook described in docs/network.md.

The peer accepts QEMU's -nic socket framing (4-byte big-endian length plus
one Ethernet frame), answers ARP for 10.0.2.2 and serves HTTP/1.0 on TCP 80.
It does not implement DNS or TLS.
"""
import os
import socket
import struct
import subprocess
import threading
import time
import sys

ROOT = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))
QEMU = ROOT + "/tools/qemu/bin/qemu-system-aarch64"
KERNEL = ROOT + "/build/kernel.img"
DTB = ROOT + "/bcm2711-rpi-4-b.dtb"
SD = "/tmp/sd2.img"

MAC = bytes.fromhex("020000000001")
GUEST_IP = "10.0.2.15"
SERVER_IP = "10.0.2.2"
DNS_IP = "10.0.2.3"

def ipb(s):
    return socket.inet_aton(s)

def csum(data):
    if len(data) & 1:
        data += b"\0"
    s = sum(struct.unpack("!%dH" % (len(data) // 2), data))
    while s >> 16:
        s = (s & 0xFFFF) + (s >> 16)
    return (~s) & 0xFFFF

def eth(dst, src, typ):
    return dst + src + struct.pack("!H", typ)

def ipv4(src, dst, proto, payload):
    hdr = struct.pack("!BBHHHBBH4s4s", 0x45, 0, 20 + len(payload),
                      0x1234, 0, 64, proto, 0, ipb(src), ipb(dst))
    hdr = struct.pack("!BBHHHBBH4s4s", 0x45, 0, 20 + len(payload),
                      0x1234, 0, 64, proto, csum(hdr), ipb(src), ipb(dst))
    return hdr + payload

def udp(sport, dport, payload):
    return struct.pack("!HHHH", sport, dport, 8 + len(payload), 0) + payload

def tcp(sport, dport, seq, ack, flags, payload, cli_ip):
    off = 5 << 4
    hdr = struct.pack("!HHIIBBHHH", sport, dport, seq, ack, off,
                      flags, 65535, 0, 0)
    pseudo = ipb(SERVER_IP) + ipb(cli_ip) + struct.pack("!BBH", 0, 6,
                                                        len(hdr) + len(payload))
    c = csum(pseudo + hdr + payload)
    hdr = struct.pack("!HHIIBBHHH", sport, dport, seq, ack, off,
                      flags, 65535, c, 0)
    return hdr + payload

def dhcp_code(req):
    i = 240
    while i + 1 < len(req):
        code = req[i]
        i += 1
        if code == 0:
            continue
        if code == 255:
            break
        ln = req[i]
        i += 1
        if code == 53 and ln >= 1:
            return req[i]
        i += ln
    return 1

def dhcp_reply(req, typ):
    boot = bytearray(240)
    boot[0:4] = b"\x02\x01\x06\x00"
    boot[4:8] = req[4:8]
    boot[10:12] = req[10:12]
    boot[16:20] = ipb(GUEST_IP)
    boot[20:24] = ipb(SERVER_IP)
    boot[28:34] = req[28:34]
    boot[236:240] = b"\x63\x82\x53\x63"
    opts = bytearray()
    opts += bytes([53, 1, typ])
    opts += bytes([1, 4]) + ipb("255.255.255.0")
    opts += bytes([3, 4]) + ipb(SERVER_IP)
    opts += bytes([6, 4]) + ipb(DNS_IP)
    opts += bytes([54, 4]) + ipb(SERVER_IP)
    opts += bytes([51, 4]) + struct.pack("!I", 3600)
    opts += bytes([255])
    payload = bytes(boot) + bytes(opts)
    reply = eth(req[28:34], MAC, 0x0800) + ipv4(SERVER_IP, "255.255.255.255",
                                                17, udp(67, 68, payload))
    return reply

def arp_reply(frame):
    a = frame[14:42]
    if len(a) < 28:
        return None
    htype, ptype, hlen, plen, op = struct.unpack("!HHBBH", a[:8])
    sha = a[8:14]
    spa = a[14:18]
    tpa = a[24:28]
    if op != 1:
        return None
    tip = socket.inet_ntoa(tpa)
    if tip not in (SERVER_IP, DNS_IP):
        return None
    arp = struct.pack("!HHBBH", 1, 0x0800, 6, 4, 2) + MAC + ipb(tip) + sha + spa
    return eth(sha, MAC, 0x0806) + arp

def dns_reply(frame, payload):
    if len(payload) < 12:
        return None
    off = 12
    while off < len(payload):
        c = payload[off]
        if c == 0:
            off += 1
            break
        if (c & 0xC0) == 0xC0:
            off += 2
            break
        off += 1 + c
    if off + 4 > len(payload):
        return None
    q = payload[12:off + 4]
    ans = b"\xc0\x0c" + struct.pack("!HHIH", 1, 1, 60, 4) + ipb(SERVER_IP)
    resp = (payload[0:2] + b"\x81\x80" +
            struct.pack("!HHHH", 1, 1, 0, 0) + q + ans)
    return eth(frame[6:12], MAC, 0x0800) + ipv4(
        DNS_IP, GUEST_IP, 17, udp(53, 53000, resp))

def icmp_reply(frame):
    ip = frame[14:]
    ihl = (ip[0] & 0xF) * 4
    if ip[9] != 1 or len(ip) < ihl + 8:
        return None
    src = ip[12:16]
    dst = ip[16:20]
    ic = bytearray(ip[ihl:])
    if ic[0] != 8:
        return None
    ic[0] = 0
    ic[2:4] = b"\0\0"
    ic[2:4] = struct.pack("!H", csum(bytes(ic)))
    return eth(frame[6:12], MAC, 0x0800) + ipv4(socket.inet_ntoa(dst),
                                                socket.inet_ntoa(src), 1, bytes(ic))

conn_state = {}

def tcp_reply(frame):
    ip = frame[14:]
    ihl = (ip[0] & 0xF) * 4
    if ip[9] != 6 or len(ip) < ihl + 20:
        return []
    src = ip[12:16]
    cli_ip = socket.inet_ntoa(src)
    t = ip[ihl:]
    sport, dport, seq, ack, off, flags, win, c, urg = struct.unpack("!HHIIBBHHH", t[:20])
    if dport != 80:
        return []
    doff = (off >> 4) * 4
    payload = t[doff:]

    if flags & 0x02:  # SYN
        print("PEER: tcp SYN", flush=True)
        conn_state["cli"] = cli_ip
        conn_state["port"] = sport
        conn_state["seq"] = 1001
        return [eth(frame[6:12], MAC, 0x0800) +
                ipv4(SERVER_IP, cli_ip, 6,
                     tcp(80, sport, 1000, seq + 1, 0x12, b"", cli_ip))]

    if (flags & 0x08) and payload:
        print("PEER: tcp data", len(payload), flush=True)
        body = (b"<html><body><h1>xv6-rpi4 QEMU GENET test</h1>"
                b"<p>Hello from the Python peer.</p></body></html>\n")
        resp = (b"HTTP/1.0 200 OK\r\nContent-Type: text/html\r\n"
                b"Content-Length: " + str(len(body)).encode() +
                b"\r\nConnection: close\r\n\r\n" + body)
        sseq = conn_state.get("seq", 1001)
        pkt1 = eth(frame[6:12], MAC, 0x0800) + ipv4(
            SERVER_IP, cli_ip, 6,
            tcp(80, sport, sseq, seq + len(payload), 0x18, resp, cli_ip))
        sseq += len(resp)
        pkt2 = eth(frame[6:12], MAC, 0x0800) + ipv4(
            SERVER_IP, cli_ip, 6,
            tcp(80, sport, sseq, seq + len(payload), 0x11, b"", cli_ip))
        conn_state["seq"] = sseq + 1
        return [pkt1, pkt2]

    return []

def recv_exact(sock, n):
    buf = b""
    while len(buf) < n:
        chunk = sock.recv(n - len(buf))
        if not chunk:
            return None
        buf += chunk
    return buf

def peer(sock):
    while True:
        hdr = recv_exact(sock, 4)
        if hdr is None:
            return
        ln = struct.unpack("!I", hdr)[0]
        frame = recv_exact(sock, ln)
        if frame is None:
            return
        if len(frame) < 14:
            continue

        typ = struct.unpack("!H", frame[12:14])[0]
        print("PEER: frame type 0x%04x len %d" % (typ, len(frame)), flush=True)
        out = []
        if typ == 0x0806:
            r = arp_reply(frame)
            if r:
                out.append(r)
        elif typ == 0x0800:
            ip = frame[14:]
            ihl = (ip[0] & 0xF) * 4
            proto = ip[9]
            if proto == 17 and len(ip) >= ihl + 8:
                udp_hdr = ip[ihl:]
                sport, dport, ulen, _ = struct.unpack("!HHHH", udp_hdr[:8])
                payload = udp_hdr[8:ulen]
                if sport == 68 and dport == 67 and len(payload) >= 240:
                    typ53 = dhcp_code(payload)
                    print("PEER: dhcp type", typ53, flush=True)
                    out.append(dhcp_reply(payload, 2 if typ53 == 1 else 5))
                elif dport == 53:
                    r = dns_reply(frame, payload)
                    if r:
                        print("PEER: dns reply", flush=True)
                        out.append(r)
            elif proto == 1:
                r = icmp_reply(frame)
                if r:
                    out.append(r)
            elif proto == 6:
                out.extend(tcp_reply(frame))
        for r in out:
            sock.sendall(struct.pack("!I", len(r)) + r)

def main():
    srv = socket.socket()
    srv.setsockopt(socket.SOL_SOCKET, socket.SO_REUSEADDR, 1)
    srv.bind(("127.0.0.1", 12345))
    srv.listen(1)
    print("PEER: listening", flush=True)

    cmd = [QEMU, "-M", "raspi4b", "-cpu", "cortex-a72", "-m", "2G",
           "-smp", "4", "-kernel", KERNEL, "-dtb", DTB,
           "-drive", "file=%s,if=sd,format=raw" % SD,
           "-nic", "socket,connect=127.0.0.1:12345",
           "-display", "none", "-serial", "stdio"]
    proc = subprocess.Popen(cmd, stdout=subprocess.PIPE,
                            stderr=subprocess.STDOUT, stdin=subprocess.DEVNULL)
    srv.settimeout(10)
    try:
        sock, _ = srv.accept()
    except socket.timeout:
        print("PEER: qemu did not connect", flush=True)
        proc.kill()
        return
    print("PEER: qemu connected", flush=True)
    t = threading.Thread(target=peer, args=(sock,), daemon=True)
    t.start()

    import select
    end = time.time() + 30
    done = False
    while time.time() < end and not done:
        ready, _, _ = select.select([proc.stdout], [], [], 0.5)
        if not ready:
            continue
        line = proc.stdout.readline()
        if not line:
            break
        text = line.decode("utf-8", "replace").rstrip("\r\n")
        if ("genet" in text or "init: net_" in text or "eth0:" in text or
                "mac:" in text or "ip:" in text or "gw:" in text or
                "dns:" in text or "BODY:" in text or "PING" in text or
                "bytes from" in text):
            print(text, flush=True)
        if text.startswith("BODY:") or "init: net_config=" in text:
            done = True
    time.sleep(0.5)
    proc.kill()
    try:
        proc.wait(timeout=3)
    except Exception:
        pass

main()
