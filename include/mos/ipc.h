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
    uint32_t absolute;       /* 1: ax/ay are positions on a 0..65535 scale */
    uint32_t ax, ay;
    uint32_t buttons;        /* MOS_BTN_* held */
    int32_t wheel;
    uint32_t mods;
} mos_kmsg_mouse;

typedef struct {
    uint32_t type;           /* MOS_KMSG_PROC_EXIT */
    int32_t pid;
} mos_kmsg_exit;

#endif
