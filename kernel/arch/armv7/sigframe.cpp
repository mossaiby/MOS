// ARMv7 signal frames: the handler is entered with r0 = signo, r1 = &info, r2 = &uc,
// lr = restorer and sp = &uc; SYS_SIGRETURN restores everything from the ucontext at sp.
#include "arch/arch.h"
#include "arch/sigframe.h"
#include "syscall/uaccess.h"
#include "mos_common.h"

namespace arch {

static void save_regs(const InterruptFrame* fr, uint32_t r[16], uint32_t* cpsr) {
    memcpy(r, fr->r, 13 * sizeof(uint32_t));
    r[13] = fr->sp;
    r[14] = fr->lr;
    r[15] = fr->pc;
    *cpsr = fr->cpsr;
}

static void load_regs(InterruptFrame* fr, const uint32_t r[16], uint32_t cpsr) {
    memcpy(fr->r, r, 13 * sizeof(uint32_t));
    fr->sp = r[13];
    fr->lr = r[14];
    fr->pc = r[15];
    fr->cpsr = cpsr;
    frame_sanitize_user(fr);
}

bool sigframe_push(InterruptFrame* fr, mos_ucontext* uc, uint64_t handler, uint64_t restorer, int sig,
                   uint64_t stack_top) {
    static_assert(sizeof(mos_ucontext) % 16 == 0, "ucontext keeps the stack aligned");
    static_assert(__builtin_offsetof(mos_ucontext, fpstate) % 16 == 0, "FP area alignment");
    save_regs(fr, uc->r, &uc->cpsr);
    fpu_save_state(uc->fpstate);
    uint64_t uc_addr = ((stack_top ? stack_top : fr->sp) - sizeof(mos_ucontext)) & ~15ull;
    if (sys::copy_to_user((void*)(uintptr_t)uc_addr, uc, sizeof *uc) != 0) return false;
    fr->pc = (uint32_t)handler & ~1u;
    // Thumb handler (odd address): enter in Thumb state with a clean IT state
    fr->cpsr = (fr->cpsr & ~(PSR_T | 0x0600FC00u)) | ((handler & 1) ? PSR_T : 0);
    fr->sp = (uint32_t)uc_addr;
    fr->r[0] = (uint32_t)sig;
    fr->r[1] = (uint32_t)(uc_addr + __builtin_offsetof(mos_ucontext, info));
    fr->r[2] = (uint32_t)uc_addr;
    fr->lr = (uint32_t)restorer;
    return true;
}

bool sigframe_pop(InterruptFrame* fr, mos_ucontext* uc, int64_t* ret) {
    if (sys::copy_from_user(uc, (const void*)(uintptr_t)fr->sp, sizeof *uc) < 0 || uc->r[15] >= USER_HALF_END ||
        uc->r[13] >= USER_HALF_END)
        return false;
    load_regs(fr, uc->r, uc->cpsr);
    fpu_sanitize(uc->fpstate);
    fpu_restore_state(uc->fpstate);
    *ret = (int32_t)uc->r[0];
    return true;
}

void frame_get_regs(const InterruptFrame* fr, mos_regs* r) {
    static_assert(sizeof(mos_regs) == 18 * 4, "r0 .. r15, cpsr, pad");
    save_regs(fr, r->r, &r->cpsr);
    r->pad0 = 0;
}

bool frame_set_regs(InterruptFrame* fr, const mos_regs* r) {
    if (r->r[15] >= USER_HALF_END || r->r[13] >= USER_HALF_END) return false;
    load_regs(fr, r->r, r->cpsr);
    return true;
}

// No hardware single-step or watchpoints yet (ARMv7 debug registers are reached through
// cp14 and often locked by the firmware on phones).
void frame_set_step(InterruptFrame*, bool) {}
bool frame_step_armed(const InterruptFrame*) { return false; }
void debug_load(const mos_watch*) {}
int debug_hit(const InterruptFrame*, const mos_watch*, bool* before) {
    *before = true;
    return -1;
}

} // namespace arch
