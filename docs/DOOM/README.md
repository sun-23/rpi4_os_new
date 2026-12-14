# Porting Doomgeneric to xv6-rpi4

This folder is the step-by-step port guide for
[doomgeneric](https://github.com/ozkl/doomgeneric) on the Raspberry Pi 4B
xv6-style OS in this repository.

The recommended order is:

| Step | Document | Status |
|------|----------|--------|
| 1 | [`01_lseek_and_raw_keyboard.md`](01_lseek_and_raw_keyboard.md) | Implemented |
| 2 | [`02_heap_and_stack.md`](02_heap_and_stack.md) | Implemented |
| 3 | [`03_minimal_libc.md`](03_minimal_libc.md) | Implemented |
| 4 | [`04_fp_simd.md`](04_fp_simd.md) | Implemented (Option B, no-FP build) |
| 5 | [`05_doomgeneric_platform.md`](05_doomgeneric_platform.md) | Implemented |
| 6 | [`06_wad_packaging.md`](06_wad_packaging.md) | Implemented |
| 7 | [`07_bringup.md`](07_bringup.md) | Implemented and booted in QEMU |
| 8 | [`08_sound.md`](08_sound.md) | Sound effects implemented (USB Audio + PWM fallback); music pending |

All porting steps are in the tree now:

- `SYS_lseek` (407), `file_lseek()`, and user `lseek()`
- raw HID key press/release events, routed by the compositor to the
  focused window
- `malloc`/`calloc`/`realloc`/`free` over `sbrk()`
- a 128 KB user stack
- a minimal libc (`FILE`/stdio, printf/scanf, string/ctype/stdlib, errno, stubs)
  with `testlibc` as its runtime test
- a vendored doomgeneric tree in `third_party/doomgeneric`
- a no-FP Doom build (`-mgeneral-regs-only -DDOOM_NO_FP`)
- `third_party/doomgeneric/doomgeneric/doomgeneric_rpi4.c` for display, input,
  timing, and `_start`
- `build/usr/DOOM.ELF` plus `DOOM1.WAD` packaged into `build/sd.img`
- a compositor "Doom" panel button and a terminal `doom` command that asks the
  compositor to spawn the game with a fresh Wayland connection
- an audio stack (`/dev/audio`): USB Audio Class 1.0 output, PWM
  headphone-jack fallback, `tone`, and a Doom SFX mixer (`i_rpi4sound.c`)

The port has booted to the Doom title/menu in QEMU with the WAD loaded from
FAT32. Keyboard input uses raw HID events directly, so key-up events and
non-ASCII keys work.

## Repository layout

```text
third_party/doomgeneric/            vendored doomgeneric source
├── DOOM1.WAD                       local shareware WAD (ignored by git)
└── doomgeneric/
    ├── Makefile.rpi4               no-FP build for this OS
    ├── doomgeneric_rpi4.c          platform layer and _start
    └── i_rpi4sound.c               Doom SFX mixer over /dev/audio

src/usr/libc/                       minimal libc
src/kernel/usbhid.c                 raw keyboard ring (/dev/kbd0)
src/usr/compositor.c                focus-aware WL_EVT_RAWKEY routing
src/kernel/fat32.c                  FAT32 read path + multi-sector I/O
src/kernel/audio.c                  /dev/audio dispatcher
src/kernel/usb_audio.c              USB Audio Class 1.0 PCM ring
src/kernel/pwm_audio.c              BCM2711 PWM1 audio fallback
src/usr/tone.c                      audio smoke test (440 Hz tone)
src/usr/compositor.c                Wayland server / window manager
src/usr/sh.c                        shell `doom` and `tone` commands
```

## What doomgeneric expects

doomgeneric provides the Doom engine and requires the target to implement:

```c
void DG_Init(void);
void DG_DrawFrame(void);
void DG_SleepMs(uint32_t ms);
uint32_t DG_GetTicksMs(void);
int DG_GetKey(int *pressed, unsigned char *key);
void DG_SetWindowTitle(const char *title);
```

The platform supplies `DG_ScreenBuffer`, a 640x400 (`DOOMGENERIC_RESX` x
`DOOMGENERIC_RESY`) buffer of 32-bit pixels. Doom renders 320x200 internally
and doomgeneric scales it 2x into that buffer.

Our platform layer is `doomgeneric_rpi4.c`. Do not use the provided
`doomgeneric_sdl.c`, `doomgeneric_xlib.c`, or `doomgeneric_linuxvt.c`; those
depend on host operating-system APIs.

## Build and run

```sh
# 1. Put the shareware WAD where the makefile expects it.
#    Download from:
#    https://github.com/nneonneo/universal-doom/blob/main/DOOM1.WAD
mkdir -p third_party/doomgeneric
curl -L -o third_party/doomgeneric/DOOM1.WAD \
  https://raw.githubusercontent.com/nneonneo/universal-doom/main/DOOM1.WAD

# 2. Build the kernel, user programs, Doom, and the SD image.
make kernel
make doom          # optional: builds build/usr/DOOM.ELF on its own
make sd

# 3. Boot.
make run
```

Then launch Doom either by:

- clicking the **Doom** button in the compositor panel, or
- typing `doom` in the terminal window.

Both paths start `DOOM.ELF` through the compositor so it gets its own Wayland
connection. The shell does not `exec` Doom itself (it has closed the Wayland
file descriptors); it sends `WL_REQ_SPAWN` to the compositor instead.

Each click or `doom` command creates a **new** instance. Doom is not a
singleton: two instances can run in separate windows, each with its own
process, WAD handle, surface, and game state. See
[Running multiple applications](#running-multiple-applications).

## Existing OS pieces used by the port

- FAT32 read/write and the 64 MB SD image, with a corrected 25 MHz SD clock,
  multi-sector reads, a per-file cluster cursor, and a resident RAM FAT for
  large sequential loads
- `open`, `read`, `write`, `close`, `lseek`, `mmap`, `sbrk`, `sysinfo`, `yield`
- Wayland-style client surfaces (`wl_client.c`) and a damage-aware compositor
  that supports multiple simultaneous application windows
- cacheable framebuffer with `SYS_fb_flush`
- USB HID keyboard/mouse over xHCI
- 128 KB user stack
- user heap allocator
- `lseek`/`SEEK_SET|CUR|END`
- raw HID key events with key-up
- `/dev/audio`: fixed 48000 Hz S16 stereo PCM through USB audio or PWM1

## Sound

Sound effects are implemented on two backends:

- **USB Audio Class 1.0** USB DAC/speaker (preferred):
  `src/kernel/xhci.c` enumerates UAC1, configures a 1 ms isochronous OUT
  endpoint with 192-byte 48000 Hz S16 stereo packets, and `src/kernel/usb_audio.c`
  feeds it from a 64 KB ring.
- **PWM headphone jack fallback**: `src/kernel/pwm_audio.c` drives BCM2711
  PWM1 at `0xFE20C800`, 125 MHz PWM clock, range 2604.

`/dev/audio` is a write-only device with fixed 48000 Hz S16 stereo format.
`tone` plays a two-second 440 Hz test tone. `i_rpi4sound.c` mixes Doom DMX
sound effects and writes them to `/dev/audio`. Doom music is still disabled.

QEMU can emulate the USB path with `make run-usb-audio`; its `raspi4b` machine
does not implement the PWM block, so PWM is skipped there. See
[`08_sound.md`](08_sound.md).

## I/O speedup for WAD loading

The first QEMU bring-up spent most of its time in the SD/FAT32 path. Three
changes cut that down:

- **Correct SD clock divider.** `emmc_clock_div()` used to return an
  already-encoded CONTROL1 field and `emmc_set_clock()` encoded it again.
  At the Pi 4's 100 MHz EMMC2 base clock, the intended 25 MHz setting
  (divider `2`) became `512`, or about **97.7 kHz**. A 4.2 MB WAD took about
  85 seconds just to transfer. The helper now returns the raw divider and
  the setter encodes it once; the log shows
  `emmc2: data clock 25000000 Hz (div=2)`.
- **32-bit ADMA2 descriptor layout.** The descriptor is now
  `u16 attr; u16 len; u32 addr;` (offsets 0, 2, 4). The old address-first
  layout made the controller see an invalid `VALID` bit and stay on PIO.
- **FAT32 read path.** Whole-sector parts of a cluster are read with one
  multi-sector `emmc_read_blocks(lba, nsec, dst)` command instead of one
  512-byte command per sector; `FatFile->cur_cluster` / `cur_clus_idx` keep a
  per-file cursor so sequential WAD/ELF reads do not walk the FAT from the
  first cluster on every call; and the small 64 MB image's FAT is kept
  resident in RAM (`fat_ram=on`).

In QEMU TCG, `doom` to `I_InitGraphics` dropped from roughly 90-120 seconds
to about **9 seconds** in the current tree. See
[`07_bringup.md#76-performance-tuning`](07_bringup.md#76-performance-tuning)
for the code, correctness details, and remaining tuning options.

## Running multiple applications

The compositor can host several clients at once (`MAX_SURFACES = 8`). Every
panel click and every terminal `doom` command goes through
`wl_launch_app()`, which creates a fresh process, Wayland pipe pair, and
shared-memory surface. Paint and terminal windows are also multi-instance.

Two Doom instances produce separate surfaces and both load the WAD:

```text
compositor: spawned DOOM.ELF in slot 2 (pid 5)
compositor: spawned DOOM.ELF in slot 3 (pid 6)
wl_client: surface 640x400 shm_id=2
wl_client: surface 640x400 shm_id=3
W_Init: Init WADfiles.
W_Init: Init WADfiles.
I_InitGraphics: DOOM screen size: w x h: 320 x 200
I_InitGraphics: DOOM screen size: w x h: 320 x 200
```

Click a title bar to focus a window; only the topmost client receives
keyboard input. The other game keeps running in the background. Since the SD
and FAT32 layers serialize reads, starting both at once can take slightly
longer than starting one.

Multi-client operation also required `NOFILE = 32` (7 compositor fds + 2 pipe
fds per client, so 8 clients need 23), closing inherited descriptors above 4
in each child, and reaping exited clients with `wait_nohang()`. Without those,
the compositor could run out of pipe fds after a few windows or leak zombies
until the process table was full. Details are in
[`../driver_and_display_improvements.md`](../driver_and_display_improvements.md)
section 4.6.

One limitation: `/dev/audio` is a single hardware stream. If both Doom
instances play sound, their audio writes interleave. Focus-aware audio
gating would be needed to make only the selected window audible.

## Optional work left after the first port

These are not blockers for the first running port:

- Doom music (MIDI/OPL); sound effects are implemented
- mouse input (keyboard-only Doom works)
- per-window audio isolation when multiple Doom instances run
- savegames and config writes (`remove`/`rename`/`mkdir` are still stubs)
- networking
- hardware-accelerated scaling or a GPU cursor
- full FP/SIMD context switching if a future application needs floating point

## Verification summary

The current tree boots to the Doom menu in QEMU. The serial log shows:

```text
Doom Generic 0.1
Z_Init: Init zone memory allocation daemon.
zone memory: 0x5a2080, 1000000 allocated for zone
W_Init: Init WADfiles.
 adding DOOM1.WAD
                            DOOM Shareware
I_Init: Setting up machine state.
R_Init: Init DOOM refresh daemon - ...................
P_Init: Init Playloop state.
I_InitGraphics: framebuffer: x_res: 640, y_res: 400 ...
I_InitGraphics: DOOM screen size: w x h: 320 x 200
I_InitGraphics: Auto-scaling factor: 2
```

There are no FP/SIMD traps, kernel panics, or "IWAD not found" errors. The
shareware WAD is loaded through `fopen`/`fseek`/`fread`/`fclose` and the WAD
lumps are read with `SYS_lseek`. QEMU reports
`pwm_audio: QEMU machine has no BCM2711 PWM block` is expected on QEMU. With
`make run-usb-audio`, the log shows
`xhci: enumerated USB Audio ... 48000 Hz, 192 B/pkt` and Doom logs
`rpi4sound: /dev/audio initialized (48000 Hz S16 stereo)`.

See the individual step documents for exact code and verification details.
