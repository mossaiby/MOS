// USB core: host-controller-independent device enumeration, the HID class driver
// (boot keyboard, boot mouse, absolute tablet) and the hub class driver.
// Host controller drivers (uhci.cpp, xhci.cpp) implement Hcd and report root-port
// devices with attach(); hubs found on any controller are enumerated the same way.
// Hot-plug is not supported: devices are enumerated once, at initialisation.
#pragma once
#include <stdint.h>
#include <stddef.h>

namespace usb {

enum Speed : uint8_t { SPEED_LOW = 1, SPEED_FULL = 2, SPEED_HIGH = 3, SPEED_SUPER = 4 };

struct Hcd;

struct Device {
    Hcd* hc;
    Device* parent;        // hub, or nullptr on a root port
    int root_port;         // 1-based root port the device (or its hub chain) hangs off
    int port;              // 1-based port on the parent (root port if parent == nullptr)
    uint32_t route;        // xHCI route string (4 bits per hub tier)
    int depth;             // 0 = root port
    Speed speed;
    uint8_t maxp0;         // endpoint 0 max packet
    uint8_t address;       // UHCI address / xHCI slot id
    uint16_t vendor, product;
    uint8_t dev_class;
    bool hub;
    int nports;            // hubs
    void* hc_data;         // controller private state
};

struct Pipe;               // controller-specific interrupt-IN pipe

struct Hcd {
    const char* name;
    // Address a new device (controller-specific: SET_ADDRESS or xHCI Enable Slot + Address
    // Device). On success dev->address and dev->maxp0 are valid.
    int (*address)(Hcd* hc, Device* dev);
    // Control transfer on endpoint 0. Returns the data-stage byte count, or -1.
    int (*control)(Hcd* hc, Device* dev, const uint8_t setup[8], void* data, uint16_t len);
    // Interrupt-IN endpoint for HID reports: open once, then poll (non-blocking).
    Pipe* (*open_interrupt)(Hcd* hc, Device* dev, uint8_t ep, uint16_t maxp, uint8_t interval);
    int (*poll_interrupt)(Hcd* hc, Pipe* p, uint8_t* buf, int cap); // report length, 0 none, -1 error
    // A device turned out to be a hub with n ports (xHCI updates the slot context).
    void (*hub_configured)(Hcd* hc, Device* hub);
    void* priv;
};

// Called by controller drivers for each connected root port, and by the hub driver for
// each connected hub port. Allocates the Device, addresses and configures it, binds class drivers.
Device* attach(Hcd* hc, Device* parent, int port, Speed speed);
void start_polling();      // HID report thread (after all controllers are initialised)

// statistics (tests)
int device_count();
int hid_count();
int hub_count();
uint64_t reports_received();
uint32_t last_key();       // last key pressed on a USB keyboard
uint32_t last_abs_x();     // last tablet x position (0..32767)
const Device* device(int i);

void uhci_init();
void xhci_init();

} // namespace usb
