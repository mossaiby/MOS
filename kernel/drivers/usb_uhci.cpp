// USB 1.1 UHCI host controller driver with HID keyboard, mouse and tablet support.
// Hardware: Intel UHCI design guide register/descriptor layout; QEMU piix3-usb-uhci.
// Scope: control transfers for enumeration, interrupt-IN polling for HID reports from
// a kernel thread (no USB interrupts), devices directly on the root hub (no external hubs).
#include "drivers/usb.h"
#include "drivers/pci.h"
#include "drivers/input.h"
#include "arch/x86_64/cpu.h"
#include "arch/x86_64/apic.h"
#include "sched/sched.h"
#include "core/log.h"
#include "mm/mm.h"
#include "mos_common.h"
#include <mos/gui.h>

namespace usb {

enum : uint16_t { USBCMD = 0, USBSTS = 2, USBINTR = 4, FRNUM = 6, FRBASEADD = 8, SOFMOD = 0xC, PORTSC = 0x10 };
enum : uint32_t { TD_ACTIVE = 1u << 23, TD_STALL = 1u << 22, TD_LS = 1u << 26, TD_ERRS = 3u << 27 };
enum : uint8_t { PID_SETUP = 0x2D, PID_IN = 0x69, PID_OUT = 0xE1 };
constexpr uint32_t LP_TERM = 1, LP_QH = 2, LP_DEPTH = 4;

struct alignas(16) Td {
    volatile uint32_t link;
    volatile uint32_t status;
    volatile uint32_t token;
    volatile uint32_t buffer;
    uint32_t pad[4];
};
struct alignas(16) Qh {
    volatile uint32_t head;
    volatile uint32_t element;
    uint32_t pad[2];
};

struct HidDevice {
    int kind;            // 1 keyboard, 2 mouse (boot), 3 tablet (absolute)
    uint8_t addr, ep, maxp;
    bool low_speed;
    int toggle;
    Td* td;
    uint64_t td_phys;
    Qh* qh;
    uint8_t* buf;
    uint64_t buf_phys;
    uint8_t prev[8];
};

static uint16_t g_io;
static uint32_t* g_frames;
static Qh* g_qh;           // control QH (frame list -> interrupt QH -> control QH)
static Qh* g_int_qh;
static uint64_t g_qh_phys, g_int_qh_phys;
static uint8_t* g_dma;     // scratch page for control transfers
static uint64_t g_dma_phys;
static HidDevice g_hid[4];
static int g_nhid;
static int g_ndev;
static uint8_t g_next_addr = 1;

static inline uint32_t phys32(const void* v) { return (uint32_t)mm::virt_to_phys_direct(v); }

static void* dma_alloc(uint64_t* phys) {
    uint64_t p = mm::alloc_page();
    *phys = p;
    return mm::phys_to_virt(p);
}

// Run a control transfer synchronously. Returns bytes transferred in the data stage or -1.
static int control(uint8_t addr, bool low, uint8_t maxp, const uint8_t setup[8], uint8_t* data, uint16_t len, bool in) {
    Td* tds = (Td*)(g_dma + 1024); // up to 32 TDs
    uint8_t* setup_buf = g_dma;
    uint8_t* data_buf = g_dma + 64;
    memcpy(setup_buf, setup, 8);
    if (!in && len) memcpy(data_buf, data, len);
    uint32_t ls = low ? (uint32_t)TD_LS : 0u;
    auto token = [&](uint8_t pid, int toggle, uint16_t n) {
        return (uint32_t)((((n ? n - 1 : 0x7FF) & 0x7FF) << 21) | (toggle << 19) | (0 << 15) | (addr << 8) | pid);
    };
    int n = 0;
    tds[n].status = TD_ACTIVE | TD_ERRS | ls;
    tds[n].token = token(PID_SETUP, 0, 8);
    tds[n].buffer = phys32(setup_buf);
    n++;
    int toggle = 1;
    for (uint16_t off = 0; off < len; off += maxp) {
        uint16_t chunk = len - off < maxp ? len - off : maxp;
        tds[n].status = TD_ACTIVE | TD_ERRS | ls;
        tds[n].token = token(in ? PID_IN : PID_OUT, toggle, chunk);
        tds[n].buffer = phys32(data_buf + off);
        toggle ^= 1;
        n++;
    }
    tds[n].status = TD_ACTIVE | TD_ERRS | ls | (1u << 24); // IOC
    tds[n].token = token(in || !len ? PID_OUT : PID_IN, 1, 0);
    if (!len) tds[n].token = token(PID_IN, 1, 0);
    tds[n].buffer = 0;
    n++;
    for (int i = 0; i < n; i++) tds[i].link = i + 1 < n ? phys32(&tds[i + 1]) | LP_DEPTH : LP_TERM;
    asm volatile("mfence" ::: "memory");
    g_qh->element = phys32(&tds[0]);
    // wait for completion (status stage inactive) or an error
    for (int spin = 0; spin < 2000; spin++) {
        bool done = !(tds[n - 1].status & TD_ACTIVE);
        bool err = false;
        for (int i = 0; i < n; i++)
            if (!(tds[i].status & TD_ACTIVE) && (tds[i].status & (TD_STALL | (1u << 18) | (1u << 20) | (1u << 21))))
                err = true;
        if (err) break;
        if (done) {
            g_qh->element = LP_TERM;
            int got = 0;
            for (int i = 1; i < n - 1; i++) got += ((tds[i].status + 1) & 0x7FF);
            if (in && got) memcpy(data, data_buf, (size_t)got);
            return in ? got : len;
        }
        arch::udelay(500);
    }
    g_qh->element = LP_TERM;
    return -1;
}

static int get_descriptor(uint8_t addr, bool low, uint8_t maxp, uint8_t type, uint8_t index, uint8_t* out, uint16_t len) {
    uint8_t s[8] = {0x80, 6, index, type, 0, 0, (uint8_t)len, (uint8_t)(len >> 8)};
    return control(addr, low, maxp, s, out, len, true);
}

static int request(uint8_t addr, bool low, uint8_t maxp, uint8_t type, uint8_t req, uint16_t value, uint16_t index) {
    uint8_t s[8] = {type, req, (uint8_t)value, (uint8_t)(value >> 8), (uint8_t)index, (uint8_t)(index >> 8), 0, 0};
    return control(addr, low, maxp, s, nullptr, 0, false);
}

static void arm(HidDevice& h) {
    h.td->link = LP_TERM;
    h.td->buffer = (uint32_t)h.buf_phys;
    h.td->token = (uint32_t)(((h.maxp - 1) & 0x7FF) << 21 | (h.toggle << 19) | (h.ep << 15) | (h.addr << 8) | PID_IN);
    h.td->status = TD_ACTIVE | TD_ERRS | (h.low_speed ? (uint32_t)TD_LS : 0u) | (1u << 29);
}

static void setup_hid(uint8_t addr, bool low, uint8_t maxp0, const uint8_t* cfg, int cfglen, uint16_t vendor, uint16_t product) {
    int iface_class = -1, iface_sub = 0, iface_proto = 0, iface_num = 0;
    for (int o = 0; o + 1 < cfglen && cfg[o]; o += cfg[o]) {
        const uint8_t* d = cfg + o;
        if (d[1] == 4) { // interface
            iface_num = d[2];
            iface_class = d[5];
            iface_sub = d[6];
            iface_proto = d[7];
        } else if (d[1] == 5 && iface_class == 3 && (d[2] & 0x80) && (d[3] & 3) == 3 && g_nhid < 4) {
            HidDevice& h = g_hid[g_nhid];
            h.addr = addr;
            h.ep = d[2] & 0x0F;
            h.maxp = d[4] > 8 ? 8 : d[4];
            h.low_speed = low;
            h.kind = iface_proto == 1 ? 1 : iface_proto == 2 ? 2 : 3;
            if (h.kind != 3 && iface_sub == 1) request(addr, low, maxp0, 0x21, 0x0B, 0, iface_num); // SET_PROTOCOL boot
            request(addr, low, maxp0, 0x21, 0x0A, 0, iface_num);                                    // SET_IDLE
            h.td = (Td*)dma_alloc(&h.td_phys);
            h.qh = (Qh*)((uint8_t*)h.td + 256);
            h.buf = (uint8_t*)h.td + 512;
            h.buf_phys = h.td_phys + 512;
            arm(h);
            // one queue head per device, inserted at the front of the periodic chain
            h.qh->element = (uint32_t)h.td_phys;
            h.qh->head = g_int_qh->head;
            asm volatile("mfence" ::: "memory");
            g_int_qh->head = (uint32_t)(h.td_phys + 256) | LP_QH;
            g_nhid++;
            LOG("usb", "HID %s at address %u (%04x:%04x), endpoint %u, %s speed",
                h.kind == 1 ? "keyboard" : h.kind == 2 ? "mouse" : "tablet", addr, vendor, product, h.ep,
                low ? "low" : "full");
            iface_class = -1;
        }
    }
}

static void enumerate_port(int port) {
    uint16_t reg = (uint16_t)(g_io + PORTSC + port * 2);
    uint16_t sc = arch::inw(reg);
    if (!(sc & 1)) return; // nothing connected
    arch::outw(reg, sc | (1 << 9)); // reset
    arch::udelay(50000);
    arch::outw(reg, arch::inw(reg) & ~(1 << 9));
    arch::udelay(10000);
    for (int i = 0; i < 10; i++) {
        sc = arch::inw(reg);
        arch::outw(reg, (uint16_t)((sc & ~0x0A) | 0x0A | (1 << 2))); // clear change bits, enable
        arch::udelay(10000);
        if (arch::inw(reg) & (1 << 2)) break;
    }
    sc = arch::inw(reg);
    if (!(sc & (1 << 2))) return;
    bool low = sc & (1 << 8);
    uint8_t dev[18];
    if (get_descriptor(0, low, 8, 1, 0, dev, 8) < 8) {
        LOG("usb", "port %d: device does not answer", port);
        return;
    }
    uint8_t maxp0 = dev[7] ? dev[7] : 8;
    uint8_t addr = g_next_addr++;
    if (request(0, low, maxp0, 0x00, 5, addr, 0) < 0) return; // SET_ADDRESS
    arch::udelay(5000);
    if (get_descriptor(addr, low, maxp0, 1, 0, dev, 18) < 18) return;
    uint16_t vendor = (uint16_t)(dev[8] | dev[9] << 8), product = (uint16_t)(dev[10] | dev[11] << 8);
    uint8_t cfg[256];
    if (get_descriptor(addr, low, maxp0, 2, 0, cfg, 9) < 9) return;
    uint16_t total = (uint16_t)(cfg[2] | cfg[3] << 8);
    if (total > sizeof cfg) total = sizeof cfg;
    if (get_descriptor(addr, low, maxp0, 2, 0, cfg, total) < total) return;
    request(addr, low, maxp0, 0x00, 9, cfg[5], 0); // SET_CONFIGURATION
    g_ndev++;
    LOG("usb", "port %d: device %04x:%04x class %u, address %u", port, vendor, product, dev[4], addr);
    setup_hid(addr, low, maxp0, cfg, total, vendor, product);
}

// ---- HID report decoding
static uint32_t hid_key(uint8_t u, bool shift, uint32_t* ch) {
    *ch = 0;
    static const char lower[] = "abcdefghijklmnopqrstuvwxyz1234567890\n\033\b\t -=[]\\#;'`,./";
    static const char upper[] = "ABCDEFGHIJKLMNOPQRSTUVWXYZ!@#$%^&*()\n\033\b\t _+{}|~:\"~<>?";
    *ch = 0;
    if (u >= 0x04 && u <= 0x38) {
        char c = (shift ? upper : lower)[u - 4];
        *ch = (uint32_t)(unsigned char)c;
        char base = lower[u - 4];
        if (base == '\b') return MOS_KEY_BACKSPACE;
        if (base == '\n') return MOS_KEY_ENTER;
        return (uint32_t)(unsigned char)base;
    }
    if (u >= 0x3A && u <= 0x45) return MOS_KEY_F1 + (u - 0x3A);
    switch (u) {
    case 0x49: return MOS_KEY_INSERT;
    case 0x4A: return MOS_KEY_HOME;
    case 0x4B: return MOS_KEY_PGUP;
    case 0x4C: return MOS_KEY_DELETE;
    case 0x4D: return MOS_KEY_END;
    case 0x4E: return MOS_KEY_PGDN;
    case 0x4F: return MOS_KEY_RIGHT;
    case 0x50: return MOS_KEY_LEFT;
    case 0x51: return MOS_KEY_DOWN;
    case 0x52: return MOS_KEY_UP;
    case 0x39: return MOS_KEY_CAPS;
    }
    return 0;
}

static void keyboard_report(HidDevice& h, const uint8_t* r) {
    uint8_t mods = r[0], pm = h.prev[0];
    static const uint32_t modkey[8] = {MOS_KEY_CTRL, MOS_KEY_SHIFT, MOS_KEY_ALT, 0, MOS_KEY_CTRL, MOS_KEY_SHIFT, MOS_KEY_ALT, 0};
    for (int b = 0; b < 8; b++)
        if (((mods ^ pm) >> b) & 1 && modkey[b]) input::key(modkey[b], 0, (mods >> b) & 1);
    bool shift = mods & 0x22, ctrl = mods & 0x11;
    for (int i = 2; i < 8; i++) { // releases
        uint8_t u = h.prev[i];
        if (u < 4) continue;
        bool still = false;
        for (int k = 2; k < 8; k++) still |= r[k] == u;
        if (!still) {
            uint32_t ch;
            uint32_t key = hid_key(u, shift, &ch);
            input::key(key, ch, false);
        }
    }
    for (int i = 2; i < 8; i++) { // presses
        uint8_t u = r[i];
        if (u < 4) continue;
        bool was = false;
        for (int k = 2; k < 8; k++) was |= h.prev[k] == u;
        if (was) continue;
        uint32_t ch;
        uint32_t key = hid_key(u, shift, &ch);
        if (ctrl && ch >= 'a' && ch <= 'z') ch = ch - 'a' + 1;
        else if (ctrl && ch >= 'A' && ch <= 'Z') ch = ch - 'A' + 1;
        if (key) input::key(key, ch, true);
    }
    memcpy(h.prev, r, 8);
}

static void hid_report(HidDevice& h, const uint8_t* r, int len) {
    if (h.kind == 1 && len >= 8) {
        keyboard_report(h, r);
    } else if (h.kind == 2 && len >= 3) {
        uint32_t b = r[0] & 7;
        input::mouse_relative((int8_t)r[1], -(int8_t)r[2], b, len > 3 ? -(int8_t)r[3] : 0);
    } else if (h.kind == 3 && len >= 5) { // QEMU tablet: buttons, x16, y16 (0..32767), wheel
        uint32_t x = (uint32_t)(r[1] | r[2] << 8), y = (uint32_t)(r[3] | r[4] << 8);
        input::mouse_absolute(x, y, 32767, r[0] & 7, len > 5 ? (int8_t)r[5] : 0);
    }
}

static void poll_thread(void*) {
    for (;;) {
        sched::sleep_ms(8);
        for (int i = 0; i < g_nhid; i++) {
            HidDevice& h = g_hid[i];
            uint32_t st = h.td->status;
            if (st & TD_ACTIVE) continue;
            if (!(st & TD_STALL) && !(st & (0x7Fu << 17))) {
                int len = (int)((st + 1) & 0x7FF);
                hid_report(h, h.buf, len);
                h.toggle ^= 1;
            } else if (st & (0x7Fu << 17)) {
                // error/NAK-exhaustion: keep the same toggle and retry
            }
            arm(h);
            h.qh->element = (uint32_t)h.td_phys;
        }
    }
}

int device_count() { return g_ndev; }
int hid_count() { return g_nhid; }

void init() {
    const dev::pci::Device* pd = dev::pci::find_class(0x0C, 0x03, 0x00);
    if (!pd) {
        LOG("usb", "no UHCI controller");
        return;
    }
    g_io = (uint16_t)(dev::pci::bar_address(*pd, 4) & 0xFFFC);
    dev::pci::write16(*pd, 0x04, dev::pci::read16(*pd, 0x04) | 0x0005); // I/O + bus master
    dev::pci::write16(*pd, 0xC0, 0x8F00);                               // disable legacy emulation
    arch::outw(g_io + USBINTR, 0);
    arch::outw(g_io + USBCMD, 4); // global reset
    arch::udelay(20000);
    arch::outw(g_io + USBCMD, 0);
    arch::outw(g_io + USBCMD, 2); // HC reset
    for (int i = 0; i < 100 && (arch::inw(g_io + USBCMD) & 2); i++) arch::udelay(1000);
    uint64_t fl_phys;
    g_frames = (uint32_t*)dma_alloc(&fl_phys);
    g_qh = (Qh*)dma_alloc(&g_qh_phys);
    g_int_qh = (Qh*)((uint8_t*)g_qh + 64);
    g_int_qh_phys = g_qh_phys + 64;
    g_dma = (uint8_t*)dma_alloc(&g_dma_phys);
    g_qh->head = LP_TERM;
    g_qh->element = LP_TERM;
    g_int_qh->head = (uint32_t)g_qh_phys | LP_QH;   // interrupt QH -> control QH
    g_int_qh->element = LP_TERM;
    for (int i = 0; i < 1024; i++) g_frames[i] = (uint32_t)g_int_qh_phys | LP_QH;
    arch::outl(g_io + FRBASEADD, (uint32_t)fl_phys);
    arch::outw(g_io + FRNUM, 0);
    arch::outb(g_io + SOFMOD, 0x40);
    arch::outw(g_io + USBSTS, 0xFFFF);
    arch::outw(g_io + USBCMD, 0x81); // run, 64-byte max packet
    LOG("usb", "UHCI controller at I/O %x", g_io);
    for (int p = 0; p < 2; p++) enumerate_port(p);
    if (g_nhid) sched::start(sched::create_kernel_thread("usb-hid", poll_thread, nullptr, sched::PRIO_HIGH));
}

} // namespace usb
