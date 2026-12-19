#include "aarch64.h"
#include "cpu.h"
#include "kalloc.h"
#include "printf.h"
#include "proc.h"
#include "trap.h"
#include "vm.h"
#include "net.h"
#include "spinlock.h"
#include "string.h"
#include "file.h"

extern void trapret(void);
extern pagetable_t kernel_pt_low; // Expose from vm.c (remove `static` on kernel_pt_low in vm.c)
static Spinlock wait_lock;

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
    initlock(&wait_lock, "wait_lock");
    for (int i = 0; i < NPROC; i++)
    {
        initlock(&procs[i].lock, "proc");
        procs[i].state = UNUSED;
        procs[i].kstack = 0;
        procs[i].pagetable = NULL;
        procs[i].tf = NULL;
        for (int fd = 0; fd < NOFILE; fd++)
            procs[i].ofile[fd] = NULL;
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
            p->parent = NULL;
            p->sz = 0;
            p->cwd[0] = '/';
            p->cwd[1] = '\0';
            p->pagetable = NULL;
            for (int fd = 0; fd < NOFILE; fd++)
                p->ofile[fd] = NULL;

            void *ks = kalloc();
            if (!ks)
            {
                p->state = UNUSED;
                release(&p->lock);
                return NULL;
            }
            p->kstack = (u64)ks;

            // Place Trapframe at the top of the 4 KB kernel stack so `trapret`
            // pops it directly into registers and executes `eret` to EL0
            p->tf = (Trapframe *)(p->kstack + PGSIZE - sizeof(Trapframe));
            u64 *tf_raw = (u64 *)p->tf;
            for (usize j = 0; j < sizeof(Trapframe) / 8; j++)
                tf_raw[j] = 0;

            u64 *ctx = (u64 *)&p->context;
            for (usize j = 0; j < sizeof(Context) / 8; j++)
                ctx[j] = 0;

            p->context.x30 = (u64)forkret;
            p->context.sp = (u64)p->tf;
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

                // Switch TTBR0_EL1 to user page table if this is an EL0 process
                if (p->pagetable)
                {
                    arch_set_ttbr0(V2P((u64)p->pagetable));
                }
                else
                {
                    arch_set_ttbr0(V2P((u64)kernel_pt_low));
                }

                if (p->context.sp < P2V(0x80000ULL) || p->context.sp >= P2V(PHYSTOP))
                {
                    kprintf("BAD SP on pid=%d (%s): context.sp=0x%llx kstack=0x%llx\n",
                            p->pid, p->name, p->context.sp, p->kstack);
                    PANIC();
                }

                swtch(c->scheduler, &p->context);

                // Back in scheduler: restore empty kernel TTBR0
                arch_set_ttbr0(V2P((u64)kernel_pt_low));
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

static void child_forkret(void)
{
    forkret();
    trapret();
}

static int uvm_copy_tree(pagetable_t src, pagetable_t dst, int level, u64 va_prefix)
{
    for (u64 i = 0; i < 512; i++)
    {
        u64 pte = src[i];
        if (!(pte & PTE_VALID))
            continue;

        u64 pa = pte & PTE_ADDR_MASK;
        u64 va = va_prefix | (i << (12 + (3 - level) * 9));

        if (level < 3 && (pte & PTE_TABLE))
        {
            if (uvm_copy_tree((pagetable_t)P2V(pa), dst, level + 1, va) < 0)
                return -1;
        }
        else if (level == 3)
        {
            if (pa >= PHYSTOP)
                continue;

            // If writable (PTE_AP_RW_ALL = 0b01 << 6), downgrade both parent and child
            // to Read-Only (PTE_AP_RO_ALL = 0b11 << 6) and tag with PTE_COW
            u64 perm = pte & ~PTE_ADDR_MASK;
            // if ((perm & (3ULL << 6)) == PTE_AP_RW_ALL)
            // {
            //     perm = (perm & ~(3ULL << 6)) | PTE_AP_RO_ALL | PTE_COW;
            //     src[i] = pa | perm;
            // }
            
            // Keep shared mappings (shm at 0x60000000 and the framebuffer
            // mmap at 0x40000000) writable in both parent and child instead
            // of turning them into private CoW copies.
            bool is_shm = (va >= 0x40000000ULL && va < 0x70000000ULL);
            if (!is_shm && (perm & (3ULL << 6)) == PTE_AP_RW_ALL)
            {
                perm = (perm & ~(3ULL << 6)) | PTE_AP_RO_ALL | PTE_COW;
                src[i] = pa | perm;
            }

            if (mappages(dst, va, PGSIZE, pa, perm) < 0)
                return -1;

            if (kref_get(pa) == 0)
                kprintf("[dbg] fork copy: FREED PAGE pa=0x%llx va=0x%llx pid=%d\n",
                        pa, va, myproc() ? myproc()->pid : -1);
            kref_inc(pa);
        }
    }
    return 0;
}

int kfork(void)
{
    Proc *p = myproc();
    Proc *np = allocproc();
    if (!np)
        return -1;

    np->pagetable = uvm_create();
    kprintf("[dbg] fork %d -> %d: free before copy=%llu\n",
            p->pid, np->pid, (u64)kfree_pages_count());
    if (!np->pagetable || uvm_copy_tree(p->pagetable, np->pagetable, 0, 0) < 0)
    {
        if (np->pagetable)
            uvm_free(np->pagetable, 0);
        kfree((void *)np->kstack);
        np->state = UNUSED;
        release(&np->lock);
        return -1;
    }

    kprintf("[dbg] fork %d -> %d: free after copy=%llu\n",
            p->pid, np->pid, (u64)kfree_pages_count());

    // flush the parent's TLB so read-only CoW permissions take effect immediately
    arch_tlbi_vmalle1is();

    np->sz = p->sz;
    *np->tf = *p->tf;
    np->tf->regs[0] = 0; // Child sees fork() return 0
    np->context.x30 = (u64)child_forkret;
    copy_name(np->name, p->name, sizeof(np->name));
    for (int ci = 0; ci < (int)sizeof(np->cwd); ci++)
        np->cwd[ci] = p->cwd[ci];

    int pid = np->pid;
    release(&np->lock);

    acquire(&wait_lock);
    np->parent = p;

    for (int fd = 0; fd < NOFILE; fd++)
    {
        if (p->ofile[fd])
        {
            np->ofile[fd] = file_dup(p->ofile[fd]);
        }
    }

    release(&wait_lock);

    acquire(&np->lock);
    np->state = RUNNABLE;
    release(&np->lock);

    return pid;
}

void kthread_exit(int status)
{
    Proc *p = myproc();

    for (int fd = 0; fd < NOFILE; fd++)
    {
        if (p->ofile[fd])
        {
            file_close(p->ofile[fd]);
            p->ofile[fd] = NULL;
        }
    }
    net_close_pid(p->pid);

    acquire(&wait_lock);
    // Reparent any orphaned children to init (procs[0])
    for (int i = 0; i < NPROC; i++)
    {
        if (procs[i].parent == p)
        {
            procs[i].parent = &procs[0];
            wakeup(&procs[0]);
        }
    }
    wakeup(p->parent);

    acquire(&p->lock);
    p->xstate = status;
    p->state = ZOMBIE;
    release(&wait_lock);

    sched();
    PANIC();
}

int kwait(int *status_uva, int options)
{
    Proc *p = myproc();
    acquire(&wait_lock);

    while (1)
    {
        bool havekids = false;
        for (int i = 0; i < NPROC; i++)
        {
            Proc *np = &procs[i];
            if (np->parent != p)
                continue;

            acquire(&np->lock);
            havekids = true;
            if (np->state == ZOMBIE)
            {
                int pid = np->pid;
                int xstate = np->xstate;

                if (status_uva != NULL)
                {
                    u64 pa = walkaddr(p->pagetable, (u64)status_uva);
                    if (pa)
                        *(int *)P2V(pa) = xstate;
                }

                if (np->pagetable)
                    uvm_free(np->pagetable, np->sz);
                if (np->kstack)
                    kfree((void *)np->kstack);

                np->pagetable = NULL;
                np->kstack = 0;
                np->parent = NULL;
                np->pid = 0;
                np->state = UNUSED;

                release(&np->lock);
                release(&wait_lock);
                return pid;
            }
            release(&np->lock);
        }

        if ((options & WNOHANG) || !havekids || p->killed)
        {
            release(&wait_lock);
            return -1;
        }

        sleep(p, &wait_lock);
    }
}