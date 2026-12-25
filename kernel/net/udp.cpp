// UDP: datagram sockets and kernel-internal port hooks (DHCP client).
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
    if (len > MTU - 20 - sizeof(UdpHdr)) return -MOS_EINVAL;
    uint8_t* pkt = (uint8_t*)mm::kmalloc(sizeof(UdpHdr) + len);
    if (!pkt) return -MOS_ENOMEM;
    UdpHdr* h = (UdpHdr*)pkt;
    h->sport = htons(sport);
    h->dport = htons(dport);
    h->len = htons((uint16_t)(sizeof(UdpHdr) + len));
    h->csum = 0;
    memcpy(pkt + sizeof(UdpHdr), data, len);
    ip4 s = src ? src : local_source(dst);   // 0.0.0.0 while DHCP has no address yet
    uint16_t c = checksum(pkt, sizeof(UdpHdr) + len, pseudo_header_sum(s, dst, PROTO_UDP, (uint16_t)(sizeof(UdpHdr) + len)));
    h->csum = c ? c : 0xFFFF;
    int r = ip_send(dst, PROTO_UDP, pkt, sizeof(UdpHdr) + len, s);
    mm::kfree(pkt);
    return r;
}

void udp_input(NetIf*, ip4 src, ip4 dst, const uint8_t* data, size_t len) {
    if (len < sizeof(UdpHdr)) return;
    const UdpHdr* h = (const UdpHdr*)data;
    size_t ulen = ntohs(h->len);
    if (ulen < sizeof(UdpHdr) || ulen > len) return;
    if (h->csum && checksum(data, ulen, pseudo_header_sum(src, dst, PROTO_UDP, (uint16_t)ulen)) != 0) return;
    uint16_t dport = ntohs(h->dport), sport = ntohs(h->sport);
    for (int i = 0; i < 4; i++) {
        if (g_hook_ports[i] == dport && g_hooks[i]) {
            g_hooks[i](src, sport, data + sizeof(UdpHdr), ulen - sizeof(UdpHdr));
            return;
        }
    }
    udp_deliver(src, sport, dport, data + sizeof(UdpHdr), ulen - sizeof(UdpHdr));
}

} // namespace net
