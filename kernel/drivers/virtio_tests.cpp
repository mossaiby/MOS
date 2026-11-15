// VirtIO driver tests; they skip when the machine has no VirtIO devices (IDE/e1000 boots).
#include "core/ktest.h"
#include "drivers/virtio.h"
#include "drivers/block.h"
#include "net/net.h"
#include "mm/mm.h"
#include "mos_common.h"

namespace dev { uint64_t virtio_blk_stats(int i, uint64_t* irqs); }

KTEST("late", virtio_blk_io) {
    dev::BlockDevice* d = dev::block_find("vda");
    if (!d) {
        kern::kprintf("  no virtio disk: skipped\n");
        return true;
    }
    auto* a = (uint8_t*)mm::kmalloc(256 * 1024);
    auto* b = (uint8_t*)mm::kmalloc(256 * 1024);
    KEXPECT(a && b);
    // MBR signature
    KEXPECT(dev::block_read(d, 0, 1, a) == 0);
    KEXPECT(a[510] == 0x55 && a[511] == 0xAA);
    // one 256 KiB read (several 64 KiB requests) equals 64 single 4 KiB reads
    KEXPECT(dev::block_read(d, 16384, 512, a) == 0);
    for (int i = 0; i < 64; i++) KEXPECT(dev::block_read(d, 16384 + i * 8, 8, b + i * 4096) == 0);
    KEXPECT(memcmp(a, b, 256 * 1024) == 0);
    // write / read back / restore the last sector before the MOSFS partition (unused gap)
    uint8_t* orig = a;
    uint8_t* pat = b;
    KEXPECT(dev::block_read(d, 16383, 1, orig) == 0);
    for (int i = 0; i < 512; i++) pat[i] = (uint8_t)(i * 7 + 3);
    KEXPECT(dev::block_write(d, 16383, 1, pat) == 0);
    memset(pat + 512, 0, 512);
    KEXPECT(dev::block_read(d, 16383, 1, pat + 512) == 0);
    bool same = true;
    for (int i = 0; i < 512; i++) same &= pat[512 + i] == (uint8_t)(i * 7 + 3);
    KEXPECT(same);
    KEXPECT(dev::block_write(d, 16383, 1, orig) == 0);
    uint64_t irqs = 0, reqs = dev::virtio_blk_stats(0, &irqs);
    kern::kprintf("  vda: %lu requests, %lu interrupts\n", reqs, irqs);
    KEXPECT(irqs > 0); // completion interrupts are delivered (not only polling)
    mm::kfree(a);
    mm::kfree(b);
    return true;
}

KTEST("late", virtio_net_present) {
    bool found = false;
    for (int i = 0; i < net::netif_count(); i++) {
        net::NetIf* n = net::netif_get(i);
        if (n->transmit && n->poll && !strncmp(n->name, "eth", 3) && dev::virtio::find(dev::virtio::TYPE_NET)) found = true;
    }
    if (!dev::virtio::find(dev::virtio::TYPE_NET)) {
        kern::kprintf("  no virtio NIC: skipped\n");
        return true;
    }
    KEXPECT(found);
    net::NetIf* n = net::default_if();
    KEXPECT(n && n->up);
    kern::kprintf("  %s: rx %lu tx %lu packets\n", n->name, n->rx_packets, n->tx_packets);
    return true;
}
