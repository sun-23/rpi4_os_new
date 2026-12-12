#pragma once

#include "define.h"

typedef struct
{
    u32 width;
    u32 height;
    u32 pitch;
    u32 depth;
    u8 *addr;
    u32 size;       // total allocated bytes (both halves when double buffered)
    u32 frame_bytes; // bytes in one visible frame (pitch * height)
    u32 displayed;   // 0 = first half (yoffset 0), 1 = second half
    bool double_buffered;
} Framebuffer;

bool fb_init(u32 width, u32 height, u32 depth);

// The framebuffer is mapped cacheable after fb_init(). Kernel code that draws
// directly must call fb_flush_rect()/fb_flush_all() before VideoCore scanout.
void fb_put_pixel(u32 x, u32 y, u32 argb);
void fb_fill_rect(u32 x, u32 y, u32 w, u32 h, u32 argb);
void fb_flush_rect(u32 x, u32 y, u32 w, u32 h);
void fb_flush_all(void);
void fb_draw_test_pattern(void);
// Fill the whole visible screen (and the second scanout half when present).
void fb_clear(u32 argb);
// Paint the whole screen in a stage colour as a boot progress indicator.
void fb_boot_stage(u32 stage);
const Framebuffer *fb_get_info(void);

// Page flip between the two halves of a double-height virtual framebuffer,
// using the VideoCore SET_VIRT_OFFSET property tag. No-op for single buffer.
bool fb_flip(void);
// Put the first half back on screen (used when a new client maps /dev/fb0).
void fb_reset_offset(void);