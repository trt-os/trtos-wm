// trtos_wm: window manager and compositor. The screen can be larger than our memory, so it is composed one screen row at
// a time into a band of rows that is written to /dev/fb0 in one call. Input comes from /dev/input0, and clients are
// separate processes talking over pipes (trtos_wm.h). Layout is in units of u pixels. Only rows marked dirty are
// recomposed. Each frame ends with a present ioctl, which waits for the display: that paces the loop to the refresh rate
// and means the screen never shows a half-composed frame.
#include <stdint.h>
#include "trtos_sys.h"
#include "trtos_wm.h"
#include "trtos_font.h"

#define MAXW 16384
#define MAXH 8192
#define MAXWIN 4
#define MAXCW 480   // largest client area, in pixels
#define MAXCH 300
#define BAND_PX 131072   // pixels in the band that is composed before each write (512 KiB)
#define MAX_DRAIN 64      // most extra wake-ups handled before the next frame is composed

#define RGB(r, g, b) (0xff000000u | (b) << 16 | (g) << 8 | (r))   // memory order R,G,B,A
#define COL_DESK RGB(32, 74, 98)
#define COL_PANEL RGB(48, 48, 58)
#define COL_EDGE RGB(96, 96, 112)
#define COL_BTN RGB(70, 110, 190)
#define COL_BTN_HOT RGB(100, 140, 220)
#define COL_BTN_DOWN RGB(40, 70, 140)
#define COL_FRAME RGB(16, 16, 24)
#define COL_TITLE RGB(60, 100, 180)
#define COL_TITLE_OFF RGB(100, 100, 112)
#define COL_CLOSE RGB(200, 60, 60)
#define COL_CLIENT RGB(16, 16, 24)
#define COL_WHITE RGB(255, 255, 255)
#define COL_BLACK RGB(0, 0, 0)

#define TB (11 * u)   // title bar height (including the frame's top edge)
#define PH (14 * u)   // panel height

struct rect { int x, y, w, h; };
struct win {
    int used, dead, pid, up, down;   // up: requests from the client, down: events to the client (our ends)
    int x, y, cw, ch;                // outer top-left, client area size
    const char *title;
    uint32_t hdr[4];                 // request header being received, and how many of its bytes we have
    int have;
    uint8_t *dst;                    // where the pixel payload goes
    int need, row0, rows;            // payload bytes still to come, and the rows they cover
};

static int W, H, u, cs;                 // screen size, UI unit, cursor scale
static int fb, in;
static int ptr_x, ptr_y, btn_down, drag = -1, drag_dx, drag_dy;
static struct win wins[MAXWIN];
static int order[MAXWIN], norder;       // window indices, bottom first; the last one has focus
static uint32_t surf[MAXWIN][MAXCW * MAXCH];
static uint32_t band[BAND_PX];
static uint32_t *line;                  // the row being composed: a row of band
static uint8_t dirty[MAXH];

static const char *const arrow[] = {
    "X", "XX", "X.X", "X..X", "X...X", "X....X", "X.....X", "X......X", "X.......X", "X........X",
    "X.....XXXXX", "X..X..X", "X.X X..X", "XX  X..X", "X    X..X", "     X..X", "      XX",
};
#define ARROW_H 17

// ---- geometry ----
static int ow(const struct win *w) { return w->cw + 2 * u; }
static int oh(const struct win *w) { return TB + w->ch + u; }
static struct rect outer(const struct win *w) { return (struct rect){w->x, w->y, ow(w), oh(w)}; }
static struct rect client(const struct win *w) { return (struct rect){w->x + u, w->y + TB, w->cw, w->ch}; }
static struct rect closebox(const struct win *w) { return (struct rect){w->x + ow(w) - 10 * u, w->y + 2 * u, 8 * u, 8 * u}; }
static int inside(struct rect r, int x, int y) { return x >= r.x && y >= r.y && x < r.x + r.w && y < r.y + r.h; }
static int text_width(const char *s, int scale) { int n = 0; while (s[n]) n++; return n ? (n * 6 - 1) * scale : 0; }
static struct rect launchbox(void) { return (struct rect){2 * u, H - PH + 2 * u, text_width("TRTOS!", u) + 8 * u, PH - 4 * u}; }

// ---- damage ----
static void damage(int y0, int y1) {
    if (y0 < 0) y0 = 0;
    if (y1 > H) y1 = H;
    for (int y = y0; y < y1; y++) dirty[y] = 1;
}
static void damage_win(const struct win *w) { damage(w->y, w->y + oh(w)); }

// ---- drawing one row: everything draws into line[], clipped to the screen ----
static void fill(int x0, int x1, uint32_t c) {
    if (x0 < 0) x0 = 0;
    if (x1 > W) x1 = W;
    for (int x = x0; x < x1; x++) line[x] = c;
}
static void blit(int x, const uint32_t *src, int n) {
    int skip = x < 0 ? -x : 0;
    if (x + n > W) n = W - x;
    if (n > skip) __builtin_memcpy(line + x + skip, src + skip, (n - skip) * 4);
}
static void text(int y, int x, int ty, int scale, const char *s, uint32_t c) {
    if (y < ty || y >= ty + 7 * scale) return;
    int gy = (y - ty) / scale;
    for (; *s; s++, x += 6 * scale) {
        uint8_t bits = trtos_glyph(*s)[gy];
        for (int gx = 0; gx < 5; gx++)
            if (bits >> (4 - gx) & 1) fill(x + gx * scale, x + (gx + 1) * scale, c);
    }
}
static void window_row(int y, int i, int focused) {
    const struct win *w = &wins[i];
    int ry = y - w->y;
    if (ry < 0 || ry >= oh(w)) return;
    fill(w->x, w->x + ow(w), COL_FRAME);
    if (ry < TB) {
        if (ry >= u) fill(w->x + u, w->x + ow(w) - u, focused ? COL_TITLE : COL_TITLE_OFF);
        text(y, w->x + 4 * u, w->y + u + 3 * u / 2, u, w->title, COL_WHITE);
        struct rect c = closebox(w);
        if (y >= c.y && y < c.y + c.h) {
            fill(c.x, c.x + c.w, COL_CLOSE);
            text(y, c.x + 3 * u / 2, c.y + u / 2, u, "X", COL_WHITE);
        }
    } else if (ry - TB < w->ch) {
        blit(w->x + u, surf[i] + (ry - TB) * w->cw, w->cw);
    }
}
static void panel_row(int y) {
    if (y < H - PH) return;
    fill(0, W, y == H - PH ? COL_EDGE : COL_PANEL);
    struct rect b = launchbox();
    if (y >= b.y && y < b.y + b.h) {
        int hot = inside(b, ptr_x, ptr_y);
        fill(b.x, b.x + b.w, btn_down && hot ? COL_BTN_DOWN : hot ? COL_BTN_HOT : COL_BTN);
        text(y, b.x + 4 * u, b.y + (b.h - 7 * u) / 2, u, "TRTOS!", COL_WHITE);
    }
}
static void cursor_row(int y) {
    if (y < ptr_y || y >= ptr_y + ARROW_H * cs) return;
    const char *row = arrow[(y - ptr_y) / cs];
    for (int i = 0; row[i]; i++)
        if (row[i] != ' ') fill(ptr_x + i * cs, ptr_x + (i + 1) * cs, row[i] == 'X' ? COL_BLACK : COL_WHITE);
}
static void compose_row(int y) {
    fill(0, W, COL_DESK);
    for (int k = 0; k < norder; k++) window_row(y, order[k], k == norder - 1);
    panel_row(y);
    cursor_row(y);
}
// Compose every dirty row, one band (a run of consecutive dirty rows) per write, then show the result.
static void flush(void) {
    int maxrows = BAND_PX / W, wrote = 0;
    for (int y = 0; y < H;) {
        if (!dirty[y]) { y++; continue; }
        int end = y;
        while (end < H && dirty[end] && end - y < maxrows) end++;
        for (int r = y; r < end; r++) {
            dirty[r] = 0;
            line = band + (r - y) * W;
            compose_row(r);
        }
        SYS(lseek, fb, y * W * 4, TRTOS_SEEK_SET);
        SYS(write, fb, band, (end - y) * W * 4);
        wrote = 1;
        y = end;
    }
    if (wrote) SYS(ioctl, fb, TRTOS_FBIO_PRESENT, 0);   // returns after the next display frame
}

// ---- windows ----
// Send an event to a client, unless its pipe is full (a stuck client must never block the WM).
static void send(const struct win *w, uint32_t type, uint32_t a, uint32_t b, uint32_t c) {
    struct pollfd p = {w->down, TRTOS_POLLOUT, 0};
    uint32_t msg[4] = {type, a, b, c};
    if (SYS(trtos_poll, &p, 1, 0) > 0 && (p.revents & TRTOS_POLLOUT)) SYS(write, w->down, msg, 16);
}
static void focus(int i) {   // raise window i
    if (norder && order[norder - 1] == i) return;
    if (norder) damage_win(&wins[order[norder - 1]]);
    int k = 0;
    while (order[k] != i) k++;
    for (; k < norder - 1; k++) order[k] = order[k + 1];
    order[norder - 1] = i;
    damage_win(&wins[i]);
}
static void destroy(int i) {
    struct win *w = &wins[i];
    damage_win(w);
    SYS(close, w->up, 0, 0);
    SYS(close, w->down, 0, 0);
    w->used = 0;
    if (drag == i) drag = -1;
    int n = 0;
    for (int k = 0; k < norder; k++) if (order[k] != i) order[n++] = order[k];
    norder = n;
    if (norder) damage_win(&wins[order[norder - 1]]);   // the new top gets the focus colours
}
static void launch(const char *path, const char *title) {
    int i = 0;
    while (i < MAXWIN && wins[i].used) i++;
    if (i == MAXWIN) return;
    int up[2], down[2];
    if (SYS(pipe2, up, 0, 0) < 0) return;
    if (SYS(pipe2, down, 0, 0) < 0) { SYS(close, up[0], 0, 0); SYS(close, up[1], 0, 0); return; }
    int pid = SYS4(trtos_spawn, path, down[0], up[1], 2);   // the client gets: events on 0, requests on 1, console on 2
    SYS(close, down[0], 0, 0);                               // the child holds its own references now
    SYS(close, up[1], 0, 0);
    if (pid < 0) { SYS(close, up[0], 0, 0); SYS(close, down[1], 0, 0); return; }
    struct win *w = &wins[i];
    *w = (struct win){.used = 1, .pid = pid, .up = up[0], .down = down[1], .title = title};
    w->cw = W * 3 / 5 < MAXCW ? W * 3 / 5 : MAXCW;
    w->ch = H * 3 / 5 < MAXCH ? H * 3 / 5 : MAXCH;
    for (int p = 0; p < w->cw * w->ch; p++) surf[i][p] = COL_CLIENT;
    w->x = (W - ow(w)) / 2 + norder * 12 * u;             // cascade
    w->y = (H - PH - oh(w)) / 2 + norder * 12 * u;
    if (w->y < 0) w->y = 0;
    if (norder) damage_win(&wins[order[norder - 1]]);
    order[norder++] = i;
    damage_win(w);
    send(w, TRTOS_WM_EV_CONFIGURE, w->cw, w->ch, 0);
}

// Read some of a client's requests (only called when its pipe is readable, so this never blocks).
static void client_read(int i) {
    struct win *w = &wins[i];
    if (!w->need) {
        int n = SYS(read, w->up, (char *)w->hdr + w->have, 16 - w->have);
        if (n <= 0) { w->dead = 1; return; }               // end of file: the client exited
        if ((w->have += n) < 16) return;
        w->have = 0;
        uint32_t row = w->hdr[1], rows = w->hdr[2];
        if (w->hdr[0] != TRTOS_WM_REQ_PIXELS || rows > (uint32_t)w->ch || row > (uint32_t)w->ch - rows) { w->dead = 1; return; }
        w->row0 = row;
        w->rows = rows;
        w->dst = (uint8_t *)surf[i] + row * w->cw * 4;
        w->need = rows * w->cw * 4;
    } else {
        int n = SYS(read, w->up, w->dst, w->need);
        if (n <= 0) { w->dead = 1; return; }
        w->dst += n;
        if ((w->need -= n) == 0) damage(w->y + TB + w->row0, w->y + TB + w->row0 + w->rows);
    }
}

// ---- input ----
static int window_at(int x, int y) {
    for (int k = norder - 1; k >= 0; k--) if (inside(outer(&wins[order[k]]), x, y)) return order[k];
    return -1;
}
static void on_motion(int x, int y) {
    struct rect b = launchbox();
    int was = inside(b, ptr_x, ptr_y);
    damage(ptr_y, ptr_y + ARROW_H * cs);
    ptr_x = x;
    ptr_y = y;
    damage(ptr_y, ptr_y + ARROW_H * cs);
    if (was != inside(b, x, y)) damage(b.y, b.y + b.h);
    if (drag >= 0) {
        struct win *w = &wins[drag];
        damage_win(w);
        w->x = x - drag_dx;
        w->y = y - drag_dy;
        if (w->y > H - PH - TB) w->y = H - PH - TB;       // the title bar stays reachable
        if (w->y < 0) w->y = 0;
        if (w->x > W - 3 * TB) w->x = W - 3 * TB;
        if (w->x < 3 * TB - ow(w)) w->x = 3 * TB - ow(w);
        damage_win(w);
    }
}
static void on_button(int pressed, int button, int x, int y) {
    struct rect b = launchbox();
    if (button == 0 && pressed && inside(b, x, y)) { btn_down = 1; damage(b.y, b.y + b.h); return; }
    if (button == 0 && !pressed) {
        drag = -1;
        if (btn_down) {
            btn_down = 0;
            damage(b.y, b.y + b.h);
            if (inside(b, x, y)) launch("/bin/trtos_hello", "TRTOS_HELLO");
            return;
        }
    }
    int i = y < H - PH ? window_at(x, y) : -1;
    if (i < 0) return;
    if (pressed) {
        focus(i);
        if (button == 0 && inside(closebox(&wins[i]), x, y)) { send(&wins[i], TRTOS_WM_EV_CLOSE, 0, 0, 0); return; }
        if (button == 0 && y < wins[i].y + TB) { drag = i; drag_dx = x - wins[i].x; drag_dy = y - wins[i].y; return; }
    }
    struct rect c = client(&wins[i]);
    if (inside(c, x, y)) send(&wins[i], TRTOS_WM_EV_BUTTON, x - c.x, y - c.y, button | (pressed ? TRTOS_WM_PRESSED : 0));
}
static void read_input(void) {
    int32_t ev[4 * 32];   // { type, x, y, code } records
    int n = SYS(read, in, ev, sizeof ev) / 16;
    for (int i = 0; i < n; i++) {
        int32_t type = ev[i * 4], x = ev[i * 4 + 1], y = ev[i * 4 + 2], code = ev[i * 4 + 3];
        if (type == TRTOS_EV_MOTION) on_motion(x, y);
        else if (type == TRTOS_EV_BUTTON_DOWN || type == TRTOS_EV_BUTTON_UP) {
            on_motion(x, y);
            on_button(type == TRTOS_EV_BUTTON_DOWN, code, x, y);
        } else if (norder)   // keys go to the focused window
            send(&wins[order[norder - 1]], TRTOS_WM_EV_KEY, code, 0, type == TRTOS_EV_KEY_DOWN ? TRTOS_WM_PRESSED : 0);
    }
}

// Wait up to timeout ms (-1 = forever) for input or client requests, handle them, and drop dead clients.
// Returns how many fds were ready. Only marks damage; nothing is drawn here.
static int pump(int timeout) {
    struct pollfd fds[1 + MAXWIN];
    int who[1 + MAXWIN], n = 0;
    fds[n] = (struct pollfd){in, TRTOS_POLLIN, 0};
    who[n++] = -1;
    for (int i = 0; i < MAXWIN; i++)
        if (wins[i].used) { fds[n] = (struct pollfd){wins[i].up, TRTOS_POLLIN, 0}; who[n++] = i; }
    int ready = SYS(trtos_poll, fds, n, timeout);
    for (int k = 0; k < n && ready > 0; k++) {
        if (!fds[k].revents) continue;
        if (who[k] < 0) read_input();
        else client_read(who[k]);
    }
    for (int i = 0; i < MAXWIN; i++) if (wins[i].used && wins[i].dead) destroy(i);
    return ready;
}

__attribute__((export_name("trtos_start")))
void trtos_start(void) {
    int size[2];
    fb = SYS(openat, TRTOS_AT_FDCWD, "/dev/fb0", TRTOS_O_WRONLY);
    in = SYS(openat, TRTOS_AT_FDCWD, "/dev/input0", TRTOS_O_RDONLY);
    if (fb < 0 || in < 0 || SYS(ioctl, fb, TRTOS_FBIOGET_SIZE, size) < 0 || size[0] > MAXW || size[1] > MAXH) SYS(exit, 1, 0, 0);
    W = size[0];
    H = size[1];
    u = H / 360 < W / 640 ? H / 360 : W / 640;
    if (u < 1) u = 1;
    cs = (u + 1) / 2;
    ptr_x = W / 2;
    ptr_y = H / 2;
    damage(0, H);
    for (;;) {
        flush();
        int ready = pump(-1);                                          // sleep until there is something to do
        for (int spin = 0; ready > 0 && spin < MAX_DRAIN; spin++) ready = pump(0);   // then take everything already waiting
        while (SYS4(wait4, -1, 0, TRTOS_WNOHANG, 0) > 0);              // reap clients that have exited
    }
}
