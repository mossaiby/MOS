// xHCI (USB 3) host controller driver, written from the eXtensible Host Controller Interface
// specification 1.2; no Linux code.
//   - one command ring, one event ring segment (polled; USB interrupts are not used)
//   - per device: output context in the DCBAA, endpoint 0 transfer ring
//   - control transfers (Setup/Data/Status TRBs), interrupt-IN endpoints for HID reports
//   - devices behind hubs: route strings; low/full-speed devices behind high-speed hubs get
//     transaction-translator fields
// 32- and 64-byte contexts (HCCPARAMS1.CSZ) are supported; scratchpad buffers are provided
// when the controller asks for them.
#include "drivers/usb/core.h"
#include "drivers/pci.h"
#include "arch/x86_64/cpu.h"
#include "arch/x86_64/apic.h"
#include "sched/sync.h"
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
    TRB_NORMAL = 1, TRB_SETUP = 2, TRB_DATA = 3, TRB_STATUS = 4, TRB_LINK = 6,
    TRB_ENABLE_SLOT = 9, TRB_ADDRESS_DEVICE = 11, TRB_CONFIGURE_EP = 12, TRB_EVALUATE_CTX = 13,
    TRB_TRANSFER_EVENT = 32, TRB_CMD_COMPLETION = 33, TRB_PORT_STATUS = 34,
};
enum : uint32_t { C_CYCLE = 1, C_TC = 2, C_ISP = 4, C_IOC = 32, C_IDT = 64 };
enum : uint32_t { CC_SUCCESS = 1, CC_SHORT_PACKET = 13 };
constexpr int RING_TRBS = 256; // one page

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
    uint8_t* buf;
    uint64_t buf_phys, trb_phys;
    volatile bool done;
    volatile uint32_t residual, cc;
};

struct Slot {
    uint8_t id;
    uint8_t* out;          // output device context
    uint64_t out_phys;
    uint8_t* in;           // input context
    uint64_t in_phys;
    Ring ep0;
};

static volatile uint8_t* g_cap;
static volatile uint8_t* g_op;
static volatile uint8_t* g_rt;
static volatile uint32_t* g_db;
static uint32_t g_ctx;     // context size: 32 or 64
static int g_max_slots, g_max_ports;
static uint64_t* g_dcbaa;
static Ring g_cmd;
static Trb* g_evt;
static uint64_t g_evt_phys;
static int g_evt_deq;
static uint32_t g_evt_cycle = 1;
static uint8_t* g_dma;     // control-transfer data buffer
static uint64_t g_dma_phys;
static Pipe* g_pipes[16];
static int g_npipes;
static Hcd g_hcd;
static sched::Mutex g_lock;  // event ring and command ring

// completion slots for synchronous waits
static volatile uint64_t g_wait_trb;
static volatile bool g_wait_done;
static volatile uint32_t g_wait_cc, g_wait_slot, g_wait_residual;
static volatile uint64_t g_data_trb;
static volatile uint32_t g_data_residual, g_data_cc;
static volatile bool g_data_done;

static inline uint32_t rd32(volatile uint8_t* b, uint32_t off) { return *(volatile uint32_t*)(b + off); }
static inline void wr32(volatile uint8_t* b, uint32_t off, uint32_t v) { *(volatile uint32_t*)(b + off) = v; }
static inline void wr64(volatile uint8_t* b, uint32_t off, uint64_t v) {
    *(volatile uint32_t*)(b + off) = (uint32_t)v;
    *(volatile uint32_t*)(b + off + 4) = (uint32_t)(v >> 32);
}

static void* page(uint64_t* phys) {
    uint64_t p = mm::alloc_page();
    *phys = p;
    return p ? mm::phys_to_virt(p) : nullptr;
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
        link.control = (link.control & ~C_CYCLE) | r.cycle;
        r.enq = 0;
        r.cycle ^= 1;
    }
    return phys;
}

// ---------------------------------------------------------------- events
static void handle_event(const Trb& e) {
    uint32_t type = (e.control >> 10) & 0x3F;
    uint32_t cc = e.status >> 24;
    if (type == TRB_CMD_COMPLETION) {
        if (e.param == g_wait_trb) {
            g_wait_cc = cc;
            g_wait_slot = e.control >> 24;
            g_wait_done = true;
        }
    } else if (type == TRB_TRANSFER_EVENT) {
        uint64_t ptr = e.param;
        uint32_t residual = e.status & 0xFFFFFF;
        if (ptr == g_wait_trb) {
            g_wait_cc = cc;
            g_wait_residual = residual;
            g_wait_done = true;
        } else if (ptr == g_data_trb) {
            g_data_cc = cc;
            g_data_residual = residual;
            g_data_done = true;
        } else {
            for (int i = 0; i < g_npipes; i++) {
                Pipe* p = g_pipes[i];
                if (ptr == p->trb_phys) {
                    p->cc = cc;
                    p->residual = residual;
                    p->done = true;
                }
            }
        }
    } // port status changes: hot-plug is not supported
}

static void process_events() {
    bool any = false;
    for (;;) {
        Trb& e = g_evt[g_evt_deq];
        if ((e.control & C_CYCLE) != g_evt_cycle) break;
        __atomic_thread_fence(__ATOMIC_SEQ_CST);
        handle_event(e);
        any = true;
        if (++g_evt_deq == RING_TRBS) {
            g_evt_deq = 0;
            g_evt_cycle ^= 1;
        }
    }
    if (any) wr64(g_rt, 0x20 + 0x18, (g_evt_phys + (uint64_t)g_evt_deq * sizeof(Trb)) | 8); // ERDP, clear EHB
}

static bool wait_for(volatile bool* flag, uint32_t ms) {
    for (uint32_t i = 0; i < ms * 10; i++) {
        process_events();
        if (*flag) return true;
        arch::udelay(100);
    }
    return false;
}

static int command(uint64_t param, uint32_t control, uint32_t* slot_out = nullptr) {
    g_wait_done = false;
    g_wait_trb = ring_push(g_cmd, param, 0, control);
    g_db[0] = 0;
    if (!wait_for(&g_wait_done, 1000)) return -1;
    if (slot_out) *slot_out = g_wait_slot;
    return g_wait_cc == CC_SUCCESS ? 0 : -(int)g_wait_cc;
}

// ---------------------------------------------------------------- contexts
static inline volatile uint32_t* in_ctx(Slot* s, int index) { // 0 = input control, 1 = slot, 2.. = endpoints
    return (volatile uint32_t*)(s->in + (size_t)index * g_ctx);
}
static inline volatile uint32_t* out_ctx(Slot* s, int index) { // 0 = slot, 1.. = endpoints
    return (volatile uint32_t*)(s->out + (size_t)index * g_ctx);
}

static uint32_t psi(Speed s) { return s == SPEED_LOW ? 2 : s == SPEED_FULL ? 1 : s == SPEED_HIGH ? 3 : 4; }

static void fill_slot_ctx(Slot* s, Device* d, uint32_t entries) {
    volatile uint32_t* sc = in_ctx(s, 1);
    for (uint32_t i = 0; i < g_ctx / 4; i++) sc[i] = 0;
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

static int a_address(Hcd*, Device* d) {
    uint32_t id = 0;
    if (command(0, TRB_ENABLE_SLOT << 10, &id) || !id || (int)id > g_max_slots) return -1;
    auto* s = (Slot*)mm::kcalloc(1, sizeof(Slot));
    s->id = (uint8_t)id;
    s->out = (uint8_t*)page(&s->out_phys);
    s->in = (uint8_t*)page(&s->in_phys);
    if (!s->out || !s->in || !ring_init(s->ep0)) return -1;
    g_dcbaa[id] = s->out_phys;
    d->hc_data = s;
    d->address = (uint8_t)id;
    uint16_t mps = d->speed == SPEED_SUPER ? 512 : d->speed == SPEED_HIGH ? 64 : 8;
    in_ctx(s, 0)[0] = 0;
    in_ctx(s, 0)[1] = 3; // add slot + EP0
    fill_slot_ctx(s, d, 1);
    volatile uint32_t* ep0 = in_ctx(s, 2);
    for (uint32_t i = 0; i < g_ctx / 4; i++) ep0[i] = 0;
    ep0[1] = 3u << 1 | 4u << 3 | (uint32_t)mps << 16; // CErr 3, type control
    ep0[2] = (uint32_t)s->ep0.phys | 1;               // dequeue pointer + DCS
    ep0[3] = (uint32_t)(s->ep0.phys >> 32);
    ep0[4] = 8;                                        // average TRB length
    int r = command(s->in_phys, TRB_ADDRESS_DEVICE << 10 | id << 24);
    if (r) {
        LOG("usb", "xhci: Address Device failed (%d)", -r);
        return -1;
    }
    d->maxp0 = (uint8_t)(mps > 255 ? 255 : mps);
    // learn the real endpoint-0 packet size and update the context if it differs
    uint8_t s8[8] = {0x80, 6, 0, 1, 0, 0, 8, 0};
    uint8_t desc[8];
    if (g_hcd.control(&g_hcd, d, s8, desc, 8) < 8) return -1;
    uint16_t real = d->speed == SPEED_SUPER ? (uint16_t)(1u << desc[7]) : desc[7];
    if (real && real != mps) {
        in_ctx(s, 0)[0] = 0;
        in_ctx(s, 0)[1] = 2; // EP0 only
        ep0[1] = (ep0[1] & 0xFFFF) | (uint32_t)real << 16;
        if (command(s->in_phys, TRB_EVALUATE_CTX << 10 | id << 24)) return -1;
    }
    d->maxp0 = (uint8_t)(real > 255 ? 255 : real);
    return 0;
}

static int a_control(Hcd*, Device* d, const uint8_t setup[8], void* data, uint16_t len) {
    sched::MutexGuard g(g_lock);
    Slot* s = (Slot*)d->hc_data;
    bool in = setup[0] & 0x80;
    if (len > 4096) return -1;
    if (!in && len) memcpy(g_dma, data, len);
    uint64_t sp = 0;
    memcpy(&sp, setup, 8);
    uint32_t trt = !len ? 0 : in ? 3 : 2;
    ring_push(s->ep0, sp, 8, TRB_SETUP << 10 | C_IDT | trt << 16);
    g_data_done = false;
    g_data_trb = 0;
    if (len) g_data_trb = ring_push(s->ep0, g_dma_phys, len, TRB_DATA << 10 | (in ? 1u << 16 : 0) | C_IOC | C_ISP);
    g_wait_done = false;
    g_wait_trb = ring_push(s->ep0, 0, 0, TRB_STATUS << 10 | ((in && len) ? 0 : 1u << 16) | C_IOC);
    g_db[s->id] = 1; // EP0
    bool ok = wait_for(&g_wait_done, 2000);
    if (!ok || (g_wait_cc != CC_SUCCESS && g_wait_cc != CC_SHORT_PACKET)) return -1;
    int got = len;
    if (len && g_data_done) got = (int)(len - g_data_residual);
    if (in && got > 0) memcpy(data, g_dma, (size_t)got);
    return got;
}

static Pipe* a_open_interrupt(Hcd*, Device* d, uint8_t ep, uint16_t maxp, uint8_t interval) {
    sched::MutexGuard g(g_lock);
    Slot* s = (Slot*)d->hc_data;
    auto* p = (Pipe*)mm::kcalloc(1, sizeof(Pipe));
    if (!p || g_npipes >= 16 || !ring_init(p->ring)) return nullptr;
    p->dev = d;
    p->dci = (uint8_t)(ep * 2 + 1);
    p->maxp = maxp & 0x7FF;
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
    in_ctx(s, 0)[0] = 0;
    in_ctx(s, 0)[1] = 1u | 1u << p->dci;
    uint32_t entries = (out_ctx(s, 0)[0] >> 27) & 31;
    fill_slot_ctx(s, d, entries > p->dci ? entries : p->dci);
    volatile uint32_t* ec = in_ctx(s, 1 + p->dci);
    for (uint32_t i = 0; i < g_ctx / 4; i++) ec[i] = 0;
    ec[0] = iv << 16;
    ec[1] = 3u << 1 | 7u << 3 | (uint32_t)p->maxp << 16; // CErr 3, interrupt IN
    ec[2] = (uint32_t)p->ring.phys | 1;
    ec[3] = (uint32_t)(p->ring.phys >> 32);
    ec[4] = p->maxp | (uint32_t)p->maxp << 16;          // average TRB length, max ESIT payload
    if (command(s->in_phys, TRB_CONFIGURE_EP << 10 | (uint32_t)s->id << 24)) {
        LOG("usb", "xhci: Configure Endpoint failed for slot %u", s->id);
        return nullptr;
    }
    g_pipes[g_npipes++] = p;
    p->trb_phys = ring_push(p->ring, p->buf_phys, p->maxp, TRB_NORMAL << 10 | C_IOC | C_ISP);
    g_db[s->id] = p->dci;
    return p;
}

static int a_poll_interrupt(Hcd*, Pipe* p, uint8_t* buf, int cap) {
    sched::MutexGuard g(g_lock);
    process_events();
    if (!p->done) return 0;
    p->done = false;
    int n = 0;
    if (p->cc == CC_SUCCESS || p->cc == CC_SHORT_PACKET) {
        n = (int)(p->maxp - p->residual);
        if (n > cap) n = cap;
        if (n > 0) memcpy(buf, p->buf, (size_t)n);
    }
    p->trb_phys = ring_push(p->ring, p->buf_phys, p->maxp, TRB_NORMAL << 10 | C_IOC | C_ISP);
    g_db[((Slot*)p->dev->hc_data)->id] = p->dci;
    return n;
}

// The device is a hub: tell the controller (slot context Hub flag and port count).
static void a_hub_configured(Hcd*, Device* hub) {
    sched::MutexGuard g(g_lock);
    Slot* s = (Slot*)hub->hc_data;
    in_ctx(s, 0)[0] = 0;
    in_ctx(s, 0)[1] = 1; // slot context only
    uint32_t entries = (out_ctx(s, 0)[0] >> 27) & 31;
    fill_slot_ctx(s, hub, entries ? entries : 1);
    command(s->in_phys, TRB_CONFIGURE_EP << 10 | (uint32_t)s->id << 24);
}

// ---------------------------------------------------------------- root ports
enum : uint32_t {
    PORT_CCS = 1u << 0, PORT_PED = 1u << 1, PORT_PR = 1u << 4, PORT_PP = 1u << 9,
    PORT_PRC = 1u << 21, PORT_CHANGES = 0x7Fu << 17,
    PORT_RO = 1u | 1u << 3 | 0xFu << 10 | 1u << 30, PORT_RWS = 0xFu << 5 | 1u << 9 | 3u << 14 | 7u << 25,
};

static void enumerate_root_port(int n) {
    uint32_t off = 0x400 + 0x10 * (uint32_t)(n - 1);
    uint32_t sc = rd32(g_op, off);
    if (!(sc & PORT_CCS)) return;
    uint32_t speed = (sc >> 10) & 0xF;
    if (speed != 4 && speed != 5) { // USB2 port: reset to enable (USB3 ports enable after link training)
        wr32(g_op, off, (sc & (PORT_RO | PORT_RWS)) | PORT_PR);
        for (int i = 0; i < 100 && !(rd32(g_op, off) & PORT_PRC); i++) arch::udelay(1000);
    }
    sc = rd32(g_op, off);
    wr32(g_op, off, (sc & (PORT_RO | PORT_RWS)) | (sc & PORT_CHANGES)); // acknowledge changes
    if (!(sc & PORT_PED)) {
        LOG("usb", "xhci: port %d not enabled", n);
        return;
    }
    speed = (sc >> 10) & 0xF;
    Speed sp = speed == 2 ? SPEED_LOW : speed == 3 ? SPEED_HIGH : speed >= 4 ? SPEED_SUPER : SPEED_FULL;
    arch::udelay(10000);
    attach(&g_hcd, nullptr, n, sp);
}

void xhci_init() {
    const dev::pci::Device* pd = dev::pci::find_class(0x0C, 0x03, 0x30);
    if (!pd) {
        LOG("usb", "no xHCI controller");
        return;
    }
    dev::pci::enable_bus_master(*pd);
    uint64_t base = dev::pci::bar_address(*pd, 0);
    g_cap = (volatile uint8_t*)mm::map_mmio(base, 0x10000);
    uint8_t caplen = g_cap[0];
    uint32_t hcs1 = rd32(g_cap, 4), hcs2 = rd32(g_cap, 8), hcc1 = rd32(g_cap, 0x10);
    g_op = g_cap + caplen;
    g_rt = g_cap + (rd32(g_cap, 0x18) & ~0x1Fu);
    g_db = (volatile uint32_t*)(g_cap + (rd32(g_cap, 0x14) & ~0x3u));
    g_ctx = (hcc1 & 4) ? 64 : 32;
    g_max_slots = (int)(hcs1 & 0xFF);
    if (g_max_slots > 64) g_max_slots = 64;
    g_max_ports = (int)(hcs1 >> 24);
    // BIOS hand-off (USB legacy support capability)
    for (uint32_t x = (hcc1 >> 16) * 4; x; ) {
        uint32_t v = rd32(g_cap, x);
        if ((v & 0xFF) == 1) {
            wr32(g_cap, x, v | 1u << 24);
            for (int i = 0; i < 1000 && (rd32(g_cap, x) & 1u << 16); i++) arch::udelay(1000);
        }
        uint32_t next = (v >> 8) & 0xFF;
        x = next ? x + next * 4 : 0;
    }
    // stop and reset
    wr32(g_op, 0, rd32(g_op, 0) & ~1u);
    for (int i = 0; i < 100 && !(rd32(g_op, 4) & 1); i++) arch::udelay(1000);
    wr32(g_op, 0, 2); // HCRST
    for (int i = 0; i < 1000 && ((rd32(g_op, 0) & 2) || (rd32(g_op, 4) & (1u << 11))); i++) arch::udelay(1000);
    wr32(g_op, 0x38, (uint32_t)g_max_slots); // CONFIG.MaxSlotsEn
    uint64_t dcbaa_phys;
    g_dcbaa = (uint64_t*)page(&dcbaa_phys);
    uint32_t scratch = ((hcs2 >> 21) & 0x1F) << 5 | (hcs2 >> 27);
    if (scratch) {
        uint64_t arr_phys;
        uint64_t* arr = (uint64_t*)page(&arr_phys);
        for (uint32_t i = 0; i < scratch && i < 512; i++) page(&arr[i]);
        g_dcbaa[0] = arr_phys;
    }
    wr64(g_op, 0x30, dcbaa_phys);
    ring_init(g_cmd);
    wr64(g_op, 0x18, g_cmd.phys | 1); // CRCR, RCS = 1
    // event ring: one segment + segment table
    g_evt = (Trb*)page(&g_evt_phys);
    uint64_t erst_phys;
    uint64_t* erst = (uint64_t*)page(&erst_phys);
    erst[0] = g_evt_phys;
    erst[1] = RING_TRBS;
    wr32(g_rt, 0x20 + 0x08, 1);                // ERSTSZ
    wr64(g_rt, 0x20 + 0x18, g_evt_phys);       // ERDP
    wr64(g_rt, 0x20 + 0x10, erst_phys);        // ERSTBA (last: enables the event ring)
    g_dma = (uint8_t*)page(&g_dma_phys);
    wr32(g_op, 0, 1); // run (USB interrupts stay disabled: the driver polls)
    for (int i = 0; i < 100 && (rd32(g_op, 4) & 1); i++) arch::udelay(1000);
    g_hcd = {"xhci", a_address, a_control, a_open_interrupt, a_poll_interrupt, a_hub_configured, nullptr};
    LOG("usb", "xHCI %u.%x at %lx: %d ports, %d slots, %u-byte contexts, %u scratchpad buffer(s)",
        rd32(g_cap, 0) >> 24, (rd32(g_cap, 0) >> 16) & 0xFF, base, g_max_ports, g_max_slots, g_ctx, scratch);
    arch::udelay(50000); // let attached ports settle
    for (int p = 1; p <= g_max_ports; p++) enumerate_root_port(p);
}

} // namespace usb
