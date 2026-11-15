// virtio-blk driver (VirtIO 1.1 section 5.2).
// One request in flight per disk (serialised by a mutex); data goes through a physically
// contiguous bounce buffer because callers pass kernel heap addresses. Completion is
// signalled by the (shared INTx) interrupt, with polling as a fallback.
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
constexpr uint64_t F_BLK_RO = 1ull << 5, F_BLK_FLUSH = 1ull << 9;
constexpr uint32_t CHUNK_SECTORS = 128;   // 64 KiB per request

struct ReqHeader {
    uint32_t type;
    uint32_t reserved;
    uint64_t sector;
};

struct VirtioBlk {
    virtio::Device dev;
    Queue q;
    sched::Mutex lock;           // one request at a time
    sched::Semaphore done{0};
    uint64_t dma_phys;           // [header 16 B | status 1 B] page, then the data bounce buffer
    uint8_t* dma;
    bool flush, readonly;
    BlockDevice bd;
    uint64_t requests, irqs;
};

static VirtioBlk* g_disks[4];
static int g_ndisks;

static void blk_irq(void* ctx) {
    auto* d = (VirtioBlk*)ctx;
    if (d->dev.read_isr() & 1) {
        d->irqs++;
        d->done.up_from_irq();
    }
}

// Submit one request and wait for completion. Called with d->lock held.
static int do_request(VirtioBlk* d, uint32_t type, uint64_t sector, uint32_t bytes) {
    auto* hdr = (ReqHeader*)d->dma;
    volatile uint8_t* status = d->dma + sizeof(ReqHeader);
    hdr->type = type;
    hdr->reserved = 0;
    hdr->sector = sector;
    *status = 0xFF;
    Buf bufs[3];
    int n = 0;
    bufs[n++] = {d->dma_phys, sizeof(ReqHeader), false};
    if (bytes) bufs[n++] = {d->dma_phys + mm::PAGE_SIZE, bytes, type == T_IN};
    bufs[n++] = {d->dma_phys + sizeof(ReqHeader), 1, true};
    {
        kern::IrqLockGuard g(d->q.lock);
        if (d->q.push(bufs, n, d) < 0) return -MOS_EIO;
        d->q.kick();
    }
    d->requests++;
    uint64_t waited = 0;
    for (int spin = 0;; spin++) {
        {
            kern::IrqLockGuard g(d->q.lock);
            void* cookie;
            if (d->q.pop(&cookie, nullptr)) break;
        }
        if (spin < 2000) {
            arch::pause();
            continue;
        }
        // interrupt (or a 2 ms poll) — then look at the used ring again
        d->done.down_timeout(2);
        if ((waited += 2) > 30000) {
            LOG("virtio-blk", "%s: request timed out", d->bd.name);
            return -MOS_EIO;
        }
    }
    while (d->done.try_down()) {}
    return *status == 0 ? 0 : -MOS_EIO;
}

static int blk_read(BlockDevice* bd, uint64_t lba, uint32_t count, void* buf) {
    auto* d = (VirtioBlk*)bd->priv;
    sched::MutexGuard g(d->lock);
    auto* out = (uint8_t*)buf;
    while (count) {
        uint32_t n = count < CHUNK_SECTORS ? count : CHUNK_SECTORS;
        int r = do_request(d, T_IN, lba, n * 512);
        if (r) return r;
        memcpy(out, d->dma + mm::PAGE_SIZE, n * 512);
        out += n * 512;
        lba += n;
        count -= n;
    }
    return 0;
}

static int blk_write(BlockDevice* bd, uint64_t lba, uint32_t count, const void* buf) {
    auto* d = (VirtioBlk*)bd->priv;
    if (d->readonly) return -MOS_EIO;
    sched::MutexGuard g(d->lock);
    auto* in = (const uint8_t*)buf;
    while (count) {
        uint32_t n = count < CHUNK_SECTORS ? count : CHUNK_SECTORS;
        memcpy(d->dma + mm::PAGE_SIZE, in, n * 512);
        int r = do_request(d, T_OUT, lba, n * 512);
        if (r) return r;
        in += n * 512;
        lba += n;
        count -= n;
    }
    // The block cache is write-through: make writes durable before reporting success.
    if (d->flush) return do_request(d, T_FLUSH, 0, 0);
    return 0;
}

static void probe(const pci::Device* pd) {
    auto* d = new VirtioBlk();
    if (!d || !d->dev.init(pd)) return;
    uint64_t f = d->dev.negotiate(F_BLK_RO | F_BLK_FLUSH);
    if (!f || !d->dev.setup_queue(0, 64, d->q)) {
        LOG("virtio-blk", "%02x:%02x.%u: initialisation failed", pd->bus, pd->slot, pd->func);
        d->dev.fail();
        return;
    }
    d->flush = f & F_BLK_FLUSH;
    d->readonly = f & F_BLK_RO;
    d->dma_phys = mm::alloc_pages(1 + CHUNK_SECTORS * 512 / mm::PAGE_SIZE);
    if (!d->dma_phys) return;
    d->dma = mm::phys_to_virt<uint8_t>(d->dma_phys);
    pci::register_irq(*pd, blk_irq, d);
    d->dev.driver_ok();
    kern::ksnprintf(d->bd.name, sizeof d->bd.name, "vd%c", 'a' + g_ndisks);
    d->bd.sectors = d->dev.cfg64(0); // capacity in 512-byte sectors
    d->bd.read = blk_read;
    d->bd.write = blk_write;
    d->bd.priv = d;
    g_disks[g_ndisks++] = d;
    LOG("virtio-blk", "%s: %02x:%02x.%u irq %u, queue %u%s%s", d->bd.name, pd->bus, pd->slot, pd->func,
        pd->irq_line, d->q.size(), d->flush ? ", flush" : "", d->readonly ? ", read-only" : "");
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

} // namespace dev
