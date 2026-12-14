#pragma once

#include "define.h"
#include "fat32.h"
#include "spinlock.h"

// Each Wayland client costs the compositor two pipe fds.  With only 16 fds
// the compositor ran out after 3-4 windows and every further spawn failed.
#define NOFILE 32
#define NFILE 128

#define O_RDONLY 0x000
#define O_WRONLY 0x001
#define O_RDWR 0x002
#define O_NONBLOCK 0x800
#define O_CREAT 0x040
#define O_TRUNC 0x200

#define SEEK_SET 0
#define SEEK_CUR 1
#define SEEK_END 2

typedef enum
{
    FD_NONE = 0,
    FD_CONSOLE,
    FD_PIPE,
    FD_FAT32,
    FD_FB0,
    FD_MOUSE0,
    FD_KBD0,
    FD_AUDIO,
} FileType;

typedef struct pipe Pipe;

typedef struct file
{
    FileType type;
    int ref; // Reference count (shared across fork/dup)
    bool readable;
    bool writable;
    Pipe *pipe;  // FD_PIPE
    FatFile fat; // FD_FAT32
    u32 off;     // Current byte offset in FD_FAT32
    bool is_dir; // Directory handle for `ls`
    char path[64]; // Directory path for getdents64
    bool nonblock; // O_NONBLOCK flag
} File;

void file_init(void);
File *file_alloc(void);
File *file_dup(File *f);
void file_close(File *f);
isize file_read(File *f, u64 uva, u64 len);
isize file_write(File *f, u64 uva, u64 len);
isize file_lseek(File *f, i64 offset, int whence);
int fd_alloc(File *f);
void console_init_stdio(void);