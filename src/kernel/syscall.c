// src/kernel/syscall.c
#include "aarch64.h"
#include "elf.h"
#include "kalloc.h"
#include "printf.h"
#include "proc.h"
#include "syscall.h"
#include "uart.h"
#include "vm.h"
#include "file.h"
#include "fb.h"
#include "shm.h"
#include "audio.h"
#include "string.h"
#include "pwm_audio.h"
#include "fat32.h"
#include "net.h"
#include "power.h"
#include "rng.h"
#include "walltime.h"

#define USER_MMAP_BASE 0x40000000ULL

static int copyin_bytes(pagetable_t pt, void *dst, u64 uva, usize len)
{
    u8 *d = (u8 *)dst;
    for (usize i = 0; i < len; i++)
    {
        u64 pa = walkaddr(pt, uva + i);
        if (!pa)
            return -1;
        d[i] = *(u8 *)P2V(pa);
    }
    return 0;
}

static int copyin_str(pagetable_t pt, char *dst, u64 uva, usize max)
{
    if (max == 0)
        return -1;
    for (usize i = 0; i < max - 1; i++)
    {
        u64 pa = walkaddr(pt, uva + i);
        if (!pa)
            return -1;
        dst[i] = *(char *)P2V(pa);
        if (dst[i] == '\0')
            return 0;
    }
    dst[max - 1] = '\0';
    return 0;
}

static int copyout_bytes(pagetable_t pt, u64 uva, const void *src, usize len)
{
    const u8 *s = (const u8 *)src;
    for (usize i = 0; i < len; i++)
    {
        u64 pa = walkaddr_write(pt, uva + i);
        if (!pa)
            return -1;
        *(u8 *)P2V(pa) = s[i];
    }
    return 0;
}

static i64 sys_write(Trapframe *tf)
{
    int fd = (int)tf->regs[0];
    u64 uva = tf->regs[1];
    u64 len = tf->regs[2];
    Proc *p = myproc();

    if (fd < 0 || fd >= NOFILE || !p->ofile[fd])
        return -1;
    return file_write(p->ofile[fd], uva, len);
}

static i64 sys_read(Trapframe *tf)
{
    int fd = (int)tf->regs[0];
    u64 uva = tf->regs[1];
    u64 len = tf->regs[2];
    Proc *p = myproc();

    if (fd < 0 || fd >= NOFILE || !p->ofile[fd])
        return -1;
    return file_read(p->ofile[fd], uva, len);
}

static i64 sys_lseek(Trapframe *tf)
{
    int fd = (int)tf->regs[0];
    i64 offset = (i64)tf->regs[1];
    int whence = (int)tf->regs[2];
    Proc *p = myproc();

    if (fd < 0 || fd >= NOFILE || !p->ofile[fd])
        return -1;
    return file_lseek(p->ofile[fd], offset, whence);
}

static i64 sys_brk(Trapframe *tf)
{
    u64 new_sz = tf->regs[0];
    Proc *p = myproc();
    if (new_sz == 0)
        return (i64)p->sz;

    u64 old_end = PGROUNDUP(p->sz);
    u64 new_end = PGROUNDUP(new_sz);
    if (new_end > old_end)
    {
        for (u64 va = old_end; va < new_end; va += PGSIZE)
        {
            void *kva = kalloc();
            if (!kva)
                return -1;
            if (mappages(p->pagetable, va, PGSIZE, V2P((u64)kva), PTE_USER_RW) < 0)
            {
                kfree(kva);
                return -1;
            }
        }
    }
    p->sz = new_sz;
    return (i64)p->sz;
}

static i64 sys_execve(Trapframe *tf)
{
    u64 path_uva = tf->regs[0];
    u64 argv_uva = tf->regs[1];
    Proc *p = myproc();
    char path[64];

    if (copyin_str(p->pagetable, path, path_uva, sizeof(path)) < 0)
        return -1;

    char arg_buf[15][64];
    const char *argv[16];
    int argc = 0;

    if (argv_uva)
    {
        for (; argc < 15; argc++)
        {
            u64 str_uva = 0;
            if (copyin_bytes(p->pagetable, &str_uva, argv_uva + (u64)argc * 8, sizeof(u64)) < 0)
                return -1;
            if (str_uva == 0)
                break;
            if (copyin_str(p->pagetable, arg_buf[argc], str_uva, sizeof(arg_buf[argc])) < 0)
                return -1;
            argv[argc] = arg_buf[argc];
        }
    }

    if (argc == 0)
    {
        argv[0] = path;
        argc = 1;
    }
    argv[argc] = NULL;

    return kexec(path, argv);
}

extern int pipe_alloc(File **f0, File **f1);

static i64 sys_dup3(Trapframe *tf)
{
    int oldfd = (int)tf->regs[0];
    int newfd = (int)tf->regs[1];
    Proc *p = myproc();

    if (oldfd < 0 || oldfd >= NOFILE || newfd < 0 || newfd >= NOFILE || !p->ofile[oldfd])
        return -1;
    if (oldfd == newfd)
        return newfd;

    if (p->ofile[newfd])
    {
        file_close(p->ofile[newfd]);
        p->ofile[newfd] = NULL;
    }
    p->ofile[newfd] = file_dup(p->ofile[oldfd]);
    return newfd;
}

static i64 sys_pipe2(Trapframe *tf)
{
    u64 fds_uva = tf->regs[0];
    Proc *p = myproc();
    File *rf = NULL, *wf = NULL;

    int flags = (int)tf->regs[1];

    if (pipe_alloc(&rf, &wf) < 0)
        return -1;

    rf->nonblock = (flags & O_NONBLOCK) != 0;

    int fd0 = fd_alloc(rf);
    if (fd0 < 0)
    {
        file_close(rf);
        file_close(wf);
        return -1;
    }
    int fd1 = fd_alloc(wf);
    if (fd1 < 0)
    {
        p->ofile[fd0] = NULL;
        file_close(rf);
        file_close(wf);
        return -1;
    }

    int fds[2] = {fd0, fd1};
    if (copyout_bytes(p->pagetable, fds_uva, fds, sizeof(fds)) < 0)
    {
        p->ofile[fd0] = NULL;
        p->ofile[fd1] = NULL;
        file_close(rf);
        file_close(wf);
        return -1;
    }
    return 0;
}

static bool path_is_fb0(const char *p)
{
    const char *t = "/dev/fb0";
    for (int i = 0; t[i] || p[i]; i++)
    {
        if (t[i] != p[i])
            return false;
    }
    return true;
}

static bool path_is_mouse0(const char *p)
{
    const char *t = "/dev/mouse0";
    for (int i = 0; t[i] || p[i]; i++)
    {
        if (t[i] != p[i])
            return false;
    }
    return true;
}

static bool path_is_kbd0(const char *p)
{
    const char *t = "/dev/kbd0";
    for (int i = 0; t[i] || p[i]; i++)
    {
        if (t[i] != p[i])
            return false;
    }
    return true;
}

static bool path_is_audio(const char *p)
{
    const char *t = "/dev/audio";
    for (int i = 0; t[i] || p[i]; i++)
    {
        if (t[i] != p[i])
            return false;
    }
    return true;
}

static bool path_is_console(const char *p)
{
    const char *t = "/dev/console";
    for (int i = 0; t[i] || p[i]; i++)
    {
        if (t[i] != p[i])
            return false;
    }
    return true;
}

static void user_path(Proc *p, const char *in, char *out, usize outsz);

typedef struct
{
    int pid;
    int state;
    u64 mem;
    char name[16];
} ProcStatKernel;

static i64 sys_mkdir(Trapframe *tf)
{
    Proc *p = myproc();
    char path[64], resolved[64];
    if (copyin_str(p->pagetable, path, tf->regs[0], sizeof(path)) < 0)
        return -1;
    user_path(p, path, resolved, sizeof(resolved));
    return fat32_mkdir(resolved) ? 0 : -1;
}

static i64 sys_unlink(Trapframe *tf)
{
    Proc *p = myproc();
    char path[64], resolved[64];
    if (copyin_str(p->pagetable, path, tf->regs[0], sizeof(path)) < 0)
        return -1;
    user_path(p, path, resolved, sizeof(resolved));
    return fat32_unlink(resolved) ? 0 : -1;
}

static i64 sys_procinfo(Trapframe *tf)
{
    Proc *p = myproc();
    u64 uva = tf->regs[0];
    int max = (int)tf->regs[1];
    if (max < 0)
        max = 0;
    if (max > 16)
        max = 16;

    ProcStatKernel tmp[16];
    int n = 0;
    for (int i = 0; i < NPROC && n < max; i++)
    {
        Proc *q = &procs[i];
        acquire(&q->lock);
        if (q->state != UNUSED)
        {
            tmp[n].pid = q->pid;
            tmp[n].state = (int)q->state;
            tmp[n].mem = q->sz;
            for (int k = 0; k < 16; k++)
                tmp[n].name[k] = q->name[k];
            n++;
        }
        release(&q->lock);
    }

    if (n > 0 && copyout_bytes(p->pagetable, uva, tmp,
                               (usize)n * sizeof(ProcStatKernel)) < 0)
        return -1;
    return n;
}

static void copy_str_buf(char *dst, const char *src, usize dstsz)
{
    usize i = 0;
    while (src[i] && i + 1 < dstsz)
    {
        dst[i] = src[i];
        i++;
    }
    dst[i] = '\0';
}

static void normalize_path(const char *in, char *out, usize outsz)
{
    char tmp[128];
    usize tl = 0;
    const char *p = in;

    while (*p)
    {
        while (*p == '/')
            p++;
        if (!*p)
            break;

        char comp[32];
        int cn = 0;
        while (*p && *p != '/' && cn < 31)
            comp[cn++] = *p++;
        comp[cn] = '\0';

        if (strcmp(comp, ".") == 0)
            continue;
        if (strcmp(comp, "..") == 0)
        {
            while (tl > 0 && tmp[tl - 1] != '/')
                tl--;
            if (tl > 0)
                tl--;
            continue;
        }

        if (tl + (usize)cn + 2 >= sizeof(tmp))
            break;
        tmp[tl++] = '/';
        for (int i = 0; i < cn; i++)
            tmp[tl++] = comp[i];
    }

    if (tl == 0)
    {
        copy_str_buf(out, "/", outsz);
        return;
    }

    usize n = tl < outsz - 1 ? tl : outsz - 1;
    for (usize i = 0; i < n; i++)
        out[i] = tmp[i];
    out[n] = '\0';
}

static void user_path(Proc *p, const char *in, char *out, usize outsz)
{
    char joined[128];
    if (in[0] == '/')
    {
        copy_str_buf(joined, in, sizeof(joined));
    }
    else
    {
        copy_str_buf(joined, p->cwd, sizeof(joined));
        usize l = strlen(joined);
        if (l == 0 || joined[l - 1] != '/')
        {
            if (l + 1 < sizeof(joined))
            {
                joined[l++] = '/';
                joined[l] = '\0';
            }
        }
        copy_str_buf(joined + l, in, sizeof(joined) - l);
    }
    normalize_path(joined, out, outsz);
}

static i64 sys_chdir(Trapframe *tf)
{
    Proc *p = myproc();
    char path[64], resolved[64];
    if (copyin_str(p->pagetable, path, tf->regs[0], sizeof(path)) < 0)
        return -1;
    user_path(p, path, resolved, sizeof(resolved));
    bool ok = fat32_dir_exists(resolved);
    if (!ok)
        return -1;
    copy_str_buf(p->cwd, resolved, sizeof(p->cwd));
    return 0;
}

static i64 sys_getcwd(Trapframe *tf)
{
    Proc *p = myproc();
    u64 uva = tf->regs[0];
    int size = (int)tf->regs[1];
    usize len = strlen(p->cwd) + 1;
    if (size <= 0 || (usize)size < len)
        return -1;
    return copyout_bytes(p->pagetable, uva, p->cwd, len);
}

static i64 sys_openat(Trapframe *tf)
{
    u64 path_uva = tf->regs[1];
    Proc *p = myproc();
    char path[64];

    if (copyin_str(p->pagetable, path, path_uva, sizeof(path)) < 0)
        return -1;

    char rpath[64];
    user_path(p, path, rpath, sizeof(rpath));

    File *f = file_alloc();
    if (!f)
        return -1;

    if (path_is_fb0(path))
    {
        const Framebuffer *fb = fb_get_info();
        if (!fb || !fb->addr)
        {
            file_close(f);
            return -1;
        }
        f->type = FD_FB0;
        f->readable = true;
        f->writable = true;
    }
    else if (path_is_mouse0(path))
    {
        int flags = (int)tf->regs[2];
        f->type = FD_MOUSE0;
        f->readable = true;
        f->writable = false;
        f->nonblock = (flags & O_NONBLOCK) != 0;
    }
    else if (path_is_kbd0(path))
    {
        int flags = (int)tf->regs[2];
        f->type = FD_KBD0;
        f->readable = true;
        f->writable = false;
        f->nonblock = (flags & O_NONBLOCK) != 0;
    }
    else if (path_is_audio(path))
    {
        if (!audio_ready())
        {
            file_close(f);
            return -1;
        }
        f->type = FD_AUDIO;
        f->readable = false;
        f->writable = true;
    }
    else if (path_is_console(path))
    {
        int flags = (int)tf->regs[2];
        f->type = FD_CONSOLE;
        f->readable = true;
        f->writable = true;
        f->nonblock = (flags & O_NONBLOCK) != 0;
    }
    else if (strcmp(rpath, "/") == 0 || fat32_dir_exists(rpath))
    {
        int flags = (int)tf->regs[2];
        if (flags & O_CREAT)
        {
            file_close(f);
            return -1; // O_CREAT on an existing directory
        }
        f->type = FD_FAT32;
        f->readable = true;
        f->writable = false;
        f->is_dir = true;
        copy_str_buf(f->path, rpath, sizeof(f->path));
    }
    else 
    {
        int flags = (int)tf->regs[2];
        bool want_write = (flags & (O_WRONLY | O_RDWR)) != 0;
        if (flags & O_CREAT)
        {
            if (!fat32_create(rpath, (flags & O_TRUNC) != 0, &f->fat))
            {
                file_close(f);
                return -1;
            }
        }
        else
        {
            if (!fat32_open(rpath, &f->fat))
            {
                file_close(f);
                return -1;
            }
            if ((f->fat.attr & 0x10) != 0)
            {
                f->type = FD_FAT32;
                f->readable = true;
                f->writable = false;
                f->is_dir = true;
                copy_str_buf(f->path, rpath, sizeof(f->path));
            }
            else if (want_write && (flags & O_TRUNC) && f->fat.first_cluster >= 2)
            {
                fat32_create(rpath, true, &f->fat);
            }
        }
        if (!f->is_dir)
        {
            f->type = FD_FAT32;
            f->readable = (flags & O_WRONLY) == 0;
            f->writable = want_write;
        }
    }
    // else
    // {
    //     if (!fat32_open(path, &f->fat))
    //     {
    //         file_close(f);
    //         return -1;
    //     }
    //     f->type = FD_FAT32;
    //     f->readable = true;
    // }

    int fd = fd_alloc(f);
    if (fd < 0)
    {
        file_close(f);
        return -1;
    }
    return fd;
}

static i64 sys_close(Trapframe *tf)
{
    int fd = (int)tf->regs[0];
    Proc *p = myproc();
    if (fd < 0 || fd >= NOFILE || !p->ofile[fd])
        return -1;

    file_close(p->ofile[fd]);
    p->ofile[fd] = NULL;
    return 0;
}

static i64 sys_getdents64(Trapframe *tf)
{
    int fd = (int)tf->regs[0];
    u64 buf_uva = tf->regs[1];
    int max = (int)tf->regs[2];
    Proc *p = myproc();

    if (fd < 0 || fd >= NOFILE || !p->ofile[fd] || !p->ofile[fd]->is_dir || max <= 0)
        return -1;
    if (p->ofile[fd]->off > 0)
        return 0;

    if (max > 32)
        max = 32;
    FatDirInfo entries[32];
    const char *dpath = p->ofile[fd]->path[0] ? p->ofile[fd]->path : "/";
    int n = fat32_read_dir_entries(dpath, entries, max);
    if (n < 0)
        return -1;

    if (copyout_bytes(p->pagetable, buf_uva, entries, (usize)n * sizeof(FatDirInfo)) < 0)
        return -1;
    p->ofile[fd]->off = (u32)n;
    return n;
}

static i64 sys_sysinfo(Trapframe *tf)
{
    u64 info_uva = tf->regs[0];
    if (!info_uva)
        return -1;

    u64 active = 0;
    for (int i = 0; i < NPROC; i++)
    {
        acquire(&procs[i].lock);
        if (procs[i].state != UNUSED)
            active++;
        release(&procs[i].lock);
    }

    u64 freq = get_clock_frequency();
    SysInfo info = {
        .freemem = (u64)kfree_pages_count() * PGSIZE,
        .nproc = active,
        .uptime = freq ? (get_timestamp() * 1000ULL) / freq : 0,
    };

    Proc *p = myproc();
    return copyout_bytes(p->pagetable, info_uva, &info, sizeof(info));
}

static i64 sys_fb_info(Trapframe *tf)
{
    u64 info_uva = tf->regs[0];
    const Framebuffer *fb = fb_get_info();
    if (!info_uva || !fb || !fb->addr)
        return -1;

    u32 size = fb->size ? fb->size : (fb->pitch * fb->height);
    struct
    {
        u32 width;
        u32 height;
        u32 pitch;
        u32 depth;
        u32 size;
    } uinfo = {fb->width, fb->height, fb->pitch, fb->depth, size};

    return copyout_bytes(myproc()->pagetable, info_uva, &uinfo, sizeof(uinfo));
}

static i64 sys_mmap(Trapframe *tf)
{
    u64 length = tf->regs[1];
    int fd = (int)tf->regs[4];
    u64 offset = tf->regs[5];
    Proc *p = myproc();

    if (fd < 0 || fd >= NOFILE || !p->ofile[fd] || p->ofile[fd]->type != FD_FB0)
        return -1;

    const Framebuffer *fb = fb_get_info();
    if (!fb || !fb->addr)
        return -1;

    u32 pitch_size = fb->pitch * fb->height;
    u32 total_size = (fb->size > pitch_size) ? fb->size : pitch_size;
    u64 map_len = PGROUNDUP(length > total_size ? length : total_size);
    if (offset >= total_size || offset + map_len > PGROUNDUP(total_size))
        return -1;

    u64 phys_base = V2P((u64)fb->addr);
    u64 pa = PGROUNDDOWN(phys_base + offset);
    u64 va = USER_MMAP_BASE;

    // Cacheable mapping: user writes are fast, then SYS_fb_flush cleans the
    // dirty rectangle before VideoCore scanout.
    if (mappages(p->pagetable, va, map_len, pa, PTE_USER_RW) < 0)
        return -1;

    // A new framebuffer client expects the first half to be visible; the
    // compositor keeps both halves identical when it page-flips.
    fb_reset_offset();

    arch_tlbi_vmalle1is();
    return (i64)va;
}

// SYS_fb_flush(x, y, w, h): clean the framebuffer cache lines for the
// rectangle that was just composed.
static i64 sys_fb_flush(Trapframe *tf)
{
    int x = (int)tf->regs[0];
    int y = (int)tf->regs[1];
    int w = (int)tf->regs[2];
    int h = (int)tf->regs[3];

    if (x < 0)
    {
        w += x;
        x = 0;
    }
    if (y < 0)
    {
        h += y;
        y = 0;
    }
    if (w <= 0 || h <= 0)
        return 0;

    fb_flush_rect((u32)x, (u32)y, (u32)w, (u32)h);
    return 0;
}

// SYS_fb_flip(): switch scanout between the two halves of the double-height
// virtual framebuffer via the VideoCore SET_VIRT_OFFSET mailbox tag.
static i64 sys_fb_flip(Trapframe *tf)
{
    (void)tf;
    return fb_flip() ? 0 : -1;
}

static i64 sys_net_info(Trapframe *tf)
{
    Proc *p = myproc();
    char tmp[1024];
    int cap = (int)tf->regs[1];
    if (cap <= 1)
        return -1;
    if (cap > (int)sizeof(tmp))
        cap = (int)sizeof(tmp);
    int n = net_info(tmp, cap);
    if (n < 0)
        return n;
    if (copyout_bytes(p->pagetable, tf->regs[0], tmp, (usize)n + 1) < 0)
        return -1;
    return n;
}

static i64 sys_net_dhcp(Trapframe *tf)
{
    (void)tf;
    return net_dhcp();
}

static i64 sys_net_config(Trapframe *tf)
{
    return net_config((u32)tf->regs[0], (u32)tf->regs[1],
                      (u32)tf->regs[2], (u32)tf->regs[3]);
}

static i64 sys_net_configured(Trapframe *tf)
{
    (void)tf;
    return net_configured();
}

static i64 sys_net_ping(Trapframe *tf)
{
    Proc *p = myproc();
    char host[128];
    static char tmp[2048];

    if (copyin_str(p->pagetable, host, tf->regs[0], sizeof(host)) < 0)
        return -1;
    int cap = (int)tf->regs[2];
    if (cap <= 1)
        return -1;
    if (cap > (int)sizeof(tmp))
        cap = (int)sizeof(tmp);
    int n = net_ping(host, tmp, cap);
    if (n < 0)
        return n;
    if (copyout_bytes(p->pagetable, tf->regs[1], tmp, (usize)n + 1) < 0)
        return -1;
    return n;
}

static i64 sys_net_http(Trapframe *tf)
{
    Proc *p = myproc();
    char url[256];
    static char http_buf[65536];

    if (copyin_str(p->pagetable, url, tf->regs[0], sizeof(url)) < 0)
        return -1;

    int cap = (int)tf->regs[2];
    if (cap <= 1)
        return -1;
    if (cap > (int)sizeof(http_buf))
        cap = (int)sizeof(http_buf);

    int n = net_http_get(url, http_buf, cap);
    if (n < 0)
        return n;
    if (n + 1 > cap)
        n = cap - 1;
    if (copyout_bytes(p->pagetable, tf->regs[1], http_buf, (usize)n + 1) < 0)
        return -1;
    return n;
}

static i64 sys_getrandom(Trapframe *tf)
{
    Proc *p = myproc();
    u64 buf_uva = tf->regs[0];
    usize len = (usize)tf->regs[1];
    if (len == 0)
        return 0;
    if (len > 4096)
        len = 4096;

    u8 kbuf[256];
    usize off = 0;
    while (off < len)
    {
        usize chunk = len - off;
        if (chunk > sizeof(kbuf))
            chunk = sizeof(kbuf);
        if (rng_bytes(kbuf, chunk) < 0)
            return -1;
        if (copyout_bytes(p->pagetable, buf_uva + off, kbuf, chunk) < 0)
            return -1;
        off += chunk;
    }
    return (i64)len;
}

static i64 sys_get_time(void)
{
    return (i64)walltime_get_utc();
}

static i64 sys_set_time(Trapframe *tf)
{
    u64 unix_sec = tf->regs[0];
    walltime_set_utc(unix_sec);
    return 0;
}

static i64 sys_net_dns(Trapframe *tf)
{
    Proc *p = myproc();
    char host[128];
    if (copyin_str(p->pagetable, host, tf->regs[0], sizeof(host)) < 0)
        return -1;
    u32 ip = 0;
    int rc = net_dns_resolve(host, &ip);
    if (rc != 0)
        return rc;
    if (copyout_bytes(p->pagetable, tf->regs[1], &ip, sizeof(ip)) < 0)
        return -1;
    return 0;
}

static i64 sys_net_sntp(void)
{
    return net_sntp_sync();
}

static i64 sys_sock_open(Trapframe *tf)
{
    return net_sock_open((int)tf->regs[0], myproc()->pid);
}

static i64 sys_sock_connect(Trapframe *tf)
{
    return net_sock_connect((int)tf->regs[0], (u32)tf->regs[1],
                            (u16)tf->regs[2], (u32)tf->regs[3]);
}

static i64 sys_sock_send(Trapframe *tf)
{
    Proc *p = myproc();
    int sock = (int)tf->regs[0];
    u64 buf_uva = tf->regs[1];
    u32 len = (u32)tf->regs[2];
    u32 timeout_ms = (u32)tf->regs[3];
    if (len == 0)
        return 0;
    if (len > 16384)
        len = 16384;
    static u8 tx_tmp[16384];
    if (copyin_bytes(p->pagetable, tx_tmp, buf_uva, len) < 0)
        return -1;
    return net_sock_send(sock, tx_tmp, len, timeout_ms);
}

static i64 sys_sock_recv(Trapframe *tf)
{
    Proc *p = myproc();
    int sock = (int)tf->regs[0];
    u64 buf_uva = tf->regs[1];
    u32 len = (u32)tf->regs[2];
    u32 timeout_ms = (u32)tf->regs[3];
    if (len == 0)
        return 0;
    if (len > 16384)
        len = 16384;
    static u8 rx_tmp[16384];
    int n = net_sock_recv(sock, rx_tmp, len, timeout_ms);
    if (n <= 0)
        return n;
    if (copyout_bytes(p->pagetable, buf_uva, rx_tmp, (usize)n) < 0)
        return -1;
    return n;
}

static i64 sys_sock_close(Trapframe *tf)
{
    return net_sock_close((int)tf->regs[0]);
}

void handle_sync_c(Trapframe *tf)
{
    u64 esr = arch_get_esr();
    u32 ec = (u32)((esr >> 26) & 0x3F);

    // Catch kernel-stack overflow before it silently corrupts the page below
    Proc *cur = myproc();
    if (cur && cur->kstack &&
        ((u64)tf < cur->kstack || (u64)tf >= cur->kstack + PGSIZE))
    {
        kprintf("\n[KERNEL STACK OVERFLOW] pid=%d tf=%p kstack=0x%llx\n",
                cur->pid, tf, cur->kstack);
        PANIC();
    }

    /// EC == 0x24: Data abort from a load or store instruction (from EL0)
    if (ec == 0x24)
    {
        u64 far = arch_get_far();
        bool is_write = ((esr >> 6) & 1) != 0;
        int cow = -99;
        if (is_write && cur && cur->pagetable)
            cow = uvm_cow_fault(cur->pagetable, far);
        if (cow == 0)
        {
            return;
        }
        kprintf("[dbg] cow FAILED pid=%d far=0x%llx wr=%d pt=%p cow=%d\n",
                cur ? cur->pid : -1, far, (int)is_write,
                cur ? (void *)cur->pagetable : 0, cow);
    }

    // EC == 0x15: SVC instruction execution in AArch64 (from EL0)
    if (ec == 0x15)
    {
        // On AArch64, ELR_EL1 already points to the instruction after `svc #0`
        arch_enable_irq();

        u64 num = tf->regs[8];
        i64 ret = -1;

        switch (num)
        {
        case SYS_dup3:
            ret = sys_dup3(tf);
            break;
        case SYS_openat:
            ret = sys_openat(tf);
            break;
        case SYS_close:
            ret = sys_close(tf);
            break;
        case SYS_pipe2:
            ret = sys_pipe2(tf);
            break;
        case SYS_getdents64:
            ret = sys_getdents64(tf);
            break;
        case SYS_read:
            ret = sys_read(tf);
            break;
        case SYS_write:
            ret = sys_write(tf);
            break;
        case SYS_lseek:
            ret = sys_lseek(tf);
            break;
        case SYS_mkdir:
            ret = sys_mkdir(tf);
            break;
        case SYS_unlink:
            ret = sys_unlink(tf);
            break;
        case SYS_procinfo:
            ret = sys_procinfo(tf);
            break;
        case SYS_chdir:
            ret = sys_chdir(tf);
            break;
        case SYS_getcwd:
            ret = sys_getcwd(tf);
            break;
        case SYS_exit:
            kthread_exit((int)tf->regs[0]);
            break;
        case SYS_getpid:
            ret = myproc()->pid;
            break;
        case SYS_brk:
            ret = sys_brk(tf);
            break;
        case SYS_fork:
            ret = kfork();
            break;
        case SYS_execve:
            ret = sys_execve(tf);
            break;
        case SYS_wait4:
            // x0 = status pointer, x1 = options (WNOHANG)
            ret = kwait((int *)tf->regs[0], (int)tf->regs[1]);
            break;
        case SYS_sysinfo:
            ret = sys_sysinfo(tf);
            break;
        case SYS_mmap:
            ret = sys_mmap(tf);
            break;
        case SYS_fb_info:
            ret = sys_fb_info(tf);
            break;
        case SYS_shm_create:
            ret = sys_shm_create(tf->regs[0]);
            break;
        case SYS_shm_map:
            ret = sys_shm_map((int)tf->regs[0]);
            break;
        case SYS_shm_destroy:
            ret = sys_shm_destroy((int)tf->regs[0]);
            break;
        case SYS_fb_flush:
            ret = sys_fb_flush(tf);
            break;
        case SYS_fb_flip:
            ret = sys_fb_flip(tf);
            break;
        case SYS_net_info:
            ret = sys_net_info(tf);
            break;
        case SYS_net_dhcp:
            ret = sys_net_dhcp(tf);
            break;
        case SYS_net_config:
            ret = sys_net_config(tf);
            break;
        case SYS_net_configured:
            ret = sys_net_configured(tf);
            break;
        case SYS_net_ping:
            ret = sys_net_ping(tf);
            break;
        case SYS_net_http:
            ret = sys_net_http(tf);
            break;
        case SYS_getrandom:
            ret = sys_getrandom(tf);
            break;
        case SYS_get_time:
            ret = sys_get_time();
            break;
        case SYS_set_time:
            ret = sys_set_time(tf);
            break;
        case SYS_net_dns:
            ret = sys_net_dns(tf);
            break;
        case SYS_net_sntp:
            ret = sys_net_sntp();
            break;
        case SYS_sock_open:
            ret = sys_sock_open(tf);
            break;
        case SYS_sock_connect:
            ret = sys_sock_connect(tf);
            break;
        case SYS_sock_send:
            ret = sys_sock_send(tf);
            break;
        case SYS_sock_recv:
            ret = sys_sock_recv(tf);
            break;
        case SYS_sock_close:
            ret = sys_sock_close(tf);
            break;
        case SYS_yield:
            yield();
            ret = 0;
            break;
        case SYS_shutdown:
            power_off();
            ret = 0;
            break;
        case SYS_reboot:
            reboot();
            ret = 0;
            break;
        default:
            kprintf("syscall: unknown sysnum %llu (pid %d)\n", num, myproc()->pid);
            break;
        }

        // Preserve x0 if execve succeeded (argc is already in tf->regs[0])
        if (!(num == SYS_execve && ret >= 0))
        {
            tf->regs[0] = (u64)ret;
        }
        return;
    }

    // Any other synchronous fault: print full diagnostic dump
    kprintf("\n[SYNC EXCEPTION] cpu=%d pid=%d\n",
            (int)cpuid(), myproc() ? myproc()->pid : -1);
    kprintf("  ESR_EL1 = 0x%llx (EC=0x%x, ISS=0x%x)\n",
            esr, ec, (u32)(esr & 0x1FFFFFF));
    kprintf("  FAR_EL1 = 0x%llx\n", arch_get_far());
    kprintf("  ELR_EL1 = 0x%llx\n", tf->elr_el1);
    PANIC();
}
