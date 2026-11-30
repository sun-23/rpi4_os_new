# Step 4 - Floating Point / SIMD Policy

Status: **Implemented** using **Option B** (no-FP Doom build).

The kernel enables FP/SIMD in `src/kernel/boot.S`:

```asm
msr cpacr_el1, #(3 << 20)   // FPEN = 0b11
```

but it does **not** save or restore `q0-q31`, `fpcr`, or `fpsr` when switching
processes. Doom's gameplay is fixed-point, so the first port avoids FP/SIMD
instead of adding a kernel context-switch path.

## What was patched

Doom's remaining floating-point uses were all outside the renderer or in
disabled debug code:

| File | Use | Patch |
|------|-----|-------|
| `i_video.c` | `float mouse_acceleration = 2.0;` | changed to `int mouse_acceleration = 2;` |
| `i_video.h` | `extern float mouse_acceleration;` | changed to `extern int` |
| `v_video.c` | `fabs(mouse_acceleration - 1) < 0.01` | changed to `mouse_acceleration == 1` |
| `m_config.c` | `CONFIG_VARIABLE_FLOAT(mouse_acceleration)` | changed to `CONFIG_VARIABLE_INT` |
| `m_config.c` | `CONFIG_VARIABLE_FLOAT(libsamplerate_scale)` | changed to `CONFIG_VARIABLE_INT` (sound is off) |
| `m_config.c` | `DEFAULT_FLOAT` save/load used `%f`/`atof` | stored as `int` with `%i`/`atoi` |
| `m_config.c` | `M_GetFloatVariable()` returned `float` | returns `int` |
| `m_config.h` | `float M_GetFloatVariable()` | changed to `int` |
| `g_game.c` | timedemo `float fps` and `%f` | integer `fps` and `%i` |

`r_main.c` (`atan`/`tan`) and `p_maputl.c` (float debug intersection) already
sit inside `#if 0` blocks in doomgeneric and are not compiled.

## Build flags

`third_party/doomgeneric/doomgeneric/Makefile.rpi4` compiles Doom and the
shared user runtime with:

```make
CFLAGS += -mgeneral-regs-only -DDOOM_NO_FP ...
```

`-mgeneral-regs-only` prevents GCC from emitting FP/SIMD registers.
`-DDOOM_NO_FP` removes `atof`, `fabs`, and `sqrt` from the Step 3 libc.

The libc `%f` formatter remains a placeholder that emits `0`; with the Doom
call sites patched, no `%f` argument remains in the image.

## Why this option was chosen

- No kernel FP context switch is needed.
- Doom's gameplay is integer/fixed-point.
- It avoids subtle register-clobber bugs between Doom, the compositor, and the
  shell.
- The build fails if a new float path is introduced, which forces an explicit
  decision per site.

## Verification

- `make doom` links `build/usr/DOOM.ELF` with `-mgeneral-regs-only`.
- `aarch64-elf-objdump -d build/usr/DOOM.ELF` contains no FP/SIMD
  instructions (`fmov`, `fadd`, `ldr q0`, ...).
- Doom boots to the menu in QEMU with the compositor and shell running.
- No `ESR_EL1` FP/SIMD trap (`EC=0x07`) appears in the serial log.

If a later feature genuinely needs FP (for example a music/sound library),
implement Option A then: extend the trapframe/proc with `q0-q31`, `fpcr`, and
`fpsr`, and save/restore them across context switches.

## Option A (not implemented)

For reference, the kernel-side solution is:

- Extend `Trapframe` (or `Proc`) with:
  - `u128 q[32]` (512 bytes)
  - `u64 fpcr`
  - `u64 fpsr`
- Save in the kernel before switching away from a process and restore before
  returning to it.
- Alternatively, save lazily on first FP trap if an FP trap handler is added.

Costs are about 520 bytes per process plus a small context-switch cost. Do not
use this option unless a future user program needs FP/SIMD.
