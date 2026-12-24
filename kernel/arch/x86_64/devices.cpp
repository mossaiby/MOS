// x86-64 PC platform devices (the portable drivers probe in drivers/devices.cpp).
#include "arch/arch.h"
#include "drivers/input.h"

namespace arch {

void probe_storage() {}
void probe_late() { input::ps2_init(); }
void probe_network() {}
void devices_shutdown() {}

} // namespace arch
