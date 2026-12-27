// USB host support (UHCI, EHCI, xHCI, DWC2): HID keyboards, mice and tablets, hubs, mass storage,
// CDC Ethernet network adapters.
#pragma once
namespace usb {
void init();
int device_count();
int hid_count();
void ecm_register_boot();   // network adapters found at boot become interfaces (after the built-in NICs)
} // namespace usb
