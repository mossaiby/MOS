// USB enumeration test. The test runner attaches, to UHCI (pc boots) or xHCI (q35 boot):
// a usb-hub on port 1 with a usb-kbd behind it, and a usb-tablet on port 2.
#include "core/ktest.h"
#include "drivers/usb/core.h"
#include "drivers/pci.h"
#include "sched/sched.h"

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
