// IPv6 basics on the default interface: a link-local address from the MAC (modified EUI-64)
// with duplicate address detection, neighbour discovery (neighbour cache, solicitations and
// advertisements), router solicitation and stateless address autoconfiguration (SLAAC) from
// router advertisements (prefix, default router, MTU, DNS server), ICMPv6 echo, and the
// network layer for UDP and TCP over IPv6. ::1 and the machine's own addresses are reached
// through the loopback interface "lo", also when there is no network card.
//
// Fragmentation: packets larger than the path MTU go out as fragments (a Fragment header,
// next header 44), and fragments received are reassembled (frag.cpp).
//
// Extension headers received (RFC 8200 4): Hop-by-Hop Options (first only), Destination
// Options and Routing headers are walked in any order before the Fragment header or the
// upper layer. Options are skipped, or by the top bits of their type the packet is dropped,
// with an ICMPv6 Parameter Problem (code 2) or without; a Routing header with segments left
// gets code 0 (this host forwards nothing), an unknown next header code 1, No Next Header
// ends the packet quietly. ICMPv6 errors are rate-limited (10 at once, one more per 100 ms)
// and never sent about multicast unless an option asks for it (RFC 4443 2.4).
//
// Not done: AH and ESP, sending extension headers other than Fragment, MLD reports (the NICs receive all multicast instead), privacy addresses,
// DHCPv6, neighbour unreachability detection and address lifetimes (an address lasts until
// a router withdraws it with a zero valid lifetime).
#include "net/net.h"
#include "arch/arch.h"
#include "core/log.h"
#include "core/time.h"
#include "mm/mm.h"
#include "mos_common.h"

namespace net {

constexpr uint16_t ETH_IP6 = 0x86DD;
constexpr uint8_t NH_ICMP6 = 58, NH_FRAG = 44, NH_HOP = 0, NH_ROUTING = 43, NH_NONE = 59, NH_DEST = 60;
constexpr uint8_t ICMP6_TOO_BIG = 2, ICMP6_PARAM = 4, ICMP6_ECHO_REQ = 128, ICMP6_ECHO_REP = 129, ND_RS = 133, ND_RA = 134, ND_NS = 135,
                  ND_NA = 136;

struct __attribute__((packed)) Ip6Hdr {
    uint32_t vtf;    // version 6, traffic class, flow label
    uint16_t plen;
    uint8_t next, hop;
    uint8_t src[16], dst[16];
};
struct __attribute__((packed)) Icmp6Hdr {
    uint8_t type, code;
    uint16_t csum;
};

static const uint8_t k_unspec[16] = {};
static const uint8_t k_all_nodes[16] = {0xFF, 2, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 1};
static const uint8_t k_all_routers[16] = {0xFF, 2, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 2};

static bool eq(const uint8_t* a, const uint8_t* b) { return memcmp(a, b, 16) == 0; }
static bool is_multicast(const uint8_t* a) { return a[0] == 0xFF; }
static bool is_link_local(const uint8_t* a) { return a[0] == 0xFE && (a[1] & 0xC0) == 0x80; }
static bool is_unspec(const uint8_t* a) { return eq(a, k_unspec); }
static const uint8_t k_loopback[16] = {0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 1};

static void solicited_node(const uint8_t* a, uint8_t out[16]) {
    static const uint8_t base[13] = {0xFF, 2, 0, 0, 0, 0, 0, 0, 0, 0, 0, 1, 0xFF};
    memcpy(out, base, 13);
    memcpy(out + 13, a + 13, 3);
}

// ---------------------------------------------------------------- per-interface state
struct Addr6 {
    uint8_t a[16];
    bool assigned;     // configured (tentative or usable)
    bool usable;       // DAD finished
    bool duplicate;    // DAD found another owner
    uint64_t dad_end;
};

static struct {
    NetIf* nif;
    bool started;
    Addr6 ll, global;
    int prefix_len;
    uint8_t router[16];
    bool have_router;
    uint8_t dns[16];
    bool have_dns;
    uint32_t mtu;
    int rs_sent;
    uint64_t last_rs;
} g6;

// ---------------------------------------------------------------- neighbour cache
struct Neighbor {
    uint8_t ip[16];
    uint8_t mac[6];
    bool valid;
    int requests;
    uint64_t updated, last_request;
    struct { uint8_t* data; size_t len; } pending[48];   // every fragment of a 64 KiB packet
    int npending;
};
static Neighbor g_nc[16];

static Neighbor* nc_find(const uint8_t* ip) {
    for (auto& n : g_nc)
        if ((n.valid || n.requests || n.npending) && eq(n.ip, ip)) return &n;
    return nullptr;
}

static Neighbor* nc_slot(const uint8_t* ip) {
    if (Neighbor* n = nc_find(ip)) return n;
    Neighbor* victim = &g_nc[0];
    for (auto& n : g_nc) {
        if (!n.valid && !n.requests && !n.npending) { victim = &n; break; }
        if (n.updated < victim->updated) victim = &n;
    }
    for (int i = 0; i < victim->npending; i++) mm::kfree(victim->pending[i].data);
    memset(victim, 0, sizeof *victim);
    memcpy(victim->ip, ip, 16);
    return victim;
}

// ---------------------------------------------------------------- sending
static uint16_t icmp6_checksum(const uint8_t* src, const uint8_t* dst, const void* msg, size_t len) {
    uint32_t sum = checksum_partial(src, 16, 0);
    sum = checksum_partial(dst, 16, sum);
    sum += (uint32_t)(len >> 16) + (uint32_t)(len & 0xFFFF);
    sum += NH_ICMP6;
    return checksum_finish(checksum_partial(msg, len, sum));
}

static void multicast_mac(const uint8_t* ip, uint8_t mac[6]) {
    mac[0] = mac[1] = 0x33;
    memcpy(mac + 2, ip + 12, 4);
}

// Build and send an IPv6 packet (g_lock held). `mac` given: send there directly.
static int ip6_xmit(NetIf* nif, const uint8_t* mac, const uint8_t* src, const uint8_t* dst, uint8_t next,
                    uint8_t hop, const void* payload, size_t len) {
    uint8_t small[MTU];
    if (len + sizeof(Ip6Hdr) > nif->mtu && len + sizeof(Ip6Hdr) > MTU) return -MOS_EMSGSIZE;
    uint8_t* pkt = len + sizeof(Ip6Hdr) <= MTU ? small : (uint8_t*)mm::kmalloc(sizeof(Ip6Hdr) + len);
    if (!pkt) return -MOS_ENOMEM;
    Ip6Hdr* h = (Ip6Hdr*)pkt;
    h->vtf = htonl(6u << 28);
    h->plen = htons((uint16_t)len);
    h->next = next;
    h->hop = hop;
    memcpy(h->src, src, 16);
    memcpy(h->dst, dst, 16);
    memcpy(pkt + sizeof(Ip6Hdr), payload, len);
    int r = eth_send(nif, mac, ETH_IP6, pkt, sizeof(Ip6Hdr) + len);
    if (pkt != small) mm::kfree(pkt);
    return r;
}

static void send_ns(NetIf* nif, const uint8_t* target, bool dad) {
    uint8_t msg[32] = {};
    msg[0] = ND_NS;
    memcpy(msg + 8, target, 16);
    size_t len = 24;
    if (!dad) {            // source link-layer address option
        msg[24] = 1;
        msg[25] = 1;
        memcpy(msg + 26, nif->mac, 6);
        len = 32;
    }
    uint8_t dst[16], mac[6];
    solicited_node(target, dst);
    multicast_mac(dst, mac);
    const uint8_t* src = dad ? k_unspec : (g6.global.usable && !is_link_local(target) ? g6.global.a : g6.ll.a);
    uint16_t c = icmp6_checksum(src, dst, msg, len);
    memcpy(msg + 2, &c, 2);
    ip6_xmit(nif, mac, src, dst, NH_ICMP6, 255, msg, len);
}

static void send_na(NetIf* nif, const uint8_t* target, const uint8_t* to, const uint8_t* to_mac, bool solicited) {
    uint8_t msg[32] = {};
    msg[0] = ND_NA;
    msg[4] = (uint8_t)((solicited ? 0x40 : 0) | 0x20);   // S, O
    memcpy(msg + 8, target, 16);
    msg[24] = 2;           // target link-layer address option
    msg[25] = 1;
    memcpy(msg + 26, nif->mac, 6);
    uint8_t mac[6];
    if (to_mac) memcpy(mac, to_mac, 6);
    else multicast_mac(to, mac);
    uint16_t c = icmp6_checksum(target, to, msg, sizeof msg);
    memcpy(msg + 2, &c, 2);
    ip6_xmit(nif, mac, target, to, NH_ICMP6, 255, msg, sizeof msg);
}

static void send_rs(NetIf* nif) {
    uint8_t msg[16] = {};
    msg[0] = ND_RS;
    msg[8] = 1;            // source link-layer address option
    msg[9] = 1;
    memcpy(msg + 10, nif->mac, 6);
    uint8_t mac[6];
    multicast_mac(k_all_routers, mac);
    uint16_t c = icmp6_checksum(g6.ll.a, k_all_routers, msg, sizeof msg);
    memcpy(msg + 2, &c, 2);
    ip6_xmit(nif, mac, g6.ll.a, k_all_routers, NH_ICMP6, 255, msg, sizeof msg);
}

static bool on_link(const uint8_t* dst) {
    if (is_link_local(dst)) return true;
    if (!g6.global.assigned || g6.prefix_len != 64) return false;
    return memcmp(dst, g6.global.a, 8) == 0;
}

static const uint8_t* source_for(const uint8_t* dst) {
    if (!is_link_local(dst) && !(is_multicast(dst) && (dst[1] & 0xF) <= 2) && g6.global.usable) return g6.global.a;
    return g6.ll.usable ? g6.ll.a : nullptr;
}

bool ip6_is_local(const uint8_t* a) {
    return eq(a, k_loopback) || (g6.ll.assigned && eq(a, g6.ll.a)) || (g6.global.assigned && eq(a, g6.global.a));
}

const uint8_t* ip6_source(const uint8_t* dst) {
    if (ip6_is_local(dst)) return dst;      // to ourselves: from the same address
    if (!g6.nif || !g6.nif->up) return nullptr;
    return source_for(dst);
}

// Before IPv6 starts: the interface's MTU.
static uint32_t link_mtu6() {
    if (g6.mtu) return g6.mtu;
    NetIf* nif = default_if();
    return nif ? nif->mtu : MTU;
}

size_t ip6_mtu_payload(const uint8_t* dst) {
    uint32_t link = link_mtu6();
    if (ip6_is_local(dst)) return loopback_if()->mtu - sizeof(Ip6Hdr);
    uint32_t p = pmtu_get(Addr::v6(dst));   // learned from a Packet Too Big
    return (p && p < link ? p : link) - sizeof(Ip6Hdr);
}

size_t ip6_link_payload(const uint8_t* dst) {
    if (ip6_is_local(dst)) return loopback_if()->mtu - sizeof(Ip6Hdr);
    return link_mtu6() - sizeof(Ip6Hdr);
}

void ipv6_set_link_mtu(uint32_t mtu) {
    if (g6.started) g6.mtu = mtu;
}

// Send one packet of at most the MTU to `dst`, resolving the next hop through the
// neighbour cache (g_lock held).
static int ip6_send_one(const uint8_t* dst, uint8_t next, const void* payload, size_t len, const uint8_t* src) {
    if (ip6_is_local(dst)) {   // loopback: through "lo", back into the receive queue
        if (!src) src = dst;
        return ip6_xmit(loopback_if(), loopback_if()->mac, src, dst, next, 64, payload, len);
    }
    NetIf* nif = g6.nif;
    if (!nif || !nif->up) return -MOS_ENETUNREACH;
    if (!src) src = source_for(dst);
    if (!src) return -MOS_EADDRNOTAVAIL;
    if (len + sizeof(Ip6Hdr) > g6.mtu) return -MOS_EMSGSIZE;
    if (is_multicast(dst)) {
        uint8_t mac[6];
        multicast_mac(dst, mac);
        return ip6_xmit(nif, mac, src, dst, next, 64, payload, len);
    }
    const uint8_t* hop = on_link(dst) ? dst : g6.have_router ? g6.router : nullptr;
    if (!hop) return -MOS_ENETUNREACH;
    Neighbor* n = nc_slot(hop);
    if (n->valid) return ip6_xmit(nif, n->mac, src, dst, next, 64, payload, len);
    // queue the packet until the neighbour answers
    if (n->npending < (int)(sizeof n->pending / sizeof n->pending[0])) {
        size_t total = sizeof(Ip6Hdr) + len;
        uint8_t* pkt = (uint8_t*)mm::kmalloc(total);
        if (!pkt) return -MOS_ENOMEM;
        Ip6Hdr* h = (Ip6Hdr*)pkt;
        h->vtf = htonl(6u << 28);
        h->plen = htons((uint16_t)len);
        h->next = next;
        h->hop = 64;
        memcpy(h->src, src, 16);
        memcpy(h->dst, dst, 16);
        memcpy(pkt + sizeof(Ip6Hdr), payload, len);
        tx_csum_finish_packet(pkt, total);   // sent later, outside the offload request
        n->pending[n->npending++] = {pkt, total};
    }
    if (!n->requests) {
        n->requests = 1;
        n->last_request = n->updated = kern::uptime_ms();
        send_ns(nif, hop, false);
    }
    return 0;
}

static uint32_t g_frag_id;

// Packet Too Big (RFC 8201): the MTU of the next link and as much of our packet as fits. The
// MTU is never taken below 1280, the IPv6 minimum; a TCP segment must match a connection
// (found behind any extension headers our packet carried).
void icmp6_too_big(const uint8_t* m, size_t len) {
    if (len < 8 + sizeof(Ip6Hdr) + 8) return;
    uint32_t mtu = (uint32_t)m[4] << 24 | m[5] << 16 | m[6] << 8 | m[7];
    const Ip6Hdr* in = (const Ip6Hdr*)(m + 8);
    if ((ntohl(in->vtf) >> 28) != 6) return;
    if (mtu < 1280) mtu = 1280;
    if (mtu >= (g6.mtu ? g6.mtu : MTU)) return;
    Addr dst = Addr::v6(in->dst);
    uint8_t next = in->next;
    size_t off = 8 + sizeof(Ip6Hdr);
    for (int i = 0; i < 8 && (next == NH_HOP || next == NH_DEST || next == NH_ROUTING || next == NH_FRAG); i++) {
        if (len < off + 8) return;
        if (next == NH_FRAG && (m[off + 2] << 8 | (m[off + 3] & 0xF8))) return;   // not the first fragment
        size_t hl = next == NH_FRAG ? 8 : (size_t)(m[off + 1] + 1) * 8;
        next = m[off];
        off += hl;
    }
    if (next == PROTO_TCP && (len < off + 8 || !tcp_path_mtu(dst, m + off, mtu - (uint32_t)sizeof(Ip6Hdr)))) return;
    pmtu_set(dst, mtu);
}

int ip6_walk(const uint8_t* p, size_t len, bool mcast, Ip6Walk* w) {
    if (len < sizeof(Ip6Hdr)) return IP6_DROP;
    uint8_t next = ((const Ip6Hdr*)p)->next;
    size_t off = sizeof(Ip6Hdr), at = 6;   // `at`: where the field naming `next` is
    auto problem = [&](uint8_t code, size_t ptr) {
        w->code = code;
        w->ptr = (uint32_t)ptr;
        return IP6_PARAM;
    };
    for (int n = 0; n < 16; n++) {
        switch (next) {
        case PROTO_TCP:
        case PROTO_UDP:
        case NH_ICMP6:
        case NH_FRAG:
            w->next = next;
            w->off = off;
            return next == NH_FRAG ? IP6_FRAGMENT : IP6_DELIVER;
        case NH_NONE: return IP6_DROP;
        case NH_HOP:
        case NH_DEST:
        case NH_ROUTING: {
            if (next == NH_HOP && off != sizeof(Ip6Hdr)) return mcast ? IP6_DROP : problem(1, at);
            if (len - off < 8) return IP6_DROP;
            size_t hl = (size_t)(p[off + 1] + 1) * 8;
            if (hl > len - off) return IP6_DROP;
            if (next == NH_ROUTING) {
                if (p[off + 3]) return mcast ? IP6_DROP : problem(0, off + 2);   // segments left: we route none
            } else {
                for (size_t i = off + 2, end = off + hl; i < end;) {
                    uint8_t type = p[i];
                    if (type == 0) { i++; continue; }   // Pad1
                    if (i + 2 > end || i + 2 + p[i + 1] > end) return IP6_DROP;
                    switch (type >> 6) {
                    case 0: break;   // PadN and unknown options to be skipped
                    case 1: return IP6_DROP;
                    case 2: return problem(2, i);
                    default: return mcast ? IP6_DROP : problem(2, i);
                    }
                    i += 2 + p[i + 1];
                }
            }
            at = off;
            next = p[off];
            off += hl;
            break;
        }
        default: return mcast ? IP6_DROP : problem(1, at);   // AH, ESP and what we do not know
        }
    }
    return IP6_DROP;
}

uint32_t g_icmp6_param_sent;
static uint32_t g_err_tokens = 10;
static uint64_t g_err_at;

static bool icmp6_error_allowed() {
    uint64_t now = kern::uptime_ms();
    uint64_t add = (now - g_err_at) / 100;
    if (add) {
        g_err_tokens = g_err_tokens + add > 10 ? 10 : g_err_tokens + (uint32_t)add;
        g_err_at += add * 100;
    }
    if (!g_err_tokens) return false;
    g_err_tokens--;
    return true;
}

// An ICMPv6 Parameter Problem about the packet `pkt` (len bytes from its IPv6 header) with as
// much of it as fits in the minimum MTU.
static void param_problem(const uint8_t* pkt, size_t len, uint8_t code, uint32_t ptr) {
    const Ip6Hdr* h = (const Ip6Hdr*)pkt;
    if (is_unspec(h->src) || is_multicast(h->src) || !icmp6_error_allowed()) return;
    size_t n = len < 1280 - sizeof(Ip6Hdr) - 8 ? len : 1280 - sizeof(Ip6Hdr) - 8;
    uint8_t* m = (uint8_t*)mm::kmalloc(8 + n);
    if (!m) return;
    m[0] = ICMP6_PARAM, m[1] = code, m[2] = m[3] = 0;
    m[4] = (uint8_t)(ptr >> 24), m[5] = (uint8_t)(ptr >> 16), m[6] = (uint8_t)(ptr >> 8), m[7] = (uint8_t)ptr;
    memcpy(m + 8, pkt, n);
    const uint8_t* src = is_multicast(h->dst) ? source_for(h->src) : h->dst;
    if (src) {
        uint16_t c = icmp6_checksum(src, h->src, m, 8 + n);
        memcpy(m + 2, &c, 2);
        if (ip6_send(h->src, NH_ICMP6, m, 8 + n, src) >= 0) g_icmp6_param_sent++;
    }
    mm::kfree(m);
}

// Send to `dst`; a packet larger than the path MTU goes as fragments, each with a Fragment
// header and (MTU - 48) & ~7 bytes of the payload.
int ip6_send(const uint8_t* dst, uint8_t next, const void* payload, size_t len, const uint8_t* src) {
    size_t room = g_ip_dontfrag ? ip6_link_payload(dst) : ip6_mtu_payload(dst);
    if (len <= room) return ip6_send_one(dst, next, payload, len, src);
    if (g_ip_dontfrag) return -MOS_EMSGSIZE;
    if (len > 65535) return -MOS_EMSGSIZE;   // the reassembled payload length (RFC 8200 4.5)
    if (!src) {
        src = ip6_source(dst);
        if (!src) return ip6_is_local(dst) || (g6.nif && g6.nif->up) ? -MOS_EADDRNOTAVAIL : -MOS_ENETUNREACH;
    }
    if (!g_frag_id) g_frag_id = (uint32_t)(arch::cycle_counter() >> 8) | 1;
    uint32_t id = g_frag_id++;
    size_t chunk = (room - 8) & ~(size_t)7;
    uint8_t* frag = (uint8_t*)mm::kmalloc(8 + chunk);
    uint8_t* finished = g_tx_csum_proto ? tx_csum_finished_copy(payload, len) : nullptr;   // no offload
    if (!frag || (g_tx_csum_proto && !finished)) {
        mm::kfree(frag);
        mm::kfree(finished);
        return -MOS_ENOMEM;
    }
    if (finished) payload = finished;
    int result = 0;
    for (size_t off = 0; off < len; off += chunk) {
        size_t n = len - off < chunk ? len - off : chunk;
        bool more = off + n < len;
        frag[0] = next;
        frag[1] = 0;
        uint16_t offlg = (uint16_t)(off | (more ? 1 : 0));   // offset in 8-byte units, shifted by 3
        frag[2] = (uint8_t)(offlg >> 8);
        frag[3] = (uint8_t)offlg;
        frag[4] = (uint8_t)(id >> 24);
        frag[5] = (uint8_t)(id >> 16);
        frag[6] = (uint8_t)(id >> 8);
        frag[7] = (uint8_t)id;
        memcpy(frag + 8, (const uint8_t*)payload + off, n);
        int r = ip6_send_one(dst, NH_FRAG, frag, 8 + n, src);
        if (r && !result) result = r;
    }
    mm::kfree(frag);
    mm::kfree(finished);
    return result;
}

static void nc_learn(NetIf* nif, const uint8_t* ip, const uint8_t* mac, bool create) {
    if (is_unspec(ip) || is_multicast(ip)) return;
    Neighbor* n = nc_find(ip);
    if (!n && !create) return;
    if (!n) n = nc_slot(ip);
    memcpy(n->mac, mac, 6);
    n->valid = true;
    n->requests = 0;
    n->updated = kern::uptime_ms();
    for (int i = 0; i < n->npending; i++) {
        eth_send(nif, n->mac, ETH_IP6, n->pending[i].data, n->pending[i].len);
        mm::kfree(n->pending[i].data);
    }
    n->npending = 0;
}

// ---------------------------------------------------------------- address setup
static void start_dad(Addr6& a, const uint8_t* addr) {
    memcpy(a.a, addr, 16);
    a.assigned = true;
    a.usable = false;
    a.duplicate = false;
    a.dad_end = kern::uptime_ms() + 1000;   // RetransTimer, one probe
    send_ns(g6.nif, addr, true);
}

static void interface_id(NetIf* nif, uint8_t out[16]) {   // modified EUI-64 in bytes 8..15
    out[8] = nif->mac[0] ^ 0x02;
    out[9] = nif->mac[1];
    out[10] = nif->mac[2];
    out[11] = 0xFF;
    out[12] = 0xFE;
    out[13] = nif->mac[3];
    out[14] = nif->mac[4];
    out[15] = nif->mac[5];
}

static void ipv6_start_locked() {
    NetIf* nif = default_if();
    if (!nif || !nif->up || g6.started) return;
    g6.nif = nif;
    g6.started = true;
    g6.mtu = nif->mtu;
    uint8_t ll[16] = {0xFE, 0x80};
    interface_id(nif, ll);
    start_dad(g6.ll, ll);
}

static void dad_failed(Addr6& a, const char* what) {
    if (!a.assigned || a.usable) return;
    a.duplicate = true;
    a.assigned = false;
    LOG("ipv6", "%s address is already in use on the link (duplicate address detection)", what);
}

static void addr_str(const uint8_t* a, char* out, size_t n) {   // full form, enough for the log
    size_t o = 0;
    for (int i = 0; i < 8 && o + 6 < n; i++)
        o += kern::ksnprintf(out + o, n - o, i ? ":%x" : "%x", (unsigned)(a[2 * i] << 8 | a[2 * i + 1]));
}

// ---------------------------------------------------------------- receiving
struct Ping6Wait {
    uint16_t id, seq;
    bool done;
    uint64_t sent;
    uint32_t rtt;
    sched::CondVar cv;
};
static Ping6Wait* g_ping6[8];

// Walk ND options; returns the link-layer address of option `type` (1 source, 2 target).
static const uint8_t* nd_lladdr(const uint8_t* opt, size_t len, uint8_t type) {
    while (len >= 8) {
        size_t olen = opt[1] * 8;
        if (!olen || olen > len) return nullptr;
        if (opt[0] == type && olen >= 8) return opt + 2;
        opt += olen;
        len -= olen;
    }
    return nullptr;
}

static void handle_ra(NetIf* nif, const Ip6Hdr* h, const uint8_t* m, size_t len) {
    if (len < 16 || !is_link_local(h->src)) return;
    uint16_t lifetime = (uint16_t)(m[6] << 8 | m[7]);
    const uint8_t* opt = m + 16;
    size_t olen = len - 16;
    if (const uint8_t* mac = nd_lladdr(opt, olen, 1)) nc_learn(nif, h->src, mac, true);
    if (lifetime) {
        if (!g6.have_router || !eq(g6.router, h->src)) {
            char s[48];
            addr_str(h->src, s, sizeof s);
            LOG("ipv6", "default router %s", s);
        }
        memcpy(g6.router, h->src, 16);
        g6.have_router = true;
    } else if (g6.have_router && eq(g6.router, h->src)) {
        g6.have_router = false;
    }
    while (olen >= 8) {
        size_t l = opt[1] * 8;
        if (!l || l > olen) break;
        if (opt[0] == 3 && l == 32) {                    // prefix information
            uint8_t plen = opt[2], flags = opt[3];
            uint32_t valid = (uint32_t)opt[4] << 24 | opt[5] << 16 | opt[6] << 8 | opt[7];
            const uint8_t* prefix = opt + 16;
            if ((flags & 0x40) && plen == 64 && !is_link_local(prefix) && !is_multicast(prefix)) {
                uint8_t a[16];
                memcpy(a, prefix, 8);
                interface_id(nif, a);
                if (!valid) {
                    if (g6.global.assigned && eq(g6.global.a, a)) g6.global.assigned = g6.global.usable = false;
                } else if (!g6.global.assigned && !g6.global.duplicate) {
                    g6.prefix_len = plen;
                    start_dad(g6.global, a);
                }
            }
        } else if (opt[0] == 5 && l == 8) {              // MTU
            uint32_t mtu = (uint32_t)opt[4] << 24 | opt[5] << 16 | opt[6] << 8 | opt[7];
            if (mtu >= 1280 && mtu <= g6.nif->mtu) g6.mtu = mtu;
        } else if (opt[0] == 25 && l >= 24) {            // recursive DNS server
            memcpy(g6.dns, opt + 8, 16);
            g6.have_dns = true;
        }
        opt += l;
        olen -= l;
    }
}

static void handle_ns(NetIf* nif, const Ip6Hdr* h, const uint8_t* m, size_t len) {
    if (len < 24) return;
    const uint8_t* target = m + 8;
    Addr6* mine = eq(target, g6.ll.a) && g6.ll.assigned ? &g6.ll
                  : g6.global.assigned && eq(target, g6.global.a) ? &g6.global : nullptr;
    if (!mine) return;
    bool from_dad = is_unspec(h->src);
    if (!mine->usable) {               // someone else probes the address we are probing
        if (from_dad) dad_failed(*mine, mine == &g6.ll ? "link-local" : "global");
        return;
    }
    const uint8_t* mac = nd_lladdr(m + 24, len - 24, 1);
    if (from_dad) {
        send_na(nif, target, k_all_nodes, nullptr, false);
        return;
    }
    if (mac) nc_learn(nif, h->src, mac, true);
    Neighbor* n = nc_find(h->src);
    send_na(nif, target, h->src, n && n->valid ? n->mac : mac, true);
}

static void handle_na(NetIf* nif, const uint8_t* m, size_t len) {
    if (len < 24) return;
    const uint8_t* target = m + 8;
    if (g6.ll.assigned && eq(target, g6.ll.a)) { dad_failed(g6.ll, "link-local"); return; }
    if (g6.global.assigned && eq(target, g6.global.a)) { dad_failed(g6.global, "global"); return; }
    if (const uint8_t* mac = nd_lladdr(m + 24, len - 24, 2)) nc_learn(nif, target, mac, false);
}

static bool for_us(const uint8_t* dst) {
    if (eq(dst, k_all_nodes)) return true;
    if (g6.ll.assigned && eq(dst, g6.ll.a)) return true;
    if (g6.global.assigned && eq(dst, g6.global.a)) return true;
    uint8_t sn[16];
    solicited_node(g6.ll.a, sn);
    if (eq(dst, sn)) return true;
    if (g6.global.assigned) {
        solicited_node(g6.global.a, sn);
        if (eq(dst, sn)) return true;
    }
    return false;
}

void ipv6_input(NetIf* nif, const uint8_t* data, size_t len) {
    bool lo = nif == loopback_if();
    if (len < sizeof(Ip6Hdr)) return;
    if (!lo && (!g6.started || nif != g6.nif)) return;
    const Ip6Hdr* h = (const Ip6Hdr*)data;
    if ((ntohl(h->vtf) >> 28) != 6) return;
    size_t plen = ntohs(h->plen);
    if (plen > len - sizeof(Ip6Hdr) || is_multicast(h->src)) return;
    if (lo ? !ip6_is_local(h->dst) : !for_us(h->dst)) return;
    if (eq(h->dst, k_loopback) && !lo) return;      // ::1 never arrives from the wire
    Ip6Walk wk;
    switch (ip6_walk(data, sizeof(Ip6Hdr) + plen, is_multicast(h->dst), &wk)) {
    case IP6_DROP: return;
    case IP6_PARAM: param_problem(data, sizeof(Ip6Hdr) + plen, wk.code, wk.ptr); return;
    }
    const uint8_t* up = data + wk.off;   // past the extension headers
    plen = sizeof(Ip6Hdr) + plen - wk.off;
    if (wk.next == NH_FRAG) {   // a fragment: collect it, and go on with the whole packet once complete
        if (plen < 8) return;
        const uint8_t* f = up;
        uint16_t offlg = (uint16_t)(f[2] << 8 | f[3]);
        uint32_t id = (uint32_t)f[4] << 24 | (uint32_t)f[5] << 16 | (uint32_t)f[6] << 8 | f[7];
        size_t whole_len;
        uint8_t* whole = reasm_add(Addr::v6(h->src), Addr::v6(h->dst), id, f[0], offlg & 0xFFF8, offlg & 1, f + 8,
                                   plen - 8, &whole_len);
        if (!whole) return;
        // the headers before the Fragment header were handled; a fragment inside a fragment or
        // Hop-by-Hop options after one are dropped, so this nests at most once
        uint8_t* pkt = f[0] == NH_FRAG || f[0] == NH_HOP ? nullptr : (uint8_t*)mm::kmalloc(sizeof(Ip6Hdr) + whole_len);
        if (pkt) {
            Ip6Hdr* w = (Ip6Hdr*)pkt;
            memcpy(w, h, sizeof(Ip6Hdr));
            w->next = f[0];
            w->plen = htons((uint16_t)whole_len);
            memcpy(pkt + sizeof(Ip6Hdr), whole, whole_len);
            ipv6_input(nif, pkt, sizeof(Ip6Hdr) + whole_len);
            mm::kfree(pkt);
        }
        mm::kfree(whole);
        return;
    }
    if (wk.next == PROTO_UDP || wk.next == PROTO_TCP) {
        if (is_multicast(h->dst) || is_unspec(h->src)) return;
        Addr src = Addr::v6(h->src), dst = Addr::v6(h->dst);
        if (wk.next == PROTO_UDP) udp_input(nif, src, dst, up, plen);
        else tcp_input(nif, src, dst, up, plen);
        return;
    }
    if (plen < sizeof(Icmp6Hdr)) return;   // ICMPv6
    const uint8_t* m = up;
    if (icmp6_checksum(h->src, h->dst, m, plen) != 0) return;
    uint8_t type = m[0];
    if (type >= ND_RS && type <= ND_NA && (lo || h->hop != 255 || m[1] != 0)) return;   // ND must be link-local
    switch (type) {
    case ICMP6_ECHO_REQ: {
        if (is_unspec(h->src)) return;
        uint8_t* r = (uint8_t*)mm::kmalloc(plen);
        if (!r) return;
        memcpy(r, m, plen);
        r[0] = ICMP6_ECHO_REP;
        r[2] = r[3] = 0;
        const uint8_t* src = is_multicast(h->dst) ? source_for(h->src) : h->dst;
        if (src) {
            uint16_t c = icmp6_checksum(src, h->src, r, plen);
            memcpy(r + 2, &c, 2);
            ip6_send(h->src, NH_ICMP6, r, plen, src);
        }
        mm::kfree(r);
        break;
    }
    case ICMP6_ECHO_REP:
        if (plen < 8) return;
        for (auto* w : g_ping6) {
            if (w && !w->done && (uint16_t)(m[4] << 8 | m[5]) == w->id && (uint16_t)(m[6] << 8 | m[7]) == w->seq) {
                w->done = true;
                w->rtt = (uint32_t)(kern::uptime_ms() - w->sent);
                w->cv.broadcast();
            }
        }
        break;
    case ICMP6_TOO_BIG: icmp6_too_big(m, plen); break;
    case ND_RA: handle_ra(nif, h, m, plen); break;
    case ND_NS: handle_ns(nif, h, m, plen); break;
    case ND_NA: handle_na(nif, m, plen); break;
    }
}

// ---------------------------------------------------------------- timer (g_lock held)
void ipv6_timer(uint64_t now) {
    if (!g6.started) {
        ipv6_start_locked();
        return;
    }
    NetIf* nif = g6.nif;
    Addr6* addrs[2] = {&g6.ll, &g6.global};
    for (Addr6* a : addrs) {
        if (a->assigned && !a->usable && now >= a->dad_end) {
            a->usable = true;
            char s[48];
            addr_str(a->a, s, sizeof s);
            LOG("ipv6", "%s address %s", a == &g6.ll ? "link-local" : "global", s);
        }
    }
    // router solicitation: up to 3, 4 s apart, once the link-local address is usable
    if (g6.ll.usable && !g6.have_router && g6.rs_sent < 3 && (!g6.rs_sent || now - g6.last_rs >= 4000)) {
        g6.rs_sent++;
        g6.last_rs = now;
        send_rs(nif);
    }
    for (auto& n : g_nc) {
        if (n.valid || !n.npending || now - n.last_request < 1000) continue;
        if (++n.requests > 3) {
            for (int i = 0; i < n.npending; i++) mm::kfree(n.pending[i].data);
            n.npending = 0;
            n.requests = 0;
            continue;
        }
        n.last_request = now;
        send_ns(nif, n.ip, false);
    }
}

// ---------------------------------------------------------------- API
int ping6(const uint8_t dst[16], uint16_t seq, uint32_t timeout_ms, uint32_t* rtt_ms) {
    Ping6Wait w;
    w.id = 0x4D36;
    w.seq = seq;
    w.done = false;
    sched::MutexGuard g(g_lock);
    int slot = -1;
    for (int i = 0; i < 8; i++) if (!g_ping6[i]) { slot = i; break; }
    if (slot < 0) return -MOS_EAGAIN;
    const uint8_t* src = ip6_is_local(dst) ? dst : source_for(dst);
    if (!src) return g6.nif ? -MOS_EADDRNOTAVAIL : -MOS_ENETUNREACH;
    g_ping6[slot] = &w;
    uint8_t pkt[8 + 32];
    pkt[0] = ICMP6_ECHO_REQ;
    pkt[1] = 0;
    pkt[2] = pkt[3] = 0;
    pkt[4] = (uint8_t)(w.id >> 8);
    pkt[5] = (uint8_t)w.id;
    pkt[6] = (uint8_t)(seq >> 8);
    pkt[7] = (uint8_t)seq;
    for (int i = 0; i < 32; i++) pkt[8 + i] = (uint8_t)('a' + i % 26);
    uint16_t c = icmp6_checksum(src, dst, pkt, sizeof pkt);
    memcpy(pkt + 2, &c, 2);
    w.sent = kern::uptime_ms();
    int r = ip6_send(dst, NH_ICMP6, pkt, sizeof pkt, src);
    uint64_t deadline = w.sent + timeout_ms;
    while (r == 0 && !w.done) {
        uint64_t now = kern::uptime_ms();
        if (now >= deadline) break;
        w.cv.wait_for(g_lock, deadline - now);
    }
    g_ping6[slot] = nullptr;
    if (r) return r;
    if (!w.done) return -MOS_ETIMEDOUT;
    if (rtt_ms) *rtt_ms = w.rtt;
    return 0;
}

void ipv6_info(mos_netinfo6* out) {
    sched::MutexGuard g(g_lock);
    memset(out, 0, sizeof *out);
    memcpy(out->link_local, g6.ll.a, 16);
    memcpy(out->global, g6.global.a, 16);
    memcpy(out->router, g6.router, 16);
    memcpy(out->dns, g6.dns, 16);
    out->prefix_len = (uint8_t)g6.prefix_len;
    out->mtu = g6.mtu;
    uint32_t f = 0;
    if (g6.ll.usable) f |= MOS_IN6_LL_OK;
    if (g6.global.assigned && g6.global.usable) f |= MOS_IN6_GLOBAL_OK;
    if (g6.have_router) f |= MOS_IN6_ROUTER;
    if (g6.have_dns) f |= MOS_IN6_DNS;
    if (g6.ll.duplicate || g6.global.duplicate) f |= MOS_IN6_DUPLICATE;
    if (g6.ll.assigned && !g6.ll.usable) f |= MOS_IN6_TENTATIVE;
    out->flags = f;
}

} // namespace net
