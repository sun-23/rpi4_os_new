#pragma once

#include "define.h"

void rng_init(void);
bool rng_is_hw(void);
int rng_bytes(void *buf, usize len);
