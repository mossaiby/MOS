// Disk driver data-path tests for the IDE (bus-master DMA) and AHCI drivers. Each test skips
// when its disk is absent, so every QEMU configuration runs the same test image.
#include "core/ktest.h"
#include "drivers/block.h"
#include "mm/mm.h"
#include "sched/sched.h"
#include "sched/sync.h"
#include "mos_common.h"
#include "drivers/pci.h"
#include "drivers/usb/core.h"
#include "arch/arch.h"

namespace usb {
bool msc_stats(int i, uint64_t* commands, uint64_t* errors);
}

namespace dev {
uint64_t ata_dma_commands(const char* name);
bool ata_dma_stats(const char* name, uint64_t* zero_copy, uint64_t* bounced);
uint64_t ahci_stats(int disk, uint64_t* irqs);
bool ahci_dma_stats(int disk, uint64_t* zero_copy, uint64_t* bounced, uint64_t* queued, int* max_inflight,
                    int* slots);
bool nvme_stats(int ctrl, uint64_t* commands, uint64_t* irqs, uint64_t* zero_copy, uint64_t* bounced);
}

// Four threads read different 256 KiB regions at once; each result must equal a single-
// threaded read. Also an unaligned kernel-stack buffer (translated page by page) and an
// odd-addressed buffer (drivers that need word-aligned DMA fall back to bouncing).
bool block_parallel_check(dev::BlockDevice* d); // block_tests.cpp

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
    KEXPECT(block_parallel_check(d)); // one command at a time, but callers interleave safely
    uint64_t zc = 0, bounced = 0;
    KEXPECT(dev::ata_dma_stats("hd0", &zc, &bounced));
    kern::kprintf("  hd0: %lu zero-copy, %lu bounced DMA commands\n", zc, bounced);
    // Heap buffers go direct and the odd-addressed read bounces. With RAM above 4 GiB most
    // buffers live there, out of reach of the controller's 32-bit addresses: they bounce too.
    KEXPECT(bounced > 0 && (zc > 0 || mm::max_phys_addr() > 0x100000000ull));
    return true;
}

// Four threads write (each write ends with a cache flush, which takes every command slot)
// into their own part of the gap at once, 16 times each; then each part reads back. Two
// flushes taking slots in turns once deadlocked here.
struct GapWriter {
    dev::BlockDevice* d;
    uint64_t lba;
    uint8_t* buf;
    int result;
};
static sched::Semaphore g_gap_done{0};
static void gap_writer(void* arg) {
    auto* w = (GapWriter*)arg;
    w->result = 0;
    for (int i = 0; i < 16 && !w->result; i++) w->result = dev::block_write(w->d, w->lba, 8, w->buf);
    g_gap_done.up();
}
static bool concurrent_flush_check(dev::BlockDevice* d) {
    constexpr int N = 4;
    constexpr uint32_t BASE = 16100;
    auto* orig = (uint8_t*)mm::kmalloc(N * 4096);
    auto* back = (uint8_t*)mm::kmalloc(4096);
    GapWriter w[N] = {};
    bool ok = orig && back && dev::block_read(d, BASE, 8 * N, orig) == 0;
    for (int i = 0; ok && i < N; i++) {
        w[i] = {d, BASE + 8 * (uint64_t)i, (uint8_t*)mm::kmalloc(4096), -1};
        ok = w[i].buf;
        if (ok) memset(w[i].buf, 0x40 + i, 4096);
    }
    int started = 0;
    for (int i = 0; ok && i < N; i++, started++)
        sched::start(sched::create_kernel_thread("ktest-flush", gap_writer, &w[i]));
    for (int i = 0; i < started; i++) ok = g_gap_done.down_timeout(20000) && ok;
    for (int i = 0; ok && i < N; i++)
        ok = w[i].result == 0 && dev::block_read(d, w[i].lba, 8, back) == 0 && memcmp(back, w[i].buf, 4096) == 0;
    if (!ok) kern::kprintf("  %s: concurrent writes with flushes failed\n", d->name);
    if (orig && started == N) ok = dev::block_write(d, BASE, 8 * N, orig) == 0 && ok;
    for (int i = 0; i < N; i++) mm::kfree(w[i].buf);
    mm::kfree(orig);
    mm::kfree(back);
    return ok;
}

KTEST("late", ahci_io) {
    dev::BlockDevice* d = dev::block_find("sda");
    if (!d) {
        kern::kprintf("  no AHCI disk: skipped\n");
        return true;
    }
    KEXPECT(disk_io_check(d));
    KEXPECT(block_parallel_check(d));
    KEXPECT(concurrent_flush_check(d));
    uint64_t irqs = 0, cmds = dev::ahci_stats(0, &irqs);
    uint64_t zc = 0, bounced = 0, queued = 0;
    int depth = 0, slots = 0;
    KEXPECT(dev::ahci_dma_stats(0, &zc, &bounced, &queued, &depth, &slots));
    kern::kprintf("  sda: %lu commands (%lu NCQ), %lu interrupts, %d slots, max %d in flight, %lu zero-copy, "
                  "%lu bounced\n", cmds, queued, irqs, slots, depth, zc, bounced);
    KEXPECT(irqs > 0);
    KEXPECT(queued > 0 && slots > 1 && depth > 1); // QEMU's ICH9 AHCI and disk support NCQ
    KEXPECT(zc > 0 && bounced > 0);                 // the odd-addressed read bounced
    return true;
}

// USB stick (usb-storage on xHCI, "laptop" boot): the same data-path checks through the
// bulk-only transport, which here also carries the root file system.
KTEST("late", usb_msc_io) {
    dev::BlockDevice* d = dev::block_find("usb0");
    if (!d) {
        kern::kprintf("  no USB disk: skipped\n");
        return true;
    }
    KEXPECT(disk_io_check(d));
    KEXPECT(block_parallel_check(d)); // serialised by the driver, but must stay correct
    uint64_t cmds = 0, errors = 0;
    KEXPECT(usb::msc_stats(0, &cmds, &errors));
    kern::kprintf("  usb0: %lu SCSI commands, %lu transport errors, %d xHCI controller(s)\n", cmds, errors,
                  usb::xhci_count());
    KEXPECT(cmds > 0 && errors == 0);
    return true;
}

// Platform interrupt features: MSI for the AHCI controller on every platform with PCI; on
// x86 (exercised by the "laptop" boot: AMD Zen 3 CPU model, q35, OVMF) also the ACPI PM timer
// and x2APIC when present.
KTEST("late", platform_interrupts_and_timers) {
    const dev::pci::Device* ahci = nullptr;
    for (int i = 0; i < dev::pci::count() && !ahci; i++) {
        const dev::pci::Device* p = dev::pci::get(i);
        if (p->class_code == 0x01 && p->subclass == 0x06 && p->prog_if == 0x01) ahci = p;
    }
    bool msi_cap = ahci && dev::pci::find_capability(*ahci, 0x05);
    kern::kprintf("  MSI vectors %d (AHCI MSI capability %d)\n", dev::pci::msi_count(), msi_cap);
    if (msi_cap) KEXPECT(dev::pci::msi_count() > 0);
    // MSI-X: an NVMe controller that has it (QEMU's has MSI-X only) completes its commands
    // through interrupts on the MSI-X vector, not by polling.
    const dev::pci::Device* nvme = dev::pci::find_class(0x01, 0x08, 0x02);
    int nvme_msix = nvme ? dev::pci::msix_vectors(*nvme) : 0;
    uint64_t cmds = 0, irqs = 0, zc = 0, bounced = 0;
    bool have_nvme = dev::nvme_stats(0, &cmds, &irqs, &zc, &bounced);
    kern::kprintf("  MSI-X functions %d (NVMe table %d entries, %lu commands, %lu interrupts)\n",
                  dev::pci::msix_count(), nvme_msix, cmds, irqs);
    if (nvme_msix && have_nvme) {
        KEXPECT(dev::pci::msix_count() > 0);
        KEXPECT(cmds > 0 && irqs > 0);
    }
#if defined(__x86_64__)
    uint32_t a, b, c, d;
    arch::cpuid(1, 0, a, b, c, d);
    bool x2 = c & (1u << 21);
    kern::kprintf("  PM timer %x, x2APIC %d/%d\n", arch::g_acpi.pm_timer_port, x2, arch::lapic_x2apic());
    KEXPECT(x2 == arch::lapic_x2apic());     // x2APIC whenever the CPU has it
    if (arch::g_acpi.found) KEXPECT(arch::g_acpi.pm_timer_port != 0); // every QEMU machine has one
#endif
    return true;
}
