# Graphics, Window System and Input

## Architecture

```
 apps (terminal, files, editor, sysinfo, demo, desktop)      user space, libmosgui
   │  port messages (mos/compositor.h)  +  surfaces in shared memory
 /bin/compositor   compositor + window manager             user space, one process
   │  SYS_FB_ACQUIRE (framebuffer mapping), SYS_INPUT_ATTACH, SYS_PROC_WATCH
 kernel: ports, shared memory, display hand-over (kernel/ipc), framebuffer console
 input layer (drivers/input.cpp) ← PS/2 (IRQ 1/12), USB HID (UHCI or xHCI, hubs; poll thread)
```

The window system is an ordinary user process. The kernel only provides generic
primitives (`include/mos/ipc.h`, `kernel/ipc/`):

| Primitive | Use by the window system |
|---|---|
| **Ports**: message queues (byte ring, messages ≤ 1 KiB), named or anonymous, owner-only receive with timeout or `MOS_PORT_NOWAIT`, sender pid stamped by the kernel, destroyed with the owner | the `compositor` port receives client requests and kernel input; each client has a port for replies and events |
| **Shared memory**: zeroed pages, mappable by the creator and processes it granted; freed after release + last unmap; `PTE_SHARED` (not inherited by `fork`, not freed with an address space) | window surfaces (created by the client, granted to the compositor) |
| **Framebuffer hand-over** (`SYS_FB_ACQUIRE`): exclusive mapping of the linear framebuffer; the kernel's framebuffer console stops and comes back when the owner exits. The console keeps a character-cell copy of the screen, so scrolling redraws only the cells that change and never reads video memory | composition target |
| **Input attach** (`SYS_INPUT_ATTACH`): keyboard/mouse events from the drivers become `MOS_KMSG_KEY` / `MOS_KMSG_MOUSE` messages (sent from interrupt context) | window manager input |
| **Process watch** (`SYS_PROC_WATCH`): `MOS_KMSG_PROC_EXIT` for every exiting process | windows of crashed clients disappear |

**Decision history**: the first version ran the compositor as a kernel thread
(narrow surface + event-queue interface). Phase 8 moved it to user space without
changing applications: only libmosgui's implementation changed. Benefits: a
compositor crash no longer takes the kernel down (the console returns), the
kernel lost ~1000 lines of GUI code, and the IPC primitives are reusable.

## Compositor (`user/gui/compositor.c`)

- One thread, one loop: wait for a message, handle it and every other queued
  message (`MOS_PORT_NOWAIT`), then compose all damaged rectangles.
- Up to 16 damage rectangles are kept (merged when that wastes little area).
  Each is composed into a back buffer: background, windows bottom to top
  (decorations drawn by the WM, client surfaces copied from shared memory),
  resize outline, cursor. Composing starts at the topmost opaque window whose
  client area covers the whole rectangle. A scrolling window therefore costs
  one copy of its own pixels, not a redraw of the desktop and every window
  under it.
- **Alpha blending.** A window is opaque unless it was created with
  `MOS_WIN_ALPHA` (premultiplied 0xAARRGGBB pixels: `src + dst * (1 - a)`) or
  given an opacity below 255 (`CMSG_OPACITY`, `mgui_set_opacity`), which mixes
  the whole window, decoration included, with what is below it. Such windows
  never count as covering, so whatever is under them is composed first. A
  translucent decoration is drawn opaque and then mixed with a saved copy of
  the pixels below it (a second full-screen buffer).
- **Background blur.** A translucent window created with `MOS_WIN_BLUR` (the
  task bar and the start menu use it) shows what is below it blurred: three
  box-blur passes of radius 3, close to a Gaussian. Before such a window is
  drawn, the layers below are composed again over its part of the damage
  widened by the blur's reach (9 pixels), blurred, and only the part inside
  the window kept, so the blur never reads the window's own earlier pixels.
  Damage within the reach of a blurring window is widened into it.
- **Shadows.** Decorated, non-maximised windows darken a band down and to the
  right of their frame (`SHADOW` pixels, fading quadratically). Damage for a
  whole window covers this extent, while hit testing still uses the frame.
  The task bar is drawn at opacity 220 over the wallpaper.
- Only after all rectangles are composed are they copied to the framebuffer,
  in one pass. The framebuffer is write-only for the compositor (it is mapped
  write-combining or non-cacheable, where reads are very slow), and a partly
  composed frame never reaches the screen.
- **No half-drawn windows.** Clients draw into a private buffer, and
  `mgui_present` copies finished frames into the shared surface while holding
  the surface's lock word (stored after the pixels, at
  `MOS_SURFACE_LOCK_OFFSET`). The compositor holds the same lock while it reads
  a surface. Before this, apps cleared their surface and redrew it in place, and
  a compose that ran in between showed a blank or half-drawn window: the flicker
  seen when scrolling. A client that dies holding the lock delays the
  compositor only briefly: after about 200 tries it reads the surface anyway.
- Clients are identified by the kernel-stamped sender pid: a process can only
  modify its own windows. Window lists and activation are open to everybody
  (the task bar needs them).

### Protocol (`include/mos/compositor.h`)

| Client → compositor | Reply |
|---|---|
| `HELLO(port)` | `WELCOME(width, height)`; its sender pid tells the client whom to grant surfaces |
| `CREATE(seq, params, shm, w, h)` | `CREATED(seq, wid or -errno, x, y, w, h)` |
| `ATTACH(seq, wid, shm, w, h)` (resize: new surface) | `ATTACHED(seq, result)` |
| `PRESENT(wid, rect)`, `TITLE`, `MOVE`, `DESTROY`, `ACTIVATE` | — |
| `LIST(seq)` | one or more `LIST(seq, entries, more)` |
| `SCREEN(seq)` | `SCREEN(seq, info)` |
| `CLIP_SET(seq, shm, length, kind)` | `CLIP(seq, result)`: the compositor keeps a copy |
| `CLIP_GET(seq)` | `CLIP(seq, shm granted to the client, length, kind)` |

The clipboard holds text (`MOS_CLIP_TEXT`) or file paths, one per line
(`MOS_CLIP_FILES`), up to 4 MiB. Any client may read and set it; the desktop
empties it at logout, since the compositor outlives sessions.

Events (`SMSG_EVENT` carrying a `mos_event`) go to the owner's port: keys with
translated characters and modifiers, mouse move/down/up/wheel in client
coordinates, resize requests, close, focus, window-list changes for panels.
Messages are sent truncated to their used size.

## Window manager

Title bar (TrueType title, gradient) with close / maximise / minimise buttons,
focused/unfocused colours, drag to move, bottom-right grip to resize (outline,
then `MOS_EV_RESIZE` to the app, which attaches a new surface), click to raise
and focus, Alt+Tab, Alt+F4, z-order bands (desktop windows at the bottom,
panels on top).

**Two monitors.** A virtio-gpu device with several outputs (QEMU
`max_outputs=2`) gets one framebuffer as wide as all of them; each output shows
an equal part side by side (`SET_SCANOUT` with a rectangle of the resource), and
the hardware pointer moves to the output it is over. The display driver reports
the parts (`mos_display_info.screens`, passed on in `mos_screen_info`): the
compositor opens new windows on the first monitor and maximises a window onto
the one it is on; the desktop keeps the task bar, icons and menu on the first
and draws the wallpaper on each; the text console uses the first.

## Login (`/bin/greeter`) and sessions

init starts the compositor and `/bin/greeter` (as root). The greeter shows a
login box (user name, password, Enter/Tab, TrueType text) over a full-screen
background, checks the password against `/etc/shadow`, then destroys its windows,
sets the supplementary groups, gid and uid, changes to the home directory and
executes `/bin/desktop`, which therefore runs as the user (and so does everything
it starts). The start menu's **Log out** terminates the programs the session
started and exits; init then starts the greeter again. **Shut down** needs root or
group `wheel`.

## Desktop (`/bin/desktop`) and layout file

The desktop process creates a full-screen `MOS_WIN_DESKTOP` window
(background, icons) and a `MOS_WIN_PANEL` task bar (start menu, one button per
window, clock). Its layout comes from **`/etc/desktop.conf`**: background
gradient or colour, a wallpaper image, panel position/height/colours, icon
size/colours, wallpaper text, launchers (name, program, optional position) and
autostart programs. Edit it in MOS with `editor /etc/desktop.conf`, or in
`sysroot/etc/` before building.

Each user's **`~/.desktop.conf`** is read after it with the same syntax and
overrides it. The desktop checks that file once a second and applies any change
at once (background and icons; the panel keeps its position until the next
login).

**Wallpaper.** `wallpaper = FILE [fill|fit|stretch|center|tile]` draws a PNG,
JPEG, BMP or PPM image over the background colours (fill is the default; "none"
turns it off). The image is decoded and scaled once, so redraws stay cheap. To
change it in MOS, open an image in the file manager (or run `viewer FILE`), pick
a mode, and press **Set as background**. You can also run
`viewer --background FILE [MODE]` from the shell. Either way this writes the
`wallpaper` line in `~/.desktop.conf`. The default is
`/usr/share/wallpapers/aurora.jpg`. That file and `dunes.png` are generated by
`tools/wallpapers/make_wallpapers.py`. `/etc/init.conf` starts `/bin/compositor` and `/bin/desktop`;
clients wait (up to 5 s) for the compositor's port to appear.

## Applications

| Program | Description |
|---|---|
| terminal | VT100-subset emulator on a pseudo-terminal running `/bin/sh`; scrollback (wheel, PgUp/PgDn), resizable; drag to select, Ctrl+Shift+C copy, Ctrl+Shift+V paste |
| files | file manager: navigate, open in editor or viewer, run programs from /bin, new folder, delete |
| editor | text editor: load/save (Ctrl+S), cursor keys, line numbers, mouse positioning |
| viewer | image viewer: scales to the window, previous/next image in the folder (arrow keys), **Set as background** with a fill/fit/stretch/center/tile mode |
| sysinfo | OS/CPU/memory/process information, refreshed every second |
| demo | animated plasma + bouncing balls (click adds balls, 1–3 switch effects) |
| clip | the clipboard from the shell: `clip` copies stdin, `clip -o` prints it, `clip -c` empties it |

UI text (titles, menus, labels, file names) uses TrueType; the terminal, the
editor and tables use the 8×16 bitmap font for their character grid.

## libmosgui

**Threads.** Every call may be made from any thread. The process has one reply
port, and at most one thread at a time receives from it; the others wait on a
condition variable. The receiving thread files what arrives (events into the
local queue, replies into a list the waiting caller takes its own sequence
number from) and wakes the rest. `mgui_post_event` queues an event (usually
`MOS_EV_USER`) for a window and, if another thread is blocked receiving, sends
a small message to the port so it wakes up: a worker thread uses it to tell the
event loop that results are ready. The TrueType glyph cache is shared under a
lock. A window's pixels are the application's to share: do not draw into a
window while another thread presents or resizes it.

`<mos/mosgui.h>`: window creation/resize/present/events (compositor protocol),
double-buffered windows (`win->px` is the private buffer, `mgui_present` /
`mgui_present_rect` publish it), canvas drawing (pixels, lines, rectangles,
circles, gradients, blits, in-place scrolling with `mgui_scroll`, bevels,
buttons; fills use 64-bit stores, blits and scrolls copy whole rows), 8×16 bitmap text (the VGA BIOS font copied by the bootloader,
`SYS_GET_FONT`) and **TrueType text**:

- `libgui/ttf.c`: parser for `head`, `hhea`, `maxp`, `hmtx`, `loca`, `glyf`
  (simple and composite glyphs with scale/2×2 transforms) and `cmap` formats 4
  and 12; UTF-8 decoding.
- Kerning: pair adjustments of the GPOS `kern` feature (PairPos formats 1 and
  2, also behind extension lookups), else the `kern` table (format 0); applied
  by `mgui_text_width` and `mgui_draw_text`, and read with
  `mgui_font_kerning`. Printable ASCII pairs are cached per font file.
- Hinting, vertical only (like a light auto-hinter, for sizes up to 48 px):
  alignment zones measured from the font's letters (baseline and `o`,
  x-height from `x` and `o`, cap height from `H` and `O`, ascender `d`,
  descender `p` and `g`) are rounded to whole pixels, overshoots under half a
  pixel are flattened onto their zone, and other points are interpolated
  between them, so flat tops and bottoms fall on pixel edges. The font's own
  bytecode instructions are not run; horizontal positions are not hinted.
- Rasteriser: quadratic outlines flattened to lines, signed-area coverage
  accumulation (as in font-rs) → 8-bit anti-aliased glyph bitmaps, cached per
  font size; alpha-blended onto canvases.
- Fonts: DejaVu Sans and Sans Bold in `/usr/share/fonts` (Bitstream Vera
  license, `LICENSE-DejaVu.txt`). Without them, text falls back to the bitmap font.

### Images (`libgui/image.c`)

`mgui_image_load` and `mgui_image_decode` return 0xAARRGGBB pixels, and
`mgui_image_scale` resamples them (area averaging when shrinking, bilinear when
enlarging). All of it is plain C written from the format specifications:

- PNG: its own inflate (stored, fixed and dynamic Huffman blocks), all five
  filters, every colour type and bit depth (1–16), palettes, tRNS, Adam7.
- JPEG: baseline, extended and progressive Huffman coding, restart markers, any
  sampling factors, grey/YCbCr/RGB/Adobe CMYK and YCCK. Half-resolution chroma
  is interpolated like libjpeg's "fancy upsampling". Arithmetic coding, 12-bit
  and lossless JPEG are not supported.
- BMP (1–32 bpp, bit fields, RLE4/RLE8) and Netpbm (P1–P6).

`tests/image_test.c` (part of the host tests) compares every file in
`tests/images/` with the pixels Pillow decoded (`tests/mkimages.py`). Lossless
formats match exactly; JPEG is within 3 levels, the difference between our float
IDCT and libjpeg's integer one. The same test also decodes 1,440 truncated and
corrupted copies, and it has been run under AddressSanitizer and UBSan.

## Input

- PS/2: i8042 initialisation, keyboard scan set 1 with shift/caps/ctrl,
  extended keys; mouse 3-byte packets or IntelliMouse 4-byte (wheel).
- USB (`kernel/drivers/usb/`): UHCI and xHCI host controllers, external hubs
  (any depth up to 5 tiers), HID boot keyboard (8-byte reports, press/release
  diffing), boot mouse, QEMU tablet (absolute). See DRIVERS.md.
- Without a compositor (or after it exits), keys go to the console TTY
  (arrows as VT100 sequences).

## Limitations / plans

UEFI GOP framebuffer provider, alpha-blended windows and shadows, hardware
cursor, vsync (no display here reports vertical blank, so a frame can still
tear across a rectangle while it is copied), EHCI, USB hot-plug, the
fonts' own TrueType hinting instructions and horizontal hinting.
