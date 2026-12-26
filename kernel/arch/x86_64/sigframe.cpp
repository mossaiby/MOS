// x86-64 signal frames: what a handler is entered with and what SYS_SIGRETURN restores.
#include "arch/arch.h"
#include "arch/sigframe.h"
#include "syscall/uaccess.h"
#include "mos_common.h"

namespace arch {

bool sigframe_push(InterruptFrame* fr, mos_ucontext* uc, uint64_t handler, uint64_t restorer, int sig,
                   uint64_t stack_top) {
    static_assert(sizeof(mos_ucontext) % 16 == 0, "ucontext keeps the stack aligned");
    static_assert(__builtin_offsetof(mos_ucontext, fxstate) % 16 == 0, "FXSAVE area alignment");
    memcpy(uc, fr, 15 * sizeof(uint64_t)); // r15 .. rax, same order as the interrupt frame
    uc->rip = fr->rip;
    uc->rflags = fr->rflags;
    uc->rsp = fr->rsp;
    fx_save(uc->fxstate);
    uint64_t sp = stack_top ? stack_top & ~15ull : (fr->rsp - 128) & ~15ull; // skip the red zone
    uint64_t uc_addr = (sp - sizeof(mos_ucontext)) & ~15ull;
    sp = uc_addr - 8;                              // return address slot
    if (sys::copy_to_user((void*)uc_addr, uc, sizeof *uc) != 0 || sys::copy_to_user((void*)sp, &restorer, 8) != 0)
        return false;
    fr->rip = handler;
    fr->rsp = sp;
    fr->rdi = (uint64_t)sig;
    fr->rsi = uc_addr + __builtin_offsetof(mos_ucontext, info);
    fr->rdx = uc_addr;
    fr->rax = 0;
    fr->rflags &= ~0x500ull;                       // DF, TF
    return true;
}

bool sigframe_pop(InterruptFrame* fr, mos_ucontext* uc, int64_t* ret) {
    // the restorer runs with rsp at the ucontext
    if (sys::copy_from_user(uc, (const void*)fr->rsp, sizeof *uc) < 0 || uc->rip >= USER_HALF_END ||
        uc->rsp >= USER_HALF_END)
        return false;
    memcpy(fr, uc, 15 * sizeof(uint64_t));
    fr->rip = uc->rip;
    fr->rsp = uc->rsp;
    fr->rflags = uc->rflags;
    frame_sanitize_user(fr);
    fpu_sanitize(uc->fxstate);
    fx_restore(uc->fxstate);
    *ret = (int64_t)uc->rax;
    return true;
}

void frame_get_regs(const InterruptFrame* fr, mos_regs* r) {
    static_assert(sizeof(mos_regs) == 18 * 8, "r15 .. rax, rip, rflags, rsp");
    memcpy(r, fr, 15 * sizeof(uint64_t)); // r15 .. rax, same order as the interrupt frame
    r->rip = fr->rip;
    r->rflags = fr->rflags & ~0x100ull;   // the debugger's trap flag is not the program's
    r->rsp = fr->rsp;
}

bool frame_set_regs(InterruptFrame* fr, const mos_regs* r) {
    if (r->rip >= USER_HALF_END || r->rsp >= USER_HALF_END) return false; // iretq would fault
    bool step = fr->rflags & 0x100;
    memcpy(fr, r, 15 * sizeof(uint64_t));
    fr->rip = r->rip;
    fr->rsp = r->rsp;
    fr->rflags = r->rflags & ~0x100ull;
    frame_sanitize_user(fr);
    if (step) fr->rflags |= 0x100;
    return true;
}

void frame_set_step(InterruptFrame* fr, bool on) {
    if (on) fr->rflags |= 0x100;  // TF: #DB after the next instruction
    else fr->rflags &= ~0x100ull;
}

bool frame_step_armed(const InterruptFrame* fr) { return fr->rflags & 0x100; }

// DR0-DR3 hold the addresses; DR7 enables slot i with L<i> (bit 2i) and gives its kind
// (R/W<i>: 01 stores, 11 loads and stores) and length (LEN<i>: 00 1, 01 2, 11 4, 10 8 bytes) at
// bits 16+4i. Data breakpoints are traps: #DB comes after the access, DR6 B<i> says which.
// The enables also match kernel accesses to the address (a system call filling a watched
// buffer); the #DB handler drops those (idt.cpp).
#define WRITE_DR(n, v) asm volatile("mov %0, %%db" #n ::"r"(v))
void debug_load(const mos_watch* w) {
    uint64_t dr7 = 0;
    if (w) {
        for (int i = 0; i < MOS_WATCH_SLOTS; i++) {
            if (!w[i].type) continue;
            uint64_t len = w[i].len == 1 ? 0 : w[i].len == 2 ? 1 : w[i].len == 4 ? 3 : 2;
            uint64_t rw = w[i].type == MOS_WATCH_WRITE ? 1 : 3;
            dr7 |= (1ull << (2 * i)) | ((rw | len << 2) << (16 + 4 * i));
            uint64_t a = w[i].addr;
            switch (i) {
            case 0: WRITE_DR(0, a); break;
            case 1: WRITE_DR(1, a); break;
            case 2: WRITE_DR(2, a); break;
            default: WRITE_DR(3, a); break;
            }
        }
    }
    WRITE_DR(6, 0xFFFF0FF0ull);
    WRITE_DR(7, dr7);
}

int debug_hit(const InterruptFrame* fr, const mos_watch* w, bool* before) {
    *before = false;
    if (fr->vector != 1) return -1;
    uint64_t dr6;
    asm volatile("mov %%db6, %0" : "=r"(dr6));
    WRITE_DR(6, 0xFFFF0FF0ull);
    for (int i = 0; i < MOS_WATCH_SLOTS; i++)
        if ((dr6 & (1ull << i)) && (!w || w[i].type)) return i;
    return -1;
}

} // namespace arch
