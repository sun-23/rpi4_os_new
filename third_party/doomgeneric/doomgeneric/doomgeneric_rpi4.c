// doomgeneric platform layer for the xv6-rpi4 desktop.
//
// Display: one 640x400 Wayland client surface managed by src/usr/compositor.c.
// Input:   raw HID press/release events routed by the compositor to the
//          focused client (no direct /dev/kbd0 access).
// Time:    SYS_sysinfo uptime in milliseconds.
//
// This file is linked with src/usr/ulib.c, src/usr/libc/libc.c and
// src/usr/wl_client.c by third_party/doomgeneric/doomgeneric/Makefile.rpi4.

#include <stdint.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

#include "doomgeneric.h"
#include "doomkeys.h"

#include "os_lib.h"
#include "wl_client.h"

#define DOOM_W DOOMGENERIC_RESX
#define DOOM_H DOOMGENERIC_RESY

#define KEYQ_SIZE 64

static WlSurface surface;
static KeyEvent keyq[KEYQ_SIZE];
static u32 keyq_r;
static u32 keyq_w;

static unsigned char hid_to_doom(uint8_t usage)
{
    // HID usage 0x04..0x1D: a..z.
    if (usage >= 0x04 && usage <= 0x1D)
        return (unsigned char)('a' + (usage - 0x04));

    // HID usage 0x1E..0x26: 1..9, 0x27: 0.
    if (usage >= 0x1E && usage <= 0x26)
        return (unsigned char)('1' + (usage - 0x1E));
    if (usage == 0x27)
        return '0';

    switch (usage)
    {
    case 0x28: return KEY_ENTER;
    case 0x29: return KEY_ESCAPE;
    case 0x2A: return KEY_BACKSPACE;
    case 0x2B: return KEY_TAB;
    case 0x2C: return KEY_USE;      // Space
    case 0x2D: return KEY_MINUS;
    case 0x2E: return KEY_EQUALS;
    case 0x2F: return '[';
    case 0x30: return ']';
    case 0x31: return '\\';
    case 0x33: return ';';
    case 0x34: return '\'';
    case 0x35: return '`';
    case 0x36: return ',';
    case 0x37: return '.';
    case 0x38: return '/';

    // Arrow keys.
    case 0x4F: return KEY_RIGHTARROW;
    case 0x50: return KEY_LEFTARROW;
    case 0x51: return KEY_DOWNARROW;
    case 0x52: return KEY_UPARROW;

    // Modifiers. Both left and right variants map to the same Doom key.
    case 0xE0: case 0xE4: return KEY_FIRE;    // Ctrl
    case 0xE1: case 0xE5: return KEY_RSHIFT;  // Shift
    case 0xE2: case 0xE6: return KEY_LALT;    // Alt

    // Function keys. HID 0x3A..0x45 -> Doom KEY_F1..KEY_F12.
    case 0x3A: return KEY_F1;
    case 0x3B: return KEY_F2;
    case 0x3C: return KEY_F3;
    case 0x3D: return KEY_F4;
    case 0x3E: return KEY_F5;
    case 0x3F: return KEY_F6;
    case 0x40: return KEY_F7;
    case 0x41: return KEY_F8;
    case 0x42: return KEY_F9;
    case 0x43: return KEY_F10;
    case 0x44: return KEY_F11;
    case 0x45: return KEY_F12;

    default: return 0;
    }
}

void DG_Init(void)
{
    if (!wl_create_surface(&surface, 1, DOOM_W, DOOM_H, "DOOM"))
    {
        printf("doom: wl_create_surface failed\n");
        exit(1);
    }

    keyq_r = 0;
    keyq_w = 0;

    // Clear the surface so the window is black until the first frame.
    if (surface.pixels)
    {
        memset(surface.pixels, 0, (usize)DOOM_W * DOOM_H * 4);
        wl_commit(&surface, 0, 0, DOOM_W, DOOM_H);
    }
}

void DG_DrawFrame(void)
{
    // Drain compositor events. This keeps the server->client pipe from
    // filling up and gives us the window close button.
    WlMsg ev;
    while (wl_poll_event(&ev))
    {
        if (ev.opcode == WL_EVT_RAWKEY)
        {
            if ((keyq_w - keyq_r) < KEYQ_SIZE)
            {
                KeyEvent *ke = &keyq[keyq_w & (KEYQ_SIZE - 1)];
                ke->usage = (u8)ev.a;
                ke->pressed = (u8)ev.b;
                ke->modifiers = (u8)ev.c;
                keyq_w++;
            }
        }
        else if (ev.opcode == WL_EVT_CLOSE)
        {
            wl_destroy_surface(&surface);
            exit(0);
        }
    }

    // Doom writes 0x00RRGGBB pixels; the compositor expects opaque ARGB.
    // Process two pixels per 64-bit word; the mask sets the alpha byte of
    // both pixels on little-endian AArch64.
    for (int y = 0; y < DOOM_H; y++)
    {
        const uint64_t *src = (const uint64_t *)(DG_ScreenBuffer + (usize)y * DOOM_W);
        uint64_t *dst = (uint64_t *)(surface.pixels + (usize)y * DOOM_W);
        for (int x = 0; x < DOOM_W / 2; x++)
            dst[x] = src[x] | 0xFF000000FF000000ULL;
    }

    wl_commit(&surface, 0, 0, DOOM_W, DOOM_H);
}

void DG_SleepMs(uint32_t ms)
{
    if (ms)
        usleep((unsigned int)ms * 1000U);
}

uint32_t DG_GetTicksMs(void)
{
    SysInfo si;
    if (sysinfo(&si) < 0)
        return 0;
    return (uint32_t)si.uptime;
}

int DG_GetKey(int *pressed, unsigned char *key)
{
    if (keyq_r == keyq_w)
        return 0;

    KeyEvent ev = keyq[keyq_r & (KEYQ_SIZE - 1)];
    keyq_r++;

    unsigned char dk = hid_to_doom(ev.usage);
    if (dk == 0)
        return 0;

    *pressed = ev.pressed ? 1 : 0;
    *key = dk;
    return 1;
}

void DG_SetWindowTitle(const char *title)
{
    (void)title;
}

void _start(void)
{
    static char *argv[] = {
        "DOOM.ELF",
        "-iwad", "DOOM1.WAD",
        "-mb", "16",
        0,
    };

    doomgeneric_Create(5, argv);

    for (;;)
        doomgeneric_Tick();
}
