// src/usr/cat.c
#include "ulib.h"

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
        char path[32];
        if (argv[i][0] == '/')
        {
            strcpy(path, argv[i]);
        }
        else
        {
            path[0] = '/';
            int k = 0;
            for (; argv[i][k] && k < 28; k++)
            {
                char c = argv[i][k];
                path[k + 1] = (c >= 'a' && c <= 'z') ? (char)(c - 32) : c;
            }
            path[k + 1] = '\0';
        }
        int fd = open(path, O_RDONLY);
        if (fd < 0)
        {
            printf("cat: cannot open %s\n", path);
            exit(1);
        }
        cat_fd(fd);
        close(fd);
    }
    exit(0);
}