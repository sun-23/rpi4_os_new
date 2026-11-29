// Wayland Client Library
#pragma once
#include "wl_proto.h"

typedef struct
{
    u32 id;
    int shm_id;
    int w;
    int h;
    u32 *pixels;
} WlSurface;

bool wl_create_surface(WlSurface *s, u32 id, int w, int h, const char *title);
void wl_commit(const WlSurface *s, int x, int y, int w, int h);
void wl_destroy_surface(const WlSurface *s);
bool wl_poll_event(WlMsg *out);