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

// ptrace: the general registers of a stopped user frame, and setting them (made safe for user
// mode: privileged flags are dropped). frame_set_step arms or clears the single-step trap,
// which fires after the next user instruction.
void frame_get_regs(const InterruptFrame* fr, mos_regs* r);
bool frame_set_regs(InterruptFrame* fr, const mos_regs* r); // false: pc or sp not a user address
void frame_set_step(InterruptFrame* fr, bool on);
bool frame_step_armed(const InterruptFrame* fr);

// Hardware watchpoints (ptrace MOS_PTRACE_SETWATCH), for user accesses only.
// debug_load puts the MOS_WATCH_SLOTS entries of w into this CPU's debug registers, or turns
// them off (w null). debug_hit, on a user trap (interrupts still disabled), tells whether it
// was a watchpoint: the slot, or -1; *before is set when the access has not happened yet
// (AArch64: the instruction must be stepped with the watchpoints off), clear when it has (x86).
void debug_load(const mos_watch* w);
int debug_hit(const InterruptFrame* fr, const mos_watch* w, bool* before);
#if defined(__arm__)
// ARMv7 has no single-step: frame_set_step plants a hardware breakpoint on the next
// instruction instead, kept in the thread (Thread::step_at) and loaded here on each switch
// (0 clears it).
void debug_load_step(uintptr_t at);
#endif

} // namespace arch
