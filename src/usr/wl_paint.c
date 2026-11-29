// Wayland Paint Client
#include "wl_client.h"
#include "wl_font.h"

#define PAINT_W 320
#define PAINT_H 230
#define TOOLBAR_H 30

static WlSurface surf;
static u32 brush = 0xFFDC2626;
static bool drawing = false;

static void clear_canvas(void)
{
    wl_buf_fill_rect(surf.pixels, PAINT_W, PAINT_W, PAINT_H, 0, 0, PAINT_W, TOOLBAR_H, 0xFF1E293B);
    wl_buf_fill_rect(surf.pixels, PAINT_W, PAINT_W, PAINT_H, 8, 4, 22, 22, 0xFFDC2626);
    wl_buf_fill_rect(surf.pixels, PAINT_W, PAINT_W, PAINT_H, 36, 4, 22, 22, 0xFF0284C7);
    wl_buf_fill_rect(surf.pixels, PAINT_W, PAINT_W, PAINT_H, 64, 4, 22, 22, 0xFF16A34A);
    wl_buf_fill_rect(surf.pixels, PAINT_W, PAINT_W, PAINT_H, PAINT_W - 98, 4, 92, 22, 0xFF334155);
    wl_buf_draw_str(surf.pixels, PAINT_W, PAINT_W, PAINT_H, PAINT_W - 94, 5, "Clear", 0xFFF8FAFC);

    wl_buf_fill_rect(surf.pixels, PAINT_W, PAINT_W, PAINT_H, 0, TOOLBAR_H, PAINT_W, PAINT_H - TOOLBAR_H, 0xFFFFFFFF);
    wl_commit(&surf, 0, 0, PAINT_W, PAINT_H);
}

static void dab(int x, int y)
{
    if (y < TOOLBAR_H + 2)
        return;
    wl_buf_fill_rect(surf.pixels, PAINT_W, PAINT_W, PAINT_H, x - 2, y - 2, 5, 5, brush);
    wl_commit(&surf, x - 2, y - 2, 5, 5);
}

void _start(void)
{
    if (!wl_create_surface(&surf, 1, PAINT_W, PAINT_H, "Wayland Paint"))
        exit(1);

    clear_canvas();

    while (1)
    {
        WlMsg ev;
        while (wl_poll_event(&ev))
        {
            if (ev.opcode == WL_EVT_POINTER_BUTTON)
            {
                if (ev.d == 1) // Press
                {
                    if (ev.b < TOOLBAR_H)
                    {
                        if (ev.a >= 8 && ev.a < 30)
                            brush = 0xFFDC2626;
                        else if (ev.a >= 36 && ev.a < 58)
                            brush = 0xFF0284C7;
                        else if (ev.a >= 64 && ev.a < 86)
                            brush = 0xFF16A34A;
                        else if (ev.a >= PAINT_W - 98)
                            clear_canvas();
                    }
                    else
                    {
                        drawing = true;
                        dab(ev.a, ev.b);
                    }
                }
                else
                {
                    drawing = false;
                }
            }
            else if (ev.opcode == WL_EVT_POINTER_MOTION && drawing)
            {
                dab(ev.a, ev.b);
            }
            else if (ev.opcode == WL_EVT_CLOSE)
            {
                wl_destroy_surface(&surf);
                exit(0);
            }
        }
    }
}