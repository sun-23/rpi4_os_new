#pragma once

#include "define.h"

typedef struct
{
    bool valid;
    bool dirty;
    u32 first_cluster;
    u32 cur_cluster;
    u32 cur_clus_idx;
    u32 size;
    u8 attr;
    char name[13];
    u32 dir_sector; // LBA of sector containing this 32B FatDirEntry
    u32 dir_offset; // Byte offset (0..480) within dir_sector
} FatFile;

typedef struct
{
    char name[16];
    u32 size;
    u8 attr;
} FatDirInfo;

int fat32_read_root_entries(FatDirInfo *out, int max_entries);
int fat32_read_dir_entries(const char *path, FatDirInfo *out, int max_entries);

bool fat32_init(void);
bool fat32_open(const char *path, FatFile *out);
bool fat32_create(const char *path, bool truncate, FatFile *out);
bool fat32_mkdir(const char *path);
bool fat32_dir_exists(const char *path);
bool fat32_unlink(const char *path);
isize fat32_read(FatFile *file, void *dst, u32 offset, u32 len);
isize fat32_write(FatFile *file, const void *src, u32 offset, u32 len);
void fat32_close(FatFile *file);
void fat32_flush(void);
void fat32_list_root(void);