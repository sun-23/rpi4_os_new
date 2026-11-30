#include "aarch64.h"
#include "elf.h"
#include "fat32.h"
#include "kalloc.h"
#include "printf.h"
#include "proc.h"
#include "trap.h"
#include "vm.h"

#define USER_STACK_TOP 0x80000000ULL
// 128 KB user stack: Doom's BSP/rendering recursion and startup paths need
// substantially more than the original 16 KB.
#define USER_STACK_SIZE (32 * PGSIZE)

int kexec(const char *path, const char *const argv[])
{
    FatFile file;
    if (!fat32_open(path, &file))
    {
        kprintf("exec: file not found: %s\n", path);
        return -1;
    }

    Elf64Ehdr eh;
    if (fat32_read(&file, &eh, 0, sizeof(eh)) != sizeof(eh))
        return -1;
    if (eh.magic != ELF_MAGIC || eh.machine != 0xB7)
    {
        kprintf("exec: invalid AArch64 ELF header\n");
        return -1;
    }

    pagetable_t new_pt = uvm_create();
    if (!new_pt)
    {
        kprintf("[dbg] kexec %s: uvm_create failed free=%llu\n", path, (u64)kfree_pages_count());
        return -1;
    }
    kprintf("[dbg] kexec %s: free before load=%llu\n", path, (u64)kfree_pages_count());

    u64 max_va = 0;
    for (u16 i = 0; i < eh.phnum; i++)
    {
        Elf64Phdr ph;
        u32 off = (u32)(eh.phoff + (u64)i * sizeof(Elf64Phdr));
        if (fat32_read(&file, &ph, off, sizeof(ph)) != sizeof(ph))
            goto bad;
        if (ph.type != PT_LOAD)
            continue;
        if (ph.memsz < ph.filesz || ph.vaddr + ph.memsz >= USER_STACK_TOP - USER_STACK_SIZE)
            goto bad;

        u64 va_start = PGROUNDDOWN(ph.vaddr);
        u64 va_end = PGROUNDUP(ph.vaddr + ph.memsz);

        for (u64 va = va_start; va < va_end; va += PGSIZE)
        {
            void *kva = kalloc();
            if (!kva)
                goto bad;
            if (mappages(new_pt, va, PGSIZE, V2P((u64)kva), PTE_USER_RWX) < 0)
            {
                kfree(kva);
                goto bad;
            }
        }

        // Copy segment bytes from FAT32 into allocated user pages
        u64 copied = 0;
        while (copied < ph.filesz)
        {
            u64 cur_va = ph.vaddr + copied;
            u64 pa = walkaddr(new_pt, cur_va);
            if (!pa)
                goto bad;
            void *dst = (void *)P2V(pa);
            u64 page_rem = PGSIZE - (cur_va & 0xFFFULL);
            u64 chunk = MIN(ph.filesz - copied, page_rem);

            if (fat32_read(&file, dst, (u32)(ph.offset + copied), (u32)chunk) != (isize)chunk)
                goto bad;

            // Synchronize D-cache and I-cache so Cortex-A72 executes new code cleanly
            arch_sync_icache(dst, chunk);
            copied += chunk;
        }

        if (va_end > max_va)
            max_va = va_end;
    }

    // Map USER_STACK_SIZE (128 KB) user stack below USER_STACK_TOP
    u64 stack_base = USER_STACK_TOP - USER_STACK_SIZE;
    for (u64 va = stack_base; va < USER_STACK_TOP; va += PGSIZE)
    {
        void *kva = kalloc();
        if (!kva)
            goto bad;
        if (mappages(new_pt, va, PGSIZE, V2P((u64)kva), PTE_USER_RW) < 0)
        {
            kfree(kva);
            goto bad;
        }
    }

    // Push argv strings onto top of user stack
    u64 sp = USER_STACK_TOP;
    u64 ustack[16];
    int argc = 0;
    if (argv)
    {
        for (; argv[argc] && argc < 15; argc++)
        {
            usize len = 0;
            while (argv[argc][len])
                len++;
            len += 1;
            sp = (sp - len) & ~0x7ULL;
            for (usize k = 0; k < len; k++)
            {
                u64 pa = walkaddr(new_pt, sp + k);
                if (!pa)
                    goto bad;
                *(u8 *)P2V(pa) = (u8)argv[argc][k];
            }
            ustack[argc] = sp;
        }
    }
    ustack[argc] = 0;

    // Push argv pointer array (16-byte aligned for AArch64 ABI)
    u64 argv_bytes = (u64)(argc + 1) * 8;
    sp = (sp - argv_bytes) & ~0xFULL;
    for (int i = 0; i <= argc; i++)
    {
        u64 pa = walkaddr(new_pt, sp + (u64)i * 8);
        if (!pa)
            goto bad;
        *(u64 *)P2V(pa) = ustack[i];
    }

    // Commit new address space to current process
    Proc *p = myproc();
    pagetable_t old_pt = p->pagetable;
    u64 old_sz = p->sz;

    p->pagetable = new_pt;
    p->sz = max_va;
    p->tf->regs[0] = (u64)argc;
    p->tf->regs[1] = sp;
    p->tf->sp_el0 = sp;
    p->tf->elr_el1 = eh.entry;
    p->tf->spsr_el1 = 0x0; // EL0t, DAIF unmasked

    arch_set_ttbr0(V2P((u64)new_pt));
    if (old_pt)
        uvm_free(old_pt, old_sz);
    kprintf("[dbg] kexec %s: free after old_pt free=%llu\n", path, (u64)kfree_pages_count());

    return argc;

bad:
    uvm_free(new_pt, max_va);
    return -1;
}