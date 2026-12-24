// USB core: host-controller-independent device enumeration, the HID class driver
// (boot keyboard, boot mouse, absolute tablet), the hub class driver and mass storage (msc.cpp).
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
    // Bulk endpoints (mass storage); null on controllers without bulk support (UHCI).
    // ep_addr has bit 7 set for IN; burst = SuperSpeed companion bMaxBurst.
    Pipe* (*open_bulk)(Hcd* hc, Device* dev, uint8_t ep_addr, uint16_t maxp, uint8_t burst);
    // One transfer of up to 64 KiB: bytes transferred, -1 error or timeout, -2 endpoint stalled
    // (the controller side is reset; the caller sends CLEAR_FEATURE(ENDPOINT_HALT)).
    int (*bulk)(Hcd* hc, Pipe* p, void* data, uint32_t len, uint32_t timeout_ms);
    uint8_t (*pipe_endpoint)(Pipe* p);  // endpoint address of a pipe (for CLEAR_FEATURE)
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
void dwc2_init();   // AArch64: DesignWare OTG (Raspberry Pi)
int xhci_count();

// Mass storage (bulk-only transport, SCSI transparent command set): called by attach() for
// interfaces of class 8; registers usbN block devices.
bool msc_probe(Device* d, const uint8_t* cfg, int len);
int msc_count();

} // namespace usb
