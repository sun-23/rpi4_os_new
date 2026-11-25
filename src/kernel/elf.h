#pragma once

#include "define.h"
#include "vm.h"

#define ELF_MAGIC 0x464C457FU // "\x7FELF"
#define PT_LOAD 1

typedef struct __attribute__((packed))
{
    u32 magic;
    u8 ident[12];
    u16 type;
    u16 machine; // 0xB7 = EM_AARCH64
    u32 version;
    u64 entry;
    u64 phoff;
    u64 shoff;
    u32 flags;
    u16 ehsize;
    u16 phentsize;
    u16 phnum;
    u16 shentsize;
    u16 shnum;
    u16 shstrndx;
} Elf64Ehdr;

typedef struct __attribute__((packed))
{
    u32 type;
    u32 flags;
    u64 offset;
    u64 vaddr;
    u64 paddr;
    u64 filesz;
    u64 memsz;
    u64 align;
} Elf64Phdr;

int kexec(const char *path, const char *const argv[]);