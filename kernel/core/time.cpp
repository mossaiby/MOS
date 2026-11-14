#include "core/time.h"
#include "arch/x86_64/apic.h"
#include "arch/x86_64/idt.h"
#include "arch/x86_64/percpu.h"

namespace kern {

static volatile uint64_t g_ticks;
static void (*g_tick_hook)(arch::InterruptFrame*);

uint64_t ticks() { return g_ticks; }
uint64_t uptime_ms() { return g_ticks * 1000 / TIMER_HZ; }
void timer_tick_hook(void (*fn)(arch::InterruptFrame*)) { g_tick_hook = fn; }

static void on_timer(arch::InterruptFrame* f) {
    arch::Cpu* c = arch::this_cpu();
    c->ticks++;
    if (c->id == 0) g_ticks = g_ticks + 1;
    if (g_tick_hook) g_tick_hook(f);
}

void time_init() {
    arch::set_handler(arch::VEC_LAPIC_TIMER, on_timer);
    arch::timer_calibrate();
    arch::timer_start(TIMER_HZ);
}

} // namespace kern
