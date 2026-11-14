// System time. TIMER_HZ ticks per second from the BSP's LAPIC timer.
#pragma once
#include <stdint.h>

namespace kern {
constexpr uint32_t TIMER_HZ = 1000;
uint64_t ticks();       // global tick counter (BSP)
uint64_t uptime_ms();
void time_init();       // install timer handler, start BSP timer
void timer_tick_hook(void (*fn)()); // called on every CPU tick (scheduler)
} // namespace kern
