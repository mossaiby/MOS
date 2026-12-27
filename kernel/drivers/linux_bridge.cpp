// MOS services for Linux-derived drivers (kernel/drivers/linux/). MOS code, not Linux
// code: it implements the extern "C" interface in linux/include/linux_bridge.h on top
// of the MOS PCI, memory, time and network APIs.
#include "drivers/linux/include/linux_bridge.h"
#include "drivers/pci.h"
#include "arch/arch.h"
#include "core/log.h"
#include "core/time.h"
#include "mm/mm.h"
#include "net/net.h"
#include "mos_common.h"
#include <stdarg.h>

namespace {
const dev::pci::Device* dev_of(void* p) { return static_cast<const dev::pci::Device*>(p); }

struct LinuxNetif {
    net::NetIf nif;
    mos_linux_xmit_fn xmit;
    mos_linux_poll_fn poll;
    mos_linux_xmit_csum_fn xmit_csum;
    mos_linux_mtu_fn set_mtu;
    void* ctx;
};
constexpr int MAX_NETIFS = 4;
LinuxNetif g_netifs[MAX_NETIFS];
int g_nnetifs;

int nif_transmit(net::NetIf* nif, const void* frame, size_t len) {
    auto* l = reinterpret_cast<LinuxNetif*>(nif);
    return l->xmit(l->ctx, frame, len);
}
int nif_transmit_csum(net::NetIf* nif, const void* frame, size_t len, unsigned css, unsigned cso) {
    auto* l = reinterpret_cast<LinuxNetif*>(nif);
    return l->xmit_csum(l->ctx, frame, len, css, cso);
}
int nif_set_mtu(net::NetIf* nif, unsigned mtu) {
    auto* l = reinterpret_cast<LinuxNetif*>(nif);
    return l->set_mtu(l->ctx, mtu);
}
void nif_poll(net::NetIf* nif) {
    auto* l = reinterpret_cast<LinuxNetif*>(nif);
    if (l->poll) l->poll(l->ctx);
}
} // namespace

extern "C" {

void mos_linux_udelay(unsigned long us) { arch::udelay(us); }
void mos_linux_msleep(unsigned long ms) { arch::udelay(ms * 1000); } // drivers probe at boot, before threads
unsigned long mos_linux_jiffies(void) { return kern::uptime_ms() / 10; } // HZ = 100

void mos_linux_log(int level, const char* fmt, ...) {
    kern::kprintf("[linux%s] ", level <= 3 ? " err" : level == 4 ? " warn" : "");
    va_list ap;
    va_start(ap, fmt);
    kern::vkprintf(fmt, ap);
    va_end(ap);
}

void* mos_linux_pci_find(uint16_t vendor, const uint16_t* devices, int ndevices, uint16_t* found_device) {
    for (int i = 0; i < ndevices; i++) {
        if (const dev::pci::Device* d = dev::pci::find(vendor, devices[i])) {
            if (found_device) *found_device = devices[i];
            return const_cast<dev::pci::Device*>(d);
        }
    }
    return nullptr;
}
void mos_linux_pci_enable(void* p) { dev::pci::enable_bus_master(*dev_of(p)); }
uint64_t mos_linux_pci_bar(void* p, int bar, uint64_t* size) {
    if (size) *size = 128 * 1024; // the e1000e register window; larger BARs are mapped on demand
    return dev::pci::bar_address(*dev_of(p), bar);
}
uint8_t mos_linux_pci_irq(void* p) { return dev_of(p)->irq_line; }
uint8_t mos_linux_pci_func(void* p) { return dev_of(p)->func; }
uint32_t mos_linux_pci_read32(void* p, uint8_t off) { return dev::pci::read32(*dev_of(p), off); }
uint16_t mos_linux_pci_read16(void* p, uint8_t off) { return dev::pci::read16(*dev_of(p), off); }
void mos_linux_pci_write16(void* p, uint8_t off, uint16_t v) { dev::pci::write16(*dev_of(p), off, v); }
uint8_t mos_linux_pci_find_cap(void* p, uint8_t cap) { return dev::pci::find_capability(*dev_of(p), cap); }
int mos_linux_request_irq(void* p, void (*handler)(void*), void* ctx) {
    return dev::pci::register_irq(*dev_of(p), handler, ctx) ? 0 : -MOS_EIO;
}

void* mos_linux_ioremap(uint64_t phys, uint64_t size) { return mm::map_mmio(phys, size); }
void* mos_linux_dma_alloc(size_t size, uint64_t* phys) {
    uint64_t p = mm::alloc_pages((size + mm::PAGE_SIZE - 1) / mm::PAGE_SIZE);
    if (!p) return nullptr;
    *phys = p;
    return mm::phys_to_virt<void>(p);
}

void* mos_linux_netif_register(const char* name, const uint8_t mac[6], mos_linux_xmit_fn xmit,
                               mos_linux_poll_fn poll, void* ctx) {
    if (g_nnetifs == MAX_NETIFS) return nullptr;
    LinuxNetif* l = &g_netifs[g_nnetifs++];
    strlcpy(l->nif.name, name, sizeof l->nif.name);
    memcpy(l->nif.mac, mac, 6);
    l->xmit = xmit;
    l->poll = poll;
    l->ctx = ctx;
    l->nif.transmit = nif_transmit;
    l->nif.poll = nif_poll;
    l->nif.priv = l;
    net::register_netif(&l->nif);
    return &l->nif;
}
void mos_linux_netif_receive(void* nif, const void* frame, size_t len) {
    net::receive(static_cast<net::NetIf*>(nif), frame, len);
}
void mos_linux_netif_receive_csum(void* nif, const void* frame, size_t len, int csum_ok) {
    net::receive(static_cast<net::NetIf*>(nif), frame, len, csum_ok != 0);
}
void mos_linux_netif_set_offload(void* nif, mos_linux_xmit_csum_fn xmit_csum, mos_linux_mtu_fn set_mtu,
                                 unsigned max_mtu, unsigned features) {
    auto* l = reinterpret_cast<LinuxNetif*>(nif);
    static_assert(MOS_LINUX_NETIF_TX_CSUM == net::NETIF_TX_CSUM && MOS_LINUX_NETIF_RX_CSUM == net::NETIF_RX_CSUM);
    l->xmit_csum = xmit_csum;
    l->set_mtu = set_mtu;
    if (xmit_csum) l->nif.transmit_csum = nif_transmit_csum;
    if (set_mtu) l->nif.set_mtu = nif_set_mtu, l->nif.max_mtu = max_mtu;
    l->nif.features = features & (xmit_csum ? ~0u : ~(unsigned)MOS_LINUX_NETIF_TX_CSUM);
}
void mos_linux_netif_set_link(void* nif, int up) { static_cast<net::NetIf*>(nif)->up = up; }
void mos_linux_netif_rx_dropped(void* nif) { static_cast<net::NetIf*>(nif)->rx_dropped++; }

} // extern "C"
