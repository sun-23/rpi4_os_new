#pragma once

#include "define.h"

// Saved on the process's kernel stack during every EL0/EL1 exception (36 * 8 = 288 bytes)
typedef struct trapframe
{
    u64 regs[31]; // x0 .. x30
    u64 sp_el0;   // User-space stack pointer
    u64 elr_el1;  // User/Kernel return PC
    u64 spsr_el1; // Saved PSTATE (0x0 for EL0t)
    u64 pad[2];   // Keep 16-byte stack alignment
} Trapframe;

void usertrapret(void);