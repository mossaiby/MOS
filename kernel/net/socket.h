// Socket-layer data structures shared by udp.cpp, tcp.cpp and socket.cpp.
#pragma once
#include "net/net.h"
#include "core/list.h"

namespace net {

enum class TcpState : uint8_t { Closed, Listen, SynSent, SynRcvd, Established, FinWait1, FinWait2, CloseWait, Closing, LastAck, TimeWait };

struct Tcb {
    TcpState state;
    ip4 lip, rip;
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
    // congestion control / timers
    uint32_t mss, cwnd, ssthresh;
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
    ListNode link;           // global list
    ListNode qlink;          // parent's accept queue
};

constexpr size_t TCP_BUF = 65536;

Tcb* tcp_create();
int tcp_connect(Tcb* t, ip4 dst, uint16_t port, uint16_t lport, bool nonblock);
// Wait for a connection under way. Returns 0, the connection error, -EAGAIN or -EINTR.
int tcp_connect_wait(Tcb* t, bool nonblock);
uint32_t tcp_poll(Tcb* t);   // ready MOS_POLL* bits
int tcp_listen(Tcb* t, uint16_t port, int backlog);
int tcp_accept(Tcb* l, Tcb** out, bool nonblock);
int64_t tcp_send(Tcb* t, const uint8_t* data, size_t len, bool nonblock);
int64_t tcp_recv(Tcb* t, uint8_t* out, size_t len, bool nonblock, bool peek);
void tcp_shutdown_write(Tcb* t);
void tcp_close(Tcb* t);
bool tcp_port_in_use(uint16_t port);

struct Datagram {
    ListNode link;
    ip4 src;
    uint16_t sport;
    size_t len;
    uint8_t data[];
};

struct UdpSocket {
    uint16_t lport;
    ip4 rip;
    uint16_t rport;
    bool connected;
    List queue;
    int qlen;
    sched::CondVar cv;
    ListNode link;
};

void udp_deliver(ip4 src, uint16_t sport, uint16_t dport, const uint8_t* data, size_t len);
bool udp_port_in_use(uint16_t port);
uint16_t alloc_ephemeral_port(bool tcp);

} // namespace net
