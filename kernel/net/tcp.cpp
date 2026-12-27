// TCP (RFC 793 state machine, RFC 6298 retransmission timer, RFC 5681 slow start /
// congestion avoidance / fast retransmit, RFC 7323 window scaling, RFC 2018 selective
// acknowledgements with loss recovery after RFC 6675). Segments that arrive out of order are
// kept in the receive ring at their place (up to TCP_OOO separate ranges) and become readable
// once the hole before them is filled; each one is answered with a duplicate ACK listing the
// ranges held (SACK blocks). The sender keeps the ranges the peer reported in a scoreboard
// and, in fast recovery, resends only the holes, one segment per ACK. RFC 7323 timestamps,
// when both sides offer them, give an RTT sample per ACK (retransmissions included) and
// protect against old duplicates (PAWS). Path MTU discovery (RFC 1191 / 8201): segments go
// with "don't fragment", and an ICMP "too big" for one in flight shrinks the MSS and resends.
// Packetization-layer path MTU discovery (RFC 4821) works without ICMP: two retransmission
// timeouts in a row halve the MSS (a black hole that drops large packets), and while the MSS
// is below what the peer and the link allow, a binary search sends one larger segment at a
// time as a probe; an acknowledged probe raises the MSS (and the path MTU cache), a lost one
// (a timeout, three duplicate ACKs at its start, or an ICMP "too big") lowers the upper bound
// and is not taken as congestion. A finished search starts again after TCP_PROBE_MS.
// All functions run with net::g_lock held.
#include "net/socket.h"
#include "fs/file.h"
#include "arch/arch.h"
#include "proc/process.h"
#include "core/time.h"
#include "core/log.h"
#include "core/new.h"
#include "mm/mm.h"
#include "mos_common.h"

namespace net {

struct __attribute__((packed)) TcpHdr {
    uint16_t sport, dport;
    uint32_t seq, ack;
    uint16_t off_flags;
    uint16_t window;
    uint16_t csum, urg;
};

enum : uint16_t { FIN = 1, SYN = 2, RST = 4, PSH = 8, ACK = 16 };

static List g_tcbs;
static int g_count;

static inline bool seq_lt(uint32_t a, uint32_t b) { return (int32_t)(a - b) < 0; }
static inline bool seq_le(uint32_t a, uint32_t b) { return (int32_t)(a - b) <= 0; }

int tcp_connection_count() { return g_count; }

void (*g_tcp_tx_hook)(const uint8_t* seg, size_t len);

static size_t rbuf_free(const Tcb* t) { return TCP_BUF - t->rlen; }

// ---------------------------------------------------------------- PLPMTUD (RFC 4821)
static constexpr uint64_t TCP_PROBE_MS = 600000; // as long as a path MTU cache entry lives
static constexpr uint32_t PROBE_STEP = 32;      // a search ends once hi - lo is below this

// The smallest MSS a black hole takes us to: 576 bytes for IPv4, 1280 for IPv6.
static uint32_t mss_floor(const Tcb* t) { return (t->rip.is_v4() ? 536u : 1220u) - (t->ts_ok ? 12 : 0); }

// The search ended or the MSS fell: next search after TCP_PROBE_MS.
static void probe_later(Tcb* t) {
    t->probe_lo = t->probe_hi = 0;
    t->probe_len = 0;
    t->probe_at = t->mss < t->mss_max ? kern::uptime_ms() + TCP_PROBE_MS : 0;
}

// The size of the next probe, or 0 if none is due. A search starts with the largest size.
static uint32_t probe_size(const Tcb* t) {
    if (t->probe_len || !t->mss_max || t->mss >= t->mss_max || !t->probe_at) return 0;
    if (!t->probe_hi) return kern::uptime_ms() >= t->probe_at ? t->mss_max : 0;
    if (t->probe_hi < t->probe_lo + PROBE_STEP) return 0;
    return t->probe_lo + (t->probe_hi - t->probe_lo + 1) / 2;
}

// A probe was lost: what got through stays the MSS; at most `cap` (if non-zero) is tried next.
static void probe_lost(Tcb* t, uint32_t cap) {
    uint32_t hi = t->probe_len - 1;
    if (cap && cap < hi) hi = cap;
    t->probe_len = 0;
    t->probe_hi = hi;
    if (t->probe_hi < t->probe_lo + PROBE_STEP) probe_later(t);
}

static inline uint32_t ts_now(const Tcb* t) { return (uint32_t)kern::uptime_ms() + t->ts_off; }

// The timestamp option (10 bytes): our clock, and the peer's latest TSval once we ACK.
static size_t put_ts(const Tcb* t, uint16_t flags, uint8_t* o) {
    uint32_t v[2] = {ts_now(t), (flags & ACK) ? t->ts_recent : 0};
    o[0] = 8, o[1] = 10;
    for (int i = 0; i < 2; i++)
        o[2 + 4 * i] = (uint8_t)(v[i] >> 24), o[3 + 4 * i] = (uint8_t)(v[i] >> 16), o[4 + 4 * i] = (uint8_t)(v[i] >> 8),
        o[5 + 4 * i] = (uint8_t)v[i];
    return 10;
}

// The options of a segment: MSS, SACK-permitted, timestamps and window scale on a SYN (on a
// SYN-ACK only those the peer offered); timestamps on every later segment but an RST once
// agreed; SACK blocks on a pure ACK while ranges wait out of order (the most recent first,
// RFC 2018; three of them beside a timestamp).
static size_t build_options(const Tcb* t, uint16_t flags, size_t len, uint8_t* o) {
    size_t n = 0;
    if (flags & RST) return 0;
    if (flags & SYN) {
        uint32_t mss = (uint32_t)ip_mtu_payload(t->rip) - sizeof(TcpHdr);
        o[n++] = 2, o[n++] = 4, o[n++] = (uint8_t)(mss >> 8), o[n++] = (uint8_t)mss;
        bool offer = !(flags & ACK); // active open: offer everything
        bool sack = offer || t->sack_ok;
        if (offer || t->ts_ok) {
            if (sack) o[n++] = 4, o[n++] = 2;
            else o[n++] = 1, o[n++] = 1;
            n += put_ts(t, flags, o + n);
        } else if (sack) {
            o[n++] = 1, o[n++] = 1, o[n++] = 4, o[n++] = 2;
        }
        if (offer || t->rcv_wscale) o[n++] = 1, o[n++] = 3, o[n++] = 3, o[n++] = TCP_WSCALE;
        return n;
    }
    if (t->ts_ok) {
        o[n++] = 1, o[n++] = 1;
        n += put_ts(t, flags, o + n);
    }
    if ((flags & ACK) && !len && t->sack_ok && t->nooo) {
        int most = t->ts_ok ? 3 : 4;
        int k = t->nooo < most ? t->nooo : most;
        o[n++] = 1, o[n++] = 1, o[n++] = 5, o[n++] = (uint8_t)(2 + 8 * k);
        for (int j = 0; j < k; j++) { // ooo_add puts the range a segment joined last
            int i = t->nooo - 1 - j;
            uint32_t v[2] = {t->ooo[i].start, t->ooo[i].end};
            for (uint32_t x : v) o[n++] = (uint8_t)(x >> 24), o[n++] = (uint8_t)(x >> 16), o[n++] = (uint8_t)(x >> 8), o[n++] = (uint8_t)x;
        }
    }
    return n;
}

static int send_segment(Tcb* t, uint32_t seq, uint16_t flags, const uint8_t* data, size_t len) {
    uint8_t small[sizeof(TcpHdr) + 40 + 1460];
    uint8_t* pkt = len <= 1460 ? small : (uint8_t*)mm::kmalloc(sizeof(TcpHdr) + 40 + len);   // jumbo MSS
    if (!pkt) return -MOS_ENOMEM;
    size_t opt = build_options(t, flags, len, pkt + sizeof(TcpHdr));
    TcpHdr* h = (TcpHdr*)pkt;
    h->sport = htons(t->lport);
    h->dport = htons(t->rport);
    h->seq = htonl(seq);
    h->ack = htonl((flags & ACK) ? t->rcv_nxt : 0);
    h->off_flags = htons((uint16_t)(((sizeof(TcpHdr) + opt) / 4) << 12 | flags));
    size_t win = rbuf_free(t) >> ((flags & SYN) ? 0 : t->rcv_wscale); // a SYN's window is never scaled
    h->window = htons((uint16_t)(win > 65535 ? 65535 : win));
    h->csum = 0;
    h->urg = 0;
    if (len) memcpy(pkt + sizeof(TcpHdr) + opt, data, len);
    size_t total = sizeof(TcpHdr) + opt + len;
    uint32_t ps = pseudo_sum(t->lip, t->rip, PROTO_TCP, (uint32_t)total);
    bool offload = !g_tcp_tx_hook && tx_csum_offload(t->rip, total);
    h->csum = offload ? (uint16_t)~checksum_finish(ps) : checksum(pkt, total, ps);
    int r = 0;
    if (g_tcp_tx_hook) {
        g_tcp_tx_hook(pkt, total);
    } else {
        g_tx_csum_proto = offload ? PROTO_TCP : 0;
        r = ip_send_any(t->rip, PROTO_TCP, pkt, total, t->lip);
        g_tx_csum_proto = 0;
    }
    if (pkt != small) mm::kfree(pkt);
    return r;
}

// The largest segment payload to `to`: the peer's MSS option, within our path MTU.
static uint32_t clamp_mss(uint32_t peer, const Addr& to) {
    uint32_t cap = (uint32_t)ip_mtu_payload(to) - sizeof(TcpHdr);
    return peer > cap ? cap : peer;
}

static void send_rst(const Addr& src, const Addr& dst, uint16_t sport, uint16_t dport, uint32_t seq, uint32_t ack, bool with_ack) {
    Tcb tmp;
    tmp.lip = dst;
    tmp.rip = src;
    tmp.lport = dport;
    tmp.rport = sport;
    tmp.rcv_nxt = ack;
    tmp.rlen = TCP_BUF;
    tmp.rcv_wscale = 0; // an RST carries no options
    tmp.sack_ok = false;
    tmp.ts_ok = false;
    tmp.nooo = 0;
    send_segment(&tmp, seq, RST | (with_ack ? ACK : 0), nullptr, 0);
}

static constexpr uint64_t TCP_FINWAIT2_MS = 60000;

static void arm_rtx(Tcb* t) { t->rtx_deadline = kern::uptime_ms() + t->rto; }

Tcb* tcp_create() {
    void* mem = mm::kcalloc(1, sizeof(Tcb));
    if (!mem) return nullptr;
    Tcb* t = new (mem) Tcb();
    t->sbuf = (uint8_t*)mm::kmalloc(TCP_BUF);
    t->rbuf = (uint8_t*)mm::kmalloc(TCP_BUF);
    if (!t->sbuf || !t->rbuf) {
        mm::kfree(t->sbuf);
        mm::kfree(t->rbuf);
        mm::kfree(t);
        return nullptr;
    }
    t->state = TcpState::Closed;
    t->mss = 536;
    t->rto = 1000;
    t->ssthresh = TCP_BUF;
    t->accept_q.init();
    g_tcbs.push_back(&t->link);
    g_count++;
    return t;
}

static void destroy(Tcb* t) {
    // abort every child: those waiting in the accept queue and those still in the handshake
    list_for_each(n, g_tcbs) {
        Tcb* c = container_of(n, Tcb, link);
        if (c == t || c->parent != t) continue;
        if (c->qlink.linked()) t->accept_q.remove(&c->qlink);
        c->parent = nullptr;
        send_rst(c->rip, c->lip, c->rport, c->lport, c->snd_nxt, 0, false);
        c->state = TcpState::Closed;
        c->rtx_deadline = 0;
        c->user_closed = true;
    }
    if (t->parent) {
        if (t->qlink.linked()) t->parent->accept_q.remove(&t->qlink);
        t->parent->children--;
    }
    g_tcbs.remove(&t->link);
    g_count--;
    mm::kfree(t->sbuf);
    mm::kfree(t->rbuf);
    mm::kfree(t);
}

static uint32_t new_iss() { return (uint32_t)(arch::cycle_counter() >> 4); }

bool tcp_port_in_use(uint16_t port) {
    list_for_each(n, g_tcbs) if (container_of(n, Tcb, link)->lport == port) return true;
    return false;
}

// Waiters on the connection, poll and epoll: something changed (counted for exact EPOLLET).
static void wake(Tcb* t) {
    t->seq++;
    t->cv.broadcast();
    fs::poll_notify();
}

static void become_closed(Tcb* t, int err) {
    t->state = TcpState::Closed;
    t->rtx_deadline = 0;
    if (err) t->error = err;
    wake(t);
}

// Send new data / FIN as allowed by the windows.
static void output(Tcb* t) {
    if (t->state != TcpState::Established && t->state != TcpState::CloseWait && t->state != TcpState::FinWait1 &&
        t->state != TcpState::LastAck && t->state != TcpState::Closing)
        return;
    for (;;) {
        uint32_t in_flight = t->snd_nxt - t->snd_una;
        size_t sent_data = in_flight - (t->fin_sent ? 1 : 0);
        size_t unsent = t->slen - sent_data;
        uint32_t window = t->snd_wnd < t->cwnd ? t->snd_wnd : t->cwnd;
        if (unsent > 0 && in_flight < window) {
            size_t n = unsent;
            if (n > t->mss) n = t->mss;
            if (n > window - in_flight) n = window - in_flight;
            uint32_t probe = t->state == TcpState::Established && t->snd_nxt == t->snd_max && !t->in_recovery
                                 ? probe_size(t) : 0;
            if (probe && unsent >= probe && window - in_flight >= probe) { // a probe: never fragmented
                n = probe;
                if (!t->probe_hi) t->probe_lo = t->mss, t->probe_hi = t->mss_max; // a new search
                t->probe_seq = t->snd_nxt, t->probe_len = probe;
                t->probes++;
                g_ip_dontfrag = true;
                send_segment(t, t->snd_nxt, ACK | PSH, t->sbuf + sent_data, n);
                g_ip_dontfrag = false;
            } else {
                send_segment(t, t->snd_nxt, ACK | PSH, t->sbuf + sent_data, n);
            }
            if (!t->timing) {
                t->timing = true;
                t->timed_seq = t->snd_nxt;
                t->timed_at = kern::uptime_ms();
            }
            t->snd_nxt += (uint32_t)n;
            if (seq_lt(t->snd_max, t->snd_nxt)) t->snd_max = t->snd_nxt;
            if (!t->rtx_deadline) arm_rtx(t);
            continue;
        }
        if (unsent == 0 && t->fin_queued && !t->fin_sent) {
            send_segment(t, t->snd_nxt, FIN | ACK, nullptr, 0);
            t->snd_nxt++;
            if (seq_lt(t->snd_max, t->snd_nxt)) t->snd_max = t->snd_nxt;
            t->fin_sent = true;
            if (t->state == TcpState::Established) t->state = TcpState::FinWait1;
            else if (t->state == TcpState::CloseWait) t->state = TcpState::LastAck;
            if (!t->rtx_deadline) arm_rtx(t);
        }
        if (unsent > 0 && t->snd_wnd == 0 && !t->rtx_deadline) arm_rtx(t); // persist timer
        return;
    }
}

// Go back to snd_una: output() sends everything from there again. The peer may drop what it
// reported holding (RFC 2018), so the scoreboard is forgotten.
static void rewind(Tcb* t) {
    if (t->probe_len) probe_lost(t, 0);
    t->nsacked = 0;
    t->in_recovery = false;
    t->dupacks = 0;
    t->retransmits++;
    t->snd_nxt = t->snd_una;
    t->fin_sent = false;
    if (t->state == TcpState::FinWait1) t->state = TcpState::Established;
    else if (t->state == TcpState::LastAck) t->state = TcpState::CloseWait;
    t->timing = false; // Karn's algorithm
}

static void retransmit(Tcb* t) {
    switch (t->state) {
    case TcpState::SynSent:
        send_segment(t, t->iss, SYN, nullptr, 0);
        break;
    case TcpState::SynRcvd:
        send_segment(t, t->iss, SYN | ACK, nullptr, 0);
        break;
    default: {
        uint32_t in_flight = t->snd_nxt - t->snd_una;
        if (in_flight == 0 && t->slen && t->snd_wnd == 0) { // zero-window probe: one byte
            send_segment(t, t->snd_una, ACK, t->sbuf, 1);
            break;
        }
        // go back to snd_una; output() resends from there under the reduced cwnd
        t->ssthresh = in_flight / 2 > 2 * t->mss ? in_flight / 2 : 2 * t->mss;
        t->cwnd = t->mss;
        rewind(t);
        output(t);
    }
    }
}

void tcp_timer(uint64_t now) {
    list_for_each(n, g_tcbs) {
        Tcb* t = container_of(n, Tcb, link);
        if (t->state == TcpState::TimeWait && now >= t->timewait_deadline) {
            become_closed(t, 0);
        }
        if (t->state == TcpState::FinWait2 && t->user_closed && now >= t->timewait_deadline) {
            become_closed(t, 0);
        }
        if (t->state == TcpState::Closed) {
            // free when the user has closed it, or it died before ever being accepted
            if (t->user_closed || (t->parent && !t->qlink.linked())) destroy(t);
            continue;
        }
        if (t->rtx_deadline && now >= t->rtx_deadline && t->probe_len) {
            // the probe (and what followed it) was lost: not a congestion signal
            t->rtx_deadline = 0;
            rewind(t);
            output(t);
            if (!t->rtx_deadline) arm_rtx(t);
            continue;
        }
        if (t->rtx_deadline && now >= t->rtx_deadline) {
            if (++t->retries == 2 && t->state != TcpState::SynSent && t->state != TcpState::SynRcvd &&
                t->mss > mss_floor(t) && t->snd_nxt != t->snd_una) {
                // a second timeout in a row: large segments may vanish in a black hole
                uint32_t m = t->mss / 2;
                t->mss = m > mss_floor(t) ? m : mss_floor(t);
                t->blackholes++;
                probe_later(t);
            }
            if (t->retries > 8) {
                send_rst(t->rip, t->lip, t->rport, t->lport, t->snd_nxt, 0, false);
                become_closed(t, t->state == TcpState::SynSent ? -MOS_ETIMEDOUT : -MOS_ECONNRESET);
                continue;
            }
            t->rto = t->rto * 2 > 60000 ? 60000 : t->rto * 2;
            t->rtx_deadline = 0;
            retransmit(t);
            if (!t->rtx_deadline) arm_rtx(t);
        }
    }
}

static void update_rtt(Tcb* t, uint64_t sample) {
    if (!t->srtt) {
        t->srtt = sample;
        t->rttvar = sample / 2;
    } else {
        uint64_t diff = t->srtt > sample ? t->srtt - sample : sample - t->srtt;
        t->rttvar = (3 * t->rttvar + diff) / 4;
        t->srtt = (7 * t->srtt + sample) / 8;
    }
    t->rto = t->srtt + (4 * t->rttvar > 10 ? 4 * t->rttvar : 10);
    if (t->rto < 200) t->rto = 200;
    if (t->rto > 60000) t->rto = 60000;
}

// ---------------------------------------------------------------- SACK scoreboard
// Record that the peer holds [s, e) (from a SACK block), merging touching ranges.
static void sack_add(Tcb* t, uint32_t s, uint32_t e) {
    if (!seq_lt(s, e) || !seq_lt(t->snd_una, e) || seq_lt(t->snd_max, e)) return; // stale or bogus
    if (seq_lt(s, t->snd_una)) s = t->snd_una;
    for (int i = 0; i < t->nsacked;) {
        if (seq_lt(e, t->sacked[i].start) || seq_lt(t->sacked[i].end, s)) { i++; continue; }
        if (seq_lt(t->sacked[i].start, s)) s = t->sacked[i].start;
        if (seq_lt(e, t->sacked[i].end)) e = t->sacked[i].end;
        t->sacked[i] = t->sacked[--t->nsacked];
    }
    if (t->nsacked < TCP_SACKED) t->sacked[t->nsacked++] = {s, e};
}

// snd_una moved: drop what lies below it.
static void sack_trim(Tcb* t) {
    for (int i = 0; i < t->nsacked;) {
        if (seq_le(t->sacked[i].end, t->snd_una)) { t->sacked[i] = t->sacked[--t->nsacked]; continue; }
        if (seq_lt(t->sacked[i].start, t->snd_una)) t->sacked[i].start = t->snd_una;
        i++;
    }
}

// The next hole to resend in fast recovery: the lowest byte at or above rtx_next (and
// snd_una) the peer does not hold, below the highest byte it holds. Without SACK
// information only snd_una itself, once (NewReno). False if there is none.
static bool next_hole(const Tcb* t, uint32_t* seq, uint32_t* len) {
    uint32_t x = seq_lt(t->rtx_next, t->snd_una) ? t->snd_una : t->rtx_next;
    if (!t->nsacked) {
        if (x != t->snd_una) return false;
        *seq = x;
        *len = t->mss;
        return true;
    }
    uint32_t high = t->snd_una;
    for (int i = 0; i < t->nsacked; i++)
        if (seq_lt(high, t->sacked[i].end)) high = t->sacked[i].end;
    for (bool moved = true; moved;) { // step over the ranges x falls in
        moved = false;
        for (int i = 0; i < t->nsacked; i++)
            if (seq_le(t->sacked[i].start, x) && seq_lt(x, t->sacked[i].end)) x = t->sacked[i].end, moved = true;
    }
    if (!seq_lt(x, high)) return false;
    uint32_t end = high;
    for (int i = 0; i < t->nsacked; i++)
        if (seq_lt(x, t->sacked[i].start) && seq_lt(t->sacked[i].start, end)) end = t->sacked[i].start;
    *seq = x;
    *len = end - x < t->mss ? end - x : t->mss;
    return true;
}

// Resend one segment of the next hole (fast recovery: one per arriving ACK).
static void resend_hole(Tcb* t) {
    uint32_t seq, len;
    if (!next_hole(t, &seq, &len)) return;
    size_t off = seq - t->snd_una;
    if (off >= t->slen) return; // only the FIN is left: the timer resends it
    if (len > t->slen - off) len = (uint32_t)(t->slen - off);
    send_segment(t, seq, ACK, t->sbuf + off, len);
    t->rtx_next = seq + len;
    t->retransmits++;
}

static void process_ack(Tcb* t, uint32_t ack, uint32_t wnd, uint32_t tsecr) {
    if (seq_lt(t->snd_nxt, ack) && seq_le(ack, t->snd_max)) {
        // The peer received data sent before a retransmit timeout rewound snd_nxt: move forward.
        bool fin_out = t->fin_queued && t->snd_max - t->snd_una == t->slen + 1; // FIN was at snd_max - 1
        if (fin_out && ack == t->snd_max) {
            t->fin_sent = true;
            if (t->state == TcpState::Established) t->state = TcpState::FinWait1;
            else if (t->state == TcpState::CloseWait) t->state = TcpState::LastAck;
        }
        t->snd_nxt = ack;
    }
    if (seq_lt(t->snd_una, ack) && seq_le(ack, t->snd_nxt)) {
        uint32_t acked = ack - t->snd_una;
        bool fin_acked = t->fin_sent && ack == t->snd_nxt;
        size_t data_acked = acked - (fin_acked ? 1 : 0);
        if (data_acked > t->slen) data_acked = t->slen;
        memmove(t->sbuf, t->sbuf + data_acked, t->slen - data_acked);
        t->slen -= data_acked;
        t->snd_una = ack;
        sack_trim(t);
        if (t->probe_len && seq_le(t->probe_seq + t->probe_len, ack)) { // the probe got through
            t->mss = t->probe_len;
            t->probe_lo = t->probe_len;
            t->probe_len = 0;
            t->probe_raises++;
            pmtu_raise(t->rip, t->mss + (uint32_t)sizeof(TcpHdr) + (t->ts_ok ? 12 : 0) + (t->rip.is_v4() ? 20 : 40));
            if (t->probe_hi < t->probe_lo + PROBE_STEP || t->mss >= t->mss_max) probe_later(t);
        }
        if (t->ts_ok && tsecr && ts_now(t) - tsecr < 60000) {
            update_rtt(t, ts_now(t) - tsecr);   // the echo names the segment's own send time
            t->timing = false;
        } else if (t->timing && seq_lt(t->timed_seq, ack)) {
            update_rtt(t, kern::uptime_ms() - t->timed_at);
            t->timing = false;
        }
        if (t->in_recovery && seq_le(t->recover, ack)) { // everything lost is repaired
            t->in_recovery = false;
            if (t->cwnd > t->ssthresh) t->cwnd = t->ssthresh;
        } else if (t->in_recovery) {
            resend_hole(t);                                         // a partial ACK
        } else if (t->cwnd < t->ssthresh) {
            t->cwnd += t->mss;                                      // slow start
        } else {
            t->cwnd += t->mss * t->mss / (t->cwnd ? t->cwnd : 1);   // congestion avoidance
        }
        if (t->cwnd > TCP_BUF) t->cwnd = TCP_BUF;
        t->retries = 0;
        t->dupacks = 0;
        t->rtx_deadline = t->snd_una == t->snd_nxt ? 0 : kern::uptime_ms() + t->rto;
        if (fin_acked) {
            if (t->state == TcpState::FinWait1) {
                t->state = TcpState::FinWait2;
                // a peer that never sends its FIN must not pin a closed socket forever
                t->timewait_deadline = kern::uptime_ms() + TCP_FINWAIT2_MS;
            } else if (t->state == TcpState::Closing) {
                t->state = TcpState::TimeWait;
                t->timewait_deadline = kern::uptime_ms() + 2000;
            } else if (t->state == TcpState::LastAck) {
                become_closed(t, 0);
            }
        }
        wake(t);
    } else if (ack == t->snd_una && t->snd_una == t->snd_nxt && t->slen && wnd == 0) {
        // answer to a zero-window probe: the peer is alive, only its window is shut.
        // Keep probing (backed off) but don't count it toward giving up on the connection.
        t->retries = 0;
    } else if (ack == t->snd_una && t->snd_una != t->snd_nxt) {
        if (t->in_recovery) {
            resend_hole(t);
        } else if (++t->dupacks == 3) { // fast retransmit, then recovery
            if (t->probe_len && t->probe_seq == t->snd_una) {
                probe_lost(t, 0);   // the probe is missing and what followed arrived: no congestion
            } else {
                t->ssthresh = (t->snd_nxt - t->snd_una) / 2 > 2 * t->mss ? (t->snd_nxt - t->snd_una) / 2 : 2 * t->mss;
                t->cwnd = t->ssthresh;
            }
            t->in_recovery = true;
            t->recover = t->snd_max;
            t->rtx_next = t->snd_una;
            t->timing = false; // Karn's algorithm
            resend_hole(t);
        }
    }
    t->snd_wnd = wnd;
}

struct Options {
    uint32_t mss = 536;
    int wscale = -1;          // -1: not offered
    bool sack_ok = false;
    int nsack = 0;
    uint32_t sack[4][2];
    bool ts = false;
    uint32_t tsval = 0, tsecr = 0;
};

static inline uint32_t get32(const uint8_t* p) { return (uint32_t)p[0] << 24 | p[1] << 16 | p[2] << 8 | p[3]; }

static void parse_options(const TcpHdr* h, size_t hlen, Options* op) {
    const uint8_t* o = (const uint8_t*)h + sizeof(TcpHdr);
    const uint8_t* end = (const uint8_t*)h + hlen;
    while (o < end) {
        if (*o == 0) break;
        if (*o == 1) { o++; continue; }
        if (o + 1 >= end || o[1] < 2 || o + o[1] > end) break;
        if (*o == 2 && o[1] == 4) op->mss = (uint32_t)(o[2] << 8 | o[3]);
        else if (*o == 3 && o[1] == 3) op->wscale = o[2] > 14 ? 14 : o[2];
        else if (*o == 4 && o[1] == 2) op->sack_ok = true;
        else if (*o == 8 && o[1] == 10) op->ts = true, op->tsval = get32(o + 2), op->tsecr = get32(o + 6);
        else if (*o == 5 && (o[1] - 2) % 8 == 0)
            for (int i = 0; i < (o[1] - 2) / 8 && op->nsack < 4; i++, op->nsack++) {
                op->sack[op->nsack][0] = get32(o + 2 + 8 * i);
                op->sack[op->nsack][1] = get32(o + 6 + 8 * i);
            }
        o += o[1];
    }
}

// What the handshake agreed: scaling only if both sides offered it, likewise SACK and
// timestamps. The 12 bytes a timestamp takes in every segment come off the MSS.
static void agree(Tcb* t, const Options& op) {
    t->mss = clamp_mss(op.mss, t->rip);
    t->snd_wscale = op.wscale >= 0 ? (uint8_t)op.wscale : 0;
    t->rcv_wscale = op.wscale >= 0 ? TCP_WSCALE : 0;
    t->sack_ok = op.sack_ok;
    t->ts_ok = op.ts;
    if (op.ts) {
        t->ts_recent = op.tsval;
        t->mss -= 12;
    }
    uint32_t link = (uint32_t)ip_link_payload(t->rip) - (uint32_t)sizeof(TcpHdr);
    t->mss_max = (op.mss < link ? op.mss : link) - (op.ts ? 12 : 0);
    probe_later(t);   // a cached path MTU lowered the MSS: try more once it may have changed
}

// Record [start, end) as received out of order, absorbing the ranges it touches. False if
// there is no room for another range (the segment is then dropped and comes again).
static bool ooo_add(Tcb* t, uint32_t start, uint32_t end) {
    for (int i = 0; i < t->nooo;) {
        if (seq_lt(end, t->ooo[i].start) || seq_lt(t->ooo[i].end, start)) { i++; continue; }
        if (seq_lt(t->ooo[i].start, start)) start = t->ooo[i].start;
        if (seq_lt(end, t->ooo[i].end)) end = t->ooo[i].end;
        t->ooo[i] = t->ooo[--t->nooo];
    }
    if (t->nooo == TCP_OOO) return false;
    t->ooo[t->nooo++] = {start, end};
    return true;
}

// rcv_nxt has moved: take in the ranges it reached (their bytes are already in the ring).
static void ooo_merge(Tcb* t) {
    for (int i = 0; i < t->nooo;) {
        if (seq_lt(t->rcv_nxt, t->ooo[i].start)) { i++; continue; }
        if (seq_lt(t->rcv_nxt, t->ooo[i].end)) {
            uint32_t n = t->ooo[i].end - t->rcv_nxt;
            t->rlen += n;
            t->rcv_nxt += n;
        }
        t->ooo[i] = t->ooo[--t->nooo];
        i = 0;   // the new rcv_nxt may reach a range already looked at
    }
}

void tcp_input(NetIf*, const Addr& src, const Addr& dst, const uint8_t* data, size_t len) {
    if (len < sizeof(TcpHdr)) return;
    const TcpHdr* h = (const TcpHdr*)data;
    if (!g_rx_csum_ok && checksum(data, len, pseudo_sum(src, dst, PROTO_TCP, (uint32_t)len)) != 0) return;
    uint16_t of = ntohs(h->off_flags);
    size_t hlen = (of >> 12) * 4;
    if (hlen < sizeof(TcpHdr) || hlen > len) return;
    uint16_t flags = of & 0x3F;
    uint16_t sport = ntohs(h->sport), dport = ntohs(h->dport);
    uint32_t seq = ntohl(h->seq), ack = ntohl(h->ack);
    uint16_t wnd = ntohs(h->window);
    Options op;
    parse_options(h, hlen, &op);
    const uint8_t* payload = data + hlen;
    size_t plen = len - hlen;

    Tcb* t = nullptr;
    Tcb* listener = nullptr;
    list_for_each(n, g_tcbs) {
        Tcb* c = container_of(n, Tcb, link);
        if (c->lport != dport) continue;
        if (c->state == TcpState::Listen) { if (c->families & family_bit(src)) listener = c; }
        else if (c->state != TcpState::Closed && c->rport == sport && c->rip == src) { t = c; break; }
    }
    if (!t && listener) {
        if (!(flags & SYN) || (flags & (ACK | RST))) {
            if (!(flags & RST)) send_rst(src, dst, sport, dport, ack, seq + plen + 1, !(flags & ACK));
            return;
        }
        if (listener->children >= listener->backlog) return; // drop; the peer retries
        Tcb* c = tcp_create();
        if (!c) return;
        c->state = TcpState::SynRcvd;
        c->lip = dst;
        c->rip = src;
        c->lport = dport;
        c->rport = sport;
        c->irs = seq;
        c->rcv_nxt = seq + 1;
        c->iss = new_iss();
        c->ts_off = new_iss() * 2654435761u;
        c->snd_una = c->iss;
        c->snd_nxt = c->iss + 1;
        c->snd_max = c->snd_nxt;
        c->snd_wnd = wnd; // a SYN's window is not scaled
        agree(c, op);
        c->cwnd = c->mss * 2;
        c->parent = listener;
        listener->children++;
        send_segment(c, c->iss, SYN | ACK, nullptr, 0);
        arm_rtx(c);
        return;
    }
    if (!t) {
        if (!(flags & RST)) {
            if (flags & ACK) send_rst(src, dst, sport, dport, ack, 0, false);
            else send_rst(src, dst, sport, dport, 0, seq + plen + ((flags & SYN) ? 1 : 0), true);
        }
        return;
    }

    if (t->state == TcpState::SynSent) {
        if ((flags & ACK) && ack != t->iss + 1) {
            if (!(flags & RST)) send_rst(src, dst, sport, dport, ack, 0, false);
            return;
        }
        if (flags & RST) {
            if (flags & ACK) become_closed(t, -MOS_ECONNREFUSED);
            return;
        }
        if ((flags & SYN) && (flags & ACK)) {
            t->irs = seq;
            t->rcv_nxt = seq + 1;
            t->snd_una = ack;
            t->snd_wnd = wnd;
            agree(t, op);
            t->cwnd = t->mss * 2;
            t->state = TcpState::Established;
            t->rtx_deadline = 0;
            t->retries = 0;
            send_segment(t, t->snd_nxt, ACK, nullptr, 0);
            wake(t);
        }
        return;
    }

    // sequence acceptability (simplified): reset must be in window
    if (flags & RST) {
        if (seq_le(t->rcv_nxt, seq) && seq_lt(seq, t->rcv_nxt + (uint32_t)TCP_BUF)) {
            Tcb* parent = t->parent;
            become_closed(t, t->state == TcpState::SynRcvd ? -MOS_ECONNREFUSED : -MOS_ECONNRESET);
            if (parent && t->qlink.linked() == false) t->user_closed = true; // never accepted
        }
        return;
    }
    if (flags & SYN) { // duplicate SYN (our SYN-ACK was lost): resend it
        if (t->state == TcpState::SynRcvd) send_segment(t, t->iss, SYN | ACK, nullptr, 0);
        else send_segment(t, t->snd_nxt, ACK, nullptr, 0);
        return;
    }
    if (!(flags & ACK)) return;
    if (t->ts_ok && op.ts) {
        if (seq_lt(op.tsval, t->ts_recent)) {   // PAWS: an old duplicate; ACK and drop it
            send_segment(t, t->snd_nxt, ACK, nullptr, 0);
            return;
        }
        if (seq_le(seq, t->rcv_nxt)) t->ts_recent = op.tsval;
    }

    if (t->state == TcpState::SynRcvd) {
        if (ack != t->iss + 1) {
            send_rst(src, dst, sport, dport, ack, 0, false);
            return;
        }
        t->state = TcpState::Established;
        t->snd_una = ack;
        t->snd_wnd = (uint32_t)wnd << t->snd_wscale;
        t->rtx_deadline = 0;
        t->retries = 0;
        if (t->parent) {
            t->parent->accept_q.push_back(&t->qlink);
            wake(t->parent);
        }
    }
    if (t->sack_ok)
        for (int i = 0; i < op.nsack; i++) sack_add(t, op.sack[i][0], op.sack[i][1]);
    process_ack(t, ack, (uint32_t)wnd << t->snd_wscale, t->ts_ok && op.ts ? op.tsecr : 0);

    bool need_ack = false;
    bool accepting = t->state == TcpState::Established || t->state == TcpState::FinWait1 ||
                     t->state == TcpState::FinWait2;
    bool stored_all = !plen;   // every payload byte is in the ring, now or from before
    if (plen && accepting) {
        need_ack = true;
        int32_t rel = (int32_t)(seq - t->rcv_nxt);
        size_t skip = rel < 0 ? (size_t)-(int64_t)rel : 0;   // bytes we already have
        if (rel < 0) rel = 0;
        size_t room = rbuf_free(t);
        if (skip >= plen) {
            stored_all = true;
        } else if ((size_t)rel < room) {
            size_t n = plen - skip;
            if (n > room - rel) n = room - rel;   // the rest is retransmitted later
            bool fits = rel == 0 || ooo_add(t, t->rcv_nxt + rel, t->rcv_nxt + rel + (uint32_t)n);
            if (fits) {
                size_t at = t->rhead + t->rlen + rel;
                for (size_t i = 0; i < n; i++) t->rbuf[(at + i) % TCP_BUF] = payload[skip + i];
                stored_all = skip + n == plen;
            }
            if (rel == 0) {
                t->rlen += n;
                t->rcv_nxt += (uint32_t)n;
                ooo_merge(t);
                wake(t);
            }
        }
    } else if (plen) {
        need_ack = true;
    }
    // a FIN is in sequence once everything before it has arrived (perhaps out of order)
    if ((flags & FIN) && stored_all && !t->fin_rcvd && !seq_lt(seq + (uint32_t)plen, t->rcv_nxt)) {
        t->fin_pending = true;
        t->fin_seq = seq + (uint32_t)plen;
        need_ack = true;
    }
    if (t->fin_pending && t->fin_seq == t->rcv_nxt && !t->fin_rcvd) {
        t->rcv_nxt++;
        t->fin_rcvd = true;
        need_ack = true;
        switch (t->state) {
        case TcpState::Established: t->state = TcpState::CloseWait; break;
        case TcpState::FinWait1:
            t->state = t->fin_sent && t->snd_una == t->snd_nxt ? TcpState::TimeWait : TcpState::Closing;
            break;
        case TcpState::FinWait2: t->state = TcpState::TimeWait; break;
        default: break;
        }
        if (t->state == TcpState::TimeWait) t->timewait_deadline = kern::uptime_ms() + 2000;
        wake(t);
    }
    if (need_ack) send_segment(t, t->snd_nxt, ACK, nullptr, 0);
    output(t);
}

// ---------------------------------------------------------------- path MTU
bool tcp_path_mtu(const Addr& dst, const uint8_t* hdr, uint32_t room) {
    uint16_t lport = (uint16_t)(hdr[0] << 8 | hdr[1]), rport = (uint16_t)(hdr[2] << 8 | hdr[3]);
    uint32_t seq = get32(hdr + 4);
    Tcb* t = nullptr;
    list_for_each(n, g_tcbs) {
        Tcb* c = container_of(n, Tcb, link);
        if (c->lport == lport && c->rport == rport && c->rip == dst && c->state != TcpState::Listen &&
            c->state != TcpState::Closed) { t = c; break; }
    }
    if (!t || seq_lt(seq, t->snd_una) || !seq_lt(seq, t->snd_max)) return false;   // not in flight: forged or stale
    if (room <= sizeof(TcpHdr) + 12 + 64) return false;
    uint32_t mss = room - (uint32_t)sizeof(TcpHdr) - (t->ts_ok ? 12 : 0);
    if (t->probe_len && seq_le(t->probe_seq, seq) && seq_lt(seq, t->probe_seq + t->probe_len)) {
        probe_lost(t, mss);   // the probe was too big: resend its data in segments that fit
        if (mss < t->mss) t->mss = mss, probe_later(t);
        rewind(t);
        output(t);
        if (!t->rtx_deadline) arm_rtx(t);
        return true;
    }
    if (mss >= t->mss) return true;
    t->mss = mss;
    probe_later(t);
    if (t->snd_nxt != t->snd_una && t->state != TcpState::SynSent && t->state != TcpState::SynRcvd) {
        rewind(t);   // what was sent is lost: send it again in smaller segments, at once
        output(t);
        if (!t->rtx_deadline) arm_rtx(t);
    }
    return true;
}

// ---------------------------------------------------------------- user operations
static bool interrupted() { return proc::interrupted(); }

int tcp_connect(Tcb* t, const Addr& dst, uint16_t port, uint16_t lport, bool nonblock) {
    Addr lip;
    if (!source_address(dst, &lip)) return -MOS_ENETUNREACH;
    if (t->state != TcpState::Closed) return -MOS_EINVAL;
    t->lip = lip;
    t->rip = dst;
    t->rport = port;
    t->lport = lport ? lport : alloc_ephemeral_port(true);
    t->iss = new_iss();
    t->ts_off = new_iss() * 2654435761u;
    t->snd_una = t->iss;
    t->snd_nxt = t->iss + 1;
    t->snd_max = t->snd_nxt;
    t->state = TcpState::SynSent;
    t->rto = 1000;
    t->error = 0;
    send_segment(t, t->iss, SYN, nullptr, 0);
    arm_rtx(t);
    if (nonblock) return -MOS_EINPROGRESS;   // poll for POLLOUT, then read SO_ERROR
    return tcp_connect_wait(t, false);
}

int tcp_connect_wait(Tcb* t, bool nonblock) {
    while (t->state == TcpState::SynSent) {
        if (nonblock) return -MOS_EALREADY;
        t->cv.wait(g_lock);
        if (interrupted()) return -MOS_EINTR;
    }
    if (t->state == TcpState::Established || t->state == TcpState::CloseWait) return 0;
    return t->error ? t->error : -MOS_ECONNREFUSED;
}

int tcp_listen(Tcb* t, uint16_t port, int backlog, uint8_t families) {
    if (t->state != TcpState::Closed) return -MOS_EINVAL;
    NetIf* nif = default_if();
    t->lip = families & FAM_V6 ? Addr{} : Addr::v4(nif ? nif->ip : 0);   // :: or the interface address
    t->families = families;
    t->lport = port;
    t->backlog = backlog > 0 ? (backlog > 64 ? 64 : backlog) : 8;
    t->state = TcpState::Listen;
    return 0;
}

int tcp_accept(Tcb* l, Tcb** out, bool nonblock) {
    if (l->state != TcpState::Listen) return -MOS_EINVAL;
    while (l->accept_q.empty()) {
        if (nonblock) return -MOS_EAGAIN;
        l->cv.wait(g_lock);
        if (interrupted()) return -MOS_EINTR;
        if (l->state != TcpState::Listen) return -MOS_EINVAL;
    }
    Tcb* c = container_of(l->accept_q.pop_front(), Tcb, qlink);
    c->parent = nullptr;
    l->children--;
    *out = c;
    return 0;
}

int64_t tcp_send(Tcb* t, const uint8_t* data, size_t len, bool nonblock) {
    size_t done = 0;
    while (done < len) {
        if (t->error) return done ? (int64_t)done : t->error;
        if (t->state != TcpState::Established && t->state != TcpState::CloseWait)
            return done ? (int64_t)done : (t->state == TcpState::SynSent ? -MOS_ENOTCONN : -MOS_EPIPE);
        if (t->fin_queued) return done ? (int64_t)done : -MOS_EPIPE;
        size_t space = TCP_BUF - t->slen;
        if (space == 0) {
            if (nonblock) return done ? (int64_t)done : -MOS_EAGAIN;
            t->cv.wait(g_lock);
            if (interrupted()) return done ? (int64_t)done : -MOS_EINTR;
            continue;
        }
        size_t n = len - done < space ? len - done : space;
        memcpy(t->sbuf + t->slen, data + done, n);
        t->slen += n;
        done += n;
        output(t);
    }
    return (int64_t)done;
}

int64_t tcp_recv(Tcb* t, uint8_t* out, size_t len, bool nonblock, bool peek) {
    while (t->rlen == 0) {
        if (t->fin_rcvd || t->state == TcpState::Closed) return t->error && !t->fin_rcvd ? t->error : 0;
        if (t->state == TcpState::SynSent) return -MOS_ENOTCONN;
        if (t->state == TcpState::Listen) return -MOS_ENOTCONN;
        if (nonblock) return -MOS_EAGAIN;
        t->cv.wait(g_lock);
        if (interrupted()) return -MOS_EINTR;
    }
    size_t n = len < t->rlen ? len : t->rlen;
    for (size_t i = 0; i < n; i++) out[i] = t->rbuf[(t->rhead + i) % TCP_BUF];
    if (!peek) {
        bool was_small = rbuf_free(t) < t->mss;
        t->rhead = (t->rhead + n) % TCP_BUF;
        t->rlen -= n;
        if (was_small && t->state != TcpState::Closed) send_segment(t, t->snd_nxt, ACK, nullptr, 0); // window update
    }
    return (int64_t)n;
}

uint32_t tcp_poll(Tcb* t) {
    if (t->state == TcpState::Listen) return t->accept_q.empty() ? 0 : MOS_POLLIN;
    if (t->state == TcpState::SynSent || t->state == TcpState::SynRcvd) return 0;
    uint32_t r = 0;
    if (t->rlen || t->fin_rcvd || t->state == TcpState::Closed) r |= MOS_POLLIN;
    if (t->state == TcpState::Closed) r |= MOS_POLLHUP;
    if (t->error) r |= MOS_POLLERR;
    if ((t->state == TcpState::Established || t->state == TcpState::CloseWait) && !t->fin_queued && t->slen < TCP_BUF)
        r |= MOS_POLLOUT;
    return r;
}

void tcp_shutdown_write(Tcb* t) {
    if (t->state == TcpState::Established || t->state == TcpState::CloseWait || t->state == TcpState::SynRcvd) {
        t->fin_queued = true;
        output(t);
    }
}

void tcp_close(Tcb* t) {
    t->user_closed = true;
    switch (t->state) {
    case TcpState::Closed:
    case TcpState::Listen:
    case TcpState::SynSent:
        become_closed(t, 0);
        destroy(t);
        return;
    default:
        tcp_shutdown_write(t);
        wake(t);
    }
}

} // namespace net
