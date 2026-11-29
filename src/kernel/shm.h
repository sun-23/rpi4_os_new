#pragma once

#include "define.h"

void shm_init(void);
i64 sys_shm_create(u64 size);
i64 sys_shm_map(int shm_id);
i64 sys_shm_destroy(int shm_id);