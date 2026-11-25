// src/kernel/syscall.h
#pragma once

#include "trap.h"

#define SYS_read 63
#define SYS_write 64
#define SYS_exit 93
#define SYS_getpid 172
#define SYS_brk 214
#define SYS_fork 220
#define SYS_execve 221
#define SYS_wait4 260

void handle_sync_c(Trapframe *tf);