# Step 3 - Minimal C Library and stdio

Status: **Implemented** in the current tree.

This is the largest prerequisite. doomgeneric is a hosted-style C program and
calls `fopen`, `fread`, `fseek`, `fprintf`, `malloc`, `strdup`, `strcasecmp`,
`atoi`, and related functions throughout the engine.

Do not try to link a full glibc. A compact freestanding libc is enough.

## Implemented layout

```text
src/usr/libc/
├── include/
│   ├── stdio.h
│   ├── stdlib.h
│   ├── string.h
│   ├── ctype.h
│   ├── errno.h
│   ├── assert.h
│   ├── inttypes.h
│   ├── strings.h
│   ├── unistd.h
│   ├── fcntl.h
│   ├── time.h
│   ├── math.h
│   └── sys/
│       ├── types.h
│       └── stat.h
└── libc.c
```

`libc.c` is linked into every user ELF alongside `ulib.c` and `wl_client.c`
by the generic `$(BUILD_DIR)/usr/%.elf` rule in the makefile. It deliberately
does **not** redefine functions already provided by `ulib.c`:

- syscall wrappers, `open`/`read`/`write`/`close`/`lseek`/`mmap`/`shm_*`
- `sbrk`, `malloc`, `calloc`, `realloc`, `free`
- `strlen`, `strcmp`, `strcpy`, `exit`, `printf`

`printf` remains in `ulib.c` but now returns `int` and supports `%c`, `%i`,
`%p`, `%X`, width/zero/left, and `%ld`/`%lu`/`%lx`. The richer formatter
(`fprintf`/`vprintf`/`vsnprintf`/`sprintf`/`snprintf`) is in `libc.c`.

The libc headers include `ulib.h`, so Doom sees one consistent set of types.
`ulib.h` includes `<stddef.h>` so Doom headers that use `size_t` work without
each one including it. `usize` is `unsigned long`, matching the compiler's
LP64 `size_t`. `inttypes.h` and `strings.h` are thin compatibility headers
because doomgeneric includes them but freestanding GCC does not provide them.

### Implemented behavior

- `fopen` modes: `r`/`rb`, `w`/`wb`, `a`/`ab`, `r+`, `w+`
- `fread`/`fwrite` loop over short kernel reads/writes
- `fseek`/`ftell` use `SYS_lseek`
- `fgetc`/`fgets`/`fputc`/`fputs`/`feof`/`ferror`/`clearerr`/`fflush`/`fileno`
- `vfprintf`/`fprintf`/`vsnprintf`/`snprintf`/`vsprintf`/`sprintf`
  - `%c`, `%s`, `%d`, `%i`, `%u`, `%o`, `%x`, `%X`, `%p`, `%%`
  - width, zero pad, left/right, `+`/space, `#`, precision
  - `l`/`ll`/`z` length modifiers
  - `%f` is a placeholder that consumes the argument only when
    `DOOM_NO_FP` is not defined; Doom's float prints are patched in Step 4
- `sscanf`/`vsscanf`/`fscanf`:
  - `%d`, `%i`, `%u`, `%o`, `%x`, `%X`, `%c`, `%s`, `%[^\n]`, `%%`
  - field widths such as `%79s` and `%99[^\n]`
  - `fscanf(f, "%79s %99[^\n]\n", ...)` used by Doom's config reader
- `strdup`, `strncmp`, `strcasecmp`, `strncasecmp`, `strncpy`, `strncat`,
  `strchr`, `strrchr`, `strstr`, `memcpy`, `memmove`, `memset`, `memcmp`
- `ctype` functions
- `atoi`, `abs`, `labs`, `qsort`, `getenv` (NULL), `system` (-1 stub)
- `errno`, `strerror`, `assert`/`__assert_fail`
- `usleep` via `sysinfo` + `yield`, `isatty`, `access`
- `stat` returns `-1`, `mkdir` returns `0`, `remove`/`rename` return `-1`
  (savegames/config rename can be added later)
- `time`/`localtime` minimal stubs
- `atof`/`fabs`/`sqrt` are compiled only when `DOOM_NO_FP` is not defined

## 3.1 Headers and type definitions

`sys/types.h`, `unistd.h`, and `fcntl.h` are included by Doom platform files
and `i_input.c`/`i_video.c`. Even if some functions are not used, the headers
must exist.

Minimum definitions:

```c
/* sys/types.h */
typedef long ssize_t;
typedef long off_t;
typedef unsigned long size_t;

/* fcntl.h */
#define O_RDONLY 0x000
#define O_WRONLY 0x001
#define O_RDWR   0x002
#define O_CREAT  0x040
#define O_TRUNC  0x200
#define O_NONBLOCK 0x800

/* unistd.h */
ssize_t read(int fd, void *buf, size_t count);
ssize_t write(int fd, const void *buf, size_t count);
int close(int fd);
int usleep(unsigned int usec);
```

These map to the existing `SYS_read`/`SYS_write`/`SYS_close` wrappers.

## 3.2 String/ctype layer

Doom uses the following beyond what `ulib.c` already provides:

- `strdup`
- `strcasecmp`
- `strncasecmp`
- `strcpy`, `strncpy`, `strcat`, `strncat`
- `strchr`, `strrchr`, `strstr`
- `memmove`, `memcmp`
- `toupper`, `tolower`, `isalpha`, `isdigit`, `isspace`, `isalnum`, `isprint`, `isupper`, `islower`

Implement them in `string.c`/`ctype.c`. Do not use floating point or SIMD;
compile this library with the same no-FP policy chosen in Step 4.

## 3.3 stdio layer

Doom's `w_file_stdc.c` uses `FILE *` for the WAD, and Doom uses `fprintf`
heavily for logs. The minimum `FILE` implementation is:

```c
typedef struct FILE {
    int fd;
    int eof;
    int error;
    int writable;
    int readable;
} FILE;

extern FILE *stdin;
extern FILE *stdout;
extern FILE *stderr;
```

Functions:

- `FILE *fopen(const char *path, const char *mode);`
- `int fclose(FILE *f);`
- `size_t fread(void *ptr, size_t size, size_t nmemb, FILE *f);`
- `size_t fwrite(const void *ptr, size_t size, size_t nmemb, FILE *f);`
- `int fseek(FILE *f, long offset, int whence);`
- `long ftell(FILE *f);`
- `int fgetc(FILE *f);`
- `char *fgets(char *s, int size, FILE *f);`
- `int fputc(int c, FILE *f);`
- `int fputs(const char *s, FILE *f);`
- `int fprintf(FILE *f, const char *fmt, ...);`
- `int vfprintf(FILE *f, const char *fmt, va_list ap);`
- `int printf(const char *fmt, ...);`
- `int sprintf(char *buf, const char *fmt, ...);`
- `int snprintf(char *buf, size_t size, const char *fmt, ...);`
- `int vsnprintf(char *buf, size_t size, const char *fmt, va_list ap);`
- `int puts(const char *s);`
- `int putchar(int c);`
- `int feof(FILE *f);`
- `int ferror(FILE *f);`
- `void clearerr(FILE *f);`
- `int fflush(FILE *f);`

### `fopen`

Map modes to the kernel flags:

```c
const char *mode:
  "r"/"rb"  -> O_RDONLY
  "w"/"wb"  -> O_WRONLY | O_CREAT | O_TRUNC
  "a"/"ab"  -> O_WRONLY | O_CREAT, then lseek(fd, 0, SEEK_END)
  "r+"/"rb+" -> O_RDWR
  "w+"/"wb+" -> O_RDWR | O_CREAT | O_TRUNC
```

Doom uses `"r"`, `"rb"`, `"w"`, and `"wb"` in practice.

### `fread`/`fwrite`

Use `read`/`write` and return the number of complete elements. Set `eof` and
`error` appropriately. A small buffer is optional; `doomgeneric` reads WAD
lumps in chunks, so unbuffered `read` is correct and usually fast enough.
The FAT32 VFS now has a per-file cluster cursor and reads whole sectors of a
cluster with one multi-block `emmc_read_blocks()` call; see
[`07_bringup.md#76-performance-tuning`](07_bringup.md#76-performance-tuning)
for the I/O speedup details.

### `fseek`/`ftell`

Use the `SYS_lseek` added in Step 1:

```c
int fseek(FILE *f, long offset, int whence)
{
    return lseek(f->fd, offset, whence) < 0 ? -1 : 0;
}

long ftell(FILE *f)
{
    return (long)lseek(f->fd, 0, SEEK_CUR);
}
```

This is what makes `M_FileLength()` and WAD lump access work.

## 3.4 `printf` family

The current `src/usr/ulib.c` `printf` writes one byte at a time and lacks
`%f`, `%p`, `FILE`, and `vsnprintf`. Doom calls `fprintf` about 93 times.

Implement `vsnprintf` once, then build the rest on it:

```c
int vsnprintf(char *buf, size_t size, const char *fmt, va_list ap);
int snprintf(char *buf, size_t size, const char *fmt, ...);
int vsprintf(char *buf, const char *fmt, va_list ap);
int sprintf(char *buf, const char *fmt, ...);
int vfprintf(FILE *f, const char *fmt, va_list ap);
int fprintf(FILE *f, const char *fmt, ...);
int printf(const char *fmt, ...);
```

Support at least:

- `%c`, `%s`, `%d`, `%i`, `%u`, `%x`, `%X`, `%p`, `%%`
- width and zero padding
- `%ld`, `%lu`, `%lx`
- `%f` only if Step 4 keeps a floating-point build; otherwise patch Doom's
  float config/timedemo prints as described in Step 4

Format into a temporary buffer and write once from `fprintf`/`printf`; do not
write one character per syscall to the UART. Doom's startup logging will be
noticeably faster.

## 3.5 stdlib / errno / assertions

Add:

- `atoi`, `atof` (only if floats are kept), `abs`, `labs`
- `getenv` returning `NULL`
- `exit` (already exists in `ulib.c`)
- `qsort` only if a later Doom build references it
- `errno` plus `ENOENT`, `EISDIR`, `EINVAL`, `EBADF`
- `strerror`
- `assert.h` with an `__assert_fail` that prints and calls `exit(1)`, or build
  with `-DNDEBUG`

`M_FileExists()` in Doom checks `errno == EISDIR`; setting `errno = ENOENT`
when `fopen()` fails is sufficient.

## 3.6 File-system stubs

Doom uses:

- `access(path, F_OK)` -> `open(path, O_RDONLY)` and return 0/-1
- `stat` -> minimal structure or return `-1`
- `mkdir(path, mode)` -> return `0` (the FAT32 root already exists)
- `remove(path)` -> optional; return `-1` initially
- `rename(old, new)` -> optional; return `-1` initially
- `isatty(fd)` -> return `1` for fd 1/2
- `fileno(FILE *)` -> return `f->fd`

`mkdir`/`remove`/`rename` matter for savegames and config files. The game
boots and plays without them; saving can be disabled until FAT32 unlink/rename
support is added.

## 3.7 Integration with the Doom Makefile

Compile Doom with:

```make
CC = aarch64-elf-gcc
CFLAGS = -ffreestanding -nostdlib -nostartfiles -fno-pic -fno-pie \
         -fno-stack-protector -mcpu=cortex-a72 -O2 \
         -mgeneral-regs-only -DDOOM_NO_FP \
         -I. -I../../../src/usr/libc/include -I../../../src/usr
LDFLAGS = -nostdlib -T ../../../src/usr/user.ld
```

The actual rule lives in
`third_party/doomgeneric/doomgeneric/Makefile.rpi4` and is invoked by
`make doom` from the repository root.

Do not link `-lc`, `-lm`, or SDL. Link the Doom objects, the platform file
(`doomgeneric_rpi4.c`), and the libc objects.

If the compiler uses SIMD for `memcpy`/`memset`, compile the libc with the
same no-FP flag chosen in Step 4.

## Verification

`src/usr/testlibc.c` is built into the SD image and prints to
`/dev/console`. QEMU output:

```text
testlibc: start
testlibc: size=<LS.ELF size> n=4 hdr=7f454c46
testlibc: FILE OK
testlibc: fscanf a=2 name=name value=value
testlibc: sscanf hex a=1 v=42
testlibc: sscanf dec a=1 v=1234
testlibc: sscanf cfg a=2 name=mouse_acceleration value=2
testlibc: snprintf=[x=42/2a/ab   ]
testlibc: strdup=Hello strcasecmp=0
testlibc: memset=AAAAAAA toupper=Q
testlibc: qsort=1,2,3,4,5 atoi=-123
testlibc: getenv=0x0000000000000000 isatty=1 errno=2
testlibc: done
```

This validates `fopen`/`fread`/`fseek`/`ftell`/`fclose`, `fscanf`/`sscanf`,
integer formatting, `snprintf`, `strdup`, `strcasecmp`, `memset`, `toupper`,
`qsort`, `atoi`, `getenv`, `isatty`, and `errno`.

Notes:

- All user ELFs now link `src/usr/libc/libc.c`, so the helper is available to
  Doom and to future tests.
- The exact `LS.ELF` size changes as user code grows; `testlibc` only requires
  a plausible size and a valid ELF header.
- The libc is intentionally not a full POSIX implementation. `remove`,
  `rename`, and `stat` are stubs until savegame support is added.
- The Doom port has since exercised this layer end to end: `DOOM.ELF` opens
  `DOOM1.WAD` with `fopen("rb")`, uses `fseek`/`ftell`/`fread`, reads config,
  and formats its startup log without missing library symbols.
