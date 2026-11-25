#include <stdarg.h>
#include "aarch64.h"
#include "define.h"
#include "uart.h"
#include "spinlock.h"

static Spinlock cons_lock;
static volatile bool cons_locking = false;
static volatile bool panicking = false;

void printf_init(void)
{
    initlock(&cons_lock, "console");
    cons_locking = true;
}

static void print_uint(u64 val, u32 base, bool uppercase)
{
    const char *digits = uppercase ? "0123456789ABCDEF" : "0123456789abcdef";
    char buf[32];
    int i = 0;

    if (val == 0)
    {
        uart_putc('0');
        return;
    }

    while (val > 0)
    {
        buf[i++] = digits[val % base];
        val /= base;
    }

    while (i > 0)
    {
        uart_putc(buf[--i]);
    }
}

static void print_int(i64 val)
{
    if (val < 0)
    {
        uart_putc('-');
        print_uint((u64)(-(val + 1)) + 1, 10, false);
    }
    else
    {
        print_uint((u64)val, 10, false);
    }
}

static void kvprintf(const char *fmt, va_list ap)
{
    for (const char *p = fmt; *p; p++)
    {
        if (*p != '%')
        {
            uart_putc(*p);
            continue;
        }
        p++;
        bool is_long = false;
        if (*p == 'l')
        {
            is_long = true;
            p++;
            if (*p == 'l')
                p++;
        }

        switch (*p)
        {
        case 'd':
        case 'i':
            print_int(is_long ? va_arg(ap, i64) : (i64)va_arg(ap, i32));
            break;
        case 'u':
            print_uint(is_long ? va_arg(ap, u64) : (u64)va_arg(ap, u32), 10, false);
            break;
        case 'x':
            print_uint(is_long ? va_arg(ap, u64) : (u64)va_arg(ap, u32), 16, false);
            break;
        case 'X':
            print_uint(is_long ? va_arg(ap, u64) : (u64)va_arg(ap, u32), 16, true);
            break;
        case 'p':
            uart_puts("0x");
            print_uint((u64)va_arg(ap, void *), 16, false);
            break;
        case 's':
        {
            const char *s = va_arg(ap, const char *);
            uart_puts(s ? s : "(null)");
            break;
        }
        case 'c':
            uart_putc((char)va_arg(ap, int));
            break;
        case '%':
            uart_putc('%');
            break;
        default:
            uart_putc('%');
            uart_putc(*p);
            break;
        }
    }
}

void kprintf(const char *fmt, ...)
{
    bool lock = cons_locking && !panicking;
    if (lock)
        acquire(&cons_lock);

    va_list ap;
    va_start(ap, fmt);
    kvprintf(fmt, ap);
    va_end(ap);

    if (lock)
        release(&cons_lock);
}

NO_INLINE NO_RETURN void _panic(const char *file, int line)
{
    panicking = true;
    arch_disable_irq();
    kprintf("\n[KERNEL PANIC] cpu=%d at %s:%d\n", (int)cpuid(), file, line);
    kprintf("  ESR_EL1 = 0x%llx\n", arch_get_esr());
    kprintf("  FAR_EL1 = 0x%llx\n", arch_get_far());
    kprintf("  ELR_EL1 = 0x%llx\n", arch_get_elr());
    arch_stop_cpu();
}