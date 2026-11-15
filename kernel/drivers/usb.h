// USB host support (UHCI) for HID keyboards, mice and tablets.
#pragma once
namespace usb {
void init();
int device_count();
int hid_count();
} // namespace usb
