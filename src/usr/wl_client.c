// Wayland client library
#include "wl_client.h"

#define WL_FD_IN 3
#define WL_FD_OUT 4

bool wl_create_surface(WlSurface *s, u32 id, int w, int h, const char *title)
{
    u64 bytes = (u64)w * (u64)h * 4ULL;
    int shm_id = shm_create(bytes);
    if (shm_id < 0)
    {
        printf("wl_client: shm_create(%llu) failed\n", bytes);
        return false;
    }
    printf("wl_client: surface %dx%d shm_id=%d\n", w, h, shm_id);
    // void *ptr = shm_map(shm_id);
    // if (ptr == (void *)-1 || !ptr)
    // {
    //     printf("wl_client: shm_map(%d) failed\n", shm_id);
    //     return false;
    // }

    s->id = id;
    s->shm_id = shm_id;
    s->w = w;
    s->h = h;
    // s->pixels = (u32 *)ptr;
    s->pixels = (u32 *)(WL_CLIENT_SHM_BASE + (u64)shm_id * WL_SHM_STRIDE);

    WlMsg req;
    req.opcode = WL_REQ_CREATE_SURFACE;
    req.surface_id = id;
    req.a = w;
    req.b = h;
    req.c = shm_id;
    req.d = 0;
    int i = 0;
    for (; i < 23 && title && title[i]; i++)
        req.title[i] = title[i];
    req.title[i] = '\0';

    write(WL_FD_OUT, &req, sizeof(req));
    return true;
}

bool wl_create_surface_max(WlSurface *s, u32 id, int w, int h,
                           int max_w, int max_h, const char *title)
{
    u64 bytes = (u64)max_w * (u64)max_h * 4ULL;
    int shm_id = shm_create(bytes);
    if (shm_id < 0)
    {
        printf("wl_client: shm_create(%llu) failed\n", bytes);
        return false;
    }

    s->id = id;
    s->shm_id = shm_id;
    s->w = w;
    s->h = h;
    s->pixels = (u32 *)(WL_CLIENT_SHM_BASE + (u64)shm_id * WL_SHM_STRIDE);

    WlMsg req;
    req.opcode = WL_REQ_CREATE_SURFACE;
    req.surface_id = id;
    req.a = w;
    req.b = h;
    req.c = shm_id;
    req.d = 1; // resizable: the shm is large enough for the compositor's max
    int i = 0;
    for (; i < 23 && title && title[i]; i++)
        req.title[i] = title[i];
    req.title[i] = '\0';
    write(WL_FD_OUT, &req, sizeof(req));
    return true;
}

void wl_set_surface_size(WlSurface *s, int w, int h)
{
    s->w = w;
    s->h = h;
}

void wl_commit(const WlSurface *s, int x, int y, int w, int h)
{
    WlMsg req;
    req.opcode = WL_REQ_COMMIT;
    req.surface_id = s->id;
    req.a = x;
    req.b = y;
    req.c = w;
    req.d = h;
    req.title[0] = '\0';
    write(WL_FD_OUT, &req, sizeof(req));
}

void wl_destroy_surface(const WlSurface *s)
{
    WlMsg req;
    req.opcode = WL_REQ_DESTROY;
    req.surface_id = s->id;
    req.a = req.b = req.c = req.d = 0;
    req.title[0] = '\0';
    write(WL_FD_OUT, &req, sizeof(req));
}

bool wl_poll_event(WlMsg *out)
{
    i64 n = read(WL_FD_IN, out, sizeof(*out));
    return (n == (i64)sizeof(*out));
}