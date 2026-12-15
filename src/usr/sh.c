#include "ulib.h"
#include "wl_proto.h"
#include <unistd.h>
#include <stdlib.h>

#define MAXARGS 16
#define MAXLINE 128

// Match "doom" / "DOOM" / "doom.elf" without relying on strcasecmp.
static bool is_doom_cmd(const char *cmd)
{
    static const char name[] = "doom";
    for (int i = 0; i < 4; i++)
    {
        char c = cmd[i];
        if (c >= 'A' && c <= 'Z')
            c = (char)(c - 'A' + 'a');
        if (c != name[i])
            return false;
    }
    if (cmd[4] == '\0')
        return true;
    if (cmd[4] != '.')
        return false;
    char ext[4] = {0};
    for (int i = 0; i < 3; i++)
    {
        char c = cmd[5 + i];
        if (c >= 'A' && c <= 'Z')
            c = (char)(c - 'A' + 'a');
        ext[i] = c;
    }
    return cmd[8] == '\0' && ext[0] == 'e' && ext[1] == 'l' && ext[2] == 'f';
}

// Ask the compositor to start DOOM.ELF as a new Wayland client. The shell
// runs inside wl_term and inherits fd 3 (server->client) and fd 4
// (client->server) from it.
static bool spawn_doom(void)
{
    WlMsg req;
    req.opcode = WL_REQ_SPAWN;
    req.surface_id = 0;
    req.a = req.b = req.c = req.d = 0;
    const char *elf = "DOOM.ELF";
    int i = 0;
    for (; i < 23 && elf[i]; i++)
        req.title[i] = elf[i];
    req.title[i] = '\0';

    return write(4, &req, sizeof(req)) == (i64)sizeof(req);
}

static void redraw_from(const char *buf, int len, int pos)
{
    // Cursor is at pos. Rewrite buf[pos..len), blank the old tail, then move
    // the terminal cursor back to pos.
    for (int i = pos; i < len; i++)
        write(1, &buf[i], 1);
    write(1, " ", 1);
    for (int i = pos; i <= len; i++)
        write(1, "\b", 1);
}

static int readline(char *buf, int max)
{
    int len = 0;
    int pos = 0;

    while (len + 1 < max)
    {
        char c;
        if (read(0, &c, 1) != 1)
            break;
        if (c == '\r')
            c = '\n';

        if (c == 0x1B)
        {
            char seq[2];
            if (read(0, &seq[0], 1) != 1)
                continue;
            if (seq[0] != '[')
                continue;
            if (read(0, &seq[1], 1) != 1)
                continue;

            if (seq[1] == 'D') // Left
            {
                if (pos > 0)
                {
                    write(1, "\b", 1);
                    pos--;
                }
            }
            else if (seq[1] == 'C') // Right
            {
                if (pos < len)
                {
                    write(1, &buf[pos], 1);
                    pos++;
                }
            }
            else if (seq[1] == 'H') // Home
            {
                while (pos > 0)
                {
                    write(1, "\b", 1);
                    pos--;
                }
            }
            else if (seq[1] == 'F') // End
            {
                while (pos < len)
                {
                    write(1, &buf[pos], 1);
                    pos++;
                }
            }
            else if (seq[1] == '3') // Delete: ESC [ 3 ~
            {
                char tilde;
                if (read(0, &tilde, 1) == 1 && tilde == '~' && pos < len)
                {
                    for (int i = pos; i < len - 1; i++)
                        buf[i] = buf[i + 1];
                    len--;
                    redraw_from(buf, len, pos);
                }
            }
            // Up/Down are currently ignored (history not implemented).
            continue;
        }

        if (c == 0x7F || c == '\b')
        {
            if (pos > 0)
            {
                for (int i = pos - 1; i < len - 1; i++)
                    buf[i] = buf[i + 1];
                pos--;
                len--;
                write(1, "\b", 1);
                redraw_from(buf, len, pos);
            }
            continue;
        }

        if (c == '\n')
        {
            write(1, "\n", 1);
            break;
        }

        if (c >= 0x20 && c <= 0x7E)
        {
            if (pos == len)
            {
                buf[len++] = c;
                pos++;
                write(1, &c, 1);
            }
            else
            {
                for (int i = len; i > pos; i--)
                    buf[i] = buf[i - 1];
                buf[pos] = c;
                len++;
                write(1, &c, 1);
                for (int i = pos + 1; i < len; i++)
                    write(1, &buf[i], 1);
                for (int i = pos + 1; i < len; i++)
                    write(1, "\b", 1);
                pos++;
            }
        }
    }

    buf[len] = '\0';
    return len;
}

static void make_cmd_name(const char *cmd, char out[64])
{
    int i = 0;
    bool has_dot = false;
    int last_slash = -1;
    while (cmd[i] && i + 1 < 64)
    {
        char c = cmd[i];
        if (c == '/')
        {
            last_slash = i;
            has_dot = false;
        }
        else if (c == '.')
            has_dot = true;
        out[i] = c;
        i++;
    }
    out[i] = '\0';
    if (!has_dot && last_slash < i - 1)
    {
        const char *ext = ".ELF";
        int j = 0;
        while (ext[j] && i + 1 < 64)
            out[i++] = ext[j++];
        out[i] = '\0';
    }
}

static void join_cmd_path(const char *base, const char *name, char out[64])
{
    int i = 0;
    if (!base[0])
        base = "/";
    while (base[i] && i + 1 < 64)
    {
        out[i] = base[i];
        i++;
    }
    if (i == 0 || out[i - 1] != '/')
    {
        if (i + 1 < 64)
            out[i++] = '/';
    }
    int j = 0;
    while (name[j] && i + 1 < 64)
        out[i++] = name[j++];
    out[i] = '\0';
}

static const char *proc_state_name(int state)
{
    switch (state)
    {
    case 0: return "UNUSED";
    case 1: return "USED";
    case 2: return "SLEEP";
    case 3: return "RUN";
    case 4: return "CUR";
    case 5: return "ZOMB";
    default: return "?";
    }
}

static void print_proc_table(void)
{
    ProcStat list[16];
    int n = procinfo(list, 16);
    if (n < 0)
    {
        printf("ps: procinfo failed\n");
        return;
    }

    printf("PID  STATE  MEM       NAME\n");
    for (int i = 0; i < n; i++)
    {
        printf("%-4d %-6s %-8llu  %s\n", list[i].pid,
               proc_state_name(list[i].state),
               list[i].mem / 1024ULL, list[i].name);
    }
}

static int cp_file(const char *src, const char *dst)
{
    int in = open(src, O_RDONLY);
    if (in < 0)
    {
        printf("cp: cannot open %s\n", src);
        return -1;
    }

    int out = open(dst, O_WRONLY | O_CREAT | O_TRUNC);
    if (out < 0)
    {
        printf("cp: cannot create %s\n", dst);
        close(in);
        return -1;
    }

    char buf[512];
    i64 n;
    while ((n = read(in, buf, sizeof(buf))) > 0)
    {
        i64 off = 0;
        while (off < n)
        {
            i64 w = write(out, buf + off, (usize)(n - off));
            if (w <= 0)
            {
                printf("cp: write failed\n");
                close(in);
                close(out);
                return -1;
            }
            off += w;
        }
    }

    close(in);
    close(out);
    if (n < 0)
    {
        printf("cp: read failed\n");
        return -1;
    }
    return 0;
}

static void run_cmd(char *line)
{
    // Strip trailing newline/spaces and detect background '&'
    int len = (int)strlen(line);
    while (len > 0 && (line[len - 1] == '\n' || line[len - 1] == ' ' || line[len - 1] == '\t'))
        line[--len] = '\0';
    if (len == 0)
        return;

    bool background = false;
    if (line[len - 1] == '&')
    {
        background = true;
        line[--len] = '\0';
        while (len > 0 && (line[len - 1] == ' ' || line[len - 1] == '\t'))
            line[--len] = '\0';
        if (len == 0)
            return;
    }

    // Check for pipeline `left | right`
    char *pipe_pos = 0;
    for (int i = 0; line[i]; i++)
    {
        if (line[i] == '|')
        {
            pipe_pos = &line[i];
            break;
        }
    }

    if (pipe_pos)
    {
        *pipe_pos = '\0';
        char *right = pipe_pos + 1;

        int pfd[2];
        if (pipe(pfd) < 0)
        {
            printf("sh: pipe failed\n");
            return;
        }

        int pid1 = fork();
        if (pid1 == 0)
        {
            dup2(pfd[1], 1);
            close(pfd[0]);
            close(pfd[1]);
            run_cmd(line);
            exit(0);
        }

        int pid2 = fork();
        if (pid2 == 0)
        {
            dup2(pfd[0], 0);
            close(pfd[0]);
            close(pfd[1]);
            run_cmd(right);
            exit(0);
        }

        close(pfd[0]);
        close(pfd[1]);
        wait(0);
        wait(0);
        return;
    }

    // Tokenize arguments and optional `< infile` redirection
    char *argv[MAXARGS];
    int argc = 0;
    char *infile = 0;
    char *p = line;

    while (*p && argc + 1 < MAXARGS)
    {
        while (*p == ' ' || *p == '\t')
            *p++ = '\0';
        if (!*p)
            break;
        if (*p == '<')
        {
            *p++ = '\0';
            while (*p == ' ' || *p == '\t')
                p++;
            infile = p;
            while (*p && *p != ' ' && *p != '\t')
                p++;
            continue;
        }
        argv[argc++] = p;
        while (*p && *p != ' ' && *p != '\t')
            p++;
    }
    argv[argc] = 0;
    if (argc == 0)
        return;

    if (is_doom_cmd(argv[0]))
    {
        if (spawn_doom())
            printf("sh: launching DOOM...\n");
        else
            printf("sh: DOOM needs the Wayland compositor\n");
        return;
    }
    if (strcmp(argv[0], "reboot") == 0)
    {
        printf("sh: rebooting...\n");
        system_reboot();
        return;
    }
    if (strcmp(argv[0], "shutdown") == 0 || strcmp(argv[0], "poweroff") == 0)
    {
        printf("sh: shutting down...\n");
        system_shutdown();
        return;
    }
    if (strcmp(argv[0], "help") == 0)
    {
        printf("Built-ins: help, echo, pwd, cd, mkdir, rm, cp, ps, top, mem, doom, reboot, shutdown, exit\n");
        printf("External: ls, cat <file>, tone | Pipes: cmd1 | cmd2 | Bg: &\n");
        return;
    }
    if (strcmp(argv[0], "echo") == 0)
    {
        for (int i = 1; i < argc; i++)
        {
            if (i > 1)
                write(1, " ", 1);
            write(1, argv[i], strlen(argv[i]));
        }
        write(1, "\n", 1);
        return;
    }
    if (strcmp(argv[0], "pwd") == 0)
    {
        char cwd[64];
        if (getcwd(cwd, sizeof(cwd)) >= 0)
            printf("%s\n", cwd);
        else
            printf("pwd: failed\n");
        return;
    }
    if (strcmp(argv[0], "cd") == 0)
    {
        const char *dir = (argc >= 2) ? argv[1] : "/";
        if (chdir(dir) < 0)
            printf("cd: cannot enter %s\n", dir);
        return;
    }
    if (strcmp(argv[0], "mkdir") == 0)
    {
        if (argc < 2)
        {
            printf("usage: mkdir <dir>\n");
            return;
        }
        if (mkdir(argv[1], 0777) < 0)
            printf("mkdir: failed: %s\n", argv[1]);
        return;
    }
    if (strcmp(argv[0], "rm") == 0)
    {
        if (argc < 2)
        {
            printf("usage: rm <file>\n");
            return;
        }
        for (int i = 1; i < argc; i++)
        {
            if (unlink(argv[i]) < 0)
                printf("rm: failed: %s\n", argv[i]);
        }
        return;
    }
    if (strcmp(argv[0], "cp") == 0)
    {
        if (argc < 3)
        {
            printf("usage: cp <src> <dst>\n");
            return;
        }
        cp_file(argv[1], argv[2]);
        return;
    }
    if (strcmp(argv[0], "ps") == 0)
    {
        print_proc_table();
        return;
    }
    if (strcmp(argv[0], "top") == 0)
    {
        int count = 3;
        if (argc >= 2)
        {
            int v = atoi(argv[1]);
            if (v > 0 && v <= 20)
                count = v;
        }
        for (int iter = 0; iter < count; iter++)
        {
            SysInfo si;
            sysinfo(&si);
            printf("top: uptime=%llu ms  procs=%llu  free=%llu MB\n",
                   si.uptime, si.nproc, si.freemem / (1024ULL * 1024ULL));
            print_proc_table();
            if (iter + 1 < count)
                usleep(500000);
        }
        return;
    }
    if (strcmp(argv[0], "mem") == 0)
    {
        SysInfo si;
        if (sysinfo(&si) < 0)
        {
            printf("sysinfo failed\n");
            return;
        }
        printf("procs: %llu | free mem: %llu MB (%llu KB) | uptime: %llu ms\n",
               si.nproc, si.freemem / (1024ULL * 1024ULL), si.freemem / 1024ULL, si.uptime);
        return;
    }
    if (strcmp(argv[0], "exit") == 0)
    {
        exit(0);
    }

    int pid = fork();
    if (pid < 0)
    {
        printf("sh: fork failed\n");
        return;
    }
    if (pid == 0)
    {
        if (infile)
        {
            int fd = open(infile, O_RDONLY);
            if (fd < 0)
            {
                printf("sh: cannot open %s\n", infile);
                exit(1);
            }
            dup2(fd, 0);
            close(fd);
        }

        char name[64], path[64], cwd[64];
        make_cmd_name(argv[0], name);

        if (name[0] == '/')
        {
            exec(name, (const char *const *)argv);
        }
        else
        {
            if (getcwd(cwd, sizeof(cwd)) >= 0)
            {
                join_cmd_path(cwd, name, path);
                exec(path, (const char *const *)argv);
            }
            // Fall back to the system binary directory (root).
            join_cmd_path("/", name, path);
            exec(path, (const char *const *)argv);
        }

        printf("sh: command not found: %s\n", argv[0]);
        exit(1);
    }
    if (background)
    {
        printf("[bg pid %d]\n", pid);
    }
    else
    {
        int wpid;
        while ((wpid = wait(0)) >= 0 && wpid != pid)
        {
        }
    }
}

void _start(void)
{
    char line[MAXLINE];
    printf("xv6-rpi4 shell (type 'help' for commands)\n");

    while (1)
    {
        printf("$ ");
        if (readline(line, sizeof(line)) <= 0)
            break;
        run_cmd(line);
    }
    exit(0);
}