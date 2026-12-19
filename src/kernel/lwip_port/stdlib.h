#pragma once

#include <stddef.h>

static inline int atoi(const char *s)
{
    int sign = 1;
    int v = 0;
    while (*s == ' ' || *s == '\t' || *s == '\n')
        s++;
    if (*s == '-')
    {
        sign = -1;
        s++;
    }
    while (*s >= '0' && *s <= '9')
    {
        v = v * 10 + (*s - '0');
        s++;
    }
    return v * sign;
}

static inline long strtol(const char *s, char **end, int base)
{
    long sign = 1;
    long v = 0;
    while (*s == ' ' || *s == '\t' || *s == '\n')
        s++;
    if (*s == '-')
    {
        sign = -1;
        s++;
    }
    else if (*s == '+')
    {
        s++;
    }
    if (base == 0)
    {
        if (s[0] == '0' && (s[1] == 'x' || s[1] == 'X'))
        {
            base = 16;
            s += 2;
        }
        else if (s[0] == '0')
        {
            base = 8;
            s++;
        }
        else
        {
            base = 10;
        }
    }
    else if (base == 16 && s[0] == '0' && (s[1] == 'x' || s[1] == 'X'))
    {
        s += 2;
    }
    while (*s)
    {
        int d;
        if (*s >= '0' && *s <= '9')
            d = *s - '0';
        else if (*s >= 'a' && *s <= 'f')
            d = *s - 'a' + 10;
        else if (*s >= 'A' && *s <= 'F')
            d = *s - 'A' + 10;
        else
            break;
        if (d >= base)
            break;
        v = v * base + d;
        s++;
    }
    if (end)
        *end = (char *)s;
    return v * sign;
}
