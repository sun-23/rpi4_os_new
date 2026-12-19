# HTTPS / TLS Test (`testhttps.elf`)

Status: **Verified on physical Raspberry Pi 4B.**

- `testhttps.elf --once https://example.com/` → `PASS status=200 len=577 vflags=0x0`.
- Full local suite against the host test server → `ALL PASSED (0 failures)`
  (small, chunked+gzip large, untrusted cert, hostname mismatch, timeout,
  reconnect).

Fixes that made this work:

- TLS 1.3 ephemeral key-exchange mode was enabled in the custom Mbed TLS config.
- RSA-PSS and SHA-1 certificate-signature support were enabled.
- TLS 1.3 `NewSessionTicket` messages are consumed instead of being treated as
  fatal read errors (`MBEDTLS_ERR_SSL_RECEIVED_NEW_SESSION_TICKET`).
- The Pi's `TESTCA.PEM` and the running test server must be generated from the
  same `testcerts/` CA. If you regenerate certificates, restart the server.

## Why `rc=-5`?

`rc=-5` is `HTTP_ERR_TIMEOUT`. Test 1 uses `https://10.0.2.2:8443` by default,
which is the **QEMU slirp host alias**, not a server on a real LAN. With no
server there, `sock_connect()` waits for the 5 s timeout, so tests 1, 2a, 2b, 3
and 4b all report `-5` before any TLS certificate or gzip code runs. Test 4a
"passes" only because it accepts any clean timeout/error; it is not evidence
that TLS worked.

## No-server check (real internet)

The built-in Mozilla CA bundle is used when no CA file is passed:

```text
testhttps.elf --once https://example.com/
```

This performs one real TLS handshake and HTTP GET, and prints `rc`, status,
body length and verify flags. It needs correct wall-clock time; the client
calls SNTP and falls back to a fixed 2026 time if SNTP is unavailable.

If `--once` works, the TLS stack, TCP sockets, DNS and system time are
functional. The endpoint suite below is only for local chunked/gzip/cert tests.

## Full local test server

### 1. Generate certificates on a LAN-reachable host

Run in WSL/Linux with OpenSSL; replace the IP with the **host's LAN IP** that
the Pi can reach:

```sh
tools/gen_test_certs.sh 192.168.1.49
```

This creates:

- `testcerts/ca.pem` + `ca.key`
- `testcerts/server.pem` + `server.key` (SAN `IP:192.168.1.49`)
- `testcerts/wrong.pem` + `wrong.key` (SAN `DNS:wrong.host`, for test 2b)

### 2. Put the CA on the Pi

Copy `testcerts/ca.pem` to the SD root partition as **`TESTCA.PEM`**
(8.3 name), or add it to the image.

### 3. Start the test server

Run on a host reachable from the Pi (not WSL NAT without port forwarding):

i run this in powershell
```sh
python tools/https_test_server.py --cert testcerts/server.pem --key testcerts/server.key --mismatch-cert testcerts/wrong.pem --mismatch-key testcerts/wrong.key
```

Open host firewall ports `8443` and `8444`.

### 4. Run the suite

```text
testhttps.elf https://192.168.1.49:8443 TESTCA.PEM https://192.168.1.49:8444/small
```

Expected:

| Test | Endpoint | Expected |
|------|----------|----------|
| 1 | `/small` on 8443 | HTTP 200 with the test CA |
| 2a | `/small` with built-in CA | `HTTP_ERR_TLS_CERT` |
| 2b | `/small` on 8444 (wrong host) | `HTTP_ERR_TLS_CERT` |
| 3 | `/large` | 256 KiB after chunked+gzip, SHA-256 printed |
| 4a | `/slow` with 1 s timeout | clean timeout/error |
| 4b | `/small` again | HTTP 200 (connection recovery) |

## Limits

- The test suite does not make YouTube possible; it only verifies TLS,
  chunked/gzip decoding and certificate rejection.
- `10.0.2.2` only exists with QEMU user-mode networking/slirp. The custom QEMU
  build in `tools/` has no slirp backend.
- Run the test server on a real LAN host; a WSL2 NAT address is not reachable
  from the Pi unless you add Windows port forwarding.

## `ca_bundle.h` vs `TESTCA.PEM`

- `src/usr/tls/ca_bundle.h` is a **compiled public trust store**: the Mozilla
  root CA bundle as `CA_BUNDLE_PEM`/`CA_BUNDLE_PEM_LEN`. It is part of the
  binary and is always used for public HTTPS.
- `TESTCA.PEM` is an **optional local test CA** on the SD root. It is generated
  by `tools/gen_test_certs.sh <host-ip>` from `testcerts/` and is trusted only
  in addition to the built-in bundle. It lets the Pi trust the local
  `192.168.1.49:8443` test server.

Do **not** regenerate certificates automatically during `make clean` or
`make image`:

- The running test server has already loaded a certificate/key pair; a silent
  regeneration would make `TESTCA.PEM` and the server disagree until the
  server is restarted and the image is reflashed.
- `gen_test_certs.sh` needs the host LAN IP; there is no safe default.
- `ca_bundle.h` is fixed compiled data and is not affected by cleaning.
- `make clean` removes `build/`; it does **not** delete `testcerts/` or
  `TESTCA.PEM` at the repository root.

`make image` includes `TESTCA.PEM` **only if it exists** (`$(wildcard
TESTCA.PEM)`), so a clean build still works without the local test CA.

Regenerate only when the host IP or certificates change:

```sh
tools/gen_test_certs.sh 192.168.1.49
cp testcerts/ca.pem TESTCA.PEM
make image
```

Then restart the PowerShell server so it loads the new `testcerts/server.pem`
and reflash the image. Never copy `testcerts/ca.key` to the SD card.
