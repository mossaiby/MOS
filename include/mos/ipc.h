/* MOS IPC ABI: message ports, shared memory, display and input hand-over.
 * Used by the user-space compositor (user/gui/compositor.c) and libmosgui, but generic.
 *
 * Ports: a port is a message queue owned by the process that created it. Anybody who
 * knows its id (or its name) can send; only the owner receives. Every message carries the
 * sender's pid, stamped by the kernel (0 for kernel-generated messages). Messages are at
 * most MOS_PORT_MSG_MAX bytes; a full queue makes SYS_PORT_SEND fail with EAGAIN. Ports
 * die with their owner.
 *
 * Shared memory: SYS_SHM_CREATE allocates zeroed pages. The creator and every process it
 * granted (SYS_SHM_GRANT) may map it. The memory is freed when the creator has released
 * it (or exited) and the last mapping is gone. */
#ifndef MOS_IPC_H
#define MOS_IPC_H
#include <stdint.h>

#define MOS_PORT_MSG_MAX   1024
#define MOS_PORT_NAME_MAX  32
#define MOS_PORT_DEFAULT_CAPACITY (64 * 1024)   /* bytes of queued messages */
#define MOS_PORT_NOWAIT 0xFFFFFFFFu               /* SYS_PORT_RECV timeout: fail with EAGAIN if empty */

typedef struct {
    int32_t sender_pid;      /* 0 = kernel */
    uint32_t len;
} mos_port_msg_info;

typedef struct {
    uint64_t addr;           /* where it is mapped in the caller */
    uint64_t size;
    uint32_t width, height;  /* framebuffer only */
    uint32_t pitch, bpp;
} mos_map_info;

/* Kernel-generated messages (sender_pid 0); the first word is the type. */
#define MOS_KMSG_KEY        0x4B4D0001u
#define MOS_KMSG_MOUSE      0x4B4D0002u
#define MOS_KMSG_PROC_EXIT  0x4B4D0003u
#define MOS_KMSG_DISPLAY    0x4B4D0004u   /* a new display mode was asked for: mos_display_set_mode */

typedef struct {
    uint32_t type;           /* MOS_KMSG_KEY */
    uint32_t key;            /* MOS_KEY_* / ASCII (mos/gui.h) */
    uint32_t ch;             /* translated character */
    uint32_t mods;           /* MOS_MOD_* */
    uint32_t pressed;
} mos_kmsg_key;

typedef struct {
    uint32_t type;           /* MOS_KMSG_MOUSE */
    int32_t dx, dy;          /* relative motion */
    uint32_t absolute;       /* MOS_MOUSE_* flags; ABSOLUTE: ax/ay are the pointer's position */
    uint32_t ax, ay;
    uint32_t buttons;        /* MOS_BTN_* held */
    int32_t wheel;
    uint32_t mods;
} mos_kmsg_mouse;
/* mos_kmsg_mouse.absolute bits. A touch screen used as a touchpad moves the pointer by dx/dy
 * and taps to click; its reports also carry MOS_MOUSE_TOUCH with the finger's position on the
 * screen in ax/ay (0..65535), and mark where each touch starts and ends, so the window system
 * can let a touch that starts on its on-screen keyboard press a key instead. */
#define MOS_MOUSE_ABSOLUTE    1u
#define MOS_MOUSE_TOUCH       2u
#define MOS_MOUSE_TOUCH_START 4u   /* a finger came down (dx = dy = 0, no buttons) */
#define MOS_MOUSE_TOUCH_END   8u   /* it lifted; follows the tap's click, if any */

typedef struct {
    uint32_t type;           /* MOS_KMSG_PROC_EXIT */
    int32_t pid;
} mos_kmsg_exit;

typedef struct {
    uint32_t type;           /* MOS_KMSG_DISPLAY */
    uint32_t width, height;  /* the mode asked for (by `display`, or the host window's new size) */
} mos_kmsg_display;

/* Display driver (SYS_DISPLAY_*). */
#define MOS_DISPLAY_MAX_MODES 32
#define MOS_MAX_SCREENS 4          /* outputs (monitors) one framebuffer can be spread over */
#define MOS_DISPLAY_HW_CURSOR 1u   /* the hardware draws the mouse pointer (SYS_DISPLAY_CURSOR) */
#define MOS_DISPLAY_FLUSH     2u   /* changed pixels reach the screen only through SYS_DISPLAY_FLUSH */
#define MOS_DISPLAY_MODESET   4u   /* the resolution can be changed */
#define MOS_DISPLAY_TOUCH     8u   /* the screen has a touch panel (the on-screen keyboard shows) */
#define MOS_CURSOR_SIZE 64         /* hardware cursor images: 64x64 ARGB, alpha in the top byte */
#define MOS_CURSOR_SET  0          /* SYS_DISPLAY_CURSOR(op, const uint32_t* image, hot_x, hot_y) */
#define MOS_CURSOR_MOVE 1          /* (op, x, y) */
#define MOS_CURSOR_HIDE 2          /* (op) */

typedef struct {
    uint16_t width, height;
} mos_display_mode;

typedef struct {
    char driver[16];             /* "virtio-gpu", "bochs", "ramfb", "rpi", "gop", "vbe" */
    uint32_t width, height, pitch;
    uint32_t flags;              /* MOS_DISPLAY_* */
    uint32_t preferred_w, preferred_h;   /* the monitor's or host window's size; 0 if unknown */
    uint32_t nmodes;
    mos_display_mode modes[MOS_DISPLAY_MAX_MODES];
    uint32_t nscreens;           /* outputs showing parts of the framebuffer (1 or more) */
    struct { int32_t x, y; uint32_t w, h; } screens[MOS_MAX_SCREENS];   /* each one's part */
} mos_display_info;

typedef struct {
    int32_t x, y;
    uint32_t w, h;
} mos_rect;

#endif
