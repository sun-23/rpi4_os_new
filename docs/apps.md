# Files and Notes Applications

Status: **Implemented.** The top panel has **Files** and **Notes** buttons.
FAT32 create/write/read was verified in QEMU (`open(O_CREAT|O_TRUNC)` +
`write` + `read` returned the expected bytes), so Notes can save files.

## Files (file explorer)

Launch with **Files** in the top panel.

- The path bar shows the current directory; it starts at `/`.
- **Up**, **Home** (`/`) and **Refresh** buttons are in the top bar.
- Directories are marked `[D]` and show in blue; files are `[F]` with their
  size.
- Single-click selects; double-click opens a directory (double-click timing
  is 500 ms).
- Keyboard: Up/Down select, Enter opens the selected directory, Backspace
  goes to the parent, PageUp/PageDown scroll, Home button returns to `/`.
- A right-hand scrollbar appears when the directory has more than one screen
  of entries.
- Hidden FAT entries (`.`/`..` and dotfiles) are filtered out.
- The explorer lists one `getdents` batch (up to 32 entries per directory),
  which is enough for this image's root and small subdirectories.

It does not launch a file by type and does not create/rename/delete entries;
use the shell (`mkdir`, `rm`) or a future toolbar for that.

## Notes (text editor)

Launch with **Notes** in the top panel.

- The path field defaults to `/NOTE.TXT`; the file is loaded at startup if it
  exists.
- Click the path field to edit the full save path. The text area is the normal
  editing focus.
- **Browse** opens a folder picker. It lists directories in the current
  folder; click a folder to enter it, `..` to go up, **Select** to use the
  current folder in the path, or **Cancel**/Esc to close the picker.
- **Load** reads the path into the editor.
- **Save** creates/truncates the path and writes the buffer. The status line
  reports success, "cannot create file", or a short write.
- **New** clears the buffer without saving.
- Keyboard in the text area: printable ASCII inserts, Enter inserts a newline,
  Backspace/Delete remove, arrows move, Home/End move within a line,
  PageUp/PageDown move by a screen.
- The editor stores up to 16 KiB. Lines are clipped horizontally at the
  window width (no soft wrap). There is no selection, copy/paste or undo.

The file system is FAT32 8.3: a name such as `/NOTES/MYNOTE.TXT` is stored
with an 8.3 short name. Create `/NOTES` with the shell first:

```text
mkdir /NOTES
```

Then in Notes: **Browse** to `/NOTES`, **Select**, edit the file name in the
path field, and **Save**.

## Panel layout

| Button | x range |
|--------|---------|
| Web | 728..819 |
| Files | 828..919 |
| Notes | 928..1019 |

## Code map

| File | Role |
|------|------|
| `src/usr/wl_explorer.c` | `open`/`getdents` directory listing, path navigation, double-click, scrollbar |
| `src/usr/wl_notes.c` | text buffer, cursor/editing, path field, folder picker, load/save |
| `src/usr/compositor.c` | **Files** and **Notes** panel buttons |
| `src/usr/wl_client.c` | Wayland surfaces and commits |
| `src/kernel/syscall.c` | `getdents64`, `open`, `read`, `write`, `mkdir`, `unlink` |
