// Wayland Terminal Client with resizable window, scrollback and scrollbar.
#include "wl_client.h"
#include "wl_font.h"

#define TERM_COLS 32
#define TERM_ROWS 13
#define MAX_COLS 200
#define MAX_LINES 512

#define CELL_W (WL_GLYPH_W + 3) // 18 px
#define CELL_H (WL_GLYPH_H + 5) // 26 px
#define PAD 6
#define SCROLL_W 14

#define SURF_W (TERM_COLS * CELL_W + 2 * PAD + SCROLL_W)
#define SURF_H (TERM_ROWS * CELL_H + 2 * PAD)

#define COL_BG 0xFF0B1120
#define COL_FG 0xFF38BDF8
#define COL_CURSOR 0xFFF8FAFC
#define COL_SCROLL_BG 0xFF111827
#define COL_SCROLL_THUMB 0xFF64748B

static WlSurface surf;

static char lines[MAX_LINES][MAX_COLS];
static int total_lines = 1;
static int cur_line = 0;
static int cur_col = 0;
static int view_top = 0;
static int rows = TERM_ROWS;
static int cols = TERM_COLS;
static bool scroll_drag = false;

static void clamp_view(void)
{
    int max_top = total_lines - rows;
    if (max_top < 0)
        max_top = 0;
    if (view_top < 0)
        view_top = 0;
    if (view_top > max_top)
        view_top = max_top;
}

static bool following(void)
{
    int max_top = total_lines - rows;
    if (max_top < 0)
        max_top = 0;
    return view_top >= max_top;
}

static void recompute_dims(void)
{
    int text_w = surf.w - 2 * PAD - SCROLL_W;
    int text_h = surf.h - 2 * PAD;
    cols = text_w / CELL_W;
    rows = text_h / CELL_H;
    if (cols < 8)
        cols = 8;
    if (cols > MAX_COLS)
        cols = MAX_COLS;
    if (rows < 2)
        rows = 2;
    if (rows > MAX_LINES)
        rows = MAX_LINES;
}

static void term_newline(void)
{
    cur_col = 0;
    cur_line++;
    if (cur_line >= MAX_LINES)
    {
        memmove(lines[0], lines[1],
                (usize)(MAX_LINES - 1) * MAX_COLS);
        cur_line = MAX_LINES - 1;
        total_lines = MAX_LINES;
        memset(lines[cur_line], ' ', MAX_COLS);
        return;
    }
    if (cur_line >= total_lines)
        total_lines = cur_line + 1;
    memset(lines[cur_line], ' ', MAX_COLS);
}

static void term_putc(char ch)
{
    bool follow = following();

    if (ch == '\r')
    {
        cur_col = 0;
        return;
    }
    if (ch == '\n')
    {
        term_newline();
        if (follow)
        {
            view_top = total_lines;
            clamp_view();
        }
        return;
    }
    if (ch == '\b' || ch == 0x7F)
    {
        if (cur_col > 0)
            lines[cur_line][--cur_col] = ' ';
        return;
    }
    if (ch < 0x20 || ch > 0x7E)
        return;

    if (cur_col >= cols)
        term_newline();
    lines[cur_line][cur_col++] = ch;
    if (cur_col >= cols)
        term_newline();

    if (follow)
    {
        view_top = total_lines;
        clamp_view();
    }
}

static void render_term(void)
{
    wl_buf_fill_rect(surf.pixels, surf.w, surf.w, surf.h,
                     0, 0, surf.w, surf.h, COL_BG);

    for (int r = 0; r < rows; r++)
    {
        int line = view_top + r;
        if (line < 0 || line >= total_lines)
            continue;
        for (int c = 0; c < cols && c < MAX_COLS; c++)
        {
            int gx = PAD + c * CELL_W;
            int gy = PAD + r * CELL_H;
            char ch = lines[line][c];
            if (ch != ' ' && ch != 0)
                wl_buf_draw_char(surf.pixels, surf.w, surf.w, surf.h,
                                 gx, gy, ch, COL_FG);
            if (line == cur_line && c == cur_col)
                wl_buf_fill_rect(surf.pixels, surf.w, surf.w, surf.h,
                                 gx, gy + WL_GLYPH_H + 1,
                                 WL_GLYPH_W, 3, COL_CURSOR);
        }
    }

    // Right-hand scrollbar.
    int sx = surf.w - PAD - SCROLL_W;
    int sy = PAD;
    int sh = surf.h - 2 * PAD;
    if (sh > 0)
    {
        wl_buf_fill_rect(surf.pixels, surf.w, surf.w, surf.h,
                         sx, sy, SCROLL_W, sh, COL_SCROLL_BG);
        if (total_lines > rows)
        {
            int thumb_h = (rows * sh) / total_lines;
            if (thumb_h < 20)
                thumb_h = 20;
            if (thumb_h > sh)
                thumb_h = sh;
            int max_top = total_lines - rows;
            int thumb_y = sy + ((sh - thumb_h) * view_top) /
                               (max_top > 0 ? max_top : 1);
            wl_buf_fill_rect(surf.pixels, surf.w, surf.w, surf.h,
                             sx + 3, thumb_y, SCROLL_W - 6, thumb_h,
                             COL_SCROLL_THUMB);
        }
    }

    wl_commit(&surf, 0, 0, surf.w, surf.h);
}

static void scroll_to(int local_y)
{
    int sy = PAD;
    int sh = surf.h - 2 * PAD;
    int max_top = total_lines - rows;
    if (max_top < 0)
        max_top = 0;

    int y = local_y - sy;
    if (y < 0)
        y = 0;
    if (y > sh)
        y = sh;
    if (max_top == 0)
        view_top = 0;
    else
        view_top = (y * max_top) / (sh > 0 ? sh : 1);
    clamp_view();
    render_term();
}

void _start(void)
{
    memset(lines, ' ', sizeof(lines));
    total_lines = 1;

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

    if (!wl_create_surface_max(&surf, 1, SURF_W, SURF_H,
                               1000, 500, "Pi Terminal (sh)"))
        exit(1);
    recompute_dims();

    const char *banner = "Terminal ready...\n";
    for (int i = 0; banner[i]; i++)
        term_putc(banner[i]);
    view_top = total_lines;
    clamp_view();
    render_term();

    while (1)
    {
        bool dirty = false;

        if (from_sh[0] >= 0)
        {
            char buf[128];
            i64 n;
            while ((n = read(from_sh[0], buf, sizeof(buf))) > 0)
            {
                for (i64 i = 0; i < n; i++) {
                    term_putc(buf[i]);
                    printf("%c", buf[i]); //show on serial console.
                }
                dirty = true;
            }
            if (n == 0)
            {
                close(from_sh[0]);
                from_sh[0] = -1;
                if (to_sh[1] >= 0)
                {
                    close(to_sh[1]);
                    to_sh[1] = -1;
                }
                const char *msg = "\n[sh exited]";
                for (int i = 0; msg[i]; i++)
                    term_putc(msg[i]);
                dirty = true;
            }
        }

        WlMsg ev;
        while (wl_poll_event(&ev))
        {
            if (ev.opcode == WL_EVT_KEY)
            {
                char ch = (char)ev.a;
                if (ch == '\r')
                    ch = '\n';
                if (to_sh[1] >= 0)
                    write(to_sh[1], &ch, 1);
            }
            else if (ev.opcode == WL_EVT_RAWKEY && ev.b)
            {
                u8 usage = (u8)ev.a;
                bool shift = (ev.c & 0x22) != 0; // left or right shift

                // Scrollback controls (not forwarded to the shell).
                if (usage == 0x4B) // PageUp
                {
                    view_top -= rows - 1;
                    clamp_view();
                    render_term();
                    continue;
                }
                if (usage == 0x4E) // PageDown
                {
                    view_top += rows - 1;
                    clamp_view();
                    render_term();
                    continue;
                }
                if (shift && usage == 0x52) // Shift+Up
                {
                    view_top--;
                    clamp_view();
                    render_term();
                    continue;
                }
                if (shift && usage == 0x51) // Shift+Down
                {
                    view_top++;
                    clamp_view();
                    render_term();
                    continue;
                }
                if (shift && usage == 0x4A) // Shift+Home
                {
                    view_top = 0;
                    render_term();
                    continue;
                }
                if (shift && usage == 0x4D) // Shift+End
                {
                    view_top = total_lines;
                    clamp_view();
                    render_term();
                    continue;
                }

                // Translate arrow/editing keys to ANSI sequences for sh's
                // line editor. Only key presses are forwarded.
                const char *seq = 0;
                switch (usage)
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
                    if (to_sh[1] >= 0)
                        write(to_sh[1], seq, (usize)n);
                }
            }
            else if (ev.opcode == WL_EVT_POINTER_BUTTON)
            {
                int lx = ev.a;
                int sx = surf.w - PAD - SCROLL_W;
                if (lx >= sx && lx < surf.w)
                {
                    if (ev.d)
                    {
                        scroll_drag = true;
                        scroll_to(ev.b);
                    }
                    else
                    {
                        scroll_drag = false;
                    }
                }
            }
            else if (ev.opcode == WL_EVT_POINTER_MOTION)
            {
                if (scroll_drag)
                {
                    if (ev.c & 1)
                        scroll_to(ev.b);
                    else
                        scroll_drag = false;
                }
            }
            else if (ev.opcode == WL_EVT_RESIZE)
            {
                bool follow = following();
                int nw = ev.a;
                int nh = ev.b;
                if (nw < 320)
                    nw = 320;
                if (nh < 200)
                    nh = 200;
                wl_set_surface_size(&surf, nw, nh);
                recompute_dims();
                if (follow)
                    view_top = total_lines;
                clamp_view();
                dirty = true;
            }
            else if (ev.opcode == WL_EVT_CLOSE)
            {
                if (to_sh[1] >= 0)
                    close(to_sh[1]);
                if (from_sh[0] >= 0)
                    close(from_sh[0]);
                wl_destroy_surface(&surf);
                exit(0);
            }
        }

        if (dirty)
            render_term();
        yield();
    }
}
