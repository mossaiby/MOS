// ATA/IDE disk driver (LBA28/LBA48) for the legacy channels at 0x1F0/0x3F6 and 0x170/0x376, or
// a PCI IDE controller's native-mode channels (BAR0/1 and BAR2/3: machines without ISA ports).
// Transfers use bus-master DMA (SFF-8038i / PIIX BMIDE registers in BAR4 of the IDE
// controller) when the controller and drive support it, otherwise PIO. Interrupts are
// disabled at the device (nIEN): PIO polls BSY/DRQ, DMA polls the bus-master active bit.
#include "drivers/block.h"
#include "drivers/pci.h"
#include "sched/sched.h"
#include "arch/arch.h"
#include "sched/sync.h"
#include "core/log.h"
#include "mm/mm.h"
#include "mos_common.h"
#include <mos/syscall.h>

namespace dev {

struct AtaChannel {
    uint16_t io, ctrl;
    sched::Mutex lock;
    uint16_t bm;            // bus-master register block (0: no DMA)
    uint32_t* prdt;         // one PRD entry (physical region descriptor)
    uint64_t prdt_phys;
    uint8_t* buf;           // 64 KiB DMA bounce buffer (below 4 GiB, no 64 KiB crossing)
    uint64_t buf_phys;
};

struct AtaDrive {
    AtaChannel* ch;
    bool slave;
    bool lba48;
    bool dma;
    BlockDevice bd;
    uint64_t dma_cmds, zero_copy, bounced;
};

bool ata_force_pio = false;   // debugging aid: set before ata_init

static AtaChannel g_channels[2] = {{0x1F0, 0x3F6, {}, 0, nullptr, 0, nullptr, 0},
                                   {0x170, 0x376, {}, 0, nullptr, 0, nullptr, 0}};

enum : uint8_t { BM_CMD = 0, BM_STATUS = 2, BM_PRDT = 4 };
enum : uint8_t { BMC_START = 1, BMC_READ = 8, BMS_ACTIVE = 1, BMS_ERR = 2, BMS_IRQ = 4 };

enum : uint8_t { ST_ERR = 0x01, ST_DRQ = 0x08, ST_DF = 0x20, ST_BSY = 0x80 };

static void delay400(AtaChannel* c) {
    for (int i = 0; i < 4; i++) arch::inb(c->ctrl);
}

static int wait_not_busy(AtaChannel* c) {
    for (uint32_t i = 0; i < 10000000; i++) {
        uint8_t s = arch::inb(c->io + 7);
        if (!(s & ST_BSY)) return s;
        arch::pause();
    }
    return -1;
}

static int wait_drq(AtaChannel* c) {
    for (uint32_t i = 0; i < 10000000; i++) {
        uint8_t s = arch::inb(c->io + 7);
        if (s & (ST_ERR | ST_DF)) return -MOS_EIO;
        if (!(s & ST_BSY) && (s & ST_DRQ)) return 0;
        arch::pause();
    }
    return -MOS_EIO;
}

static void setup(AtaDrive* d, uint64_t lba, uint32_t count) {
    AtaChannel* c = d->ch;
    if (d->lba48) {
        arch::outb(c->io + 6, 0x40 | (d->slave ? 0x10 : 0));
        delay400(c);
        arch::outb(c->io + 2, (count >> 8) & 0xFF);
        arch::outb(c->io + 3, (lba >> 24) & 0xFF);
        arch::outb(c->io + 4, (lba >> 32) & 0xFF);
        arch::outb(c->io + 5, (lba >> 40) & 0xFF);
        arch::outb(c->io + 2, count & 0xFF);
        arch::outb(c->io + 3, lba & 0xFF);
        arch::outb(c->io + 4, (lba >> 8) & 0xFF);
        arch::outb(c->io + 5, (lba >> 16) & 0xFF);
    } else {
        arch::outb(c->io + 6, 0xE0 | (d->slave ? 0x10 : 0) | ((lba >> 24) & 0x0F));
        delay400(c);
        arch::outb(c->io + 2, count & 0xFF);
        arch::outb(c->io + 3, lba & 0xFF);
        arch::outb(c->io + 4, (lba >> 8) & 0xFF);
        arch::outb(c->io + 5, (lba >> 16) & 0xFF);
    }
}

static constexpr uint32_t MAX_PER_CMD = 128;

// Describe `data` with PRD entries: below 4 GiB, even addresses and lengths, no entry
// crossing a 64 KiB boundary. Returns false if the buffer does not qualify (bounce instead).
static bool build_prdt(AtaChannel* c, const void* data, uint32_t bytes) {
    DmaSeg segs[MAX_PER_CMD * 512 / mm::PAGE_SIZE + 1];
    int ns = dma_map(data, bytes, segs, (int)(sizeof segs / sizeof segs[0]));
    if (ns <= 0) return false;
    int e = 0;
    for (int i = 0; i < ns; i++) {
        uint64_t pa = segs[i].phys, left = segs[i].len;
        if ((pa & 1) || (left & 1) || pa + left > 0x100000000ull) return false;
        while (left) {
            uint64_t room = 0x10000 - (pa & 0xFFFF);
            uint64_t n = left < room ? left : room;
            if (e == 256) return false; // half the PRD page; never reached for 64 KiB
            c->prdt[e * 2] = (uint32_t)pa;
            c->prdt[e * 2 + 1] = (uint32_t)(n & 0xFFFF); // 0 = 64 KiB
            e++;
            pa += n;
            left -= n;
        }
    }
    c->prdt[(e - 1) * 2 + 1] |= 0x80000000u; // end of table
    return true;
}

// One DMA command of n <= 128 sectors, straight into `data` when it qualifies for DMA,
// otherwise through the bounce buffer. Channel lock held.
static int dma_xfer(AtaDrive* d, uint64_t lba, uint32_t n, bool write, void* data) {
    AtaChannel* c = d->ch;
    if (wait_not_busy(c) < 0) return -MOS_EIO;
    bool direct = build_prdt(c, data, n * 512);
    if (direct) {
        d->zero_copy++;
    } else {
        d->bounced++;
        if (write) memcpy(c->buf, data, n * 512);
        c->prdt[0] = (uint32_t)c->buf_phys;
        c->prdt[1] = ((n * 512) & 0xFFFF) | 0x80000000u; // byte count (0 = 64 KiB), end of table
    }
    arch::outb(c->bm + BM_CMD, 0);
    arch::outl(c->bm + BM_PRDT, (uint32_t)c->prdt_phys);
    arch::outb(c->bm + BM_STATUS, arch::inb(c->bm + BM_STATUS) | BMS_ERR | BMS_IRQ); // write-1-to-clear
    arch::outb(c->bm + BM_CMD, write ? 0 : BMC_READ);
    setup(d, lba, n);
    if (d->lba48) arch::outb(c->io + 7, write ? 0x35 : 0x25);   // WRITE/READ DMA EXT
    else arch::outb(c->io + 7, write ? 0xCA : 0xC8);            // WRITE/READ DMA
    __atomic_thread_fence(__ATOMIC_SEQ_CST);
    arch::outb(c->bm + BM_CMD, (write ? 0 : BMC_READ) | BMC_START);
    d->dma_cmds++;
    int r = 0;
    for (uint64_t spin = 0;; spin++) {
        uint8_t bs = arch::inb(c->bm + BM_STATUS);
        uint8_t st = arch::inb(c->io + 7);
        if (bs & BMS_ERR) { r = -MOS_EIO; break; }
        if (st & (ST_ERR | ST_DF)) { r = -MOS_EIO; break; }
        if (!(bs & BMS_ACTIVE) && !(st & ST_BSY)) break;
        if (spin > 50000000) { r = -MOS_EIO; break; }
        if (spin < 4000) arch::pause();
        else sched::yield();
    }
    arch::outb(c->bm + BM_CMD, 0);
    arch::outb(c->bm + BM_STATUS, arch::inb(c->bm + BM_STATUS) | BMS_ERR | BMS_IRQ);
    if (r) LOG("ata", "%s: DMA %s at %lu failed", d->bd.name, write ? "write" : "read", lba);
    else if (!direct && !write) memcpy(data, c->buf, n * 512);
    return r;
}

static int ata_read(BlockDevice* bd, uint64_t lba, uint32_t count, void* buf) {
    auto* d = (AtaDrive*)bd->priv;
    sched::MutexGuard g(d->ch->lock);
    if (d->dma) {
        auto* o = (uint8_t*)buf;
        while (count) {
            uint32_t n = count > MAX_PER_CMD ? MAX_PER_CMD : count;
            int r = dma_xfer(d, lba, n, false, o);
            if (r) return r;
            o += n * 512;
            lba += n;
            count -= n;
        }
        return 0;
    }
    uint16_t* p = (uint16_t*)buf;
    while (count) {
        uint32_t n = count > MAX_PER_CMD ? MAX_PER_CMD : count;
        if (wait_not_busy(d->ch) < 0) return -MOS_EIO;
        setup(d, lba, n);
        arch::outb(d->ch->io + 7, d->lba48 ? 0x24 : 0x20);
        for (uint32_t s = 0; s < n; s++) {
            delay400(d->ch);
            if (wait_drq(d->ch)) return -MOS_EIO;
            arch::insw(d->ch->io, p, 256);
            p += 256;
        }
        lba += n;
        count -= n;
    }
    return 0;
}

static int ata_write(BlockDevice* bd, uint64_t lba, uint32_t count, const void* buf) {
    auto* d = (AtaDrive*)bd->priv;
    sched::MutexGuard g(d->ch->lock);
    const uint16_t* p = (const uint16_t*)buf;
    while (d->dma && count) {
        uint32_t n = count > MAX_PER_CMD ? MAX_PER_CMD : count;
        int r = dma_xfer(d, lba, n, true, (void*)p);
        if (r) return r;
        p += n * 256;
        lba += n;
        count -= n;
    }
    while (count) {
        uint32_t n = count > MAX_PER_CMD ? MAX_PER_CMD : count;
        if (wait_not_busy(d->ch) < 0) return -MOS_EIO;
        setup(d, lba, n);
        arch::outb(d->ch->io + 7, d->lba48 ? 0x34 : 0x30);
        for (uint32_t s = 0; s < n; s++) {
            delay400(d->ch);
            if (wait_drq(d->ch)) return -MOS_EIO;
            for (int w = 0; w < 256; w++) arch::outw(d->ch->io, *p++);
        }
        lba += n;
        count -= n;
    }
    arch::outb(d->ch->io + 7, d->lba48 ? 0xEA : 0xE7); // cache flush
    if (wait_not_busy(d->ch) < 0) return -MOS_EIO;
    return 0;
}

static void probe(int chi, bool slave, int index) {
    AtaChannel* c = &g_channels[chi];
    if (arch::inb(c->io + 7) == 0xFF) return; // floating bus: no channel
    arch::outb(c->ctrl, 0x02);                // nIEN: no interrupts, we poll
    arch::outb(c->io + 6, 0xA0 | (slave ? 0x10 : 0));
    delay400(c);
    arch::outb(c->io + 2, 0);
    arch::outb(c->io + 3, 0);
    arch::outb(c->io + 4, 0);
    arch::outb(c->io + 5, 0);
    arch::outb(c->io + 7, 0xEC); // IDENTIFY
    if (arch::inb(c->io + 7) == 0) return;
    if (wait_not_busy(c) < 0) return;
    if (arch::inb(c->io + 4) || arch::inb(c->io + 5)) return; // ATAPI/SATA signature
    if (wait_drq(c)) return;
    uint16_t id[256];
    for (int i = 0; i < 256; i++) id[i] = arch::inw(c->io);
    auto* d = (AtaDrive*)mm::kcalloc(1, sizeof(AtaDrive));
    if (!d) return;
    d->ch = c;
    d->slave = slave;
    d->lba48 = id[83] & (1 << 10);
    d->dma = c->bm && (id[49] & (1 << 8)) && !ata_force_pio;
    uint64_t sectors = d->lba48 ? (*(uint64_t*)&id[100]) : (*(uint32_t*)&id[60]);
    char model[41];
    for (int i = 0; i < 20; i++) {
        model[i * 2] = (char)(id[27 + i] >> 8);
        model[i * 2 + 1] = (char)(id[27 + i] & 0xFF);
    }
    model[40] = 0;
    for (int i = 39; i >= 0 && model[i] == ' '; i--) model[i] = 0;
    kern::ksnprintf(d->bd.name, sizeof d->bd.name, "hd%d", index);
    d->bd.sectors = sectors;
    d->bd.read = ata_read;
    d->bd.write = ata_write;
    d->bd.priv = d;
    LOG("ata", "%s: '%s' %s, LBA%d, %s", d->bd.name, model, slave ? "slave" : "master", d->lba48 ? 48 : 28,
        d->dma ? "bus-master DMA" : "PIO");
    block_register(&d->bd);
}

// Bus-master IDE: the PCI IDE controller (class 01.01, prog-if bit 7) has its BMIDE I/O
// block in BAR4: 8 ports for the primary channel, then 8 for the secondary.
static void setup_bus_master() {
    const pci::Device* pd = nullptr;
    for (int i = 0; i < pci::count() && !pd; i++) {
        const pci::Device* d = pci::get(i);
        if (d->class_code == 0x01 && d->subclass == 0x01 && (d->prog_if & 0x80)) pd = d;
    }
    if (!pd || !(pd->bar[4] & 1)) return;
    uint16_t base = (uint16_t)pci::bar_address(*pd, 4);
    if (!base) return;
    pci::write16(*pd, 0x04, pci::read16(*pd, 0x04) | 0x0005); // I/O space + bus master
    for (int ch = 0; ch < 2; ch++) {
        AtaChannel* c = &g_channels[ch];
        // PRD table and buffer must be below 4 GiB; a PRD region must not cross 64 KiB
        uint64_t prdt = mm::alloc_pages_low(1), buf = mm::alloc_pages_low(32); // 128 KiB holds an aligned 64 KiB
        if (!prdt || !buf || prdt >= 0x100000000ull || buf + 0x20000 > 0x100000000ull) return;
        uint64_t aligned = (buf + 0xFFFF) & ~0xFFFFull;
        c->prdt_phys = prdt;
        c->prdt = mm::phys_to_virt<uint32_t>(prdt);
        c->buf_phys = aligned;
        c->buf = mm::phys_to_virt<uint8_t>(aligned);
        c->bm = (uint16_t)(base + ch * 8);
    }
    LOG("ata", "bus-master IDE at %02x:%02x.%u, ports 0x%x", pd->bus, pd->slot, pd->func, base);
}

void ata_init() {
    // Only probe the legacy ports when there is an IDE controller: on machines without one
    // the ports may float to values that look like a busy drive.
    const pci::Device* ide = nullptr;
    for (int i = 0; i < pci::count() && !ide; i++) {
        const pci::Device* p = pci::get(i);
        if (p->class_code == 0x01 && p->subclass == 0x01) ide = p;
    }
    if (!ide) {
        LOG("ata", "no IDE controller");
        return;
    }
    // prog-if bits 0 and 2: primary / secondary channel in native mode, decoded at its BARs
    for (int ch = 0; ch < 2; ch++) {
        uint32_t cmd = ide->bar[ch * 2], ctl = ide->bar[ch * 2 + 1];
        if (!(ide->prog_if & (1u << (ch * 2))) || !(cmd & 1) || !(ctl & 1)) continue;
        g_channels[ch].io = (uint16_t)(cmd & ~3u);
        g_channels[ch].ctrl = (uint16_t)((ctl & ~3u) + 2);
        LOG("ata", "channel %d in native mode at 0x%x/0x%x", ch, g_channels[ch].io, g_channels[ch].ctrl);
    }
    setup_bus_master();
    int idx = 0;
    for (int ch = 0; ch < 2; ch++)
        for (int s = 0; s < 2; s++) {
            int before = block_count();
            probe(ch, s == 1, idx);
            if (block_count() != before) idx++;
        }
}

uint64_t ata_dma_commands(const char* name) {
    BlockDevice* b = block_find(name);
    if (!b || b->read != ata_read) return 0;
    return ((AtaDrive*)b->priv)->dma_cmds;
}

bool ata_dma_stats(const char* name, uint64_t* zero_copy, uint64_t* bounced) {
    BlockDevice* b = block_find(name);
    if (!b || b->read != ata_read) return false;
    *zero_copy = ((AtaDrive*)b->priv)->zero_copy;
    *bounced = ((AtaDrive*)b->priv)->bounced;
    return true;
}

} // namespace dev
