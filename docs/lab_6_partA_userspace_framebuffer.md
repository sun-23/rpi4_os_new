Since no file-creation tool is active in this environment, here is the complete `lab6.md` tutorial explaining how **Lab 6 Option A (`/dev/fb0` & `SYS_mmap` Userspace Framebuffer)** works under the hood—from VideoCore GPU memory allocation and AArch64 Stage 1 non-cacheable page attributes down to zero-copy EL0 rendering and safe process teardown:


# Lab 6 (Option A): How Userspace Framebuffer Mapping (`/dev/fb0` & `SYS_mmap`) Works

In Lab 2, the kernel initialized the Raspberry Pi 4B VideoCore HDMI framebuffer (`fb_state`) and drew pixels directly from **EL1** (`TTBR1_EL1`). Requiring a `svc #0` syscall for every pixel or rectangle from user space (**EL0**) would introduce massive trap overhead.

Lab 6 Option A solves this using **zero-copy memory-mapped device I/O**: the kernel exposes `/dev/fb0` through the VFS descriptor table (`FD_FB0`), reports display geometry via `SYS_fb_info (401)`, and maps the physical VideoCore framebuffer pages directly into the user process's **`TTBR0_EL1`** address space via `SYS_mmap (222)`. Once mapped, EL0 code writes 32-bit `ARGB` pixels straight to RAM at native memory bandwidth.

---

## 1. Memory Architecture: From VideoCore Bus Address to EL0 Virtual Address

On the BCM2711 SoC (1 GB RAM configuration), physical SDRAM (`0x0000_0000` – `0x3FFF_FFFF`) is split between the ARM Cortex-A72 cores and the VideoCore VI GPU:

```text
  Physical Address Space (BCM2711)
┌─────────────────────────────────────────────────────────────────────────┐
│ 0x0000_0000 .. 0x3AFF_FFFF : ARM Kernel & kalloc() Pool (< PHYSTOP)     │
├─────────────────────────────────────────────────────────────────────────┤
│ 0x3B00_0000 .. 0x3FFF_FFFF : VideoCore GPU Split & HDMI Framebuffer     │
│   └─ fb_phys = V2P(fb_state.addr) (e.g., 0x3E40_2000, size = 0x300000)  │
└─────────────────────────────────────────────────────────────────────────┘
         ▲                                                  ▲
         │ Mapped in TTBR1_EL1 (Boot: kvm_init)             │ Mapped in TTBR0_EL1 (SYS_mmap)
         │ VA: 0xFFFF_0000_3E40_2000                        │ VA: 0x0000_0000_4000_0000
         │ Attr: PTE_KERN_DMA (MT_NORMAL_NC)                │ Attr: PTE_USER_DMA (MT_NORMAL_NC)

```

1. **Mailbox Allocation (`fb_init` in `fb.c`):** During boot, the kernel queries VideoCore via `MBOX_CH_PROP` (`0xFE00B880`), receiving a 32-bit bus address (`mbox_buf[23]`). Masking off the top two cache-alias bits (`bus_addr & 0x3FFFFFFF`) yields the ARM physical address (`fb_phys`), stored in `fb_state.addr` as `P2V(fb_phys)`.
2. **Kernel Direct Map (`kvm_init` in `vm.c`):** The range `[PHYSTOP, RAM_END)` (`0x3B00_0000` – `0x4000_0000`) is mapped in `TTBR1_EL1` with `PTE_KERN_DMA` (`MT_NORMAL_NC`).
3. **User Space Map (`sys_mmap` in `syscall.c`):** When an EL0 process calls `mmap()` on an open `/dev/fb0` descriptor, `mappages()` builds Level 1–3 page tables inside the process's private `p->pagetable` (`TTBR0_EL1`), translating virtual range `[0x4000_0000, 0x4000_0000 + map_len)` directly to `[fb_phys, fb_phys + map_len)`.

---

## 2. Why `PTE_USER_DMA` (`MT_NORMAL_NC`) Is Critical

If `/dev/fb0` were mapped with standard `PTE_USER_RW` (`MT_NORMAL`, Write-Back Cacheable), EL0 pixel stores (`row[x] = argb`) would sit in the Cortex-A72 L1/L2 data caches until evicted, causing severe tearing, missing frames, or stale pixels on the HDMI display controller (which reads physical DRAM directly via DMA).

Instead, `vm.h` defines **`PTE_USER_DMA`**:

```c
#define PTE_USER_DMA (PTE_VALID | PTE_PAGE | PTE_AF | PTE_SH_OUTER | \
                      PTE_AP_RW_ALL | PTE_NG | PTE_PXN | PTE_UXN | PTE_ATTR_IDX(MT_NORMAL_NC))

```

* **`PTE_ATTR_IDX(MT_NORMAL_NC)` (`MAIR_EL1` Index 1 = `0x44`):** Marks the pages as **Normal Non-Cacheable**. Stores bypass L1/L2 caches and merge into the write-combining buffer straight to DRAM, while still allowing fast unaligned and 32-bit/64-bit burst writes (unlike `Device-nGnRnE`, which forbids unaligned accesses and write-combining).
* **`PTE_AP_RW_ALL` & `PTE_NG`:** Grants read/write permission to EL0 (`AP[2:1] = 0b01`) and marks the TLB entries **Non-Global** so they belong exclusively to the mapping process's `TTBR0_EL1`.
* **`PTE_PXN | PTE_UXN`:** Prevents instruction fetch/execution from framebuffer memory.

---

## 3. Step-by-Step Syscall Lifecycle (`openat` $\rightarrow$ `fb_info` $\rightarrow$ `mmap`)

### Step 1: Opening the Device Node (`sys_openat` in `syscall.c`)

When `fbdemo.elf` executes `open("/dev/fb0", O_RDONLY)`:

1. `copyin_str()` safely copies `"/dev/fb0"` from `TTBR0_EL1` into kernel memory.
2. `path_is_fb0(path)` matches `"/dev/fb0"` **before** the directory (`"/"`) or FAT32 (`fat32_open`) branches.
3. The kernel checks `fb_get_info()` to confirm `fb->addr != NULL`, sets `f->type = FD_FB0`, `f->readable = true`, `f->writable = true`, and returns a small descriptor integer (e.g., `fd = 3`).

### Step 2: Querying Resolution & Stride (`SYS_fb_info = 401`)

Because physical displays and QEMU windows can vary in resolution and row padding (`pitch`), user space calls `fb_info(&info)` before mapping:

* `sys_fb_info()` populates a user-safe `FbInfo` struct (`width`, `height`, `pitch`, `depth`, `size`—intentionally omitting kernel virtual/physical addresses) and copies it to EL0 via `copyout_bytes()`.
* `fb_init()` guarantees `fb_state.size` is at least `fb_state.pitch * fb_state.height` (even if QEMU's mailbox leaves response word `mbox_buf[24]` as `0`).

### Step 3: Mapping into `TTBR0_EL1` (`SYS_mmap = 222`)

`fbdemo.elf` invokes `mmap(0, info.size, PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0)` via `syscall6()` (passing arguments in `x0`–`x5` and `222` in `x8`):

1. **Validation:** `sys_mmap()` verifies `p->ofile[fd]->type == FD_FB0` and ensures `offset + map_len <= PGROUNDUP(total_size)` so an unprivileged process cannot map arbitrary physical memory beyond the framebuffer.
2. **Page Table Installation:** Computes `pa = PGROUNDDOWN(V2P((u64)fb->addr) + offset)` and calls `mappages(p->pagetable, USER_MMAP_BASE, map_len, pa, PTE_USER_DMA)`.
3. **TLB Invalidation:** Executes `arch_tlbi_vmalle1is()` so the MMU immediately sees the newly valid Level 3 PTEs upon `eret` to EL0, returning `0x40000000` in `x0`.

---

## 4. Safe Process Teardown (`freewalk`) & `fork()` Isolation (`uvm_copy_tree`)

Mapping physical VideoCore RAM (`>= PHYSTOP`) into a user page table introduces two critical lifecycle edge cases that the kernel must guard against:

1. **Preventing Double-Free on Exit (`freewalk` in `vm.c`):**
When `fbdemo.elf` calls `exit(0)`, `kwait()` reaps the zombie process and calls `uvm_free(np->pagetable, np->sz)` $\rightarrow$ `freewalk()`. Normally, `freewalk()` returns every Level 3 leaf page to `kalloc`'s free list via `kfree((void *)P2V(child))`. Because framebuffer pages live at `child >= PHYSTOP` (`0x3B00_0000+`) outside `kalloc`'s managed pool, `freewalk()` checks:
```c
else if (level == 3)
{
    if (child < PHYSTOP)
        kfree((void *)P2V(child));
}

```


This frees the process's intermediate page-table pages while leaving VideoCore memory intact for future processes.
2. **Skipping Framebuffer Pages on `fork()` (`uvm_copy_tree` in `proc.c`):**
If a graphical process calls `fork()`, `uvm_copy_tree()` skips `pa >= PHYSTOP` (`if (pa >= PHYSTOP) continue;`) rather than attempting to allocate `kalloc()` pages and duplicate megabytes of VRAM.

---

## 5. How EL0 Rendering & Hardware Bounds Protection Work (`fbdemo.c`)

Once `mmap()` returns `u8 *fb = (u8 *)0x40000000`, `fbdemo.elf` writes pixels directly using row stride `info.pitch`:

```c
u32 *row = (u32 *)(fb + (u32)y * info->pitch);
row[x] = argb; // 0xAARRGGBB (e.g., 0xFF0F172A)

```

### MMU Fault Protection Against Out-of-Bounds Writes

Because `sys_mmap()` maps **only** `map_len = PGROUNDUP(info.size)` (`0x4000_0000` .. `0x402F_FFFF` for $1024 \times 768 \times 4$), the page at `0x4030_0000` remains unmapped (`PTE_VALID == 0`).

* If a user graphics bug draws at `y = 768` (`0x4030_0000 + x * 4`), the Cortex-A72 MMU immediately traps to EL1 with a **Lower-EL Data Abort** (`EC = 0x24`, Level 3 Translation Fault `ISS = 0x47`), reporting the exact faulting address in `FAR_EL1` and user PC in `ELR_EL1`.
* Clamping both rectangle coordinates (`x0, y0, x1, y1` against `[0, width]` and `[0, height]`) and the bouncing box position (`bx + box_sz <= info.width`, `by + box_sz <= info.height`) guarantees every pixel store stays strictly within `[0x4000_0000, 0x402F_FFFF]`.

---

## 6. Build & Run Verification

1. **Build kernel, user ELFs (`init`, `sh`, `ls`, `cat`, `fbdemo`), and `sd.img`:**
```bash
make kernel build/sd.img

```


2. **Launch QEMU with the Raspberry Pi HDMI display window enabled:**
```bash
make run

```


3. **Run in foreground or background (`&`) from `sh.elf`:**
```text
$ fbdemo
fbdemo: 1024x768 (32 bpp, pitch=4096, size=3145728 bytes)
fbdemo: animation complete!
$ 

```


Running `fbdemo &` schedules the animation on one Cortex-A72 core while keeping the UART shell prompt `$ ` responsive on another core.

```

```