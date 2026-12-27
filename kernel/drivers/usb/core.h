// USB core: host-controller-independent device enumeration, the HID class driver
// (boot keyboard, boot mouse, absolute tablet), the hub class driver and mass storage (msc.cpp).
// Host controller drivers (uhci.cpp, ehci.cpp, xhci.cpp, dwc2.cpp) implement Hcd and hand it to
// register_hcd(), which enumerates the connected root ports; hubs found on any controller are
// enumerated the same way. Hot-plug: a kernel thread polls the root ports' connect-change bits
// and reads each hub's status-change endpoint; a new device is reset and attached, and a
// removed one is detached with everything behind it (its HID reports stop, its mass-storage
// I/O fails, the controller frees its slot and pipes).
#pragma once
#include <stdint.h>
#include <stddef.h>

namespace usb {

enum Speed : uint8_t { SPEED_LOW = 1, SPEED_FULL = 2, SPEED_HIGH = 3, SPEED_SUPER = 4 };

struct Hcd;
struct Pipe;               // controller-specific interrupt or bulk pipe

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
    Pipe* status_pipe;     // hubs: interrupt-IN status-change endpoint (hot-plug)
};

// root_status() flags
enum : int { ROOT_CONNECTED = 1, ROOT_CHANGED = 2 };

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
    // Root ports (1..nroot), for initial enumeration and hot-plug.
    int nroot;
    int (*root_status)(Hcd* hc, int port);   // ROOT_* flags; acknowledges the connect change
    Speed (*root_reset)(Hcd* hc, int port);  // reset and enable a connected port: its speed, or 0
    // A device is gone: free its pipes and controller state (no transfers are running on them).
    void (*release)(Hcd* hc, Device* dev);
    // Bulk-IN without blocking the controller (network adapters): the first call queues a
    // transfer of up to BULK_POLL_MAX bytes, later calls return what it received (>0), 0 while
    // nothing arrived, -1 on error or -2 on a stall; a finished transfer is queued again.
    // Null on controllers without it.
    int (*poll_bulk)(Hcd* hc, Pipe* p, uint8_t* buf, int cap);
    // Isochronous OUT endpoints (audio); null on controllers without them. iso_queue copies one
    // packet of up to maxp bytes for the next free service interval: 0, or -1 when ISO_QUEUE_MAX
    // packets are waiting. iso_pending: packets queued and not yet sent (or dropped as late).
    Pipe* (*open_iso)(Hcd* hc, Device* dev, uint8_t ep_addr, uint16_t maxp, uint8_t interval);
    int (*iso_queue)(Hcd* hc, Pipe* p, const void* data, uint16_t len);
    int (*iso_pending)(Hcd* hc, Pipe* p);
};
constexpr int ISO_QUEUE_MAX = 64;
constexpr int BULK_POLL_MAX = 2048;   // an Ethernet frame (1514 bytes) and its CDC framing

// Called by controller drivers for each connected root port, and by the hub driver for
// each connected hub port. Allocates the Device, addresses and configures it, binds class drivers.
Device* attach(Hcd* hc, Device* parent, int port, Speed speed);
// A controller is ready: remember it for hot-plug and attach the devices on its root ports.
void register_hcd(Hcd* hc);
void start_polling();      // HID report and hot-plug threads (after all controllers are initialised)

// statistics (tests)
int device_count();
int hid_count();
int hub_count();
uint64_t reports_received();
uint32_t last_key();       // last key pressed on a USB keyboard
uint32_t last_abs_x();     // last tablet x position (0..32767)
const Device* device(int i);
uint32_t hotplug_attached(); // devices attached after start-up
uint32_t hotplug_removed();  // devices detached

void uhci_init();
void ehci_init();
void xhci_init();
void dwc2_init();   // AArch64: DesignWare OTG (Raspberry Pi)
int xhci_count();
int ehci_count();

// Mass storage (bulk-only transport, SCSI transparent command set): called by attach() for
// interfaces of class 8; registers usbN block devices.
bool msc_probe(Device* d, const uint8_t* cfg, int len);
void msc_detach(Device* d);  // the device is gone: its block devices fail all I/O from now on
int msc_count();

// USB network adapters: CDC Ethernet (ECM) communications interfaces, called by attach().
bool ecm_supported(const uint8_t* cfg, int len);   // the configuration has one
bool ecm_probe(Device* d, const uint8_t* cfg, int len);
void ecm_detach(Device* d);   // the adapter is gone: its interface goes down for good
int ecm_count();
bool uac_probe(Device* d, const uint8_t* cfg, int len);   // USB Audio Class 1 output (/dev/dsp)
void uac_detach(Device* d);
struct EcmStats { uint64_t rx_frames, tx_frames, rx_errors, notifications, arp_replies; bool link; };
bool ecm_stats(int i, EcmStats* out, void** nif);

} // namespace usb
