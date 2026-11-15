// Initialisation of optional subsystems started after the root file system is mounted.
#include "drivers/input.h"
#include "drivers/pci.h"
#include "gui/gui.h"
#include "net/net.h"

namespace kern {
void subsystems_late_init() {
    dev::pci::enumerate();
    input::ps2_init();
    gui::init();
    net::init();
}
} // namespace kern
