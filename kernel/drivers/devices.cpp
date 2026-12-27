// Device probing order, shared by all platforms (see drivers/devices.h).
#include "drivers/devices.h"
#include "arch/arch.h"
#include "drivers/block.h"
#include "drivers/display.h"
#include "gui/fbcon.h"
#include "drivers/pci.h"
#include "drivers/usb.h"
#include "drivers/virtio.h"
#include "net/net.h"

namespace dev {

void probe_storage() {
    pci::enumerate();          // PCI disks must be known before the root mount
    ata_init();
    ahci_init();
    nvme_init();
    virtio_blk_init();
    arch::probe_storage();     // platform disks (Raspberry Pi SD card)
    usb::init();               // USB sticks may carry the root file system
}

void probe_late() {
    pci::enumerate();
    if (display::probe()) gui::fbcon_display_changed();   // a better display driver
    arch::probe_late();        // platform input (PC PS/2)
    virtio_input_init();
    usb::init();
}

void probe_network() {
    net::e1000_init();
    mos_e1000e_init();         // 82574L: Linux e1000e adapted (kernel/drivers/linux/e1000e, GPL-2.0)
    net::virtio_net_init();
    arch::probe_network();     // platform adapters
    usb::ecm_register_boot();  // USB network adapters (CDC Ethernet)
}

void devices_shutdown() {
    nvme_shutdown();
    arch::devices_shutdown();
}

} // namespace dev
