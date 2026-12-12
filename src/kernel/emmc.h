#pragma once

#include "define.h"

#define SECTOR_SIZE 512

bool emmc_init(void);
bool emmc_read_blocks(u32 lba, u32 count, void *buf);
bool emmc_write_blocks(u32 lba, u32 count, const void *buf);

#ifdef EMBEDDED_SD
void emmc_use_embedded_image(void);
#endif