#include "os_lib.h"
#include "stdio.h"
#include "stdlib.h"
#include "string.h"
#include "ctype.h"
#include "errno.h"
#include "unistd.h"
#include "sys/stat.h"

static int cmp_int(const void *a, const void *b)
{
    int x = *(const int *)a;
    int y = *(const int *)b;
    return x - y;
}

void _start(void)
{
    FILE *out = fopen("/dev/console", "w");
    if (!out)
    {
        exit(1);
    }

    fprintf(out, "testlibc: start\n");

    FILE *f = fopen("LS.ELF", "rb");
    if (!f)
    {
        fprintf(out, "testlibc: fopen failed errno=%d\n", errno);
        exit(1);
    }

    fseek(f, 0, SEEK_END);
    long size = ftell(f);
    fseek(f, 0, SEEK_SET);

    u8 hdr[4] = {0, 0, 0, 0};
    usize n = fread(hdr, 1, 4, f);
    fclose(f);

    fprintf(out, "testlibc: size=%ld n=%lu hdr=%02x%02x%02x%02x\n",
            size, (unsigned long)n, hdr[0], hdr[1], hdr[2], hdr[3]);
    if (size < 1000 || n != 4 || hdr[0] != 0x7f || hdr[1] != 'E' ||
        hdr[2] != 'L' || hdr[3] != 'F')
    {
        fprintf(out, "testlibc: FILE FAIL\n");
    }
    else
    {
        fprintf(out, "testlibc: FILE OK\n");
    }

    FILE *tf = fopen("LIBC.TMP", "w");
    if (tf)
    {
        fputs("name value\n", tf);
        fclose(tf);

        tf = fopen("LIBC.TMP", "r");
        if (tf)
        {
            char n2[80] = {0};
            char v2[100] = {0};
            int fa = fscanf(tf, "%79s %99[^\n]\n", n2, v2);
            fclose(tf);
            fprintf(out, "testlibc: fscanf a=%d name=%s value=%s\n", fa, n2, v2);
        }
    }

    char buf[128];
    int v = 0;
    int a = sscanf(" 0x2a", "%x", &v);
    fprintf(out, "testlibc: sscanf hex a=%d v=%d\n", a, v);

    int d = 0;
    a = sscanf("1234", "%d", &d);
    fprintf(out, "testlibc: sscanf dec a=%d v=%d\n", a, d);

    char name[80] = {0};
    char value[100] = {0};
    a = sscanf("mouse_acceleration 2\n", "%79s %99[^\n]", name, value);
    fprintf(out, "testlibc: sscanf cfg a=%d name=%s value=%s\n", a, name, value);

    snprintf(buf, sizeof(buf), "%s=%d/%02x/%-5s", "x", 42, 0x2a, "ab");
    fprintf(out, "testlibc: snprintf=[%s]\n", buf);

    char *dup = strdup("Hello");
    int ci = strcasecmp(dup, "hello");
    fprintf(out, "testlibc: strdup=%s strcasecmp=%d\n", dup, ci);
    free(dup);

    char m[8];
    memset(m, 'A', sizeof(m) - 1);
    m[sizeof(m) - 1] = 0;
    fprintf(out, "testlibc: memset=%s toupper=%c\n", m, toupper('q'));

    int nums[5] = {5, 3, 1, 4, 2};
    qsort(nums, 5, sizeof(int), cmp_int);
    fprintf(out, "testlibc: qsort=%d,%d,%d,%d,%d atoi=%d\n",
            nums[0], nums[1], nums[2], nums[3], nums[4], atoi("-123"));

    fprintf(out, "testlibc: getenv=%p isatty=%d errno=%d\n",
            (void *)getenv("HOME"), isatty(1), ENOENT);

    fprintf(out, "testlibc: done\n");
    exit(0);
}
