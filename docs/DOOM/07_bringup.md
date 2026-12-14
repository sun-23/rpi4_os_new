# Step 7 - Bring-Up and Tuning

Status: **Implemented** - Doom boots to its title/menu in QEMU with the WAD
loaded from FAT32.

This document is the bring-up checklist and the first places to look when Doom
does not reach the menu or runs poorly.

## 7.1 Boot sequence

1. Rebuild the OS and image:

   ```sh
   make kernel
   make sd
   ```

2. Flash `build/sd.img` to the Pi 4 SD card or boot it in QEMU:

   ```sh
   make run
   ```

3. Start the desktop, open the terminal, and run:

   ```text
   doom
   ```

   or click the **Doom** button in the compositor panel.

4. Doom prints its startup banner and reaches the title/menu screen.

## 7.2 What a successful QEMU bring-up looks like

Captured from the serial console after `doom`:

```text
                           Doom Generic 0.1
Z_Init: Init zone memory allocation daemon. 
zone memory: 0x5a2080, 1000000 allocated for zone
Using . for configuration and saves
V_Init: allocate screens.
M_LoadDefaults: Load system defaults.
W_Init: Init WADfiles.
 adding DOOM1.WAD
Using ./.savegame/ for savegames
===========================================================================
                            DOOM Shareware
===========================================================================
I_Init: Setting up machine state.
M_Init: Init miscellaneous info.
R_Init: Init DOOM refresh daemon - ...................
P_Init: Init Playloop state.
S_Init: Setting up sound.
D_CheckNetGame: Checking network game status.
startskill 2  deathmatch: 0  startmap: 1  startepisode: 1
player 1 of 1 (1 nodes)
HU_Init: Setting up heads up display.
ST_Init: Init status bar.
I_InitGraphics: framebuffer: x_res: 640, y_res: 400, x_virtual: 640, y_virtual: 400, bpp: 32
I_InitGraphics: RGBA: 8888, red_off: 16, green_off: 8, blue_off: 0, transp_off: 24
I_InitGraphics: DOOM screen size: w x h: 320 x 200
I_InitGraphics: Auto-scaling factor: 2
```

The kernel prints the FAT32 root directory during boot, including:

```text
  DOOM    ELF  (1982080 bytes)
  DOOM1   WAD  (4196020 bytes)
```

No `IWAD not found`, FP/SIMD trap, kernel panic, or assertion appears.

## 7.3 Expected failures

| Symptom | Likely cause | Check |
|---------|--------------|-------|
| `IWAD file not found` | WAD missing, wrong 8.3 name, or `fopen`/`lseek` failure | Step 3 `fopen`/`lseek`, Step 6 image contents |
| `Couldn't realloc lumpinfo` / zone allocation failure | `malloc` returned NULL; heap too small or `sbrk` failed | Step 2 heap test, `-mb 16`, user `p->sz` |
| Immediate crash at startup | `_start` did not call `doomgeneric_Create`/`Tick`, or BSS not zeroed | Step 5 entry, ELF loader BSS |
| `ESR_EL1` FP/SIMD trap (`EC=0x07`) | float path left in Doom or libc compiled with FP | Step 4 no-FP patches/flags |
| Window opens but stays black | `DG_DrawFrame` not called or alpha not set | Step 5 `DG_DrawFrame`, `0xFF000000` OR, `wl_commit` |
| Doom takes minutes to reach the menu | SD bus running at ~98 kHz because the clock divider was encoded twice | boot log `emmc2: data clock`; should be 25 MHz (`div=2` on 100 MHz EMMC2) |
| Screen updates very slowly | full-window commit plus QEMU display emulation; WAD reads | compositor damage rect, resident FAT/multi-sector reads, QEMU vs hardware |
| Keyboard does nothing | compositor did not open `/dev/kbd0`, raw events not generated, or mapping missing | Step 1 raw test, Step 5 `DG_GetKey`, compositor raw kbd fd |
| Keys work but arrows/Ctrl/Shift do not | HID usage mapping missing or Doom keycode wrong | Step 1/5 mapping table |
| `doom` prints "needs the Wayland compositor" | shell is not running under `wl_term` (no fd 4) | start from the desktop terminal or panel button |
| Mouse look unusable | mouse not wired; `usemouse` default 0 | leave mouse off for the first port |
| Savegame fails | `remove`/`rename`/`mkdir` stubs | Step 3/6, disable saving for now |

## 7.4 Input checklist

Keyboard-only Doom should support:

- arrows: move/turn
- Ctrl: fire
- Space: use/open
- Shift: run
- Escape: menu
- Enter: menu select
- F1-F12: Doom menu/function keys
- Caps Lock: toggles uppercase in the terminal ASCII path; Shift still
  controls punctuation/digits

Doom maps keys through `m_controls.c`; the platform's `DG_GetKey()` returns
Doom keycodes directly (Step 5). If a key does nothing, log the HID usage and
the mapped Doom key at the platform layer, then compare against
`doomkeys.h` and `m_controls.c`.

Keyboard focus options:

- **Compositor-routed raw events** (used by the port): the compositor reads
  `/dev/kbd0` and sends `WL_EVT_RAWKEY` only to the focused window. Doom keeps
  a small event queue and no longer opens the raw device directly.
- **Direct `/dev/kbd0`**: simpler, but every process that opens it sees all
  keys regardless of window focus. Do not use this for a windowed game.

## 7.5 Display and compositor

Doom renders 320x200, doomgeneric scales to 640x400, and `DG_DrawFrame()`
commits that 640x400 surface. The compositor:

- copies the Doom window from shared memory into the backbuffer
- copies only the Doom window rectangle to the framebuffer
- flushes only that rectangle with `SYS_fb_flush`

Do not call `fb_flush` for the full framebuffer from Doom. The
compositor already handles damage tracking.

The window is created by `wl_create_surface(&surface, 1, 640, 400, "DOOM")`
when the compositor spawns `DOOM.ELF`. Closing the window sends
`WL_EVT_CLOSE`; `DG_DrawFrame()` calls `wl_destroy_surface()` and `exit(0)`.

### 7.5.1 Multiple applications and Doom instances

Clicking the panel button or typing `doom` always creates a new client; Doom
is no longer a singleton and does not focus an existing window. Each instance
gets its own process, Wayland pipe pair, 640x400 shared-memory surface, WAD
file handle, and game state. Paint and the terminal can also be opened more
than once, up to the compositor's 8 surface slots.

A two-instance launch produced:

```text
compositor: spawned DOOM.ELF in slot 2 (pid 5)
compositor: spawned DOOM.ELF in slot 3 (pid 6)
wl_client: surface 640x400 shm_id=2
wl_client: surface 640x400 shm_id=3
compositor: create surface id=1 640x400 shm=2 mapped=0x60000000
compositor: create surface id=1 640x400 shm=3 mapped=0x60c00000
W_Init: Init WADfiles.
W_Init: Init WADfiles.
I_InitGraphics: DOOM screen size: w x h: 320 x 200
I_InitGraphics: DOOM screen size: w x h: 320 x 200
```

Input is focus-based: the topmost window receives raw HID and ASCII keyboard
events. Click a title bar to raise it and switch control; the other Doom
instance keeps running in the background. The SD/FAT32 layer serializes
reads, so two instances starting at once may take slightly longer than one,
but both load the WAD correctly.

The audio device is still a single `/dev/audio` ring. If both instances play
sound, their writes interleave; making only the focused window audible would
need a focus event from the compositor to the Doom client.

The multi-client path also required raising the per-process fd table from 16
to 32 (`NOFILE`) and reaping exited clients with `wait_nohang()`. Without
those, a few windows could exhaust the compositor's pipe fds or the process
table. See `docs/driver_and_display_improvements.md` section 4.6.

## 7.6 Performance tuning

Doom is CPU-rendered; the main costs are:

- Doom's software renderer (fixed-point)
- the 320x200 -> 640x400 nearest-neighbor scale inside doomgeneric
- `DG_DrawFrame()` 640x400 copy
- the compositor's 640x400 window copy + cache flush
- WAD reads from FAT32/eMMC

QEMU measurements from this tree:

| Stage | Time |
|-------|------|
| desktop/compositor ready | about 6 seconds after boot |
| `doom` command to `I_InitGraphics` before FAT32/eMMC tuning | roughly 90-120 seconds |
| after FAT32 multi-sector reads + per-file cursor (clock still wrong) | about 32-47 seconds |
| current tree, after eMMC clock/ADMA2 fix | about **9 seconds** |

The 9-second figure is from the compositor spawn (`compositor: spawned
DOOM.ELF`) to `I_InitGraphics`, with the 4.2 MB WAD read from FAT32. The
desktop itself reaches `compositor: starting...` in about 6 seconds. QEMU uses
TCG, so these numbers are much slower than a Pi 4. They are useful for
comparing changes, not for predicting real hardware performance.

## 7.6.1 Why loading the WAD was slow

`w_file_stdc.c` does one `fseek()` + `fread()` per WAD lump. In this OS the
call chain is:

```text
fread() -> read() -> file_read() -> fat32_read() -> fat32_read_locked()
```

The original bring-up had three expensive properties:

1. **The SD bus was not actually running at 25 MHz.** `emmc_clock_div()`
   returned an already-encoded CONTROL1 divider and `emmc_set_clock()`
   encoded it a second time. At a 100 MHz EMMC2 base clock the intended
   divider `2` (25 MHz) became `512`, so the card ran at about **97.7 kHz**.
   A 4.2 MB WAD took roughly 85 seconds to transfer at that rate. This was the
   dominant cost and could not be fixed by FAT32 tuning alone.
2. **One SDHCI command per 512-byte sector.** It issued
   `emmc_read_blocks(lba + s, 1, sec)` for every sector. A 4 KB cluster
   therefore cost eight command/IRQ round trips instead of one multi-block
   transfer.
3. **A FAT walk from `first_cluster` on every read.** It followed the FAT
   chain to `offset / bytes_per_cluster` for each call. Doom's `W_Init` reads
   many lumps in increasing offset order, so this repeated the same walk for
   every lump.

## 7.6.2 Implemented speedups

The fix spans three layers: the eMMC controller, the FAT32 read path, and the
FAT metadata cache.

### eMMC clock and ADMA2

`emmc_clock_div()` now returns the raw divider and `emmc_set_clock()` encodes
it exactly once:

```c
u32 div = emmc_clock_div(base_clock, 25000000); // raw: 2 at 100 MHz
emmc_set_clock(div);                            // encodes CONTROL1 once
```

The boot log now shows the programmed rate, for example on Pi 4 EMMC2:

```text
emmc2: base clock=100000000 Hz, caps=...
emmc2: ident clock 390625 Hz (div=128)
emmc2: data clock 25000000 Hz (div=2)
```

QEMU's legacy SDHCI runs at 50 MHz, so it reports the same 25 MHz data rate
with `div=1`.

The 32-bit ADMA2 descriptor was also corrected to the SDHCI layout
`u16 attr; u16 len; u32 addr;` (offsets 0, 2, 4). The old address-first layout
made the controller read the low address bits as the `VALID` flag and fall
back to PIO permanently. Physical Pi 4 EMMC2 should now report `adma2=on`.

### Multi-sector cluster reads

For the whole-sector part of a cluster, the driver reads all remaining
sectors with one command:

```c
u32 avail = (fs.sectors_per_cluster - start_sec) * SECTOR_SIZE;
u32 want  = MIN(avail, len - read_total);
u32 whole = want / SECTOR_SIZE;

if (whole)
{
    if (!emmc_read_blocks(lba + start_sec, whole, out + read_total))
        return -1;
    read_total += whole * SECTOR_SIZE;
    start_sec += whole;
}
```

A 4 KB cluster goes from eight single-sector commands to one
`CMD_READ_MULTI`. On hardware with ADMA2 enabled, the same path uses the
existing `emmc_adma_build()` descriptor chain, so no extra bounce buffer is
needed for full-sector reads.

Two cases still use the 512-byte `sec[SECTOR_SIZE]` bounce buffer:

- a read that starts in the middle of a sector
- a final partial sector at the end of the requested length

That keeps the caller's buffer bounds exact and avoids writing past
`len`. The old code also read a full sector and copied the requested bytes;
the new code only applies that cost to the first/last partial sector instead
of every sector.

### Per-file cluster cursor

`FatFile` already had `cur_cluster` and `cur_clus_idx`; `fat32_read_locked()`
now uses them:

```c
if (file->cur_cluster >= 2 && file->cur_cluster < 0x0FFFFFF8U &&
    skip_clusters >= file->cur_clus_idx)
{
    clus = file->cur_cluster;
    idx  = file->cur_clus_idx;
}
else
{
    clus = file->first_cluster;
    idx  = 0;
}

while (idx < skip_clusters)
{
    clus = next_cluster(clus);
    if (clus < 2 || clus >= 0x0FFFFFF8U)
        return -1;
    idx++;
}
```

After a read, the cursor is advanced to the cluster containing the next byte.
A backward `lseek()` (or a read before `cur_clus_idx`) falls back to walking
from `first_cluster`. `fat32_write()` updates the same cursor when it appends
or fills gaps, so read-after-write stays correct.

This changes the internal API slightly: `fat32_read()` now takes
`FatFile *` instead of `const FatFile *`, because it updates the cursor.
The only callers are `src/kernel/file.c` and `src/kernel/elf.c`, both of which
already own mutable `FatFile` structures.

### Resident FAT cache

The 64 MB image has a FAT of a few hundred KB, which fits comfortably in the
2 MB `fat_ram_storage` buffer. `fat32_init()` reads it once with 4 KB
multi-block transfers and reports `fat_ram=on`:

```text
fat32: mounted (part_lba=2048, spc=1, root_clus=2, fat_ram=on)
```

`next_cluster()` then walks the chain from RAM instead of issuing an SD
command per FAT sector. If the FAT is larger than the static buffer, the
driver keeps the previous one-sector cache behavior.

### Why this matches the reference architecture

The reference `uva-os-world5` kernel uses FatFs plus a block buffer cache
(`bio.c` / `buf.h`) instead of issuing one raw sector operation per loop
iteration. The port does not import FatFs or a full buffer cache; it applies
the same idea at the FAT32 layer:

- coalesce adjacent sector reads into one multi-block transfer
- keep a per-file cursor so forward access is sequential
- keep the whole FAT resident when it fits, with a small sector cache as
  fallback

Together these changes remove the 98 kHz bus bottleneck and most per-sector
command overhead plus repeated FAT walks. The QEMU load time dropped from
roughly 90-120 seconds to about 9 seconds for a 4.2 MB WAD.

## 7.7 WAD I/O tuning

`w_file_stdc.c` still performs `fseek` + `fread` per lump. The FAT32 VFS reads
in 4 KB page chunks and now uses the per-file cluster cursor plus multi-sector
reads. If lump loading is still slow:

- load the WAD header/directory once and read lumps in larger chunks
- add a small read-ahead cache in the `FILE` layer
- increase `file_read()`'s chunk size above `PGSIZE` (it currently allocates
  one page of bounce memory per call)
- or replace `w_file_stdc.c` with a custom `w_file` backend that uses
  `open`/`lseek`/`read` directly and keeps a 64 KB buffer

Do not load the entire 4.2 MB WAD into the 6 MB zone unless you raise the zone
with `-mb 16` or larger. The port passes `-mb 16`.

### Verifying the speedup

```sh
make kernel
make sd
make run
```

Then type `doom` in the terminal (or click the panel button) and watch the
serial console. A tuned load reaches the following markers in order:

```text
W_Init: Init WADfiles.
 adding DOOM1.WAD
R_Init: Init DOOM refresh daemon - ...................
P_Init: Init Playloop state.
I_InitGraphics: Auto-scaling factor: 2
```

If `R_Init` spends a long time with no progress, check:

- the WAD is present in the FAT32 root
- `fat32_read()` is using the multi-sector path (temporary `kprintf()` around
  the `emmc_read_blocks()` count)
- `cur_clus_idx` advances on sequential reads instead of resetting to zero

## 7.8 Savegames and config

For the first port, Doom runs with defaults and without saving. If saving is
required:

- implement `remove`/`rename`/`mkdir` in the libc/FAT32 layer, or
- patch Doom's savegame path to write directly to the final filename, and
- ensure `.default.cfg`/`doomrc` writes to the root directory.

Config read failures are non-fatal; Doom falls back to built-in defaults.

## 7.9 Acceptance checklist

- [x] `doom` starts from the desktop terminal and reaches the menu.
- [x] The compositor **Doom** panel button starts `DOOM.ELF`.
- [x] Raw HID key press/release events reach `DG_GetKey()`.
- [x] The shareware WAD loads from FAT32 through `fopen`/`fseek`/`fread`.
- [x] No FP/SIMD trap, kernel panic, or stack overflow during startup.
- [x] Two independent Doom instances reach `I_InitGraphics` in separate windows.
- [x] Paint and terminal windows keep working while Doom runs.
- [ ] New Game enters a level and renders at a playable rate (next manual test).
- [ ] The Doom window can be moved/closed through the compositor.
- [ ] Re-running Doom after exit works.

The three unchecked items are manual gameplay/tuning checks. The port
infrastructure, startup path, and multi-instance launch are complete;
remaining work is performance, mouse support, sound isolation for multiple
windows, and savegames.
