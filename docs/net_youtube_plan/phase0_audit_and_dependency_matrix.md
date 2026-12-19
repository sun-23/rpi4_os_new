# Phase 0 — OS Audit, Engine Evaluation & Dependency Matrix

This document audits the current capabilities of `rpi4_os_new` against the requirements for HTTPS networking, standalone media playback, and a YouTube-capable browser engine.

---

## 1. Current OS Capabilities Audit

### 1.1 CPU Execution Mode, MMU, Virtual Memory & Allocation
- **CPU & SMP ([boot.S](file:///c:/Users/twins/OneDrive/%E0%B9%80%E0%B8%94%E0%B8%AA%E0%B8%81%E0%B9%8C%E0%B8%97%E0%B9%87%E0%B8%AD%E0%B8%9B/rpi4_os_new/src/kernel/boot.S), [smp.c](file:///c:/Users/twins/OneDrive/%E0%B9%80%E0%B8%94%E0%B8%AA%E0%B8%81%E0%B9%8C%E0%B8%97%E0%B9%87%E0%B8%AD%E0%B8%9B/rpi4_os_new/src/kernel/smp.c)):**
  - Drops from EL2 to EL1 at boot; user programs run in **EL0t** (AArch64).
  - **4-core SMP** (`NCPU = 4`) brought up via BCM2711 spin-table (`0xE0..0xF0`).
  - FP/SIMD is enabled in `cpacr_el1` (`3 << 20`), though the kernel itself compiles with `-mgeneral-regs-only`.
- **MMU & Virtual Memory ([vm.c](file:///c:/Users/twins/OneDrive/%E0%B9%80%E0%B8%94%E0%B8%AA%E0%B8%81%E0%B9%8C%E0%B8%97%E0%B9%87%E0%B8%AD%E0%B8%9B/rpi4_os_new/src/kernel/vm.c), [vm.h](file:///c:/Users/twins/OneDrive/%E0%B9%80%E0%B8%94%E0%B8%AA%E0%B8%81%E0%B9%8C%E0%B8%97%E0%B9%87%E0%B8%AD%E0%B8%9B/rpi4_os_new/src/kernel/vm.h), [shm.c](file:///c:/Users/twins/OneDrive/%E0%B9%80%E0%B8%94%E0%B8%AA%E0%B8%81%E0%B9%8C%E0%B8%97%E0%B9%87%E0%B8%AD%E0%B8%9B/rpi4_os_new/src/kernel/shm.c)):**
  - 4-level 4 KB granule page tables (`PGSIZE = 4096`), 48-bit VA (`TTBR0_EL1` user, `TTBR1_EL1` kernel).
  - **Copy-on-Write (COW)** `fork()` implemented via `PTE_COW` and `page_ref[]`.
  - User space has `SYS_brk` (grows `p->sz` upward; shrinking does not unmap/free), fixed `USER_MMAP_BASE = 0x40000000` (only `/dev/fb0`), SHM slots (`MAX_SHM_REGIONS = 16`, max 2 MiB/region), and fixed 128 KB user stack at `USER_STACK_TOP = 0x80000000`.
  - **Missing:** General/anonymous `mmap()`, `munmap()`, `mprotect()`, `sbrk` shrinking/freeing.
- **Physical Allocator ([kalloc.c](file:///c:/Users/twins/OneDrive/%E0%B9%80%E0%B8%94%E0%B8%AA%E0%B8%81%E0%B9%8C%E0%B8%97%E0%B9%87%E0%B8%AD%E0%B8%9B/rpi4_os_new/src/kernel/kalloc.c)):**
  - `PHYSTOP = 0x3B000000` (944 MB) tracked in `page_ref[]`. Supports `kalloc()`, `kfree()`, `kalloc_contiguous()`, and `kalloc_dma()` (non-cacheable). No kernel slab/`kmalloc`.

### 1.2 Processes, Threads, Synchronization & Timers
- **Processes ([proc.c](file:///c:/Users/twins/OneDrive/%E0%B9%80%E0%B8%94%E0%B8%AA%E0%B8%81%E0%B9%8C%E0%B8%97%E0%B9%87%E0%B8%AD%E0%B8%9B/rpi4_os_new/src/kernel/proc.c), [proc.h](file:///c:/Users/twins/OneDrive/%E0%B9%80%E0%B8%94%E0%B8%AA%E0%B8%81%E0%B9%8C%E0%B8%97%E0%B9%87%E0%B8%AD%E0%B8%9B/rpi4_os_new/src/kernel/proc.h)):**
  - Static table of `NPROC = 64` processes; `fork`, `execve`, `wait4` (`WNOHANG`), `exit`, `getpid`, `yield`.
- **Threads & TLS:**
  - Kernel threads exist (`kthread_create()`), but **user-space threads do not exist** (no `clone`, no `pthread`, no `tpidr_el0` save/restore in `Trapframe`/`Context`).
- **Synchronization ([spinlock.c](file:///c:/Users/twins/OneDrive/%E0%B9%80%E0%B8%94%E0%B8%AA%E0%B8%81%E0%B9%8C%E0%B8%97%E0%B9%87%E0%B8%AD%E0%B8%9B/rpi4_os_new/src/kernel/spinlock.c)):**
  - Kernel-only `Spinlock` + `sleep()`/`wakeup()`. **No user-space mutexes, condvars, semaphores, or `futex`.**
- **Timers & Wall-Clock Time ([gic.c](file:///c:/Users/twins/OneDrive/%E0%B9%80%E0%B8%94%E0%B8%AA%E0%B8%81%E0%B9%8C%E0%B8%97%E0%B9%87%E0%B8%AD%E0%B8%9B/rpi4_os_new/src/kernel/gic.c), [syscall.c](file:///c:/Users/twins/OneDrive/%E0%B9%80%E0%B8%94%E0%B8%AA%E0%B8%81%E0%B9%8C%E0%B8%97%E0%B9%87%E0%B8%AD%E0%B8%9B/rpi4_os_new/src/kernel/syscall.c)):**
  - ARM Generic Physical Timer runs at **100 Hz** (`timer_init(100)`).
  - `SYS_sysinfo` provides millisecond uptime via `cntpct_el0 / cntfrq_el0`.
  - **Missing:** `nanosleep` (user `usleep` busy-waits on `SYS_sysinfo` + `yield()`), `clock_gettime`, wall-clock time / RTC / NTP.

### 1.3 Toolchain, C/C++ Runtime & Syscalls
- **Toolchain ([makefile](file:///c:/Users/twins/OneDrive/%E0%B9%80%E0%B8%94%E0%B8%AA%E0%B8%81%E0%B9%8C%E0%B8%97%E0%B9%87%E0%B8%AD%E0%B8%9B/rpi4_os_new/makefile)):**
  - `aarch64-elf-*` or `aarch64-linux-gnu-*` C/ASM toolchain (`-ffreestanding -nostdlib -nostartfiles -mcpu=cortex-a72`).
  - User programs allow FP/SIMD and unaligned access (except `DOOM.ELF` which uses `-mgeneral-regs-only`).
  - **No C++ compiler, `libstdc++`/`libc++`, exceptions, or RTTI.**
- **C Runtime ([src/usr/libc/libc.c](file:///c:/Users/twins/OneDrive/%E0%B9%80%E0%B8%94%E0%B8%AA%E0%B8%81%E0%B9%8C%E0%B8%97%E0%B9%87%E0%B8%AD%E0%B8%9B/rpi4_os_new/src/usr/libc/libc.c), [os_lib.c](file:///c:/Users/twins/OneDrive/%E0%B9%80%E0%B8%94%E0%B8%AA%E0%B8%81%E0%B9%8C%E0%B8%97%E0%B9%87%E0%B8%AD%E0%B8%9B/rpi4_os_new/src/usr/os_lib.c)):**
  - Provides basic `malloc`/`free` (over `sbrk`), `stdio` (`fopen`/`fread`/`fwrite`/`printf`/`snprintf` without `%f`), `string.h`, `ctype.h`, `fabs`/`sqrt`, and `errno` (not populated by syscall wrappers).
  - **Missing:** `setjmp`/`longjmp`, `pthread.h`, `signal.h`, `poll.h`/`sys/select.h`, `sys/socket.h`, `strtol`/`strtoul`, `bsearch`, `atexit`, `stat` (stubbed to `ENOENT`), `remove`/`rename` (stubbed to `EINVAL`).
- **Syscalls ([syscall.h](file:///c:/Users/twins/OneDrive/%E0%B9%80%E0%B8%94%E0%B8%AA%E0%B8%81%E0%B9%8C%E0%B8%97%E0%B9%87%E0%B8%AD%E0%B8%9B/rpi4_os_new/src/kernel/syscall.h), [os_syscalls.h](file:///c:/Users/twins/OneDrive/%E0%B9%80%E0%B8%94%E0%B8%AA%E0%B8%81%E0%B9%8C%E0%B8%97%E0%B9%87%E0%B8%AD%E0%B8%9B/rpi4_os_new/src/usr/os_syscalls.h)):**
  - 36 syscalls total (file/pipe I/O, process, SHM/FB, power, and 6 custom `SYS_net_*` syscalls).
  - **Missing:** `mmap` (anonymous), `munmap`, `mprotect`, `clone`, `futex`, `poll`/`select`/`epoll`, `nanosleep`, `clock_gettime`, `getrandom`, `stat`/`fstat`, `kill`/signals, BSD sockets.

### 1.4 Filesystem & Persistent Storage
- **Block & FS ([emmc.c](file:///c:/Users/twins/OneDrive/%E0%B9%80%E0%B8%94%E0%B8%AA%E0%B8%81%E0%B9%8C%E0%B8%97%E0%B9%87%E0%B8%AD%E0%B8%9B/rpi4_os_new/src/kernel/emmc.c), [fat32.c](file:///c:/Users/twins/OneDrive/%E0%B9%80%E0%B8%94%E0%B8%AA%E0%B8%81%E0%B9%8C%E0%B8%97%E0%B9%87%E0%B8%AD%E0%B8%9B/rpi4_os_new/src/kernel/fat32.c), [file.c](file:///c:/Users/twins/OneDrive/%E0%B9%80%E0%B8%94%E0%B8%AA%E0%B8%81%E0%B9%8C%E0%B8%97%E0%B9%87%E0%B8%AD%E0%B8%9B/rpi4_os_new/src/kernel/file.c), [pipe.c](file:///c:/Users/twins/OneDrive/%E0%B9%80%E0%B8%94%E0%B8%AA%E0%B8%81%E0%B9%8C%E0%B8%97%E0%B9%87%E0%B8%AD%E0%B8%9B/rpi4_os_new/src/kernel/pipe.c)):**
  - EMMC2/SDIO with ADMA2 DMA + PIO fallback; FAT32 read/write/create/unlink/mkdir/lseek.
  - Limits: `NOFILE = 32` per process, `NFILE = 128` system-wide, **8.3 filenames only** (no LFN), **64-byte max path**, no `rename`/`rmdir`/`ftruncate`, `O_NONBLOCK` only on pipe-read/console/kbd0/mouse0.

### 1.5 Networking, DNS & Sockets
- **NIC & Stack ([genet.c](file:///c:/Users/twins/OneDrive/%E0%B9%80%E0%B8%94%E0%B8%AA%E0%B8%81%E0%B9%8C%E0%B8%97%E0%B9%87%E0%B8%AD%E0%B8%9B/rpi4_os_new/src/kernel/genet.c), [net.c](file:///c:/Users/twins/OneDrive/%E0%B9%80%E0%B8%94%E0%B8%AA%E0%B8%81%E0%B9%8C%E0%B8%97%E0%B9%87%E0%B8%AD%E0%B8%9B/rpi4_os_new/src/kernel/net.c), [wl_browser.c](file:///c:/Users/twins/OneDrive/%E0%B9%80%E0%B8%94%E0%B8%AA%E0%B8%81%E0%B9%8C%E0%B8%97%E0%B9%87%E0%B8%AD%E0%B8%9B/rpi4_os_new/src/usr/wl_browser.c)):**
  - Polled BCM2711 GENET v5 Ethernet.
  - ARP, IPv4 (no fragment reassembly), ICMP ping, DHCP, UDP (hardcoded to DHCP port 68 and DNS port 53), DNS A-record lookup.
  - **TCP & HTTP:** Single static client TCP connection (`TCP_RX_SIZE = 65536`, drops out-of-order segments, no retransmission timers after SYN). `SYS_net_http` performs blocking HTTP/1.0 `GET` into a 64 KB buffer; `https://` is rejected.
  - **Missing:** POSIX sockets, concurrent TCP connections, TLS/HTTPS, cryptographic RNG (`/dev/urandom` / hardware RNG).

### 1.6 Graphics, Input & Audio
- **Graphics ([fb.c](file:///c:/Users/twins/OneDrive/%E0%B9%80%E0%B8%94%E0%B8%AA%E0%B8%81%E0%B9%8C%E0%B8%97%E0%B9%87%E0%B8%AD%E0%B8%9B/rpi4_os_new/src/kernel/fb.c), [compositor.c](file:///c:/Users/twins/OneDrive/%E0%B9%80%E0%B8%94%E0%B8%AA%E0%B8%81%E0%B9%8C%E0%B8%97%E0%B9%87%E0%B8%AD%E0%B8%9B/rpi4_os_new/src/usr/compositor.c)):**
  - 1920×1080×32-bit (`0xAARRGGBB`) double-buffered framebuffer via VideoCore mailbox, SHM client surfaces (`WL_REQ_COMMIT`), CPU-rendered 5×7 bitmap fonts. **No VC4/V3D/DRM hardware acceleration.**
- **Input ([xhci.c](file:///c:/Users/twins/OneDrive/%E0%B9%80%E0%B8%94%E0%B8%AA%E0%B8%81%E0%B9%8C%E0%B8%97%E0%B9%87%E0%B8%AD%E0%B8%9B/rpi4_os_new/src/kernel/xhci.c), [usbhid.c](file:///c:/Users/twins/OneDrive/%E0%B9%80%E0%B8%94%E0%B8%AA%E0%B8%81%E0%B9%8C%E0%B8%97%E0%B9%87%E0%B8%AD%E0%B8%9B/rpi4_os_new/src/kernel/usbhid.c)):**
  - USB HID Boot keyboard & mouse + UART console, exposed via `/dev/kbd0`, `/dev/mouse0`, `/dev/console` (`O_NONBLOCK` supported) and forwarded by `compositor.c`.
- **Audio ([audio.c](file:///c:/Users/twins/OneDrive/%E0%B9%80%E0%B8%94%E0%B8%AA%E0%B8%81%E0%B9%8C%E0%B8%97%E0%B9%87%E0%B8%AD%E0%B8%9B/rpi4_os_new/src/kernel/audio.c), [usb_audio.c](file:///c:/Users/twins/OneDrive/%E0%B9%80%E0%B8%94%E0%B8%AA%E0%B8%81%E0%B9%8C%E0%B8%97%E0%B9%87%E0%B8%AD%E0%B8%9B/rpi4_os_new/src/kernel/usb_audio.c), [pwm_audio.c](file:///c:/Users/twins/OneDrive/%E0%B9%80%E0%B8%94%E0%B8%AA%E0%B8%81%E0%B9%8C%E0%B8%97%E0%B9%87%E0%B8%AD%E0%B8%9B/rpi4_os_new/src/kernel/pwm_audio.c)):**
  - `/dev/audio` (`O_WRONLY`), fixed **48 kHz, S16_LE, stereo**, 64 KB ring buffer, non-blocking short writes, USB UAC 1.0 Isochronous OUT or BCM2711 PWM1. (Note: `/dev/sb` from `todo.txt` does not exist yet.)

---

## 2. Browser Engine Evaluation

| Engine | Language / Build | Minimum OS Primitives Required | Feasibility on `rpi4_os_new` |
| :--- | :--- | :--- | :--- |
| **Chromium (Blink + V8)** | C++20, GN/Ninja | Full `libc++`, `pthread` + futex + TLS, `mmap`/`mprotect` (V8 JIT/PartitionAlloc), multi-process IPC, POSIX sockets + `epoll`, Skia, BoringSSL, FFmpeg, ICU | **Impractical** without first building a near-complete Linux/POSIX compatibility layer. |
| **WebKit (WPE / WebKitGTK)** | C++20, CMake | `libstdc++`/`libc++`, `pthread` + condvars + TLS, `mmap`/`mprotect` (JSC), POSIX sockets + `poll`, GLib/ICU/Cairo/FreeType/HarfBuzz, GStreamer or FFmpeg, TLS | **Very high effort.** Smaller than Chromium in single-process WPE mode, but still requires a full C++ runtime, threading, `mmap`/`mprotect`, and POSIX sockets. |
| **Lightweight (NetSurf + Duktape)** | C99, Make | C89/C99 libc, sockets, TLS, basic framebuffer | **Porting is feasible, but fails YouTube:** lacks modern ES6+ JS, CSS Grid/Flexbox, DOM/Web APIs, and MSE. |

---

## 3. Dependency Matrix

| Capability | Status | Category | Notes |
| :--- | :--- | :--- | :--- |
| Boot, EL0/EL1, 4-core SMP, 4 KB MMU | Ready | **Reuse** | `boot.S`, `smp.c`, `vm.c`, `kalloc.c` |
| Framebuffer, SHM surfaces, Compositor | Ready | **Reuse** | `fb.c`, `shm.c`, `compositor.c` (CPU blitting) |
| USB HID Keyboard/Mouse & `/dev/audio` | Ready | **Reuse** | `usbhid.c`, `audio.c` (48 kHz S16_LE stereo) |
| Ethernet NIC, ARP, IPv4, DHCP, DNS | Partial | **Reuse + Extend** | `genet.c`, `net.c` exist; need multi-socket & TCP fixes |
| TLS 1.2 / 1.3 & X.509 verification | Missing | **Port** | e.g., **Mbed TLS** (C99, freestanding-friendly) |
| Media demuxer & H.264/AAC decoders | Missing | **Port** | e.g., **FFmpeg** (`libavformat`/`libavcodec`) or `minimp4` + software H.264/AAC |
| Browser Engine (WebKit / Chromium) | Missing | **Port (Deferred)** | Blocked on C++, `pthread`, `mmap`/`mprotect`, POSIX sockets |
| Cryptographic RNG (`getrandom`) | Missing | **Implement** | Required by TLS; BCM2711 `rng200` hardware RNG or QEMU `virtio-rng` / fallback |
| Wall-clock time (SNTP / RTC) | Missing | **Implement** | Required for X.509 certificate validity checks |
| Multi-connection TCP + BSD sockets + `poll` | Missing | **Implement** | Replace single static `tcp_state` & `net_busy` lock |
| User threads (`clone`/`pthread`), TLS (`tpidr_el0`), `futex` | Missing | **Implement** | Needed for Phase 2 decode/audio threads & Phase 3 engine |
| General `mmap`/`munmap`/`mprotect`, `nanosleep`, `stat` | Missing | **Implement** | Needed by media buffers, libc, and any browser engine |
| C++17/20 runtime (`libstdc++`/`libc++`), exceptions, `newlib`/musl | Missing | **Implement / Port** | Required before any modern browser engine (Phase 3) |
| Long filenames (LFN) & >64-byte paths in FAT32 | Missing | **Implement** | Browser caches, profiles, and ported build trees exceed 8.3 & 64 chars |

---

## 4. Decision Gate

**Assessment:** The OS compatibility layer required to host **Chromium** or **WebKit** on `rpi4_os_new` is currently **very large**—specifically because the OS lacks a C++ runtime, user-space threads/TLS/synchronization, general `mmap`/`mprotect`, POSIX sockets/`poll`, wall-clock time, RNG, and LFN/long paths.

1. **If working YouTube on Raspberry Pi 4 soon is the primary goal:** Switch to a **Linux-based OS** (e.g., Raspberry Pi OS + Chromium) as your roadmap recommends.
2. **If preserving `rpi4_os_new` is essential:** Hold off on browser engine porting (Phase 3+) and proceed sequentially through **Phase 1 (Networking & Mbed TLS)** and **Phase 2 (Standalone Media Player)** in C. Both phases require only targeted kernel additions (RNG, SNTP time, multi-socket TCP, `nanosleep`, and optionally user threads) and directly advance your existing `todo.txt` media player goals.
