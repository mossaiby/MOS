// Initialisation of optional subsystems started after the root file system is mounted.
#include "drivers/input.h"
#include "drivers/pci.h"
#include "ipc/ipc.h"
#include "net/net.h"
#include "drivers/usb.h"

namespace kern {
void subsystems_late_init() {
    dev::pci::enumerate();
    input::ps2_init();
    usb::init();
    ipc::init();
    net::init();
}
} // namespace kern
