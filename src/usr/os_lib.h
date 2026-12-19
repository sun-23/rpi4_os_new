#pragma once

// Non-standard xv6-rpi4 services. Standard C/POSIX declarations come from the
// libc headers, which are included here for convenience.
#include <stdbool.h>
#include <sys/types.h>
#include <unistd.h>
#include <fcntl.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/wait.h>
#include <sys/mman.h>
#include <sys/stat.h>
#include <sched.h>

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

// Framebuffer / shared memory
int fb_info(FbInfo *info);
int fb_flush(int x, int y, int w, int h);
int fb_flip(void);
int shm_create(u64 size);
void *shm_map(int shm_id);
int shm_destroy(int shm_id);

// Scheduling/process helpers that are not standard libc
void yield(void);
int exec(const char *path, const char *const argv[]);
int wait_nohang(int *status);
int procinfo(ProcStat *out, int max);
int sysinfo(SysInfo *info);
int getdents(int fd, DirEntry *buf, int max);

// Power
void system_shutdown(void) __attribute__((noreturn));
void system_reboot(void) __attribute__((noreturn));

// Network
int net_info(char *out, int cap);
int net_dhcp(void);
int net_config(u32 ip, u32 mask, u32 gw, u32 dns);
int net_configured(void);
int net_autoload(void);
int net_ping(const char *host, char *out, int cap);
int net_http_get(const char *url, char *out, int cap);
int net_dns(const char *host, u32 *ip_out);
int net_sntp(void);

#define SOCK_TCP 1
#define SOCK_UDP 2
#define SOCK_ERR_TIMEOUT -2
#define SOCK_ERR_BUSY    -4
#define SOCK_ERR_RESET   -5

int sock_open(int type);
int sock_connect(int sock, u32 ip, u16 port, u32 timeout_ms);
int sock_send(int sock, const void *buf, u32 len, u32 timeout_ms);
int sock_recv(int sock, void *buf, u32 len, u32 timeout_ms);
int sock_close(int sock);

// Entropy & wall-clock time
int os_getrandom(void *buf, usize len);
u64 os_get_time(void);
int os_set_time(u64 unix_sec);
