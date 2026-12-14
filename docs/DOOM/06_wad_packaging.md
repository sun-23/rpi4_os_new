# Step 6 - Doom ELF and WAD Packaging

Status: **Implemented**.

Doom needs two files on the FAT32 SD image:

```text
DOOM.ELF      the doomgeneric binary
DOOM1.WAD     shareware WAD (about 4.2 MB)
```

`DOOM.WAD` (registered, about 12 MB) also fits in the 64 MB image but is not
freely distributable. Use `DOOM1.WAD` for the first port.

Both names are valid FAT32 8.3 names. `fat32_open()` uppercases paths, so
lowercase names such as `doom1.wad` also resolve.

## 6.1 Vendor the Doom source

The upstream tree is vendored at:

```text
third_party/doomgeneric/
```

It contains the doomgeneric engine plus two port-specific files:

```text
third_party/doomgeneric/doomgeneric/Makefile.rpi4
third_party/doomgeneric/doomgeneric/doomgeneric_rpi4.c
```

`Makefile.rpi4` compiles the Doom source list, the platform file, and the
shared user runtime (`src/usr/ulib.c`, `src/usr/libc/libc.c`,
`src/usr/wl_client.c`) with:

```make
CFLAGS += -mgeneral-regs-only -DDOOM_NO_FP
```

It excludes `i_sdlsound.c`, `i_sdlmusic.c`, `mus2mid.c`, and all
`doomgeneric_sdl/xlib/win/...` platform files. `FEATURE_SOUND` is off, so
`i_sound.c` and `dummy.c` provide the sound stubs.

## 6.2 Download the WAD

The shareware WAD used for the port is available at:

```text
https://github.com/nneonneo/universal-doom/blob/main/DOOM1.WAD
```

Download the raw file to the path the makefile expects:

```sh
mkdir -p third_party/doomgeneric
curl -L -o third_party/doomgeneric/DOOM1.WAD \
  https://raw.githubusercontent.com/nneonneo/universal-doom/main/DOOM1.WAD
```

The WAD is listed in `.gitignore`, so the 4 MB data file is not committed.
The build works without it (the image is still created), but Doom will print
`IWAD file 'DOOM1.WAD' not found!` at runtime until the file is present.

## 6.3 Makefile targets

The repository makefile has a `doom` target:

```make
DOOM_DIR  := third_party/doomgeneric/doomgeneric
DOOM_ELF  := $(BUILD_DIR)/usr/DOOM.ELF
DOOM_WAD  ?= third_party/doomgeneric/DOOM1.WAD

doom: $(DOOM_ELF)

$(DOOM_ELF): $(DOOM_SRCS) ... $(USR_DIR)/user.ld
	$(MAKE) -C $(DOOM_DIR) -f Makefile.rpi4 CC="$(CC)" OUTPUT=$(abspath $@)
```

The SD image includes `DOOM.ELF` and, when present, `DOOM1.WAD`:

```make
SD_FILES := $(USR_ELFS) $(DOOM_ELF)
ifneq ($(wildcard $(DOOM_WAD)),)
SD_FILES += $(DOOM_WAD)
endif

$(SD_IMG): $(SD_FILES) tools/mkfs_fat32.py
	python3 tools/mkfs_fat32.py $@ $(SD_FILES)
```

Build commands:

```sh
make kernel
make doom          # optional; make sd also builds it
make sd
```

Expected artifacts:

```text
build/usr/DOOM.ELF
build/sd.img       (contains DOOM.ELF and DOOM1.WAD)
```

The FAT32 image has 64 MB total. The other user ELFs are small and the
shareware WAD plus Doom ELF fit comfortably.

## 6.4 Launching Doom

The compositor panel includes a **Doom** button. Clicking it spawns
`DOOM.ELF` through the normal client mechanism, giving Doom its own Wayland
pipes and a 640x400 surface.

From the terminal, run:

```text
doom
```

`sh.c` sends `WL_REQ_SPAWN` to the compositor instead of `exec()`ing Doom
directly. The compositor then calls:

```c
wl_launch_app("DOOM.ELF", "DOOM");
```

Both paths produce the same result. The `_start` in `doomgeneric_rpi4.c`
supplies:

```text
-iwad DOOM1.WAD -mb 16
```

so Doom does not need command-line arguments from the shell.

Each click or `doom` command starts a **new** independent instance; it does
not focus an existing window. The compositor supports multiple simultaneous
clients, so two Doom windows can run side by side, each with its own Wayland
pipes, 640x400 shared-memory surface, WAD file handle, and game state. Input
goes to the focused window (click a title bar to switch). The only shared
resource is `/dev/audio`, so two instances that play sound will interleave
their audio until focus-aware audio gating is added.

## 6.5 Path and config behavior

Doom's `D_FindWADByName()` checks the raw `-iwad` filename before searching
directories. With `-iwad DOOM1.WAD` and the WAD in the FAT32 root, the load
succeeds.

Config and savegame files may resolve to names such as:

```text
.default.cfg
doomrc
doomsav0.dsg
```

They are valid 8.3 names. Until `remove`/`rename`/`mkdir` are implemented
(the Step 3 stubs), saving may fail; the game still boots and plays. Doom
writes `saving config in .default.cfg` and continues even when the write
fails. A later enhancement can add FAT32 unlink/rename support or write
saved games directly to their final name.

## 6.6 Verify the image

After building:

```sh
make kernel
make doom
make sd
```

Boot and run:

```text
ls
```

Expected entries include `DOOM.ELF` and `DOOM1.WAD` alongside the existing
ELF files. The kernel prints the root directory during boot, which is another
quick way to confirm the 8.3 names:

```text
  DOOM    ELF  (1982080 bytes)
  DOOM1   WAD  (4196020 bytes)
```

If Doom reports `IWAD file 'DOOM1.WAD' not found`, check:

- the WAD is in `third_party/doomgeneric/DOOM1.WAD` before `make sd`
- the WAD appears in the kernel's FAT32 root listing
- `fopen()` in Step 3 can open the file
- the `-iwad` argument is still in `_start`
