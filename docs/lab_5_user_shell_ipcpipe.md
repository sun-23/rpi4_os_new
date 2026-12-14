Here is a deep-dive architectural tutorial (`lab5.md`) explaining **how Lab 5 actually works under the hood**—tracing end-to-end execution paths through memory, locks, page tables, and `svc #0` traps for file descriptors, pipes, `fork`/`dup2`/`exec` pipelines, and shell execution.

---

# Lab 5 Deep Dive: How File Descriptors, Pipes, & `sh.elf` Work Under the Hood

Whereas Lab 4 gave `xv6-rpi4` isolated user address spaces (`TTBR0_EL1`) and basic UART `read`/`write` syscalls, Lab 5 introduces **resource indirection**, **inter-process synchronization**, and **Unix process composition** (`fork` + `pipe` + `dup2` + `exec` + `wait`)[cite: 20, 22, 23, 25].

This tutorial traces **how each mechanism works step-by-step** from user-space C down through the AArch64 trap boundary and kernel data structures.

---

## 1. The Three-Layer File Descriptor Indirection Model

In Unix and xv6, a user process never holds a pointer to a hardware device, FAT32 cluster, or pipe buffer directly. Instead, `read(fd, buf, len)` and `write(fd, buf, len)` traverse **three decoupled layers**:

```text
  User Space (EL0, TTBR0_EL1)                Kernel Space (EL1, TTBR1_EL1)
┌─────────────────────────────┐      ┌──────────────────────────────────────────┐
│  Process A: p->ofile[fd]    │      │  Global File Table: ftable.file[NFILE]   │
│  ┌───┬───────────────────┐  │      │  ┌────────────────────────────────────┐  │
│  │ 0 │ ──────────────────┼──┼─────►│  │ type: FD_CONSOLE, ref: 2          │  │
│  │ 1 │ ──────────────────┼──┼──┐   │  └────────────────────────────────────┘  │
│  │ 2 │ ──────────────────┼──┼──┼──►│  ┌────────────────────────────────────┐  │
│  │ 3 │ ──────────────────┼──┼──┼──►│  │ type: FD_PIPE, ref: 1, writable: 1 │──┼──► Kernel Pipe (4KB)
│  └───┴───────────────────┘  │  │   │  └────────────────────────────────────┘  │
└─────────────────────────────┘  │   │  ┌────────────────────────────────────┐  │
                                 └──►│  │ type: FD_FAT32, ref: 1, off: 512   │──┼──► FatFile (Cluster)
                                     │  └────────────────────────────────────┘  │
                                     └──────────────────────────────────────────┘
```

1. **Per-Process Descriptor Table (`Proc.ofile[NOFILE]`, `NOFILE = 32`):** Maps small integers (`0`, `1`, `2`, ...) to `File *` pointers. Because each `Proc` has its own `ofile[]` array, `fd 1` in `ls.elf` can point to a pipe while `fd 1` in `sh.elf` still points to the UART console. The table was raised from 16 to 32 so the compositor can keep 8 Wayland clients open: it uses 7 base descriptors plus 2 pipe descriptors per client (23 for a full desktop).


2. **System-Wide Open File Table (`ftable.file[NFILE]`, `NFILE = 128`):** Holds the mutable stream state—specifically the current byte offset `off` for `FD_FAT32` files, read/write permission flags (`readable`, `writable`), and a reference count `ref` protected by `ftable.lock`.


3. **Backing Resource (`FD_CONSOLE`, `FD_PIPE`, `FD_FAT32`):** Implements the actual byte transport (`file_read` / `file_write`).



### Why Reference Counting (`f->ref`) Matters

When `sh.elf` forks a child (`kfork()`), the kernel does **not** allocate new `File` structs. Instead, it copies the `File *` pointers from parent `p->ofile[fd]` to child `np->ofile[fd]` and calls `file_dup()`, incrementing `f->ref++`.

* **Shared Offsets:** If parent and child both read from the same `FD_FAT32` descriptor, they share `f->off` and advance sequentially without overwriting each other's reads.


* **Safe Pipe Lifetime:** A pipe's write end might be duplicated across `fork()` and `dup2()`, resulting in `f->ref == 3`. `pipe_close()` is only triggered when the **last** descriptor referencing that `File` closes (`--f->ref == 0`), guaranteeing `EOF` is delivered at the exact moment no writers remain.



---

## 2. How User-Kernel Memory Copies Work (`walkaddr` + `P2V`)

When a user program calls `read(fd, buf, len)` or `write(fd, buf, len)`, `buf` is a **user virtual address** (`uva`) in `TTBR0_EL1` (e.g., `0x7ffffd00` on the user stack), while the kernel executes in `TTBR1_EL1` (`0xFFFF00000008xxxx`).

Because a user buffer can span a 4 KB page boundary—and two consecutive user virtual pages (`va` and `va + 0x1000`) are rarely backed by physically contiguous RAM pages—the kernel cannot blindly add `len` to a single translated physical address. Instead, `copyin_bytes()`, `copyout_bytes()`, `file_read()`, and `file_write()` translate **per-page or per-byte**:

```c
// Translates user VA -> Physical Address -> Higher-Half Kernel VA
u64 pa = walkaddr(p->pagetable, uva + i);
if (!pa)
    return -1; // Invalid or unmapped user pointer: fail safely without kernel panic!
char ch = *(char *)P2V(pa);

```

This enforces **memory safety**: if a buggy user program passes `NULL` (`0x0`) or an unmapped pointer (`0x90000000`) to `write()`, `walkaddr()` returns `0` and the syscall cleanly returns `-1` instead of crashing EL1.

---

## 3. How Kernel Pipes Synchronize Producer & Consumer (`pipe.c`)

A pipe (`Pipe`) is a single 4 KB kernel page (`kalloc()`) containing a `Spinlock`, a `3072`-byte circular buffer (`PIPESIZE = 3072`), and two monotonic 32-bit counters: `nread` and `nwrite`.

```text
  Circular Buffer: data[0 .. 3071]  (indexed via nread % 3072 and nwrite % 3072)

  ──► nread (consumer cursor)          ──► nwrite (producer cursor)
  ┌─────────┬──────────────────────────┬──────────────────────────────────┐
  │  empty  │   unread bytes in pipe   │        free space available      │
  └─────────┴──────────────────────────┴──────────────────────────────────┘
            ◄── (nwrite - nread) B ───►◄── PIPESIZE - (nwrite - nread) ──►

```

### Why Monotonic Counters (`nread`, `nwrite`) Avoid Ambiguity

In a ring buffer where head and tail indices wrap modulo `PIPESIZE`, `head == tail` is ambiguous (is the buffer completely empty or completely full?). Storing **unwrapped** byte counts `nread` and `nwrite` solves this cleanly:

* **Empty condition:** `nread == nwrite` (`0` unread bytes).


* **Full condition:** `nwrite == nread + PIPESIZE` (`3072` unread bytes).


* **Array indexing:** `data[nread % PIPESIZE]` and `data[nwrite % PIPESIZE]`.



### Avoiding the Lost-Wakeup Problem with `sleep(chan, &pi->lock)`

Consider two cores running `ls | cat` concurrently: Core 1 runs `cat` (`pipe_read`) and Core 2 runs `ls` (`pipe_write`).

1. Core 1 acquires `pi->lock` and sees `pi->nread == pi->nwrite && pi->writeopen` (pipe is empty, `ls` is still running).


2. Core 1 calls `sleep(&pi->nread, &pi->lock)`. Inside `sleep()`, the kernel acquires `p->lock` **before** releasing `pi->lock`, then marks `cat` as `SLEEPING` on channel `&pi->nread` and switches to the scheduler.


3. Because `pi->lock` was held continuously until `cat` was safely marked `SLEEPING`, Core 2 (`ls`) cannot acquire `pi->lock`, write bytes, and call `wakeup(&pi->nread)` *in between* Core 1 checking the condition and going to sleep.


4. When `ls` writes bytes into `pi->data[]` and calls `wakeup(&pi->nread)`, `cat` transitions back to `RUNNABLE`, re-acquires `pi->lock` inside `sleep()`, drains the buffer, wakes any full writer (`wakeup(&pi->nwrite)`), and returns to EL0.


5. When `ls` finishes and exits, `kthread_exit()` closes `fd 1` $\rightarrow$ `file_close()` $\rightarrow$ `pipe_close(pi, true)`, setting `pi->writeopen = false` and calling `wakeup(&pi->nread)`. `cat` wakes up, sees `nread == nwrite && !writeopen`, and returns `0` (`EOF`).



---

## 4. How `sh.elf` Executes a Pipeline (`ls | cat`) Step-by-Step

When you type `ls | cat` at the `$ ` prompt, here is the exact sequence of syscalls and descriptor manipulations that occurs:

1. **Shell Parses `|` and Creates a Pipe:**
`sh.elf` finds `'|'`, splits the string into `"ls"` and `"cat"`, and calls `pipe(pfd)` (`SYS_pipe2`). Suppose `sh.elf` gets `pfd[0] = 3` (read end) and `pfd[1] = 4` (write end).


2. **Shell Forks Left Child (`ls`):**
* `sh.elf` calls `fork()` (`SYS_fork`). The child inherits `fd 0, 1, 2` (UART) plus `fd 3` and `fd 4` (pipe).


* The child calls `dup2(4, 1)` (`SYS_dup3`), closing its UART `fd 1` and pointing `fd 1` (`stdout`) to the pipe's write end.


* The child closes `fd 3` and `fd 4` (keeping `fd 1` open on the pipe write end) and calls `exec("/LS.ELF", ["ls", NULL])`.


* `ls.elf` opens `"/"`, calls `getdents()`, and writes directory lines to `fd 1`—which transparently flows into the kernel `Pipe` buffer.




3. **Shell Forks Right Child (`cat`):**
* `sh.elf` calls `fork()` a second time.


* The second child calls `dup2(3, 0)` (`SYS_dup3`), closing its UART `fd 0` (`stdin`) and pointing `fd 0` to the pipe's read end.


* The second child closes `fd 3` and `fd 4` and calls `exec("/CAT.ELF", ["cat", NULL])`.


* With `argc < 2`, `cat.elf` loops calling `read(0, buf, 256)` and `write(1, buf, n)`, reading from the pipe and printing to UART0.




4. **Parent Shell Closes Both Pipe Ends & Waits:**
* **Crucial step:** `sh.elf` immediately executes `close(3); close(4);` in the parent before calling `wait(0)` twice. If the parent forgot to close `fd 4`, `pi->writeopen` would remain `true` even after `ls.elf` exited, and `cat.elf` would hang forever waiting for `EOF`!





---

## 5. How Process Supervision (`init.elf`) & Background Jobs (`&`) Work

### Self-Healing Shell Loop (`init.elf`)

PID 1 (`/INIT.ELF`) acts as the system's process supervisor:

* `init.elf` loops forever: `fork()` $\rightarrow$ child calls `exec("/SH.ELF")`, while parent `init` blocks in `wait(&status)`.


* Inside `kthread_exit()`, if any parent process exits while still having running background children, the kernel reparents those orphaned children to `procs[0]` (`init`).


* When you type `exit` in `sh.elf`, `sh` exits with status `0`, `init`'s `wait()` returns, and `init` immediately forks a fresh shell session.



### Background Execution (`cmd &`)

When `run_cmd()` detects a trailing `&`, it sets `background = true`, strips `&`, forks and execs the child normally, prints `[bg pid %d]`, and **skips the `wait()` loop** so the `$ ` prompt returns immediately while the child continues running on another Cortex-A72 core.









# Lab 5: Unified File Descriptors, Kernel Pipes (`pipe2`), `dup3`, & Interactive EL0 Shell (`sh.elf`)

Lab 5 builds a POSIX/xv6-style Virtual File System (VFS) descriptor layer, lock-synchronized kernel ring-buffer pipes, file descriptor duplication, directory enumeration, and an interactive user-space shell (`sh.elf`) with pipelines (`|`), input redirection (`<`), background jobs (`&`), and external utilities (`ls.elf`, `cat.elf`)[cite: 20, 21, 22, 23, 25, 27].

---

## 1. Unified File Descriptor Table (`file.h` & `file.c`)

In Lab 4, `SYS_read` and `SYS_write` talked directly to PL011 UART0. Lab 5 introduces a unified `File` abstraction (`NFILE = 128` system-wide open file descriptions) and a per-process descriptor table `File *ofile[NOFILE]` (`NOFILE = 32`) so `read()` and `write()` operate polymorphically across consoles, pipes, and FAT32 files[cite: 20, 21]:

| `FileType` | Backing Resource | `file_read()` Behavior | `file_write()` Behavior |
| :--- | :--- | :--- | :--- |
| `FD_CONSOLE` | PL011 UART0 (`P2V(0xFE201000)`) | Yields via `yield()` while `UART0_FR` RXFE (`bit 4`) is set, then reads 1 byte into `P2V(walkaddr(...))` | Translates user bytes via `P2V(walkaddr(...))` and transmits via `uart_putc()` |
| `FD_PIPE` | Kernel `Pipe` ring buffer | Delegates to `pipe_read()` (sleeps when empty while writers exist) | Delegates to `pipe_write()` (sleeps when full while readers exist) |
| `FD_FAT32` | `FatFile` + `u32 off` cursor | Streams `PGSIZE` chunks via `fat32_read()` into user pages and advances `f->off` (rejects `is_dir`). `fat32_read()` reads whole sectors of a 4 KB cluster with one multi-block SDHCI command and resumes forward reads from the `FatFile` cluster cursor (`cur_cluster` / `cur_clus_idx`). | Returns `-1` (read-only mount; Lab 7 Option C adds the write path) |

### Reference Counting Across `fork()`, `dup3()`, and `exit()`
* **Standard I/O Setup (`console_init_stdio()`):** Before PID 1 executes `/INIT.ELF`, `fd 0` (readable), `fd 1` (writable), and `fd 2` (writable) are bound to `FD_CONSOLE` entries.
* **Inheritance (`kfork()`):** Loops over `0 .. NOFILE - 1` and increments `f->ref` via `file_dup(p->ofile[fd])` so child processes share file offsets and pipe endpoints with their parent[cite: 20].
* **Descriptor Redirection (`sys_dup3`):** Closes `p->ofile[newfd]` if already open, increments `ref` on `p->ofile[oldfd]`, and installs it at `newfd` (`0` for `<` stdin redirection, `1` for `|` stdout redirection)[cite: 23, 25].
* **Automatic Cleanup (`kthread_exit()`):** Closes every non-null `p->ofile[fd]` via `file_close()` before entering `ZOMBIE`, ensuring pipe readers immediately observe `EOF` when all writer processes exit[cite: 20, 22].

---

## 2. Kernel Ring-Buffer Pipes (`pipe.h` & `pipe.c`)

A pipe allocates one 4 KB page via `kalloc()` holding a `Spinlock`, a `3072`-byte circular buffer (`PIPESIZE = 3072`), monotonic counters `nread` and `nwrite`, and open flags `readopen` / `writeopen`[cite: 22]:

```c
struct pipe {
    Spinlock lock;
    char data[PIPESIZE];
    u32 nread;      // Total bytes consumed
    u32 nwrite;     // Total bytes produced
    bool readopen;  // Read end still open
    bool writeopen; // Write end still open
};

```

### Producer-Consumer Synchronization (`pipe_write` & `pipe_read`)

1. **Flow Control (`pipe_write`):** Acquires `pi->lock`. Whenever `pi->nwrite == pi->nread + PIPESIZE` (buffer full), the writer wakes any sleeping reader (`wakeup(&pi->nread)`) and atomically sleeps on `&pi->nwrite` (`sleep(&pi->nwrite, &pi->lock)`). If `pi->readopen` becomes `false` (`EPIPE`) or `p->killed` is set, it aborts and returns `-1`.


2. **Blocking & EOF (`pipe_read`):** While `pi->nread == pi->nwrite && pi->writeopen`, the reader sleeps on `&pi->nread`. Once data arrives—or `pi->writeopen` flips to `false`—it copies up to `len` bytes into `P2V(walkaddr(p->pagetable, uva + i))`, wakes blocked writers (`wakeup(&pi->nwrite)`), and returns the byte count (`0` on EOF).


3. **Deallocation (`pipe_close`):** Marks the respective endpoint closed, wakes the opposite wait channel so neither side can deadlock, and calls `kfree(pi)` only after **both** `readopen` and `writeopen` are `false`.



---

## 3. FAT32 Directory Enumeration & Expanded Syscall ABI (`fat32.c`, `syscall.c`)

### Directory Listing (`fat32_read_root_entries` & `SYS_getdents64`)

* **`fat32_read_root_entries()` (`src/kernel/fat32.c`):** Walks the root cluster chain starting at `fs.root_cluster`, skips free (`0xE5`) and VFAT long-filename (`attr == 0x0F`) slots, trims trailing spaces from 8.3 names into `"NAME.EXT"`, and fills `FatDirInfo` structs (`name[16]`, `size`, `attr`).


* **`sys_getdents64()` (`src/kernel/syscall.c`):** Validates that `fd` refers to an open `is_dir` descriptor (`open("/", O_RDONLY)`), tracks completion via `f->off` so a second call returns `0` (EOF), and copies `FatDirInfo` records to user space with `copyout_bytes()`.



### Complete Lab 5 Syscall Table (`src/kernel/syscall.h`)

| Syscall | Number (`x8`) | Arguments (`x0`–`x2`) | Kernel Behavior |
| --- | --- | --- | --- |
| `SYS_dup3` | `24` | `oldfd, newfd, flags` | Duplicates `oldfd` onto `newfd`, closing any prior file at `newfd` |
| `SYS_openat` | `56` | `dirfd, path_uva, flags` | Opens `"/"` / `"."` as `is_dir` or opens an 8.3 file via `fat32_open()` |
| `SYS_close` | `57` | `fd` | Decrements `File` reference count and clears `p->ofile[fd]` |
| `SYS_pipe2` | `59` | `fds_uva, flags` | Allocates a `Pipe` + two `File` descriptors and writes `{fd0, fd1}` to user memory |
| `SYS_getdents64` | `61` | `fd, buf_uva, max` | Copies up to `max` `FatDirInfo` entries from the root directory to user space |
| `SYS_read` | `63` | `fd, buf_uva, len` | Dispatches to `file_read(p->ofile[fd], ...)` |
| `SYS_write` | `64` | `fd, buf_uva, len` | Dispatches to `file_write(p->ofile[fd], ...)` |
| `SYS_exit` | `93` | `status` | Closes all open `ofile` descriptors and exits via `kthread_exit()` |
| `SYS_getpid` | `172` | — | Returns `myproc()->pid` |
| `SYS_brk` | `214` | `new_sz` | Expands user heap pages (`PTE_USER_RW`) |
| `SYS_fork` | `220` | — | Clones user page table (`uvm_copy_tree`) and duplicates `ofile[]` |
| `SYS_execve` | `221` | `path_uva, argv_uva` | Copies `path` and up to 15 `argv` strings from user memory and invokes `kexec()` |
| `SYS_wait4` | `260` | `status_uva` | Reaps a `ZOMBIE` child and copies exit status to `status_uva` |
| `SYS_sysinfo` | `400` | `info_uva` | Reports `freemem` (`kfree_pages_count() * PGSIZE`), active `nproc`, and `uptime` (ms)

 |

---

## 4. User-Space Runtime (`ulib`) & Interactive Shell (`sh.elf`)

### Freestanding User Library (`src/usr/ulib.h` & `src/usr/ulib.c`)

* Issues AArch64 Linux-ABI `svc #0` traps with syscall number in `x8` and arguments in `x0`–`x2`.


* Implements formatted `printf()` supporting left/right field width alignment (`%-14s` used by `ls.elf`) and 32/64-bit integer specifiers (`%d`, `%u`, `%x`, `%lu`, `%llu`, `%lx`).



### Special Characters and Caps Lock

`wl_font.h` renders `$ % & * + # @ !` and other punctuation. `usbhid.c` emits Shift-mapped ASCII for those characters, and Caps Lock is tracked as a toggle key (HID usage `0x39`), so letters use `Shift XOR Caps Lock` while digits/punctuation use Shift only.

### Process Supervision (`src/usr/init.c`) & Shell Execution (`src/usr/sh.c`)

1. **Supervisor Loop (`init.elf`):** PID 1 forks a child to `exec("/SH.ELF")`, waits for it via `wait(&status)`, and automatically respawns `/SH.ELF` if the user runs `exit`.


2. **Line Editing (`readline`):** Reads characters from `fd 0`, echoes printable characters to `fd 1`, and handles Backspace/DEL (`0x7F` / `0x08`). Left/Right/Home/End/Delete are received from the terminal as ANSI sequences (`ESC [ D/C/H/F/3~`), so the cursor can move inside the line and insert/delete characters instead of only editing at the end. `wl_term` translates focused raw HID arrow keys (`WL_EVT_RAWKEY`) into those sequences.


3. **Pipelines (`left | right`):** Splits on `|`, creates a kernel pipe via `pipe(pfd)`, forks a left child with `dup2(pfd[1], 1)` (`stdout` $\rightarrow$ pipe write end) and a right child with `dup2(pfd[0], 0)` (`stdin` $\rightarrow$ pipe read end), closes both pipe descriptors in the parent shell, and waits for both children.


4. **Input Redirection (`cmd < file`) & Background Jobs (`cmd &`):** Parses `< infile` in the child before `exec()` by opening `infile` and calling `dup2(fd, 0)`, and skips `wait()` in the shell when a trailing `&` is present (printing `[bg pid %d]`).


5. **Built-ins & External Binaries:** Handles `help`, `echo`, `pwd`, `cd`, `mkdir`, `rm`, `cp`, `ps`, `top`, `mem`, `doom`, and `exit` in-process, while resolving external commands (`ls`, `cat`, `tone`) to uppercase 8.3 paths (`/LS.ELF`, `/CAT.ELF`, `/TONE.ELF`) on FAT32. `ps`/`top` use `SYS_procinfo` (PID, state, memory, name).

6. **Directories and Path Traversal:** `fat32.c` resolves multi-component paths by walking directory clusters (`resolve_dir_locked`), supports `.`/`..`, and creates/opens files and directories in any existing directory. Each `Proc` has a `cwd[64]`; `SYS_chdir`/`SYS_getcwd` maintain it, and `open` resolves relative paths against it. `ls` opens `.` and `SYS_getdents64` enumerates the directory represented by the file handle (`File.path`). Verified with nested `foo/bar`, `cd foo/bar`, relative `cp`, and `cd /`.

External command lookup now tries the cwd first and then falls back to the system binary directory (`/`). For example, `cp tone.elf /foo/t2.elf`, then `cd foo`, then `t2.elf` executes `/foo/t2.elf`; running `ls` or `tone` from `/foo` still finds `/LS.ELF` and `/TONE.ELF`. Commands containing a slash are resolved relative to the cwd, and `cmd` without an extension gets `.ELF` appended.



---

## 5. Build & Verification (`make run`)

1. **Compile kernel, user ELFs (`init`, `sh`, `ls`, `cat`), and FAT32 `sd.img`:**
```bash
make kernel build/sd.img

```


2. **Run in 4-core QEMU (`-M raspi4b -smp 4`):**
```bash
make run

```


Expected interactive session verifying directory listing, pipe IPC (`ls | cat`), `sysinfo` telemetry (`mem`), and `init` shell respawning:
```text
[init] xv6-rpi4 PID 1 starting interactive shell...
xv6-rpi4 shell (type 'help' for commands)
$ help
Built-ins: help, echo, ps, mem, exit | External: ls, cat <file> | Pipes: cmd1 | cmd2 | Bg: &
$ ls
INIT.ELF        85704 bytes
SH.ELF          92416 bytes
LS.ELF          85600 bytes
CAT.ELF         86504 bytes
$ ls | cat
INIT.ELF        85704 bytes
SH.ELF          92416 bytes
LS.ELF          85600 bytes
CAT.ELF         86504 bytes
$ echo hello rpi4
hello rpi4
$ mem
procs: 2 | free mem: 941 MB (963692 KB) | uptime: 24406 ms
$ exit
[init] shell exited (status=0), restarting...
xv6-rpi4 shell (type 'help' for commands)
$ 

```





Let me know when you are ready to start **Lab 6** (Option A: `/dev/fb0` + `SYS_mmap` userspace graphics, or Option B: BCM2711 PCIe Root Complex + VL805 xHCI USB 3.0 keyboard/mouse driver)!