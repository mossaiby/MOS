// x86-64 PC devices: which drivers probe, and when (see arch/arch.h).
#include "arch/arch.h"
#include "drivers/block.h"
#include "drivers/input.h"
#include "drivers/pci.h"
#include "drivers/usb.h"
#include "drivers/virtio.h"
#include "net/net.h"

namespace arch {

void probe_storage() {
    dev::pci::enumerate();     // PCI disks must be known before the root mount
    dev::ata_init();
    dev::ahci_init();
    dev::nvme_init();
    dev::virtio_blk_init();
    usb::init();               // USB sticks may carry the root file system
}

void probe_late() {
    dev::pci::enumerate();
    input::ps2_init();
    dev::virtio_input_init();
    usb::init();
}

void probe_network() {
    net::e1000_init();
    mos_e1000e_init(); // 82574L: Linux e1000e adapted (kernel/drivers/linux/e1000e, GPL-2.0)
    net::virtio_net_init();
}

void devices_shutdown() { dev::nvme_shutdown(); }

} // namespace arch
