// USB enumeration test. The test runner attaches, to UHCI (pc boots) or xHCI (q35 boot):
// a usb-hub on port 1 with a usb-kbd behind it, and a usb-tablet on port 2. usb_hotplug asks the
// runner (USB-HOTPLUG-ADD / -REMOVE) to plug a stick in and pull it out again through QMP;
// usb_ehci_storage reads a stick on an EHCI controller (q35, aarch64-virt AHCI).
#include "core/ktest.h"
#include "drivers/usb/core.h"
#include "drivers/usb.h"
#include "core/time.h"
#include <mos/syscall.h>
#include "drivers/pci.h"
#include "sched/sched.h"
#include "drivers/block.h"
#include "core/log.h"
#include "net/net.h"
#include "mos_common.h"

KTEST("late", usb_hub_and_hid_enumeration) {
    bool uhci = dev::pci::find_class(0x0C, 0x03, 0x00), xhci = dev::pci::find_class(0x0C, 0x03, 0x30);
    if (!uhci && !xhci) {
        kern::kprintf("  no USB controller: skipped\n");
        return true;
    }
    int behind_hub = 0;
    for (int i = 0; i < usb::device_count(); i++) {
        const usb::Device* d = usb::device(i);
        kern::kprintf("  %s: %04x:%04x class %u depth %d port %d route %x\n", d->hc->name, d->vendor, d->product,
                      d->dev_class, d->depth, d->port, d->route);
        if (d->depth == 1 && d->parent && d->parent->hub) behind_hub++;
    }
    KEXPECT(usb::hub_count() >= 1);
    KEXPECT(usb::hid_count() >= 2);
    KEXPECT(usb::device_count() >= 3);
    KEXPECT(behind_hub >= 1); // the keyboard, enumerated through the hub driver
    return true;
}

// The test runner watches the serial log for USB-INPUT-READY and then injects, through QMP,
// a key press 'x' and a tablet movement to x = 20000 (QEMU routes them to the USB keyboard and
// tablet, the most recently activated input handlers).
KTEST("late", usb_hid_reports) {
    if (usb::hid_count() < 2) {
        kern::kprintf("  no USB keyboard/tablet: skipped\n");
        return true;
    }
    uint64_t before = usb::reports_received();
    kern::kprintf("USB-INPUT-READY\n");
    bool key = false, tablet = false;
    for (int i = 0; i < 1000 && !(key && tablet); i++) {
        sched::sleep_ms(10);
        key = usb::last_key() == 'x';
        tablet = usb::last_abs_x() > 19000 && usb::last_abs_x() < 21000;
    }
    kern::kprintf("  reports %lu, last key %u, tablet x %u\n", usb::reports_received() - before, usb::last_key(),
                  usb::last_abs_x());
    KEXPECT(key && tablet);
    return true;
}

// Hot-plug. The test runner watches for USB-HOTPLUG-ADD and plugs in a 16 MiB USB stick
// (usb-storage, MBR-partitioned) through QMP device_add: behind the hub on UHCI and DWC2 (the
// hub's status-change endpoint), on a root port on xHCI. On USB-HOTPLUG-REMOVE it unplugs it
// again (device_del). Controllers with bulk transfers bind mass storage: its first sector
// reads, and fails once the stick is gone.
KTEST("late", usb_hotplug) {
    if (usb::hid_count() < 2) {
        kern::kprintf("  no USB keyboard/tablet: skipped\n");
        return true;
    }
    int devs = usb::device_count(), mscs = usb::msc_count();
    uint32_t removed = usb::hotplug_removed();
    kern::kprintf("USB-HOTPLUG-ADD\n");
    bool added = false;
    for (int i = 0; i < 1000 && !added; i++) { // 10 s
        sched::sleep_ms(10);
        added = usb::device_count() > devs;
    }
    if (!added) {
        kern::kprintf("  nothing was plugged in: skipped\n");
        return true;
    }
    for (int i = 0; i < 300 && usb::msc_count() == mscs; i++) sched::sleep_ms(10); // binding finishes
    const usb::Device* d = usb::device(usb::device_count() - 1);
    kern::kprintf("  added %s: %04x:%04x class %u depth %d port %d\n", d->hc->name, d->vendor, d->product,
                  d->dev_class, d->depth, d->port);
    dev::BlockDevice* bd = nullptr;
    bool bulk = d->hc->open_bulk;
    if (bulk) {
        KEXPECT(usb::msc_count() == mscs + 1);
        char name[16];
        kern::ksnprintf(name, sizeof name, "usb%d", mscs);
        bd = dev::block_find(name);
        KEXPECT(bd);
        static uint8_t sector[512];
        KEXPECT(bd && dev::block_read(bd, 0, 1, sector) == 0 && sector[510] == 0x55 && sector[511] == 0xAA);
    }
    kern::kprintf("USB-HOTPLUG-REMOVE\n");
    bool gone = false;
    for (int i = 0; i < 1000 && !gone; i++) {
        sched::sleep_ms(10);
        gone = usb::device_count() == devs && usb::hotplug_removed() > removed;
    }
    KEXPECT(gone);
    if (bd) {
        static uint8_t sector[512];
        KEXPECT(dev::block_read(bd, 0, 1, sector) != 0);
    }
    KEXPECT(usb::hid_count() >= 2); // the keyboard and tablet are still there
    if (gone) kern::kprintf("USB-HOTPLUG-OK %u attached, %u removed\n", usb::hotplug_attached(), usb::hotplug_removed());
    return true;
}

// EHCI: the test runner gives q35 and the aarch64-virt AHCI boot an EHCI controller with a
// USB stick on its first port.
KTEST("late", usb_ehci_storage) {
    if (!usb::ehci_count()) {
        kern::kprintf("  no EHCI controller: skipped\n");
        return true;
    }
    const usb::Device* stick = nullptr;
    for (int i = 0; i < usb::device_count(); i++) {
        const usb::Device* d = usb::device(i);
        if (d->hc->name[0] == 'e' && d->speed == usb::SPEED_HIGH) stick = d;
    }
    KEXPECT(stick);
    if (!stick) return true;
    dev::BlockDevice* bd = nullptr;
    for (int i = 0; i < dev::block_count() && !bd; i++) {
        dev::BlockDevice* b = dev::block_get(i);
        if (!b->parent && b->name[0] == 'u' && b->name[1] == 's' && b->name[2] == 'b') {
            static uint8_t sector[512];
            if (dev::block_read(b, 0, 1, sector) == 0 && sector[510] == 0x55 && sector[511] == 0xAA &&
                b->sectors == 32768)
                bd = b;
        }
    }
    KEXPECT(bd);
    if (bd) {   // a multi-qTD transfer: 64 KiB in one bulk read
        static uint8_t big[65536];
        KEXPECT(dev::block_read(bd, 0, 128, big) == 0 && big[510] == 0x55);
        kern::kprintf("  %s on %s: %lu sectors\n", bd->name, stick->hc->name, bd->sectors);
    }
    return true;
}

// CDC Ethernet: the test runner gives q35 (xHCI, next to the e1000) and the Raspberry Pi 3
// (DWC2, its only NIC) a QEMU usb-net adapter on a user network of its own. An ARP request
// for the user network's gateway, sent straight out of the adapter, must be answered.
KTEST("late", usb_ecm_network) {
    if (!usb::ecm_count()) {
        kern::kprintf("  no USB network adapter: skipped\n");
        return true;
    }
    usb::EcmStats st;
    void* p = nullptr;
    KEXPECT(usb::ecm_stats(0, &st, &p) && p);
    if (!p) return true;
    auto* nif = (net::NetIf*)p;
    KEXPECT(st.link);
    uint64_t before = st.arp_replies;
    uint8_t f[60] = {};
    memset(f, 0xFF, 6);
    memcpy(f + 6, nif->mac, 6);
    f[12] = 0x08, f[13] = 0x06;                         // ARP
    f[14] = 0, f[15] = 1, f[16] = 0x08, f[17] = 0;      // Ethernet, IPv4
    f[18] = 6, f[19] = 4, f[20] = 0, f[21] = 1;         // request
    memcpy(f + 22, nif->mac, 6);
    const uint8_t me[4] = {10, 0, 2, 15}, gw[4] = {10, 0, 2, 2};
    memcpy(f + 28, me, 4);
    memcpy(f + 38, gw, 4);
    bool answered = false;
    int sent = 0;
    for (int attempt = 0; attempt < 5 && !answered; attempt++) {
        if (nif->transmit(nif, f, sizeof f) == 0) sent++;
        for (int i = 0; i < 100 && !answered; i++) {
            sched::sleep_ms(10);
            usb::ecm_stats(0, &st, &p);
            answered = st.arp_replies > before;
        }
    }
    kern::kprintf("  %s: %d ARP request(s) sent, %lu frame(s) in, %lu out, %lu receive error(s), %lu notification(s)\n",
                  nif->name, sent, st.rx_frames, st.tx_frames, st.rx_errors, st.notifications);
    KEXPECT(sent > 0);
    KEXPECT(answered);
    if (answered) kern::kprintf("USB-ECM-OK %s\n", nif->name);
    return true;
}

// q35 has a QEMU usb-audio device on xHCI whose output goes to a WAV file: one second of a
// 1 kHz tone (left at amplitude 8000, right at half of it) goes out as 1000 isochronous
// packets, paced by the controller at one per millisecond. The runner checks the WAV file.
KTEST("late", usb_audio_output) {
    if (!usb::audio_present()) {
        kern::kprintf("  no USB audio device: skipped\n");
        return true;
    }
    static const int16_t quarter[13] = {0, 1044, 2071, 3061, 4000, 4870, 5657, 6344, 6928, 7391, 7727, 7934, 8000};
    int16_t period[48];   // one period of 1 kHz at 48 kHz
    for (int i = 0; i < 48; i++) {
        int q = i % 24, v = q <= 12 ? quarter[q] : quarter[24 - q];
        period[i] = (int16_t)(i < 24 ? v : -v);
    }
    KEXPECT(usb::audio_open() == 0);
    KEXPECT(usb::audio_open() == -MOS_EBUSY);   // one writer at a time
    usb::AudioStats a, b;
    usb::audio_stats(&a);
    static int16_t buf[4800 * 2];               // 100 ms
    for (int i = 0; i < 4800; i++) buf[i * 2] = period[i % 48], buf[i * 2 + 1] = (int16_t)(period[i % 48] / 2);
    uint64_t t0 = kern::uptime_ms();
    bool ok = true;
    for (int k = 0; k < 10 && ok; k++) ok = usb::audio_write(buf, sizeof buf) == (int64_t)sizeof buf;
    usb::audio_close();
    uint64_t ms = kern::uptime_ms() - t0;
    usb::audio_stats(&b);
    uint64_t packets = b.packets - a.packets, bytes = b.bytes - a.bytes;
    kern::kprintf("  %u Hz, %u channel(s): %lu packet(s), %lu bytes in %lu ms, %lu underrun(s)\n", b.rate,
                  b.channels, packets, bytes, ms, b.underruns - a.underruns);
    KEXPECT(ok);
    if (b.rate == 48000 && b.channels == 2) {
        KEXPECT(bytes == 192000);
        KEXPECT(packets >= 999 && packets <= 1001);
    }
    KEXPECT(ms >= 700);                         // paced by the bus, not sent as fast as possible
    KEXPECT(usb::audio_open() == 0);            // closed again
    usb::audio_close();
    if (ok && ms >= 700) kern::kprintf("USB-AUDIO-OK\n");
    return true;
}
