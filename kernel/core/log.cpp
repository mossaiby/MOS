#include "core/log.h"
#include "core/spinlock.h"
#include "drivers/serial.h"
#include "arch/arch.h"

namespace kern {

static IrqSpinlock g_log_lock;
static void (*g_sink)(char) = nullptr;
static void (*g_sink_flush)() = nullptr;
static void (*g_mirror)(char) = nullptr;
static volatile bool g_panicking = false;

// Everything written to the log or console is also kept in a ring, so that output produced
// while no screen sink is attached (a compositor owns the display) can be shown afterwards.
static constexpr uint32_t RING = 256 * 1024; // power of two
static char g_ring[RING];
static uint64_t g_ring_pos;             // characters written so far

void log_init() { dev::serial::init(); }
// Under the log lock: once it returns, the old sink is not drawing anything.
void log_set_sink(void (*sink)(char)) {
    if (g_panicking) { g_sink = sink; return; }
    IrqLockGuard g(g_log_lock);
    g_sink = sink;
}
void log_set_sink_flush(void (*fn)()) { g_sink_flush = fn; }

void log_set_mirror(void (*sink)(char)) {
    IrqLockGuard g(g_log_lock);
    uint64_t p = g_ring_pos > RING ? g_ring_pos - RING : 0;
    for (; p < g_ring_pos; p++) sink(g_ring[p & (RING - 1)]);
    g_mirror = sink;
}
static void flush_sink() {
    if (g_sink && g_sink_flush) g_sink_flush();
}

static void out_char(char c, void*) {
    dev::serial::putc(c);
    g_ring[g_ring_pos++ & (RING - 1)] = c;
    if (g_sink) g_sink(c);
    if (g_mirror) g_mirror(c);
}

static void (*g_panic_hook)();
void log_set_panic_hook(void (*fn)()) { g_panic_hook = fn; }

void log_call_locked(void (*fn)()) {
    IrqLockGuard g(g_log_lock);
    fn();
    flush_sink();
}

static void replay(void (*sink)(char c), uint32_t max_lines);
void log_set_sink_replay(void (*sink)(char c), uint32_t max_lines) {
    if (g_panicking) { replay(sink, max_lines); return; }   // the lock may be held: do not wait
    IrqLockGuard g(g_log_lock);
    replay(sink, max_lines);
}

static void replay(void (*sink)(char c), uint32_t max_lines) {
    uint64_t avail = g_ring_pos < RING ? g_ring_pos : RING;
    uint64_t start = g_ring_pos - avail;
    // Walk back over at most max_lines complete lines (a trailing partial line counts too).
    uint64_t p = g_ring_pos;
    uint32_t lines = 0;
    while (p > start) {
        char c = g_ring[(p - 1) & (RING - 1)];
        if (c == '\n' && p != g_ring_pos && ++lines >= max_lines) break;
        p--;
    }
    if (p == start && avail == RING) { // the oldest line may be cut: skip to the next one
        while (p < g_ring_pos && g_ring[p & (RING - 1)] != '\n') p++;
        if (p < g_ring_pos) p++;
    }
    for (; p < g_ring_pos; p++) sink(g_ring[p & (RING - 1)]);
    g_sink = sink;
    flush_sink();
}

uint64_t log_read(uint64_t from, char* buf, uint64_t n, uint64_t* next) {
    IrqLockGuard g(g_log_lock);
    uint64_t oldest = g_ring_pos > RING ? g_ring_pos - RING : 0;
    if (from < oldest) from = oldest;
    if (from > g_ring_pos) from = g_ring_pos;
    uint64_t k = 0;
    for (; from < g_ring_pos && k < n; from++, k++) buf[k] = g_ring[from & (RING - 1)];
    if (next) *next = from;
    return k;
}

int vkprintf(const char* fmt, va_list ap) {
    if (g_panicking) return mos_vformat(out_char, nullptr, fmt, ap);
    IrqLockGuard g(g_log_lock);
    int n = mos_vformat(out_char, nullptr, fmt, ap);
    flush_sink();
    return n;
}

void console_write(const char* s, size_t n) {
    IrqLockGuard g(g_log_lock);
    for (size_t i = 0; i < n; i++) out_char(s[i], nullptr);
    flush_sink();
}

int kprintf(const char* fmt, ...) {
    va_list ap;
    va_start(ap, fmt);
    int n = vkprintf(fmt, ap);
    va_end(ap);
    return n;
}

int ksnprintf(char* buf, size_t n, const char* fmt, ...) {
    va_list ap;
    va_start(ap, fmt);
    int r = mos_vsnprintf(buf, n, fmt, ap);
    va_end(ap);
    return r;
}

void qemu_exit(uint32_t code) { arch::debug_exit(code); }

void panic(const char* fmt, ...) {
    arch::cli();
    g_panicking = true;
    if (g_panic_hook) g_panic_hook();   // e.g. the boot splash gives way to the log
    kprintf("\n*** KERNEL PANIC: ");
    va_list ap;
    va_start(ap, fmt);
    mos_vformat(out_char, nullptr, fmt, ap);
    va_end(ap);
    kprintf("\n");
    // Under automated tests QEMU is started with isa-debug-exit; exit with failure.
    qemu_exit(0x7F);
    flush_sink();   // after qemu_exit: a display driver that waits must not keep a test from ending
    arch::halt_forever();
}

} // namespace kern
