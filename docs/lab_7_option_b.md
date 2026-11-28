# Lab 7 Option B: Event-Driven Interrupts, `sleep()`/`wakeup()`, & USB Hot-Plug

Lab 7 Option B upgrades the `xv6-rpi4` PCIe/xHCI/USB-HID stack from timer-polled busy-waiting to a fully interrupt-driven, zero-idle-CPU architecture with runtime USB hot-plugging.

---

## 1. End-to-End Interrupt & Event Architecture

```text
+-----------------------------------------------------------------------------+
| EL0 User Space (testusb.elf / testmouse.elf / sh.elf)                       |
|   open("/dev/mouse0", O_RDONLY)             -> blocks in sleep(&mouse_rx)   |
|   open("/dev/mouse0", O_RDONLY | O_NONBLOCK)-> returns 0 immediately        |
+-----------------------------------------------------------------------------+
                                      ^
                                      | wakeup(&mouse_rx) / wakeup(&kbd_rx)
+-----------------------------------------------------------------------------+
| VFS & HID Class Driver (file.c, usbhid.c, usbhid.h)                         |
|   file_read(FD_MOUSE0) -> mouse_read_event(&ev, f->nonblock)                |
+-----------------------------------------------------------------------------+
                                      ^
                                      | usbhid_handle_report(dev, buf, len)
+-----------------------------------------------------------------------------+
| xHCI Host Controller Driver (xhci.c, xhci.h)                                |
|   TRB_TYPE_TRANSFER_EVT (32) -> decode report + re-arm Interrupt IN ring    |
|   TRB_TYPE_PORT_CHG_EVT (34) -> hot-plug attach (PR -> setup) / detach      |
|   xhci_ack_interrupts()      -> clear USBSTS.EINT & IMAN.IP (RW1C)          |
+-----------------------------------------------------------------------------+
                                      ^
                                      | GIC-400 Distributor & CPU Interface
+-----------------------------------------------------------------------------+
| Interrupt Controller & PCIe Root Complex (gic.h, gic.c, pcie.c)             |
|   QEMU raspi4b: Legacy PCIe INTA -> GIC SPI 143 (INTID 175)                 |
|   Real Pi 4B:   BCM2711 PCIe MSI -> GIC SPI 148 (INTID 180) + pcie_msi_ack()|
+-----------------------------------------------------------------------------+

```

### How Hardware vs. QEMU Interrupt Routing Differs

* **Real Raspberry Pi 4B (BCM2711 + VIA VL805):** Inbound PCIe MSI memory writes to `0xFFFFFFF0` trigger the BCM2711 PCIe Root Complex MSI controller, raising **GIC-400 SPI 148 (`INTID 180`)**.


* **QEMU `raspi4b` (`qemu-xhci` with `msi=off,msix=off`):** QEMU's `bcm2838` PCIe bridge does not forward MSI writes into GIC SPI 148, so `qemu-xhci` asserts legacy level-triggered **PCIe INTA**, which maps to **GIC-400 SPI 143 (`INTID 175`)**.


* **Unified Handler:** Enabling and handling **both** `IRQ_PCIE_INTA` (`175`) and `IRQ_PCIE_MSI` (`180`) in `gic.c` allows the exact same `kernel8.img` binary to run interrupt-driven in QEMU and on physical Raspberry Pi 4B silicon without timer-tick polling.



---

## 2. Step-by-Step Implementation Guide

### Step 1: Dual PCIe Interrupt Routing in GIC-400 (`gic.h` & `gic.c`)

1. **Define Both PCIe Interrupt IDs (`src/kernel/gic.h`):**
```c
#define IRQ_TIMER_PPI 30U
#define IRQ_PCIE_INTA 175U // SPI 143 (32 + 143): QEMU raspi4b legacy PCIe INTA
#define IRQ_PCIE_MSI  180U // SPI 148 (32 + 148): BCM2711 PCIe MSI controller

```


2. **Enable Both SPIs & Dispatch `xhci_poll()` (`src/kernel/gic.c`):**
* Enable `IRQ_PCIE_INTA` and `IRQ_PCIE_MSI` targeting Core 0 (`0x01`) inside `gic_init_distributor()`.


* Acknowledge MSI status via `pcie_msi_ack()` when `irq == IRQ_PCIE_MSI`, call `xhci_poll()` for both `175` and `180` **before** writing `GICC_EOIR` (so level-triggered INTA deasserts at the xHCI controller before GIC end-of-interrupt), and remove `xhci_poll()` from the timer tick:




```c
void gic_init_distributor(void)
{
    device_put_u32(GICD_CTLR, 0);

    u32 lines = ((device_get_u32(GICD_TYPER) & 0x1F) + 1) * 32;
    for (u32 i = 32; i < lines; i += 32)
    {
        device_put_u32(GICD_ICENABLER + (i / 32) * 4, 0xFFFFFFFF);
        device_put_u32(GICD_ICPENDR + (i / 32) * 4, 0xFFFFFFFF);
    }
    for (u32 i = 32; i < lines; i++)
    {
        GICD_IPRIORITYR[i] = 0xA0;
        GICD_ITARGETSR[i] = 0x01;
    }

    gic_enable_irq(IRQ_PCIE_INTA, 0x01); // Route PCIe legacy INTA (SPI 143, QEMU) to Core 0
    gic_enable_irq(IRQ_PCIE_MSI, 0x01);  // Route BCM2711 PCIe MSI (SPI 148, Pi 4B) to Core 0
    device_put_u32(GICD_CTLR, 1);
    arch_dsb_sy();
}

void handle_irq_c(void)
{
    u32 iar = device_get_u32(GICC_IAR);
    u32 irq = iar & 0x3FF;

    if (irq == IRQ_PCIE_MSI || irq == IRQ_PCIE_INTA)
    {
        if (irq == IRQ_PCIE_MSI)
            pcie_msi_ack();
        xhci_poll();
    }

    if (irq < 1020)
        device_put_u32(GICC_EOIR, iar);

    if (irq == IRQ_TIMER_PPI)
    {
        asm volatile("msr cntp_tval_el0, %0" ::"r"(timer_interval));
        if (myproc() != NULL)
            yield();
    }
}

```



---

### Step 2: PCIe INTx Unmasking & BCM2711 MSI Target (`pcie.h` & `pcie.c`)

1. **Clear INTx Disable Bit (Bit 10) in PCI Command Register (`src/kernel/pcie.c`):**
* When assigning BAR0 and enabling Bus Master + Memory Space on `01:00.0`, explicitly clear bit 10 (`Interrupt Disable`) so legacy INTA signaling is permitted when MSI is disabled:




```c
u32 cmd = pci_cfg_read32(VL805_BUS, VL805_DEV, VL805_FN, 0x04);
pci_cfg_write32(VL805_BUS, VL805_DEV, VL805_FN, 0x04, (cmd & ~(1U << 10)) | 0x06U);

```


2. **Configure BCM2711 MSI Controller & Endpoint Capability (`src/kernel/pcie.c`):**
* Program `PCIE_MISC_MSI_BAR_CONFIG_LO/HI` to `0xFFFFFFF0`, set `PCIE_MISC_MSI_DATA_CONFIG` to `0xFFE06540`, unmask `PCIE_MSI_INTR2_MASK_CLR`, and walk the PCI capability list (`Cap ID = 0x05`) to enable MSI if exposed by the endpoint.


* Export `void pcie_msi_ack(void);` in `pcie.h` to read and clear `PCIE_MSI_INTR2_STATUS`.





---

### Step 3: Blocking `sleep()` / `wakeup()` Queues (`usbhid.h`, `usbhid.c`, `syscall.c`, `file.c`)

1. **Condition-Variable Ring Reads (`src/kernel/usbhid.c`):**
* `mouse_read_event(MouseEvent *out, bool nonblock)` and `console_getc_blocking(bool nonblock)` acquire their ring-buffer spinlock and sleep while `r == w` unless `nonblock` or `myproc()->killed` is set.


* `usbhid_handle_report()` holds `kbd_rx.lock` across `prev_keys` edge-detection and calls `wakeup(&kbd_rx)` / `wakeup(&mouse_rx)` whenever a new key or mouse packet is enqueued:




```c
bool mouse_read_event(MouseEvent *out, bool nonblock)
{
    acquire(&mouse_rx.lock);
    while (mouse_rx.r == mouse_rx.w)
    {
        if (nonblock || myproc()->killed)
        {
            release(&mouse_rx.lock);
            return false;
        }
        sleep(&mouse_rx, &mouse_rx.lock);
    }
    *out = mouse_rx.buf[mouse_rx.r % MOUSE_BUF_SIZE];
    mouse_rx.r++;
    release(&mouse_rx.lock);
    return true;
}

```


2. **Propagate `O_NONBLOCK` & Clean Reused `File` Slots (`syscall.c` & `file.c`):**
* In `sys_openat()` (`src/kernel/syscall.c`), set `f->nonblock = (flags & O_NONBLOCK) != 0;` for `/dev/mouse0`.


* In `file_alloc()` (`src/kernel/file.c`), reset `ftable.file[i].nonblock = false;` so reused file table slots never inherit non-blocking mode from a previously closed descriptor.


* In `file_read()` (`src/kernel/file.c`), pass `f->nonblock` to `mouse_read_event(&ev, f->nonblock)` and copy `sizeof(ev)` bytes (`4` bytes) via `walkaddr_write()`.





---

### Step 4: xHCI Interrupt Clearing & Runtime USB Hot-Plug (`xhci.c`)

Four hardware register subtleties in `src/kernel/xhci.c` ensure interrupt storms, port disables, and DMA leaks cannot occur:

1. **Clear `USBSTS.EINT` & `IMAN.IP` (`xhci_ack_interrupts()`):**
* Both `USBSTS.EINT` (bit 3) and Interrupter 0's `IMAN.IP` (bit 0) are Read/Write-1-to-Clear (`RW1C`). Calling `xhci_ack_interrupts()` at the end of `xhci_init()` and `xhci_poll()` deasserts level-triggered INTA cleanly:




```c
static inline void xhci_ack_interrupts(void)
{
    u64 ir0 = xhci.rt_base + 0x20UL;
    device_put_u32(xhci.op_base + XHCI_OP_USBSTS, USBSTS_EINT);
    device_put_u32(ir0 + 0x00UL, (1U << 1) | 1U); // IE=1, clear IP (RW1C)
}

```


2. **Preserve `PORTSC` Without Clearing `PORTSC.PED` (`PORTSC_PRESERVE_MASK`):**
* In xHCI `PORTSC`, bit 1 (`PORTSC_PED`, Port Enabled/Disabled) is **RW1CS**—writing a `1` back to bit 1 immediately disables the port! Define `PORTSC_PRESERVE_MASK (~(PORTSC_W1C_MASK | PORTSC_PED))` and mask `sc` with it on every `PORTSC` write.




3. **Two-Phase Hot-Plug State Machine (`TRB_TYPE_PORT_CHG_EVT = 34`):**
* **Detach (`CCS == 0`):** Call `xhci_teardown_port(port_id)`, mark `dev->active = false`, and enqueue `TRB_TYPE_DISABLE_SLOT` (`10`).


* **Attach Phase 1 (`CCS == 1 && PED == 0`):** Assert Port Reset (`PORTSC_PR`).


* **Attach Phase 2 (`CCS == 1 && PED == 1`):** Once reset finishes, the controller emits a second `PORT_CHG_EVT`; call `xhci_setup_hid_device(p, speed)` while still holding `xhci.lock` (so no other core can race on `xhci.evt_ring`), reusing and zeroing existing per-slot DMA pages (`dev_ctx`, `ep0_ring`, `intr_ring`, `intr_buf`).




4. **Accurate HID Transfer Length (`xhci_handle_hid_transfer()`):**
* Compute `actual_len` from `dev->intr_mps` (`4` bytes for QEMU `usb-mouse`) minus the TRB residual (`ev->status & 0xFFFFFFU`), and re-arm the Interrupt IN TRB with `xfer_len`.





---

## 3. Build, QEMU Configuration, & Verification

### QEMU Command Line (`makefile`)

Attach `qemu-xhci` to `pcie.1` with `msi=off,msix=off` and attach `usb-kbd` and `usb-mouse` to `xhci.0` with explicit device IDs for monitor hot-plug testing:

```makefile
QEMU_USB_FLAGS = -device qemu-xhci,bus=pcie.1,id=xhci,msi=off,msix=off \
                 -device usb-kbd,bus=xhci.0,id=k1 \
                 -device usb-mouse,bus=xhci.0,id=m1

```

### Build & Run

```bash
make clean && make && make sd && make run

```

### Verification Output (`testusb` + QEMU Monitor Hot-Plug)

1. Launch `testusb` inside `sh` (which opens `/dev/mouse0` with `O_RDONLY` in blocking mode).


2. In the QEMU monitor **View -> compat_monitor()**
`device_del m1`: xhci: detached USB HID Mouse on port 6 (slot 2)
`device_add usb-mouse,bus=xhci.0,id=m1`: xhci: enumerated USB HID Mouse on port 7 (slot 2, dci 3, mps=4)


```text
$ testusb
testusb: opened /dev/mouse0 in BLOCKING mode (fd=3)
testusb: waiting for mouse movement (sleeps at 0% CPU until IRQ/MSI)...
testusb: try QEMU monitor hot-plug: 'device_del m1' then 'device_add usb-mouse,id=m1'
gic: received PCIe IRQ (intid=175)
[01/20] woke after 400 ms | dx=10 dy=10 buttons=0x0
xhci: detached USB HID Mouse on port 6 (slot 2)
xhci: enumerated USB HID Mouse on port 7 (slot 2, dci 3, mps=4)
[02/20] woke after 2401 ms | dx=7 dy=-3 buttons=0x0
[03/20] woke after 496 ms | dx=-4 dy=8 buttons=0x0

```


* **Verify Blocking Wakeup:** Confirm `woke after ... ms` reflects the idle sleep duration between mouse events with zero busy-wait CPU load.


* **Verify Hot-Plug Continuity:** Confirm `xhci: detached` and `xhci: enumerated` log cleanly and `testusb` resumes receiving events immediately without reopening `/dev/mouse0`.