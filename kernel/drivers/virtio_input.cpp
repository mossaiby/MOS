// virtio-input (VirtIO 1.1 section 5.8): QEMU's virtio-keyboard, virtio-mouse and
// virtio-tablet. The device writes Linux evdev events {le16 type, le16 code, le32 value}
// into buffers on queue 0; a group of events ends with EV_SYN. Keys use the evdev KEY_*
// numbering, which equals PC scan code set 1 for codes 1..88.
#include "drivers/virtio.h"
#include "drivers/input.h"
#include "core/log.h"
#include "mm/mm.h"
#include "mos_common.h"

namespace dev {

using namespace virtio;

constexpr uint16_t TYPE_INPUT = 18;
constexpr uint16_t QSIZE = 64;
constexpr uint16_t EV_SYN = 0, EV_KEY = 1, EV_REL = 2, EV_ABS = 3;
constexpr uint8_t CFG_ID_NAME = 1, CFG_ABS_INFO = 0x12;

struct [[gnu::packed]] Event {
    uint16_t type, code;
    uint32_t value;
};

struct VirtioInput {
    Device dev;
    Queue q;
    uint64_t phys;
    Event* ev;
    // pending pointer state, reported at EV_SYN
    int dx, dy, wheel;
    uint32_t ax, ay, abs_max, buttons;
    bool rel, abs;
    char name[32];
};

static VirtioInput* g_vin[4];
static int g_nvin;

static void post(VirtioInput* v, uint16_t slot) {
    Buf b{v->phys + slot * sizeof(Event), (uint32_t)sizeof(Event), true};
    v->q.push(&b, 1, (void*)(uintptr_t)(slot + 1));
}

// evdev key codes above 88 that have an E0-prefixed set 1 equivalent
static int extended_set1(uint16_t code) {
    switch (code) {
    case 96: return 0x1C;    // KP enter
    case 97: return 0x1D;    // right ctrl
    case 98: return 0x35;    // KP slash
    case 100: return 0x38;   // right alt
    case 102: return 0x47;   // home
    case 103: return 0x48;   // up
    case 104: return 0x49;   // page up
    case 105: return 0x4B;   // left
    case 106: return 0x4D;   // right
    case 107: return 0x4F;   // end
    case 108: return 0x50;   // down
    case 109: return 0x51;   // page down
    case 110: return 0x52;   // insert
    case 111: return 0x53;   // delete
    }
    return -1;
}

static void event(VirtioInput* v, const Event& e) {
    switch (e.type) {
    case EV_KEY:
        if (e.code >= 0x110 && e.code <= 0x112) {           // BTN_LEFT, BTN_RIGHT, BTN_MIDDLE
            uint32_t bit = 1u << (e.code - 0x110);
            v->buttons = e.value ? (v->buttons | bit) : (v->buttons & ~bit);
            v->rel = v->rel || !v->abs;
        } else if (e.code >= 1 && e.code <= 88) {
            input::set1_key((uint8_t)e.code, false, e.value != 0);
        } else {
            int c = extended_set1(e.code);
            if (c >= 0) input::set1_key((uint8_t)c, true, e.value != 0);
        }
        break;
    case EV_REL:
        if (e.code == 0) v->dx += (int32_t)e.value;
        else if (e.code == 1) v->dy += (int32_t)e.value;
        else if (e.code == 8) v->wheel += (int32_t)e.value;   // REL_WHEEL: positive = up
        v->rel = true;
        break;
    case EV_ABS:
        if (e.code == 0) v->ax = e.value;
        else if (e.code == 1) v->ay = e.value;
        v->abs = true;
        break;
    case EV_SYN:
        if (v->abs) input::mouse_absolute(v->ax, v->ay, v->abs_max, v->buttons, -v->wheel);
        else if (v->rel) input::mouse_relative(v->dx, v->dy, v->buttons, -v->wheel);
        v->dx = v->dy = v->wheel = 0;
        v->rel = false;   // absolute devices keep reporting their position
        break;
    }
}

static void vin_irq(void* ctx) {
    auto* v = (VirtioInput*)ctx;
    v->dev.read_isr();
    kern::IrqLockGuard g(v->q.lock);
    void* cookie;
    uint32_t len;
    bool reposted = false;
    for (int n = 0; n < QSIZE && v->q.pop(&cookie, &len); n++) {
        uint16_t slot = (uint16_t)((uintptr_t)cookie - 1);
        if (len >= sizeof(Event)) event(v, v->ev[slot]);
        post(v, slot);
        reposted = true;
    }
    if (reposted) v->q.kick();
}

// Read a configuration item (select/subsel) into buf; returns its size.
static uint32_t cfg_query(VirtioInput* v, uint8_t sel, uint8_t sub, uint8_t* buf, uint32_t max) {
    v->dev.cfg_write8(0, sel);
    v->dev.cfg_write8(1, sub);
    uint32_t size = v->dev.cfg8(2);
    if (size > max) size = max;
    for (uint32_t i = 0; i < size; i++) buf[i] = v->dev.cfg8(8 + i);
    return size;
}

static void probe(const Handle* h) {
    char where[48];
    describe(h, where, sizeof where);
    auto* v = new VirtioInput();
    if (!v || !v->dev.init(h)) return;
    if (!v->dev.negotiate(0) || !v->dev.setup_queue(0, QSIZE, v->q)) {
        LOG("virtio-input", "%s: initialisation failed", where);
        v->dev.fail();
        return;
    }
    uint8_t buf[128];
    uint32_t n = cfg_query(v, CFG_ID_NAME, 0, buf, sizeof v->name - 1);
    memcpy(v->name, buf, n);
    v->name[n] = 0;
    v->abs_max = 32767;
    if (cfg_query(v, CFG_ABS_INFO, 0, buf, sizeof buf) >= 8) {   // {min, max, fuzz, flat, res}
        uint32_t mx;
        memcpy(&mx, buf + 4, 4);
        if (mx) v->abs_max = mx;
    }
    v->phys = mm::alloc_pages(1);
    if (!v->phys) return;
    v->ev = mm::phys_to_virt<Event>(v->phys);
    for (uint16_t i = 0; i < v->q.size() && i < mm::PAGE_SIZE / sizeof(Event); i++) post(v, i);
    v->dev.register_irq(vin_irq, v);
    v->dev.driver_ok();
    v->q.kick();
    g_vin[g_nvin++] = v;
    LOG("virtio-input", "%s, %s", v->name, where);
}

void virtio_input_init() {
    for (int i = 0; g_nvin < 4; i++) {
        const Handle* h = find(TYPE_INPUT, i);
        if (!h) break;
        probe(h);
    }
}

} // namespace dev
