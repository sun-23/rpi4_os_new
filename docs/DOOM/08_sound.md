# PWM Audio and Doom Sound Effects

Status: **Implemented** for sound effects. Music is not implemented yet.

This is the first audio path for the Pi 4 3.5 mm headphone jack. It provides a
generic `/dev/audio` PCM device and a doomgeneric `sound_module_t` that mixes
Doom's DMX sound effects into that device.

## 8.1 Hardware path

The audio jack on the Raspberry Pi 4 is driven by **PWM1**, not the first PWM
block:

| Item | Value |
|------|-------|
| PWM base | `0xFE20C800` (`PERIPH_BASE + 0x20C800`) |
| GPIO pins | GPIO40 = PWM0/left, GPIO41 = PWM1/right, ALT0 |
| PWM clock | 125 MHz (PLLD 750 MHz / 6) |
| Range | `round(125000000 / 44100)` = `2834` |
| PCM format | 44100 Hz, signed 16-bit little-endian, stereo |
| FIFO format | one 32-bit word per channel sample, left then right |

The driver configures the clock manager directly:

```text
CM_PWMCTL = PERIPH_BASE + 0x1010A0
CM_PWMDIV = PERIPH_BASE + 0x1010A4
```

and starts the clock from PLLD (`source = 6`) with `DIVI = 6`. This matches the
known-working `uva-os-world5`/Circle PWM audio setup.

The PWM control bits are easy to get wrong:

```text
PWEN1 = bit 0, USEF1 = bit 5, CLRF1 = bit 6
PWEN2 = bit 8, USEF2 = bit 13
```

Do not use the older `USEF1 = bit 4` / `CLRF1 = bit 5` layout from some
BCM2835 examples.

## 8.2 Kernel interface: `/dev/audio`

Files:

```text
src/kernel/pwm_audio.c
src/kernel/pwm_audio.h
src/kernel/file.c        FD_AUDIO write path
src/kernel/syscall.c     /dev/audio open path
src/kernel/main.c        pwm_audio_init()
```

The device has a fixed format. A user program writes raw PCM:

```c
int fd = open("/dev/audio", O_WRONLY);
write(fd, pcm_bytes, length);
```

Rules:

- 44100 Hz, S16_LE, stereo interleaved.
- `length` should be a multiple of 4 bytes (one stereo frame).
- Writes are blocking when the 64 KB kernel ring buffer is full, so a writer
  naturally paces itself to playback.

The kernel keeps the PCM in a 64 KB ring buffer. A kernel thread named
`audio` copies chunks to the PWM FIFO:

```text
writer -> /dev/audio -> 64 KB ring -> audio thread -> PWM_FIF1 -> GPIO40/41
```

The first implementation does not use DMA. The audio thread busy-waits for
FIFO space, so it consumes one core while audio is playing. This is acceptable
on a 4-core Pi 4 and keeps the driver small. DMA is the obvious next
optimization.

## 8.3 QEMU safety

QEMU `-M raspi4b` does not implement the BCM2711 PWM block. A raw read of
`PWM_CTL` raises a same-EL data abort. The kernel therefore probes the block
with fault recovery:

- `pwm_audio_probe_fault()` is called from the synchronous exception handler.
- If the fault is inside the PWM page during the probe, the handler skips the
  single faulting `ldr` and returns.
- `pwm_audio_init()` then logs `PWM block is not present (QEMU?)` and disables
  audio instead of panicking.

This keeps `make run` booting normally. Real PWM audio must be tested on a
physical Pi 4 with headphones/speakers on the 3.5 mm jack.

## 8.4 Test tone

`src/usr/tone.c` is a shell program that plays a 440 Hz square wave for two
seconds:

```text
tone
```

Expected serial output on hardware:

```text
pwm_audio: ready rate=44100 Hz clock=125000000 Hz range=2834
...
tone: /dev/audio is not available     # QEMU
tone: done (88200 frames)             # hardware
```

In QEMU the first message is expected because PWM is absent.

## 8.5 Doom sound module

Files:

```text
third_party/doomgeneric/doomgeneric/i_rpi4sound.c
third_party/doomgeneric/doomgeneric/i_sound.c    (SDL include/bind guards)
third_party/doomgeneric/doomgeneric/Makefile.rpi4
```

The Doom build now enables:

```make
-DFEATURE_SOUND -DDOOM_RPI4_SOUND
```

`DOOM_RPI4_SOUND` prevents `i_sound.c` from requiring `<SDL_mixer.h>` and from
binding the SDL-only `use_libsamplerate` variables.

`i_rpi4sound.c` implements `DG_sound_module`:

- `Init` opens `/dev/audio`.
- `GetSfxLumpNum` maps `DS*` SFX names to WAD lumps.
- `StartSound` validates the DMX header, copies the 8-bit unsigned mono PCM
  out of the WAD lump, and starts the channel.
- `Update` mixes up to 16 channels into S16 stereo, resamples 11025 Hz DMX
  samples with 16.16 fixed-point arithmetic, and writes to `/dev/audio`.
- `StopSound`/`SoundIsPlaying`/`UpdateSoundParams` manage channel state.
- `DG_music_module` is a stub that reports failure; Doom falls back to no
  music.

The mixer does not use floating point, so it remains compatible with the
no-FP Doom build (`-mgeneral-regs-only -DDOOM_NO_FP`).

## 8.6 Limitations

- **No music.** The Doom MIDI/OPL music modules are not implemented.
- **No ioctl.** All clients use the fixed 44100 Hz S16 stereo format.
- **One core while playing.** CPU-fed FIFO; DMA/DREQ would remove this.
- **No volume control at the device level.** Doom applies its own SFX volume
  and stereo separation before writing PCM.
- **Channel swap.** The reference Pi driver swaps PWM channels on some models.
  The first port writes left then right; swap them in `pwm_feed()` if your
  hardware has L/R reversed.

## 8.7 Files and verification

Build:

```sh
make kernel
make doom
make sd
```

On hardware, boot, run `tone`, then `doom`. The serial log should show:

```text
pwm_audio: ready rate=44100 Hz clock=125000000 Hz range=2834
```

and Doom should print:

```text
rpi4sound: PWM audio initialized (44100 Hz S16 stereo)
S_Init: Setting up sound.
```

If `pwm_audio: PWM block is not present` appears in QEMU, that is expected.
