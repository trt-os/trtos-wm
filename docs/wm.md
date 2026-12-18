covers: `user/trtos_wm.c` `user/trtos_wm.h` `user/trtos_sys.h` `user/trtos_font.h` `user/trtos_hello.c`

# Window manager
`/bin/trtos_wm` is started by init. It is the compositor and the window manager in one process: it owns `/dev/fb0` and `/dev/input0`, draws a desktop, a panel with a launch button, a software mouse cursor and decorated windows. Clients are ordinary processes that draw into a window by sending pixels over pipes. Nothing here uses the browser DOM.

## What it does
- Panel at the bottom with a `TRTOS!` button (hover and pressed states). Releasing the mouse over it spawns `/bin/trtos_hello` in a new window (at most 4 windows).
- Windows have a title bar and a close box. Click raises and focuses (focused title is blue, others grey); drag the title bar to move (the title bar stays reachable); the close box sends the client a close event, and the window goes away when the client exits.
- Mouse button events inside a client area, and all key events for the focused window, are forwarded to the client. Motion is not forwarded.
- Layout is in units of `u` pixels, `u = min(H/360, W/640)`, at least 1. At 1280x720, u = 2.

## Drawing
The screen may be bigger than process memory (16 MiB max), so nothing keeps a full frame. Windows' client pixels are stored (up to 480x300 each), and the WM recomposes one screen row at a time: desktop, windows bottom to top, panel, cursor. A per-row dirty flag limits this to rows that changed (cursor moved, window moved/raised/closed, client sent pixels). Each run of consecutive dirty rows is composed into a 512 KiB band and sent with one `lseek` + `write` to `/dev/fb0`; after all runs the WM calls the `TRTOS_FBIO_PRESENT` ioctl, which shows the frame and returns at the next display frame.

## Loop
Each iteration: flush dirty rows (ends with the blocking present, so at most one frame per display refresh; input arriving meanwhile queues, and motion merges in the kernel), `trtos_poll` on `/dev/input0` and every client's request pipe with no timeout, then up to 64 more zero-timeout polls to take everything already waiting before composing again. Reads happen only after POLLIN, so the WM never blocks on a client. Events to a client are written only if its pipe is writable, otherwise dropped. After each poll it removes clients whose pipe hit end of file or sent a bad request; after each drain it reaps children with `wait4(WNOHANG)`. A client that ignores a close event cannot be removed (no signals yet).

## Protocol (`user/trtos_wm.h`)
The WM creates two pipes per client and spawns it with `trtos_spawn(path, events_read_end, requests_write_end, 2)`: the client reads events on fd 0, writes requests on fd 1, and fd 2 is the console. Messages are 16 bytes, four u32 `type a b c`.
- WM to client: `CONFIGURE` (a,b = client area size; always first), `CLOSE`, `BUTTON` (x, y, button | `PRESSED`), `KEY` (code, 0, `PRESSED` or 0).
- Client to WM: `PIXELS` (a = first row, b = row count), followed by `b * width` RGBA pixels. A request outside the window ends the connection.

`user/trtos_hello.c` is the reference client: wait for `CONFIGURE`, draw one row per request, then block reading events until `CLOSE` or end of file. It needs a WM: run alone it exits with status 1.

## Files
`user/trtos_sys.h` syscall wrappers, `user/trtos_font.h` the 5x7 font (uppercase, digits, punctuation).

## Tests
`tools/test_boot.py` boots, then drives the WM with the mouse and checks canvas pixels (hover, launch, client drawing, drag, close, two windows and focus) and that a drag causes few canvas repaints (one per frame, not one per row). Its coordinates assume a 1280x720 viewport.
