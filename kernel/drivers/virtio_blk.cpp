// virtio-blk driver (VirtIO 1.1 section 5.2).
// Up to MAX_SLOTS requests are in flight per disk. Each slot owns a request header, a status
// byte and a fallback bounce buffer; data normally goes straight to the caller's buffer
// (dev::dma_map turns it into scatter-gather descriptors). A large read or write is split
// into 64 KiB requests that are all submitted before the caller waits, and concurrent
// callers share the slots. Completion is signalled by the (shared INTx) interrupt, which
// reaps the used ring; waiters also reap on a 2 ms poll as a fallback.
#include "drivers/virtio.h"
#include "drivers/block.h"
#include "sched/sync.h"
#include "core/log.h"
#include "mm/mm.h"
#include "mos_common.h"
#include <mos/syscall.h>

namespace dev {

using namespace virtio;

enum : uint32_t { T_IN = 0, T_OUT = 1, T_FLUSH = 4 };
constexpr uint64_t F_BLK_SEG_MAX = 1ull << 2, F_BLK_RO = 1ull << 5, F_BLK_FLUSH = 1ull << 9;
constexpr uint32_t CHUNK_SECTORS = 128;                                 // 64 KiB per request
constexpr int MAX_DATA_SEGS = CHUNK_SECTORS * 512 / mm::PAGE_SIZE + 1; // unaligned 64 KiB spans 17 pages
constexpr int MAX_SLOTS = 8;

struct ReqHeader {
    uint32_t type;
    uint32_t reserved;
    uint64_t sector;
};

struct Slot {
    uint64_t hdr_phys;     // [header 16 B | status 1 B]
    uint8_t* hdr;
    uint64_t bounce_phys;  // CHUNK_SECTORS * 512 bytes, used when dma_map fails
    uint8_t* bounce;
    sched::Semaphore done{0};
    volatile bool complete;
    bool bounced;
    void* user_buf;        // read target when bounced
    uint32_t bytes;
};

struct VirtioBlk {
    virtio::Device dev;
    Queue q;
    Slot slots[MAX_SLOTS];
    int nslots;
    kern::Spinlock slot_lock;
    uint32_t free_mask;    // bit i: slots[i] is free
    sched::Semaphore free_slots{0};
    uint32_t seg_max;      // data descriptors per request
    bool flush, readonly;
    volatile bool dead;    // a request timed out: the device was reset, everything fails
    BlockDevice bd;
    uint64_t requests, irqs, zero_copy, bounced;
    int inflight, max_inflight; // under q.lock
};

static VirtioBlk* g_disks[4];
static int g_ndisks;

// Take completed requests off the used ring and wake their owners. Any context.
static void reap(VirtioBlk* d) {
    kern::IrqLockGuard g(d->q.lock);
    void* cookie;
    while (d->q.pop(&cookie, nullptr)) {
        auto* s = (Slot*)cookie;
        d->inflight--;
        s->complete = true;
        s->done.up_from_irq();
    }
}

static void blk_irq(void* ctx) {
    auto* d = (VirtioBlk*)ctx;
    if (d->dev.read_isr() & 1) {
        d->irqs++;
        reap(d);
    }
}

static Slot* try_get_slot(VirtioBlk* d) {
    if (!d->free_slots.try_down()) return nullptr;
    kern::LockGuard g(d->slot_lock);
    if (!d->free_mask) { // only after the disk died (its wake-up has no slot behind it)
        d->free_slots.up();
        return nullptr;
    }
    int i = __builtin_ctz(d->free_mask);
    d->free_mask &= ~(1u << i);
    return &d->slots[i];
}

static void put_slot(VirtioBlk* d, Slot* s) {
    {
        kern::LockGuard g(d->slot_lock);
        d->free_mask |= 1u << (int)(s - d->slots);
    }
    d->free_slots.up();
}

// Block until some slot is free (without taking it).
static void wait_for_slot(VirtioBlk* d) {
    d->free_slots.down();
    d->free_slots.up();
}

// Queue one request on a slot. Returns 0 or a negative error (the slot stays the caller's).
static int submit(VirtioBlk* d, Slot* s, uint32_t type, uint64_t sector, void* buf, uint32_t bytes) {
    auto* hdr = (ReqHeader*)s->hdr;
    hdr->type = type;
    hdr->reserved = 0;
    hdr->sector = sector;
    s->hdr[sizeof(ReqHeader)] = 0xFF;
    s->complete = false;
    s->bytes = bytes;
    s->user_buf = buf;
    s->bounced = false;
    while (s->done.try_down()) {}
    Buf bufs[MAX_DATA_SEGS + 2];
    int n = 0;
    bufs[n++] = {s->hdr_phys, sizeof(ReqHeader), false};
    if (bytes) {
        DmaSeg segs[MAX_DATA_SEGS];
        int ns = dma_map(buf, bytes, segs, (int)d->seg_max);
        if (ns > 0) {
            for (int i = 0; i < ns; i++) bufs[n++] = {segs[i].phys, segs[i].len, type == T_IN};
            d->zero_copy++;
        } else {
            s->bounced = true;
            if (type == T_OUT) memcpy(s->bounce, buf, bytes);
            bufs[n++] = {s->bounce_phys, bytes, type == T_IN};
            d->bounced++;
        }
    }
    bufs[n++] = {s->hdr_phys + sizeof(ReqHeader), 1, true};
    kern::IrqLockGuard g(d->q.lock);
    if (d->q.push(bufs, n, s) < 0) return -MOS_EIO; // not expected: slots * (seg_max + 2) <= ring size
    d->q.kick();
    d->requests++;
    if (++d->inflight > d->max_inflight) d->max_inflight = d->inflight;
    return 0;
}

// Wait for a submitted slot, finish it (copy out a bounced read) and release it.
static int finish(VirtioBlk* d, Slot* s) {
    uint64_t waited = 0;
    for (int spin = 0; !s->complete; spin++) {
        if (spin < 2000) {
            arch::pause();
            if ((spin & 63) == 63) reap(d);
            continue;
        }
        s->done.down_timeout(2); // interrupt, or look at the used ring every 2 ms
        reap(d);
        if (d->dead) return -MOS_EIO; // another request timed out and reset the device
        if (!s->complete && (waited += 2) > 30000) {
            // The device may still write into the caller's buffer, which is freed once we
            // return: reset it so it stops all DMA, and fail the disk from now on.
            {
                kern::IrqLockGuard g(d->q.lock);
                if (!d->dead && !s->complete) {
                    LOG("virtio-blk", "%s: request timed out; disabling the disk", d->bd.name);
                    d->dev.reset();
                    d->dev.fail();
                    d->dead = true;
                }
            }
            d->free_slots.up(); // wake anyone waiting for a slot so they see the disk is dead
            if (s->complete) break;
            return -MOS_EIO; // slots stay reserved: the disk is not used again
        }
    }
    int r = s->hdr[sizeof(ReqHeader)] == 0 ? 0 : -MOS_EIO;
    if (r == 0 && s->bounced && s->user_buf && s->bytes) {
        auto* hdr = (ReqHeader*)s->hdr;
        if (hdr->type == T_IN) memcpy(s->user_buf, s->bounce, s->bytes);
    }
    put_slot(d, s);
    return r;
}

// Split [lba, lba+count) into 64 KiB requests, keep as many in flight as slots allow, then
// wait for all of them. A caller that runs out of slots retires its own oldest request
// first, so no caller sleeps on another while holding slots.
static int transfer(VirtioBlk* d, uint32_t type, uint64_t lba, uint32_t count, uint8_t* buf) {
    Slot* mine[MAX_SLOTS];
    unsigned head = 0, tail = 0; // ring of this caller's outstanding slots
    int r = 0;
    while (count && r == 0) {
        if (d->dead) {
            r = -MOS_EIO;
            break;
        }
        Slot* s = try_get_slot(d);
        if (!s) {
            if (head != tail) r = finish(d, mine[head++ % MAX_SLOTS]);
            else wait_for_slot(d);
            continue;
        }
        uint32_t n = count < CHUNK_SECTORS ? count : CHUNK_SECTORS;
        r = submit(d, s, type, lba, buf, n * 512);
        if (r) {
            put_slot(d, s);
            break;
        }
        mine[tail++ % MAX_SLOTS] = s;
        buf += n * 512;
        lba += n;
        count -= n;
    }
    while (head != tail) {
        int e = finish(d, mine[head++ % MAX_SLOTS]);
        if (!r) r = e;
    }
    return r;
}

static int blk_read(BlockDevice* bd, uint64_t lba, uint32_t count, void* buf) {
    return transfer((VirtioBlk*)bd->priv, T_IN, lba, count, (uint8_t*)buf);
}

static int blk_write(BlockDevice* bd, uint64_t lba, uint32_t count, const void* buf) {
    auto* d = (VirtioBlk*)bd->priv;
    if (d->readonly) return -MOS_EIO;
    int r = transfer(d, T_OUT, lba, count, (uint8_t*)buf);
    if (r || !d->flush) return r;
    // Writes are reported durable: flush the device's volatile cache.
    Slot* s;
    while (!(s = try_get_slot(d))) {
        if (d->dead) return -MOS_EIO;
        wait_for_slot(d);
    }
    r = submit(d, s, T_FLUSH, 0, nullptr, 0);
    if (r) {
        put_slot(d, s);
        return r;
    }
    return finish(d, s);
}

static void probe(const pci::Device* pd) {
    auto* d = new VirtioBlk();
    if (!d || !d->dev.init(pd)) return;
    uint64_t f = d->dev.negotiate(F_BLK_SEG_MAX | F_BLK_RO | F_BLK_FLUSH);
    if (!f || !d->dev.setup_queue(0, 256, d->q)) {
        LOG("virtio-blk", "%02x:%02x.%u: initialisation failed", pd->bus, pd->slot, pd->func);
        d->dev.fail();
        return;
    }
    d->flush = f & F_BLK_FLUSH;
    d->readonly = f & F_BLK_RO;
    // seg_max (device config offset 12) bounds the data descriptors of one request
    d->seg_max = MAX_DATA_SEGS;
    if (f & F_BLK_SEG_MAX) {
        uint32_t m = d->dev.cfg32(12);
        if (m >= 1 && m < d->seg_max) d->seg_max = m;
    }
    // every slot may hold seg_max + 2 descriptors at once
    d->nslots = d->q.size() / (int)(d->seg_max + 2);
    if (d->nslots > MAX_SLOTS) d->nslots = MAX_SLOTS;
    if (d->nslots < 1) d->nslots = 1;
    for (int i = 0; i < d->nslots; i++) {
        Slot& s = d->slots[i];
        s.hdr_phys = mm::alloc_page();
        s.bounce_phys = mm::alloc_pages(CHUNK_SECTORS * 512 / mm::PAGE_SIZE);
        if (!s.hdr_phys || !s.bounce_phys) {
            d->dev.fail();
            return;
        }
        s.hdr = mm::phys_to_virt<uint8_t>(s.hdr_phys);
        s.bounce = mm::phys_to_virt<uint8_t>(s.bounce_phys);
        d->free_mask |= 1u << i;
        d->free_slots.up();
    }
    pci::register_irq(*pd, blk_irq, d);
    d->dev.driver_ok();
    kern::ksnprintf(d->bd.name, sizeof d->bd.name, "vd%c", 'a' + g_ndisks);
    d->bd.sectors = d->dev.cfg64(0); // capacity in 512-byte sectors
    d->bd.read = blk_read;
    d->bd.write = blk_write;
    d->bd.priv = d;
    g_disks[g_ndisks++] = d;
    LOG("virtio-blk", "%s: %02x:%02x.%u irq %u, queue %u, %d slots x %u segments%s%s", d->bd.name, pd->bus,
        pd->slot, pd->func, pd->irq_line, d->q.size(), d->nslots, d->seg_max, d->flush ? ", flush" : "",
        d->readonly ? ", read-only" : "");
    block_register(&d->bd);
}

void virtio_blk_init() {
    for (int i = 0; g_ndisks < 4; i++) {
        const pci::Device* pd = virtio::find(TYPE_BLOCK, i);
        if (!pd) break;
        probe(pd);
    }
}

// Statistics for tests
uint64_t virtio_blk_stats(int i, uint64_t* irqs) {
    if (i < 0 || i >= g_ndisks) return 0;
    if (irqs) *irqs = g_disks[i]->irqs;
    return g_disks[i]->requests;
}

bool virtio_blk_dma_stats(int i, uint64_t* zero_copy, uint64_t* bounced, int* max_inflight, int* slots) {
    if (i < 0 || i >= g_ndisks) return false;
    *zero_copy = g_disks[i]->zero_copy;
    *bounced = g_disks[i]->bounced;
    *max_inflight = g_disks[i]->max_inflight;
    *slots = g_disks[i]->nslots;
    return true;
}

} // namespace dev
