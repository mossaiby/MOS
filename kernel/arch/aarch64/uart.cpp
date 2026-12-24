// Serial console for AArch64 boards: ARM PL011 (QEMU virt, Pi GPIO 14/15 when Bluetooth is off)
// and the BCM2835 auxiliary "mini UART" (Pi 3 default with enable_uart=1).
// The early mapping from start.cpp stays valid after vmm_init (the same L2 slot is kept).
#include "drivers/serial.h"
#include "arch/aarch64/platform.h"

namespace arch {
namespace {
volatile uint32_t* g_uart;
int g_kind = -1;
int g_irq = -1;

// PL011 registers (word offsets)
enum { DR = 0x00 / 4, FR = 0x18 / 4, IMSC = 0x38 / 4, ICR = 0x44 / 4 };
// Mini UART registers (word offsets from AUX_MU_IO at base + 0x40)
enum { MU_IO = 0x00 / 4, MU_IER = 0x04 / 4, MU_LSR = 0x14 / 4 };
} // namespace

void uart_early_init(uint64_t phys, int kind) {
    g_uart = (volatile uint32_t*)early_device_map(phys);
    g_kind = kind;
    // The firmware (or QEMU) already set the line up: 115200 8N1.
}

void uart_set_irq(int irq) { g_irq = irq; }

} // namespace arch

namespace dev::serial {
using arch::g_uart;
using arch::g_kind;

void init() {}

static void raw_putc(char c) {
    if (g_kind == arch::UART_PL011) {
        while (g_uart[arch::FR] & (1u << 5)) arch::pause();   // TX FIFO full
        g_uart[arch::DR] = (uint8_t)c;
    } else if (g_kind == arch::UART_MINI) {
        while (!(g_uart[arch::MU_LSR] & (1u << 5))) arch::pause();   // transmitter empty
        g_uart[arch::MU_IO] = (uint8_t)c;
    }
}

void putc(char c) {
    if (!g_uart) return;
    if (c == '\n') raw_putc('\r');
    raw_putc(c);
}

void write(const char* s, size_t n) {
    for (size_t i = 0; i < n; i++) putc(s[i]);
}

bool can_read() {
    if (!g_uart) return false;
    if (g_kind == arch::UART_PL011) return !(g_uart[arch::FR] & (1u << 4));   // RX FIFO not empty
    return g_uart[arch::MU_LSR] & 1;
}

int getc() {
    if (!can_read()) return -1;
    return (int)(g_uart[g_kind == arch::UART_PL011 ? (int)arch::DR : (int)arch::MU_IO] & 0xFF);
}

void enable_rx_irq(arch::InterruptHandler h) {
    if (!g_uart || arch::g_irq < 0) return;
    arch::set_handler(arch::g_irq, h);
    if (g_kind == arch::UART_PL011) {
        g_uart[arch::ICR] = 0x7FF;
        g_uart[arch::IMSC] = (1u << 4) | (1u << 6);   // RX and RX timeout
    } else {
        g_uart[arch::MU_IER] = 1 | (3u << 2);         // receive interrupt (bits 3:2 must be set on BCM2835)
    }
    arch::irq_enable(arch::g_irq);
}

} // namespace dev::serial
