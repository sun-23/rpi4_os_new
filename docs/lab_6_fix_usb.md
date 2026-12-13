Here is a structured engineering post-mortem and debugging walkthrough documenting how the PCIe/xHCI bring-up, non-blocking USB HID input pipeline, and AArch64 `RESTORE_REGS` IRQ preemption race were diagnosed and resolved.

---

## 1. BCM2711 PCIe & xHCI Bring-Up (`VID=0x1b36:0x000d` / `VL805`)

### Symptom

During boot, the BCM2711 PCIe Root Complex trained the link (`link up! endpoint 01:00.0 VID=0x1b36 DID=0xd`), but reading the xHCI Capability Register (`CAPLENGTH` / `HCIVERSION`) returned `0xFF` / `0xFFFF` (unclaimed PCIe master abort).

### Root Cause

1. **PCIe Outbound Window Base Mismatch:** QEMU's `bcm2838` PCIe host bridge maps its PCIe MMIO aperture starting at **`0xC0000000`**, whereas `0xF8000000` fell outside QEMU's active outbound BAR routing window.
2. **64-Bit BAR0 Programming (`qemu-xhci`):** Red Hat's `qemu-xhci` (`0x1b36:0x000d`) exposes a 64-bit Memory BAR (`BAR0` + `BAR1`), and VideoCore mailbox reset (`0x00030058`) is only applicable to the real Raspberry Pi 4B VIA VL805 controller (`VID = 0x1106`).

### Fix (`src/kernel/pcie.h` & `src/kernel/pcie.c`)

* Relocated `VL805_BAR0_PCI_ADDR` to **`0xC0000000U`** (compatible with both QEMU `qemu-xhci` and real Raspberry Pi 4B VL805 hardware).


* Updated the Root Port (`00:00.0`) Memory Base/Limit register (`0x20`) to `0xC000C000U`, programmed both `BAR0` (`0x10`) and `BAR1` (`0x14`), and gated VideoCore firmware mailbox notification on `vid == 0x1106U`.


* **Verification:** Boot logs confirmed `BAR0=0xc0000004 | xHCI CAPLENGTH=0x40 HCIVERSION=0x100` and enumerated both the USB HID Keyboard (slot 1) and USB HID Mouse (slot 2).

---

## 2. USB HID Mouse & Non-Blocking Input Pipeline

### Symptom

Even after xHCI enumerated the USB HID mouse, `/dev/mouse0` produced no movement events in `testmouse.elf`, and calling `read(0, &c, 1)` on `stdin` blocked the UI render loop.

### Root Cause

1. **Missing `SET_IDLE(0)` & Packet Length Alignment:** HID boot mice require `SET_IDLE(0)` (`bRequest = 10`) after `SET_PROTOCOL(0)` to stream interrupt reports reliably, and Interrupt IN TRBs should match `dev->intr_mps` (`4` bytes for mouse, `8` bytes for keyboard).
2. **Polling Frequency & Spinlock Safety:** Polling `xhci_poll()` only inside `file_read()` risked missing events during framebuffer rendering; calling it from both the timer IRQ and `file_read()` required a `Spinlock` (`xhci.lock`) to serialize Event Ring dequeue pointer (`ERDP`) updates.
3. **Blocking Console Reads:** Standard `FD_CONSOLE` yielded in a blocking loop until a key arrived, stalling single-threaded EL0 GUI loops.

### Fix (`src/kernel/xhci.c`, `src/kernel/file.c`, `src/kernel/syscall.c`)

* Added `SET_IDLE(0)` (`xhci_control_xfer(dev, 0x21, 10, 0, dev->iface_num, 0, NULL)`) during HID device setup and guarded `xhci_poll()` with `xhci.lock` (`acquire`/`release` masks local IRQs via `push_off()`).
* Hooked `xhci_poll()` into the CPU 0 timer IRQ handler (`handle_irq_c`) so USB HID packets drain continuously into `mouse_rx` and `kbd_rx` ring buffers.
* Added `FD_MOUSE0` (`/dev/mouse0`) returning 4-byte `MouseEvent` structs non-blockingly (`0` when empty) and added `O_NONBLOCK` (`0x800`) support on `/dev/console` (`FD_CONSOLE`).



---

## 3. AArch64 `RESTORE_REGS` IRQ Preemption Race (`BAD SP` / `Data Abort`)

### Symptom

Under concurrent keyboard/mouse polling and timer preemption across SMP cores, user processes (`pid=3`, `pid=4`) panicked with:

* `ESR_EL1 = 0x96000007` (`EC=0x25` EL1 Data Abort, `ISS=0x7` Level 3 Translation Fault) at `ELR_EL1 = 0xffff000000082158` (`vectors.S`, inside `RESTORE_REGS`) with `FAR_EL1 = 0xffff00003e2f0080`.
* `ESR_EL1 = 0x2000000` (`EC=0x0`) at `ELR_EL1 = 0xffff000000082154` (`msr spsr_el1, x23`).
* `BAD SP on pid=4 (init): context.sp=0xffff00003b0286f0` during `scheduler()` context switching.

### Root Cause

1. **Disassembly & Syndrome Analysis:** `aarch64-elf-addr2line` and `objdump` pinned `0xffff000000082154`–`0xffff000000082158` directly inside the `RESTORE_REGS` macro (`msr elr_el1, x22`; `msr spsr_el1, x23`; `ldp x28, x29, [sp, #224]`).


2. **Unmasked IRQ Window During Exception Return:** `handle_sync_c()` enabled interrupts (`arch_enable_irq()`) to allow preemptible syscalls, and `forkret()` also unmasked IRQs before jumping to `trapret`. However, neither path re-masked `DAIF.I` before executing `RESTORE_REGS`.


3. **Corrupted Return State:** When a timer IRQ (`irq_el1h`) fired mid-way through `RESTORE_REGS`—after `ELR_EL1` and `SPSR_EL1` had already been loaded with the user process's EL0 return state, or while callee-saved registers (`x19`–`x29`) were half-restored—the nested IRQ handler saved and switched out a corrupted kernel context (`context.sp` pointing into the `0x3B000000+` VideoCore/framebuffer region).

### Fix (`src/kernel/vectors.S`)

Masked IRQs atomically at the entry of `RESTORE_REGS` so `Trapframe` restoration (`ELR_EL1`, `SPSR_EL1`, `SP_EL0`, and general-purpose registers) can never be preempted before `eret` (which hardware-atomically restores `DAIF` from `SPSR_EL1`):

```assembly
.macro RESTORE_REGS
    msr     daifset, #0x2
    ldp     x22, x23, [sp, #(16 * 16)]
    ldp     x30, x21, [sp, #(16 * 15)]
    msr     sp_el0,   x21
    msr     elr_el1,  x22
    msr     spsr_el1, x23
    ...
    add     sp, sp, #(36 * 8)
    eret
.endm

```

---

## 4. Real Pi 4B VL805: Dead Command Ring (`CRCR = 0x8`, `Enable Slot cc=0`)

### Symptom

QEMU was fully working, but on a physical Raspberry Pi 4B the PCIe link and port reset succeeded (`PORTSC.PED=1`) while `Enable Slot` failed (`cc=0`, `USBSTS=0`) and the event ring stayed empty. The diagnostic output showed:

```text
xhci: cmd probe 2 FAILED (cc=0, evt=0x0, db=0x0, CRCR hi=0x0 lo=0x8)
xhci: port 1 connected (PORTSC=0x40200e03, speed=3, usb2)
xhci: Enable Slot failed on port 1 (attempt 1, cc=0, USBSTS=0x0)
```

`CRCR = 0x8` is the giveaway: bit 3 (`CRR`, Command Ring Running) is set while the ring pointer (bits 63:6) is `0`. The controller was running a command ring at physical address 0, so no command could ever execute and no completion event could ever be posted.

### Root Cause

The initialization sequence issued `HCRST` before the VL805 firmware had finished booting. After the VideoCore mailbox reset the controller holds `USBSTS.CNR` (Controller Not Ready) set; while `CNR=1`, writes to `USBCMD`, `CRCR`, `DCBAAP`, and the interrupter registers are ignored. The reset was therefore dropped, the command ring was still running from its reset value, and the later `USBCMD.RS = 1` started it with `CRCR = 0`.

The xHCI spec only allows the `CRCR` pointer to change while the command ring is stopped (`CRCR.CRR == 0`), so every subsequent `CRCR` write, including all probe variants, was ignored.

### Fix (`src/kernel/xhci.c`)

1. Match Circle's `CXHCIDevice::HWReset()` exactly: poll `USBSTS.CNR` until `0` **before** setting `USBCMD.HCRST`, then wait for `HCRST == 0` and `CNR == 0`.
2. Issue `HCRST` as a read-modify-write (`USBCMD | HCRST`) instead of clobbering `USBCMD`.
3. Program `CRCR`, `DCBAAP`, `ERSTBA`, and `ERDP` as two 32-bit stores, **lower dword then upper dword** (Circle's `op_write64()` order). A single 64-bit store to these VL805 registers is not reliable.
4. Read back `CRCR` after programming; if the pointer did not stick, stop the command ring (`CRCR.CS`) and write the pointer again.
5. Start the controller with `INTE` then `RS` (read-modify-write) and prove command/event DMA with a `No-Op` command before scanning ports.
6. Map the `.dma_low` xHCI pool `Normal Non-cacheable` with `kvm_remap_nocache()`, so the rings are truly uncached (`attr_idx=1` in the boot log) instead of relying only on manual cache maintenance.

Expected log after the fix:

```text
xhci: ready=1 reset_done=1 USBCMD=0x0 USBSTS=0x0
xhci: CRCR programmed hi=0x0 lo=0xb9001 (want 0xb9000)
xhci: dma ... cmd=0xb9000 evt=0xba000 erst=0xbb000
xhci: cmd pte=... attr_idx=1 (non-cacheable)
xhci: No-Op command ok (cc=1, ...)
```

---

## 5. Real Pi 4B: Low-Speed Devices Behind the Onboard Hub (`Address Device cc=17`)

### Symptom

With the command ring fixed, the on-board VIA Labs 4-port USB 2.0 hub (root port 1) enumerated, and its downstream ports reported low-speed devices (`status=0x303`, speed 2). `Address Device` then failed for each device with `cc=17` (USB Transaction Error).

### Root Cause

The split-transaction Slot Context was built incorrectly:

1. **`TTT` was written into the child device's slot context.** `TTT` (TT Think Time) is only valid in the **hub's** slot context; Linux and Circle leave the child's `TTT = 0`.
2. **The hub's `Evaluate Context` used Add-only.** Circle re-evaluates the hub slot context with both `DropContextFlags = 1` and `AddContextFlags = 1` (`D0 | A0`). On the VL805 an Add-only update can leave the `Hub`/`TTT` bits unset, so the controller cannot use the hub as a transaction translator.

### Fix (`src/kernel/xhci.c`)

* `xhci_fill_slot_ctx()` now sets only `TTHubSlotID`, `TTPortNumber`, and `MTT` for a full/low-speed device behind a high-speed hub, and leaves `TTT = 0`.
* `xhci_setup_hub()` programs the hub slot context (`Hub = 1`, `NumberOfPorts`, `MTT`, `TTT`) with `D0 | A0`, and reads the output context back to prove it latched:

```text
xhci: enumerated USB2 Hub on port 1 (... ctx hub=1 ports=4 ttt=3)
```

* `Address Device` is retried up to 3 times; on failure the log prints the child slot context (`sc[0..2]`), speed, route, and TT slot/port.

After this, the keyboard and mouse behind the hub enumerate normally.

---

## 6. Serial Console Input (AUX Mini UART RX)

### Symptom

The kernel log and shell prompt appeared on the serial header on a real Pi 4B, but typing into `sh.elf` did nothing.

### Root Cause

The Pi firmware routes GPIO14/15 to the **AUX mini UART** because Bluetooth owns PL011. The driver mirrored output to the mini UART, but `uart_enable_rx_irq()` enabled RX interrupts on **PL011**, and the serial shell only ran after the compositor exited. Serial input therefore never reached `kbd_rx`.

### Fix (`src/kernel/uart.c`, `src/kernel/gic.c`, `src/kernel/gic.h`, `src/usr/init.c`)

* Enable the mini-UART RX interrupt (`AUX_MU_IER` bit 0) and route its GIC interrupt (SPI 93 → `INTID 125`, from the `/soc/serial@7e215040` DTB node).
* `uart_handle_mini_irq()` drains `AUX_MU_IO` into `console_push_char()`, waking `console_getc_blocking()` readers.
* `init` now keeps a shell on the serial console running **in parallel** with the Wayland compositor, restarting it if it exits, so the Pi remains usable over serial even when USB is dead.

---

## Summary Checklist of Root Causes & Fixes

| Layer | Bug | Fix |
| --- | --- | --- |
| **PCIe (`pcie.c` / `pcie.h`)** | Outbound window & `BAR0` at `0xF8000000` missed QEMU's `0xC0000000` PCIe MMIO aperture

 | Mapped `BAR0` and Root Port window (`0x20`) to `0xC0000000U` and gated mailbox reset on `VID == 0x1106`

 |
| **xHCI / HID (`xhci.c`)** | Missing `SET_IDLE(0)` and unguarded polling between IRQ and syscall | Added `SET_IDLE(0)`, `xhci.lock` spinlock, and timer-IRQ `xhci_poll()` |
| **VFS / Syscall (`file.c` / `syscall.c`)** | Blocking `read(0, ...)` stalled EL0 GUI loops | Added non-blocking `FD_MOUSE0` (`/dev/mouse0`) and `O_NONBLOCK` on `/dev/console`

 |
| **Trap Return (`vectors.S`)** | Timer IRQ preempted `RESTORE_REGS` after `arch_enable_irq()` in `handle_sync_c()` / `forkret()`

 | Added `msr daifset, #0x2` at the start of `RESTORE_REGS` so `eret` restores `DAIF` atomically |
| **xHCI init / VL805 (`xhci.c`)** | `HCRST`/`CRCR` written while `USBSTS.CNR=1`; reset dropped, ring ran at address 0 (`CRCR=0x8`), `Enable Slot cc=0` | Wait `CNR=0` before `HCRST`; write 64-bit registers low-then-high; verify/rewrite `CRCR`; prove with `No-Op` |
| **xHCI split transactions (`xhci.c`)** | `TTT` written into the child slot context; hub `Evaluate Context` Add-only | `TTT` only in the hub context; hub update uses `D0 \| A0`; `Address Device` retry + context dump |
| **Serial console (`uart.c`/`gic.c`/`init.c`)** | Mini-UART RX not IRQ-wired; shell only ran after the GUI exited | Mini-UART RX IRQ (SPI 93 / INTID 125); persistent shell on the serial console |
---

## Later Hardening (Current Tree)

The original bring-up used BCM2711 MSI for xHCI. The current driver instead follows Circle's Pi 4 path:

* Legacy **INTA** is used (GIC SPI 143 / INTID 175); endpoint MSI is explicitly disabled and `PCI_INTERRUPT_PIN` is forced to 1. This avoids placing the BCM2711 MSI target inside the inbound DMA window.
* The VideoCore VL805 firmware reset (`0x00030058`) runs **before** BAR0 assignment, because the reset can clear endpoint configuration.
* The RC is checked for Root Complex mode, the PCIe-to-PCIe class code is set, inbound BAR2 is set to little-endian, and the link is trained at Gen2.
* Port reset now waits for `PR` to clear, waits for USB3 link state U0, and delays 100 ms before addressing the device.
* xHCI interrupt endpoint intervals use the correct encoding, scratchpad allocation scales with `HCSPARAMS2`, and control-transfer failures are logged.
* The GIC distributor now sets every implemented interrupt to **level-sensitive** (`GICD_ICFGR = 0`). The Pi 4 PCIe INTA is level-triggered; leaving the GIC reset value edge-triggered can make the first click/report consume the only edge and freeze the mouse.
* `xhci_ack_interrupts()` writes back all set `USBSTS` bits (`PCD`, `HSE`, `HCE`, `EINT`, ...), not only `EINT`, because any enabled set bit keeps the level-triggered INTA asserted.
* `xhci_poll()` re-checks the event ring after acknowledging, closing the press/release race that could otherwise strand the release TRB and leave the interrupt endpoint unarmed.
* `xhci_init()` waits for `USBSTS.CNR == 0` before `HCRST`, then waits for reset completion. This is required on the VL805, whose firmware is still booting after the mailbox reset.
* `CRCR`/`DCBAAP`/`ERSTBA`/`ERDP` use two 32-bit writes (lower then upper dword); the `CRCR` pointer is read back and rewritten after a command-ring stop if it did not stick.
* The `.dma_low` xHCI pool is remapped `MT_NORMAL_NC` with `kvm_remap_nocache()`, and the boot log confirms `attr_idx=1 (non-cacheable)`.
* USB 2.0 split transactions: `TTHubSlotID`/`TTPortNumber`/`MTT` go in the child slot context, `TTT` only in the hub's; the hub is updated with `D0 | A0` Evaluate Context and its context is read back.
* The AUX mini-UART RX interrupt (SPI 93 / `INTID 125`) feeds the unified console, and `init` keeps a shell running on the serial console alongside the compositor.
* **Flashing:** `make embed` only rebuilds `build/embed/kernel8.img`. The flashable image is `build/embed/sd.img`, rebuilt by **`make embed-image`**; use that after any kernel or user-space change.

See `docs/lab_6_partB_Pcie_xhci_usb_stack.md` section 8 for the full list.
