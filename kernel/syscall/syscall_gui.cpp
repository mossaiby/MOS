// Window-system and terminal system calls.
#include "syscall/syscall.h"
#include "syscall/uaccess.h"
#include "proc/process.h"
#include "gui/gui.h"
#include "fs/file.h"
#include "drivers/console.h"
#include "core/kernel.h"
#include "mm/mm.h"
#include "mos_common.h"

namespace sys {

static int64_t sys_win_create(uint64_t uparams, uint64_t uinfo, uint64_t, uint64_t, uint64_t, uint64_t) {
    mos_win_params prm;
    if (copy_from_user(&prm, (void*)uparams, sizeof prm) < 0) return -MOS_EFAULT;
    prm.title[sizeof prm.title - 1] = 0;
    mos_win_info info;
    int r = gui::create_window(proc::current(), prm, &info);
    if (r) return r;
    if (copy_to_user((void*)uinfo, &info, sizeof info) < 0) {
        gui::destroy_window(proc::current(), info.wid);
        return -MOS_EFAULT;
    }
    return info.wid;
}

static int64_t sys_win_destroy(uint64_t wid, uint64_t, uint64_t, uint64_t, uint64_t, uint64_t) {
    return gui::destroy_window(proc::current(), (int)wid);
}

static int64_t sys_win_present(uint64_t wid, uint64_t x, uint64_t y, uint64_t w, uint64_t h, uint64_t) {
    return gui::present(proc::current(), (int)wid, (int)x, (int)y, (uint32_t)w, (uint32_t)h);
}

static int64_t sys_win_event(uint64_t wid, uint64_t uev, uint64_t timeout, uint64_t, uint64_t, uint64_t) {
    if (!user_range_ok(uev, sizeof(mos_event), true)) return -MOS_EFAULT;
    mos_event ev;
    int r = gui::next_event(proc::current(), (int)(int64_t)wid, &ev, (uint32_t)timeout);
    if (r == 1 && copy_to_user((void*)uev, &ev, sizeof ev) < 0) return -MOS_EFAULT;
    return r;
}

static int64_t sys_win_set_title(uint64_t wid, uint64_t utitle, uint64_t, uint64_t, uint64_t, uint64_t) {
    char t[64];
    int64_t r = strncpy_from_user(t, (const char*)utitle, sizeof t);
    if (r == -MOS_ENAMETOOLONG) t[63] = 0;
    else if (r < 0) return r;
    return gui::set_title(proc::current(), (int)wid, t);
}

static int64_t sys_win_move(uint64_t wid, uint64_t x, uint64_t y, uint64_t w, uint64_t h, uint64_t uinfo) {
    mos_win_info info;
    int r = gui::move_resize(proc::current(), (int)wid, (int)(int64_t)x, (int)(int64_t)y, (uint32_t)w, (uint32_t)h, &info);
    if (r) return r;
    if (uinfo && copy_to_user((void*)uinfo, &info, sizeof info) < 0) return -MOS_EFAULT;
    return 0;
}

static int64_t sys_screen_info(uint64_t uinfo, uint64_t, uint64_t, uint64_t, uint64_t, uint64_t) {
    if (!gui::available()) return -MOS_ENODEV;
    mos_screen_info si;
    gui::screen_info(&si);
    return copy_to_user((void*)uinfo, &si, sizeof si);
}

static int64_t sys_get_font(uint64_t ubuf, uint64_t len, uint64_t, uint64_t, uint64_t, uint64_t) {
    if (len < sizeof kern::g_font) return -MOS_EINVAL;
    return copy_to_user((void*)ubuf, kern::g_font, sizeof kern::g_font);
}

static int64_t sys_win_list(uint64_t ubuf, uint64_t max, uint64_t, uint64_t, uint64_t, uint64_t) {
    if (max > 64) max = 64;
    mos_win_entry tmp[64];
    int n = gui::list_windows(tmp, (int)max);
    int r = copy_to_user((void*)ubuf, tmp, n * sizeof(mos_win_entry));
    return r < 0 ? r : n;
}

static int64_t sys_win_activate(uint64_t wid, uint64_t action, uint64_t, uint64_t, uint64_t, uint64_t) {
    return gui::activate((int)wid, (int)action);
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
    register_syscall(SYS_WIN_CREATE, sys_win_create);
    register_syscall(SYS_WIN_DESTROY, sys_win_destroy);
    register_syscall(SYS_WIN_PRESENT, sys_win_present);
    register_syscall(SYS_WIN_EVENT, sys_win_event);
    register_syscall(SYS_WIN_SET_TITLE, sys_win_set_title);
    register_syscall(SYS_WIN_MOVE, sys_win_move);
    register_syscall(SYS_SCREEN_INFO, sys_screen_info);
    register_syscall(SYS_GET_FONT, sys_get_font);
    register_syscall(SYS_WIN_LIST, sys_win_list);
    register_syscall(SYS_WIN_ACTIVATE, sys_win_activate);
    register_syscall(SYS_PTY_OPEN, sys_pty_open);
}

} // namespace sys
