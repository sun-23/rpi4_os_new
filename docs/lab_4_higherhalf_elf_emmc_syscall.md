# Lab 4: Higher-Half Kernel (`TTBR1_EL1`), SDHCI/FAT32 Storage, ELF64 Loader, & EL0 Syscalls

Lab 4 transitions `xv6-rpi4` from a kernel-only SMP executive into a true multi-process operating system capable of isolating unprivileged **EL0** user address spaces (`TTBR0_EL1`) from the **EL1** kernel (`TTBR1_EL1`), reading files from an MBR/FAT32 SD card image via the BCM2711 SDHCI controller, loading 64-bit AArch64 ELF binaries, and servicing `svc #0` system calls.

---

## 1. Higher-Half Kernel Architecture (`TTBR1_EL1` vs. `TTBR0_EL1`)

### Why Move the Kernel to `0xFFFF_0000_0008_0000`?
When user processes execute in EL0, `TTBR0_EL1` maps user virtual addresses starting at `0x0000_0000_0040_0000` (code/data) up to `0x0000_0000_8000_0000` (user stack). If the kernel remained linked at physical `0x80000` (which also translates through `TTBR0_EL1`), switching `TTBR0_EL1` to a user page table during `kexec()` or `scheduler()` would unmap the kernel's own running instructions, kernel stacks, and exception vectors (`VBAR_EL1`), causing an immediate instruction fetch fault.

By linking the kernel in the **higher half (`KERNBASE = 0xFFFF_0000_0000_0000`)** and translating all kernel memory and MMIO through **`TTBR1_EL1`**, the hardware cleanly separates privilege domains:

| Register | Virtual Address Range | Active When | Contents & Permissions |
| :--- | :--- | :--- | :--- |
| **`TTBR1_EL1`** (`kernel_pt_high`) | `0xFFFF_0000_0000_0000` – `0xFFFF_0001_0000_0000` and `0xFFFF_0006_0000_0000` – `0xFFFF_0006_0010_0000` | Always active (EL1 & EL0 traps) | Kernel `.text`/`.rodata`/`.data`/`.bss` (`0xFFFF000000080000+`), 64 KB boot stacks, `kalloc` page pool (`P2V`), VideoCore framebuffer (re-mapped `MT_NORMAL` cacheable by `fb_init()`), BCM2711 MMIO peripherals (`0xFFFF0000FC000000+`), and PCIe outbound window (`0xFFFF000600000000`) |
| **`TTBR0_EL1`** (`p->pagetable`) | `0x0000_0000_0040_0000` – `0x0000_0000_8000_0000` | User processes (`EL0` & inside syscalls) | Per-process isolated user space: ELF `PT_LOAD` segments (`PTE_USER_RWX`), `sys_brk` heap (`PTE_USER_RW`), and 128 KB user stack below `0x8000_0000` (`PTE_USER_RW`) |
| **`TTBR0_EL1`** (`kernel_pt_low`) | *(Empty table)* | Kernel-only threads (`p->pagetable == NULL`) | Unmapped low half so stray `NULL` or low-address dereferences in EL1 immediately fault |

### Linker VMA vs. LMA (`src/linker.ld`)
Raspberry Pi 4B firmware (`start4.elf`) and QEMU `-kernel` load `kernel8.img` at physical address `0x80000`. `linker.ld` sets the Virtual Memory Address (**VMA**) to `KERNBASE + 0x80000` while keeping the Load Memory Address (**LMA**) at `0x80000` via `AT(...)`, and reserves 64 KB (`4 cores * 16 KB`) for per-core boot stacks immediately above `_end`:

```ld
ENTRY(_start)

KERNBASE = 0xFFFF000000000000;

SECTIONS
{
    . = KERNBASE + 0x80000;

    .text.boot : AT(0x80000) { KEEP(*(.text.boot)) }
    .text      : AT(ADDR(.text) - KERNBASE) { *(.text .text.*) }

    . = ALIGN(4096);
    .rodata    : AT(ADDR(.rodata) - KERNBASE) { *(.rodata .rodata.*) }

    . = ALIGN(4096);
    .data      : AT(ADDR(.data) - KERNBASE) { *(.data .data.*) }

    . = ALIGN(16);
    .bss (NOLOAD) : AT(ADDR(.bss) - KERNBASE) {
        __bss_start = .;
        *(.bss .bss.*)
        *(COMMON)
        . = ALIGN(16);
        __bss_end = .;
    }

    . = ALIGN(4096);
    _end = .;
    __stack_bottom = _end;
    __stack_top = _end + 0x10000;
}
```

### Early Boot MMU Bring-Up (`src/kernel/boot.S`)

Because `_start` begins executing at physical `0x80000` with `SCTLR_EL1.M == 0`, `boot.S` cannot branch directly to high-half C symbols (`kmain` or `secondary_main`) until translation is active:

1. **EL2 -> EL1h & FP/SIMD:** Drops from EL2 to EL1h (`SPSR_EL2 = 0x3c5`), enables physical timer access (`CNTHCTL_EL2`), and enables FP/SIMD for EL1 and EL0 (`CPACR_EL1.FPEN = 0b11`).
2. **Physical `.bss` Zeroing & 1 GB Block Boot Page Tables (Core 0):** Core 0 strips the upper 16 bits from `__bss_start`/`__bss_end` using `ubfx` to zero `.bss` physically, then builds a minimal 2-page Level-0/Level-1 boot table (`boot_l0` -> `boot_l1`) using PC-relative `adrp` addresses:
   * `boot_l1[0]` (`0x0000_0000` – `0x3FFF_FFFF`): `1 GB` Normal WB-WA Inner-Shareable block (`0x709`).
   * `boot_l1[3]` (`0xC000_0000` – `0xFFFF_FFFF`): `1 GB` Device-nGnRnE `PXN|UXN` block (`0x00600000C0000401`).
3. **Dual `TTBR0_EL1` + `TTBR1_EL1` Activation:** Both `TTBR0_EL1` and `TTBR1_EL1` are temporarily loaded with physical `PA(boot_l0)`. Once `SCTLR_EL1.M` flips to `1`, the current PC (`0x80xxx`) continues executing smoothly via `TTBR0_EL1` while `SP` (`__stack_top - cpuid * 0x4000`) and `VBAR_EL1` (`vectors`) are loaded with higher-half virtual addresses, and `br x2` jumps into `kmain` / `secondary_main` in `TTBR1_EL1`.
4. **Fine-Grained Page Table Handover (`vm.c`):** Inside `kmain()`, `kvm_init()` builds the 4 KB-granule `kernel_pt_high` (initially `MT_NORMAL_NC` for `0x3B00_0000..0x4000_0000` framebuffer memory and `P2V(0x6_0000_0000)` for PCIe/xHCI) and `kvm_init_hart()` switches `TTBR0_EL1` to the empty `kernel_pt_low` (`V2P((u64)kernel_pt_low)`). `fb_init()` then calls `kvm_remap_ram()` to re-map the allocated framebuffer range as cacheable `MT_NORMAL`, so `fb_flush_rect()` can clean dirty rectangles with `dc cvac`.

### `P2V` / `V2P` Rules Across Kernel Subsystems

* **Hardware Registers & DMA Descriptors (`V2P`):** `TTBR0_EL1`, `TTBR1_EL1`, Page Table Entries (`PTE`s), VideoCore Mailbox message buffers (`mbox.c`), and SMP spin-table jump targets (`smp.c` writing `V2P((u64)_start)` to `P2V(0xE0..0xF0)`) always receive **physical addresses**.
* **Kernel C Pointers & MMIO (`P2V`):** `PERIPH_BASE` (`uart.h`), `GIC_BASE` (`gic.h`), `MBOX_BASE` (`mbox.c`), the runtime `emmc_base` selected by `emmc_init()` (`emmc.c`), `fb_state.addr` (`fb.c`), `kalloc()` pages, and `walk()` / `walkaddr()` page-table reads/writes always dereference **higher-half `TTBR1_EL1` virtual addresses**.

---

## 2. SDHCI Block Driver & FAT32 Filesystem (`emmc.c`, `fat32.c`, `mkfs_fat32.py`)

### Dual-Bus SDHCI Driver (`src/kernel/emmc.c`)

Physical Raspberry Pi 4B silicon routes the microSD card slot to the **EMMC2** controller (`0xFE340000`), whereas QEMU `-M raspi4b` wires `-drive if=sd` to the legacy SDHCI controller (`0xFE300000`). `emmc_init()` probes `P2V(0xFE340000ULL)` first and automatically falls back to `P2V(0xFE300000ULL)`:

1. **Runtime Controller Selection:** `emmc_init()` explicitly sets the global `emmc_base` to `P2V(0xFE340000)` before the first probe, logs the selected controller, and falls back to `P2V(0xFE300000)` only if EMMC2 fails. Every `EMMC_*` register macro uses that runtime base, so later `emmc_read_blocks()` / `emmc_write_blocks()` calls target whichever controller initialized successfully.
2. **Power & Host Control:** After `C1_SRST_HC`, the driver clears Host Control 2 (`CONTROL2 = 0`) and enables SD Bus Power with 3.3 V selection (`CONTROL0 |= 0x0F << 8`). It also checks the card-detect status bit and logs a warning rather than silently continuing.
3. **Clock Selection:** The firmware clock manager is queried through the property mailbox (`mbox_get_clock_rate(12)` for EMMC2, `1` for EMMC). The driver computes the SDHCI 10-bit divider from that rate with Circle's power-of-two algorithm, defaults to 100 MHz if the mailbox answer is unavailable or implausible, and programs 400 kHz for identification and 25 MHz for data transfer. This avoids the old hard-coded 200 MHz assumption (the Pi 4 EMMC2 base clock is commonly 100 MHz). `emmc_clock_div()` returns the **raw** divider and `emmc_set_clock()` encodes it once into `CONTROL1[15:8]` / `CONTROL1[7:6]`; an earlier revision returned an already-encoded field, so the setter encoded it twice and 25 MHz became about 97.7 kHz (divider `2` -> `512`). The boot log now reports the actual rates, e.g. `emmc2: data clock 25000000 Hz (div=2)`.
4. **DMA & PIO Data Path:** `CAP_ADMA2` is checked at runtime. When supported, `emmc_read_blocks()` / `emmc_write_blocks()` build 32-bit ADMA2 descriptors in a `kalloc_dma()` page, clean/invalidate the data buffer, and wait for `INT_DATA_DONE`. The descriptor layout is `u16 attr; u16 len; u32 addr;` (offsets 0, 2, 4); the old address-first layout made the controller see an invalid `VALID` bit and fall back to PIO. Otherwise the driver uses word-wide PIO FIFO accesses (`u32` stores/loads for aligned buffers). Multi-block commands enable `AC12EN`.
5. **SD Card Identification Sequence:**
   * `CMD0` (`GO_IDLE`): Resets card to idle state.
   * `CMD8` (`SEND_IF_COND`, arg `0x1AA`): Verifies SD v2.0 voltage compatibility.
   * `ACMD41` (`CMD55` + `CMD41` with `HCS` bit `1 << 30`): Polls OCR until power-up completes (`bit 31`) and records `is_sdhc` (`bit 30`).
   * `CMD2` & `CMD3`: Fetches CID and publishes the card's Relative Card Address (`RCA`).
   * `CMD7` & `ACMD6`: Selects the card into Transfer State, switches to 4-bit bus width, and raises the clock to 25 MHz.
6. **Concurrency:** `emmc_lock` serializes block transfers. `fat_lock` in `fat32.c` serializes complete FAT32 operations, because the single global FAT-sector cache and allocation hint cannot tolerate a concurrent `fat32_write()` and `fat32_read()` from the screenshot saver and a shell/`kexec`.

### FAT32 Filesystem & Host Image Builder (`src/kernel/fat32.c` & `tools/mkfs_fat32.py`)

* **Host SD Image Generator (`tools/mkfs_fat32.py`):** A zero-dependency Python script creates a 64 MB MBR-partitioned raw image (`build/sd.img`) with Partition 1 (`type 0x0C`, FAT32 LBA) starting at LBA `2048` (`1 MiB`), formats a 4 KB-cluster (`8 sectors/cluster`) FAT32 volume, and packs compiled user `.elf` binaries (`INIT.ELF`) into the root directory (`Cluster 2`).
* **Kernel FAT32 Parser (`src/kernel/fat32.c`):**
  * `fat32_init()` reads LBA `0` to verify the `0x55AA` MBR signature, extracts Partition 1's starting LBA (`2048`), and parses the Volume Boot Record (`Fat32Bpb`) to compute `fat_lba` and `data_lba`.
  * `fat32_open()` converts paths like `"/INIT.ELF"` into space-padded 11-byte `8.3` uppercase names (`"INIT    ELF"`) and walks the root directory cluster chain via `next_cluster()`.
  * `fat32_read()` resolves the starting cluster from the per-file cursor (`FatFile.cur_cluster` / `cur_clus_idx`), walks only the remaining FAT chain, and copies arbitrary byte ranges into kernel buffers. Whole-sector runs inside a 4 KB cluster are fetched with one multi-block `emmc_read_blocks()` command; only a mid-sector start or a final partial sector uses a 512-byte bounce buffer.
* **Write Path (`file_write` in `file.c`, `fat32_write` in `fat32.c`):** User writes are staged into a kernel page and handed to `fat32_write()` in **4 KB (whole-cluster) units**. The earlier `sizeof(kbuf)` bug (a pointer size of 8 bytes) forced a read-modify-write for every 8 bytes and made `SCREEN.BMP` saves extremely slow; it has been replaced with `PGSIZE`-sized chunks, page-wise `walkaddr()` + `memcpy`, and proper `kfree()`. The compositor also folds the 54-byte BMP header into a 16 KB cluster-aligned buffer, so each flush starts at a 4 KB boundary and takes the full-cluster multi-block path. All FAT32 operations are serialized by `fat_lock`.

### FAT32 Read-Path I/O Speedup (Doom WAD bring-up)

The original read path was correct but slow for large files:

1. `fat32_read_locked()` issued one `emmc_read_blocks(lba + s, 1, sec)`
   command per 512-byte sector. A 4 KB cluster therefore took eight SDHCI
   command/IRQ round trips.
2. Every `fat32_read()` call started at `file->first_cluster` and followed
   the FAT chain to `offset / bytes_per_cluster`, even when the previous read
   had just visited that cluster. Doom's `W_Init` reads many WAD lumps in
   increasing offset order, so this repeated the same FAT walk for each lump.

The read path now has three optimizations in `src/kernel/fat32.c`.

**1. Multi-sector cluster reads.** For the whole-sector part of a cluster,
one command reads all remaining sectors:

```c
u32 avail = (fs.sectors_per_cluster - start_sec) * SECTOR_SIZE;
u32 want  = MIN(avail, len - read_total);
u32 whole = want / SECTOR_SIZE;

if (whole)
{
    if (!emmc_read_blocks(lba + start_sec, whole, out + read_total))
        return -1;
    read_total += whole * SECTOR_SIZE;
    start_sec += whole;
}
```

A 4 KB cluster now uses one `CMD_READ_MULTI` instead of eight
`CMD_READ_SINGLE` transfers. On hardware with ADMA2, the existing
`emmc_adma_build()` descriptor chain handles the multi-block buffer; without
ADMA2 the PIO FIFO loop drains the whole command. A mid-sector start and the
final partial sector still go through the 512-byte `sec[SECTOR_SIZE]` bounce
buffer, so a read never writes past the caller's `len`.

**2. Per-file cluster cursor.** `FatFile` already carried `cur_cluster` and
`cur_clus_idx`; `fat32_read_locked()` now uses them for forward reads:

```c
if (file->cur_cluster >= 2 && file->cur_cluster < 0x0FFFFFF8U &&
    skip_clusters >= file->cur_clus_idx)
{
    clus = file->cur_cluster;
    idx  = file->cur_clus_idx;
}
else
{
    clus = file->first_cluster;
    idx  = 0;
}
```

After the read, the cursor is advanced to the cluster containing the next
byte. A backward `lseek()` or a read before `cur_clus_idx` falls back to
`first_cluster`. `fat32_write()` updates the same cursor when it appends or
fills gaps, so read-after-write remains consistent. Because the cursor is
stored in `FatFile`, `fat32_read()` now takes `FatFile *` rather than
`const FatFile *`; `src/kernel/file.c` and `src/kernel/elf.c` both pass
mutable file structures.

**3. Resident FAT.** The 64 MB image's FAT is only a few hundred KB, so
`fat32_init()` reads it once with 4 KB multi-block transfers into the 2 MB
`fat_ram_storage` buffer and reports `fat_ram=on`. `next_cluster()` then walks
the chain from RAM instead of issuing an SD command for every FAT sector;
larger filesystems fall back to the one-sector cache.

**Effect.** For a 4.2 MB WAD, this removes most per-sector command overhead
and most repeated FAT walks. The larger win came from fixing the eMMC clock
divider double-encoding described above: with the bus actually at 25 MHz
instead of ~97.7 kHz, the WAD transfer no longer dominates startup. In QEMU
TCG, the Doom `doom` command to `I_InitGraphics` dropped from roughly
90-120 seconds (original tree) to about 9 seconds in the current tree. The
reference `uva-os-world5` kernel achieves the same effect with FatFs plus a
block buffer cache (`bio.c` / `buf.h`); this port applies the idea directly
in its FAT32 layer, with the resident FAT as the primary metadata path and
the small sector cache as a fallback.

The change also speeds up `kexec()`: the ELF loader streams each `PT_LOAD`
segment through the same `fat32_read()` path, so larger user binaries load
with fewer SDHCI commands.

---

## 3. ELF64 Loader & Process Lifecycle (`elf.c`, `proc.c`)

### Loading AArch64 ELF64 Binaries (`kexec` in `src/kernel/elf.c`)

`kexec(path, argv)` replaces the calling process's user address space with a fresh executable image from FAT32:

1. **Header Validation:** Reads `Elf64Ehdr` and verifies `magic == 0x464C457F` (`"\x7FELF"`) and `machine == 0xB7` (`EM_AARCH64`).
2. **Segment Allocation & I-Cache Coherency:** Creates a new 4-level user page table (`uvm_create()`). For every `PT_LOAD` program header:
   * Allocates 4 KB pages via `kalloc()` and maps them at `ph.vaddr` with `PTE_USER_RWX` (`AP = EL1/EL0 RW`, `nG = 1`, Inner-Shareable Normal WB-WA).
   * Streams `ph.filesz` bytes from FAT32 into `P2V(walkaddr(new_pt, cur_va))` and calls `arch_sync_icache(dst, chunk)` (`dc civac` + `dsb ish` + `ic ivau` + `dsb ish` + `isb`) so the Cortex-A72 instruction cache sees the newly written machine code.
3. **EL0 User Stack & `argv` ABI Setup:** Maps 128 KB (`32 * PGSIZE`) below `USER_STACK_TOP` (`0x8000_0000`) with `PTE_USER_RW` (`PXN | UXN`), pushes `argv` strings and the 16-byte-aligned `argv[]` pointer array onto the top of the user stack, and configures `p->tf`:
   * `p->tf->regs[0] = argc`, `p->tf->regs[1] = sp`
   * `p->tf->sp_el0 = sp`
   * `p->tf->elr_el1 = eh.entry` (`0x0040_0000`)
   * `p->tf->spsr_el1 = 0x0` (`EL0t`, interrupts unmasked)
4. **Address Space Commit:** Installs `V2P((u64)new_pt)` into `TTBR0_EL1` and frees the previous user page table via `uvm_free()`.

### Per-Process `TTBR0_EL1` Switching, `kfork()`, & `kwait()` (`src/kernel/proc.c`)

* **`scheduler()`:** Before calling `swtch(c->scheduler, &p->context)`, loads `V2P((u64)p->pagetable)` into `TTBR0_EL1` if `p->pagetable != NULL` (or `V2P((u64)kernel_pt_low)` for kernel threads), restoring `kernel_pt_low` when switching back to the scheduler.
* **`kfork()`:** Allocates a child `Proc`, deep-copies all leaf user pages from the parent's `TTBR0` page table via `uvm_copy_tree()`, duplicates `*p->tf` with `np->tf->regs[0] = 0`, and sets `np->context.x30 = (u64)child_forkret` (`forkret()` -> `trapret()`).
* **`kthread_exit()` & `kwait()`:** Reparents any orphaned children to `procs[0]` (`init`), wakes the parent via `wait_lock`, transitions to `ZOMBIE`, and lets `kwait()` reap the child's `xstate`, `pagetable`, and `kstack`.

---

## 4. Trapframe & EL0 `svc #0` Syscall Interface (`trap.h`, `vectors.S`, `syscall.c`)

### Saving `SP_EL0` Across Exceptions (`src/kernel/vectors.S`)

Because AArch64 hardware banks `SP_EL0` separately from `SP_EL1`, `SAVE_REGS` pushes `x0`–`x30`, `SP_EL0`, `ELR_EL1`, and `SPSR_EL1` (`36 * 8 = 288` bytes) onto the process's kernel stack (`Trapframe`) and passes `mov x0, sp` into `handle_sync_c(Trapframe *tf)`:

```armasm
sync_el0_64:
    SAVE_REGS
    mov     x0, sp
    bl      handle_sync_c
    RESTORE_REGS

.global trapret
trapret:
    RESTORE_REGS
```

### Linux-Compatible AArch64 Syscall ABI (`src/kernel/syscall.c`)

User programs place the syscall number in `x8`, arguments in `x0`–`x5`, and execute `svc #0` (which traps to `sync_el0_64` with `ESR_EL1.EC == 0x15`). On AArch64, hardware automatically sets `ELR_EL1` to the instruction immediately following `svc #0`, so `handle_sync_c()` preserves `tf->elr_el1`, re-enables IRQs, and dispatches:

| Syscall | Number (`x8`) | Arguments (`x0`–`x2`) | Kernel Implementation |
| --- | --- | --- | --- |
| `SYS_read` | `63` | `fd, buf_uva, len` | Polls PL011 `UART0_FR` (`P2V(0xFE201018)`) yielding while RX FIFO is empty, then writes byte to `P2V(walkaddr(p->pagetable, uva))` |
| `SYS_write` | `64` | `fd, buf_uva, len` | Translates each user byte via `P2V(walkaddr(p->pagetable, uva + i))` and emits via `uart_putc()` |
| `SYS_exit` | `93` | `status` | Calls `kthread_exit(status)` |
| `SYS_getpid` | `172` | — | Returns `myproc()->pid` |
| `SYS_brk` | `214` | `new_sz` | Allocates and maps new 4 KB `PTE_USER_RW` heap pages up to `PGROUNDUP(new_sz)` |
| `SYS_fork` | `220` | — | Clones current user process via `kfork()` |
| `SYS_execve` | `221` | `path_uva` | Copies NUL-terminated path from user space and invokes `kexec()` |
| `SYS_wait4` | `260` | `status_uva` | Waits for a `ZOMBIE` child via `kwait()` and writes exit code to user memory |

---

## 5. Debugging Notes & Bugs Fixed

Three critical bugs discovered during Lab 4 bring-up (`init.c` failing to launch and failing to echo typed characters):

1. **Low-Half vs. Higher-Half `TTBR0_EL1` Fault in `elf.c` / `proc.c` / `vectors.S`**
   * **Symptom:** Boot hung silently immediately after printing `init: loading /INIT.ELF...` (before `init: kexec rc=...`).
   * **Root Cause:** The kernel was linked at low address `0x80000` (which translates via `TTBR0_EL1`). Calling `arch_set_ttbr0((u64)new_pt)` in `kexec()` replaced `TTBR0_EL1` with the user page table (which only mapped `0x400000` and the user stack), unmapping the kernel's own code, `p->kstack`, and `VBAR_EL1` (`vectors`) and causing an immediate unrecoverable EL1 instruction abort. The same issue existed in `scheduler()` (`proc.c`) and EL0 exception entry (`vectors.S`).
   * **Fix:** Linked the kernel at `KERNBASE + 0x80000` (`TTBR1_EL1`), added 1 GB-block boot page tables in `boot.S`, and applied `P2V`/`V2P` conversions across `vm.c`, `kalloc.c`, `proc.c`, `elf.c`, `syscall.c`, `smp.c`, `mbox.c`, `fb.c`, `uart.h`, and `gic.h`.

2. **Ignored `base` Parameter in `emmc_try_init()` (`src/kernel/emmc.c`)**
   * **Symptom:** `emmc_init()` never probed `SDHCI_EMMC2_BASE` (`0xFE340000`).
   * **Root Cause:** `emmc_try_init(u64 base)` did not assign `emmc_base = base;`, so the first probe still used the static initializer `SDHCI_SDIO_BASE` (`0xFE300000`). This accidentally succeeded in QEMU (which attaches `-drive if=sd` at `0xFE300000`) but would fail on physical Raspberry Pi 4B hardware where the SD slot is on EMMC2 (`0xFE340000`).
   * **Fix:** Added `emmc_base = base;` at the entry of `emmc_try_init()`.

3. **Erroneous `tf->elr_el1 += 4` After `svc #0` (`src/kernel/syscall.c`)**
   * **Symptom:** `init.c` printed its startup banner (`SYS_write`) and `> ` prompt, but typing characters did nothing.
   * **Root Cause:** Unlike RISC-V `ecall` (where `sepc` points to the trapping instruction), AArch64 `ELR_EL1` on an `svc #0` exception **already points to `PC + 4`** (the next instruction). Executing `tf->elr_el1 += 4;` inside `handle_sync_c()` skipped the instruction immediately following every `svc #0`—specifically skipping `cmp x0, x2` after `SYS_read` in `init.c`, so the `== 1` check was bypassed and characters were never echoed.
   * **Fix:** Removed `tf->elr_el1 += 4;` from `handle_sync_c()`.

---

## 6. Build & Verification (`make run`)

1. **Build kernel + user `INIT.ELF` + FAT32 `sd.img`:**
   ```bash
   make kernel build/sd.img
   ```
   `aarch64-elf-readelf -l build/kernel8.elf` confirms `VirtAddr = 0xffff000000080000` and `PhysAddr = 0x0000000000080000`.

2. **Boot in QEMU (`-M raspi4b`):**
   ```bash
   make run
   ```
   Expected serial output confirming all 4 cores, higher-half MMU, SDHCI/FAT32 mount, ELF load, and EL0 `SYS_read`/`SYS_write` echo (`abc` + Enter):
   ```text
   emmc: 0xFE340000 failed, trying 0xFE300000 (QEMU SDHCI)...
   emmc2: SD card ready (RCA=0xfab4, SDSC)
   fat32: mounted (part_lba=2048, spc=8, root_clus=2)
   fat32: root directory:
     INIT    ELF  (73832 bytes)
   init: loading /INIT.ELF...
   init: kexec rc=1, entry=0x400000, sp_el0=0x7fffffe0, ttbr0=0x3add7000

   [EL0] Hello from user space on Raspberry Pi 4B!
   [EL0] Type characters (echo test via SYS_read/SYS_write):
   > abc
   > 
   ```
