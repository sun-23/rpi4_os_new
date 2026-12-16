#pragma once

#include <stdbool.h>
#include <stddef.h>

typedef unsigned char u8;
typedef unsigned short u16;
typedef unsigned int u32;
typedef unsigned long long u64;
typedef signed short i16;
typedef long long i64;
typedef i64 isize;
// Matches the compiler's LP64 size_t (unsigned long) so the libc headers and
// ulib.h can be included together without conflicting prototypes.
typedef unsigned long usize;

#ifndef NULL
#define NULL ((void *)0)
#endif

#define O_RDONLY 0x000
#define O_WRONLY 0x001
#define O_RDWR 0x002
#define O_NONBLOCK 0x800
#define O_CREAT 0x040
#define O_TRUNC 0x200

#define PROT_READ 0x1
#define PROT_WRITE 0x2
#define MAP_SHARED 0x01

#define SYS_dup3 24
#define SYS_openat 56
#define SYS_close 57
#define SYS_pipe2 59
#define SYS_getdents64 61
#define SYS_read 63
#define SYS_write 64
#define SYS_exit 93
#define SYS_getpid 172
#define SYS_brk 214
#define SYS_fork 220
#define SYS_execve 221
#define SYS_mmap 222
#define SYS_wait4 260
#define SYS_sysinfo 400
#define SYS_fb_info 401
#define SYS_shm_create 402
#define SYS_shm_map 403
#define SYS_shm_destroy 404
#define SYS_fb_flush 405
#define SYS_yield 406
#define SYS_lseek 407
#define SYS_fb_flip 413
#define SYS_shutdown 414
#define SYS_reboot 415
#define SYS_net_info 416
#define SYS_net_dhcp 417
#define SYS_net_ping 418
#define SYS_net_http 419
#define SYS_net_config 420
#define SYS_net_configured 421

#define SEEK_SET 0
#define SEEK_CUR 1
#define SEEK_END 2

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

typedef struct
{
    u8 usage;
    u8 pressed;
    u8 modifiers;
} KeyEvent;

typedef struct
{
    int pid;
    int state;
    u64 mem;
    char name[16];
} ProcStat;

int fb_info(FbInfo *info);
void *mmap(void *addr, usize length, int prot, int flags, int fd, u64 offset);
int fb_flush(int x, int y, int w, int h);
int fb_flip(void);
void yield(void);
void system_shutdown(void) __attribute__((noreturn));
void system_reboot(void) __attribute__((noreturn));

int net_info(char *out, int cap);
int net_dhcp(void);
int net_config(u32 ip, u32 mask, u32 gw, u32 dns);
int net_configured(void);
int net_autoload(void);
int net_ping(const char *host, char *out, int cap);
int net_http_get(const char *url, char *out, int cap);
i64 lseek(int fd, i64 offset, int whence);

i64 read(int fd, void *buf, usize len);
i64 write(int fd, const void *buf, usize len);
int open(const char *path, int flags);
int close(int fd);
int pipe(int fds[2]);
int mkdir(const char *path, unsigned int mode);
int unlink(const char *path);
int procinfo(ProcStat *out, int max);
int chdir(const char *path);
int getcwd(char *buf, int size);
int pipe2(int fds[2], int flags);
int dup2(int oldfd, int newfd);
int fork(void);
int exec(const char *path, const char *const argv[]);
#define WNOHANG 1
int wait(int *status);
int wait_nohang(int *status);
void exit(int status) __attribute__((noreturn));
int getpid(void);
int getdents(int fd, DirEntry *buf, int max);
int sysinfo(SysInfo *info);
void *sbrk(int incr);
void *malloc(usize size);
void *calloc(usize nmemb, usize size);
void *realloc(void *ptr, usize size);
void free(void *ptr);
int shm_create(u64 size);
void *shm_map(int shm_id);
int shm_destroy(int shm_id);

usize strlen(const char *s);
int strcmp(const char *s1, const char *s2);
char *strcpy(char *dst, const char *src);
int printf(const char *fmt, ...);