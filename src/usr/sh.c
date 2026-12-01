#include "ulib.h"
#include "wl_proto.h"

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

static int readline(char *buf, int max)
{
    int i = 0;
    while (i + 1 < max)
    {
        char c;
        if (read(0, &c, 1) != 1)
            break;
        if (c == '\r')
            c = '\n';
        if (c == 0x7F || c == '\b')
        {
            if (i > 0)
            {
                i--;
                write(1, "\b \b", 3);
            }
            continue;
        }
        write(1, &c, 1);
        buf[i++] = c;
        if (c == '\n')
            break;
    }
    buf[i] = '\0';
    return i;
}

static void resolve_elf_path(const char *cmd, char out[32])
{
    if (cmd[0] == '/')
    {
        strcpy(out, cmd);
        return;
    }
    out[0] = '/';
    int i = 0;
    bool has_dot = false;
    for (; cmd[i] && i < 24; i++)
    {
        char c = cmd[i];
        if (c >= 'a' && c <= 'z')
            c -= 32;
        if (c == '.')
            has_dot = true;
        out[i + 1] = c;
    }
    out[i + 1] = '\0';
    if (!has_dot)
    {
        strcpy(out + i + 1, ".ELF");
    }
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
    if (strcmp(argv[0], "help") == 0)
    {
        printf("Built-ins: help, echo, ps, mem, doom, exit | External: ls, cat <file>, tone | Pipes: cmd1 | cmd2 | Bg: &\n");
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
    if (strcmp(argv[0], "ps") == 0 || strcmp(argv[0], "mem") == 0)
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
            char inpath[32];
            resolve_elf_path(infile, inpath);
            // Keep exact extension if user specified one
            if (infile[0] != '/')
            {
                inpath[0] = '/';
                int k = 0;
                for (; infile[k] && k < 28; k++)
                {
                    char c = infile[k];
                    inpath[k + 1] = (c >= 'a' && c <= 'z') ? (char)(c - 32) : c;
                }
                inpath[k + 1] = '\0';
            }
            int fd = open(inpath, O_RDONLY);
            if (fd < 0)
            {
                printf("sh: cannot open %s\n", inpath);
                exit(1);
            }
            dup2(fd, 0);
            close(fd);
        }

        char path[32];
        resolve_elf_path(argv[0], path);
        exec(path, (const char *const *)argv);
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