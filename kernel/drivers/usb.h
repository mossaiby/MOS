// USB host support (UHCI, xHCI, DWC2): HID keyboards, mice and tablets, hubs, mass storage.
#pragma once
namespace usb {
void init();
int device_count();
int hid_count();
} // namespace usb
