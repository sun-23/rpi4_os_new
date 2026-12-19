#pragma once

#include <sys/types.h>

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

static inline i64 os_syscall1(u64 num, u64 a0)
{
    register u64 x8 asm("x8") = num;
    register u64 x0 asm("x0") = a0;
    asm volatile("svc #0"
                 : "+r"(x0)
                 : "r"(x8)
                 : "memory");
    return (i64)x0;
}

static inline i64 os_syscall3(u64 num, u64 a0, u64 a1, u64 a2)
{
    register u64 x8 asm("x8") = num;
    register u64 x0 asm("x0") = a0;
    register u64 x1 asm("x1") = a1;
    register u64 x2 asm("x2") = a2;
    asm volatile("svc #0"
                 : "+r"(x0)
                 : "r"(x1), "r"(x2), "r"(x8)
                 : "memory");
    return (i64)x0;
}

static inline i64 os_syscall6(u64 num, u64 a0, u64 a1, u64 a2,
                              u64 a3, u64 a4, u64 a5)
{
    register u64 x8 asm("x8") = num;
    register u64 x0 asm("x0") = a0;
    register u64 x1 asm("x1") = a1;
    register u64 x2 asm("x2") = a2;
    register u64 x3 asm("x3") = a3;
    register u64 x4 asm("x4") = a4;
    register u64 x5 asm("x5") = a5;
    asm volatile("svc #0"
                 : "+r"(x0)
                 : "r"(x1), "r"(x2), "r"(x3), "r"(x4), "r"(x5), "r"(x8)
                 : "memory");
    return (i64)x0;
}
