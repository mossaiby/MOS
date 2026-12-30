// Generic IPC for user-space services: message ports, shared memory, and hand-over of the
// framebuffer, the input devices and process-exit notifications to a user process
// (the compositor). ABI: include/mos/ipc.h.
#pragma once
#include <stdint.h>
#include <stddef.h>
#include <mos/ipc.h>

namespace proc { struct Process; }

namespace ipc {

void init();

// ports (port.cpp)
int port_create(proc::Process* p, const char* name, uint32_t capacity); // id or -errno
int port_destroy(proc::Process* p, int id);
int port_lookup(const char* name);
// Queue a message; sender_pid 0 = kernel. Safe from interrupt handlers.
int port_send(int id, int sender_pid, const void* msg, uint32_t len);
// Wait for a message for the owner. timeout_ms 0 = forever. Returns length, -ETIMEDOUT, -EINTR.
int port_recv(proc::Process* p, int id, void* buf, uint32_t cap, uint32_t timeout_ms, int* sender_pid);

// shared memory (shm.cpp)
int shm_create(proc::Process* p, uint64_t size);
int shm_map(proc::Process* p, int id, mos_map_info* out);
int shm_unmap(proc::Process* p, uint64_t addr);
int shm_grant(proc::Process* p, int id, int pid);
int shm_release(proc::Process* p, int id);

// display / input / process watch (display.cpp)
int fb_acquire(proc::Process* p, mos_map_info* out);
int input_attach(proc::Process* p, int port);
int proc_watch(proc::Process* p, int port);
void screen_size(uint32_t* w, uint32_t* h);
uint32_t screen_pixel(uint32_t x, uint32_t y);   // tests: read the framebuffer
int screen_read(proc::Process* p, uint32_t* ubuf, uint64_t len, uint32_t* w, uint32_t* h); // SYS_DISPLAY_READ
int display_brightness(int level);              // SYS_DISPLAY_BRIGHTNESS
extern int (*g_backlight)(int level);            // the platform's backlight control, if any
int display_owner();                             // pid owning the framebuffer, 0 = none
int display_set_mode(proc::Process* p, uint32_t w, uint32_t h, mos_map_info* out);
int display_flush(proc::Process* p, const mos_rect* r, int n);
bool display_owned();   // a process (the compositor) holds the framebuffer
void splash_finish();   // boot is over: the boot splash gives way to the log unless the screen is owned
int display_cursor(proc::Process* p, int op, const uint32_t* image, int a, int b);

// Process teardown: ports, mappings, handles, framebuffer/input ownership. Also used by
// exec for the old image (exiting = false keeps ports and handles, drops mappings).
void on_process_exit(proc::Process* p, bool exiting);
void notify_exit(int pid);                       // post MOS_KMSG_PROC_EXIT to watchers

} // namespace ipc
