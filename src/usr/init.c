typedef unsigned long long u64;
typedef long long i64;

static inline i64 syscall3(u64 num, u64 a0, u64 a1, u64 a2)
{
    register u64 x8 asm("x8") = num;
    register u64 x0 asm("x0") = a0;
    register u64 x1 asm("x1") = a1;
    register u64 x2 asm("x2") = a2;
    asm volatile("svc #0"
                 : "+r"(x0)
                 : "r"(x1), "r"(x2), "r"(x8)
                 : "memory");
    return (i64)x0;
}

static void prints(const char *s)
{
    u64 len = 0;
    while (s[len])
        len++;
    syscall3(64 /* SYS_write */, 1, (u64)s, len);
}

void _start(void)
{
    prints("\n[EL0] Hello from user space on Raspberry Pi 4B!\n");
    prints("[EL0] Type characters (echo test via SYS_read/SYS_write):\n> ");

    char ch;
    while (1)
    {
        if (syscall3(63 /* SYS_read */, 0, (u64)&ch, 1) == 1)
        {
            if (ch == '\r')
                ch = '\n';
            syscall3(64 /* SYS_write */, 1, (u64)&ch, 1);
            if (ch == '\n')
                prints("> ");
        }
    }
}