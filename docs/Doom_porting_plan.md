> The step-by-step implementation guides are in [`docs/DOOM/README.md`](DOOM/README.md). All steps are implemented in the current tree: `lseek`, raw keyboard events, heap/stack, minimal libc/stdio, the no-FP build, the doomgeneric platform layer, WAD packaging, and QEMU bring-up.

## Implementation status

| Item | Status |
|------|--------|
| `SYS_lseek`, `file_lseek()`, `lseek()` | Implemented |
| raw HID key ring and `/dev/kbd0` | Implemented |
| `malloc`/`calloc`/`realloc`/`free` and 128 KB stack | Implemented |
| minimal libc/stdio/string/ctype/stdlib | Implemented |
| no-FP Doom build (`-mgeneral-regs-only -DDOOM_NO_FP`) | Implemented |
| `doomgeneric_rpi4.c` platform layer and `_start` | Implemented |
| `DOOM.ELF` + `DOOM1.WAD` packaging | Implemented |
| Doom reaches the title/menu in QEMU | Verified; two simultaneous instances also verified |
| gameplay, mouse, sound, savegames | Remaining tuning/manual tests |

Doom is launched through the compositor: the terminal `doom` command sends
`WL_REQ_SPAWN`, and the panel has a **Doom** button. The port deliberately
does not `exec()` Doom from the shell because the shell runs inside `wl_term`
and used to close the Wayland fds. Each launch creates a fresh client, so
multiple Doom windows (and multiple Paint/terminal windows) can run at the
same time. See Step 5 for details.

The SD/FAT32 read path was also tuned during bring-up: a double-encoded eMMC
clock divider was fixed, ADMA2 descriptors were corrected, reads now use
multi-sector `emmc_read_blocks()` transfers, a per-file cluster cursor avoids
re-walking the FAT, and the image's FAT is kept resident in RAM. Large
WAD/ELF loads no longer run at ~98 kHz or issue one 512-byte command per
sector. See Step 7.

Doomgeneric needs a small POSIX-like C platform. The current OS is close on storage and display, but several prerequisites are still missing. These are the blockers I would complete before starting the port.

## 1. Minimal C library (largest task) (implemented)

Doomgeneric uses a substantial libc subset. At the start of the port the user library only had `sbrk`, a minimal `printf`, and basic string functions (`src/usr/libc/libc.c`). The tree now provides the full Step 3 subset in `src/usr/libc/`.

Required:

- **Memory:** `malloc`, `calloc`, `realloc`, `free` over `sbrk` (`src/usr/libc/libc.c`), 16-byte aligned. Doom allocates a 6 MB zone by default plus a 1 MB 640×400 screen buffer.
- **String/ctype:** `strdup`, `strcasecmp`, `strncasecmp`, `strcpy`, `strncpy`, `strcat`, `strchr`, `strrchr`, `strstr`, `memmove`, `memcmp`, `toupper`, `tolower`, `isalpha`, `isdigit`, `isspace`.
- **stdlib:** `atoi`, `atof`, `abs`, `getenv` (can return NULL), `exit`, and `qsort` only if a later build needs it.
- **stdio:** `FILE`, `stdin/stdout/stderr`, `fopen`, `fclose`, `fread`, `fwrite`, `fseek`, `ftell`, `fgetc`, `fgets`, `fprintf`, `vfprintf`, `printf`, `sprintf`, `snprintf`, `vsnprintf`, `puts`, `putchar`, `feof`, `ferror`.
- **Headers/stubs:** `errno.h` with `ENOENT`/`EISDIR`, `assert.h`, `unistd.h`, `fcntl.h`, `sys/types.h`, `sys/stat.h`, `math.h`, `time.h`.

Doom uses `fprintf` about 93 times and `fopen` about 20 times. `w_file_stdc.c` loads the WAD through `fopen`/`fseek`/`fread`/`fclose`, so the stdio layer is not optional.

The current user `printf` (`src/usr/libc/libc.c`) writes one byte at a time to fd 1 and does not support `%f`, `%p`, or `FILE`. Doom’s startup logging will be very slow over UART with that path.

## 2. `lseek` syscall and FAT32 file offsets (implemented)

The original tree had no `lseek` in `src/kernel/syscall.h`. The tree now adds `SYS_lseek`; Doom uses it for:

- `fseek(SEEK_SET/END)`
- `ftell`
- `M_FileLength()` on the WAD
- Reading individual WAD lumps at arbitrary offsets

Add:

- `SYS_lseek` with `SEEK_SET`, `SEEK_CUR`, `SEEK_END`
- `file_lseek()` handling `FD_FAT32` by updating `f->off`
- `libc.c` `lseek()` wrapper

Without this, the WAD cannot be opened/read reliably. The existing `fat32_read()` already accepts an offset, so this is a small kernel change.

## 3. Raw keyboard input with press and release (implemented)

The original input path was not sufficient for Doom:

- `/dev/console` delivers ASCII characters only.
- `usbhid.c` maps HID usages `0x04..0x38` to ASCII.
- Usages `>= 64` are ignored, so arrows, Escape, F-keys, and most modifiers are lost.
- There are no key-up events.
- Doom needs keys like `KEY_FIRE`, `KEY_USE`, `KEY_RSHIFT`, `KEY_LALT`, arrows, Escape, Enter, Tab, Backspace, and F1–F12.

Add a raw HID key ring in `usbhid.c` containing at least:

```c
struct RawKey {
    u8 usage;
    u8 pressed;
    u8 modifiers;
};
```

Generate press/release events by comparing the 6-key report and the modifier byte against the previous report. Expose it as `/dev/kbd0` or extend the Wayland key event protocol with raw usage/pressed fields.

Then map HID usages in Doom’s `DG_GetKey()`:

- letters/digits → ASCII
- Ctrl → `KEY_FIRE`
- Space → `KEY_USE`
- Shift → `KEY_RSHIFT`
- Alt → `KEY_LALT`
- arrows → `KEY_UPARROW`/`KEY_DOWNARROW`/`KEY_LEFTARROW`/`KEY_RIGHTARROW`
- Escape/Enter/Tab/Backspace/F1–F12 → the corresponding Doom keys

Doomgeneric’s `i_input.c` has its `at_to_doom` translation disabled (`TranslateKey()` returns the key unchanged), so `DG_GetKey()` must return Doom keycodes directly, not raw HID usages.

You also need to decide keyboard focus: either Doom opens `/dev/kbd0` directly (simplest for a first port) or the compositor routes raw key events only to the focused window.

## 4. User heap and stack (implemented)

- `sbrk` exists and grows user memory. The tree now adds a first-fit `malloc` in `src/usr/libc/libc.c`.
- `USER_STACK_SIZE` was originally `4 * PGSIZE` = **16 KB** in `src/kernel/elf.c`. It is now `32 * PGSIZE` = **128 KB**.
- Confirm the heap can grow to at least 8–20 MB. Doom’s zone defaults to 6 MB; `-mb 16` is useful for larger WADs. The user address space below `USER_STACK_TOP` (`0x80000000`) has room.
- `kalloc()` zeroes pages, so `sbrk`/BSS zeroing is already correct.

## 5. FP/SIMD context switching (or a no-FP Doom build) (implemented)

`boot.S` enables `CPACR_EL1.FPEN`, but the kernel does not save/restore `q0–q31`, `fpcr`, or `fpsr` across context switches.

Doom uses floating point in:

- `i_video.c` — `float mouse_acceleration`
- `m_config.c` — `%f` and `M_GetFloatVariable`
- `v_video.c` — `fabs(mouse_acceleration - 1)`
- `g_game.c` — `%f` fps in timedemo output

Either:

- Add FP/SIMD context save/restore to the trapframe and scheduler, or
- Patch those float uses to integers and compile Doom with `-mgeneral-regs-only`.

The second option is smaller for Doom’s use case, but you must also make the libc avoid FP/SIMD.

## 6. Timing and sleep (implemented)

- `DG_GetTicksMs()` can use `sysinfo().uptime`, which is already in milliseconds.
- `DG_SleepMs()` should use a real sleep syscall. The current only option is busy-waiting with `sysinfo` + `yield`, which works but burns CPU.
- Doom runs at 35 tics/second; `I_Sleep()` calls `DG_SleepMs()`.

## 7. Doomgeneric platform layer and display (implemented)

Write a custom `doomgeneric_rpi4.c`; do not use `doomgeneric_linuxvt.c` or SDL.

- `DG_Init()` — create a 640×400 Wayland surface with `wl_create_surface()`.
- `DG_DrawFrame()` — copy `DG_ScreenBuffer` (640×400, `0x00RRGGBB` from Doom’s `cmap_to_fb`) into the surface, OR in `0xFF000000` alpha, then `wl_commit(&surf, 0,0,640,400)`.
- `DG_SleepMs()` — sleep syscall.
- `DG_GetTicksMs()` — `sysinfo`.
- `DG_GetKey()` — raw keyboard mapping.
- `DG_SetWindowTitle()` — no-op or print.
- `_start()` — our ELF entry. It receives `argc` in `x0` and `argv` in `x1`; construct:

```c
char *argv[] = {"DOOM.ELF", "-iwad", "DOOM1.WAD", "-mb", "16", NULL};
doomgeneric_Create(5, argv);
for (;;) doomgeneric_Tick();
```

The compositor already supports a 640×400 client surface, damage-aware commits, a cacheable framebuffer, and `SYS_fb_flush`, so the display path is in good shape.

## 8. WAD and ELF packaging (implemented)

- `DOOM.ELF` and `DOOM1.WAD` are packaged into the FAT32 image.
- `make sd` now passes `$(SD_FILES)`, which includes `DOOM.ELF` and the WAD when present, to `tools/mkfs_fat32.py`.
- `DOOM1.WAD` is about 4.2 MB; `DOOM.WAD` is about 12 MB. Both fit in the 64 MB `build/sd.img`.
- Use 8.3 names: `DOOM.ELF`, `DOOM1.WAD`. `fat32_open()` uppercases paths, so this is fine.
- Pass `-iwad DOOM1.WAD`; `D_FindWADByName()` checks the raw name before searching directories.

## 9. Doom source adjustments (implemented)

The following small patches were applied for this environment:

- `m_config.c`: replace the `%f` write and `M_GetFloatVariable` float handling with integer handling.
- `v_video.c`: replace `fabs(mouse_acceleration - 1)` with an integer comparison.
- `i_video.c`: make `mouse_acceleration` an integer.
- `g_game.c`: replace the timedemo `%f` print with integer math.
- `d_iwad.c`: rely on `-iwad`; `getenv()` can return NULL.
- `m_misc.c`: `mkdir` can return 0; `remove`/`rename` can be stubbed initially, but savegames will fail until implemented.
- `i_system.c`: needs `malloc`, `printf`, `puts`, `putchar`, `exit`.
- Sound: build without `FEATURE_SOUND`, do not compile `i_sdlsound.c`/`i_sdlmusic.c`; `i_sound.c` and `dummy.c` provide stubs.
- Mouse: optional. Keyboard-only Doom works; `usemouse` can stay 0.
- Savegames/config: optional for the first boot. Config read failure falls back to defaults. Savegame writing needs `remove`/`rename` or a patch to write directly to the final file.

## 10. eMMC and FAT32 I/O speedup (implemented)

Doom's WAD load is dominated by `fseek` + `fread` calls from
`w_file_stdc.c`. Three layers were fixed:

- **SD clock:** `emmc_clock_div()` returned an already-encoded CONTROL1
  divider while `emmc_set_clock()` encoded it again. At the Pi 4's 100 MHz
  EMMC2 base clock the intended 25 MHz setting (divider `2`) became `512`,
  so the card ran at about 97.7 kHz. The helper now returns the raw divider
  and the setter encodes it once; the log reports
  `emmc2: data clock 25000000 Hz (div=2)`.
- **ADMA2:** the 32-bit descriptor layout was corrected to
  `u16 attr; u16 len; u32 addr;`. The old address-first layout made the
  controller see an invalid `VALID` bit and stay on PIO.
- **FAT32:** reads now coalesce whole-sector parts of a cluster into one
  multi-sector `emmc_read_blocks(lba, nsec, dst)` command, keep a per-file
  cluster cursor (`FatFile->cur_cluster` / `cur_clus_idx`), and keep the
  image's small FAT resident in RAM (`fat_ram=on`). The 512-byte bounce
  buffer is used only for mid-sector starts and the final partial sector.

In QEMU TCG, the `doom` command to `I_InitGraphics` dropped from roughly
90-120 seconds to about **9 seconds** in the current tree. The reference
`uva-os-world5` kernel gets a similar effect with FatFs plus a block buffer
cache; this port applies the idea directly in its FAT32 layer. See
[`07_bringup.md#76-performance-tuning`](DOOM/07_bringup.md#76-performance-tuning)
for code and verification details.

## 11. Audio output and Doom sound effects (implemented)

`/dev/audio` has a fixed 48000 Hz S16_LE stereo format and a generic
dispatcher (`src/kernel/audio.c`) with two backends:

- **USB Audio Class 1.0** (preferred): `src/kernel/xhci.c` enumerates a UAC1
  streaming interface, sets alternate setting 1, configures an isochronous
  OUT endpoint, and streams 192-byte packets at a 1 ms interval.
  `src/kernel/usb_audio.c` provides the 64 KB PCM ring and refills packets
  from the xHCI completion handler.
- **PWM headphone jack fallback**: `src/kernel/pwm_audio.c` drives PWM1 at
  `0xFE20C800` with a 125 MHz clock (PLLD / 6), range 2604, and a 64 KB ring
  fed by an `audio` kernel thread.

`third_party/doomgeneric/doomgeneric/i_rpi4sound.c` implements
`DG_sound_module`: it mixes up to 16 DMX sound effects with integer fixed-point
resampling and writes PCM to `/dev/audio`. Doom is built with
`-DFEATURE_SOUND -DDOOM_RPI4_SOUND`, and `i_sound.c` no longer requires SDL
headers or the SDL-only samplerate variables.

`make run-usb-audio` adds QEMU's `usb-audio` device for testing. QEMU does not
implement the BCM2711 PWM block; `pcie_is_qemu()` detects QEMU's `qemu-xhci`
and disables PWM there, while a real Pi 4B VL805 keeps the PWM fallback.
`tone` is the standalone `/dev/audio` test program. Doom music (MIDI/OPL)
remains unimplemented. See [`08_sound.md`](DOOM/08_sound.md).

## Completed order

1. Added `lseek` and the raw HID key ring.
2. Added `malloc` and increased the user stack to 128 KB.
3. Added the minimal stdio/string/stdlib layer.
4. Patched Doom's float uses and built with `-mgeneral-regs-only -DDOOM_NO_FP`.
5. Wrote `doomgeneric_rpi4.c` and the `_start` loop.
6. Added a `make doom` target and `DOOM.ELF` + `DOOM1.WAD` packaging.
7. Booted to the Doom menu in QEMU, then tuned FAT32 reads and launch.
8. Added USB Audio Class 1.0 output, PWM fallback (`/dev/audio`, `tone`), and Doom SFX mixing.

The original two hard blockers were the **libc/stdio layer** and **raw
keyboard events with key-up**. Both are now implemented. Remaining work is
real-hardware performance tuning, mouse input, Doom music, and savegames.