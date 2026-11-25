# Lab 2: SMP Spinlocks, Physical Page Allocator, and Preemptive Scheduler

This tutorial documents the architecture, concurrency invariants, and implementation details of **Lab 2** for `xv6-rpi4` on the **Raspberry Pi 4B (BCM2711, Cortex-A72)**.

Building directly on Lab 1's exception vectors (`VBAR_EL1`), `kprintf()`, and `100 Hz` GIC-400 timer (`PPI 30`), Lab 2 introduces:

1. **Per-CPU State & SMP-Safe Spinlocks (`cpu.h`, `spinlock.h`, `spinlock.c`)**: Nested interrupt masking (`push_off`/`pop_off`) and AArch64 `ldaxr`/`stlxr` exclusive locks.
2. **Physical Page Allocator (`kalloc.h`, `kalloc.c`)**: A 4 KB page-frame free list managing physical RAM between `__stack_top` and the VideoCore GPU split (`0x3B000000`).
3. **Context Switcher & Preemptive Scheduler (`swtch.S`, `proc.h`, `proc.c`)**: Callee-saved register context switching (`x19`–`x30`, `sp`) and preemptive kernel thread scheduling driven by the `100 Hz` timer interrupt.

---

## 1. Directory Additions in Lab 2

```text
src/kernel/
├── cpu.h          # Per-CPU state array (cpus[NCPU]) and mycpu() helper
├── spinlock.h     # Spinlock struct and lock API declarations
├── spinlock.c     # push_off/pop_off IRQ nesting & ldaxr/stlxr lock implementation
├── kalloc.h       # 4 KB page constants (PGSIZE, PHYSTOP) and allocator prototypes
├── kalloc.c       # Intrusive free-list physical page allocator with use-after-free poisoning
├── swtch.S        # Assembly context switch routine (swtch)
├── proc.h         # Process control block (Proc), Context, and scheduler prototypes
└── proc.c         # Process table, kthread_create, scheduler, yield, sleep/wakeup
```

---

## 2. Per-CPU State & Spinlocks (`cpu.h`, `spinlock.c`)

In a preemptive (and soon multicore) kernel, acquiring a spinlock must disable local interrupts **before** attempting to acquire the lock, and re-enable interrupts **only** when the outermost lock held by that CPU is released.

### Interrupt Nesting (`push_off` / `pop_off`)
* **`push_off()`**: Saves the current IRQ mask state (`DAIF` bit `7`) into `mycpu()->intena` if `mycpu()->noff == 0`, masks IRQs (`arch_disable_irq()`), and increments `noff`.
* **`pop_off()`**: Decrements `noff`. Only when `noff` reaches `0` and `intena` was true before the first `push_off()` does it unmask IRQs (`arch_enable_irq()`).

### Pre-MMU vs. Post-MMU Atomic Exclusives
On ARMv8-A (Cortex-A72), Load-Acquire Exclusive (`ldaxr`) and Store-Release Exclusive (`stlxr`) rely on cache coherency across cores, which is only active once **Lab 3** enables the MMU (`SCTLR_EL1.M = 1`) and maps RAM as Inner-Shareable Normal Cacheable (`MT_NORMAL`).
* When `SCTLR_EL1.M == 1`: `acquire()` executes the standard `ldaxr`/`stlxr` + `wfe` spin loop and `release()` executes `stlr wzr` + `sev`.
* When `SCTLR_EL1.M == 0` (during Lab 2 before the MMU is turned on): `acquire()` uses an IRQ-masked load/store fallback while secondary cores remain parked in `boot.S`.

---

## 3. Physical Page Allocator (`kalloc.h`, `kalloc.c`)

`kalloc` manages physical RAM in **4096-byte (`PGSIZE`)** pages using an intrusive singly linked list (`struct run *freelist`) stored directly inside the first 8 bytes of each unallocated physical page.

### Physical Memory Map (Raspberry Pi 4B)
```text
0x0000_0000 ┌───────────────────────────────────────┐
            │ Firmware / Spin-Table (0x00 - 0xFF)   │
0x0008_0000 ├───────────────────────────────────────┤
            │ Kernel Image (.text, .rodata, .data)  │
            │ Kernel .bss                           │
            │ Per-Core Boot Stacks (4 x 16 KB)      │
__stack_top ├───────────────────────────────────────┤
            │                                       │
            │  Managed Free Page Pool (kalloc)      │
            │  (~942 MB of 4 KB physical pages)     │
            │                                       │
0x3B00_0000 ├───────────────────────────────────────┤ PHYSTOP
            │ VideoCore GPU Memory & Framebuffer    │
0xFE00_0000 ├───────────────────────────────────────┤
            │ BCM2711 Peripherals & GIC-400         │
0xFFFF_FFFF └───────────────────────────────────────┘
```

* **`kinit()`**: Walks from `PGROUNDUP(__stack_top)` up to `PHYSTOP` (`0x3B000000`), calling `kfree()` on every 4 KB page.
* **`kfree(void *pa)`**: Validates page alignment and bounds, fills the page with `0xDEADBEEFDEADBEEF` to catch use-after-free bugs immediately, and pushes it onto `kmem.freelist`.
* **`kalloc(void)`**: Pops a page from `kmem.freelist` under `kmem.lock` and zeroes all 4096 bytes before returning it.

---

## 4. Context Switching (`swtch.S`)

When switching from one kernel thread to another, `swtch(Context *old, Context *new)` saves and restores only **callee-saved** AArch64 registers (`x19`–`x28`, frame pointer `x29`, link register `x30`, and stack pointer `sp`). Caller-saved registers (`x0`–`x18`) are already preserved on the caller's stack by the C ABI.

```armasm
// void swtch(struct context *old, struct context *new);
.global swtch
swtch:
    mov     x9, sp
    stp     x19, x20, [x0, #(16 * 0)]
    stp     x21, x22, [x0, #(16 * 1)]
    stp     x23, x24, [x0, #(16 * 2)]
    stp     x25, x26, [x0, #(16 * 3)]
    stp     x27, x28, [x0, #(16 * 4)]
    stp     x29, x30, [x0, #(16 * 5)]
    str     x9,       [x0, #(16 * 6)]

    ldp     x19, x20, [x1, #(16 * 0)]
    ldp     x21, x22, [x1, #(16 * 1)]
    ldp     x23, x24, [x1, #(16 * 2)]
    ldp     x25, x26, [x1, #(16 * 3)]
    ldp     x27, x28, [x1, #(16 * 4)]
    ldp     x29, x30, [x1, #(16 * 5)]
    ldr     x9,       [x1, #(16 * 6)]
    mov     sp, x9
    ret
```

Because `x30` (`LR`) holds the return program counter, executing `ret` at the end of `swtch` jumps directly to wherever `new->x30` points:
* For a thread that previously yielded via `sched()`, `x30` points back into `sched()`.
* For a newly created thread (`kthread_create`), `x30` points to `thread_trampoline` $\rightarrow$ `forkret()`.

---

## 5. Preemptive Scheduling & Lock Handoff (`proc.c`)

### The `p->lock` Handoff Invariant
To prevent race conditions when transitioning a process from `RUNNING` $\rightarrow$ `RUNNABLE` (or `SLEEPING`), `p->lock` is held across `swtch()`:
1. `yield()` acquires `p->lock`, sets `p->state = RUNNABLE`, and calls `sched()`.
2. `sched()` verifies invariants (`holding(&p->lock)`, `noff == 1`, IRQs masked) and calls `swtch(&p->context, mycpu()->scheduler)`.
3. Back in `scheduler()`, the loop resumes right after `swtch()`, clears `c->proc = NULL`, and releases `p->lock`.
4. **First-time thread entry (`forkret`)**: When `scheduler()` switches into a brand-new thread for the first time, `scheduler()` is holding `p->lock`. `forkret()` immediately calls `release(&p->lock)` and `arch_enable_irq()` before running the thread's entry function.

### Timer Preemption Flow (`gic.c` $\rightarrow$ `proc.c`)
Every `10 ms` (`100 Hz`), `PPI 30` fires:
1. `vectors.S` (`irq_el1h`) saves `x0–x30`, `ELR_EL1`, and `SPSR_EL1` onto the current thread's 4 KB `kstack` and calls `handle_irq_c()`.
2. `handle_irq_c()` acknowledges the IRQ (`GICC_EOIR = iar`), reloads `CNTP_TVAL_EL0`, and calls `yield()`.
3. `yield()` switches to `scheduler()`, which selects the next `RUNNABLE` thread.
4. When the original thread is later scheduled again, `swtch()` returns into `yield()` $\rightarrow$ `handle_irq_c()` $\rightarrow$ `RESTORE_REGS` $\rightarrow$ `eret`, resuming the interrupted thread seamlessly.

---

## 6. Verification & Next Steps

Running `make clean && make run` should display:
```text
xv6-rpi4: booted at EL1 (cpu 0, clock 54000000 Hz)
fb: 1024x768 (32-bit), pitch=4096, addr=0x3e402000, size=3145728
kalloc: initialized 241492 pages (943 MB) from 0xac000 to 0x3b000000
xv6-rpi4: entering scheduler...
[thread A | pid 1] tick work 0
[thread B | pid 2] tick work 0
[thread A | pid 1] tick work 20000000
[thread B | pid 2] tick work 20000000
```

### Lab 2 Completion Checklist
* [x] `cpu.h` & `spinlock.c`: Per-CPU state (`mycpu()`), interrupt-nesting guards (`push_off`/`pop_off`), and `ldaxr`/`stlxr` spinlocks.
* [x] `kalloc.c`: 4 KB physical page allocator managing RAM up to `0x3B000000` with free-list poisoning.
* [x] `swtch.S` & `proc.c`: Callee-saved context switch, `kthread_create()`, `scheduler()`, `yield()`, and `sleep()`/`wakeup()`.
* [x] `gic.c`: Preemptive `100 Hz` timer-driven context switching between kernel threads.

**Next Milestone — Lab 3 & SMP Bring-Up:** Configure 4-level AArch64 page tables (`MAIR_EL1`, `TCR_EL1`, `TTBR1_EL1` / `TTBR0_EL1`) to enable the MMU and data caches, then wake up Cores `1–3` (`smp_init()`) so all four Cortex-A72 cores run `scheduler()` concurrently.