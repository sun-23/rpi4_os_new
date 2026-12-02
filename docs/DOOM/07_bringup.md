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
| Screen updates very slowly | full-window commit plus QEMU display emulation; WAD reads | compositor damage rect, WAD caching, QEMU vs hardware |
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

Do not call `fb_flush` for the full 1920x1080 screen from Doom. The
compositor already handles damage tracking.

The window is created by `wl_create_surface(&surface, 1, 640, 400, "DOOM")`
when the compositor spawns `DOOM.ELF`. Closing the window sends
`WL_EVT_CLOSE`; `DG_DrawFrame()` calls `wl_destroy_surface()` and `exit(0)`.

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
| desktop and shell ready | about 7-9 seconds after boot |
| `doom` command to `I_InitGraphics` before FAT32 tuning | roughly 90-120 seconds |
| `doom` command to `I_InitGraphics` after FAT32 tuning | about 32-47 seconds |

QEMU uses TCG, so these numbers are much slower than a Pi 4. They are useful
for comparing changes, not for predicting real hardware performance.

## 7.6.1 Why loading the WAD was slow

`w_file_stdc.c` does one `fseek()` + `fread()` per WAD lump. In this OS the
call chain is:

```text
fread() -> read() -> file_read() -> fat32_read() -> fat32_read_locked()
```

The original `fat32_read_locked()` had two expensive properties:

1. It issued one `emmc_read_blocks(lba + s, 1, sec)` command for every
   512-byte sector. A 4 KB cluster therefore cost eight SDHCI command/IRQ
   round trips instead of one multi-block transfer.
2. It started from `file->first_cluster` and followed the FAT chain to
   `offset / bytes_per_cluster` on every call. Doom's `W_Init` reads many
   lumps in increasing offset order, so this repeated the same FAT walk for
   every lump.

## 7.6.2 Implemented speedups

`src/kernel/fat32.c` now has two changes.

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

### Why this matches the reference architecture

The reference `uva-os-world5` kernel uses FatFs plus a block buffer cache
(`bio.c` / `buf.h`) instead of issuing one raw sector operation per loop
iteration. The port does not import FatFs or a full buffer cache; it applies
the same idea at the FAT32 layer:

- coalesce adjacent sector reads into one multi-block transfer
- keep a per-file cursor so forward access is sequential
- keep a small FAT-sector cache for metadata

For a 4.2 MB WAD this removes most of the per-sector command overhead and
most repeated FAT walks, which is why the QEMU load time dropped from roughly
90-120 seconds to 32-47 seconds.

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
- [ ] New Game enters a level and renders at a playable rate (next manual test).
- [ ] The Doom window can be moved/closed through the compositor.
- [ ] Re-running Doom after exit works.
- [ ] The rest of the desktop (terminal, paint) still works while Doom runs.

The last four are manual gameplay/tuning checks. The port infrastructure and
startup path are complete; remaining work is performance, mouse support,
sound, and savegames.
