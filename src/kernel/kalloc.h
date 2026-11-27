#pragma once

#include "define.h"

#define PGSIZE 4096ULL
#define PGSHIFT 12
#define PGROUNDUP(sz) (((sz) + PGSIZE - 1) & ~(PGSIZE - 1))
#define PGROUNDDOWN(a) ((a) & ~(PGSIZE - 1))

// Safe upper physical RAM bound below default VideoCore GPU split (944 MB)
#define PHYSTOP 0x3B000000ULL

void kinit(void);
void *kalloc(void);
void kfree(void *pa);
usize kfree_pages_count(void);

void *kalloc_contiguous(usize npages);
void *kalloc_dma(usize npages);

void kref_inc(u64 pa);
u16 kref_get(u64 pa);