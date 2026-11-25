Building an xv6-style ARM64 operating system for the Raspberry Pi 4B (BCM2711) with SMP multicore, PCIe/xHCI USB, a mini-SDL graphics layer, and a GUI compositor requires mapping the cumulative curriculum of `fxlin/uva-os-main` (`quests-lab1` through `quests-lab5`) onto BCM2711-specific hardware rules.

### Architectural Bridge: BCM2711 vs. Legacy RPi3 (`uva-os-main` / `rpi-os`)

Most teaching kernels (`uva-os-main`, `rpi-os` with `RASPI := 3`) target the BCM2837. Moving to the Raspberry Pi 4B (BCM2711) requires three critical hardware adaptations from the BCM2711 datasheet:

| Subsystem | BCM2837 (`uva-os` default) | BCM2711 (Raspberry Pi 4B) | Implementation Impact |
| --- | --- | --- | --- |
| **Peripheral Base** | `0x3F00_0000` | `0xFE00_0000` (Low Peripheral mode) or `0x4_7E00_0000` (35-bit) | Update MMIO base constants and page table device mappings (`MT_DEVICE_nGnRnE`). |
| **Interrupt Controller** | Legacy BCM2835 IRQ Controller | **ARM GIC-400** (`0xFF84_0000` in Low Peripheral mode) | Must initialize GICD (Distributor) and GICC (CPU Interface) per core; VC peripheral IRQs map to SPI IDs `96–159`. |
| **USB Host** | DesignWare OTG (DWC2) | **VIA VL805 xHCI** over PCIe Root Complex (`0x6_0000_0000`) | Requires PCIe outbound window mapping (`PCIE_MISC_CPU_2_PCIE_MEM_WIN0`) and xHCI rings/TRBs instead of DWC2. |

---

### Cumulative Build Roadmap (Lab 1 to Lab 6+)

#### Phase 1: Bare-Metal Boot, UART, GIC-400 & Framebuffer (`quest-lab1` + `quest-lab2`)

1. **EL2 → EL1 Boot & Core Parking (`boot.S`)**:
* Raspberry Pi 4B firmware (`armstub8.bin`) starts all 4 Cortex-A72 cores in EL2 (or EL1 depending on `config.txt`). Read `MPIDR_EL1` (`mrs x0, mpidr_el1; and x0, x0, #0xFF`): park cores `1–3` in a `wfe` spin-loop waiting on a mailbox/spin-table address while Core 0 initializes `.bss` and drops from EL2 to EL1 (`HCR_EL2.RW = 1`, `SPSR_EL2 = 0x3c5`, `eret`).


2. **Console & Memory Barriers**:
* Configure GPIO 14/15 (`GPFSEL1`, `GPIO_PUP_PDN_CNTRL_REG0`) for PL011 UART0 (`0xFE20_1000`) or Mini UART (`0xFE21_5040`).
* Enforce BCM2711 AXI ordering rules: execute a `dsb sy` write barrier before the first write to a new peripheral and a `dsb sy` read barrier after the last read when switching peripherals.


3. **GIC-400 & Preemptive Timer (`quest-lab2`)**:
* Initialize GIC-400 Distributor (`0xFF84_1000`) and CPU Interface (`0xFF84_2000`). Enable ARM Generic Physical Timer (`CNTP_TVAL_EL0` / `CNTP_CTL_EL0`, PPI ID `30`) on Core 0 to drive `schedule()` context switches (`cpu_switch_to` in `swtch.S`).


4. **Mailbox Framebuffer**:
* Use the VideoCore Property Mailbox (`0xFE00_B880`, Channel 8) with a 16-byte aligned buffer (flushed via `dc civac`) to allocate a 32-bit ARGB linear framebuffer for early logo and pixel animation tests.



#### Phase 2: Virtual Memory, User Processes & Filesystem (`quest-lab3` + `quest-lab4`)

1. **4-Level AArch64 MMU (`TTBR0_EL1` / `TTBR1_EL1`)**:
* Implement `mappages()` and `walk()` (adapted from `Hongqin-Li/rpi-os` `vm.c` and `uva-os-world5`). Map RAM (`0x0000_0000`–`0x3B40_0000`) as Normal Cacheable (`MT_NORMAL`) and MMIO (`0xFC00_0000`–`0xFFFF_FFFF`, plus `0x6_0000_0000` for PCIe) as Device-nGnRnE.
* Crucial rule for DMA/xHCI/Mailbox: allocate coherent DMA pages mapped as **Non-Cacheable (`MT_NORMAL_NC`)** or explicitly clean/invalidate data cache lines (`dc civac`) around every ring buffer/TRB update.


2. **Syscalls, ELF Loader & `musl` / User Libc**:
* Wire `svc #0` synchronous exceptions in `vectors.S` to save `trapframe` registers (`x0–x30`, `sp_el0`, `elr_el1`, `spsr_el1`) and dispatch syscalls (`fork`, `exec`, `exit`, `wait`, `sbrk`, `open`, `read`, `write`, `mmap`).


3. **EMMC2 Storage & FAT32 / xv6-fs**:
* Port the SDHCI/EMMC2 block driver (`0xFE34_0000` on Pi 4B) from `Hongqin-Li/rpi-os` (which adapts Circle's EMMC driver) and mount either xv6's inode filesystem or FAT32 (`uva-os-world5`) so user binaries (`/bin/init`, `/bin/sh`, GUI apps) load from the SD card.



#### Phase 3: SMP Multicore Bring-Up (`quest-lab5` Core Extension)

1. **Secondary Core Wakeup**:
* Write each secondary core's virtual entry point (`secondary_start`) into the firmware spin-table addresses (`0xE0`, `0xE8`, `0xF0` physical) and issue `sev` (or use PSCI/ARM_LOCAL Mailboxes at `0xFF80_0080`).


2. **Per-CPU State & GIC Distributor**:
* Each secondary core enables its own `TTBR1_EL1`, installs `VBAR_EL1`, initializes its banked GIC-400 CPU interface (`GICC_CTLR`, `GICC_PMR`) and PPI timer (ID `30`), and sets `TPIDR_EL1` to its `struct cpu*` (`mycpu()`).
* Guard all runqueues, page allocators, and filesystem buffers with AArch64 `ldaxr`/`stlxr` spinlocks (`acquire`/`release`) with interrupt masking (`push_off`/`pop_off`).



#### Phase 4: PCIe Root Complex & xHCI USB HID Stack

1. **BCM2711 PCIe & VL805 Init**:
* Reset and initialize the BCM2711 PCIe RC (`0xFD50_0000`), configure inbound DMA translation (`PCIE_MISC_RC_BAR2_CONFIG` mapping SDRAM so the VL805 controller can read/write host memory), configure outbound CPU window `0` (`0x6_0000_0000`), and trigger VideoCore mailbox tag `0x00030058` (`NOTIFY_XHCI_RESET`) to load VL805 firmware.


2. **xHCI Controller & HID Input**:
* Map `0x6_0000_0000` as Device-nGnRnE, allocate DCBAA, Command Ring, Event Ring, and Scratchpad Buffers in `MT_NORMAL_NC` memory, and bring the xHCI controller to `Run/Stop = 1`.
* Enumerate ports (`PORTSC`), issue `Enable Slot` and `Address Device` commands, and configure Interrupt IN endpoints (`EP1 IN`) for USB HID keyboards and mice.
* Expose input events to user space via `/dev/input/event0` (or a ring buffer read by a `read_input` syscall).



#### Phase 5: Mini-SDL & Linux-Style GUI Compositor (`quest-lab5` Desktop)

1. **Kernel Framebuffer Device (`/dev/fb0`) & Shared Memory**:
* Expose screen resolution, pitch, and physical framebuffer address via an `ioctl` or `fb_info` syscall, and allow user processes to `mmap` shared surface buffers (`shm_open` / `mmap` shared pages) to avoid per-frame kernel copies.


2. **Mini-SDL User Library (`libminisdl`)**:
* Implement a lightweight C library on top of your syscalls (`SDL_Init`, `SDL_CreateWindow`, `SDL_CreateRenderer`, `SDL_PollEvent`, `SDL_BlitSurface`, `SDL_RenderPresent`).
* Instead of writing directly to `/dev/fb0`, `SDL_RenderPresent()` writes into a per-window shared memory buffer and sends a `DAMAGE` / `COMMIT` IPC message to the compositor.


3. **Wayland/X11-Style Window Compositor (`compositor` daemon)**:
* Run a dedicated user-space compositor process (pinned to Core 1 or 2) that owns `/dev/fb0` and reads `/dev/input/event0`.
* Maintain a z-ordered list of client windows (`x, y, w, h, shm_ptr, dirty_rect`), alpha-blend surfaces into a backbuffer using NEON SIMD (`uint8x16_t`) or DMA4 (`0xFE00_7B00`), draw window decorations and hardware/software cursor, and blit to the VideoCore framebuffer.




Architectural Bridge: BCM2711 vs. Legacy RPi3 (uva-os-main / rpi-os)Most teaching kernels (uva-os-main, rpi-os with RASPI := 3) target the BCM2837. Moving to the Raspberry Pi 4B (BCM2711) requires three critical hardware adaptations from the BCM2711 datasheet:SubsystemBCM2837 (uva-os default)BCM2711 (Raspberry Pi 4B)Implementation ImpactPeripheral Base0x3F00_00000xFE00_0000 (Low Peripheral mode) or 0x4_7E00_0000 (35-bit)Update MMIO base constants and page table device mappings (MT_DEVICE_nGnRnE).Interrupt ControllerLegacy BCM2835 IRQ ControllerARM GIC-400 (0xFF84_0000 in Low Peripheral mode)Must initialize GICD (Distributor) and GICC (CPU Interface) per core; VC peripheral IRQs map to SPI IDs 96–159.USB HostDesignWare OTG (DWC2)VIA VL805 xHCI over PCIe Root Complex (0x6_0000_0000)Requires PCIe outbound window mapping (PCIE_MISC_CPU_2_PCIE_MEM_WIN0) and xHCI rings/TRBs instead of DWC2.Cumulative Build Roadmap (Lab 1 to Lab 6+)Phase 1: Bare-Metal Boot, UART, GIC-400 & Framebuffer (quest-lab1 + quest-lab2)EL2 → EL1 Boot & Core Parking (boot.S):Raspberry Pi 4B firmware (armstub8.bin) starts all 4 Cortex-A72 cores in EL2 (or EL1 depending on config.txt). Read MPIDR_EL1 (mrs x0, mpidr_el1; and x0, x0, #0xFF): park cores 1–3 in a wfe spin-loop waiting on a mailbox/spin-table address while Core 0 initializes .bss and drops from EL2 to EL1 (HCR_EL2.RW = 1, SPSR_EL2 = 0x3c5, eret).Console & Memory Barriers:Configure GPIO 14/15 (GPFSEL1, GPIO_PUP_PDN_CNTRL_REG0) for PL011 UART0 (0xFE20_1000) or Mini UART (0xFE21_5040).Enforce BCM2711 AXI ordering rules: execute a dsb sy write barrier before the first write to a new peripheral and a dsb sy read barrier after the last read when switching peripherals.GIC-400 & Preemptive Timer (quest-lab2):Initialize GIC-400 Distributor (0xFF84_1000) and CPU Interface (0xFF84_2000). Enable ARM Generic Physical Timer (CNTP_TVAL_EL0 / CNTP_CTL_EL0, PPI ID 30) on Core 0 to drive schedule() context switches (cpu_switch_to in swtch.S).Mailbox Framebuffer:Use the VideoCore Property Mailbox (0xFE00_B880, Channel 8) with a 16-byte aligned buffer (flushed via dc civac) to allocate a 32-bit ARGB linear framebuffer for early logo and pixel animation tests.Phase 2: Virtual Memory, User Processes & Filesystem (quest-lab3 + quest-lab4)4-Level AArch64 MMU (TTBR0_EL1 / TTBR1_EL1):Implement mappages() and walk() (adapted from Hongqin-Li/rpi-os vm.c and uva-os-world5). Map RAM (0x0000_0000–0x3B40_0000) as Normal Cacheable (MT_NORMAL) and MMIO (0xFC00_0000–0xFFFF_FFFF, plus 0x6_0000_0000 for PCIe) as Device-nGnRnE.Crucial rule for DMA/xHCI/Mailbox: allocate coherent DMA pages mapped as Non-Cacheable (MT_NORMAL_NC) or explicitly clean/invalidate data cache lines (dc civac) around every ring buffer/TRB update.Syscalls, ELF Loader & musl / User Libc:Wire svc #0 synchronous exceptions in vectors.S to save trapframe registers (x0–x30, sp_el0, elr_el1, spsr_el1) and dispatch syscalls (fork, exec, exit, wait, sbrk, open, read, write, mmap).EMMC2 Storage & FAT32 / xv6-fs:Port the SDHCI/EMMC2 block driver (0xFE34_0000 on Pi 4B) from Hongqin-Li/rpi-os (which adapts Circle's EMMC driver) and mount either xv6's inode filesystem or FAT32 (uva-os-world5) so user binaries (/bin/init, /bin/sh, GUI apps) load from the SD card.Phase 3: SMP Multicore Bring-Up (quest-lab5 Core Extension)Secondary Core Wakeup:Write each secondary core's virtual entry point (secondary_start) into the firmware spin-table addresses (0xE0, 0xE8, 0xF0 physical) and issue sev (or use PSCI/ARM_LOCAL Mailboxes at 0xFF80_0080).Per-CPU State & GIC Distributor:Each secondary core enables its own TTBR1_EL1, installs VBAR_EL1, initializes its banked GIC-400 CPU interface (GICC_CTLR, GICC_PMR) and PPI timer (ID 30), and sets TPIDR_EL1 to its struct cpu* (mycpu()).Guard all runqueues, page allocators, and filesystem buffers with AArch64 ldaxr/stlxr spinlocks (acquire/release) with interrupt masking (push_off/pop_off).Phase 4: PCIe Root Complex & xHCI USB HID StackBCM2711 PCIe & VL805 Init:Reset and initialize the BCM2711 PCIe RC (0xFD50_0000), configure inbound DMA translation (PCIE_MISC_RC_BAR2_CONFIG mapping SDRAM so the VL805 controller can read/write host memory), configure outbound CPU window 0 (0x6_0000_0000), and trigger VideoCore mailbox tag 0x00030058 (NOTIFY_XHCI_RESET) to load VL805 firmware.xHCI Controller & HID Input:Map 0x6_0000_0000 as Device-nGnRnE, allocate DCBAA, Command Ring, Event Ring, and Scratchpad Buffers in MT_NORMAL_NC memory, and bring the xHCI controller to Run/Stop = 1.Enumerate ports (PORTSC), issue Enable Slot and Address Device commands, and configure Interrupt IN endpoints (EP1 IN) for USB HID keyboards and mice.Expose input events to user space via /dev/input/event0 (or a ring buffer read by a read_input syscall).Phase 5: Mini-SDL & Linux-Style GUI Compositor (quest-lab5 Desktop)Kernel Framebuffer Device (/dev/fb0) & Shared Memory:Expose screen resolution, pitch, and physical framebuffer address via an ioctl or fb_info syscall, and allow user processes to mmap shared surface buffers (shm_open / mmap shared pages) to avoid per-frame kernel copies.Mini-SDL User Library (libminisdl):Implement a lightweight C library on top of your syscalls (SDL_Init, SDL_CreateWindow, SDL_CreateRenderer, SDL_PollEvent, SDL_BlitSurface, SDL_RenderPresent).Instead of writing directly to /dev/fb0, SDL_RenderPresent() writes into a per-window shared memory buffer and sends a DAMAGE / COMMIT IPC message to the compositor.Wayland/X11-Style Window Compositor (compositor daemon):Run a dedicated user-space compositor process (pinned to Core 1 or 2) that owns /dev/fb0 and reads /dev/input/event0.Maintain a z-ordered list of client windows (x, y, w, h, shm_ptr, dirty_rect), alpha-blend surfaces into a backbuffer using NEON SIMD (uint8x16_t) or DMA4 (0xFE00_7B00), draw window decorations and hardware/software cursor, and blit to the VideoCore framebuffer.