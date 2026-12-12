# Lab 1: Bare-Metal Boot, PL011 UART, GIC-400, and Framebuffer on Raspberry Pi 4B (BCM2711)

This tutorial documents the architecture, memory layout, and implementation details of **Lab 1** for `xv6-rpi4`, targeting the **Raspberry Pi 4B (BCM2711, Cortex-A72)** in 64-bit mode (`AArch64`) under Low Peripheral mode (`0xFE000000`).

By the end of Lab 1, the kernel:
1. Boots from `0x80000`, drops cleanly from `EL2` to `EL1`, assigns per-core stacks, parks secondary cores (`1–3`), zeros `.bss`, and installs `VBAR_EL1`.
2. Initializes the **PL011 UART0** console (`115200 8N1`) and provides formatted `kprintf()` and `PANIC()` / `ASSERT()` diagnostics.
3. Allocates a 32-bit ARGB linear framebuffer via the **VideoCore Property Mailbox** (`0xFE00B880`) and renders a boot test pattern.
4. Configures the **ARM GIC-400** interrupt controller (`0xFF840000`) and drives a preemptive **100 Hz** physical timer tick (`PPI 30`).

---

## 1. Directory Structure & Build System

```text
.
├── Makefile
├── build/                 # Auto-generated object files, kernel8.elf, kernel.img
└── src/
    ├── linker.ld          # Memory layout and per-CPU boot stack reservation
    ├── kernel/
    │   ├── define.h       # Fixed-width types, bit macros, PANIC/ASSERT
    │   ├── aarch64.h      # System register intrinsics, barriers, cache/TLB ops
    │   ├── boot.S         # EL2 -> EL1 transition, stack setup, core parking
    │   ├── vectors.S      # 2 KB-aligned EL1 exception vector table
    │   ├── uart.h / .c    # PL011 UART0 driver (GPIO 14/15)
    │   ├── printf.h / .c  # Formatted kprintf() and _panic() register dumps
    │   ├── mbox.h / .c    # VideoCore Property Mailbox IPC with D-cache flush
    │   ├── fb.h / .c      # Linear ARGB framebuffer initialization & 2D drawing
    │   ├── gic.h / .c     # GIC-400 Distributor/CPU interface & CNTP timer
    │   └── main.c         # Kernel entry point (kmain) and sync fault handler
    └── usr/               # User-space EL0 programs (populated in Labs 3–5)
```

### Critical Compiler Flags (`Makefile`)
When compiling bare-metal AArch64 code before the MMU (`SCTLR_EL1.M`) is enabled in Lab 3, two compiler flags are mandatory:
* **`-mstrict-align`**: With the MMU disabled, the Cortex-A72 treats all memory as `Device-nGnRnE` and traps on any unaligned multi-byte access (`ESR_EL1.EC = 0x25`). `-mstrict-align` prevents GCC from emitting unaligned load/store optimizations.
* **`-mgeneral-regs-only`**: Prevents GCC from using SIMD/FP (`Q0–Q31`) registers for `memcpy`/`memset` in kernel space unless explicitly enabled.

---

## 2. Linker Layout (`src/linker.ld`)

The Raspberry Pi 4B 64-bit bootloader (`start4.elf`) loads `kernel8.img` at physical address **`0x80000`** (`make` produces the raw kernel as `build/kernel.img`; `make image` copies it into the boot partition as `kernel8.img`).

```ld
ENTRY(_start)

SECTIONS
{
    . = 0x80000;

    .text.boot : {
        KEEP(*(.text.boot))
    }

    .text : { *(.text .text.*) }
    .rodata : ALIGN(4096) { *(.rodata .rodata.*) }
    .data : ALIGN(4096) { *(.data .data.*) }

    .bss (NOLOAD) : ALIGN(16) {
        __bss_start = .;
        *(.bss .bss.*)
        *(COMMON)
        . = ALIGN(16);
        __bss_end = .;
    }

    . = ALIGN(4096);
    _end = .;

    /* Reserve 4 x 16 KB boot stacks (64 KB total) */
    __stack_bottom = _end;
    __stack_top = _end + 0x10000;
}
```

* **`KEEP(*(.text.boot))`** guarantees `_start` in `boot.S` is placed at byte offset `0` (`0x80000`) regardless of link order.
* **`__stack_top`** sits `64 KB` above `_end`, giving each of the 4 Cortex-A72 cores an isolated `16 KB` (`0x4000`) stack slice (`__stack_top - cpuid * 0x4000`).

---

## 3. Boot Sequence & Exception Vectors (`boot.S` & `vectors.S`)

### EL2 to EL1 Transition (`boot.S`)
On the Raspberry Pi 4B, firmware enters `_start` in **EL2** (Hypervisor mode) on all four cores simultaneously:
1. **Core Identification & Stack Assignment**: Reads `MPIDR_EL1` (`bits [7:0]`) to obtain `cpuid` (`0..3`) and computes its stack pointer.
2. **Hypervisor Configuration (`EL2` → `EL1h`)**:
   * Sets `HCR_EL2.RW = 1` (`1 << 31`) so `EL1` executes in 64-bit AArch64 mode.
   * Sets `CNTHCTL_EL2` bits `[1:0]` so `EL1` can access the physical timer (`CNTP_TVAL_EL0` / `CNTP_CTL_EL0`).
   * Clears `SCTLR_EL1` (`msr sctlr_el1, xzr`) to ensure deterministic reset state on physical hardware.
   * Sets `SPSR_EL2 = 0x3c5` (DAIF masked, returning to `EL1h` using `SP_EL1`) and executes `eret` into `el1_entry`.
3. **Core Parking & `.bss` Zeroing**:
   * Installs `vectors` into `VBAR_EL1`.
   * Secondary cores (`cpuid != 0`) enter `secondary_park` (`wfe` loop) until Lab 5 SMP bring-up.
   * Core `0` clears `[__bss_start, __bss_end)` in 16-byte chunks (`stp xzr, xzr, [x2], #16`) and branches to `kmain()`.

### Exception Vector Table (`vectors.S`)
AArch64 requires `VBAR_EL1` to be **2048-byte aligned** (`.align 11`), with each of the 16 vector entries spaced **128 bytes** apart (`.align 7`):
* **`SAVE_REGS` / `RESTORE_REGS`**: Saves `x0–x30`, `ELR_EL1`, and `SPSR_EL1` (`34 * 8 = 272` bytes, keeping `SP` 16-byte aligned) onto the kernel stack before calling `handle_sync_c()` or `handle_irq_c()`.

---

## 4. BCM2711 Low Peripheral Map & PL011 UART (`uart.c`)

In Low Peripheral mode, BCM2711 MMIO peripherals begin at **`0xFE000000`** (unlike `0x3F000000` on Raspberry Pi 3).

| Peripheral | Base Address | Purpose |
| :--- | :--- | :--- |
| **GPIO Controller** | `0xFE200000` | Pin function select (`GPFSEL1`) & pull-up/down (`GPIO_PUP_PDN0`) |
| **PL011 UART0** | `0xFE201000` | Primary serial console (`115200 8N1`) |
| **VideoCore Mailbox** | `0xFE00B880` | Property tag IPC with the VideoCore VI GPU |
| **ARM GIC-400** | `0xFF840000` | Generic Interrupt Controller (`GICD` at `+0x1000`, `GICC` at `+0x2000`) |

### PL011 Baud Rate Math
With `init_uart_clock=48000000` (`48 MHz`), the baud rate divisor for `115200` baud is:
$$\text{Divisor} = \frac{48{,}000{,}000}{16 \times 115{,}200} = 26.041666\dots$$
* Integer divisor: `UART0_IBRD = 26`
* Fractional divisor: $\text{round}(0.041666 \times 64) = 3 \implies \text{UART0\_FBRD} = 3$

> **BCM2711 AXI Ordering Rule:** When switching MMIO accesses between two different peripherals (e.g., GPIO to PL011, or GICD to GICC), execute `arch_dsb_sy()` so the BCM2711 AXI interconnect does not reorder transactions across peripheral boundaries.

---

## 5. VideoCore Mailbox & Linear Framebuffer (`mbox.c` & `fb.c`)

The VideoCore VI GPU communicates with the ARM cores via Mailbox Channel 8 (`MBOX_CH_PROP`).

1. **Alignment & Bus Address Translation**:
   * The property tag buffer (`mbox_buf`) must be **16-byte aligned** because the lower 4 bits of the 32-bit mailbox message encode the channel number (`8`).
   * VideoCore returns the allocated framebuffer as a GPU bus address (`0xC0000000` alias). Mask with `& 0x3FFFFFFFU` to convert it into an ARM physical address.
2. **Cache Maintenance (`dc civac`)**:
   * The VideoCore GPU does not snoop Cortex-A72 data caches. Before writing to `MBOX_WRITE` and after reading from `MBOX_READ`, `mbox_call()` cleans and invalidates the buffer's cache lines using `dc civac` + `dsb sy`.

---

## 6. GIC-400 & ARM Generic Timer (`gic.c`)

The BCM2711 replaces the legacy BCM2835 interrupt controller with an **ARM GIC-400**:
* **Distributor (`GICD`, `0xFF841000`)**: Global interrupt routing and priority configuration. Shared Peripheral Interrupts (SPIs, IDs `32+`) are targeted to Core `0` (`GICD_ITARGETSR[irq] = 0x01`).
* **CPU Interface (`GICC`, `0xFF842000`)**: Banked per-core interface. Setting `GICC_PMR = 0xFF` unmasks all priority levels; reading `GICC_IAR` acknowledges an incoming IRQ, and writing `GICC_EOIR` signals completion.
* **Physical Timer (`PPI 30`)**: Private Peripheral Interrupt `30` triggers when `CNTPCT_EL0` reaches the compare value programmed via `CNTP_TVAL_EL0 = get_clock_frequency() / 100` (`100 Hz` system tick).

---

## 7. Building, Emulating & Hardware Deployment

### Running in QEMU
```bash
make clean && make run
```
*(In QEMU's `raspi4b` machine, the first `-serial stdio` flag attaches directly to PL011 `UART0`).*

Expected serial output:
```text
xv6-rpi4: booted at EL1 (cpu 0, clock 54000000 Hz)
fb: 1024x768 (32-bit), pitch=4096, addr=0x3e402000, size=3145728
xv6-rpi4: GIC-400 & 100Hz timer online
```

### Running on Physical Raspberry Pi 4B Hardware
1. Run `make image` to build `build/sd.img` (kernel, `config.txt`, DTB and user programs in one FAT32 image). Put `start4.elf` and `fixup4.dat` in `firmware/` first; see `docs/realhardware.md`.
2. Flash `build/sd.img` with Raspberry Pi Imager (*Use custom*). The included `config.txt` is:
   ```ini
   arm_64bit=1
   kernel=kernel8.img
   device_tree=bcm2711.dtb
   enable_uart=1
   dtoverlay=disable-bt
   init_uart_clock=48000000
   enable_gic=1
   hdmi_force_hotplug=1
   ```
3. Wire a **3.3V** USB-to-TTL adapter to **Pin 6 (`GND`)**, **Pin 8 (`GPIO 14 / TXD0` → Adapter `RX`)**, and **Pin 10 (`GPIO 15 / RXD0` → Adapter `TX`)**, and connect micro-HDMI to **`HDMI0`** (adjacent to the USB-C power port).

---

## 8. Lab 1 Completion Checklist

- [x] `boot.S` & `linker.ld`: Drops from `EL2` to `EL1h`, sets up 4 × 16 KB stacks, clears `.bss`, parks secondary cores.
- [x] `vectors.S`: Aligned `VBAR_EL1` table saving/restoring full register context on synchronous and IRQ traps.
- [x] `uart.c` & `printf.c`: PL011 `UART0` (`115200 8N1`), `kprintf()`, and `_panic()` dumping `ESR_EL1`, `FAR_EL1`, and `ELR_EL1`.
- [x] `mbox.c` & `fb.c`: VideoCore property mailbox IPC with cache flushing and `1024x768x32` linear framebuffer output.
- [x] `gic.c`: GIC-400 Distributor/CPU interface initialization and `100 Hz` `PPI 30` timer interrupts.

**Next Milestone — Lab 2:** Implement SMP-safe spinlocks (`ldaxr`/`stlxr`), a physical 4 KB page allocator (`kalloc.c`), and preemptive kernel thread context switching (`swtch.S` / `proc.c`).