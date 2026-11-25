ENTRY(_start)

SECTIONS
{
    /* Standard EL0 user text base in TTBR0_EL1 (below 2 GB stack) */
    . = 0x00400000;

    .text : {
        *(.text .text.*)
    }
    .rodata : ALIGN(4096) {
        *(.rodata .rodata.*)
    }
    .data : ALIGN(4096) {
        *(.data .data.*)
    }
    .bss : ALIGN(16) {
        *(.bss .bss.*)
        *(COMMON)
    }
}