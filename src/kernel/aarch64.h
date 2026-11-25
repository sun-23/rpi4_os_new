#pragma once

#include "define.h"

static ALWAYS_INLINE usize cpuid()
{
    u64 id;
    asm volatile("mrs %[x], mpidr_el1" : [x] "=r"(id));
    return id & 0xff;
}

/* Instruct compiler not to reorder instructions around the fence. */
static ALWAYS_INLINE void compiler_fence()
{
    asm volatile("" ::: "memory");
}

static ALWAYS_INLINE u64 get_clock_frequency()
{
    u64 result;
    asm volatile("mrs %[freq], cntfrq_el0" : [freq] "=r"(result));
    return result;
}

static ALWAYS_INLINE u64 get_timestamp()
{
    u64 result;
    compiler_fence();
    asm volatile("mrs %[cnt], cntpct_el0" : [cnt] "=r"(result));
    compiler_fence();
    return result;
}

/* Instruction synchronization barrier. */
static ALWAYS_INLINE void arch_isb()
{
    asm volatile("isb" ::: "memory");
}

/* Data synchronization barrier. */
static ALWAYS_INLINE void arch_dsb_sy()
{
    asm volatile("dsb sy" ::: "memory");
}

static ALWAYS_INLINE void arch_fence()
{
    arch_dsb_sy();
    arch_isb();
}

/**
 * The `device_get/put_*` functions do not require protection using
 * architectural barriers. This is because they are specifically
 * designed to access device memory regions, which are already marked as
 * nGnRnE (Non-Gathering, Non-Reordering, on-Early Write Acknowledgement)
 * in the `kernel_pt_level0`.
 */
static ALWAYS_INLINE void device_put_u32(u64 addr, u32 value)
{
    compiler_fence();
    *(volatile u32 *)addr = value;
    compiler_fence();
}

static ALWAYS_INLINE u32 device_get_u32(u64 addr)
{
    compiler_fence();
    u32 value = *(volatile u32 *)addr;
    compiler_fence();
    return value;
}

/* Read Exception Syndrome Register (EL1). */
static ALWAYS_INLINE u64 arch_get_esr()
{
    u64 result;
    arch_fence();
    asm volatile("mrs %[x], esr_el1" : [x] "=r"(result));
    arch_fence();
    return result;
}

/* Reset Exception Syndrome Register (EL1) to zero. */
static ALWAYS_INLINE void arch_reset_esr()
{
    arch_fence();
    asm volatile("msr esr_el1, %[x]" : : [x] "r"(0ll));
    arch_fence();
}

/* Read Exception Link Register (EL1). */
static ALWAYS_INLINE u64 arch_get_elr()
{
    u64 result;
    arch_fence();
    asm volatile("mrs %[x], elr_el1" : [x] "=r"(result));
    arch_fence();
    return result;
}

/* Set vector base (virtual) address register (EL1). */
static ALWAYS_INLINE void arch_set_vbar(void *ptr)
{
    arch_fence();
    asm volatile("msr vbar_el1, %[x]" : : [x] "r"(ptr));
    arch_fence();
}

/* Flush TLB entries. */
static ALWAYS_INLINE void arch_tlbi_vmalle1is()
{
    arch_fence();
    asm volatile("tlbi vmalle1is");
    arch_fence();
}

/* Invalidate the TLB entry for one virtual address, all ASIDs. */
static ALWAYS_INLINE void arch_tlbi_vaae1is(u64 va)
{
    u64 arg = (va >> 12) & 0xFFFFFFFFFULL;
    arch_fence();
    asm volatile("tlbi vaae1is, %0" : : "r"(arg) : "memory");
    arch_fence();
}

/* Invalidate all TLB entries that use one ASID. */
static ALWAYS_INLINE void arch_tlbi_aside1is(u32 asid)
{
    u64 arg = (u64)asid << 48;
    arch_fence();
    asm volatile("tlbi aside1is, %0" : : "r"(arg) : "memory");
    arch_fence();
}

/* Clean the data cache and invalidate the instruction cache for a range.
 * Required after the kernel writes code that EL0 will execute (the I-cache
 * is not coherent with the D-cache on real ARM cores). */
static ALWAYS_INLINE void arch_sync_icache(void *start, u64 size)
{
    u64 ctr;
    asm volatile("mrs %0, ctr_el0" : "=r"(ctr));

    u64 dline = 4ULL << ((ctr >> 16) & 0xF);
    u64 iline = 4ULL << (ctr & 0xF);
    u64 addr = (u64)start;
    u64 end = addr + size;

    for (u64 a = addr & ~(dline - 1); a < end; a += dline)
        asm volatile("dc civac, %0" : : "r"(a) : "memory");
    asm volatile("dsb ish" ::: "memory");

    for (u64 a = addr & ~(iline - 1); a < end; a += iline)
        asm volatile("ic ivau, %0" : : "r"(a) : "memory");
    asm volatile("dsb ish" ::: "memory");
    asm volatile("isb" ::: "memory");
}

/* Set Translation Table Base Register 0 (EL1). */
static ALWAYS_INLINE void arch_set_ttbr0(u64 addr)
{
    arch_fence();
    asm volatile("msr ttbr0_el1, %[x]" : : [x] "r"(addr));
    arch_tlbi_vmalle1is();
}

/* Get Translation Table Base Register 0 (EL1). */
static inline u64 arch_get_ttbr0()
{
    u64 result;
    arch_fence();
    asm volatile("mrs %[x], ttbr0_el1" : [x] "=r"(result));
    arch_fence();
    return result;
}

/* Set Translation Table Base Register 1 (EL1). */
static ALWAYS_INLINE void arch_set_ttbr1(u64 addr)
{
    arch_fence();
    asm volatile("msr ttbr1_el1, %[x]" : : [x] "r"(addr));
    arch_tlbi_vmalle1is();
}

/* Read Fault Address Register. */
static inline u64 arch_get_far()
{
    u64 result;
    arch_fence();
    asm volatile("mrs %[x], far_el1" : [x] "=r"(result));
    arch_fence();
    return result;
}

/* Read Saved Program Status Register (EL1). */
static inline u64 arch_get_spsr()
{
    u64 result;
    arch_fence();
    asm volatile("mrs %[x], spsr_el1" : [x] "=r"(result));
    arch_fence();
    return result;
}

/* Read the current DAIF mask. */
static ALWAYS_INLINE u64 arch_get_daif()
{
    u64 result;
    asm volatile("mrs %[x], daif" : [x] "=r"(result));
    return result;
}

/* Unmask IRQs (leaves FIQ/SError/debug alone). */
static ALWAYS_INLINE void arch_enable_irq()
{
    asm volatile("msr daifclr, #2" ::: "memory");
}

/* Mask IRQs. */
static ALWAYS_INLINE void arch_disable_irq()
{
    asm volatile("msr daifset, #2" ::: "memory");
}

static inline u64 arch_get_tid()
{
    u64 tid;
    asm volatile("mrs %[x], tpidr_el1" : [x] "=r"(tid));
    return tid;
}

static inline void arch_set_tid(u64 tid)
{
    arch_fence();
    asm volatile("msr tpidr_el1, %[x]" : : [x] "r"(tid));
    arch_fence();
}

/* Get User Stack Pointer. */
static inline u64 arch_get_usp()
{
    u64 usp;
    arch_fence();
    asm volatile("mrs %[x], sp_el0" : [x] "=r"(usp));
    arch_fence();
    return usp;
}

/* Set User Stack Pointer. */
static inline void arch_set_usp(u64 usp)
{
    arch_fence();
    asm volatile("msr sp_el0, %[x]" : : [x] "r"(usp));
    arch_fence();
}

static inline u64 arch_get_tid0()
{
    u64 tid;
    asm volatile("mrs %[x], tpidr_el0" : [x] "=r"(tid));
    return tid;
}

static inline void arch_set_tid0(u64 tid)
{
    arch_fence();
    asm volatile("msr tpidr_el0, %[x]" : : [x] "r"(tid));
    arch_fence();
}

static ALWAYS_INLINE void arch_sev()
{
    asm volatile("sev" ::: "memory");
}

static ALWAYS_INLINE void arch_wfe()
{
    asm volatile("wfe" ::: "memory");
}

static ALWAYS_INLINE void arch_wfi()
{
    asm volatile("wfi" ::: "memory");
}

static ALWAYS_INLINE void arch_yield()
{
    asm volatile("yield" ::: "memory");
}

static inline bool _arch_enable_trap()
{
    u64 t;
    asm volatile("mrs %[x], daif" : [x] "=r"(t));
    if (t == 0)
        return true;
    asm volatile("msr daif, %[x]" ::[x] "r"(0ll));
    return false;
}

static inline bool _arch_disable_trap()
{
    u64 t;
    asm volatile("mrs %[x], daif" : [x] "=r"(t));
    if (t != 0)
        return false;
    asm volatile("msr daif, %[x]" ::[x] "r"(0xfll << 6));
    return true;
}

#define arch_with_trap                                    \
    for (int __t_i = (_arch_enable_trap(), 0); __t_i < 1; \
         __t_i++, _arch_disable_trap())

static ALWAYS_INLINE NO_RETURN void arch_stop_cpu()
{
    while (1)
        arch_wfe();
}

#define set_return_addr(addr)                                       \
    (compiler_fence(),                                              \
     ((volatile u64 *)__builtin_frame_address(0))[1] = (u64)(addr), \
     compiler_fence())

void smp_init();