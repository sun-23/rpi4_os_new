# Step 2 - User Heap and Stack

Status: **Implemented** in the current tree.

Doom needs a heap for:

- the default 6 MB zone (`I_ZoneBase()`; `-mb 16` can raise it)
- the 640x400 `DG_ScreenBuffer` (1,024,000 bytes)
- WAD directory/lump data and config/save buffers

The original user library had `sbrk()` but no `malloc()`, and the user stack
was only 16 KB.

## 2.1 User heap

`src/usr/ulib.c` now contains a small first-fit allocator over `sbrk()`:

- `malloc(size)`
- `calloc(nmemb, size)`
- `realloc(ptr, size)`
- `free(ptr)`

Design:

- `HeapBlock` is `__attribute__((aligned(16)))`, so returned payloads satisfy
  the AArch64 16-byte malloc alignment requirement.
- Payload sizes are rounded up to 16 bytes.
- Blocks are split when the remainder can hold a header plus at least 16
  bytes.
- `free()` coalesces adjacent free blocks.
- `calloc()` checks for multiplication overflow and zeroes the result.
- `realloc()` copies `min(old_size, new_size)` and frees the old block.

`sbrk()` maps new pages through `SYS_brk = 214`; `kalloc()` zeroes the pages,
so newly extended heap memory is initially zero.

### Constraints

- Doom's zone defaults to 6 MB. A 16 MB zone (`-mb 16`) is recommended for
  larger WADs and more textures.
- The heap starts at the end of the loaded ELF segments (`p->sz = max_va` in
  `src/kernel/elf.c`).
- The user address space has room below `USER_STACK_TOP = 0x80000000`.
- The allocator is per-process; it is not shared between processes. Doom is
  single-threaded, so no locking is needed.

### Why not use `mmap`?

The current `SYS_mmap` path is special-cased for `/dev/fb0`. `sbrk()` is the
simplest way to provide a conventional `malloc()` and keeps the Doom port
close to a normal hosted C program.

## 2.2 User stack

`src/kernel/elf.c` now uses:

```c
#define USER_STACK_SIZE (32 * PGSIZE)   // 128 KB
```

instead of the original `4 * PGSIZE` (16 KB).

Doom's BSP recursion and rendering paths need substantially more than 16 KB.
128 KB is a safe first value; if a stack overflow is observed, raise it to
256 KB (64 pages). The cost is 128 KB of physical memory per user process.

The ELF loader reserves the stack region when validating segments:

```c
if (ph.memsz < ph.filesz ||
    ph.vaddr + ph.memsz >= USER_STACK_TOP - USER_STACK_SIZE)
    goto bad;
```

The heap can grow up to the stack region; Doom's expected heap is far below
it.

## Verification

Current tree: `make kernel && make sd` succeeds, the OS boots, and the
compositor/shell still work with the 128 KB stack. The allocator is compiled
into every user ELF.

The Doom port now provides the real workload test: `doomgeneric_Create()`
allocates the 1 MB `DG_ScreenBuffer`, and `I_ZoneBase()` allocates a 16 MB
zone (`-mb 16`) plus the WAD directory through this allocator. The serial log
shows `zone memory: 0x5a2080, 1000000 allocated for zone` (16 MB) and Doom
reaches `R_Init`/`I_InitGraphics` without an allocation failure.

- `make kernel && make sd` succeeds with no new warnings.
- The OS boots and the compositor/shell still work.
- Add a temporary test program:

```c
#include "ulib.h"

void _start(void)
{
    char *a = malloc(1024);
    char *b = malloc(1024 * 1024);
    for (int i = 0; i < 1024; i++)
        a[i] = (char)i;
    for (int i = 0; i < 1024 * 1024; i += 4096)
        b[i] = 0x5A;

    a = realloc(a, 4096);
    free(b);
    printf("malloc test ok: %x\n", a[10]);
    exit(0);
}
```

If `malloc` returns `NULL`, check that `sbrk()` is succeeding and that the
heap has not collided with the stack region.

## Next dependency

Doom's `malloc()` calls are only one part of the C library. Step 3 builds the
`FILE`/stdio, string, ctype, and stdlib layer on top of this heap and the
Step 1 `lseek` syscall.
