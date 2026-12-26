// VirtIO modern PCI and virtio-mmio (version 2) transports and split virtqueues (written
// from the OASIS VirtIO 1.1 specification; no Linux code).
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

// virtio-mmio registers (version 2)
enum : uint32_t {
    M_MAGIC = 0x000, M_VERSION = 0x004, M_DEVICE_ID = 0x008, M_DEV_FEATURES = 0x010, M_DEV_FEATURES_SEL = 0x014,
    M_DRV_FEATURES = 0x020, M_DRV_FEATURES_SEL = 0x024, M_QUEUE_SEL = 0x030, M_QUEUE_NUM_MAX = 0x034,
    M_QUEUE_NUM = 0x038, M_QUEUE_READY = 0x044, M_QUEUE_NOTIFY = 0x050, M_INT_STATUS = 0x060, M_INT_ACK = 0x064,
    M_STATUS = 0x070, M_QUEUE_DESC = 0x080, M_QUEUE_DRIVER = 0x090, M_QUEUE_DEVICE = 0x0A0, M_CONFIG_GEN = 0x0FC,
    M_CONFIG = 0x100, M_SIZE = 0x200,
};
constexpr uint32_t MMIO_MAGIC = 0x74726976; // "virt"

// Devices found so far (filled on the first find()).
constexpr int MAX_HANDLES = 16;
static Handle g_handles[MAX_HANDLES];
static int g_nhandles = -1;

static void scan() {
    g_nhandles = 0;
#if MOS_VIRTIO_PCI
    for (int i = 0; i < pci::count() && g_nhandles < MAX_HANDLES; i++) {
        const pci::Device* d = pci::get(i);
        if (d->vendor != VENDOR) continue;
        uint16_t type = 0;
        if (d->device >= 0x1041 && d->device <= 0x107F) type = (uint16_t)(d->device - 0x1040);
        // transitional ids: 0x1000 net, 0x1001 block
        if (d->device == 0x1000) type = TYPE_NET;
        if (d->device == 0x1001) type = TYPE_BLOCK;
        if (type) g_handles[g_nhandles++] = Handle{Handle::PCI, type, d, 0, -1};
    }
#endif
#if defined(__aarch64__)
    uint64_t phys;
    int irq;
    for (int i = 0; g_nhandles < MAX_HANDLES && arch::virtio_mmio_window(i, &phys, &irq); i++) {
        auto* r = (volatile uint32_t*)mm::map_mmio(phys, M_SIZE);
        if (!r || r[M_MAGIC / 4] != MMIO_MAGIC) continue;
        uint32_t id = r[M_DEVICE_ID / 4];
        if (!id) continue; // empty transport slot
        if (r[M_VERSION / 4] != 2) {
            LOG("virtio", "mmio %lx: legacy (version %u) device %u ignored", phys, r[M_VERSION / 4], id);
            continue;
        }
        g_handles[g_nhandles++] = Handle{Handle::MMIO, (uint16_t)id, nullptr, phys, irq};
    }
#endif
}

const Handle* find(uint16_t type, int n) {
    if (g_nhandles < 0) scan();
    for (int i = 0; i < g_nhandles; i++)
        if (g_handles[i].type == type && n-- == 0) return &g_handles[i];
    return nullptr;
}

bool register_irq(const Handle* h, IrqHandler fn, void* ctx) {
#if MOS_VIRTIO_PCI
    if (h->kind == Handle::PCI) return pci::register_irq(*h->pci, fn, ctx);
#endif
#if defined(__aarch64__)
    if (h->kind == Handle::MMIO && h->irq >= 0) return arch::request_irq(h->irq, fn, ctx);
#endif
    (void)fn;
    (void)ctx;
    return false;
}

void describe(const Handle* h, char* buf, size_t len) {
#if MOS_VIRTIO_PCI
    if (h->kind == Handle::PCI) {
        kern::ksnprintf(buf, len, "%02x:%02x.%u irq %d", h->pci->bus, h->pci->slot, h->pci->func, h->pci->irq);
        return;
    }
#endif
    kern::ksnprintf(buf, len, "mmio %lx irq %d", h->mmio_phys, h->irq);
}

#if MOS_VIRTIO_PCI
static volatile uint8_t* map_region(const pci::Device& pd, uint8_t bar, uint32_t off, uint32_t len) {
    if (bar > 5 || (pd.bar[bar] & 1)) return nullptr; // modern transport uses memory BARs only
    uint64_t base = pci::bar_address(pd, bar);
    if (!base) return nullptr;
    return (volatile uint8_t*)mm::map_mmio(base + off, len ? len : 4);
}
#endif

bool Device::init(const Handle* h) {
    m_handle = h;
    if (h->kind == Handle::MMIO) return init_mmio(h->mmio_phys);
#if MOS_VIRTIO_PCI
    return init_pci(h->pci);
#else
    return false;
#endif
}

bool Device::init_mmio(uint64_t phys) {
    m_mmio = (volatile uint8_t*)mm::map_mmio(phys, M_SIZE);
    if (!m_mmio) return false;
    m_device = m_mmio + M_CONFIG;
    wr<uint32_t>(m_mmio, M_STATUS, 0); // reset
    for (int i = 0; i < 100000 && rd<uint32_t>(m_mmio, M_STATUS); i++) arch::pause();
    wr<uint32_t>(m_mmio, M_STATUS, ST_ACK);
    wr<uint32_t>(m_mmio, M_STATUS, ST_ACK | ST_DRIVER);
    return true;
}

#if MOS_VIRTIO_PCI
bool Device::init_pci(const pci::Device* pd) {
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
#endif

uint8_t Device::status() const {
    return mmio() ? (uint8_t)rd<uint32_t>(m_mmio, M_STATUS) : rd<uint8_t>(m_common, C_STATUS);
}
void Device::set_status(uint8_t st) {
    if (mmio()) wr<uint32_t>(m_mmio, M_STATUS, st);
    else wr<uint8_t>(m_common, C_STATUS, st);
}

uint64_t Device::negotiate(uint64_t wanted) {
    uint64_t dev;
    if (mmio()) {
        wr<uint32_t>(m_mmio, M_DEV_FEATURES_SEL, 0);
        dev = rd<uint32_t>(m_mmio, M_DEV_FEATURES);
        wr<uint32_t>(m_mmio, M_DEV_FEATURES_SEL, 1);
        dev |= (uint64_t)rd<uint32_t>(m_mmio, M_DEV_FEATURES) << 32;
    } else {
        wr<uint32_t>(m_common, C_DFSELECT, 0);
        dev = rd<uint32_t>(m_common, C_DF);
        wr<uint32_t>(m_common, C_DFSELECT, 1);
        dev |= (uint64_t)rd<uint32_t>(m_common, C_DF) << 32;
    }
    uint64_t acc = (wanted | F_VERSION_1) & dev;
    if (!(acc & F_VERSION_1)) {
        fail();
        return 0;
    }
    if (mmio()) {
        wr<uint32_t>(m_mmio, M_DRV_FEATURES_SEL, 0);
        wr<uint32_t>(m_mmio, M_DRV_FEATURES, (uint32_t)acc);
        wr<uint32_t>(m_mmio, M_DRV_FEATURES_SEL, 1);
        wr<uint32_t>(m_mmio, M_DRV_FEATURES, (uint32_t)(acc >> 32));
    } else {
        wr<uint32_t>(m_common, C_GFSELECT, 0);
        wr<uint32_t>(m_common, C_GF, (uint32_t)acc);
        wr<uint32_t>(m_common, C_GFSELECT, 1);
        wr<uint32_t>(m_common, C_GF, (uint32_t)(acc >> 32));
    }
    set_status(status() | ST_FEATURES_OK);
    if (!(status() & ST_FEATURES_OK)) {
        fail();
        return 0;
    }
    return acc;
}

uint16_t Device::num_queues() const {
    if (!mmio()) return rd<uint16_t>(m_common, C_NUMQ);
    // MMIO has no queue count: probe QueueNumMax
    uint16_t n = 0;
    for (; n < 64; n++) {
        wr<uint32_t>(m_mmio, M_QUEUE_SEL, n);
        if (!rd<uint32_t>(m_mmio, M_QUEUE_NUM_MAX)) break;
    }
    return n;
}

bool Device::setup_queue(uint16_t index, uint16_t max_size, Queue& q) {
    uint32_t dsize;
    if (mmio()) {
        wr<uint32_t>(m_mmio, M_QUEUE_SEL, index);
        if (rd<uint32_t>(m_mmio, M_QUEUE_READY)) return false;
        dsize = rd<uint32_t>(m_mmio, M_QUEUE_NUM_MAX);
    } else {
        wr<uint16_t>(m_common, C_QSELECT, index);
        dsize = rd<uint16_t>(m_common, C_QSIZE);
    }
    if (!dsize) return false;
    uint16_t n = dsize < max_size ? (uint16_t)dsize : max_size;
    // split rings need a power-of-two size
    while (n & (n - 1)) n &= n - 1;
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
    if (mmio()) {
        q.m_notify = m_mmio + M_QUEUE_NOTIFY;
        q.m_notify32 = true;
        wr<uint32_t>(m_mmio, M_QUEUE_NUM, n);
        wr<uint32_t>(m_mmio, M_QUEUE_DESC, (uint32_t)phys);
        wr<uint32_t>(m_mmio, M_QUEUE_DESC + 4, (uint32_t)(phys >> 32));
        uint64_t drv = phys + 16u * n, devp = phys + used_off;
        wr<uint32_t>(m_mmio, M_QUEUE_DRIVER, (uint32_t)drv);
        wr<uint32_t>(m_mmio, M_QUEUE_DRIVER + 4, (uint32_t)(drv >> 32));
        wr<uint32_t>(m_mmio, M_QUEUE_DEVICE, (uint32_t)devp);
        wr<uint32_t>(m_mmio, M_QUEUE_DEVICE + 4, (uint32_t)(devp >> 32));
        wr<uint32_t>(m_mmio, M_QUEUE_READY, 1);
        return true;
    }
    wr<uint16_t>(m_common, C_QSIZE, n);
    uint16_t noff = rd<uint16_t>(m_common, C_QNOTIFY_OFF);
    q.m_notify = m_notify + (uint32_t)noff * m_notify_mult;
    wr<uint16_t>(m_common, C_QMSIX, NO_VECTOR);
    wr<uint64_t>(m_common, C_QDESC, phys);
    wr<uint64_t>(m_common, C_QDRIVER, phys + 16u * n);
    wr<uint64_t>(m_common, C_QDEVICE, phys + used_off);
    wr<uint16_t>(m_common, C_QENABLE, 1);
    if (index < 64) m_queue_mask |= 1ull << index;
    return true;
}

// PCI: MSI-X vector 0 for the configuration change and every queue set up so far, else INTx.
// With MSI-X the device no longer sets the ISR register, so read_isr() reports both causes.
bool Device::register_irq(IrqHandler fn, void* ctx) {
#if MOS_VIRTIO_PCI
    if (!mmio() && m_handle && m_handle->kind == Handle::PCI && pci::register_msix(*m_handle->pci, fn, ctx)) {
        wr<uint16_t>(m_common, C_MSIX, 0);
        bool ok = rd<uint16_t>(m_common, C_MSIX) == 0;
        for (uint16_t i = 0; i < 64; i++) {
            if (!(m_queue_mask & (1ull << i))) continue;
            wr<uint16_t>(m_common, C_QSELECT, i);
            wr<uint16_t>(m_common, C_QMSIX, 0);
            ok = ok && rd<uint16_t>(m_common, C_QMSIX) == 0;
        }
        if (ok) {
            m_msix = true;
            return true;
        }
        LOG("virtio", "MSI-X vector refused by the device");
        return false;
    }
#endif
    return dev::virtio::register_irq(m_handle, fn, ctx);
}

void Device::driver_ok() { set_status(status() | ST_DRIVER_OK); }
void Device::reset() {
    set_status(0);
    for (int i = 0; i < 1000000 && status() != 0; i++) arch::pause();
}

void Device::fail() { set_status(status() | ST_FAILED); }
uint8_t Device::read_isr() {
    if (m_msix) return 3;   // queue and configuration: the vector does not say which
    if (!mmio()) return *m_isr;
    uint32_t st = rd<uint32_t>(m_mmio, M_INT_STATUS);
    if (st) wr<uint32_t>(m_mmio, M_INT_ACK, st);
    return (uint8_t)st;
}

uint64_t Device::cfg64(uint32_t off) const {
    // re-read until the configuration generation is stable (64-bit fields are two accesses)
    for (;;) {
        uint32_t g = mmio() ? rd<uint32_t>(m_mmio, M_CONFIG_GEN) : rd<uint8_t>(m_common, C_GEN);
        uint64_t v = cfg32(off) | ((uint64_t)cfg32(off + 4) << 32);
        if ((mmio() ? rd<uint32_t>(m_mmio, M_CONFIG_GEN) : rd<uint8_t>(m_common, C_GEN)) == g) return v;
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
    if (m_notify32) *(volatile uint32_t*)m_notify = m_index;
    else *(volatile uint16_t*)m_notify = m_index;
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
