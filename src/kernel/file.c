#include "aarch64.h"
#include "file.h"
#include "kalloc.h"
#include "proc.h"
#include "uart.h"
#include "vm.h"
#include "xhci.h"
#include "usbhid.h"
#include "fat32.h"
#include "printf.h"
#include "string.h"
#include "audio.h"

extern void pipe_close(Pipe *pi, bool writable);
extern isize pipe_read(Pipe *pi, u64 uva, u64 len, bool nonblock);
extern isize pipe_write(Pipe *pi, u64 uva, u64 len);

static struct
{
    Spinlock lock;
    File file[NFILE];
} ftable;

void file_init(void)
{
    initlock(&ftable.lock, "ftable");
    for (int i = 0; i < NFILE; i++)
    {
        ftable.file[i].type = FD_NONE;
        ftable.file[i].ref = 0;
    }
}

File *file_alloc(void)
{
    acquire(&ftable.lock);
    for (int i = 0; i < NFILE; i++)
    {
        if (ftable.file[i].ref == 0)
        {
            ftable.file[i].ref = 1;
            ftable.file[i].type = FD_NONE;
            ftable.file[i].readable = false;
            ftable.file[i].writable = false;
            ftable.file[i].pipe = NULL;
            ftable.file[i].off = 0;
            ftable.file[i].is_dir = false;
            ftable.file[i].path[0] = '\0';
            ftable.file[i].nonblock = false;
            release(&ftable.lock);
            return &ftable.file[i];
        }
    }
    release(&ftable.lock);
    return NULL;
}

File *file_dup(File *f)
{
    acquire(&ftable.lock);
    if (f->ref < 1)
        PANIC();
    f->ref++;
    release(&ftable.lock);
    return f;
}

void file_close(File *f)
{
    acquire(&ftable.lock);
    if (f->ref < 1)
        PANIC();
    if (--f->ref > 0)
    {
        release(&ftable.lock);
        return;
    }
    File copy = *f;
    f->ref = 0;
    f->type = FD_NONE;
    release(&ftable.lock);

    if (copy.type == FD_PIPE)
    {
        pipe_close(copy.pipe, copy.writable);
    }
    else if (copy.type == FD_FAT32 && copy.writable)
    {
        fat32_close(&copy.fat);
    }
}

int fd_alloc(File *f)
{
    Proc *p = myproc();
    for (int fd = 0; fd < NOFILE; fd++)
    {
        if (p->ofile[fd] == NULL)
        {
            p->ofile[fd] = f;
            return fd;
        }
    }
    return -1;
}

void console_init_stdio(void)
{
    Proc *p = myproc();
    for (int fd = 0; fd < 3; fd++)
    {
        if (!p->ofile[fd])
        {
            File *f = file_alloc();
            f->type = FD_CONSOLE;
            f->readable = (fd == 0);
            f->writable = (fd != 0);
            p->ofile[fd] = f;
        }
    }
}

isize file_read(File *f, u64 uva, u64 len)
{
    if (!f->readable)
        return -1;

    Proc *p = myproc();
    if (f->type == FD_CONSOLE)
    {
        if (len == 0)
            return 0;
        u64 pa = walkaddr_write(p->pagetable, uva);
        if (!pa)
            return -1;

        // /* Unified Console Input (src/kernel/file.c in file_read for FD_CONSOLE):
        // Poll xhci_poll(), console_try_getc() (USB keyboard), and UART0_FR (0xFE201018) 
        // together so typing on either serial UART0 or a USB keyboard feeds sh.elf:*/
        // while (1)
        // {
        //     xhci_poll();
        //     int usb_ch = console_try_getc();
        //     if (usb_ch >= 0)
        //     {
        //         *(u8 *)P2V(pa) = (u8)usb_ch;
        //         return 1;
        //     }
        //     if (!(device_get_u32(P2V(0xFE201018ULL)) & (1U << 4)))
        //     {
        //         *(u8 *)P2V(pa) = (u8)(device_get_u32(P2V(0xFE201000ULL)) & 0xFFU);
        //         return 1;
        //     }
        //     if (f->nonblock)
        //         return 0; // Return immediately when O_NONBLOCK is set!
        //     yield();
        // }

        int ch = console_getc_blocking(f->nonblock);
        if (ch < 0)
            return 0;

        *(u8 *)P2V(pa) = (u8)ch;
        return 1;
    }

    if (f->type == FD_MOUSE0)
    {
        // xhci_poll(); 
        /*You can also remove the redundant xhci_poll(); 
        line at the top of if (f->type == FD_MOUSE0) in file.c 
        so VFS reads never touch xHCI MMIO registers directly*/

        MouseEvent ev;
        if (!mouse_read_event(&ev, f->nonblock))
            return 0;
        if (len < sizeof(ev))
            return -1;

        Proc *p = myproc();
        const u8 *src = (const u8 *)&ev;
        for (usize i = 0; i < sizeof(ev); i++)
        {
            u64 pa = walkaddr_write(p->pagetable, uva + i);
            if (!pa)
                return -1;
            *(u8 *)P2V(pa) = src[i];
        }
        return (isize)sizeof(ev);
    }

    if (f->type == FD_KBD0)
    {
        KeyEvent ev;
        if (!key_read_event(&ev, f->nonblock))
            return 0;
        if (len < sizeof(ev))
            return -1;

        Proc *p = myproc();
        const u8 *src = (const u8 *)&ev;
        for (usize i = 0; i < sizeof(ev); i++)
        {
            u64 pa = walkaddr_write(p->pagetable, uva + i);
            if (!pa)
                return -1;
            *(u8 *)P2V(pa) = src[i];
        }
        return (isize)sizeof(ev);
    }

    if (f->type == FD_PIPE)
    {
        return pipe_read(f->pipe, uva, len, f->nonblock);
    }

    if (f->type == FD_FAT32)
    {
        if (f->is_dir)
            return -1;
        char *kbuf = (char *)kalloc();
        if (!kbuf)
            return -1;

        u64 done = 0;
        while (done < len)
        {
            u32 chunk = (u32)MIN(len - done, (u64)PGSIZE);
            isize r = fat32_read(&f->fat, kbuf, f->off, chunk);
            if (r <= 0)
                break;
            u64 copied = 0;
            while (copied < (u64)r)
            {
                // Resolve one user page per iteration and memcpy the whole
                // run. The old byte loop did a full page-table walk per byte,
                // which dominates WAD/ELF loading on real hardware.
                u64 va = uva + done + copied;
                u64 page_left = PGSIZE - (va & (PGSIZE - 1));
                u64 n = MIN(page_left, (u64)r - copied);
                u64 pa = walkaddr_write(p->pagetable, va);
                if (!pa)
                {
                    kfree(kbuf);
                    return -1;
                }
                memcpy((void *)P2V(pa), kbuf + copied, (usize)n);
                copied += n;
            }
            f->off += (u32)r;
            done += (u64)r;
            if ((u32)r < chunk)
                break;
        }
        kfree(kbuf);
        return (isize)done;
    }

    return -1;
}

isize file_write(File *f, u64 uva, u64 len)
{
    if (!f->writable)
        return -1;

    Proc *p = myproc();
    if (f->type == FD_CONSOLE)
    {
        for (u64 i = 0; i < len; i++)
        {
            u64 pa = walkaddr(p->pagetable, uva + i);
            if (!pa)
                return -1;
            uart_putc(*(char *)P2V(pa));
        }
        return (isize)len;
    }

    if (f->type == FD_PIPE)
    {
        return pipe_write(f->pipe, uva, len);
    }

    if (f->type == FD_AUDIO)
    {
        if (!f->writable || !audio_ready())
            return -1;

        Proc *p = myproc();
        char *kbuf = (char *)kalloc();
        if (!kbuf)
            return -1;

        usize total = 0;
        while (total < len)
        {
            usize chunk = len - total;
            if (chunk > PGSIZE)
                chunk = PGSIZE;

            usize copied = 0;
            while (copied < chunk)
            {
                u64 va = uva + total + copied;
                u64 pa = walkaddr(p->pagetable, va);
                if (!pa)
                {
                    kfree(kbuf);
                    return total > 0 ? (isize)total : -1;
                }

                usize n = chunk - copied;
                usize page_left = PGSIZE - (va & (PGSIZE - 1));
                if (n > page_left)
                    n = page_left;

                memcpy(kbuf + copied, (void *)P2V(pa), n);
                copied += n;
            }

            isize n = audio_write_bytes(kbuf, chunk);
            if (n < 0)
            {
                kfree(kbuf);
                return total > 0 ? (isize)total : -1;
            }
            if (n == 0)
                break; // ring full: short write, not a fatal error

            total += (usize)n;
            if ((usize)n < chunk)
                break;
        }

        kfree(kbuf);
        return (isize)total;
    }

    if (f->type == FD_FAT32)
    {
        if (!f->writable)
            return -1;

        Proc *p = myproc();
        // Copy one page per call so fat32_write() sees whole 4 KB clusters
        // and uses its multi-block fast path instead of a read-modify-write
        // for every sector.
        char *kbuf = (char *)kalloc();
        if (!kbuf)
            return -1;
        usize total = 0;

        while (total < len)
        {
            usize chunk = len - total;
            if (chunk > PGSIZE)
                chunk = PGSIZE;

            // Resolve one translation per page and memcpy the rest.
            usize copied = 0;
            while (copied < chunk)
            {
                u64 va = uva + total + copied;
                u64 pa = walkaddr(p->pagetable, va);
                if (!pa)
                {
                    kfree(kbuf);
                    return total > 0 ? (isize)total : -1;
                }

                usize n = chunk - copied;
                usize page_left = PGSIZE - (va & (PGSIZE - 1));
                if (n > page_left)
                    n = page_left;

                memcpy(kbuf + copied, (void *)P2V(pa), n);
                copied += n;
            }

            isize n = fat32_write(&f->fat, kbuf, f->off, (u32)chunk);
            if (n <= 0)
            {
                kfree(kbuf);
                return total > 0 ? (isize)total : -1;
            }

            f->off += (u32)n;
            total += (usize)n;
            if ((usize)n < chunk)
                break;
        }

        kfree(kbuf);
        return (isize)total;
    }

    return -1;
}
isize file_lseek(File *f, i64 offset, int whence)
{
    if (!f)
        return -1;

    // Only regular FAT32 files have a seekable byte offset. Pipes, the
    // console, framebuffer and raw input devices are streams.
    if (f->type != FD_FAT32 || f->is_dir)
        return -1;

    i64 base;
    switch (whence)
    {
    case SEEK_SET:
        base = 0;
        break;
    case SEEK_CUR:
        base = (i64)f->off;
        break;
    case SEEK_END:
        base = (i64)f->fat.size;
        break;
    default:
        return -1;
    }

    i64 next = base + offset;
    if (next < 0 || next > 0xFFFFFFFFLL)
        return -1;

    f->off = (u32)next;
    return (isize)next;
}
