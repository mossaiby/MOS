// Initialisation of optional subsystems started after the root file system is mounted.
#include "drivers/input.h"
#include "gui/gui.h"

namespace kern {
void subsystems_late_init() {
    input::ps2_init();
    gui::init();
}
} // namespace kern
