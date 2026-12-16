// Wayland Display Server + Window Manager + Panel
/* 
    1. Zero-Copy Surface Composition: อ่านพิกเซลจาก u32 *shm_pixels ของ Client โดยตรง
    2. wf-panel-pi Top Bar: ปุ่มเปิดแอปใหม่ (+Term, +Paint), รายชื่อหน้าต่าง, นาฬิกา Uptime, และปุ่ม Save BMP
    3. Server-Side Decorations (SSD): กรอบหน้าต่าง, แถบย้ายหน้าต่าง (Drag), ปุ่มปิด (X) 
    ที่ส่ง WL_EVT_CLOSE ให้ Client, และ 12×16 Software Cursor Save/Restore
*/
#include "wl_proto.h"
#include "wl_font.h"
#include <string.h>

// errno values for non-blocking I/O
#ifndef EAGAIN
#define EAGAIN 11
#endif
#ifndef EWOULDBLOCK
#define EWOULDBLOCK 11
#endif

#define MAX_SURFACES 8
// The compositor closes this many inherited fds in a freshly forked client.
// Must be >= the kernel NOFILE so a new client never keeps another client's
// pipe ends (or the fb/mouse/kbd fds) open.
#define MAX_CLIENT_FDS 64
#define PANEL_H 34
#define TITLE_H 32
#define BORDER_W 1
#define CUR_W 12
#define CUR_H 16

#define COL_WALLPAPER 0xFF1B263B
#define COL_PANEL_BG 0xFF0F172A
#define COL_PANEL_ACC 0xFFC51A4A
#define COL_BTN_BG 0xFF1E293B
#define COL_BTN_BORDER 0xFF475569
#define COL_WIN_BORDER 0xFF475569
#define COL_TITLE_ACT 0xFF2563EB
#define COL_TITLE_INACT 0xFF334155
#define COL_CLOSE_BG 0xFFDC2626
#define COL_TEXT_LIGHT 0xFFF8FAFC
#define COL_TEXT_DIM 0xFF94A3B8
#define COL_TERM_FG 0xFF38BDF8

typedef struct
{
    int x0, y0, x1, y1;
    bool valid;
} DirtyRect;

typedef struct
{
    bool active;
    int pid;
    int fd_to_client;   // write WlMsg events
    int fd_from_client; // read WlMsg requests (O_NONBLOCK)
    u32 surface_id;
    int shm_id;
    u32 *shm_pixels;
    int x, y, w, h;
    bool resizable;
    char title[24];
} WlClientSlot;

static FbInfo fb;
static u8 *frontbuf;      // base of the mapped double-height framebuffer
static u8 *hwbases[2];    // the two scanout halves
static int hw_count = 1;  // 2 when the kernel reports a double buffer
static u8 *backbuf;       // software render target
static DirtyRect dirty;        // scene damage (windows/panel/content)
static DirtyRect cursor_dirty; // cursor-only damage (old + new position)
static DirtyRect paint_clip;
static bool paint_clip_active;
static DirtyRect render_clip;
static bool render_clip_active;

static u32 cursor_save[CUR_H][CUR_W];
static bool cursor_saved = false;
static int cur_saved_x = 0;
static int cur_saved_y = 0;

static WlClientSlot clients[MAX_SURFACES];
static int z_order[MAX_SURFACES];
static int z_count = 0;

static int drag_slot = -1;
static int drag_off_x = 0;
static int drag_off_y = 0;
static int next_spawn_x = 30;
static int next_spawn_y = 54;

static int resize_slot = -1;
static int resize_mx0 = 0;
static int resize_my0 = 0;
static int resize_w0 = 0;
static int resize_h0 = 0;
static int resize_new_w = 0;
static int resize_new_h = 0;

static void clamp_surface_size(int *w, int *h)
{
    if (*w < 320)
        *w = 320;
    if (*h < 200)
        *h = 200;
    // The compositor's shared-memory regions are capped at 512 pages
    // (2 MiB); keep a little headroom.
    while ((u64)(*w) * (u64)(*h) > 500000ULL)
    {
        if (*w > *h)
            (*w)--;
        else
            (*h)--;
    }
}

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

static void damage_rect(DirtyRect *d, int x0, int y0, int x1, int y1)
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

    if (!d->valid)
    {
        d->x0 = x0;
        d->y0 = y0;
        d->x1 = x1;
        d->y1 = y1;
        d->valid = true;
        return;
    }
    if (x0 < d->x0)
        d->x0 = x0;
    if (y0 < d->y0)
        d->y0 = y0;
    if (x1 > d->x1)
        d->x1 = x1;
    if (y1 > d->y1)
        d->y1 = y1;
}

static void damage_add(int x0, int y0, int x1, int y1)
{
    damage_rect(&dirty, x0, y0, x1, y1);
}

static void damage_cursor(int x, int y)
{
    damage_rect(&cursor_dirty, x, y, x + CUR_W, y + CUR_H);
}

static bool rects_intersect(int ax0, int ay0, int ax1, int ay1,
                            int bx0, int by0, int bx1, int by1)
{
    return ax0 < bx1 && bx0 < ax1 && ay0 < by1 && by0 < ay1;
}

static void damage_window_at(int x, int y, int w, int h)
{
    if (w <= 0 || h <= 0)
        return;
    damage_add(x - BORDER_W, y - BORDER_W,
               x + w + BORDER_W, y + h + TITLE_H + BORDER_W);
}

static void damage_window(int slot)
{
    if (!clients[slot].active)
        return;
    damage_window_at(clients[slot].x, clients[slot].y,
                     clients[slot].w, clients[slot].h);
}

static void commit_rect(DirtyRect *r)
{
    if (!r->valid)
        return;

    // Keep both scanout halves identical so a page flip can switch between
    // them at any time without showing a stale frame.
    for (int h = 0; h < hw_count; h++)
    {
        u8 *dst_base = hwbases[h];
        for (int y = r->y0; y < r->y1; y++)
        {
            u32 *dst = (u32 *)(dst_base + (u32)y * fb.pitch);
            const u32 *src = (const u32 *)(backbuf + (u32)y * fb.pitch);
            memcpy(dst + r->x0, src + r->x0,
                   (usize)(r->x1 - r->x0) * sizeof(u32));
        }
    }

    // The mapping is cacheable, so publish only the dirty rectangle.
    fb_flush(r->x0, r->y0, r->x1 - r->x0, r->y1 - r->y0);
    r->valid = false;
}

static void compositor_commit(void)
{
    bool any = dirty.valid || cursor_dirty.valid;
    commit_rect(&dirty);
    commit_rect(&cursor_dirty);

    // Present the frame with a VideoCore virtual-offset page flip when the
    // kernel allocated a double-height framebuffer.
    if (any && hw_count > 1)
    {
        static bool warned;
        if (fb_flip() < 0 && !warned)
        {
            printf("compositor: fb_flip failed\n");
            warned = true;
        }
    }
}

static void back_rect(int x, int y, int w, int h, u32 col)
{
    int x0 = x;
    int y0 = y;
    int x1 = x + w;
    int y1 = y + h;

    if (x0 < 0)
        x0 = 0;
    if (y0 < 0)
        y0 = 0;
    if (x1 > (int)fb.width)
        x1 = (int)fb.width;
    if (y1 > (int)fb.height)
        y1 = (int)fb.height;

    if (paint_clip_active)
    {
        if (x0 < paint_clip.x0)
            x0 = paint_clip.x0;
        if (y0 < paint_clip.y0)
            y0 = paint_clip.y0;
        if (x1 > paint_clip.x1)
            x1 = paint_clip.x1;
        if (y1 > paint_clip.y1)
            y1 = paint_clip.y1;
    }
    if (render_clip_active)
    {
        if (x0 < render_clip.x0)
            x0 = render_clip.x0;
        if (y0 < render_clip.y0)
            y0 = render_clip.y0;
        if (x1 > render_clip.x1)
            x1 = render_clip.x1;
        if (y1 > render_clip.y1)
            y1 = render_clip.y1;
    }

    if (x0 >= x1 || y0 >= y1)
        return;

    wl_buf_fill_rect((u32 *)backbuf, (int)(fb.pitch / 4), (int)fb.width, (int)fb.height,
                     x0, y0, x1 - x0, y1 - y0, col);
}

static void back_text(int x, int y, const char *s, u32 col)
{
    for (int i = 0; s[i]; i++)
    {
        int gx = x + i * (WL_GLYPH_W + 3);
        int gy = y;

        if (gx >= (int)fb.width || gy >= (int)fb.height)
            break;

        if ((paint_clip_active &&
             (gx + WL_GLYPH_W <= paint_clip.x0 || gx >= paint_clip.x1 ||
              gy + WL_GLYPH_H <= paint_clip.y0 || gy >= paint_clip.y1)) ||
            (render_clip_active &&
             (gx + WL_GLYPH_W <= render_clip.x0 || gx >= render_clip.x1 ||
              gy + WL_GLYPH_H <= render_clip.y0 || gy >= render_clip.y1)))
            continue;

        u8 rows[7];
        wl_get_glyph_rows(s[i], rows);
        for (int r = 0; r < 7; r++)
        {
            for (int c = 0; c < 5; c++)
            {
                if (((rows[r] >> (4 - c)) & 1U) == 0)
                    continue;
                back_rect(gx + c * WL_FONT_SCALE, gy + r * WL_FONT_SCALE,
                          WL_FONT_SCALE, WL_FONT_SCALE, col);
            }
        }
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
            if (px >= 0 && px < (int)fb.width)
                row[px] = cursor_save[r][c];
        }
    }
    damage_cursor(cur_saved_x, cur_saved_y);
    cursor_saved = false;
}

static void cursor_save_and_draw(int mx, int my)
{
    for (int r = 0; r < CUR_H; r++)
    {
        int py = my + r;
        u32 *row = (py >= 0 && py < (int)fb.height) ? (u32 *)(backbuf + (u32)py * fb.pitch) : 0;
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
    damage_cursor(mx, my);
}

static void z_bring_to_front(int slot)
{
    int pos = -1;
    for (int i = 0; i < z_count; i++)
    {
        if (z_order[i] == slot)
        {
            pos = i;
            break;
        }
    }
    if (pos < 0 || pos == z_count - 1)
        return;

    int old_top = z_order[z_count - 1];
    for (int i = pos; i < z_count - 1; i++)
        z_order[i] = z_order[i + 1];
    z_order[z_count - 1] = slot;

    // Title bars change focus colour when z-order changes.
    damage_window(old_top);
    damage_window(slot);
}

static void z_remove(int slot)
{
    int pos = -1;
    for (int i = 0; i < z_count; i++)
    {
        if (z_order[i] == slot)
        {
            pos = i;
            break;
        }
    }
    if (pos < 0)
        return;
    for (int i = pos; i < z_count - 1; i++)
        z_order[i] = z_order[i + 1];
    z_count--;
}

static void disconnect_client(int slot)
{
    if (!clients[slot].active)
        return;
    // Mark the closed window's bounding box dirty so it is erased on next commit
    if (clients[slot].w > 0 && clients[slot].h > 0)
    {
        damage_add(clients[slot].x - BORDER_W, clients[slot].y - BORDER_W,
                   clients[slot].x + clients[slot].w + 2 * BORDER_W,
                   clients[slot].y + clients[slot].h + TITLE_H + 2 * BORDER_W);
    }
    if (clients[slot].shm_id >= 0)
    {
        shm_destroy(clients[slot].shm_id);
        clients[slot].shm_id = -1;
    }
    close(clients[slot].fd_to_client);
    close(clients[slot].fd_from_client);
    clients[slot].active = false;
    clients[slot].shm_pixels = 0;
    z_remove(slot);
    if (drag_slot == slot)
        drag_slot = -1;
}

static void copy_str_bounded(char *dst, const char *src, usize max)
{
    usize i = 0;
    if (src)
    {
        for (; i + 1 < max && src[i]; i++)
            dst[i] = src[i];
    }
    dst[i] = '\0';
}

static void close_fd_pair(int fds[2])
{
    if (fds[0] >= 0)
        close(fds[0]);
    if (fds[1] >= 0)
        close(fds[1]);
    fds[0] = fds[1] = -1;
}

// Spawns a new Wayland client. Returns the slot index or -1 when no window
// slot / pipe / process is available.
static int wl_spawn_client(const char *elf_name, const char *title)
{
    int slot = -1;
    for (int i = 0; i < MAX_SURFACES; i++)
    {
        if (!clients[i].active)
        {
            slot = i;
            break;
        }
    }
    if (slot < 0)
    {
        printf("compositor: no free window slot for %s\n", elf_name);
        return -1;
    }

    int s2c[2] = {-1, -1}, c2s[2] = {-1, -1};
    if (pipe2(s2c, O_NONBLOCK) < 0)
    {
        printf("compositor: pipe for %s failed\n", elf_name);
        return -1;
    }
    if (pipe2(c2s, O_NONBLOCK) < 0)
    {
        close_fd_pair(s2c);
        printf("compositor: second pipe for %s failed\n", elf_name);
        return -1;
    }

    int pid = fork();
    if (pid < 0)
    {
        close_fd_pair(s2c);
        close_fd_pair(c2s);
        printf("compositor: fork for %s failed\n", elf_name);
        return -1;
    }

    if (pid == 0)
    {
        // Child: set up Wayland protocol pipes on fd 3 (in) and fd 4 (out)
        dup2(s2c[0], 3);  // Compositor -> Client (read)
        dup2(c2s[1], 4);  // Client -> Compositor (write)

        // Close ALL unused pipe fds in child to avoid EOF issues and fd
        // leakage.  The old loop stopped at 15, which left the pipe fds of
        // every client beyond the third open across exec.
        for (int fd = 5; fd < MAX_CLIENT_FDS; fd++)
            close(fd);
        close(s2c[0]);
        close(s2c[1]);
        close(c2s[0]);
        close(c2s[1]);

        const char *argv[] = {elf_name, 0};
        exec(elf_name, argv);
        printf("compositor: exec %s failed\n", elf_name);
        exit(1);
    }

    // Parent: close child's ends
    close(s2c[0]);
    close(c2s[1]);

    WlClientSlot *c = &clients[slot];
    c->active = true;
    c->pid = pid;
    c->fd_to_client = s2c[1];   // Parent writes to client
    c->fd_from_client = c2s[0]; // Parent reads from client
    c->surface_id = 0;
    c->shm_id = -1;
    c->shm_pixels = 0;
    c->resizable = false;
    c->x = next_spawn_x;
    c->y = next_spawn_y;
    c->w = 0;
    c->h = 0;
    copy_str_bounded(c->title, title ? title : elf_name, sizeof(c->title));

    next_spawn_x += 36;
    next_spawn_y += 32;
    if (next_spawn_x > 220)
        next_spawn_x = 30;
    if (next_spawn_y > 160)
        next_spawn_y = 54;

    z_order[z_count++] = slot;
    printf("compositor: spawned %s in slot %d (pid %d)\n", elf_name, slot, pid);
    return slot;
}

// Launch a fresh Wayland client for the requested ELF.  Multiple instances
// of the same application are allowed (including DOOM): each one gets its
// own window slot, pipe pair and shared-memory surface.
static int wl_launch_app(const char *elf_name, const char *title)
{
    return wl_spawn_client(elf_name, title);
}

static void send_event(int slot, u32 opcode, int a, int b, int c, int d)
{
    if (!clients[slot].active)
        return;
    WlMsg ev;
    ev.opcode = opcode;
    ev.surface_id = clients[slot].surface_id;
    ev.a = a;
    ev.b = b;
    ev.c = c;
    ev.d = d;
    ev.title[0] = '\0';
    write(clients[slot].fd_to_client, &ev, sizeof(ev));
}

static void draw_top_panel(u64 uptime_ms)
{
    back_rect(0, 0, (int)fb.width, PANEL_H, COL_PANEL_BG);
    back_rect(0, PANEL_H - 1, (int)fb.width, 1, COL_BTN_BORDER);

    // Raspberry Pi OS Wayland Badge
    back_rect(6, 4, 134, 26, COL_PANEL_ACC);
    back_text(12, 7, "Wayland", COL_TEXT_LIGHT);

    // Launcher button: Terminal icon + text
    back_rect(148, 4, 102, 26, COL_BTN_BG);
    back_rect(152, 8, 18, 18, COL_PANEL_ACC);  // Terminal icon bg
    back_text(155, 10, ">_", COL_TEXT_LIGHT);   // Terminal icon
    back_text(174, 7, "Terminal", COL_TEXT_LIGHT);

    // Launcher button: Paint icon + text
    back_rect(258, 4, 118, 26, COL_BTN_BG);
    back_rect(262, 8, 18, 18, 0xFFDC2626);     // Paint icon bg (red)
    back_rect(265, 11, 12, 12, 0xFFFFFFFF);    // Canvas
    back_rect(266, 12, 3, 3, 0xFFDC2626);      // Brush dot
    back_rect(270, 15, 3, 3, 0xFF0284C7);      // Brush dot
    back_text(284, 7, "Paint", COL_TEXT_LIGHT);

    // Launcher button: Doom
    back_rect(386, 4, 92, 26, COL_BTN_BG);
    back_rect(390, 8, 18, 18, 0xFF7F1D1D);     // Doom icon bg (dark red)
    back_text(395, 10, "D", COL_TEXT_LIGHT);
    back_text(412, 7, "Doom", COL_TEXT_LIGHT);

    // Power controls
    back_rect(500, 4, 96, 26, COL_BTN_BG);
    back_text(512, 7, "Reboot", COL_TEXT_LIGHT);
    back_rect(604, 4, 116, 26, 0xFF7F1D1D);
    back_text(616, 7, "Shutdown", COL_TEXT_LIGHT);

    // Web browser launcher
    back_rect(728, 4, 92, 26, COL_BTN_BG);
    back_text(742, 7, "Web", COL_TEXT_LIGHT);

    // File explorer and notes
    back_rect(828, 4, 92, 26, COL_BTN_BG);
    back_text(842, 7, "Files", COL_TEXT_LIGHT);
    back_rect(928, 4, 92, 26, COL_BTN_BG);
    back_text(942, 7, "Notes", COL_TEXT_LIGHT);

    // Save BMP button on right
    int bx = (int)fb.width - 162;
    back_rect(bx, 4, 156, 26, COL_BTN_BG);
    back_text(bx + 8, 7, "Save BMP", COL_TERM_FG);

    // Uptime readout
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
    back_text(bx - 135, 7, up, COL_TEXT_DIM);
}

static void draw_surface_window(int slot, bool focused)
{
    const WlClientSlot *c = &clients[slot];
    if (!c->active || !c->shm_pixels || c->w <= 0 || c->h <= 0)
        return;

    int win_h = c->h + TITLE_H;
    back_rect(c->x - BORDER_W, c->y - BORDER_W,
              c->w + 2 * BORDER_W, win_h + 2 * BORDER_W, COL_WIN_BORDER);
    back_rect(c->x, c->y, c->w, TITLE_H,
              focused ? COL_TITLE_ACT : COL_TITLE_INACT);
    back_text(c->x + 8, c->y + 6, c->title, COL_TEXT_LIGHT);

    // Close button [X]
    back_rect(c->x + c->w - 30, c->y + 4, 24, 24, COL_CLOSE_BG);
    back_text(c->x + c->w - 25, c->y + 6, "X", COL_TEXT_LIGHT);

    // Resize grip at the bottom-right of the surface.
    if (c->resizable)
    {
        for (int i = 0; i < 3; i++)
            back_rect(c->x + c->w - 6 - i * 5,
                      c->y + TITLE_H + c->h - 6,
                      3, 3, 0xFF64748B);
    }

    // Zero-copy blit directly from Client's shared memory pages into Backbuffer
    int cy0 = c->y + TITLE_H;
    int x0 = c->x;
    int x1 = c->x + c->w;
    int y0 = cy0;
    int y1 = cy0 + c->h;

    if (x0 < 0)
        x0 = 0;
    if (x1 > (int)fb.width)
        x1 = (int)fb.width;
    if (y0 < PANEL_H)
        y0 = PANEL_H;
    if (y1 > (int)fb.height)
        y1 = (int)fb.height;

    if (paint_clip_active)
    {
        if (x0 < paint_clip.x0)
            x0 = paint_clip.x0;
        if (y0 < paint_clip.y0)
            y0 = paint_clip.y0;
        if (x1 > paint_clip.x1)
            x1 = paint_clip.x1;
        if (y1 > paint_clip.y1)
            y1 = paint_clip.y1;
    }
    if (render_clip_active)
    {
        if (x0 < render_clip.x0)
            x0 = render_clip.x0;
        if (y0 < render_clip.y0)
            y0 = render_clip.y0;
        if (x1 > render_clip.x1)
            x1 = render_clip.x1;
        if (y1 > render_clip.y1)
            y1 = render_clip.y1;
    }

    if (x0 >= x1 || y0 >= y1)
        return;

    for (int sy = y0; sy < y1; sy++)
    {
        u32 *dst = (u32 *)(backbuf + (u32)sy * fb.pitch);
        const u32 *src = c->shm_pixels + (sy - cy0) * c->w;
        memcpy(dst + x0, src + (x0 - c->x), (usize)(x1 - x0) * sizeof(u32));
    }
}

static void render_scene(u64 uptime_ms)
{
    render_clip = dirty;
    render_clip_active = dirty.valid;
    if (!render_clip_active)
    {
        render_clip.x0 = 0;
        render_clip.y0 = 0;
        render_clip.x1 = (int)fb.width;
        render_clip.y1 = (int)fb.height;
        render_clip_active = true;
    }

    back_rect(0, PANEL_H, (int)fb.width, (int)fb.height - PANEL_H, COL_WALLPAPER);
    for (int i = 0; i < z_count; i++)
    {
        draw_surface_window(z_order[i], i == z_count - 1);
    }
    draw_top_panel(uptime_ms);
    render_clip_active = false;
}

static void export_bmp_from_buf(const char *filename, const u8 *src_fb)
{
    printf("compositor: saving %s in background...\n", filename);
    int fd = open(filename, O_WRONLY | O_CREAT | O_TRUNC);
    if (fd < 0)
    {
        printf("compositor: open %s failed\n", filename);
        return;
    }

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

    // Keep every flush a multiple of the 4 KB FAT cluster size. The BMP
    // header is folded into the first buffer, so the file offset stays
    // cluster-aligned from the very first write and fat32_write() never has
    // to read-modify-write a partial sector.
    enum { BMP_CHUNK = 16 * 1024 };
    static u8 bmp_chunk[BMP_CHUNK];
    u32 chunk_pos = 0;

    for (int i = 0; i < 54; i++)
        bmp_chunk[chunk_pos++] = hdr[i];

    for (int y = (int)h - 1; y >= 0; y--)
    {
        const u32 *src = (const u32 *)(src_fb + (u32)y * fb.pitch);

        for (u32 x = 0; x < w; x++)
        {
            if (chunk_pos + 3 > sizeof(bmp_chunk))
            {
                write(fd, bmp_chunk, chunk_pos);
                chunk_pos = 0;
            }
            u32 argb = src[x];
            bmp_chunk[chunk_pos++] = (u8)(argb & 0xFFU);
            bmp_chunk[chunk_pos++] = (u8)((argb >> 8) & 0xFFU);
            bmp_chunk[chunk_pos++] = (u8)((argb >> 16) & 0xFFU);
        }
        for (u32 p = w * 3; p < row_bytes; p++)
        {
            if (chunk_pos == sizeof(bmp_chunk))
            {
                write(fd, bmp_chunk, chunk_pos);
                chunk_pos = 0;
            }
            bmp_chunk[chunk_pos++] = 0;
        }
    }
    if (chunk_pos > 0)
        write(fd, bmp_chunk, chunk_pos);

    close(fd);
    printf("compositor: saved %s (%u bytes)\n", filename, file_size);
}

static void export_bmp_async(const char *filename)
{
    u32 fb_bytes = fb.pitch * fb.height;
    static u8 *snap_buf = 0;
    if (!snap_buf)
    {
        snap_buf = (u8 *)sbrk((int)fb_bytes);
        if (snap_buf == (u8 *)-1)
        {
            snap_buf = 0;
            return;
        }
    }

    // คัดลอกหน้าจอปัจจุบันทีละ 8 ไบต์ (64-bit) เพื่อความรวดเร็ว
    u64 *dst64 = (u64 *)snap_buf;
    const u64 *src64 = (const u64 *)backbuf;
    u32 qwords = fb_bytes / 8;
    for (u32 i = 0; i < qwords; i++)
        dst64[i] = src64[i];

    // Double-fork: ให้หลานเขียนไฟล์ใน background และให้ init (PID 1) รับช่วงเก็บกวาดอัตโนมัติ
    int pid = fork();
    if (pid < 0)
        return;
    if (pid == 0)
    {
        int grand = fork();
        if (grand == 0)
        {
            export_bmp_from_buf(filename, snap_buf);
            exit(0);
        }
        exit(0);
    }
    wait(0);
}

static void export_bmp(const char *filename)
{
    printf("compositor: saving %s...\n", filename);
    int fd = open(filename, O_WRONLY | O_CREAT | O_TRUNC);
    if (fd < 0)
    {
        printf("compositor: open %s failed\n", filename);
        return;
    }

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

    // static u8 line_buf[1920 * 3 + 4];
    // if (row_bytes <= sizeof(line_buf))
    // {
    //     printf("saving...\n");
    //     for (int y = (int)h - 1; y >= 0; y--)
    //     {
    //         printf("y=%d\n",y);
    //         const u32 *src = (const u32 *)(backbuf + (u32)y * fb.pitch);
    //         for (u32 x = 0; x < w; x++)
    //         {
    //             u32 argb = src[x];
    //             line_buf[x * 3 + 0] = (u8)(argb & 0xFFU);
    //             line_buf[x * 3 + 1] = (u8)((argb >> 8) & 0xFFU);
    //             line_buf[x * 3 + 2] = (u8)((argb >> 16) & 0xFFU);
    //         }
    //         for (u32 p = w * 3; p < row_bytes; p++)
    //             line_buf[p] = 0;
    //         printf("write row_bytes=%d\n", row_bytes);
    //         write(fd, line_buf, row_bytes);
    //     }
    // }
    // close(fd);

    static u8 bmp_buf[32768];
    u32 buf_pos = 0;

    for (int y = (int)h - 1; y >= 0; y--)
    {
        printf("y=%d\n", y);
        const u32 *src = (const u32 *)(backbuf + (u32)y * fb.pitch);
        if (buf_pos + row_bytes > sizeof(bmp_buf))
        {
            printf("write buf_pos=%d\n", buf_pos);
            write(fd, bmp_buf, buf_pos);
            buf_pos = 0;
        }
        for (u32 x = 0; x < w; x++)
        {
            u32 argb = src[x];
            bmp_buf[buf_pos + x * 3 + 0] = (u8)(argb & 0xFFU);
            bmp_buf[buf_pos + x * 3 + 1] = (u8)((argb >> 8) & 0xFFU);
            bmp_buf[buf_pos + x * 3 + 2] = (u8)((argb >> 16) & 0xFFU);
        }
        for (u32 p = w * 3; p < row_bytes; p++)
            bmp_buf[buf_pos + p] = 0;
        buf_pos += row_bytes;
    }
    if (buf_pos > 0) 
    {
        write(fd, bmp_buf, buf_pos);
        printf("write buf_pos=%d\n", buf_pos);
    }

    close(fd);
}

// Reap exited client processes so their page tables, kernel stacks and shm
// references are released immediately instead of piling up as zombies until
// the 64-entry process table is full.
static void reap_children(void)
{
    int status;
    while (wait_nohang(&status) > 0)
    {
    }
}

void _start(void)
{
    printf("compositor: starting...\n");
    int fbfd = open("/dev/fb0", O_RDONLY);
    if (fbfd < 0 || fb_info(&fb) < 0)
    {
        printf("compositor: /dev/fb0 unavailable\n");
        exit(1);
    }
    printf("compositor: fb %dx%d pitch=%d\n", fb.width, fb.height, fb.pitch);

    u32 fb_bytes = fb.pitch * fb.height;
    u32 map_bytes = fb.size ? fb.size : fb_bytes;

    frontbuf = (u8 *)mmap(0, map_bytes, PROT_READ | PROT_WRITE, MAP_SHARED, fbfd, 0);
    backbuf = (u8 *)sbrk((int)fb_bytes);
    if (frontbuf == (u8 *)-1 || backbuf == (u8 *)-1)
    {
        printf("compositor: buffer alloc failed\n");
        exit(1);
    }

    hwbases[0] = frontbuf;
    if (map_bytes >= fb_bytes * 2)
    {
        hwbases[1] = frontbuf + fb_bytes;
        hw_count = 2;
    }
    else
    {
        hw_count = 1;
    }
    printf("compositor: buffers allocated (%d scanout %s)\n",
           hw_count, hw_count > 1 ? "halves" : "half");

    // First frame paints the whole screen; every later frame is clipped to
    // the accumulated damage rectangle.
    damage_add(0, 0, (int)fb.width, (int)fb.height);

    int mfd = open("/dev/mouse0", O_RDONLY | O_NONBLOCK);
    int kfd = open("/dev/console", O_RDONLY | O_NONBLOCK);
    int rkfd = open("/dev/kbd0", O_RDONLY | O_NONBLOCK);
    printf("compositor: mouse fd=%d, kbd fd=%d, raw kbd fd=%d\n", mfd, kfd, rkfd);

    // Autostart default Raspberry Pi OS lightweight apps
    wl_spawn_client("wl_paint.elf", "Wayland Paint");
    wl_spawn_client("wl_term.elf", "Pi Terminal (sh)");

    int mx = (int)fb.width / 2;
    int my = (int)fb.height / 2;
    u8 prev_buttons = 0;
    u64 last_sec = 999999;
    bool need_repaint = true;

    while (1)
    {
        reap_children();

        SysInfo si;
        u64 up_ms = (sysinfo(&si) == 0) ? si.uptime : 0;
        if (up_ms / 1000ULL != last_sec)
        {
            last_sec = up_ms / 1000ULL;
            damage_add(0, 0, (int)fb.width, PANEL_H);
            need_repaint = true;
        }

        // 1. Process incoming Wayland requests from all connected clients
        for (int s = 0; s < MAX_SURFACES; s++)
        {
            if (!clients[s].active)
                continue;
            WlMsg req;
            i64 rn = 1;
            while (clients[s].active && (rn = read(clients[s].fd_from_client, &req, sizeof(req))) == (i64)sizeof(req))
            {
                if (req.opcode == WL_REQ_CREATE_SURFACE)
                {
                    int old_shm = clients[s].shm_id;
                    int old_w = clients[s].w;
                    int old_h = clients[s].h;
                    if (clients[s].active && old_w > 0 && old_h > 0)
                        damage_window_at(clients[s].x, clients[s].y, old_w, old_h);

                    void *mapped = shm_map(req.c);
                    printf("compositor: create surface id=%d %dx%d shm=%d mapped=0x%x\n",
                           req.surface_id, req.a, req.b, req.c, mapped);
                    if (mapped != (void *)-1)
                    {
                        clients[s].surface_id = req.surface_id;
                        clients[s].w = req.a;
                        clients[s].h = req.b;
                        clients[s].shm_id = req.c;
                        clients[s].shm_pixels = (u32 *)mapped;
                        clients[s].resizable = (req.d != 0);
                        if (req.title[0])
                            copy_str_bounded(clients[s].title, req.title,
                                             sizeof(clients[s].title));
                        if (old_shm >= 0 && old_shm != req.c)
                            shm_destroy(old_shm);
                        damage_window(s);
                        need_repaint = true;
                    }
                }
                else if (req.opcode == WL_REQ_COMMIT)
                {
                    // Commit carries a surface-local damage rectangle.
                    if (clients[s].active)
                    {
                        int dx = clients[s].x + req.a;
                        int dy = clients[s].y + TITLE_H + req.b;
                        damage_add(dx, dy, dx + req.c, dy + req.d);
                    }
                    need_repaint = true;
                }
                else if (req.opcode == WL_REQ_DESTROY)
                {
                    disconnect_client(s);
                    need_repaint = true;
                    break;
                }
                else if (req.opcode == WL_REQ_SPAWN)
                {
                    // A client (the terminal shell) asked us to launch a new
                    // application with a fresh Wayland connection.
                    wl_launch_app(req.title, "DOOM");
                    need_repaint = true;
                }
            }
            // Pipe EOF (rn == 0) means client exited.
            // Non-blocking read with no data returns -1/EAGAIN - do NOT treat as exit.
            if (clients[s].active && rn == 0)
            {
                disconnect_client(s);
                need_repaint = true;
            }
            else if (clients[s].active && rn < 0)
            {
                // Check if it's a real error vs just no data available
                // Note: errno not available in freestanding; read() returns -1 on EAGAIN
                // In this kernel, read returns -1 for both EAGAIN and real errors.
                // We only disconnect on EOF (rn == 0). Real errors are rare.
                // If read() fails persistently, the client will eventually exit and cause EOF.
            }
        }

        // 2. Forward raw keyboard press/release events to the focused client.
        // Doom uses these for key-up and game controls; terminal clients
        // ignore them and keep using the ASCII stream below.
        KeyEvent raw;
        while (rkfd >= 0 && read(rkfd, &raw, sizeof(raw)) == (i64)sizeof(raw))
        {            if (z_count > 0)
                send_event(z_order[z_count - 1], WL_EVT_RAWKEY,
                           (int)raw.usage, (int)raw.pressed,
                           (int)raw.modifiers, 0);
        }

        // 3. Forward ASCII keyboard input to the focused Wayland client
        char kc;
        while (kfd >= 0 && read(kfd, &kc, 1) == 1)
        {
            if (kc == 0x11) // Ctrl+Q exits Wayland compositor
                goto cleanup;
            if (kc == 0x13) // Ctrl+S exports SCREEN.BMP
            {
                cursor_restore();
                // export_bmp("SCREEN.BMP");
                export_bmp_async("SCREEN.BMP");
                cursor_save_and_draw(mx, my);
                compositor_commit();
                continue;
            }
            if (z_count > 0)
            {
                send_event(z_order[z_count - 1], WL_EVT_KEY, (int)(u8)kc, 0, 0, 0);
            }
        }

        // 3. Process pointer events, panel clicks, window dragging, and client hit-testing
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
            bool left_released = !left_down && (prev_buttons & 0x01);

            if (left_pressed)
            {
                if (my < PANEL_H)
                {
                    if (mx >= 148 && mx < 250)
                    {
                        if (wl_launch_app("wl_term.elf", "Pi Terminal (sh)") >= 0)
                            need_repaint = true;
                    }
                    else if (mx >= 258 && mx < 376)
                    {
                        if (wl_launch_app("wl_paint.elf", "Wayland Paint") >= 0)
                            need_repaint = true;
                    }
                    else if (mx >= 386 && mx < 478)
                    {
                        if (wl_launch_app("DOOM.ELF", "DOOM") >= 0)
                            need_repaint = true;
                    }
                    else if (mx >= 500 && mx < 596)
                    {
                        printf("compositor: reboot requested\n");
                        system_reboot();
                    }
                    else if (mx >= 604 && mx < 720)
                    {
                        printf("compositor: shutdown requested\n");
                        system_shutdown();
                    }
                    else if (mx >= 728 && mx < 820)
                    {
                        if (wl_launch_app("wl_browser.elf", "Web Browser") >= 0)
                            need_repaint = true;
                    }
                    else if (mx >= 828 && mx < 920)
                    {
                        if (wl_launch_app("wl_explorer.elf", "Files") >= 0)
                            need_repaint = true;
                    }
                    else if (mx >= 928 && mx < 1020)
                    {
                        if (wl_launch_app("wl_notes.elf", "Notes") >= 0)
                            need_repaint = true;
                    }
                    else if (mx >= (int)fb.width - 162 && mx < (int)fb.width - 6)
                    {
                        cursor_restore();
                        // export_bmp("SCREEN.BMP");
                        export_bmp_async("SCREEN.BMP");
                        need_repaint = true;
                    }
                }
                else
                {
                    for (int i = z_count - 1; i >= 0; i--)
                    {
                        int slot = z_order[i];
                        WlClientSlot *c = &clients[slot];
                        if (!c->active || !c->shm_pixels)
                            continue;
                        if (mx >= c->x && mx < c->x + c->w &&
                            my >= c->y && my < c->y + c->h + TITLE_H)
                        {
                            z_bring_to_front(slot);
                            need_repaint = true;

                            if (c->resizable &&
                                mx >= c->x + c->w - 16 &&
                                my >= c->y + TITLE_H + c->h - 16)
                            {
                                resize_slot = slot;
                                resize_mx0 = mx;
                                resize_my0 = my;
                                resize_w0 = c->w;
                                resize_h0 = c->h;
                                resize_new_w = c->w;
                                resize_new_h = c->h;
                            }
                            else if (my < c->y + TITLE_H)
                            {
                                if (mx >= c->x + c->w - 30)
                                {
                                    send_event(slot, WL_EVT_CLOSE, 0, 0, 0, 0);
                                }
                                else
                                {
                                    drag_slot = slot;
                                    drag_off_x = mx - c->x;
                                    drag_off_y = my - c->y;
                                }
                            }
                            else
                            {
                                send_event(slot, WL_EVT_POINTER_BUTTON,
                                           mx - c->x, my - (c->y + TITLE_H), ev.buttons, 1);
                            }
                            break;
                        }
                    }
                }
            }

            if (left_released)
            {
                if (resize_slot >= 0)
                {
                    int slot = resize_slot;
                    WlClientSlot *c = &clients[slot];
                    int old_w = c->w;
                    int old_h = c->h;
                    damage_window_at(c->x, c->y, old_w, old_h);
                    c->w = resize_new_w;
                    c->h = resize_new_h;
                    damage_window_at(c->x, c->y, c->w, c->h);
                    send_event(slot, WL_EVT_RESIZE, c->w, c->h, 0, 0);
                    resize_slot = -1;
                    need_repaint = true;
                }
                else
                {
                    drag_slot = -1;
                    if (z_count > 0)
                    {
                        int top = z_order[z_count - 1];
                        WlClientSlot *c = &clients[top];
                        send_event(top, WL_EVT_POINTER_BUTTON,
                                   mx - c->x, my - (c->y + TITLE_H), ev.buttons, 0);
                    }
                }
            }

            if (resize_slot >= 0)
            {
                int nw = resize_w0 + (mx - resize_mx0);
                int nh = resize_h0 + (my - resize_my0);
                clamp_surface_size(&nw, &nh);
                resize_new_w = nw;
                resize_new_h = nh;
            }
            else if (drag_slot >= 0 && clients[drag_slot].active)
            {
                int old_x = clients[drag_slot].x;
                int old_y = clients[drag_slot].y;

                clients[drag_slot].x = mx - drag_off_x;
                clients[drag_slot].y = my - drag_off_y;
                if (clients[drag_slot].y < PANEL_H)
                    clients[drag_slot].y = PANEL_H;

                // Repaint only the old and new window bounds, not the screen.
                damage_window_at(old_x, old_y,
                                 clients[drag_slot].w, clients[drag_slot].h);
                damage_window_at(clients[drag_slot].x, clients[drag_slot].y,
                                 clients[drag_slot].w, clients[drag_slot].h);
                need_repaint = true;
            }
            else if (z_count > 0)
            {
                int top = z_order[z_count - 1];
                WlClientSlot *c = &clients[top];
                if (mx >= c->x && mx < c->x + c->w &&
                    my >= c->y + TITLE_H && my < c->y + TITLE_H + c->h)
                {
                    send_event(top, WL_EVT_POINTER_MOTION,
                               mx - c->x, my - (c->y + TITLE_H), ev.buttons, 0);
                }
            }

            prev_buttons = ev.buttons;
        }

        if (need_repaint)
        {
            bool had_cursor = cursor_saved;
            int old_cx = cur_saved_x;
            int old_cy = cur_saved_y;

            // Erase the old cursor. This records its rectangle in cursor_dirty,
            // not in the scene damage rect.
            cursor_restore();

            if (dirty.valid)
            {
                paint_clip = dirty;

                // If the scene changed under the old or new cursor position,
                // include that cursor rectangle in the scene render so the
                // background saved by cursor_save_and_draw() is fresh.
                bool hit_old = had_cursor &&
                               rects_intersect(dirty.x0, dirty.y0, dirty.x1, dirty.y1,
                                               old_cx, old_cy, old_cx + CUR_W, old_cy + CUR_H);
                bool hit_new = rects_intersect(dirty.x0, dirty.y0, dirty.x1, dirty.y1,
                                               mx, my, mx + CUR_W, my + CUR_H);
                if (hit_old || hit_new)
                {
                    if (had_cursor)
                    {
                        if (old_cx < paint_clip.x0)
                            paint_clip.x0 = old_cx;
                        if (old_cy < paint_clip.y0)
                            paint_clip.y0 = old_cy;
                        if (old_cx + CUR_W > paint_clip.x1)
                            paint_clip.x1 = old_cx + CUR_W;
                        if (old_cy + CUR_H > paint_clip.y1)
                            paint_clip.y1 = old_cy + CUR_H;
                    }
                    if (mx < paint_clip.x0)
                        paint_clip.x0 = mx;
                    if (my < paint_clip.y0)
                        paint_clip.y0 = my;
                    if (mx + CUR_W > paint_clip.x1)
                        paint_clip.x1 = mx + CUR_W;
                    if (my + CUR_H > paint_clip.y1)
                        paint_clip.y1 = my + CUR_H;

                    if (paint_clip.x0 < 0)
                        paint_clip.x0 = 0;
                    if (paint_clip.y0 < 0)
                        paint_clip.y0 = 0;
                    if (paint_clip.x1 > (int)fb.width)
                        paint_clip.x1 = (int)fb.width;
                    if (paint_clip.y1 > (int)fb.height)
                        paint_clip.y1 = (int)fb.height;
                }

                paint_clip_active = true;
                render_scene(up_ms);
                paint_clip_active = false;
            }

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
        else
        {
            yield();
        }
    }

cleanup:
    for (int s = 0; s < MAX_SURFACES; s++)
    {
        if (clients[s].active)
        {
            send_event(s, WL_EVT_CLOSE, 0, 0, 0, 0);
            disconnect_client(s);
        }
    }
    if (kfd >= 0)
        close(kfd);
    if (rkfd >= 0)
        close(rkfd);
    if (mfd >= 0)
        close(mfd);
    close(fbfd);
    exit(0);
}