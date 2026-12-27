// Ethernet, ARP, IPv4 and ICMP; receive queue and the network thread.
#include "drivers/devices.h"
#include "net/net.h"
#include "arch/arch.h"
#include "core/log.h"
#include "core/time.h"
#include "core/spinlock.h"
#include "mm/mm.h"
#include "mos_common.h"

namespace net {


sched::Mutex g_lock;
static NetIf* g_ifs[4];
static int g_nifs;

// ---------------------------------------------------------------- checksums
uint32_t checksum_partial(const void* data, size_t len, uint32_t sum) {
    const uint8_t* p = (const uint8_t*)data;
    while (len > 1) {
        sum += (uint32_t)(p[0] << 8 | p[1]);
        p += 2;
        len -= 2;
    }
    if (len) sum += (uint32_t)(p[0] << 8);
    return sum;
}
uint16_t checksum_finish(uint32_t sum) {
    while (sum >> 16) sum = (sum & 0xFFFF) + (sum >> 16);
    return htons((uint16_t)~sum);
}
uint16_t checksum(const void* data, size_t len, uint32_t initial) {
    return checksum_finish(checksum_partial(data, len, initial));
}
uint32_t pseudo_header_sum(ip4 src, ip4 dst, uint8_t proto, uint16_t len) {
    return (src >> 16) + (src & 0xFFFF) + (dst >> 16) + (dst & 0xFFFF) + proto + len;
}
uint32_t pseudo_sum(const Addr& src, const Addr& dst, uint8_t proto, uint32_t len) {
    if (src.is_v4() && dst.is_v4()) return pseudo_header_sum(src.to_v4(), dst.to_v4(), proto, (uint16_t)len);
    uint32_t s = checksum_partial(src.b, 16, 0);
    s = checksum_partial(dst.b, 16, s);
    return s + (len >> 16) + (len & 0xFFFF) + proto;
}

int ip_send_any(const Addr& dst, uint8_t proto, const void* payload, size_t len, const Addr& src) {
    if (dst.is_v4()) return ip_send(dst.to_v4(), proto, payload, len, src.is_v4() ? src.to_v4() : 0);
    if (src.is_v4()) return -MOS_EAFNOSUPPORT;
    return ip6_send(dst.b, proto, payload, len, src.unspecified() ? nullptr : src.b);
}

size_t ip_payload_max(const Addr& dst) {
    return dst.is_v4() ? 65535 - 20 : 65535;   // IPv6: a payload length up to 65535
}

// The MTU of the interface an IPv4 packet to dst leaves by.
static uint32_t link_mtu4(ip4 dst) {
    NetIf* nif = is_local(dst) ? loopback_if() : default_if();
    return nif ? nif->mtu : MTU;
}

size_t ip_mtu_payload(const Addr& dst) {
    if (!dst.is_v4()) return ip6_mtu_payload(dst.b);
    uint32_t link = link_mtu4(dst.to_v4());
    uint32_t p = is_local(dst.to_v4()) ? 0 : pmtu_get(dst);
    return (p && p < link ? p : link) - 20;
}

size_t ip_link_payload(const Addr& dst) { return dst.is_v4() ? link_mtu4(dst.to_v4()) - 20 : ip6_link_payload(dst.b); }

bool g_ip_dontfrag;

// ---------------------------------------------------------------- path MTU cache
struct PmtuEntry {
    Addr dst;
    uint32_t mtu;
    uint64_t expires;   // 0: free
};
static PmtuEntry g_pmtu[16];
static constexpr uint64_t PMTU_AGE_MS = 600000;

uint32_t pmtu_get(const Addr& dst) {
    uint64_t now = kern::uptime_ms();
    for (auto& e : g_pmtu) {
        if (!e.expires || !(e.dst == dst)) continue;
        if (now >= e.expires) { e.expires = 0; return 0; }   // aged out: try the full MTU again
        return e.mtu;
    }
    return 0;
}

void pmtu_set(const Addr& dst, uint32_t mtu) {
    uint64_t now = kern::uptime_ms();
    PmtuEntry* slot = nullptr;
    for (auto& e : g_pmtu) {
        if (e.expires && e.dst == dst) { slot = &e; break; }
        if (!slot || !e.expires || (slot->expires && e.expires < slot->expires)) slot = &e; // free or oldest
    }
    if (slot->expires && slot->dst == dst && now < slot->expires && slot->mtu <= mtu) return; // only ever lower
    slot->dst = dst;
    slot->mtu = mtu;
    slot->expires = now + PMTU_AGE_MS;
}

void pmtu_raise(const Addr& dst, uint32_t mtu) {
    uint64_t now = kern::uptime_ms();
    for (auto& e : g_pmtu) {
        if (!e.expires || !(e.dst == dst) || mtu <= e.mtu) continue;
        if (mtu >= ip_link_payload(dst) + (dst.is_v4() ? 20 : 40)) e.expires = 0; // the whole link MTU works
        else e.mtu = mtu, e.expires = now + PMTU_AGE_MS;
    }
}

bool source_address(const Addr& dst, Addr* src) {
    if (dst.is_v4()) {
        ip4 s = local_source(dst.to_v4());
        *src = Addr::v4(s);
        return s != 0;
    }
    const uint8_t* s = ip6_source(dst.b);
    if (!s) return false;
    *src = Addr::v6(s);
    return true;
}

// ---------------------------------------------------------------- headers
struct __attribute__((packed)) EthHdr {
    uint8_t dst[6], src[6];
    uint16_t type;
};
struct __attribute__((packed)) ArpPkt {
    uint16_t htype, ptype;
    uint8_t hlen, plen;
    uint16_t op;
    uint8_t sha[6];
    uint32_t spa;
    uint8_t tha[6];
    uint32_t tpa;
};
struct __attribute__((packed)) IpHdr {
    uint8_t ver_ihl, tos;
    uint16_t len, id, frag;
    uint8_t ttl, proto;
    uint16_t csum;
    uint32_t src, dst;
};
struct __attribute__((packed)) IcmpHdr {
    uint8_t type, code;
    uint16_t csum, id, seq;
};

constexpr uint16_t ETH_IP = 0x0800, ETH_ARP = 0x0806;

// ---------------------------------------------------------------- interfaces
void register_netif(NetIf* nif) {
    if (g_nifs < 4) g_ifs[g_nifs++] = nif;
}
NetIf* default_if() { return g_nifs ? g_ifs[0] : nullptr; }

// The loopback interface: not in g_ifs (it is never the default interface); its frames go
// straight back into the receive queue and are handled by the net thread like any other.
static int lo_transmit(NetIf* nif, const void* frame, size_t len);
static NetIf g_lo = {"lo", {0, 0, 0, 0, 0, 0}, LOOPBACK, 0xFF000000, 0, 0, true, false, lo_transmit, nullptr,
                     nullptr, 0, 0, 0, 0, 0};
NetIf* loopback_if() { return &g_lo; }

bool is_local(ip4 a) {
    if ((a >> 24) == 127) return true;
    for (int i = 0; i < g_nifs; i++)
        if (a && g_ifs[i]->ip == a) return true;
    return false;
}

ip4 local_source(ip4 dst) {
    if ((dst >> 24) == 127) return LOOPBACK;
    if (is_local(dst)) return dst;
    NetIf* nif = default_if();
    return nif && nif->up ? nif->ip : 0;
}
int netif_count() { return g_nifs; }
NetIf* netif_get(int i) { return i >= 0 && i < g_nifs ? g_ifs[i] : nullptr; }

// ---------------------------------------------------------------- checksum offload
uint8_t g_tx_csum_proto;
bool g_rx_csum_ok;
uint64_t g_tx_csum_offloaded;

static size_t csum_field(uint8_t proto) { return proto == PROTO_TCP ? 16 : 6; }

bool tx_csum_offload(const Addr& dst, size_t len) {
    bool local = dst.is_v4() ? is_local(dst.to_v4()) : ip6_is_local(dst.b);
    NetIf* nif = local ? loopback_if() : default_if();
    if (!nif || !nif->transmit_csum || !(nif->features & NETIF_TX_CSUM)) return false;
    return len <= (g_ip_dontfrag ? ip_link_payload(dst) : ip_mtu_payload(dst));
}

// Finish a checksum left for the hardware: the field holds the pseudo-header sum, so the sum
// over the segment as it stands is the answer.
static void l4_csum_finish(uint8_t* l4, size_t len, uint8_t proto) {
    size_t at = csum_field(proto);
    if (len < at + 2) return;
    uint16_t c = checksum(l4, len);
    if (proto == PROTO_UDP && !c) c = 0xFFFF;   // 0 means "no checksum" in UDP
    memcpy(l4 + at, &c, 2);
}

// Where the TCP/UDP header of an unfragmented IP packet of protocol proto starts, or 0.
static size_t l4_offset(const uint8_t* ip, size_t len, uint8_t proto) {
    if (len >= 20 && (ip[0] >> 4) == 4) {
        size_t ihl = (size_t)(ip[0] & 0xF) * 4;
        if (ip[9] != proto || ((ip[6] << 8 | ip[7]) & 0x3FFF) || ihl < 20 || len < ihl + csum_field(proto) + 2) return 0;
        return ihl;
    }
    if (len >= 40 + csum_field(proto) + 2 && (ip[0] >> 4) == 6 && ip[6] == proto) return 40;
    return 0;
}

void tx_csum_finish_packet(uint8_t* ip, size_t len) {
    if (!g_tx_csum_proto) return;
    size_t off = l4_offset(ip, len, g_tx_csum_proto);
    if (off) l4_csum_finish(ip + off, len - off, g_tx_csum_proto);
}

uint8_t* tx_csum_finished_copy(const void* l4, size_t len) {
    uint8_t* c = (uint8_t*)mm::kmalloc(len ? len : 1);
    if (!c) return nullptr;
    memcpy(c, l4, len);
    l4_csum_finish(c, len, g_tx_csum_proto);
    return c;
}

int eth_send(NetIf* nif, const uint8_t dst[6], uint16_t type, const void* payload, size_t len) {
    uint8_t small[MTU + sizeof(EthHdr)];
    if (len > nif->mtu && len > MTU) return -MOS_EINVAL;
    uint8_t* frame = len <= MTU ? small : (uint8_t*)mm::kmalloc(sizeof(EthHdr) + len);
    if (!frame) return -MOS_ENOMEM;
    EthHdr* e = (EthHdr*)frame;
    memcpy(e->dst, dst, 6);
    memcpy(e->src, nif->mac, 6);
    e->type = htons(type);
    memcpy(frame + sizeof(EthHdr), payload, len);
    uint8_t proto = g_tx_csum_proto;
    size_t l4 = proto && (type == ETH_IP || type == 0x86DD) ? l4_offset(frame + sizeof(EthHdr), len, proto) : 0;
    int r;
    if (l4 && nif->transmit_csum && (nif->features & NETIF_TX_CSUM)) {
        unsigned css = (unsigned)(sizeof(EthHdr) + l4);
        r = nif->transmit_csum(nif, frame, sizeof(EthHdr) + len, css, css + (unsigned)csum_field(proto));
        if (r == 0) g_tx_csum_offloaded++;
    } else {
        if (l4) l4_csum_finish(frame + sizeof(EthHdr) + l4, len - l4, proto);
        r = nif->transmit(nif, frame, sizeof(EthHdr) + len);
    }
    if (r == 0) {
        nif->tx_packets++;
        nif->tx_bytes += sizeof(EthHdr) + len;
    }
    if (frame != small) mm::kfree(frame);
    return r;
}

// ---------------------------------------------------------------- ARP
// Packets held per unresolved neighbour: room for every fragment of a 64 KiB datagram.
constexpr int ARP_PENDING = 48;
struct Pending {
    uint8_t* data;
    size_t len;
};
struct ArpEntry {
    ip4 ip;
    uint8_t mac[6];
    bool valid;
    uint64_t updated, last_request;
    int requests;
    Pending pending[ARP_PENDING];
    int npending;
};
static ArpEntry g_arp[32];
static const uint8_t k_bcast[6] = {0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF};

static ArpEntry* arp_find(ip4 ip) {
    for (auto& e : g_arp)
        if (e.ip == ip && (e.valid || e.npending || e.requests)) return &e;
    return nullptr;
}

static ArpEntry* arp_slot(ip4 ip) {
    ArpEntry* e = arp_find(ip);
    if (e) return e;
    ArpEntry* oldest = &g_arp[0];
    for (auto& x : g_arp) {
        if (!x.valid && !x.npending && !x.requests) { oldest = &x; break; }
        if (x.updated < oldest->updated) oldest = &x;
    }
    for (int i = 0; i < oldest->npending; i++) mm::kfree(oldest->pending[i].data);
    memset(oldest, 0, sizeof *oldest);
    oldest->ip = ip;
    return oldest;
}

static void arp_request(NetIf* nif, ip4 ip) {
    ArpPkt a;
    a.htype = htons(1);
    a.ptype = htons(ETH_IP);
    a.hlen = 6;
    a.plen = 4;
    a.op = htons(1);
    memcpy(a.sha, nif->mac, 6);
    a.spa = htonl(nif->ip);
    memset(a.tha, 0, 6);
    a.tpa = htonl(ip);
    eth_send(nif, k_bcast, ETH_ARP, &a, sizeof a);
}

static void arp_input(NetIf* nif, const uint8_t* data, size_t len) {
    if (len < sizeof(ArpPkt)) return;
    const ArpPkt* a = (const ArpPkt*)data;
    if (ntohs(a->htype) != 1 || ntohs(a->ptype) != ETH_IP) return;
    ip4 spa = ntohl(a->spa), tpa = ntohl(a->tpa);
    uint16_t op = ntohs(a->op);
    // learn the sender (if we are the target or already know it)
    ArpEntry* e = arp_find(spa);
    if (!e && tpa == nif->ip && nif->ip) e = arp_slot(spa);
    if (e) {
        memcpy(e->mac, a->sha, 6);
        e->valid = true;
        e->updated = kern::uptime_ms();
        e->requests = 0;
        for (int i = 0; i < e->npending; i++) {
            eth_send(nif, e->mac, ETH_IP, e->pending[i].data, e->pending[i].len);
            mm::kfree(e->pending[i].data);
        }
        e->npending = 0;
    }
    if (op == 1 && tpa == nif->ip && nif->ip) {
        ArpPkt r;
        r.htype = htons(1);
        r.ptype = htons(ETH_IP);
        r.hlen = 6;
        r.plen = 4;
        r.op = htons(2);
        memcpy(r.sha, nif->mac, 6);
        r.spa = htonl(nif->ip);
        memcpy(r.tha, a->sha, 6);
        r.tpa = a->spa;
        eth_send(nif, a->sha, ETH_ARP, &r, sizeof r);
    }
}

static void arp_timer(uint64_t now) {
    NetIf* nif = default_if();
    if (!nif) return;
    for (auto& e : g_arp) {
        if (e.valid || !e.npending) continue;
        if (now - e.last_request < 1000) continue;
        if (++e.requests > 3) { // give up: drop queued packets
            for (int i = 0; i < e.npending; i++) mm::kfree(e.pending[i].data);
            e.npending = 0;
            e.requests = 0;
            continue;
        }
        e.last_request = now;
        arp_request(nif, e.ip);
    }
}

// ---------------------------------------------------------------- IPv4
static uint16_t g_ip_id = 1;

// Hand one built packet (at most MTU bytes; ownership passes) to the link: loopback,
// broadcast, or the next hop once ARP has resolved it.
static int ip_deliver(NetIf* nif, bool local, ip4 dst, uint8_t* pkt, size_t total) {
    int r = 0;
    if (local) {
        r = eth_send(nif, nif->mac, ETH_IP, pkt, total);
        mm::kfree(pkt);
        return r;
    }
    if (dst == BROADCAST || (nif->mask && (dst | nif->mask) == BROADCAST && (dst & nif->mask) == (nif->ip & nif->mask))) {
        r = eth_send(nif, k_bcast, ETH_IP, pkt, total);
        mm::kfree(pkt);
        return r;
    }
    ip4 hop = (nif->mask && (dst & nif->mask) == (nif->ip & nif->mask)) || !nif->gw ? dst : nif->gw;
    ArpEntry* e = arp_slot(hop);
    if (e->valid) {
        r = eth_send(nif, e->mac, ETH_IP, pkt, total);
        mm::kfree(pkt);
        return r;
    }
    if (e->npending < ARP_PENDING) {
        tx_csum_finish_packet(pkt, total);   // sent later, outside the offload request
        e->pending[e->npending++] = {pkt, total};
    } else {
        mm::kfree(pkt);
    }
    if (!e->requests) {
        e->requests = 1;
        e->last_request = kern::uptime_ms();
        e->updated = e->last_request;
        arp_request(nif, hop);
    }
    return 0;
}

// Send a packet; one larger than the path MTU goes as fragments of (MTU - 20) & ~7 bytes.
int ip_send(ip4 dst, uint8_t proto, const void* payload, size_t len, ip4 src) {
    bool local = is_local(dst);
    NetIf* nif = local ? &g_lo : default_if();
    if (!nif || !nif->up) return -MOS_ENETUNREACH;
    if (!src) src = local_source(dst);
    if (len + sizeof(IpHdr) > 65535) return -MOS_EMSGSIZE;
    size_t room = local || g_ip_dontfrag ? nif->mtu - sizeof(IpHdr) : ip_mtu_payload(Addr::v4(dst));
    if (g_ip_dontfrag && len > room) return -MOS_EMSGSIZE;
    bool fragment = len > room;
    uint8_t* finished = nullptr;   // fragments cannot have their checksum offloaded
    if (fragment && g_tx_csum_proto) {
        finished = tx_csum_finished_copy(payload, len);
        if (!finished) return -MOS_ENOMEM;
        payload = finished;
    }
    size_t chunk = fragment ? room & ~(size_t)7 : len;
    uint16_t id = g_ip_id++;
    int result = 0;
    for (size_t off = 0; off < len || off == 0; off += chunk) {
        size_t n = len - off < chunk ? len - off : chunk;
        bool more = off + n < len;
        uint8_t* pkt = (uint8_t*)mm::kmalloc(sizeof(IpHdr) + n);
        if (!pkt) {
            mm::kfree(finished);
            return -MOS_ENOMEM;
        }
        IpHdr* h = (IpHdr*)pkt;
        h->ver_ihl = 0x45;
        h->tos = 0;
        h->len = htons((uint16_t)(sizeof(IpHdr) + n));
        h->id = htons(id);
        // a whole packet goes with "don't fragment"; fragments carry their offset in 8-byte units
        h->frag = htons(fragment ? (uint16_t)((off / 8) | (more ? 0x2000 : 0)) : 0x4000);
        h->ttl = 64;
        h->proto = proto;
        h->csum = 0;
        h->src = htonl(src);
        h->dst = htonl(dst);
        h->csum = checksum(h, sizeof(IpHdr));
        memcpy(pkt + sizeof(IpHdr), (const uint8_t*)payload + off, n);
        int r = ip_deliver(nif, local, dst, pkt, sizeof(IpHdr) + n);
        if (r && !result) result = r;
        if (!more) break;
    }
    mm::kfree(finished);
    return result;
}

// ---------------------------------------------------------------- ICMP
struct PingWait {
    uint16_t id, seq;
    bool done;
    uint64_t sent;
    uint32_t rtt;
    sched::CondVar cv;
};
static PingWait* g_ping[8];

static void icmp_input(NetIf*, ip4 src, const uint8_t* data, size_t len) {
    if (len < sizeof(IcmpHdr) || checksum(data, len) != 0) return;
    const IcmpHdr* h = (const IcmpHdr*)data;
    if (h->type == 8) { // echo request -> reply
        uint8_t* r = (uint8_t*)mm::kmalloc(len);
        if (!r) return;
        memcpy(r, data, len);
        IcmpHdr* rh = (IcmpHdr*)r;
        rh->type = 0;
        rh->csum = 0;
        rh->csum = checksum(r, len);
        ip_send(src, PROTO_ICMP, r, len);
        mm::kfree(r);
    } else if (h->type == 3 && h->code == 4) {
        icmp_frag_needed(data, len);
    } else if (h->type == 0) {
        for (auto* w : g_ping) {
            if (w && !w->done && ntohs(h->id) == w->id && ntohs(h->seq) == w->seq) {
                w->done = true;
                w->rtt = (uint32_t)(kern::uptime_ms() - w->sent);
                w->cv.broadcast();
            }
        }
    }
}

// A router could not forward a packet of ours with "don't fragment" set: the message carries
// the next hop's MTU (0 from old routers: then the next plateau below the packet's length,
// RFC 1191) and the start of the packet. Values under 576 are raised to it, so a forged
// message cannot shrink segments to nothing. A TCP segment must match a connection's
// sequence space before the MTU is believed.
void icmp_frag_needed(const uint8_t* icmp, size_t len) {
    if (len < sizeof(IcmpHdr) + sizeof(IpHdr) + 8) return;
    const IpHdr* in = (const IpHdr*)(icmp + sizeof(IcmpHdr));
    size_t ihl = (in->ver_ihl & 0xF) * 4;
    if ((in->ver_ihl >> 4) != 4 || ihl < sizeof(IpHdr) || len < sizeof(IcmpHdr) + ihl + 8) return;
    uint32_t mtu = (uint32_t)(icmp[6] << 8 | icmp[7]);
    if (!mtu) {
        static const uint32_t plateaus[] = {1492, 1006, 576};
        uint32_t sent = ntohs(in->len);
        mtu = 576;
        for (uint32_t p : plateaus) if (p < sent) { mtu = p; break; }
    }
    if (mtu < 576) mtu = 576;
    if (mtu >= link_mtu4(ntohl(in->dst))) return;
    Addr dst = Addr::v4(ntohl(in->dst));
    const uint8_t* l4 = icmp + sizeof(IcmpHdr) + ihl;
    if (in->proto == PROTO_TCP && !tcp_path_mtu(dst, l4, mtu - (uint32_t)sizeof(IpHdr))) return;
    pmtu_set(dst, mtu);
}

int ping(ip4 dst, uint16_t seq, uint32_t timeout_ms, uint32_t* rtt_ms) {
    PingWait w;
    w.id = 0x4D53;
    w.seq = seq;
    w.done = false;
    sched::MutexGuard g(g_lock);
    int slot = -1;
    for (int i = 0; i < 8; i++) if (!g_ping[i]) { slot = i; break; }
    if (slot < 0) return -MOS_EAGAIN;
    g_ping[slot] = &w;
    uint8_t pkt[sizeof(IcmpHdr) + 32];
    IcmpHdr* h = (IcmpHdr*)pkt;
    h->type = 8;
    h->code = 0;
    h->id = htons(w.id);
    h->seq = htons(seq);
    for (int i = 0; i < 32; i++) pkt[sizeof(IcmpHdr) + i] = (uint8_t)('a' + i % 26);
    h->csum = 0;
    h->csum = checksum(pkt, sizeof pkt);
    w.sent = kern::uptime_ms();
    int r = ip_send(dst, PROTO_ICMP, pkt, sizeof pkt);
    uint64_t deadline = w.sent + timeout_ms;
    while (r == 0 && !w.done) {
        uint64_t now = kern::uptime_ms();
        if (now >= deadline) break;
        w.cv.wait_for(g_lock, deadline - now);
    }
    g_ping[slot] = nullptr;
    if (r) return r;
    if (!w.done) return -MOS_ETIMEDOUT;
    if (rtt_ms) *rtt_ms = w.rtt;
    return 0;
}

static void ip_input(NetIf* nif, const uint8_t* data, size_t len) {
    if (len < sizeof(IpHdr)) return;
    const IpHdr* h = (const IpHdr*)data;
    size_t ihl = (h->ver_ihl & 0xF) * 4;
    if ((h->ver_ihl >> 4) != 4 || ihl < 20 || len < ihl || checksum(h, ihl) != 0) return;
    size_t total = ntohs(h->len);
    if (total < ihl || total > len) return;
    ip4 src = ntohl(h->src), dst = ntohl(h->dst);
    if (nif == &g_lo) {
        if (!is_local(dst)) return;
    } else if (nif->ip && dst != nif->ip && dst != BROADCAST && (dst | nif->mask) != BROADCAST) {
        return;
    }
    uint16_t frag = ntohs(h->frag);
    if (frag & 0x3FFF) {   // a fragment: collect it, and go on with the whole packet once complete
        size_t whole_len;
        uint8_t* whole = reasm_add(Addr::v4(src), Addr::v4(dst), ntohs(h->id), h->proto, (size_t)(frag & 0x1FFF) * 8,
                                   frag & 0x2000, data + ihl, total - ihl, &whole_len);
        if (!whole) return;
        if (whole_len + sizeof(IpHdr) <= 65535) {
            uint8_t* pkt = (uint8_t*)mm::kmalloc(sizeof(IpHdr) + whole_len);
            if (pkt) {
                IpHdr* w = (IpHdr*)pkt;
                memcpy(w, h, sizeof(IpHdr));
                w->ver_ihl = 0x45;
                w->len = htons((uint16_t)(sizeof(IpHdr) + whole_len));
                w->frag = 0;
                w->csum = 0;
                w->csum = checksum(w, sizeof(IpHdr));
                memcpy(pkt + sizeof(IpHdr), whole, whole_len);
                mm::kfree(whole);
                ip_input(nif, pkt, sizeof(IpHdr) + whole_len);
                mm::kfree(pkt);
                return;
            }
        }
        mm::kfree(whole);
        return;
    }
    const uint8_t* payload = data + ihl;
    size_t plen = total - ihl;
    switch (h->proto) {
    case PROTO_ICMP: icmp_input(nif, src, payload, plen); break;
    case PROTO_UDP: udp_input(nif, Addr::v4(src), Addr::v4(dst), payload, plen); break;
    case PROTO_TCP: tcp_input(nif, Addr::v4(src), Addr::v4(dst), payload, plen); break;
    }
}

static void eth_input(NetIf* nif, const uint8_t* frame, size_t len) {
    if (len < sizeof(EthHdr)) return;
    const EthHdr* e = (const EthHdr*)frame;
    nif->rx_packets++;
    nif->rx_bytes += len;
    switch (ntohs(e->type)) {
    case ETH_ARP: arp_input(nif, frame + sizeof(EthHdr), len - sizeof(EthHdr)); break;
    case ETH_IP: ip_input(nif, frame + sizeof(EthHdr), len - sizeof(EthHdr)); break;
    case 0x86DD: ipv6_input(nif, frame + sizeof(EthHdr), len - sizeof(EthHdr)); break;
    }
}

// ---------------------------------------------------------------- receive queue + thread
static int lo_transmit(NetIf* nif, const void* frame, size_t len) {
    receive(nif, frame, len);
    return 0;
}
// Loopback "offload": the checksum is never computed, and the receiver is told not to look.
static int lo_transmit_csum(NetIf* nif, const void* frame, size_t len, unsigned, unsigned) {
    receive(nif, frame, len, true);
    return 0;
}

struct RxFrame {
    NetIf* nif;
    uint16_t len;
    bool csum_ok;
    int8_t jumbo;   // the jumbo pool slot holding the frame, or -1
    uint8_t data[1536];
};
static RxFrame* g_rxq;
static int g_rx_head, g_rx_count;
static constexpr int RXQ = 256;   // a full 256 KiB TCP window of 1460-byte segments on loopback fits
static kern::IrqSpinlock g_rx_lock;
// Frames above 1536 bytes (an MTU over 1500): a pool allocated by the first such MTU change.
static constexpr int JUMBO_SLOTS = 32;
static uint8_t* g_jumbo_pool;
static uint32_t g_jumbo_free;   // bit i: slot i is free
static sched::Semaphore g_net_wake(0);
static volatile bool g_wake_pending;

void wake_net_thread() {
    if (!__atomic_exchange_n(&g_wake_pending, true, __ATOMIC_ACQ_REL)) g_net_wake.up();
}

void receive(NetIf* nif, const void* frame, size_t len, bool csum_ok) {
    if (!frame || !len || !g_rxq || len > JUMBO_FRAME_MAX) return;
    {
        kern::IrqLockGuard g(g_rx_lock);
        bool big = len > sizeof(RxFrame::data);
        if (g_rx_count == RXQ || (big && !g_jumbo_free)) {
            nif->rx_dropped++;
            return;
        }
        RxFrame& f = g_rxq[(g_rx_head + g_rx_count++) % RXQ];
        f.nif = nif;
        f.len = (uint16_t)len;
        f.csum_ok = csum_ok;
        f.jumbo = -1;
        if (big) {
            f.jumbo = (int8_t)__builtin_ctz(g_jumbo_free);
            g_jumbo_free &= ~(1u << f.jumbo);
            memcpy(g_jumbo_pool + (size_t)f.jumbo * JUMBO_FRAME_MAX, frame, len);
        } else {
            memcpy(f.data, frame, len);
        }
    }
    wake_net_thread();
}

int set_link_mtu(NetIf* nif, uint32_t mtu) {
    if (mtu < 1280 || mtu > nif->max_mtu) return -MOS_EINVAL;
    if (mtu > MTU && !g_jumbo_pool) {
        uint8_t* pool = (uint8_t*)mm::kmalloc((size_t)JUMBO_SLOTS * JUMBO_FRAME_MAX);
        if (!pool) return -MOS_ENOMEM;
        kern::IrqLockGuard g(g_rx_lock);
        g_jumbo_pool = pool;
        g_jumbo_free = 0xFFFFFFFFu;
    }
    if (nif->set_mtu) {
        int r = nif->set_mtu(nif, mtu);
        if (r) return r > 0 ? -r : r;
    }
    nif->mtu = mtu;
    if (nif == default_if()) ipv6_set_link_mtu(mtu);
    return 0;
}

static void net_thread(void*) {
    static RxFrame frame;
    uint64_t last_timer = 0;
    for (;;) {
        g_net_wake.down_timeout(10);
        __atomic_store_n(&g_wake_pending, false, __ATOMIC_RELEASE);
        for (int i = 0; i < g_nifs; i++) // interrupt fallback
            if (g_ifs[i]->poll) g_ifs[i]->poll(g_ifs[i]);
        for (;;) {
            {
                kern::IrqLockGuard g(g_rx_lock);
                if (!g_rx_count) break;
                frame = g_rxq[g_rx_head];
                g_rx_head = (g_rx_head + 1) % RXQ;
                g_rx_count--;
            }
            sched::MutexGuard g(g_lock);
            const uint8_t* data = frame.jumbo < 0 ? frame.data : g_jumbo_pool + (size_t)frame.jumbo * JUMBO_FRAME_MAX;
            g_rx_csum_ok = frame.csum_ok;
            eth_input(frame.nif, data, frame.len);
            g_rx_csum_ok = false;
            if (frame.jumbo >= 0) {
                kern::IrqLockGuard rg(g_rx_lock);
                g_jumbo_free |= 1u << frame.jumbo;
            }
        }
        uint64_t now = kern::uptime_ms();
        if (now - last_timer >= 50) {
            last_timer = now;
            sched::MutexGuard g(g_lock);
            arp_timer(now);
            tcp_timer(now);
            ipv6_timer(now);
            reasm_timer(now);
        }
        unix_gc_poll(); // without g_lock: collecting may close TCP sockets
    }
}

static void configure_thread(void*) {
    NetIf* nif = default_if();
    if (!nif) return;
    for (int attempt = 0; attempt < 3; attempt++) {
        if (dhcp_configure(nif, 3000) == 0) return;
    }
    LOG("net", "DHCP failed; using QEMU user-network defaults 10.0.2.15/24");
    sched::MutexGuard g(g_lock);
    nif->ip = make_ip(10, 0, 2, 15);
    nif->mask = make_ip(255, 255, 255, 0);
    nif->gw = make_ip(10, 0, 2, 2);
    nif->dns = make_ip(10, 0, 2, 3);
}

void init() {
    g_lo.features = NETIF_TX_CSUM | NETIF_RX_CSUM;
    g_lo.transmit_csum = lo_transmit_csum;
    dev::probe_network();
    g_rxq = (RxFrame*)mm::kcalloc(RXQ, sizeof(RxFrame));
    sched::start(sched::create_kernel_thread("net", net_thread, nullptr, sched::PRIO_HIGH));
    if (!default_if()) {
        LOG("net", "no network interface (loopback only)");
        return;
    }
    sched::start(sched::create_kernel_thread("dhcp", configure_thread, nullptr));
}

} // namespace net
