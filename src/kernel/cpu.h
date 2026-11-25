#pragma once

#include "aarch64.h"
#include "define.h"

#define NCPU 4

struct context;
struct proc;

typedef struct cpu
{
    struct proc *proc;         // Currently running process on this core (or NULL)
    struct context *scheduler; // swtch() here to enter scheduler()
    int noff;                  // Depth of push_off() nesting
    int intena;                // Were interrupts enabled before first push_off()?
} Cpu;

extern Cpu cpus[NCPU];

static ALWAYS_INLINE Cpu *mycpu(void)
{
    return &cpus[cpuid()];
}