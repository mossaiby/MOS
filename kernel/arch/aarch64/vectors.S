// Exception vectors, the interrupt frame (arch::InterruptFrame), context switching, thread
// trampolines, FP/SIMD state and fault-tolerant user copies.

#define FRAME_SIZE 304

    .text

// Save the interrupted context as an InterruptFrame on SP_EL1 and call the dispatcher.
.macro SAVE_FRAME kind, el0
    sub     sp, sp, #FRAME_SIZE
    stp     x0, x1, [sp, #0]
    stp     x2, x3, [sp, #16]
    stp     x4, x5, [sp, #32]
    stp     x6, x7, [sp, #48]
    stp     x8, x9, [sp, #64]
    stp     x10, x11, [sp, #80]
    stp     x12, x13, [sp, #96]
    stp     x14, x15, [sp, #112]
    stp     x16, x17, [sp, #128]
    stp     x18, x19, [sp, #144]
    stp     x20, x21, [sp, #160]
    stp     x22, x23, [sp, #176]
    stp     x24, x25, [sp, #192]
    stp     x26, x27, [sp, #208]
    stp     x28, x29, [sp, #224]
.if \el0
    mrs     x21, sp_el0
.else
    add     x21, sp, #FRAME_SIZE
.endif
    stp     x30, x21, [sp, #240]
    mrs     x22, elr_el1
    mrs     x23, spsr_el1
    stp     x22, x23, [sp, #256]
    mrs     x24, esr_el1
    mrs     x25, far_el1
    stp     x24, x25, [sp, #272]
    mov     x26, #\kind
    stp     x26, x0, [sp, #288]
.if \el0
    mov     x29, #0                 // end of the kernel frame-pointer chain
.else
    mov     x29, sp                 // backtraces continue into the interrupted code
.endif
    mov     x0, sp
    bl      arm_exception_dispatch
    b       exception_return
.endm

.macro VENTRY label
    .balign 128
    b       \label
.endm

    .balign 2048
    .globl exception_vectors
exception_vectors:
    VENTRY  bad_exception           // current EL, SP_EL0
    VENTRY  bad_exception
    VENTRY  bad_exception
    VENTRY  bad_exception
    VENTRY  el1_sync                // current EL, SP_EL1
    VENTRY  el1_irq
    VENTRY  el1_fiq
    VENTRY  el1_serror
    VENTRY  el0_sync                // lower EL, AArch64
    VENTRY  el0_irq
    VENTRY  el0_fiq
    VENTRY  el0_serror
    VENTRY  bad_exception           // lower EL, AArch32
    VENTRY  bad_exception
    VENTRY  bad_exception
    VENTRY  bad_exception

el1_sync:   SAVE_FRAME 0, 0
el1_irq:    SAVE_FRAME 1, 0
el1_fiq:    SAVE_FRAME 2, 0
el1_serror: SAVE_FRAME 3, 0
el0_sync:   SAVE_FRAME 0, 1
el0_irq:    SAVE_FRAME 1, 1
el0_fiq:    SAVE_FRAME 2, 1
el0_serror: SAVE_FRAME 3, 1
bad_exception: SAVE_FRAME 4, 0

// Restore the InterruptFrame at sp and return from the exception (interrupts masked).
    .globl exception_return
exception_return:
    ldp     x22, x23, [sp, #256]
    msr     elr_el1, x22
    msr     spsr_el1, x23
    tst     x23, #0xF
    b.ne    1f
    ldr     x21, [sp, #248]
    msr     sp_el0, x21
    // Software step (ptrace): MDSCR_EL1.SS follows the SPSR.SS of the thread returned to, since
    // with MDSCR_EL1.SS set an EL0 thread whose PSTATE.SS is clear would trap at once.
    mrs     x21, mdscr_el1
    ubfx    x22, x23, #21, #1
    and     x20, x21, #1
    cmp     x20, x22
    b.eq    1f
    bfi     x21, x22, #0, #1
    msr     mdscr_el1, x21
1:  ldp     x0, x1, [sp, #0]
    ldp     x2, x3, [sp, #16]
    ldp     x4, x5, [sp, #32]
    ldp     x6, x7, [sp, #48]
    ldp     x8, x9, [sp, #64]
    ldp     x10, x11, [sp, #80]
    ldp     x12, x13, [sp, #96]
    ldp     x14, x15, [sp, #112]
    ldp     x16, x17, [sp, #128]
    ldp     x18, x19, [sp, #144]
    ldp     x20, x21, [sp, #160]
    ldp     x22, x23, [sp, #176]
    ldp     x24, x25, [sp, #192]
    ldp     x26, x27, [sp, #208]
    ldp     x28, x29, [sp, #224]
    ldr     x30, [sp, #240]
    add     sp, sp, #FRAME_SIZE
    eret

// void switch_context(uint64_t* save_sp, uint64_t new_sp): callee-saved registers on the stack.
    .globl switch_context
switch_context:
    sub     sp, sp, #96
    stp     x19, x20, [sp, #0]
    stp     x21, x22, [sp, #16]
    stp     x23, x24, [sp, #32]
    stp     x25, x26, [sp, #48]
    stp     x27, x28, [sp, #64]
    stp     x29, x30, [sp, #80]
    mov     x2, sp
    str     x2, [x0]
    mov     sp, x1
    ldp     x19, x20, [sp, #0]
    ldp     x21, x22, [sp, #16]
    ldp     x23, x24, [sp, #32]
    ldp     x25, x26, [sp, #48]
    ldp     x27, x28, [sp, #64]
    ldp     x29, x30, [sp, #80]
    add     sp, sp, #96
    ret

// First run of a kernel thread: x19 = fn, x20 = arg.
    .globl kthread_trampoline
kthread_trampoline:
    bl      sched_finish_switch     // releases the scheduler lock, enables interrupts
    mov     x0, x20
    blr     x19
    bl      sched_thread_exit_trampoline
    brk     #0

// First run of a user thread: its InterruptFrame sits right above us on the stack.
    .globl uthread_trampoline
uthread_trampoline:
    bl      sched_finish_switch
    msr     daifset, #2
    b       exception_return

// FP/SIMD state: q0..q31 at 0, fpsr at 512, fpcr at 520.
    .globl fpu_save_state
fpu_save_state:
    stp     q0, q1, [x0, #0]
    stp     q2, q3, [x0, #32]
    stp     q4, q5, [x0, #64]
    stp     q6, q7, [x0, #96]
    stp     q8, q9, [x0, #128]
    stp     q10, q11, [x0, #160]
    stp     q12, q13, [x0, #192]
    stp     q14, q15, [x0, #224]
    stp     q16, q17, [x0, #256]
    stp     q18, q19, [x0, #288]
    stp     q20, q21, [x0, #320]
    stp     q22, q23, [x0, #352]
    stp     q24, q25, [x0, #384]
    stp     q26, q27, [x0, #416]
    stp     q28, q29, [x0, #448]
    stp     q30, q31, [x0, #480]
    mrs     x1, fpsr
    mrs     x2, fpcr
    add     x3, x0, #512
    stp     x1, x2, [x3]
    ret

    .globl fpu_restore_state
fpu_restore_state:
    ldp     q0, q1, [x0, #0]
    ldp     q2, q3, [x0, #32]
    ldp     q4, q5, [x0, #64]
    ldp     q6, q7, [x0, #96]
    ldp     q8, q9, [x0, #128]
    ldp     q10, q11, [x0, #160]
    ldp     q12, q13, [x0, #192]
    ldp     q14, q15, [x0, #224]
    ldp     q16, q17, [x0, #256]
    ldp     q18, q19, [x0, #288]
    ldp     q20, q21, [x0, #320]
    ldp     q22, q23, [x0, #352]
    ldp     q24, q25, [x0, #384]
    ldp     q26, q27, [x0, #416]
    ldp     q28, q29, [x0, #448]
    ldp     q30, q31, [x0, #480]
    add     x3, x0, #512
    ldp     x1, x2, [x3]
    msr     fpsr, x1
    msr     fpcr, x2
    ret

// uint64_t arch_copy_user(void* dst, const void* src, size_t n): bytes NOT copied (0 = all).
// A fault on one of the marked loads/stores resumes at copy_user_fail (user_copy_fixup).
    .globl arch_copy_user
arch_copy_user:
    cmp     x2, #8
    b.lo    2f
1:
cu_l1: ldr  x3, [x1]
cu_s1: str  x3, [x0]
    add     x0, x0, #8
    add     x1, x1, #8
    sub     x2, x2, #8
    cmp     x2, #8
    b.hs    1b
2:  cbz     x2, 4f
3:
cu_l2: ldrb w3, [x1]
cu_s2: strb w3, [x0]
    add     x0, x0, #1
    add     x1, x1, #1
    subs    x2, x2, #1
    b.ne    3b
4:  mov     x0, #0
    ret
copy_user_fail:
    mov     x0, x2
    ret

// uint64_t arch_load_user_u32(const volatile uint32_t* p, uint32_t* out): 0, or 1 on a fault.
    .globl arch_load_user_u32
arch_load_user_u32:
lu_l1: ldr  w2, [x0]
    str     w2, [x1]
    mov     x0, #0
    ret
load_user_fail:
    mov     x0, #1
    ret

    .section .rodata
    .balign 8
    .globl user_copy_fixup_table
user_copy_fixup_table:      // {fault pc, resume pc}, zero-terminated
    .quad cu_l1, copy_user_fail
    .quad cu_s1, copy_user_fail
    .quad cu_l2, copy_user_fail
    .quad cu_s2, copy_user_fail
    .quad lu_l1, load_user_fail
    .quad 0, 0
