// VirtIO 1.x over the modern PCI transport (virtio-v1.1 spec, section 4.1) or the
// virtio-mmio version 2 transport (section 4.2, AArch64 device-tree machines), and split
// virtqueues. Used by the virtio-blk and virtio-net drivers.
//
// Interrupts: PCI devices use one MSI-X vector for every queue and configuration changes when
// they have the capability (read_isr() then reports both causes), else legacy INTx shared via
// dev::pci::register_irq, acknowledged by reading the ISR register. MMIO devices have
// their own interrupt line; read_isr() reads and acknowledges InterruptStatus. Drivers also poll.
#pragma once
#include <stdint.h>
#include <stddef.h>
#include "core/spinlock.h"
#define MOS_VIRTIO_PCI 1
#include "drivers/pci.h"

namespace dev::virtio {

// Device status bits
enum : uint8_t { ST_ACK = 1, ST_DRIVER = 2, ST_DRIVER_OK = 4, ST_FEATURES_OK = 8, ST_FAILED = 128 };
// Transport feature bits
constexpr uint64_t F_VERSION_1 = 1ull << 32;

// Split virtqueue layout
enum : uint16_t { DESC_NEXT = 1, DESC_WRITE = 2 };
struct Desc {
    uint64_t addr;
    uint32_t len;
    uint16_t flags;
    uint16_t next;
};
struct Avail {
    uint16_t flags;
    uint16_t idx;
    uint16_t ring[];
};
struct UsedElem {
    uint32_t id;
    uint32_t len;
};
struct Used {
    uint16_t flags;
    uint16_t idx;
    UsedElem ring[];
};

// One buffer of a request: physical address, length, device-writable?
struct Buf {
    uint64_t phys;
    uint32_t len;
    bool device_writes;
};

class Device;

class Queue {
public:
    // Chain `n` buffers into one request. Returns the head descriptor id, or -1 if the
    // ring has fewer than n free descriptors. The cookie is returned by pop().
    int push(const Buf* bufs, int n, void* cookie);
    void kick();                                   // notify the device (after push)
    // Take one completed request; false if none. len = bytes written by the device.
    bool pop(void** cookie, uint32_t* len);
    bool has_used() const;
    uint16_t size() const { return m_size; }
    uint16_t free_count() const { return m_free; }
    int next_head() const { return m_free ? m_free_head : -1; } // id push() will use next
    kern::IrqSpinlock lock;                        // callers serialise push/pop with this

private:
    friend class Device;
    uint16_t m_index = 0, m_size = 0, m_free = 0, m_free_head = 0, m_last_used = 0;
    volatile Desc* m_desc = nullptr;
    volatile Avail* m_avail = nullptr;
    volatile Used* m_used = nullptr;
    volatile uint8_t* m_notify = nullptr;
    bool m_notify32 = false;                       // MMIO QueueNotify takes 32-bit writes
    void** m_cookie = nullptr;
};

// A discovered virtio device, whichever transport it sits on.
struct Handle {
    enum Kind : uint8_t { PCI, MMIO } kind;
    uint16_t type;                                 // TYPE_NET, TYPE_BLOCK...
    const pci::Device* pci;                        // PCI
    uint64_t mmio_phys;                            // MMIO: register window
    int irq;                                       // MMIO: interrupt number
};

using IrqHandler = void (*)(void* ctx);

class Device {
public:
    // Locate the transport registers, reset the device and acknowledge it.
    bool init(const Handle* h);
    // Offer `wanted` & device features (F_VERSION_1 is required). Returns the accepted set,
    // or 0 if the device rejected the negotiation.
    uint64_t negotiate(uint64_t wanted);
    // Allocate and enable virtqueue `index` with at most `max_size` entries.
    bool setup_queue(uint16_t index, uint16_t max_size, Queue& q);
    // Interrupt handler: MSI-X (PCI, all queues set up so far) or the INTx/MMIO line.
    bool register_irq(IrqHandler fn, void* ctx);
    bool msix() const { return m_msix; }
    void driver_ok();
    void fail();
    void reset();                                  // stop the device: no more DMA after it returns
    uint8_t read_isr();                            // reading acknowledges the interrupt
    uint16_t num_queues() const;
    // Device-specific configuration space
    uint8_t cfg8(uint32_t off) const { return m_device[off]; }
    void cfg_write8(uint32_t off, uint8_t v) { m_device[off] = v; }
    void cfg_write32(uint32_t off, uint32_t v) { *(volatile uint32_t*)(m_device + off) = v; }
    uint16_t cfg16(uint32_t off) const { return *(volatile uint16_t*)(m_device + off); }
    uint32_t cfg32(uint32_t off) const { return *(volatile uint32_t*)(m_device + off); }
    uint64_t cfg64(uint32_t off) const;
    const Handle* handle() const { return m_handle; }

private:
    bool init_pci(const pci::Device* pd);
    bool init_mmio(uint64_t phys);
    bool mmio() const { return m_mmio != nullptr; }
    uint8_t status() const;
    void set_status(uint8_t st);
    const Handle* m_handle = nullptr;
    volatile uint8_t* m_mmio = nullptr;            // MMIO transport: the whole register window
    volatile uint8_t* m_common = nullptr;
    volatile uint8_t* m_isr = nullptr;
    volatile uint8_t* m_device = nullptr;
    volatile uint8_t* m_notify = nullptr;
    uint32_t m_notify_mult = 0;
    uint64_t m_queue_mask = 0;                     // queues set up (MSI-X vectors to assign)
    bool m_msix = false;
};

// PCI ids: transitional devices use 0x1000 + (type - 1) style ids, modern ones 0x1040 + type.
constexpr uint16_t VENDOR = 0x1AF4;
constexpr uint16_t TYPE_NET = 1, TYPE_BLOCK = 2;
// n-th device implementing type `type` (PCI functions first, then virtio-mmio windows).
const Handle* find(uint16_t type, int n = 0);
bool register_irq(const Handle* h, IrqHandler fn, void* ctx);
// "00:04.0 irq 11" or "mmio a003e00 irq 79", for log lines
void describe(const Handle* h, char* buf, size_t len);

} // namespace dev::virtio

namespace dev {
void virtio_input_init(); // virtio keyboard / mouse / tablet -> input layer
void virtio_blk_init();   // registers vda, vdb, ... with the block layer
}
