// NVMe (NVM Express) controller driver, written from the NVM Express Base Specification 1.4;
// no Linux code.
//   - every NVMe controller (PCI class 01:08:02) is reset and enabled with one admin queue
//     pair and one I/O queue pair; each active namespace becomes nvme<C>n<N> (nvme0n1, ...)
//   - one transfer at a time per controller (a mutex); a transfer is split into chunks of at
//     most CHUNK bytes, all of them queued at once, so the device sees up to MAX_SLOTS commands
//   - data goes straight to the caller's buffer through PRP entries when its pages allow it
//     (dev::dma_map); a slot's bounce buffer is the fallback
//   - namespaces with 4 KiB logical blocks work too: requests that do not cover whole blocks
//     read (and for writes, modify and write back) the blocks around them
//   - completion: the interrupt (INTx, shared, masked through INTMS until the queue is reaped)
//     wakes the waiting thread; it also polls, so a missing interrupt only costs latency
//   - FLUSH after writes when the controller has a volatile write cache; normal shutdown
//     (CC.SHN) at power-off
#include "drivers/block.h"
#include "drivers/pci.h"
#include "arch/arch.h"
#include "sched/sync.h"
#include "core/log.h"
#include "mm/mm.h"
#include "mos_common.h"
#include <mos/syscall.h>

namespace dev {

enum : uint32_t {
    R_CAP = 0x00, R_VS = 0x08, R_INTMS = 0x0C, R_INTMC = 0x10, R_CC = 0x14, R_CSTS = 0x1C,
    R_AQA = 0x24, R_ASQ = 0x28, R_ACQ = 0x30,
};
enum : uint32_t {
    CC_EN = 1u << 0, CC_SHN_NORMAL = 1u << 14, CC_SHN_MASK = 3u << 14,
    CC_IOSQES = 6u << 16, CC_IOCQES = 4u << 20,   // 64-byte SQ and 16-byte CQ entries
    CSTS_RDY = 1u << 0, CSTS_CFS = 1u << 1, CSTS_SHST_MASK = 3u << 2, CSTS_SHST_DONE = 2u << 2,
};
enum : uint8_t {   // admin opcodes
    ADM_CREATE_SQ = 0x01, ADM_CREATE_CQ = 0x05, ADM_IDENTIFY = 0x06, ADM_SET_FEATURES = 0x09,
};
enum : uint8_t { IO_FLUSH = 0x00, IO_WRITE = 0x01, IO_READ = 0x02 };

struct Sqe {             // submission queue entry, 64 bytes
    uint32_t cdw0;       // opcode [7:0], command id [31:16]
    uint32_t nsid;
    uint64_t rsvd;
    uint64_t mptr;
    uint64_t prp1, prp2;
    uint32_t cdw10, cdw11, cdw12, cdw13, cdw14, cdw15;
};
static_assert(sizeof(Sqe) == 64, "SQ entry");
struct Cqe {             // completion queue entry, 16 bytes
    uint32_t dw0, dw1;
    uint16_t sqhd, sqid;
    uint16_t cid;
    uint16_t status;     // phase tag in bit 0, status field above
};
static_assert(sizeof(Cqe) == 16, "CQ entry");

constexpr uint32_t PAGE = 4096;
constexpr uint32_t ADMIN_DEPTH = 16;
constexpr uint32_t IO_DEPTH = 64;
constexpr int MAX_SLOTS = 16;
constexpr uint32_t CHUNK_MAX = 128 * 1024;          // one PRP list page covers it easily
constexpr int MAX_PAGES = CHUNK_MAX / PAGE + 1;     // an unaligned chunk touches one more page

struct Queue {
    Sqe* sq;
    Cqe* cq;
    uint64_t sq_phys, cq_phys;
    uint32_t depth, sq_tail, cq_head;
    uint16_t phase;
    volatile uint32_t* sq_db;
    volatile uint32_t* cq_db;
};

struct Slot {
    uint64_t* prp_list;  // one page
    uint64_t prp_phys;
    uint8_t* bounce;     // CHUNK_MAX bytes
    uint64_t bounce_phys;
    bool busy, done, bounced, read;
    uint16_t status;
    void* user_buf;
    uint32_t bytes;
};

struct Controller;
struct Namespace {
    Controller* c;
    uint32_t nsid;
    uint32_t lba_shift;  // log2 of the logical block size
    uint64_t blocks;
    BlockDevice bd;
};

struct Controller {
    volatile uint8_t* regs;
    int index;
    uint32_t dstrd;
    uint64_t timeout_ms;
    Queue admin, io;
    Slot slots[MAX_SLOTS];
    uint32_t chunk;      // bytes per command (MDTS permitting)
    bool vwc;            // volatile write cache: FLUSH after writes
    bool irq;
    bool msix;           // MSI-X vector 0 (INTMS/INTMC are not used then)
    sched::Mutex lock;   // one transfer (or admin command) at a time
    sched::Semaphore wake{0};
    uint8_t* rmw;        // CHUNK_MAX bytes for partial-block reads and writes
    uint64_t rmw_phys;
    uint64_t commands, irqs, zero_copy, bounced, errors;
};

static Controller* g_ctrls[8];
static int g_nctrls;

static inline uint32_t rd32(Controller* c, uint32_t r) { return arch::mmio_read32(c->regs + r); }
static inline void wr32(Controller* c, uint32_t r, uint32_t v) { arch::mmio_write32(c->regs + r, v); }
static inline uint64_t rd64(Controller* c, uint32_t r) {
    return rd32(c, r) | (uint64_t)rd32(c, r + 4) << 32;
}
static inline void wr64(Controller* c, uint32_t r, uint64_t v) {
    wr32(c, r, (uint32_t)v);
    wr32(c, r + 4, (uint32_t)(v >> 32));
}

static bool wait_csts(Controller* c, uint32_t mask, uint32_t want) {
    for (uint64_t i = 0; i < c->timeout_ms * 10; i++) {
        uint32_t s = rd32(c, R_CSTS);
        if (s == 0xFFFFFFFF) return false;          // the device is gone
        if ((s & mask) == want) return true;
        arch::udelay(100);
    }
    return false;
}

static bool queue_alloc(Controller* c, Queue& q, int qid, uint32_t depth) {
    q.depth = depth;
    q.sq_phys = mm::alloc_pages((depth * sizeof(Sqe) + PAGE - 1) / PAGE);
    q.cq_phys = mm::alloc_pages((depth * sizeof(Cqe) + PAGE - 1) / PAGE);
    if (!q.sq_phys || !q.cq_phys) return false;
    q.sq = mm::phys_to_virt<Sqe>(q.sq_phys);
    q.cq = mm::phys_to_virt<Cqe>(q.cq_phys);
    q.sq_tail = q.cq_head = 0;
    q.phase = 1;
    uint32_t stride = 4u << c->dstrd;
    q.sq_db = (volatile uint32_t*)(c->regs + 0x1000 + (2 * qid) * stride);
    q.cq_db = (volatile uint32_t*)(c->regs + 0x1000 + (2 * qid + 1) * stride);
    return true;
}

static void push(Controller* c, Queue& q, const Sqe& e) {
    q.sq[q.sq_tail] = e;
    q.sq_tail = (q.sq_tail + 1) % q.depth;
    __atomic_thread_fence(__ATOMIC_SEQ_CST);
    arch::mmio_write32(q.sq_db, q.sq_tail);
    c->commands++;
}

// Take every new completion off the queue. Returns how many there were.
static int reap(Controller* c, Queue& q) {
    int n = 0;
    for (;;) {
        volatile Cqe* e = &q.cq[q.cq_head];
        if ((e->status & 1) != q.phase) break;
        __atomic_thread_fence(__ATOMIC_SEQ_CST);
        uint16_t cid = e->cid, st = (uint16_t)(e->status >> 1);
        if (&q == &c->io && cid < MAX_SLOTS && c->slots[cid].busy) {
            c->slots[cid].status = st;
            c->slots[cid].done = true;
        } else if (&q == &c->admin) {
            c->slots[0].status = st;
            c->slots[0].done = true;
        }
        if (++q.cq_head == q.depth) {
            q.cq_head = 0;
            q.phase ^= 1;
        }
        n++;
    }
    if (n) arch::mmio_write32(q.cq_db, q.cq_head);
    return n;
}

static void nvme_irq(void* ctx) {
    auto* c = (Controller*)ctx;
    // Shared INTx: only claim it when one of our queues has something new.
    volatile Cqe* a = c->io.cq ? &c->io.cq[c->io.cq_head] : nullptr;
    volatile Cqe* b = c->admin.cq ? &c->admin.cq[c->admin.cq_head] : nullptr;
    if (!(a && (a->status & 1) == c->io.phase) && !(b && (b->status & 1) == c->admin.phase)) return;
    if (!c->msix) wr32(c, R_INTMS, 1);   // mask vector 0 until the waiting thread has reaped the queue
    c->irqs++;
    c->wake.up_from_irq();
}

// Wait for `s` to complete. Returns 0, or -MOS_EIO on an error status or a timeout.
static int wait_slot(Controller* c, Queue& q, Slot& s) {
    uint64_t waited = 0;
    for (int spin = 0; !s.done; spin++) {
        if (spin < 4000) {
            arch::pause();
            if ((spin & 31) == 31) reap(c, q);
            continue;
        }
        c->wake.down_timeout(2);
        reap(c, q);
        if (c->irq && !c->msix) wr32(c, R_INTMC, 1);
        if (!s.done && (waited += 2) > c->timeout_ms + 30000) {
            LOG("nvme", "nvme%d: command timed out", c->index);
            c->errors++;
            return -MOS_EIO;   // the slot stays busy: the device may still own its buffers
        }
    }
    if (c->irq && !c->msix) wr32(c, R_INTMC, 1);
    if (s.status) {
        c->errors++;
        LOG("nvme", "nvme%d: command failed, status %03x", c->index, s.status);
        return -MOS_EIO;
    }
    return 0;
}

// Admin command with a single 4 KiB data page (or none). Called with c->lock held, or at init.
static int admin(Controller* c, uint8_t opc, uint32_t nsid, uint64_t prp1, uint32_t cdw10, uint32_t cdw11) {
    Sqe e{};
    e.cdw0 = opc;             // command id 0
    e.nsid = nsid;
    e.prp1 = prp1;
    e.cdw10 = cdw10;
    e.cdw11 = cdw11;
    Slot& s = c->slots[0];
    s.done = false;
    push(c, c->admin, e);
    return wait_slot(c, c->admin, s);
}

// Fill in PRP1/PRP2 for `bytes` at `buf`. False if the buffer's pages cannot be described
// (PRP entries need dword alignment, and every page but the first must start on a page).
static bool build_prps(Slot& s, Sqe& e, const void* buf, uint32_t bytes) {
    DmaSeg segs[MAX_PAGES];
    int ns = dma_map(buf, bytes, segs, MAX_PAGES);
    if (ns <= 0) return false;
    uint64_t pages[MAX_PAGES + 1];
    int np = 0;
    for (int i = 0; i < ns; i++) {
        uint64_t a = segs[i].phys, end = a + segs[i].len;
        if (a & 3) return false;
        if (i > 0 && (a & (PAGE - 1))) return false;
        if (i < ns - 1 && (end & (PAGE - 1))) return false;
        for (uint64_t p = a; p < end; p = (p & ~(uint64_t)(PAGE - 1)) + PAGE) {
            if (np == MAX_PAGES + 1) return false;
            pages[np++] = p;
        }
    }
    e.prp1 = pages[0];
    if (np == 2) e.prp2 = pages[1];
    else if (np > 2) {
        for (int i = 1; i < np; i++) s.prp_list[i - 1] = pages[i];
        e.prp2 = s.prp_phys;
    }
    return true;
}

static void submit_io(Controller* c, int tag, uint8_t opc, uint32_t nsid, uint64_t lba, uint32_t nblocks,
                      void* buf, uint32_t bytes) {
    Slot& s = c->slots[tag];
    Sqe e{};
    e.cdw0 = opc | (uint32_t)tag << 16;
    e.nsid = nsid;
    s.busy = true;
    s.done = false;
    s.bounced = false;
    s.read = opc == IO_READ;
    s.user_buf = buf;
    s.bytes = bytes;
    if (bytes) {
        if (build_prps(s, e, buf, bytes)) c->zero_copy++;
        else {
            s.bounced = true;
            c->bounced++;
            if (!s.read) memcpy(s.bounce, buf, bytes);
            e.prp1 = s.bounce_phys;
            e.prp2 = 0;
            uint32_t np = (bytes + PAGE - 1) / PAGE;
            if (np == 2) e.prp2 = s.bounce_phys + PAGE;
            else if (np > 2) {
                for (uint32_t i = 1; i < np; i++) s.prp_list[i - 1] = s.bounce_phys + (uint64_t)i * PAGE;
                e.prp2 = s.prp_phys;
            }
        }
        e.cdw10 = (uint32_t)lba;
        e.cdw11 = (uint32_t)(lba >> 32);
        e.cdw12 = nblocks - 1;
    }
    push(c, c->io, e);
}

static int finish_io(Controller* c, int tag) {
    Slot& s = c->slots[tag];
    int r = wait_slot(c, c->io, s);
    if (r && !s.done) return r;       // timed out: keep the slot
    if (!r && s.bounced && s.read) memcpy(s.user_buf, s.bounce, s.bytes);
    s.busy = false;
    return r;
}

static int free_tag(Controller* c) {
    for (int i = 0; i < MAX_SLOTS; i++)
        if (!c->slots[i].busy) return i;
    return -1;
}

// Whole logical blocks: queue every chunk, then wait for all of them. Called with c->lock held.
static int transfer(Namespace* n, bool write, uint64_t lba, uint64_t nblocks, uint8_t* buf) {
    Controller* c = n->c;
    uint32_t per = c->chunk >> n->lba_shift;
    int tags[MAX_SLOTS], head = 0, tail = 0, r = 0;
    while (nblocks && !r) {
        int t = free_tag(c);
        if (t < 0) {
            if (head == tail) return -MOS_EIO;    // every slot is stuck after timeouts
            r = finish_io(c, tags[head++ % MAX_SLOTS]);
            continue;
        }
        uint32_t k = nblocks < per ? (uint32_t)nblocks : per;
        uint32_t bytes = k << n->lba_shift;
        submit_io(c, t, write ? IO_WRITE : IO_READ, n->nsid, lba, k, buf, bytes);
        tags[tail++ % MAX_SLOTS] = t;
        buf += bytes;
        lba += k;
        nblocks -= k;
    }
    while (head != tail) {
        int e = finish_io(c, tags[head++ % MAX_SLOTS]);
        if (!r) r = e;
    }
    return r;
}

static int flush(Namespace* n) {
    Controller* c = n->c;
    int t = free_tag(c);
    if (t < 0) return -MOS_EIO;
    submit_io(c, t, IO_FLUSH, n->nsid, 0, 0, nullptr, 0);
    return finish_io(c, t);
}

// The block layer speaks 512-byte sectors. With larger logical blocks the unaligned head and
// tail of a request go through c->rmw.
static int rw(BlockDevice* bd, uint64_t sector, uint32_t count, uint8_t* buf, bool write) {
    auto* n = (Namespace*)bd->priv;
    Controller* c = n->c;
    if (sector + count > bd->sectors) return -MOS_EIO;
    sched::MutexGuard g(c->lock);
    uint32_t spb = 1u << (n->lba_shift - 9);      // sectors per logical block
    int r = 0;
    while (count && !r) {
        uint64_t blk = sector / spb;
        uint32_t off = (uint32_t)(sector % spb);
        if (off == 0 && count >= spb) {           // whole blocks, straight from the caller
            uint64_t k = count / spb;
            r = transfer(n, write, blk, k, buf);
            sector += k * spb;
            count -= (uint32_t)(k * spb);
            buf += k * spb * 512;
            continue;
        }
        uint32_t take = spb - off < count ? spb - off : count;   // part of one block
        r = transfer(n, false, blk, 1, c->rmw);
        if (r) break;
        if (write) {
            memcpy(c->rmw + off * 512, buf, take * 512);
            r = transfer(n, true, blk, 1, c->rmw);
        } else memcpy(buf, c->rmw + off * 512, take * 512);
        sector += take;
        count -= take;
        buf += take * 512;
    }
    if (!r && write && c->vwc) r = flush(n);
    return r;
}

static int nvme_read(BlockDevice* bd, uint64_t lba, uint32_t count, void* out) {
    return rw(bd, lba, count, (uint8_t*)out, false);
}
static int nvme_write(BlockDevice* bd, uint64_t lba, uint32_t count, const void* in) {
    return rw(bd, lba, count, (uint8_t*)in, true);
}

static void add_namespace(Controller* c, uint32_t nsid, const uint8_t* id) {
    uint64_t nsze = *(const uint64_t*)id;
    uint8_t flbas = id[26] & 0x0F;
    uint32_t lbaf = *(const uint32_t*)(id + 128 + 4 * flbas);
    uint32_t ms = lbaf & 0xFFFF, shift = (lbaf >> 16) & 0xFF;
    if (!nsze) return;
    if (ms || shift < 9 || shift > 12) {
        LOG("nvme", "nvme%dn%u: %u-byte blocks with %u bytes of metadata, not supported", c->index, nsid,
            1u << shift, ms);
        return;
    }
    auto* n = new Namespace();
    n->c = c;
    n->nsid = nsid;
    n->lba_shift = shift;
    n->blocks = nsze;
    kern::ksnprintf(n->bd.name, sizeof n->bd.name, "nvme%dn%u", c->index, nsid);
    n->bd.sectors = nsze << (shift - 9);
    n->bd.read = nvme_read;
    n->bd.write = nvme_write;
    n->bd.priv = n;
    LOG("nvme", "%s: %lu MiB, %u-byte blocks", n->bd.name, (unsigned long)(n->bd.sectors >> 11), 1u << shift);
    block_register(&n->bd);
}

static void probe(const pci::Device& pd) {
    uint64_t bar = pci::bar_address(pd, 0);
    if (!bar || (pd.bar[0] & 1)) return;
    if (g_nctrls == (int)(sizeof g_ctrls / sizeof g_ctrls[0])) return;
    pci::set_power_d0(pd);
    pci::enable_bus_master(pd);
    auto* c = new Controller();
    c->index = g_nctrls;
    c->regs = (volatile uint8_t*)mm::map_mmio(bar, 0x2000);
    uint64_t cap = rd64(c, R_CAP);
    uint32_t vs = rd32(c, R_VS);
    c->dstrd = (uint32_t)(cap >> 32) & 0xF;
    c->timeout_ms = ((cap >> 24) & 0xFF) * 500;
    if (c->timeout_ms < 500) c->timeout_ms = 500;
    uint32_t mqes = (uint32_t)(cap & 0xFFFF) + 1, mpsmin = (uint32_t)(cap >> 48) & 0xF;
    if (!(cap & (1ull << 37)) || mpsmin != 0) {
        LOG("nvme", "%02x:%02x.%u: no NVM command set or no 4 KiB pages, ignored", pd.bus, pd.slot, pd.func);
        return;
    }
    if (0x1000 + 4 * (4u << c->dstrd) > 0x2000) c->regs = (volatile uint8_t*)mm::map_mmio(bar, 0x1000 + 4 * (4u << c->dstrd));
    // Reset: clear CC.EN and wait for CSTS.RDY to drop.
    if (rd32(c, R_CC) & CC_EN) wr32(c, R_CC, rd32(c, R_CC) & ~CC_EN);
    if (!wait_csts(c, CSTS_RDY, 0)) {
        LOG("nvme", "nvme%d: controller did not reset", c->index);
        return;
    }
    uint32_t adepth = ADMIN_DEPTH, iodepth = IO_DEPTH < mqes ? IO_DEPTH : mqes;
    if (!queue_alloc(c, c->admin, 0, adepth)) return;
    wr32(c, R_AQA, (adepth - 1) << 16 | (adepth - 1));
    wr64(c, R_ASQ, c->admin.sq_phys);
    wr64(c, R_ACQ, c->admin.cq_phys);
    // MSI-X before the controller is enabled: a completion queue is tied to its vector when it
    // is created (QEMU's controller ignores the vector of a queue created while MSI-X was off).
    c->msix = c->irq = pci::register_msix(pd, nvme_irq, c);
    if (!c->msix) wr32(c, R_INTMS, 0xFFFFFFFF);
    wr32(c, R_CC, CC_IOSQES | CC_IOCQES | CC_EN);   // NVM command set, 4 KiB pages, round robin
    if (!wait_csts(c, CSTS_RDY | CSTS_CFS, CSTS_RDY)) {
        LOG("nvme", "nvme%d: controller did not become ready (csts %08x)", c->index, rd32(c, R_CSTS));
        return;
    }
    for (int i = 0; i < MAX_SLOTS; i++) {
        Slot& s = c->slots[i];
        s.prp_phys = mm::alloc_page();
        s.bounce_phys = mm::alloc_pages(CHUNK_MAX / PAGE);
        if (!s.prp_phys || !s.bounce_phys) return;
        s.prp_list = mm::phys_to_virt<uint64_t>(s.prp_phys);
        s.bounce = mm::phys_to_virt<uint8_t>(s.bounce_phys);
    }
    c->rmw_phys = mm::alloc_pages(1);
    uint64_t idp = mm::alloc_page();
    if (!c->rmw_phys || !idp) return;
    c->rmw = mm::phys_to_virt<uint8_t>(c->rmw_phys);
    auto* id = mm::phys_to_virt<uint8_t>(idp);
    if (admin(c, ADM_IDENTIFY, 0, idp, 1, 0)) {    // CNS 1: the controller
        LOG("nvme", "nvme%d: IDENTIFY failed", c->index);
        return;
    }
    char model[41];
    memcpy(model, id + 24, 40);
    model[40] = 0;
    for (int k = 39; k >= 0 && (model[k] == ' ' || !model[k]); k--) model[k] = 0;
    uint8_t mdts = id[77];
    uint32_t nn = *(uint32_t*)(id + 516);
    c->vwc = id[525] & 1;
    c->chunk = CHUNK_MAX;
    if (mdts && mdts < 6 && (PAGE << mdts) < c->chunk) c->chunk = PAGE << mdts;
    // I/O queue pair 1: completion queue first, interrupt vector 0.
    if (!queue_alloc(c, c->io, 1, iodepth) ||
        admin(c, ADM_CREATE_CQ, 0, c->io.cq_phys, (iodepth - 1) << 16 | 1, 1u << 1 | 1) ||
        admin(c, ADM_CREATE_SQ, 0, c->io.sq_phys, (iodepth - 1) << 16 | 1, 1u << 16 | 1)) {
        LOG("nvme", "nvme%d: creating the I/O queues failed", c->index);
        return;
    }
    g_ctrls[g_nctrls++] = c;
    if (!c->msix) {
        c->irq = pci::register_irq_msi(pd, nvme_irq, c);   // MSI, else INTx
        if (c->irq) wr32(c, R_INTMC, 1);
    }
    LOG("nvme", "nvme%d: %02x:%02x.%u %04x:%04x '%s', NVMe %u.%u, %u namespace(s), queue depth %u, %u KiB per "
        "command%s%s", c->index, pd.bus, pd.slot, pd.func, pd.vendor, pd.device, model, vs >> 16, (vs >> 8) & 0xFF,
        nn, iodepth, c->chunk >> 10, c->vwc ? ", write cache" : "", c->irq ? "" : ", polling");
    // Active namespaces (CNS 2, NVMe 1.1 and later), else 1..NN.
    uint32_t list[64];
    int count = 0;
    if (vs >= 0x10100 && !admin(c, ADM_IDENTIFY, 0, idp, 2, 0)) {
        for (int k = 0; k < 64 && ((uint32_t*)id)[k]; k++) list[count++] = ((uint32_t*)id)[k];
    } else {
        for (uint32_t k = 1; k <= nn && count < 64; k++) list[count++] = k;
    }
    for (int k = 0; k < count; k++) {
        memset(id, 0, PAGE);
        if (!admin(c, ADM_IDENTIFY, list[k], idp, 0, 0)) add_namespace(c, list[k], id);
    }
    mm::free_page(idp);
}

void nvme_init() {
    for (int i = 0; i < pci::count(); i++) {
        const pci::Device* d = pci::get(i);
        if (d->class_code == 0x01 && d->subclass == 0x08 && d->prog_if == 0x02) probe(*d);
    }
}

// Normal shutdown: the controller finishes its writes and marks the media clean.
void nvme_shutdown() {
    for (int i = 0; i < g_nctrls; i++) {
        Controller* c = g_ctrls[i];
        if (!c->lock.try_lock()) continue;         // a transfer is stuck: leave it alone
        wr32(c, R_CC, (rd32(c, R_CC) & ~CC_SHN_MASK) | CC_SHN_NORMAL);
        bool ok = wait_csts(c, CSTS_SHST_MASK, CSTS_SHST_DONE);
        LOG("nvme", "nvme%d: %s", c->index, ok ? "shut down" : "shutdown timed out");
    }
}

bool nvme_stats(int ctrl, uint64_t* commands, uint64_t* irqs, uint64_t* zero_copy, uint64_t* bounced) {
    if (ctrl < 0 || ctrl >= g_nctrls) return false;
    Controller* c = g_ctrls[ctrl];
    *commands = c->commands;
    *irqs = c->irqs;
    *zero_copy = c->zero_copy;
    *bounced = c->bounced;
    return true;
}

} // namespace dev
