#pragma once
#include "ulib.h"

int atoi(const char *s);
double atof(const char *s);
int abs(int v);
long labs(long v);
char *getenv(const char *name);
int system(const char *command);
void qsort(void *base, usize nmemb, usize size,
           int (*compar)(const void *, const void *));
