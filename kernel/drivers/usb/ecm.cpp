// USB network adapters: CDC Ethernet Control Model (USB CDC 1.2 and its ECM subclass
// specification 1.2). Written from the specifications; no Linux code.
//
// An ECM function has a communications interface (class 2, subclass 6) whose functional
// descriptors name the data interface (Union) and the adapter's MAC address (Ethernet
// Networking, iMACAddress string), plus an interrupt-IN endpoint for notifications (link up or
// down). The data interface's alternate setting 1 has a bulk-IN and a bulk-OUT endpoint that
// carry plain Ethernet frames, one per transfer: a short packet (or a zero-length one) ends it.
//
// Each adapter becomes a network interface ethN. A receive thread polls the bulk-IN endpoint
// through Hcd::poll_bulk, which never holds the controller while nothing arrives, so the
// adapter shares its controller with keyboards and USB sticks. Adapters present at boot are
// registered after the PCI and platform NICs (dev::probe_network), so a built-in NIC stays
// the default interface; adapters plugged in later register at once, and an adapter plugged
// in again gets its old interface back.
#include "drivers/usb/core.h"
#include "drivers/usb.h"
#include "net/net.h"
#include "sched/sync.h"
#include "sched/sched.h"
#include "core/log.h"
#include "mm/mm.h"
#include "mos_common.h"

namespace usb {

namespace {

constexpr int MAX_ECM = 4;
constexpr uint8_t CS_INTERFACE = 0x24, CDC_UNION = 0x06, CDC_ETHERNET = 0x0F;
constexpr uint8_t SET_ETHERNET_PACKET_FILTER = 0x43;
constexpr uint16_t FILTER_DIRECTED = 4, FILTER_BROADCAST = 8, FILTER_ALL_MULTICAST = 2;
constexpr uint8_t NOTIFY_NETWORK_CONNECTION = 0x00;

struct Ecm {
    Device* dev = nullptr;
    Pipe* in = nullptr;
    Pipe* out = nullptr;
    Pipe* notify = nullptr;
    uint16_t out_maxp = 64;
    uint8_t comm = 0, data = 0;
    net::NetIf nif;
    sched::Mutex lock;          // transmit against unplugging
    volatile bool gone = false;
    volatile bool rx_running = false;
    bool registered = false;
    uint8_t* rxbuf = nullptr;
    uint64_t rx_frames = 0, tx_frames = 0, rx_errors = 0, notifications = 0, arp_replies = 0;
};

Ecm* g_ecm[MAX_ECM];
int g_necm;
sched::Mutex g_ecm_lock;        // the table and registration
bool g_net_started;

int ctrl(Device* d, uint8_t type, uint8_t req, uint16_t value, uint16_t index, void* data, uint16_t len) {
    uint8_t s[8] = {type, req, (uint8_t)value, (uint8_t)(value >> 8), (uint8_t)index, (uint8_t)(index >> 8),
                    (uint8_t)len, (uint8_t)(len >> 8)};
    return d->hc->control(d->hc, d, s, data, len);
}

void clear_halt(Device* d, Pipe* p) {
    ctrl(d, 0x02, 1, 0, d->hc->pipe_endpoint(p), nullptr, 0); // CLEAR_FEATURE(ENDPOINT_HALT)
}

int hexval(uint8_t c) {
    if (c >= '0' && c <= '9') return c - '0';
    c |= 0x20;
    return c >= 'a' && c <= 'f' ? c - 'a' + 10 : -1;
}

// iMACAddress: a string of 12 hex digits (UTF-16LE).
bool read_mac(Device* d, uint8_t index, uint8_t mac[6]) {
    uint8_t s[32] = {};
    if (!index || ctrl(d, 0x80, 6, (uint16_t)(3 << 8 | index), 0x0409, s, sizeof s) < 26 || s[1] != 3) return false;
    for (int i = 0; i < 6; i++) {
        int hi = hexval(s[2 + i * 4]), lo = hexval(s[4 + i * 4]);
        if (hi < 0 || lo < 0) return false;
        mac[i] = (uint8_t)(hi << 4 | lo);
    }
    return true;
}

void register_locked(Ecm* e) {
    if (e->registered) return;
    if (net::netif_count() >= 4) {
        LOG("usb", "ecm: no network interface slot left for %02x:%02x:%02x:%02x:%02x:%02x", e->nif.mac[0],
            e->nif.mac[1], e->nif.mac[2], e->nif.mac[3], e->nif.mac[4], e->nif.mac[5]);
        return;
    }
    kern::ksnprintf(e->nif.name, sizeof e->nif.name, "eth%d", net::netif_count());
    net::register_netif(&e->nif);
    e->registered = true;
    LOG("net", "%s: USB CDC Ethernet %02x:%02x:%02x:%02x:%02x:%02x, link %s", e->nif.name, e->nif.mac[0],
        e->nif.mac[1], e->nif.mac[2], e->nif.mac[3], e->nif.mac[4], e->nif.mac[5], e->nif.up ? "up" : "down");
}

int ecm_transmit(net::NetIf* nif, const void* frame, size_t len) {
    auto* e = (Ecm*)nif->priv;
    if (len > (size_t)BULK_POLL_MAX) return -1;
    sched::MutexGuard g(e->lock);
    if (e->gone) return -1;
    Hcd* hc = e->dev->hc;
    int r = hc->bulk(hc, e->out, const_cast<void*>(frame), (uint32_t)len, 500);
    if (r == -2) clear_halt(e->dev, e->out);
    if (r != (int)len) return -1;
    if (len % e->out_maxp == 0) hc->bulk(hc, e->out, const_cast<void*>(frame), 0, 500); // ends the transfer
    e->tx_frames++;
    return 0;
}

// An ARP reply from 10.0.2.2 (the QEMU user network's gateway): the self-test's probe answered.
bool arp_reply_from_gateway(const uint8_t* f, int n) {
    return n >= 42 && f[12] == 0x08 && f[13] == 0x06 && f[20] == 0 && f[21] == 2 && f[28] == 10 && f[29] == 0 &&
           f[30] == 2 && f[31] == 2;
}

void rx_thread(void* arg) {
    auto* e = (Ecm*)arg;
    Hcd* hc = e->dev->hc;
    uint8_t note[16];
    for (uint32_t idle = 0; !e->gone;) {
        int n = hc->poll_bulk(hc, e->in, e->rxbuf, BULK_POLL_MAX);
        if (n >= 14) {
            e->rx_frames++;
            if (arp_reply_from_gateway(e->rxbuf, n)) e->arp_replies++;
            net::receive(&e->nif, e->rxbuf, (size_t)n);
            idle = 0;
            continue;
        }
        if (n == -2) {
            clear_halt(e->dev, e->in);
        } else if (n < 0) {
            e->rx_errors++;
            sched::sleep_ms(10);
        }
        if (e->notify && (idle++ & 15) == 0) {
            int k = hc->poll_interrupt(hc, e->notify, note, sizeof note);
            if (k >= 8 && note[0] == 0xA1 && note[1] == NOTIFY_NETWORK_CONNECTION) {
                e->notifications++;
                bool up = note[2] != 0;
                if (up != e->nif.up && e->registered) LOG("net", "%s: link %s", e->nif.name, up ? "up" : "down");
                e->nif.up = up;
            }
        }
        sched::sleep_ms(1);
    }
    e->rx_running = false;
}

} // namespace

bool ecm_supported(const uint8_t* cfg, int len) {
    for (int o = 0; o + 6 < len && cfg[o]; o += cfg[o])
        if (cfg[o + 1] == 4 && cfg[o + 5] == 2 && cfg[o + 6] == 6) return true;
    return false;
}

bool ecm_probe(Device* d, const uint8_t* cfg, int len) {
    if (!ecm_supported(cfg, len)) return false;
    int comm = -1, data = -1, iface = -1, alt = 0, data_alt = -1;
    uint8_t mac_index = 0, notify_ep = 0, notify_interval = 0, in_ep = 0, out_ep = 0;
    uint16_t notify_maxp = 0, in_maxp = 0, out_maxp = 0;
    for (int o = 0; o + 1 < len && cfg[o]; o += cfg[o]) {
        const uint8_t* x = cfg + o;
        if (x[1] == 4 && x[0] >= 9) {   // interface
            iface = x[2];
            alt = x[3];
            if (comm < 0 && x[5] == 2 && x[6] == 6) comm = iface;
        } else if (x[1] == CS_INTERFACE && iface == comm && comm >= 0 && x[0] >= 3) {
            if (x[2] == CDC_UNION && x[0] >= 5) data = x[4];
            if (x[2] == CDC_ETHERNET && x[0] >= 13) mac_index = x[3];
        } else if (x[1] == 5 && x[0] >= 7) {   // endpoint
            uint16_t maxp = (uint16_t)((x[4] | x[5] << 8) & 0x7FF);
            if (iface == comm && comm >= 0 && (x[3] & 3) == 3 && (x[2] & 0x80)) {
                notify_ep = x[2];
                notify_maxp = maxp;
                notify_interval = x[6];
            } else if (iface == data && data >= 0 && (x[3] & 3) == 2 && (data_alt < 0 || data_alt == alt)) {
                data_alt = alt;
                if (x[2] & 0x80) in_ep = x[2], in_maxp = maxp;
                else out_ep = x[2], out_maxp = maxp;
            }
        }
    }
    Hcd* hc = d->hc;
    if (comm < 0 || data < 0 || !in_ep || !out_ep || !in_maxp || !out_maxp) {
        LOG("usb", "%s: device %u: CDC Ethernet function without its data endpoints", hc->name, d->address);
        return true;
    }
    if (!hc->open_bulk || !hc->poll_bulk) {
        LOG("usb", "%s: device %u: USB network adapter needs bulk transfers (not on this controller)", hc->name, d->address);
        return true;
    }
    uint8_t mac[6];
    if (!read_mac(d, mac_index, mac)) {   // a locally administered address of its own
        const uint8_t fallback[6] = {0x02, 0x4D, (uint8_t)(d->vendor >> 8), (uint8_t)d->vendor, (uint8_t)d->product,
                                     (uint8_t)d->address};
        memcpy(mac, fallback, 6);
    }
    ctrl(d, 0x01, 11, 0, (uint16_t)data, nullptr, 0);   // SET_INTERFACE: alternate 0 resets the function
    if (ctrl(d, 0x01, 11, (uint16_t)data_alt, (uint16_t)data, nullptr, 0) < 0) {
        LOG("usb", "%s: device %u: cannot select the data interface", hc->name, d->address);
        return true;
    }
    ctrl(d, 0x21, SET_ETHERNET_PACKET_FILTER, FILTER_DIRECTED | FILTER_BROADCAST | FILTER_ALL_MULTICAST,
         (uint16_t)comm, nullptr, 0);   // optional (a stall is fine): the default passes these too
    Pipe* in = hc->open_bulk(hc, d, in_ep, in_maxp, 0);
    Pipe* out = hc->open_bulk(hc, d, out_ep, out_maxp, 0);
    if (!in || !out) {
        LOG("usb", "%s: device %u: cannot open the network adapter's bulk endpoints", hc->name, d->address);
        return true;
    }
    Pipe* notify = notify_ep && hc->open_interrupt
                       ? hc->open_interrupt(hc, d, notify_ep & 0x0F, notify_maxp, notify_interval) : nullptr;

    sched::MutexGuard g(g_ecm_lock);
    Ecm* e = nullptr;
    for (int i = 0; i < g_necm && !e; i++)   // plugged in again: its old interface
        if (g_ecm[i]->gone && !memcmp(g_ecm[i]->nif.mac, mac, 6)) e = g_ecm[i];
    if (!e) {
        if (g_necm >= MAX_ECM || !(e = new Ecm())) {
            LOG("usb", "%s: device %u: too many USB network adapters", hc->name, d->address);
            return true;
        }
        e->rxbuf = (uint8_t*)mm::kmalloc(BULK_POLL_MAX);
        memcpy(e->nif.mac, mac, 6);
        e->nif.transmit = ecm_transmit;
        e->nif.priv = e;
        g_ecm[g_necm++] = e;
    }
    {
        sched::MutexGuard eg(e->lock);
        e->dev = d;
        e->in = in;
        e->out = out;
        e->notify = notify;
        e->out_maxp = out_maxp;
        e->comm = (uint8_t)comm;
        e->data = (uint8_t)data;
        e->nif.up = true;   // until a notification says otherwise
        e->gone = false;
    }
    LOG("usb", "%s: device %u: CDC Ethernet, %02x:%02x:%02x:%02x:%02x:%02x, bulk %02x/%02x (%u bytes)%s", hc->name,
        d->address, mac[0], mac[1], mac[2], mac[3], mac[4], mac[5], in_ep, out_ep, in_maxp,
        notify ? ", notifications" : "");
    e->rx_running = true;
    sched::start(sched::create_kernel_thread("usb-ecm", rx_thread, e, sched::PRIO_HIGH));
    if (g_net_started) register_locked(e);
    return true;
}

void ecm_detach(Device* d) {
    Ecm* e = nullptr;
    {
        sched::MutexGuard g(g_ecm_lock);
        for (int i = 0; i < g_necm && !e; i++)
            if (g_ecm[i]->dev == d && !g_ecm[i]->gone) e = g_ecm[i];
    }
    if (!e) return;
    {
        sched::MutexGuard g(e->lock);   // waits for a frame being sent
        e->gone = true;
        e->nif.up = false;
    }
    for (int i = 0; i < 2000 && e->rx_running; i++) sched::sleep_ms(1);   // its pipes are freed next
    LOG("usb", "%s: USB network adapter removed", e->registered ? e->nif.name : "ecm");
}

// dev::probe_network: the adapters found so far become interfaces after the built-in NICs.
void ecm_register_boot() {
    sched::MutexGuard g(g_ecm_lock);
    g_net_started = true;
    for (int i = 0; i < g_necm; i++)
        if (!g_ecm[i]->gone) register_locked(g_ecm[i]);
}

int ecm_count() { return g_necm; }

bool ecm_stats(int i, EcmStats* out, void** nif) {
    sched::MutexGuard g(g_ecm_lock);
    if (i < 0 || i >= g_necm) return false;
    Ecm* e = g_ecm[i];
    out->rx_frames = e->rx_frames;
    out->tx_frames = e->tx_frames;
    out->rx_errors = e->rx_errors;
    out->notifications = e->notifications;
    out->arp_replies = e->arp_replies;
    out->link = e->nif.up && !e->gone;
    *nif = e->registered ? &e->nif : nullptr;
    return true;
}

} // namespace usb
