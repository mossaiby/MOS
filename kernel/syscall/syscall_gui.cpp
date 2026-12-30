// Display, IPC and terminal system calls. The window system itself is a user process
// (/bin/compositor); the kernel provides ports, shared memory and the display hand-over.
#include "syscall/syscall.h"
#include "syscall/uaccess.h"
#include "proc/process.h"
#include "ipc/ipc.h"
#include "fs/file.h"
#include "drivers/console.h"
#include "core/kernel.h"
#include "mm/mm.h"
#include "drivers/display.h"
#include "mos_common.h"
#include <mos/gui.h>

namespace sys {

static int64_t sys_screen_info(uint64_t uinfo, uint64_t, uint64_t, uint64_t, uint64_t, uint64_t) {
    mos_screen_info si{};
    ipc::screen_size(&si.width, &si.height);
    if (!si.width) return -MOS_ENODEV;
    si.bpp = 32;
    if (dev::display::present() && dev::display::mode().width == si.width) {
        auto& m = dev::display::mode();
        si.nscreens = m.nscreens;
        for (uint32_t i = 0; i < m.nscreens && i < 4; i++)
            si.screens[i] = {(int32_t)m.screens[i].x, (int32_t)m.screens[i].y, m.screens[i].w, m.screens[i].h};
    }
    return copy_to_user((void*)uinfo, &si, sizeof si);
}

static int64_t sys_get_font(uint64_t ubuf, uint64_t len, uint64_t, uint64_t, uint64_t, uint64_t) {
    if (len < sizeof kern::g_font) return -MOS_EINVAL;
    return copy_to_user((void*)ubuf, kern::g_font, sizeof kern::g_font);
}

static int copy_name(uint64_t uname, char* name) {
    if (!uname) { name[0] = 0; return 0; }
    int64_t r = strncpy_from_user(name, (const char*)uname, MOS_PORT_NAME_MAX);
    return r < 0 ? (int)r : 0;
}

static int64_t sys_port_create(uint64_t uname, uint64_t capacity, uint64_t, uint64_t, uint64_t, uint64_t) {
    char name[MOS_PORT_NAME_MAX];
    int r = copy_name(uname, name);
    if (r) return r;
    return ipc::port_create(proc::current(), name, (uint32_t)capacity);
}

static int64_t sys_port_destroy(uint64_t id, uint64_t, uint64_t, uint64_t, uint64_t, uint64_t) {
    return ipc::port_destroy(proc::current(), (int)id);
}

static int64_t sys_port_lookup(uint64_t uname, uint64_t, uint64_t, uint64_t, uint64_t, uint64_t) {
    char name[MOS_PORT_NAME_MAX];
    int r = copy_name(uname, name);
    if (r) return r;
    return ipc::port_lookup(name);
}

static int64_t sys_port_send(uint64_t id, uint64_t umsg, uint64_t len, uint64_t, uint64_t, uint64_t) {
    if (len > MOS_PORT_MSG_MAX) return -MOS_EINVAL;
    uint8_t buf[MOS_PORT_MSG_MAX];
    if (copy_from_user(buf, (const void*)umsg, len) < 0) return -MOS_EFAULT;
    return ipc::port_send((int)id, proc::current()->pid, buf, (uint32_t)len);
}

static int64_t sys_port_recv(uint64_t id, uint64_t ubuf, uint64_t cap, uint64_t timeout, uint64_t uinfo, uint64_t) {
    uint8_t buf[MOS_PORT_MSG_MAX];
    if (cap > sizeof buf) cap = sizeof buf;
    if (!user_range_ok(ubuf, cap, true)) return -MOS_EFAULT;
    int sender = 0;
    int n = ipc::port_recv(proc::current(), (int)id, buf, (uint32_t)cap, (uint32_t)timeout, &sender);
    if (n < 0) return n;
    if (copy_to_user((void*)ubuf, buf, (size_t)n) < 0) return -MOS_EFAULT;
    if (uinfo) {
        mos_port_msg_info info = {sender, (uint32_t)n};
        if (copy_to_user((void*)uinfo, &info, sizeof info) < 0) return -MOS_EFAULT;
    }
    return n;
}

static int64_t sys_shm_create(uint64_t size, uint64_t, uint64_t, uint64_t, uint64_t, uint64_t) {
    return ipc::shm_create(proc::current(), size);
}

static int64_t sys_shm_map(uint64_t id, uint64_t uinfo, uint64_t, uint64_t, uint64_t, uint64_t) {
    mos_map_info info;
    int r = ipc::shm_map(proc::current(), (int)id, &info);
    if (r) return r;
    if (uinfo && copy_to_user((void*)uinfo, &info, sizeof info) < 0) return -MOS_EFAULT;
    return (int64_t)info.addr;
}

static int64_t sys_shm_unmap(uint64_t addr, uint64_t, uint64_t, uint64_t, uint64_t, uint64_t) {
    return ipc::shm_unmap(proc::current(), addr);
}

static int64_t sys_shm_grant(uint64_t id, uint64_t pid, uint64_t, uint64_t, uint64_t, uint64_t) {
    return ipc::shm_grant(proc::current(), (int)id, (int)pid);
}

static int64_t sys_shm_release(uint64_t id, uint64_t, uint64_t, uint64_t, uint64_t, uint64_t) {
    return ipc::shm_release(proc::current(), (int)id);
}

static int64_t sys_fb_acquire(uint64_t uinfo, uint64_t, uint64_t, uint64_t, uint64_t, uint64_t) {
    mos_map_info info;
    int r = ipc::fb_acquire(proc::current(), &info);
    if (r) return r;
    return copy_to_user((void*)uinfo, &info, sizeof info);
}

static int64_t sys_display_info(uint64_t uinfo, uint64_t, uint64_t, uint64_t, uint64_t, uint64_t) {
    mos_display_info info;
    dev::display::info(&info);
    if (!dev::display::present()) return -MOS_ENODEV;
    return copy_to_user((void*)uinfo, &info, sizeof info);
}

static int64_t sys_display_set_mode(uint64_t w, uint64_t h, uint64_t uinfo, uint64_t, uint64_t, uint64_t) {
    if (w > 0xFFFF || h > 0xFFFF) return -MOS_EINVAL;
    mos_map_info info{};
    int r = ipc::display_set_mode(proc::current(), (uint32_t)w, (uint32_t)h, &info);
    if (uinfo && info.addr && copy_to_user((void*)uinfo, &info, sizeof info) < 0) return -MOS_EFAULT;
    return r;
}

static int64_t sys_display_flush(uint64_t urects, uint64_t n, uint64_t, uint64_t, uint64_t, uint64_t) {
    mos_rect r[32];
    if (n > 32) return -MOS_EINVAL;
    if (copy_from_user(r, (const void*)urects, n * sizeof r[0]) < 0) return -MOS_EFAULT;
    return ipc::display_flush(proc::current(), r, (int)n);
}

static int64_t sys_display_cursor(uint64_t op, uint64_t a, uint64_t b, uint64_t c, uint64_t, uint64_t) {
    if (op == MOS_CURSOR_SET) {
        if (ipc::display_owner() != proc::current()->pid) return -MOS_EPERM;
        static uint32_t img[MOS_CURSOR_SIZE * MOS_CURSOR_SIZE];   // the owner is one process
        if (copy_from_user(img, (const void*)a, sizeof img) < 0) return -MOS_EFAULT;
        return ipc::display_cursor(proc::current(), (int)op, img, (int)b, (int)c);
    }
    return ipc::display_cursor(proc::current(), (int)op, nullptr, (int)a, (int)b);
}

static int64_t sys_display_read(uint64_t ubuf, uint64_t len, uint64_t uwh, uint64_t, uint64_t, uint64_t) {
    uint32_t wh[2] = {0, 0};
    int r = ipc::screen_read(proc::current(), (uint32_t*)ubuf, len, &wh[0], &wh[1]);
    if (uwh && (r == 0 || r == -MOS_ERANGE) && copy_to_user((void*)uwh, wh, sizeof wh) < 0) return -MOS_EFAULT;
    return r;
}

static int64_t sys_input_attach(uint64_t port, uint64_t, uint64_t, uint64_t, uint64_t, uint64_t) {
    return ipc::input_attach(proc::current(), (int)port);
}

static int64_t sys_display_brightness(uint64_t level, uint64_t, uint64_t, uint64_t, uint64_t, uint64_t) {
    return ipc::display_brightness((int)(int64_t)level);
}

static int64_t sys_proc_watch(uint64_t port, uint64_t, uint64_t, uint64_t, uint64_t, uint64_t) {
    return ipc::proc_watch(proc::current(), (int)port);
}

static int64_t sys_pty_open(uint64_t ufds, uint64_t, uint64_t, uint64_t, uint64_t, uint64_t) {
    fs::File *m, *s;
    int r = dev::console::pty_open(&m, &s);
    if (r) return r;
    proc::Process* p = proc::current();
    int fds[2] = {proc::fd_alloc(p, m), -1};
    if (fds[0] >= 0) fds[1] = proc::fd_alloc(p, s);
    if (fds[0] < 0 || fds[1] < 0) {
        if (fds[0] >= 0) proc::fd_close(p, fds[0]);
        else fs::file_unref(m);
        fs::file_unref(s);
        return -MOS_EMFILE;
    }
    if (copy_to_user((void*)ufds, fds, sizeof fds) < 0) {
        proc::fd_close(p, fds[0]);
        proc::fd_close(p, fds[1]);
        return -MOS_EFAULT;
    }
    return 0;
}

void register_gui_syscalls() {
    register_syscall(SYS_SCREEN_INFO, sys_screen_info);
    register_syscall(SYS_GET_FONT, sys_get_font);
    register_syscall(SYS_PTY_OPEN, sys_pty_open);
    register_syscall(SYS_PORT_CREATE, sys_port_create);
    register_syscall(SYS_PORT_DESTROY, sys_port_destroy);
    register_syscall(SYS_PORT_LOOKUP, sys_port_lookup);
    register_syscall(SYS_PORT_SEND, sys_port_send);
    register_syscall(SYS_PORT_RECV, sys_port_recv);
    register_syscall(SYS_SHM_CREATE, sys_shm_create);
    register_syscall(SYS_SHM_MAP, sys_shm_map);
    register_syscall(SYS_SHM_UNMAP, sys_shm_unmap);
    register_syscall(SYS_SHM_GRANT, sys_shm_grant);
    register_syscall(SYS_SHM_RELEASE, sys_shm_release);
    register_syscall(SYS_FB_ACQUIRE, sys_fb_acquire);
    register_syscall(SYS_INPUT_ATTACH, sys_input_attach);
    register_syscall(SYS_DISPLAY_INFO, sys_display_info);
    register_syscall(SYS_DISPLAY_SET_MODE, sys_display_set_mode);
    register_syscall(SYS_DISPLAY_FLUSH, sys_display_flush);
    register_syscall(SYS_DISPLAY_CURSOR, sys_display_cursor);
    register_syscall(SYS_DISPLAY_READ, sys_display_read);
    register_syscall(SYS_DISPLAY_BRIGHTNESS, sys_display_brightness);
    register_syscall(SYS_PROC_WATCH, sys_proc_watch);
}

} // namespace sys
