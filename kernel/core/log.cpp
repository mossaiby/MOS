#include "core/log.h"
#include "core/spinlock.h"
#include "drivers/serial.h"
#include "arch/x86_64/cpu.h"

namespace kern {

static IrqSpinlock g_log_lock;
static void (*g_sink)(char) = nullptr;
static volatile bool g_panicking = false;

void log_init() { dev::serial::init(); }
void log_set_sink(void (*sink)(char)) { g_sink = sink; }

static void out_char(char c, void*) {
    dev::serial::putc(c);
    if (g_sink) g_sink(c);
}

int vkprintf(const char* fmt, va_list ap) {
    if (g_panicking) return mos_vformat(out_char, nullptr, fmt, ap);
    IrqLockGuard g(g_log_lock);
    return mos_vformat(out_char, nullptr, fmt, ap);
}

void console_write(const char* s, size_t n) {
    IrqLockGuard g(g_log_lock);
    for (size_t i = 0; i < n; i++) out_char(s[i], nullptr);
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

void qemu_exit(uint32_t code) { arch::outl(0xF4, code); }

void panic(const char* fmt, ...) {
    arch::cli();
    g_panicking = true;
    kprintf("\n*** KERNEL PANIC: ");
    va_list ap;
    va_start(ap, fmt);
    mos_vformat(out_char, nullptr, fmt, ap);
    va_end(ap);
    kprintf("\n");
    // Under automated tests QEMU is started with isa-debug-exit; exit with failure.
    qemu_exit(0x7F);
    arch::halt_forever();
}

} // namespace kern
