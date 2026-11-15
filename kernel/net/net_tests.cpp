// Network integration tests (QEMU user networking: DHCP server and gateway at 10.0.2.2).
#include "core/ktest.h"
#include "net/net.h"
#include "sched/sched.h"

KTEST("late", net_dhcp_and_ping) {
    net::NetIf* nif = net::default_if();
    if (!nif) {
        kern::kprintf("  no network interface: skipped\n");
        return true;
    }
    for (int i = 0; i < 100 && !(nif->ip && nif->dhcp); i++) sched::sleep_ms(50);
    KEXPECT(nif->ip == net::make_ip(10, 0, 2, 15));
    KEXPECT(nif->gw == net::make_ip(10, 0, 2, 2));
    uint32_t rtt = 0;
    int r = net::ping(nif->gw, 1, 2000, &rtt);
    kern::kprintf("  ping gateway: %d (rtt %u ms)\n", r, rtt);
    KEXPECT(r == 0);
    return true;
}
