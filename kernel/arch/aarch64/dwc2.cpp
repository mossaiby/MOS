// Synopsys DesignWare USB 2.0 OTG controller (DWC2) in host mode, as on the Raspberry Pi
// ("brcm,bcm2835-usb"). Written from the DWC2 programming model; no Linux code.
//
// One host channel, buffer DMA, polled: each control, bulk or interrupt transfer is programmed,
// started and waited for under a mutex. DMA goes through static bounce buffers in the kernel
// image, cleaned/invalidated around each transfer and addressed through the VideoCore's
// uncached bus alias (phys | 0xC0000000).
//
// Low- and full-speed devices behind a high-speed hub (every port of a Pi 3 sits behind its
// on-board LAN9514) are reached with split transactions through the hub's transaction
// translator: a start-split, then complete-splits until the device's answer arrives.
//
// Hot-plug: the core polls the root port's connect-detect bit and the hubs' status-change
// endpoints; pipes are plain host-side records, freed when their device goes away.
#include "arch/arch.h"
#include "arch/aarch64/fdt.h"
#include "arch/aarch64/platform.h"
#include "core/log.h"
#include "core/time.h"
#include "drivers/usb/core.h"
#include "mm/mm.h"
#include "mos_common.h"
#include "sched/sched.h"
#include "sched/sync.h"

namespace usb {
namespace {

enum : uint32_t {
    GAHBCFG = 0x008, GUSBCFG = 0x00C, GRSTCTL = 0x010, GINTSTS = 0x014, GINTMSK = 0x018, GRXFSIZ = 0x024,
    GNPTXFSIZ = 0x028, GSNPSID = 0x040, GHWCFG2 = 0x048, GHWCFG3 = 0x04C, HPTXFSIZ = 0x100, HCFG = 0x400,
    HFNUM = 0x408, HAINTMSK = 0x418, HPRT = 0x440, HC0 = 0x500, PCGCCTL = 0xE00,
};
constexpr uint32_t HCCHAR = 0x00, HCSPLT = 0x04, HCINT = 0x08, HCINTMSK = 0x0C, HCTSIZ = 0x10, HCDMA = 0x14;

constexpr uint32_t GRST_CSFTRST = 1u << 0, GRST_RXFFLSH = 1u << 4, GRST_TXFFLSH = 1u << 5, GRST_AHBIDLE = 1u << 31;
constexpr uint32_t GUSB_FORCEHOST = 1u << 29, GUSB_FORCEDEV = 1u << 30;
constexpr uint32_t GAHB_DMAEN = 1u << 5;
constexpr uint32_t HPRT_CONN = 1u << 0, HPRT_CONNDET = 1u << 1, HPRT_ENA = 1u << 2, HPRT_ENCHG = 1u << 3,
                   HPRT_OCCHG = 1u << 5, HPRT_RST = 1u << 8, HPRT_PWR = 1u << 12;
constexpr uint32_t HPRT_W1C = HPRT_CONNDET | HPRT_ENA | HPRT_ENCHG | HPRT_OCCHG;   // writing 1 clears (ENA: disables)

constexpr uint32_t CH_ENA = 1u << 31, CH_DIS = 1u << 30, CH_ODDFRM = 1u << 29;
constexpr uint32_t SPLT_ENA = 1u << 31, SPLT_COMP = 1u << 16, SPLT_ALL = 3u << 14;
constexpr uint32_t INT_XFERC = 1u << 0, INT_HALT = 1u << 1, INT_STALL = 1u << 3, INT_NAK = 1u << 4, INT_ACK = 1u << 5,
                   INT_NYET = 1u << 6;   // others (AHB, transaction, babble, toggle errors) are retried

enum : uint8_t { PID_DATA0 = 0, PID_DATA1 = 2, PID_SETUP = 3 };
enum : uint8_t { EP_CONTROL = 0, EP_BULK = 2, EP_INTERRUPT = 3 };

// transfer results besides a byte count
constexpr int R_ERROR = -1, R_STALL = -2, R_NAK = -3;

constexpr uint32_t DMA_MAX = 65536;

struct PipeImpl {
    Device* dev;
    uint8_t ep;
    bool in;
    uint8_t type;
    uint16_t maxp;
    uint8_t pid;   // next data PID
};

volatile uint32_t* g_r;
Hcd g_hcd;
sched::Mutex g_lock;
uint8_t g_next_addr = 1;
bool g_root_hs;
PipeImpl* g_pipes[32];
int g_npipes;

alignas(64) uint8_t g_dma[DMA_MAX + 512];   // IN transfers round up to whole packets
alignas(64) uint8_t g_setup[64];

inline uint32_t rd(uint32_t off) { return g_r[off / 4]; }
inline void wr(uint32_t off, uint32_t v) { g_r[off / 4] = v; }

void civac(const void* p, size_t n) {
    for (uint64_t a = (uint64_t)p & ~63ull; a < (uint64_t)p + n; a += 64) asm volatile("dc civac, %0" ::"r"(a) : "memory");
    asm volatile("dsb sy" ::: "memory");
}
uint32_t bus_addr(const void* p) { return (uint32_t)mm::kernel_virt_to_phys(p) | 0xC0000000u; }

bool wait_bits(uint32_t off, uint32_t mask, uint32_t want, uint32_t us) {
    for (uint32_t t = 0; t <= us; t++) {
        if ((rd(off) & mask) == want) return true;
        arch::udelay(1);
    }
    return false;
}

// Wait for the channel to halt; stop it if it does not within `ms`. Returns HCINT.
uint32_t wait_halt(uint32_t ms) {
    uint64_t end = kern::uptime_ms() + ms;
    for (;;) {
        uint32_t s = rd(HC0 + HCINT);
        if (s & INT_HALT) return s;
        if (kern::uptime_ms() > end) break;
        arch::udelay(2);
    }
    wr(HC0 + HCCHAR, rd(HC0 + HCCHAR) | CH_ENA | CH_DIS);
    wait_bits(HC0 + HCINT, INT_HALT, INT_HALT, 10000);
    uint32_t s = rd(HC0 + HCINT);
    return s & INT_XFERC ? s : 0;   // timed out, unless the transfer completed while stopping
}

uint32_t next_frame_odd() { return (rd(HFNUM) + 1) & 1 ? CH_ODDFRM : 0; }

// Program and run channel 0 once. `size` is the XferSize, `pkts` the packet count.
uint32_t run_channel(uint32_t hcchar, uint32_t hcsplt, uint32_t size, uint32_t pkts, uint8_t pid, const void* buf,
                     uint32_t ms) {
    wr(HC0 + HCINT, 0x7FF);
    wr(HC0 + HCINTMSK, 0x7FF);
    wr(HC0 + HCSPLT, hcsplt);
    wr(HC0 + HCTSIZ, size | (pkts << 19) | ((uint32_t)pid << 29));
    wr(HC0 + HCDMA, bus_addr(buf));
    if (((hcchar >> 18) & 3) == EP_INTERRUPT) hcchar = (hcchar & ~CH_ODDFRM) | next_frame_odd();
    wr(HC0 + HCCHAR, (hcchar & ~CH_DIS) | CH_ENA);
    return wait_halt(ms);
}

// Transaction translator for a low/full-speed device below a high-speed hub.
bool split_route(Device* d, uint32_t* hcsplt) {
    if (!g_root_hs || d->speed == SPEED_HIGH) return false;
    Device* child = d;
    Device* hub = d->parent;
    while (hub && hub->speed != SPEED_HIGH) child = hub, hub = hub->parent;
    if (!hub) return false;
    *hcsplt = SPLT_ENA | SPLT_ALL | ((uint32_t)hub->address << 7) | (uint32_t)child->port;
    return true;
}

// Split transfer, one packet at a time (start-split, then complete-splits).
int split_xfer(uint32_t hcchar, uint32_t route, bool in, uint16_t mps, uint8_t type, uint8_t* pid, uint8_t* buf,
               uint32_t len, bool nak_returns, uint32_t ms) {
    uint64_t end = kern::uptime_ms() + ms;
    uint32_t off = 0;
    int errors = 0;
    for (;;) {
        uint32_t chunk = len - off < mps ? len - off : mps;
        uint32_t size = in ? mps : chunk;
        uint32_t s;
        bool restart = false;
        if (type == EP_INTERRUPT)   // leave microframes for the complete-splits after this one
            for (int i = 0; i < 1000 && (rd(HFNUM) & 7) >= 6; i++) arch::udelay(5);
        s = run_channel(hcchar, route, size, 1, *pid, buf + off, 20);
        if (s & INT_STALL) return R_STALL;
        if (s & INT_NAK) {
            if (nak_returns) return R_NAK;
            restart = true;
        } else if (!(s & INT_ACK)) {
            if (++errors > 8) return R_ERROR;
            restart = true;
        }
        for (int tries = 0; !restart; tries++) {
            s = run_channel(hcchar, route | SPLT_COMP, size, 1, *pid, buf + off, 20);
            if (s & INT_XFERC) {
                uint32_t got = in ? size - (rd(HC0 + HCTSIZ) & 0x7FFFF) : chunk;
                *pid = *pid == PID_DATA0 ? PID_DATA1 : PID_DATA0;
                off += got;
                if (in && got < mps) return (int)off;   // short packet ends the transfer
                break;
            }
            if (s & INT_STALL) return R_STALL;
            if (s & INT_NYET) {   // the hub has no answer yet: ask again, then start over
                if (tries < 16) continue;
                restart = true;
            } else if (s & INT_NAK) {
                if (nak_returns) return R_NAK;
                restart = true;
            } else {
                if (++errors > 8) return R_ERROR;
                restart = true;
            }
        }
        if (restart) {
            if (kern::uptime_ms() > end) return R_ERROR;
            arch::udelay(125);
            continue;   // the same packet again
        }
        if (off >= len) return (int)off;
    }
}

// A transfer of `len` bytes between `buf` (a DMA bounce buffer) and an endpoint.
int xfer(Device* d, uint8_t addr, uint8_t ep, bool in, uint8_t type, uint16_t mps, uint8_t* pid, uint8_t* buf,
         uint32_t len, bool nak_returns, uint32_t ms) {
    uint32_t hcchar = (mps & 0x7FF) | ((uint32_t)ep << 11) | (in ? 1u << 15 : 0) |
                      (d->speed == SPEED_LOW ? 1u << 17 : 0) | ((uint32_t)type << 18) | (1u << 20) | ((uint32_t)addr << 22);
    civac(buf, len + (in ? mps : 0));
    uint32_t route;
    if (split_route(d, &route)) {
        int r = split_xfer(hcchar, route, in, mps, type, pid, buf, len, nak_returns, ms);
        if (in) civac(buf, len + mps);
        return r;
    }
    uint32_t pkts = len ? (len + mps - 1) / mps : 1;
    uint32_t size = in ? pkts * mps : len;
    uint64_t end = kern::uptime_ms() + ms;
    for (int errors = 0;;) {
        uint32_t left = (uint32_t)(end > kern::uptime_ms() ? end - kern::uptime_ms() : 1);
        uint32_t s = run_channel(hcchar, 0, size, pkts, *pid, buf, left);
        if (s & INT_XFERC) {
            uint32_t remaining = rd(HC0 + HCTSIZ) & 0x7FFFF;
            *pid = (uint8_t)((rd(HC0 + HCTSIZ) >> 29) & 3);
            if (in) civac(buf, size);
            return (int)(in ? size - remaining : len);
        }
        if (s & INT_STALL) return R_STALL;
        if (s & INT_NAK) {
            if (nak_returns) return R_NAK;
        } else if (!s && nak_returns) {
            return R_NAK;   // no answer in time: a poll sees no data (QEMU retries NAKs inside the channel)
        } else if (!s || ++errors > 3) {
            return R_ERROR;
        }
        if (kern::uptime_ms() > end) return R_ERROR;
        arch::udelay(s & INT_NAK ? 200 : 1000);
    }
}

int control_raw(Device* d, uint8_t addr, uint16_t mps, const uint8_t setup[8], uint8_t* data, uint16_t len) {
    memcpy(g_setup, setup, 8);
    uint8_t pid = PID_SETUP;
    if (xfer(d, addr, 0, false, EP_CONTROL, mps, &pid, g_setup, 8, false, 1000) < 0) return -1;
    bool in = setup[0] & 0x80;
    int got = 0;
    if (len) {
        pid = PID_DATA1;
        if (!in) memcpy(g_dma, data, len);
        got = xfer(d, addr, 0, in, EP_CONTROL, mps, &pid, g_dma, len, false, 2000);
        if (got < 0) return -1;
        if (in) memcpy(data, g_dma, (size_t)got);
    }
    pid = PID_DATA1;   // status stage: the other direction, zero length
    if (xfer(d, addr, 0, !(in && len), EP_CONTROL, mps, &pid, g_dma, 0, false, 1000) < 0) return -1;
    return in ? got : len;
}

int d_control(Hcd*, Device* d, const uint8_t setup[8], void* data, uint16_t len) {
    sched::MutexGuard g(g_lock);
    return control_raw(d, d->address, d->maxp0 ? d->maxp0 : 8, setup, (uint8_t*)data, len);
}

int d_address(Hcd*, Device* d) {
    sched::MutexGuard g(g_lock);
    uint8_t dev[8];
    const uint8_t gd[8] = {0x80, 6, 0, 1, 0, 0, 8, 0};   // GET_DESCRIPTOR(device, 8) at address 0
    if (control_raw(d, 0, 8, gd, dev, 8) < 8) return -1;
    d->maxp0 = dev[7] ? dev[7] : 8;
    uint8_t addr = g_next_addr++;
    if (g_next_addr > 127) g_next_addr = 1;
    const uint8_t sa[8] = {0x00, 5, addr, 0, 0, 0, 0, 0};   // SET_ADDRESS
    if (control_raw(d, 0, d->maxp0, sa, nullptr, 0) < 0) return -1;
    arch::udelay(10000);
    d->address = addr;
    return 0;
}

Pipe* open_pipe(Device* d, uint8_t ep, bool in, uint8_t type, uint16_t maxp) {
    sched::MutexGuard g(g_lock);
    if (g_npipes >= 32) return nullptr;
    auto* p = (PipeImpl*)mm::kcalloc(1, sizeof(PipeImpl));
    if (!p) return nullptr;
    g_pipes[g_npipes++] = p;
    p->dev = d;
    p->ep = ep & 0xF;
    p->in = in;
    p->type = type;
    p->maxp = maxp ? maxp : 8;
    p->pid = PID_DATA0;
    return (Pipe*)p;
}

Pipe* d_open_interrupt(Hcd*, Device* d, uint8_t ep, uint16_t maxp, uint8_t) {
    return open_pipe(d, ep, true, EP_INTERRUPT, maxp > 64 ? 64 : maxp);
}

int d_poll_interrupt(Hcd*, Pipe* pp, uint8_t* buf, int cap) {
    auto* p = (PipeImpl*)pp;
    if (!g_lock.try_lock()) return 0;   // a control or bulk transfer is running
    static_assert(sizeof g_setup >= 64);
    int n = xfer(p->dev, p->dev->address, p->ep, true, EP_INTERRUPT, p->maxp, &p->pid, g_setup, p->maxp, true, 20);
    if (n > 0) memcpy(buf, g_setup, (size_t)(n < cap ? n : cap));
    g_lock.unlock();
    return n > 0 ? (n < cap ? n : cap) : 0;
}

Pipe* d_open_bulk(Hcd*, Device* d, uint8_t ep_addr, uint16_t maxp, uint8_t) {
    return open_pipe(d, ep_addr, ep_addr & 0x80, EP_BULK, maxp);
}

int d_bulk(Hcd*, Pipe* pp, void* data, uint32_t len, uint32_t timeout_ms) {
    auto* p = (PipeImpl*)pp;
    if (len > DMA_MAX) return -1;
    sched::MutexGuard g(g_lock);
    if (!p->in) memcpy(g_dma, data, len);
    int n = xfer(p->dev, p->dev->address, p->ep, p->in, EP_BULK, p->maxp, &p->pid, g_dma, len, false, timeout_ms);
    if (n == R_STALL) {
        p->pid = PID_DATA0;   // CLEAR_FEATURE(ENDPOINT_HALT) resets the toggle
        return -2;
    }
    if (n < 0) return -1;
    if (p->in) memcpy(data, g_dma, (size_t)n);
    return n;
}

// Non-blocking bulk-IN (Hcd::poll_bulk). DWC2 channels run one transfer at a time, so the
// first packet is asked for with NAKs returning at once; once a full packet came, the rest
// of the frame (up to a short packet) follows.
int d_poll_bulk(Hcd*, Pipe* pp, uint8_t* buf, int cap) {
    auto* p = (PipeImpl*)pp;
    if (!p->in || cap < (int)p->maxp) return -1;
    if (!g_lock.try_lock()) return 0;   // another transfer is running
    uint32_t mps = p->maxp, limit = (uint32_t)(cap < BULK_POLL_MAX ? cap : BULK_POLL_MAX) / mps * mps;
    int n = xfer(p->dev, p->dev->address, p->ep, true, EP_BULK, mps, &p->pid, g_dma, mps, true, 20);
    if (n == (int)mps && limit > mps) {
        int m = xfer(p->dev, p->dev->address, p->ep, true, EP_BULK, mps, &p->pid, g_dma + mps, limit - mps, false, 200);
        n = m < 0 ? m : n + m;
    }
    if (n > 0) memcpy(buf, g_dma, (size_t)n);
    g_lock.unlock();
    if (n == R_STALL) {
        p->pid = PID_DATA0;
        return -2;
    }
    return n == R_NAK ? 0 : n < 0 ? -1 : n;
}

uint8_t d_pipe_endpoint(Pipe* pp) {
    auto* p = (PipeImpl*)pp;
    return (uint8_t)(p->ep | (p->in ? 0x80 : 0));
}

void hprt_write(uint32_t set, uint32_t clear);

void d_release(Hcd*, Device* d) {
    sched::MutexGuard g(g_lock);
    for (int i = 0; i < g_npipes;) {
        if (g_pipes[i]->dev == d) {
            mm::kfree(g_pipes[i]);
            g_pipes[i] = g_pipes[--g_npipes];
        } else {
            i++;
        }
    }
}

int d_root_status(Hcd*, int) {
    uint32_t s = rd(HPRT);
    if (s & HPRT_CONNDET) wr(HPRT, (s & ~HPRT_W1C) | HPRT_CONNDET);
    return ((s & HPRT_CONN) ? ROOT_CONNECTED : 0) | ((s & HPRT_CONNDET) ? ROOT_CHANGED : 0);
}

Speed d_root_reset(Hcd*, int) {
    if (!(rd(HPRT) & HPRT_CONN)) return (Speed)0;
    hprt_write(HPRT_RST, 0);
    sched::sleep_ms(60);
    hprt_write(0, HPRT_RST);
    sched::sleep_ms(20);
    wr(HPRT, (rd(HPRT) & ~HPRT_ENA) | HPRT_CONNDET | HPRT_ENCHG | HPRT_OCCHG);   // acknowledge the changes
    uint32_t s = rd(HPRT);
    if (!(s & HPRT_ENA)) {
        LOG("usb", "DWC2: root port did not enable (%x)", s);
        return (Speed)0;
    }
    uint32_t spd = (s >> 17) & 3;
    Speed speed = spd == 0 ? SPEED_HIGH : spd == 1 ? SPEED_FULL : SPEED_LOW;
    g_root_hs = speed == SPEED_HIGH;
    return speed;
}

bool core_reset() {
    if (!wait_bits(GRSTCTL, GRST_AHBIDLE, GRST_AHBIDLE, 100000)) return false;
    wr(GRSTCTL, GRST_CSFTRST);
    if (!wait_bits(GRSTCTL, GRST_CSFTRST, 0, 100000)) return false;
    if (!wait_bits(GRSTCTL, GRST_AHBIDLE, GRST_AHBIDLE, 100000)) return false;
    sched::sleep_ms(100);
    return true;
}

void flush_fifos() {
    wr(GRSTCTL, GRST_TXFFLSH | (0x10u << 6));   // all TX FIFOs
    wait_bits(GRSTCTL, GRST_TXFFLSH, 0, 10000);
    wr(GRSTCTL, GRST_RXFFLSH);
    wait_bits(GRSTCTL, GRST_RXFFLSH, 0, 10000);
    arch::udelay(1);
}

void hprt_write(uint32_t set, uint32_t clear) {
    uint32_t v = rd(HPRT) & ~HPRT_W1C;
    wr(HPRT, (v | set) & ~clear);
}

} // namespace

void dwc2_init() {
    fdt::Node n;
    uint64_t base, size;
    if (!fdt::find_compatible("brcm,bcm2835-usb", 0, &n) || !fdt::okay(n) || !fdt::reg(n, 0, &base, &size)) return;
    arch::rpi_set_power(3, true);   // USB HCD power domain
    g_r = (volatile uint32_t*)mm::map_mmio(base, 0x1000);
    uint32_t id = rd(GSNPSID);
    if ((id & 0xFFFFF000u) != 0x4F542000u) {
        LOG("usb", "DWC2 at %lx: unexpected id %x", base, id);
        return;
    }
    wr(GAHBCFG, rd(GAHBCFG) & ~1u);   // no interrupts: polled
    wr(GINTMSK, 0);
    if (!core_reset()) {
        LOG("usb", "DWC2 at %lx: core reset timed out", base);
        return;
    }
    wr(GUSBCFG, (rd(GUSBCFG) & ~GUSB_FORCEDEV) | GUSB_FORCEHOST);
    sched::sleep_ms(50);
    wr(PCGCCTL, 0);
    wr(HCFG, rd(HCFG) & ~3u);   // PHY clock 30/60 MHz (UTMI+)
    // FIFOs (in 32-bit words): receive, non-periodic and periodic transmit
    uint32_t depth = rd(GHWCFG3) >> 16;
    uint32_t rx = 512, np = 256, pt = 256;
    if (depth && rx + np + pt > depth) rx = depth / 2, np = pt = depth / 4;
    wr(GRXFSIZ, rx);
    wr(GNPTXFSIZ, (np << 16) | rx);
    wr(HPTXFSIZ, (pt << 16) | (rx + np));
    flush_fifos();
    wr(GAHBCFG, GAHB_DMAEN);
    wr(HAINTMSK, 0);
    if (rd(HC0 + HCCHAR) & CH_ENA) {
        wr(HC0 + HCCHAR, rd(HC0 + HCCHAR) | CH_DIS);
        wait_bits(HC0 + HCINT, INT_HALT, INT_HALT, 10000);
    }
    if (!(rd(GINTSTS) & 1)) LOG("usb", "DWC2: core did not switch to host mode");

    g_hcd = {"dwc2", d_address, d_control, d_open_interrupt, d_poll_interrupt, nullptr, nullptr,
             d_open_bulk, d_bulk, d_pipe_endpoint};
    g_hcd.nroot = 1;
    g_hcd.root_status = d_root_status;
    g_hcd.root_reset = d_root_reset;
    g_hcd.release = d_release;
    g_hcd.poll_bulk = d_poll_bulk;
    hprt_write(HPRT_PWR, 0);
    for (int i = 0; i < 50 && !(rd(HPRT) & HPRT_CONN); i++) sched::sleep_ms(10);
    uint32_t pt_status = rd(HPRT);
    int chans = (int)((rd(GHWCFG2) >> 14) & 0xF) + 1;
    LOG("usb", "DWC2 %x.%03x at %lx, %d channels, FIFO %u words%s", (id >> 12) & 0xF, id & 0xFFF, base, chans, depth,
        (pt_status & HPRT_CONN) ? "" : ", nothing connected");
    register_hcd(&g_hcd);
}

} // namespace usb
