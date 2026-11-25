#pragma once

#include "define.h"

typedef struct
{
    bool valid;
    u32 first_cluster;
    u32 size;
    u8 attr;
    char name[13];
} FatFile;

typedef struct
{
    char name[16];
    u32 size;
    u8 attr;
} FatDirInfo;

int fat32_read_root_entries(FatDirInfo *out, int max_entries);

bool fat32_init(void);
bool fat32_open(const char *path, FatFile *out);
isize fat32_read(const FatFile *file, void *dst, u32 offset, u32 len);
void fat32_list_root(void);