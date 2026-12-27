// xHCI (USB 3) host controller driver, written from the eXtensible Host Controller Interface
// specification 1.2; no Linux code.
//   - every xHCI controller in the machine (laptops often have two or more)
//   - one command ring, one event ring segment per controller (polled; USB interrupts are not used)
//   - per device: output context in the DCBAA, endpoint 0 transfer ring
//   - control transfers (Setup/Data/Status TRBs), interrupt-IN endpoints for HID reports,
//     bulk endpoints (up to 64 KiB per transfer) for mass storage
//   - devices behind hubs: route strings; low/full-speed devices behind high-speed hubs get
//     transaction-translator fields
// 32- and 64-byte contexts (HCCPARAMS1.CSZ) are supported; scratchpad buffers are provided
// when the controller asks for them. Hot-plug: the core polls each root port's connect-change
// bit; a removed device's endpoints are stopped and its slot disabled (Disable Slot).
#include "drivers/usb/core.h"
#include "drivers/pci.h"
#include "arch/arch.h"
#include "sched/sync.h"
#include "sched/sched.h"
#include "core/log.h"
#include "mm/mm.h"
#include "mos_common.h"

namespace usb {

struct Trb {
    volatile uint64_t param;
    volatile uint32_t status;
    volatile uint32_t control;
};

enum : uint32_t {
    TRB_NORMAL = 1, TRB_SETUP = 2, TRB_DATA = 3, TRB_STATUS = 4, TRB_ISOCH = 5, TRB_LINK = 6,
    TRB_ENABLE_SLOT = 9, TRB_ADDRESS_DEVICE = 11, TRB_CONFIGURE_EP = 12, TRB_EVALUATE_CTX = 13,
    TRB_DISABLE_SLOT = 10, TRB_RESET_EP = 14, TRB_STOP_EP = 15, TRB_SET_DEQUEUE = 16,
    TRB_TRANSFER_EVENT = 32, TRB_CMD_COMPLETION = 33, TRB_PORT_STATUS = 34,
};
enum : uint32_t { C_CYCLE = 1, C_TC = 2, C_ISP = 4, C_CH = 16, C_IOC = 32, C_IDT = 64, C_SIA = 1u << 31 };
enum : uint32_t { CC_SUCCESS = 1, CC_STALL = 6, CC_SHORT_PACKET = 13, CC_RING_UNDERRUN = 14, CC_RING_OVERRUN = 15 };
constexpr int RING_TRBS = 256; // one page
constexpr int BULK_PAGES = 16; // 64 KiB per bulk transfer
constexpr int MAX_CONTROLLERS = 4;

struct Ring {
    Trb* trb;
    uint64_t phys;
    int enq;
    uint32_t cycle;
};

struct Pipe {
    Device* dev;
    Ring ring;
    uint8_t dci;
    uint16_t maxp;
    bool in;
    uint8_t* buf;          // interrupt pipes: one page
    uint64_t buf_phys, trb_phys;
    volatile bool done;
    volatile uint32_t residual, cc;
    // bulk pipes: bounce pages and the TRBs of the transfer in flight
    uint8_t* page[BULK_PAGES];
    uint64_t page_phys[BULK_PAGES];
    uint64_t trb[BULK_PAGES];
    uint32_t trb_len[BULK_PAGES];
    int ntrb;
    volatile int hit;      // index of the TRB the completion event refers to
    // isochronous pipes: packets queued and completed (any completion code: a late or missed
    // packet is dropped, not retried); packet slots of ISO_SLOT bytes in page[]
    bool iso;
    uint32_t iso_queued;
    volatile uint32_t iso_done;
};
constexpr uint32_t ISO_SLOT = 1024, ISO_SLOTS = BULK_PAGES * (4096 / ISO_SLOT);

struct Slot {
    uint8_t id;
    uint8_t* out;          // output device context
    uint64_t out_phys;
    uint8_t* in;           // input context
    uint64_t in_phys;
    Ring ep0;
};

struct Xhci {
    Hcd hcd;
    char name[8];
    volatile uint8_t* cap;
    volatile uint8_t* op;
    volatile uint8_t* rt;
    volatile uint32_t* db;
    uint32_t ctx;          // context size: 32 or 64
    int max_slots, max_ports;
    uint64_t* dcbaa;
    Ring cmd;
    Trb* evt;
    uint64_t evt_phys;
    int evt_deq;
    uint32_t evt_cycle;
    uint8_t* dma;          // control-transfer data buffer
    uint64_t dma_phys;
    Pipe* pipes[32];
    int npipes;
    sched::Mutex lock;     // event ring, command ring and all transfers
    // completion slots for synchronous waits
    volatile uint64_t wait_trb;
    volatile bool wait_done;
    volatile uint32_t wait_cc, wait_slot, wait_residual;
    volatile uint64_t data_trb;
    volatile uint32_t data_residual, data_cc;
    volatile bool data_done;
};

static Xhci* g_xhci[MAX_CONTROLLERS];
static int g_nxhci;

static inline Xhci* X(Hcd* hc) { return (Xhci*)hc->priv; }
static inline uint32_t rd32(volatile uint8_t* b, uint32_t off) { return arch::mmio_read32(b + off); }
static inline void wr32(volatile uint8_t* b, uint32_t off, uint32_t v) { arch::mmio_write32(b + off, v); }
static inline void wr64(volatile uint8_t* b, uint32_t off, uint64_t v) {
    *(volatile uint32_t*)(b + off) = (uint32_t)v;
    *(volatile uint32_t*)(b + off + 4) = (uint32_t)(v >> 32);
}

static void* page(uint64_t* phys) {
    uint64_t p = mm::alloc_pages_low(1); // all DMA goes through these pages; not every xHC has 64-bit addressing
    *phys = p;
    if (!p) return nullptr;
    void* v = mm::phys_to_virt(p);
    memset(v, 0, mm::PAGE_SIZE);
    return v;
}

static bool ring_init(Ring& r) {
    r.trb = (Trb*)page(&r.phys);
    if (!r.trb) return false;
    r.enq = 0;
    r.cycle = 1;
    Trb& link = r.trb[RING_TRBS - 1];
    link.param = r.phys;
    link.status = 0;
    link.control = (TRB_LINK << 10) | C_TC; // cycle bit set when the ring wraps
    return true;
}

// Queue one TRB; returns its physical address.
static uint64_t ring_push(Ring& r, uint64_t param, uint32_t status, uint32_t control) {
    Trb& t = r.trb[r.enq];
    uint64_t phys = r.phys + (uint64_t)r.enq * sizeof(Trb);
    t.param = param;
    t.status = status;
    __atomic_thread_fence(__ATOMIC_SEQ_CST);
    t.control = (control & ~C_CYCLE) | r.cycle; // the cycle bit hands the TRB to the controller
    if (++r.enq == RING_TRBS - 1) {
        Trb& link = r.trb[RING_TRBS - 1];
        // chained TDs may span the link: the link TRB carries the chain bit of the TD
        link.control = (link.control & ~(C_CYCLE | C_CH)) | (control & C_CH) | r.cycle;
        r.enq = 0;
        r.cycle ^= 1;
    }
    return phys;
}

static uint64_t ring_enqueue_ptr(const Ring& r) { return (r.phys + (uint64_t)r.enq * sizeof(Trb)) | r.cycle; }

// ---------------------------------------------------------------- events
static void handle_event(Xhci* x, const Trb& e) {
    uint32_t type = (e.control >> 10) & 0x3F;
    uint32_t cc = e.status >> 24;
    if (type == TRB_CMD_COMPLETION) {
        if (e.param == x->wait_trb) {
            x->wait_cc = cc;
            x->wait_slot = e.control >> 24;
            x->wait_done = true;
        }
    } else if (type == TRB_TRANSFER_EVENT) {
        uint64_t ptr = e.param;
        uint32_t residual = e.status & 0xFFFFFF;
        if (ptr == x->wait_trb) {
            x->wait_cc = cc;
            x->wait_residual = residual;
            x->wait_done = true;
        } else if (ptr == x->data_trb) {
            x->data_cc = cc;
            x->data_residual = residual;
            x->data_done = true;
        } else {
            for (int i = 0; i < x->npipes; i++) {
                Pipe* p = x->pipes[i];
                if (p->iso) {
                    // one event per packet (sent, or missed: Missed Service), except that an
                    // empty ring reports an underrun of no packet of its own
                    if (ptr >= p->ring.phys && ptr < p->ring.phys + RING_TRBS * sizeof(Trb) &&
                        cc != CC_RING_UNDERRUN && cc != CC_RING_OVERRUN && p->iso_done != p->iso_queued)
                        p->iso_done = p->iso_done + 1;
                } else if (p->ntrb) {
                    for (int k = 0; k < p->ntrb; k++)
                        if (ptr == p->trb[k] && !p->done) {
                            p->hit = k;
                            p->cc = cc;
                            p->residual = residual;
                            p->done = true;
                        }
                } else if (ptr == p->trb_phys) {
                    p->cc = cc;
                    p->residual = residual;
                    p->done = true;
                }
            }
        }
    } // port status change events: the hot-plug thread reads PORTSC itself
}

static void process_events(Xhci* x) {
    bool any = false;
    for (;;) {
        Trb& e = x->evt[x->evt_deq];
        if ((e.control & C_CYCLE) != x->evt_cycle) break;
        __atomic_thread_fence(__ATOMIC_SEQ_CST);
        handle_event(x, e);
        any = true;
        if (++x->evt_deq == RING_TRBS) {
            x->evt_deq = 0;
            x->evt_cycle ^= 1;
        }
    }
    if (any) wr64(x->rt, 0x20 + 0x18, (x->evt_phys + (uint64_t)x->evt_deq * sizeof(Trb)) | 8); // ERDP, clear EHB
}

static bool wait_for(Xhci* x, volatile bool* flag, uint32_t ms) {
    for (uint32_t i = 0; i < ms * 20; i++) {
        process_events(x);
        if (*flag) return true;
        arch::udelay(50);
    }
    return false;
}

static int command(Xhci* x, uint64_t param, uint32_t control, uint32_t* slot_out = nullptr) {
    x->wait_done = false;
    x->wait_trb = ring_push(x->cmd, param, 0, control);
    arch::mmio_write32(&x->db[0], 0);
    if (!wait_for(x, &x->wait_done, 1000)) return -1;
    if (slot_out) *slot_out = x->wait_slot;
    return x->wait_cc == CC_SUCCESS ? 0 : -(int)x->wait_cc;
}

// ---------------------------------------------------------------- contexts
static inline volatile uint32_t* in_ctx(Xhci* x, Slot* s, int index) { // 0 = input control, 1 = slot, 2.. = endpoints
    return (volatile uint32_t*)(s->in + (size_t)index * x->ctx);
}
static inline volatile uint32_t* out_ctx(Xhci* x, Slot* s, int index) { // 0 = slot, 1.. = endpoints
    return (volatile uint32_t*)(s->out + (size_t)index * x->ctx);
}

static uint32_t psi(Speed s) { return s == SPEED_LOW ? 2 : s == SPEED_FULL ? 1 : s == SPEED_HIGH ? 3 : 4; }

static void fill_slot_ctx(Xhci* x, Slot* s, Device* d, uint32_t entries) {
    volatile uint32_t* sc = in_ctx(x, s, 1);
    for (uint32_t i = 0; i < x->ctx / 4; i++) sc[i] = 0;
    sc[0] = (d->route & 0xFFFFF) | psi(d->speed) << 20 | entries << 27 | (d->hub ? 1u << 26 : 0);
    sc[1] = (uint32_t)d->root_port << 16 | (d->hub ? (uint32_t)d->nports << 24 : 0);
    // low/full-speed device behind a high-speed hub: transaction translator
    if (d->speed <= SPEED_FULL) {
        Device* tt = d->parent;
        Device* below = d;
        while (tt && tt->speed != SPEED_HIGH) {
            below = tt;
            tt = tt->parent;
        }
        if (tt) sc[2] = (uint32_t)((Slot*)tt->hc_data)->id | (uint32_t)below->port << 8;
    }
}

static int a_control(Hcd* hc, Device* d, const uint8_t setup[8], void* data, uint16_t len);
static void ep_recover(Xhci* x, Slot* s, uint8_t dci, const Ring& r);

static int a_address(Hcd* hc, Device* d) {
    Xhci* x = X(hc);
    uint32_t id = 0;
    x->lock.lock(); // the HID and hot-plug threads poll the event ring meanwhile
    struct Unlock {
        Xhci* x;
        bool held = true;
        void release() { if (held) x->lock.unlock(); held = false; }
        ~Unlock() { release(); }
    } u{x};
    if (command(x, 0, TRB_ENABLE_SLOT << 10, &id) || !id || (int)id > x->max_slots) return -1;
    auto* s = (Slot*)mm::kcalloc(1, sizeof(Slot));
    if (!s) return -1;
    s->id = (uint8_t)id;
    s->out = (uint8_t*)page(&s->out_phys);
    s->in = (uint8_t*)page(&s->in_phys);
    if (!s->out || !s->in || !ring_init(s->ep0)) return -1;
    x->dcbaa[id] = s->out_phys;
    d->hc_data = s;
    d->address = (uint8_t)id;
    uint16_t mps = d->speed == SPEED_SUPER ? 512 : d->speed == SPEED_HIGH ? 64 : 8;
    in_ctx(x, s, 0)[0] = 0;
    in_ctx(x, s, 0)[1] = 3; // add slot + EP0
    fill_slot_ctx(x, s, d, 1);
    volatile uint32_t* ep0 = in_ctx(x, s, 2);
    for (uint32_t i = 0; i < x->ctx / 4; i++) ep0[i] = 0;
    ep0[1] = 3u << 1 | 4u << 3 | (uint32_t)mps << 16; // CErr 3, type control
    ep0[2] = (uint32_t)s->ep0.phys | 1;               // dequeue pointer + DCS
    ep0[3] = (uint32_t)(s->ep0.phys >> 32);
    ep0[4] = 8;                                        // average TRB length
    int r = command(x, s->in_phys, TRB_ADDRESS_DEVICE << 10 | id << 24);
    if (r) {
        LOG("usb", "%s: Address Device failed (%d)", x->name, -r);
        return -1;
    }
    d->maxp0 = (uint8_t)(mps > 255 ? 255 : mps);
    // learn the real endpoint-0 packet size and update the context if it differs
    uint8_t s8[8] = {0x80, 6, 0, 1, 0, 0, 8, 0};
    uint8_t desc[8];
    u.release();
    if (a_control(hc, d, s8, desc, 8) < 8) return -1;
    sched::MutexGuard g(x->lock);
    uint16_t real = d->speed == SPEED_SUPER ? (uint16_t)(1u << desc[7]) : desc[7];
    if (real && real != mps) {
        in_ctx(x, s, 0)[0] = 0;
        in_ctx(x, s, 0)[1] = 2; // EP0 only
        ep0[1] = (ep0[1] & 0xFFFF) | (uint32_t)real << 16;
        if (command(x, s->in_phys, TRB_EVALUATE_CTX << 10 | id << 24)) return -1;
    }
    d->maxp0 = (uint8_t)(real > 255 ? 255 : real);
    return 0;
}

static int a_control(Hcd* hc, Device* d, const uint8_t setup[8], void* data, uint16_t len) {
    Xhci* x = X(hc);
    sched::MutexGuard g(x->lock);
    Slot* s = (Slot*)d->hc_data;
    bool in = setup[0] & 0x80;
    if (len > 4096) return -1;
    if (!in && len) memcpy(x->dma, data, len);
    uint64_t sp = 0;
    memcpy(&sp, setup, 8);
    uint32_t trt = !len ? 0 : in ? 3 : 2;
    ring_push(s->ep0, sp, 8, TRB_SETUP << 10 | C_IDT | trt << 16);
    x->data_done = false;
    x->data_trb = 0;
    if (len) x->data_trb = ring_push(s->ep0, x->dma_phys, len, TRB_DATA << 10 | (in ? 1u << 16 : 0) | C_IOC | C_ISP);
    x->wait_done = false;
    x->wait_trb = ring_push(s->ep0, 0, 0, TRB_STATUS << 10 | ((in && len) ? 0 : 1u << 16) | C_IOC);
    arch::mmio_write32(&x->db[s->id], 1); // EP0
    bool ok = wait_for(x, &x->wait_done, 2000);
    if (!ok || (x->wait_cc != CC_SUCCESS && x->wait_cc != CC_SHORT_PACKET)) {
        // a stalled control endpoint recovers by itself with the next SETUP, but the xHC
        // halts the endpoint: reset it and move the dequeue pointer past the failed TD
        ep_recover(x, s, 1, s->ep0);
        return -1;
    }
    int got = len;
    if (len && x->data_done) got = (int)(len - x->data_residual);
    if (in && got > 0) memcpy(data, x->dma, (size_t)got);
    return got;
}

// Add one endpoint to the device's configuration (Configure Endpoint command).
static bool configure_endpoint(Xhci* x, Device* d, Pipe* p, uint32_t type, uint32_t interval, uint32_t burst,
                               uint32_t avg_len, uint32_t esit) {
    Slot* s = (Slot*)d->hc_data;
    in_ctx(x, s, 0)[0] = 0;
    in_ctx(x, s, 0)[1] = 1u | 1u << p->dci;
    uint32_t entries = (out_ctx(x, s, 0)[0] >> 27) & 31;
    fill_slot_ctx(x, s, d, entries > p->dci ? entries : p->dci);
    volatile uint32_t* ec = in_ctx(x, s, 1 + p->dci);
    for (uint32_t i = 0; i < x->ctx / 4; i++) ec[i] = 0;
    ec[0] = interval << 16;
    uint32_t cerr = (type == 1 || type == 5) ? 0 : 3; // isochronous endpoints never retry
    ec[1] = cerr << 1 | type << 3 | burst << 8 | (uint32_t)p->maxp << 16;
    ec[2] = (uint32_t)p->ring.phys | 1;
    ec[3] = (uint32_t)(p->ring.phys >> 32);
    ec[4] = avg_len | esit << 16;
    if (command(x, s->in_phys, TRB_CONFIGURE_EP << 10 | (uint32_t)s->id << 24)) {
        LOG("usb", "%s: Configure Endpoint failed for slot %u", x->name, s->id);
        return false;
    }
    return true;
}

static Pipe* a_open_interrupt(Hcd* hc, Device* d, uint8_t ep, uint16_t maxp, uint8_t interval) {
    Xhci* x = X(hc);
    sched::MutexGuard g(x->lock);
    auto* p = (Pipe*)mm::kcalloc(1, sizeof(Pipe));
    if (!p || x->npipes >= 32 || !ring_init(p->ring)) return nullptr;
    p->dev = d;
    p->dci = (uint8_t)(ep * 2 + 1);
    p->maxp = maxp & 0x7FF;
    p->in = true;
    p->buf = (uint8_t*)page(&p->buf_phys);
    // xHCI interval: 2^n x 125 us. Full/low speed bInterval is in ms; high/super speed is 2^(b-1) microframes.
    uint32_t iv = 3;
    if (d->speed <= SPEED_FULL) {
        uint32_t frames = interval ? interval : 1;
        iv = 3;
        while ((1u << (iv + 1)) <= frames * 8 && iv < 10) iv++;
    } else {
        iv = interval ? interval - 1u : 0;
    }
    if (!configure_endpoint(x, d, p, 7, iv, 0, p->maxp, p->maxp)) return nullptr; // interrupt IN
    x->pipes[x->npipes++] = p;
    p->trb_phys = ring_push(p->ring, p->buf_phys, p->maxp, TRB_NORMAL << 10 | C_IOC | C_ISP);
    arch::mmio_write32(&x->db[((Slot*)d->hc_data)->id], p->dci);
    return p;
}

static int a_poll_interrupt(Hcd* hc, Pipe* p, uint8_t* buf, int cap) {
    Xhci* x = X(hc);
    sched::MutexGuard g(x->lock);
    process_events(x);
    if (!p->done) return 0;
    p->done = false;
    int n = 0;
    if (p->cc == CC_SUCCESS || p->cc == CC_SHORT_PACKET) {
        n = (int)(p->maxp - p->residual);
        if (n > cap) n = cap;
        if (n > 0) memcpy(buf, p->buf, (size_t)n);
    }
    p->trb_phys = ring_push(p->ring, p->buf_phys, p->maxp, TRB_NORMAL << 10 | C_IOC | C_ISP);
    arch::mmio_write32(&x->db[((Slot*)p->dev->hc_data)->id], p->dci);
    return n;
}

// ---------------------------------------------------------------- bulk endpoints
static Pipe* a_open_bulk(Hcd* hc, Device* d, uint8_t ep_addr, uint16_t maxp, uint8_t burst) {
    Xhci* x = X(hc);
    sched::MutexGuard g(x->lock);
    auto* p = (Pipe*)mm::kcalloc(1, sizeof(Pipe));
    if (!p || x->npipes >= 32 || !ring_init(p->ring)) return nullptr;
    p->dev = d;
    p->in = ep_addr & 0x80;
    p->dci = (uint8_t)((ep_addr & 0x0F) * 2 + (p->in ? 1 : 0));
    p->maxp = maxp & 0x7FF;
    for (int i = 0; i < BULK_PAGES; i++)
        if (!(p->page[i] = (uint8_t*)page(&p->page_phys[i]))) return nullptr;
    if (!configure_endpoint(x, d, p, p->in ? 6 : 2, 0, burst, 3072, 0)) return nullptr;
    x->pipes[x->npipes++] = p;
    return p;
}

// Halted or timed-out endpoint: Reset Endpoint (if halted) or Stop Endpoint, then move the
// dequeue pointer past the abandoned TRBs.
static void ep_recover(Xhci* x, Slot* s, uint8_t dci, const Ring& r) {
    uint32_t state = out_ctx(x, s, dci)[0] & 7; // 2 = halted, 1 = running
    if (state == 2) command(x, 0, TRB_RESET_EP << 10 | (uint32_t)s->id << 24 | (uint32_t)dci << 16);
    else if (state == 1) command(x, 0, TRB_STOP_EP << 10 | (uint32_t)s->id << 24 | (uint32_t)dci << 16);
    command(x, ring_enqueue_ptr(r), TRB_SET_DEQUEUE << 10 | (uint32_t)s->id << 24 | (uint32_t)dci << 16);
}

static void bulk_recover(Xhci* x, Pipe* p) {
    ep_recover(x, (Slot*)p->dev->hc_data, p->dci, p->ring);
    p->ntrb = 0;
}

// One bulk transfer of up to 64 KiB. Returns the bytes transferred, -1 on error/timeout, -2 if
// the device stalled the endpoint (the host side is reset; the caller clears the device halt).
static int a_bulk(Hcd* hc, Pipe* p, void* data, uint32_t len, uint32_t timeout_ms) {
    Xhci* x = X(hc);
    if (len > BULK_PAGES * mm::PAGE_SIZE) return -1;
    sched::MutexGuard g(x->lock);
    Slot* s = (Slot*)p->dev->hc_data;
    uint32_t n = len ? (uint32_t)((len + mm::PAGE_SIZE - 1) / mm::PAGE_SIZE) : 1;
    if (!p->in)
        for (uint32_t i = 0; i < n && len; i++) {
            uint32_t k = len - i * mm::PAGE_SIZE < mm::PAGE_SIZE ? len - i * (uint32_t)mm::PAGE_SIZE : (uint32_t)mm::PAGE_SIZE;
            memcpy(p->page[i], (uint8_t*)data + i * mm::PAGE_SIZE, k);
        }
    p->done = false;
    p->ntrb = 0;
    uint32_t left = len;
    for (uint32_t i = 0; i < n; i++) {
        uint32_t k = left < mm::PAGE_SIZE ? left : (uint32_t)mm::PAGE_SIZE;
        left -= k;
        uint32_t td = (left + p->maxp - 1) / p->maxp; // packets after this TRB
        if (td > 31) td = 31;
        bool last = i + 1 == n;
        p->trb_len[i] = k;
        p->trb[i] = ring_push(p->ring, p->page_phys[i], k | td << 17,
                              TRB_NORMAL << 10 | C_ISP | (last ? C_IOC : C_CH));
    }
    p->ntrb = (int)n;
    arch::mmio_write32(&x->db[s->id], p->dci);
    if (!wait_for(x, &p->done, timeout_ms)) {
        bulk_recover(x, p);
        return -1;
    }
    uint32_t cc = p->cc;
    int hit = p->hit;
    p->ntrb = 0;
    if (cc == CC_STALL) {
        bulk_recover(x, p);
        return -2;
    }
    if (cc != CC_SUCCESS && cc != CC_SHORT_PACKET) {
        bulk_recover(x, p);
        return -1;
    }
    uint32_t got = 0;
    for (int i = 0; i < hit; i++) got += p->trb_len[i];
    got += p->trb_len[hit] - (p->residual < p->trb_len[hit] ? p->residual : p->trb_len[hit]);
    if (cc == CC_SHORT_PACKET && hit + 1 < (int)n) process_events(x); // a possible event for the last TRB
    if (p->in)
        for (uint32_t i = 0; i * mm::PAGE_SIZE < got; i++) {
            uint32_t k = got - i * (uint32_t)mm::PAGE_SIZE < mm::PAGE_SIZE ? got - i * (uint32_t)mm::PAGE_SIZE
                                                                          : (uint32_t)mm::PAGE_SIZE;
            memcpy((uint8_t*)data + i * mm::PAGE_SIZE, p->page[i], k);
        }
    return (int)got;
}

// Non-blocking bulk-IN (Hcd::poll_bulk): one TRB of BULK_POLL_MAX bytes kept queued; the
// event handler marks it done like any bulk TRB.
static void poll_arm(Xhci* x, Pipe* p) {
    p->done = false;
    p->trb_len[0] = (uint32_t)BULK_POLL_MAX;
    p->trb[0] = ring_push(p->ring, p->page_phys[0], (uint32_t)BULK_POLL_MAX, TRB_NORMAL << 10 | C_ISP | C_IOC);
    p->ntrb = 1;
    arch::mmio_write32(&x->db[((Slot*)p->dev->hc_data)->id], p->dci);
}

static int a_poll_bulk(Hcd* hc, Pipe* p, uint8_t* buf, int cap) {
    Xhci* x = X(hc);
    if (!p->in) return -1;
    sched::MutexGuard g(x->lock);
    if (!p->ntrb) {
        poll_arm(x, p);
        return 0;
    }
    process_events(x);
    if (!p->done) return 0;
    uint32_t cc = p->cc;
    p->ntrb = 0;
    if (cc == CC_STALL || (cc != CC_SUCCESS && cc != CC_SHORT_PACKET)) {
        bulk_recover(x, p);   // queued again on the next call
        return cc == CC_STALL ? -2 : -1;
    }
    uint32_t got = (uint32_t)BULK_POLL_MAX - (p->residual < (uint32_t)BULK_POLL_MAX ? p->residual : (uint32_t)BULK_POLL_MAX);
    if (got > (uint32_t)cap) got = (uint32_t)cap;
    memcpy(buf, p->page[0], got);
    poll_arm(x, p);
    return (int)got;
}

// ---------------------------------------------------------------- isochronous endpoints
// Isochronous OUT (audio): every packet is one Isoch TRB with "start ASAP", so the controller
// sends one per service interval; completions only count, a packet is never resent.
static Pipe* a_open_iso(Hcd* hc, Device* d, uint8_t ep_addr, uint16_t maxp, uint8_t interval) {
    Xhci* x = X(hc);
    sched::MutexGuard g(x->lock);
    if ((maxp & 0x7FF) > ISO_SLOT || (ep_addr & 0x80) || x->npipes >= 32) return nullptr;
    auto* p = (Pipe*)mm::kcalloc(1, sizeof(Pipe));
    if (!p || !ring_init(p->ring)) return nullptr;
    p->dev = d;
    p->dci = (uint8_t)((ep_addr & 0x0F) * 2);
    p->maxp = maxp & 0x7FF;
    p->iso = true;
    for (int i = 0; i < BULK_PAGES; i++)
        if (!(p->page[i] = (uint8_t*)page(&p->page_phys[i]))) return nullptr;
    // bInterval is 2^(b-1) frames (full speed) or microframes (high speed); xHCI counts 2^n x 125 us
    uint32_t b = interval < 1 ? 1 : interval > 16 ? 16 : interval;
    uint32_t iv = d->speed <= SPEED_FULL ? b - 1 + 3 : b - 1;
    if (!configure_endpoint(x, d, p, 1, iv, 0, p->maxp, p->maxp)) return nullptr;
    x->pipes[x->npipes++] = p;
    return p;
}

static int a_iso_pending(Hcd* hc, Pipe* p) {
    Xhci* x = X(hc);
    sched::MutexGuard g(x->lock);
    process_events(x);
    return (int)(p->iso_queued - p->iso_done);
}

static int a_iso_queue(Hcd* hc, Pipe* p, const void* data, uint16_t len) {
    Xhci* x = X(hc);
    sched::MutexGuard g(x->lock);
    process_events(x);
    if (len > p->maxp || p->iso_queued - p->iso_done >= ISO_SLOTS) return -1;
    uint32_t slot = p->iso_queued % ISO_SLOTS;
    uint32_t pg = slot / (4096 / ISO_SLOT), off = slot % (4096 / ISO_SLOT) * ISO_SLOT;
    memcpy(p->page[pg] + off, data, len);
    ring_push(p->ring, p->page_phys[pg] + off, len, TRB_ISOCH << 10 | C_IOC | C_SIA);
    p->iso_queued++;
    arch::mmio_write32(&x->db[((Slot*)p->dev->hc_data)->id], p->dci);
    return 0;
}

static uint8_t a_pipe_endpoint(Pipe* p) { return (uint8_t)((p->dci / 2) | (p->in ? 0x80 : 0)); }

// The device is a hub: tell the controller (slot context Hub flag and port count).
static void a_hub_configured(Hcd* hc, Device* hub) {
    Xhci* x = X(hc);
    sched::MutexGuard g(x->lock);
    Slot* s = (Slot*)hub->hc_data;
    in_ctx(x, s, 0)[0] = 0;
    in_ctx(x, s, 0)[1] = 1; // slot context only
    uint32_t entries = (out_ctx(x, s, 0)[0] >> 27) & 31;
    fill_slot_ctx(x, s, hub, entries ? entries : 1);
    command(x, s->in_phys, TRB_CONFIGURE_EP << 10 | (uint32_t)s->id << 24);
}

// ---------------------------------------------------------------- root ports
enum : uint32_t {
    PORT_CCS = 1u << 0, PORT_PED = 1u << 1, PORT_PR = 1u << 4, PORT_PP = 1u << 9,
    PORT_PRC = 1u << 21, PORT_CHANGES = 0x7Fu << 17,
    PORT_RO = 1u | 1u << 3 | 0xFu << 10 | 1u << 30, PORT_RWS = 0xFu << 5 | 1u << 9 | 3u << 14 | 7u << 25,
};

static uint32_t portsc_off(int n) { return 0x400 + 0x10 * (uint32_t)(n - 1); }

enum : uint32_t { PORT_CSC = 1u << 17 };

static int a_root_status(Hcd* hc, int n) {
    Xhci* x = X(hc);
    uint32_t off = portsc_off(n);
    uint32_t sc = rd32(x->op, off);
    if (sc & PORT_CSC) wr32(x->op, off, (sc & (PORT_RO | PORT_RWS)) | PORT_CSC);
    return ((sc & PORT_CCS) ? ROOT_CONNECTED : 0) | ((sc & PORT_CSC) ? ROOT_CHANGED : 0);
}

static Speed a_root_reset(Hcd* hc, int n) {
    Xhci* x = X(hc);
    uint32_t off = portsc_off(n);
    uint32_t sc = rd32(x->op, off);
    if (!(sc & PORT_CCS)) return (Speed)0;
    uint32_t speed = (sc >> 10) & 0xF;
    if (speed != 4 && speed != 5) { // USB2 port: reset to enable (USB3 ports enable after link training)
        wr32(x->op, off, (sc & (PORT_RO | PORT_RWS)) | PORT_PR);
        for (int i = 0; i < 200 && !(rd32(x->op, off) & PORT_PRC); i++) arch::udelay(1000);
    }
    sc = rd32(x->op, off);
    wr32(x->op, off, (sc & (PORT_RO | PORT_RWS)) | (sc & PORT_CHANGES)); // acknowledge changes
    if (!(sc & PORT_PED)) {
        LOG("usb", "%s: port %d not enabled", x->name, n);
        return (Speed)0;
    }
    speed = (sc >> 10) & 0xF;
    Speed sp = speed == 2 ? SPEED_LOW : speed == 3 ? SPEED_HIGH : speed >= 4 ? SPEED_SUPER : SPEED_FULL;
    sched::sleep_ms(10);
    return sp;
}

static void free_dma(void* v) {
    if (v) mm::free_pages(mm::virt_to_phys_direct(v), 1);
}

// The device is gone: stop its endpoints, disable its slot and free the rings and contexts.
static void a_release(Hcd* hc, Device* d) {
    Xhci* x = X(hc);
    sched::MutexGuard g(x->lock);
    Slot* s = (Slot*)d->hc_data;
    for (int i = 0; i < x->npipes;) {
        Pipe* p = x->pipes[i];
        if (p->dev != d) {
            i++;
            continue;
        }
        x->pipes[i] = x->pipes[--x->npipes];
        if (s && (out_ctx(x, s, p->dci)[0] & 7) == 1) // running
            command(x, 0, TRB_STOP_EP << 10 | (uint32_t)s->id << 24 | (uint32_t)p->dci << 16);
        free_dma(p->ring.trb);
        free_dma(p->buf);
        for (int k = 0; k < BULK_PAGES; k++) free_dma(p->page[k]);
        mm::kfree(p);
    }
    if (!s) return;
    command(x, 0, TRB_DISABLE_SLOT << 10 | (uint32_t)s->id << 24);
    x->dcbaa[s->id] = 0;
    free_dma(s->ep0.trb);
    free_dma(s->out);
    free_dma(s->in);
    mm::kfree(s);
    d->hc_data = nullptr;
}

// Ports may need power, and USB 3 links take a while to train after the controller reset:
// wait until the set of connected ports has been stable for a while (at most ~1.5 s).
static void wait_ports_settle(Xhci* x) {
    bool powered = false;
    for (int n = 1; n <= x->max_ports; n++) {
        uint32_t sc = rd32(x->op, portsc_off(n));
        if (!(sc & PORT_PP)) {
            wr32(x->op, portsc_off(n), (sc & (PORT_RO | PORT_RWS)) | PORT_PP);
            powered = true;
        }
    }
    if (powered) sched::sleep_ms(100);
    uint64_t prev = ~0ull;
    int stable = 0;
    for (int it = 0; it < 30 && stable < 3; it++) {
        uint64_t mask = 0;
        for (int n = 1; n <= x->max_ports && n <= 64; n++) {
            uint32_t sc = rd32(x->op, portsc_off(n));
            uint32_t pls = (sc >> 5) & 0xF;
            if ((sc & PORT_CCS) || pls == 7 /* polling: link training */) mask |= 1ull << (n - 1);
            if (pls == 7) mask |= 1ull << 63; // keep waiting while a link trains
        }
        stable = mask == prev && !(mask >> 63) ? stable + 1 : 0;
        prev = mask;
        sched::sleep_ms(50);
    }
}

static void controller_init(const dev::pci::Device* pd) {
    auto* x = (Xhci*)mm::kcalloc(1, sizeof(Xhci));
    if (!x) return;
    kern::ksnprintf(x->name, sizeof x->name, "xhci%d", g_nxhci);
    dev::pci::set_power_d0(*pd);
    dev::pci::enable_bus_master(*pd);
    uint64_t base = dev::pci::bar_address(*pd, 0);
    x->cap = (volatile uint8_t*)mm::map_mmio(base, 0x10000);
    uint8_t caplen = x->cap[0];
    uint32_t hcs1 = rd32(x->cap, 4), hcs2 = rd32(x->cap, 8), hcc1 = rd32(x->cap, 0x10);
    if (caplen == 0xFF || hcs1 == 0xFFFFFFFF) {
        LOG("usb", "%s: registers not readable at %lx", x->name, base);
        return;
    }
    x->op = x->cap + caplen;
    x->rt = x->cap + (rd32(x->cap, 0x18) & ~0x1Fu);
    x->db = (volatile uint32_t*)(x->cap + (rd32(x->cap, 0x14) & ~0x3u));
    x->ctx = (hcc1 & 4) ? 64 : 32;
    x->max_slots = (int)(hcs1 & 0xFF);
    if (x->max_slots > 64) x->max_slots = 64;
    x->max_ports = (int)(hcs1 >> 24);
    x->evt_cycle = 1;
    // BIOS hand-off (USB legacy support capability)
    for (uint32_t c = (hcc1 >> 16) * 4; c; ) {
        uint32_t v = rd32(x->cap, c);
        if ((v & 0xFF) == 1) {
            wr32(x->cap, c, v | 1u << 24);
            for (int i = 0; i < 1000 && (rd32(x->cap, c) & 1u << 16); i++) arch::udelay(1000);
            wr32(x->cap, c, rd32(x->cap, c) & ~(1u << 16));  // in case the firmware never let go
            uint32_t ctl = rd32(x->cap, c + 4);  // USBLEGCTLSTS: SMI enables off, clear the RW1C events
            wr32(x->cap, c + 4, (ctl & ((7u << 1) | (0xFFu << 5) | (7u << 17))) | 7u << 29);
        }
        uint32_t next = (v >> 8) & 0xFF;
        c = next ? c + next * 4 : 0;
    }
    // stop and reset
    wr32(x->op, 0, rd32(x->op, 0) & ~1u);
    for (int i = 0; i < 100 && !(rd32(x->op, 4) & 1); i++) arch::udelay(1000);
    wr32(x->op, 0, 2); // HCRST
    arch::udelay(1000);
    for (int i = 0; i < 1000 && ((rd32(x->op, 0) & 2) || (rd32(x->op, 4) & (1u << 11))); i++) arch::udelay(1000);
    if ((rd32(x->op, 0) & 2) || (rd32(x->op, 4) & (1u << 11))) {
        LOG("usb", "%s: controller reset timed out", x->name);
        return;
    }
    wr32(x->op, 0x38, (uint32_t)x->max_slots); // CONFIG.MaxSlotsEn
    uint64_t dcbaa_phys;
    x->dcbaa = (uint64_t*)page(&dcbaa_phys);
    uint32_t scratch = ((hcs2 >> 21) & 0x1F) << 5 | (hcs2 >> 27);
    if (scratch) {
        uint64_t arr_phys;
        uint64_t* arr = (uint64_t*)page(&arr_phys);
        for (uint32_t i = 0; i < scratch && i < 512; i++) page(&arr[i]);
        x->dcbaa[0] = arr_phys;
    }
    wr64(x->op, 0x30, dcbaa_phys);
    ring_init(x->cmd);
    wr64(x->op, 0x18, x->cmd.phys | 1); // CRCR, RCS = 1
    // event ring: one segment + segment table
    x->evt = (Trb*)page(&x->evt_phys);
    uint64_t erst_phys;
    uint64_t* erst = (uint64_t*)page(&erst_phys);
    erst[0] = x->evt_phys;
    erst[1] = RING_TRBS;
    wr32(x->rt, 0x20 + 0x08, 1);                // ERSTSZ
    wr64(x->rt, 0x20 + 0x18, x->evt_phys);      // ERDP
    wr64(x->rt, 0x20 + 0x10, erst_phys);        // ERSTBA (last: enables the event ring)
    x->dma = (uint8_t*)page(&x->dma_phys);
    wr32(x->op, 0, 1); // run (USB interrupts stay disabled: the driver polls)
    for (int i = 0; i < 100 && (rd32(x->op, 4) & 1); i++) arch::udelay(1000);
    x->hcd = {x->name, a_address, a_control, a_open_interrupt, a_poll_interrupt, a_hub_configured, x,
              a_open_bulk, a_bulk, a_pipe_endpoint};
    x->hcd.nroot = x->max_ports;
    x->hcd.root_status = a_root_status;
    x->hcd.root_reset = a_root_reset;
    x->hcd.release = a_release;
    x->hcd.poll_bulk = a_poll_bulk;
    x->hcd.open_iso = a_open_iso;
    x->hcd.iso_queue = a_iso_queue;
    x->hcd.iso_pending = a_iso_pending;
    g_xhci[g_nxhci++] = x;
    LOG("usb", "%s: xHCI %u.%x at %02x:%02x.%u (%lx): %d ports, %d slots, %u-byte contexts, %u scratchpad buffer(s)",
        x->name, rd32(x->cap, 0) >> 24, (rd32(x->cap, 0) >> 16) & 0xFF, pd->bus, pd->slot, pd->func, base,
        x->max_ports, x->max_slots, x->ctx, scratch);
    wait_ports_settle(x);
    register_hcd(&x->hcd);
}

void xhci_init() {
    int found = 0;
    for (int i = 0; i < dev::pci::count() && g_nxhci < MAX_CONTROLLERS; i++) {
        const dev::pci::Device* pd = dev::pci::get(i);
        if (pd->class_code != 0x0C || pd->subclass != 0x03 || pd->prog_if != 0x30) continue;
        found++;
        controller_init(pd);
    }
    if (!found) LOG("usb", "no xHCI controller");
}

int xhci_count() { return g_nxhci; }

} // namespace usb
