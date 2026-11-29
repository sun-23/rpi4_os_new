// Wayland Display Server + Window Manager + Panel
/* 
    1. Zero-Copy Surface Composition: อ่านพิกเซลจาก u32 *shm_pixels ของ Client โดยตรง
    2. wf-panel-pi Top Bar: ปุ่มเปิดแอปใหม่ (+Term, +Paint), รายชื่อหน้าต่าง, นาฬิกา Uptime, และปุ่ม Save BMP
    3. Server-Side Decorations (SSD): กรอบหน้าต่าง, แถบย้ายหน้าต่าง (Drag), ปุ่มปิด (X) 
    ที่ส่ง WL_EVT_CLOSE ให้ Client, และ 12×16 Software Cursor Save/Restore
*/
#include "wl_proto.h"
#include "wl_font.h"

// errno values for non-blocking I/O
#ifndef EAGAIN
#define EAGAIN 11
#endif
#ifndef EWOULDBLOCK
#define EWOULDBLOCK 11
#endif

#define MAX_SURFACES 6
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
    char title[24];
} WlClientSlot;

static FbInfo fb;
static u8 *frontbuf;
static u8 *backbuf;
static DirtyRect dirty;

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
            dst[x] = src[x];
    }
    dirty.valid = false;
}

static void back_rect(int x, int y, int w, int h, u32 col)
{
    wl_buf_fill_rect((u32 *)backbuf, (int)(fb.pitch / 4), (int)fb.width, (int)fb.height, x, y, w, h, col);
    damage_add(x, y, x + w, y + h);
}

static void back_text(int x, int y, const char *s, u32 col)
{
    wl_buf_draw_str((u32 *)backbuf, (int)(fb.pitch / 4), (int)fb.width, (int)fb.height, x, y, s, col);
    damage_add(x, y, x + (int)strlen(s) * (WL_GLYPH_W + 3), y + WL_GLYPH_H);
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
    damage_add(cur_saved_x, cur_saved_y, cur_saved_x + CUR_W, cur_saved_y + CUR_H);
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
    damage_add(mx, my, mx + CUR_W, my + CUR_H);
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
    for (int i = pos; i < z_count - 1; i++)
        z_order[i] = z_order[i + 1];
    z_order[z_count - 1] = slot;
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

static void wl_spawn_client(const char *elf_name, const char *title)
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
        return;

    int s2c[2], c2s[2];
    if (pipe2(s2c, O_NONBLOCK) < 0 || pipe2(c2s, O_NONBLOCK) < 0)
        return;

    int pid = fork();
    if (pid < 0)
    {
        close(s2c[0]);
        close(s2c[1]);
        close(c2s[0]);
        close(c2s[1]);
        return;
    }

    if (pid == 0)
    {
        // Child: set up Wayland protocol pipes on fd 3 (in) and fd 4 (out)
        dup2(s2c[0], 3);  // Compositor -> Client (read)
        dup2(c2s[1], 4);  // Client -> Compositor (write)

        // Close ALL unused pipe fds in child to avoid EOF issues
        close(s2c[0]);
        close(s2c[1]);
        close(c2s[0]);
        close(c2s[1]);

        for (int fd = 5; fd < 16; fd++)
            close(fd);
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
    c->x = next_spawn_x;
    c->y = next_spawn_y;
    c->w = 0;
    c->h = 0;
    if (title)
        strcpy(c->title, title);
    else
        strcpy(c->title, elf_name);

    next_spawn_x += 36;
    next_spawn_y += 32;
    if (next_spawn_x > 220)
        next_spawn_x = 30;
    if (next_spawn_y > 160)
        next_spawn_y = 54;

    z_order[z_count++] = slot;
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

    // Zero-copy blit directly from Client's shared memory pages into Backbuffer
    int cy0 = c->y + TITLE_H;
    for (int py = 0; py < c->h; py++)
    {
        int sy = cy0 + py;
        if (sy < PANEL_H || sy >= (int)fb.height)
            continue;
        u32 *dst = (u32 *)(backbuf + (u32)sy * fb.pitch);
        const u32 *src = c->shm_pixels + py * c->w;
        for (int px = 0; px < c->w; px++)
        {
            int sx = c->x + px;
            if (sx >= 0 && sx < (int)fb.width)
                dst[sx] = src[px];
        }
    }
    damage_add(c->x, cy0, c->x + c->w, cy0 + c->h);
}

static void render_scene(u64 uptime_ms)
{
    back_rect(0, PANEL_H, (int)fb.width, (int)fb.height - PANEL_H, COL_WALLPAPER);
    for (int i = 0; i < z_count; i++)
    {
        draw_surface_window(z_order[i], i == z_count - 1);
    }
    draw_top_panel(uptime_ms);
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
    write(fd, hdr, 54);

    static u8 bmp_chunk[32768];
    u32 chunk_pos = 0;

    for (int y = (int)h - 1; y >= 0; y--)
    {
        if (chunk_pos + row_bytes > sizeof(bmp_chunk))
        {
            write(fd, bmp_chunk, chunk_pos);
            chunk_pos = 0;
        }
        const u32 *src = (const u32 *)(src_fb + (u32)y * fb.pitch);
        u8 *dst = bmp_chunk + chunk_pos;
        for (u32 x = 0; x < w; x++)
        {
            u32 argb = src[x];
            dst[x * 3 + 0] = (u8)(argb & 0xFFU);
            dst[x * 3 + 1] = (u8)((argb >> 8) & 0xFFU);
            dst[x * 3 + 2] = (u8)((argb >> 16) & 0xFFU);
        }
        for (u32 p = w * 3; p < row_bytes; p++)
            dst[p] = 0;
        chunk_pos += row_bytes;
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
    frontbuf = (u8 *)mmap(0, fb_bytes, PROT_READ | PROT_WRITE, MAP_SHARED, fbfd, 0);
    backbuf = (u8 *)sbrk((int)fb_bytes);
    if (frontbuf == (u8 *)-1 || backbuf == (u8 *)-1)
    {
        printf("compositor: buffer alloc failed\n");
        exit(1);
    }
    printf("compositor: buffers allocated\n");

    int mfd = open("/dev/mouse0", O_RDONLY | O_NONBLOCK);
    int kfd = open("/dev/console", O_RDONLY | O_NONBLOCK);
    printf("compositor: mouse fd=%d, kbd fd=%d\n", mfd, kfd);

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
        SysInfo si;
        u64 up_ms = (sysinfo(&si) == 0) ? si.uptime : 0;
        if (up_ms / 1000ULL != last_sec)
        {
            last_sec = up_ms / 1000ULL;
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
                        strcpy(clients[s].title, req.title);
                        need_repaint = true;
                    }
                }
                else if (req.opcode == WL_REQ_COMMIT)
                {
                    need_repaint = true;
                }
                else if (req.opcode == WL_REQ_DESTROY)
                {
                    disconnect_client(s);
                    need_repaint = true;
                    break;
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

        // 2. Forward keyboard input to focused Wayland client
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
                        wl_spawn_client("wl_term.elf", "Pi Terminal (sh)");
                    else if (mx >= 258 && mx < 376)
                        wl_spawn_client("wl_paint.elf", "Wayland Paint");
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

                            if (my < c->y + TITLE_H)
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
                drag_slot = -1;
                if (z_count > 0)
                {
                    int top = z_order[z_count - 1];
                    WlClientSlot *c = &clients[top];
                    send_event(top, WL_EVT_POINTER_BUTTON,
                               mx - c->x, my - (c->y + TITLE_H), ev.buttons, 0);
                }
            }

            if (drag_slot >= 0 && clients[drag_slot].active)
            {
                clients[drag_slot].x = mx - drag_off_x;
                clients[drag_slot].y = my - drag_off_y;
                if (clients[drag_slot].y < PANEL_H)
                    clients[drag_slot].y = PANEL_H;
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
    if (mfd >= 0)
        close(mfd);
    close(fbfd);
    exit(0);
}