// src/usr/cat.c
#include "os_lib.h"

static void cat_fd(int fd)
{
    char buf[256];
    i64 n;
    while ((n = read(fd, buf, sizeof(buf))) > 0)
    {
        write(1, buf, (usize)n);
    }
}

void _start(int argc, char **argv)
{
    if (argc < 2)
    {
        cat_fd(0); // Read from stdin (supports `ls | cat` and `cat < FILE`)
        exit(0);
    }
    for (int i = 1; i < argc; i++)
    {
        // Let the kernel resolve the path: absolute stays absolute, a
        // relative name is looked up in the shell's current directory.
        int fd = open(argv[i], O_RDONLY);
        if (fd < 0)
        {
            printf("cat: cannot open %s\n", argv[i]);
            exit(1);
        }
        cat_fd(fd);
        close(fd);
    }
    exit(0);
}