// VirtIO driver tests; they skip when the machine has no VirtIO devices (IDE/e1000 boots).
#include "core/ktest.h"
#include "drivers/virtio.h"
#include "drivers/block.h"
#include "net/net.h"
#include "mm/mm.h"
#include "mos_common.h"

#include "sched/sched.h"
#include "sched/sync.h"

namespace dev {
uint64_t virtio_blk_stats(int i, uint64_t* irqs);
bool virtio_blk_dma_stats(int i, uint64_t* zero_copy, uint64_t* bounced, int* max_inflight, int* slots);
}

KTEST("late", block_dma_map) {
    dev::DmaSeg segs[8];
    // direct-map memory is one segment
    uint64_t p = mm::alloc_pages(2);
    KEXPECT(p);
    KEXPECT(dev::dma_map(mm::phys_to_virt(p + 100), 6000, segs, 8) == 1);
    KEXPECT(segs[0].phys == p + 100 && segs[0].len == 6000);
    mm::free_pages(p, 2);
    // heap: page-by-page translation, total length preserved, offsets kept
    auto* h = (uint8_t*)mm::kmalloc(5 * 4096);
    KEXPECT(h);
    int n = dev::dma_map(h + 300, 3 * 4096, segs, 8);
    KEXPECT(n >= 1 && n <= 4);
    uint64_t total = 0;
    for (int i = 0; i < n; i++) total += segs[i].len;
    KEXPECT(total == 3 * 4096);
    KEXPECT(segs[0].phys == mm::translate(mm::kernel_space(), (uint64_t)(h + 300)));
    KEXPECT(dev::dma_map(h + 300, 3 * 4096, segs, 0) == -1); // too many segments
    mm::kfree(h);
    // user addresses are not pinned: callers must bounce
    KEXPECT(dev::dma_map((void*)0x400000, 512, segs, 8) == -1);
    return true;
}

bool block_parallel_check(dev::BlockDevice* d); // disk_tests.cpp

KTEST("late", virtio_blk_parallel) {
    dev::BlockDevice* d = dev::block_find("vda");
    if (!d) {
        kern::kprintf("  no virtio disk: skipped\n");
        return true;
    }
    KEXPECT(block_parallel_check(d));
    uint64_t zc = 0, bounced = 0;
    int depth = 0, slots = 0;
    KEXPECT(dev::virtio_blk_dma_stats(0, &zc, &bounced, &depth, &slots));
    kern::kprintf("  vda: %d slots, max %d in flight, %lu zero-copy, %lu bounced\n", slots, depth, zc, bounced);
    KEXPECT(zc > 0);
    KEXPECT(slots > 1 && depth > 1);
    return true;
}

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
