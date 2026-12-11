# Driver and Display Improvements

This document summarizes the current eMMC, PCIe/xHCI/USB, FAT32, and framebuffer
changes in the `xv6-rpi4` tree. The implementation is aligned with the relevant
Circle drivers (`addon/SDCard`, `lib/bcmpciehostbridge.cpp`,
`lib/usb/xhci*`) so it can run on a physical Raspberry Pi 4B as well as QEMU.

## 1. eMMC / SDHCI (`src/kernel/emmc.c`, `src/kernel/mbox.c`)

* **Runtime controller selection:** `emmc_init()` sets `emmc_base` to
  `P2V(0xFE340000)` before the first probe, logs the selected base, and only
  falls back to `P2V(0xFE300000)` if EMMC2 fails. The `EMMC_*` register macros
  use the current `emmc_base`, so all later block I/O targets the controller
  that initialized successfully.
* **Power and Host Control 2:** After the host reset the driver clears
  `CONTROL2` and enables SD Bus Power with 3.3 V selection
  (`CONTROL0 |= 0x0F << 8`), matching Circle's `CardReset()`.
* **Clock:** The firmware clock manager is queried through the property mailbox
  (`CLOCK_ID_EMMC2 = 12`, `CLOCK_ID_EMMC = 1`). The driver converts the returned
  base clock to the SDHCI 10-bit divider with Circle's power-of-two algorithm,
  defaults to 100 MHz if the answer is unavailable or implausible, and programs
  400 kHz for identification and 25 MHz for data transfer. The old code
  assumed a 200 MHz base clock; Pi 4 EMMC2 is commonly 100 MHz.
* **ADMA2 with PIO fallback:** If `CAP_ADMA2` is set, transfers use 32-bit ADMA2
  descriptors allocated with `kalloc_dma()`, with D-cache clean/invalidate
  around the transfer. Otherwise the driver uses word-wide PIO FIFO accesses.
  Multi-block commands enable `AC12EN`.
* **Logs:** The boot log prints the base clock, capabilities, `adma2=on/off`,
  the chosen base, and the card RCA.

## 2. FAT32 and VFS (`src/kernel/fat32.c`, `src/kernel/file.c`)

* **Filesystem lock:** A global `fat_lock` serializes all public FAT32
  operations (`fat32_open`, `fat32_create`, `fat32_read`, `fat32_write`,
  `fat32_close`, `fat32_flush`, directory scans). `emmc_lock` only serialized
  block transfers; it did not protect the single global FAT-sector cache and
  allocation hint. A screenshot save racing with `ls`/`kexec` could evict
  another operation's cached FAT sector and cross-link file chains.
* **4 KB staging:** `file_write()` now stages up to `PGSIZE` bytes, resolves one
  user translation per page with `walkaddr()`, copies with `memcpy()`, and frees
  the staging page. The previous `sizeof(kbuf)` check used the pointer size
  (8 bytes), turning every `write()` into 8-byte FAT read-modify-write
  operations and leaking the page.
* **Cluster-aligned BMP output:** `compositor.c` folds the 54-byte BMP header
  into a 16 KB buffer and flushes at 16 KB boundaries, so each write to FAT32
  begins on a 4 KB cluster boundary and takes the full-cluster multi-block path.

## 3. PCIe, xHCI, and USB HID (`src/kernel/pcie.c`, `src/kernel/xhci.c`)

* **Address windows:** The outbound window maps CPU `0x6_0000_0000` to PCIe
  `0xC0000000` for VL805 BAR0. The inbound window is `RC_BAR2_CONFIG_LO = 0x11`
  (4 GB at PCIe address 0) for DCBAA, rings, and transfer buffers. The incorrect
  BAR1 UBUS remap write was removed.
* **VL805 firmware reset:** The mailbox `PROPTAG_NOTIFY_XHCI_RESET` runs before
  BAR0 assignment and bus-master enable, because the reset can clear endpoint
  configuration. QEMU devices (`VID=0x1b36`) skip the step.
* **Root Complex setup:** The driver checks `PCIE_PORT` (Root Complex mode),
  sets the PCIe-to-PCIe bridge class code (`0x060400`), sets inbound BAR2
  little-endian mode, and trains the link at Gen2.
* **Interrupts:** xHCI uses legacy **INTA** (GIC SPI 143 / INTID 175) as Circle
  does. Endpoint MSI is explicitly disabled and `PCI_INTERRUPT_PIN` is forced to
  1. The BCM2711 MSI target must stay outside the 4 GB inbound window, and the
  reference driver avoids that setup for xHCI.
* **GIC trigger mode:** `gic_init_distributor()` writes `GICD_ICFGR` and
  selects level-sensitive mode for every implemented interrupt. If PCIe INTA
  is left edge-triggered, the first click/report can consume the only edge and
  later mouse reports are never delivered.
* **Interrupt acknowledgement:** `xhci_ack_interrupts()` writes back **all set
  `USBSTS` bits** (`status | EINT`), not just `EINT`. `PCD`, `HSE`, `HCE`, and
  the other RW1C sources can keep the level-triggered INTA asserted. It then
  clears `IMAN.IP` and executes `dsb sy`.
* **Event-ring race:** `xhci_poll()` processes events, ACKs, and re-checks the
  event ring before returning. A click produces press and release reports
  back-to-back; if the release event lands during the ACK window, clearing
  `EINT` without processing it can strand the TRB and leave the interrupt
  endpoint unarmed (mouse freezes after the first click).
* **Port reset:** After `PORTSC.PR` clears, the driver waits for USB3 link state
  U0 when applicable and delays 100 ms before Enable Slot / Address Device.
* **Endpoint encoding:** Interrupt endpoint `bInterval` uses xHCI encoding
  (HS/SS: `bInterval - 1`; FS/LS: 125 µs units), and `Max ESIT Payload` is set.
  Scratchpad array allocation scales with `HCSPARAMS2`.
* **Control transfers:** `GET_DESCRIPTOR(Config)`, `SET_CONFIGURATION`,
  `SET_PROTOCOL`, and `SET_IDLE` failures are logged.

## 4. Framebuffer and Compositor

### 4.1 Cacheable mapping + `SYS_fb_flush`

The framebuffer is allocated by VideoCore through the mailbox and mapped in the
kernel with `P2V(bus_addr)`. `fb_init()` now re-maps only the allocated
framebuffer range as `PTE_KERN_RAM` (`MT_NORMAL`, cacheable) using
`kvm_remap_ram()`.

`sys_mmap()` maps `/dev/fb0` into user space with `PTE_USER_RW` (cacheable)
instead of `PTE_USER_DMA` (`MT_NORMAL_NC`). After composing, user space calls:

```c
fb_flush(x, y, w, h);   // SYS_fb_flush (405)
```

The kernel clamps the rectangle, runs `dc cvac` over the corresponding cache
lines, and executes `dsb sy` before returning. VideoCore then observes the new
pixels on the next scanout.

Important caveat: `fbdemo.elf` and any other program that writes `/dev/fb0`
directly must call `fb_flush()` after drawing. `compositor.elf` and `fbdemo.elf`
do this in the current tree.

### 4.2 Damage-aware compositing

`src/usr/compositor.c` keeps separate `DirtyRect dirty` (scene) and
`DirtyRect cursor_dirty` (old/new cursor) rectangles plus a `paint_clip`.
Rendering primitives (`back_rect`, `back_text`, `draw_surface_window`) are
clipped to `paint_clip` and no longer expand the damage rectangle. Keeping the
cursor separate avoids a distant client update and the cursor producing a
screen-sized bounding box. The scene render includes the cursor rectangle only
when the scene damage actually intersects the old or new cursor position.
Damage is added at the event source:

* client `WL_REQ_COMMIT` carries a surface-local damage rectangle (`req.a..d`),
* window create/destroy damages the full window bounds,
* window drag damages the union of the old and new window bounds,
* z-order/focus changes damage the affected title bars,
* the once-per-second clock damages the top panel,
* cursor movement damages only the cursor rectangle.

`compositor_commit()` copies and flushes `dirty` and `cursor_dirty`
independently. Scene rendering itself is clipped to `dirty` as well, so a
terminal update repaints that window instead of filling and redrawing the
whole framebuffer. Row copies in `commit_rect()` and `draw_surface_window()`
use `memcpy()` instead of per-pixel loops. A terminal update therefore
touches only its damaged rectangle, and cursor movement does not inflate the
scene damage rectangle.

The default framebuffer is now **1280×720** rather than 1920×1080. That cuts
the compositor backbuffer, initial fill, scanout cache flushes, and per-frame
copy work by about 2.25×. Doom's 640×400 surface and the terminal still fit.

### 4.3 Resolution and `config.txt`

`fb_init(1280, 720, 32)` requests a 720p framebuffer through the VideoCore
mailbox. The matching `config.txt` settings are:

```ini
gpu_mem=128
disable_overscan=1
hdmi_group=1
hdmi_mode=4          # CEA 720p60
framebuffer_width=1280
framebuffer_height=720
framebuffer_depth=32
```

`gpu_mem` gives VideoCore enough memory for the framebuffer and display
pipeline; it does not accelerate CPU composition. The framebuffer allocation
is still the firmware mailbox buffer. `hdmi_mode=4` is a common 720p60 mode;
change it if the display requires another mode.

### 4.4 GPU acceleration notes

The Linux DRM/KMS `vc4` and V3D documentation describes Linux kernel drivers.
This OS does not use DRM/KMS or the Linux firmware drivers; it draws into the
VideoCore firmware framebuffer from the CPU. Adding `dtoverlay=vc4-kms-v3d`
to `config.txt` is a Linux-only path and does not accelerate this kernel.

Real GPU acceleration would require a bare-metal VC4/V3D command-submission
driver (render targets, shaders, fences, cache management) plus a compositor
that uses GPU surfaces. That is a much larger project than the current damage
tracking and 720p tuning. For now, the practical improvements are lower
resolution, clipped damage rendering, row `memcpy()`, and the no-FP Doom build.

### 4.5 Idle behavior

The compositor calls `yield()` (`SYS_yield = 406`) when there is no repaint,
mouse movement, or client request, instead of spinning at 100% CPU. Blocking
input still wakes it through the interrupt-driven `kbd_rx`/`mouse_rx` queues.

## 5. Verification

QEMU (`-M raspi4b`, `qemu-xhci`, `usb-kbd`, `usb-mouse`) results:

* Boot log shows `fb: ... (cacheable)`, `emmc2: base clock=...`, USB keyboard
  and mouse enumeration, and `fat32: mounted`.
* Mouse movement and window dragging do not panic.
* Background click, then movement, remains responsive.
* A rapid burst of 25 mouse press/release pairs does not freeze the pointer or
  the interrupt endpoint.
* Keyboard input (`ls`) still reaches the shell after the click burst.
* `Ctrl+S` produces a valid `SCREEN.BMP` (2,764,854 bytes, 1280×720×24) with
  coherent panel/wallpaper pixels, no cross-linked FAT clusters, and no panic.
* QEMU's emulated SDHCI reports `adma2=off`, so the PIO fallback is what QEMU
  exercises. Physical Pi 4 EMMC2 should report `adma2=on`.

## 6. Real-Hardware Checklist

Flash a freshly generated `build/sd.img`; the earlier FAT32 race could leave the
old card image with cross-linked clusters. On the Pi 4 serial log, check:

```text
emmc: trying EMMC2 at phys 0xFE340000
emmc2: caps=... adma2=on
emmc: using EMMC2 base 0xffff0000fe340000
pcie: link up! endpoint 01:00.0 VID=0x1106 DID=0x3483
pcie: after xhci reset VID=0x1106 DID=0x3483
xhci: enumerated USB HID Keyboard ...
fb: ... (cacheable)
```

If `EMMC2 failed` appears on hardware, the fallback `0xFE300000` is not the Pi 4
SD controller, so debug EMMC2 power/clock/CMD sequencing instead of relying on
the fallback.

## 7. Remaining Work

* CMD6 `SWITCH_FUNC` for 50 MHz High Speed (and optional 1.8 V / SDR modes).
  The bus currently runs at 25 MHz default speed.
* Hardware validation of the ADMA2 path on a physical Pi 4.
* Optional GPU-accelerated compositing or a hardware cursor plane. The current
  compositor is a CPU compositor; damage tracking removes the largest cost, but
  it is not a replacement for the VideoCore display pipeline.
