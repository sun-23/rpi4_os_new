#pragma once

#include <stdbool.h>
#include <stddef.h>

#ifndef NULL
#define NULL ((void *)0)
#endif

typedef unsigned char u8;
typedef unsigned short u16;
typedef unsigned int u32;
typedef unsigned long long u64;
typedef signed short i16;
typedef long long i64;
typedef i64 isize;

// LP64: size_t is unsigned long, so usize is the same type.
typedef unsigned long usize;

typedef long ssize_t;
typedef long off_t;
typedef long intptr_t;
typedef unsigned int mode_t;
typedef int pid_t;
