#pragma once
#include "ulib.h"
#include "sys/types.h"

#define F_OK 0
#define R_OK 4
#define W_OK 2
#define X_OK 1

int usleep(unsigned int usec);
int isatty(int fd);
int access(const char *path, int mode);
