// src/usr/ls.c
#include "os_lib.h"

void _start(void)
{
    int fd = open(".", O_RDONLY);
    if (fd < 0)
    {
        printf("ls: cannot open .\n");
        exit(1);
    }
    DirEntry ents[32];
    int n = getdents(fd, ents, 32);
    for (int i = 0; i < n; i++)
    {
        printf("%-14s  %u bytes\n", ents[i].name, ents[i].size);
    }
    close(fd);
    exit(0);
}