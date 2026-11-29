#include "file.h"
#include "kalloc.h"
#include "proc.h"
#include "spinlock.h"
#include "vm.h"

#define PIPESIZE 3072

struct pipe
{
    Spinlock lock;
    char data[PIPESIZE];
    u32 nread;      // Number of bytes read
    u32 nwrite;     // Number of bytes written
    bool readopen;  // Read fd is still open
    bool writeopen; // Write fd is still open
};

int pipe_alloc(File **f0, File **f1)
{
    Pipe *pi = (Pipe *)kalloc();
    if (!pi)
        return -1;

    *f0 = file_alloc();
    *f1 = file_alloc();
    if (!*f0 || !*f1)
    {
        if (*f0)
            file_close(*f0);
        if (*f1)
            file_close(*f1);
        kfree(pi);
        return -1;
    }

    initlock(&pi->lock, "pipe");
    pi->nread = 0;
    pi->nwrite = 0;
    pi->readopen = true;
    pi->writeopen = true;

    (*f0)->type = FD_PIPE;
    (*f0)->readable = true;
    (*f0)->writable = false;
    (*f0)->pipe = pi;

    (*f1)->type = FD_PIPE;
    (*f1)->readable = false;
    (*f1)->writable = true;
    (*f1)->pipe = pi;
    return 0;
}

void pipe_close(Pipe *pi, bool writable)
{
    acquire(&pi->lock);
    if (writable)
    {
        pi->writeopen = false;
        wakeup(&pi->nread);
    }
    else
    {
        pi->readopen = false;
        wakeup(&pi->nwrite);
    }
    bool free_now = (!pi->readopen && !pi->writeopen);
    release(&pi->lock);

    if (free_now)
    {
        kfree(pi);
    }
}

isize pipe_write(Pipe *pi, u64 uva, u64 len)
{
    Proc *p = myproc();
    u64 i = 0;

    acquire(&pi->lock);
    while (i < len)
    {
        if (!pi->readopen || p->killed)
        {
            release(&pi->lock);
            return -1;
        }
        if (pi->nwrite == pi->nread + PIPESIZE)
        {
            // Buffer full: wake readers and sleep until space opens
            wakeup(&pi->nread);
            sleep(&pi->nwrite, &pi->lock);
        }
        else
        {
            u64 pa = walkaddr(p->pagetable, uva + i);
            if (!pa)
            {
                release(&pi->lock);
                return -1;
            }
            pi->data[pi->nwrite % PIPESIZE] = *(char *)P2V(pa);
            pi->nwrite++;
            i++;
        }
    }
    wakeup(&pi->nread);
    release(&pi->lock);
    return (isize)i;
}

isize pipe_read(Pipe *pi, u64 uva, u64 len, bool nonblock)
{
    Proc *p = myproc();
    u64 i = 0;

    acquire(&pi->lock);
    while (pi->nread == pi->nwrite && pi->writeopen)
    {
        /*Spot-on root cause—pipe_read() returning 0 
        when nonblock && pi->nread == pi->nwrite && pi->writeopen 
        made compositor.c mistake "no data yet" (-1 / EAGAIN) 
        for "client closed pipe" (0 / EOF), 
        disconnecting every client on its first loop iteration*/
        if (p->killed)
        {
            release(&pi->lock);
            return -1;
        }
        if (nonblock)
        {
            release(&pi->lock);
            return -1;
        }
        sleep(&pi->nread, &pi->lock);
    }

    while (i < len && pi->nread < pi->nwrite)
    {
        u64 pa = walkaddr_write(p->pagetable, uva + i);
        if (!pa)
        {
            release(&pi->lock);
            return -1;
        }
        *(char *)P2V(pa) = pi->data[pi->nread % PIPESIZE];
        pi->nread++;
        i++;
    }
    wakeup(&pi->nwrite);
    release(&pi->lock);
    return (isize)i;
}