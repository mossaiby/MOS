// Reassembly of fragmented IPv4 and IPv6 packets (RFC 791, RFC 8200 section 4.5).
//
// A packet in reassembly is keyed by source, destination, identification and protocol.
// Each slot keeps a 64 KiB buffer and a bitmap of the 8-byte blocks received. A packet
// whose fragments overlap is dropped (RFC 5722), and one not complete within 30 seconds
// is dropped by the network timer. At most REASM_SLOTS packets are reassembled at once;
// a new one replaces the oldest. All functions run with g_lock held.
#include "net/net.h"
#include "core/time.h"
#include "mm/mm.h"
#include "mos_common.h"

namespace net {

constexpr int REASM_SLOTS = 8;
constexpr size_t REASM_MAX = 65535;                 // largest reassembled payload
constexpr size_t REASM_BLOCKS = (REASM_MAX + 7) / 8;
constexpr uint64_t REASM_TIMEOUT_MS = 30000;

struct Reasm {
    bool used;
    Addr src, dst;
    uint32_t id;
    uint8_t proto;
    size_t total;            // payload length, known once the last fragment arrived (0: not yet)
    size_t blocks_got;
    uint64_t started;
    uint8_t* buf;
    uint8_t bits[(REASM_BLOCKS + 7) / 8];
};
static Reasm g_reasm[REASM_SLOTS];

static void drop(Reasm& r) {
    mm::kfree(r.buf);
    r.buf = nullptr;
    r.used = false;
}

static bool test_bit(const Reasm& r, size_t i) { return r.bits[i / 8] & (1u << (i % 8)); }

static Reasm* slot_for(const Addr& src, const Addr& dst, uint32_t id, uint8_t proto) {
    Reasm* oldest = &g_reasm[0];
    Reasm* free_slot = nullptr;
    for (auto& r : g_reasm) {
        if (r.used && r.id == id && r.proto == proto && r.src == src && r.dst == dst) return &r;
        if (!r.used && !free_slot) free_slot = &r;
        if (r.used && r.started < oldest->started) oldest = &r;
    }
    Reasm* r = free_slot;
    if (!r) {
        r = oldest;
        drop(*r);
    }
    uint8_t* buf = (uint8_t*)mm::kmalloc(REASM_MAX);
    if (!buf) return nullptr;
    memset(r, 0, sizeof *r);
    r->used = true;
    r->src = src;
    r->dst = dst;
    r->id = id;
    r->proto = proto;
    r->started = kern::uptime_ms();
    r->buf = buf;
    return r;
}

uint8_t* reasm_add(const Addr& src, const Addr& dst, uint32_t id, uint8_t proto, size_t off, bool more,
                   const uint8_t* data, size_t len, size_t* out_len) {
    if (off + len > REASM_MAX || (more && (len == 0 || len % 8))) return nullptr;   // malformed
    Reasm* r = slot_for(src, dst, id, proto);
    if (!r) return nullptr;
    size_t end = off + len;
    if ((r->total && end > r->total) || (!more && r->total && end != r->total)) {
        drop(*r);
        return nullptr;
    }
    if (!more) {
        // nothing received so far may lie past the end
        for (size_t i = (end + 7) / 8; i < REASM_BLOCKS; i++)
            if (test_bit(*r, i)) { drop(*r); return nullptr; }
        r->total = end;
    }
    size_t first = off / 8, last = (end + 7) / 8;   // blocks [first, last)
    for (size_t i = first; i < last; i++)
        if (test_bit(*r, i)) { drop(*r); return nullptr; }   // overlap: RFC 5722
    for (size_t i = first; i < last; i++) r->bits[i / 8] |= (uint8_t)(1u << (i % 8));
    r->blocks_got += last - first;
    memcpy(r->buf + off, data, len);
    if (!r->total || r->blocks_got != (r->total + 7) / 8) return nullptr;
    uint8_t* done = r->buf;
    *out_len = r->total;
    g_rx_csum_ok = false;   // the checksum covers the whole packet: check it in software
    r->buf = nullptr;
    r->used = false;
    return done;
}

void reasm_timer(uint64_t now) {
    for (auto& r : g_reasm)
        if (r.used && now - r.started >= REASM_TIMEOUT_MS) drop(r);
}

} // namespace net
