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

// ---------------------------------------------------------------- fragment reassembly
#include "net/socket.h"
#include "mm/mm.h"
#include "mos_common.h"

KTEST("late", net_fragment_reassembly) {
    sched::MutexGuard g(net::g_lock);
    net::Addr s = net::Addr::v4(net::make_ip(192, 0, 2, 1)), d = net::Addr::v4(net::make_ip(192, 0, 2, 2));
    uint8_t data[40];
    for (int i = 0; i < 40; i++) data[i] = (uint8_t)i;
    size_t n = 0;
    // three fragments, last first: complete only when the hole is filled
    KEXPECT(!net::reasm_add(s, d, 7, 17, 32, false, data + 32, 8, &n));
    KEXPECT(!net::reasm_add(s, d, 7, 17, 0, true, data, 16, &n));
    uint8_t* whole = net::reasm_add(s, d, 7, 17, 16, true, data + 16, 16, &n);
    KEXPECT(whole && n == 40 && memcmp(whole, data, 40) == 0);
    mm::kfree(whole);
    // an overlapping fragment drops the packet; what follows starts a new one
    KEXPECT(!net::reasm_add(s, d, 8, 17, 0, true, data, 16, &n));
    KEXPECT(!net::reasm_add(s, d, 8, 17, 8, false, data + 8, 8, &n));
    KEXPECT(!net::reasm_add(s, d, 8, 17, 0, true, data, 8, &n));
    // a non-final fragment whose length is not a multiple of 8 is malformed
    KEXPECT(!net::reasm_add(s, d, 9, 17, 0, true, data, 12, &n));
    // a different protocol or source is a different packet
    KEXPECT(!net::reasm_add(s, d, 10, 6, 0, true, data, 8, &n));
    KEXPECT(!net::reasm_add(d, s, 10, 17, 8, false, data + 8, 8, &n));
    whole = net::reasm_add(s, d, 10, 6, 8, false, data + 8, 8, &n);
    KEXPECT(whole && n == 16 && memcmp(whole, data, 16) == 0);
    mm::kfree(whole);
    net::reasm_timer(~0ull >> 1);   // drop the leftovers
    return true;
}

// ---------------------------------------------------------------- TCP out-of-order reception
static void feed(net::Tcb* t, uint32_t seq, uint16_t flags, const char* data, size_t len) {
    uint8_t pkt[20 + 64];
    memset(pkt, 0, 20);
    pkt[0] = (uint8_t)(t->rport >> 8), pkt[1] = (uint8_t)t->rport;
    pkt[2] = (uint8_t)(t->lport >> 8), pkt[3] = (uint8_t)t->lport;
    uint32_t ack = t->snd_nxt;
    for (int i = 0; i < 4; i++) pkt[4 + i] = (uint8_t)(seq >> (24 - 8 * i)), pkt[8 + i] = (uint8_t)(ack >> (24 - 8 * i));
    pkt[12] = 5 << 4;
    pkt[13] = (uint8_t)(flags | 16);   // ACK
    pkt[14] = 0xFF, pkt[15] = 0xFF;    // window
    memcpy(pkt + 20, data, len);
    uint16_t c = net::checksum(pkt, 20 + len, net::pseudo_sum(t->rip, t->lip, net::PROTO_TCP, (uint32_t)(20 + len)));
    memcpy(pkt + 16, &c, 2);
    net::tcp_input(nullptr, t->rip, t->lip, pkt, 20 + len);
}

KTEST("late", net_tcp_out_of_order) {
    sched::MutexGuard g(net::g_lock);
    net::Tcb* t = net::tcp_create();
    KEXPECT(t);
    // an established connection from a TEST-NET peer; our ACKs to it go nowhere
    t->lip = net::Addr::v4(net::make_ip(192, 0, 2, 2));
    t->rip = net::Addr::v4(net::make_ip(192, 0, 2, 1));
    t->lport = 40001;
    t->rport = 40002;
    t->irs = 999;
    t->rcv_nxt = 1000;
    t->iss = 5000;
    t->snd_una = t->snd_nxt = t->snd_max = 5001;
    t->snd_wnd = 65535;
    t->mss = 1460;
    t->cwnd = 2920;
    t->ssthresh = 65535;
    t->state = net::TcpState::Established;
    const char* S = "abcdefghijklmnopqrstuvwxyz0123";
    feed(t, 1010, 0, S + 10, 10);          // a hole before it
    bool held = t->rlen == 0 && t->nooo == 1 && t->rcv_nxt == 1000;
    feed(t, 1025, 1, S + 25, 5);           // with FIN, behind a second hole
    bool fin_waits = !t->fin_rcvd && t->nooo == 2 && t->state == net::TcpState::Established;
    feed(t, 1000, 0, S, 10);               // fills the first hole
    bool first = t->rlen == 20 && t->rcv_nxt == 1020 && t->nooo == 1;
    feed(t, 1018, 0, S + 18, 7);           // overlaps what is there, fills the second hole
    uint8_t out[64] = {};
    int64_t got = net::tcp_recv(t, out, sizeof out, true, false);
    bool done = got == 30 && memcmp(out, S, 30) == 0 && t->fin_rcvd && t->rcv_nxt == 1031 &&
                t->state == net::TcpState::CloseWait && t->nooo == 0;
    kern::kprintf("  held %d fin_waits %d first %d got %d done %d\n", held, fin_waits, first, (int)got, done);
    // let the timer free it
    t->state = net::TcpState::Closed;
    t->rtx_deadline = 0;
    t->user_closed = true;
    KEXPECT(held && fin_waits && first && done);
    return true;
}
