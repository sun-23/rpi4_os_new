// Simple Wayland web browser: address bar + HTML text renderer.
// HTTP/HTTPS via the user-space TLS client; <style>/<script> are skipped.
#include "wl_client.h"
#include "wl_font.h"
#include "tls/http_client.h"
#include <stdlib.h>
#include <string.h>

#define SURF_W 760
#define SURF_H 520
#define ADDR_H 34
#define PAD 8
#define CELL_W (WL_GLYPH_W + 3)
#define CELL_H (WL_GLYPH_H + 5)
#define TXT_Y (ADDR_H + 8)
#define COLS ((SURF_W - 2 * PAD - 14) / CELL_W)
#define ROWS ((SURF_H - TXT_Y - PAD) / CELL_H)
#define MAX_LINES 512
#define PAGE_MAX 65536

#define COL_BG 0xFF0B1120
#define COL_FG 0xFFE2E8F0
#define COL_DIM 0xFF64748B
#define COL_ADDR 0xFF111827
#define COL_CURSOR 0xFFF8FAFC
#define COL_ACCENT 0xFF38BDF8
#define COL_SCROLL_BG 0xFF111827
#define COL_SCROLL_THUMB 0xFF64748B

static WlSurface surf;
static char page[PAGE_MAX];
static char lines[MAX_LINES][COLS + 1];
static int nlines = 1;
static int doc_row = 0;
static int doc_col = 0;
static int top = 0;

static char url[128] = "https://example.com/";
static bool editing = true;
static bool url_selected = true;
static bool loading = false;
static bool scroll_drag = false;
static u8 *test_ca = NULL;
static usize test_ca_len = 0;

static int str_len(const char *s)
{
    int n = 0;
    while (s[n])
        n++;
    return n;
}

static char lower_ch(char c)
{
    return (c >= 'A' && c <= 'Z') ? (char)(c + 32) : c;
}

static bool ci_prefix(const char *s, const char *t)
{
    while (*t)
    {
        if (lower_ch(*s) != lower_ch(*t))
            return false;
        s++;
        t++;
    }
    return true;
}

static int find_ci(const char *h, int len, const char *needle, int from)
{
    int n = str_len(needle);
    for (int i = from; i + n <= len; i++)
        if (ci_prefix(h + i, needle))
            return i;
    return -1;
}

static void doc_clear(void)
{
    nlines = 1;
    doc_row = 0;
    doc_col = 0;
    lines[0][0] = 0;
    top = 0;
}

static void doc_newline(void)
{
    if (doc_row + 1 >= MAX_LINES)
        return;
    doc_row++;
    doc_col = 0;
    lines[doc_row][0] = 0;
    if (doc_row + 1 > nlines)
        nlines = doc_row + 1;
}

static void doc_putc(char c)
{
    if (c == '\n' || c == '\r')
    {
        doc_newline();
        return;
    }
    if (c == ' ' && (doc_col == 0 ||
        (doc_col > 0 && lines[doc_row][doc_col - 1] == ' ')))
        return;
    if (doc_col >= COLS)
        doc_newline();
    lines[doc_row][doc_col++] = c;
    lines[doc_row][doc_col] = 0;
}

static void doc_puts(const char *s)
{
    while (*s)
        doc_putc(*s++);
}

static void doc_putint(int v)
{
    char tmp[12];
    int n = 0;
    if (v < 0)
    {
        doc_putc('-');
        v = -v;
    }
    if (!v)
    {
        doc_putc('0');
        return;
    }
    while (v && n < (int)sizeof(tmp))
    {
        tmp[n++] = (char)('0' + v % 10);
        v /= 10;
    }
    while (n)
        doc_putc(tmp[--n]);
}

static void parse_doc(const char *h, int len)
{
    doc_clear();
    int i = 0;

    while (i < len && nlines < MAX_LINES - 1)
    {
        if (h[i] == '<')
        {
            if (ci_prefix(h + i, "<script"))
            {
                int e = find_ci(h, len, "</script", i + 7);
                i = (e >= 0) ? e + 8 : len;
                doc_newline();
                continue;
            }
            if (ci_prefix(h + i, "<style"))
            {
                int e = find_ci(h, len, "</style", i + 6);
                i = (e >= 0) ? e + 7 : len;
                doc_newline();
                continue;
            }
            if (ci_prefix(h + i, "<head"))
            {
                int e = find_ci(h, len, "</head", i + 5);
                i = (e >= 0) ? e + 6 : len;
                doc_newline();
                continue;
            }
            if (ci_prefix(h + i, "<!--"))
            {
                int e = find_ci(h, len, "-->", i + 4);
                i = (e >= 0) ? e + 3 : len;
                continue;
            }

            const char *tag = h + i + 1;
            if (*tag == '/')
                tag++;
            bool block = ci_prefix(tag, "p") || ci_prefix(tag, "br") ||
                         ci_prefix(tag, "h1") || ci_prefix(tag, "h2") ||
                         ci_prefix(tag, "h3") || ci_prefix(tag, "h4") ||
                         ci_prefix(tag, "h5") || ci_prefix(tag, "h6") ||
                         ci_prefix(tag, "li") || ci_prefix(tag, "tr") ||
                         ci_prefix(tag, "div") || ci_prefix(tag, "table");

            while (i < len && h[i] != '>')
                i++;
            if (i < len)
                i++;
            if (block)
                doc_newline();
            continue;
        }

        char c = h[i++];
        if (c == '\r')
            continue;
        if (c == '\n' || c == '\t')
            c = ' ';
        if (c == '&')
        {
            const char *semi = 0;
            for (int j = i; j < len && j < i + 10; j++)
            {
                if (h[j] == ';')
                {
                    semi = h + j;
                    break;
                }
                if (h[j] == ' ' || h[j] == '<')
                    break;
            }
            if (semi)
            {
                if (ci_prefix(h + i - 1, "&amp;")) c = '&';
                else if (ci_prefix(h + i - 1, "&lt;")) c = '<';
                else if (ci_prefix(h + i - 1, "&gt;")) c = '>';
                else if (ci_prefix(h + i - 1, "&quot;")) c = '"';
                else if (ci_prefix(h + i - 1, "&#39;")) c = '\'';
                else if (ci_prefix(h + i - 1, "&nbsp;")) c = ' ';
                else c = ' ';
                i = (int)(semi - h) + 1;
            }
        }
        doc_putc(c);
    }
}

static void scroll_clamp(void)
{
    int max_top = nlines - ROWS;
    if (max_top < 0)
        max_top = 0;
    if (top < 0)
        top = 0;
    if (top > max_top)
        top = max_top;
}

static void scroll_to(int y)
{
    int ty = TXT_Y;
    int th = SURF_H - TXT_Y - PAD;
    int max_top = nlines - ROWS;
    if (max_top < 0)
        max_top = 0;
    if (max_top == 0)
    {
        top = 0;
        return;
    }
    int v = y - ty;
    if (v < 0)
        v = 0;
    if (v > th)
        v = th;
    top = (v * max_top) / (th > 0 ? th : 1);
    scroll_clamp();
}

static void render(void)
{
    wl_buf_fill_rect(surf.pixels, SURF_W, SURF_W, SURF_H,
                     0, 0, SURF_W, SURF_H, COL_BG);

    // Address bar
    wl_buf_fill_rect(surf.pixels, SURF_W, SURF_W, SURF_H,
                     0, 0, SURF_W, ADDR_H, COL_ADDR);
    wl_buf_fill_rect(surf.pixels, SURF_W, SURF_W, SURF_H,
                     0, ADDR_H - 2, SURF_W, 2, COL_DIM);

    int x = PAD;
    int y = (ADDR_H - WL_GLYPH_H) / 2;
    const char *label = "URL: ";
    for (int i = 0; label[i]; i++, x += CELL_W)
        wl_buf_draw_char(surf.pixels, SURF_W, SURF_W, SURF_H,
                         x, y, label[i], COL_ACCENT);

    int ulen = str_len(url);
    for (int i = 0; i < ulen && x < SURF_W - PAD - CELL_W; i++, x += CELL_W)
        wl_buf_draw_char(surf.pixels, SURF_W, SURF_W, SURF_H,
                         x, y, url[i], COL_FG);
    if (editing && x < SURF_W - PAD - CELL_W)
        wl_buf_fill_rect(surf.pixels, SURF_W, SURF_W, SURF_H,
                         x, y + WL_GLYPH_H + 1, WL_GLYPH_W, 2, COL_CURSOR);

    if (loading)
    {
        const char *msg = "Loading...";
        int mx = SURF_W - PAD - str_len(msg) * CELL_W;
        if (mx > x + CELL_W)
            for (int i = 0; msg[i]; i++)
                wl_buf_draw_char(surf.pixels, SURF_W, SURF_W, SURF_H,
                                 mx + i * CELL_W, y, msg[i], COL_ACCENT);
    }

    // Content
    for (int r = 0; r < ROWS; r++)
    {
        int line = top + r;
        if (line < 0 || line >= nlines)
            continue;
        for (int c = 0; c < COLS && lines[line][c]; c++)
            wl_buf_draw_char(surf.pixels, SURF_W, SURF_W, SURF_H,
                             PAD + c * CELL_W, TXT_Y + r * CELL_H,
                             lines[line][c], COL_FG);
    }

    // Scrollbar
    if (nlines > ROWS)
    {
        int sx = SURF_W - PAD - 8;
        int sy = TXT_Y;
        int sh = SURF_H - TXT_Y - PAD;
        wl_buf_fill_rect(surf.pixels, SURF_W, SURF_W, SURF_H,
                         sx, sy, 8, sh, COL_SCROLL_BG);
        int thumb_h = (ROWS * sh) / nlines;
        if (thumb_h < 20)
            thumb_h = 20;
        int max_top = nlines - ROWS;
        int thumb_y = sy + ((sh - thumb_h) * top) /
                           (max_top > 0 ? max_top : 1);
        wl_buf_fill_rect(surf.pixels, SURF_W, SURF_W, SURF_H,
                         sx + 1, thumb_y, 6, thumb_h, COL_SCROLL_THUMB);
    }

    wl_commit(&surf, 0, 0, SURF_W, SURF_H);
}

static u8 *browser_load_ca(usize *out_len)
{
    *out_len = 0;
    FILE *f = fopen("/TESTCA.PEM", "r");
    if (!f)
        return NULL;
    fseek(f, 0, SEEK_END);
    long sz = ftell(f);
    fseek(f, 0, SEEK_SET);
    if (sz <= 0)
    {
        fclose(f);
        return NULL;
    }
    u8 *buf = malloc((usize)sz + 1);
    if (!buf)
    {
        fclose(f);
        return NULL;
    }
    usize n = fread(buf, 1, (usize)sz, f);
    fclose(f);
    if (n != (usize)sz)
    {
        free(buf);
        return NULL;
    }
    buf[n] = 0;
    *out_len = n + 1;
    return buf;
}

static void ensure_https_time(void)
{
    if (os_get_time() == 0)
    {
        if (net_sntp() != 0)
            os_set_time(1797484800ULL);
    }
}

static void load_url(void)
{
    if (!url[0])
        return;

    editing = true;
    url_selected = false;
    loading = true;
    render();

    net_autoload();
    if (net_configured() <= 0)
        net_dhcp();
    ensure_https_time();

    HttpOptions opt;
    memset(&opt, 0, sizeof(opt));
    opt.timeout_ms = 20000;
    opt.max_body_bytes = PAGE_MAX - 1;
    opt.ca_pem = test_ca;
    opt.ca_pem_len = test_ca_len;
    opt.skip_sntp = true;

    HttpResponse resp;
    memset(&resp, 0, sizeof(resp));
    int rc = http_get(url, &resp, &opt);

    if (rc != HTTP_OK)
    {
        doc_clear();
        doc_puts("Error ");
        doc_putint(rc);
        if (resp.status_code)
        {
            doc_puts(" (status ");
            doc_putint(resp.status_code);
            doc_puts(")");
        }
        doc_newline();
        doc_puts("HTTP/HTTPS text browser; JavaScript/CSS layout are not supported.");
    }
    else
    {
        usize n = resp.body_len;
        if (n > PAGE_MAX - 1)
            n = PAGE_MAX - 1;
        if (resp.body && n)
            memcpy(page, resp.body, n);
        page[n] = 0;
        parse_doc(page, (int)n);
    }

    http_response_free(&resp);
    loading = false;
    top = 0;
    scroll_clamp();
    render();
}

static void url_putc(char c)
{
    int n = str_len(url);
    if (url_selected)
    {
        n = 0;
        url_selected = false;
    }
    if (c >= 0x20 && c <= 0x7E && n < (int)sizeof(url) - 1)
    {
        url[n] = c;
        url[n + 1] = 0;
    }
}

static void url_backspace(void)
{
    int n = str_len(url);
    if (n > 0 && !url_selected)
        url[n - 1] = 0;
}

void _start(void)
{
    doc_clear();

    if (!wl_create_surface(&surf, 1, SURF_W, SURF_H, "Web Browser"))
        exit(1);

    test_ca = browser_load_ca(&test_ca_len);
    load_url();

    while (1)
    {
        WlMsg ev;
        bool dirty = false;

        while (wl_poll_event(&ev))
        {
            if (ev.opcode == WL_EVT_KEY && editing)
            {
                char ch = (char)ev.a;
                if (ch == '\r' || ch == '\n')
                {
                    load_url();
                    continue;
                }
                if (ch == '\b' || ch == 0x7F)
                    url_backspace();
                else
                    url_putc(ch);
                dirty = true;
            }
            else if (ev.opcode == WL_EVT_RAWKEY && ev.b)
            {
                u8 usage = (u8)ev.a;
                if (usage == 0x4B) // PageUp
                {
                    top -= ROWS - 1;
                    scroll_clamp();
                    dirty = true;
                }
                else if (usage == 0x4E) // PageDown
                {
                    top += ROWS - 1;
                    scroll_clamp();
                    dirty = true;
                }
                else if (usage == 0x28 && editing) // Enter
                {
                    load_url();
                    continue;
                }
                else if (usage == 0x2A && editing) // Backspace
                {
                    url_backspace();
                    dirty = true;
                }
            }
            else if (ev.opcode == WL_EVT_POINTER_BUTTON)
            {
                int lx = ev.a;
                int ly = ev.b;
                if (ly >= 0 && ly < ADDR_H)
                {
                    editing = true;
                    url_selected = true;
                    dirty = true;
                }
                else if (lx >= SURF_W - PAD - 16 && ly >= TXT_Y)
                {
                    editing = false;
                    if (ev.d)
                    {
                        scroll_drag = true;
                        scroll_to(ly);
                    }
                    else
                    {
                        scroll_drag = false;
                    }
                    dirty = true;
                }
                else
                {
                    editing = false;
                    dirty = true;
                }
            }
            else if (ev.opcode == WL_EVT_POINTER_MOTION && scroll_drag)
            {
                if (ev.c & 1)
                {
                    scroll_to(ev.b);
                    dirty = true;
                }
                else
                {
                    scroll_drag = false;
                }
            }
            else if (ev.opcode == WL_EVT_CLOSE)
            {
                wl_destroy_surface(&surf);
                exit(0);
            }
        }

        if (dirty)
            render();
        yield();
    }
}
