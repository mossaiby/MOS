// USB core: enumeration, configuration, HID and hub class drivers (USB 2.0 spec ch. 9 and
// 11, HID 1.11 boot protocol). No Linux code.
#include "drivers/usb/core.h"
#include "drivers/usb.h"
#include "drivers/input.h"
#include "sched/sched.h"
#include "sched/sync.h"
#include "arch/arch.h"
#include "core/log.h"
#include "mm/mm.h"
#include "mos_common.h"
#include <mos/gui.h>

namespace usb {

static constexpr int MAX_DEVICES = 32, MAX_HID = 8, MAX_HCDS = 8;

struct Hid {
    Device* dev;
    Pipe* pipe;
    int kind;              // 1 keyboard, 2 boot mouse, 3 tablet
    uint8_t prev[8];
    uint8_t maxp;
};

static Device* g_devs[MAX_DEVICES];
static int g_ndev, g_nhubs;
static Hid g_hid[MAX_HID];
static int g_nhid;
static uint64_t g_reports;
static volatile uint32_t g_last_key, g_last_abs_x; // tests
static Hcd* g_hcds[MAX_HCDS];
static int g_nhcd;
static uint32_t g_attached, g_removed;   // written by the hot-plug thread only
static bool g_started;     // the hot-plug thread runs: attaches from now on are hot-plug events
// The device and HID tables. Only the enumeration and hot-plug code changes them (one thread
// at a time); the HID thread holds the lock while it polls, so a detach never frees a pipe
// that is being polled.
static sched::Mutex g_tree;

static const char* speed_name(Speed s) {
    return s == SPEED_LOW ? "low" : s == SPEED_FULL ? "full" : s == SPEED_HIGH ? "high" : "super";
}

static int get_descriptor(Device* d, uint8_t type, uint8_t index, void* out, uint16_t len, uint8_t req_type = 0x80) {
    uint8_t s[8] = {req_type, 6, index, type, 0, 0, (uint8_t)len, (uint8_t)(len >> 8)};
    return d->hc->control(d->hc, d, s, out, len);
}

static int request(Device* d, uint8_t type, uint8_t req, uint16_t value, uint16_t index) {
    uint8_t s[8] = {type, req, (uint8_t)value, (uint8_t)(value >> 8), (uint8_t)index, (uint8_t)(index >> 8), 0, 0};
    return d->hc->control(d->hc, d, s, nullptr, 0);
}

// Configuration descriptor `index` with its interfaces and endpoints (up to 512 bytes): its length, or 0.
static int read_config(Device* d, uint8_t index, uint8_t* cfg) {
    if (get_descriptor(d, 2, index, cfg, 9) < 9) return 0;
    int total = cfg[2] | cfg[3] << 8;
    if (total > 512) total = 512;
    if (total < 9 || get_descriptor(d, 2, index, cfg, (uint16_t)total) < total) return 0;
    return total;
}

// ---------------------------------------------------------------- HID
static void setup_hid(Device* d, const uint8_t* cfg, int len) {
    int cls = -1, sub = 0, proto = 0, num = 0;
    for (int o = 0; o + 1 < len && cfg[o]; o += cfg[o]) {
        const uint8_t* x = cfg + o;
        if (x[1] == 4) { // interface
            num = x[2];
            cls = x[5];
            sub = x[6];
            proto = x[7];
        } else if (x[1] == 5 && cls == 3 && (x[2] & 0x80) && (x[3] & 3) == 3 && g_nhid < MAX_HID) {
            Hid h = {};
            h.dev = d;
            h.kind = proto == 1 ? 1 : proto == 2 ? 2 : 3;
            h.maxp = x[4] > 8 ? 8 : x[4];
            if (h.kind != 3 && sub == 1) request(d, 0x21, 0x0B, 0, (uint16_t)num); // SET_PROTOCOL: boot
            request(d, 0x21, 0x0A, 0, (uint16_t)num);                                // SET_IDLE
            uint16_t maxp = (uint16_t)(x[4] | x[5] << 8);
            h.pipe = d->hc->open_interrupt(d->hc, d, x[2] & 0x0F, maxp, x[6]);
            if (!h.pipe) return;
            {
                sched::MutexGuard g(g_tree);
                if (g_nhid < MAX_HID) g_hid[g_nhid++] = h;
            }
            LOG("usb", "%s: HID %s on endpoint %u", d->hc->name,
                h.kind == 1 ? "keyboard" : h.kind == 2 ? "mouse" : "tablet", x[2] & 0x0F);
            cls = -1;
        }
    }
}

static uint32_t hid_key(uint8_t u, bool shift, uint32_t* ch) {
    static const char lower[] = "abcdefghijklmnopqrstuvwxyz1234567890\n\033\b\t -=[]\\#;'`,./";
    static const char upper[] = "ABCDEFGHIJKLMNOPQRSTUVWXYZ!@#$%^&*()\n\033\b\t _+{}|~:\"~<>?";
    *ch = 0;
    if (u >= 0x04 && u <= 0x38) {
        char c = (shift ? upper : lower)[u - 4];
        *ch = (uint32_t)(unsigned char)c;
        char base = lower[u - 4];
        if (base == '\b') return MOS_KEY_BACKSPACE;
        if (base == '\n') return MOS_KEY_ENTER;
        return (uint32_t)(unsigned char)base;
    }
    if (u >= 0x3A && u <= 0x45) return MOS_KEY_F1 + (u - 0x3A);
    switch (u) {
    case 0x49: return MOS_KEY_INSERT;
    case 0x4A: return MOS_KEY_HOME;
    case 0x4B: return MOS_KEY_PGUP;
    case 0x4C: return MOS_KEY_DELETE;
    case 0x4D: return MOS_KEY_END;
    case 0x4E: return MOS_KEY_PGDN;
    case 0x4F: return MOS_KEY_RIGHT;
    case 0x50: return MOS_KEY_LEFT;
    case 0x51: return MOS_KEY_DOWN;
    case 0x52: return MOS_KEY_UP;
    case 0x39: return MOS_KEY_CAPS;
    }
    return 0;
}

static void keyboard_report(Hid& h, const uint8_t* r) {
    uint8_t mods = r[0], pm = h.prev[0];
    static const uint32_t modkey[8] = {MOS_KEY_CTRL, MOS_KEY_SHIFT, MOS_KEY_ALT, 0, MOS_KEY_CTRL, MOS_KEY_SHIFT, MOS_KEY_ALT, 0};
    for (int b = 0; b < 8; b++)
        if ((((mods ^ pm) >> b) & 1) && modkey[b]) input::key(modkey[b], 0, (mods >> b) & 1);
    bool shift = mods & 0x22, ctrl = mods & 0x11;
    for (int i = 2; i < 8; i++) { // releases
        uint8_t u = h.prev[i];
        if (u < 4) continue;
        bool still = false;
        for (int k = 2; k < 8; k++) still |= r[k] == u;
        if (!still) {
            uint32_t ch;
            uint32_t key = hid_key(u, shift, &ch);
            input::key(key, ch, false);
        }
    }
    for (int i = 2; i < 8; i++) { // presses
        uint8_t u = r[i];
        if (u < 4) continue;
        bool was = false;
        for (int k = 2; k < 8; k++) was |= h.prev[k] == u;
        if (was) continue;
        uint32_t ch;
        uint32_t key = hid_key(u, shift, &ch);
        if (ctrl && ch >= 'a' && ch <= 'z') ch = ch - 'a' + 1;
        else if (ctrl && ch >= 'A' && ch <= 'Z') ch = ch - 'A' + 1;
        if (key) input::key(key, ch, true);
        if (key) g_last_key = key;
    }
    memcpy(h.prev, r, 8);
}

static void hid_report(Hid& h, const uint8_t* r, int len) {
    g_reports++;
    if (h.kind == 1 && len >= 8) {
        keyboard_report(h, r);
    } else if (h.kind == 2 && len >= 3) {
        input::mouse_relative((int8_t)r[1], -(int8_t)r[2], r[0] & 7u, len > 3 ? -(int8_t)r[3] : 0);
    } else if (h.kind == 3 && len >= 5) { // QEMU tablet: buttons, x16, y16 (0..32767), wheel
        uint32_t x = (uint32_t)(r[1] | r[2] << 8), y = (uint32_t)(r[3] | r[4] << 8);
        g_last_abs_x = x;
        input::mouse_absolute(x, y, 32767, r[0] & 7u, len > 5 ? (int8_t)r[5] : 0);
    }
}

static void poll_thread(void*) {
    uint8_t buf[64];
    for (;;) {
        sched::sleep_ms(g_nhid ? 8 : 100);
        sched::MutexGuard g(g_tree);
        for (int i = 0; i < g_nhid; i++) {
            Hid& h = g_hid[i];
            int n = h.dev->hc->poll_interrupt(h.dev->hc, h.pipe, buf, sizeof buf);
            if (n > 0) hid_report(h, buf, n);
        }
    }
}

// ---------------------------------------------------------------- hubs
enum : uint16_t {
    F_PORT_RESET = 4, F_PORT_POWER = 8, F_C_PORT_CONNECTION = 16, F_C_PORT_ENABLE = 17, F_C_PORT_SUSPEND = 18,
    F_C_PORT_OVER_CURRENT = 19, F_C_PORT_RESET = 20,
};

static int port_status(Device* hub, int port, uint32_t* st) {
    uint8_t s[8] = {0xA3, 0, 0, 0, (uint8_t)port, 0, 4, 0}; // GET_STATUS (port)
    uint8_t b[4];
    if (hub->hc->control(hub->hc, hub, s, b, 4) != 4) return -1;
    *st = (uint32_t)(b[0] | b[1] << 8 | b[2] << 16 | b[3] << 24);
    return 0;
}

// Reset a connected hub port; the speed of the device behind it, or 0.
static Speed hub_port_reset(Device* hub, int p) {
    uint32_t st = 0;
    request(hub, 0x23, 3, F_PORT_RESET, (uint16_t)p);
    bool done = false;
    for (int i = 0; i < 50 && !done; i++) {
        sched::sleep_ms(10);
        done = port_status(hub, p, &st) == 0 && (st & (1u << 20)) && !(st & (1u << 4));
    }
    request(hub, 0x23, 1, F_C_PORT_RESET, (uint16_t)p);
    if (!done || !(st & 2)) { // not enabled
        LOG("usb", "hub %u port %d: reset failed", hub->address, p);
        return (Speed)0;
    }
    sched::sleep_ms(10);
    return hub->speed == SPEED_SUPER ? SPEED_SUPER : (st & (1u << 9)) ? SPEED_LOW : (st & (1u << 10)) ? SPEED_HIGH : SPEED_FULL;
}

static void setup_hub(Device* hub, const uint8_t* cfg, int len) {
    uint8_t d[16];
    bool ss = hub->speed == SPEED_SUPER;
    int n = get_descriptor(hub, ss ? 0x2A : 0x29, 0, d, sizeof d, 0xA0);
    if (n < 7) {
        LOG("usb", "hub %u: no hub descriptor", hub->address);
        return;
    }
    hub->hub = true;
    hub->nports = d[2];
    uint32_t power_on_ms = (uint32_t)d[5] * 2;
    g_nhubs++;
    if (hub->hc->hub_configured) hub->hc->hub_configured(hub->hc, hub);
    LOG("usb", "%s: hub with %d port(s) at depth %d", hub->hc->name, hub->nports, hub->depth);
    for (int p = 1; p <= hub->nports; p++) request(hub, 0x23, 3, F_PORT_POWER, (uint16_t)p);
    sched::sleep_ms(power_on_ms < 100 ? 100 : power_on_ms);
    for (int p = 1; p <= hub->nports; p++) {
        uint32_t st;
        if (port_status(hub, p, &st) || !(st & 1)) continue; // nothing connected
        request(hub, 0x23, 1, F_C_PORT_CONNECTION, (uint16_t)p);
        Speed sp = hub_port_reset(hub, p);
        if (sp) attach(hub->hc, hub, p, sp);
    }
    // the status-change endpoint (interrupt IN): a bitmap of the ports that changed (hot-plug)
    for (int o = 0; o + 1 < len && cfg[o]; o += cfg[o])
        if (cfg[o + 1] == 5 && (cfg[o + 2] & 0x80) && (cfg[o + 3] & 3) == 3) {
            hub->status_pipe = hub->hc->open_interrupt(hub->hc, hub, cfg[o + 2] & 0x0F,
                                                       (uint16_t)(cfg[o + 4] | cfg[o + 5] << 8), cfg[o + 6]);
            break;
        }
}

// ---------------------------------------------------------------- enumeration
Device* attach(Hcd* hc, Device* parent, int port, Speed speed) {
    if (g_ndev >= MAX_DEVICES) return nullptr;
    if (parent && parent->depth >= 5) return nullptr; // USB allows 5 tiers of hubs
    auto* d = (Device*)mm::kcalloc(1, sizeof(Device));
    if (!d) return nullptr;
    d->hc = hc;
    d->parent = parent;
    d->port = port;
    d->speed = speed;
    d->depth = parent ? parent->depth + 1 : 0;
    d->root_port = parent ? parent->root_port : port;
    d->route = parent ? parent->route | ((uint32_t)(port > 15 ? 15 : port) << (4 * (d->depth - 1))) : 0;
    if (hc->address(hc, d)) {
        LOG("usb", "%s: port %d (depth %d): addressing failed", hc->name, port, d->depth);
        if (hc->release) hc->release(hc, d); // a slot or address it may hold
        mm::kfree(d);
        return nullptr;
    }
    uint8_t dev[18];
    if (get_descriptor(d, 1, 0, dev, 18) < 18) {
        LOG("usb", "%s: device %u: no device descriptor", hc->name, d->address);
        if (hc->release) hc->release(hc, d); // a slot or address it may hold
        mm::kfree(d);
        return nullptr;
    }
    d->vendor = (uint16_t)(dev[8] | dev[9] << 8);
    d->product = (uint16_t)(dev[10] | dev[11] << 8);
    d->dev_class = dev[4];
    uint8_t* cfg = (uint8_t*)mm::kmalloc(512);
    int total = cfg ? read_config(d, 0, cfg) : 0;
    // Devices with several configurations (USB network adapters: RNDIS first, CDC Ethernet
    // second) get the first one a driver here handles, else the first one.
    if (total && dev[17] > 1 && !ecm_supported(cfg, total)) {
        uint8_t* alt = (uint8_t*)mm::kmalloc(512);
        for (uint8_t i = 1; alt && i < dev[17] && i < 8; i++) {
            int t = read_config(d, i, alt);
            if (t && ecm_supported(alt, t)) {
                memcpy(cfg, alt, (size_t)t);
                total = t;
                break;
            }
        }
        mm::kfree(alt);
    }
    if (!total) {
        mm::kfree(cfg);
        if (hc->release) hc->release(hc, d); // a slot or address it may hold
        mm::kfree(d);
        return nullptr;
    }
    request(d, 0x00, 9, cfg[5], 0); // SET_CONFIGURATION
    {
        sched::MutexGuard g(g_tree);
        g_devs[g_ndev++] = d;
    }
    if (g_started) g_attached++;
    LOG("usb", "%s: %s device %04x:%04x class %u, %s speed, port %d depth %d", hc->name,
        parent ? "hub" : "root", d->vendor, d->product, d->dev_class, speed_name(speed), port, d->depth);
    bool is_hub = d->dev_class == 9;
    for (int o = 0; !is_hub && o + 1 < total && cfg[o]; o += cfg[o])
        if (cfg[o + 1] == 4 && cfg[o + 5] == 9) is_hub = true;
    if (is_hub) setup_hub(d, cfg, total);
    else if (!msc_probe(d, cfg, total) && !ecm_probe(d, cfg, total) && !uac_probe(d, cfg, total)) setup_hid(d, cfg, total);
    mm::kfree(cfg);
    return d;
}

// ---------------------------------------------------------------- hot-plug
static bool present(Device* d) {
    sched::MutexGuard g(g_tree);
    for (int i = 0; i < g_ndev; i++)
        if (g_devs[i] == d) return true;
    return false;
}

static Device* child_at(Hcd* hc, Device* parent, int port) {
    sched::MutexGuard g(g_tree);
    for (int i = 0; i < g_ndev; i++)
        if (g_devs[i]->hc == hc && g_devs[i]->parent == parent && g_devs[i]->port == port) return g_devs[i];
    return nullptr;
}

// The device is gone: detach everything behind it, then the device itself.
static void detach(Device* d) {
    for (;;) {
        Device* c = nullptr;
        {
            sched::MutexGuard g(g_tree);
            for (int i = 0; i < g_ndev && !c; i++)
                if (g_devs[i]->parent == d) c = g_devs[i];
        }
        if (!c) break;
        detach(c);
    }
    {
        sched::MutexGuard g(g_tree);
        for (int i = 0; i < g_nhid;) {
            if (g_hid[i].dev == d) g_hid[i] = g_hid[--g_nhid];
            else i++;
        }
        for (int i = 0; i < g_ndev; i++)
            if (g_devs[i] == d) {
                for (int k = i; k + 1 < g_ndev; k++) g_devs[k] = g_devs[k + 1];
                g_ndev--;
                break;
            }
        if (d->hub) g_nhubs--;
    }
    msc_detach(d);
    ecm_detach(d);
    uac_detach(d);
    if (d->hc->release) d->hc->release(d->hc, d);
    LOG("usb", "%s: device %04x:%04x removed (port %d depth %d)", d->hc->name, d->vendor, d->product, d->port, d->depth);
    g_removed++;
    mm::kfree(d);
}

// A port's connection changed: drop what was there, then attach what is there now.
static void port_changed(Hcd* hc, Device* hub, int port, bool connected) {
    if (Device* old = child_at(hc, hub, port)) detach(old);
    if (!connected) return;
    sched::sleep_ms(100); // connect debounce (USB 2.0 section 7.1.7.3)
    Speed sp;
    if (hub) {
        uint32_t st;
        if (port_status(hub, port, &st) || !(st & 1)) return;
        sp = hub_port_reset(hub, port);
    } else {
        if (!(hc->root_status(hc, port) & ROOT_CONNECTED)) return;
        sp = hc->root_reset(hc, port);
    }
    if (sp) attach(hc, hub, port, sp);
}

static void hub_changes(Device* hub) {
    uint8_t bm[8] = {};
    int n = hub->hc->poll_interrupt(hub->hc, hub->status_pipe, bm, sizeof bm);
    if (n <= 0) return;
    for (int p = 1; p <= hub->nports && p < n * 8; p++) {
        if (!((bm[p / 8] >> (p % 8)) & 1)) continue;
        uint32_t st;
        if (port_status(hub, p, &st)) continue;
        // acknowledge every change, or the hub keeps reporting the port
        if (st & (1u << 17)) request(hub, 0x23, 1, F_C_PORT_ENABLE, (uint16_t)p);
        if (st & (1u << 18)) request(hub, 0x23, 1, F_C_PORT_SUSPEND, (uint16_t)p);
        if (st & (1u << 19)) request(hub, 0x23, 1, F_C_PORT_OVER_CURRENT, (uint16_t)p);
        if (st & (1u << 20)) request(hub, 0x23, 1, F_C_PORT_RESET, (uint16_t)p);
        if (!(st & (1u << 16))) continue;
        request(hub, 0x23, 1, F_C_PORT_CONNECTION, (uint16_t)p);
        port_changed(hub->hc, hub, p, st & 1);
        if (!present(hub)) return; // the hub itself went away
    }
}

static void hotplug_thread(void*) {
    for (;;) {
        sched::sleep_ms(200);
        for (int h = 0; h < g_nhcd; h++) {
            Hcd* hc = g_hcds[h];
            if (!hc->root_status) continue;
            for (int p = 1; p <= hc->nroot; p++) {
                int st = hc->root_status(hc, p);
                if (st & ROOT_CHANGED) port_changed(hc, nullptr, p, st & ROOT_CONNECTED);
            }
        }
        Device* hubs[MAX_DEVICES];
        int n = 0;
        {
            sched::MutexGuard g(g_tree);
            for (int i = 0; i < g_ndev; i++)
                if (g_devs[i]->hub && g_devs[i]->status_pipe) hubs[n++] = g_devs[i];
        }
        for (int i = 0; i < n; i++)
            if (present(hubs[i])) hub_changes(hubs[i]);
    }
}

void register_hcd(Hcd* hc) {
    if (g_nhcd < MAX_HCDS) g_hcds[g_nhcd++] = hc;
    if (!hc->root_status || !hc->root_reset) return;
    for (int p = 1; p <= hc->nroot; p++) {
        if (!(hc->root_status(hc, p) & ROOT_CONNECTED)) continue;
        Speed sp = hc->root_reset(hc, p);
        if (sp) attach(hc, nullptr, p, sp);
    }
}

void start_polling() {
    if (!g_nhcd) return;
    g_started = true;
    sched::start(sched::create_kernel_thread("usb-hid", poll_thread, nullptr, sched::PRIO_HIGH));
    sched::start(sched::create_kernel_thread("usb-hotplug", hotplug_thread, nullptr, sched::PRIO_NORMAL));
}

uint32_t hotplug_attached() { return g_attached; }
uint32_t hotplug_removed() { return g_removed; }
int device_count() { return g_ndev; }
int hid_count() { return g_nhid; }
int hub_count() { return g_nhubs; }
uint64_t reports_received() { return g_reports; }
uint32_t last_key() { return g_last_key; }
uint32_t last_abs_x() { return g_last_abs_x; }
const Device* device(int i) { return i >= 0 && i < g_ndev ? g_devs[i] : nullptr; }

void init() {
    static bool done;
    if (done) return;
    done = true;
    uhci_init();
    ehci_init();
    xhci_init();
#if defined(__aarch64__)
    dwc2_init();   // Raspberry Pi
#endif
    start_polling();
}

} // namespace usb
