#pragma once

#include <sys/types.h>

#define PROT_READ 0x1
#define PROT_WRITE 0x2

#define MAP_SHARED 0x01

void *mmap(void *addr, usize length, int prot, int flags, int fd, off_t offset);
