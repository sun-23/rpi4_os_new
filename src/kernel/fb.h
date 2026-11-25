#pragma once

#include "define.h"

typedef struct
{
    u32 width;
    u32 height;
    u32 pitch;
    u32 depth;
    u8 *addr;
    u32 size;
} Framebuffer;

bool fb_init(u32 width, u32 height, u32 depth);
void fb_put_pixel(u32 x, u32 y, u32 argb);
void fb_fill_rect(u32 x, u32 y, u32 w, u32 h, u32 argb);
void fb_draw_test_pattern(void);
const Framebuffer *fb_get_info(void);