#pragma once
#include <sys/types.h>

usize strlen(const char *s);
int strcmp(const char *s1, const char *s2);
char *strcpy(char *dst, const char *src);

void *memcpy(void *dst, const void *src, usize n);
void *memmove(void *dst, const void *src, usize n);
void *memset(void *dst, int c, usize n);
int memcmp(const void *a, const void *b, usize n);
void *memchr(const void *s, int c, usize n);

char *strncpy(char *dst, const char *src, usize n);
char *strcat(char *dst, const char *src);
char *strncat(char *dst, const char *src, usize n);
char *strchr(const char *s, int c);
char *strrchr(const char *s, int c);
char *strstr(const char *haystack, const char *needle);
char *strdup(const char *s);
int strncmp(const char *a, const char *b, usize n);
int strcasecmp(const char *a, const char *b);
int strncasecmp(const char *a, const char *b, usize n);
