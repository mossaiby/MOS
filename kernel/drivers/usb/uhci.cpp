// USB 1.1 UHCI host controller driver (Intel UHCI design guide; QEMU piix3-usb-uhci).
// Control transfers run synchronously on one control queue head; each interrupt-IN pipe has
// its own queue head in the periodic schedule and is polled (no USB interrupts). Devices
// behind hubs work like root devices: full-speed hubs forward the packets, and the LS bit in
// a TD makes the controller send the low-speed preamble. Root-port hot-plug: the connect-change
// bit of each port; removed devices' queue heads are unlinked from the periodic schedule.
#include "drivers/usb/core.h"
#include "drivers/pci.h"
#include "arch/arch.h"
#include "sched/sync.h"
#include "sched/sched.h"
#include "core/log.h"
#include "mm/mm.h"
#include "mos_common.h"

namespace usb {

enum : uint16_t { USBCMD = 0, USBSTS = 2, USBINTR = 4, FRNUM = 6, FRBASEADD = 8, SOFMOD = 0xC, PORTSC = 0x10 };
enum : uint32_t { TD_ACTIVE = 1u << 23, TD_STALL = 1u << 22, TD_LS = 1u << 26, TD_ERRS = 3u << 27 };
enum : uint8_t { PID_SETUP = 0x2D, PID_IN = 0x69, PID_OUT = 0xE1 };
constexpr uint32_t LP_TERM = 1, LP_QH = 2, LP_DEPTH = 4;

struct alignas(16) Td {
    volatile uint32_t link, status, token, buffer;
    uint32_t pad[4];
};
struct alignas(16) Qh {
    volatile uint32_t head, element;
    uint32_t pad[2];
};

struct Pipe {
    Device* dev;
    uint8_t ep, maxp;
    int toggle;
    Td* td;
    uint64_t td_phys;
    Qh* qh;
    uint8_t* buf;
    uint64_t buf_phys;
};

static uint16_t g_io;
static uint32_t* g_frames;
static Qh *g_qh, *g_int_qh;
static uint64_t g_qh_phys, g_int_qh_phys;
static uint8_t* g_dma;
static uint8_t g_next_addr = 1;
static Hcd g_hcd;
static sched::Mutex g_ctl;        // the control queue head and its buffer
static Pipe* g_pipes[32];         // interrupt pipes, in periodic-chain order (newest first)
static int g_npipes;

static inline uint32_t phys32(const void* v) { return (uint32_t)mm::virt_to_phys_direct(v); }

static void* dma_alloc(uint64_t* phys) {
    uint64_t p = mm::alloc_pages_low(1); // UHCI has 32-bit pointers
    *phys = p;
    return mm::phys_to_virt(p);
}

static int control_raw(uint8_t addr, bool low, uint8_t maxp, const uint8_t setup[8], uint8_t* data, uint16_t len) {
    bool in = setup[0] & 0x80;
    if (len > 960) return -1;
    Td* tds = (Td*)(g_dma + 1024); // up to 96 TDs
    uint8_t* setup_buf = g_dma;
    uint8_t* data_buf = g_dma + 64;
    memcpy(setup_buf, setup, 8);
    if (!in && len) memcpy(data_buf, data, len);
    uint32_t ls = low ? (uint32_t)TD_LS : 0u;
    auto token = [&](uint8_t pid, int toggle, uint16_t n) {
        return (uint32_t)((((n ? n - 1 : 0x7FF) & 0x7FF) << 21) | (toggle << 19) | (addr << 8) | pid);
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
    tds[n].token = token(in && len ? PID_OUT : PID_IN, 1, 0);
    tds[n].buffer = 0;
    n++;
    for (int i = 0; i < n; i++) tds[i].link = i + 1 < n ? phys32(&tds[i + 1]) | LP_DEPTH : LP_TERM;
    __atomic_thread_fence(__ATOMIC_SEQ_CST);
    g_qh->element = phys32(&tds[0]);
    for (int spin = 0; spin < 2000; spin++) {
        bool err = false;
        for (int i = 0; i < n; i++)
            if (!(tds[i].status & TD_ACTIVE) && (tds[i].status & (TD_STALL | (1u << 18) | (1u << 20) | (1u << 21))))
                err = true;
        if (err) break;
        if (!(tds[n - 1].status & TD_ACTIVE)) { // status stage done
            g_qh->element = LP_TERM;
            int got = 0;
            for (int i = 1; i < n - 1; i++) got += (int)((tds[i].status + 1) & 0x7FF);
            if (in && got) memcpy(data, data_buf, (size_t)got);
            return in ? got : len;
        }
        arch::udelay(500);
    }
    g_qh->element = LP_TERM;
    return -1;
}

static int u_control(Hcd*, Device* d, const uint8_t setup[8], void* data, uint16_t len) {
    sched::MutexGuard g(g_ctl);
    return control_raw(d->address, d->speed == SPEED_LOW, d->maxp0 ? d->maxp0 : 8, setup, (uint8_t*)data, len);
}

static int u_address(Hcd*, Device* d) {
    sched::MutexGuard g(g_ctl);
    bool low = d->speed == SPEED_LOW;
    uint8_t dev[8];
    uint8_t s[8] = {0x80, 6, 0, 1, 0, 0, 8, 0}; // GET_DESCRIPTOR(device, 8) at address 0
    if (control_raw(0, low, 8, s, dev, 8) < 8) return -1;
    d->maxp0 = dev[7] ? dev[7] : 8;
    uint8_t addr = g_next_addr++;
    if (g_next_addr > 127) g_next_addr = 1; // addresses of removed devices come round again
    uint8_t sa[8] = {0x00, 5, addr, 0, 0, 0, 0, 0}; // SET_ADDRESS
    if (control_raw(0, low, d->maxp0, sa, nullptr, 0) < 0) return -1;
    arch::udelay(5000);
    d->address = addr;
    return 0;
}

static void arm(Pipe* p) {
    p->td->link = LP_TERM;
    p->td->buffer = (uint32_t)p->buf_phys;
    p->td->token = (uint32_t)(((p->maxp - 1) & 0x7FF) << 21 | (p->toggle << 19) | (p->ep << 15) |
                              (p->dev->address << 8) | PID_IN);
    p->td->status = TD_ACTIVE | TD_ERRS | (p->dev->speed == SPEED_LOW ? (uint32_t)TD_LS : 0u) | (1u << 29);
    p->qh->element = (uint32_t)p->td_phys;
}

static Pipe* u_open_interrupt(Hcd*, Device* d, uint8_t ep, uint16_t maxp, uint8_t) {
    if (g_npipes >= 32) return nullptr;
    auto* p = (Pipe*)mm::kcalloc(1, sizeof(Pipe));
    if (!p) return nullptr;
    p->dev = d;
    p->ep = ep;
    p->maxp = (uint8_t)(maxp > 64 ? 64 : maxp);
    p->td = (Td*)dma_alloc(&p->td_phys);
    p->qh = (Qh*)((uint8_t*)p->td + 256);
    p->buf = (uint8_t*)p->td + 512;
    p->buf_phys = p->td_phys + 512;
    arm(p);
    p->qh->head = g_int_qh->head; // insert at the front of the periodic chain
    __atomic_thread_fence(__ATOMIC_SEQ_CST);
    g_int_qh->head = (uint32_t)(p->td_phys + 256) | LP_QH;
    for (int i = g_npipes; i > 0; i--) g_pipes[i] = g_pipes[i - 1];
    g_pipes[0] = p;
    g_npipes++;
    return p;
}

// Unlink the device's queue heads from the periodic chain, wait for the controller to leave
// them (it may be working on one in the current frame), then free them.
static void u_release(Hcd*, Device* d) {
    Pipe* dead[32];
    int n = 0;
    for (int i = 0; i < g_npipes;) {
        Pipe* p = g_pipes[i];
        if (p->dev != d) {
            i++;
            continue;
        }
        volatile uint32_t* prev = i ? &g_pipes[i - 1]->qh->head : &g_int_qh->head;
        *prev = p->qh->head;
        for (int k = i; k + 1 < g_npipes; k++) g_pipes[k] = g_pipes[k + 1];
        g_npipes--;
        dead[n++] = p;
    }
    if (!n) return;
    sched::sleep_ms(3);
    for (int i = 0; i < n; i++) {
        mm::free_pages(dead[i]->td_phys, 1);
        mm::kfree(dead[i]);
    }
}

static int u_poll_interrupt(Hcd*, Pipe* p, uint8_t* buf, int cap) {
    uint32_t st = p->td->status;
    if (st & TD_ACTIVE) return 0;
    int n = 0;
    if (!(st & TD_STALL) && !(st & (0x7Fu << 17))) {
        n = (int)((st + 1) & 0x7FF);
        if (n > cap) n = cap;
        memcpy(buf, p->buf, (size_t)n);
        p->toggle ^= 1;
    } // errors: retry with the same toggle
    arm(p);
    return n;
}

static int u_root_status(Hcd*, int port) {
    uint16_t reg = (uint16_t)(g_io + PORTSC + (port - 1) * 2);
    uint16_t sc = arch::inw(reg);
    if (sc & 2) arch::outw(reg, (uint16_t)((sc & ~0x0A) | 0x02)); // acknowledge the connect change
    return ((sc & 1) ? ROOT_CONNECTED : 0) | ((sc & 2) ? ROOT_CHANGED : 0);
}

static Speed u_root_reset(Hcd*, int p) {
    int port = p - 1;
    uint16_t reg = (uint16_t)(g_io + PORTSC + port * 2);
    uint16_t sc = arch::inw(reg);
    if (!(sc & 1)) return (Speed)0; // nothing connected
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
    if (!(sc & (1 << 2))) return (Speed)0;
    return (sc & (1 << 8)) ? SPEED_LOW : SPEED_FULL;
}

void uhci_init() {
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
    uint64_t fl_phys, dma_phys;
    g_frames = (uint32_t*)dma_alloc(&fl_phys);
    g_qh = (Qh*)dma_alloc(&g_qh_phys);
    g_int_qh = (Qh*)((uint8_t*)g_qh + 64);
    g_int_qh_phys = g_qh_phys + 64;
    g_dma = (uint8_t*)dma_alloc(&dma_phys);
    g_qh->head = LP_TERM;
    g_qh->element = LP_TERM;
    g_int_qh->head = (uint32_t)g_qh_phys | LP_QH; // interrupt QHs -> control QH
    g_int_qh->element = LP_TERM;
    for (int i = 0; i < 1024; i++) g_frames[i] = (uint32_t)g_int_qh_phys | LP_QH;
    arch::outl(g_io + FRBASEADD, (uint32_t)fl_phys);
    arch::outw(g_io + FRNUM, 0);
    arch::outb(g_io + SOFMOD, 0x40);
    arch::outw(g_io + USBSTS, 0xFFFF);
    arch::outw(g_io + USBCMD, 0x81); // run, 64-byte max packet
    g_hcd = {"uhci", u_address, u_control, u_open_interrupt, u_poll_interrupt, nullptr, nullptr};
    g_hcd.nroot = 2;
    g_hcd.root_status = u_root_status;
    g_hcd.root_reset = u_root_reset;
    g_hcd.release = u_release;
    LOG("usb", "UHCI controller at I/O %x", g_io);
    register_hcd(&g_hcd);
}

} // namespace usb
