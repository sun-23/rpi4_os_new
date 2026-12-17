# User-Space C Library Layout

Status: **Refactored.** There is now one standard C/POSIX library (`libc`) plus
one non-standard OS services library (`os_lib`). `src/usr/ulib.c` and
`src/usr/ulib.h` have been removed.

## Files

| File | Contents |
|------|----------|
| `src/usr/libc/libc.c` | Standard syscall wrappers (`read`, `write`, `open`, `close`, `lseek`, `pipe`, `fork`, `execv`, `wait`, `exit`, ...), malloc, string basics, printf/scanf, FILE/stdio, ctype, errno, time/usleep |
| `src/usr/libc/include/` | Standard headers: `unistd.h`, `fcntl.h`, `stdio.h`, `stdlib.h`, `string.h`, `ctype.h`, `time.h`, `sched.h`, `sys/types.h`, `sys/stat.h`, `sys/wait.h`, `sys/mman.h`, ... |
| `src/usr/os_lib.c` / `os_lib.h` | Non-standard services: framebuffer (`fb_*`), shared memory (`shm_*`), network (`net_*`), `exec`, `yield`, `wait_nohang`, `getdents`, `sysinfo`, `procinfo`, shutdown/reboot |
| `src/usr/os_syscalls.h` | Internal `SYS_*` numbers and `os_syscall1/3/6` inline helpers used by both libraries |
| `src/usr/libc/include/sys/types.h` | `u8`..`u64`, `i16`, `i64`, `isize`, `usize`, `ssize_t`, `off_t`, `mode_t`, `pid_t`, `intptr_t` |

User programs include **`"os_lib.h"`**, which is the umbrella: it includes the
standard libc headers and declares the non-standard services. Standard
functions are implemented only in `libc.c`; non-standard functions only in
`os_lib.c`.

## Build

The user pattern rule links:

```text
program.c  os_lib.c  libc/libc.c  wl_client.c
```

The Doom port links `libc/libc.c os_lib.c wl_client.c` through
`Makefile.rpi4`. Neither build references `ulib.c` any more.

## Behavior notes from the merge

- `getcwd()` is now POSIX-style: it returns `buf`, or `NULL` on failure. The
  shell's `pwd` and command-path code were updated accordingly.
- `open()` is variadic (`open(path, flags, ...)`) to match `fcntl.h`; the
  kernel ignores the mode argument.
- `read()`/`write()` return `ssize_t`; `lseek()` returns `off_t`.
- `printf()` is implemented in `libc.c` as a wrapper over `vfprintf(stdout)`,
  so it uses the buffered formatter instead of the old per-character version.
- `malloc/calloc/realloc/free` and `strlen/strcmp/strcpy` moved from `ulib.c`
  into `libc.c`; `sbrk()` is the underlying standard wrapper.
- `usleep()` and `time()` use an internal `sysinfo` syscall helper so libc
  does not depend on `os_lib.c`.
- `wait()` is in `<sys/wait.h>`; `wait_nohang()` remains an OS convenience in
  `os_lib.h`.
- `exec()` remains non-standard (`os_lib`); a standard `execv()` exists in
  `unistd.h`.
- `yield()` remains non-standard; `<sched.h>` provides `sched_yield()`.
- `sysinfo()`, `getdents()`, `procinfo()`, `fb_*`, `shm_*`, `net_*`,
  `system_shutdown()` and `system_reboot()` are only declared by `os_lib.h`.

Verified symbols in a rebuilt user program: `printf`, `malloc`, `read`,
`write`, `open`, `getcwd` come from libc; `exec`, `fb_info`, `getdents`,
`sysinfo`, `net_http_get` come from os_lib.
