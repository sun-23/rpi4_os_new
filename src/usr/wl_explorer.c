// Simple Linux-style file explorer for the xv6-rpi4 Wayland desktop.
#include "wl_client.h"
#include "wl_font.h"

#define SURF_W 680
#define SURF_H 480
#define CELL_W (WL_GLYPH_W + 3)
#define CELL_H (WL_GLYPH_H + 5)
#define ROW_H 24
#define LIST_Y 78
#define ROWS ((SURF_H - LIST_Y - 34) / ROW_H)
#define PATH_MAX 128
#define MAX_ENTS 32

#define COL_BG 0xFF0B1120
#define COL_FG 0xFFE2E8F0
#define COL_DIM 0xFF64748B
#define COL_BAR 0xFF111827
#define COL_BTN 0xFF1E293B
#define COL_BTN_HI 0xFF2563EB
#define COL_SEL 0xFF1D4ED8
#define COL_DIR 0xFF38BDF8
#define COL_FILE 0xFFE2E8F0

static WlSurface surf;
static char cwd[PATH_MAX] = "/";
static DirEntry ents[MAX_ENTS];
static int n_ents = 0;
static int sel = 0;
static int top = 0;
static char status[96] = "Double-click a folder to open it.";
static u32 last_click_ms = 0;
static int last_click_idx = -1;

static int slen(const char *s)
{
    int n = 0;
    while (s[n])
        n++;
    return n;
}

static void copy_str(char *d, const char *s, int cap)
{
    int i = 0;
    while (s[i] && i < cap - 1)
    {
        d[i] = s[i];
        i++;
    }
    d[i] = 0;
}

static void set_status(const char *s)
{
    copy_str(status, s, sizeof(status));
}

static void join_path(char *out, int cap, const char *dir, const char *name)
{
    int n = 0;
    while (dir[n] && n < cap - 1)
    {
        out[n] = dir[n];
        n++;
    }
    if (n == 0 || out[n - 1] != '/')
    {
        if (n < cap - 1)
            out[n++] = '/';
    }
    int i = 0;
    while (name[i] && n < cap - 1)
        out[n++] = name[i++];
    out[n] = 0;
}

static void up_dir(void)
{
    if (cwd[0] == '/' && cwd[1] == 0)
        return;
    int n = slen(cwd);
    while (n > 1 && cwd[n - 1] != '/')
        n--;
    if (n > 1)
        n--;
    cwd[n] = 0;
    if (cwd[0] == 0)
    {
        cwd[0] = '/';
        cwd[1] = 0;
    }
}

static void load_dir(const char *path)
{
    int fd = open(path, O_RDONLY);
    if (fd < 0)
    {
        set_status("Cannot open directory");
        return;
    }
    int n = getdents(fd, ents, MAX_ENTS);
    close(fd);
    if (n < 0)
        n = 0;

    int out = 0;
    for (int i = 0; i < n; i++)
    {
        if (ents[i].name[0] == 0)
            continue;
        if (ents[i].name[0] == '.' &&
            (ents[i].name[1] == 0 || (ents[i].name[1] == '.' && ents[i].name[2] == 0)))
            continue;
        if (out != i)
            ents[out] = ents[i];
        out++;
    }
    n_ents = out;
    sel = 0;
    top = 0;
    copy_str(cwd, path, sizeof(cwd));
    set_status("Double-click a folder to open it.");
}

static void activate(int i)
{
    if (i < 0 || i >= n_ents)
        return;
    char child[PATH_MAX];
    join_path(child, sizeof(child), cwd, ents[i].name);
    if ((ents[i].attr & 0x10) != 0)
    {
        load_dir(child);
    }
    else
    {
        char msg[96];
        int n = 0;
        const char *p = "File: ";
        while (*p && n < 70)
            msg[n++] = *p++;
        for (int k = 0; ents[i].name[k] && n < 90; k++)
            msg[n++] = ents[i].name[k];
        msg[n] = 0;
        set_status(msg);
    }
}

static void draw_char_line(int x, int y, const char *s, u32 col, int max_chars)
{
    for (int i = 0; s[i] && i < max_chars; i++)
        wl_buf_draw_char(surf.pixels, SURF_W, SURF_W, SURF_H,
                         x + i * CELL_W, y, s[i], col);
}

static void draw_u32(int x, int y, u32 v, u32 col)
{
    char tmp[12];
    int n = 0;
    if (!v)
    {
        wl_buf_draw_char(surf.pixels, SURF_W, SURF_W, SURF_H,
                         x, y, '0', col);
        return;
    }
    while (v && n < 10)
    {
        tmp[n++] = (char)('0' + v % 10);
        v /= 10;
    }
    while (n)
        wl_buf_draw_char(surf.pixels, SURF_W, SURF_W, SURF_H,
                         x, y, tmp[--n], col);
}

static void button(int x, int y, int w, int h, const char *label, bool hi)
{
    wl_buf_fill_rect(surf.pixels, SURF_W, SURF_W, SURF_H,
                     x, y, w, h, hi ? COL_BTN_HI : COL_BTN);
    int tw = slen(label) * CELL_W;
    draw_char_line(x + (w - tw) / 2, y + (h - WL_GLYPH_H) / 2,
                   label, COL_FG, 20);
}

static void render(void)
{
    wl_buf_fill_rect(surf.pixels, SURF_W, SURF_W, SURF_H,
                     0, 0, SURF_W, SURF_H, COL_BG);
    wl_buf_fill_rect(surf.pixels, SURF_W, SURF_W, SURF_H,
                     0, 0, SURF_W, 34, COL_BAR);

    button(8, 5, 58, 24, "Up", false);
    button(80, 5, 100, 24, "Home", false);
    button(200, 5, 100, 24, "Refresh", false);
    draw_char_line(244, 12, cwd, COL_FG, (SURF_W - 252) / CELL_W);

    wl_buf_fill_rect(surf.pixels, SURF_W, SURF_W, SURF_H,
                     0, 36, SURF_W, 2, COL_DIM);

    int visible = ROWS;
    if (sel < top)
        top = sel;
    if (sel >= top + visible)
        top = sel - visible + 1;
    if (top > n_ents - visible)
        top = n_ents - visible;
    if (top < 0)
        top = 0;

    for (int r = 0; r < visible; r++)
    {
        int i = top + r;
        if (i >= n_ents)
            break;
        int y = LIST_Y + r * ROW_H;
        bool is_dir = (ents[i].attr & 0x10) != 0;
        if (i == sel)
            wl_buf_fill_rect(surf.pixels, SURF_W, SURF_W, SURF_H,
                             4, y - 2, SURF_W - 8, ROW_H - 2, COL_SEL);
        draw_char_line(12, y, is_dir ? "[D]" : "[F]",
                       is_dir ? COL_DIR : COL_FILE, 3);
        draw_char_line(66, y, ents[i].name,
                       is_dir ? COL_DIR : COL_FILE,
                       (SURF_W - 190) / CELL_W);
        if (!is_dir)
            draw_u32(SURF_W - 110, y, ents[i].size, COL_DIM);
    }

    if (n_ents > visible)
    {
        int sx = SURF_W - 8;
        int sy = LIST_Y;
        int sh = visible * ROW_H;
        wl_buf_fill_rect(surf.pixels, SURF_W, SURF_W, SURF_H,
                         sx, sy, 4, sh, COL_BAR);
        int th = (visible * sh) / n_ents;
        if (th < 18)
            th = 18;
        int ty = sy + ((sh - th) * top) / (n_ents - visible);
        wl_buf_fill_rect(surf.pixels, SURF_W, SURF_W, SURF_H,
                         sx, ty, 4, th, COL_BTN_HI);
    }

    wl_buf_fill_rect(surf.pixels, SURF_W, SURF_W, SURF_H,
                     0, SURF_H - 26, SURF_W, 26, COL_BAR);
    draw_char_line(10, SURF_H - 20, status, COL_DIM, (SURF_W - 20) / CELL_W);

    wl_commit(&surf, 0, 0, SURF_W, SURF_H);
}

static bool inside(int mx, int my, int x, int y, int w, int h)
{
    return mx >= x && mx < x + w && my >= y && my < y + h;
}

void _start(void)
{
    if (!wl_create_surface(&surf, 1, SURF_W, SURF_H, "Files"))
        exit(1);
    load_dir("/");
    render();

    while (1)
    {
        WlMsg ev;
        bool dirty = false;
        while (wl_poll_event(&ev))
        {
            if (ev.opcode == WL_EVT_POINTER_BUTTON && ev.d)
            {
                int mx = ev.a;
                int my = ev.b;
                if (my < 34)
                {
                    if (inside(mx, my, 8, 5, 58, 24))
                    {
                        up_dir();
                        load_dir(cwd);
                        dirty = true;
                    }
                    else if (inside(mx, my, 80, 5, 100, 24))
                    {
                        load_dir("/");
                        dirty = true;
                    }
                    else if (inside(mx, my, 200, 5, 100, 24))
                    {
                        load_dir(cwd);
                        dirty = true;
                    }
                }
                else if (my >= LIST_Y)
                {
                    int r = (my - LIST_Y) / ROW_H;
                    int idx = top + r;
                    if (r >= 0 && r < ROWS && idx < n_ents)
                    {
                        SysInfo si;
                        sysinfo(&si);
                        u32 now = (u32)si.uptime;
                        if (idx == last_click_idx && now - last_click_ms < 500)
                        {
                            activate(idx);
                            last_click_idx = -1;
                        }
                        else
                        {
                            sel = idx;
                            last_click_idx = idx;
                            last_click_ms = now;
                        }
                        dirty = true;
                    }
                }
            }
            else if (ev.opcode == WL_EVT_RAWKEY && ev.b)
            {
                u8 k = (u8)ev.a;
                if (k == 0x52) // Up
                {
                    if (sel > 0)
                        sel--;
                    dirty = true;
                }
                else if (k == 0x51) // Down
                {
                    if (sel + 1 < n_ents)
                        sel++;
                    dirty = true;
                }
                else if (k == 0x4B) // PageUp
                {
                    sel -= ROWS;
                    if (sel < 0)
                        sel = 0;
                    dirty = true;
                }
                else if (k == 0x4E) // PageDown
                {
                    sel += ROWS;
                    if (sel >= n_ents)
                        sel = n_ents > 0 ? n_ents - 1 : 0;
                    dirty = true;
                }
            }
            else if (ev.opcode == WL_EVT_KEY)
            {
                char c = (char)ev.a;
                if (c == '\r' || c == '\n')
                {
                    activate(sel);
                    dirty = true;
                }
                else if (c == '\b' || c == 0x7F)
                {
                    up_dir();
                    load_dir(cwd);
                    dirty = true;
                }
            }
            else if (ev.opcode == WL_EVT_CLOSE)
            {
                wl_destroy_surface(&surf);
                exit(0);
            }
        }
        if (dirty)
            render();
        yield();
    }
}
