// Wayland Wire Protocol
#pragma once
#include "os_lib.h"

#define WL_CLIENT_SHM_BASE 0x50000000ULL
#define WL_SHM_STRIDE 0x00400000ULL

// Client -> Compositor Requests
enum
{
    WL_REQ_CREATE_SURFACE = 1, // a=w, b=h, c=shm_id, title
    WL_REQ_COMMIT = 2,         // a=x, b=y, c=w, d=h (damage rect)
    WL_REQ_DESTROY = 3,
    WL_REQ_SPAWN = 4,          // title=ELF to execute in a new client slot
};

// Compositor -> Client Events
enum
{
    WL_EVT_POINTER_MOTION = 1, // a=local_x, b=local_y
    WL_EVT_POINTER_BUTTON = 2, // a=local_x, b=local_y, c=buttons, d=pressed(1)/released(0)
    WL_EVT_KEY = 3,            // a=ascii_char
    WL_EVT_CLOSE = 4,
    WL_EVT_RAWKEY = 5,         // a=usage, b=pressed, c=modifiers
    WL_EVT_RESIZE = 6,         // a=new_w, b=new_h
};

typedef struct
{
    u32 opcode;
    u32 surface_id;
    int a;
    int b;
    int c;
    int d;
    char title[24];
} WlMsg;