.section ".text.boot"
.global _start

.equ KERNBASE_HI, 0xFFFF

_start:
    // Read CPU ID from MPIDR_EL1 (bits [7:0])
    mrs     x0, mpidr_el1
    and     x0, x0, #0xFF

    // Check current Exception Level
    mrs     x2, CurrentEL
    and     x2, x2, #0xC
    cmp     x2, #0x8            // EL2 == 0b1000
    b.ne    el1_entry

    // Configure EL2 -> EL1 transition
    mov     x2, #(1 << 31)      // HCR_EL2.RW = 1 (AArch64 execution in EL1)
    orr     x2, x2, #(1 << 1)   // SWIO hardwired on Pi 4
    msr     hcr_el2, x2

    // Enable CNTP physical timer access from EL1
    mrs     x2, cnthctl_el2
    orr     x2, x2, #3          // EL1PCTEN | EL1PCEN
    msr     cnthctl_el2, x2
    msr     cntvoff_el2, xzr

    // Mask DAIF and return to EL1h (SP_EL1)
    mov     x2, #0x3c5          // D=1, A=1, I=1, F=1, M=0b0101 (EL1h)
    msr     spsr_el2, x2
    adr     x2, el1_entry
    msr     elr_el2, x2
    eret

el1_entry:
    // Enable FP/SIMD in EL1/EL0 (CPACR_EL1.FPEN = 0b11)
    mov     x2, #(3 << 20)
    msr     cpacr_el1, x2
    isb

    // Secondary cores skip BSS zeroing and boot page table setup
    cbnz    x0, enable_boot_mmu

    // Core 0: zero out .bss using physical addresses (MMU is still off)
    ldr     x2, =__bss_start
    ldr     x3, =__bss_end
    ubfx    x2, x2, #0, #48
    ubfx    x3, x3, #0, #48
bss_loop:
    cmp     x2, x3
    b.ge    bss_done
    stp     xzr, xzr, [x2], #16
    b       bss_loop

bss_done:
    // Build minimal 1 GB-block boot page tables (boot_l0 -> boot_l1)
    // using PC-relative physical addresses so both TTBR0 (identity) and
    // TTBR1 (KERNBASE) map RAM (0..1GB) and MMIO (3GB..4GB).
    adrp    x4, boot_l0
    add     x4, x4, :lo12:boot_l0
    adrp    x5, boot_l1
    add     x5, x5, :lo12:boot_l1

    // boot_l0[0] = PA(boot_l1) | PTE_TABLE | PTE_VALID
    orr     x6, x5, #0x3
    str     x6, [x4]

    // boot_l1[0] (0x00000000..0x3FFFFFFF): 1 GB Normal WB-WA Inner-Shareable
    // AttrIdx=2 (0x8) | SH=Inner (0x300) | AF (0x400) | BlockValid (0x1) = 0x709
    mov     x6, #0x709
    str     x6, [x5, #0]

    // boot_l1[3] (0xC0000000..0xFFFFFFFF): 1 GB Device-nGnRnE (PXN | UXN)
    ldr     x6, =0x00600000C0000401
    str     x6, [x5, #24]
    dsb     sy

enable_boot_mmu:
    // MAIR_EL1: Attr0=0x00 (Device), Attr1=0x44 (Normal NC), Attr2=0xFF (Normal WB-WA)
    ldr     x2, =0x0000000000FF4400
    msr     mair_el1, x2

    // TCR_EL1: T0SZ=16, T1SZ=16, 4KB granules, IS/WB-WA, 40-bit IPS (0b010)
    ldr     x2, =0x00000002B5103510
    msr     tcr_el1, x2
    isb

    // Load physical address of boot_l0 into both TTBR0_EL1 and TTBR1_EL1
    adrp    x4, boot_l0
    add     x4, x4, :lo12:boot_l0
    msr     ttbr0_el1, x4
    msr     ttbr1_el1, x4
    dsb     sy
    tlbi    vmalle1is
    dsb     sy
    isb

    // Enable MMU (M=1), Data Cache (C=1), Instruction Cache (I=1), clear A (bit 1)
    mrs     x2, sctlr_el1
    orr     x2, x2, #(1 << 0)
    orr     x2, x2, #(1 << 2)
    orr     x2, x2, #(1 << 12)
    bic     x2, x2, #(1 << 1)
    msr     sctlr_el1, x2
    dsb     sy
    isb

    // Compute per-core higher-half stack pointer: __stack_top - (cpu_id * 0x4000)
    ldr     x1, =__stack_top
    lsl     x2, x0, #14
    sub     x1, x1, x2
    mov     sp, x1

    // Install higher-half exception vector table
    ldr     x2, =vectors
    msr     vbar_el1, x2
    isb

    // Branch to C entry in higher half (TTBR1_EL1)
    cbnz    x0, secondary_jump
    ldr     x2, =kmain
    br      x2

secondary_jump:
    ldr     x2, =secondary_main
    br      x2

.section ".bss"
.align 12
boot_l0:
    .space 4096
boot_l1:
    .space 4096
