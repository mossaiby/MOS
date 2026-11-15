// Tests for the adapted Linux e1000e driver (kernel/drivers/linux/e1000e). The "e1000e" test
// boot attaches QEMU's 82574L (-device e1000e); other boots skip.
#include "core/ktest.h"
#include "net/net.h"
#include "sched/sched.h"

extern "C" {
int mos_e1000e_present(void);
unsigned int mos_e1000e_link_speed(void);
unsigned long mos_e1000e_rx_packets(void);
unsigned long mos_e1000e_tx_packets(void);
int mos_e1000e_phy_id(unsigned int* id);
unsigned long mos_e1000e_interrupts(void);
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
