// virtio-gpu (virtio-v1.1 section 5.7), 2D only: one host resource per mode, backed by
// physically contiguous guest RAM that the kernel and the compositor draw into; changed areas
// are copied to the host (TRANSFER_TO_HOST_2D) and shown (RESOURCE_FLUSH) on flush. The mouse
// pointer is a 64x64 resource on the cursor queue. Commands are synchronous: the caller spins,
// with interrupts off, until the device has answered.
//
// A device with several outputs (QEMU's max_outputs=2: two monitors) gets one resource as wide
// as all of them side by side, each output showing its own equal part (SET_SCANOUT takes a
// rectangle of the resource): one desktop spread over the monitors. The pointer belongs to the
// output it is over; moving to another one hides it on the old one.
#include "drivers/display.h"
#include "drivers/virtio.h"
#include "core/kernel.h"
#include "core/log.h"
#include "mm/mm.h"
#include "mos_common.h"

namespace dev::display {
namespace {

enum : uint32_t {
    CMD_GET_DISPLAY_INFO = 0x0100, CMD_RESOURCE_CREATE_2D, CMD_RESOURCE_UNREF, CMD_SET_SCANOUT,
    CMD_RESOURCE_FLUSH, CMD_TRANSFER_TO_HOST_2D, CMD_RESOURCE_ATTACH_BACKING, CMD_RESOURCE_DETACH_BACKING,
    CMD_UPDATE_CURSOR = 0x0300, CMD_MOVE_CURSOR,
    RESP_OK_NODATA = 0x1100, RESP_OK_DISPLAY_INFO,
    FORMAT_B8G8R8A8 = 1, FORMAT_B8G8R8X8 = 2,
    EVENT_DISPLAY = 1,
    CFG_EVENTS_READ = 0, CFG_EVENTS_CLEAR = 4, CFG_NUM_SCANOUTS = 8,
};

struct Hdr {
    uint32_t type, flags;
    uint64_t fence;
    uint32_t ctx;
    uint8_t ring, pad[3];
};
struct Rect {
    uint32_t x, y, w, h;
};
struct DisplayInfo {
    Hdr hdr;
    struct {
        Rect r;
        uint32_t enabled, flags;
    } modes[16];
};
struct Create2D {
    Hdr hdr;
    uint32_t id, format, width, height;
};
struct Unref {
    Hdr hdr;
    uint32_t id, pad;
};
struct Scanout {
    Hdr hdr;
    Rect r;
    uint32_t scanout, id;
};
struct Flush {
    Hdr hdr;
    Rect r;
    uint32_t id, pad;
};
struct Transfer {
    Hdr hdr;
    Rect r;
    uint64_t offset;
    uint32_t id, pad;
};
struct Attach {
    Hdr hdr;
    uint32_t id, n;
    uint64_t addr;      // one entry: the backing is contiguous
    uint32_t len, pad;
};
struct Cursor {
    Hdr hdr;
    uint32_t scanout, x, y, pad0;
    uint32_t id, hot_x, hot_y, pad1;
};

constexpr int QSIZE = 16;
constexpr uint32_t CURSOR_ID = 1;
constexpr uint32_t g_drv_max_w = 2560, g_drv_max_h = 1600;   // per output

virtio::Device g_dev;
virtio::Queue g_ctrl, g_cursorq;
uint64_t g_cmd_phys, g_cur_phys;     // one page each: request, then the response at +2048
uint8_t* g_cmd;
uint8_t* g_cur;
uint64_t g_cursor_img;               // 64x64x4 = 4 pages
bool g_cursor_ok;
uint32_t g_next_id = 2;
uint32_t g_res;                      // current scanout resource
uint64_t g_back_phys;
size_t g_back_pages;
uint32_t g_w, g_h;
uint32_t g_nout = 1, g_out_w;        // outputs in use, the width of each one's part
uint32_t g_cur_out;                  // the output the pointer is on
int g_hot_x, g_hot_y;
bool g_dead;

// Send the request in the queue's page (len bytes), wait for the answer. Lock held.
uint32_t submit(virtio::Queue& q, uint64_t page, uint8_t* va, uint32_t len, uint32_t resp_len) {
    if (g_dead) return 0;
    virtio::Buf b[2] = {{page, len, false}, {page + 2048, resp_len, true}};
    auto* resp = (Hdr*)(va + 2048);
    resp->type = 0;
    if (q.push(b, 2, (void*)1) < 0) return 0;
    q.kick();
    void* cookie;
    uint32_t got;
    for (uint64_t spin = 0;; spin++) {
        if (q.pop(&cookie, &got)) break;
        if (spin > 200000000ull) {   // seconds: the device is gone
            g_dead = true;
            LOG("display", "virtio-gpu: no answer, giving up");
            return 0;
        }
        arch::pause();
    }
    return resp->type;
}

template <class T> T* req(uint8_t* va, uint32_t type) {
    memset(va, 0, 4096);
    T* r = (T*)va;
    r->hdr.type = type;
    return r;
}

uint32_t ctrl(uint32_t len, uint32_t resp_len = sizeof(Hdr)) { return submit(g_ctrl, g_cmd_phys, g_cmd, len, resp_len); }

bool display_info(uint32_t* w, uint32_t* h) {
    kern::IrqLockGuard g(g_ctrl.lock);
    memset(g_cmd, 0, 4096);
    ((Hdr*)g_cmd)->type = CMD_GET_DISPLAY_INFO;
    if (ctrl(sizeof(Hdr), sizeof(DisplayInfo)) != RESP_OK_DISPLAY_INFO) return false;
    auto* di = (DisplayInfo*)(g_cmd + 2048);
    if (!di->modes[0].enabled || !di->modes[0].r.w) return false;
    *w = di->modes[0].r.w;
    *h = di->modes[0].r.h;
    return true;
}

bool create_backed(uint32_t id, uint32_t format, uint32_t w, uint32_t h, uint64_t phys, uint32_t len) {
    auto* c = req<Create2D>(g_cmd, CMD_RESOURCE_CREATE_2D);
    c->id = id;
    c->format = format;
    c->width = w;
    c->height = h;
    if (ctrl(sizeof *c) != RESP_OK_NODATA) return false;
    auto* a = req<Attach>(g_cmd, CMD_RESOURCE_ATTACH_BACKING);
    a->id = id;
    a->n = 1;
    a->addr = phys;
    a->len = len;
    if (ctrl(sizeof *a) == RESP_OK_NODATA) return true;
    auto* u = req<Unref>(g_cmd, CMD_RESOURCE_UNREF);
    u->id = id;
    ctrl(sizeof *u);
    return false;
}

void transfer_flush(uint32_t id, uint32_t x, uint32_t y, uint32_t w, uint32_t h) {
    auto* t = req<Transfer>(g_cmd, CMD_TRANSFER_TO_HOST_2D);
    t->r = {x, y, w, h};
    t->offset = ((uint64_t)y * g_w + x) * 4;
    t->id = id;
    ctrl(sizeof *t);
    auto* f = req<Flush>(g_cmd, CMD_RESOURCE_FLUSH);
    f->r = {x, y, w, h};
    f->id = id;
    ctrl(sizeof *f);
}

bool set_mode(uint32_t w, uint32_t h, Mode* out) {
    size_t pages = mm::align_up((uint64_t)w * h * 4, mm::PAGE_SIZE) / mm::PAGE_SIZE;
    uint64_t phys = mm::alloc_pages(pages);
    if (!phys) return false;
    uint32_t id = g_next_id++;
    {
        kern::IrqLockGuard g(g_ctrl.lock);
        if (!create_backed(id, FORMAT_B8G8R8X8, w, h, phys, (uint32_t)(pages * mm::PAGE_SIZE))) {
            mm::free_pages(phys, pages);
            return false;
        }
        uint32_t n = g_nout, ow = (w / n) & ~7u;
        bool ok = ow >= 160;
        for (uint32_t i = 0; ok && i < n; i++) {
            auto* s = req<Scanout>(g_cmd, CMD_SET_SCANOUT);
            s->r = {i * ow, 0, ow, h};
            s->scanout = i;
            s->id = id;
            ok = ctrl(sizeof *s) == RESP_OK_NODATA;
        }
        if (!ok) {
            auto* u = req<Unref>(g_cmd, CMD_RESOURCE_UNREF);
            u->id = id;
            ctrl(sizeof *u);
            mm::free_pages(phys, pages);
            return false;
        }
        g_out_w = ow;
        out->nscreens = n > 1 ? n : 0;
        for (uint32_t i = 0; n > 1 && i < n; i++) out->screens[i] = {i * ow, 0, ow, h};
        uint32_t old = g_res;
        g_res = id;
        g_w = w;
        g_h = h;
        transfer_flush(id, 0, 0, w, h);
        if (old) {
            auto* d = req<Unref>(g_cmd, CMD_RESOURCE_DETACH_BACKING);
            d->id = old;
            ctrl(sizeof *d);
            auto* u = req<Unref>(g_cmd, CMD_RESOURCE_UNREF);
            u->id = old;
            ctrl(sizeof *u);
        }
    }
    // The old backing is no longer the device's; nobody maps it any more (the owner's view
    // was taken away before the mode change), so it can go.
    if (g_back_phys) mm::free_pages(g_back_phys, g_back_pages);
    g_back_phys = phys;
    g_back_pages = pages;
    out->phys = phys;
    out->width = w;
    out->height = h;
    out->pitch = w * 4;
    out->cache_bits = 0;   // ordinary RAM
    out->kernel = mm::phys_to_virt<uint32_t>(phys);
    return true;
}

// The host's display changed (a QEMU window was resized): ask for a mode of the new size.
void check_events() {
    uint32_t ev = g_dev.cfg32(CFG_EVENTS_READ);
    if (!(ev & EVENT_DISPLAY)) return;
    g_dev.cfg_write32(CFG_EVENTS_CLEAR, ev);
    uint32_t w, h;
    if (!display_info(&w, &h)) return;
    w &= ~7u;
    if (w > g_drv_max_w) w = g_drv_max_w;
    if (h > g_drv_max_h) h = g_drv_max_h;
    w *= g_nout;   // the first output's size, for each of them
    set_preferred(w, h);
    if (w != g_w || h != g_h) request_mode(w, h);
}

void flush(uint32_t x, uint32_t y, uint32_t w, uint32_t h) {
    {
        kern::IrqLockGuard g(g_ctrl.lock);
        transfer_flush(g_res, x, y, w, h);
    }
}

bool cursor_image(const uint32_t* argb, int hot_x, int hot_y) {
    if (!g_cursor_ok) return false;
    memcpy(mm::phys_to_virt<uint32_t>(g_cursor_img), argb, MOS_CURSOR_SIZE * MOS_CURSOR_SIZE * 4);
    {
        kern::IrqLockGuard g(g_ctrl.lock);
        auto* t = req<Transfer>(g_cmd, CMD_TRANSFER_TO_HOST_2D);
        t->r = {0, 0, MOS_CURSOR_SIZE, MOS_CURSOR_SIZE};
        t->id = CURSOR_ID;
        if (ctrl(sizeof *t) != RESP_OK_NODATA) return false;
    }
    kern::IrqLockGuard g(g_cursorq.lock);
    g_hot_x = hot_x;
    g_hot_y = hot_y;
    auto* c = req<Cursor>(g_cur, CMD_UPDATE_CURSOR);
    c->scanout = g_cur_out;
    c->id = CURSOR_ID;
    c->hot_x = (uint32_t)hot_x;
    c->hot_y = (uint32_t)hot_y;
    c->x = c->y = 0xFFFFFFFFu;   // off screen until the first move
    submit(g_cursorq, g_cur_phys, g_cur, sizeof *c, sizeof(Hdr));
    return true;
}

// A cursor command for output `out` at (x, y) in its own coordinates; UPDATE also (re)loads
// the image, which each output keeps for itself. Cursor lock held.
void cursor_cmd(uint32_t type, uint32_t out, uint32_t x, uint32_t y) {
    auto* c = req<Cursor>(g_cur, type);
    c->scanout = out;
    c->id = CURSOR_ID;
    c->hot_x = (uint32_t)g_hot_x;
    c->hot_y = (uint32_t)g_hot_y;
    c->x = x;
    c->y = y;
    submit(g_cursorq, g_cur_phys, g_cur, sizeof *c, sizeof(Hdr));
}

void cursor_move(int x, int y, bool visible) {
    if (!g_cursor_ok) return;
    kern::IrqLockGuard g(g_cursorq.lock);
    uint32_t out = 0;
    if (g_nout > 1 && g_out_w && x >= 0) {
        out = (uint32_t)x / g_out_w;
        if (out >= g_nout) out = g_nout - 1;
        x -= (int)(out * g_out_w);
    }
    if (out != g_cur_out) {   // to another monitor: hide it on the old one, show it on the new
        cursor_cmd(CMD_MOVE_CURSOR, g_cur_out, 0xFFFFFFFFu, 0xFFFFFFFFu);
        g_cur_out = out;
        if (visible) {
            cursor_cmd(CMD_UPDATE_CURSOR, out, (uint32_t)x, (uint32_t)y);
            return;
        }
    }
    // far off screen hides it
    cursor_cmd(CMD_MOVE_CURSOR, out, visible ? (uint32_t)x : 0xFFFFFFFFu, visible ? (uint32_t)y : 0xFFFFFFFFu);
}

Driver g_drv = {"virtio-gpu", g_drv_max_w, g_drv_max_h, set_mode, flush, cursor_image, cursor_move, check_events};

} // namespace

bool virtio_gpu_probe() {
    const virtio::Handle* h = virtio::find(16);
    if (!h) return false;
    if (!g_dev.init(h) || !g_dev.negotiate(virtio::F_VERSION_1) || !g_dev.setup_queue(0, QSIZE, g_ctrl) ||
        !g_dev.setup_queue(1, QSIZE, g_cursorq)) {
        g_dev.fail();
        return false;
    }
    g_cmd_phys = mm::alloc_page();
    g_cur_phys = mm::alloc_page();
    g_cursor_img = mm::alloc_pages(4);
    if (!g_cmd_phys || !g_cur_phys) return false;
    g_cmd = mm::phys_to_virt<uint8_t>(g_cmd_phys);
    g_cur = mm::phys_to_virt<uint8_t>(g_cur_phys);
    g_dev.driver_ok();
    g_nout = g_dev.cfg32(CFG_NUM_SCANOUTS);
    if (g_nout < 1) g_nout = 1;
    if (g_nout > MOS_MAX_SCREENS) g_nout = MOS_MAX_SCREENS;
    g_drv.max_w = g_drv_max_w * g_nout;

    // Sizes below are one output's; the mode is as wide as all of them.
    uint32_t w = 0, h2 = 0, pw, ph;
    if (display_info(&pw, &ph)) {
        set_preferred((pw & ~7u) * g_nout, ph);
        w = pw;
        h2 = ph;
    }
    uint32_t vw, vh;
    parse_video_arg(kernel_args(), &vw, &vh);
    if (vw) {
        w = vw;
        h2 = vh;
    }
    auto& bi = kern::g_bootinfo;
    if (!w && bi.fb_addr) {   // keep the size the firmware chose
        w = bi.fb_width;
        h2 = bi.fb_height;
    }
    if (!w || w > g_drv_max_w || h2 > g_drv.max_h) {
        w = 1024;
        h2 = 768;
    }
    w &= ~7u;
    Mode m{};
    if (!set_mode(w * g_nout, h2, &m) && !set_mode(1024 * g_nout, 768, &m)) {
        g_dev.reset();
        return false;
    }
    if (g_cursor_img) {
        kern::IrqLockGuard g(g_ctrl.lock);
        g_cursor_ok = create_backed(CURSOR_ID, FORMAT_B8G8R8A8, MOS_CURSOR_SIZE, MOS_CURSOR_SIZE, g_cursor_img, 4 * 4096);
    }
    if (!g_cursor_ok) g_drv.cursor_image = nullptr, g_drv.cursor_move = nullptr;
    char where[48];
    virtio::describe(h, where, sizeof where);
    LOG("display", "virtio-gpu at %s, %u scanout(s)", where, g_dev.cfg32(CFG_NUM_SCANOUTS));
    register_driver(&g_drv, m);
    return true;
}

} // namespace dev::display
