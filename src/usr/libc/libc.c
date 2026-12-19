// Freestanding standard C/POSIX library for xv6-rpi4 user programs.
//
// This is the single libc: syscall wrappers, malloc, string primitives,
// printf/scanf, FILE/stdio, ctype, errno and filesystem/time stubs.
// Non-standard services (framebuffer, shm, net, sysinfo, getdents, exec,
// shutdown/reboot, yield) live in src/usr/os_lib.c.

#include <sys/types.h>
#include "os_syscalls.h"
#include "stdio.h"
#include "stdlib.h"
#include "string.h"
#include "ctype.h"
#include "errno.h"
#include "fcntl.h"
#include "unistd.h"
#include "sys/stat.h"
#include "time.h"

int errno;

struct _FILE
{
    int fd;
    u8 eof;
    u8 error;
    u8 readable;
    u8 writable;
};

static FILE _stdin = {0, 0, 0, 1, 0};
static FILE _stdout = {1, 0, 0, 0, 1};
static FILE _stderr = {2, 0, 0, 0, 1};

FILE *stdin = &_stdin;
FILE *stdout = &_stdout;
FILE *stderr = &_stderr;

// ---------------------------------------------------------------------------
// memory/string helpers missing from ulib.c
// ---------------------------------------------------------------------------

void *memcpy(void *dst, const void *src, usize n)
{
    u8 *d = (u8 *)dst;
    const u8 *s = (const u8 *)src;
    if ((((u64)d ^ (u64)s) & 7U) == 0)
    {
        while (n && ((u64)d & 7U))
        {
            *d++ = *s++;
            n--;
        }
        u64 *d64 = (u64 *)d;
        const u64 *s64 = (const u64 *)s;
        while (n >= 8)
        {
            *d64++ = *s64++;
            n -= 8;
        }
        d = (u8 *)d64;
        s = (const u8 *)s64;
    }
    while (n--)
        *d++ = *s++;
    return dst;
}

void *memmove(void *dst, const void *src, usize n)
{
    u8 *d = (u8 *)dst;
    const u8 *s = (const u8 *)src;
    if (d < s)
    {
        for (usize i = 0; i < n; i++)
            d[i] = s[i];
    }
    else if (d > s)
    {
        for (usize i = n; i > 0; i--)
            d[i - 1] = s[i - 1];
    }
    return dst;
}

void *memset(void *dst, int c, usize n)
{
    u8 *d = (u8 *)dst;
    u8 val = (u8)c;
    while (n && ((u64)d & 7U))
    {
        *d++ = val;
        n--;
    }
    u64 pattern = 0x0101010101010101ULL * (u64)val;
    u64 *d64 = (u64 *)d;
    while (n >= 8)
    {
        *d64++ = pattern;
        n -= 8;
    }
    d = (u8 *)d64;
    while (n--)
        *d++ = val;
    return dst;
}

int memcmp(const void *a, const void *b, usize n)
{
    const u8 *x = (const u8 *)a;
    const u8 *y = (const u8 *)b;
    for (usize i = 0; i < n; i++)
    {
        if (x[i] != y[i])
            return (int)x[i] - (int)y[i];
    }
    return 0;
}

char *strncpy(char *dst, const char *src, usize n)
{
    usize i = 0;
    for (; i < n && src[i]; i++)
        dst[i] = src[i];
    for (; i < n; i++)
        dst[i] = 0;
    return dst;
}

char *strncat(char *dst, const char *src, usize n)
{
    char *p = dst + strlen(dst);
    usize i = 0;
    for (; i < n && src[i]; i++)
        p[i] = src[i];
    p[i] = 0;
    return dst;
}

char *strchr(const char *s, int c)
{
    for (;; s++)
    {
        if (*s == (char)c)
            return (char *)s;
        if (*s == 0)
            return NULL;
    }
}

char *strrchr(const char *s, int c)
{
    const char *last = NULL;
    for (;; s++)
    {
        if (*s == (char)c)
            last = s;
        if (*s == 0)
            return (char *)last;
    }
}

char *strstr(const char *haystack, const char *needle)
{
    if (!*needle)
        return (char *)haystack;

    for (const char *h = haystack; *h; h++)
    {
        const char *a = h;
        const char *b = needle;
        while (*a && *b && *a == *b)
        {
            a++;
            b++;
        }
        if (!*b)
            return (char *)h;
    }
    return NULL;
}

char *strdup(const char *s)
{
    usize n = strlen(s) + 1;
    char *p = (char *)malloc(n);
    if (!p)
        return NULL;
    memcpy(p, s, n);
    return p;
}

int strncmp(const char *a, const char *b, usize n)
{
    for (usize i = 0; i < n; i++)
    {
        unsigned char ca = (unsigned char)a[i];
        unsigned char cb = (unsigned char)b[i];
        if (ca != cb)
            return (int)ca - (int)cb;
        if (ca == 0)
            break;
    }
    return 0;
}

int strcasecmp(const char *a, const char *b)
{
    while (*a && *b)
    {
        int ca = tolower((unsigned char)*a);
        int cb = tolower((unsigned char)*b);
        if (ca != cb)
            return ca - cb;
        a++;
        b++;
    }
    return tolower((unsigned char)*a) - tolower((unsigned char)*b);
}

int strncasecmp(const char *a, const char *b, usize n)
{
    for (usize i = 0; i < n; i++)
    {
        int ca = tolower((unsigned char)a[i]);
        int cb = tolower((unsigned char)b[i]);
        if (ca != cb)
            return ca - cb;
        if (!a[i] || !b[i])
            break;
    }
    return 0;
}

// ---------------------------------------------------------------------------
// ctype
// ---------------------------------------------------------------------------

int isalpha(int c) { return (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z'); }
int isdigit(int c) { return c >= '0' && c <= '9'; }
int isalnum(int c) { return isalpha(c) || isdigit(c); }
int isspace(int c) { return c == ' ' || c == '\t' || c == '\n' || c == '\r' || c == '\f' || c == '\v'; }
int isprint(int c) { return c >= 0x20 && c <= 0x7e; }
int isupper(int c) { return c >= 'A' && c <= 'Z'; }
int islower(int c) { return c >= 'a' && c <= 'z'; }
int toupper(int c) { return islower(c) ? c - 'a' + 'A' : c; }
int tolower(int c) { return isupper(c) ? c - 'A' + 'a' : c; }

// ---------------------------------------------------------------------------
// stdlib helpers
// ---------------------------------------------------------------------------

int atoi(const char *s)
{
    while (isspace((unsigned char)*s))
        s++;
    int sign = 1;
    if (*s == '+' || *s == '-')
    {
        if (*s == '-')
            sign = -1;
        s++;
    }
    int v = 0;
    while (isdigit((unsigned char)*s))
    {
        v = v * 10 + (*s - '0');
        s++;
    }
    return sign * v;
}

int abs(int v) { return v < 0 ? -v : v; }

void abort(void)
{
    exit(134);
}

static int digit_val(char c, int base)
{
    int v = -1;
    if (c >= '0' && c <= '9')
        v = c - '0';
    else if (c >= 'a' && c <= 'z')
        v = c - 'a' + 10;
    else if (c >= 'A' && c <= 'Z')
        v = c - 'A' + 10;
    return (v >= 0 && v < base) ? v : -1;
}

unsigned long strtoul(const char *nptr, char **endptr, int base)
{
    const char *s = nptr;
    while (isspace((unsigned char)*s))
        s++;
    int neg = 0;
    if (*s == '+' || *s == '-')
    {
        neg = (*s == '-');
        s++;
    }
    if ((base == 0 || base == 16) && s[0] == '0' && (s[1] == 'x' || s[1] == 'X'))
    {
        base = 16;
        s += 2;
    }
    else if (base == 0)
    {
        base = (s[0] == '0') ? 8 : 10;
    }
    unsigned long acc = 0;
    int any = 0;
    for (;; s++)
    {
        int d = digit_val(*s, base);
        if (d < 0)
            break;
        acc = acc * (unsigned long)base + (unsigned long)d;
        any = 1;
    }
    if (endptr)
        *endptr = (char *)(any ? s : nptr);
    return neg ? (unsigned long)(-(long)acc) : acc;
}

long strtol(const char *nptr, char **endptr, int base)
{
    const char *s = nptr;
    while (isspace((unsigned char)*s))
        s++;
    int neg = 0;
    if (*s == '+' || *s == '-')
    {
        neg = (*s == '-');
        s++;
    }
    char *ep = NULL;
    unsigned long u = strtoul(s, &ep, base);
    if (endptr)
        *endptr = (ep == s) ? (char *)nptr : ep;
    return neg ? -(long)u : (long)u;
}

void *memchr(const void *s, int c, usize n)
{
    const unsigned char *p = (const unsigned char *)s;
    unsigned char uc = (unsigned char)c;
    for (usize i = 0; i < n; i++)
    {
        if (p[i] == uc)
            return (void *)(p + i);
    }
    return NULL;
}

char *strcat(char *dst, const char *src)
{
    char *d = dst;
    while (*d)
        d++;
    while ((*d++ = *src++))
        ;
    return dst;
}
long labs(long v) { return v < 0 ? -v : v; }

char *getenv(const char *name)
{
    (void)name;
    return NULL;
}

int system(const char *command)
{
    (void)command;
    return -1;
}

void qsort(void *base, usize nmemb, usize size,
           int (*compar)(const void *, const void *))
{
    if (!base || size == 0 || nmemb < 2 || !compar)
        return;

    u8 *a = (u8 *)base;
    u8 *tmp = (u8 *)malloc(size);
    if (!tmp)
        return;

    for (usize i = 1; i < nmemb; i++)
    {
        memcpy(tmp, a + i * size, size);
        usize j = i;
        while (j > 0 && compar(a + (j - 1) * size, tmp) > 0)
        {
            memcpy(a + j * size, a + (j - 1) * size, size);
            j--;
        }
        memcpy(a + j * size, tmp, size);
    }

    free(tmp);
}

// ---------------------------------------------------------------------------
// FILE / stdio
// ---------------------------------------------------------------------------

static int mode_to_flags(const char *mode, int *readable, int *writable, int *append)
{
    *readable = 0;
    *writable = 0;
    *append = 0;

    int plus = 0;
    for (const char *p = mode; *p; p++)
    {
        if (*p == '+')
            plus = 1;
    }

    if (mode[0] == 'r')
    {
        if (plus)
            return O_RDWR;
        *readable = 1;
        return O_RDONLY;
    }
    if (mode[0] == 'w')
    {
        *writable = 1;
        if (plus)
            *readable = 1;
        return (plus ? O_RDWR : O_WRONLY) | O_CREAT | O_TRUNC;
    }
    if (mode[0] == 'a')
    {
        *writable = 1;
        *append = 1;
        if (plus)
            *readable = 1;
        return (plus ? O_RDWR : O_WRONLY) | O_CREAT;
    }

    return -1;
}

FILE *fopen(const char *path, const char *mode)
{
    int readable = 0, writable = 0, append = 0;
    int flags = mode_to_flags(mode, &readable, &writable, &append);
    if (flags < 0)
    {
        errno = EINVAL;
        return NULL;
    }

    int fd = open(path, flags);
    if (fd < 0)
    {
        errno = ENOENT;
        return NULL;
    }

    if (append)
        lseek(fd, 0, SEEK_END);

    FILE *f = (FILE *)malloc(sizeof(FILE));
    if (!f)
    {
        close(fd);
        errno = ENOMEM;
        return NULL;
    }

    f->fd = fd;
    f->eof = 0;
    f->error = 0;
    f->readable = (u8)readable;
    f->writable = (u8)writable;
    return f;
}

int fclose(FILE *f)
{
    if (!f)
        return -1;

    if (f == stdin || f == stdout || f == stderr)
        return 0;

    int fd = f->fd;
    free(f);
    return close(fd);
}

usize fread(void *ptr, usize size, usize nmemb, FILE *f)
{
    if (!f || !f->readable || size == 0 || nmemb == 0)
        return 0;

    usize total = size * nmemb;
    u8 *p = (u8 *)ptr;
    usize got = 0;

    while (got < total)
    {
        i64 n = read(f->fd, p + got, total - got);
        if (n < 0)
        {
            f->error = 1;
            break;
        }
        if (n == 0)
        {
            f->eof = 1;
            break;
        }
        got += (usize)n;
    }

    return got / size;
}

usize fwrite(const void *ptr, usize size, usize nmemb, FILE *f)
{
    if (!f || !f->writable || size == 0 || nmemb == 0)
        return 0;

    usize total = size * nmemb;
    const u8 *p = (const u8 *)ptr;
    usize put = 0;

    while (put < total)
    {
        i64 n = write(f->fd, p + put, total - put);
        if (n <= 0)
        {
            f->error = 1;
            break;
        }
        put += (usize)n;
    }

    return put / size;
}

int fseek(FILE *f, long offset, int whence)
{
    if (!f)
        return -1;
    if (lseek(f->fd, (i64)offset, whence) < 0)
        return -1;
    f->eof = 0;
    return 0;
}

long ftell(FILE *f)
{
    if (!f)
        return -1;
    return (long)lseek(f->fd, 0, SEEK_CUR);
}

int fgetc(FILE *f)
{
    if (!f || !f->readable)
        return -1;
    u8 c;
    i64 n = read(f->fd, &c, 1);
    if (n == 1)
        return c;
    if (n == 0)
        f->eof = 1;
    else
        f->error = 1;
    return -1;
}

char *fgets(char *s, int size, FILE *f)
{
    if (!s || size <= 0 || !f)
        return NULL;

    int i = 0;
    while (i + 1 < size)
    {
        int c = fgetc(f);
        if (c < 0)
            break;
        s[i++] = (char)c;
        if (c == '\n')
            break;
    }

    if (i == 0)
        return NULL;
    s[i] = 0;
    return s;
}

int fputc(int c, FILE *f)
{
    if (!f || !f->writable)
        return -1;
    u8 ch = (u8)c;
    if (write(f->fd, &ch, 1) != 1)
    {
        f->error = 1;
        return -1;
    }
    return (u8)c;
}

int fputs(const char *s, FILE *f)
{
    if (!s || !f || !f->writable)
        return -1;
    usize n = strlen(s);
    if (n == 0)
        return 0;
    return write(f->fd, s, n) == (i64)n ? 0 : -1;
}

int feof(FILE *f) { return f ? f->eof : 0; }
int ferror(FILE *f) { return f ? f->error : 0; }
void clearerr(FILE *f) { if (f) { f->eof = 0; f->error = 0; } }
int fflush(FILE *f) { (void)f; return 0; }
int fileno(FILE *f) { return f ? f->fd : -1; }

int remove(const char *path)
{
    (void)path;
    errno = EINVAL;
    return -1;
}

int rename(const char *oldpath, const char *newpath)
{
    (void)oldpath;
    (void)newpath;
    errno = EINVAL;
    return -1;
}

void perror(const char *s)
{
    if (s && *s)
        fprintf(stderr, "%s: %s\n", s, strerror(errno));
    else
        fprintf(stderr, "%s\n", strerror(errno));
}

// ---------------------------------------------------------------------------
// printf formatting
// ---------------------------------------------------------------------------

typedef struct
{
    char *buf;
    usize cap;
    usize len;
    FILE *f;
} Out;

static void out_ch(Out *o, char c)
{
    if (o->buf)
    {
        if (o->len + 1 < o->cap)
            o->buf[o->len] = c;
    }
    else if (o->f)
    {
        fputc(c, o->f);
    }
    o->len++;
}

static void out_str_n(Out *o, const char *s, usize n)
{
    for (usize i = 0; i < n; i++)
        out_ch(o, s[i]);
}

static void out_pad(Out *o, char c, int n)
{
    while (n-- > 0)
        out_ch(o, c);
}

static void out_uint(Out *o, u64 v, unsigned base, int upper,
                     int width, int zero, int left, int precision, int prefix)
{
    char tmp[32];
    const char *digits = upper ? "0123456789ABCDEF" : "0123456789abcdef";
    int n = 0;

    if (v == 0)
    {
        if (precision != 0)
            tmp[n++] = '0';
    }
    else
    {
        while (v > 0 && n < (int)sizeof(tmp))
        {
            tmp[n++] = digits[v % base];
            v /= base;
        }
    }

    int total = n;
    if (prefix)
        total += 2;
    if (precision > n)
        total += precision - n;

    if (!left && !zero)
        out_pad(o, ' ', width - total);

    if (prefix)
    {
        out_ch(o, '0');
        out_ch(o, upper ? 'X' : 'x');
    }

    int pad = precision - n;
    if (pad > 0)
        out_pad(o, '0', pad);

    if (!left && zero)
        out_pad(o, '0', width - total);

    while (n > 0)
        out_ch(o, tmp[--n]);

    if (left)
        out_pad(o, ' ', width - total);
}

static int vformat(Out *o, const char *fmt, va_list ap)
{
    for (const char *p = fmt; *p; p++)
    {
        if (*p != '%')
        {
            out_ch(o, *p);
            continue;
        }

        p++;
        int left = 0, zero = 0, plus = 0, space = 0, alt = 0;
        for (;; p++)
        {
            if (*p == '-') left = 1;
            else if (*p == '0') zero = 1;
            else if (*p == '+') plus = 1;
            else if (*p == ' ') space = 1;
            else if (*p == '#') alt = 1;
            else break;
        }

        int width = 0;
        while (*p >= '0' && *p <= '9')
        {
            width = width * 10 + (*p - '0');
            p++;
        }

        int precision = -1;
        if (*p == '.')
        {
            p++;
            precision = 0;
            while (*p >= '0' && *p <= '9')
            {
                precision = precision * 10 + (*p - '0');
                p++;
            }
        }

        int length = 0; // 0 int, 1 long, 2 long long, 3 size_t
        while (*p == 'l')
        {
            length++;
            p++;
        }
        if (*p == 'z')
        {
            length = 3;
            p++;
        }

        char conv = *p;
        if (conv == 0)
            break;

        if (conv == '%')
        {
            out_ch(o, '%');
            continue;
        }

        if (conv == 's')
        {
            const char *s = va_arg(ap, const char *);
            if (!s)
                s = "(null)";
            usize n = strlen(s);
            if (precision >= 0 && n > (usize)precision)
                n = (usize)precision;
            int pad = width - (int)n;
            if (!left)
                out_pad(o, ' ', pad);
            out_str_n(o, s, n);
            if (left)
                out_pad(o, ' ', pad);
            continue;
        }

        if (conv == 'c')
        {
            char c = (char)va_arg(ap, int);
            if (!left)
                out_pad(o, ' ', width - 1);
            out_ch(o, c);
            if (left)
                out_pad(o, ' ', width - 1);
            continue;
        }

        if (conv == 'd' || conv == 'i')
        {
            i64 sv;
            if (length >= 2 || length == 3)
                sv = va_arg(ap, i64);
            else if (length == 1)
                sv = va_arg(ap, long);
            else
                sv = va_arg(ap, int);

            u64 uv;
            int neg = sv < 0;
            if (neg)
                uv = (u64)(-(sv + 1)) + 1;
            else
                uv = (u64)sv;

            char tmp[32];
            int n = 0;
            if (uv == 0)
            {
                if (precision != 0)
                    tmp[n++] = '0';
            }
            else
            {
                while (uv > 0 && n < (int)sizeof(tmp))
                {
                    tmp[n++] = (char)('0' + (uv % 10));
                    uv /= 10;
                }
            }

            int sign_len = neg || plus || space ? 1 : 0;
            int total = n + sign_len;
            if (precision > n)
                total += precision - n;

            if (!left && !zero)
                out_pad(o, ' ', width - total);

            if (neg)
                out_ch(o, '-');
            else if (plus)
                out_ch(o, '+');
            else if (space)
                out_ch(o, ' ');

            int pad = precision - n;
            if (pad > 0)
                out_pad(o, '0', pad);
            if (!left && zero)
                out_pad(o, '0', width - total);

            while (n > 0)
                out_ch(o, tmp[--n]);

            if (left)
                out_pad(o, ' ', width - total);
            continue;
        }

        if (conv == 'u' || conv == 'o' || conv == 'x' || conv == 'X' || conv == 'p')
        {
            u64 uv;
            if (conv == 'p')
                uv = (u64)(usize)va_arg(ap, void *);
            else if (length >= 2 || length == 3)
                uv = va_arg(ap, u64);
            else if (length == 1)
                uv = (u64)va_arg(ap, unsigned long);
            else
                uv = (u64)va_arg(ap, unsigned int);

            unsigned base = (conv == 'o') ? 8 : ((conv == 'x' || conv == 'X' || conv == 'p') ? 16 : 10);
            int upper = conv == 'X';
            int prefix = (conv == 'p') || (alt && base == 16 && uv != 0);
            if (conv == 'p')
            {
                // Fixed-width pointer representation.
                if (width < 18)
                    width = 18;
                zero = 1;
            }
            out_uint(o, uv, base, upper, width, zero, left, precision, prefix);
            continue;
        }

        if (conv == 'f')
        {
            // Doom's float paths are patched out for the no-FP build.
            // Keep the argument stream aligned when FP is enabled.
#ifndef DOOM_NO_FP
            (void)va_arg(ap, double);
#endif
            out_ch(o, '0');
            continue;
        }

        // Unknown conversion: emit it literally.
        out_ch(o, '%');
        out_ch(o, conv);
    }

    if (o->buf && o->cap)
    {
        usize n = o->len < o->cap - 1 ? o->len : o->cap - 1;
        o->buf[n] = 0;
    }

    return (int)o->len;
}

int vsnprintf(char *buf, usize size, const char *fmt, va_list ap)
{
    Out o;
    o.buf = buf;
    o.cap = size;
    o.len = 0;
    o.f = NULL;
    if (size)
        buf[0] = 0;
    return vformat(&o, fmt, ap);
}

int snprintf(char *buf, usize size, const char *fmt, ...)
{
    va_list ap;
    va_start(ap, fmt);
    int n = vsnprintf(buf, size, fmt, ap);
    va_end(ap);
    return n;
}

int vsprintf(char *buf, const char *fmt, va_list ap)
{
    return vsnprintf(buf, (usize)-1, fmt, ap);
}

int sprintf(char *buf, const char *fmt, ...)
{
    va_list ap;
    va_start(ap, fmt);
    int n = vsprintf(buf, fmt, ap);
    va_end(ap);
    return n;
}

int vfprintf(FILE *f, const char *fmt, va_list ap)
{
    // Format into a small buffer and issue one write per call. The old
    // per-character fputc() path turned every Doom startup line into dozens
    // of pipe writes, and the terminal repainted for each one.
    char buf[512];
    va_list copy;
    __builtin_va_copy(copy, ap);
    int n = vsnprintf(buf, sizeof(buf), fmt, copy);
    __builtin_va_end(copy);

    if (n >= 0 && (usize)n < sizeof(buf))
    {
        usize off = 0;
        while (off < (usize)n)
        {
            i64 w = write(f->fd, buf + off, (usize)n - off);
            if (w <= 0)
            {
                f->error = 1;
                return -1;
            }
            off += (usize)w;
        }
        return n;
    }

    // Rare long line: fall back to the streaming formatter.
    Out o;
    o.buf = NULL;
    o.cap = 0;
    o.len = 0;
    o.f = f;
    return vformat(&o, fmt, ap);
}

int fprintf(FILE *f, const char *fmt, ...)
{
    va_list ap;
    va_start(ap, fmt);
    int n = vfprintf(f, fmt, ap);
    va_end(ap);
    return n;
}

int puts(const char *s)
{
    if (fputs(s, stdout) < 0)
        return -1;
    return fputc('\n', stdout) < 0 ? -1 : 0;
}

int putchar(int c)
{
    return fputc(c, stdout);
}

// ---------------------------------------------------------------------------
// minimal scanf family
// ---------------------------------------------------------------------------

typedef struct
{
    const char *s;
    FILE *f;
    int unget_c;
    int has_unget;
} Scan;

static int scan_get(Scan *sc)
{
    if (sc->has_unget)
    {
        sc->has_unget = 0;
        return sc->unget_c;
    }
    if (sc->s)
        return *sc->s ? (unsigned char)*sc->s++ : -1;
    if (sc->f)
        return fgetc(sc->f);
    return -1;
}

static void scan_unget(Scan *sc, int c)
{
    if (c < 0)
        return;
    sc->unget_c = c;
    sc->has_unget = 1;
}

static int scan_skip_space(Scan *sc)
{
    int c;
    do
    {
        c = scan_get(sc);
    } while (c >= 0 && isspace(c));
    return c;
}

static int scan_number(Scan *sc, int first, int base, int *digits)
{
    u64 v = 0;
    int n = 0;
    int c = first;

    while (c >= 0)
    {
        int d;
        if (c >= '0' && c <= '9')
            d = c - '0';
        else if (c >= 'a' && c <= 'f')
            d = c - 'a' + 10;
        else if (c >= 'A' && c <= 'F')
            d = c - 'A' + 10;
        else
            break;

        if (d >= base)
            break;

        v = v * (u64)base + (u64)d;
        n++;
        c = scan_get(sc);
    }

    scan_unget(sc, c);
    *digits = n;
    return (int)v;
}

static int vscan(Scan *sc, const char *fmt, va_list ap)
{
    int assigned = 0;

    for (const char *p = fmt; *p; p++)
    {
        if (isspace((unsigned char)*p))
        {
            int c = scan_skip_space(sc);
            scan_unget(sc, c);
            continue;
        }

        if (*p != '%')
        {
            int c = scan_get(sc);
            if (c != (unsigned char)*p)
                return assigned;
            continue;
        }

        p++;
        if (*p == '%')
        {
            int c = scan_get(sc);
            if (c != '%')
                return assigned;
            continue;
        }

        int width = 0;
        while (*p >= '0' && *p <= '9')
        {
            width = width * 10 + (*p - '0');
            p++;
        }

        int length = 0;
        while (*p == 'l')
        {
            length++;
            p++;
        }
        if (*p == 'h')
        {
            length = -1;
            p++;
        }

        char conv = *p;
        if (conv == 0)
            break;

        if (conv != 'c' && conv != '[')
        {
            int c = scan_skip_space(sc);
            scan_unget(sc, c);
        }

        if (conv == 's')
        {
            int c = scan_skip_space(sc);
            char *dst = va_arg(ap, char *);
            int n = 0;
            while (c >= 0 && !isspace(c) && (width == 0 || n < width))
            {
                dst[n++] = (char)c;
                c = scan_get(sc);
            }
            scan_unget(sc, c);
            if (n == 0)
                return assigned;
            dst[n] = 0;
            assigned++;
        }
        else if (conv == 'c')
        {
            char *dst = va_arg(ap, char *);
            int n = width ? width : 1;
            for (int i = 0; i < n; i++)
            {
                int c = scan_get(sc);
                if (c < 0)
                    return assigned;
                dst[i] = (char)c;
            }
            assigned++;
        }
        else if (conv == '[')
        {
            p++; // skip '['
            int negate = 0;
            if (*p == '^')
            {
                negate = 1;
                p++;
            }

            char set[256];
            for (int i = 0; i < 256; i++)
                set[i] = (char)(negate ? 1 : 0);

            while (*p && *p != ']')
            {
                unsigned char lo = (unsigned char)*p++;
                unsigned char hi = lo;
                if (*p == '-' && p[1] && p[1] != ']')
                {
                    p++;
                    hi = (unsigned char)*p++;
                }
                for (unsigned v = lo; v <= hi; v++)
                    set[v] = (char)(negate ? 0 : 1);
            }
            if (*p == ']')
                p--;

            char *dst = va_arg(ap, char *);
            int n = 0;
            for (;;)
            {
                int c = scan_get(sc);
                if (c < 0 || (width && n >= width) || !set[(u8)c])
                {
                    scan_unget(sc, c);
                    break;
                }
                dst[n++] = (char)c;
            }
            if (n == 0)
                return assigned;
            dst[n] = 0;
            assigned++;
        }
        else if (conv == 'd' || conv == 'i' || conv == 'u' ||
                 conv == 'o' || conv == 'x' || conv == 'X')
        {
            int c = scan_skip_space(sc);
            int neg = 0;
            if (c == '+' || c == '-')
            {
                neg = c == '-';
                c = scan_get(sc);
            }

            int base = 10;
            if (conv == 'o')
                base = 8;
            else if (conv == 'x' || conv == 'X')
                base = 16;
            else if (conv == 'i')
            {
                base = 10;
                if (c == '0')
                {
                    base = 8;
                    int c2 = scan_get(sc);
                    if (c2 == 'x' || c2 == 'X')
                    {
                        base = 16;
                        c = scan_get(sc);
                    }
                    else
                    {
                        scan_unget(sc, c2);
                        c = '0';
                    }
                }
            }

            if (base == 16 && c == '0')
            {
                int c2 = scan_get(sc);
                if (c2 == 'x' || c2 == 'X')
                    c = scan_get(sc);
                else
                {
                    scan_unget(sc, c2);
                    c = '0';
                }
            }

            int digits = 0;
            int v = scan_number(sc, c, base, &digits);
            if (digits == 0)
                return assigned;

            if (neg)
                v = -v;

            if (length >= 2)
                *va_arg(ap, i64 *) = (i64)v;
            else if (length == 1)
                *va_arg(ap, long *) = (long)v;
            else if (length == -1)
                *va_arg(ap, short *) = (short)v;
            else
                *va_arg(ap, int *) = v;
            assigned++;
        }
        else
        {
            return assigned;
        }
    }

    return assigned;
}

int vsscanf(const char *str, const char *fmt, va_list ap)
{
    Scan sc;
    sc.s = str;
    sc.f = NULL;
    sc.has_unget = 0;
    sc.unget_c = 0;
    return vscan(&sc, fmt, ap);
}

int sscanf(const char *str, const char *fmt, ...)
{
    va_list ap;
    va_start(ap, fmt);
    int n = vsscanf(str, fmt, ap);
    va_end(ap);
    return n;
}

int fscanf(FILE *f, const char *fmt, ...)
{
    Scan sc;
    sc.s = NULL;
    sc.f = f;
    sc.has_unget = 0;
    sc.unget_c = 0;
    va_list ap;
    va_start(ap, fmt);
    int n = vscan(&sc, fmt, ap);
    va_end(ap);
    return n;
}

// ---------------------------------------------------------------------------
// errno, assertions, time, misc stubs
// ---------------------------------------------------------------------------

char *strerror(int errnum)
{
    switch (errnum)
    {
    case 0: return "Success";
    case ENOENT: return "No such file or directory";
    case EISDIR: return "Is a directory";
    case EBADF: return "Bad file descriptor";
    case ENOMEM: return "Out of memory";
    case EINVAL: return "Invalid argument";
    default: return "Error";
    }
}

void __assert_fail(const char *expr, const char *file, unsigned line,
                   const char *func)
{
    fprintf(stderr, "assertion failed: %s at %s:%u (%s)\n",
            expr ? expr : "?", file ? file : "?", line, func ? func : "?");
    exit(1);
}

typedef struct
{
    u64 freemem;
    u64 nproc;
    u64 uptime;
} LibcSysInfo;

static int libc_sysinfo(LibcSysInfo *si)
{
    return (int)os_syscall3(SYS_sysinfo, (u64)si, 0, 0);
}

static void libc_yield(void)
{
    os_syscall3(SYS_yield, 0, 0, 0);
}

int usleep(unsigned int usec)
{
    LibcSysInfo si;
    if (libc_sysinfo(&si) < 0)
        return -1;
    u64 end = si.uptime * 1000ULL + (u64)usec;
    while (1)
    {
        if (libc_sysinfo(&si) < 0)
            return -1;
        if (si.uptime * 1000ULL >= end)
            break;
        libc_yield();
    }
    return 0;
}

int isatty(int fd) { return fd >= 0 && fd <= 2; }

int access(const char *path, int mode)
{
    (void)mode;
    int fd = open(path, O_RDONLY);
    if (fd < 0)
        return -1;
    close(fd);
    return 0;
}

int stat(const char *path, struct stat *st)
{
    (void)path;
    if (st)
    {
        st->st_mode = 0;
        st->st_size = 0;
    }
    errno = ENOENT;
    return -1;
}

time_t time(time_t *tloc)
{
    i64 utc = os_syscall1(SYS_get_time, 0);
    time_t t;
    if (utc > 0)
    {
        t = (time_t)utc;
    }
    else
    {
        LibcSysInfo si;
        if (libc_sysinfo(&si) < 0)
            return 0;
        t = (time_t)(si.uptime / 1000ULL);
    }
    if (tloc)
        *tloc = t;
    return t;
}

struct tm *gmtime_r(const time_t *timep, struct tm *r)
{
    if (!timep || !r)
        return NULL;
    long t = (long)*timep;
    long days = t / 86400;
    long rem = t % 86400;
    if (rem < 0)
    {
        rem += 86400;
        days--;
    }
    r->tm_hour = (int)(rem / 3600);
    rem %= 3600;
    r->tm_min = (int)(rem / 60);
    r->tm_sec = (int)(rem % 60);
    r->tm_wday = (int)((days + 4) % 7);
    if (r->tm_wday < 0)
        r->tm_wday += 7;

    // Howard Hinnant civil-from-days algorithm
    long z = days + 719468;
    long era = (z >= 0 ? z : z - 146096) / 146097;
    long doe = z - era * 146097;
    long yoe = (doe - doe / 1460 + doe / 36524 - doe / 146096) / 365;
    long y = yoe + era * 400;
    long doy = doe - (365 * yoe + yoe / 4 - yoe / 100);
    long mp = (5 * doy + 2) / 153;
    long d = doy - (153 * mp + 2) / 5 + 1;
    long m = mp + (mp < 10 ? 3 : -9);
    y += (m <= 2);

    r->tm_year = (int)(y - 1900);
    r->tm_mon = (int)(m - 1);
    r->tm_mday = (int)d;
    r->tm_yday = (int)doy;
    r->tm_isdst = 0;
    return r;
}

struct tm *gmtime(const time_t *timep)
{
    static struct tm buf;
    return gmtime_r(timep, &buf);
}

struct tm *localtime(const time_t *timep)
{
    return gmtime(timep);
}

#ifndef DOOM_NO_FP
double atof(const char *s)
{
    while (isspace((unsigned char)*s))
        s++;

    int neg = 0;
    if (*s == '+' || *s == '-')
    {
        neg = *s == '-';
        s++;
    }

    double v = 0.0;
    while (isdigit((unsigned char)*s))
    {
        v = v * 10.0 + (double)(*s - '0');
        s++;
    }

    if (*s == '.')
    {
        s++;
        double place = 0.1;
        while (isdigit((unsigned char)*s))
        {
            v += (double)(*s - '0') * place;
            place *= 0.1;
            s++;
        }
    }

    return neg ? -v : v;
}

double fabs(double x) { return x < 0.0 ? -x : x; }

double sqrt(double x)
{
    if (x <= 0.0)
        return 0.0;
    double r = x;
    for (int i = 0; i < 32; i++)
        r = 0.5 * (r + x / r);
    return r;
}
#endif

// ---------------------------------------------------------------------------
// Standard syscall wrappers and C library primitives (the single libc).
// ---------------------------------------------------------------------------

ssize_t read(int fd, void *buf, usize len)
{
    return (ssize_t)os_syscall3(SYS_read, (u64)fd, (u64)buf, (u64)len);
}

ssize_t write(int fd, const void *buf, usize len)
{
    return (ssize_t)os_syscall3(SYS_write, (u64)fd, (u64)buf, (u64)len);
}

int open(const char *path, int flags, ...)
{
    return (int)os_syscall3(SYS_openat, (u64)-100, (u64)path, (u64)flags);
}

int close(int fd)
{
    return (int)os_syscall3(SYS_close, (u64)fd, 0, 0);
}

off_t lseek(int fd, off_t offset, int whence)
{
    return (off_t)os_syscall3(SYS_lseek, (u64)fd, (u64)offset, (u64)whence);
}

int pipe(int fds[2])
{
    return (int)os_syscall3(SYS_pipe2, (u64)fds, 0, 0);
}

int pipe2(int fds[2], int flags)
{
    return (int)os_syscall3(SYS_pipe2, (u64)fds, (u64)flags, 0);
}

int dup2(int oldfd, int newfd)
{
    return (int)os_syscall3(SYS_dup3, (u64)oldfd, (u64)newfd, 0);
}

pid_t fork(void)
{
    return (pid_t)os_syscall3(SYS_fork, 0, 0, 0);
}

int execv(const char *path, const char *const argv[])
{
    return (int)os_syscall3(SYS_execve, (u64)path, (u64)argv, 0);
}

int chdir(const char *path)
{
    return (int)os_syscall3(SYS_chdir, (u64)path, 0, 0);
}

char *getcwd(char *buf, usize size)
{
    int r = (int)os_syscall3(SYS_getcwd, (u64)buf, (u64)size, 0);
    return r < 0 ? NULL : buf;
}

int unlink(const char *path)
{
    return (int)os_syscall3(SYS_unlink, (u64)path, 0, 0);
}

int mkdir(const char *path, mode_t mode)
{
    return (int)os_syscall3(SYS_mkdir, (u64)path, (u64)mode, 0);
}

pid_t wait(int *status)
{
    return (pid_t)os_syscall3(SYS_wait4, (u64)status, 0, 0);
}

pid_t getpid(void)
{
    return (pid_t)os_syscall3(SYS_getpid, 0, 0, 0);
}

int sched_yield(void)
{
    return (int)os_syscall3(SYS_yield, 0, 0, 0);
}

void exit(int status)
{
    os_syscall1(SYS_exit, (u64)status);
    for (;;)
    {
    }
}

void *sbrk(intptr_t incr)
{
    i64 cur = os_syscall1(SYS_brk, 0);
    if (cur < 0)
        return (void *)-1;
    if (incr == 0)
        return (void *)cur;

    i64 next = os_syscall1(SYS_brk, (u64)(cur + incr));
    if (next < 0)
        return (void *)-1;
    return (void *)cur;
}

void *mmap(void *addr, usize length, int prot, int flags, int fd, off_t offset)
{
    i64 res = os_syscall6(SYS_mmap, (u64)addr, (u64)length, (u64)prot,
                          (u64)flags, (u64)fd, (u64)offset);
    return (res < 0) ? (void *)-1 : (void *)res;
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

// ---------------------------------------------------------------------------
// Minimal heap over sbrk(). Blocks are 16-byte aligned.
// ---------------------------------------------------------------------------

typedef struct __attribute__((aligned(16))) HeapBlock
{
    usize size;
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

    usize total = sizeof(HeapBlock) + need;
    void *base = sbrk((intptr_t)total);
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

int printf(const char *fmt, ...)
{
    va_list ap;
    va_start(ap, fmt);
    int n = vfprintf(stdout, fmt, ap);
    va_end(ap);
    return n;
}
