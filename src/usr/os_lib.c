#include "os_lib.h"

#include "os_syscalls.h"

int fb_info(FbInfo *info)
{
    return (int)os_syscall3(SYS_fb_info, (u64)info, 0, 0);
}

int fb_flush(int x, int y, int w, int h)
{
    return (int)os_syscall6(SYS_fb_flush, (u64)x, (u64)y, (u64)w, (u64)h, 0, 0);
}

int fb_flip(void)
{
    return (int)os_syscall1(SYS_fb_flip, 0);
}

void system_shutdown(void)
{
    os_syscall1(SYS_shutdown, 0);
    for (;;)
        os_syscall3(SYS_yield, 0, 0, 0);
}

void system_reboot(void)
{
    os_syscall1(SYS_reboot, 0);
    for (;;)
        os_syscall3(SYS_yield, 0, 0, 0);
}

int net_info(char *out, int cap)
{
    return (int)os_syscall3(SYS_net_info, (u64)out, (u64)cap, 0);
}

int net_dhcp(void)
{
    return (int)os_syscall1(SYS_net_dhcp, 0);
}

int net_config(u32 ip, u32 mask, u32 gw, u32 dns)
{
    return (int)os_syscall6(SYS_net_config, ip, mask, gw, dns, 0, 0);
}

int net_configured(void)
{
    return (int)os_syscall1(SYS_net_configured, 0);
}

static int cfg_ip_aton(const char *s, u32 *out)
{
    u32 v = 0;
    for (int part = 0; part < 4; part++)
    {
        u32 n = 0, digits = 0;
        while (*s >= '0' && *s <= '9')
        {
            n = n * 10 + (u32)(*s - '0');
            s++;
            digits++;
        }
        if (!digits || n > 255)
            return -1;
        v = (v << 8) | n;
        if (part != 3)
        {
            if (*s != '.')
                return -1;
            s++;
        }
    }
    if (*s)
        return -1;
    *out = v;
    return 0;
}

static u32 cfg_prefix_mask(int p)
{
    if (p <= 0)
        return 0;
    if (p >= 32)
        return 0xFFFFFFFFU;
    return 0xFFFFFFFFU << (32 - p);
}

static const char *cfg_skip_space(const char *p)
{
    while (*p == ' ' || *p == '\t' || *p == '\r' || *p == '\n')
        p++;
    return p;
}

static const char *cfg_token(const char **pp, char *out, int cap)
{
    const char *p = cfg_skip_space(*pp);
    int n = 0;
    while (*p && *p != ' ' && *p != '\t' && *p != '\r' && *p != '\n')
    {
        if (n < cap - 1)
            out[n++] = *p;
        p++;
    }
    out[n] = 0;
    *pp = p;
    return out;
}

// Load /NET.CFG (ip/prefix gateway dns) when no address is configured yet.
int net_autoload(void)
{
    static bool done;
    if (done)
        return 0;
    if (net_configured() > 0)
    {
        done = true;
        return 0;
    }

    int fd = open("/NET.CFG", O_RDONLY);
    if (fd < 0)
        fd = open("/net.cfg", O_RDONLY);
    if (fd < 0)
        return -1;

    char buf[128];
    i64 n = read(fd, buf, sizeof(buf) - 1);
    close(fd);
    if (n <= 0)
        return -1;
    buf[n] = 0;

    const char *p = buf;
    char spec[64];
    cfg_token(&p, spec, sizeof(spec));

    int prefix = 24;
    for (int i = 0; spec[i]; i++)
    {
        if (spec[i] == '/')
        {
            prefix = 0;
            for (int j = i + 1; spec[j] >= '0' && spec[j] <= '9'; j++)
                prefix = prefix * 10 + (spec[j] - '0');
            spec[i] = 0;
            break;
        }
    }

    u32 ip, gw = 0, dns = 0x08080808U;
    if (cfg_ip_aton(spec, &ip) != 0)
        return -1;

    char tok[32];
    cfg_token(&p, tok, sizeof(tok));
    if (tok[0])
        cfg_ip_aton(tok, &gw);
    cfg_token(&p, tok, sizeof(tok));
    if (tok[0])
        cfg_ip_aton(tok, &dns);

    int r = net_config(ip, cfg_prefix_mask(prefix), gw, dns);
    if (r == 0)
        done = true;
    return r;
}

int net_ping(const char *host, char *out, int cap)
{
    return (int)os_syscall3(SYS_net_ping, (u64)host, (u64)out, (u64)cap);
}

int net_http_get(const char *url, char *out, int cap)
{
    return (int)os_syscall3(SYS_net_http, (u64)url, (u64)out, (u64)cap);
}

int net_dns(const char *host, u32 *ip_out)
{
    return (int)os_syscall3(SYS_net_dns, (u64)host, (u64)ip_out, 0);
}

int net_sntp(void)
{
    return (int)os_syscall1(SYS_net_sntp, 0);
}

int sock_open(int type)
{
    return (int)os_syscall1(SYS_sock_open, (u64)type);
}

int sock_connect(int sock, u32 ip, u16 port, u32 timeout_ms)
{
    return (int)os_syscall6(SYS_sock_connect, (u64)sock, (u64)ip, (u64)port,
                            (u64)timeout_ms, 0, 0);
}

int sock_send(int sock, const void *buf, u32 len, u32 timeout_ms)
{
    return (int)os_syscall6(SYS_sock_send, (u64)sock, (u64)buf, (u64)len,
                            (u64)timeout_ms, 0, 0);
}

int sock_recv(int sock, void *buf, u32 len, u32 timeout_ms)
{
    return (int)os_syscall6(SYS_sock_recv, (u64)sock, (u64)buf, (u64)len,
                            (u64)timeout_ms, 0, 0);
}

int sock_close(int sock)
{
    return (int)os_syscall1(SYS_sock_close, (u64)sock);
}

int os_getrandom(void *buf, usize len)
{
    return (int)os_syscall3(SYS_getrandom, (u64)buf, (u64)len, 0);
}

u64 os_get_time(void)
{
    return (u64)os_syscall1(SYS_get_time, 0);
}

int os_set_time(u64 unix_sec)
{
    return (int)os_syscall1(SYS_set_time, unix_sec);
}

int exec(const char *path, const char *const argv[])
{
    return (int)os_syscall3(SYS_execve, (u64)path, (u64)argv, 0);
}

int wait_nohang(int *status)
{
    return (int)os_syscall3(SYS_wait4, (u64)status, WNOHANG, 0);
}

int procinfo(ProcStat *out, int max)
{
    return (int)os_syscall3(SYS_procinfo, (u64)out, (u64)max, 0);
}

int getdents(int fd, DirEntry *buf, int max)
{
    return (int)os_syscall3(SYS_getdents64, (u64)fd, (u64)buf, (u64)max);
}

int sysinfo(SysInfo *info)
{
    return (int)os_syscall3(SYS_sysinfo, (u64)info, 0, 0);
}

int shm_create(u64 size)
{
    return (int)os_syscall1(SYS_shm_create, size);
}

int shm_destroy(int shm_id)
{
    return (int)os_syscall1(SYS_shm_destroy, (u64)shm_id);
}

void *shm_map(int shm_id)
{
    i64 res = os_syscall1(SYS_shm_map, (u64)shm_id);
    return (res < 0) ? (void *)-1 : (void *)res;
}

void yield(void)
{
    os_syscall3(SYS_yield, 0, 0, 0);
}
