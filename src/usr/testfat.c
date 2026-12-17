#include "os_lib.h"

int main(void)
{
    const char *fname = "LAB7.TXT";
    int fd = open(fname, O_WRONLY | O_CREAT | O_TRUNC);
    if (fd < 0)
    {
        printf("testfat: failed to create %s\n", fname);
        exit(1);
    }

    // Write 12 KB across multiple clusters
    char chunk[512];
    for (int b = 0; b < 24; b++)
    {
        for (int i = 0; i < 512; i++)
            chunk[i] = (char)('A' + ((b + i) % 26));
        if (write(fd, chunk, 512) != 512)
        {
            printf("testfat: write failed at block %d\n", b);
            close(fd);
            exit(1);
        }
    }
    close(fd);

    int rfd = open(fname, O_RDONLY);
    if (rfd < 0)
    {
        printf("testfat: reopen failed\n");
        exit(1);
    }

    char verify[512];
    for (int b = 0; b < 24; b++)
    {
        if (read(rfd, verify, 512) != 512)
        {
            printf("testfat: short read at block %d\n", b);
            close(rfd);
            exit(1);
        }
        for (int i = 0; i < 512; i++)
        {
            char expected = (char)('A' + ((b + i) % 26));
            if (verify[i] != expected)
            {
                printf("testfat: mismatch at block %d off %d\n", b, i);
                close(rfd);
                exit(1);
            }
        }
    }
    close(rfd);
    printf("testfat: PASS! wrote and verified 12288 bytes to %s\n", fname);
    exit(0);
}