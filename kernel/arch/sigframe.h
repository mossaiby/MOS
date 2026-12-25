// Signal frames (per architecture: arch/<arch>/sigframe.cpp).
#pragma once
#include <mos/syscall.h>
#include "arch/arch.h"

namespace arch {

// Save the interrupted user context of fr in uc (uc->mask and uc->info are already set), copy uc
// to the user stack and redirect fr to handler(sig, &uc->info, &uc) returning into restorer.
// stack_top: top of the alternate signal stack to build the frame on, 0 for the interrupted stack.
// Interrupts enabled. False if the user stack is unusable.
bool sigframe_push(InterruptFrame* fr, mos_ucontext* uc, uint64_t handler, uint64_t restorer, int sig,
                   uint64_t stack_top);
// SYS_SIGRETURN: read the ucontext the restorer points at into uc and restore fr and the FPU from it.
// *ret is the value the interrupted context had in its return register. False if it is unusable.
bool sigframe_pop(InterruptFrame* fr, mos_ucontext* uc, int64_t* ret);

} // namespace arch
