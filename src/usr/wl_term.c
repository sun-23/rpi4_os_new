// Wayland Terminal Client
#include "wl_client.h"
#include "wl_font.h"

#define TERM_COLS 32
#define TERM_ROWS 13
#define CELL_W (WL_GLYPH_W + 3) // 18 px
#define CELL_H (WL_GLYPH_H + 5) // 26 px
#define SURF_W (TERM_COLS * CELL_W + 12)
#define SURF_H (TERM_ROWS * CELL_H + 12)

#define COL_BG 0xFF0B1120
#define COL_FG 0xFF38BDF8
#define COL_CURSOR 0xFFF8FAFC

static WlSurface surf;
static char grid[TERM_ROWS][TERM_COLS];
static int cur_r = 0;
static int cur_c = 0;

static void term_scroll(void)
{
    for (int r = 1; r < TERM_ROWS; r++)
        for (int c = 0; c < TERM_COLS; c++)
            grid[r - 1][c] = grid[r][c];
    for (int c = 0; c < TERM_COLS; c++)
        grid[TERM_ROWS - 1][c] = ' ';
    cur_r = TERM_ROWS - 1;
}

static void term_putc(char ch)
{
    if (ch == '\r')
    {
        cur_c = 0;
        return;
    }
    if (ch == '\n')
    {
        cur_c = 0;
        if (++cur_r >= TERM_ROWS)
            term_scroll();
        return;
    }
    if (ch == '\b' || ch == 0x7F)
    {
        if (cur_c > 0)
            grid[cur_r][--cur_c] = ' ';
        return;
    }
    if (ch >= 0x20 && ch <= 0x7E)
    {
        grid[cur_r][cur_c++] = ch;
        if (cur_c >= TERM_COLS)
        {
            cur_c = 0;
            if (++cur_r >= TERM_ROWS)
                term_scroll();
        }
    }
}

static void render_term(void)
{
    wl_buf_fill_rect(surf.pixels, SURF_W, SURF_W, SURF_H, 0, 0, SURF_W, SURF_H, COL_BG);
    for (int r = 0; r < TERM_ROWS; r++)
    {
        for (int c = 0; c < TERM_COLS; c++)
        {
            int gx = 6 + c * CELL_W;
            int gy = 6 + r * CELL_H;
            if (grid[r][c] != ' ')
                wl_buf_draw_char(surf.pixels, SURF_W, SURF_W, SURF_H, gx, gy, grid[r][c], COL_FG);
            if (r == cur_r && c == cur_c)
                wl_buf_fill_rect(surf.pixels, SURF_W, SURF_W, SURF_H,
                                 gx, gy + WL_GLYPH_H + 1, WL_GLYPH_W, 3, COL_CURSOR);
        }
    }
    wl_commit(&surf, 0, 0, SURF_W, SURF_H);
}

void _start(void)
{
    for (int r = 0; r < TERM_ROWS; r++)
        for (int c = 0; c < TERM_COLS; c++)
            grid[r][c] = ' ';

    int to_sh[2], from_sh[2];
    if (pipe(to_sh) < 0 || pipe2(from_sh, O_NONBLOCK) < 0)
        exit(1);

    int sh_pid = fork();
    if (sh_pid == 0)
    {
        dup2(to_sh[0], 0);
        dup2(from_sh[1], 1);
        dup2(from_sh[1], 2);
        close(to_sh[0]);
        close(to_sh[1]);
        close(from_sh[0]);
        close(from_sh[1]);
        // Keep the Wayland fds (3 in, 4 out) open so the shell can forward
        // WL_REQ_SPAWN to the compositor for apps such as DOOM.ELF.
        const char *argv[] = {"sh.elf", 0};
        exec("sh.elf", argv);
        write(1, "wl_term: exec sh.elf failed\n", 28);
        exit(1);
    }
    close(to_sh[0]);
    close(from_sh[1]);

    if (!wl_create_surface(&surf, 1, SURF_W, SURF_H, "Pi Terminal (sh)"))
        exit(1);

    const char *banner = "Terminal ready...\n";
    for (int i = 0; banner[i]; i++)
        term_putc(banner[i]);
    render_term();

    while (1)
    {
        // bool dirty = false;
        // char buf[128];
        // i64 n;
        // while ((n = read(from_sh[0], buf, sizeof(buf))) > 0)
        // {
        //     for (i64 i = 0; i < n; i++)
        //         term_putc(buf[i]);
        //     dirty = true;
        // }

        // WlMsg ev;
        // while (wl_poll_event(&ev))
        // {
        //     if (ev.opcode == WL_EVT_KEY)
        //     {
        //         char ch = (char)ev.a;
        //         if (ch == '\r')
        //             ch = '\n';
        //         // Local terminal echo (pipes do not echo automatically)
        //         term_putc(ch);
        //         dirty = true;
        //         write(to_sh[1], &ch, 1);
        //     }
        //     else if (ev.opcode == WL_EVT_CLOSE)
        //     {
        //         wl_destroy_surface(&surf);
        //         close(to_sh[1]);
        //         close(from_sh[0]);
        //         exit(0);
        //     }
        // }

        // if (dirty)
        //     render_term();

        bool dirty = false;
        char buf[128];
        i64 n;
        while ((n = read(from_sh[0], buf, sizeof(buf))) > 0)
        {
            // printf("wl_term: read %d bytes\n", (int)n);
            for (i64 i = 0; i < n; i++) {
                term_putc(buf[i]);
                printf("%c", buf[i]); //show on serial console.
            }
            dirty = true;
        }
        if (n == 0)
        {
            const char *msg = "\n[sh exited]";
            for (int i = 0; msg[i]; i++)
                term_putc(msg[i]);
            dirty = true;
        }

        WlMsg ev;
        while (wl_poll_event(&ev))
        {
            if (ev.opcode == WL_EVT_KEY)
            {
                char ch = (char)ev.a;
                if (ch == '\r')
                    ch = '\n';
                write(to_sh[1], &ch, 1);
            }
            else if (ev.opcode == WL_EVT_RAWKEY && ev.b)
            {
                // Translate arrow/editing keys to ANSI sequences for sh's
                // line editor. Only key presses are forwarded.
                const char *seq = 0;
                switch ((u8)ev.a)
                {
                case 0x50: seq = "\x1b[D"; break; // Left
                case 0x4F: seq = "\x1b[C"; break; // Right
                case 0x4A: seq = "\x1b[H"; break; // Home
                case 0x4D: seq = "\x1b[F"; break; // End
                case 0x4C: seq = "\x1b[3~"; break; // Delete
                case 0x52: seq = "\x1b[A"; break; // Up
                case 0x51: seq = "\x1b[B"; break; // Down
                default: break;
                }
                if (seq)
                {
                    int n = 0;
                    while (seq[n])
                        n++;
                    write(to_sh[1], seq, (usize)n);
                }
            }
            else if (ev.opcode == WL_EVT_CLOSE)
            {
                close(to_sh[1]);
                close(from_sh[0]);
                wl_destroy_surface(&surf);
                exit(0);
            }
        }

        if (dirty)
            render_term();
    }
}