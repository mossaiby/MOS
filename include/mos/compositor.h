/* MOS compositor protocol (libmosgui <-> /bin/compositor), carried in port messages
 * (mos/ipc.h). The compositor owns the port named MOS_COMPOSITOR_PORT; each client
 * creates an anonymous port for replies and events and announces it with CMSG_HELLO.
 * The compositor identifies clients by the kernel-stamped sender pid, so a client can
 * only act on its own windows (window lists and activation are open to everybody:
 * task bars need them).
 *
 * Surfaces: the client creates a shared-memory object of w*h*4 bytes (XRGB, stride w),
 * grants it to the compositor's pid and passes its id in CMSG_CREATE / CMSG_ATTACH. */
#ifndef MOS_COMPOSITOR_H
#define MOS_COMPOSITOR_H
#include <stdint.h>
#include <mos/gui.h>

#define MOS_COMPOSITOR_PORT "compositor"

/* Window surfaces: w*h 32-bit pixels (stride w) in shared memory, followed at
 * MOS_SURFACE_LOCK_OFFSET by a 32-bit lock word (0 free, 1 held). The client draws into a
 * private buffer and copies finished frames into the surface while holding the lock; the
 * compositor holds it while it reads the surface. So the screen only ever shows complete
 * frames, never a half-redrawn window. Either side holds the lock only for one copy, and the
 * compositor gives up waiting after a while (a client that died holding it). A surface too
 * small to hold the lock word is read without locking. */
#define MOS_SURFACE_LOCK_OFFSET(w, h) (((uint64_t)(w) * (uint64_t)(h) * 4 + 63) & ~(uint64_t)63)
#define MOS_SURFACE_SIZE(w, h) (MOS_SURFACE_LOCK_OFFSET(w, h) + 64)

enum {
    /* client -> compositor */
    CMSG_HELLO = 1,     /* port: the client's port. Reply SMSG_WELCOME */
    CMSG_CREATE,        /* seq, params, shm, w, h. Reply SMSG_CREATED */
    CMSG_DESTROY,       /* wid */
    CMSG_PRESENT,       /* wid, x, y, w, h (w == 0: whole surface) */
    CMSG_TITLE,         /* wid, title */
    CMSG_MOVE,          /* wid, x, y */
    CMSG_ATTACH,        /* seq, wid, shm, w, h: new surface (resize). Reply SMSG_ATTACHED */
    CMSG_LIST,          /* seq. Reply: SMSG_LIST (possibly several, last has more == 0) */
    CMSG_ACTIVATE,      /* wid, action (MOS_ACT_*) */
    CMSG_SCREEN,        /* seq. Reply SMSG_SCREEN */
    CMSG_CLIP_SET,      /* seq, shm (granted to the compositor), w = length, action = kind. Reply SMSG_CLIP */
    CMSG_CLIP_GET,      /* seq. Reply SMSG_CLIP: result = shm granted to the client (or -errno / 0 when
                           empty), w = length, x = kind; map it at once (the compositor drops it later) */
    CMSG_OPACITY,       /* wid, action = opacity 0 (invisible) .. 255 (opaque, the default) */
    /* compositor -> client */
    SMSG_WELCOME = 100, /* width, height */
    SMSG_CREATED,       /* seq, result (wid or -errno), x, y, w, h */
    SMSG_ATTACHED,      /* seq, result */
    SMSG_LIST,          /* seq, count, more, entries */
    SMSG_SCREEN,        /* seq, info */
    SMSG_EVENT,         /* event */
    SMSG_CLIP,          /* seq, result, w, x */
};

typedef struct {
    uint32_t type;
    uint32_t seq;
    int32_t wid;
    int32_t port;          /* HELLO */
    int32_t shm;           /* CREATE, ATTACH */
    int32_t x, y;
    uint32_t w, h;
    int32_t action;        /* ACTIVATE */
    mos_win_params params; /* CREATE */
    char title[64];        /* TITLE */
} mos_cmsg;

#define MOS_SMSG_LIST_MAX 10
#define MOS_CLIP_MAX (4u << 20)   /* bytes */
#define MOS_CLIP_TEXT  0          /* UTF-8 text */
#define MOS_CLIP_FILES 1          /* absolute paths, one per line (copy and paste of files) */

typedef struct {
    uint32_t type;
    uint32_t seq;
    int32_t result;
    int32_t x, y;
    uint32_t w, h;
    uint32_t count, more;
    mos_screen_info screen;
    mos_event event;
    mos_win_entry entries[MOS_SMSG_LIST_MAX];
} mos_smsg;

#endif
