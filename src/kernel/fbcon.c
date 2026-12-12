#include "fbcon.h"
#include "fb.h"
#include "font5x7.h"

#define FBCON_SCALE 2
#define FBCON_CELL_W (6 * FBCON_SCALE)
#define FBCON_CELL_H (8 * FBCON_SCALE)
#define FBCON_MARGIN 4

static int fbcon_x;
static int fbcon_y;
static bool fbcon_on;

void fbcon_init(void)
{
    const Framebuffer *fb = fb_get_info();
    if (!fb || !fb->addr)
        return;

    fb_clear(0xFF000000);
    fbcon_x = FBCON_MARGIN;
    fbcon_y = FBCON_MARGIN;
    fbcon_on = true;
}

void fbcon_disable(void)
{
    fbcon_on = false;
}

static void fbcon_draw_glyph(char ch, int x, int y)
{
    u8 rows[7];
    wl_get_glyph_rows(ch, rows);

    for (int r = 0; r < 7; r++)
    {
        for (int c = 0; c < 5; c++)
        {
            if (rows[r] & (1U << (4 - c)))
            {
                fb_fill_rect(x + c * FBCON_SCALE, y + r * FBCON_SCALE,
                             FBCON_SCALE, FBCON_SCALE, 0xFFFFFFFF);
            }
        }
    }
}

void fbcon_putc(char ch)
{
    if (!fbcon_on)
        return;

    const Framebuffer *fb = fb_get_info();
    if (!fb || !fb->addr)
        return;

    if (ch == '\r')
    {
        fbcon_x = FBCON_MARGIN;
        return;
    }

    if (ch == '\n')
    {
        fbcon_x = FBCON_MARGIN;
        fbcon_y += FBCON_CELL_H;
        if (fbcon_y + FBCON_CELL_H > (int)fb->height)
        {
            fb_clear(0xFF000000);
            fbcon_y = FBCON_MARGIN;
        }
        fb_flush_all();
        return;
    }

    if (ch == '\t')
    {
        fbcon_x += FBCON_CELL_W * 4;
        return;
    }

    if (ch == '\b')
    {
        if (fbcon_x >= FBCON_MARGIN + FBCON_CELL_W)
        {
            fbcon_x -= FBCON_CELL_W;
            fb_fill_rect(fbcon_x, fbcon_y, FBCON_CELL_W, FBCON_CELL_H, 0xFF000000);
        }
        return;
    }

    if ((u8)ch < 0x20)
        return;

    if (fbcon_x + FBCON_CELL_W > (int)fb->width)
    {
        fbcon_x = FBCON_MARGIN;
        fbcon_y += FBCON_CELL_H;
        if (fbcon_y + FBCON_CELL_H > (int)fb->height)
        {
            fb_clear(0xFF000000);
            fbcon_y = FBCON_MARGIN;
        }
    }

    fbcon_draw_glyph(ch, fbcon_x, fbcon_y + FBCON_SCALE);
    fbcon_x += FBCON_CELL_W;
}
