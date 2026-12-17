// src/usr/desktop.c
#include "os_lib.h"

#define FONT_SCALE 3
#define GLYPH_W (5 * FONT_SCALE) // 15 px
#define GLYPH_H (7 * FONT_SCALE) // 21 px

#define PANEL_H 34
#define TITLE_H 32
#define BORDER_W 1

#define CUR_W 12
#define CUR_H 16

#define PAINT_W 340
#define PAINT_H 240

#define TERM_COLS 34
#define TERM_ROWS 14
#define CELL_W (GLYPH_W + 3) // 18 px
#define CELL_H (GLYPH_H + 5) // 26 px
#define TERM_W (TERM_COLS * CELL_W + 12)
#define TERM_H (TERM_ROWS * CELL_H + 12)

// Raspberry Pi OS inspired palette (ARGB8888)
#define COL_WALLPAPER 0xFF1B263B
#define COL_PANEL_BG 0xFF0F172A
#define COL_PANEL_ACC 0xFFC51A4A // Raspberry accent
#define COL_BTN_BG 0xFF1E293B
#define COL_BTN_BORDER 0xFF475569
#define COL_WIN_BORDER 0xFF475569
#define COL_TITLE_ACT 0xFF2563EB
#define COL_TITLE_INACT 0xFF334155
#define COL_TEXT_LIGHT 0xFFF8FAFC
#define COL_TEXT_DIM 0xFF94A3B8
#define COL_TERM_BG 0xFF0B1120
#define COL_TERM_FG 0xFF38BDF8
#define COL_CANVAS_BG 0xFFFFFFFF

typedef struct
{
    int x0, y0, x1, y1;
    bool valid;
} DirtyRect;

typedef enum
{
    WIN_PAINT = 0,
    WIN_TERM = 1,
} WinKind;

typedef struct
{
    WinKind kind;
    int x, y, w, h;
    const char *title;
} Window;

static FbInfo fb;
static u8 *frontbuf;
static u8 *backbuf;
static DirtyRect dirty;

static u32 cursor_save[CUR_H][CUR_W];
static bool cursor_saved = false;
static int cur_saved_x = 0;
static int cur_saved_y = 0;

static u32 paint_canvas[PAINT_H][PAINT_W];
static u32 brush_color = 0xFFDC2626;

static char term_grid[TERM_ROWS][TERM_COLS];
static int term_r = 0;
static int term_c = 0;

static Window wins[2];
static int num_wins = 2;
static int dragging_idx = -1;
static int drag_off_x = 0;
static int drag_off_y = 0;

// 12x16 arrow pointer: 0 = transparent, 1 = dark outline, 2 = white interior
static const u8 cursor_sprite[CUR_H][CUR_W] = {
    {1, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0},
    {1, 1, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0},
    {1, 2, 1, 0, 0, 0, 0, 0, 0, 0, 0, 0},
    {1, 2, 2, 1, 0, 0, 0, 0, 0, 0, 0, 0},
    {1, 2, 2, 2, 1, 0, 0, 0, 0, 0, 0, 0},
    {1, 2, 2, 2, 2, 1, 0, 0, 0, 0, 0, 0},
    {1, 2, 2, 2, 2, 2, 1, 0, 0, 0, 0, 0},
    {1, 2, 2, 2, 2, 2, 2, 1, 0, 0, 0, 0},
    {1, 2, 2, 2, 2, 2, 2, 2, 1, 0, 0, 0},
    {1, 2, 2, 2, 2, 2, 2, 2, 2, 1, 0, 0},
    {1, 2, 2, 2, 2, 2, 1, 1, 1, 1, 1, 0},
    {1, 2, 2, 1, 2, 2, 1, 0, 0, 0, 0, 0},
    {1, 2, 1, 0, 1, 2, 2, 1, 0, 0, 0, 0},
    {1, 1, 0, 0, 1, 2, 2, 1, 0, 0, 0, 0},
    {0, 0, 0, 0, 0, 1, 2, 2, 1, 0, 0, 0},
    {0, 0, 0, 0, 0, 0, 1, 1, 0, 0, 0, 0},
};

static void get_glyph_rows(char ch, u8 out[7])
{
    static const u8 unknown[7] = {0x1F, 0x11, 0x11, 0x11, 0x11, 0x11, 0x1F};
    for (int i = 0; i < 7; i++)
        out[i] = unknown[i];

    const u8 *src = 0;
    static const u8 sp[7] = {0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00};
    static const u8 colon[7] = {0x00, 0x04, 0x04, 0x00, 0x04, 0x04, 0x00};
    static const u8 dot[7] = {0x00, 0x00, 0x00, 0x00, 0x00, 0x0C, 0x0C};
    static const u8 dash[7] = {0x00, 0x00, 0x00, 0x1F, 0x00, 0x00, 0x00};
    static const u8 slash[7] = {0x01, 0x02, 0x02, 0x04, 0x08, 0x08, 0x10};
    static const u8 lparen[7] = {0x02, 0x04, 0x08, 0x08, 0x08, 0x04, 0x02};
    static const u8 rparen[7] = {0x08, 0x04, 0x02, 0x02, 0x02, 0x04, 0x08};
    static const u8 gt[7] = {0x10, 0x08, 0x04, 0x02, 0x04, 0x08, 0x10};
    static const u8 lt[7] = {0x02, 0x04, 0x08, 0x10, 0x08, 0x04, 0x02};
    static const u8 dollar[7] = {0x04, 0x0F, 0x14, 0x0E, 0x05, 0x1E, 0x04};
    static const u8 under[7] = {0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x1F};

    static const u8 digits[10][7] = {
        {0x0E, 0x11, 0x13, 0x15, 0x19, 0x11, 0x0E}, // 0
        {0x04, 0x0C, 0x04, 0x04, 0x04, 0x04, 0x0E}, // 1
        {0x0E, 0x11, 0x01, 0x02, 0x04, 0x08, 0x1F}, // 2
        {0x1F, 0x02, 0x04, 0x02, 0x01, 0x11, 0x0E}, // 3
        {0x02, 0x06, 0x0A, 0x12, 0x1F, 0x02, 0x02}, // 4
        {0x1F, 0x10, 0x1E, 0x01, 0x01, 0x11, 0x0E}, // 5
        {0x06, 0x08, 0x10, 0x1E, 0x11, 0x11, 0x0E}, // 6
        {0x1F, 0x01, 0x02, 0x04, 0x08, 0x08, 0x08}, // 7
        {0x0E, 0x11, 0x11, 0x0E, 0x11, 0x11, 0x0E}, // 8
        {0x0E, 0x11, 0x11, 0x0F, 0x01, 0x02, 0x0C}, // 9
    };

    static const u8 upper[26][7] = {
        {0x0E, 0x11, 0x11, 0x1F, 0x11, 0x11, 0x11}, // A
        {0x1E, 0x11, 0x11, 0x1E, 0x11, 0x11, 0x1E}, // B
        {0x0E, 0x11, 0x10, 0x10, 0x10, 0x11, 0x0E}, // C
        {0x1C, 0x12, 0x11, 0x11, 0x11, 0x12, 0x1C}, // D
        {0x1F, 0x10, 0x10, 0x1E, 0x10, 0x10, 0x1F}, // E
        {0x1F, 0x10, 0x10, 0x1E, 0x10, 0x10, 0x10}, // F
        {0x0E, 0x11, 0x10, 0x17, 0x11, 0x11, 0x0F}, // G
        {0x11, 0x11, 0x11, 0x1F, 0x11, 0x11, 0x11}, // H
        {0x0E, 0x04, 0x04, 0x04, 0x04, 0x04, 0x0E}, // I
        {0x07, 0x02, 0x02, 0x02, 0x02, 0x12, 0x0C}, // J
        {0x11, 0x12, 0x14, 0x18, 0x14, 0x12, 0x11}, // K
        {0x10, 0x10, 0x10, 0x10, 0x10, 0x10, 0x1F}, // L
        {0x11, 0x1B, 0x15, 0x15, 0x11, 0x11, 0x11}, // M
        {0x11, 0x11, 0x19, 0x15, 0x13, 0x11, 0x11}, // N
        {0x0E, 0x11, 0x11, 0x11, 0x11, 0x11, 0x0E}, // O
        {0x1E, 0x11, 0x11, 0x1E, 0x10, 0x10, 0x10}, // P
        {0x0E, 0x11, 0x11, 0x11, 0x15, 0x12, 0x0D}, // Q
        {0x1E, 0x11, 0x11, 0x1E, 0x14, 0x12, 0x11}, // R
        {0x0F, 0x10, 0x10, 0x0E, 0x01, 0x01, 0x1E}, // S
        {0x1F, 0x04, 0x04, 0x04, 0x04, 0x04, 0x04}, // T
        {0x11, 0x11, 0x11, 0x11, 0x11, 0x11, 0x0E}, // U
        {0x11, 0x11, 0x11, 0x11, 0x11, 0x0A, 0x04}, // V
        {0x11, 0x11, 0x11, 0x15, 0x15, 0x1B, 0x11}, // W
        {0x11, 0x11, 0x0A, 0x04, 0x0A, 0x11, 0x11}, // X
        {0x11, 0x11, 0x0A, 0x04, 0x04, 0x04, 0x04}, // Y
        {0x1F, 0x01, 0x02, 0x04, 0x08, 0x10, 0x1F}, // Z
    };

    static const u8 lower[26][7] = {
        {0x00, 0x00, 0x0E, 0x01, 0x0F, 0x11, 0x0F}, // a
        {0x10, 0x10, 0x16, 0x19, 0x11, 0x11, 0x1E}, // b
        {0x00, 0x00, 0x0E, 0x10, 0x10, 0x11, 0x0E}, // c
        {0x01, 0x01, 0x0D, 0x13, 0x11, 0x11, 0x0F}, // d
        {0x00, 0x00, 0x0E, 0x11, 0x1F, 0x10, 0x0E}, // e
        {0x06, 0x09, 0x08, 0x1C, 0x08, 0x08, 0x08}, // f
        {0x00, 0x00, 0x0F, 0x11, 0x0F, 0x01, 0x0E}, // g
        {0x10, 0x10, 0x16, 0x19, 0x11, 0x11, 0x11}, // h
        {0x04, 0x00, 0x0C, 0x04, 0x04, 0x04, 0x0E}, // i
        {0x02, 0x00, 0x06, 0x02, 0x02, 0x12, 0x0C}, // j
        {0x10, 0x10, 0x12, 0x14, 0x18, 0x14, 0x12}, // k
        {0x0C, 0x04, 0x04, 0x04, 0x04, 0x04, 0x0E}, // l
        {0x00, 0x00, 0x1A, 0x15, 0x15, 0x11, 0x11}, // m
        {0x00, 0x00, 0x16, 0x19, 0x11, 0x11, 0x11}, // n
        {0x00, 0x00, 0x0E, 0x11, 0x11, 0x11, 0x0E}, // o
        {0x00, 0x00, 0x1E, 0x11, 0x1E, 0x10, 0x10}, // p
        {0x00, 0x00, 0x0F, 0x11, 0x0F, 0x01, 0x01}, // q
        {0x00, 0x00, 0x16, 0x19, 0x10, 0x10, 0x10}, // r
        {0x00, 0x00, 0x0E, 0x10, 0x0E, 0x01, 0x1E}, // s
        {0x08, 0x08, 0x1C, 0x08, 0x08, 0x09, 0x06}, // t
        {0x00, 0x00, 0x11, 0x11, 0x11, 0x13, 0x0D}, // u
        {0x00, 0x00, 0x11, 0x11, 0x11, 0x0A, 0x04}, // v
        {0x00, 0x00, 0x11, 0x11, 0x15, 0x15, 0x0A}, // w
        {0x00, 0x00, 0x11, 0x0A, 0x04, 0x0A, 0x11}, // x
        {0x00, 0x00, 0x11, 0x11, 0x0F, 0x01, 0x0E}, // y
        {0x00, 0x00, 0x1F, 0x02, 0x04, 0x08, 0x1F}, // z
    };

    if (ch >= 'A' && ch <= 'Z')
        src = upper[ch - 'A'];
    else if (ch >= 'a' && ch <= 'z')
        src = lower[ch - 'a'];
    else if (ch >= '0' && ch <= '9')
        src = digits[ch - '0'];
    else if (ch == ' ')
        src = sp;
    else if (ch == ':')
        src = colon;
    else if (ch == '.')
        src = dot;
    else if (ch == '-')
        src = dash;
    else if (ch == '/')
        src = slash;
    else if (ch == '(')
        src = lparen;
    else if (ch == ')')
        src = rparen;
    else if (ch == '>')
        src = gt;
    else if (ch == '<')
        src = lt;
    else if (ch == '$')
        src = dollar;
    else if (ch == '_')
        src = under;

    if (src)
    {
        for (int i = 0; i < 7; i++)
            out[i] = src[i];
    }
}

static void damage_add(int x0, int y0, int x1, int y1)
{
    if (x0 < 0)
        x0 = 0;
    if (y0 < 0)
        y0 = 0;
    if (x1 > (int)fb.width)
        x1 = (int)fb.width;
    if (y1 > (int)fb.height)
        y1 = (int)fb.height;
    if (x0 >= x1 || y0 >= y1)
        return;

    if (!dirty.valid)
    {
        dirty.x0 = x0;
        dirty.y0 = y0;
        dirty.x1 = x1;
        dirty.y1 = y1;
        dirty.valid = true;
        return;
    }
    if (x0 < dirty.x0)
        dirty.x0 = x0;
    if (y0 < dirty.y0)
        dirty.y0 = y0;
    if (x1 > dirty.x1)
        dirty.x1 = x1;
    if (y1 > dirty.y1)
        dirty.y1 = y1;
}

static void compositor_commit(void)
{
    if (!dirty.valid)
        return;

    for (int y = dirty.y0; y < dirty.y1; y++)
    {
        u32 *dst = (u32 *)(frontbuf + (u32)y * fb.pitch);
        const u32 *src = (const u32 *)(backbuf + (u32)y * fb.pitch);
        for (int x = dirty.x0; x < dirty.x1; x++)
        {
            dst[x] = src[x];
        }
    }
    dirty.valid = false;
}

static void back_fill_rect(int x0, int y0, int w, int h, u32 color)
{
    int x1 = x0 + w;
    int y1 = y0 + h;
    if (x0 < 0)
        x0 = 0;
    if (y0 < 0)
        y0 = 0;
    if (x1 > (int)fb.width)
        x1 = (int)fb.width;
    if (y1 > (int)fb.height)
        y1 = (int)fb.height;
    if (x0 >= x1 || y0 >= y1)
        return;

    for (int y = y0; y < y1; y++)
    {
        u32 *row = (u32 *)(backbuf + (u32)y * fb.pitch);
        for (int x = x0; x < x1; x++)
        {
            row[x] = color;
        }
    }
    damage_add(x0, y0, x1, y1);
}

static void back_draw_char(int x0, int y0, char ch, u32 fg, u32 bg, bool opaque)
{
    u8 rows[7];
    get_glyph_rows(ch, rows);

    for (int r = 0; r < 7; r++)
    {
        for (int c = 0; c < 5; c++)
        {
            bool on = ((rows[r] >> (4 - c)) & 1U) != 0;
            if (!on && !opaque)
                continue;

            u32 col = on ? fg : bg;
            int bx = x0 + c * FONT_SCALE;
            int by = y0 + r * FONT_SCALE;

            for (int dy = 0; dy < FONT_SCALE; dy++)
            {
                int py = by + dy;
                if (py < 0 || py >= (int)fb.height)
                    continue;
                u32 *row = (u32 *)(backbuf + (u32)py * fb.pitch);
                for (int dx = 0; dx < FONT_SCALE; dx++)
                {
                    int px = bx + dx;
                    if (px >= 0 && px < (int)fb.width)
                        row[px] = col;
                }
            }
        }
    }
    damage_add(x0, y0, x0 + GLYPH_W, y0 + GLYPH_H);
}

static void back_draw_str(int x, int y, const char *s, u32 fg)
{
    for (int i = 0; s[i]; i++)
    {
        back_draw_char(x + i * (GLYPH_W + 3), y, s[i], fg, 0, false);
    }
}

static void cursor_restore(void)
{
    if (!cursor_saved)
        return;

    for (int r = 0; r < CUR_H; r++)
    {
        int py = cur_saved_y + r;
        if (py < 0 || py >= (int)fb.height)
            continue;
        u32 *row = (u32 *)(backbuf + (u32)py * fb.pitch);
        for (int c = 0; c < CUR_W; c++)
        {
            int px = cur_saved_x + c;
            if (px < 0 || px >= (int)fb.width)
                continue;
            row[px] = cursor_save[r][c];
        }
    }
    damage_add(cur_saved_x, cur_saved_y, cur_saved_x + CUR_W, cur_saved_y + CUR_H);
    cursor_saved = false;
}

static void cursor_save_and_draw(int mx, int my)
{
    for (int r = 0; r < CUR_H; r++)
    {
        int py = my + r;
        u32 *row = (py >= 0 && py < (int)fb.height)
                       ? (u32 *)(backbuf + (u32)py * fb.pitch)
                       : 0;
        for (int c = 0; c < CUR_W; c++)
        {
            int px = mx + c;
            if (!row || px < 0 || px >= (int)fb.width)
                continue;
            cursor_save[r][c] = row[px];
            u8 p = cursor_sprite[r][c];
            if (p == 1)
                row[px] = 0xFF0F172A;
            else if (p == 2)
                row[px] = 0xFFFFFFFF;
        }
    }
    cur_saved_x = mx;
    cur_saved_y = my;
    cursor_saved = true;
    damage_add(mx, my, mx + CUR_W, my + CUR_H);
}

static void term_clear(void)
{
    for (int r = 0; r < TERM_ROWS; r++)
    {
        for (int c = 0; c < TERM_COLS; c++)
            term_grid[r][c] = ' ';
    }
    term_r = 0;
    term_c = 0;
}

static void term_scroll(void)
{
    for (int r = 1; r < TERM_ROWS; r++)
    {
        for (int c = 0; c < TERM_COLS; c++)
            term_grid[r - 1][c] = term_grid[r][c];
    }
    for (int c = 0; c < TERM_COLS; c++)
        term_grid[TERM_ROWS - 1][c] = ' ';
    term_r = TERM_ROWS - 1;
}

static void term_putc(char ch)
{
    if (ch == '\r')
    {
        term_c = 0;
        return;
    }
    if (ch == '\n')
    {
        term_c = 0;
        term_r++;
        if (term_r >= TERM_ROWS)
            term_scroll();
        return;
    }
    if (ch == '\b' || ch == 0x7F)
    {
        if (term_c > 0)
        {
            term_c--;
            term_grid[term_r][term_c] = ' ';
        }
        return;
    }
    if (ch >= 0x20 && ch <= 0x7E)
    {
        term_grid[term_r][term_c++] = ch;
        if (term_c >= TERM_COLS)
        {
            term_c = 0;
            term_r++;
            if (term_r >= TERM_ROWS)
                term_scroll();
        }
    }
}

static void paint_clear(void)
{
    for (int y = 0; y < PAINT_H; y++)
    {
        for (int x = 0; x < PAINT_W; x++)
            paint_canvas[y][x] = COL_CANVAS_BG;
    }
}

static void paint_dab(int cx, int cy, u32 color)
{
    for (int dy = -2; dy <= 2; dy++)
    {
        for (int dx = -2; dx <= 2; dx++)
        {
            int px = cx + dx;
            int py = cy + dy;
            if (px >= 0 && px < PAINT_W && py >= 0 && py < PAINT_H)
                paint_canvas[py][px] = color;
        }
    }
}

static void draw_top_panel(u64 uptime_ms)
{
    back_fill_rect(0, 0, (int)fb.width, PANEL_H, COL_PANEL_BG);
    back_fill_rect(0, PANEL_H - 1, (int)fb.width, 1, COL_BTN_BORDER);

    // Raspberry Pi OS style Menu badge (6 chars * 18px = 108px)
    back_fill_rect(6, 4, 116, 26, COL_PANEL_ACC);
    back_draw_str(12, 7, "RPi OS", COL_TEXT_LIGHT);

    // Active window title pill
    const Window *top = &wins[num_wins - 1];
    back_fill_rect(130, 4, 320, 26, COL_BTN_BG);
    back_draw_str(138, 7, top->title, COL_TEXT_LIGHT);

    // Save BMP button on right (8 chars * 18px = 144px)
    int bx = (int)fb.width - 162;
    back_fill_rect(bx, 4, 156, 26, COL_BTN_BG);
    back_draw_str(bx + 8, 7, "Save BMP", COL_TERM_FG);

    // Uptime readout (seconds)
    u32 sec = (u32)(uptime_ms / 1000ULL);
    char up[16];
    up[0] = 'U';
    up[1] = 'p';
    up[2] = ':';
    int pos = 3;
    char tmp[12];
    int ti = 0;
    if (sec == 0)
        tmp[ti++] = '0';
    while (sec > 0 && ti < 10)
    {
        tmp[ti++] = (char)('0' + (sec % 10));
        sec /= 10;
    }
    while (ti > 0)
        up[pos++] = tmp[--ti];
    up[pos++] = 's';
    up[pos] = '\0';
    back_draw_str(bx - 135, 7, up, COL_TEXT_DIM);
}

static void draw_window(const Window *w, bool focused)
{
    // Outer frame + title bar
    back_fill_rect(w->x - BORDER_W, w->y - BORDER_W,
                   w->w + 2 * BORDER_W, w->h + 2 * BORDER_W, COL_WIN_BORDER);
    back_fill_rect(w->x, w->y, w->w, TITLE_H,
                   focused ? COL_TITLE_ACT : COL_TITLE_INACT);
    back_draw_str(w->x + 8, w->y + 6, w->title, COL_TEXT_LIGHT);

    // Clear button on right of title bar (5 chars * 18px = 90px)
    back_fill_rect(w->x + w->w - 102, w->y + 4, 96, 24, COL_BTN_BG);
    back_draw_str(w->x + w->w - 98, w->y + 6, "Clear", COL_TEXT_LIGHT);

    int cx0 = w->x;
    int cy0 = w->y + TITLE_H;

    if (w->kind == WIN_PAINT)
    {
        for (int py = 0; py < PAINT_H; py++)
        {
            int sy = cy0 + py;
            if (sy < PANEL_H || sy >= (int)fb.height)
                continue;
            u32 *dst = (u32 *)(backbuf + (u32)sy * fb.pitch);
            for (int px = 0; px < PAINT_W; px++)
            {
                int sx = cx0 + px;
                if (sx >= 0 && sx < (int)fb.width)
                    dst[sx] = paint_canvas[py][px];
            }
        }
        damage_add(cx0, cy0, cx0 + PAINT_W, cy0 + PAINT_H);
    }
    else if (w->kind == WIN_TERM)
    {
        back_fill_rect(cx0, cy0, w->w, w->h - TITLE_H, COL_TERM_BG);
        for (int r = 0; r < TERM_ROWS; r++)
        {
            for (int c = 0; c < TERM_COLS; c++)
            {
                int gx = cx0 + 6 + c * CELL_W;
                int gy = cy0 + 6 + r * CELL_H;
                char ch = term_grid[r][c];
                if (ch != ' ')
                    back_draw_char(gx, gy, ch, COL_TERM_FG, COL_TERM_BG, false);
                if (focused && r == term_r && c == term_c)
                    back_fill_rect(gx, gy + GLYPH_H + 1, GLYPH_W, 3, COL_TEXT_LIGHT);
            }
        }
    }
}

static void render_scene(u64 uptime_ms)
{
    back_fill_rect(0, PANEL_H, (int)fb.width, (int)fb.height - PANEL_H, COL_WALLPAPER);
    for (int i = 0; i < num_wins; i++)
    {
        draw_window(&wins[i], i == num_wins - 1);
    }
    draw_top_panel(uptime_ms);
}

static void export_bmp(const char *filename)
{
    int fd = open(filename, O_WRONLY | O_CREAT | O_TRUNC);
    if (fd < 0)
        return;

    u32 w = fb.width;
    u32 h = fb.height;
    u32 row_bytes = (w * 3 + 3) & ~3U;
    u32 pixel_bytes = row_bytes * h;
    u32 file_size = 54 + pixel_bytes;

    u8 hdr[54];
    for (int i = 0; i < 54; i++)
        hdr[i] = 0;

    hdr[0] = 'B';
    hdr[1] = 'M';
    hdr[2] = (u8)(file_size);
    hdr[3] = (u8)(file_size >> 8);
    hdr[4] = (u8)(file_size >> 16);
    hdr[5] = (u8)(file_size >> 24);
    hdr[10] = 54;
    hdr[14] = 40;
    hdr[18] = (u8)(w);
    hdr[19] = (u8)(w >> 8);
    hdr[20] = (u8)(w >> 16);
    hdr[21] = (u8)(w >> 24);
    hdr[22] = (u8)(h);
    hdr[23] = (u8)(h >> 8);
    hdr[24] = (u8)(h >> 16);
    hdr[25] = (u8)(h >> 24);
    hdr[26] = 1;
    hdr[28] = 24;
    hdr[34] = (u8)(pixel_bytes);
    hdr[35] = (u8)(pixel_bytes >> 8);
    hdr[36] = (u8)(pixel_bytes >> 16);
    hdr[37] = (u8)(pixel_bytes >> 24);

    write(fd, hdr, 54);

    // Write bottom-up 24-bit BGR scanlines from cached backbuf (never frontbuf)
    static u8 line_buf[1920 * 3 + 4];
    if (row_bytes <= sizeof(line_buf))
    {
        for (int y = (int)h - 1; y >= 0; y--)
        {
            const u32 *src = (const u32 *)(backbuf + (u32)y * fb.pitch);
            for (u32 x = 0; x < w; x++)
            {
                u32 argb = src[x];
                line_buf[x * 3 + 0] = (u8)(argb & 0xFFU);         // B
                line_buf[x * 3 + 1] = (u8)((argb >> 8) & 0xFFU);  // G
                line_buf[x * 3 + 2] = (u8)((argb >> 16) & 0xFFU); // R
            }
            for (u32 p = w * 3; p < row_bytes; p++)
                line_buf[p] = 0;
            write(fd, line_buf, row_bytes);
        }
    }
    close(fd);
}

static void focus_window(int idx)
{
    if (idx < 0 || idx >= num_wins - 1)
        return;
    Window sel = wins[idx];
    for (int i = idx; i < num_wins - 1; i++)
        wins[i] = wins[i + 1];
    wins[num_wins - 1] = sel;
}

void _start(void)
{
    int fbfd = open("/dev/fb0", O_RDONLY);
    if (fbfd < 0 || fb_info(&fb) < 0)
    {
        printf("desktop: /dev/fb0 unavailable\n");
        exit(1);
    }

    u32 fb_bytes = fb.pitch * fb.height;
    frontbuf = (u8 *)mmap(0, fb.size ? fb.size : fb_bytes, PROT_READ | PROT_WRITE, MAP_SHARED, fbfd, 0);
    backbuf = (u8 *)sbrk((int)fb_bytes);
    if (frontbuf == (u8 *)-1 || backbuf == (u8 *)-1)
    {
        printf("desktop: buffer allocation failed\n");
        exit(1);
    }

    // Spawn embedded sh.elf connected via bidirectional pipes
    int to_sh[2], from_sh[2];
    if (pipe(to_sh) < 0 || pipe2(from_sh, O_NONBLOCK) < 0)
    {
        printf("desktop: pipe setup failed\n");
        exit(1);
    }

    int pid = fork();
    if (pid == 0)
    {
        dup2(to_sh[0], 0);
        dup2(from_sh[1], 1);
        dup2(from_sh[1], 2);
        close(to_sh[0]);
        close(to_sh[1]);
        close(from_sh[0]);
        close(from_sh[1]);
        const char *argv[] = {"sh.elf", 0};
        exec("sh.elf", argv);
        exit(1);
    }
    close(to_sh[0]);
    close(from_sh[1]);

    paint_clear();
    term_clear();

    wins[0] = (Window){WIN_PAINT, 24, 52, PAINT_W, PAINT_H + TITLE_H, "Paint Canvas"};
    wins[1] = (Window){WIN_TERM, 140, 110, TERM_W, TERM_H + TITLE_H, "Pi Terminal (sh)"};

    int mfd = open("/dev/mouse0", O_RDONLY | O_NONBLOCK);
    int kfd = open("/dev/console", O_RDONLY | O_NONBLOCK);

    int mx = (int)fb.width / 2;
    int my = (int)fb.height / 2;
    u8 prev_buttons = 0;
    u64 last_sec = 999999;
    bool need_repaint = true;

    while (1)
    {
        SysInfo si;
        u64 up_ms = (sysinfo(&si) == 0) ? si.uptime : 0;
        if (up_ms / 1000ULL != last_sec)
        {
            last_sec = up_ms / 1000ULL;
            need_repaint = true;
        }

        // 1. Drain sh.elf stdout/stderr into Terminal grid
        char sbuf[128];
        i64 sn;
        while ((sn = read(from_sh[0], sbuf, sizeof(sbuf))) > 0)
        {
            for (i64 i = 0; i < sn; i++)
                term_putc(sbuf[i]);
            need_repaint = true;
        }

        // 2. Drain keyboard input (USB HID + UART0)
        char kc;
        while (kfd >= 0 && read(kfd, &kc, 1) == 1)
        {
            if (kc == 0x11) // Ctrl+Q exits desktop
                goto cleanup;
            if (kc == 0x13) // Ctrl+S saves SCREEN.BMP
            {
                cursor_restore();
                export_bmp("SCREEN.BMP");
                cursor_save_and_draw(mx, my);
                compositor_commit();
                continue;
            }
            if (wins[num_wins - 1].kind == WIN_TERM)
            {
                write(to_sh[1], &kc, 1);
            }
        }

        // 3. Drain USB mouse events
        MouseEvent ev;
        bool mouse_moved = false;
        while (mfd >= 0 && read(mfd, &ev, sizeof(ev)) == sizeof(ev))
        {
            mx += ev.dx;
            my += ev.dy;
            if (mx < 0)
                mx = 0;
            if (my < 0)
                my = 0;
            if (mx >= (int)fb.width)
                mx = (int)fb.width - 1;
            if (my >= (int)fb.height)
                my = (int)fb.height - 1;
            mouse_moved = true;

            bool left_down = (ev.buttons & 0x01) != 0;
            bool left_pressed = left_down && !(prev_buttons & 0x01);
            bool right_pressed = ((ev.buttons & 0x02) != 0) && !(prev_buttons & 0x02);

            if (right_pressed)
            {
                brush_color = (brush_color == 0xFFDC2626) ? 0xFF0284C7 : 0xFFDC2626;
            }

            if (left_pressed)
            {
                // Top panel Save BMP button hit-test
                if (my < PANEL_H && mx >= (int)fb.width - 162 && mx < (int)fb.width - 6)
                {
                    cursor_restore();
                    export_bmp("SCREEN.BMP");
                    need_repaint = true;
                }
                else
                {
                    // Top-to-bottom window hit-test
                    for (int i = num_wins - 1; i >= 0; i--)
                    {
                        Window *w = &wins[i];
                        if (mx >= w->x && mx < w->x + w->w && my >= w->y && my < w->y + w->h)
                        {
                            focus_window(i);
                            w = &wins[num_wins - 1];
                            need_repaint = true;

                            // Clear button in title bar
                            if (my < w->y + TITLE_H && mx >= w->x + w->w - 102)
                            {
                                if (w->kind == WIN_PAINT)
                                    paint_clear();
                                else
                                    term_clear();
                            }
                            else if (my < w->y + TITLE_H)
                            {
                                dragging_idx = num_wins - 1;
                                drag_off_x = mx - w->x;
                                drag_off_y = my - w->y;
                            }
                            break;
                        }
                    }
                }
            }

            if (!left_down)
                dragging_idx = -1;

            if (dragging_idx >= 0)
            {
                Window *dw = &wins[dragging_idx];
                dw->x = mx - drag_off_x;
                dw->y = my - drag_off_y;
                if (dw->y < PANEL_H)
                    dw->y = PANEL_H;
                need_repaint = true;
            }
            else if (left_down && wins[num_wins - 1].kind == WIN_PAINT)
            {
                Window *pw = &wins[num_wins - 1];
                int cx = mx - pw->x;
                int cy = my - (pw->y + TITLE_H);
                if (cx >= 0 && cx < PAINT_W && cy >= 0 && cy < PAINT_H)
                {
                    paint_dab(cx, cy, brush_color);
                    need_repaint = true;
                }
            }

            prev_buttons = ev.buttons;
        }

        if (need_repaint)
        {
            cursor_restore();
            render_scene(up_ms);
            cursor_save_and_draw(mx, my);
            compositor_commit();
            need_repaint = false;
        }
        else if (mouse_moved)
        {
            cursor_restore();
            cursor_save_and_draw(mx, my);
            compositor_commit();
        }
    }

cleanup:
    close(to_sh[1]);
    close(from_sh[0]);
    if (kfd >= 0)
        close(kfd);
    if (mfd >= 0)
        close(mfd);
    close(fbfd);
    exit(0);
}