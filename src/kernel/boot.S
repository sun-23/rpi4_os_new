.section ".text.boot"
.global _start

_start:
    // Read CPU ID from MPIDR_EL1 (bits [7:0])
    mrs     x0, mpidr_el1
    and     x0, x0, #0xFF

    // Compute per-core stack pointer: __stack_top - (cpu_id * 0x4000)
    ldr     x1, =__stack_top
    lsl     x2, x0, #14
    sub     x1, x1, x2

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
    // Set SP_EL1 for this core
    mov     sp, x1

    // Enable FP/SIMD in EL1 (CPACR_EL1.FPEN = 0b11) so compiler-generated
    // memcpy/memset or NEON instructions do not trap
    mov     x2, #(3 << 20)
    msr     cpacr_el1, x2
    isb

    // Install exception vector table
    ldr     x2, =vectors
    msr     vbar_el1, x2
    isb

    // Branch secondary cores (1, 2, 3) to secondary_main
    cbnz    x0, secondary_entry

    // Core 0: zero out .bss
    ldr     x2, =__bss_start
    ldr     x3, =__bss_end
bss_loop:
    cmp     x2, x3
    b.ge    bss_done
    stp     xzr, xzr, [x2], #16
    b       bss_loop

bss_done:
    bl      kmain
    b       secondary_park

secondary_entry:
    bl      secondary_main

secondary_park:
    wfe
    b       secondary_park