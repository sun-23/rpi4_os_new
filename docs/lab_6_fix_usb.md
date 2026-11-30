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
---

## Later Hardening (Current Tree)

The original bring-up used BCM2711 MSI for xHCI. The current driver instead follows Circle's Pi 4 path:

* Legacy **INTA** is used (GIC SPI 143 / INTID 175); endpoint MSI is explicitly disabled and `PCI_INTERRUPT_PIN` is forced to 1. This avoids placing the BCM2711 MSI target inside the 4 GB inbound DMA window.
* The VideoCore VL805 firmware reset (`0x00030058`) runs **before** BAR0 assignment, because the reset can clear endpoint configuration.
* The RC is checked for Root Complex mode, the PCIe-to-PCIe class code is set, inbound BAR2 is set to little-endian, and the link is trained at Gen2.
* Port reset now waits for `PR` to clear, waits for USB3 link state U0, and delays 100 ms before addressing the device.
* xHCI interrupt endpoint intervals use the correct encoding, scratchpad allocation scales with `HCSPARAMS2`, and control-transfer failures are logged.
* The GIC distributor now sets every implemented interrupt to **level-sensitive** (`GICD_ICFGR = 0`). The Pi 4 PCIe INTA is level-triggered; leaving the GIC reset value edge-triggered can make the first click/report consume the only edge and freeze the mouse.
* `xhci_ack_interrupts()` writes back all set `USBSTS` bits (`PCD`, `HSE`, `HCE`, `EINT`, ...), not only `EINT`, because any enabled set bit keeps the level-triggered INTA asserted.
* `xhci_poll()` re-checks the event ring after acknowledging, closing the press/release race that could otherwise strand the release TRB and leave the interrupt endpoint unarmed.

See `docs/lab_6_partB_Pcie_xhci_usb_stack.md` section 8 for the full list.
