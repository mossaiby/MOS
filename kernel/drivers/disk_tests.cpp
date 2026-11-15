// Disk driver data-path tests for the IDE (bus-master DMA) and AHCI drivers. Each test skips
// when its disk is absent, so every QEMU configuration runs the same test image.
#include "core/ktest.h"
#include "drivers/block.h"
#include "mm/mm.h"
#include "mos_common.h"

namespace dev {
uint64_t ata_dma_commands(const char* name);
uint64_t ahci_stats(int disk, uint64_t* irqs);
}

// MBR signature; a 256 KiB read (several 64 KiB commands) equals 64 separate 4 KiB reads;
// unaligned multi-chunk write/read-back of the unused gap before the MOSFS partition
// (LBA 16000..16383, past the kernel), restored afterwards.
static bool disk_io_check(dev::BlockDevice* d) {
    constexpr uint32_t GAP = 16100, GAPN = 283; // 141.5 KiB: three commands, odd sizes
    auto* a = (uint8_t*)mm::kmalloc(256 * 1024);
    auto* b = (uint8_t*)mm::kmalloc(256 * 1024);
    auto* orig = (uint8_t*)mm::kmalloc(GAPN * 512);
    bool ok = a && b && orig;
    ok = ok && dev::block_read(d, 0, 1, a) == 0 && a[510] == 0x55 && a[511] == 0xAA;
    ok = ok && dev::block_read(d, 16384, 512, a) == 0;
    for (int i = 0; ok && i < 64; i++) ok = dev::block_read(d, 16384 + i * 8, 8, b + i * 4096) == 0;
    ok = ok && memcmp(a, b, 256 * 1024) == 0;
    if (!ok) kern::kprintf("  %s: read checks failed\n", d->name);
    bool wok = ok && dev::block_read(d, GAP, GAPN, orig) == 0;
    if (wok) {
        for (uint32_t i = 0; i < GAPN * 512; i++) a[i] = (uint8_t)(i * 13 + (i >> 9));
        wok = dev::block_write(d, GAP, GAPN, a) == 0;
        memset(b, 0, GAPN * 512);
        wok = wok && dev::block_read(d, GAP, GAPN, b) == 0 && memcmp(a, b, GAPN * 512) == 0;
        wok = dev::block_write(d, GAP, GAPN, orig) == 0 && wok;
        if (!wok) kern::kprintf("  %s: write/read-back failed\n", d->name);
    }
    mm::kfree(a);
    mm::kfree(b);
    mm::kfree(orig);
    return ok && wok;
}

KTEST("late", ata_dma_io) {
    dev::BlockDevice* d = dev::block_find("hd0");
    if (!d) {
        kern::kprintf("  no IDE disk: skipped\n");
        return true;
    }
    uint64_t before = dev::ata_dma_commands("hd0");
    KEXPECT(disk_io_check(d));
    uint64_t after = dev::ata_dma_commands("hd0");
    kern::kprintf("  hd0: %lu DMA commands in total, %lu in this test\n", after, after - before);
    KEXPECT(after > before); // the QEMU PIIX controller supports bus-master DMA
    return true;
}

KTEST("late", ahci_io) {
    dev::BlockDevice* d = dev::block_find("sda");
    if (!d) {
        kern::kprintf("  no AHCI disk: skipped\n");
        return true;
    }
    KEXPECT(disk_io_check(d));
    uint64_t irqs = 0, cmds = dev::ahci_stats(0, &irqs);
    kern::kprintf("  sda: %lu commands, %lu interrupts\n", cmds, irqs);
    KEXPECT(irqs > 0);
    return true;
}
