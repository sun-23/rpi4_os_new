# Terminal Resize and Scrollback

Status: **Implemented.** The compositor's terminal (`wl_term.elf`) can be
resized with the mouse and has a scrollback buffer with a right-hand
scrollbar.

## Using it

- **Resize:** drag the small grip at the bottom-right corner of a terminal
  window. The window resizes when the mouse button is released.
- **Scrollbar:** the strip on the right edge shows the visible part of the
  scrollback. Click or drag it to move through history.
- **Keyboard:** PageUp/PageDown scroll one screen; Shift+Up/Shift+Down scroll
  one line; Shift+Home goes to the oldest line; Shift+End jumps to the tail.
- **Follow mode:** when the view is at the tail, new output scrolls
  automatically. Scrolling up leaves the view where it is, so new output does
  not pull it away.
- **Close:** the `X` in the title bar still destroys the surface and exits.

Mouse clicks inside the text area are ignored; the shell is keyboard driven.

## Implementation

The protocol adds `WL_EVT_RESIZE` (`a=new_w`, `b=new_h`). Resizing is a
compositor-driven operation:

1. The compositor hit-tests the bottom-right 16x16 content grip. While the
   mouse is down it tracks the requested size and clamps it to at least
   320x200 and at most 500,000 pixels (the shared-memory regions are capped at
   512 pages / 2 MiB). Only clients that marked their surface resizable
   (`req.d = 1`) get a grip.
2. On release the compositor updates the window dimensions, damages the old
   and new rectangles, and sends `WL_EVT_RESIZE` to the client.
3. `wl_term` reuses its preallocated 1000x500 shared-memory region, updates
   `surf.w`/`surf.h` with `wl_set_surface_size()` and re-renders. No new
   shared-memory region is created, so resizing cannot leak or race region
   ids.
4. The terminal recomputes `cols` and `rows` from the new surface:
   `cols = (w - 12 - 14) / 18`, `rows = (h - 12) / 26`.

The surface layout is:

```text
+--------------------------------------+---+
| text area (cols x rows)              | S |
|                                      | C |
|                                      | R |
|                                      | O |
|                                      | L |
|                                      | L |
+--------------------------------------+---+
```

The scrollback stores up to 512 lines of up to 200 characters. Lines are
wrapped using the width that was active when they were written; resizing does
not reflow existing text. Render only draws the visible window
(`view_top .. view_top + rows - 1`). The scrollbar track is
`PAD + surf.h - 2*PAD` tall; the thumb is proportional to
`rows / total_lines` and moves with `view_top / (total_lines - rows)`.

## Limits

- No mouse-wheel event is delivered by the compositor yet; use the scrollbar
  or PageUp/PageDown.
- Resize is applied on button release, not live while dragging.
- The scrollback is fixed at 512 lines and 200 columns; older lines are
  dropped.
- Text is not reflowed on resize.
- The maximum surface is 500,000 pixels (about 2 MiB of shared memory).

## Code map

| File | Role |
|------|------|
| `src/usr/compositor.c` | resize grip, `WL_EVT_RESIZE`, shm swap |
| `src/usr/wl_proto.h` | `WL_EVT_RESIZE` event |
| `src/usr/wl_client.c` / `wl_client.h` | `wl_create_surface_max()`, `wl_set_surface_size()` |
| `src/usr/wl_term.c` | scrollback, scrollbar, reflow of dimensions, key/mouse handling |
