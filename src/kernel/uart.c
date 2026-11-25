#include <stdint.h>
#include "aarch64.h"
#include "uart.h"

void uart_init(void) {
    arch_dsb_sy();
    // Disable UART0 before configuration
    device_put_u32(UART0_CR, 0);
    arch_dsb_sy();

    // GPIO 14 (TXD0) & 15 (RXD0) -> ALT0 (0b100)
    u32 sel = device_get_u32(GPFSEL1);
    sel &= ~((7U << 12) | (7U << 15));
    sel |=  ((4U << 12) | (4U << 15));
    device_put_u32(GPFSEL1, sel);

    // Disable pull-up/down on GPIO 14 & 15 (BCM2711 uses 2 bits per pin)
    uint32_t pup = device_get_u32(GPIO_PUP_PDN0);
    pup &= ~((3U << 28) | (3U << 30));
    device_put_u32(GPIO_PUP_PDN0, pup);
    arch_dsb_sy();

    // Clear pending interrupts
    device_put_u32(UART0_ICR, 0x7FF);

    // Baud rate = 115200 with 48 MHz UART clock:
    // Divisor = 48,000,000 / (16 * 115200) = 26.041666...
    // IBRD = 26, FBRD = round(0.041666 * 64) = 3
    device_put_u32(UART0_IBRD, 26);
    device_put_u32(UART0_FBRD, 3);

    // 8-bit word length, enable FIFOs (FEN = 1, WLEN = 0b11)
    device_put_u32(UART0_LCRH, (1U << 4) | (3U << 5)); // FIFO + 8N1

    // Enable UART0, TX, and RX
    device_put_u32(UART0_CR, (1U << 0) | (1U << 8) | (1U << 9));
    arch_dsb_sy();
}

void uart_putc(char c) {
    if (c == '\n') {
        uart_putc('\r');
    }
    // Wait while TX FIFO is full (FR bit 5)
    while (device_get_u32(UART0_FR) & (1U << 5))
        arch_yield();
    device_put_u32(UART0_DR, (u32)c);
}

void uart_puts(const char *s) {
    while (*s) {
        uart_putc(*s++);
    }
}