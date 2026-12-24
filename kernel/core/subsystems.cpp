// Initialisation of optional subsystems started after the root file system is mounted.
#include "drivers/devices.h"
#include "ipc/ipc.h"
#include "net/net.h"

namespace kern {
void subsystems_late_init() {
    dev::probe_late();
    ipc::init();
    net::init();
}
} // namespace kern
