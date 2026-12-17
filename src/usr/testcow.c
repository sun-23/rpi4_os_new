#include "os_lib.h"

// test Copy-on-Write
int main(void)
{
    SysInfo s0, s1, s2;
    sysinfo(&s0);
    printf("testcow: initial freemem = %llu KB\n", s0.freemem / 1024);

    // Allocate 2 MB (512 pages) and write a known pattern
    const usize pages = 512;
    const usize bytes = pages * 4096;
    u8 *buf = (u8 *)sbrk((int)bytes);
    if ((i64)buf < 0)
    {
        printf("testcow: sbrk failed\n");
        exit(1);
    }
    for (usize i = 0; i < pages; i++)
        buf[i * 4096] = (u8)(i & 0xFF);

    sysinfo(&s1);
    printf("testcow: after 2MB alloc freemem = %llu KB\n", s1.freemem / 1024);

    int pid = fork();
    if (pid < 0)
    {
        printf("testcow: fork failed\n");
        exit(1);
    }

    if (pid == 0)
    {
        sysinfo(&s2);
        printf("testcow: inside child before write freemem = %llu KB (delta = %lld KB)\n",
               s2.freemem / 1024, (i64)(s1.freemem - s2.freemem) / 1024);

        // Mutate half the pages (256 pages = 1 MB) -> triggers 256 CoW faults
        for (usize i = 0; i < pages / 2; i++)
            buf[i * 4096] = 0xAA;

        SysInfo s3;
        sysinfo(&s3);
        printf("testcow: child after writing 256 pages freemem = %llu KB (copied ~%lld KB)\n",
               s3.freemem / 1024, (i64)(s2.freemem - s3.freemem) / 1024);
        exit(0);
    }

    wait(0);

    // Verify parent pages were untouched by child's writes
    for (usize i = 0; i < pages; i++)
    {
        if (buf[i * 4096] != (u8)(i & 0xFF))
        {
            printf("testcow: FAIL corruption at page %llu (got 0x%x)\n", i, buf[i * 4096]);
            exit(1);
        }
    }

    SysInfo s4;
    sysinfo(&s4);
    printf("testcow: PASS! parent memory intact, freemem restored = %llu KB\n", s4.freemem / 1024);
    exit(0);
}