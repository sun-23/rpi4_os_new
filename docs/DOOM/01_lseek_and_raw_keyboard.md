# Step 1 - `lseek` and Raw Keyboard Events

Status: **Implemented** in the current tree.

Without these two interfaces Doom cannot load its WAD or receive movement
keys. They are the first dependency for almost every later step.

## 1.1 Why Doom needs `lseek`

Doom's WAD backend (`w_file_stdc.c`) does:

```c
fseek(stdc_wad->fstream, offset, SEEK_SET);
result = fread(buffer, 1, buffer_len, stdc_wad->fstream);
```

It also calls `M_FileLength()`:

```c
savedpos = ftell(handle);
fseek(handle, 0, SEEK_END);
length = ftell(handle);
fseek(handle, savedpos, SEEK_SET);
```

The old VFS only had a sequential `File.off` updated by `read`/`write`.
There was no way to seek to a WAD lump, so this had to be added first.

### Kernel changes

- `src/kernel/syscall.h`
  - `SYS_lseek = 407`
- `src/kernel/file.h`
  - `SEEK_SET = 0`, `SEEK_CUR = 1`, `SEEK_END = 2`
  - `isize file_lseek(File *f, i64 offset, int whence);`
- `src/kernel/file.c`
  - `file_lseek()` supports regular FAT32 files only:

```c
isize file_lseek(File *f, i64 offset, int whence)
{
    if (!f || f->type != FD_FAT32 || f->is_dir)
        return -1;

    i64 base;
    switch (whence)
    {
    case SEEK_SET: base = 0; break;
    case SEEK_CUR: base = (i64)f->off; break;
    case SEEK_END: base = (i64)f->fat.size; break;
    default: return -1;
    }

    i64 next = base + offset;
    if (next < 0 || next > 0xFFFFFFFFLL)
        return -1;

    f->off = (u32)next;
    return (isize)next;
}
```

- `src/kernel/syscall.c`
  - `sys_lseek()` validates the fd and calls `file_lseek()`.
  - Dispatches `SYS_lseek`.

### User API

- `src/usr/ulib.h`
  - `SYS_lseek`, `SEEK_*`, `i64 lseek(int fd, i64 offset, int whence);`
- `src/usr/ulib.c`
  - `lseek()` wrapper using `syscall3(SYS_lseek, ...)`.

### Notes

- `File.off` is `u32`; WAD files are well below 4 GB.
- Pipes, console, framebuffer, and raw input devices are streams and return
  `-1` from `lseek`.
- `fat32_read()` already accepts an arbitrary byte offset; `lseek` only
  updates the current offset used by `read`/`fread`.
- A later `fopen`/`fseek`/`ftell` layer in Step 3 can build directly on this
  syscall.

## 1.2 Why Doom needs raw keyboard events

The old `/dev/console` path delivers only ASCII key-down characters. Doom
needs:

- key press **and** key release
- arrow keys, Escape, Enter, Tab, Backspace
- Ctrl, Shift, Alt
- F1-F12 and other non-ASCII keys

Doomgeneric's `i_input.c` also has its `at_to_doom` translation disabled
(`TranslateKey()` returns the key unchanged), so `DG_GetKey()` must return
Doom keycodes such as `KEY_FIRE`, `KEY_USE`, `KEY_RSHIFT`, and
`KEY_UPARROW`, not raw HID usage IDs.

### Kernel changes

- `src/kernel/usbhid.h`
  - New `KeyEvent` structure:

```c
typedef struct {
    u8 usage;      // HID Usage ID (0x04..0xE7)
    u8 pressed;    // 1 = key-down, 0 = key-up
    u8 modifiers;  // boot keyboard modifier byte
} KeyEvent;

bool key_read_event(KeyEvent *out, bool nonblock);
```

- `src/kernel/usbhid.c`
  - New `key_rx` ring (`KEY_BUF_SIZE = 128`) protected by `key_rx.lock`.
  - `key_push_locked()` enqueues a raw event and wakes sleepers.
  - `key_read_event()` mirrors `mouse_read_event()`; it blocks unless
    `nonblock` is set.
  - `usbhid_handle_report()` now compares the new 6-key array and modifier
    byte against the previous report:
    - modifier press/release events for HID usages `0xE0..0xE7`
    - key-up for keys that disappeared
    - key-down for new keys
    - the original ASCII console events are still generated for keys below
      usage 64, so `wl_term`/`sh` continue to work
  - Lock order is `kbd_rx.lock` then `key_rx.lock`; there is no reverse order.

- `src/kernel/file.h`
  - `FD_KBD0`
- `src/kernel/syscall.c`
  - `/dev/kbd0` open path (`FD_KBD0`, readable, honors `O_NONBLOCK`)
- `src/kernel/file.c`
  - `file_read()` handles `FD_KBD0` by returning one 3-byte `KeyEvent`.

### User API

`/dev/kbd0` is a raw device; open it with:

```c
int fd = open("/dev/kbd0", O_RDONLY | O_NONBLOCK);
KeyEvent ev;
while (read(fd, &ev, sizeof(ev)) == sizeof(ev)) {
    // ev.usage, ev.pressed, ev.modifiers
}
```

Include `KeyEvent` via `usbhid.h` only in kernel code. User code can define a
matching 3-byte structure or a small header in the Doom port.

### Mapping HID usage to Doom keys

The Doom platform layer should map:

| HID usage | Doom key |
|-----------|----------|
| 0x04..0x1D | `'a'..'z'` |
| 0x1E..0x27 | `'1'..'0'` |
| 0x28 | `KEY_ENTER` |
| 0x29 | `KEY_ESCAPE` |
| 0x2A | `KEY_BACKSPACE` |
| 0x2B | `KEY_TAB` |
| 0x2C | `KEY_USE` |
| 0x4F | `KEY_RIGHTARROW` |
| 0x50 | `KEY_LEFTARROW` |
| 0x51 | `KEY_DOWNARROW` |
| 0x52 | `KEY_UPARROW` |
| 0xE0 or 0xE4 | `KEY_FIRE` |
| 0xE1 or 0xE5 | `KEY_RSHIFT` |
| 0xE2 or 0xE6 | `KEY_LALT` |
| 0x3A..0x45 | `KEY_F1`..`KEY_F12` equivalents |

The exact F-key values follow doomgeneric's
`doomgeneric_linuxvt.c` (`DOOM_KEY_F1 = 0x80 + 0x3b`, etc.).

## Verification

The temporary `testdoom` program was run in QEMU and removed afterwards. It
confirmed:

```text
testdoom: size=98760
testdoom: hdr=0x0000007f0x000000450x0000004c0x00000046
testdoom: class=0x000000020x00000001
testdoom: key=0x00000052 pressed=1 mods=0x00000000   /* Up arrow */
testdoom: key=0x00000052 pressed=0 mods=0x00000000
testdoom: key=0x000000e0 pressed=1 mods=0x00000001   /* Left Ctrl */
testdoom: key=0x000000e0 pressed=0 mods=0x00000000
testdoom: key=0x0000002c pressed=1 mods=0x00000000   /* Space */
testdoom: key=0x0000002c pressed=0 mods=0x00000000
```

`size=98760` matched `build/usr/ls.elf`, and the ELF header/class/data bytes
were read at the correct offsets. Press and release events for letters,
arrows, Ctrl, and Space were all delivered. No kernel panic occurred.

Build and boot:

```sh
make kernel
make sd
```

Expected:

- Existing terminal input still works (`ls` from the shell).
- No `[SYNC EXCEPTION]` or `[KERNEL PANIC]`.
- A test program reading `/dev/kbd0` receives key-down and key-up events for
  letters, arrows, Ctrl, Shift, and Alt.

A minimal raw-key test program:

```c
#include "ulib.h"

typedef struct { u8 usage, pressed, modifiers; } RawKey;

void _start(void)
{
    int fd = open("/dev/kbd0", O_RDONLY);
    RawKey ev;
    while (read(fd, &ev, sizeof(ev)) == sizeof(ev)) {
        printf("usage=%x pressed=%d mods=%x\n",
               ev.usage, ev.pressed, ev.modifiers);
    }
    exit(0);
}
```

Put it in the SD image temporarily and run it from the shell.

The actual Doom platform layer no longer opens `/dev/kbd0` directly. The
compositor opens it, reads one `KeyEvent` per call, and forwards
`WL_EVT_RAWKEY` to the focused window. Doom's `DG_DrawFrame()` queues those
events and `DG_GetKey()` maps HID usages to Doom keycodes, returning press and
release separately. The terminal launch path uses the compositor
(`WL_REQ_SPAWN`), so the shell itself does not need to keep the raw keyboard
device open.
