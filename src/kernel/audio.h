#pragma once

#include "define.h"

// Generic /dev/audio front-end. USB audio is preferred when present,
// otherwise the PWM headphone-jack backend is used.
bool audio_ready(void);
isize audio_write_bytes(const void *buf, usize len);
