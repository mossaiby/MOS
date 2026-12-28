// The architecture interface. Generic kernel code includes only this header.
//
// Every architecture provides, in namespace arch:
//   CPU:        cli/sti (local interrupts off/on), irq_save/irq_restore, irqs_enabled, pause,
//               halt_forever, cycle_counter, udelay, cpu_brand, hw_random
//   Per CPU:    Cpu (self, id, online, current, idle, ticks...), g_cpus, g_cpu_count, MAX_CPUS, this_cpu
//   Frames:     InterruptFrame and the frame_* accessors, InterruptHandler, the fault hooks
//   Threads:    thread_init_kernel/thread_init_user, thread_set_kernel_stack, idle_wait,
//               fpu_save/fpu_restore/fpu_init_template/fpu_sanitize, tls_read/tls_write,
//               send_resched_ipi/set_resched_handler, tlb_shootdown, flush_tlb_local
//   Memory:     user_access_begin/end, arch_copy_user, arch_load_user_u32, g_fixup
//   Platform:   power_off, reboot, power_button_init, debug_exit
#pragma once
#if defined(__x86_64__)
#include "arch/x86_64/arch.h"
#elif defined(__aarch64__)
#include "arch/aarch64/arch.h"
#elif defined(__arm__)
#include "arch/armv7/arch.h"
#else
#error "unsupported architecture"
#endif
