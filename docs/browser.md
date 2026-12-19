# Simple Static Web Browser

Status: **Implemented.** The compositor panel has a **Web** button that
launches `wl_browser.elf`, a small static-HTML text browser. It uses the
user-space `http_get()` TLS client (HTTP/1.1, HTTPS 1.2/1.3) like the
terminal `browse` command.

## Using it

- Click **Web** in the top panel.
- The address bar starts at `http://example.com/`; the first typed character
  replaces the selected URL. Click the address bar to select it again.
- Press Enter (or click the address bar and press Enter) to fetch.
- PageUp/PageDown scroll; the right-hand scrollbar shows the position.
- `X` closes the window.

The browser automatically loads `NET.CFG` (see `docs/network.md`), so no
manual `ifconfig` is needed after the static settings have been saved in the
image or on the SD root partition.

## What it renders

- HTTP/1.1 responses over plain HTTP or HTTPS (TLS 1.2/1.3), including
  chunked and gzip/deflate bodies and redirects.
- HTML text: tags are dropped, the common entities are decoded, block tags
  (`p`, `br`, `h1`-`h6`, `li`, `tr`, `div`) and whitespace are laid out as
  text, and lines wrap to the window width.
- `<script>`, `<style>`, `<head>` and HTML comments are skipped, so CSS rules
  and JavaScript source no longer appear as page text (this also fixes the
  terminal `browse` output).
- CSS is not interpreted: no colors, fonts, layout boxes or `@media`.
- JavaScript is not executed.
- Images are ignored (alt text is not fetched).

## YouTube

It cannot run YouTube. This is not a small missing feature; YouTube requires:

- **HTTPS** with TLS 1.2/1.3 and certificate validation (a verified
  user-space Mbed TLS client now exists in `src/usr/tls/`, used by
  `testhttps.elf`, `browse`, and the GUI browser);
- **HTTP/2** and modern browser request headers;
- a full **JavaScript engine** plus DOM, Web APIs, timers, `fetch`, and a
  large application bundle;
- a **CSS layout engine** and compositing;
- **Media Source Extensions**, DRM (Widevine), and H.264/VP9/AV1 decoding,
  often GPU-accelerated.

Even with the TLS client working, YouTube's player still needs the DOM/Web
APIs and media/DRM pipeline. For YouTube on a Raspberry Pi 4, use Raspberry Pi
OS with Chromium/Firefox. This OS's browser targets simple static HTTP/HTML
pages.

A realistic next step is basic styling (headings, bold, links, simple colors),
not a JavaScript engine.

## Code map

| File | Role |
|------|------|
| `src/usr/wl_browser.c` | address bar, HTTP/HTTPS fetch via TLS client, HTML text parser, renderer, scrollbar |
| `src/usr/compositor.c` | **Web** panel button and launch |
| `src/usr/wl_client.c` / `wl_client.h` | Wayland surface/commit |
| `src/kernel/net.c` | kernel HTTP GET, DNS, TCP, DHCP |
| `src/usr/tls/http_client.c` | user-space HTTP/1.1 + TLS 1.2/1.3 client (chunked/gzip/redirects) |
| `src/usr/testhttps.c` | verified `--once` and local TLS test suite |
| `third_party/mbedtls` | Mbed TLS 3.6 LTS |
| `NET.CFG` | default static network settings, loaded by `net_autoload()` |
