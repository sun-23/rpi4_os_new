#include "ulib.h"
#include <stdarg.h>

static inline i64 syscall1(u64 num, u64 a0)
{
    register u64 x8 asm("x8") = num;
    register u64 x0 asm("x0") = a0;
    asm volatile("svc #0"
                 : "+r"(x0)
                 : "r"(x8)
                 : "memory");
    return (i64)x0;
}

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

static inline i64 syscall6(u64 num, u64 a0, u64 a1, u64 a2, u64 a3, u64 a4, u64 a5)
{
    register u64 x8 asm("x8") = num;
    register u64 x0 asm("x0") = a0;
    register u64 x1 asm("x1") = a1;
    register u64 x2 asm("x2") = a2;
    register u64 x3 asm("x3") = a3;
    register u64 x4 asm("x4") = a4;
    register u64 x5 asm("x5") = a5;
    asm volatile("svc #0"
                 : "+r"(x0)
                 : "r"(x1), "r"(x2), "r"(x3), "r"(x4), "r"(x5), "r"(x8)
                 : "memory");
    return (i64)x0;
}

int fb_info(FbInfo *info)
{
    return (int)syscall3(401, (u64)info, 0, 0);
}

void *mmap(void *addr, usize length, int prot, int flags, int fd, u64 offset)
{
    i64 res = syscall6(222, (u64)addr, length, (u64)prot, (u64)flags, (u64)fd, offset);
    return (res < 0) ? (void *)-1 : (void *)res;
}

int fb_flush(int x, int y, int w, int h)
{
    return (int)syscall6(SYS_fb_flush, (u64)x, (u64)y, (u64)w, (u64)h, 0, 0);
}

int fb_flip(void)
{
    return (int)syscall1(SYS_fb_flip, 0);
}

void yield(void)
{
    syscall3(SYS_yield, 0, 0, 0);
}

void system_shutdown(void)
{
    syscall1(SYS_shutdown, 0);
    for (;;)
        syscall3(SYS_yield, 0, 0, 0);
}

void system_reboot(void)
{
    syscall1(SYS_reboot, 0);
    for (;;)
        syscall3(SYS_yield, 0, 0, 0);
}

i64 lseek(int fd, i64 offset, int whence)
{
    return syscall3(SYS_lseek, (u64)fd, (u64)offset, (u64)whence);
}

i64 read(int fd, void *buf, usize len) { return syscall3(63, (u64)fd, (u64)buf, len); }
i64 write(int fd, const void *buf, usize len) { return syscall3(64, (u64)fd, (u64)buf, len); }
int open(const char *path, int flags) { return (int)syscall3(56, (u64)-100, (u64)path, (u64)flags); }
int close(int fd) { return (int)syscall3(57, (u64)fd, 0, 0); }
int pipe(int fds[2]) { return (int)syscall3(59, (u64)fds, 0, 0); }
int mkdir(const char *path, unsigned int mode) { return (int)syscall3(408, (u64)path, (u64)mode, 0); }
int unlink(const char *path) { return (int)syscall3(409, (u64)path, 0, 0); }
int procinfo(ProcStat *out, int max) { return (int)syscall3(410, (u64)out, (u64)max, 0); }
int chdir(const char *path) { return (int)syscall3(411, (u64)path, 0, 0); }
int getcwd(char *buf, int size) { return (int)syscall3(412, (u64)buf, (u64)size, 0); }
int pipe2(int fds[2], int flags) {return (int)syscall3(59, (u64)fds, flags, 0); }
int dup2(int oldfd, int newfd) { return (int)syscall3(24, (u64)oldfd, (u64)newfd, 0); }
int fork(void) { return (int)syscall3(220, 0, 0, 0); }
int exec(const char *path, const char *const argv[]) { return (int)syscall3(221, (u64)path, (u64)argv, 0); }
int wait(int *status) { return (int)syscall3(260, (u64)status, 0, 0); }
int wait_nohang(int *status) { return (int)syscall3(260, (u64)status, WNOHANG, 0); }
int getpid(void) { return (int)syscall3(172, 0, 0, 0); }
int getdents(int fd, DirEntry *buf, int max) { return (int)syscall3(61, (u64)fd, (u64)buf, (u64)max); }
int sysinfo(SysInfo *info) { return (int)syscall3(400, (u64)info, 0, 0); }

int shm_create(u64 size)
{
    return (int)syscall1(SYS_shm_create, size);
}

int shm_destroy(int shm_id)
{
    return (int)syscall1(SYS_shm_destroy, (u64)shm_id);
}

void *shm_map(int shm_id)
{
    i64 res = syscall1(SYS_shm_map, (u64)shm_id);
    return (res < 0) ? (void *)-1 : (void *)res;
}

void exit(int status)
{
    syscall3(93, (u64)status, 0, 0);
    while (1)
    {
    }
}

void *sbrk(int incr)
{
    i64 cur = syscall1(SYS_brk, 0);
    if (cur < 0)
        return (void *)-1;
    if (incr == 0)
        return (void *)cur;

    i64 next = syscall1(SYS_brk, (u64)(cur + incr));
    if (next < 0)
        return (void *)-1;
    return (void *)cur;
}

usize strlen(const char *s)
{
    usize n = 0;
    while (s[n])
        n++;
    return n;
}

int strcmp(const char *s1, const char *s2)
{
    while (*s1 && *s1 == *s2)
    {
        s1++;
        s2++;
    }
    return (int)(u8)*s1 - (int)(u8)*s2;
}

char *strcpy(char *dst, const char *src)
{
    char *r = dst;
    while ((*dst++ = *src++))
    {
    }
    return r;
}

static void print_uint(u64 val, int base)
{
    char buf[32];
    const char *digits = "0123456789abcdef";
    int i = 0;
    if (val == 0)
    {
        write(1, "0", 1);
        return;
    }
    while (val > 0)
    {
        buf[i++] = digits[val % (u64)base];
        val /= (u64)base;
    }
    while (i > 0)
    {
        write(1, &buf[--i], 1);
    }
}

int printf(const char *fmt, ...)
{
    va_list ap;
    va_start(ap, fmt);
    for (const char *p = fmt; *p; p++)
    {
        if (*p != '%')
        {
            write(1, p, 1);
            continue;
        }
        p++;
        bool left_align = false;
        if (*p == '-')
        {
            left_align = true;
            p++;
        }
        bool zero_pad = false;
        if (*p == '0')
        {
            zero_pad = true;
            p++;
        }
        int width = 0;
        while (*p >= '0' && *p <= '9')
        {
            width = width * 10 + (*p - '0');
            p++;
        }
        bool is_long = false;
        while (*p == 'l')
        {
            is_long = true;
            p++;
        }
        if (*p == 'z')
        {
            is_long = true;
            p++;
        }

        if (*p == 'c')
        {
            char ch = (char)va_arg(ap, int);
            write(1, &ch, 1);
        }
        else if (*p == 's')
        {
            const char *s = va_arg(ap, const char *);
            if (!s)
                s = "(null)";
            int len = (int)strlen(s);
            if (!left_align)
            {
                for (int i = len; i < width; i++)
                    write(1, " ", 1);
            }
            write(1, s, (usize)len);
            if (left_align)
            {
                for (int i = len; i < width; i++)
                    write(1, " ", 1);
            }
        }
        else if (*p == 'd' || *p == 'i')
        {
            i64 v = is_long ? va_arg(ap, i64) : (i64)va_arg(ap, int);
            if (v < 0)
            {
                write(1, "-", 1);
                v = -v;
                if (width > 0)
                    width--;
            }
            if (width > 0 && !left_align)
            {
                u64 t = (u64)v;
                int digits_len = (t == 0) ? 1 : 0;
                while (t > 0) { digits_len++; t /= 10; }
                char pad = zero_pad ? '0' : ' ';
                for (int i = digits_len; i < width; i++)
                    write(1, &pad, 1);
            }
            print_uint((u64)v, 10);
        }
        else if (*p == 'u')
        {
            u64 v = is_long ? va_arg(ap, u64) : (u64)va_arg(ap, u32);
            print_uint(v, 10);
        }
        else if (*p == 'x')
        {
            u64 v = is_long ? va_arg(ap, u64) : (u64)va_arg(ap, u32);
            print_uint(v, 16);
        }
        else if (*p == 'X')
        {
            u64 v = is_long ? va_arg(ap, u64) : (u64)va_arg(ap, u32);
            char buf[32];
            const char *digits = "0123456789ABCDEF";
            int i = 0;
            if (v == 0) {
                write(1, "0", 1);
            } else {
                while (v > 0 && i < 32) {
                    buf[i++] = digits[v % 16];
                    v /= 16;
                }
                while (i > 0)
                    write(1, &buf[--i], 1);
            }
        }
        else if (*p == 'p')
        {
            u64 v = (u64)va_arg(ap, void *);
            write(1, "0x", 2);
            print_uint(v, 16);
        }
        else if (*p == '%')
        {
            write(1, "%", 1);
        }
    }
    va_end(ap);
    return 0;
}
// ---------------------------------------------------------------------------
// Minimal user heap over sbrk(). Blocks are 16-byte aligned so they satisfy
// the AArch64 ABI requirements for malloc()/calloc()/realloc().
// ---------------------------------------------------------------------------

typedef struct __attribute__((aligned(16))) HeapBlock
{
    usize size;          // payload bytes, 16-byte aligned
    struct HeapBlock *next;
    usize free;
} HeapBlock;

static HeapBlock *heap_head;

static usize heap_align(usize n)
{
    return (n + 15ULL) & ~15ULL;
}

void *malloc(usize size)
{
    if (size == 0)
        size = 1;

    usize need = heap_align(size);

    for (HeapBlock *b = heap_head; b; b = b->next)
    {
        if (!b->free || b->size < need)
            continue;

        // Split when the remainder can hold a new header plus useful payload.
        if (b->size >= need + sizeof(HeapBlock) + 16)
        {
            HeapBlock *nb = (HeapBlock *)((u8 *)(b + 1) + need);
            nb->size = b->size - need - sizeof(HeapBlock);
            nb->next = b->next;
            nb->free = 1;
            b->next = nb;
            b->size = need;
        }

        b->free = 0;
        return (void *)(b + 1);
    }

    // Extend the heap at its end.
    usize total = sizeof(HeapBlock) + need;
    void *base = sbrk((int)total);
    if (base == (void *)-1)
        return NULL;

    HeapBlock *nb = (HeapBlock *)base;
    nb->size = need;
    nb->next = NULL;
    nb->free = 0;

    if (!heap_head)
    {
        heap_head = nb;
    }
    else
    {
        HeapBlock *tail = heap_head;
        while (tail->next)
            tail = tail->next;
        tail->next = nb;
    }

    return (void *)(nb + 1);
}

void free(void *ptr)
{
    if (!ptr)
        return;

    HeapBlock *b = ((HeapBlock *)ptr) - 1;
    b->free = 1;

    // Coalesce adjacent free blocks.
    for (HeapBlock *p = heap_head; p; p = p->next)
    {
        while (p->free && p->next && p->next->free)
        {
            p->size += sizeof(HeapBlock) + p->next->size;
            p->next = p->next->next;
        }
    }
}

void *calloc(usize nmemb, usize size)
{
    if (nmemb != 0 && size > (usize)-1 / nmemb)
        return NULL;

    usize total = nmemb * size;
    void *p = malloc(total);
    if (!p)
        return NULL;

    u8 *bytes = (u8 *)p;
    for (usize i = 0; i < total; i++)
        bytes[i] = 0;

    return p;
}

void *realloc(void *ptr, usize size)
{
    if (!ptr)
        return malloc(size);
    if (size == 0)
    {
        free(ptr);
        return NULL;
    }

    HeapBlock *old = ((HeapBlock *)ptr) - 1;
    if (old->size >= size)
        return ptr;

    void *n = malloc(size);
    if (!n)
        return NULL;

    u8 *dst = (u8 *)n;
    u8 *src = (u8 *)ptr;
    usize copy = old->size < size ? old->size : size;
    for (usize i = 0; i < copy; i++)
        dst[i] = src[i];

    free(ptr);
    return n;
}
