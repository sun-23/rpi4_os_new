#pragma once

#include "define.h"

// Fixed audio format exposed through /dev/audio:
//   48000 Hz, signed 16-bit little-endian, stereo interleaved.
#define PWM_AUDIO_RATE 48000U

bool pwm_audio_init(void);
bool pwm_audio_ready(void);
isize pwm_audio_write_bytes(const void *buf, usize len);
