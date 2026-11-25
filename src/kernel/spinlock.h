#pragma once

#include "define.h"

struct cpu;

typedef struct spinlock
{
    volatile u32 locked;
    const char *name;
    struct cpu *cpu;
} Spinlock;

void initlock(Spinlock *lk, const char *name);
void acquire(Spinlock *lk);
void release(Spinlock *lk);
bool holding(Spinlock *lk);
void push_off(void);
void pop_off(void);