// MOS TCP/IP stack: shared definitions.
//
// Concurrency: all protocol state is protected by net::g_lock (a sleeping mutex).
// NIC interrupt handlers only queue received frames; the "net" kernel thread
// processes them and runs the protocol timers (TCP retransmission, TIME_WAIT,
// ARP retries). Blocking socket calls wait on condition variables tied to g_lock.
// Addresses and ports are kept in host byte order inside the stack.
#pragma once
#include <stdint.h>
#include <stddef.h>
#include <mos/net.h>
#include <mos/syscall.h>
#include "sched/sync.h"

namespace net {

using ip4 = uint32_t;

inline uint16_t htons(uint16_t v) { return __builtin_bswap16(v); }
inline uint16_t ntohs(uint16_t v) { return __builtin_bswap16(v); }
inline uint32_t htonl(uint32_t v) { return __builtin_bswap32(v); }
inline uint32_t ntohl(uint32_t v) { return __builtin_bswap32(v); }
inline ip4 make_ip(int a, int b, int c, int d) { return ((ip4)a << 24) | (b << 16) | (c << 8) | d; }

constexpr size_t MTU = 1500;
constexpr ip4 BROADCAST = 0xFFFFFFFF;
constexpr uint8_t PROTO_ICMP = 1, PROTO_TCP = 6, PROTO_UDP = 17;

// An address of either family. IPv4 addresses are kept IPv4-mapped (::ffff:a.b.c.d), so TCP,
// UDP and the sockets handle both families with one type; is_v4() tells them apart.
struct Addr {
    uint8_t b[16];
    static Addr v4(ip4 a) {
        Addr r{};
        r.b[10] = r.b[11] = 0xFF;
        r.b[12] = (uint8_t)(a >> 24);
        r.b[13] = (uint8_t)(a >> 16);
        r.b[14] = (uint8_t)(a >> 8);
        r.b[15] = (uint8_t)a;
        return r;
    }
    static Addr v6(const uint8_t* a) {
        Addr r;
        for (int i = 0; i < 16; i++) r.b[i] = a[i];
        return r;
    }
    bool is_v4() const {
        for (int i = 0; i < 10; i++) if (b[i]) return false;
        return b[10] == 0xFF && b[11] == 0xFF;
    }
    ip4 to_v4() const { return (ip4)b[12] << 24 | (ip4)b[13] << 16 | (ip4)b[14] << 8 | b[15]; }
    bool unspecified() const {   // :: or 0.0.0.0
        if (is_v4()) return to_v4() == 0;
        for (int i = 0; i < 16; i++) if (b[i]) return false;
        return true;
    }
    bool operator==(const Addr& o) const {
        for (int i = 0; i < 16; i++) if (b[i] != o.b[i]) return false;
        return true;
    }
    bool operator!=(const Addr& o) const { return !(*this == o); }
};

struct NetIf {
    char name[8];
    uint8_t mac[6];
    ip4 ip, mask, gw, dns;
    bool up;
    bool dhcp;
    int (*transmit)(NetIf* nif, const void* frame, size_t len);
    void (*poll)(NetIf* nif);   // optional: drain completed RX work (interrupt fallback)
    void* priv;
    uint64_t rx_packets, tx_packets, rx_bytes, tx_bytes, rx_dropped;
    uint32_t mtu = MTU;       // link MTU: the largest IP packet
    uint32_t max_mtu = MTU;   // the most set_link_mtu accepts
    uint32_t features = 0;    // NETIF_*
    // Optional (NETIF_TX_CSUM): send a frame whose TCP/UDP checksum the hardware fills in;
    // css is the frame offset of the TCP/UDP header, cso that of its checksum field, which
    // holds the folded pseudo-header sum.
    int (*transmit_csum)(NetIf* nif, const void* frame, size_t len, unsigned css, unsigned cso) = nullptr;
    int (*set_mtu)(NetIf* nif, unsigned mtu) = nullptr;   // optional: the driver's part of an MTU change
};
constexpr uint32_t NETIF_TX_CSUM = 1;   // transmit_csum works
constexpr uint32_t NETIF_RX_CSUM = 2;   // receive() may vouch for TCP/UDP checksums
constexpr size_t JUMBO_FRAME_MAX = 9216;   // the longest frame receive() takes (a 9000-byte MTU fits)

extern sched::Mutex g_lock;

// core (net.cpp)
void init();                                   // start the stack (after NIC drivers registered)
void register_netif(NetIf* nif);
NetIf* default_if();
// From drivers, any context. csum_ok: the hardware checked the TCP or UDP checksum and found
// it right. Frames longer than 1536 bytes are taken once an MTU above 1500 was set.
void receive(NetIf* nif, const void* frame, size_t len, bool csum_ok = false);
// Change an interface's MTU (g_lock held): 1280 up to nif->max_mtu.
int set_link_mtu(NetIf* nif, uint32_t mtu);
// Checksum offload (g_lock held). A TCP or UDP sender asks tx_csum_offload whether its packet
// to dst can leave with the checksum unfinished (the egress interface has NETIF_TX_CSUM and
// the packet goes unfragmented); if so it stores the folded pseudo-header sum in the field
// and sets g_tx_csum_proto around ip_send_any. eth_send then hands the frame to
// transmit_csum, and every path that cannot (a queued or fragmented packet) finishes the
// checksum in software. g_rx_csum_ok is set while a frame the hardware vouched for is
// handled (cleared for reassembled packets); TCP and UDP then skip their check.
bool tx_csum_offload(const Addr& dst, size_t len);
extern uint8_t g_tx_csum_proto;
extern bool g_rx_csum_ok;
extern uint64_t g_tx_csum_offloaded;
void tx_csum_finish_packet(uint8_t* ip, size_t len);         // an IP packet, if it needs it
uint8_t* tx_csum_finished_copy(const void* l4, size_t len);  // kmalloc'd, finished (for fragmenting)
uint16_t checksum(const void* data, size_t len, uint32_t initial = 0);
uint32_t checksum_partial(const void* data, size_t len, uint32_t sum);
uint16_t checksum_finish(uint32_t sum);
uint32_t pseudo_header_sum(ip4 src, ip4 dst, uint8_t proto, uint16_t len);
// Either family: the IPv4 or IPv6 pseudo header.
uint32_t pseudo_sum(const Addr& src, const Addr& dst, uint8_t proto, uint32_t len);
// Send a TCP/UDP payload to dst over IPv4 or IPv6 (g_lock held). src unspecified: chosen.
int ip_send_any(const Addr& dst, uint8_t proto, const void* payload, size_t len, const Addr& src);
// The source address for packets to dst; false if there is no route (or no IPv6 address).
bool source_address(const Addr& dst, Addr* src);
// The largest TCP/UDP payload to dst: what fragmentation can carry (64 KiB less headers).
size_t ip_payload_max(const Addr& dst);
// Payload room in one unfragmented packet to dst (the path MTU less the IP header).
size_t ip_mtu_payload(const Addr& dst);
// The same for the link MTU alone, whatever the path MTU cache holds.
size_t ip_link_payload(const Addr& dst);
// Set around a send that must not be fragmented (a TCP path MTU probe): the packet goes whole
// up to the link MTU even above a cached path MTU, and a larger one fails with EMSGSIZE.
extern bool g_ip_dontfrag;
// Fragment reassembly (frag.cpp, g_lock held). Adds one fragment's data at byte `off` of
// the packet keyed by src, dst, id and proto; returns the whole payload (kmalloc'd; the
// caller frees it) with its length in *out_len once every fragment is in, else null.
uint8_t* reasm_add(const Addr& src, const Addr& dst, uint32_t id, uint8_t proto, size_t off, bool more,
                   const uint8_t* data, size_t len, size_t* out_len);
void reasm_timer(uint64_t now_ms);   // drops packets not complete in 30 s
// Send an IPv4 packet (g_lock held). Resolves the next hop with ARP, queueing if needed.
int ip_send(ip4 dst, uint8_t proto, const void* payload, size_t len, ip4 src = 0);
constexpr ip4 LOOPBACK = 0x7F000001;           // 127.0.0.1
// An address of this machine: 127.0.0.0/8 or an interface's address. Packets to one go
// through the loopback interface "lo".
bool is_local(ip4 a);
// The source address for packets to dst (0 if there is no route).
ip4 local_source(ip4 dst);
NetIf* loopback_if();
int ping(ip4 dst, uint16_t seq, uint32_t timeout_ms, uint32_t* rtt_ms);
int eth_send(NetIf* nif, const uint8_t dst[6], uint16_t type, const void* payload, size_t len);

// IPv6 (ipv6.cpp): link-local + SLAAC address, neighbour discovery, ICMPv6 echo
void ipv6_input(NetIf* nif, const uint8_t* data, size_t len);
// Send an IPv6 packet (g_lock held). ::1 and the machine's own addresses go through "lo".
int ip6_send(const uint8_t* dst, uint8_t next, const void* payload, size_t len, const uint8_t* src = nullptr);
const uint8_t* ip6_source(const uint8_t* dst);  // source for dst, or null
bool ip6_is_local(const uint8_t* a);           // ::1 or an address of this machine
size_t ip6_mtu_payload(const uint8_t* dst);    // path MTU less the IPv6 header
size_t ip6_link_payload(const uint8_t* dst);   // link MTU less the IPv6 header
void icmp6_too_big(const uint8_t* msg, size_t len);   // an ICMPv6 Packet Too Big message
// The extension headers of a received packet (RFC 8200 4): `pkt` starts with the IPv6 header
// and holds `len` bytes; `mcast`: its destination is a multicast address. IP6_DELIVER and
// IP6_FRAGMENT give the upper-layer protocol or Fragment header in next, at offset off;
// IP6_PARAM asks for an ICMPv6 Parameter Problem with code and pointer.
enum { IP6_DELIVER, IP6_FRAGMENT, IP6_DROP, IP6_PARAM };
struct Ip6Walk {
    uint8_t next;
    size_t off;
    uint8_t code;
    uint32_t ptr;
};
int ip6_walk(const uint8_t* pkt, size_t len, bool mcast, Ip6Walk* w);
extern uint32_t g_icmp6_param_sent;            // Parameter Problem messages sent
void ipv6_set_link_mtu(uint32_t mtu);         // the interface's MTU changed
void ipv6_timer(uint64_t now_ms);              // also starts IPv6 once the link is up
int ping6(const uint8_t dst[16], uint16_t seq, uint32_t timeout_ms, uint32_t* rtt_ms);
void ipv6_info(mos_netinfo6* out);
void wake_net_thread();

// UDP (udp.cpp)
struct UdpSocket;
void udp_input(NetIf* nif, const Addr& src, const Addr& dst, const uint8_t* data, size_t len);
int udp_send_raw(ip4 src, ip4 dst, uint16_t sport, uint16_t dport, const void* data, size_t len);
int udp_send(const Addr& src, const Addr& dst, uint16_t sport, uint16_t dport, const void* data, size_t len);
using UdpHook = void (*)(ip4 src, uint16_t sport, const uint8_t* data, size_t len);
void udp_set_hook(uint16_t port, UdpHook hook);   // kernel-internal listeners (DHCP)

// TCP (tcp.cpp)
void tcp_input(NetIf* nif, const Addr& src, const Addr& dst, const uint8_t* data, size_t len);
void tcp_timer(uint64_t now_ms);
// An ICMP "fragmentation needed" / "packet too big" names a TCP segment we sent to dst (the
// first 8 bytes of its header) and `room`, the IP payload the path carries. False unless it
// matches a connection and a sequence number in flight; else the connection's MSS shrinks.
bool tcp_path_mtu(const Addr& dst, const uint8_t* hdr, uint32_t room);
// Path MTU cache (RFC 1191 / RFC 8201): the MTU learned for dst, 0 if none (entries age out
// after 10 minutes); pmtu_set records one (only ever lowering it); pmtu_raise records that
// a packet of `mtu` bytes got through (a TCP probe was acknowledged).
uint32_t pmtu_get(const Addr& dst);
void pmtu_set(const Addr& dst, uint32_t mtu);
void pmtu_raise(const Addr& dst, uint32_t mtu);
// Handle an ICMP destination-unreachable "fragmentation needed" message (type 3 code 4).
void icmp_frag_needed(const uint8_t* icmp, size_t len);
// Unix domain sockets: collect in-flight descriptor cycles when asked (net thread, no locks)
void unix_gc_poll();
int tcp_connection_count();

// DHCP (dhcp.cpp)
int dhcp_configure(NetIf* nif, uint32_t timeout_ms);

// drivers (each registers zero or more interfaces; the first registered is the default)
void e1000_init();
} // namespace net
extern "C" void mos_e1000e_init();
namespace net {
void virtio_net_init();
int netif_count();
NetIf* netif_get(int i);

} // namespace net
