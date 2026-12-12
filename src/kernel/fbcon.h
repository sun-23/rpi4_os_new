#pragma once

// Early boot framebuffer text console. Mirrors kprintf() output to the
// framebuffer until the compositor takes over.
void fbcon_init(void);
void fbcon_disable(void);
void fbcon_putc(char c);
