// USB enumeration test (the test runner attaches a usb-kbd and a usb-tablet to a UHCI controller).
#include "core/ktest.h"
#include "drivers/usb.h"
#include "drivers/pci.h"

KTEST("late", usb_uhci_hid_enumeration) {
    if (!dev::pci::find_class(0x0C, 0x03, 0x00)) {
        kern::kprintf("  no UHCI controller: skipped\n");
        return true;
    }
    KEXPECT(usb::device_count() >= 2);
    KEXPECT(usb::hid_count() >= 2);
    return true;
}
