// ATA/IDE disk driver, PIO mode with polling (LBA28/LBA48).
// Hardware: legacy channels at 0x1F0/0x3F6 and 0x170/0x376 (QEMU PIIX IDE).
// Interrupts are disabled at the device (nIEN); transfers poll BSY/DRQ.
// Planned: bus-master DMA through the PIIX BMIDE registers.
#include "drivers/block.h"
#include "arch/x86_64/cpu.h"
#include "sched/sync.h"
#include "core/log.h"
#include "mm/mm.h"
#include "mos_common.h"
#include <mos/syscall.h>

namespace dev {

struct AtaChannel {
    uint16_t io, ctrl;
    sched::Mutex lock;
};

struct AtaDrive {
    AtaChannel* ch;
    bool slave;
    bool lba48;
    BlockDevice bd;
};

static AtaChannel g_channels[2] = {{0x1F0, 0x3F6, {}}, {0x170, 0x376, {}}};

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

static int ata_read(BlockDevice* bd, uint64_t lba, uint32_t count, void* buf) {
    auto* d = (AtaDrive*)bd->priv;
    sched::MutexGuard g(d->ch->lock);
    uint16_t* p = (uint16_t*)buf;
    while (count) {
        uint32_t n = count > MAX_PER_CMD ? MAX_PER_CMD : count;
        if (wait_not_busy(d->ch) < 0) return -MOS_EIO;
        setup(d, lba, n);
        arch::outb(d->ch->io + 7, d->lba48 ? 0x24 : 0x20);
        for (uint32_t s = 0; s < n; s++) {
            delay400(d->ch);
            if (wait_drq(d->ch)) return -MOS_EIO;
            uint64_t words = 256;
            asm volatile("rep insw" : "+D"(p), "+c"(words) : "d"(d->ch->io) : "memory");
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
    d->ch = c;
    d->slave = slave;
    d->lba48 = id[83] & (1 << 10);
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
    LOG("ata", "%s: '%s' %s, LBA%d", d->bd.name, model, slave ? "slave" : "master", d->lba48 ? 48 : 28);
    block_register(&d->bd);
}

void ata_init() {
    int idx = 0;
    for (int ch = 0; ch < 2; ch++)
        for (int s = 0; s < 2; s++) {
            int before = block_count();
            probe(ch, s == 1, idx);
            if (block_count() != before) idx++;
        }
}

} // namespace dev
