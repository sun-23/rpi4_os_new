# Audio: USB Audio Class and PWM

Status: **Implemented** for sound effects on two output backends:

1. **USB Audio Class 1.0** USB DAC/speaker (preferred when present)
2. **BCM2711 PWM1** through the Pi 4 3.5 mm headphone jack (fallback)

Doom music is still not implemented.

Both backends expose the same user-facing device:

```text
/dev/audio
```

with a fixed format:

```text
48000 Hz, signed 16-bit little-endian, stereo interleaved
```

The generic front-end is `src/kernel/audio.c`:

```c
bool audio_ready(void);
isize audio_write_bytes(const void *buf, usize len);
```

It prefers USB audio when a UAC1 output endpoint is configured, then falls
back to PWM.

## 8.1 USB Audio Class 1.0

Files:

```text
src/kernel/usb_audio.c     64 KB PCM ring for USB output
src/kernel/usb_audio.h
src/kernel/xhci.c          UAC1 descriptor parsing + isochronous OUT
src/kernel/audio.c         /dev/audio dispatch
```

### Enumeration

`xhci_setup_audio()` parses the configuration descriptor after
`GET_DESCRIPTOR(Config)` and looks for:

- an Audio Streaming interface (`class 0x01`, subclass `0x02`) with
  `bAlternateSetting > 0`
- a Format Type I descriptor with 2 channels, 2-byte subframes, 16-bit
  resolution, and 48000 Hz
- an isochronous OUT endpoint (`bmAttributes & 3 == 1`, address OUT)

It then:

1. sends `SET_CONFIGURATION`
2. sends `SET_INTERFACE(interface, alternate = 1)`
3. configures the isochronous OUT endpoint with `Configure Endpoint`
4. submits 8 one-millisecond isochronous OUT TRBs

The endpoint context uses:

```text
EP type = Isoch OUT (1)
Max packet size = wMaxPacketSize (192 bytes for QEMU's usb-audio)
Interval = xhci_convert_interval(bInterval = 1)
Max ESIT payload = packet size
```

QEMU's USB audio device is 48000 Hz stereo S16, so one 1 ms packet is
`48000 * 2 * 2 / 1000 = 192` bytes.

### Streaming

`src/kernel/usb_audio.c` keeps a 64 KB ring. User writes copy S16 stereo
frames into it. The isochronous stream does **not** start at boot: the first
`/dev/audio` write calls `xhci_audio_start()`, which arms eight TRBs. This is
important because an always-armed audio stream floods the xHCI event ring and
can starve USB HID keyboard/mouse events.

On each isochronous completion, the xHCI event path calls
`usb_audio_fill_packet()` for one 192-byte packet, refills that DMA buffer,
and re-submits the TRB. If no PCM is available, the packet is zero-filled
silence. The TRB sets **SIA (Start Isoch ASAP)** so QEMU schedules the
isochronous transfers at the endpoint interval instead of using frame ID 0.

```text
/dev/audio -> usb_audio.c 64 KB ring -> 192-byte DMA packets
            -> xHCI isoch OUT (1 ms interval) -> USB DAC
```

Writes are non-blocking: if the ring is full, the write returns a short
count and the excess audio is dropped. This is deliberate - Doom must never
stall its render/input loop on audio. After the first write the endpoint keeps
eight packets in flight and sends silence when the ring is empty.

### QEMU test

```sh
make run-usb-audio
```

or, manually:

```sh
QEMU_AUDIODEV=none   # enumeration/stream test; no host sound
```

`make run-usb-audio` adds:

```text
-audiodev <backend>,id=snd0
-device usb-audio,bus=xhci.0,audiodev=snd0
```

The default backend is `coreaudio` on macOS, so the sound is audible. Use
`QEMU_AUDIODEV=none` for a silent enumeration/stream test, or
`QEMU_AUDIODEV=sdl` on hosts with QEMU SDL audio. Expected serial line:

```text
xhci: enumerated USB Audio on port 7 (slot 3, dci 2, 48000 Hz, 192 B/pkt)
```

The QEMU output was verified with the `wav` audio backend: running `tone`
produced non-zero 48000 Hz stereo PCM in the captured WAV file, and running
Doom produced SFX samples through the same path.

When the guest writes its first PCM sample, the kernel logs:

```text
usb_audio: first PCM write (N bytes)
```

If that line appears but the host is silent, QEMU is using
`-audiodev none` or the host output is muted/wrong. If it never appears, the
application is not producing PCM.

## 8.2 PWM headphone-jack fallback

Files:

```text
src/kernel/pwm_audio.c
src/kernel/pwm_audio.h
```

The Pi 4 3.5 mm jack uses **PWM1**, not the first PWM block:

| Item | Value |
|------|-------|
| PWM base | `0xFE20C800` (`PERIPH_BASE + 0x20C800`) |
| GPIO pins | GPIO40 = PWM0/left, GPIO41 = PWM1/right, ALT0 |
| PWM clock | 125 MHz (PLLD 750 MHz / 6) |
| Range | `round(125000000 / 48000)` = `2604` |
| PCM format | 48000 Hz, S16_LE, stereo |
| FIFO format | one 32-bit word per channel sample, left then right |

The driver starts the clock through the clock manager:

```text
CM_PWMCTL = PERIPH_BASE + 0x1010A0
CM_PWMDIV = PERIPH_BASE + 0x1010A4
```

The PWM control bits are:

```text
PWEN1 = bit 0, USEF1 = bit 5, CLRF1 = bit 6
PWEN2 = bit 8, USEF2 = bit 13
```

Do not use the older `USEF1 = bit 4` / `CLRF1 = bit 5` layout from some
BCM2835 examples.

PWM output uses a 64 KB kernel ring and an `audio` kernel thread that feeds
the FIFO. It does not use DMA, so it consumes one core while audio is playing.
USB audio is preferred when available.

### QEMU safety

QEMU `-M raspi4b` does not implement the BCM2711 PWM block. `pcie_init()`
records that the USB host is QEMU's `qemu-xhci` (`0x1b36:0x000d`) rather than
the Pi 4B VL805 (`0x1106:0x3483`). `pwm_audio_init()` checks
`pcie_is_qemu()` and disables PWM instead of touching the missing block.
A real Pi 4B always has the PWM hardware, so it is never probed with a
potentially disruptive MMIO read.

## 8.3 Test tone

`src/usr/tone.c` plays a 440 Hz square wave for two seconds:

```text
tone
```

Expected output on hardware:

```text
pwm_audio: ready rate=48000 Hz clock=125000000 Hz range=2604
tone: done (96000 frames)
```

In QEMU without USB audio:

```text
tone: /dev/audio is not available
```

With QEMU USB audio, `tone` streams through the USB isochronous endpoint.

## 8.4 Doom sound module

Files:

```text
third_party/doomgeneric/doomgeneric/i_rpi4sound.c
third_party/doomgeneric/doomgeneric/i_sound.c
third_party/doomgeneric/doomgeneric/Makefile.rpi4
```

The Doom build enables:

```make
-DFEATURE_SOUND -DDOOM_RPI4_SOUND
```

`DOOM_RPI4_SOUND` removes the SDL_mixer include and the SDL-only samplerate
variables from `i_sound.c`.

`i_rpi4sound.c` implements `DG_sound_module`:

- `Init` opens `/dev/audio`
- `GetSfxLumpNum` maps `DS*` SFX names to WAD lumps
- `StartSound` validates the DMX header and copies 8-bit unsigned mono PCM
- `Update` mixes up to 16 channels, resamples to 48000 Hz with 16.16
  fixed-point arithmetic, and writes S16 stereo
- `StopSound` / `SoundIsPlaying` / `UpdateSoundParams` manage channel state
- `DG_music_module` is a no-op stub; music stays disabled

The mixer is integer-only, so the no-FP Doom build
(`-mgeneral-regs-only -DDOOM_NO_FP`) remains valid.

## 8.5 Limitations

- **UAC1 output only.** UAC2, USB audio input, and composite HID+audio devices
  are not handled.
- **Fixed 48000 Hz S16 stereo.** No `ioctl` or alternate sample rates.
- **No feedback endpoint.** Packets are a fixed 192 bytes per 1 ms. This
  matches QEMU's usb-audio and adaptive/synchronous devices that accept that
  packet size; asynchronous DACs with an explicit feedback endpoint will need
  more work.
- **One audio device.** The first configured UAC1 output is used; there is no
  device selection or mixer.
- **No per-window audio isolation.** `/dev/audio` has no process ownership.
  If two Doom instances (or another sound app) write at the same time, their
  PCM chunks are serialized into the same kernel ring and interleave rather
  than being mixed per window. Focus-aware audio would require a compositor
  focus event or a per-client mixer.
- **No volume control.** Doom applies SFX volume/pan before writing.
- **PWM consumes one core** while playing; DMA would remove that.
- **Lazy start.** USB audio stays completely off until the first PCM write,
  so boot-time HID keyboard/mouse input is not starved by audio completion
  events. Once started, it streams continuously.
- **Hot unplug** disables USB audio and falls back to PWM if available.

## 8.6 Verification summary

QEMU:

```text
xhci: enumerated USB Audio on port 7 (slot 3, dci 2, 48000 Hz, 192 B/pkt)
```

The USB audio path was exercised with QEMU's `wav` backend; both the `tone`
program and Doom SFX produced non-zero PCM in the captured file.

On a physical Pi 4, verify the PWM fallback separately with headphones on the
3.5 mm jack:

```text
pwm_audio: ready rate=48000 Hz clock=125000000 Hz range=2604
```
