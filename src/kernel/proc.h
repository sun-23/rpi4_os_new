#pragma once

#include "define.h"
#include "spinlock.h"
#include "trap.h"
#include "vm.h"
#include "file.h"

#define NPROC 64

typedef enum
{
    UNUSED = 0,
    USED,
    SLEEPING,
    RUNNABLE,
    RUNNING,
    ZOMBIE
} ProcState;

typedef struct context
{
    u64 x19;
    u64 x20;
    u64 x21;
    u64 x22;
    u64 x23;
    u64 x24;
    u64 x25;
    u64 x26;
    u64 x27;
    u64 x28;
    u64 x29; // Frame pointer (FP)
    u64 x30; // Link register (LR / return PC)
    u64 sp;
} Context;

typedef struct proc
{
    Spinlock lock;
    ProcState state;
    void *chan; // Sleep channel
    int killed;
    int xstate;
    int pid;

    File *ofile[NOFILE];

    struct proc *parent;   // Parent process (for fork/wait)
    u64 kstack;            // Base address of 4 KB kernel stack
    u64 sz;                // Size of user memory (bytes)
    pagetable_t pagetable; // User page table (loaded into TTBR0_EL1)
    Trapframe *tf;         // Trapframe at top of kstack (kstack + PGSIZE - sizeof(Trapframe))
    Context context;       // swtch() here to run process
    char name[16];
    char cwd[64];
} Proc;

extern Proc procs[NPROC];

void proc_init(void);
Proc *myproc(void);
Proc *kthread_create(const char *name, void (*fn)(void));
void scheduler(void) NO_RETURN;
void sched(void);
void yield(void);
void sleep(void *chan, Spinlock *lk);
void wakeup(void *chan);
void kthread_exit(int status) NO_RETURN;

// Lab 4 user-process lifecycle
#define WNOHANG 1
int kfork(void);
int kwait(int *status_uva, int options);