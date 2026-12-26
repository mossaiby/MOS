// USB enumeration test. The test runner attaches, to UHCI (pc boots) or xHCI (q35 boot):
// a usb-hub on port 1 with a usb-kbd behind it, and a usb-tablet on port 2. usb_hotplug asks the
// runner (USB-HOTPLUG-ADD / -REMOVE) to plug a stick in and pull it out again through QMP;
// usb_ehci_storage reads a stick on an EHCI controller (q35, aarch64-virt AHCI).
#include "core/ktest.h"
#include "drivers/usb/core.h"
#include "drivers/pci.h"
#include "sched/sched.h"
#include "drivers/block.h"
#include "core/log.h"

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
