// Device discovery on AArch64 boards: devices come from the device tree, not PCI.
#include "arch/arch.h"
#include "arch/aarch64/fdt.h"
#include "arch/aarch64/platform.h"
#include "core/log.h"
#include "drivers/block.h"
#include "drivers/usb.h"
#include "drivers/virtio.h"
#include "net/net.h"
#include "mm/mm.h"
#include "sched/sched.h"
#include "sched/sync.h"

namespace arch {

// "virtio,mmio" nodes (QEMU virt: 32 windows of 0x200 bytes at 0x0a000000, most empty).
bool virtio_mmio_window(int i, uint64_t* phys, int* irq) {
    fdt::Node n;
    for (int k = 0;; k++) {
        if (!fdt::find_compatible("virtio,mmio", k, &n)) return false;
        if (!fdt::okay(n)) continue;
        if (i-- > 0) continue;
        uint64_t size;
        if (!fdt::reg(n, 0, phys, &size)) return false;
        *irq = dt_irq(n, 0);
        return true;
    }
}

void probe_storage() {
    dev::virtio_blk_init();
    sdhci_init();   // Raspberry Pi SD card (no-op elsewhere)
    usb::init();    // Raspberry Pi DWC2: USB sticks may carry the root file system
}
void probe_late() {
    dev::virtio_input_init();
    usb::init();
}
void probe_network() { net::virtio_net_init(); }
void devices_shutdown() {}

// ---------------------------------------------------------------- power button (GPIO key)
// QEMU virt: a "gpio-keys" node whose KEY_POWER (linux,code 116) is a PL061 GPIO line; QMP
// system_powerdown raises it. The equivalent of the ACPI power button on a PC.
namespace {
constexpr uint32_t GPIOIS = 0x404, GPIOIBE = 0x408, GPIOIEV = 0x40C, GPIOIE = 0x410, GPIOMIS = 0x418, GPIOIC = 0x41C;
volatile uint32_t* g_gpio;
uint32_t g_key_mask;
sched::Semaphore g_button_sem;
void (*g_on_press)();
volatile bool g_pressed;

struct KeySearch {
    int pin = -1;
};

bool find_power_key(const fdt::Node& n, void* ctx) {
    uint32_t code, len;
    if (!fdt::prop_u32(n, "linux,code", &code) || code != 116) return true;   // KEY_POWER
    const void* g = fdt::prop(n, "gpios", &len);
    if (g && len >= 8) static_cast<KeySearch*>(ctx)->pin = (int)fdt::be32((const uint8_t*)g + 4);
    return false;
}

void gpio_irq(InterruptFrame*) {
    uint32_t hit = g_gpio[GPIOMIS / 4];
    g_gpio[GPIOIC / 4] = hit;
    if ((hit & g_key_mask) && !g_pressed) {
        g_pressed = true;
        g_button_sem.up();
    }
}

void button_thread(void*) {
    g_button_sem.down();
    LOG("power", "power button pressed");
    if (g_on_press) g_on_press();
    for (;;) sched::sleep_ms(1000);
}
} // namespace

bool power_button_init(void (*on_press)()) {
    KeySearch ks;
    fdt::for_each_node(find_power_key, &ks);
    fdt::Node gpio;
    if (ks.pin < 0 || ks.pin > 7 || !fdt::find_compatible("arm,pl061", 0, &gpio) || !fdt::okay(gpio)) return false;
    uint64_t phys, size;
    int irq = dt_irq(gpio, 0);
    if (!fdt::reg(gpio, 0, &phys, &size) || irq < 0) return false;
    g_gpio = (volatile uint32_t*)mm::map_mmio(phys, 0x1000);
    if (!g_gpio) return false;
    g_key_mask = 1u << ks.pin;
    g_on_press = on_press;
    g_gpio[GPIOIE / 4] = 0;
    g_gpio[GPIOIS / 4] &= ~g_key_mask;   // edge
    g_gpio[GPIOIBE / 4] &= ~g_key_mask;  // one edge:
    g_gpio[GPIOIEV / 4] |= g_key_mask;   // rising (the key going down)
    g_gpio[GPIOIC / 4] = 0xFF;
    g_gpio[GPIOIE / 4] = g_key_mask;
    sched::start(sched::create_kernel_thread("power-button", button_thread, nullptr));
    set_handler(irq, gpio_irq);
    irq_enable(irq);
    LOG("power", "power button enabled (PL061 GPIO %d, irq %d)", ks.pin, irq);
    return true;
}

} // namespace arch
