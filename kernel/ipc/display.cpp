// Hand-over of the display hardware to a user-space compositor: exclusive framebuffer
// mapping, raw input delivered as port messages, process-exit notifications.
#include "ipc/ipc.h"
#include "gui/fbcon.h"
#include "drivers/input.h"
#include "proc/process.h"
#include "sched/sched.h"
#include "core/kernel.h"
#include "core/log.h"
#include "mm/mm.h"
#include "mos_common.h"
#include "drivers/display.h"
#include "sched/sync.h"
#include "syscall/uaccess.h"

namespace ipc {

void ports_on_exit(int pid);
void shm_on_exit(proc::Process* p, bool exiting);

static int g_fb_owner;          // pid
static uint64_t g_fb_va;        // in the owner
static uint64_t g_fb_size;      // mapped there
static int g_input_port, g_input_owner;
static constexpr int MAX_WATCH = 4;
static int g_watch_port[MAX_WATCH], g_watch_owner[MAX_WATCH];
static sched::Mutex g_mode_lock;   // mode changes and the owner's mapping
int (*g_backlight)(int level);

int display_brightness(int level) {
    if (!g_backlight) return -MOS_ENODEV;
    if (level != -1 && (level < 1 || level > 100)) return -MOS_EINVAL;
    return g_backlight(level);
}

static uint64_t mode_bytes() {
    auto& m = dev::display::mode();
    return mm::align_up((uint64_t)m.pitch * m.height, mm::PAGE_SIZE);
}

// The current mode's framebuffer at va in p, and its description in *out.
static void map_mode(proc::Process* p, uint64_t va, mos_map_info* out) {
    auto& m = dev::display::mode();
    uint64_t size = mode_bytes();
    for (uint64_t off = 0; off < size; off += mm::PAGE_SIZE)
        mm::map_page(p->as, va + off, m.phys + off, mm::PTE_USER | mm::PTE_WRITE | mm::PTE_NX | mm::PTE_SHARED | m.cache_bits);
    g_fb_size = size;
    if (out) {
        memset(out, 0, sizeof *out);
        out->addr = va;
        out->size = size;
        out->width = m.width;
        out->height = m.height;
        out->pitch = m.pitch;
        out->bpp = 32;
    }
}

// A driver asked for a new mode (the host window was resized): the owner sets it.
static void on_mode_request(uint32_t w, uint32_t h) {
    if (g_fb_owner && g_input_port) {
        mos_kmsg_display m = {MOS_KMSG_DISPLAY, w, h};
        port_send(g_input_port, 0, &m, sizeof m);
    } else if (!g_fb_owner) {
        gui::fbcon_display_changing();
        dev::display::set_mode(w, h);
        gui::fbcon_display_changed();
    }
}

void init() { dev::display::set_request_hook(on_mode_request); }

void splash_finish() {
    sched::MutexGuard ml(g_mode_lock);
    if (!g_fb_owner) gui::fbcon_splash_finish();
}

void screen_size(uint32_t* w, uint32_t* h) {
    bool on = dev::display::present();
    *w = on ? dev::display::mode().width : 0;
    *h = on ? dev::display::mode().height : 0;
}

uint32_t screen_pixel(uint32_t x, uint32_t y) {
    auto& m = dev::display::mode();
    if (!dev::display::present() || x >= m.width || y >= m.height) return 0;
    return m.kernel[y * (m.pitch / 4) + x] & 0xFFFFFF;
}

// A screenshot: the framebuffer's pixels, row by row, copied to a user buffer (root only).
int screen_read(proc::Process* p, uint32_t* ubuf, uint64_t len, uint32_t* w, uint32_t* h) {
    if (!proc::capable(&p->cred, MOS_CAP_SYS_ADMIN)) return -MOS_EPERM;
    if (!dev::display::present()) return -MOS_ENODEV;
    sched::MutexGuard ml(g_mode_lock);
    auto& m = dev::display::mode();
    *w = m.width;
    *h = m.height;
    if (len < (uint64_t)m.width * m.height * 4) return -MOS_ERANGE;
    for (uint32_t y = 0; y < m.height; y++)
        if (sys::copy_to_user(ubuf + (uint64_t)y * m.width, m.kernel + (uint64_t)y * (m.pitch / 4), m.width * 4) < 0)
            return -MOS_EFAULT;
    return 0;
}

int display_owner() { return g_fb_owner; }

int fb_acquire(proc::Process* p, mos_map_info* out) {
    if (!proc::capable(&p->cred, MOS_CAP_SYS_ADMIN)) return -MOS_EPERM;
    if (!dev::display::present()) return -MOS_ENODEV;
    sched::MutexGuard ml(g_mode_lock);
    uint64_t size = mode_bytes();
    uint64_t f = sched::lock();
    if (g_fb_owner && g_fb_owner != p->pid) {
        sched::unlock(f);
        return -MOS_EBUSY;
    }
    bool fresh = g_fb_owner != p->pid;
    g_fb_owner = p->pid;
    uint64_t va = g_fb_va;
    if (fresh) {
        va = p->mmap_next;
        p->mmap_next += size + mm::PAGE_SIZE;
        g_fb_va = va;
    }
    sched::unlock(f);
    if (fresh) {
        gui::fbcon_disable();
        map_mode(p, va, out);
        LOG("display", "framebuffer %ux%u handed to pid %d", out->width, out->height, p->pid);
    } else {
        auto& m = dev::display::mode();
        memset(out, 0, sizeof *out);
        out->addr = va;
        out->size = g_fb_size;
        out->width = m.width;
        out->height = m.height;
        out->pitch = m.pitch;
        out->bpp = 32;
    }
    return 0;
}

int display_set_mode(proc::Process* p, uint32_t w, uint32_t h, mos_map_info* out) {
    if (!proc::capable(&p->cred, MOS_CAP_SYS_ADMIN)) return -MOS_EPERM;
    if (!dev::display::present()) return -MOS_ENODEV;
    if (!(dev::display::flags() & MOS_DISPLAY_MODESET)) {
        auto& m = dev::display::mode();
        return w == m.width && h == m.height ? 0 : -MOS_EOPNOTSUPP;
    }
    if (int c = dev::display::check_mode(w, h); c < 0) return c;
    sched::MutexGuard ml(g_mode_lock);
    if (g_fb_owner && g_fb_owner != p->pid) {
        if (!g_input_port) return -MOS_EBUSY;
        mos_kmsg_display m = {MOS_KMSG_DISPLAY, w, h};
        int r = port_send(g_input_port, 0, &m, sizeof m);
        return r < 0 ? r : 1;
    }
    if (!g_fb_owner) {
        gui::fbcon_display_changing();
        int r = dev::display::set_mode(w, h);
        gui::fbcon_display_changed();
        return r;
    }
    // The owner: its view of the old framebuffer goes before the driver may free it.
    mm::unmap_user_range(p->as, g_fb_va, g_fb_size, false, true);
    int r = dev::display::set_mode(w, h);
    uint64_t va = g_fb_va;
    if (r == 0) {
        uint64_t f = sched::lock();
        va = p->mmap_next;
        p->mmap_next += mode_bytes() + mm::PAGE_SIZE;
        g_fb_va = va;
        sched::unlock(f);
        gui::fbcon_display_changed();
    }
    map_mode(p, va, out);   // the new mode, or the old one again
    return r;
}

bool display_owned() { return g_fb_owner != 0; }

static bool is_owner(proc::Process* p) { return g_fb_owner && g_fb_owner == p->pid; }

int display_flush(proc::Process* p, const mos_rect* r, int n) {
    if (!is_owner(p)) return -MOS_EPERM;
    for (int i = 0; i < n; i++) {
        if (r[i].x < 0 || r[i].y < 0) continue;
        dev::display::flush((uint32_t)r[i].x, (uint32_t)r[i].y, r[i].w, r[i].h);
    }
    dev::display::poll();
    return 0;
}

int display_cursor(proc::Process* p, int op, const uint32_t* image, int a, int b) {
    if (!is_owner(p)) return -MOS_EPERM;
    if (!(dev::display::flags() & MOS_DISPLAY_HW_CURSOR)) return -MOS_EOPNOTSUPP;
    switch (op) {
    case MOS_CURSOR_SET: return dev::display::cursor_image(image, a, b) ? 0 : -MOS_EIO;
    case MOS_CURSOR_MOVE: dev::display::cursor_move(a, b, true); return 0;
    case MOS_CURSOR_HIDE: dev::display::cursor_move(0, 0, false); return 0;
    }
    return -MOS_EINVAL;
}

// Input sink: drivers report from interrupt context; messages go to the attached port.
static void sink_key(uint32_t key, uint32_t ch, bool pressed, uint32_t mods) {
    mos_kmsg_key m = {MOS_KMSG_KEY, key, ch, mods, pressed ? 1u : 0u};
    if (g_input_port) port_send(g_input_port, 0, &m, sizeof m);
}

static void sink_mouse(int dx, int dy, uint32_t flags, uint32_t ax, uint32_t ay, uint32_t buttons, int wheel) {
    mos_kmsg_mouse m = {MOS_KMSG_MOUSE, dx, dy, flags, ax, ay, buttons, wheel, input::modifiers()};
    if (g_input_port) port_send(g_input_port, 0, &m, sizeof m);
}

static const input::Sink g_sink = {sink_key, sink_mouse};

int input_attach(proc::Process* p, int port) {
    if (!proc::capable(&p->cred, MOS_CAP_SYS_ADMIN)) return -MOS_EPERM;
    uint64_t f = sched::lock();
    if (g_input_owner && g_input_owner != p->pid) {
        sched::unlock(f);
        return -MOS_EBUSY;
    }
    g_input_owner = p->pid;
    g_input_port = port;
    sched::unlock(f);
    input::set_sink(&g_sink);
    return 0;
}

int proc_watch(proc::Process* p, int port) {
    if (!proc::capable(&p->cred, MOS_CAP_SYS_ADMIN)) return -MOS_EPERM;
    uint64_t f = sched::lock();
    for (int i = 0; i < MAX_WATCH; i++) {
        if (!g_watch_port[i]) {
            g_watch_port[i] = port;
            g_watch_owner[i] = p->pid;
            sched::unlock(f);
            return 0;
        }
    }
    sched::unlock(f);
    return -MOS_ENFILE;
}

void notify_exit(int pid) {
    mos_kmsg_exit m = {MOS_KMSG_PROC_EXIT, pid};
    for (int i = 0; i < MAX_WATCH; i++) {
        int port = g_watch_port[i];
        if (port && g_watch_owner[i] != pid) port_send(port, 0, &m, sizeof m);
    }
}

void on_process_exit(proc::Process* p, bool exiting) {
    shm_on_exit(p, exiting);
    bool lost_display = false;
    uint64_t f = sched::lock();
    if (g_fb_owner == p->pid) { // exiting, or exec: the new image has no mapping
        g_fb_owner = 0;
        g_fb_va = 0;
        g_fb_size = 0;
        lost_display = true;
    }
    if (exiting) {
        if (g_input_owner == p->pid) {
            g_input_owner = 0;
            g_input_port = 0;
        }
        for (int i = 0; i < MAX_WATCH; i++)
            if (g_watch_owner[i] == p->pid) g_watch_port[i] = g_watch_owner[i] = 0;
    }
    bool input_free = !g_input_owner;
    sched::unlock(f);
    if (input_free) input::set_sink(nullptr); // keys go to the console again
    if (lost_display) {
        gui::fbcon_resume();
        LOG("display", "framebuffer released by pid %d", p->pid);
    }
    if (exiting) ports_on_exit(p->pid);
}

} // namespace ipc
