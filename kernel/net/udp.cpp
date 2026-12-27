// UDP over IPv4 and IPv6: datagram sockets and kernel-internal port hooks (DHCP client).
#include "net/net.h"
#include "net/socket.h"
#include "mm/mm.h"
#include "mos_common.h"

namespace net {

struct __attribute__((packed)) UdpHdr {
    uint16_t sport, dport, len, csum;
};

static UdpHook g_hooks[4];
static uint16_t g_hook_ports[4];

void udp_set_hook(uint16_t port, UdpHook hook) {
    for (int i = 0; i < 4; i++) {
        if (g_hook_ports[i] == port || !g_hook_ports[i]) {
            g_hook_ports[i] = hook ? port : 0;
            g_hooks[i] = hook;
            return;
        }
    }
}

int udp_send_raw(ip4 src, ip4 dst, uint16_t sport, uint16_t dport, const void* data, size_t len) {
    return udp_send(Addr::v4(src), Addr::v4(dst), sport, dport, data, len);
}

int udp_send(const Addr& src, const Addr& dst, uint16_t sport, uint16_t dport, const void* data, size_t len) {
    if (len > ip_payload_max(dst) - sizeof(UdpHdr)) return -MOS_EMSGSIZE;
    Addr s = src;
    if (s.unspecified()) {
        // IPv4 may send from 0.0.0.0 while DHCP has no address yet; IPv6 needs a source
        if (!source_address(dst, &s) && !dst.is_v4()) return -MOS_ENETUNREACH;
    }
    uint8_t* pkt = (uint8_t*)mm::kmalloc(sizeof(UdpHdr) + len);
    if (!pkt) return -MOS_ENOMEM;
    UdpHdr* h = (UdpHdr*)pkt;
    h->sport = htons(sport);
    h->dport = htons(dport);
    h->len = htons((uint16_t)(sizeof(UdpHdr) + len));
    h->csum = 0;
    memcpy(pkt + sizeof(UdpHdr), data, len);
    uint32_t ps = pseudo_sum(s, dst, PROTO_UDP, (uint32_t)(sizeof(UdpHdr) + len));
    bool offload = tx_csum_offload(dst, sizeof(UdpHdr) + len);
    if (offload) {
        h->csum = (uint16_t)~checksum_finish(ps);   // the hardware finishes it
    } else {
        uint16_t c = checksum(pkt, sizeof(UdpHdr) + len, ps);
        h->csum = c ? c : 0xFFFF;
    }
    g_tx_csum_proto = offload ? PROTO_UDP : 0;
    int r = ip_send_any(dst, PROTO_UDP, pkt, sizeof(UdpHdr) + len, s);
    g_tx_csum_proto = 0;
    mm::kfree(pkt);
    return r;
}

void udp_input(NetIf*, const Addr& src, const Addr& dst, const uint8_t* data, size_t len) {
    if (len < sizeof(UdpHdr)) return;
    const UdpHdr* h = (const UdpHdr*)data;
    size_t ulen = ntohs(h->len);
    if (ulen < sizeof(UdpHdr) || ulen > len) return;
    if (!h->csum && !src.is_v4()) return;   // the checksum is mandatory over IPv6
    if (h->csum && !g_rx_csum_ok && checksum(data, ulen, pseudo_sum(src, dst, PROTO_UDP, (uint32_t)ulen)) != 0) return;
    uint16_t dport = ntohs(h->dport), sport = ntohs(h->sport);
    for (int i = 0; src.is_v4() && i < 4; i++) {
        if (g_hook_ports[i] == dport && g_hooks[i]) {
            g_hooks[i](src.to_v4(), sport, data + sizeof(UdpHdr), ulen - sizeof(UdpHdr));
            return;
        }
    }
    udp_deliver(src, sport, dport, data + sizeof(UdpHdr), ulen - sizeof(UdpHdr));
}

} // namespace net
