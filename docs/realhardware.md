Running your `xv6-rpi4` kernel on physical **Raspberry Pi 4B (BCM2711)** hardware differs from QEMU (`-M raspi4b`) in boot firmware behavior, UART routing, cache/MMIO alignment rules, and VideoCore mailbox addressing. Below is a hardware deployment and debugging reference (`docs/hardware.md`) tailored to your exact Lab 1 codebase.

---

## 1. SD Card Partition & Boot Files

Format the microSD card with a **FAT32** primary boot partition (at least 64 MB) and place the official Raspberry Pi firmware files alongside your compiled `build/kernel8.img`:

* `bootcode.bin` *(ignored by Pi 4B EEPROM, harmless if present)*
* `start4.elf` and `fixup4.dat` *(from the official `raspberrypi/firmware` `boot/` directory)*
* `kernel8.img` *(copied from `build/kernel8.img`)*
* `config.txt`

### Required `config.txt`

```ini
arm_64bit=1
kernel=kernel8.img
enable_uart=1
dtoverlay=disable-bt
init_uart_clock=48000000
arm_gic=1
hdmi_force_hotplug=1

```

* **`dtoverlay=disable-bt`**: On physical Pi 4B boards, the BCM2711 routes **PL011 (`UART0` at `0xFE201000`)** to the onboard Bluetooth controller by default and routes Mini UART (`UART1`) to GPIO 14/15. Disabling Bluetooth swaps PL011 back onto GPIO 14/15 so your `uart.c` driver works without changing registers.
* **`init_uart_clock=48000000`**: Locks the PL011 reference clock to `48 MHz` so `UART0_IBRD = 26` and `UART0_FBRD = 3` produce an exact `115200` baud rate.
* **`arm_gic=1`**: Ensures the VideoCore firmware leaves the ARM GIC-400 enabled at `0xFF840000` (Low Peripheral mode) instead of legacy BCM2835 interrupt routing.
* **`hdmi_force_hotplug=1`**: Forces VideoCore to initialize an active display pipeline even if the HDMI cable is plugged in after power-on, preventing `TAG_ALLOC_BUFFER` in `fb.c` from returning a null framebuffer address.

---

## 2. USB-to-TTL Serial Wiring (3.3V Logic Only)

Connect a **3.3V** USB-to-TTL adapter (e.g., CP2102, CH340, or FT232RL) to the 40-pin GPIO header. **Never connect 5V TX/RX lines to BCM2711 GPIO pins.**

| Raspberry Pi 4B Header Pin | BCM2711 Signal | USB-to-TTL Adapter Pin | Notes |
| --- | --- | --- | --- |
| **Pin 6** (or Pin 9, 14) | `GND` | `GND` | Must share common ground before powering on |
| **Pin 8** | `GPIO 14 (TXD0)` | `RX / RXD` | Pi transmits to adapter RX |
| **Pin 10** | `GPIO 15 (RXD0)` | `TX / TXD` | Adapter transmits to Pi RX |

Open your host serial terminal at **`115200 8N1`** with hardware flow control disabled:

```bash
# Linux / macOS
screen /dev/ttyUSB0 115200
# or
minicom -b 115200 -o -D /dev/ttyUSB0

```

---

## 3. Hardware vs. QEMU Behavioral Differences

| Subsystem | QEMU (`-M raspi4b`) | Physical Raspberry Pi 4B (BCM2711) | Code Impact in Your Kernel |
| --- | --- | --- | --- |
| **Boot Exception Level** | Enters `_start` in **EL2** (or EL1 depending on flags) with clean system registers. | `start4.elf` enters `_start` in **EL2** (`0x80000`) with non-zero reset values in `SCTLR_EL1` and `CPACR_EL1`. | Explicitly clear `SCTLR_EL1` (`msr sctlr_el1, xzr`) in `boot.S` before `eret` so stale cache or alignment bits do not trigger unexpected faults. |
| **Unaligned Accesses** | Tolerates some unaligned accesses even before MMU setup. | Strictly enforces alignment (`ESR_EL1.EC = 0x25`) whenever `SCTLR_EL1.M == 0` because all memory defaults to Device-nGnRnE. | Keep `-mstrict-align` in `CFLAGS` until Lab 3 enables `SCTLR_EL1.M = 1` with `MT_NORMAL` RAM mappings. |
| **VideoCore Mailbox** | Emulates mailbox synchronously; ignores cache coherency. | VideoCore GPU reads/writes SDRAM directly via bus alias `0xC0000000` without snooping Cortex-A72 caches. | Your `dcache_clean_inval()` (`dc civac`) and `& 0x3FFFFFFFU` bus-to-phys mask in `mbox.c`/`fb.c` are mandatory on real hardware. |
| **Peripheral Switching** | No AXI bus reordering penalty. | BCM2711 AXI bus can reorder reads/writes across *different* peripheral blocks. | Keep `arch_dsb_sy()` between GPIO, UART, GICD, and GICC register blocks. |
| **HDMI Port** | Single virtual display. | Two micro-HDMI ports (`HDMI0` next to USB-C power, `HDMI1` next to audio jack). | Plug into **`HDMI0`** (closest to the USB-C power port), which VideoCore assigns as primary display `0`. |

---

## 4. Recommended `boot.S` Hardening for Physical Pi 4B

In `src/kernel/boot.S`, initialize `SCTLR_EL1` to `0` (MMU off, caches off, alignment fault checking off) right before dropping from EL2 to EL1 so physical silicon boots deterministically:

```armasm
    // Mask DAIF and return to EL1h (SP_EL1)
    msr     sctlr_el1, xzr
    mov     x2, #0x3c5          // D=1, A=1, I=1, F=1, M=0b0101 (EL1h)
    msr     spsr_el2, x2
    adr     x2, el1_entry
    msr     elr_el2, x2
    eret

```

---

## 5. Hardware Bring-Up Troubleshooting Checklist

* **No UART output & green ACT LED does not blink:** `start4.elf` could not find `kernel8.img` or `config.txt`. Verify the SD card is MBR + FAT32 (not exFAT) and `kernel=kernel8.img` is spelled accurately.
* **Garbled characters on UART:** Either `dtoverlay=disable-bt` is missing (causing Mini UART clock drift with core frequency) or `init_uart_clock=48000000` is missing from `config.txt`.
* **Serial prints `booted at EL1`, then hangs at `fb_init`:** Ensure `hdmi_force_hotplug=1` is in `config.txt`, `mbox_buf` is 16-byte aligned (`__attribute__((aligned(16)))`), and `Kernel` image + `.bss` does not collide with VideoCore GPU memory (default GPU split leaves `0x00000000`–`0x3B400000` safe for ARM).
* **Immediate `[SYNC EXCEPTION]` with `EC=0x25` (Data Abort):** An unaligned memory access occurred before the MMU was turned on, or a peripheral address was accessed outside `0xFE000000`–`0xFF850000` (e.g., if `arm_peri_high=1` was accidentally set in `config.txt`, which moves peripherals to `0x47E000000`).
---

## 6. Current Driver Status on Physical Pi 4B

The eMMC, PCIe/xHCI, and display paths have been aligned with Circle's real-hardware sequences. After flashing a freshly generated `build/sd.img`, the serial log should show:

```text
emmc: trying EMMC2 at phys 0xFE340000
emmc2: base clock=... Hz, caps=...
emmc2: caps=... adma2=on
emmc2: SD card ready (RCA=..., SDHC/SDXC or SDSC)
emmc: using EMMC2 base 0xffff0000fe340000
fat32: mounted (...)
pcie: link up! endpoint 01:00.0 VID=0x1106 DID=0x3483
pcie: after xhci reset VID=0x1106 DID=0x3483
xhci: port ... connected
xhci: enumerated USB HID Keyboard ...
xhci: enumerated USB HID Mouse ...
fb: ... (cacheable)
compositor: starting...
```

Key points:

* **eMMC:** The Pi 4 SD slot is EMMC2 (`0xFE340000`). If the log says `EMMC2 failed` and falls back to `0xFE300000`, the SD card will not work; investigate the EMMC2 power/clock/CMD sequence rather than the fallback. ADMA2 should normally be reported as `on`; the PIO fallback is used if the controller does not advertise it.
* **PCIe/xHCI:** The VL805 is `VID=0x1106 DID=0x3483`. The mailbox firmware reset must run before BAR0 programming. USB interrupts use legacy **INTA** (INTID 175) on Pi 4; QEMU uses the same path in this tree. `gic_init_distributor()` explicitly sets `GICD_ICFGR` to **level-sensitive** for PCIe INTA. `xhci_ack_interrupts()` clears all set `USBSTS` sources (not only `EINT`), and `xhci_poll()` re-checks the event ring after the ACK. Missing any of these can make the mouse stop after the first click because the level interrupt is never deasserted or the press/release TRB pair is stranded.
* **Display:** `fb_init()` requests a 1280×720 cacheable framebuffer. The compositor renders only the dirty rectangle into its backbuffer, copies rows with `memcpy()`, and publishes only the damage rectangle with `SYS_fb_flush`. Window drags and terminal updates repaint only their damage rectangles.
* **SD image:** Regenerate it with `make sd` after any user-space change. A card that experienced the earlier FAT32 concurrency crashes may still contain cross-linked clusters and should be reflashed or reformatted.
