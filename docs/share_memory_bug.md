# Wayland Startup Sync Exception: Shared-Memory Bug

**File:** `src/kernel/shm.c` — `sys_shm_map()`
**Symptom:** `[SYNC EXCEPTION] ... FAR_EL1 = 0x4018c000 ... [KERNEL PANIC]` right after
`init: starting Wayland Desktop Environment...`
**Root cause:** a 4 KB local array on a 4 KB kernel stack. The overflow silently
overwrote the framebuffer page table that happened to live in the page directly
below the compositor's kernel stack.

---

## 1. The Panic

```
init: starting Wayland Desktop Environment...

[SYNC EXCEPTION] cpu=0 pid=2
  ESR_EL1 = 0x92000047 (EC=0x24, ISS=0x47)
  FAR_EL1 = 0x4018c000
  ELR_EL1 = 0x40043c

[KERNEL PANIC] cpu=0 at src/kernel/syscall.c:555
  ESR_EL1 = 0x92000047
  FAR_EL1 = 0x4018c000
  ELR_EL1 = 0x40043c
```

`pid=2` is the compositor: `init` is `pid 1` (`procs[0]`), the compositor is the
first `fork()` child.

### Decoding `ESR_EL1 = 0x92000047`

| Field | Value | Meaning |
|---|---|---|
| `EC` (bits 31:26) | `0x24` | Data abort from a lower Exception level (EL0) |
| `ISS[5:0]` | `0b000111` = `0x07` | **Translation fault, level 3** (PTE not valid) |
| `ISS[6]` (`WnR`) | `1` | Fault was caused by a **write** |

So the CPU could not translate `FAR_EL1 = 0x4018c000` on a store from user space.
This is *not* a permission fault (which would be `DFSC=0b001111` / `ISS=0x4f`)
and not a COW fault.

### Decoding `FAR_EL1` and `ELR_EL1`

* `FAR = 0x4018c000` is `USER_MMAP_BASE (0x40000000) + 0x18c000`, i.e. inside the
  framebuffer mapping created by `mmap("/dev/fb0")`.
* `ELR = 0x40043c` is in `compositor.elf` (`user.ld` text base `0x00400000`).
  Disassembling `build/usr/compositor.elf`:

```
00000000004003f0 <compositor_commit.part.0>:
  400438:  b8607881   ldr  w1, [x4, x0, lsl #2]   ; read from backbuf
  40043c:  b8207841   str  w1, [x2, x0, lsl #2]   ; write to frontbuf  <-- FAULT
```

The faulting instruction is the backbuffer → framebuffer copy in
`compositor_commit()` (`src/usr/compositor.c:121`). The compositor is only the
victim: it writes a pixel to a framebuffer page whose PTE has disappeared.

---

## 2. Investigation

### Step 1 — Check whether `mmap` created the mapping correctly

`sys_mmap()` (`src/kernel/syscall.c`) maps the framebuffer with
`mappages(..., PTE_USER_DMA)` over `PGROUNDUP(total_size)` (2025 pages for
1920×1080×4). **Current tree note:** this investigation used the original
non-cacheable `PTE_USER_DMA` mapping. The framebuffer is now mapped with
`PTE_USER_RW` (cacheable) and published with `SYS_fb_flush = 405`; the bug
analysis below still explains the page-table/`fork()` lifecycle. I instrumented
`sys_mmap()` to walk the resulting L3 table immediately after `mappages()`:

```
dbg mmap: len=0x7e9000 total=0x7e9000 pa=0x3c100000 l3=0xffff00003adbc000 bad=0
dbg mmap: l3[0]=0x6000003c100e47 [396]=0x6000003c28ce47 [424]=0x6000003c2a8e47 [511]=0x6000003c2ffe47
```

`bad=0` → **the mapping was complete and correct when `mmap()` returned.**
The corruption happens later.

### Step 2 — Inspect the page table at fault time

At the moment of the panic the same L3 page (`pa = 0x3adbc000`) was only
partially populated. One run showed:

```
dbg: l3 valid=405 ref=1 pa=0x3adbc000
dbg: l3[392]=0x6000003c288e47   <- valid FB PTE
dbg: l3[393]=0x6000003c289e47   <- valid FB PTE
dbg: l3[394]=0x6000003c28ae47   <- valid FB PTE
dbg: l3[395]=0x6000003c28be47   <- valid FB PTE
dbg: l3[396]=0xffff00003adbcc70 <- NOT a PTE: kernel frame pointer
dbg: l3[397]=0xffff000000087210 <- NOT a PTE: kernel return address
dbg: l3[398]=0xffff00003adbcca0 <- NOT a PTE: kernel frame pointer
dbg: l3[399]=0xffff000000087324 <- NOT a PTE: kernel return address
```

The first 396 framebuffer pages were fine; from index 396 onward the entries
contained **kernel stack frames** (`0xffff0000...` = `P2V()` of kernel text and
stack addresses), not page-table descriptors.

Another run faulted at a different page (`FAR=0x401a8000`, index 424, 428 valid
entries), and a third at `0x4018a000`. The corruption boundary moves between
boots — a classic growing-stack signature.

### Step 3 — Compare the page table page with the kernel stack

```
dbg: proc[1] pid=2 state=4 pt=0xffff00003adbe000 kstack=0xffff00003adbd000
dbg: l3 table pa = 0x3adbc000
```

The framebuffer's L3 page table (`0x3adbc000`) is the page **immediately below**
the compositor's 4 KB kernel stack (`0x3adbd000`). The kernel stack grew
downward past its own page and overwrote the L3 table below it. That is why the
fault address moved with stack depth.

---

## 3. Root Cause

`src/kernel/shm.c` (before the fix):

```c
#define MAX_SHM_PAGES 512

i64 sys_shm_map(int shm_id)
{
    ...
    u64 pas[MAX_SHM_PAGES];          // 512 * 8 = 4096 bytes on the stack
    for (u32 i = 0; i < npages; i++)
        pas[i] = shm_table.regions[shm_id].pa[i];
    ...
}
```

Kernel stacks are **one 4 KB page**:

```c
// src/kernel/proc.c:90-101
void *ks = kalloc();
p->kstack = (u64)ks;
p->tf = (Trapframe *)(p->kstack + PGSIZE - sizeof(Trapframe));
```

Trap entry already consumes 288 bytes (`SAVE_REGS` in `src/kernel/vectors.S`
subtracts `36 * 8`), and `handle_sync_c()` / `sys_shm_map()` add their own
frames. A 4096-byte local array therefore overflows by **at least ~300 bytes,
plus the call chain**, straight into the next physical page.

### Why it happens at Wayland startup

The compositor calls `shm_map()` when a client sends `WL_REQ_CREATE_SURFACE`
(`src/usr/compositor.c:529`). The clients (`wl_paint.elf`, `wl_term.elf`) are
spawned at the end of `_start()`, so the first `shm_map()` calls happen a moment
after `init: starting Wayland Desktop Environment...` — exactly when the panic
appears. Verified in QEMU: `shm_map` was called with 72 pages and 201 pages.

### Why it is non-deterministic

`kalloc()` hands out arbitrary free pages, so the page below a kernel stack is
whatever was allocated next. This bug can corrupt **any** of:

* a page-table page (this report — translation fault),
* another process's `Proc` / kernel stack,
* a pipe or FAT32 buffer (silent data corruption),
* an ELF image or user page (random crashes/hangs).

The specific `FAR = 0x4018c000` panic is only one possible symptom.

---

## 4. The Fix

**Do not put the page list on the stack.** Read one physical address at a time
(the shared region is never freed, and the lock is only needed for the read):

```c
i64 sys_shm_map(int shm_id)
{
    if (shm_id < 0 || shm_id >= MAX_SHM_REGIONS)
        return -1;

    Proc *p = myproc();
    u64 va_base = SHM_SERVER_BASE + (u64)shm_id * SHM_STRIDE;

    acquire(&shm_table.lock);
    if (!shm_table.regions[shm_id].used)
    {
        release(&shm_table.lock);
        return -1;
    }
    u32 npages = shm_table.regions[shm_id].npages;
    release(&shm_table.lock);

    // Do NOT copy the page list into a local array: a u64[MAX_SHM_PAGES] is
    // 512 * 8 = 4096 bytes, i.e. the whole 4 KB kernel stack, and it would
    // silently overflow into the adjacent page. Read one entry at a time.
    for (u32 i = 0; i < npages; i++)
    {
        acquire(&shm_table.lock);
        u64 pa = shm_table.regions[shm_id].pa[i];
        release(&shm_table.lock);

        kref_inc(pa);
        if (mappages(p->pagetable, va_base + (u64)i * PGSIZE, PGSIZE, pa, PTE_USER_RW) < 0)
        {
            kfree((void *)P2V(pa));
            return -1;
        }
    }

    arch_tlbi_vmalle1is();
    return (i64)va_base;
}
```

`shm.c` does not need `printf.h` or any new includes for this change.

### Additional hardening (`src/kernel/syscall.c`)

A cheap invariant check now catches a trap frame outside the process's kernel
stack, so a future overflow fails loudly instead of corrupting memory:

```c
void handle_sync_c(Trapframe *tf)
{
    u64 esr = arch_get_esr();
    u32 ec = (u32)((esr >> 26) & 0x3F);

    // Catch kernel-stack overflow before it silently corrupts the page below
    Proc *cur = myproc();
    if (cur && cur->kstack &&
        ((u64)tf < cur->kstack || (u64)tf >= cur->kstack + PGSIZE))
    {
        kprintf("\n[KERNEL STACK OVERFLOW] pid=%d tf=%p kstack=0x%llx\n",
                cur->pid, tf, cur->kstack);
        PANIC();
    }
    ...
}
```

The same edit also guards the existing COW path with a `myproc()/pagetable`
NULL check:

```c
if (is_write && cur && cur->pagetable &&
    uvm_cow_fault(cur->pagetable, far) == 0)
{
    return;
}
```

---

## 5. Verification

Build and boot QEMU headless:

```sh
make kernel
tools/qemu/bin/qemu-system-aarch64 -M raspi4b -cpu cortex-a72 -m 2G -smp 4 \
  -kernel build/kernel8.img -dtb bcm2711-rpi-4-b.dtb \
  -drive file=build/sd.img,if=sd,format=raw \
  -device qemu-xhci,bus=pcie.1,id=xhci,msi=off,msix=off \
  -device usb-kbd,bus=xhci.0,id=k1 \
  -device usb-mouse,bus=xhci.0,id=m1 \
  -display none -serial stdio
```

| | Before fix | After fix |
|---|---|---|
| `shm_map` runs | yes (72 / 201 pages) | yes (72 / 201 pages) |
| Result | panic within seconds of Wayland start | runs 60–75 s with no panic |

The compositor keeps compositing and the framebuffer PTEs stay intact.

---

## 6. Prevention / Follow-ups

1. **Keep large buffers off kernel stacks.** Other near-limit frames:
   * `sys_execve()` — `char arg_buf[15][64]` = 960 B
   * `sys_getdents64()` — `FatDirInfo entries[32]` = 768 B
   * `file_write()` — `u8 kbuf[512]`

   They fit today, but with a 4 KB stack and a 288-byte trap frame the margin is
   small. Prefer `kalloc()` for anything above ~256 B.
2. **Stack canary:** write a magic word at the bottom of each kstack in
   `allocproc()` and check it on trap entry. This catches overflow *before* it
   reaches the next page (more reliable than the `tf` bounds check for
   overflows that happen inside a handler).
3. **Optional:** grow the kernel stack to 2 pages with a guard page, or allocate
   kstacks from a region with an unmapped page underneath.
4. **`sys_shm_create()` / `sys_shm_map()` error paths** do not unmap already
   mapped pages or drop their refs, and there is no shm destroy path. Fix as a
   separate memory-leak cleanup.
5. **`MAX_SHM_PAGES = 512`** caps a surface at 2 MB. A full 1920×1080 surface
   (2025 pages) would be rejected; only smaller client surfaces work today.
6. **`fb_init()` ordering bug** (`src/kernel/fb.c:67-69`): `calc_size` is
   computed from `fb_state.pitch` before `pitch` is assigned, so it is always 0
   and `size` depends on the mailbox value. Reorder `pitch = mbox_buf[28];`
   before the `calc_size` computation.
