Running your `xv6-rpi4` kernel on physical **Raspberry Pi 4B (BCM2711)** hardware differs from QEMU (`-M raspi4b`) in boot firmware behavior, UART routing, cache/MMIO alignment rules, and VideoCore mailbox addressing. Below is a hardware deployment and debugging reference (`docs/hardware.md`) tailored to your exact Lab 1 codebase.

---

## 1. Building a Flashable SD Image (not working now)

You do not concatenate the kernel and the filesystem. A Pi SD card is a normal
disk image with an MBR partition table and a FAT32 boot partition, so the
kernel is just a file inside that partition. `make image` builds exactly that:

```sh
make image
```

The result is `build/sd.img`, a 64 MB MBR + FAT32 image containing:

* `kernel8.img` — a copy of the raw kernel produced by `make kernel` as `build/kernel.img` (the Pi 4 64-bit loader keys off the canonical `kernel8.img` filename)
* `config.txt`
* `bcm2711.dtb` — the board DTB under a short 8.3 name (`config.txt` selects it with `device_tree=`)
* `start4.elf` and `fixup4.dat` — when present
* all user-space ELFs and DOOM

Flash **`build/sd.img`** with Raspberry Pi Imager: *Choose OS → Use custom →
select `build/sd.img` → choose the microSD card → Write*. You do not need to
format the card first; Imager writes the partition table and FAT32 filesystem.


# bug
```
emmc2: SD card ready (RCA=0x5048, SDHC/SDXC)                                    
emmc: using EMMC2 base 0xffff0000fe340000                                       
fat32: failed to read sector 0                                                  
                                                                                
[KERNEL PANIC] cpu=1 at src/kernel/main.c:37                                    
  ESR_EL1 = 0x0                                                                 
  FAR_EL1 = 0x0                                                                 
  ELR_EL1 = 0xffff00000008cd10   
```

### Method B: replace files in a normal Pi OS image (not tested)

If the custom image still hangs at the rainbow splash, use a stock Raspberry Pi
OS image as the known-good boot environment (valid MBR/FAT32, matching
`start4.elf`/`fixup4.dat`, and `overlays/disable-bt.dtbo`):

1. Flash **Raspberry Pi OS Lite** with Raspberry Pi Imager.
2. Run `make payload` to stage `kernel8.img`, `config.txt`, and every user ELF
   in `build/sd-card/`.
3. Open the card's **FAT32 boot partition** (Windows: the small drive normally
   labelled `bootfs`) and copy the contents of `build/sd-card/` into its root,
   overwriting `kernel8.img` and `config.txt`.
4. Eject and boot the Pi.

The Pi OS root filesystem is ignored; this only borrows its boot partition and
firmware. Because the stock image includes the overlays, `config-pi-os.txt`
(copied as `config.txt`) can enable `dtoverlay=disable-bt` so PL011 appears on
GPIO 14/15 at 115200 baud.

### Method C: single self-contained kernel8.img (not tested)

`make embed` builds `build/embed/kernel8.img`, which contains the kernel **and**
a complete valid FAT32 payload (all user ELFs + `DOOM.ELF`/`DOOM1.WAD`) embedded
in its read-only data. The kernel mounts that in-memory image instead of the SD
card, so a stock Pi OS boot partition only needs its `kernel8.img` replaced:

```sh
make embed
```

Then copy `build/embed/kernel8.img` over the stock boot partition's
`kernel8.img`. No other files are needed. If you also replace `config.txt`,
use `config-pi-os.txt` (no `device_tree=` line, so the stock
`bcm2711-rpi-4-b.dtb` is used, and `enable_gic=1` is set). Do **not** copy the
repo `config.txt` onto a stock image: it points at `bcm2711.dtb`, which only
exists in our own images.

## Embed image (tested work!)
If Windows cannot see the card's FAT32 boot partition, build a complete
flashable image instead:

```sh
make embed-image
```

This produces `build/embed/sd.img` (~48 MB: firmware + `config.txt` + DTB +
self-contained `kernel8.img`). Flash it(`build/embed/sd.img`) with Raspberry Pi Imager → *Use custom*.

How it works:

* `tools/mkfs_fat32.py --size-mb 36` builds `build/embed/payload.img`, a valid
  FAT32 volume containing only the user programs and DOOM data.
* `build/embed/payload.S` `.incbin`s that image into a `.rodata` section, and
  the kernel is linked with it.
* In `emmc.c`, `emmc_init()` returns immediately in embedded mode and
  `emmc_read_blocks()` serves sectors from the blob, so `fat32_init()` mounts
  the embedded filesystem exactly like a real SD card.
* `init_boot_thread()` then loads `/INIT.ELF` normally; no FAT PANIC occurs.

### Firmware files

This repo does not ship `start4.elf` / `fixup4.dat`. Copy them (matching
versions) from the official `raspberrypi/firmware` `boot/` directory into
`firmware/`, or point `BOOT_FW_DIR` at a directory that already contains them:

```sh
mkdir -p firmware
base=https://raw.githubusercontent.com/raspberrypi/firmware/master/boot
curl -fL -o firmware/start4.elf "$base/start4.elf"
curl -fL -o firmware/fixup4.dat "$base/fixup4.dat"
make image
```

Without those two files `build/sd.img` still works in QEMU but will not boot
physical hardware. The Pi 4 EEPROM loads `start4.elf`, which then loads
`kernel8.img` at `0x80000`.

### Required `config.txt` (normal Pi OS boot partition)

This is `config-pi-os.txt`, copied onto the stock boot partition as
`config.txt`. The custom `build/sd.img` (Method A) uses `config.txt` with
`device_tree=bcm2711.dtb` and cannot enable `disable-bt`, because that image has
no `overlays/` directory.

```ini
arm_64bit=1
kernel=kernel8.img
enable_uart=1
dtoverlay=disable-bt
init_uart_clock=48000000
enable_gic=1
hdmi_force_hotplug=1

```

* **`dtoverlay=disable-bt`**: On physical Pi 4B boards, the BCM2711 routes **PL011 (`UART0` at `0xFE201000`)** to the onboard Bluetooth controller by default and routes Mini UART (`UART1`) to GPIO 14/15. Disabling Bluetooth swaps PL011 back onto GPIO 14/15 so your `uart.c` driver works without changing registers.
* **`init_uart_clock=48000000`**: Locks the PL011 reference clock to `48 MHz` so `UART0_IBRD = 26` and `UART0_FBRD = 3` produce an exact `115200` baud rate.
* **`enable_gic=1`**: Ensures the VideoCore firmware leaves the ARM GIC-400 enabled at `0xFF840000` (Low Peripheral mode) instead of legacy BCM2835 interrupt routing. It is set automatically when a device tree with `arm,gic-400` is loaded, but must be explicit for a bare-metal, non-DT kernel. (`arm_gic=1` is not a valid option.)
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

The embedded image also initialises the BCM2711 **AUX mini UART** on GPIO14/15 (ALT5) after PCIe setup, so this log works even without `dtoverlay=disable-bt`; it prints the final `fb:` geometry and every later `init:`/`compositor:` line.

[https://raspberry.tips/en/raspberrypi-tutorials/raspberry-pi-console-cable-usb-serial]
On macOS the adapter appears as /dev/cu.usbserial-XXXX or similar. Connect directly with the built-in screen command:
Find the exact device name with: 
```bash 
ls /dev/cu.*
```

On Linux the adapter typically appears as /dev/ttyUSB0. If screen isn’t installed (Raspberry Pi OS Lite, for example, doesn’t ship it), install it on Debian, Ubuntu or Raspberry Pi OS with:

```bash
# Linux / macOS
screen /dev/ttyUSB0 115200
# or
minicom -b 115200 -o -D /dev/cu.usbserial-XXXX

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

* **Rainbow splash never changes:** the firmware could not mount the boot FAT or find `kernel8.img`. Use Method B (a stock Pi OS boot partition) or rebuild `build/sd.img` with `make image`. A valid boot partition is FAT32 with at least 65,525 clusters.
* **RGB test pattern stays / hangs right after it:** use `enable_gic=1` (**not** `arm_gic=1`). On a stock Pi OS boot partition do not set `device_tree=bcm2711.dtb` (that file only exists in our images); let the stock `bcm2711-rpi-4-b.dtb` load so the firmware enables the GIC-400. `smp_init()` times out after ~1 s and continues on core 0 instead of hanging.
* **Boot progress:** after `fb_init()` the kernel mirrors its `kprintf` log to the HDMI framebuffer (5x7 font) until the compositor starts, and draws a small coloured square in the top-right: **red** = GIC, **green** = SMP, **blue** = USB, **yellow** = PCIe/xHCI, **magenta** = init thread created. The on-screen log now shows the `pcie:`/`xhci:` lines, which is the first thing to read if USB is dead.
* **Purplish-red tint / swapped colours:** the firmware pixel order is BGR (`SET_PIXEL_ORDER=0`) because all colours are `0xAARRGGBB`. Setting RGB swaps red and blue.
* **USB dead while the desktop works (Pi 4):** check these in order:
  1. The Pi 4 DTB advertises a **3 GB** inbound `dma-ranges` (PCIe 0x0..0xBFFFFFFF). Programming a 4 GB RC_BAR2/SCB0 (size code `0x11`) makes the controller decode the outbound VL805 BAR0 window at `0xC0000000` as inbound memory, so xHCI MMIO reads are wrong. Use size code **`0x10`** and keep the outbound window at `0xC0000000` (or Circle's `0xF8000000`). Also ensure the `NOTIFY_XHCI_RESET` property tag has request-parameter length **4** — the third mailbox tag word is the request length, not a request code.
  2. If `xhci: ... CRCR hi=0x0 lo=0x8` appears (bit 3 `CRR` set, pointer 0) and `Enable Slot` fails with `cc=0`, the controller was reset before it was ready. `xhci_init()` must wait for `USBSTS.CNR == 0` **before** `HCRST`, then wait for `HCRST`/`CNR` to clear. The VL805 firmware is still booting for a while after the mailbox reset and ignores `USBCMD`/`CRCR`/`DCBAAP` writes while `CNR=1`.
  3. If the on-board hub enumerates but `Address Device` fails with `cc=17` for the low-speed keyboard/mouse, the split Slot Context is wrong: `TTT` belongs only in the hub's slot context, and the hub's `Evaluate Context` must use `D0 | A0`. The log line `ctx hub=1 ports=4 ttt=3` confirms the hub context latched.
  4. Confirm the `.dma_low` pool is non-cacheable: the boot log should print `cmd pte=... attr_idx=1 (non-cacheable)`.
* **No serial input on the Pi 4 header:** output uses the AUX mini UART (GPIO14/15 ALT5) because Bluetooth owns PL011. Enable the mini-UART RX interrupt (`AUX_MU_IER` bit 0) and its GIC SPI 93 (`INTID 125`); `uart_handle_mini_irq()` drains it into `console_push_char()`. The serial shell is started by `init` in parallel with the compositor.
* **No UART output & green ACT LED does not blink:** `start4.elf` could not find `kernel8.img`, `config.txt`, or `start4.elf`/`fixup4.dat` are missing. Verify the image was built with `make image`, that `firmware/` contained both firmware files, and that `kernel=kernel8.img` is spelled accurately.
* **Garbled characters on UART:** Either `dtoverlay=disable-bt` is missing (causing Mini UART clock drift with core frequency) or `init_uart_clock=48000000` is missing from `config.txt`.
* **Serial prints `booted at EL1`, then hangs at `fb_init`:** Ensure `hdmi_force_hotplug=1` is in `config.txt`, `mbox_buf` is 16-byte aligned (`__attribute__((aligned(16)))`), and `Kernel` image + `.bss` does not collide with VideoCore GPU memory (default GPU split leaves `0x00000000`–`0x3B400000` safe for ARM).
* **Immediate `[SYNC EXCEPTION]` with `EC=0x25` (Data Abort):** An unaligned memory access occurred before the MMU was turned on, or a peripheral address was accessed outside `0xFE000000`–`0xFF850000` (e.g., if `arm_peri_high=1` was accidentally set in `config.txt`, which moves peripherals to `0x47E000000`).
---

## 6. Current Driver Status on Physical Pi 4B

The eMMC, PCIe/xHCI, and display paths have been aligned with Circle's real-hardware sequences. After flashing a freshly generated **`build/embed/sd.img`** (rebuilt with **`make embed-image`**; `make embed` alone only updates `kernel8.img`), the serial log should show:

```text
pcie: link up! endpoint 01:00.0 VID=0x1106 DID=0x3483
pcie: after xhci reset VID=0x1106 DID=0x3483
xhci: ready=1 reset_done=1 USBCMD=0x0 USBSTS=0x0
xhci: CRCR programmed hi=0x0 lo=0x...001 (want 0x...000)
xhci: cmd pte=... attr_idx=1 (non-cacheable)
xhci: No-Op command ok (cc=1, ...)
xhci: port 1 connected ...
xhci: enumerated USB2 Hub on port 1 (... ctx hub=1 ports=4 ttt=3)
xhci: hub slot 1 port 3 connected (status=0x303 speed=2)
xhci: enumerated USB HID Keyboard ...
xhci: enumerated USB HID Mouse ...
init: starting Wayland Desktop Environment...
xv6-rpi4 shell (type 'help' for commands)
$
fb: ... (cacheable)
compositor: starting...
```

The `xv6-rpi4 shell` prompt appears on the serial console in parallel with the desktop; serial input reaches it through the AUX mini-UART RX interrupt.

Key points:

* **eMMC:** The Pi 4 SD slot is EMMC2 (`0xFE340000`). If the log says `EMMC2 failed` and falls back to `0xFE300000`, the SD card will not work; investigate the EMMC2 power/clock/CMD sequence rather than the fallback. ADMA2 should normally be reported as `on`; the PIO fallback is used if the controller does not advertise it.
* **PCIe/xHCI:** The VL805 is `VID=0x1106 DID=0x3483`. The mailbox firmware reset must run before BAR0 programming. `xhci_init()` waits for `USBSTS.CNR == 0` **before** `HCRST`; skipping this makes the reset and all `CRCR`/`DCBAAP` writes disappear and leaves the command ring running at address 0 (`CRCR=0x8`). 64-bit xHCI registers are written low-dword-then-high-dword, and `CRCR` is verified after programming. The `.dma_low` pool is remapped `MT_NORMAL_NC`. USB interrupts use legacy **INTA** (INTID 175) on Pi 4; QEMU uses the same path in this tree. `gic_init_distributor()` explicitly sets `GICD_ICFGR` to **level-sensitive** for PCIe INTA. `xhci_ack_interrupts()` clears all set `USBSTS` sources (not only `EINT`), and `xhci_poll()` re-checks the event ring after the ACK. Missing any of these can make the mouse stop after the first click because the level interrupt is never deasserted or the press/release TRB pair is stranded.
* **USB 2.0 hub & split devices:** The Pi 4 keyboard/mouse sit behind the on-board VIA Labs USB 2.0 hub on root port 1. The hub slot context must be updated with `Hub=1`, `NumberOfPorts`, `MTT` and `TTT` using `D0 | A0` Evaluate Context (readback `ctx hub=1 ports=4 ttt=3`). Low/full-speed children carry only `TTHubSlotID`/`TTPortNumber`/`MTT`; `TTT` stays 0 in the child. Writing `TTT` into the child causes `Address Device cc=17`.
* **Serial console:** Output goes to the AUX mini UART because Bluetooth owns PL011. Serial input needs the mini-UART RX interrupt (`AUX_MU_IER`, GIC SPI 93 / INTID 125). `init` keeps `sh.elf` running on the console alongside the compositor.
* **Display:** `fb_init()` requests a 1280×720 cacheable framebuffer. The compositor renders only the dirty rectangle into its backbuffer, copies rows with `memcpy()`, and publishes only the damage rectangle with `SYS_fb_flush`. Window drags and terminal updates repaint only their damage rectangles.
* **SD image:** Regenerate the self-contained image with **`make embed-image`** (not `make embed`, which only rebuilds `kernel8.img`) after any kernel or user-space change. A card that experienced the earlier FAT32 concurrency crashes may still contain cross-linked clusters and should be reflashed or reformatted.
