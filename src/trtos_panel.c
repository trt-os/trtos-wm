// trtos_panel: the panel along the bottom of the screen. trtos_wm starts it at boot and gives it the strip it keeps free
// (a window as wide as the screen, 14 UI units high, no frame). From the left: a MENU button that opens trtos_menu as a popup
// above it, then one tab per open window (the WM tells us about them with TRTOS_WM_EV_WINDOW; clicking a tab sends
// TRTOS_WM_REQ_FOCUS; the focused window's tab is the dark one). The clock and so on can be added here. Needs trtos_wm: run alone
// it exits 1.
#include "trtos_gfx.h"     // TRTOS_GFX_RGB
#include "trtos_trtui.h"
#include "trtos_wm.h"

#define MENU_PATH "/bin/trtos_menu"

static trtos_trtui_widget *tabs[TRTOS_WM_MAX_WINDOWS];
static int slots[TRTOS_WM_MAX_WINDOWS];   // slots[i] == i: what a tab's click handler gets

static void on_menu(trtos_trtui_widget *button, void *user) {
    int u = trtos_trtui_wm_unit() > 0 ? trtos_trtui_wm_unit() : 1;
    // The popup's bottom-left corner is the panel's top-left corner (client coordinates 0, 0); the menu sizes itself.
    trtos_wm_send_path(TRTOS_WM_REQ_POPUP, 0, (uint32_t)(40 * u) | (uint32_t)(30 * u) << 16, MENU_PATH);
}
static void on_tab(trtos_trtui_widget *button, void *user) {
    uint32_t req[4] = {TRTOS_WM_REQ_FOCUS, (uint32_t)*(int *)user, 0, 0};
    SYS(write, 1, req, 16);
}
static int on_event(uint32_t type, uint32_t a, uint32_t b, uint32_t c) {   // what the WM says about a window slot
    if (type != TRTOS_WM_EV_WINDOW) return 0;
    if ((a & 15) >= TRTOS_WM_MAX_WINDOWS) return 1;
    struct trtos_wm_msg m = {type, a, b, c};
    char title[TRTOS_WM_TITLE_MAX + 1];
    trtos_wm_title_unpack(&m, title);
    trtos_trtui_widget *tab = tabs[a & 15];
    trtos_trtui_set_text(tab, title);
    trtos_trtui_set_active(tab, (a >> 5) & 1);
    trtos_trtui_set_hidden(tab, !((a >> 4) & 1));
    return 1;
}

__attribute__((export_name("trtos_start")))
void trtos_start(void) {
    if (trtos_trtui_open() < 0) SYS(exit, 1, 0, 0);
    trtos_trtui_set_unit(trtos_trtui_wm_unit());              // the WM's unit, so the panel and the menu match the frames
    trtos_trtui_set_bg(TRTOS_GFX_RGB(48, 48, 58));
    trtos_trtui_widget *root = trtos_trtui_root();
    trtos_trtui_set_layout(root, 1, TRTOS_TRTUI_START, 0);    // a row, from the left
    trtos_trtui_button(root, "MENU", on_menu, 0);
    for (int i = 0; i < TRTOS_WM_MAX_WINDOWS; i++) {
        slots[i] = i;
        tabs[i] = trtos_trtui_button(root, "", on_tab, &slots[i]);
        trtos_trtui_set_hidden(tabs[i], 1);                   // shown when the WM says there is a window in that slot
    }
    trtos_trtui_set_event_hook(on_event);
    SYS(exit, trtos_trtui_run(), 0, 0);
}
