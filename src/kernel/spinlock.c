#include "aarch64.h"
#include "cpu.h"
#include "spinlock.h"

Cpu cpus[NCPU];

static ALWAYS_INLINE bool mmu_enabled(void)
{
    u64 sctlr;
    asm volatile("mrs %0, sctlr_el1" : "=r"(sctlr));
    return (sctlr & 1ULL) != 0;
}

void push_off(void)
{
    u64 daif = arch_get_daif();
    arch_disable_irq();

    Cpu *c = mycpu();
    if (c->noff == 0)
    {
        // Bit 7 in DAIF is I (IRQ mask): 0 means IRQs were enabled
        c->intena = ((daif & (1ULL << 7)) == 0);
    }
    c->noff += 1;
}

void pop_off(void)
{
    Cpu *c = mycpu();
    // Interrupts must be masked whenever pop_off is called
    if ((arch_get_daif() & (1ULL << 7)) == 0)
        PANIC();
    if (c->noff < 1)
        PANIC();

    c->noff -= 1;
    if (c->noff == 0 && c->intena)
    {
        arch_enable_irq();
    }
}

void initlock(Spinlock *lk, const char *name)
{
    lk->locked = 0;
    lk->name = name;
    lk->cpu = NULL;
}

bool holding(Spinlock *lk)
{
    return (lk->locked != 0) && (lk->cpu == mycpu());
}

void acquire(Spinlock *lk)
{
    push_off();
    if (holding(lk))
        PANIC();

    if (mmu_enabled())
    {
        // AArch64 Load-Acquire Exclusive / Store-Release Exclusive loop
        u32 tmp, status;
        asm volatile(
            "1: ldaxr   %w0, [%2]\n"
            "   cbnz    %w0, 2f\n"
            "   mov     %w0, #1\n"
            "   stlxr   %w1, %w0, [%2]\n"
            "   cbnz    %w1, 1b\n"
            "   b       3f\n"
            "2: wfe\n"
            "   b       1b\n"
            "3:\n"
            : "=&r"(tmp), "=&r"(status)
            : "r"(&lk->locked)
            : "memory");
    }
    else
    {
        // Single-core pre-MMU safe fallback (secondary cores are parked in WFE)
        while (lk->locked != 0)
            arch_yield();
        lk->locked = 1;
        arch_dsb_sy();
    }

    lk->cpu = mycpu();
}

void release(Spinlock *lk)
{
    if (!holding(lk))
        PANIC();

    lk->cpu = NULL;
    arch_dsb_sy();

    if (mmu_enabled())
    {
        asm volatile("stlr wzr, [%0]" : : "r"(&lk->locked) : "memory");
        arch_sev();
    }
    else
    {
        lk->locked = 0;
        arch_dsb_sy();
    }

    pop_off();
}