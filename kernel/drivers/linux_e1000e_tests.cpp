// Tests for the adapted Linux e1000e driver (kernel/drivers/linux/e1000e). The "e1000e" test
// boot attaches QEMU's 82574L (-device e1000e); other boots skip.
#include "core/ktest.h"
#include "net/net.h"
#include "sched/sched.h"
#include "mm/mm.h"
#include "mos_common.h"

extern "C" {
int mos_e1000e_present(void);
unsigned int mos_e1000e_link_speed(void);
unsigned long mos_e1000e_rx_packets(void);
unsigned long mos_e1000e_tx_packets(void);
int mos_e1000e_phy_id(unsigned int* id);
unsigned long mos_e1000e_interrupts(void);
void mos_e1000e_offload_stats(unsigned long out[4]);
void mos_e1000e_loopback(int on);
unsigned int mos_e1000e_captured(void* buf, unsigned int max, int* csum_ok);
}

KTEST("late", e1000e_linux_driver) {
    if (!mos_e1000e_present()) {
        kern::kprintf("  no 82574L: skipped\n");
        return true;
    }
    net::NetIf* n = net::default_if();
    KEXPECT(n != nullptr);
    if (!n) return false;
    // probed through the upstream hardware layer: PHY identified, MAC from the NVM
    unsigned int phy_id = 0;
    int phy_type = mos_e1000e_phy_id(&phy_id);
    kern::kprintf("  %s %02x:%02x:%02x:%02x:%02x:%02x phy type %d id %08x\n", n->name, n->mac[0], n->mac[1],
                  n->mac[2], n->mac[3], n->mac[4], n->mac[5], phy_type, phy_id);
    KEXPECT(phy_id != 0);
    KEXPECT(n->mac[0] == 0x52 && n->mac[1] == 0x54 && n->mac[2] == 0x00); // QEMU's OUI
    for (int i = 0; i < 100 && !(n->up && mos_e1000e_link_speed()); i++) sched::sleep_ms(20);
    KEXPECT(n->up);
    KEXPECT(mos_e1000e_link_speed() == 1000);
    // traffic through the driver's rings: DHCP and a gateway ping
    for (int i = 0; i < 100 && !(n->ip && n->dhcp); i++) sched::sleep_ms(50);
    KEXPECT(n->ip == net::make_ip(10, 0, 2, 15));
    uint32_t rtt = 0;
    int r = net::ping(n->gw, 7, 2000, &rtt);
    kern::kprintf("  ping gateway: %d (rtt %u ms), driver rx %lu tx %lu, %lu interrupts\n", r, rtt,
                  mos_e1000e_rx_packets(), mos_e1000e_tx_packets(), mos_e1000e_interrupts());
    KEXPECT(r == 0);
    KEXPECT(mos_e1000e_rx_packets() > 0 && mos_e1000e_tx_packets() > 0);
    KEXPECT(mos_e1000e_interrupts() > 0); // legacy INTx delivered, not only the net-thread poll
    return true;
}

// Checksum offload and jumbo frames on the 82574L: a 9000-byte MTU, and frames sent to our own
// address in MAC loopback with the TCP/UDP checksum left to the card, which inserts it on the
// way out and checks it on the way back in.
static void put32be(uint8_t* p, uint32_t v) { p[0] = (uint8_t)(v >> 24), p[1] = (uint8_t)(v >> 16), p[2] = (uint8_t)(v >> 8), p[3] = (uint8_t)v; }

static size_t loop_packet(uint8_t* p, uint8_t proto, size_t len, net::ip4 ip) {
    memset(p, 0, 20 + len);
    p[0] = 0x45, p[2] = (uint8_t)((20 + len) >> 8), p[3] = (uint8_t)(20 + len), p[8] = 64, p[9] = proto;
    put32be(p + 12, ip), put32be(p + 16, ip);
    uint16_t c = net::checksum(p, 20);
    memcpy(p + 10, &c, 2);
    uint8_t* l4 = p + 20;
    for (size_t i = 0; i < len; i++) l4[i] = (uint8_t)(i * 13 + 1);
    l4[0] = 0x9C, l4[1] = 0x40, l4[2] = 0x9C, l4[3] = 0x41;   // ports 40000 -> 40001
    size_t at = proto == net::PROTO_TCP ? 16 : 6;
    if (proto == net::PROTO_UDP) l4[4] = (uint8_t)(len >> 8), l4[5] = (uint8_t)len;
    else l4[12] = 0x50;
    uint32_t ps = net::pseudo_sum(net::Addr::v4(ip), net::Addr::v4(ip), proto, (uint32_t)len);
    uint16_t f = (uint16_t)~net::checksum_finish(ps);
    memcpy(l4 + at, &f, 2);
    return 20 + len;
}

KTEST("late", e1000e_offload_and_jumbo_frames) {
    if (!mos_e1000e_present()) {
        kern::kprintf("  no 82574L: skipped\n");
        return true;
    }
    net::NetIf* n = net::default_if();
    KEXPECT(n && (n->features & net::NETIF_TX_CSUM) && (n->features & net::NETIF_RX_CSUM));
    KEXPECT(n && n->max_mtu == 9000);
    if (!n) return false;
    for (int i = 0; i < 100 && !(n->ip && n->dhcp); i++) sched::sleep_ms(50);
    unsigned long st[4];
    mos_e1000e_offload_stats(st);
    KEXPECT(st[1] > 0);   // DHCP's UDP replies were checked by the card
    {
        sched::MutexGuard g(net::g_lock);
        KEXPECT(net::set_link_mtu(n, 9001) == -MOS_EINVAL);
        KEXPECT(net::set_link_mtu(n, 9000) == 0);
    }
    KEXPECT(n->mtu == 9000);
    KEXPECT(net::ip_link_payload(net::Addr::v4(n->gw)) == 9000 - 20);
    mos_e1000e_loopback(1);
    uint8_t* pkt = (uint8_t*)mm::kmalloc(9000);
    uint8_t* back = (uint8_t*)mm::kmalloc(9100);
    KEXPECT(pkt && back);
    if (!pkt || !back) return false;
    struct { uint8_t proto; size_t len; } cases[] = {{net::PROTO_UDP, 9000 - 20}, {net::PROTO_TCP, 9000 - 20}, {net::PROTO_UDP, 200}};
    for (auto& cs : cases) {
        size_t len = loop_packet(pkt, cs.proto, cs.len, n->ip);
        int r;
        {
            sched::MutexGuard g(net::g_lock);
            net::g_tx_csum_proto = cs.proto;
            r = net::eth_send(n, n->mac, 0x0800, pkt, len);
            net::g_tx_csum_proto = 0;
        }
        KEXPECT(r == 0);
        unsigned got = 0;
        int csum_ok = 0;
        for (int i = 0; i < 100 && !(got = mos_e1000e_captured(back, 9100, &csum_ok)); i++) sched::sleep_ms(10);
        uint32_t ps = net::pseudo_sum(net::Addr::v4(n->ip), net::Addr::v4(n->ip), cs.proto, (uint32_t)cs.len);
        bool valid = got == 14 + len && net::checksum(back + 14 + 20, cs.len, ps) == 0;
        kern::kprintf("  %s %u bytes: back %u, card says checksum %s, software %s\n",
                      cs.proto == net::PROTO_TCP ? "TCP" : "UDP", (unsigned)(14 + len), got,
                      csum_ok ? "good" : "bad", valid ? "good" : "bad");
        KEXPECT(got == 14 + len);
        KEXPECT(csum_ok);
        KEXPECT(valid);
        // only the checksum field differs from what was sent
        size_t at = 14 + 20 + (cs.proto == net::PROTO_TCP ? 16 : 6);
        back[at] = pkt[at - 14], back[at + 1] = pkt[at - 13];
        KEXPECT(got == 14 + len && !memcmp(back + 14, pkt, len));
    }
    mos_e1000e_loopback(0);
    mos_e1000e_offload_stats(st);
    kern::kprintf("  card: tx-csum %lu rx-csum %lu jumbo tx %lu rx %lu\n", st[0], st[1], st[2], st[3]);
    KEXPECT(st[0] >= 3 && st[2] >= 2 && st[3] >= 2);
    {
        sched::MutexGuard g(net::g_lock);
        KEXPECT(net::set_link_mtu(n, 1500) == 0);
    }
    mm::kfree(pkt);
    mm::kfree(back);
    // normal traffic still flows (checksums offloaded) after the MTU went back
    uint32_t rtt = 0;
    KEXPECT(net::ping(n->gw, 7, 2000, &rtt) == 0);
    return true;
}
