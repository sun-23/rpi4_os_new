.macro SAVE_REGS
    sub     sp, sp, #(36 * 8)
    stp     x0,  x1,  [sp, #(16 * 0)]
    stp     x2,  x3,  [sp, #(16 * 1)]
    stp     x4,  x5,  [sp, #(16 * 2)]
    stp     x6,  x7,  [sp, #(16 * 3)]
    stp     x8,  x9,  [sp, #(16 * 4)]
    stp     x10, x11, [sp, #(16 * 5)]
    stp     x12, x13, [sp, #(16 * 6)]
    stp     x14, x15, [sp, #(16 * 7)]
    stp     x16, x17, [sp, #(16 * 8)]
    stp     x18, x19, [sp, #(16 * 9)]
    stp     x20, x21, [sp, #(16 * 10)]
    stp     x22, x23, [sp, #(16 * 11)]
    stp     x24, x25, [sp, #(16 * 12)]
    stp     x26, x27, [sp, #(16 * 13)]
    stp     x28, x29, [sp, #(16 * 14)]
    mrs     x21, sp_el0
    mrs     x22, elr_el1
    mrs     x23, spsr_el1
    stp     x30, x21, [sp, #(16 * 15)]
    stp     x22, x23, [sp, #(16 * 16)]
.endm

.macro RESTORE_REGS
    msr     daifset, #0x2
    ldp     x22, x23, [sp, #(16 * 16)]
    ldp     x30, x21, [sp, #(16 * 15)]
    msr     sp_el0,   x21
    msr     elr_el1,  x22
    msr     spsr_el1, x23
    ldp     x28, x29, [sp, #(16 * 14)]
    ldp     x26, x27, [sp, #(16 * 13)]
    ldp     x24, x25, [sp, #(16 * 12)]
    ldp     x22, x23, [sp, #(16 * 11)]
    ldp     x20, x21, [sp, #(16 * 10)]
    ldp     x18, x19, [sp, #(16 * 9)]
    ldp     x16, x17, [sp, #(16 * 8)]
    ldp     x14, x15, [sp, #(16 * 7)]
    ldp     x12, x13, [sp, #(16 * 6)]
    ldp     x10, x11, [sp, #(16 * 5)]
    ldp     x8,  x9,  [sp, #(16 * 4)]
    ldp     x6,  x7,  [sp, #(16 * 3)]
    ldp     x4,  x5,  [sp, #(16 * 2)]
    ldp     x2,  x3,  [sp, #(16 * 1)]
    ldp     x0,  x1,  [sp, #(16 * 0)]
    add     sp, sp, #(36 * 8)
    eret
.endm

// Entry point for processes returning to EL0 after fork()/exec()
.global trapret
trapret:
    RESTORE_REGS

.macro VENTRY label
    .align 7
    b       \label
.endm

.align 11
.global vectors
vectors:
    // Current EL with SP_EL0
    VENTRY bad_exception
    VENTRY bad_exception
    VENTRY bad_exception
    VENTRY bad_exception

    // Current EL with SP_ELx (EL1h)
    VENTRY sync_el1h
    VENTRY irq_el1h
    VENTRY bad_exception
    VENTRY bad_exception

    // Lower EL using AArch64 (EL0 user space)
    VENTRY sync_el0_64
    VENTRY irq_el0_64
    VENTRY bad_exception
    VENTRY bad_exception

    // Lower EL using AArch32
    VENTRY bad_exception
    VENTRY bad_exception
    VENTRY bad_exception
    VENTRY bad_exception

sync_el1h:
    SAVE_REGS
    mov     x0, sp
    bl      handle_sync_c
    RESTORE_REGS

irq_el1h:
    SAVE_REGS
    bl      handle_irq_c
    RESTORE_REGS

sync_el0_64:
    SAVE_REGS
    mov     x0, sp
    bl      handle_sync_c
    RESTORE_REGS

irq_el0_64:
    SAVE_REGS
    bl      handle_irq_c
    RESTORE_REGS

bad_exception:
    wfe
    b       bad_exception