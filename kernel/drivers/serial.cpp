// 16550 UART driver (COM1), used for the kernel log and automated tests.
#include "drivers/serial.h"
#include "arch/x86_64/cpu.h"

namespace dev::serial {

static constexpr uint16_t COM1 = 0x3F8;
static bool g_present = false;

void init() {
    arch::outb(COM1 + 1, 0x00);
    arch::outb(COM1 + 3, 0x80);
    arch::outb(COM1 + 0, 0x01); // 115200 baud
    arch::outb(COM1 + 1, 0x00);
    arch::outb(COM1 + 3, 0x03); // 8N1
    arch::outb(COM1 + 2, 0xC7);
    arch::outb(COM1 + 4, 0x0B);
    g_present = arch::inb(COM1 + 5) != 0xFF;
}

void putc(char c) {
    if (!g_present) return;
    if (c == '\n') putc('\r');
    while (!(arch::inb(COM1 + 5) & 0x20)) arch::pause();
    arch::outb(COM1, (uint8_t)c);
}

void write(const char* s, size_t n) {
    for (size_t i = 0; i < n; i++) putc(s[i]);
}

bool can_read() { return g_present && (arch::inb(COM1 + 5) & 1); }
int getc() { return can_read() ? arch::inb(COM1) : -1; }

} // namespace dev::serial
