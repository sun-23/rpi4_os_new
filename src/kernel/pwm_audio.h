#pragma once

#include "define.h"

// Fixed audio format exposed through /dev/audio:
//   44100 Hz, signed 16-bit little-endian, stereo interleaved.
#define PWM_AUDIO_RATE 44100U

bool pwm_audio_init(void);
bool pwm_audio_ready(void);
bool pwm_audio_probe_fault(u64 far);
isize pwm_audio_write_bytes(const void *buf, usize len);
