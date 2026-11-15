# Graphics, Window System and Input

## Architecture

```
 apps (terminal, files, editor, sysinfo, demo, desktop)     user space, libmosgui
   │  SYS_WIN_CREATE / PRESENT / EVENT / MOVE / LIST / ACTIVATE, SYS_GET_FONT
 kernel/gui/gui.cpp  compositor + window manager thread
   │  back buffer → linear framebuffer (VBE mode from the bootloader)
 input layer (drivers/input.cpp) ← PS/2 (IRQ 1/12), USB HID (UHCI poll thread)
```

**Decision**: the compositor and window manager run inside the kernel as one
thread, while the desktop, task bar and every application are ordinary
processes. Trade-off: a user-space display server would isolate GUI faults
from the kernel but needs shared-memory IPC and a protocol; the in-kernel
compositor gave a working, fast, testable GUI with very little code. The
interface to applications is narrow (surfaces + event queues), so moving the
compositor to user space later does not change applications.

- Every window owns a surface (32-bit XRGB) whose frames are mapped both into
  the owning process and into the kernel. Applications never touch the
  framebuffer; they draw into their surface and call `present(rect)`.
- The compositor keeps up to 16 damage rectangles and recomposes only those:
  background → windows bottom-to-top (decorations drawn by the WM) → cursor →
  copy to the framebuffer.
- Interrupt handlers only queue raw input; all window-manager logic runs in the
  compositor thread.

## Window manager

Title bar with close / maximise / minimise buttons, focused/unfocused colours,
drag to move, bottom-right grip to resize (outline, then `MOS_EV_RESIZE` to
the app which calls `mgui_resize`), click to raise and focus, Alt+Tab, Alt+F4,
z-order bands (desktop windows at the bottom, panels on top). Each window has
an event queue (keys with translated characters and modifiers, mouse
move/down/up/wheel with client coordinates, resize, close, focus, window-list
changes for panels).

## Desktop (`/bin/desktop`) and layout file

The desktop process creates a full-screen `MOS_WIN_DESKTOP` window
(background, icons) and a `MOS_WIN_PANEL` task bar (start menu, one button per
window, clock). Its layout comes from **`/etc/desktop.conf`**: background
gradient or colour, panel position/height/colours, icon size/colours,
wallpaper text, launchers (name, program, optional position) and autostart
programs. Edit it in MOS with `editor /etc/desktop.conf`, or in `sysroot/etc/`
before building. `/etc/init.conf` decides whether the desktop starts.

## Applications

| Program | Description |
|---|---|
| terminal | VT100-subset emulator on a pseudo-terminal running `/bin/sh`; scrollback (wheel, PgUp/PgDn), resizable |
| files | file manager: navigate, open in editor, run programs from /bin, new folder, delete |
| editor | text editor: load/save (Ctrl+S), cursor keys, line numbers, mouse positioning |
| sysinfo | OS/CPU/memory/process information, refreshed every second |
| demo | animated plasma + bouncing balls (click adds balls, 1–3 switch effects) |

## libmosgui

`<mos/mosgui.h>`: window creation/resize/present/events, canvas drawing
(pixels, lines, rectangles, circles, gradients, blits, 8×16 text, bevels,
buttons). The font is the machine's VGA BIOS 8×16 font, copied by the
bootloader and served by `SYS_GET_FONT`.

## Input

- PS/2: i8042 initialisation, keyboard scan set 1 with shift/caps/ctrl,
  extended keys; mouse 3-byte packets or IntelliMouse 4-byte (wheel).
- USB: UHCI controller, devices on root ports: HID boot keyboard (8-byte
  reports, press/release diffing), boot mouse, QEMU tablet (absolute).
- Without the GUI, keys go to the console TTY (arrows as VT100 sequences).

## Limitations / plans

UEFI GOP framebuffer provider, alpha blending and transparency, window
shadows, a user-space compositor, xHCI/EHCI, USB hubs, clipboard.
