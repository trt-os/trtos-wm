// trtos_wm: window manager and compositor. The screen can be larger than our memory, so it is composed one screen row at
// a time into a band of rows that is written to /dev/fb0 in one call. Input comes from /dev/input0, and clients are
// separate processes talking over pipes (trtos_wm.h). Layout is in units of u pixels. Only rows marked dirty are
// recomposed. Each frame ends with a present ioctl, which waits for the display: that paces the loop to the refresh rate
// and means the screen never shows a half-composed frame. Windows come in three kinds: normal (decorated, started by the
// panel), the panel (frameless strip along the bottom, started by the WM at boot) and one popup (frameless, opened by the panel).
#include <stdint.h>
#include "trtos_sys.h"
#include "trtos_wm.h"
#include "trtos_gfx.h"   // shared library: libtrtos_gfx.so

#define MAXW 16384
#define MAXH 8192
#define MAXWIN TRTOS_WM_MAX_WINDOWS   // normal windows; slots 0..MAXWIN-1
#define PANEL MAXWIN            // slot of the panel
#define POPUP (MAXWIN + 1)      // slot of the popup
#define NWIN (MAXWIN + 2)
#define MAXCW TRTOS_WM_MAX_CW   // largest client area, in pixels
#define MAXCH TRTOS_WM_MAX_CH
#define MINCW TRTOS_WM_MIN_CW
#define MINCH TRTOS_WM_MIN_CH
#define BAND_PX 131072   // pixels in the band that is composed before each write (512 KiB)
#define MAX_DRAIN 64      // most extra wake-ups handled before the next frame is composed

#define RGB(r, g, b) (0xff000000u | (b) << 16 | (g) << 8 | (r))   // memory order R,G,B,A
#define COL_DESK RGB(32, 74, 98)
#define COL_PANEL RGB(48, 48, 58)   // the strip kept for the panel, until the panel has drawn
#define COL_EDGE RGB(96, 96, 112)
#define COL_FRAME RGB(16, 16, 24)
#define COL_TITLE RGB(60, 100, 180)
#define COL_TITLE_OFF RGB(100, 100, 112)
#define COL_CLOSE RGB(200, 60, 60)
#define COL_CLIENT RGB(16, 16, 24)
#define COL_WHITE RGB(255, 255, 255)
#define COL_BLACK RGB(0, 0, 0)

#define TB (11 * u)   // title bar height (including the frame's top edge)
#define PH (14 * u)   // panel height: the strip along the bottom of the screen that windows keep out of
#define BB (6 * u)    // bottom bar height: the frame's bottom edge, with the resize grip at its right end

struct rect { int x, y, w, h; };
enum { KIND_NORMAL, KIND_PANEL, KIND_POPUP };
struct win {
    int used, dead, pid, up, down;   // up: requests from the client, down: events to the client (our ends)
    int kind, shown;                 // shown: has been drawn at least once (a popup is invisible before that)
    int x, y, cw, ch;                // outer top-left, client area size
    int maxcw, maxch;                // largest client area this window can have: a pixel request bigger than that ends the connection
    int bx, by;                      // popup: screen position of its bottom-left corner, which stays put when it resizes
    uint32_t *px;                    // the client's pixels, cw * ch
    char title[24];
    uint32_t hdr[4];                 // request header being received, and how many of its bytes we have
    int have;
    uint8_t *dst;                    // where the payload goes
    int need, row0, rows, keep;      // payload bytes still to come, the pixel rows they cover, and whether to keep them (else drop)
    int req, plen;                   // type of the request whose payload is coming; path length for LAUNCH/POPUP
    char path[TRTOS_WM_PATH_MAX + 1];
    int cfg_pending;                 // a configure event could not be sent yet (the client's pipe was full)
};

static int W, H, u, cs;                 // screen size, UI unit, cursor scale
static int fb, in;
static int ptr_x, ptr_y, drag = -1, drag_dx, drag_dy;
static int resizing = -1, rs_dx, rs_dy;   // window being resized by its grip, and the pointer's distance from its corner
static int hover = -1;                  // window whose client area the pointer is in (clients get motion events)
static int hover_stale;                 // a window appeared or went away: work out the hover again
static int tabs_dirty, tabs_next;       // the panel's window tabs need (re)sending, from slot tabs_next on
static struct win wins[NWIN];
static int order[MAXWIN], norder;       // normal window indices, bottom first; the last one has focus (a popup takes keys first)
static uint32_t surf[MAXWIN][MAXCW * MAXCH];
static uint32_t panel_px[TRTOS_WM_MAX_PX];
static uint32_t popup_px[MAXCW * MAXCH];
static uint32_t band[BAND_PX];
static uint32_t *line;                  // the row being composed: a row of band
static uint8_t dirty[MAXH];

static const char *const arrow[] = {
    "X", "XX", "X.X", "X..X", "X...X", "X....X", "X.....X", "X......X", "X.......X", "X........X",
    "X.....XXXXX", "X..X..X", "X.X X..X", "XX  X..X", "X    X..X", "     X..X", "      XX",
};
#define ARROW_H 17

// ---- geometry ----
// Only normal windows have a frame; the panel and the popup are just their client area.
static int side(const struct win *w) { return w->kind == KIND_NORMAL ? u : 0; }
static int top(const struct win *w) { return w->kind == KIND_NORMAL ? TB : 0; }
static int bottom(const struct win *w) { return w->kind == KIND_NORMAL ? BB : 0; }
static int ow(const struct win *w) { return w->cw + 2 * side(w); }
static int oh(const struct win *w) { return top(w) + w->ch + bottom(w); }
static struct rect outer(const struct win *w) { return (struct rect){w->x, w->y, ow(w), oh(w)}; }
static struct rect client(const struct win *w) { return (struct rect){w->x + side(w), w->y + top(w), w->cw, w->ch}; }
static struct rect closebox(const struct win *w) { return (struct rect){w->x + ow(w) - 10 * u, w->y + 2 * u, 8 * u, 8 * u}; }
static struct rect gripbox(const struct win *w) { return (struct rect){w->x + ow(w) - BB, w->y + oh(w) - BB, BB, BB}; }
static int inside(struct rect r, int x, int y) { return x >= r.x && y >= r.y && x < r.x + r.w && y < r.y + r.h; }

// ---- damage ----
static void damage(int y0, int y1) {
    if (y0 < 0) y0 = 0;
    if (y1 > H) y1 = H;
    for (int y = y0; y < y1; y++) dirty[y] = 1;
}
static void damage_win(const struct win *w) { damage(w->y, w->y + oh(w)); }

// ---- drawing one row: everything draws into line[], clipped to the screen ----
static void fill(int x0, int x1, uint32_t c) { trtos_gfx_row_fill(line, W, x0, x1, c); }
static void blit(int x, const uint32_t *src, int n) {
    int skip = x < 0 ? -x : 0;
    if (x + n > W) n = W - x;
    if (n > skip) __builtin_memcpy(line + x + skip, src + skip, (n - skip) * 4);
}
static void text(int y, int x, int ty, int scale, const char *s, uint32_t c) { trtos_gfx_row_text(line, W, y, x, ty, scale, s, c); }
static void window_row(int y, const struct win *w, int focused) {
    if (!w->used || !w->shown) return;
    int ry = y - w->y;
    if (ry < 0 || ry >= oh(w)) return;
    if (w->kind != KIND_NORMAL) { blit(w->x, w->px + ry * w->cw, w->cw); return; }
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
        blit(w->x + u, w->px + (ry - TB) * w->cw, w->cw);
    } else {   // bottom bar: diagonal stripes in the grip
        struct rect g = gripbox(w);
        int k = y - g.y;
        if (k >= 0)
            for (int s = -1; s <= 1; s++) {
                int xe = g.x + g.w - k + s * 3 * u, xs = xe - u;
                if (xs < g.x) xs = g.x;
                if (xe > g.x + g.w) xe = g.x + g.w;
                if (xs < xe) fill(xs, xe, COL_EDGE);
            }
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
    for (int k = 0; k < norder; k++) window_row(y, &wins[order[k]], k == norder - 1);
    if (y >= H - PH) fill(0, W, COL_PANEL);      // windows can reach under the strip; the panel is drawn over this
    window_row(y, &wins[PANEL], 0);
    window_row(y, &wins[POPUP], 0);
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
static int send(const struct win *w, uint32_t type, uint32_t a, uint32_t b, uint32_t c) {   // 1 if it was sent
    struct pollfd p = {w->down, TRTOS_POLLOUT, 0};
    uint32_t msg[4] = {type, a, b, c};
    if (SYS(trtos_poll, &p, 1, 0) > 0 && (p.revents & TRTOS_POLLOUT)) return SYS(write, w->down, msg, 16) == 16;
    return 0;
}
// A client must always learn its size, so a configure that could not be sent is retried until it can (see pump).
static void configure_client(int i) {
    struct win *w = &wins[i];
    w->cfg_pending = !send(w, TRTOS_WM_EV_CONFIGURE, w->cw, w->ch, u);
}
static int retry_configures(void) {   // how many are still waiting
    int n = 0;
    for (int i = 0; i < NWIN; i++)
        if (wins[i].used && wins[i].cfg_pending) { configure_client(i); n += wins[i].cfg_pending; }
    return n;
}
// The panel shows one tab per normal window, so it is told about every slot after any change (open, close, focus). Events can be
// dropped when its pipe is full, so this resumes where it stopped until all went out. Returns 1 while some are still waiting.
static void tabs_changed(void) { tabs_dirty = 1; tabs_next = 0; }
static int sync_tabs(void) {
    struct win *p = &wins[PANEL];
    if (!p->used) tabs_dirty = 0;
    if (!tabs_dirty) return 0;
    if (p->cfg_pending) return 1;                          // it must see CONFIGURE first
    for (; tabs_next < MAXWIN; tabs_next++) {
        const struct win *w = &wins[tabs_next];
        uint32_t a = tabs_next, b = 0, c = 0;
        if (w->used) {
            a |= 1 << 4;
            if (norder && order[norder - 1] == tabs_next) a |= 1 << 5;
            trtos_wm_title_pack(w->title, &a, &b, &c);
        }
        if (!send(p, TRTOS_WM_EV_WINDOW, a, b, c)) return 1;
    }
    tabs_dirty = 0;
    return 0;
}
static void clear(struct win *w) {   // the plain client colour, shown until the client draws at the current size
    for (int p = 0; p < w->cw * w->ch; p++) w->px[p] = COL_CLIENT;
    if (w->need) w->keep = 0;        // pixels still arriving were made for the old size
}
// Give normal window i a new client area size, clamped to what is allowed and what fits on the screen. The client redraws it;
// until then the window shows the plain client colour.
static void resize(int i, int cw, int ch) {
    struct win *w = &wins[i];
    if (cw > W - w->x - 2 * u) cw = W - w->x - 2 * u;
    if (ch > H - PH - w->y - TB - BB) ch = H - PH - w->y - TB - BB;
    if (cw > MAXCW) cw = MAXCW;
    if (ch > MAXCH) ch = MAXCH;
    if (cw < MINCW) cw = MINCW;
    if (ch < MINCH) ch = MINCH;
    if (cw == w->cw && ch == w->ch) return;
    damage_win(w);
    w->cw = cw;
    w->ch = ch;
    clear(w);
    damage_win(w);
    configure_client(i);
}
// Size a popup (see TRTOS_WM_REQ_POPUP): it sits on its bottom-left corner, as wide as asked unless the screen or the
// buffer is smaller, shifted left if it would run off the right edge, and no taller than the room above the corner.
static void place_popup(struct win *w, int cw, int ch) {
    damage_win(w);
    if (cw > W) cw = W;
    if (cw > MAXCW) cw = MAXCW;
    if (ch > w->by) ch = w->by;
    if (ch > MAXCH) ch = MAXCH;
    w->cw = cw < 1 ? 1 : cw;
    w->ch = ch < 1 ? 1 : ch;
    w->x = w->bx + w->cw > W ? W - w->cw : w->bx;
    w->y = w->by - w->ch;
    clear(w);
    damage_win(w);
}
static void focus(int i) {   // raise normal window i
    if (norder && order[norder - 1] == i) return;
    int old = norder ? order[norder - 1] : -1;
    if (old >= 0) { damage_win(&wins[old]); send(&wins[old], TRTOS_WM_EV_FOCUS, 0, 0, 0); }
    int k = 0;
    while (order[k] != i) k++;
    for (; k < norder - 1; k++) order[k] = order[k + 1];
    order[norder - 1] = i;
    damage_win(&wins[i]);
    send(&wins[i], TRTOS_WM_EV_FOCUS, 1, 0, 0);
    tabs_changed();
}
static void destroy(int i) {
    struct win *w = &wins[i];
    damage_win(w);
    SYS(close, w->up, 0, 0);
    SYS(close, w->down, 0, 0);
    w->used = 0;
    if (drag == i) drag = -1;
    if (resizing == i) resizing = -1;
    if (hover == i) hover = -1;
    hover_stale = 1;
    if (w->kind != KIND_NORMAL) return;
    tabs_changed();
    int was_top = norder && order[norder - 1] == i, n = 0;
    for (int k = 0; k < norder; k++) if (order[k] != i) order[n++] = order[k];
    norder = n;
    if (norder) damage_win(&wins[order[norder - 1]]);   // the new top gets the focus colours
    if (norder && was_top) send(&wins[order[norder - 1]], TRTOS_WM_EV_FOCUS, 1, 0, 0);
}
// Start a program with a pair of pipes and put it in slot i. The client gets: events on fd 0, requests on fd 1, console on fd 2.
// Returns the window (only .used .pid .up .down .kind .shown .title set; the caller does the rest), or 0.
static struct win *spawn_win(int i, const char *path, int kind) {
    int up[2], down[2];
    if (SYS(pipe2, up, 0, 0) < 0) return 0;
    if (SYS(pipe2, down, 0, 0) < 0) { SYS(close, up[0], 0, 0); SYS(close, up[1], 0, 0); return 0; }
    int pid = SYS4(trtos_spawn, path, down[0], up[1], 2);
    SYS(close, down[0], 0, 0);                               // the child holds its own references now
    SYS(close, up[1], 0, 0);
    if (pid < 0) { SYS(close, up[0], 0, 0); SYS(close, down[1], 0, 0); return 0; }
    struct win *w = &wins[i];
    *w = (struct win){.used = 1, .pid = pid, .up = up[0], .down = down[1], .kind = kind, .shown = 1};
    const char *base = path;                                 // the title is the file name
    for (const char *c = path; *c; c++) if (*c == '/') base = c + 1;
    for (int k = 0; base[k] && k < (int)sizeof w->title - 1; k++) w->title[k] = base[k];
    return w;
}
static void launch(const char *path) {   // a normal window
    int i = 0;
    while (i < MAXWIN && wins[i].used) i++;
    if (i == MAXWIN) return;
    struct win *w = spawn_win(i, path, KIND_NORMAL);
    if (!w) return;
    w->px = surf[i];
    w->maxcw = MAXCW;
    w->maxch = MAXCH;
    w->cw = W * 3 / 5 < MAXCW ? W * 3 / 5 : MAXCW;
    w->ch = H * 3 / 5 < MAXCH ? H * 3 / 5 : MAXCH;
    clear(w);
    w->x = (W - ow(w)) / 2 + norder * 12 * u;             // cascade
    w->y = (H - PH - oh(w)) / 2 + norder * 12 * u;
    if (w->y < 0) w->y = 0;
    if (norder) { damage_win(&wins[order[norder - 1]]); send(&wins[order[norder - 1]], TRTOS_WM_EV_FOCUS, 0, 0, 0); }
    order[norder++] = i;
    damage_win(w);
    configure_client(i);
    send(w, TRTOS_WM_EV_FOCUS, 1, 0, 0);
    tabs_changed();
}
static void open_panel(void) {   // the strip along the bottom, as wide as the screen (or as the buffer allows)
    struct win *w = spawn_win(PANEL, TRTOS_WM_PANEL_PATH, KIND_PANEL);
    if (!w) {
        static const char msg[] = "trtos_wm: cannot start " TRTOS_WM_PANEL_PATH "\n";
        SYS(write, 2, msg, sizeof msg - 1);
        return;
    }
    w->px = panel_px;
    w->cw = W < TRTOS_WM_MAX_PX / PH ? W : TRTOS_WM_MAX_PX / PH;
    w->ch = PH;
    w->maxcw = w->cw;
    w->maxch = w->ch;
    w->x = 0;
    w->y = H - PH;
    for (int p = 0; p < w->cw * w->ch; p++) w->px[p] = COL_PANEL;
    damage_win(w);
    configure_client(PANEL);
    tabs_changed();
}
// Open a popup for the panel (rx, ry: its bottom-left corner relative to the requester's client area). It replaces any popup.
static void open_popup(const struct win *req, const char *path, int rx, int ry, int cw, int ch) {
    if (wins[POPUP].used) destroy(POPUP);
    struct win *w = spawn_win(POPUP, path, KIND_POPUP);
    if (!w) return;
    struct rect c = client(req);
    w->px = popup_px;
    w->maxcw = MAXCW;
    w->maxch = MAXCH;
    w->shown = 0;
    w->bx = c.x + rx < 0 ? 0 : c.x + rx >= W ? W - 1 : c.x + rx;
    w->by = c.y + ry < 1 ? 1 : c.y + ry > H ? H : c.y + ry;
    place_popup(w, cw, ch);
    configure_client(POPUP);
    send(w, TRTOS_WM_EV_FOCUS, 1, 0, 0);
}

// ---- client requests ----
// The payload of the request in w->req has been read completely (into w->px rows, or w->path).
static void payload_done(int i) {
    struct win *w = &wins[i];
    if (w->req == TRTOS_WM_REQ_PIXELS) {
        if (!w->keep) return;
        struct rect c = client(w);
        damage(c.y + w->row0, c.y + w->row0 + w->rows);
        if (!w->shown) { w->shown = 1; damage_win(w); hover_stale = 1; }
        return;
    }
    w->path[w->plen] = 0;
    if (w->path[0] != '/') return;
    if (w->req == TRTOS_WM_REQ_LAUNCH) launch(w->path);
    else open_popup(w, w->path, (int16_t)(w->hdr[2] & 0xffff), (int16_t)(w->hdr[2] >> 16), w->hdr[3] & 0xffff, w->hdr[3] >> 16);
}
// A complete request header is in w->hdr: check it and say what payload follows. Anything that cannot be valid ends the connection.
static void request(int i) {
    struct win *w = &wins[i];
    uint32_t type = w->hdr[0], a = w->hdr[1], b = w->hdr[2], c = w->hdr[3];
    w->req = type;
    if (type == TRTOS_WM_REQ_PIXELS) {                    // a = first row, b = rows, c = width
        if (b > (uint32_t)w->maxch || a > (uint32_t)w->maxch || c > (uint32_t)w->maxcw) { w->dead = 1; return; }
        w->row0 = a;
        w->rows = b;
        w->keep = c == (uint32_t)w->cw && a + b <= (uint32_t)w->ch;   // else made for an earlier size: read it and drop it
        w->dst = (uint8_t *)w->px + a * w->cw * 4;
        w->need = b * c * 4;
    } else if ((type == TRTOS_WM_REQ_LAUNCH && w->kind != KIND_NORMAL) || (type == TRTOS_WM_REQ_POPUP && w->kind == KIND_PANEL)) {
        if (a < 1 || a > TRTOS_WM_PATH_MAX) { w->dead = 1; return; }
        w->plen = a;
        w->keep = 1;
        w->dst = (uint8_t *)w->path;
        w->need = a;
    } else if (type == TRTOS_WM_REQ_FOCUS && w->kind == KIND_PANEL) {
        if (a < MAXWIN && wins[a].used) focus(a);
    } else if (type == TRTOS_WM_REQ_RESIZE && w->kind == KIND_POPUP) {
        if (a > 16384 || b > 16384) { w->dead = 1; return; }
        place_popup(w, a, b);
        configure_client(i);
    } else w->dead = 1;
}
// Read some of a client's requests (only called when its pipe is readable, so this never blocks).
static void client_read(int i) {
    struct win *w = &wins[i];
    if (!w->need) {
        int n = SYS(read, w->up, (char *)w->hdr + w->have, 16 - w->have);
        if (n <= 0) { w->dead = 1; return; }               // end of file: the client exited
        if ((w->have += n) < 16) return;
        w->have = 0;
        request(i);
    } else {
        static uint8_t drop[4096];
        int want = w->keep || w->need < (int)sizeof drop ? w->need : (int)sizeof drop;
        int n = SYS(read, w->up, w->keep ? (void *)w->dst : (void *)drop, want);
        if (n <= 0) { w->dead = 1; return; }
        if (w->keep) w->dst += n;
        if ((w->need -= n) == 0) payload_done(i);
    }
}

// ---- input ----
static int window_at(int x, int y) {   // normal windows only
    for (int k = norder - 1; k >= 0; k--) if (inside(outer(&wins[order[k]]), x, y)) return order[k];
    return -1;
}
static int shell_at(int x, int y) {    // the popup or the panel, if the point is in one
    const struct win *p = &wins[POPUP];
    if (p->used && p->shown && inside(outer(p), x, y)) return POPUP;
    if (wins[PANEL].used && inside(outer(&wins[PANEL]), x, y)) return PANEL;
    return -1;
}
static int target_at(int x, int y) {   // the window whose client area is under the point, or -1
    int s = shell_at(x, y);
    if (s >= 0 || y >= H - PH) return s;                  // the strip belongs to the panel, whatever is under it
    int i = window_at(x, y);
    return i >= 0 && inside(client(&wins[i]), x, y) ? i : -1;
}
// Tell clients where the pointer is: the window whose client area it is in gets a motion event (when it moved or just
// entered), the one it left gets a leave event. The frame and title bar are the WM's, so clients see a leave there.
static void update_hover(int moved) {
    int i = drag < 0 && resizing < 0 ? target_at(ptr_x, ptr_y) : -1;
    if (i != hover) {
        if (hover >= 0) send(&wins[hover], TRTOS_WM_EV_LEAVE, 0, 0, 0);
        hover = i;
        moved = 1;
    }
    if (i >= 0 && moved) {
        struct rect c = client(&wins[i]);
        send(&wins[i], TRTOS_WM_EV_MOTION, ptr_x - c.x, ptr_y - c.y, 0);
    }
}
// A button event inside window i's client area means the pointer is there: if i is not the hover window yet (the pointer got here
// and clicked within one batch of input), make it so now, so the client has seen it enter and will be told when it leaves.
static void hover_to(int i) {
    if (i == hover) return;
    if (hover >= 0) send(&wins[hover], TRTOS_WM_EV_LEAVE, 0, 0, 0);
    hover = i;
    struct rect c = client(&wins[i]);
    send(&wins[i], TRTOS_WM_EV_MOTION, ptr_x - c.x, ptr_y - c.y, 0);
}
static void on_motion(int x, int y) {
    damage(ptr_y, ptr_y + ARROW_H * cs);
    ptr_x = x;
    ptr_y = y;
    damage(ptr_y, ptr_y + ARROW_H * cs);
    if (resizing >= 0) {
        struct win *w = &wins[resizing];
        resize(resizing, x + rs_dx - w->x - 2 * u, y + rs_dy - w->y - TB - BB);
    }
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
    if (button == 0 && !pressed) { drag = -1; resizing = -1; }
    if (pressed && wins[POPUP].used && shell_at(x, y) != POPUP) { destroy(POPUP); return; }   // a click outside a popup closes it and goes no further
    int s = shell_at(x, y);
    if (s >= 0) {
        hover_to(s);
        struct rect c = client(&wins[s]);
        send(&wins[s], TRTOS_WM_EV_BUTTON, x - c.x, y - c.y, button | (pressed ? TRTOS_WM_PRESSED : 0));
        return;
    }
    int i = y < H - PH ? window_at(x, y) : -1;
    if (i < 0) return;
    if (pressed) {
        focus(i);
        if (button == 0 && inside(closebox(&wins[i]), x, y)) { send(&wins[i], TRTOS_WM_EV_CLOSE, 0, 0, 0); return; }
        if (button == 0 && inside(gripbox(&wins[i]), x, y)) {
            resizing = i;
            rs_dx = wins[i].x + ow(&wins[i]) - x;
            rs_dy = wins[i].y + oh(&wins[i]) - y;
            return;
        }
        if (button == 0 && y < wins[i].y + TB) { drag = i; drag_dx = x - wins[i].x; drag_dy = y - wins[i].y; return; }
    }
    struct rect c = client(&wins[i]);
    if (inside(c, x, y)) { hover_to(i); send(&wins[i], TRTOS_WM_EV_BUTTON, x - c.x, y - c.y, button | (pressed ? TRTOS_WM_PRESSED : 0)); }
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
        } else if (type == TRTOS_EV_KEY_DOWN && code == 27 && wins[POPUP].used) destroy(POPUP);   // Escape closes the popup
        else {   // keys go to the popup if there is one, else the focused window
            int t = wins[POPUP].used ? POPUP : norder ? order[norder - 1] : -1;
            if (t >= 0) send(&wins[t], TRTOS_WM_EV_KEY, code, 0, type == TRTOS_EV_KEY_DOWN ? TRTOS_WM_PRESSED : 0);
        }
    }
    update_hover(n > 0);
}

// Wait up to timeout ms (-1 = forever) for input or client requests, handle them, and drop dead clients.
// Returns how many fds were ready. Only marks damage; nothing is drawn here.
static int pump(int timeout) {
    if ((retry_configures() + sync_tabs()) && (timeout < 0 || timeout > 20)) timeout = 20;   // look again soon, even if nothing else happens
    struct pollfd fds[1 + NWIN];
    int who[1 + NWIN], n = 0;
    fds[n] = (struct pollfd){in, TRTOS_POLLIN, 0};
    who[n++] = -1;
    for (int i = 0; i < NWIN; i++)
        if (wins[i].used) { fds[n] = (struct pollfd){wins[i].up, TRTOS_POLLIN, 0}; who[n++] = i; }
    int ready = SYS(trtos_poll, fds, n, timeout);
    for (int k = 0; k < n && ready > 0; k++) {
        if (!fds[k].revents) continue;
        if (who[k] < 0) read_input();
        else if (wins[who[k]].used) client_read(who[k]);   // (a request earlier in this loop may have closed it)
    }
    for (int i = 0; i < NWIN; i++) if (wins[i].used && wins[i].dead) destroy(i);
    if (hover_stale) { hover_stale = 0; update_hover(0); }   // whatever is under the pointer now needs to know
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
    open_panel();
    for (;;) {
        flush();
        int ready = pump(-1);                                          // sleep until there is something to do
        for (int spin = 0; ready > 0 && spin < MAX_DRAIN; spin++) ready = pump(0);   // then take everything already waiting
        while (SYS4(wait4, -1, 0, TRTOS_WNOHANG, 0) > 0);              // reap clients that have exited
    }
}
