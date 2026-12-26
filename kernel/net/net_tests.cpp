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


// ---------------------------------------------------------------- TCP options, window scaling, SACK
// Segments TCP sends go to a capture buffer instead of the network.
struct Captured {
    uint32_t seq, ack;
    uint16_t flags, window;
    size_t len;             // payload bytes
    uint8_t opt[40];
    size_t optlen;
};
static Captured g_cap[16];
static int g_ncap;

static void capture(const uint8_t* s, size_t len) {
    Captured& c = g_cap[g_ncap % 16];
    g_ncap++;
    size_t hl = (size_t)(s[12] >> 4) * 4;
    c.seq = (uint32_t)s[4] << 24 | s[5] << 16 | s[6] << 8 | s[7];
    c.ack = (uint32_t)s[8] << 24 | s[9] << 16 | s[10] << 8 | s[11];
    c.flags = s[13] & 0x3F;
    c.window = (uint16_t)(s[14] << 8 | s[15]);
    c.len = len - hl;
    c.optlen = hl - 20;
    memcpy(c.opt, s + 20, c.optlen);
}
static const Captured& last_cap() { return g_cap[(g_ncap - 1) % 16]; }

// The option `kind` in a captured segment: its bytes after kind and length, or null.
static const uint8_t* cap_option(const Captured& c, uint8_t kind, uint8_t* len) {
    for (size_t i = 0; i < c.optlen;) {
        if (c.opt[i] == 0) break;
        if (c.opt[i] == 1) { i++; continue; }
        if (c.opt[i] == kind) { *len = c.opt[i + 1]; return c.opt + i + 2; }
        i += c.opt[i + 1];
    }
    return nullptr;
}

static void put32(uint8_t* p, uint32_t v) { p[0] = (uint8_t)(v >> 24), p[1] = (uint8_t)(v >> 16), p[2] = (uint8_t)(v >> 8), p[3] = (uint8_t)v; }

// A segment from rip:rport to lip:lport, with options.
static void segment(const net::Addr& rip, const net::Addr& lip, uint16_t rport, uint16_t lport, uint32_t seq, uint32_t ack,
                    uint16_t flags, uint16_t win, const uint8_t* opt, size_t olen, const char* data, size_t len) {
    uint8_t pkt[20 + 40 + 64];
    memset(pkt, 0, 20);
    pkt[0] = (uint8_t)(rport >> 8), pkt[1] = (uint8_t)rport;
    pkt[2] = (uint8_t)(lport >> 8), pkt[3] = (uint8_t)lport;
    put32(pkt + 4, seq);
    put32(pkt + 8, ack);
    size_t hl = 20 + olen;
    pkt[12] = (uint8_t)((hl / 4) << 4);
    pkt[13] = (uint8_t)flags;
    pkt[14] = (uint8_t)(win >> 8), pkt[15] = (uint8_t)win;
    memcpy(pkt + 20, opt, olen);
    memcpy(pkt + hl, data, len);
    uint16_t c = net::checksum(pkt, hl + len, net::pseudo_sum(rip, lip, net::PROTO_TCP, (uint32_t)(hl + len)));
    memcpy(pkt + 16, &c, 2);
    net::tcp_input(nullptr, rip, lip, pkt, hl + len);
}

KTEST("late", net_tcp_window_scale_and_sack_options) {
    sched::MutexGuard g(net::g_lock);
    g_ncap = 0;
    net::g_tcp_tx_hook = capture;
    net::Addr peer = net::Addr::v4(net::make_ip(192, 0, 2, 1)), us = net::Addr::v4(net::make_ip(192, 0, 2, 2));
    net::Tcb* l = net::tcp_create();
    KEXPECT(l && net::tcp_listen(l, 40021, 4, net::FAM_V4) == 0);
    // a SYN offering MSS 1460, window scale 7 and SACK
    const uint8_t syn_opt[] = {2, 4, 0x05, 0xB4, 1, 3, 3, 7, 1, 1, 4, 2};
    segment(peer, us, 40022, 40021, 7000, 0, 2, 65535, syn_opt, sizeof syn_opt, nullptr, 0);
    const Captured& sa = last_cap();
    uint8_t ol = 0;
    const uint8_t* ws = cap_option(sa, 3, &ol);
    bool synack = g_ncap == 1 && sa.flags == 0x12 && sa.ack == 7001 && sa.window == 65535 && ws && ol == 3 &&
                  ws[0] == net::TCP_WSCALE && cap_option(sa, 4, &ol) && ol == 2;
    // the handshake's ACK with window 100, scaled by 7: 12800 bytes
    uint32_t iss = sa.seq;
    segment(peer, us, 40022, 40021, 7001, iss + 1, 16, 100, nullptr, 0, nullptr, 0);
    net::Tcb* c = nullptr;
    KEXPECT(net::tcp_accept(l, &c, true) == 0 && c);
    bool agreed = c->snd_wscale == 7 && c->rcv_wscale == net::TCP_WSCALE && c->sack_ok && c->snd_wnd == 12800 && c->mss == 1460;
    // data out of order: the ACK names the range held, and our window is scaled down
    segment(peer, us, 40022, 40021, 7011, iss + 1, 16, 100, nullptr, 0, "0123456789", 10);
    const Captured& d = last_cap();
    const uint8_t* sb = cap_option(d, 5, &ol);
    bool sack = d.ack == 7001 && sb && ol == 10 && sb[0] == 0 && sb[1] == 0 && sb[2] == 0x1B && sb[3] == 0x63 && // 7011
                sb[7] == 0x6D && d.window == (net::TCP_BUF >> net::TCP_WSCALE);                                   // 7021
    // a SYN without options: the SYN-ACK offers none back, and nothing is scaled
    segment(peer, us, 40023, 40021, 9000, 0, 2, 65535, nullptr, 0, nullptr, 0);
    const Captured& plain = last_cap();
    bool none = plain.flags == 0x12 && plain.optlen == 4 && !cap_option(plain, 3, &ol) && !cap_option(plain, 4, &ol);
    kern::kprintf("  synack %d agreed %d sack %d none %d\n", synack, agreed, sack, none);
    net::g_tcp_tx_hook = nullptr;
    c->state = net::TcpState::Closed;
    c->rtx_deadline = 0;
    c->user_closed = true;
    net::tcp_close(l);
    KEXPECT(synack && agreed && sack && none);
    return true;
}

KTEST("late", net_tcp_sack_recovery) {
    sched::MutexGuard g(net::g_lock);
    g_ncap = 0;
    net::g_tcp_tx_hook = capture;
    net::Tcb* t = net::tcp_create();
    KEXPECT(t);
    t->lip = net::Addr::v4(net::make_ip(192, 0, 2, 2));
    t->rip = net::Addr::v4(net::make_ip(192, 0, 2, 1));
    t->lport = 40031;
    t->rport = 40032;
    t->irs = 999;
    t->rcv_nxt = 1000;
    t->iss = 5000;
    t->snd_una = t->snd_nxt = t->snd_max = 5001;
    t->snd_wnd = 65535;
    t->mss = 1000;
    t->cwnd = 10000;
    t->ssthresh = net::TCP_BUF;
    t->sack_ok = true;
    t->state = net::TcpState::Established;
    static uint8_t data[5000];
    KEXPECT(net::tcp_send(t, data, sizeof data, true) == 5000);
    bool sent = g_ncap == 5 && t->snd_nxt == 10001;
    // segments 5001 and 7001 are lost; the peer reports what it holds in three duplicate ACKs
    auto dupack = [&](int n, const uint32_t (*b)[2]) {
        uint8_t o[40] = {1, 1, 5, (uint8_t)(2 + 8 * n)};
        for (int i = 0; i < n; i++) put32(o + 4 + 8 * i, b[i][0]), put32(o + 8 + 8 * i, b[i][1]);
        segment(t->rip, t->lip, t->rport, t->lport, 1000, 5001, 16, 65535, o, 4 + 8 * n, nullptr, 0);
    };
    const uint32_t b1[][2] = {{6001, 7001}};
    const uint32_t b2[][2] = {{8001, 9001}, {6001, 7001}};
    const uint32_t b3[][2] = {{8001, 10001}, {6001, 7001}};
    dupack(1, b1);
    dupack(2, b2);
    bool waits = g_ncap == 5 && !t->in_recovery;
    dupack(2, b3);  // the third: fast retransmit of the first hole
    bool first = g_ncap == 6 && t->in_recovery && last_cap().seq == 5001 && last_cap().len == 1000 && t->nsacked == 2;
    dupack(2, b3);  // the next ACK sends the second hole, not data the peer has
    bool second = g_ncap == 7 && last_cap().seq == 7001 && last_cap().len == 1000;
    dupack(2, b3);  // no hole left
    bool nothing = g_ncap == 7;
    segment(t->rip, t->lip, t->rport, t->lport, 1000, 10001, 16, 65535, nullptr, 0, nullptr, 0);
    bool repaired = !t->in_recovery && t->nsacked == 0 && t->slen == 0 && t->snd_una == 10001 && t->retransmits == 2;
    kern::kprintf("  sent %d waits %d first %d second %d nothing %d repaired %d\n", sent, waits, first, second, nothing, repaired);
    net::g_tcp_tx_hook = nullptr;
    t->state = net::TcpState::Closed;
    t->rtx_deadline = 0;
    t->user_closed = true;
    KEXPECT(sent && waits && first && second && nothing && repaired);
    return true;
}
