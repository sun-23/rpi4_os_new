# Lab 7 (Option C): Copy-on-Write (`CoW`) `fork()` & Writable FAT32 Storage

## 1. Overview & System Architecture

Lab 7 Option C upgrades two foundational subsystems of the `xv6-rpi4` AArch64 kernel:

1. **Virtual Memory (`CoW` `fork()`):** Replaces eager `O(N)` physical page duplication in `uvm_copy_tree()` with lazy Copy-on-Write page sharing (`PTE_COW`, bit 55), backed by per-frame physical reference counting (`page_ref[]`) and EL0 Data Abort (`EC=0x24`) demand copying.
2. **Storage (`Writable FAT32`):** Extends the read-only FAT32 filesystem driver (`fat32.c`), VFS layer (`file.c`), and `sys_openat()` (`syscall.c`) with cluster allocation, directory entry creation (`O_CREAT`), truncation (`O_TRUNC`), and multi-cluster sector writes (`sys_write`).

```text
+-----------------------------------------------------------------------------+
| EL0 User Space Verification Suites (testcow.elf & testfat.elf)              |
|   - testcow: sbrk(2MB) -> fork() -> partial write -> verifies CoW isolation |
|   - testfat: open("LAB7.TXT", O_WRONLY|O_CREAT|O_TRUNC) -> write 12KB       |
+-----------------------------------------------------------------------------+
                    |                                     |
        EL0 Store Fault (EC=0x24)               sys_openat / sys_write
                    v                                     v
+-----------------------------------+   +-------------------------------------+
| CoW Virtual Memory Subsystem      |   | Writable FAT32 & VFS Subsystem      |
|  - uvm_copy_tree() [proc.c]       |   |  - sys_openat() -> fat32_create()   |
|  - uvm_cow_fault() [vm.c]         |   |  - file_write(FD_FAT32) [file.c]    |
|  - walkaddr_write() [vm.c]        |   |  - fat32_write() [fat32.c]          |
|  - page_ref[] / kref_inc [kalloc] |   |  - alloc_cluster() / sync_dir_entry |
+-----------------------------------+   +-------------------------------------+
```

---

## 2. Track 1: Copy-on-Write (`CoW`) `fork()`

### 2.1 How It Works

1. **Reference-Counted Physical Frames (`kalloc.c`):**
   * Every 4 KB physical frame below `PHYSTOP` (`0x3B000000`) has a 16-bit reference count in `page_ref[pa >> PGSHIFT]`.
   * `kalloc()` sets `page_ref = 1`. `kref_inc(pa)` increments the count when a page is shared during `fork()`. `kfree()` decrements `page_ref`; it only poisons the frame (`0xDEADBEEF...`) and returns it to `kmem.freelist` when `page_ref` drops to `0`.
2. **Zero-Copy Page Table Cloning (`uvm_copy_tree` in `proc.c`):**
   * During `kfork()`, `uvm_copy_tree()` walks the parent's 4-level AArch64 page table (`TTBR0_EL1`).
   * For every valid Level 3 user RAM page (`pa < PHYSTOP`), if the PTE has read-write permissions (`PTE_AP_RW_ALL = 0b01 << 6`), the kernel downgrades **both** parent and child PTEs to read-only (`PTE_AP_RO_ALL = 0b11 << 6`), sets the software-defined **`PTE_COW` (`1ULL << 55`)** flag, maps the exact same `pa` in the child, calls `kref_inc(pa)`, and flushes TLBs (`arch_tlbi_vmalle1is()`).
3. **Hardware Write-Fault Resolution (`EC=0x24` in `syscall.c` & `vm.c`):**
   * When either parent or child executes a store instruction (`str`, `stp`, `strb`) to a `PTE_COW` page, the AArch64 MMU raises a synchronous **Data Abort from Lower EL (`EC = 0x24`)** with `ISS.WnR = 1` (bit 6) and the faulting virtual address in `FAR_EL1`.
   * `handle_sync_c()` invokes `uvm_cow_fault(p->pagetable, far)`:
     * **Case A (`kref_get(pa) == 1`):** The other process already copied or exited, leaving this process as the sole owner. The kernel simply clears `PTE_COW`, restores `PTE_AP_RW_ALL`, and invalidates the TLB—avoiding an unnecessary copy.
     * **Case B (`kref_get(pa) > 1`):** The page is still shared. The kernel allocates a fresh 4 KB page via `kalloc()`, copies the 4096 bytes from `P2V(pa)`, updates the faulting process's PTE to point to the new page with `PTE_AP_RW_ALL` (and `PTE_COW` cleared), invalidates the TLB, and calls `kfree(P2V(pa))` to decrement the original page's reference count.
4. **Kernel-Side Write Awareness (`walkaddr_write`):**
   * Because the kernel accesses physical RAM through `TTBR1_EL1` (`PTE_KERN_RAM`, which is always writable), `copyout_bytes()`, `file_read()`, and `pipe_read()` use `walkaddr_write()` instead of `walkaddr()`. If a destination user page is marked `PTE_COW`, `walkaddr_write()` triggers `uvm_cow_fault()` before writing, preventing kernel syscalls from mutating shared parent/child memory.

### 2.2 Step-by-Step Code Implementation

#### Step 1: Physical Page Reference Counting (`src/kernel/kalloc.h` & `src/kernel/kalloc.c`)
Add `kref_inc` and `kref_get` to `src/kernel/kalloc.h`:
```c
void kref_inc(u64 pa);
u16 kref_get(u64 pa);
```

Update `src/kernel/kalloc.c` to maintain `page_ref[]` under `kmem.lock`:
```c
#define MAX_PHYS_PAGES (PHYSTOP / PGSIZE)
static u16 page_ref[MAX_PHYS_PAGES];

void kref_inc(u64 pa)
{
    if (pa >= PHYSTOP)
        return;
    acquire(&kmem.lock);
    page_ref[pa >> PGSHIFT]++;
    release(&kmem.lock);
}

u16 kref_get(u64 pa)
{
    if (pa >= PHYSTOP)
        return 0;
    acquire(&kmem.lock);
    u16 ref = page_ref[pa >> PGSHIFT];
    release(&kmem.lock);
    return ref;
}

void kfree(void *pa)
{
    u64 addr = (u64)pa;
    if ((addr % PGSIZE) != 0 || addr < PGROUNDUP((u64)__stack_top) || addr >= P2V(PHYSTOP))
        PANIC();

    usize idx = V2P(addr) >> PGSHIFT;
    acquire(&kmem.lock);
    if (page_ref[idx] > 1)
    {
        page_ref[idx]--;
        release(&kmem.lock);
        return;
    }
    page_ref[idx] = 0;
    release(&kmem.lock);

    u64 *p = (u64 *)addr;
    for (usize i = 0; i < PGSIZE / 8; i++)
        p[i] = 0xDEADBEEFDEADBEEFULL;

    struct run *r = (struct run *)addr;
    acquire(&kmem.lock);
    r->next = kmem.freelist;
    kmem.freelist = r;
    kmem.free_pages++;
    release(&kmem.lock);
}
```
*(In `kalloc()` and `kalloc_contiguous()`, set `page_ref[...] = 1` when allocating; in `kinit()`, set `page_ref[V2P(p) >> PGSHIFT] = 1` right before calling `kfree((void *)p)`.)*

#### Step 2: `PTE_COW` & CoW Fault Handler (`src/kernel/vm.h` & `src/kernel/vm.c`)
In `src/kernel/vm.h`, define `PTE_COW` using AArch64 Stage 1 software bit 55:
```c
#define PTE_COW (1ULL << 55)

int uvm_cow_fault(pagetable_t pt, u64 va);
u64 walkaddr_write(pagetable_t pt, u64 va);
```

In `src/kernel/vm.c`, implement `uvm_cow_fault()` and `walkaddr_write()`:
```c
int uvm_cow_fault(pagetable_t pt, u64 va)
{
    if (va >= KERNBASE)
        return -1;

    u64 *pte = walk(pt, va, false);
    if (!pte || !(*pte & PTE_VALID) || !(*pte & PTE_COW))
        return -1;

    u64 pa = *pte & PTE_ADDR_MASK;
    if (pa >= PHYSTOP)
        return -1;

    u64 perm = (*pte & ~PTE_ADDR_MASK & ~PTE_COW & ~(3ULL << 6)) | PTE_AP_RW_ALL;

    if (kref_get(pa) == 1)
    {
        *pte = pa | perm;
        arch_tlbi_vmalle1is();
        return 0;
    }

    void *mem = kalloc();
    if (!mem)
        return -1;

    u64 *src = (u64 *)P2V(pa);
    u64 *dst = (u64 *)mem;
    for (usize i = 0; i < PGSIZE / 8; i++)
        dst[i] = src[i];

    if (!(*pte & PTE_UXN))
        arch_sync_icache(mem, PGSIZE);

    *pte = (V2P((u64)mem) & PTE_ADDR_MASK) | perm;
    arch_tlbi_vmalle1is();
    kfree((void *)P2V(pa));
    return 0;
}

u64 walkaddr_write(pagetable_t pt, u64 va)
{
    u64 *pte = walk(pt, va, false);
    if (!pte || !(*pte & PTE_VALID))
        return 0;

    if (*pte & PTE_COW)
    {
        if (uvm_cow_fault(pt, va) < 0)
            return 0;
        pte = walk(pt, va, false);
    }
    return (*pte & PTE_ADDR_MASK) | (va & 0xFFFULL);
}
```

#### Step 3: Share Pages in `uvm_copy_tree()` & Catch `EC=0x24` (`proc.c` & `syscall.c`)
In `src/kernel/proc.c` (`uvm_copy_tree`), replace physical page copying with read-only sharing + `kref_inc(pa)`, and call `arch_tlbi_vmalle1is()` at the end of `kfork()`:
```c
        else if (level == 3)
        {
            if (pa >= PHYSTOP)
                continue;

            u64 perm = pte & ~PTE_ADDR_MASK;
            if ((perm & (3ULL << 6)) == PTE_AP_RW_ALL)
            {
                perm = (perm & ~(3ULL << 6)) | PTE_AP_RO_ALL | PTE_COW;
                src[i] = pa | perm;
            }

            if (mappages(dst, va, PGSIZE, pa, perm) < 0)
                return -1;

            kref_inc(pa);
        }
```

In `src/kernel/syscall.c` (`handle_sync_c`), handle EL0 Data Aborts (`ec == 0x24`) on write accesses (`(esr >> 6) & 1`), and switch `copyout_bytes()` to use `walkaddr_write()`:
```c
    // EC == 0x24: Data Abort from lower EL (EL0)
    if (ec == 0x24)
    {
        u64 far = arch_get_far();
        bool is_write = ((esr >> 6) & 1) != 0;
        if (is_write && uvm_cow_fault(myproc()->pagetable, far) == 0)
        {
            return;
        }
    }
```

---

## 3. Track 2: Writable FAT32 Storage

### 3.1 How It Works

1. **FAT32 Cluster Chain Management (`fat32.c`):**
   * Each 32-bit entry in the File Allocation Table maps cluster `N` to the next cluster in the file (`2 .. 0x0FFFFFF7`), End-of-Chain (`0x0FFFFFFF`), or free (`0x00000000`). The upper 4 bits (`0xF0000000`) are reserved by the FAT32 specification and preserved on every write.
   * `alloc_cluster(prev_clus)` scans the FAT starting at cluster `2` for a free entry, marks it `0x0FFFFFFF`, zeroes all `sectors_per_cluster` data sectors on disk via `emmc_write_blocks()`, and links `prev_clus -> new_clus` across all `num_fats` FAT copies.
2. **Directory Entry Creation & Metadata Synchronization (`fat32_create` & `sync_dir_entry`):**
   * `FatFile` records `(dir_sector, dir_offset)`—the exact LBA and 32-byte slot offset of the file's `FatDirEntry` in the root directory.
   * When `open(path, O_WRONLY | O_CREAT | O_TRUNC)` is called:
     * If the file exists and `O_TRUNC` is set, `free_cluster_chain()` releases its existing clusters and resets `size = 0`.
     * If the file does not exist, `fat32_create()` scans the root directory cluster chain for an unused slot (`name[0] == 0x00` or `0xE5`), formats the 8.3 uppercase filename, sets `attr = 0x20` (Archive), and flushes the directory sector.
3. **Sector-Aligned Read-Modify-Write (`fat32_write` & `file_write`):**
   * `fat32_write()` walks the cluster chain to `offset / bytes_per_cluster`, dynamically allocating clusters as the file grows.
   * Partial-sector writes (`sec_off != 0` or `chunk < 512`) perform a read-modify-write on the 512-byte sector; full 512-byte writes overwrite the sector directly.
   * After writing, `file->size` is updated if `offset + written > file->size`, and `sync_dir_entry()` persists `fst_clus_hi`, `fst_clus_lo`, and `file_size` to disk.
   * `fat32_write()` updates the same `cur_cluster` / `cur_clus_idx` cursor used by the read path. This keeps read-after-write sequential without re-walking the FAT from `first_cluster`, matching the read-path speedup described in Lab 4.

### 3.2 Step-by-Step Code Implementation

#### Step 1: Extend `FatFile` & Open Flags (`fat32.h`, `file.h`, `ulib.h`)
In `src/kernel/fat32.h`:
```c
typedef struct
{
    bool valid;
    bool dirty;
    u32 first_cluster;
    u32 cur_cluster;      // per-file FAT cursor (read and write)
    u32 cur_clus_idx;     // cluster index of cur_cluster
    u32 size;
    u8 attr;
    char name[13];
    u32 dir_sector;
    u32 dir_offset;
} FatFile;

bool fat32_create(const char *path, bool truncate, FatFile *out);
isize fat32_write(FatFile *file, const void *src, u32 offset, u32 len);
```
In both `src/kernel/file.h` and `src/usr/ulib.h`:
```c
#define O_CREAT 0x040
#define O_TRUNC 0x200
```

#### Step 2: Implement Cluster Allocation & File Writes (`src/kernel/fat32.c`)
Key functions added to `src/kernel/fat32.c`:
* `write_fat_entry(cluster, value)`: Updates the 28-bit FAT32 cluster pointer across all FAT tables while preserving `old & 0xF0000000U`.
* `alloc_cluster(prev_clus)`: Finds a free FAT slot, marks it `0x0FFFFFFF`, zeroes its data sectors, and links `prev_clus`.
* `sync_dir_entry(file)`: Reads `file->dir_sector`, updates `fst_clus_hi`, `fst_clus_lo`, and `file_size`, and writes the sector back via `emmc_write_blocks()`.
* `fat32_create(path, truncate, out)` and `fat32_write(file, src, offset, len)`: Create/truncate directory entries and write arbitrary byte ranges across cluster boundaries.

#### Step 3: Wire `sys_openat()` & `file_write()` (`syscall.c` & `file.c`)
In `src/kernel/syscall.c` (`sys_openat`), honor `O_WRONLY`, `O_RDWR`, `O_CREAT`, and `O_TRUNC`:
```c
    else
    {
        int flags = (int)tf->regs[2];
        bool want_write = (flags & (O_WRONLY | O_RDWR)) != 0;
        if (flags & O_CREAT)
        {
            if (!fat32_create(path, (flags & O_TRUNC) != 0, &f->fat))
            {
                file_close(f);
                return -1;
            }
        }
        else
        {
            if (!fat32_open(path, &f->fat))
            {
                file_close(f);
                return -1;
            }
            if (want_write && (flags & O_TRUNC) && f->fat.first_cluster >= 2)
                fat32_create(path, true, &f->fat);
        }
        f->type = FD_FAT32;
        f->readable = (flags & O_WRONLY) == 0;
        f->writable = want_write;
    }
```

In `src/kernel/file.c` (`file_write`), add `case FD_FAT32:` copying user pages into a 512-byte kernel buffer and flushing through `fat32_write()`:
```c
    case FD_FAT32:
    {
        if (!f->writable)
            return -1;

        Proc *p = myproc();
        u8 kbuf[512];
        usize total = 0;

        while (total < len)
        {
            usize chunk = len - total;
            if (chunk > sizeof(kbuf))
                chunk = sizeof(kbuf);

            for (usize i = 0; i < chunk; i++)
            {
                u64 pa = walkaddr(p->pagetable, uva + total + i);
                if (!pa)
                    return total > 0 ? (isize)total : -1;
                kbuf[i] = *(u8 *)P2V(pa);
            }

            isize n = fat32_write(&f->fat, kbuf, f->off, (u32)chunk);
            if (n <= 0)
                return total > 0 ? (isize)total : -1;

            f->off += (u32)n;
            total += (usize)n;
            if ((usize)n < chunk)
                break;
        }
        return (isize)total;
    }
```

---

## 4. Track 3: User-Space Syscall Wrapper & Verification Tests

### 4.1 `sbrk()` User Wrapper (`src/usr/ulib.h` & `src/usr/ulib.c`)
Expose `sbrk(int incr)` on top of `SYS_brk` (`214`) so user programs can dynamically grow their heap:
```c
void *sbrk(int incr)
{
    i64 cur = syscall1(SYS_brk, 0);
    if (cur < 0)
        return (void *)-1;
    if (incr == 0)
        return (void *)cur;

    i64 next = syscall1(SYS_brk, (u64)(cur + incr));
    if (next < 0)
        return (void *)-1;
    return (void *)cur;
}
```

### 4.2 `testcow.elf` (`src/usr/testcow.c`)
1. Allocates 2 MB (512 pages) via `sbrk()` and initializes byte `0` of each page to `(i & 0xFF)`.
2. Calls `fork()` and verifies via `sysinfo()` that `freemem` drops only by the child's page-table and `kstack` overhead (~20 KB) rather than 2 MB.
3. Mutates the first 256 pages (1 MB) in the child (`0xAA`), verifying that `freemem` decreases by ~1 MB due to CoW fault allocations.
4. Waits for the child to exit and verifies that all 512 pages in the parent still hold `(i & 0xFF)` and `freemem` returns to its pre-fork baseline.

### 4.3 `testfat.elf` (`src/usr/testfat.c`)
1. Creates `"LAB7.TXT"` using `open("LAB7.TXT", O_WRONLY | O_CREAT | O_TRUNC)`.
2. Writes 24 blocks of 512 bytes (12,288 bytes total, spanning multiple FAT32 clusters) via `write()`.
3. Closes and reopens `"LAB7.TXT"` with `O_RDONLY`, reads back all 12,288 bytes, and verifies every byte against the generated pattern.
4. Persists across reboots on `sd.img` and appears in `ls` (`sys_getdents64`).

---

## 5. Build & Verification Commands

```bash
# Build kernel, user ELFs (including testcow.elf & testfat.elf), and FAT32 SD image
make clean && make

# Boot in QEMU and run verification suites inside sh
make run
```
Inside the `xv6-rpi4` shell (`sh`):
```text
$ testcow
testcow: initial freemem = 964096 KB
testcow: after 2MB alloc freemem = 962040 KB
testcow: inside child before write freemem = 962020 KB (delta = 20 KB)
testcow: child after writing 256 pages freemem = 960996 KB (copied ~1024 KB)
testcow: PASS! parent memory intact, freemem restored = 962040 KB

$ testfat
testfat: PASS! wrote and verified 12288 bytes to LAB7.TXT

$ ls
...
LAB7.TXT  (12288 bytes)
```
---

## Current Write-Path and Concurrency Notes

The writable FAT32 path in this tree has two additional fixes:

1. **4 KB staging in `file_write()`:** The original code compared the chunk size against `sizeof(kbuf)`, where `kbuf` is a `char *`. That is 8 bytes, so every `write()` became a sequence of 8-byte FAT read-modify-write operations (and leaked the staging page). `file_write()` now stages up to `PGSIZE` bytes, resolves one user translation per page with `walkaddr()`, copies with `memcpy()`, frees the page, and lets `fat32_write()` take its full-cluster multi-block fast path.
2. **Cluster-aligned BMP output:** `compositor.c` folds the 54-byte BMP header into a 16 KB buffer and flushes only at 16 KB boundaries, so every write into FAT32 starts on a 4 KB cluster boundary. This removes the partial-sector read-modify-write that occurred with 28,800-byte chunks.
3. **Filesystem serialization:** `fat32.c` now has a global `fat_lock` around every public FAT32 operation (`fat32_open`, `fat32_create`, `fat32_read`, `fat32_write`, `fat32_close`, `fat32_flush`, directory scans). `emmc_lock` alone only serialized block transfers; it did not protect the single global FAT-sector cache and allocation hint. Concurrent `SCREEN.BMP` writes and shell/`kexec` reads could evict each other's cached FAT sector and corrupt file chains. The lock is released between 4 KB chunks, so other processes still make progress.
