#pragma once
#include <sys/types.h>

void exit(int status) __attribute__((noreturn));
void *malloc(usize size);
void *calloc(usize nmemb, usize size);
void *realloc(void *ptr, usize size);
void free(void *ptr);

int atoi(const char *s);
double atof(const char *s);
int abs(int v);
long labs(long v);
char *getenv(const char *name);
int system(const char *command);
void qsort(void *base, usize nmemb, usize size,
           int (*compar)(const void *, const void *));
