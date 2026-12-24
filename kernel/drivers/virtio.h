// VirtIO 1.x over the modern PCI transport (virtio-v1.1 spec, sections 2 and 4.1) and
// split virtqueues. Used by the virtio-blk and virtio-net drivers.
//
// Interrupts: MSI-X is left disabled, so devices raise legacy INTx (shared via
// dev::pci::register_irq); reading the ISR register acknowledges them. Drivers also poll.
#pragma once
#include <stdint.h>
#include <stddef.h>
#include "drivers/pci.h"
#include "core/spinlock.h"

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
    volatile uint16_t* m_notify = nullptr;
    void** m_cookie = nullptr;
};

class Device {
public:
    // Locate the transport capabilities, reset the device and acknowledge it.
    bool init(const pci::Device* pd);
    // Offer `wanted` & device features (F_VERSION_1 is required). Returns the accepted set,
    // or 0 if the device rejected the negotiation.
    uint64_t negotiate(uint64_t wanted);
    // Allocate and enable virtqueue `index` with at most `max_size` entries.
    bool setup_queue(uint16_t index, uint16_t max_size, Queue& q);
    void driver_ok();
    void fail();
    void reset();                                  // stop the device: no more DMA after it returns
    uint8_t read_isr();                            // reading acknowledges the interrupt
    uint16_t num_queues() const;
    // Device-specific configuration space
    uint8_t cfg8(uint32_t off) const { return m_device[off]; }
    uint16_t cfg16(uint32_t off) const { return *(volatile uint16_t*)(m_device + off); }
    uint32_t cfg32(uint32_t off) const { return *(volatile uint32_t*)(m_device + off); }
    uint64_t cfg64(uint32_t off) const;
    const pci::Device* pci() const { return m_pci; }

private:
    const pci::Device* m_pci = nullptr;
    volatile uint8_t* m_common = nullptr;
    volatile uint8_t* m_isr = nullptr;
    volatile uint8_t* m_device = nullptr;
    volatile uint8_t* m_notify = nullptr;
    uint32_t m_notify_mult = 0;
};

// PCI ids: transitional devices use 0x1000 + (type - 1) style ids, modern ones 0x1040 + type.
constexpr uint16_t VENDOR = 0x1AF4;
constexpr uint16_t TYPE_NET = 1, TYPE_BLOCK = 2;
// n-th PCI function implementing device type `type` (transitional or modern id).
const pci::Device* find(uint16_t type, int n = 0);

} // namespace dev::virtio

namespace dev {
void virtio_blk_init();   // registers vda, vdb, ... with the block layer
}
