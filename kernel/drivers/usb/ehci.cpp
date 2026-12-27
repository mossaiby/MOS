// USB 2.0 EHCI host controller driver (EHCI specification 1.0; QEMU usb-ehci, ich9-usb-ehci1).
// High-speed devices only: a port that comes up full- or low-speed is handed to a companion
// controller (PORT_OWNER), if the machine has one. Control and bulk transfers run on queue
// heads in the asynchronous schedule (one per endpoint, the controller lock serialises them);
// interrupt-IN pipes are queue heads in the periodic schedule, polled every microframe 0 and
// read without USB interrupts. Hot-plug: the core polls each port's connect-change bit;
// removed devices' queue heads are unlinked (the async ones behind an Interrupt on Async
// Advance doorbell) and freed.
#include "drivers/usb/core.h"
#include "drivers/pci.h"
#include "arch/arch.h"
#include "sched/sync.h"
#include "sched/sched.h"
#include "core/log.h"
#include "mm/mm.h"
#include "mos_common.h"

namespace usb {

namespace {

enum : uint32_t {
    USBCMD = 0x00, USBSTS = 0x04, USBINTR = 0x08, FRINDEX = 0x0C, CTRLDSSEGMENT = 0x10,
    PERIODICLISTBASE = 0x14, ASYNCLISTADDR = 0x18, CONFIGFLAG = 0x40, PORTSC0 = 0x44,
};
enum : uint32_t {
    CMD_RS = 1u << 0, CMD_HCRESET = 1u << 1, CMD_PSE = 1u << 4, CMD_ASE = 1u << 5, CMD_IAAD = 1u << 6,
    STS_IAA = 1u << 5, STS_HALTED = 1u << 12, STS_PSS = 1u << 14, STS_ASS = 1u << 15,
};
enum : uint32_t {
    PS_CCS = 1u << 0, PS_CSC = 1u << 1, PS_PE = 1u << 2, PS_PEC = 1u << 3, PS_OCC = 1u << 5,
    PS_PR = 1u << 8, PS_LS = 3u << 10, PS_PP = 1u << 12, PS_OWNER = 1u << 13,
    PS_W1C = PS_CSC | PS_PEC | PS_OCC,
};
// qTD token
enum : uint32_t {
    TK_ACTIVE = 1u << 7, TK_HALTED = 1u << 6, TK_BUFERR = 1u << 5, TK_BABBLE = 1u << 4, TK_XACT = 1u << 3,
    TK_ERRORS = TK_BUFERR | TK_BABBLE | TK_XACT, TK_IOC = 1u << 15, TK_CERR = 3u << 10, TK_TOGGLE = 1u << 31,
};
enum : uint32_t { PID_OUT = 0, PID_IN = 1, PID_SETUP = 2 };
constexpr uint32_t LP_T = 1, LP_QH = 2;
constexpr uint32_t PAGE = 4096;
constexpr int BULK_PAGES = 16, QTD_PAGES = 4;

// 64-bit layouts (the extended buffer-pointer words are zero: all DMA memory is below 4 GiB)
struct QtdBody {
    volatile uint32_t next, alt, token, buf[5], buf_hi[5];
};
struct alignas(32) Qtd : QtdBody {
    uint32_t pad[3];
};
struct alignas(32) Qh {
    volatile uint32_t horiz, chars, caps, cur;
    QtdBody overlay; // at offset 16: next, alt, token, buffers
};
static_assert(sizeof(Qtd) == 64 && sizeof(Qh) == 96 && __builtin_offsetof(Qh, overlay) == 16,
              "EHCI data structure layout");

struct Ehci;

}  // namespace

struct Pipe {
    Device* dev;
    bool periodic, in;
    uint8_t ep;
    uint16_t maxp;
    Qh* qh;              // in the DMA page below
    Qtd* qtd;            // BULK: 4 qTDs + the stop qTD; interrupt: 1
    uint8_t* mem;        // DMA page holding qh and qtds
    uint64_t mem_phys;
    uint8_t* buf[BULK_PAGES];
    uint64_t buf_phys[BULK_PAGES];
    int nbuf;
    bool polling;        // bulk-IN: a poll_bulk qTD is queued
};

namespace {

struct DevState {   // per device: the endpoint-0 queue head
    Pipe ctl;
};

struct Ehci {
    char name[8];
    volatile uint8_t* cap;
    volatile uint8_t* op;
    int nports;
    Hcd hcd;
    sched::Mutex lock;   // all transfers and schedule changes
    uint8_t* mem;        // the controller page: async head QH, periodic anchor QH, control qTDs, setup
    uint64_t mem_phys;
    Qh* head;            // async schedule head (H bit), never removed
    Qh* anchor;          // periodic schedule: every frame-list entry points here (S-mask 0)
    Qtd* cq;             // control qTDs: setup, data, status
    uint8_t* setup;
    uint8_t* data;       // control data stage (one page)
    uint64_t data_phys;
    Pipe def;            // address-0 control queue head (enumeration)
    Pipe* pipes[64];     // interrupt pipes, in periodic-chain order (newest first)
    int nint;
    Pipe* async[64];     // async queue heads (device control and bulk)
    int nasync;
    uint8_t next_addr;
};

constexpr int MAX_CONTROLLERS = 4;
Ehci* g_ehci[MAX_CONTROLLERS];
int g_nehci;

inline Ehci* E(Hcd* hc) { return (Ehci*)hc->priv; }
inline uint32_t rd(Ehci* e, uint32_t off) { return arch::mmio_read32(e->op + off); }
inline void wr(Ehci* e, uint32_t off, uint32_t v) { arch::mmio_write32(e->op + off, v); }
inline uint32_t phys32(const volatile void* v) { return (uint32_t)mm::virt_to_phys_direct((const void*)v); }
inline void fence() { __atomic_thread_fence(__ATOMIC_SEQ_CST); }

void* dma_page(uint64_t* phys) {
    uint64_t p = mm::alloc_pages_low(1);
    if (!p) return nullptr;
    *phys = p;
    void* v = mm::phys_to_virt(p);
    memset(v, 0, PAGE);
    return v;
}

void free_page(uint64_t phys) {
    if (phys) mm::free_pages(phys, 1);
}

void qtd_fill(Qtd* t, uint32_t pid, uint32_t toggle, uint64_t buf, uint32_t len, bool ioc) {
    for (int i = 0; i < 5; i++) {
        t->buf[i] = 0;
        t->buf_hi[i] = 0;
    }
    if (len) {
        t->buf[0] = (uint32_t)buf;
        uint32_t page = (uint32_t)(buf & ~(uint64_t)(PAGE - 1));
        for (int i = 1; i < 5; i++) t->buf[i] = page + (uint32_t)i * PAGE; // contiguous callers only
    }
    t->token = (toggle ? (uint32_t)TK_TOGGLE : 0u) | len << 16 | (ioc ? (uint32_t)TK_IOC : 0u) | TK_CERR | pid << 8 | TK_ACTIVE;
}

uint32_t qh_chars(uint8_t addr, uint8_t ep, uint16_t maxp, bool dtc, bool head) {
    return (uint32_t)addr | (uint32_t)ep << 8 | 2u << 12 /* high speed */ | (dtc ? 1u << 14 : 0) |
           (head ? 1u << 15 : 0) | (uint32_t)(maxp & 0x7FF) << 16 | 4u << 28 /* NAK reload */;
}

// A queue head (and its qTDs) in a fresh DMA page.
bool pipe_init(Pipe* p, Device* d, uint8_t addr, uint8_t ep, uint16_t maxp, bool control) {
    p->mem = (uint8_t*)dma_page(&p->mem_phys);
    if (!p->mem) return false;
    p->dev = d;
    p->ep = ep;
    p->maxp = maxp;
    p->qh = (Qh*)p->mem;
    p->qtd = (Qtd*)(p->mem + 128);
    p->qh->chars = qh_chars(addr, ep, maxp, control, false);
    p->qh->caps = 1u << 30; // mult 1
    p->qh->cur = 0;
    p->qh->overlay.next = LP_T;
    p->qh->overlay.alt = LP_T;
    p->qh->overlay.token = 0;
    return true;
}

void pipe_free(Pipe* p) {
    for (int i = 0; i < p->nbuf; i++) free_page(p->buf_phys[i]);
    free_page(p->mem_phys);
}

void async_link(Ehci* e, Pipe* p) {
    p->qh->horiz = e->head->horiz;
    fence();
    e->head->horiz = phys32(p->qh) | LP_QH;
    if (e->nasync < 64) e->async[e->nasync++] = p;
}

// Unlink async queue heads; the controller may still hold a pointer to one until the next
// async advance, which the IAA doorbell waits for.
void async_unlink(Ehci* e, Pipe** dead, int n) {
    for (int k = 0; k < n; k++) {
        uint32_t me = phys32(dead[k]->qh) | LP_QH;
        Qh* prev = e->head;
        for (int guard = 0; guard < 130; guard++) {
            if (prev->horiz == me) {
                prev->horiz = dead[k]->qh->horiz;
                break;
            }
            Qh* next = nullptr;
            for (int i = 0; i < e->nasync; i++)
                if ((phys32(e->async[i]->qh) | LP_QH) == prev->horiz) next = e->async[i]->qh;
            if (!next) break;
            prev = next;
        }
        for (int i = 0; i < e->nasync; i++)
            if (e->async[i] == dead[k]) {
                e->async[i] = e->async[--e->nasync];
                break;
            }
    }
    fence();
    wr(e, USBSTS, STS_IAA);
    wr(e, USBCMD, rd(e, USBCMD) | CMD_IAAD);
    for (int i = 0; i < 100 && !(rd(e, USBSTS) & STS_IAA); i++) arch::udelay(100);
    wr(e, USBSTS, STS_IAA);
}

// Start a qTD chain on an idle queue head (the overlay keeps the data toggle).
void qh_start(Qh* qh, Qtd* first) {
    qh->overlay.alt = LP_T;
    qh->overlay.token &= TK_TOGGLE;
    fence();
    qh->overlay.next = phys32(first);
}

// A halted or abandoned queue head becomes idle again (the toggle bit is kept).
void qh_reset(Qh* qh) {
    qh->overlay.next = LP_T;
    qh->overlay.alt = LP_T;
    qh->overlay.token &= TK_TOGGLE;
    fence();
}

// ---------------------------------------------------------------- control transfers
int control(Ehci* e, Pipe* p, const uint8_t setup[8], uint8_t* data, uint16_t len) {
    if (len > PAGE) return -1;
    bool in = setup[0] & 0x80;
    memcpy(e->setup, setup, 8);
    if (!in && len) memcpy(e->data, data, len);
    Qtd* s = &e->cq[0];
    Qtd* dt = &e->cq[1];
    Qtd* st = &e->cq[2];
    qtd_fill(s, PID_SETUP, 0, phys32(e->setup), 8, false);
    qtd_fill(st, in && len ? PID_OUT : PID_IN, 1, 0, 0, true);
    st->next = LP_T;
    st->alt = LP_T;
    if (len) {
        qtd_fill(dt, in ? PID_IN : PID_OUT, 1, e->data_phys, len, false);
        dt->next = phys32(st);
        dt->alt = phys32(st); // a short IN data stage goes on to the status stage
        s->next = phys32(dt);
    } else {
        s->next = phys32(st);
    }
    s->alt = LP_T;
    fence();
    qh_start(p->qh, s);
    for (int spin = 0; spin < 4000; spin++) {
        Qtd* stages[3] = {s, len ? dt : s, st};
        bool bad = false;
        for (Qtd* t : stages)
            if (!(t->token & TK_ACTIVE) && (t->token & TK_HALTED)) bad = true;
        if (bad) break;
        if (!(st->token & TK_ACTIVE)) {
            int got = len ? (int)(len - ((dt->token >> 16) & 0x7FFF)) : 0;
            if (in && got > 0) memcpy(data, e->data, (size_t)got);
            return in ? got : len;
        }
        arch::udelay(500);
    }
    qh_reset(p->qh); // stalled or timed out: the next SETUP clears a control stall
    return -1;
}

int e_control(Hcd* hc, Device* d, const uint8_t setup[8], void* data, uint16_t len) {
    Ehci* e = E(hc);
    sched::MutexGuard g(e->lock);
    auto* ds = (DevState*)d->hc_data;
    if (!ds) return -1;
    return control(e, &ds->ctl, setup, (uint8_t*)data, len);
}

int e_address(Hcd* hc, Device* d) {
    Ehci* e = E(hc);
    if (d->speed != SPEED_HIGH) { // a full/low-speed device behind a high-speed hub needs split transactions
        LOG("usb", "%s: full/low-speed device behind a hub: not supported", e->name);
        return -1;
    }
    sched::MutexGuard g(e->lock);
    uint8_t desc[8];
    const uint8_t g8[8] = {0x80, 6, 0, 1, 0, 0, 8, 0}; // GET_DESCRIPTOR(device, 8) at address 0
    if (control(e, &e->def, g8, desc, 8) < 8) return -1;
    uint8_t addr = e->next_addr++;
    if (e->next_addr > 127) e->next_addr = 1;
    const uint8_t sa[8] = {0x00, 5, addr, 0, 0, 0, 0, 0}; // SET_ADDRESS
    if (control(e, &e->def, sa, nullptr, 0) < 0) return -1;
    arch::udelay(2000);
    auto* ds = (DevState*)mm::kcalloc(1, sizeof(DevState));
    if (!ds) return -1;
    d->maxp0 = desc[7] ? desc[7] : 64;
    if (!pipe_init(&ds->ctl, d, addr, 0, d->maxp0, true)) {
        mm::kfree(ds);
        return -1;
    }
    async_link(e, &ds->ctl);
    d->hc_data = ds;
    d->address = addr;
    return 0;
}

// ---------------------------------------------------------------- interrupt pipes
void int_arm(Pipe* p) {
    Qtd* t = p->qtd;
    t->next = LP_T;
    t->alt = LP_T;
    qtd_fill(t, PID_IN, 0, p->buf_phys[0], p->maxp, false);
    qh_start(p->qh, t);
}

Pipe* e_open_interrupt(Hcd* hc, Device* d, uint8_t ep, uint16_t maxp, uint8_t) {
    Ehci* e = E(hc);
    sched::MutexGuard g(e->lock);
    if (e->nint >= 64) return nullptr;
    auto* p = (Pipe*)mm::kcalloc(1, sizeof(Pipe));
    if (!p) return nullptr;
    maxp &= 0x7FF;
    if (!pipe_init(p, d, d->address, ep, maxp, false) || !(p->buf[0] = (uint8_t*)dma_page(&p->buf_phys[0]))) {
        pipe_free(p);
        mm::kfree(p);
        return nullptr;
    }
    p->nbuf = 1;
    p->periodic = p->in = true;
    p->qh->caps = 1u << 30 | 0x01; // mult 1, S-mask: microframe 0 of every frame
    int_arm(p);
    p->qh->horiz = e->anchor->horiz; // insert at the front of the periodic chain
    fence();
    e->anchor->horiz = phys32(p->qh) | LP_QH;
    for (int i = e->nint; i > 0; i--) e->pipes[i] = e->pipes[i - 1];
    e->pipes[0] = p;
    e->nint++;
    return p;
}

int e_poll_interrupt(Hcd* hc, Pipe* p, uint8_t* buf, int cap) {
    Ehci* e = E(hc);
    sched::MutexGuard g(e->lock);
    uint32_t tk = p->qtd->token;
    if (tk & TK_ACTIVE) return 0;
    int n = 0;
    if (!(tk & (TK_HALTED | TK_ERRORS))) {
        n = (int)(p->maxp - ((tk >> 16) & 0x7FFF));
        if (n > cap) n = cap;
        if (n > 0) memcpy(buf, p->buf[0], (size_t)n);
    } else {
        qh_reset(p->qh);
    }
    int_arm(p);
    return n;
}

// ---------------------------------------------------------------- bulk pipes
Pipe* e_open_bulk(Hcd* hc, Device* d, uint8_t ep_addr, uint16_t maxp, uint8_t) {
    Ehci* e = E(hc);
    sched::MutexGuard g(e->lock);
    auto* p = (Pipe*)mm::kcalloc(1, sizeof(Pipe));
    if (!p) return nullptr;
    if (!pipe_init(p, d, d->address, ep_addr & 0x0F, maxp & 0x7FF, false)) {
        mm::kfree(p);
        return nullptr;
    }
    p->in = ep_addr & 0x80;
    for (; p->nbuf < BULK_PAGES; p->nbuf++)
        if (!(p->buf[p->nbuf] = (uint8_t*)dma_page(&p->buf_phys[p->nbuf]))) {
            pipe_free(p);
            mm::kfree(p);
            return nullptr;
        }
    async_link(e, p);
    return p;
}

int e_bulk(Hcd* hc, Pipe* p, void* data, uint32_t len, uint32_t timeout_ms) {
    Ehci* e = E(hc);
    if (len > BULK_PAGES * PAGE) return -1;
    sched::MutexGuard g(e->lock);
    if (!p->in)
        for (uint32_t off = 0; off < len; off += PAGE)
            memcpy(p->buf[off / PAGE], (uint8_t*)data + off, len - off < PAGE ? len - off : PAGE);
    constexpr uint32_t CHUNK = QTD_PAGES * PAGE;
    int n = len ? (int)((len + CHUNK - 1) / CHUNK) : 1;
    Qtd* stop = &p->qtd[BULK_PAGES / QTD_PAGES];
    stop->next = LP_T;
    stop->alt = LP_T;
    stop->token = 0; // inactive: a short packet ends the transfer here
    uint32_t sizes[BULK_PAGES / QTD_PAGES];
    for (int i = 0; i < n; i++) {
        Qtd* t = &p->qtd[i];
        uint32_t k = len - (uint32_t)i * CHUNK < CHUNK ? len - (uint32_t)i * CHUNK : CHUNK;
        sizes[i] = k;
        qtd_fill(t, p->in ? PID_IN : PID_OUT, 0, 0, 0, i + 1 == n);
        t->token = (t->token & ~(0x7FFFu << 16)) | k << 16; // toggle 0: the queue head keeps it (DTC = 0)
        for (int b = 0; b < QTD_PAGES; b++) t->buf[b] = (uint32_t)p->buf_phys[i * QTD_PAGES + b];
        t->buf[4] = 0;
        t->next = i + 1 < n ? phys32(&p->qtd[i + 1]) : LP_T;
        t->alt = phys32(stop);
    }
    fence();
    qh_start(p->qh, &p->qtd[0]);
    for (uint32_t spin = 0; spin < timeout_ms * 10 + 10; spin++) {
        uint32_t got = 0;
        bool done = false;
        for (int i = 0; i < n; i++) {
            uint32_t tk = p->qtd[i].token;
            if (tk & TK_ACTIVE) break;
            if (tk & TK_HALTED) {
                qh_reset(p->qh);
                // a halt with no transaction error is the device's STALL handshake
                if (tk & TK_ERRORS) return -1;
                p->qh->overlay.token &= ~TK_TOGGLE; // CLEAR_FEATURE(ENDPOINT_HALT) resets the toggle
                return -2;
            }
            uint32_t left = (tk >> 16) & 0x7FFF;
            got += sizes[i] - left;
            if (left || i + 1 == n) {
                done = true;
                break;
            }
        }
        if (done) {
            if (got < len) qh_reset(p->qh); // short: the remaining qTDs never ran
            if (p->in)
                for (uint32_t off = 0; off < got; off += PAGE)
                    memcpy((uint8_t*)data + off, p->buf[off / PAGE], got - off < PAGE ? got - off : PAGE);
            return (int)got;
        }
        if (spin < 200) arch::udelay(100);
        else sched::sleep_ms(1);
    }
    // timed out: take the queue head out of the schedule while it is reset
    for (int i = 0; i < n; i++) p->qtd[i].token &= ~TK_ACTIVE;
    Pipe* self = p;
    async_unlink(e, &self, 1);
    qh_reset(p->qh);
    p->qh->cur = 0;
    async_link(e, p);
    return -1;
}

// Non-blocking bulk-IN (Hcd::poll_bulk): one qTD of BULK_POLL_MAX bytes kept queued.
void poll_arm(Pipe* p) {
    Qtd* t = &p->qtd[0];
    t->next = LP_T;
    t->alt = LP_T;
    qtd_fill(t, PID_IN, 0, p->buf_phys[0], (uint32_t)BULK_POLL_MAX, false);
    qh_start(p->qh, t);
    p->polling = true;
}

int e_poll_bulk(Hcd* hc, Pipe* p, uint8_t* buf, int cap) {
    Ehci* e = E(hc);
    if (!p->in) return -1;
    sched::MutexGuard g(e->lock);
    if (!p->polling) {
        poll_arm(p);
        return 0;
    }
    uint32_t tk = p->qtd[0].token;
    if (tk & TK_ACTIVE) return 0;
    p->polling = false;
    if (tk & TK_HALTED) {
        qh_reset(p->qh);
        if (tk & TK_ERRORS) return -1;
        p->qh->overlay.token &= ~TK_TOGGLE; // a STALL: CLEAR_FEATURE(ENDPOINT_HALT) resets the toggle
        return -2;
    }
    uint32_t got = (uint32_t)BULK_POLL_MAX - ((tk >> 16) & 0x7FFF);
    if (got > (uint32_t)cap) got = (uint32_t)cap;
    memcpy(buf, p->buf[0], got);
    poll_arm(p);
    return (int)got;
}

uint8_t e_pipe_endpoint(Pipe* p) { return (uint8_t)(p->ep | (p->in ? 0x80 : 0)); }

// ---------------------------------------------------------------- device removal
void e_release(Hcd* hc, Device* d) {
    Ehci* e = E(hc);
    sched::MutexGuard g(e->lock);
    Pipe* dead[64];
    int nd = 0;
    // periodic queue heads: unlink, then wait for the frame in progress to finish
    for (int i = 0; i < e->nint;) {
        Pipe* p = e->pipes[i];
        if (p->dev != d) {
            i++;
            continue;
        }
        volatile uint32_t* prev = i ? &e->pipes[i - 1]->qh->horiz : &e->anchor->horiz;
        *prev = p->qh->horiz;
        for (int k = i; k + 1 < e->nint; k++) e->pipes[k] = e->pipes[k + 1];
        e->nint--;
        dead[nd++] = p;
    }
    int nperiodic = nd;
    if (nd) arch::udelay(2000);
    auto* ds = (DevState*)d->hc_data;
    Pipe* adead[64];
    int na = 0;
    for (int i = 0; i < e->nasync; i++)
        if (e->async[i]->dev == d && (!ds || e->async[i] != &ds->ctl)) adead[na++] = e->async[i];
    if (ds) adead[na++] = &ds->ctl;
    if (na) async_unlink(e, adead, na);
    for (int i = 0; i < nperiodic; i++) {
        pipe_free(dead[i]);
        mm::kfree(dead[i]);
    }
    for (int i = 0; i < na; i++) {
        pipe_free(adead[i]);
        if (!ds || adead[i] != &ds->ctl) mm::kfree(adead[i]);
    }
    if (ds) mm::kfree(ds);
    d->hc_data = nullptr;
}

// ---------------------------------------------------------------- root ports
uint32_t portsc(int n) { return PORTSC0 + 4u * (uint32_t)(n - 1); }

int e_root_status(Hcd* hc, int n) {
    Ehci* e = E(hc);
    uint32_t sc = rd(e, portsc(n));
    if (sc & PS_W1C) wr(e, portsc(n), (sc & ~PS_W1C) | (sc & PS_W1C));
    if (sc & PS_OWNER) return 0; // a companion controller drives this port
    return ((sc & PS_CCS) ? ROOT_CONNECTED : 0) | ((sc & PS_CSC) ? ROOT_CHANGED : 0);
}

void to_companion(Ehci* e, int n, const char* why) {
    uint32_t sc = rd(e, portsc(n));
    wr(e, portsc(n), (sc & ~PS_W1C) | PS_OWNER);
    LOG("usb", "%s: port %d: %s device, handed to the companion controller", e->name, n, why);
}

Speed e_root_reset(Hcd* hc, int n) {
    Ehci* e = E(hc);
    uint32_t off = portsc(n);
    uint32_t sc = rd(e, off);
    if (!(sc & PS_CCS) || (sc & PS_OWNER)) return (Speed)0;
    if ((sc & PS_LS) == 1u << 10) { // K state: low speed
        to_companion(e, n, "low-speed");
        return (Speed)0;
    }
    wr(e, off, (sc & ~(PS_W1C | PS_PE)) | PS_PR);
    sched::sleep_ms(50);
    wr(e, off, rd(e, off) & ~(PS_W1C | PS_PR));
    for (int i = 0; i < 20 && (rd(e, off) & PS_PR); i++) arch::udelay(1000);
    sc = rd(e, off);
    wr(e, off, (sc & ~PS_W1C) | (sc & (PS_CSC | PS_PEC))); // acknowledge the changes the reset made
    if (!(sc & PS_PE)) {
        if (sc & PS_CCS) to_companion(e, n, "full-speed");
        return (Speed)0;
    }
    sched::sleep_ms(10);
    return SPEED_HIGH;
}

// ---------------------------------------------------------------- initialisation
void controller_init(const dev::pci::Device* pd) {
    auto* e = (Ehci*)mm::kcalloc(1, sizeof(Ehci));
    if (!e) return;
    kern::ksnprintf(e->name, sizeof e->name, "ehci%d", g_nehci);
    dev::pci::set_power_d0(*pd);
    dev::pci::enable_bus_master(*pd);
    uint64_t base = dev::pci::bar_address(*pd, 0);
    e->cap = (volatile uint8_t*)mm::map_mmio(base, 0x1000);
    uint8_t caplen = e->cap[0];
    uint32_t hcs = arch::mmio_read32(e->cap + 4), hcc = arch::mmio_read32(e->cap + 8);
    if (caplen == 0xFF || hcs == 0xFFFFFFFF) {
        LOG("usb", "%s: registers not readable at %lx", e->name, base);
        mm::kfree(e);
        return;
    }
    e->op = e->cap + caplen;
    e->nports = (int)(hcs & 0xF);
    e->next_addr = 1;
    // BIOS hand-off (USB legacy support extended capability in PCI configuration space)
    for (uint32_t c = (hcc >> 8) & 0xFF, guard = 0; c >= 0x40 && guard < 16; guard++) {
        uint32_t v = dev::pci::read32(*pd, (uint8_t)c);
        if ((v & 0xFF) == 1) {
            dev::pci::write32(pd->bus, pd->slot, pd->func, (uint8_t)c, v | 1u << 24);
            for (int i = 0; i < 1000 && (dev::pci::read32(*pd, (uint8_t)c) & 1u << 16); i++) arch::udelay(1000);
            dev::pci::write32(pd->bus, pd->slot, pd->func, (uint8_t)(c + 4), 0); // SMIs off
        }
        c = (v >> 8) & 0xFF;
    }
    // stop and reset
    wr(e, USBCMD, rd(e, USBCMD) & ~CMD_RS);
    for (int i = 0; i < 100 && !(rd(e, USBSTS) & STS_HALTED); i++) arch::udelay(1000);
    wr(e, USBCMD, CMD_HCRESET);
    for (int i = 0; i < 1000 && (rd(e, USBCMD) & CMD_HCRESET); i++) arch::udelay(1000);
    if (rd(e, USBCMD) & CMD_HCRESET) {
        LOG("usb", "%s: controller reset timed out", e->name);
        mm::kfree(e);
        return;
    }
    // schedules: the frame list, then a page with the two fixed queue heads and the control qTDs
    uint64_t frames_phys;
    auto* frames = (uint32_t*)dma_page(&frames_phys);
    e->mem = (uint8_t*)dma_page(&e->mem_phys);
    e->data = (uint8_t*)dma_page(&e->data_phys);
    if (!frames || !e->mem || !e->data) {
        LOG("usb", "%s: out of DMA memory", e->name);
        return;
    }
    e->head = (Qh*)e->mem;
    e->anchor = (Qh*)(e->mem + 128);
    e->cq = (Qtd*)(e->mem + 256);
    e->setup = e->mem + 512;
    e->head->horiz = phys32(e->head) | LP_QH;
    e->head->chars = 1u << 15 | 2u << 12 | 64u << 16; // H: head of the reclamation list
    e->head->caps = 1u << 30;
    e->head->overlay.next = LP_T;
    e->head->overlay.alt = LP_T;
    e->head->overlay.token = TK_HALTED;
    e->anchor->horiz = LP_T;
    e->anchor->chars = 2u << 12 | 64u << 16;
    e->anchor->caps = 1u << 30; // S-mask 0: never executes
    e->anchor->overlay.next = LP_T;
    e->anchor->overlay.alt = LP_T;
    e->anchor->overlay.token = TK_HALTED;
    for (int i = 0; i < 1024; i++) frames[i] = phys32(e->anchor) | LP_QH;
    if (!pipe_init(&e->def, nullptr, 0, 0, 64, true)) return;
    e->def.qh->horiz = phys32(e->head) | LP_QH;
    e->head->horiz = phys32(e->def.qh) | LP_QH;
    fence();
    if (hcc & 1) wr(e, CTRLDSSEGMENT, 0); // 64-bit capable: all structures are below 4 GiB
    wr(e, USBINTR, 0);                      // polled
    wr(e, PERIODICLISTBASE, (uint32_t)frames_phys);
    wr(e, ASYNCLISTADDR, phys32(e->head));
    wr(e, USBCMD, 8u << 16 | CMD_ASE | CMD_PSE | CMD_RS); // interrupt threshold 8 microframes, 1024-entry list
    for (int i = 0; i < 100 && (rd(e, USBSTS) & STS_HALTED); i++) arch::udelay(1000);
    wr(e, CONFIGFLAG, 1); // route every port to this controller
    arch::udelay(5000);
    if (hcs & (1u << 4)) // port power control
        for (int n = 1; n <= e->nports; n++) wr(e, portsc(n), (rd(e, portsc(n)) & ~PS_W1C) | PS_PP);
    sched::sleep_ms(100); // power-on to power-good, and devices announce themselves
    e->hcd = {e->name, e_address, e_control, e_open_interrupt, e_poll_interrupt, nullptr, e,
              e_open_bulk, e_bulk, e_pipe_endpoint};
    e->hcd.nroot = e->nports;
    e->hcd.root_status = e_root_status;
    e->hcd.root_reset = e_root_reset;
    e->hcd.release = e_release;
    e->hcd.poll_bulk = e_poll_bulk;
    g_ehci[g_nehci++] = e;
    uint32_t ver = arch::mmio_read32(e->cap) >> 16;
    LOG("usb", "%s: EHCI %x.%02x at %02x:%02x.%u (%lx): %d ports%s", e->name, ver >> 8, ver & 0xFF, pd->bus, pd->slot, pd->func, base, e->nports,
        (rd(e, USBSTS) & STS_HALTED) ? " (halted!)" : "");
    register_hcd(&e->hcd);
}

}  // namespace

void ehci_init() {
    for (int i = 0; i < dev::pci::count() && g_nehci < MAX_CONTROLLERS; i++) {
        const dev::pci::Device* pd = dev::pci::get(i);
        if (pd->class_code == 0x0C && pd->subclass == 0x03 && pd->prog_if == 0x20) controller_init(pd);
    }
}

int ehci_count() { return g_nehci; }

} // namespace usb
