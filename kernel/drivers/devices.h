// Device probing: the portable drivers (PCI and virtio buses, USB) probe here on every
// platform, and each architecture adds its platform devices through the arch::probe_* hooks.
#pragma once

namespace dev {
void probe_storage();     // disks, before the root file system is mounted
void probe_late();        // input and hot-plug buses, after the root mount
void probe_network();     // network adapters
void devices_shutdown();  // flush and stop controllers before power-off
} // namespace dev
