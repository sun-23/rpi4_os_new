ENTRY(_start)

KERNBASE = 0xFFFF000000000000;

SECTIONS
{
    /* Raspberry Pi 4B 64-bit firmware loads the kernel image at physical
     * 0x80000, while the kernel executes in the TTBR1_EL1 higher half. */
    . = KERNBASE + 0x80000;

    .text.boot : AT(0x80000) {
        KEEP(*(.text.boot))
    }

    .text : AT(ADDR(.text) - KERNBASE) {
        *(.text .text.*)
    }

    /* xHCI DMA memory is kept at a low physical address, like Circle's
     * coherent region. The BCM2711 PCIe inbound window must cover it. */
    . = ALIGN(4096);
    .dma_low (NOLOAD) : AT(ADDR(.dma_low) - KERNBASE) {
        *(.dma_low)
    }

    . = ALIGN(4096);
    .rodata : AT(ADDR(.rodata) - KERNBASE) {
        *(.rodata .rodata.*)
    }

    . = ALIGN(4096);
    .data : AT(ADDR(.data) - KERNBASE) {
        *(.data .data.*)
    }

    . = ALIGN(16);
    .bss (NOLOAD) : AT(ADDR(.bss) - KERNBASE) {
        __bss_start = .;
        *(.bss .bss.*)
        *(COMMON)
        . = ALIGN(16);
        __bss_end = .;
    }

    . = ALIGN(4096);
    _end = .;

    /* Reserve 4 x 16 KB boot stacks right after _end (64 KB total) */
    __stack_bottom = _end;
    __stack_top = _end + 0x10000;
}
