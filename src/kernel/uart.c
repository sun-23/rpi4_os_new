#include <stdint.h>
#include "aarch64.h"
#include "fbcon.h"
#include "gic.h"
#include "mbox.h"
#include "uart.h"
#include "usbhid.h"
#include "vm.h"

#define UART0_BASE P2V(0xFE201000ULL)
#define UART0_DR (UART0_BASE + 0x00UL)
#define UART0_FR (UART0_BASE + 0x18UL)
#define UART0_IMSC (UART0_BASE + 0x38UL)
#define UART0_ICR (UART0_BASE + 0x44UL)

#define UART_FR_RXFE (1U << 4)
#define UART_IMSC_RXIM (1U << 4)
#define UART_IMSC_RTIM (1U << 6)

// BCM2711 AUX mini UART (UART1) at GPIO14/15 ALT5. This is the UART the
// firmware routes to the header by default when Bluetooth owns PL011, so it
// gives hardware diagnostics without dtoverlay=disable-bt.
#define AUX_BASE P2V(0xFE215000ULL)
#define AUX_IRQ (AUX_BASE + 0x00UL)
#define AUX_ENABLES (AUX_BASE + 0x04UL)
#define AUX_MU_IO (AUX_BASE + 0x40UL)
#define AUX_MU_IER (AUX_BASE + 0x44UL)
#define AUX_MU_IIR (AUX_BASE + 0x48UL)
#define AUX_MU_LCR (AUX_BASE + 0x4CUL)
#define AUX_MU_LSR (AUX_BASE + 0x54UL)
#define AUX_MU_CNTL (AUX_BASE + 0x60UL)
#define AUX_MU_BAUD (AUX_BASE + 0x68UL)

#define AUX_MU_LSR_DATA_READY (1U << 0)

static bool mini_uart_ready;

void uart_enable_mini(void)
{
    // Enable the AUX block (mini UART = bit 0)
    device_put_u32(AUX_ENABLES, device_get_u32(AUX_ENABLES) | 1U);

    // GPIO 14/15 -> ALT5 (mini UART)
    u32 sel = device_get_u32(GPFSEL1);
    sel &= ~((7U << 12) | (7U << 15));
    sel |= ((2U << 12) | (2U << 15));
    device_put_u32(GPFSEL1, sel);

    device_put_u32(AUX_MU_CNTL, 0);

    // Baud = core_clock / (8 * baud). enable_uart=1 normally selects 250 MHz.
    u32 core = mbox_get_clock_rate(4);
    if (core == 0)
        core = 250000000U;
    u32 baud = core / (8U * 115200U);
    if (baud > 0)
        baud -= 1;
    device_put_u32(AUX_MU_BAUD, baud);

    device_put_u32(AUX_MU_LCR, 3U);  // 8-bit
    device_put_u32(AUX_MU_CNTL, 3U); // enable TX + RX

    // Make serial input reach the console/shell. The PL011 UART0 pins are
    // owned by Bluetooth, so RX on GPIO14/15 arrives on the mini UART. Its
    // GIC SPI is 93 (INTID 125, see the /soc/serial@7e215040 DTB node).
    while (device_get_u32(AUX_MU_LSR) & AUX_MU_LSR_DATA_READY)
        (void)device_get_u32(AUX_MU_IO);
    device_put_u32(AUX_MU_IER, 1U); // RX interrupt enable
    gic_enable_irq(IRQ_MINI_UART, 0x01);

    mini_uart_ready = true;
}

void uart_handle_mini_irq(void)
{
    // Drain the RX FIFO; this deasserts the level-triggered AUX interrupt.
    while (device_get_u32(AUX_MU_LSR) & AUX_MU_LSR_DATA_READY)
    {
        char c = (char)(device_get_u32(AUX_MU_IO) & 0xFFU);
        console_push_char(c);
    }
    (void)device_get_u32(AUX_MU_IIR);
    (void)device_get_u32(AUX_IRQ);
}

void uart_enable_rx_irq(void)
{
    // Clear any pending interrupts and unmask RX + Receive Timeout interrupts
    device_put_u32(UART0_ICR, 0x7FFU);
    u32 imsc = device_get_u32(UART0_IMSC);
    device_put_u32(UART0_IMSC, imsc | UART_IMSC_RXIM | UART_IMSC_RTIM);
}

void uart_handle_irq(void)
{
    while (!(device_get_u32(UART0_FR) & UART_FR_RXFE))
    {
        char c = (char)(device_get_u32(UART0_DR) & 0xFFU);
        console_push_char(c);
    }
    device_put_u32(UART0_ICR, UART_IMSC_RXIM | UART_IMSC_RTIM);
}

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
    fbcon_putc(c);

    if (mini_uart_ready) {
        while (!(device_get_u32(AUX_MU_LSR) & (1U << 5)))
            arch_yield();
        device_put_u32(AUX_MU_IO, (u32)(u8)c);
    }
}

void uart_puts(const char *s) {
    while (*s) {
        uart_putc(*s++);
    }
}