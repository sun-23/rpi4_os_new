#pragma once
#include <sys/types.h>

struct stat
{
    unsigned long st_mode;
    long st_size;
};

int stat(const char *path, struct stat *st);
int mkdir(const char *path, mode_t mode);
