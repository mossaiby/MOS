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

namespace ipc {

void ports_on_exit(int pid);
void shm_on_exit(proc::Process* p, bool exiting);

static int g_fb_owner;          // pid
static uint64_t g_fb_va;        // in the owner
static int g_input_port, g_input_owner;
static constexpr int MAX_WATCH = 4;
static int g_watch_port[MAX_WATCH], g_watch_owner[MAX_WATCH];
static uint32_t* g_fb_kernel;   // kernel view for screen_pixel

void init() {
    auto& bi = kern::g_bootinfo;
    if (bi.fb_addr && bi.fb_bpp == 32)
        g_fb_kernel = (uint32_t*)mm::map_framebuffer(bi.fb_addr, (uint64_t)bi.fb_pitch * bi.fb_height);
}

void screen_size(uint32_t* w, uint32_t* h) {
    auto& bi = kern::g_bootinfo;
    *w = g_fb_kernel ? bi.fb_width : 0;
    *h = g_fb_kernel ? bi.fb_height : 0;
}

uint32_t screen_pixel(uint32_t x, uint32_t y) {
    auto& bi = kern::g_bootinfo;
    if (!g_fb_kernel || x >= bi.fb_width || y >= bi.fb_height) return 0;
    return g_fb_kernel[y * (bi.fb_pitch / 4) + x] & 0xFFFFFF;
}

int display_owner() { return g_fb_owner; }

int fb_acquire(proc::Process* p, mos_map_info* out) {
    auto& bi = kern::g_bootinfo;
    if (!proc::is_root(&p->cred)) return -MOS_EPERM;
    if (!g_fb_kernel) return -MOS_ENODEV;
    uint64_t size = mm::align_up((uint64_t)bi.fb_pitch * bi.fb_height, mm::PAGE_SIZE);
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
        for (uint64_t off = 0; off < size; off += mm::PAGE_SIZE)
            mm::map_page(p->as, va + off, bi.fb_addr + off,
                         mm::PTE_USER | mm::PTE_WRITE | mm::PTE_NX | mm::PTE_SHARED | mm::framebuffer_cache_bits());
        LOG("display", "framebuffer %ux%u handed to pid %d", bi.fb_width, bi.fb_height, p->pid);
    }
    memset(out, 0, sizeof *out);
    out->addr = va;
    out->size = size;
    out->width = bi.fb_width;
    out->height = bi.fb_height;
    out->pitch = bi.fb_pitch;
    out->bpp = bi.fb_bpp;
    return 0;
}

// Input sink: drivers report from interrupt context; messages go to the attached port.
static void sink_key(uint32_t key, uint32_t ch, bool pressed, uint32_t mods) {
    mos_kmsg_key m = {MOS_KMSG_KEY, key, ch, mods, pressed ? 1u : 0u};
    if (g_input_port) port_send(g_input_port, 0, &m, sizeof m);
}

static void sink_mouse(int dx, int dy, bool absolute, uint32_t ax, uint32_t ay, uint32_t buttons, int wheel) {
    mos_kmsg_mouse m = {MOS_KMSG_MOUSE, dx, dy, absolute ? 1u : 0u, ax, ay, buttons, wheel, input::modifiers()};
    if (g_input_port) port_send(g_input_port, 0, &m, sizeof m);
}

static const input::Sink g_sink = {sink_key, sink_mouse};

int input_attach(proc::Process* p, int port) {
    if (!proc::is_root(&p->cred)) return -MOS_EPERM;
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
    if (!proc::is_root(&p->cred)) return -MOS_EPERM;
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
