#pragma once

#include "define.h"

void walltime_set_utc(u64 unix_sec);
u64 walltime_get_utc(void);
bool walltime_is_synced(void);
