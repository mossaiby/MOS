// VirtIO modern PCI transport and split virtqueues (written from the OASIS VirtIO 1.1
// specification; no Linux code).
#include "drivers/virtio.h"
#include "core/log.h"
#include "mm/mm.h"
#include "mos_common.h"

namespace dev::virtio {

// virtio_pci_common_cfg offsets
enum : uint32_t {
    C_DFSELECT = 0, C_DF = 4, C_GFSELECT = 8, C_GF = 12, C_MSIX = 16, C_NUMQ = 18, C_STATUS = 20,
    C_GEN = 21, C_QSELECT = 22, C_QSIZE = 24, C_QMSIX = 26, C_QENABLE = 28, C_QNOTIFY_OFF = 30,
    C_QDESC = 32, C_QDRIVER = 40, C_QDEVICE = 48,
};
enum : uint8_t { CAP_COMMON = 1, CAP_NOTIFY = 2, CAP_ISR = 3, CAP_DEVICE = 4 };
constexpr uint16_t NO_VECTOR = 0xFFFF;

template <typename T>
static inline T rd(volatile uint8_t* base, uint32_t off) { return *(volatile T*)(base + off); }
template <typename T>
static inline void wr(volatile uint8_t* base, uint32_t off, T v) { *(volatile T*)(base + off) = v; }

const pci::Device* find(uint16_t type, int n) {
    for (int i = 0; i < pci::count(); i++) {
        const pci::Device* d = pci::get(i);
        if (d->vendor != VENDOR) continue;
        bool match = d->device == 0x1040 + type;
        // transitional ids: 0x1000 net, 0x1001 block (subsystem id = type)
        if (type == TYPE_NET && d->device == 0x1000) match = true;
        if (type == TYPE_BLOCK && d->device == 0x1001) match = true;
        if (match && n-- == 0) return d;
    }
    return nullptr;
}

static volatile uint8_t* map_region(const pci::Device& pd, uint8_t bar, uint32_t off, uint32_t len) {
    if (bar > 5 || (pd.bar[bar] & 1)) return nullptr; // modern transport uses memory BARs only
    uint64_t base = pci::bar_address(pd, bar);
    if (!base) return nullptr;
    return (volatile uint8_t*)mm::map_mmio(base + off, len ? len : 4);
}

bool Device::init(const pci::Device* pd) {
    m_pci = pd;
    pci::enable_bus_master(*pd);
    for (uint8_t cap = pci::find_capability(*pd, 0x09); cap; cap = pci::find_capability(*pd, 0x09, cap)) {
        uint8_t type = pci::read8(*pd, cap + 3);
        uint8_t bar = pci::read8(*pd, cap + 4);
        uint32_t off = pci::read32(*pd, cap + 8);
        uint32_t len = pci::read32(*pd, cap + 12);
        volatile uint8_t** slot = nullptr;
        switch (type) {
        case CAP_COMMON: slot = &m_common; break;
        case CAP_NOTIFY: slot = &m_notify; m_notify_mult = pci::read32(*pd, cap + 16); break;
        case CAP_ISR: slot = &m_isr; break;
        case CAP_DEVICE: slot = &m_device; break;
        default: break;
        }
        if (slot && !*slot) *slot = map_region(*pd, bar, off, len);
    }
    if (!m_common || !m_notify || !m_isr) {
        LOG("virtio", "%02x:%02x.%u: no modern PCI transport (legacy-only device)", pd->bus, pd->slot, pd->func);
        return false;
    }
    wr<uint8_t>(m_common, C_STATUS, 0); // reset
    for (int i = 0; i < 100000 && rd<uint8_t>(m_common, C_STATUS); i++) arch::pause();
    wr<uint16_t>(m_common, C_MSIX, NO_VECTOR);
    wr<uint8_t>(m_common, C_STATUS, ST_ACK);
    wr<uint8_t>(m_common, C_STATUS, ST_ACK | ST_DRIVER);
    return true;
}

uint64_t Device::negotiate(uint64_t wanted) {
    wr<uint32_t>(m_common, C_DFSELECT, 0);
    uint64_t dev = rd<uint32_t>(m_common, C_DF);
    wr<uint32_t>(m_common, C_DFSELECT, 1);
    dev |= (uint64_t)rd<uint32_t>(m_common, C_DF) << 32;
    uint64_t acc = (wanted | F_VERSION_1) & dev;
    if (!(acc & F_VERSION_1)) {
        fail();
        return 0;
    }
    wr<uint32_t>(m_common, C_GFSELECT, 0);
    wr<uint32_t>(m_common, C_GF, (uint32_t)acc);
    wr<uint32_t>(m_common, C_GFSELECT, 1);
    wr<uint32_t>(m_common, C_GF, (uint32_t)(acc >> 32));
    uint8_t st = rd<uint8_t>(m_common, C_STATUS);
    wr<uint8_t>(m_common, C_STATUS, st | ST_FEATURES_OK);
    if (!(rd<uint8_t>(m_common, C_STATUS) & ST_FEATURES_OK)) {
        fail();
        return 0;
    }
    return acc;
}

uint16_t Device::num_queues() const { return rd<uint16_t>(m_common, C_NUMQ); }

bool Device::setup_queue(uint16_t index, uint16_t max_size, Queue& q) {
    wr<uint16_t>(m_common, C_QSELECT, index);
    uint16_t dsize = rd<uint16_t>(m_common, C_QSIZE);
    if (!dsize) return false;
    uint16_t n = dsize < max_size ? dsize : max_size;
    // split rings need a power-of-two size
    while (n & (n - 1)) n &= n - 1;
    wr<uint16_t>(m_common, C_QSIZE, n);
    // desc (16 B each) | avail (6 + 2n) | pad to 4 KiB | used (6 + 8n)
    size_t desc_avail = 16u * n + 6 + 2u * n;
    size_t used_off = mm::align_up(desc_avail, mm::PAGE_SIZE);
    size_t total = used_off + mm::align_up(6 + 8u * n, mm::PAGE_SIZE);
    uint64_t phys = mm::alloc_pages(total / mm::PAGE_SIZE);
    if (!phys) return false;
    uint8_t* v = mm::phys_to_virt<uint8_t>(phys);
    q.m_index = index;
    q.m_size = n;
    q.m_desc = (volatile Desc*)v;
    q.m_avail = (volatile Avail*)(v + 16u * n);
    q.m_used = (volatile Used*)(v + used_off);
    q.m_cookie = (void**)mm::kcalloc(n, sizeof(void*));
    for (uint16_t i = 0; i < n; i++) q.m_desc[i].next = (uint16_t)(i + 1);
    q.m_free = n;
    q.m_free_head = 0;
    q.m_last_used = 0;
    uint16_t noff = rd<uint16_t>(m_common, C_QNOTIFY_OFF);
    q.m_notify = (volatile uint16_t*)(m_notify + (uint32_t)noff * m_notify_mult);
    wr<uint16_t>(m_common, C_QMSIX, NO_VECTOR);
    wr<uint64_t>(m_common, C_QDESC, phys);
    wr<uint64_t>(m_common, C_QDRIVER, phys + 16u * n);
    wr<uint64_t>(m_common, C_QDEVICE, phys + used_off);
    wr<uint16_t>(m_common, C_QENABLE, 1);
    return true;
}

void Device::driver_ok() { wr<uint8_t>(m_common, C_STATUS, rd<uint8_t>(m_common, C_STATUS) | ST_DRIVER_OK); }
void Device::reset() {
    wr<uint8_t>(m_common, C_STATUS, 0);
    for (int i = 0; i < 1000000 && rd<uint8_t>(m_common, C_STATUS) != 0; i++) arch::pause();
}

void Device::fail() { wr<uint8_t>(m_common, C_STATUS, rd<uint8_t>(m_common, C_STATUS) | ST_FAILED); }
uint8_t Device::read_isr() { return *m_isr; }

uint64_t Device::cfg64(uint32_t off) const {
    // re-read until the configuration generation is stable (64-bit fields are two accesses)
    for (;;) {
        uint8_t g = rd<uint8_t>(m_common, C_GEN);
        uint64_t v = cfg32(off) | ((uint64_t)cfg32(off + 4) << 32);
        if (rd<uint8_t>(m_common, C_GEN) == g) return v;
    }
}

int Queue::push(const Buf* bufs, int n, void* cookie) {
    if (n <= 0 || n > m_free) return -1;
    uint16_t head = m_free_head, cur = head, last = head;
    for (int i = 0; i < n; i++) {
        volatile Desc& d = m_desc[cur];
        d.addr = bufs[i].phys;
        d.len = bufs[i].len;
        d.flags = (uint16_t)((bufs[i].device_writes ? DESC_WRITE : 0) | (i + 1 < n ? DESC_NEXT : 0));
        last = cur;
        cur = d.next;
    }
    m_free_head = m_desc[last].next;
    m_free = (uint16_t)(m_free - n);
    m_cookie[head] = cookie;
    uint16_t idx = m_avail->idx;
    m_avail->ring[idx & (m_size - 1)] = head;
    __atomic_thread_fence(__ATOMIC_SEQ_CST); // descriptors + ring entry before the index
    m_avail->idx = (uint16_t)(idx + 1);
    return head;
}

void Queue::kick() {
    __atomic_thread_fence(__ATOMIC_SEQ_CST);
    *m_notify = m_index;
}

bool Queue::has_used() const { return m_used->idx != m_last_used; }

bool Queue::pop(void** cookie, uint32_t* len) {
    if (m_used->idx == m_last_used) return false;
    __atomic_thread_fence(__ATOMIC_SEQ_CST); // read the ring entry after the index
    volatile UsedElem& e = m_used->ring[m_last_used & (m_size - 1)];
    uint16_t head = (uint16_t)e.id;
    if (len) *len = e.len;
    m_last_used++;
    if (cookie) *cookie = m_cookie[head];
    // return the chain to the free list
    uint16_t cur = head, cnt = 1;
    while (m_desc[cur].flags & DESC_NEXT) {
        cur = m_desc[cur].next;
        cnt++;
    }
    m_desc[cur].next = m_free_head;
    m_free_head = head;
    m_free = (uint16_t)(m_free + cnt);
    return true;
}

} // namespace dev::virtio
