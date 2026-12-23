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
#include "arch/x86_64/acpi.h"
#include "arch/x86_64/apic.h"
#include "arch/x86_64/cpu.h"

namespace usb {
bool msc_stats(int i, uint64_t* commands, uint64_t* errors);
}

namespace dev {
uint64_t ata_dma_commands(const char* name);
bool ata_dma_stats(const char* name, uint64_t* zero_copy, uint64_t* bounced);
uint64_t ahci_stats(int disk, uint64_t* irqs);
bool ahci_dma_stats(int disk, uint64_t* zero_copy, uint64_t* bounced, uint64_t* queued, int* max_inflight,
                    int* slots);
}

// Four threads read different 256 KiB regions at once; each result must equal a single-
// threaded read. Also an unaligned kernel-stack buffer (translated page by page) and an
// odd-addressed buffer (drivers that need word-aligned DMA fall back to bouncing).
struct ParReader {
    dev::BlockDevice* d;
    uint64_t lba;
    uint8_t* buf;
    int result;
};
static sched::Semaphore g_par_done{0};
static void par_reader(void* arg) {
    auto* r = (ParReader*)arg;
    r->result = dev::block_read(r->d, r->lba, 512, r->buf);
    g_par_done.up();
}

bool block_parallel_check(dev::BlockDevice* d) {
    constexpr int N = 4;
    constexpr size_t SZ = 256 * 1024;
    ParReader rd[N];
    auto* ref = (uint8_t*)mm::kmalloc(SZ + 1);
    bool ok = ref;
    for (int i = 0; i < N; i++) {
        rd[i] = {d, 16384 + (uint64_t)i * 512, (uint8_t*)mm::kmalloc(SZ), -1};
        ok = ok && rd[i].buf;
    }
    if (!ok) return false;
    for (int i = 0; i < N; i++) sched::start(sched::create_kernel_thread("ktest-blk", par_reader, &rd[i]));
    for (int i = 0; i < N; i++) ok = g_par_done.down_timeout(20000) && ok;
    for (int i = 0; i < N; i++) {
        ok = ok && rd[i].result == 0 && dev::block_read(d, rd[i].lba, 512, ref) == 0 && memcmp(ref, rd[i].buf, SZ) == 0;
        mm::kfree(rd[i].buf);
    }
    if (!ok) kern::kprintf("  %s: parallel reads differ\n", d->name);
    uint8_t stackbuf[1024 + 8];
    bool sok = dev::block_read(d, 0, 2, stackbuf + 6) == 0 && stackbuf[6 + 510] == 0x55 && stackbuf[6 + 511] == 0xAA;
    bool ook = dev::block_read(d, 0, 1, ref + 1) == 0 && ref[1 + 510] == 0x55 && ref[1 + 511] == 0xAA;
    if (!sok || !ook) kern::kprintf("  %s: stack %d odd %d\n", d->name, sok, ook);
    mm::kfree(ref);
    return ok && sok && ook;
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
    KEXPECT(block_parallel_check(d)); // one command at a time, but callers interleave safely
    uint64_t zc = 0, bounced = 0;
    KEXPECT(dev::ata_dma_stats("hd0", &zc, &bounced));
    kern::kprintf("  hd0: %lu zero-copy, %lu bounced DMA commands\n", zc, bounced);
    // Heap buffers go direct and the odd-addressed read bounces. With RAM above 4 GiB most
    // buffers live there, out of reach of the controller's 32-bit addresses: they bounce too.
    KEXPECT(bounced > 0 && (zc > 0 || mm::max_phys_addr() > 0x100000000ull));
    return true;
}

KTEST("late", ahci_io) {
    dev::BlockDevice* d = dev::block_find("sda");
    if (!d) {
        kern::kprintf("  no AHCI disk: skipped\n");
        return true;
    }
    KEXPECT(disk_io_check(d));
    KEXPECT(block_parallel_check(d));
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

// Platform features a real ACPI machine needs (exercised by the "laptop" boot: AMD Zen 3 CPU
// model, q35, OVMF): MSI for the AHCI controller, the ACPI PM timer, and x2APIC when present.
KTEST("late", platform_interrupts_and_timers) {
    const dev::pci::Device* ahci = nullptr;
    for (int i = 0; i < dev::pci::count() && !ahci; i++) {
        const dev::pci::Device* p = dev::pci::get(i);
        if (p->class_code == 0x01 && p->subclass == 0x06 && p->prog_if == 0x01) ahci = p;
    }
    bool msi_cap = ahci && dev::pci::find_capability(*ahci, 0x05);
    uint32_t a, b, c, d;
    arch::cpuid(1, 0, a, b, c, d);
    bool x2 = c & (1u << 21);
    kern::kprintf("  MSI vectors %d (AHCI MSI capability %d), PM timer %x, x2APIC %d/%d\n", dev::pci::msi_count(),
                  msi_cap, arch::g_acpi.pm_timer_port, x2, arch::lapic_x2apic());
    if (msi_cap) KEXPECT(dev::pci::msi_count() > 0);
    KEXPECT(x2 == arch::lapic_x2apic());     // x2APIC whenever the CPU has it
    if (arch::g_acpi.found) KEXPECT(arch::g_acpi.pm_timer_port != 0); // every QEMU machine has one
    return true;
}
