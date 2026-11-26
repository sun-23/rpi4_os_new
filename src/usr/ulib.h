#pragma once

#include <stdbool.h>

typedef unsigned char u8;
typedef unsigned int u32;
typedef unsigned long long u64;
typedef long long i64;
typedef unsigned long long usize;

#define O_RDONLY 0x000
#define O_WRONLY 0x001
#define O_RDWR 0x002
#define O_NONBLOCK 0x800

#define PROT_READ 0x1
#define PROT_WRITE 0x2
#define MAP_SHARED 0x01

typedef struct
{
    char name[16];
    u32 size;
    u8 attr;
} DirEntry;

typedef struct
{
    u64 freemem;
    u64 nproc;
    u64 uptime;
} SysInfo;

typedef struct
{
    u32 width;
    u32 height;
    u32 pitch;
    u32 depth;
    u32 size;
} FbInfo;

typedef struct
{
    signed char dx;
    signed char dy;
    u8 buttons;
    u8 pad;
} MouseEvent;

int fb_info(FbInfo *info);
void *mmap(void *addr, usize length, int prot, int flags, int fd, u64 offset);

i64 read(int fd, void *buf, usize len);
i64 write(int fd, const void *buf, usize len);
int open(const char *path, int flags);
int close(int fd);
int pipe(int fds[2]);
int dup2(int oldfd, int newfd);
int fork(void);
int exec(const char *path, const char *const argv[]);
int wait(int *status);
void exit(int status) __attribute__((noreturn));
int getpid(void);
int getdents(int fd, DirEntry *buf, int max);
int sysinfo(SysInfo *info);

usize strlen(const char *s);
int strcmp(const char *s1, const char *s2);
char *strcpy(char *dst, const char *src);
void printf(const char *fmt, ...);