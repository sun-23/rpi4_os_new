#include "os_lib.h"
#include "mbedtls/platform_time.h"
#include <stddef.h>

int mbedtls_hardware_poll(void *data, unsigned char *output, size_t len, size_t *olen)
{
    (void)data;
    if (olen)
        *olen = 0;
    if (!output || len == 0)
        return 0;

    size_t off = 0;
    while (off < len)
    {
        size_t chunk = len - off;
        if (chunk > 4096)
            chunk = 4096;
        int r = os_getrandom(output + off, chunk);
        if (r <= 0)
            return -1;
        off += (size_t)r;
    }
    if (olen)
        *olen = off;
    return 0;
}

mbedtls_ms_time_t mbedtls_ms_time(void)
{
    SysInfo si;
    if (sysinfo(&si) < 0)
        return 0;
    return (mbedtls_ms_time_t)si.uptime;
}

void mbedtls_platform_zeroize(void *buf, size_t len)
{
    volatile unsigned char *p = (volatile unsigned char *)buf;
    while (len--)
        *p++ = 0;
}
