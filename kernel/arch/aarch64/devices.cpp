// Device discovery on AArch64 boards: devices come from the device tree, not PCI.
#include "arch/arch.h"
#include "arch/aarch64/fdt.h"
#include "arch/aarch64/platform.h"
#include "core/log.h"
#include "drivers/block.h"
#include "drivers/usb.h"
#include "drivers/virtio.h"
#include "net/net.h"

namespace arch {

// "virtio,mmio" nodes (QEMU virt: 32 windows of 0x200 bytes at 0x0a000000, most empty).
bool virtio_mmio_window(int i, uint64_t* phys, int* irq) {
    fdt::Node n;
    for (int k = 0;; k++) {
        if (!fdt::find_compatible("virtio,mmio", k, &n)) return false;
        if (!fdt::okay(n)) continue;
        if (i-- > 0) continue;
        uint64_t size;
        if (!fdt::reg(n, 0, phys, &size)) return false;
        *irq = dt_irq(n, 0);
        return true;
    }
}

void probe_storage() {
    dev::virtio_blk_init();
    sdhci_init();   // Raspberry Pi SD card (no-op elsewhere)
    usb::init();    // Raspberry Pi DWC2: USB sticks may carry the root file system
}
void probe_late() {
    dev::virtio_input_init();
    usb::init();
}
void probe_network() { net::virtio_net_init(); }
void devices_shutdown() {}

} // namespace arch
