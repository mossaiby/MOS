// virtio-net driver (VirtIO 1.1 section 5.1): queue 0 receive, queue 1 transmit.
// Every buffer is a 2 KiB slot holding the 12-byte virtio_net_hdr followed by the frame;
// no offloads are negotiated, so the header is all zero on transmit.
#include "drivers/virtio.h"
#include "net/net.h"
#include "core/log.h"
#include "mm/mm.h"
#include "mos_common.h"

namespace net {

using namespace dev::virtio;

constexpr uint64_t F_NET_MAC = 1ull << 5, F_NET_STATUS = 1ull << 16;
constexpr size_t HDR = 12, SLOT = 2048;
constexpr uint16_t QSIZE = 64;

struct VirtioNet {
    dev::virtio::Device dev;
    Queue rxq, txq;
    uint64_t rx_phys, tx_phys;
    uint8_t* rx_buf;
    uint8_t* tx_buf;
    bool has_status;
    NetIf nif;
};

static VirtioNet* g_vnet[2];
static int g_nvnet;

static void post_rx(VirtioNet* v, uint16_t slot) {
    Buf b{v->rx_phys + slot * SLOT, (uint32_t)SLOT, true};
    v->rxq.push(&b, 1, (void*)(uintptr_t)(slot + 1));
}

static void reclaim_tx(VirtioNet* v) {
    while (v->txq.pop(nullptr, nullptr)) {}
}

static int vnet_transmit(NetIf* nif, const void* frame, size_t len) {
    auto* v = (VirtioNet*)nif->priv;
    if (len + HDR > SLOT) return -MOS_EINVAL;
    kern::IrqLockGuard g(v->txq.lock);
    reclaim_tx(v);
    // Each transmit request is a single descriptor, so the descriptor id names a unique
    // in-flight buffer slot.
    int id = v->txq.next_head();
    if (id < 0) return -MOS_EAGAIN;
    uint8_t* p = v->tx_buf + (size_t)id * SLOT;
    memset(p, 0, HDR);
    memcpy(p + HDR, frame, len);
    Buf b{v->tx_phys + (size_t)id * SLOT, (uint32_t)(HDR + len), false};
    if (v->txq.push(&b, 1, nullptr) != id) return -MOS_EIO;
    v->txq.kick();
    return 0;
}

static void rx_poll(VirtioNet* v) {
    kern::IrqLockGuard g(v->rxq.lock);
    bool reposted = false;
    void* cookie;
    uint32_t len;
    for (int n = 0; n < QSIZE && v->rxq.pop(&cookie, &len); n++) {
        uint16_t slot = (uint16_t)((uintptr_t)cookie - 1);
        if (len > HDR) receive(&v->nif, v->rx_buf + slot * SLOT + HDR, len - HDR);
        else v->nif.rx_dropped++;
        post_rx(v, slot);
        reposted = true;
    }
    if (reposted) v->rxq.kick();
}

static void vnet_poll(NetIf* nif) {
    auto* v = (VirtioNet*)nif->priv;
    rx_poll(v);
    if (v->has_status) v->nif.up = v->dev.cfg16(6) & 1;
}

static void vnet_irq(void* ctx) {
    auto* v = (VirtioNet*)ctx;
    uint8_t isr = v->dev.read_isr();
    if (isr & 1) rx_poll(v);
    if ((isr & 2) && v->has_status) {
        bool up = v->dev.cfg16(6) & 1;
        if (up != v->nif.up) LOG("virtio-net", "%s: link %s", v->nif.name, up ? "up" : "down");
        v->nif.up = up;
    }
}

static void probe(const dev::virtio::Handle* h) {
    char where[48];
    dev::virtio::describe(h, where, sizeof where);
    auto* v = new VirtioNet();
    if (!v || !v->dev.init(h)) return;
    uint64_t f = v->dev.negotiate(F_NET_MAC | F_NET_STATUS);
    if (!f || !v->dev.setup_queue(0, QSIZE, v->rxq) || !v->dev.setup_queue(1, QSIZE, v->txq)) {
        LOG("virtio-net", "%s: initialisation failed", where);
        v->dev.fail();
        return;
    }
    v->has_status = f & F_NET_STATUS;
    v->rx_phys = mm::alloc_pages(v->rxq.size() * SLOT / mm::PAGE_SIZE);
    v->tx_phys = mm::alloc_pages(v->txq.size() * SLOT / mm::PAGE_SIZE);
    if (!v->rx_phys || !v->tx_phys) return;
    v->rx_buf = mm::phys_to_virt<uint8_t>(v->rx_phys);
    v->tx_buf = mm::phys_to_virt<uint8_t>(v->tx_phys);
    for (uint16_t i = 0; i < v->rxq.size(); i++) post_rx(v, i);
    if (f & F_NET_MAC) {
        for (int i = 0; i < 6; i++) v->nif.mac[i] = v->dev.cfg8(i);
    } else {
        const uint8_t mac[6] = {0x52, 0x54, 0x00, 0x4D, 0x4F, (uint8_t)(0x53 + g_nvnet)}; // locally administered
        memcpy(v->nif.mac, mac, 6);
    }
    kern::ksnprintf(v->nif.name, sizeof v->nif.name, "eth%d", netif_count());
    v->nif.transmit = vnet_transmit;
    v->nif.poll = vnet_poll;
    v->nif.priv = v;
    v->nif.up = v->has_status ? (v->dev.cfg16(6) & 1) : true;
    v->dev.register_irq(vnet_irq, v);
    v->dev.driver_ok();
    v->rxq.kick();
    g_vnet[g_nvnet++] = v;
    LOG("virtio-net", "%s: %02x:%02x:%02x:%02x:%02x:%02x, %s, link %s", v->nif.name, v->nif.mac[0],
        v->nif.mac[1], v->nif.mac[2], v->nif.mac[3], v->nif.mac[4], v->nif.mac[5], where,
        v->nif.up ? "up" : "down");
    register_netif(&v->nif);
}

void virtio_net_init() {
    for (int i = 0; g_nvnet < 2; i++) {
        const dev::virtio::Handle* h = find(TYPE_NET, i);
        if (!h) break;
        probe(h);
    }
}

} // namespace net
