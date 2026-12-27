// Socket-layer data structures shared by udp.cpp, tcp.cpp and socket.cpp.
#pragma once
#include "net/net.h"
#include "core/list.h"

namespace net {

enum class TcpState : uint8_t { Closed, Listen, SynSent, SynRcvd, Established, FinWait1, FinWait2, CloseWait, Closing, LastAck, TimeWait };

struct Tcb {
    TcpState state;
    Addr lip, rip;           // IPv4 kept IPv4-mapped
    uint8_t families;        // listening: FAM_V4 / FAM_V6 connections it accepts
    uint16_t lport, rport;
    // send sequence space
    uint32_t iss, snd_una, snd_nxt, snd_wnd;
    uint32_t snd_max;        // highest sequence sent so far (snd_nxt rewinds on a timeout)
    uint8_t* sbuf;           // bytes from snd_una onwards (sent-unacked + unsent)
    size_t slen;
    bool fin_queued, fin_sent;
    // receive sequence space
    uint32_t irs, rcv_nxt;
    uint8_t* rbuf;           // ring
    size_t rhead, rlen;
    bool fin_rcvd;
    bool fin_pending;        // a FIN arrived at fin_seq, ahead of data still missing
    uint32_t fin_seq;
    struct { uint32_t start, end; } ooo[8];   // ranges received out of order, in the ring
    int nooo;
    // options (RFC 7323 window scaling, RFC 2018 SACK), agreed in the handshake
    uint8_t snd_wscale;      // the peer's window field is shifted left by this
    uint8_t rcv_wscale;      // ours is shifted right by this (0 unless both sides scale)
    bool sack_ok;
    bool ts_ok;              // RFC 7323 timestamps on every segment but RSTs
    uint32_t ts_recent;      // the peer's latest TSval, echoed as our TSecr
    uint32_t ts_off;         // our TSval: uptime in ms plus this (random per connection)
    // SACK scoreboard: ranges above snd_una the peer reported holding
    struct { uint32_t start, end; } sacked[8];
    int nsacked;
    bool in_recovery;        // fast recovery until snd_una reaches recover
    uint32_t recover, rtx_next; // rtx_next: below it, holes were already retransmitted
    uint64_t retransmits;    // segments sent again (timeouts and fast recovery)
    // congestion control / timers
    uint32_t mss, cwnd, ssthresh;
    // packetization-layer path MTU discovery (RFC 4821): probes for a larger MSS
    uint32_t mss_max;        // what the peer's MSS option and our link allow (0: no probing)
    uint32_t probe_lo, probe_hi; // the search: lo is known to get through, hi is the most to try
    uint32_t probe_seq, probe_len; // the probe in flight, if probe_len
    uint64_t probe_at;       // when the next search may start (0: not before the MSS is lowered)
    uint64_t probes, probe_raises, blackholes; // statistics
    int dupacks;
    uint64_t rto, rtx_deadline, timewait_deadline;
    int retries;
    bool timing;
    uint32_t timed_seq;
    uint64_t timed_at;
    uint64_t srtt, rttvar;
    int error;               // pending error for the user (-errno)
    bool user_closed;
    // listening
    Tcb* parent;
    List accept_q;
    int backlog;
    int children;
    sched::CondVar cv;
    uint32_t seq;            // wake-ups (FileOps::poll_seq)
    ListNode link;           // global list
    ListNode qlink;          // parent's accept queue
};

constexpr size_t TCP_BUF = 262144;  // send and receive buffers (window scaling past 64 KiB)
constexpr uint8_t TCP_WSCALE = 3;  // TCP_BUF >> 3 fits the 16-bit window field
constexpr int TCP_SACKED = 8;      // scoreboard ranges kept per connection
constexpr int TCP_OOO = 8;       // out-of-order ranges kept per connection
// Tests: when set, outgoing TCP segments go here instead of to the network.
extern void (*g_tcp_tx_hook)(const uint8_t* seg, size_t len);
constexpr uint8_t FAM_V4 = 1, FAM_V6 = 2;
inline uint8_t family_bit(const Addr& a) { return a.is_v4() ? FAM_V4 : FAM_V6; }

Tcb* tcp_create();
// Start a connection: 0 once established, -EINPROGRESS at once when nonblock.
int tcp_connect(Tcb* t, const Addr& dst, uint16_t port, uint16_t lport, bool nonblock);
// Wait for a connection under way. Returns 0, the connection error, -EALREADY (nonblock,
// still connecting) or -EINTR.
int tcp_connect_wait(Tcb* t, bool nonblock);
uint32_t tcp_poll(Tcb* t);   // ready MOS_POLL* bits
int tcp_listen(Tcb* t, uint16_t port, int backlog, uint8_t families);
int tcp_accept(Tcb* l, Tcb** out, bool nonblock);
int64_t tcp_send(Tcb* t, const uint8_t* data, size_t len, bool nonblock);
int64_t tcp_recv(Tcb* t, uint8_t* out, size_t len, bool nonblock, bool peek);
void tcp_shutdown_write(Tcb* t);
void tcp_close(Tcb* t);
bool tcp_port_in_use(uint16_t port);

struct Datagram {
    ListNode link;
    Addr src;
    uint16_t sport;
    size_t len;
    uint8_t data[];
};

struct UdpSocket {
    uint16_t lport;
    Addr rip;
    uint16_t rport;
    bool connected;
    uint8_t families;        // FAM_V4 / FAM_V6 datagrams it receives
    List queue;
    int qlen;
    sched::CondVar cv;
    uint32_t seq;            // datagrams queued (FileOps::poll_seq)
    ListNode link;
};

void udp_deliver(const Addr& src, uint16_t sport, uint16_t dport, const uint8_t* data, size_t len);
bool udp_port_in_use(uint16_t port);
uint16_t alloc_ephemeral_port(bool tcp);

} // namespace net
