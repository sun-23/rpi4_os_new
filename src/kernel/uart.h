#pragma once

#include "vm.h"

#define PERIPH_BASE P2V(0xFE000000ULL)

// GPIO registers
#define GPFSEL1 (PERIPH_BASE + 0x200004)
#define GPIO_PUP_PDN0 (PERIPH_BASE + 0x2000E4)

// PL011 UART0 registers
#define UART0_BASE (PERIPH_BASE + 0x201000)
#define UART0_DR (UART0_BASE + 0x00)
#define UART0_FR (UART0_BASE + 0x18)
#define UART0_IBRD (UART0_BASE + 0x24)
#define UART0_FBRD (UART0_BASE + 0x28)
#define UART0_LCRH (UART0_BASE + 0x2C)
#define UART0_CR (UART0_BASE + 0x30)
#define UART0_ICR (UART0_BASE + 0x44)

void uart_init(void);
void uart_enable_mini(void);
void uart_putc(char c);
void uart_puts(const char *s);

void uart_enable_rx_irq(void);
void uart_handle_irq(void);
void uart_handle_mini_irq(void);