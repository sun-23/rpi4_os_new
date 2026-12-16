// Simple note editor: create/edit .txt files, choose a folder with Browse.
#include "wl_client.h"
#include "wl_font.h"

#define SURF_W 760
#define SURF_H 520
#define CELL_W (WL_GLYPH_W + 3)
#define CELL_H (WL_GLYPH_H + 5)
#define PAD 8
#define TOP 46
#define STATUS_H 24
#define ROWS ((SURF_H - TOP - STATUS_H - 8) / CELL_H)
#define COLS ((SURF_W - 2 * PAD) / CELL_W)
#define TEXT_CAP 16384
#define PATH_MAX 128
#define MAX_ENTS 32

#define COL_BG 0xFF0B1120
#define COL_FG 0xFFE2E8F0
#define COL_DIM 0xFF64748B
#define COL_BAR 0xFF111827
#define COL_BTN 0xFF1E293B
#define COL_BTN_HI 0xFF2563EB
#define COL_FIELD 0xFF0F172A
#define COL_CURSOR 0xFFF8FAFC
#define COL_ACCENT 0xFF38BDF8
#define COL_SEL 0xFF1D4ED8
#define COL_DIR 0xFF38BDF8

#define BTN_W 100
#define BTN_GAP 6
#define BX (SURF_W - PAD - 4 * BTN_W - 3 * BTN_GAP)
#define BY 8

static WlSurface surf;
static char text[TEXT_CAP];
static int len = 0;
static int cur = 0;
static int top_line = 0;
static char path[PATH_MAX] = "/NOTE.TXT";
static char status[96] = "Type to edit; Save writes the file.";
static bool focus_path = false;

static bool picker = false;
static char pick_dir[PATH_MAX] = "/";
static DirEntry pick_ents[MAX_ENTS];
static int pick_n = 0;
static int pick_sel = 0;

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

static const char *basename_of(const char *p)
{
    const char *name = p;
    for (int i = 0; p[i]; i++)
        if (p[i] == '/')
            name = p + i + 1;
    return (*name) ? name : "NOTE.TXT";
}

static void dirname_of(const char *p, char *out, int cap)
{
    int last = -1;
    for (int i = 0; p[i]; i++)
        if (p[i] == '/')
            last = i;
    if (last <= 0)
    {
        copy_str(out, "/", cap);
        return;
    }
    int i = 0;
    while (i < last && i < cap - 1)
    {
        out[i] = p[i];
        i++;
    }
    out[i] = 0;
}

static int count_lines(void)
{
    int n = 1;
    for (int i = 0; i < len; i++)
        if (text[i] == '\n')
            n++;
    return n;
}

static void line_bounds(int line, int *start, int *end)
{
    int l = 0;
    int s = 0;
    for (int i = 0; i <= len; i++)
    {
        if (i == len || text[i] == '\n')
        {
            if (l == line)
            {
                *start = s;
                *end = i;
                return;
            }
            l++;
            s = i + 1;
        }
    }
    *start = len;
    *end = len;
}

static void cursor_line_col(int *line, int *col)
{
    int l = 0, c = 0;
    for (int i = 0; i < cur && i < len; i++)
    {
        if (text[i] == '\n')
        {
            l++;
            c = 0;
        }
        else
        {
            c++;
        }
    }
    *line = l;
    *col = c;
}

static void set_cursor(int line, int col)
{
    int total = count_lines();
    if (line < 0)
        line = 0;
    if (line >= total)
        line = total - 1;
    int s, e;
    line_bounds(line, &s, &e);
    if (col < 0)
        col = 0;
    if (col > e - s)
        col = e - s;
    cur = s + col;
}

static void insert_char(char c)
{
    if (len >= TEXT_CAP - 1)
        return;
    memmove(text + cur + 1, text + cur, (usize)(len - cur));
    text[cur] = c;
    len++;
    cur++;
}

static void delete_before(void)
{
    if (cur <= 0)
        return;
    memmove(text + cur - 1, text + cur, (usize)(len - cur));
    len--;
    cur--;
}

static void delete_at(void)
{
    if (cur >= len)
        return;
    memmove(text + cur, text + cur + 1, (usize)(len - cur - 1));
    len--;
}

static void do_new(void)
{
    len = 0;
    cur = 0;
    top_line = 0;
    set_status("New file (not saved)");
}

static void do_load(void)
{
    int fd = open(path, O_RDONLY);
    if (fd < 0)
    {
        set_status("Load: file not found");
        return;
    }
    i64 n = read(fd, text, TEXT_CAP - 1);
    close(fd);
    if (n < 0)
        n = 0;
    len = (int)n;
    cur = 0;
    top_line = 0;
    set_status("Loaded");
}

static void do_save(void)
{
    int fd = open(path, O_WRONLY | O_CREAT | O_TRUNC);
    if (fd < 0)
    {
        set_status("Save failed: cannot create file");
        return;
    }
    i64 n = 0;
    while (n < len)
    {
        i64 w = write(fd, text + n, (usize)(len - n));
        if (w <= 0)
            break;
        n += w;
    }
    close(fd);
    if (n == len)
        set_status("Saved");
    else
        set_status("Save failed: short write");
}

static void load_pick(void)
{
    int fd = open(pick_dir, O_RDONLY);
    if (fd < 0)
    {
        pick_n = 0;
        return;
    }
    DirEntry tmp[MAX_ENTS];
    int n = getdents(fd, tmp, MAX_ENTS);
    close(fd);
    if (n < 0)
        n = 0;
    int out = 0;
    for (int i = 0; i < n && out < MAX_ENTS; i++)
    {
        if ((tmp[i].attr & 0x10) == 0)
            continue;
        if (tmp[i].name[0] == '.' &&
            (tmp[i].name[1] == 0 ||
             (tmp[i].name[1] == '.' && tmp[i].name[2] == 0)))
            continue;
        if (tmp[i].name[0] == 0)
            continue;
        pick_ents[out++] = tmp[i];
    }
    pick_n = out;
    pick_sel = 0;
}

static void open_picker(void)
{
    picker = true;
    dirname_of(path, pick_dir, sizeof(pick_dir));
    load_pick();
}

static void pick_enter(int idx)
{
    char child[PATH_MAX];
    if (idx == 0)
    {
        if (pick_dir[0] == '/' && pick_dir[1] == 0)
            return;
        int n = slen(pick_dir);
        while (n > 1 && pick_dir[n - 1] != '/')
            n--;
        if (n > 1)
            n--;
        pick_dir[n] = 0;
        if (pick_dir[0] == 0)
        {
            pick_dir[0] = '/';
            pick_dir[1] = 0;
        }
        load_pick();
        return;
    }
    int e = idx - 1;
    if (e < 0 || e >= pick_n)
        return;
    join_path(child, sizeof(child), pick_dir, pick_ents[e].name);
    copy_str(pick_dir, child, sizeof(pick_dir));
    load_pick();
}

static void pick_select(void)
{
    char final[PATH_MAX];
    const char *name = basename_of(path);
    join_path(final, sizeof(final), pick_dir, name);
    copy_str(path, final, sizeof(path));
    picker = false;
    focus_path = true;
    set_status("Save location selected");
}

static void draw_char_line(int x, int y, const char *s, u32 col, int max_chars)
{
    for (int i = 0; s[i] && i < max_chars; i++)
        wl_buf_draw_char(surf.pixels, SURF_W, SURF_W, SURF_H,
                         x + i * CELL_W, y, s[i], col);
}

static void button(int x, int y, int w, int h, const char *label)
{
    wl_buf_fill_rect(surf.pixels, SURF_W, SURF_W, SURF_H,
                     x, y, w, h, COL_BTN);
    int tw = slen(label) * CELL_W;
    draw_char_line(x + (w - tw) / 2, y + (h - WL_GLYPH_H) / 2,
                   label, COL_FG, 20);
}

static void render_picker(void)
{
    wl_buf_fill_rect(surf.pixels, SURF_W, SURF_W, SURF_H,
                     0, 0, SURF_W, SURF_H, COL_BG);
    wl_buf_fill_rect(surf.pixels, SURF_W, SURF_W, SURF_H,
                     0, 0, SURF_W, 38, COL_BAR);
    draw_char_line(PAD, 15, "Choose folder:", COL_ACCENT, 15);
    draw_char_line(PAD + 14 * CELL_W, 15, pick_dir, COL_FG,
                   (SURF_W - PAD - 14 * CELL_W - 200) / CELL_W);
    button(SURF_W - 190, 6, 84, 26, "Select");
    button(SURF_W - 100, 6, 84, 26, "Cancel");
    wl_buf_fill_rect(surf.pixels, SURF_W, SURF_W, SURF_H,
                     0, 40, SURF_W, 2, COL_DIM);

    int rows = (SURF_H - 40 - PAD) / 24;
    for (int r = 0; r < rows; r++)
    {
        int idx = r;
        int total = pick_n + 1;
        if (idx >= total)
            break;
        int y = 48 + r * 24;
        if (idx == pick_sel)
            wl_buf_fill_rect(surf.pixels, SURF_W, SURF_W, SURF_H,
                             4, y - 2, SURF_W - 8, 22, COL_SEL);
        if (idx == 0)
            draw_char_line(12, y, "..", COL_DIR, 20);
        else
            draw_char_line(12, y, pick_ents[idx - 1].name, COL_DIR, 30);
    }
    wl_commit(&surf, 0, 0, SURF_W, SURF_H);
}

static void render(void)
{
    wl_buf_fill_rect(surf.pixels, SURF_W, SURF_W, SURF_H,
                     0, 0, SURF_W, SURF_H, COL_BG);
    wl_buf_fill_rect(surf.pixels, SURF_W, SURF_W, SURF_H,
                     0, 0, SURF_W, TOP, COL_BAR);

    wl_buf_fill_rect(surf.pixels, SURF_W, SURF_W, SURF_H,
                     PAD, 8, BX - PAD - 4, 28, COL_FIELD);
    draw_char_line(PAD + 6, 14, path, COL_FG,
                   (BX - PAD - 20) / CELL_W);
    if (focus_path)
    {
        int x = PAD + 6 + slen(path) * CELL_W;
        if (x < BX - 10)
            wl_buf_fill_rect(surf.pixels, SURF_W, SURF_W, SURF_H,
                             x, 14 + WL_GLYPH_H + 1, 3, 3, COL_CURSOR);
    }

    button(BX, BY, BTN_W, 28, "Browse");
    button(BX + (BTN_W + BTN_GAP), BY, BTN_W, 28, "Load");
    button(BX + 2 * (BTN_W + BTN_GAP), BY, BTN_W, 28, "Save");
    button(BX + 3 * (BTN_W + BTN_GAP), BY, BTN_W, 28, "New");

    wl_buf_fill_rect(surf.pixels, SURF_W, SURF_W, SURF_H,
                     0, TOP - 2, SURF_W, 2, COL_DIM);

    int total = count_lines();
    int cl, cc;
    cursor_line_col(&cl, &cc);
    if (cl < top_line)
        top_line = cl;
    if (cl >= top_line + ROWS)
        top_line = cl - ROWS + 1;
    int max_top = total - ROWS;
    if (max_top < 0)
        max_top = 0;
    if (top_line > max_top)
        top_line = max_top;
    if (top_line < 0)
        top_line = 0;

    for (int r = 0; r < ROWS; r++)
    {
        int line = top_line + r;
        if (line >= total)
            break;
        int s, e;
        line_bounds(line, &s, &e);
        int y = TOP + r * CELL_H;
        int n = e - s;
        if (n > COLS)
            n = COLS;
        for (int c = 0; c < n; c++)
        {
            char ch = text[s + c];
            if (ch == '\r')
                continue;
            wl_buf_draw_char(surf.pixels, SURF_W, SURF_W, SURF_H,
                             PAD + c * CELL_W, y, ch, COL_FG);
        }
        if (line == cl && cc <= COLS)
            wl_buf_fill_rect(surf.pixels, SURF_W, SURF_W, SURF_H,
                             PAD + cc * CELL_W, y + WL_GLYPH_H + 1,
                             3, 3, COL_CURSOR);
    }

    if (total > ROWS)
    {
        int sx = SURF_W - 8;
        int sy = TOP;
        int sh = ROWS * CELL_H;
        wl_buf_fill_rect(surf.pixels, SURF_W, SURF_W, SURF_H,
                         sx, sy, 4, sh, COL_BAR);
        int th = (ROWS * sh) / total;
        if (th < 18)
            th = 18;
        int ty = sy + ((sh - th) * top_line) / (total - ROWS);
        wl_buf_fill_rect(surf.pixels, SURF_W, SURF_W, SURF_H,
                         sx, ty, 4, th, COL_BTN_HI);
    }

    wl_buf_fill_rect(surf.pixels, SURF_W, SURF_W, SURF_H,
                     0, SURF_H - STATUS_H, SURF_W, STATUS_H, COL_BAR);
    draw_char_line(PAD, SURF_H - STATUS_H + 4, status, COL_DIM,
                   (SURF_W - 2 * PAD) / CELL_W);

    wl_commit(&surf, 0, 0, SURF_W, SURF_H);
}

static bool inside(int mx, int my, int x, int y, int w, int h)
{
    return mx >= x && mx < x + w && my >= y && my < y + h;
}

static void handle_picker_event(const WlMsg *ev, bool *dirty)
{
    if (ev->opcode == WL_EVT_POINTER_BUTTON && ev->d)
    {
        int mx = ev->a, my = ev->b;
        if (inside(mx, my, SURF_W - 190, 6, 84, 26))
        {
            pick_select();
            *dirty = true;
        }
        else if (inside(mx, my, SURF_W - 100, 6, 84, 26))
        {
            picker = false;
            *dirty = true;
        }
        else if (my >= 48)
        {
            int idx = (my - 48) / 24;
            if (idx >= 0 && idx <= pick_n)
            {
                pick_sel = idx;
                pick_enter(idx);
                *dirty = true;
            }
        }
    }
    else if (ev->opcode == WL_EVT_RAWKEY && ev->b)
    {
        u8 k = (u8)ev->a;
        if (k == 0x52)
        {
            if (pick_sel > 0)
                pick_sel--;
            *dirty = true;
        }
        else if (k == 0x51)
        {
            if (pick_sel < pick_n)
                pick_sel++;
            *dirty = true;
        }
        else if (k == 0x28)
        {
            pick_enter(pick_sel);
            *dirty = true;
        }
        else if (k == 0x2A)
        {
            pick_enter(0);
            *dirty = true;
        }
        else if (k == 0x29)
        {
            picker = false;
            *dirty = true;
        }
    }
    else if (ev->opcode == WL_EVT_CLOSE)
    {
        wl_destroy_surface(&surf);
        exit(0);
    }
}

void _start(void)
{
    if (!wl_create_surface(&surf, 1, SURF_W, SURF_H, "Notes"))
        exit(1);

    do_load();
    if (len == 0)
        set_status("Type to edit; Save writes the file.");
    render();

    while (1)
    {
        WlMsg ev;
        bool dirty = false;
        while (wl_poll_event(&ev))
        {
            if (picker)
            {
                handle_picker_event(&ev, &dirty);
                continue;
            }

            if (ev.opcode == WL_EVT_POINTER_BUTTON && ev.d)
            {
                int mx = ev.a, my = ev.b;
                if (my < TOP)
                {
                    if (inside(mx, my, BX, BY, BTN_W, 28))
                    {
                        open_picker();
                        dirty = true;
                    }
                    else if (inside(mx, my, BX + BTN_W + BTN_GAP, BY, BTN_W, 28))
                    {
                        do_load();
                        dirty = true;
                    }
                    else if (inside(mx, my, BX + 2 * (BTN_W + BTN_GAP), BY, BTN_W, 28))
                    {
                        do_save();
                        dirty = true;
                    }
                    else if (inside(mx, my, BX + 3 * (BTN_W + BTN_GAP), BY, BTN_W, 28))
                    {
                        do_new();
                        dirty = true;
                    }
                    else if (mx >= PAD && mx < BX - 4)
                    {
                        focus_path = true;
                        dirty = true;
                    }
                }
                else if (my >= TOP && my < SURF_H - STATUS_H)
                {
                    focus_path = false;
                    int line = top_line + (my - TOP) / CELL_H;
                    int col = (mx - PAD) / CELL_W;
                    set_cursor(line, col);
                    dirty = true;
                }
            }
            else if (ev.opcode == WL_EVT_KEY)
            {
                char ch = (char)ev.a;
                if (focus_path)
                {
                    int n = slen(path);
                    if (ch == '\r' || ch == '\n')
                    {
                        do_load();
                    }
                    else if (ch == '\b' || ch == 0x7F)
                    {
                        if (n > 0)
                            path[n - 1] = 0;
                    }
                    else if (ch >= 0x20 && ch <= 0x7E && n < PATH_MAX - 1)
                    {
                        path[n] = ch;
                        path[n + 1] = 0;
                    }
                    dirty = true;
                }
                else
                {
                    if (ch == '\r' || ch == '\n')
                        insert_char('\n');
                    else if (ch == '\b' || ch == 0x7F)
                        delete_before();
                    else if (ch >= 0x20 && ch <= 0x7E)
                        insert_char(ch);
                    dirty = true;
                }
            }
            else if (ev.opcode == WL_EVT_RAWKEY && ev.b)
            {
                u8 k = (u8)ev.a;
                if (focus_path)
                {
                    dirty = true;
                    continue;
                }

                int cl, cc;
                cursor_line_col(&cl, &cc);
                if (k == 0x52) // Up
                    set_cursor(cl - 1, cc);
                else if (k == 0x51) // Down
                    set_cursor(cl + 1, cc);
                else if (k == 0x50) // Left
                {
                    if (cur > 0)
                        cur--;
                }
                else if (k == 0x4F) // Right
                {
                    if (cur < len)
                        cur++;
                }
                else if (k == 0x4A) // Home
                    set_cursor(cl, 0);
                else if (k == 0x4D) // End
                {
                    int s, e;
                    line_bounds(cl, &s, &e);
                    cur = e;
                }
                else if (k == 0x4C) // Delete
                    delete_at();
                else if (k == 0x4B) // PageUp
                    set_cursor(cl - (ROWS - 1), 0);
                else if (k == 0x4E) // PageDown
                    set_cursor(cl + (ROWS - 1), 0);
                dirty = true;
            }
            else if (ev.opcode == WL_EVT_CLOSE)
            {
                wl_destroy_surface(&surf);
                exit(0);
            }
        }

        if (dirty)
        {
            if (picker)
                render_picker();
            else
                render();
        }
        yield();
    }
}
