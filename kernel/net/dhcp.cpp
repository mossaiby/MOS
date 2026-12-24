// DHCP client (RFC 2131): DISCOVER -> OFFER -> REQUEST -> ACK; sets address, mask,
// router and DNS server on the interface.
#include "net/net.h"
#include "arch/arch.h"
#include "core/log.h"
#include "core/time.h"
#include "mos_common.h"

namespace net {

struct __attribute__((packed)) DhcpMsg {
    uint8_t op, htype, hlen, hops;
    uint32_t xid;
    uint16_t secs, flags;
    uint32_t ciaddr, yiaddr, siaddr, giaddr;
    uint8_t chaddr[16];
    uint8_t sname[64];
    uint8_t file[128];
    uint32_t magic;
    uint8_t options[312];
};

struct DhcpState {
    uint32_t xid;
    int stage;            // 0 waiting offer, 1 waiting ack, 2 done
    ip4 offered, server, mask, router, dns;
    sched::CondVar cv;
};
static DhcpState* g_dhcp;

static void parse_options(const uint8_t* o, size_t len, uint8_t* type, DhcpState* s) {
    size_t i = 0;
    while (i < len && o[i] != 255) {
        if (o[i] == 0) { i++; continue; }
        if (i + 1 >= len) break;
        uint8_t code = o[i], l = o[i + 1];
        const uint8_t* v = o + i + 2;
        if (i + 2 + l > len) break;
        auto be32 = [&](const uint8_t* p) { return (ip4)p[0] << 24 | p[1] << 16 | p[2] << 8 | p[3]; };
        switch (code) {
        case 53: if (l >= 1) *type = v[0]; break;
        case 1: if (l >= 4) s->mask = be32(v); break;
        case 3: if (l >= 4) s->router = be32(v); break;
        case 6: if (l >= 4) s->dns = be32(v); break;
        case 54: if (l >= 4) s->server = be32(v); break;
        }
        i += 2 + l;
    }
}

static void on_reply(ip4, uint16_t, const uint8_t* data, size_t len) {
    DhcpState* s = g_dhcp;
    if (!s || len < 240) return;
    const DhcpMsg* m = (const DhcpMsg*)data;
    if (m->op != 2 || ntohl(m->xid) != s->xid || ntohl(m->magic) != 0x63825363) return;
    uint8_t type = 0;
    parse_options(m->options, len - 240, &type, s);
    if (type == 2 && s->stage == 0) { // OFFER
        s->offered = ntohl(m->yiaddr);
        s->stage = 1;
        s->cv.broadcast();
    } else if (type == 5 && s->stage == 1) { // ACK
        s->offered = ntohl(m->yiaddr);
        s->stage = 2;
        s->cv.broadcast();
    } else if (type == 6) { // NAK
        s->stage = -1;
        s->cv.broadcast();
    }
}

static void send_msg(NetIf* nif, DhcpState* s, uint8_t type) {
    DhcpMsg m;
    memset(&m, 0, sizeof m);
    m.op = 1;
    m.htype = 1;
    m.hlen = 6;
    m.xid = htonl(s->xid);
    m.flags = htons(0x8000); // ask for broadcast replies (we have no address yet)
    memcpy(m.chaddr, nif->mac, 6);
    m.magic = htonl(0x63825363);
    uint8_t* o = m.options;
    *o++ = 53; *o++ = 1; *o++ = type;
    if (type == 3) {
        *o++ = 50; *o++ = 4;
        for (int i = 3; i >= 0; i--) *o++ = (uint8_t)(s->offered >> (i * 8));
        *o++ = 54; *o++ = 4;
        for (int i = 3; i >= 0; i--) *o++ = (uint8_t)(s->server >> (i * 8));
    }
    *o++ = 55; *o++ = 3; *o++ = 1; *o++ = 3; *o++ = 6; // parameter request list
    *o++ = 12; *o++ = 3; *o++ = 'm'; *o++ = 'o'; *o++ = 's'; // host name
    *o++ = 255;
    udp_send_raw(0, BROADCAST, 68, 67, &m, (size_t)(o - (uint8_t*)&m));
}

// Wait while s->stage == stage, at most until deadline, resending msg every second (a lost
// DISCOVER or REQUEST is retried instead of failing). Never passes 0 to wait_for (= forever).
static void await_stage(NetIf* nif, DhcpState* s, int stage, int msg, uint64_t deadline) {
    uint64_t resend = kern::uptime_ms() + 1000;
    for (;;) {
        uint64_t now = kern::uptime_ms();
        if (s->stage != stage || now >= deadline) return;
        if (now >= resend) {
            send_msg(nif, s, msg);
            resend = now + 1000;
        }
        uint64_t until = resend < deadline ? resend : deadline;
        s->cv.wait_for(g_lock, until > now ? until - now : 1);
    }
}

int dhcp_configure(NetIf* nif, uint32_t timeout_ms) {
    sched::MutexGuard g(g_lock);
    if (g_dhcp) return -MOS_EBUSY; // one exchange at a time: the reply hook has one state
    if (!timeout_ms) timeout_ms = 1;
    DhcpState s;
    s.xid = (uint32_t)arch::cycle_counter();
    s.stage = 0;
    s.offered = s.server = s.mask = s.router = s.dns = 0;
    g_dhcp = &s;
    udp_set_hook(68, on_reply);
    ip4 saved_ip = nif->ip;
    nif->ip = 0;
    uint64_t deadline = kern::uptime_ms() + timeout_ms;
    send_msg(nif, &s, 1); // DISCOVER
    await_stage(nif, &s, 0, 1, deadline);
    if (s.stage == 1) {
        send_msg(nif, &s, 3); // REQUEST
        await_stage(nif, &s, 1, 3, deadline);
    }
    udp_set_hook(68, nullptr);
    g_dhcp = nullptr;
    if (s.stage != 2) {
        nif->ip = saved_ip;
        return -MOS_ETIMEDOUT;
    }
    nif->ip = s.offered;
    nif->mask = s.mask ? s.mask : make_ip(255, 255, 255, 0);
    nif->gw = s.router;
    nif->dns = s.dns;
    nif->dhcp = true;
    LOG("dhcp", "%u.%u.%u.%u/%u.%u.%u.%u gw %u.%u.%u.%u dns %u.%u.%u.%u", nif->ip >> 24, (nif->ip >> 16) & 255,
        (nif->ip >> 8) & 255, nif->ip & 255, nif->mask >> 24, (nif->mask >> 16) & 255, (nif->mask >> 8) & 255,
        nif->mask & 255, nif->gw >> 24, (nif->gw >> 16) & 255, (nif->gw >> 8) & 255, nif->gw & 255, nif->dns >> 24,
        (nif->dns >> 16) & 255, (nif->dns >> 8) & 255, nif->dns & 255);
    return 0;
}

} // namespace net
