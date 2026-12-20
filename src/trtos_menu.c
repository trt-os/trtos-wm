// trtos_menu: the applications menu, a popup that trtos_panel opens above its MENU button. It lists what is in /bin, one button
// per program; clicking one asks the WM to start it in a window, and the menu closes. The WM also closes it on Escape or a
// click elsewhere. Needs trtos_wm: run alone it exits 1. No scrolling yet: entries beyond what the popup (at most 480x300)
// can show are cut.
#include "trtos_trtui.h"
#include "trtos_wm.h"

#define MAX_ENTRIES 62       // the toolkit has 64 widgets: the root and one button each
#define NAME_MAX 64

// ---- where the entries come from: the only part that knows. When /res/applications exists this is what changes. ----
// Each entry is a file name in /bin (labelled with it, started as /bin/<name>), sorted, without directories and dot files.
static char names[MAX_ENTRIES][NAME_MAX];
static int count;

static int before(const char *a, const char *b) { while (*a && *a == *b) a++, b++; return (unsigned char)*a < (unsigned char)*b; }
static void add_entry(const char *name) {
    int k = count++;
    for (; k > 0 && before(name, names[k - 1]); k--) __builtin_memcpy(names[k], names[k - 1], NAME_MAX);
    int n = 0;
    for (; name[n]; n++) names[k][n] = name[n];
    names[k][n] = 0;
}
static void load_entries(void) {
    int fd = SYS4(openat, TRTOS_AT_FDCWD, "/bin", TRTOS_O_RDONLY | TRTOS_O_DIRECTORY, 0);
    if (fd < 0) return;
    static char buf[2048];
    for (int n; (n = SYS(getdents64, fd, buf, sizeof buf)) > 0;)
        for (int off = 0; off < n;) {                        // linux_dirent64: ino 8, off 8, reclen 2, type 1, name
            uint16_t reclen;
            __builtin_memcpy(&reclen, buf + off + 16, 2);
            const char *name = buf + off + 19;
            int len = 0;
            while (name[len]) len++;
            if (buf[off + 18] != 4 && name[0] != '.' && len < NAME_MAX && count < MAX_ENTRIES) add_entry(name);   // 4: directory
            off += reclen ? reclen : n;
        }
    SYS(close, fd, 0, 0);
}

static void on_click(trtos_trtui_widget *button, void *user) {
    char path[TRTOS_WM_PATH_MAX + 1] = "/bin/";
    int n = 5;
    for (const char *s = user; *s && n < TRTOS_WM_PATH_MAX; s++) path[n++] = *s;
    path[n] = 0;
    trtos_wm_send_path(TRTOS_WM_REQ_LAUNCH, 0, 0, path);
    SYS(exit, 0, 0, 0);                                      // the menu has done its job
}

__attribute__((export_name("trtos_start")))
void trtos_start(void) {
    if (trtos_trtui_open() < 0) SYS(exit, 1, 0, 0);
    trtos_trtui_set_unit(trtos_trtui_wm_unit());
    trtos_trtui_widget *root = trtos_trtui_root();
    trtos_trtui_set_layout(root, 0, TRTOS_TRTUI_START, 1);    // a column from the top, every button as wide as the window
    load_entries();
    for (int i = 0; i < count; i++) trtos_trtui_button(root, names[i], on_click, names[i]);
    if (!count) trtos_trtui_label(root, "EMPTY", 1);
    int w, h;
    trtos_trtui_preferred_size(&w, &h);                       // the popup starts at a guess: ask the WM for the real size
    uint32_t resize[4] = {TRTOS_WM_REQ_RESIZE, (uint32_t)w, (uint32_t)h, 0};
    SYS(write, 1, resize, 16);
    SYS(exit, trtos_trtui_run(), 0, 0);
}
