# Lab 3: 4-Level AArch64 MMU, Coherent DMA, and 4-Core SMP Bring-Up

This tutorial documents the virtual memory architecture, page table structure, cache coherency rules, and 4-core Symmetric Multiprocessing (SMP) initialization implemented in **Lab 3** for `xv6-rpi4` on the **Raspberry Pi 4B (BCM2711, Cortex-A72)**.

By completing Lab 3, the kernel:
1. Configures **4-level AArch64 Stage-1 translation tables** (`4 KB` granule, `48-bit` virtual addresses) across `TTBR0_EL1` and `TTBR1_EL1`.
2. Enables the MMU (`SCTLR_EL1.M`), L1/L2 Data Caches (`SCTLR_EL1.C`), and Instruction Caches (`SCTLR_EL1.I`), activating hardware cache-coherent `ldaxr`/`stlxr` atomic exclusives across cores.
3. Provides **physically contiguous, non-cacheable DMA allocations** (`kalloc_dma`) for VideoCore and upcoming PCIe/xHCI USB rings.
4. Wakes up **Cortex-A72 Cores `1`, `2`, and `3`** via the Raspberry Pi firmware spin-table (`0xE0`–`0xF0`) so all 4 cores run preemptively in parallel.

---

## 1. Directory Additions & Updates in Lab 3

```text
src/kernel/
├── vm.h           # Virtual/physical address macros, MAIR/TCR/PTE flags, MMU API
├── vm.c           # 4-level page table walker (walk/mappages), TTBR0/TTBR1 setup
├── kalloc.h / .c  # Added kalloc_contiguous() and kalloc_dma() (MT_NORMAL_NC)
├── printf.h / .c  # Added printf_init() and SMP console spinlock with panic bypass
├── boot.S         # Routed secondary cores (cpuid 1..3) to secondary_main()
└── smp.c          # Firmware spin-table wakeup (0xE0..0xF0) and secondary core init
```

---

## 2. Dual Address-Space Architecture (`TTBR0_EL1` & `TTBR1_EL1`)

AArch64 splits virtual memory into two independent 48-bit ranges controlled by separate translation table base registers:

* **Lower Half (`0x0000_0000_0000_0000` – `0x0000_FFFF_FFFF_FFFF`, `TTBR0_EL1`)**:
  * **During Kernel Boot & Kernel Threads**: Holds `kernel_pt_low`, a `1:1` identity map (`VA == PA`) covering `0x0`–`0xFFFF_FFFF` so existing physical pointers (`0x80000`, `0xFE201000`, `0xFF840000`, framebuffer addresses) remain valid the instant `SCTLR_EL1.M` flips to `1`.
  * **During EL0 User Execution (Lab 4+)**: Swapped on every context switch (`arch_set_ttbr0`) to point to each user process's private page table (`p->pagetable`).
* **Upper Half (`0xFFFF_0000_0000_0000` – `0xFFFF_FFFF_FFFF_FFFF`, `TTBR1_EL1`)**:
  * Holds `kernel_pt_high`, a permanent direct map (`P2V(pa) = pa + 0xFFFF_0000_0000_0000`) accessible only in `EL1` (`PTE_AP_RW_EL1`).
  * Maps all SDRAM (`0x0`–`0x4000_0000`), BCM2711 peripherals (`0xFC00_0000`–`0xFFFF_FFFF`), and the **BCM2711 PCIe Root Complex Outbound Window 0 (`0x6_0000_0000`–`0x6_0010_0000`)** used by the VL805 xHCI USB controller in Lab 5.

### 4-Level Page Table Walk (`4 KB` Granule)

With `T0SZ = 16` and `T1SZ = 16`, each virtual address uses 48 bits resolved through four 512-entry (`4 KB`) tables:

$$\text{VA}[47:39] \xrightarrow{\text{L0}} \text{VA}[38:30] \xrightarrow{\text{L1}} \text{VA}[29:21] \xrightarrow{\text{L2}} \text{VA}[20:12] \xrightarrow{\text{L3}} \text{PA}[47:12] \mathbin{\Vert} \text{VA}[11:0]$$

* Levels `0`, `1`, and `2` store table descriptors (`PTE_TABLE | PTE_VALID`).
* Level `3` stores `4 KB` page descriptors (`PTE_PAGE | PTE_VALID | PTE_AF` plus memory attributes and access permissions).
* **`TCR_EL1.IPS = 0b010` (`40-bit` Physical Address = `1 TB`)**: Mandatory on BCM2711 so Level-3 PTEs can address the `35-bit` PCIe MMIO window at `0x6_0000_0000`.

---

## 3. Memory Attributes (`MAIR_EL1`) & Coherent DMA

On Cortex-A72, peripheral hardware (VideoCore GPU, EMMC2 SDHCI, VL805 xHCI) performs DMA directly against SDRAM without snooping CPU caches. `MAIR_EL1` defines three distinct memory types:

| `MAIR_EL1` Index | Encoding | Attribute Constant | Regions Mapped | Purpose |
| :--- | :--- | :--- | :--- | :--- |
| **Attr 0** | `0x00` | `MT_DEVICE_nGnRnE` | `0xFC00_0000`–`0xFFFF_FFFF`, `0x6_0000_0000` | MMIO registers (UART, GIC-400, PCIe/xHCI). Prevents read/write reordering and speculation. |
| **Attr 1** | `0x44` | `MT_NORMAL_NC` | `kalloc_dma()` pages; initially `0x3B00_0000`–`0x4000_0000` | Non-cacheable SDRAM for DMA ring buffers. `fb_init()` re-maps only the allocated framebuffer range to `MT_NORMAL` and publishes frames with `SYS_fb_flush` (`dc cvac`). |
| **Attr 2** | `0xFF` | `MT_NORMAL` | `0x0000_0000`–`0x3B00_0000` (`kalloc` pool & kernel code) | Write-Back Read/Write-Allocate Inner-Shareable cacheable RAM. Enables full CPU speed and hardware SMP coherency. |

### `kalloc_dma(npages)`
When a driver needs multi-page DMA ring buffers:
1. `kalloc_contiguous(npages)` finds `npages` physically adjacent `4 KB` frames in `kmem.freelist`.
2. `kvm_remap_nocache(pa, size)` cleans/invalidates any residual cache lines (`dc civac`), updates both `kernel_pt_low` and `kernel_pt_high` to `PTE_KERN_DMA` (`MT_NORMAL_NC`), and broadcasts a TLB invalidation (`tlbi vmalle1is`).

---

## 4. 4-Core SMP Bring-Up (`smp.c` & `boot.S`)

### Why SMP Follows MMU Activation
On physical Cortex-A72 silicon, hardware atomic exclusives (`ldaxr`/`stlxr`) across cores rely on the Snoop Control Unit (SCU) and Inner-Shareable cache coherency. Turning on the MMU and L1/L2 data caches on Core 0 first guarantees:
1. `ldaxr`/`stlxr` spinlocks in `spinlock.c` operate reliably across all 4 cores.
2. Core 0 has already constructed `kernel_pt_low` and `kernel_pt_high` so secondary cores can immediately enable their MMUs on boot.

### Wakeup Sequence
1. **Firmware Spin-Table (`0xE0`, `0xE8`, `0xF0`)**:
   At power-on, `start4.elf` parks Cores `1`, `2`, and `3` in a `wfe` loop polling 64-bit physical addresses `0xE0` (Core 1), `0xE8` (Core 2), and `0xF0` (Core 3).
2. **Core 0 Signals Secondary Cores (`smp_init`)**:
   * Writes `_start` (`0x80000`) into `0xE0`, `0xE8`, and `0xF0`.
   * Executes `dc civac` on each spin-table address so secondary cores (whose caches are still disabled) read the updated entry vector from SDRAM.
   * Executes `arch_sev()` (`sev`) to wake the parked cores.
3. **Secondary Core Initialization (`secondary_main`)**:
   * Each secondary core enters `_start` in `EL2`, computes its own `16 KB` stack (`__stack_top - cpuid * 0x4000`), drops to `EL1h`, installs `VBAR_EL1`, and branches to `secondary_main()`.
   * Calls `mmu_enable_secondary()` to load `MAIR_EL1`, `TCR_EL1`, `TTBR0_EL1`, and `TTBR1_EL1` and enable `SCTLR_EL1` (`M`, `C`, `I`).
   * Calls `gic_init_cpu()` (to enable its banked `GICC` interface) and `timer_init(100)` (to start its private `100 Hz` `PPI 30` timer).
   * Sets `cpu_online[cpuid] = 1` and enters `scheduler()`, pulling `RUNNABLE` threads from the shared `procs[]` array.

---

## 5. Verification & Next Steps

Running `make clean && make run` boots all 4 cores and schedules 4 worker threads concurrently:

```text
xv6-rpi4: booted at EL1 (cpu 0)
fb: 1024x768 (32-bit), pitch=4096, addr=0x3e402000, size=3145728
kalloc: initialized 241492 pages (943 MB) from 0xac000 to 0x3b000000
vm: kernel page tables built (TTBR0=0x3afff000, TTBR1=0x3affe000)
vm: MMU + L1/L2 caches online on cpu 0
smp: core 1 online
smp: core 2 online
smp: core 3 online
xv6-rpi4: all 4 cores entering scheduler!
[cpu 0 | pid 1 (worker_0)] iteration 0
[cpu 1 | pid 2 (worker_1)] iteration 0
[cpu 2 | pid 3 (worker_2)] iteration 0
[cpu 3 | pid 4 (worker_3)] iteration 0
```

### Lab 3 Completion Checklist
* [x] `vm.h` & `vm.c`: 4-level page tables (`TTBR0_EL1` identity + `TTBR1_EL1` high-half direct map), `MAIR_EL1`, `TCR_EL1` (`40-bit` IPS), and `SCTLR_EL1` MMU/cache activation.
* [x] `kalloc.c`: Physically contiguous page allocation (`kalloc_contiguous`) and non-cacheable DMA remapping (`kalloc_dma`).
* [x] `printf.c`: SMP-safe console locking (`cons_lock`) with lock-free `_panic()` bypass.
* [x] `smp.c` & `boot.S`: Spin-table wakeup (`0xE0`–`0xF0`), per-core MMU + GIC-400 + `PPI 30` timer bring-up, and 4-core parallel scheduling.

**Next Milestone — Lab 4:** Implement `EL0` user address spaces (`uvm_alloc`, `copyin`/`copyout`), trapframes (`sp_el0`, `elr_el1`, `spsr_el1`), the `svc #0` syscall dispatcher (`fork`, `exec`, `exit`, `wait`, `sbrk`, `write`), and the EMMC2 / FAT32 storage driver to load user ELF binaries from the SD card.