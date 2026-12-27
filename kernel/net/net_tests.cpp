// Network integration tests (QEMU user networking: DHCP server and gateway at 10.0.2.2).
#include "core/ktest.h"
#include "core/time.h"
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

// ---------------------------------------------------------------- IPv6 extension headers
// A packet from ::1 to ::1: next header, extension headers, then 8 bytes of upper layer.
static size_t pkt6(uint8_t* p, uint8_t next, const uint8_t* ext, size_t elen) {
    memset(p, 0, 40 + elen + 8);
    size_t plen = elen + 8;
    p[0] = 0x60, p[4] = (uint8_t)(plen >> 8), p[5] = (uint8_t)plen, p[6] = next, p[7] = 64;
    p[23] = 1, p[39] = 1;
    if (elen) memcpy(p + 40, ext, elen);
    return 40 + plen;
}

KTEST("late", net_ip6_extension_headers) {
    uint8_t p[128];
    net::Ip6Walk w;
    auto walk = [&](uint8_t next, const uint8_t* ext, size_t elen, bool mcast = false) {
        size_t n = pkt6(p, next, ext, elen);
        memset(&w, 0, sizeof w);
        return net::ip6_walk(p, n, mcast, &w);
    };
    auto param = [&](int r, uint8_t code, uint32_t ptr) { return r == net::IP6_PARAM && w.code == code && w.ptr == ptr; };
    bool plain = walk(net::PROTO_UDP, nullptr, 0) == net::IP6_DELIVER && w.next == net::PROTO_UDP && w.off == 40;
    // Hop-by-Hop (router alert, PadN), then Destination Options (Pad1s), then UDP
    const uint8_t chain[] = {60, 0, 5, 2, 0, 0, 1, 0, net::PROTO_UDP, 0, 0, 0, 0, 0, 0, 0};
    bool skipped = walk(0, chain, sizeof chain) == net::IP6_DELIVER && w.next == net::PROTO_UDP && w.off == 56;
    // a Routing header: ignored with no segments left, otherwise refused (we forward nothing)
    const uint8_t rt0[] = {net::PROTO_TCP, 0, 4, 0, 0, 0, 0, 0}, rt1[] = {net::PROTO_TCP, 0, 0, 1, 0, 0, 0, 0};
    bool routing = walk(43, rt0, 8) == net::IP6_DELIVER && w.next == net::PROTO_TCP && w.off == 48 &&
                   param(walk(43, rt1, 8), 0, 42);
    // unknown options: the top two bits of their type say what to do
    uint8_t opt[] = {net::PROTO_UDP, 0, 0, 1, 0, 1, 1, 0};
    auto with = [&](uint8_t type, bool mcast) { opt[2] = type; return walk(60, opt, 8, mcast); };
    bool options = with(0x3E, false) == net::IP6_DELIVER && with(0x7E, false) == net::IP6_DROP &&
                   param(with(0xBE, false), 2, 42) && param(with(0xBE, true), 2, 42) &&
                   param(with(0xFE, false), 2, 42) && with(0xFE, true) == net::IP6_DROP;
    // Hop-by-Hop anywhere but first, unknown next headers (AH among them), No Next Header
    const uint8_t hop2[] = {0, 0, 1, 4, 0, 0, 0, 0}, unk[] = {253, 0, 1, 4, 0, 0, 0, 0};
    bool next = param(walk(60, hop2, 8), 1, 40) && param(walk(60, unk, 8), 1, 40) && param(walk(51, nullptr, 0), 1, 6) &&
                walk(59, nullptr, 0) == net::IP6_DROP && walk(253, nullptr, 0, true) == net::IP6_DROP;
    // malformed: a header longer than the packet, an option past its header
    const uint8_t longer[] = {net::PROTO_UDP, 5, 1, 4, 0, 0, 0, 0}, over[] = {net::PROTO_UDP, 0, 1, 9, 0, 0, 0, 0};
    bool malformed = walk(60, longer, 8) == net::IP6_DROP && walk(60, over, 8) == net::IP6_DROP;
    // a Fragment header behind Destination Options
    const uint8_t frag[] = {44, 0, 1, 4, 0, 0, 0, 0};
    bool fragment = walk(60, frag, 8) == net::IP6_FRAGMENT && w.next == 44 && w.off == 48;
    // through the network layer: an unknown next header from ::1 is answered
    sched::MutexGuard g(net::g_lock);
    uint32_t before = net::g_icmp6_param_sent;
    size_t n = pkt6(p, 253, nullptr, 0);
    net::ipv6_input(net::loopback_if(), p, n);
    bool answered = net::g_icmp6_param_sent == before + 1;
    kern::kprintf("  plain %d skipped %d routing %d options %d next %d malformed %d fragment %d answered %d\n", plain,
                  skipped, routing, options, next, malformed, fragment, answered);
    KEXPECT(plain && skipped && routing && options && next && malformed && fragment && answered);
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

// ---------------------------------------------------------------- TCP timestamps (RFC 7323)
static uint32_t opt32(const uint8_t* p) { return (uint32_t)p[0] << 24 | p[1] << 16 | p[2] << 8 | p[3]; }

KTEST("late", net_tcp_timestamps) {
    sched::MutexGuard g(net::g_lock);
    g_ncap = 0;
    net::g_tcp_tx_hook = capture;
    net::Addr peer = net::Addr::v4(net::make_ip(192, 0, 2, 1)), us = net::Addr::v4(net::make_ip(192, 0, 2, 2));
    net::Tcb* l = net::tcp_create();
    KEXPECT(l && net::tcp_listen(l, 40041, 4, net::FAM_V4) == 0);
    // a SYN offering MSS 1460, SACK, timestamps (TSval 1000) and window scale 7
    const uint8_t syn_opt[] = {2, 4, 0x05, 0xB4, 4, 2, 8, 10, 0, 0, 0x03, 0xE8, 0, 0, 0, 0, 1, 3, 3, 7};
    segment(peer, us, 40042, 40041, 7000, 0, 2, 65535, syn_opt, sizeof syn_opt, nullptr, 0);
    const Captured& sa = last_cap();
    uint8_t ol = 0;
    const uint8_t* ts = cap_option(sa, 8, &ol);
    bool synack = sa.flags == 0x12 && ts && ol == 10 && opt32(ts + 4) == 1000;
    uint32_t iss = sa.seq, our_ts = ts ? opt32(ts) : 0;
    uint8_t o[12] = {1, 1, 8, 10};
    auto stamp = [&](uint32_t val, uint32_t ecr) { put32(o + 4, val), put32(o + 8, ecr); };
    stamp(1001, our_ts);
    segment(peer, us, 40042, 40041, 7001, iss + 1, 16, 1000, o, 12, nullptr, 0);
    net::Tcb* c = nullptr;
    KEXPECT(net::tcp_accept(l, &c, true) == 0 && c);
    bool agreed = c->ts_ok && c->mss == 1448 && c->ts_recent == 1001;
    // data in sequence: taken, its TSval kept; every segment we send carries a timestamp
    stamp(1002, our_ts);
    segment(peer, us, 40042, 40041, 7001, iss + 1, 16, 1000, o, 12, "hello", 5);
    const Captured& a1 = last_cap();
    const uint8_t* ts1 = cap_option(a1, 8, &ol);
    bool data = c->rcv_nxt == 7006 && c->ts_recent == 1002 && a1.ack == 7006 && ts1 && opt32(ts1 + 4) == 1002;
    // an old duplicate (TSval behind ts_recent) is dropped, with an ACK
    int before = g_ncap;
    stamp(900, our_ts);
    segment(peer, us, 40042, 40041, 7006, iss + 1, 16, 1000, o, 12, "world", 5);
    bool paws = c->rcv_nxt == 7006 && c->rlen == 5 && g_ncap == before + 1 && last_cap().ack == 7006;
    // the RTT comes from the echoed timestamp: one sent "40 ms ago" gives a sample of about 40
    KEXPECT(net::tcp_send(c, (const uint8_t*)"abc", 3, true) == 3);
    const Captured& d = last_cap();
    const uint8_t* ts2 = cap_option(d, 8, &ol);
    bool stamped = d.len == 3 && d.optlen == 12 && ts2;
    stamp(1003, (ts2 ? opt32(ts2) : 0) - 40);
    segment(peer, us, 40042, 40041, 7006, iss + 4, 16, 1000, o, 12, nullptr, 0);
    bool rtt = c->snd_una == iss + 4 && c->srtt >= 40 && c->srtt < 90;
    kern::kprintf("  synack %d agreed %d data %d paws %d stamped %d rtt %d (srtt %u)\n", synack, agreed, data, paws,
                  stamped, rtt, (unsigned)c->srtt);
    net::g_tcp_tx_hook = nullptr;
    c->state = net::TcpState::Closed;
    c->rtx_deadline = 0;
    c->user_closed = true;
    net::tcp_close(l);
    KEXPECT(synack && agreed && data && paws && stamped && rtt);
    return true;
}

// ---------------------------------------------------------------- path MTU discovery
static net::Tcb* sender(const net::Addr& lip, const net::Addr& rip, uint16_t lport, uint16_t rport) {
    net::Tcb* t = net::tcp_create();
    if (!t) return nullptr;
    t->lip = lip;
    t->rip = rip;
    t->lport = lport;
    t->rport = rport;
    t->irs = 999;
    t->rcv_nxt = 1000;
    t->iss = 5000;
    t->snd_una = t->snd_nxt = t->snd_max = 5001;
    t->snd_wnd = 65535;
    t->mss = 1460;
    t->cwnd = 10000;
    t->ssthresh = net::TCP_BUF;
    t->state = net::TcpState::Established;
    return t;
}

KTEST("late", net_tcp_path_mtu) {
    sched::MutexGuard g(net::g_lock);
    g_ncap = 0;
    net::g_tcp_tx_hook = capture;
    // IPv4: a router answers our 1500-byte segments with "fragmentation needed", MTU 1280
    net::Addr rip = net::Addr::v4(net::make_ip(192, 0, 2, 9)), lip = net::Addr::v4(net::make_ip(192, 0, 2, 2));
    net::Tcb* t = sender(lip, rip, 40051, 40052);
    KEXPECT(t);
    static uint8_t data[3000];
    KEXPECT(net::tcp_send(t, data, sizeof data, true) == 3000);
    bool sent = g_ncap == 3 && g_cap[0].len == 1460;
    auto too_big = [&](uint32_t seq, uint16_t mtu) {
        uint8_t m[8 + 20 + 8] = {3, 4, 0, 0, 0, 0, (uint8_t)(mtu >> 8), (uint8_t)mtu};
        uint8_t* ip = m + 8;
        ip[0] = 0x45, ip[2] = 1500 >> 8, ip[3] = 1500 & 0xFF, ip[9] = net::PROTO_TCP;
        put32(ip + 12, lip.to_v4()), put32(ip + 16, rip.to_v4());
        ip[20] = 40051 >> 8, ip[21] = 40051 & 0xFF, ip[22] = 40052 >> 8, ip[23] = 40052 & 0xFF;
        put32(ip + 24, seq);
        net::icmp_frag_needed(m, sizeof m);
    };
    too_big(99999, 576);   // not a sequence number in flight: ignored
    bool forged = t->mss == 1460 && net::pmtu_get(rip) == 0 && g_ncap == 3;
    too_big(5001, 1280);   // the MSS shrinks and what was in flight goes again at once
    bool shrunk = t->mss == 1240 && net::pmtu_get(rip) == 1280 && net::ip_mtu_payload(rip) == 1260 && g_ncap == 6 &&
                  g_cap[3].seq == 5001 && g_cap[3].len == 1240 && g_cap[5].len == 520 && t->snd_nxt == 8001;
    t->state = net::TcpState::Closed;
    t->rtx_deadline = 0;
    t->user_closed = true;
    // IPv6: Packet Too Big, MTU 1300
    uint8_t a6[16] = {0x20, 0x01, 0x0d, 0xb8, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 9};
    uint8_t l6[16] = {0x20, 0x01, 0x0d, 0xb8, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 2};
    net::Addr r6 = net::Addr::v6(a6), s6 = net::Addr::v6(l6);
    net::Tcb* t6 = sender(s6, r6, 40053, 40054);
    KEXPECT(t6);
    KEXPECT(net::tcp_send(t6, data, 2000, true) == 2000);
    uint8_t m[8 + 40 + 8] = {2, 0, 0, 0, 0, 0, 1300 >> 8, 1300 & 0xFF};
    m[8] = 0x60, m[8 + 6] = net::PROTO_TCP;
    memcpy(m + 8 + 8, l6, 16);
    memcpy(m + 8 + 24, a6, 16);
    m[48] = 40053 >> 8, m[49] = 40053 & 0xFF, m[50] = 40054 >> 8, m[51] = 40054 & 0xFF;
    put32(m + 52, 5001);
    net::icmp6_too_big(m, sizeof m);
    bool v6 = t6->mss == 1240 && net::pmtu_get(r6) == 1300 && net::ip_mtu_payload(r6) == 1260;
    t6->state = net::TcpState::Closed;
    t6->rtx_deadline = 0;
    t6->user_closed = true;
    kern::kprintf("  sent %d forged %d shrunk %d v6 %d (mss %u)\n", sent, forged, shrunk, v6, t6->mss);
    net::g_tcp_tx_hook = nullptr;
    KEXPECT(sent && forged && shrunk && v6);
    return true;
}

// Packetization-layer path MTU discovery: probes raise a lowered MSS again; lost probes narrow
// the search without a congestion response; two timeouts in a row halve the MSS.
KTEST("late", net_tcp_plpmtud) {
    sched::MutexGuard g(net::g_lock);
    g_ncap = 0;
    net::g_tcp_tx_hook = capture;
    net::Addr lip = net::Addr::v4(net::make_ip(192, 0, 2, 2));
    auto prober = [&](uint8_t host, uint16_t lport) {
        net::Tcb* t = sender(lip, net::Addr::v4(net::make_ip(192, 0, 2, host)), lport, (uint16_t)(lport + 1));
        if (t) t->mss = 1240, t->mss_max = 1460, t->probe_at = 1;   // lowered earlier; a search is due
        return t;
    };
    auto ack = [&](net::Tcb* t, uint32_t n) {
        segment(t->rip, lip, t->rport, t->lport, 1000, n, 16, 65535, nullptr, 0, nullptr, 0);
    };
    auto done = [](net::Tcb* t) { t->state = net::TcpState::Closed, t->rtx_deadline = 0, t->user_closed = true; };
    static uint8_t data[8000];
    // 1. the first probe is as large as the link allows; its ACK raises the MSS and clears the
    //    path MTU cache entry that had lowered it
    net::Tcb* t = prober(19, 40061);
    KEXPECT(t);
    net::pmtu_set(t->rip, 1280);
    KEXPECT(net::tcp_send(t, data, 4000, true) == 4000);
    bool probed = g_ncap == 4 && g_cap[0].len == 1460 && g_cap[1].len == 1240 && g_cap[3].len == 60 &&
                  t->probe_len == 1460 && t->probe_seq == 5001;
    ack(t, 5001 + 1460);
    bool raised = t->mss == 1460 && t->probe_raises == 1 && net::pmtu_get(t->rip) == 0 && !t->probe_at;
    ack(t, 9001);
    done(t);
    // 2. three duplicate ACKs at the probe: it is resent in normal segments, cwnd is kept, and
    //    the next probe is halfway between what works and what failed
    g_ncap = 0;
    net::Tcb* t2 = prober(29, 40063);
    KEXPECT(t2);
    KEXPECT(net::tcp_send(t2, data, 4000, true) == 4000);
    for (int i = 0; i < 3; i++) ack(t2, 5001);
    bool lost = t2->probe_len == 0 && t2->probe_hi == 1459 && t2->mss == 1240 && t2->cwnd == 10000 &&
                last_cap().seq == 5001 && last_cap().len == 1240;
    ack(t2, 9001);
    g_ncap = 0;
    KEXPECT(net::tcp_send(t2, data, 2000, true) == 2000);
    bool halfway = !t2->in_recovery && t2->cwnd == 10000 && g_ncap == 2 && g_cap[0].len == 1350 &&
                   t2->probe_len == 1350;
    ack(t2, 9001 + 1350);
    bool search = t2->mss == 1350 && t2->probe_lo == 1350 && t2->probe_hi == 1459 && t2->probe_raises == 1;
    ack(t2, 11001);
    done(t2);
    // 3. an ICMP "too big" for the probe: the upper bound comes from the router's MTU
    g_ncap = 0;
    net::Tcb* t3 = prober(39, 40065);
    KEXPECT(t3);
    KEXPECT(net::tcp_send(t3, data, 3000, true) == 3000);
    uint8_t m[8 + 20 + 8] = {3, 4, 0, 0, 0, 0, 1400 >> 8, 1400 & 0xFF};
    m[8] = 0x45, m[10] = 1500 >> 8, m[11] = 1500 & 0xFF, m[17] = net::PROTO_TCP;
    put32(m + 20, lip.to_v4()), put32(m + 24, t3->rip.to_v4());
    m[28] = 40065 >> 8, m[29] = 40065 & 0xFF, m[30] = 40066 >> 8, m[31] = 40066 & 0xFF;
    put32(m + 32, 5001);
    net::icmp_frag_needed(m, sizeof m);
    bool icmp = t3->probe_len == 0 && t3->probe_hi == 1360 && t3->mss == 1240 && net::pmtu_get(t3->rip) == 1400 &&
                g_ncap == 6 && g_cap[3].seq == 5001 && g_cap[3].len == 1240 && g_cap[5].len == 520;
    done(t3);
    // 4. a black hole: the second timeout in a row halves the MSS
    g_ncap = 0;
    net::Tcb* t4 = sender(lip, net::Addr::v4(net::make_ip(192, 0, 2, 49)), 40067, 40068);
    KEXPECT(t4);
    t4->mss_max = 1460;
    KEXPECT(net::tcp_send(t4, data, 3000, true) == 3000);
    t4->rtx_deadline = 1;
    net::tcp_timer(kern::uptime_ms());
    bool first = t4->mss == 1460 && last_cap().seq == 5001 && last_cap().len == 1460 && !t4->blackholes;
    t4->rtx_deadline = 1;
    net::tcp_timer(kern::uptime_ms());
    bool hole = t4->mss == 730 && t4->blackholes == 1 && last_cap().seq == 5001 && last_cap().len == 730 &&
                t4->probe_at > kern::uptime_ms();
    done(t4);
    kern::kprintf("  probed %d raised %d lost %d halfway %d search %d icmp %d first %d hole %d\n", probed, raised,
                  lost, halfway, search, icmp, first, hole);
    net::g_tcp_tx_hook = nullptr;
    KEXPECT(probed && raised && lost && halfway && search && icmp && first && hole);
    return true;
}

// Checksum offload in the stack, with fake interfaces: one that takes frames with the
// TCP/UDP checksum left for it (NETIF_TX_CSUM) and one that does not.
static uint8_t g_off_frame[2048];
static size_t g_off_len;
static unsigned g_off_css, g_off_cso;
static bool g_off_used;
static int off_transmit(net::NetIf*, const void* f, size_t len) {
    memcpy(g_off_frame, f, len < sizeof g_off_frame ? len : sizeof g_off_frame);
    g_off_len = len, g_off_used = false;
    return 0;
}
static int off_transmit_csum(net::NetIf*, const void* f, size_t len, unsigned css, unsigned cso) {
    memcpy(g_off_frame, f, len < sizeof g_off_frame ? len : sizeof g_off_frame);
    g_off_len = len, g_off_css = css, g_off_cso = cso, g_off_used = true;
    return 0;
}

// An IPv4 packet of protocol proto with an L4 segment of len bytes whose checksum field holds
// the folded pseudo-header sum, as a sender asking for offload leaves it.
static size_t offload_packet(uint8_t* p, uint8_t proto, size_t len, net::ip4 src, net::ip4 dst) {
    memset(p, 0, 20 + len);
    p[0] = 0x45, p[2] = (uint8_t)((20 + len) >> 8), p[3] = (uint8_t)(20 + len), p[8] = 64, p[9] = proto;
    put32(p + 12, src), put32(p + 16, dst);
    uint16_t c = net::checksum(p, 20);
    memcpy(p + 10, &c, 2);
    uint8_t* l4 = p + 20;
    for (size_t i = 0; i < len; i++) l4[i] = (uint8_t)(i * 7 + 3);
    l4[0] = 0x12, l4[1] = 0x34, l4[2] = 0x56, l4[3] = 0x78;
    size_t at = proto == net::PROTO_TCP ? 16 : 6;
    if (proto == net::PROTO_UDP) l4[4] = (uint8_t)(len >> 8), l4[5] = (uint8_t)len;
    else l4[12] = 0x50;
    uint32_t ps = net::pseudo_sum(net::Addr::v4(src), net::Addr::v4(dst), proto, (uint32_t)len);
    uint16_t f = (uint16_t)~net::checksum_finish(ps);
    memcpy(l4 + at, &f, 2);
    return 20 + len;
}

static bool l4_valid(const uint8_t* ip, size_t len) {
    uint8_t proto = ip[9];
    net::ip4 src = (net::ip4)ip[12] << 24 | ip[13] << 16 | ip[14] << 8 | ip[15];
    net::ip4 dst = (net::ip4)ip[16] << 24 | ip[17] << 16 | ip[18] << 8 | ip[19];
    uint32_t ps = net::pseudo_sum(net::Addr::v4(src), net::Addr::v4(dst), proto, (uint32_t)(len - 20));
    return net::checksum(ip + 20, len - 20, ps) == 0;
}

KTEST("late", net_tx_checksum_offload) {
    sched::MutexGuard g(net::g_lock);
    static const uint8_t mac[6] = {2, 0, 0, 0, 0, 0x49};
    net::NetIf soft = {};
    net::NetIf hard = {};
    soft.transmit = hard.transmit = off_transmit;
    hard.transmit_csum = off_transmit_csum;
    hard.features = net::NETIF_TX_CSUM;
    static uint8_t pkt[20 + 1000];
    net::ip4 a = net::make_ip(192, 0, 2, 2), b = net::make_ip(192, 0, 2, 9);
    static const uint8_t protos[] = {net::PROTO_UDP, net::PROTO_TCP};
    for (uint8_t proto : protos) {
        size_t at = 14 + 20 + (proto == net::PROTO_TCP ? 16 : 6);
        // the hardware path: the frame goes out unfinished, with the offsets
        size_t n = offload_packet(pkt, proto, 1000, a, b);
        net::g_tx_csum_proto = proto;
        KEXPECT(net::eth_send(&hard, mac, 0x0800, pkt, n) == 0);
        KEXPECT(g_off_used && g_off_len == 14 + n);
        KEXPECT(g_off_css == 14 + 20 && g_off_cso == at);
        KEXPECT(!memcmp(g_off_frame + 14, pkt, n));   // left for the hardware
        // the software path: the same request on an interface without the feature
        KEXPECT(net::eth_send(&soft, mac, 0x0800, pkt, n) == 0);
        KEXPECT(!g_off_used && g_off_len == 14 + n);
        KEXPECT(l4_valid(g_off_frame + 14, n));
        // queued packets (ARP pending) are finished before they wait
        memcpy(g_off_frame, pkt, n);
        net::tx_csum_finish_packet(g_off_frame, n);
        KEXPECT(l4_valid(g_off_frame, n));
        // no request: nothing touched
        net::g_tx_csum_proto = 0;
        KEXPECT(net::eth_send(&soft, mac, 0x0800, pkt, n) == 0);
        KEXPECT(!memcmp(g_off_frame + 14, pkt, n));
    }
    // a fragment (offset or MF set) is never handed over: its checksum covers the whole packet
    size_t n = offload_packet(pkt, net::PROTO_UDP, 600, a, b);
    pkt[6] = 0x20;   // MF
    net::g_tx_csum_proto = net::PROTO_UDP;
    KEXPECT(net::eth_send(&hard, mac, 0x0800, pkt, n) == 0);
    KEXPECT(!g_off_used);
    net::g_tx_csum_proto = 0;
    // a UDP checksum that comes out 0 is sent as 0xFFFF: add the checksum to a payload word
    // (ones' complement), which makes the sum 0xFFFF and the checksum 0
    n = offload_packet(pkt, net::PROTO_UDP, 64, a, b);
    net::g_tx_csum_proto = net::PROTO_UDP;
    uint8_t* c = net::tx_csum_finished_copy(pkt + 20, 64);
    KEXPECT(c != nullptr);
    if (c) {
        uint32_t w = (uint32_t)(pkt[28] << 8 | pkt[29]) + (uint32_t)(c[6] << 8 | c[7]);
        w = (w & 0xFFFF) + (w >> 16);
        pkt[28] = (uint8_t)(w >> 8), pkt[29] = (uint8_t)w;
        mm::kfree(c);
        c = net::tx_csum_finished_copy(pkt + 20, 64);
        KEXPECT(c && c[6] == 0xFF && c[7] == 0xFF);
        mm::kfree(c);
    }
    net::g_tx_csum_proto = 0;
    // the loopback interface offloads: no checksum is computed for local traffic
    KEXPECT(net::loopback_if()->features & net::NETIF_TX_CSUM);
    KEXPECT(net::tx_csum_offload(net::Addr::v4(net::make_ip(127, 0, 0, 1)), 1000));
    // the MTU range
    KEXPECT(net::set_link_mtu(&soft, 1279) == -MOS_EINVAL);
    KEXPECT(net::set_link_mtu(&soft, 1501) == -MOS_EINVAL);   // max_mtu 1500
    KEXPECT(net::set_link_mtu(&soft, 1400) == 0 && soft.mtu == 1400);
    kern::kprintf("  offload: frames handed to the fake card with css %u cso %u\n", g_off_css, g_off_cso);
    return true;
}
