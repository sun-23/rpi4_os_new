# Shutdown and Reboot

Status: **Implemented** - `shutdown`/`poweroff` halts the Pi 4 and
`reboot` performs a watchdog reset. Shutdown behavior (green ACT LED blinks a
few times, then off) verified on physical Raspberry Pi 4B.

This document describes the user interface, the syscall path, and the
BCM2711 power-management sequence used by the kernel.

## User interface

From the terminal:

```text
shutdown
poweroff
reboot
```

`shutdown` and `poweroff` are aliases. `reboot` restarts the board. All three
are shell built-ins, so they work even if the FAT32 root is not mounted.

The compositor panel also has two buttons:

| Button   | Position (px) | Action |
|----------|---------------|--------|
| Reboot   | 500..595      | `system_reboot()` |
| Shutdown | 604..719      | `system_shutdown()` |

The buttons are drawn in `draw_top_panel()` and handled in the panel click
block in `src/usr/compositor.c`.

## Syscall and user API

| Layer | Shutdown | Reboot |
|-------|----------|--------|
| Syscall number | `SYS_shutdown` = 414 | `SYS_reboot` = 415 |
| Kernel handler | `power_off()` | `reboot()` |
| User wrapper | `system_shutdown()` | `system_reboot()` |
| Shell built-in | `shutdown`, `poweroff` | `reboot` |

The user wrappers are declared `noreturn`: they call the syscall, then loop on
`yield()` in case the kernel ever returns.

## Hardware mechanism

There is no board-wide "power off" register on BCM2711. The kernel uses the
same mechanism as the Linux `bcm2835_wdt` driver:

1. **Shutdown only:** set the Raspberry Pi halt marker in `PM_RSTS`:
   `PM_RSTS = old | PM_PASSWORD | 0x555`.
2. Program the watchdog timeout: `PM_WDOG = PM_PASSWORD | 10`.
3. Arm a full reset: `PM_RSTC = PM_PASSWORD | FULL_RESET (0x20)`.

The watchdog then resets the SoC. `bootcode.bin` sees the halt marker and
powers down most of the chip instead of rebooting. A normal reboot is the same
watchdog reset **without** step 1.

```mermaid
sequenceDiagram
    participant App as Shell / compositor
    participant Kernel as Syscall handler
    participant PM as BCM2711 PM block
    participant FW as bootcode.bin

    App->>Kernel: SYS_shutdown (414)
    Kernel->>PM: PM_RSTS |= PASSWORD | 0x555
    Kernel->>PM: PM_WDOG = PASSWORD | 10
    Kernel->>PM: PM_RSTC = PASSWORD | FULL_RESET
    PM-->>FW: watchdog reset
    FW->>FW: halt marker present -> power down
```

For `reboot`, the `PM_RSTS` write is skipped and the firmware performs a
normal boot.

### Registers

The PM block is at physical `0xFE100000` (high-peripheral alias of
`0x7E100000`), mapped through the kernel direct map with `P2V()`.

| Register | Offset | Value written |
|----------|--------|---------------|
| `PM_RSTC` | `0x1C` | `PASSWORD \| 0x20` (full reset) |
| `PM_RSTS` | `0x20` | `old \| PASSWORD \| 0x555` (shutdown only) |
| `PM_WDOG` | `0x24` | `PASSWORD \| 10` |

`PM_PASSWORD` is `0x5A000000`. The watchdog timeout is in ticks of the
65536 Hz PM clock, so 10 ticks is about 150 microseconds.

### Why not mailbox `SET_POWER_STATE`?

The firmware property interface defines device id `0` as the **SD card**, not
the board. Sending `SET_POWER_STATE` with device `0` and state `0` returns
success after powering off the SD card, while the Pi keeps running. That was
the original failure:

```text
power: requesting power off
power: firmware did not power off, halting
```

`power.c` therefore does not use the mailbox for shutdown. The unused mailbox
power-state helper was removed.

## Expected behavior on the Pi 4

Shutdown:

- The kernel prints `power: halting`.
- The green ACT LED blinks a few times (typically 3-5) and then turns off.
- The red PWR LED may stay lit because the PMIC is not fully cut. This matches
  Linux `poweroff` on the Pi 4.
- The board stays halted until power is removed and reapplied.

Reboot:

- The kernel prints `power: rebooting`.
- The green LED blinks and the board boots normally instead of staying off.

QEMU does not model the BCM2711 PM/watchdog block, so the final power state
must be tested on real hardware.

## Limitations

- This is a firmware-assisted halt, not a full PMIC power cut. The red PWR LED
  can remain on.
- There is no graceful process teardown, no `sync()`, and no shutdown hook.
  FAT32 writes are already write-through, but a save in progress can still be
  lost.
- The watchdog produces a hard reset, so no user process gets a chance to run
  cleanup code.
- If `shutdown` was attempted and the board did not power off, `PM_RSTS` may
  already contain the halt marker. A later `reboot` in the same power session
  can then halt instead of rebooting; power-cycle the board once.

## Code map

| File | Role |
|------|------|
| `src/kernel/power.c` | `power_off()`, `reboot()`, `pm_watchdog_reset()` |
| `src/kernel/power.h` | Kernel prototypes (`noreturn`) |
| `src/kernel/syscall.h` | `SYS_shutdown` (414), `SYS_reboot` (415) |
| `src/kernel/syscall.c` | Syscall dispatch to `power_off()`/`reboot()` |
| `src/usr/os_lib.h` / `os_lib.c` | `system_shutdown()`, `system_reboot()` |
| `src/usr/sh.c` | `shutdown`, `poweroff`, `reboot` built-ins |
| `src/usr/compositor.c` | Panel buttons and click handling |
