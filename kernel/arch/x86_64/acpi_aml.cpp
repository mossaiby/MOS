// The ACPI namespace on PCs: the DSDT and SSDTs loaded into the AML interpreter (kernel/acpi),
// PCI interrupt routing through _PRT, and general-purpose events (the _Lxx and _Exx methods
// of \_GPE) run on a kernel thread. One lock serializes every use of the interpreter.
#include "acpi/aml.h"
#include "arch/x86_64/acpi.h"
#include "arch/x86_64/apic.h"
#include "arch/x86_64/cpu.h"
#include "core/log.h"
#include "core/spinlock.h"
#include "drivers/pci_host.h"
#include "mm/mm.h"
#include "sched/sched.h"
#include "sched/sync.h"
#include "mos_common.h"

namespace aml::host {

uint64_t io_read(uint32_t port, int bits) {
    if (port > 0xFFFF) return ~0ull;
    uint16_t p = (uint16_t)port;
    switch (bits) {
    case 8: return arch::inb(p);
    case 16: return arch::inw(p);
    case 32: return arch::inl(p);
    default: return arch::inl(p) | (uint64_t)arch::inl((uint16_t)(p + 4)) << 32;
    }
}

void io_write(uint32_t port, int bits, uint64_t v) {
    if (port > 0xFFFF) return;
    uint16_t p = (uint16_t)port;
    switch (bits) {
    case 8: arch::outb(p, (uint8_t)v); break;
    case 16: arch::outw(p, (uint16_t)v); break;
    case 32: arch::outl(p, (uint32_t)v); break;
    default: arch::outl(p, (uint32_t)v); arch::outl((uint16_t)(p + 4), (uint32_t)(v >> 32)); break;
    }
}

// SystemMemory regions are device registers (or firmware RAM): uncached mappings, one page
// each, kept for later accesses. map_mmio address space is not given back, so the cache is
// what keeps a method in a loop from using it up.
namespace {
struct Mapping {
    uint64_t page;
    volatile uint8_t* virt;
};
constexpr int MAPPINGS = 32;
Mapping g_maps[MAPPINGS];
int g_nmaps, g_next_victim;

volatile uint8_t* map(uint64_t addr) {
    uint64_t page = addr & ~(uint64_t)(mm::PAGE_SIZE - 1);
    for (int i = 0; i < g_nmaps; i++)
        if (g_maps[i].page == page) return g_maps[i].virt + (addr - page);
    auto* v = (volatile uint8_t*)mm::map_mmio(page, mm::PAGE_SIZE);
    if (!v) return nullptr;
    int i = g_nmaps < MAPPINGS ? g_nmaps++ : g_next_victim++ % MAPPINGS;
    g_maps[i] = {page, v};
    return v + (addr - page);
}
} // namespace

uint64_t mem_read(uint64_t addr, int bits) {
    int n = bits / 8;
    if ((addr & (mm::PAGE_SIZE - 1)) + n > mm::PAGE_SIZE) return ~0ull;   // the interpreter keeps accesses aligned
    volatile uint8_t* p = map(addr);
    if (!p) return ~0ull;
    switch (bits) {
    case 8: return *p;
    case 16: return *(volatile uint16_t*)p;
    case 32: return *(volatile uint32_t*)p;
    default: return *(volatile uint64_t*)p;
    }
}

void mem_write(uint64_t addr, int bits, uint64_t v) {
    int n = bits / 8;
    if ((addr & (mm::PAGE_SIZE - 1)) + n > mm::PAGE_SIZE) return;
    volatile uint8_t* p = map(addr);
    if (!p) return;
    switch (bits) {
    case 8: *p = (uint8_t)v; break;
    case 16: *(volatile uint16_t*)p = (uint16_t)v; break;
    case 32: *(volatile uint32_t*)p = (uint32_t)v; break;
    default: *(volatile uint64_t*)p = v; break;
    }
}

// Configuration mechanism #1, through the PCI host bridge code (its lock keeps the address
// and data accesses of the PCI driver and the interpreter apart).
uint64_t pci_read(uint16_t seg, uint8_t bus, uint8_t dev, uint8_t fn, uint16_t off, int bits) {
    if (bits == 64) return pci_read(seg, bus, dev, fn, off, 32) | pci_read(seg, bus, dev, fn, off + 4, 32) << 32;
    if (seg || dev > 31 || fn > 7 || off + bits / 8 > 256) return ~0ull >> (64 - bits);
    return arch::pci_cfg_read(bus, dev, fn, (uint8_t)off, bits);
}

void pci_write(uint16_t seg, uint8_t bus, uint8_t dev, uint8_t fn, uint16_t off, int bits, uint64_t v) {
    if (bits == 64) {
        pci_write(seg, bus, dev, fn, off, 32, v);
        pci_write(seg, bus, dev, fn, off + 4, 32, v >> 32);
        return;
    }
    if (seg || dev > 31 || fn > 7 || off + bits / 8 > 256) return;
    arch::pci_cfg_write(bus, dev, fn, (uint8_t)off, bits, (uint32_t)v);
}

void stall_us(uint32_t us) { arch::udelay(us); }
void sleep_ms(uint32_t ms) { sched::sleep_ms(ms); }
uint64_t ticks_100ns() { return arch::rdtsc() * 10 / arch::tsc_per_us(); }

void log(const char* fmt, ...) {
    char buf[160];
    va_list ap;
    va_start(ap, fmt);
    mos_vsnprintf(buf, sizeof buf, fmt, ap);
    va_end(ap);
    LOG("acpi", "%s", buf);
}

const void* find_table(const char* sig, const char* oem, const char* oem_table) {
    for (int i = 0;; i++) {
        auto* h = (const uint8_t*)arch::acpi_find_table_n(sig, i);
        if (!h) return nullptr;
        if (oem && *oem && strncmp((const char*)h + 10, oem, 6)) continue;
        if (oem_table && *oem_table && strncmp((const char*)h + 16, oem_table, 8)) continue;
        return h;
    }
}

// Notify() from a method: queued, and handled once the method has returned (the handlers
// may evaluate AML themselves).
namespace {
struct Note {
    Node* node;
    uint32_t value;
};
Note g_notes[16];
int g_nnotes, g_notes_lost;
} // namespace

void notify(Node* n, uint32_t value) {
    if (g_nnotes < 16) g_notes[g_nnotes++] = {n, value};
    else g_notes_lost++;
}

} // namespace aml::host

namespace arch {

namespace {

sched::Mutex g_lock;
bool g_ready;
aml::Node* g_root_bridge;
uint8_t g_root_bus;
bool g_have_s5;
uint8_t g_s5a, g_s5b;
void (*g_on_button)();

// After a call into the interpreter, with the lock held: Notify() values, logged; the power
// button device's 0x80 is a press.
void drain_notes() {
    using aml::host::g_notes;
    for (int i = 0; i < aml::host::g_nnotes; i++) {
        char path[64];
        aml::Node* n = g_notes[i].node;
        uint32_t v = g_notes[i].value;
        LOG("acpi", "notify %s %#x", aml::path_of(n, path, sizeof path), v);
        if (v == 0x80 && aml::device_is(n, "PNP0C0C") && g_on_button) g_on_button();
    }
    if (aml::host::g_notes_lost) LOG("acpi", "%d notification(s) lost", aml::host::g_notes_lost);
    aml::host::g_nnotes = aml::host::g_notes_lost = 0;
}

void load(const void* table, const char* what) {
    auto* h = (const uint8_t*)table;
    uint32_t len = *(const uint32_t*)(h + 4);
    if (len < 36 || len > (64u << 20)) {
        LOG("acpi", "%s: bad length %u, not loaded", what, len);
        return;
    }
    uint8_t sum = 0;
    for (uint32_t i = 0; i < len; i++) sum += h[i];
    if (sum) LOG("acpi", "%s: bad checksum (loaded anyway)", what);
    if (!aml::load_table(table)) LOG("acpi", "%s: errors while loading (what ran is kept)", what);
}

// ---- PCI bridges: the bus each bridge leads to, found once from configuration space
struct Upstream {
    bool known;
    uint8_t bus, dev, fn;
};
Upstream g_up[256];

uint32_t cfg32(uint8_t bus, uint8_t dev, uint8_t fn, uint8_t off) {
    return (uint32_t)aml::host::pci_read(0, bus, dev, fn, off, 32);
}

void scan_bridges(uint8_t bus, int depth) {
    if (depth > 8) return;
    for (uint8_t dev = 0; dev < 32; dev++) {
        int fns = 1;
        for (uint8_t fn = 0; fn < fns; fn++) {
            uint32_t id = cfg32(bus, dev, fn, 0);
            if ((id & 0xFFFF) == 0xFFFF) continue;
            uint8_t hdr = (uint8_t)(cfg32(bus, dev, fn, 0x0C) >> 16);
            if (fn == 0 && (hdr & 0x80)) fns = 8;
            if ((hdr & 0x7F) != 1) continue;
            uint8_t sec = (uint8_t)(cfg32(bus, dev, fn, 0x18) >> 8);
            if (sec <= bus || g_up[sec].known) continue;
            g_up[sec] = {true, bus, dev, fn};
            scan_bridges(sec, depth + 1);
        }
    }
}

// The namespace node of the bridge that leads to `bus` (null if the firmware describes none).
aml::Node* bus_node(uint8_t bus, int depth = 0) {
    if (bus == g_root_bus) return g_root_bridge;
    if (!g_up[bus].known || depth > 8) return nullptr;
    aml::Node* parent = bus_node(g_up[bus].bus, depth + 1);
    if (!parent) return nullptr;
    uint64_t want = (uint64_t)g_up[bus].dev << 16 | g_up[bus].fn;
    for (aml::Node* c = parent->child; c; c = c->next) {
        uint64_t adr;
        if (aml::type_of(c) == aml::T_DEVICE && aml::eval_int(c, "_ADR", &adr) && adr == want) return c;
    }
    return nullptr;
}

// A bridge's own _PRT if it has one, else the interrupt pins swizzled to its upstream side
// (PCI-to-PCI bridge specification 9.1: INTx of device d appears as INT((x + d) mod 4)).
bool route(uint8_t bus, uint8_t dev, uint8_t pin, aml::Irq* out, int depth = 0) {
    if (depth > 8) return false;
    if (aml::Node* b = bus_node(bus); b && aml::lookup(b, "_PRT") && aml::lookup(b, "_PRT")->parent == b)
        return aml::pci_route(b, dev, pin, out);
    if (bus == g_root_bus || !g_up[bus].known) return false;
    return route(g_up[bus].bus, g_up[bus].dev, (uint8_t)((pin - 1 + dev) % 4 + 1), out, depth + 1);
}

int aml_osi(const char* s) {
    aml::Object* arg = aml::make_str(s);
    aml::Object* r = nullptr;
    int v = -1;
    if (arg && aml::eval_path(aml::root(), "\\_OSI", &arg, 1, &r) == aml::OK && r && r->type == aml::T_INT)
        v = r->value != 0;
    aml::release(arg);
    aml::release(r);
    return v;
}

} // namespace

bool acpi_aml_init() {
    static bool tried;
    if (tried) return g_ready;
    tried = true;
    if (!g_acpi.fadt_phys) return false;
    sched::MutexGuard lk(g_lock);
    uint8_t* f = mm::phys_to_virt<uint8_t>(g_acpi.fadt_phys);
    uint32_t flen = *(uint32_t*)(f + 4);
    uint64_t dsdt = flen >= 44 ? *(uint32_t*)(f + 40) : 0;
    if (flen >= 148 && *(uint64_t*)(f + 140)) dsdt = *(uint64_t*)(f + 140);
    if (!dsdt) {
        LOG("acpi", "no DSDT");
        return false;
    }
    void* t = mm::phys_to_virt<void>(dsdt);
    if (memcmp(t, "DSDT", 4)) {
        LOG("acpi", "the FADT's DSDT address holds no DSDT");
        return false;
    }
    load(t, "DSDT");
    int ssdts = 0;
    while (void* s = acpi_find_table_n("SSDT", ssdts)) {
        load(s, "SSDT");
        ssdts++;
    }
    // \_PIC(1): the I/O APIC interrupt model (a _PRT then gives GSIs, not 8259 links)
    if (aml::Node* pic = aml::lookup(aml::root(), "\\_PIC")) {
        aml::Object* one = aml::make_int(1);
        if (one && aml::eval(pic, &one, 1, nullptr) != aml::OK) LOG("acpi", "\\_PIC(1) failed");
        aml::release(one);
    }
    aml::init_devices();
    g_root_bridge = aml::pci_root_bridge();
    uint64_t bbn = 0;
    if (g_root_bridge && aml::eval_int(g_root_bridge, "_BBN", &bbn)) g_root_bus = (uint8_t)bbn;
    scan_bridges(g_root_bus, 0);
    g_have_s5 = aml::sleep_type(5, &g_s5a, &g_s5b);
    drain_notes();
    char path[64];
    LOG("acpi", "AML: %u names from the DSDT and %d SSDT(s), PCI root %s (bus %u), _S5 %s",
        aml::node_count(), ssdts, g_root_bridge ? aml::path_of(g_root_bridge, path, sizeof path) : "none",
        g_root_bus, g_have_s5 ? "found" : "missing");
    g_ready = true;
    return true;
}

bool acpi_aml_ready() { return g_ready; }

bool acpi_pci_irq(uint8_t bus, uint8_t dev, uint8_t pin, uint32_t* gsi, bool* level, bool* active_low) {
    if (!g_ready || pin < 1 || pin > 4) return false;
    sched::MutexGuard lk(g_lock);
    aml::Irq irq;
    bool ok = route(bus, dev, pin, &irq);
    drain_notes();
    if (!ok) return false;
    *gsi = irq.gsi;
    *level = irq.level;
    *active_low = irq.active_low;
    return true;
}

bool acpi_s5_type(uint8_t* typa, uint8_t* typb) {
    if (!g_have_s5) return false;
    *typa = g_s5a;
    *typb = g_s5b;
    return true;
}

void acpi_set_button_handler(void (*fn)()) { g_on_button = fn; }

// ---- general-purpose events
// GPE0_BLK: status bytes, then as many enable bytes. A GPE with a method is enabled; when it
// fires the SCI handler disables it and the event thread runs the method, clears the status
// (an edge event before the method, a level one after it) and enables it again.
namespace {
constexpr int MAX_GPE_BYTES = 16;
uint16_t g_gpe0;
int g_gpe_bytes;
uint8_t g_gpe_enabled[MAX_GPE_BYTES];   // the GPEs with a method
uint8_t g_gpe_level[MAX_GPE_BYTES];
volatile uint8_t g_gpe_pending[MAX_GPE_BYTES];
aml::Node* g_gpe_method[MAX_GPE_BYTES * 8];
kern::IrqSpinlock g_gpe_lock;
sched::Semaphore g_gpe_sem;

void gpe_enable(int i, uint8_t bits) {
    kern::IrqLockGuard g(g_gpe_lock);
    uint16_t en = (uint16_t)(g_gpe0 + g_gpe_bytes + i);
    outb(en, (uint8_t)(inb(en) | bits));
}

void gpe_thread(void*) {
    for (;;) {
        g_gpe_sem.down();
        for (int i = 0; i < g_gpe_bytes; i++) {
            uint8_t hit = __atomic_exchange_n(&g_gpe_pending[i], 0, __ATOMIC_ACQ_REL);
            for (int b = 0; b < 8; b++) {
                if (!(hit & (1 << b))) continue;
                bool level = g_gpe_level[i] & (1 << b);
                uint16_t st = (uint16_t)(g_gpe0 + i);
                if (!level) outb(st, (uint8_t)(1 << b));   // write 1 to clear
                {
                    sched::MutexGuard lk(g_lock);
                    if (aml::eval(g_gpe_method[i * 8 + b], nullptr, 0, nullptr) != aml::OK)
                        LOG("acpi", "GPE %#x: the method failed", i * 8 + b);
                    drain_notes();
                }
                if (level) outb(st, (uint8_t)(1 << b));
                gpe_enable(i, (uint8_t)(1 << b));
            }
        }
    }
}

int hex(char c) { return c >= '0' && c <= '9' ? c - '0' : c >= 'A' && c <= 'F' ? c - 'A' + 10 : -1; }

} // namespace

int acpi_gpe_init(uint16_t gpe0, int blk_len) {
    g_gpe0 = gpe0;
    g_gpe_bytes = blk_len / 2 < MAX_GPE_BYTES ? blk_len / 2 : MAX_GPE_BYTES;
    for (int i = 0; i < blk_len / 2; i++) {
        outb((uint16_t)(gpe0 + blk_len / 2 + i), 0);   // enables off
        outb((uint16_t)(gpe0 + i), 0xFF);              // clear status
    }
    if (!g_ready) return 0;
    int n = 0;
    {
        sched::MutexGuard lk(g_lock);
        aml::Node* gpe = aml::lookup(aml::root(), "\\_GPE");
        for (aml::Node* c = gpe ? gpe->child : nullptr; c; c = c->next) {
            if (aml::type_of(c) != aml::T_METHOD || c->name[0] != '_' || (c->name[1] != 'L' && c->name[1] != 'E'))
                continue;
            int hi = hex(c->name[2]), lo = hex(c->name[3]);
            if (hi < 0 || lo < 0) continue;
            int num = hi * 16 + lo;
            if (num >= g_gpe_bytes * 8) continue;
            g_gpe_method[num] = c;
            g_gpe_enabled[num / 8] |= (uint8_t)(1 << num % 8);
            if (c->name[1] == 'L') g_gpe_level[num / 8] |= (uint8_t)(1 << num % 8);
            n++;
        }
    }
    if (!n) return 0;
    sched::start(sched::create_kernel_thread("acpi-gpe", gpe_thread, nullptr, sched::PRIO_HIGH));
    for (int i = 0; i < g_gpe_bytes; i++)
        if (g_gpe_enabled[i]) gpe_enable(i, g_gpe_enabled[i]);
    return n;
}

// From the SCI handler: the GPEs that fired are disabled and handed to the event thread.
bool acpi_gpe_sci() {
    bool any = false;
    for (int i = 0; i < g_gpe_bytes; i++) {
        if (!g_gpe_enabled[i]) continue;
        uint8_t st = inb((uint16_t)(g_gpe0 + i));
        uint16_t en_port = (uint16_t)(g_gpe0 + g_gpe_bytes + i);
        kern::IrqLockGuard g(g_gpe_lock);
        uint8_t en = inb(en_port);
        uint8_t hit = st & en & g_gpe_enabled[i];
        if (!hit) continue;
        outb(en_port, (uint8_t)(en & ~hit));
        __atomic_or_fetch(&g_gpe_pending[i], hit, __ATOMIC_RELEASE);
        any = true;
    }
    if (any) g_gpe_sem.up();
    return any;
}

// ---- tests
namespace {
uint32_t g_test_evals;
}

// Repeats the routing of every PCI device's interrupt pin: the answers must not change, and
// neither may the number of live objects (a leak check of the interpreter's method calls).
bool acpi_aml_selftest(char* why, size_t len) {
    if (!g_ready) { kern::ksnprintf(why, len, "AML not loaded"); return false; }
    sched::MutexGuard lk(g_lock);
    if (aml_osi("Windows 2015") != 1 || aml_osi("Nonexistent OS") != 0) {
        kern::ksnprintf(why, len, "_OSI answers wrong");
        return false;
    }
    uint32_t objs = aml::object_count(), nodes = aml::node_count();
    for (int round = 0; round < 3; round++)
        for (int dev = 0; dev < 32; dev++)
            for (uint8_t pin = 1; pin <= 4; pin++) {
                aml::Irq irq;
                route(g_root_bus, (uint8_t)dev, pin, &irq);
                g_test_evals++;
            }
    drain_notes();
    if (aml::object_count() != objs || aml::node_count() != nodes) {
        kern::ksnprintf(why, len, "objects %u -> %u, names %u -> %u", objs, aml::object_count(), nodes, aml::node_count());
        return false;
    }
    return true;
}

} // namespace arch
