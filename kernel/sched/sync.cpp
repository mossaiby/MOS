#include "sched/sync.h"
#include "core/time.h"

namespace sched {
uint64_t Semaphore::kern_now() { return kern::ticks(); }
uint64_t Semaphore::kern_ticks_plus(uint64_t ms) { return kern::ticks() + ms * kern::TIMER_HZ / 1000; }
} // namespace sched
