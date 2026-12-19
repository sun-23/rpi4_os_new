// src/kernel/syscall.h
#pragma once

#include "trap.h"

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
#define SYS_mkdir 408
#define SYS_unlink 409
#define SYS_procinfo 410
#define SYS_chdir 411
#define SYS_getcwd 412
#define SYS_fb_flip 413
#define SYS_shutdown 414
#define SYS_reboot 415
#define SYS_net_info 416
#define SYS_net_dhcp 417
#define SYS_net_ping 418
#define SYS_net_http 419
#define SYS_net_config 420
#define SYS_net_configured 421
#define SYS_getrandom 422
#define SYS_get_time 423
#define SYS_set_time 424
#define SYS_net_dns 425
#define SYS_net_sntp 426
#define SYS_sock_open 427
#define SYS_sock_connect 428
#define SYS_sock_send 429
#define SYS_sock_recv 430
#define SYS_sock_close 431

typedef struct
{
    u64 freemem; // Free physical memory in bytes
    u64 nproc;   // Number of active processes (state != UNUSED)
    u64 uptime;  // System uptime in milliseconds
} SysInfo;

void handle_sync_c(Trapframe *tf);