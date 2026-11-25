// src/kernel/syscall.c
#include "aarch64.h"
#include "elf.h"
#include "kalloc.h"
#include "printf.h"
#include "proc.h"
#include "syscall.h"
#include "uart.h"
#include "vm.h"

static i64 sys_write(Trapframe *tf)
{
    int fd = (int)tf->regs[0];
    u64 uva = tf->regs[1];
    u64 len = tf->regs[2];

    if (fd != 1 && fd != 2)
        return -1;

    Proc *p = myproc();
    for (u64 i = 0; i < len; i++)
    {
        u64 pa = walkaddr(p->pagetable, uva + i);
        if (!pa)
            return -1;
        uart_putc(*(char *)P2V(pa));
    }
    return (i64)len;
}

static i64 sys_read(Trapframe *tf)
{
    int fd = (int)tf->regs[0];
    u64 uva = tf->regs[1];
    u64 len = tf->regs[2];

    if (fd != 0 || len == 0)
        return -1;

    // Poll PL011 UART0 RX FIFO (UART0_FR bit 4 == RXFE)
    Proc *p = myproc();
    u64 pa = walkaddr(p->pagetable, uva);
    if (!pa)
        return -1;

    while (device_get_u32(UART0_FR) & (1U << 4))
    {
        yield();
    }
    *(u8 *)P2V(pa) = (u8)(device_get_u32(UART0_DR) & 0xFFU);
    return 1;
}

static i64 sys_brk(Trapframe *tf)
{
    u64 new_sz = tf->regs[0];
    Proc *p = myproc();
    if (new_sz == 0)
        return (i64)p->sz;

    u64 old_end = PGROUNDUP(p->sz);
    u64 new_end = PGROUNDUP(new_sz);
    if (new_end > old_end)
    {
        for (u64 va = old_end; va < new_end; va += PGSIZE)
        {
            void *kva = kalloc();
            if (!kva)
                return -1;
            if (mappages(p->pagetable, va, PGSIZE, V2P((u64)kva), PTE_USER_RW) < 0)
            {
                kfree(kva);
                return -1;
            }
        }
    }
    p->sz = new_sz;
    return (i64)p->sz;
}

static i64 sys_execve(Trapframe *tf)
{
    u64 path_uva = tf->regs[0];
    Proc *p = myproc();
    char path[64];

    for (int i = 0; i < 63; i++)
    {
        u64 pa = walkaddr(p->pagetable, path_uva + (u64)i);
        if (!pa)
            return -1;
        path[i] = *(char *)P2V(pa);
        if (path[i] == '\0')
            break;
    }
    path[63] = '\0';

    const char *argv[2] = {path, NULL};
    return kexec(path, argv);
}

void handle_sync_c(Trapframe *tf)
{
    u64 esr = arch_get_esr();
    u32 ec = (u32)((esr >> 26) & 0x3F);

    // EC == 0x15: SVC instruction execution in AArch64 (from EL0)
    if (ec == 0x15)
    {
        // On AArch64, ELR_EL1 already points to the instruction after `svc #0`
        arch_enable_irq();

        u64 num = tf->regs[8];
        i64 ret = -1;

        switch (num)
        {
        case SYS_read:
            ret = sys_read(tf);
            break;
        case SYS_write:
            ret = sys_write(tf);
            break;
        case SYS_exit:
            kthread_exit((int)tf->regs[0]);
            break;
        case SYS_getpid:
            ret = myproc()->pid;
            break;
        case SYS_brk:
            ret = sys_brk(tf);
            break;
        case SYS_fork:
            ret = kfork();
            break;
        case SYS_execve:
            ret = sys_execve(tf);
            break;
        case SYS_wait4:
            ret = kwait((int *)tf->regs[0]);
            break;
        default:
            kprintf("syscall: unknown sysnum %llu (pid %d)\n", num, myproc()->pid);
            break;
        }

        // Preserve x0 if execve succeeded (argc is already in tf->regs[0])
        if (!(num == SYS_execve && ret >= 0))
        {
            tf->regs[0] = (u64)ret;
        }
        return;
    }

    // Any other synchronous fault: print full diagnostic dump
    kprintf("\n[SYNC EXCEPTION] cpu=%d pid=%d\n",
            (int)cpuid(), myproc() ? myproc()->pid : -1);
    kprintf("  ESR_EL1 = 0x%llx (EC=0x%x, ISS=0x%x)\n",
            esr, ec, (u32)(esr & 0x1FFFFFF));
    kprintf("  FAR_EL1 = 0x%llx\n", arch_get_far());
    kprintf("  ELR_EL1 = 0x%llx\n", tf->elr_el1);
    PANIC();
}