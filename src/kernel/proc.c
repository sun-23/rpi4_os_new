#include "aarch64.h"
#include "cpu.h"
#include "kalloc.h"
#include "printf.h"
#include "proc.h"

Proc procs[NPROC];
static Spinlock pid_lock;
static int nextpid = 1;

extern void swtch(Context *old, Context *new);

static void copy_name(char *dst, const char *src, usize max)
{
    usize i = 0;
    for (; i + 1 < max && src[i]; i++)
        dst[i] = src[i];
    dst[i] = '\0';
}

Proc *myproc(void)
{
    push_off();
    Cpu *c = mycpu();
    Proc *p = c->proc;
    pop_off();
    return p;
}

static int allocpid(void)
{
    acquire(&pid_lock);
    int pid = nextpid++;
    release(&pid_lock);
    return pid;
}

static void forkret(void)
{
    Proc *p = myproc();
    // Release the lock acquired by scheduler() before switching to this thread
    release(&p->lock);
    // Unmask IRQs so timer ticks can preempt this thread
    arch_enable_irq();
}

void proc_init(void)
{
    initlock(&pid_lock, "nextpid");
    for (int i = 0; i < NPROC; i++)
    {
        initlock(&procs[i].lock, "proc");
        procs[i].state = UNUSED;
        procs[i].kstack = 0;
    }
}

static Proc *allocproc(void)
{
    for (int i = 0; i < NPROC; i++)
    {
        Proc *p = &procs[i];
        acquire(&p->lock);
        if (p->state == UNUSED)
        {
            p->pid = allocpid();
            p->state = USED;
            p->killed = 0;
            p->chan = NULL;

            void *ks = kalloc();
            if (!ks)
            {
                p->state = UNUSED;
                release(&p->lock);
                return NULL;
            }
            p->kstack = (u64)ks;

            u64 *ctx = (u64 *)&p->context;
            for (usize j = 0; j < sizeof(Context) / 8; j++)
                ctx[j] = 0;

            p->context.x30 = (u64)forkret;
            p->context.sp = p->kstack + PGSIZE;
            return p; // Returns with p->lock held
        }
        release(&p->lock);
    }
    return NULL;
}

// Helper wrapper so kernel threads start at forkret -> thread_trampoline -> fn()
static void (*thread_entry_table[NPROC])(void);

static void thread_trampoline(void)
{
    forkret();
    Proc *p = myproc();
    int idx = (int)(p - procs);
    void (*fn)(void) = thread_entry_table[idx];
    if (fn)
        fn();
    kthread_exit(0);
}

Proc *kthread_create(const char *name, void (*fn)(void))
{
    Proc *p = allocproc();
    if (!p)
        return NULL;

    int idx = (int)(p - procs);
    thread_entry_table[idx] = fn;
    p->context.x30 = (u64)thread_trampoline;
    copy_name(p->name, name, sizeof(p->name));

    p->state = RUNNABLE;
    release(&p->lock);
    return p;
}

void scheduler(void)
{
    Cpu *c = mycpu();
    c->proc = NULL;
    Context sched_ctx;
    c->scheduler = &sched_ctx;

    while (1)
    {
        // Ensure interrupts are enabled on this core while idle-scanning
        arch_enable_irq();

        bool found = false;
        for (int i = 0; i < NPROC; i++)
        {
            Proc *p = &procs[i];
            acquire(&p->lock);
            if (p->state == RUNNABLE)
            {
                p->state = RUNNING;
                c->proc = p;
                swtch(c->scheduler, &p->context);

                // Returned from thread via sched()
                c->proc = NULL;
                found = true;
            }
            release(&p->lock);
        }

        if (!found)
        {
            arch_wfi();
        }
    }
}

void sched(void)
{
    Proc *p = myproc();
    if (!holding(&p->lock))
        PANIC();
    if (mycpu()->noff != 1)
        PANIC();
    if (p->state == RUNNING)
        PANIC();
    if ((arch_get_daif() & (1ULL << 7)) == 0)
        PANIC();

    int intena = mycpu()->intena;
    swtch(&p->context, mycpu()->scheduler);
    mycpu()->intena = intena;
}

void yield(void)
{
    Proc *p = myproc();
    if (!p)
        return;
    acquire(&p->lock);
    p->state = RUNNABLE;
    sched();
    release(&p->lock);
}

void sleep(void *chan, Spinlock *lk)
{
    Proc *p = myproc();
    acquire(&p->lock);
    release(lk);

    p->chan = chan;
    p->state = SLEEPING;

    sched();

    p->chan = NULL;
    release(&p->lock);
    acquire(lk);
}

void wakeup(void *chan)
{
    for (int i = 0; i < NPROC; i++)
    {
        Proc *p = &procs[i];
        if (p != myproc())
        {
            acquire(&p->lock);
            if (p->state == SLEEPING && p->chan == chan)
            {
                p->state = RUNNABLE;
            }
            release(&p->lock);
        }
    }
}

void kthread_exit(int status)
{
    Proc *p = myproc();
    acquire(&p->lock);
    p->xstate = status;
    p->state = ZOMBIE;
    sched();
    PANIC();
}