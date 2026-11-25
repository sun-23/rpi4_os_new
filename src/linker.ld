ENTRY(_start)

SECTIONS
{
    /* Raspberry Pi 4B 64-bit firmware loads kernel8.img at 0x80000 */
    . = 0x80000;

    .text.boot : {
        KEEP(*(.text.boot))
    }

    .text : {
        *(.text .text.*)
    }

    .rodata : ALIGN(4096) {
        *(.rodata .rodata.*)
    }

    .data : ALIGN(4096) {
        *(.data .data.*)
    }

    .bss (NOLOAD) : ALIGN(16) {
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