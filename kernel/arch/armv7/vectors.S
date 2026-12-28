// Exception vectors, the interrupt frame (arch::InterruptFrame), context switching, thread
// trampolines, VFP state, fault-tolerant user copies and the AEABI run-time helpers.
//
// Every exception is handled in SVC mode on the SVC stack (the thread's kernel stack): the
// entry stores the return address and SPSR there with SRS, switches to SVC mode and builds
// the 88-byte frame:
//   0 kind, 4 fsr, 8 far, 12 orig_r0, 16 pad, 20 r0..r12, 72 sp, 76 lr, 80 pc, 84 cpsr
    .syntax unified
    .arm
    .arch armv7-a
    .fpu neon

#define FRAME_SIZE 88
#define PSR_SVC 0x13

    .text
.macro VECTOR name, kind, adjust
\name:
.if \adjust
    sub     lr, lr, #\adjust
.endif
    srsdb   sp!, #PSR_SVC           // pc, cpsr
    cps     #PSR_SVC
    sub     sp, sp, #8              // sp, lr slots
    stmdb   sp!, {r0-r12}
    sub     sp, sp, #20
    mov     r0, #\kind
    b       exception_entry
.endm

    .balign 32
    .globl exception_vectors
exception_vectors:
    b       vec_bad                 // reset
    b       vec_und
    b       vec_svc
    b       vec_pabt
    b       vec_dabt
    b       vec_bad                 // (hyp trap)
    b       vec_irq
    b       vec_fiq

    VECTOR  vec_svc, 0, 0           // lr = after the svc
    VECTOR  vec_irq, 1, 4
    VECTOR  vec_dabt, 2, 8          // lr = faulting instruction
    VECTOR  vec_pabt, 3, 4
    VECTOR  vec_und, 4, 0           // lr = after the instruction (dispatch rewinds)
vec_fiq:
vec_bad:
    b       vec_bad

// r0 = kind; the frame is at sp with r0..r12, pc and cpsr filled in.
exception_entry:
    str     r0, [sp, #0]
    ldr     r1, [sp, #20]
    str     r1, [sp, #12]           // orig_r0
    mov     r2, #0
    mov     r3, #0
    cmp     r0, #2
    mrceq   p15, 0, r2, c5, c0, 0   // DFSR
    mrceq   p15, 0, r3, c6, c0, 0   // DFAR
    cmp     r0, #3
    mrceq   p15, 0, r2, c5, c0, 1   // IFSR
    mrceq   p15, 0, r3, c6, c0, 2   // IFAR
    str     r2, [sp, #4]
    str     r3, [sp, #8]
    ldr     r1, [sp, #84]
    and     r1, r1, #0x1F
    cmp     r1, #0x10
    bne     1f
    add     r2, sp, #72
    stmia   r2, {sp, lr}^           // user sp, lr
    mov     r11, #0                 // end of the kernel frame-pointer chain
    b       2f
1:  add     r2, sp, #FRAME_SIZE
    str     r2, [sp, #72]
    str     lr, [sp, #76]
2:  mov     r0, sp
    mov     r4, sp
    bic     sp, sp, #7              // AAPCS: 8-byte aligned at calls
    bl      arm_exception_dispatch
    mov     sp, r4
    // fall through

// Restore the InterruptFrame at sp and return from the exception (interrupts masked).
    .globl exception_return
exception_return:
    ldr     r1, [sp, #84]
    and     r1, r1, #0x1F
    cmp     r1, #0x10
    bne     1f
    add     r2, sp, #72
    ldmia   r2, {sp, lr}^
    nop
    b       2f
1:  ldr     lr, [sp, #76]
2:  clrex
    add     sp, sp, #20
    ldmia   sp!, {r0-r12}
    add     sp, sp, #8
    rfeia   sp!

// void switch_context(uint64_t* save_sp, uint64_t new_sp): callee-saved registers on the
// stack. new_sp arrives in r2:r3 (a 64-bit argument takes an even register pair).
    .globl switch_context
switch_context:
    push    {r4-r11, lr}
    sub     sp, sp, #4              // 40 bytes: keeps 8-byte alignment
    str     sp, [r0]
    mov     r1, #0
    str     r1, [r0, #4]
    mov     sp, r2
    add     sp, sp, #4
    pop     {r4-r11, pc}

// First run of a kernel thread: r4 = fn, r5 = arg.
    .globl kthread_trampoline
kthread_trampoline:
    bl      sched_finish_switch     // releases the scheduler lock, enables interrupts
    mov     r0, r5
    blx     r4
    bl      sched_thread_exit_trampoline
    udf     #0

// First run of a user thread: its InterruptFrame sits right above us on the stack.
    .globl uthread_trampoline
uthread_trampoline:
    bl      sched_finish_switch
    cpsid   i
    b       exception_return

// VFP state: d0..d31 at 0, fpscr at 256.
    .globl fpu_save_state
fpu_save_state:
    vstmia  r0!, {d0-d15}
    vstmia  r0!, {d16-d31}
    vmrs    r1, fpscr
    str     r1, [r0]
    bx      lr
    .globl fpu_restore_state
fpu_restore_state:
    vldmia  r0!, {d0-d15}
    vldmia  r0!, {d16-d31}
    ldr     r1, [r0]
    vmsr    fpscr, r1
    bx      lr

// uint64_t arch_copy_user(void* dst, const void* src, size_t n): bytes NOT copied (0 = all).
// A fault on one of the marked loads/stores resumes at copy_user_fail (user_copy_fixup).
    .globl arch_copy_user
arch_copy_user:
    orr     r3, r0, r1
    tst     r3, #3
    bne     2f                      // unaligned: bytes (no unaligned accesses in the kernel)
1:  cmp     r2, #4
    blo     2f
cu_l1: ldr  r3, [r1]
cu_s1: str  r3, [r0]
    add     r0, r0, #4
    add     r1, r1, #4
    sub     r2, r2, #4
    b       1b
2:  cmp     r2, #0
    beq     4f
cu_l2: ldrb r3, [r1]
cu_s2: strb r3, [r0]
    add     r0, r0, #1
    add     r1, r1, #1
    sub     r2, r2, #1
    b       2b
4:  mov     r0, #0
    mov     r1, #0
    bx      lr
copy_user_fail:
    mov     r0, r2
    mov     r1, #0
    bx      lr

// uint64_t arch_load_user_u32(const volatile uint32_t* p, uint32_t* out): 0, or 1 on a fault.
    .globl arch_load_user_u32
arch_load_user_u32:
lu_l1: ldr  r2, [r0]
    str     r2, [r1]
    mov     r0, #0
    mov     r1, #0
    bx      lr
load_user_fail:
    mov     r0, #1
    mov     r1, #0
    bx      lr

// QEMU semihosting (needs -semihosting): SVC 0x123456 from a privileged mode. Without a
// debugger behind it the call is an ordinary SVC from SVC mode, which arm_exception_dispatch
// ignores; lr is saved because the exception overwrites LR_svc.
// void arm_semihost(uint32_t op, void* arg)
    .globl arm_semihost
arm_semihost:
    push    {r4, lr}
    svc     #0x123456
    pop     {r4, pc}

// ---- AEABI run-time helpers (clang calls these for memory builtins and 64-bit division)
    .globl __aeabi_memcpy, __aeabi_memcpy4, __aeabi_memcpy8
__aeabi_memcpy:
__aeabi_memcpy4:
__aeabi_memcpy8:
    b       memcpy
    .globl __aeabi_memmove, __aeabi_memmove4, __aeabi_memmove8
__aeabi_memmove:
__aeabi_memmove4:
__aeabi_memmove8:
    b       memmove
// __aeabi_memset(dest, n, c) -> memset(dest, c, n)
    .globl __aeabi_memset, __aeabi_memset4, __aeabi_memset8
__aeabi_memset:
__aeabi_memset4:
__aeabi_memset8:
    mov     r3, r1
    mov     r1, r2
    mov     r2, r3
    b       memset
// __aeabi_memclr(dest, n) -> memset(dest, 0, n)
    .globl __aeabi_memclr, __aeabi_memclr4, __aeabi_memclr8
__aeabi_memclr:
__aeabi_memclr4:
__aeabi_memclr8:
    mov     r2, r1
    mov     r1, #0
    b       memset
// {q, r} = __aeabi_uldivmod(n, d): n in r0:r1, d in r2:r3; q in r0:r1, r in r2:r3
    .globl __aeabi_uldivmod
__aeabi_uldivmod:
    push    {r11, lr}
    sub     sp, sp, #16
    add     r12, sp, #8
    str     r12, [sp]
    bl      __mos_udivmoddi4
    ldr     r2, [sp, #8]
    ldr     r3, [sp, #12]
    add     sp, sp, #16
    pop     {r11, pc}
    .globl __aeabi_ldivmod
__aeabi_ldivmod:
    push    {r11, lr}
    sub     sp, sp, #16
    add     r12, sp, #8
    str     r12, [sp]
    bl      __mos_divmoddi4
    ldr     r2, [sp, #8]
    ldr     r3, [sp, #12]
    add     sp, sp, #16
    pop     {r11, pc}

    .section .rodata
    .balign 4
    .globl user_copy_fixup_table
user_copy_fixup_table:      // {fault pc, resume pc}, zero-terminated
    .word cu_l1, copy_user_fail
    .word cu_s1, copy_user_fail
    .word cu_l2, copy_user_fail
    .word cu_s2, copy_user_fail
    .word lu_l1, load_user_fail
    .word 0, 0
