# Lab 6 (Option B): BCM2711 PCIe Root Complex, xHCI Host Controller, and USB HID Input Stack

## 1. Executive Summary & System Architecture

Option B equips the `xv6-rpi4` AArch64 operating system kernel with a native, interrupt-safe USB Host stack built on top of the BCM2711 PCIe Root Complex (`0xFD500000`) and the eXtensible Host Controller Interface (xHCI). The driver supports both real Raspberry Pi 4B hardware (VIA VL805 USB 3.0 controller, `VID=0x1106:DID=0x3483`) and QEMU's `raspi4b` PCIe host bridge with `qemu-xhci` (`VID=0x1b36:DID=0x000d`).

Rather than relying on legacy serial polling alone, USB HID Boot Protocol keyboards and mice are enumerated during boot, polled concurrently via hardware timer interrupts and non-blocking VFS reads, and exposed to EL0 user-space GUI applications via `/dev/mouse0` and `/dev/console` (`O_NONBLOCK`).

### End-to-End Input & Execution Pipeline

```text
+-----------------------------------------------------------------------------+
| EL0 User Space (testmouse.elf / fbdemo.elf / sh.elf)                        |
|   - mmap("/dev/fb0", ...)   -> Direct 32-bit ARGB Framebuffer at 0x40000000 |
|   - read("/dev/mouse0", &ev, 4)         -> Non-blocking 4-byte MouseEvent   |
|   - read("/dev/console", &c, 1)         -> Non-blocking ASCII keystrokes    |
+-----------------------------------------------------------------------------+
                    |                                     |
                    v                                     v
+-----------------------------------------------------------------------------+
| Exception Vectors & Syscall Dispatch (vectors.S, syscall.c, file.c)         |
|   - sync_el0_64 -> handle_sync_c() -> sys_openat() / sys_read() / sys_mmap()|
|   - RESTORE_REGS masks IRQs (msr daifset, #0x2) before atomic `eret`        |
+-----------------------------------------------------------------------------+
                    ^                                     ^
                    |                                     |
+-----------------------------------------------------------------------------+
| USB HID Boot Class Driver (usbhid.c / usbhid.h)                             |
|   - mouse_rx: 64-entry ring buffer of MouseEvent {dx, dy, buttons, pad}     |
|   - kbd_rx:   128-byte ring buffer with key-down edge detection + modifiers |
+-----------------------------------------------------------------------------+
                                      ^
                                      | usbhid_handle_report()
+-----------------------------------------------------------------------------+
| xHCI Host Controller Driver (xhci.c / xhci.h)                               |
|   - DCBAA + Scratchpad Array + Command Ring + Event Ring (ERST)             |
|   - Per-device EP0 Control Ring & Interrupt IN Transfer Ring                |
|   - Dual-source polling: CPU 0 Timer IRQ (handle_irq_c) + file_read()       |
|   - Serialized via Spinlock (xhci.lock) with local IRQ masking (push_off)   |
+-----------------------------------------------------------------------------+
                                      ^
                                      | Outbound Window 0 (0x600000000)
+-----------------------------------------------------------------------------+
| BCM2711 PCIe Root Complex (pcie.c / pcie.h)                                 |
|   - Inbound DMA Window (RC_BAR2): PCIe 0x0..0xFFFFFFFF -> ARM DRAM 1:1      |
|   - Outbound MMIO Window 0: CPU 0x600000000 -> PCIe 0xC0000000 (1 MB)       |
+-----------------------------------------------------------------------------+
```

---

## 2. Physical Address Map & Non-Cacheable DMA Coherency

### 2.1 BCM2711 Physical & Kernel Virtual Address Layout (`vm.h`)

AArch64 Stage 1 translation is configured with a 48-bit virtual address space (`T0SZ = 16`, `T1SZ = 16`) and a **40-bit physical address space (`TCR_EL1.IPS = 0b010`, 1 TB)** so the kernel high-half direct map (`P2V(pa) = pa + 0xFFFF000000000000ULL`) can reach the BCM2711 PCIe outbound aperture at `0x600000000`:

| Physical Address Range | Size | Kernel Virtual Address (`TTBR1_EL1`) | MAIR Attribute | Purpose |
| :--- | :--- | :--- | :--- | :--- |
| `0x00000000 .. 0x3AFFFFFF` | 944 MB | `0xFFFF000000000000 .. 0xFFFF00003AFFFFFF` | `MT_NORMAL` (`0xFF`) | Kernel image, stacks, `kalloc()` pool (`< PHYSTOP`) |
| `0x3B000000 .. 0x3FFFFFFF` | 80 MB | `0xFFFF00003B000000 .. 0xFFFF00003FFFFFFF` | `MT_NORMAL_NC` (`0x44`), framebuffer re-mapped `MT_NORMAL` by `fb_init()` | VideoCore VI GPU split & `/dev/fb0` scanout buffer (cacheable + `SYS_fb_flush`) |
| `0xFC000000 .. 0xFFFFFFFF` | 64 MB | `0xFFFF0000FC000000 .. 0xFFFF0000FFFFFFFF` | `MT_DEVICE_nGnRnE` (`0x00`) | BCM2711 peripherals, PL011 UART0, GIC-400, PCIe RC (`0xFD500000`) |
| `0x600000000 .. 0x6000FFFFF` | 1 MB | `0xFFFF000600000000 .. 0xFFFF0006000FFFFF` | `MT_DEVICE_nGnRnE` (`0x00`) | PCIe Outbound Window 0 $\rightarrow$ xHCI `BAR0` (`0xC0000000`) |

### 2.2 Coherent DMA Allocator (`kalloc_dma` & `kvm_remap_nocache`)

Because the BCM2711 PCIe Root Complex is not hardware cache-coherent with the Cortex-A72 L1/L2 data caches, all xHCI shared data structures (DCBAA, Scratchpad Buffer Array, Command Ring, Event Ring, ERST, Device Input/Output Contexts, EP0/Interrupt Transfer Rings, and DMA transfer buffers) are allocated through `kalloc_dma(npages)`:

1. **Contiguous Allocation (`kalloc_contiguous`):** Scans `kmem.freelist` for `npages` physically adjacent 4 KB frames below `PHYSTOP` (`0x3B000000`).
2. **Cache Clean & Invalidate:** Loops across the virtual range in cache-line increments (`4 << ((CTR_EL0 >> 16) & 0xF)`) executing `dc civac` followed by `dsb sy`, ensuring no dirty cache lines remain in L1/L2 that could later evict over DMA writes.
3. **Page Table Remapping (`kvm_remap_nocache`):** Updates the Level 3 PTEs in `kernel_pt_high` (`TTBR1_EL1`) with `PTE_KERN_DMA` (`MT_NORMAL_NC`, Outer Shareable, `PXN | UXN`) and broadcasts `tlbi vmalle1is`.

---

## 3. BCM2711 PCIe Root Complex Driver (`pcie.c` / `pcie.h`)

The BCM2711 integrates a single-lane PCIe 2.0 Root Complex at `0xFD500000`. `pcie_init()` performs a deterministic 10-step hardware bring-up sequence:

### 3.1 Reset, SerDes Power-Up, and DMA Windows

1. **Assert Resets:** Writes `0x3` to `PCIE_RGR1_SW_INIT_1` (`+0x9210`), asserting both the bridge soft reset (bit 1) and downstream endpoint `PERST#` (bit 0) for 10 ms.
2. **Release Bridge Reset:** Writes `0x1` to `PCIE_RGR1_SW_INIT_1`, releasing bridge logic while holding the downstream xHCI controller in `PERST#`.
3. **Power Up SerDes:** Clears `PCIE_HARD_DEBUG_SERDES_IDDQ` (bit 27) in `PCIE_MISC_HARD_PCIE_HARD_DEBUG` (`+0x4204`) and waits 10 ms for analog transceiver stabilization.
4. **Configure Inbound DMA Window (`RC_BAR2`):**
   * Programs `PCIE_MISC_RC_BAR2_CONFIG_LO` (`+0x4034`) with `0x11` (encoding a $2^{17 + 15} = 4\text{ GB}$ window starting at PCIe `0x00000000`).
   * Enables address translation in `PCIE_MISC_UBUS_BAR2_CONFIG_REMAP` (`+0x40AC`, bit 0) and sets `SCB0_SIZE = 0x11`, `MAX_BURST_128`, `SCB_ACCESS_EN`, and `CFG_READ_UR_MODE` in `PCIE_MISC_MISC_CTRL` (`+0x4008`).
   * Result: Any DMA master read/write by xHCI to a 32-bit physical address `pa` (`V2P(kva)`) accesses ARM DRAM at `pa` directly.
5. **Configure Outbound Memory Window 0 (`CPU -> PCIe`):**
   * Maps CPU physical `0x600000000 .. 0x6000FFFFF` (`cpu_base_mb = 0x6000`, `cpu_limit_mb = 0x6000`) in `CPU_2_PCIE_MEM_WIN0_BASE_LIMIT` (`+0x4070`), `BASE_HI` (`+0x4080`), and `LIMIT_HI` (`+0x4084`).
   * Sets target PCIe bus address `CPU_2_PCIE_MEM_WIN0_LO` (`+0x400C`) = `0xC0000000U` (`VL805_BAR0_PCI_ADDR`) and `WIN0_HI` (`+0x4010`) = `0`.

### 3.2 Link Training, Configuration Space, and Firmware Upload

* **ECAM / Configuration Access (`pci_cfg_read32` / `pci_cfg_write32`):**
  * `bus == 0, dev == 0` accesses Root Port registers directly at `PCIE_BASE + reg`.
  * Downstream devices (`bus >= 1`) program `(bus << 20) | (dev << 15) | (fn << 12)` into `PCIE_EXT_CFG_INDEX` (`+0x9000`) and read/write `PCIE_EXT_CFG_DATA` (`+0x8000 + reg`).
* **Link Training:** Clears `PCIE_RGR1_SW_INIT_1` (`0x0`), waits 100 ms per PCIe specification, and polls `PCIE_MISC_PCIE_STATUS` (`+0x4068`) until both `PHYLINKUP` (bit 4) and `DL_ACTIVE` (bit 5) are asserted, then sets `CLKREQ_DEBUG_ENABLE` (bit 1).
* **Root Port & Endpoint BAR0 Setup:**
  * Configures Root Port `00:00.0` bus numbers (`0x18` = `0x00010100`: Primary=0, Secondary=1, Subordinate=1), memory window (`0x20` = `0xC000C000`), and Command register (`0x04` |= `0x06`, Memory Space + Bus Master).
  * Probes `01:00.0` (`VID=0x1106:DID=0x3483` on Pi 4B; `VID=0x1b36:DID=0x000d` on QEMU), assigns 64-bit `BAR0 = 0xC0000000` (`0x10`) and `BAR1 = 0` (`0x14`), and enables Memory Space + Bus Master (`0x06`).
  * On real VIA VL805 hardware (`vid == 0x1106U`), calls `mbox_notify_xhci_reset(0x00100000)` (VideoCore Property Tag `0x00030058`) so the GPU uploads the VL805 firmware image from SPI EEPROM/boot ROM.

---

## 4. xHCI Host Controller Driver (`xhci.c` / `xhci.h`)

### 4.1 Controller Initialization (`xhci_init`)

1. **Capability & Register Base Discovery:** Reads `CAPLENGTH`, `HCSPARAMS1`, `HCSPARAMS2`, `HCCPARAMS1`, `DBOFF`, and `RTSOFF` from `VL805_MMIO_KVA` (`P2V(0x600000000)`), computing `op_base`, `db_base`, `rt_base`, `max_slots` (capped at `16`), `max_ports`, and `ctx_size` (`32` or `64` bytes based on `HCCPARAMS1.CSZ`).
2. **BIOS/Legacy Handoff (`xhci_handoff_bios`):** Walks the xHCI Extended Capabilities list (`HCCPARAMS1.xECP`), sets the OS Owned Semaphore (bit 24) on Capability ID `1` (`USBLEGSUP`), waits for BIOS Owned Semaphore (bit 16) to clear, and zeroes `USBLEGCTLSTS` to suppress legacy SMIs.
3. **Controller Halt & Reset:** Clears `USBCMD.RS`, waits for `USBSTS.HCH == 1`, asserts `USBCMD.HCRST`, and waits for `HCRST == 0` and `USBSTS.CNR == 0`.
4. **Data Structure Allocation (`kalloc_dma`):**
   * **DCBAA & Scratchpad Buffers:** Allocates the Device Context Base Address Array (`dcbaa`). Extracts `Max Scratchpad Buffers` from `HCSPARAMS2` (`bits [25:21]` low + `bits [31:27]` high), allocates `max_sp` 4 KB DMA scratchpad pages, stores their physical addresses in `sp_arr[]`, and writes `V2P(sp_arr)` into `dcbaa[0]` (mandatory for VIA VL805).
   * **Command Ring:** Allocates a 64-TRB ring (`cmd_ring`, `cmd_ccs = 1`) and writes `V2P(cmd_ring) | 1` to `CRCR`.
   * **Event Ring & ERST:** Allocates a 64-TRB `evt_ring` (`evt_ccs = 1`) and 1-entry `erst`, programming Interrupter 0 (`rt_base + 0x20`) registers `ERSTSZ = 1`, `ERDP = V2P(evt_ring)`, `ERSTBA = V2P(erst)`, and `IMAN = 0x3` (enable + clear pending).
5. **Run & Root Hub Port Scan:** Sets `USBCMD = USBCMD_RS | USBCMD_INTE`, powers each Root Hub port (`PORTSC_PP`), issues USB 2.0 Port Reset (`PORTSC_PR`) when `PORTSC_CCS` is set, waits for `PORTSC_PRC`, and calls `xhci_setup_hid_device(port, speed)` once `PORTSC_PED` transitions to `1`.

### 4.2 USB HID Device Enumeration (`xhci_setup_hid_device`)

For each connected and enabled port, the driver executes the full xHCI slot & USB control transfer state machine:

| Step | Operation | Details |
| :--- | :--- | :--- |
| **1** | `Enable Slot` (`TRB_TYPE_ENABLE_SLOT`) | Rings Doorbell 0 (`target = 0`) and waits for `TRB_TYPE_CMD_COMP_EVT` returning `slot_id` (`1..16`). |
| **2** | Context & EP0 Allocation | Allocates DMA pages for Output Device Context (`dcbaa[slot_id]`), Input Context, and 64-TRB `ep0_ring`. Initializes Input Control Context (`A0 | A1`), Slot Context (`Context Entries = 1`, `Speed`, `Root Hub Port`), and EP0 Context (`EP Type = 4` Control, `MPS = 8/64/512`, `CErr = 3`). |
| **3** | `Address Device` (`TRB_TYPE_ADDRESS_DEV`) | Issues `SET_ADDRESS` via xHCI hardware command; device transitions to Addressed state. |
| **4** | `GET_DESCRIPTOR(Config)` | Transfers first 64 bytes (`bmReqType=0x80, bReq=6, wVal=0x0200`) to read `wTotalLength`, then fetches the full descriptor up to 256 bytes. |
| **5** | Interface & Endpoint Parsing | Scans Interface (`bDescriptorType=4`) and Endpoint (`bDescriptorType=5`) descriptors for `bInterfaceClass == 0x03` (HID), `bInterfaceSubClass == 0x01` (Boot), `bInterfaceProtocol == 1` (Keyboard) or `2` (Mouse), and an Interrupt IN endpoint (`ep_addr & 0x80`, `bmAttributes & 3 == 3`). Computes xHCI Device Context Index `DCI = ep_num * 2 + 1`. |
| **6** | `SET_CONFIGURATION`, `SET_PROTOCOL`, `SET_IDLE` | Sends `SET_CONFIGURATION(config_val)` (`0x00, 9`), `SET_PROTOCOL(0)` (`0x21, 11` for Boot Protocol), and `SET_IDLE(0)` (`0x21, 10`) so HID mice report immediately on movement. |
| **7** | `Configure Endpoint` (`TRB_TYPE_CONFIG_EP`) | Populates Input Context for `DCI` with `EP Type = 7` (Interrupt IN), `intr_mps`, polling `interval`, and `intr_ring` dequeue pointer, then issues `TRB_TYPE_CONFIG_EP`. |
| **8** | Arm Interrupt IN Ring | Enqueues a `TRB_TYPE_NORMAL` (`TRB_ISP | TRB_IOC`) for `intr_mps` bytes (`4` for mouse, `8` for keyboard) into `dev->intr_ring` and rings Doorbell `slot_id` with `target = dev->intr_ep_num`. |

### 4.3 Concurrent Event Ring Polling (`xhci_poll`)

`xhci_poll()` drains completed transfers from the Event Ring without blocking:

* **Synchronization:** Acquires `xhci.lock` (`acquire()` calls `push_off()`, masking local CPU IRQs) so concurrent calls from the PCIe INTA/MSI IRQ handler (`handle_irq_c` for INTID 175/180) and EL0 `read()` syscalls (`file_read`) never race on `xhci.evt_deq` or `dev->intr_ring`.
* **Ring Wrap & ERDP Update:** Checks `(ev->control & TRB_CYCLE) == xhci.evt_ccs`, increments `evt_deq` (wrapping at `XHCI_RING_TRBS = 64` and toggling `evt_ccs`), and writes `V2P(&evt_ring[evt_deq]) | (1ULL << 3)` to `ERDP` (`ir0 + 0x18`) to clear the Event Handler Busy (`EHB`) flag.
* **Report Dispatch & Re-arming:** On `TRB_TYPE_TRANSFER_EVT`, invokes `usbhid_handle_report(dev, dev->intr_buf, xfer_len)`, immediately enqueues the next `TRB_TYPE_NORMAL` TRB onto `dev->intr_ring`, and rings `dev->slot_id` doorbell `dev->intr_ep_num`.

---

## 5. USB HID Boot Protocol Decoder & VFS Device Nodes

### 5.1 HID Report Decoding (`src/kernel/usbhid.c`)

* **Boot Keyboard (`protocol == 1`, 8-byte report `[mod, rsvd, key0..key5]`):**
  * Evaluates Left/Right Shift (`mod & 0x22`) and Left/Right Ctrl (`mod & 0x11`).
  * Compares `data[2..7]` against `kbd_rx.prev_keys[0..5]` so characters are pushed into the 128-byte `kbd_rx` ring buffer only on new key-down edges (preventing key-repeat flooding while held).
  * Maps HID Usage IDs `0x04..0x38` to ASCII (`hid_unshifted` / `hid_shifted`), converting `Ctrl + a..z` to control codes `0x01..0x1A` (e.g., `Ctrl+C` $\rightarrow$ `0x03`).
* **Boot Mouse (`protocol == 2`, $\ge 3$-byte report `[buttons, dx, dy, ...]`):**
  * Extracts button bitmask (`bit 0` = Left, `bit 1` = Right, `bit 2` = Middle) and signed 8-bit deltas `(i8)data[1]`, `(i8)data[2]` into a packed 4-byte `MouseEvent` inside the 64-entry `mouse_rx` ring buffer.

### 5.2 Device Files & Non-Blocking I/O (`file.h`, `file.c`, `syscall.c`)

| Device Path | File Type | Open Flags | `read()` Behavior |
| :--- | :--- | :--- | :--- |
| `/dev/mouse0` | `FD_MOUSE0` | `O_RDONLY` | Calls `xhci_poll()` and copies `sizeof(MouseEvent)` (4 bytes) to user space if available; returns `0` immediately when empty (inherently non-blocking). |
| `/dev/console` | `FD_CONSOLE` | `O_RDONLY \| O_NONBLOCK` (`0x800`) | Polls `xhci_poll()`, checks `console_try_getc()` (USB keyboard) and PL011 UART0 (`0xFE201018` RXFE bit 4). Returns `1` byte if ready; returns `0` immediately if `f->nonblock == true`, otherwise calls `yield()`. |
| `/dev/fb0` | `FD_FB0` | `O_RDONLY` | Used with `fb_info(&info)` (`SYS_fb_info = 401`) and `mmap(0, info.size, PROT_READ \| PROT_WRITE, MAP_SHARED, fd, 0)` (`SYS_mmap = 222`) to map the physical framebuffer at user VA `0x40000000` with cacheable `PTE_USER_RW`. After composing, call `fb_flush(x, y, w, h)` (`SYS_fb_flush = 405`) to clean the dirty rectangle. |

---

## 6. EL0 Interactive GUI Application (`testmouse.c` / `fbdemo.c`)

The user-space GUI test program (`testmouse.elf`) combines `/dev/fb0`, `/dev/mouse0`, and `/dev/console` (`O_NONBLOCK`) in a responsive single-threaded event loop:

1. **Framebuffer Mapping:** Opens `/dev/fb0`, queries resolution/pitch/size via `fb_info(&info)`, and maps the 32-bit ARGB framebuffer via `mmap()`. Clears the canvas to `0xFF0F172A` and draws a `10x10` red cursor (`0xFFFF0000`) at `(width/2, height/2)`.
2. **Non-Blocking Event Loop (`while (1)`):**
   * **Keyboard Drain (`while (read(kfd, &c, 1) == 1)`):** Exits cleanly on `'q'` or `Ctrl+C` (`0x03`), clears the canvas and redraws the cursor on `'c'`, and logs printable/hex keystrokes to stdout.
   * **Mouse Drain (`while (read(mfd, &ev, sizeof(ev)) == sizeof(ev))`):** Erases the previous cursor (`bg_color`) unless Left-Click (`ev.buttons & 0x01`) is held to paint onto the screen, clamps `(mx, my)` to `[0, width-1] x [0, height-1]`, switches brush color to sky-blue (`0xFF38BDF8`) when Right-Click (`ev.buttons & 0x02`) is held, and draws the updated `10x10` cursor.

---

## 7. Engineering Debugging Post-Mortem

Three critical hardware and concurrency issues were diagnosed and resolved during bring-up:

### Bug 1: PCIe MMIO Window Mismatch (`CAPLENGTH=0xff HCIVERSION=0xffff`)
* **Symptom:** The PCIe link trained (`VID=0x1b36:DID=0x000d`), but reading xHCI MMIO registers returned all-ones (`0xFFFFFFFF`).
* **Root Cause:** QEMU's `bcm2838` PCIe host bridge routes outbound memory transactions in the `0xC0000000 .. 0xFFFFFFFF` aperture starting at `0xC0000000`, whereas `0xF8000000` was not forwarded to `BAR0`. Additionally, `qemu-xhci` uses a 64-bit `BAR0`, and VideoCore mailbox reset (`0x00030058`) applies only to real VIA VL805 silicon (`VID=0x1106`).
* **Resolution:** Set `VL805_BAR0_PCI_ADDR = 0xC0000000U`, updated Root Port memory window (`0x20`) to `0xC000C000U`, programmed both `BAR0` (`0x10`) and `BAR1` (`0x14`), and gated mailbox reset on `vid == 0x1106U`.

### Bug 2: Unresponsive HID Mouse & Dropped Interrupt Reports
* **Symptom:** After enumeration, moving the mouse produced no events in `/dev/mouse0`.
* **Root Cause:** HID boot mice require `SET_IDLE(0)` (`bRequest = 10`) after `SET_PROTOCOL(0)` to emit movement reports reliably, and polling `xhci_poll()` solely inside `file_read()` risked missing events during framebuffer rendering.
* **Resolution:** Added `SET_IDLE(0)` in `xhci_setup_hid_device()`, aligned Interrupt IN TRB lengths to `dev->intr_mps`, protected `xhci_poll()` with `xhci.lock`, and invoked `xhci_poll()` from the PCIe INTA/MSI IRQ path in `handle_irq_c()` (INTID 175 for INTA, 180 for MSI) before `GICC_EOIR`.

### Bug 3: AArch64 `RESTORE_REGS` IRQ Preemption Race (`BAD SP` / `Data Abort`)
* **Symptom:** Under concurrent mouse/keyboard syscalls and SMP timer interrupts, processes panicked with `ESR_EL1 = 0x96000007` (Level 3 Translation Fault) or `ESR_EL1 = 0x2000000` at `ELR_EL1 = 0xffff000000082154`–`0x82158` inside `RESTORE_REGS` (`vectors.S`), or `BAD SP on pid=4: context.sp=0xffff00003b0286f0` in `scheduler()`.
* **Root Cause:** `handle_sync_c()` and `forkret()` unmasked IRQs (`arch_enable_irq()`) for preemptible syscalls and new child threads, then returned to `RESTORE_REGS` with `DAIF.I = 0`. When a timer IRQ fired mid-way through `RESTORE_REGS`—after `ELR_EL1` and `SPSR_EL1` had already been loaded with EL0 return state, or while registers were half-restored—the nested `irq_el1h` handler saved and context-switched a corrupted kernel stack frame.
* **Resolution:** Added `msr daifset, #0x2` as the very first instruction of the `RESTORE_REGS` macro in `src/kernel/vectors.S`. Keeping `DAIF.I` masked throughout `RESTORE_REGS` guarantees atomic restoration of `SP_EL0`, `ELR_EL1`, `SPSR_EL1`, and `x0..x30`, with `eret` atomically re-enabling EL0 interrupts from `SPSR_EL1`.
---

## 8. Current Real-Hardware Hardening (Beyond the Original Bring-Up)

The tree now follows the same hardware sequences Circle uses on a physical Raspberry Pi 4B:

* **PCIe inbound/outbound windows:** The outbound window maps CPU `0x6_0000_0000` → PCIe `0xC0000000` for VL805 BAR0. The inbound window is `RC_BAR2_CONFIG_LO = 0x11` (4 GB at PCIe address 0), which is the DMA aperture used by the VL805 for DCBAA, rings, and transfer buffers. The incorrect BAR1 UBUS remap write was removed.
* **VL805 firmware reset order:** The VideoCore mailbox reset (`PROPTAG_NOTIFY_XHCI_RESET`) is issued **before** assigning BAR0 and enabling bus mastering, because the reset can clear endpoint configuration. QEMU devices (`VID=0x1b36`) skip this step.
* **Root Complex setup:** The RC must report `PCIE_PORT` (bit 7 of `PCIE_MISC_PCIE_STATUS`). The driver also sets the PCIe-to-PCIe bridge class code `0x060400`, inbound BAR2 little-endian mode, and Gen2 link training.
* **Interrupts:** The xHCI path now uses legacy **INTA** (GIC SPI 143 / INTID 175), matching Circle. Endpoint MSI is explicitly disabled and `PCI_INTERRUPT_PIN` is forced to 1. This avoids placing the BCM2711 MSI target inside the 4 GB inbound window.
* **GIC trigger mode:** `gic_init_distributor()` now writes `GICD_ICFGR` for every implemented interrupt and selects **level-sensitive** mode for all of them, as Circle does. If PCIe INTA is left edge-triggered, the first mouse click/report can consume the only edge and later reports are never delivered.
* **Interrupt acknowledgement:** `xhci_ack_interrupts()` reads `USBSTS` and writes back **all set bits** (`status | EINT`), not just `EINT`. `PCD`, `HSE`, `HCE`, and the other RW1C sources also keep the level-triggered INTA asserted if left set.
* **Event-ring race:** `xhci_poll()` processes events, acknowledges, then re-checks the event ring before returning. A mouse click generates press and release reports back-to-back; if the release event lands after the drain but before the ACK, clearing `EINT` without processing it strands the TRB and leaves the interrupt endpoint unarmed.
* **Port reset timing:** After `PORTSC.PR` clears, the driver waits for USB3 link state U0 (when applicable) and delays **100 ms** before Enable Slot / Address Device, so real devices have time to settle.
* **xHCI endpoints:** Interrupt endpoint `bInterval` uses the xHCI encoding (HS/SS: `bInterval - 1`; FS/LS: 125 µs units), and `Max ESIT Payload` is populated. Scratchpad array allocation scales with `HCSPARAMS2` instead of assuming one 4 KB page.
* **Control-transfer validation:** `GET_DESCRIPTOR(Config)`, `SET_CONFIGURATION`, `SET_PROTOCOL`, and `SET_IDLE` failures are logged instead of silently ignored.
* **eMMC:** Runtime EMMC2/EMMC base selection, SD Bus Power + 3.3 V enable, Host Control 2 clear, firmware mailbox clock query with correct divider calculation, ADMA2 with PIO fallback, multi-sector FAT32 cluster reads with a per-file cluster cursor, and a FAT32 filesystem lock shared by all readers/writers.
* **Display:** The framebuffer is re-mapped cacheable and published with `SYS_fb_flush`; the compositor uses damage rectangles, cursor-only repaint, and `yield()` when idle. See `docs/lab_6_partA_userspace_framebuffer.md`.
