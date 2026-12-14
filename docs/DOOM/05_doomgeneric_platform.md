# Step 5 - Doomgeneric Platform Layer

Status: **Implemented** in `third_party/doomgeneric/doomgeneric/doomgeneric_rpi4.c`.

The platform file implements the six functions doomgeneric requires:

```c
void DG_Init(void);
void DG_DrawFrame(void);
void DG_SleepMs(uint32_t ms);
uint32_t DG_GetTicksMs(void);
int DG_GetKey(int *pressed, unsigned char *key);
void DG_SetWindowTitle(const char *title);
```

It also defines `_start`, because the user linker script
(`src/usr/user.ld`) enters at `_start` and there is no hosted C runtime.

Do not use `doomgeneric_sdl.c`, `doomgeneric_xlib.c`, or
`doomgeneric_linuxvt.c`. They depend on SDL, X11, `/dev/fb0` ioctls, or
`/dev/tty0`, none of which this OS provides.

## 5.1 Display surface

`DG_Init()` creates one 640x400 Wayland client surface:

```c
static WlSurface surface;

void DG_Init(void)
{
    if (!wl_create_surface(&surface, 1, DOOMGENERIC_RESX,
                           DOOMGENERIC_RESY, "DOOM"))
        exit(1);

    keyq_r = 0;
    keyq_w = 0;
}
```

The compositor creates a 640x400 window and redraws only the damaged
rectangle. Doom renders 320x200 internally and doomgeneric scales it 2x to
640x400, so no compositor-side scaling is needed.

## 5.2 Drawing a frame

Doom's `cmap_to_fb()` writes 32-bit `0x00RRGGBB` pixels. The compositor expects
opaque ARGB, so `DG_DrawFrame()` ORs in `0xFF000000`:

```c
void DG_DrawFrame(void)
{
    WlMsg ev;
    while (wl_poll_event(&ev))
    {
        if (ev.opcode == WL_EVT_CLOSE)
        {
            wl_destroy_surface(&surface);
            exit(0);
        }
    }

    for (int y = 0; y < DOOMGENERIC_RESY; y++)
    {
        const uint32_t *src = DG_ScreenBuffer + y * DOOMGENERIC_RESX;
        uint32_t *dst = surface.pixels + y * DOOMGENERIC_RESX;
        for (int x = 0; x < DOOMGENERIC_RESX; x++)
            dst[x] = src[x] | 0xFF000000u;
    }

    wl_commit(&surface, 0, 0, DOOMGENERIC_RESX, DOOMGENERIC_RESY);
}
```

Draining `wl_poll_event()` in the frame path keeps the compositor-to-client
pipe from filling, handles the window close button, and receives raw key
press/release events (`WL_EVT_RAWKEY`) from the compositor. The compositor
sends these only to the focused window, so typing in the terminal no longer
controls Doom when Doom is not focused.

## 5.3 Time and sleep

`SysInfo.uptime` is in milliseconds:

```c
uint32_t DG_GetTicksMs(void)
{
    SysInfo si;
    if (sysinfo(&si) < 0)
        return 0;
    return (uint32_t)si.uptime;
}

void DG_SleepMs(uint32_t ms)
{
    if (ms)
        usleep((unsigned int)ms * 1000U);
}
```

`usleep()` in the Step 3 libc polls `sysinfo()` and calls `yield()`, so Doom's
35 Hz tic loop does not busy-spin all four cores.

## 5.4 Keyboard mapping

The compositor reads raw 3-byte HID events from `/dev/kbd0` and forwards them
to the focused Wayland client as `WL_EVT_RAWKEY` (`a=usage`, `b=pressed`,
`c=modifiers`). `DG_DrawFrame()` stores them in a 64-entry queue, and
`DG_GetKey()` pops one event and maps the HID usage to a Doom keycode.
Doomgeneric's `TranslateKey()` is a no-op in this tree, so the platform must
return Doom keys directly.

```c
typedef struct { u8 usage; u8 pressed; u8 modifiers; } KeyEvent;
```

Mapping:

| HID usage | Doom key |
|-----------|----------|
| `0x04..0x1D` | `'a'..'z'` |
| `0x1E..0x26` | `'1'..'9'` |
| `0x27` | `'0'` |
| `0x28` | `KEY_ENTER` |
| `0x29` | `KEY_ESCAPE` |
| `0x2A` | `KEY_BACKSPACE` |
| `0x2B` | `KEY_TAB` |
| `0x2C` | `KEY_USE` (Space) |
| `0x2D`, `0x2E` | `KEY_MINUS`, `KEY_EQUALS` |
| `0x4F..0x52` | `KEY_RIGHTARROW`, `KEY_LEFTARROW`, `KEY_DOWNARROW`, `KEY_UPARROW` |
| `0xE0`/`0xE4` | `KEY_FIRE` (Ctrl) |
| `0xE1`/`0xE5` | `KEY_RSHIFT` (Shift) |
| `0xE2`/`0xE6` | `KEY_LALT` (Alt) |
| `0x3A..0x45` | `KEY_F1..KEY_F12` |

Doomgeneric's `i_input.c` tracks `KEY_RSHIFT` press/release itself, so the
platform returns lowercase letters and unshifted punctuation.

The terminal/console ASCII path in `usbhid.c` also handles Caps Lock: usage
`0x39` toggles a per-keyboard `caps_lock` state, letters use
`shift XOR caps_lock`, and punctuation/digits use Shift only. Shift+letter
still works normally, and pressing Caps Lock again returns to lowercase.

```c
int DG_GetKey(int *pressed, unsigned char *key)
{
    RawKey ev;
    if (kbd_fd < 0)
        return 0;
    if (read(kbd_fd, &ev, sizeof(ev)) != (i64)sizeof(ev))
        return 0;

    unsigned char dk = hid_to_doom(ev.usage);
    if (dk == 0)
        return 0;

    *pressed = ev.pressed ? 1 : 0;
    *key = dk;
    return 1;
}
```

## 5.5 `_start`

The kernel passes `argc` in `x0` and `argv` in `x1`, but the port uses a fixed
argument vector so the WAD path is predictable:

```c
void _start(void)
{
    static char *argv[] = {
        "DOOM.ELF",
        "-iwad", "DOOM1.WAD",
        "-mb", "16",
        0,
    };

    doomgeneric_Create(5, argv);

    for (;;)
        doomgeneric_Tick();
}
```

`-mb 16` raises Doom's zone to 16 MB. The Step 2 heap grows with `sbrk()`, and
the loaded ELF's BSS plus the 1 MB `DG_ScreenBuffer` fit below the 128 KB user
stack at `0x80000000`.

## 5.6 Launching the game

The shell runs inside `wl_term` and used to close fds 3 and 4, so a child
started with `exec("DOOM.ELF")` would not have a Wayland connection. The port
therefore launches Doom through the compositor:

- `wl_proto.h` adds `WL_REQ_SPAWN = 4`.
- `sh.c` recognises `doom` / `DOOM` / `doom.elf` and writes a `WL_REQ_SPAWN`
  message to fd 4. `wl_term` now keeps fds 3/4 open for its shell child.
- `compositor.c` handles `WL_REQ_SPAWN` by calling
  `wl_launch_app("DOOM.ELF", "DOOM")` (a thin wrapper over
  `wl_spawn_client()`), which creates fresh pipes and `dup2()`s them to fds 3
  and 4 in the new child.
- The compositor panel also has a **Doom** button at `x=386..478` that calls
  `wl_launch_app("DOOM.ELF", "DOOM")` directly.

Each launch creates a new client; there is no singleton or
focus-the-existing-window path. Two Doom windows can therefore run at once,
each with its own pipes, 640x400 surface, WAD handle, and game state. Input
goes to the focused window (click a title bar to switch), and the other
instance keeps running. The compositor supports up to 8 simultaneous clients;
the kernel `NOFILE` table is 32 so it can hold 7 base fds plus 2 pipe fds per
client. See `docs/DOOM/07_bringup.md` section 7.5.1 and
`docs/driver_and_display_improvements.md` section 4.6 for the multi-client
details and the `/dev/audio` interleaving caveat.

Raw key events are routed through the compositor. `compositor.c` opens
`/dev/kbd0`, reads `KeyEvent` records, and sends `WL_EVT_RAWKEY` to the
topmost window only. This makes keyboard focus work correctly: pressing keys
while the terminal is focused goes to the shell, not to Doom. The terminal
continues to use the ASCII `WL_EVT_KEY` stream.

## 5.7 `DG_SetWindowTitle`

The compositor surface title is fixed at creation for this port:

```c
void DG_SetWindowTitle(const char *title)
{
    (void)title;
}
```

## 5.8 Sound

Audio is separate from the platform layer. Doom's SFX module is
`i_rpi4sound.c` and writes PCM to the kernel `/dev/audio` device. See
[`08_sound.md`](08_sound.md) for the PWM hardware path, format, and
limitations.
