; Context switching, thread start trampolines and the SYSCALL entry point.
bits 64
section .text

extern sched_finish_switch
extern sched_thread_exit_trampoline
extern syscall_dispatch
extern isr_return

; void switch_context(uint64_t* save_rsp, uint64_t new_rsp)
global switch_context
switch_context:
    push rbx
    push rbp
    push r12
    push r13
    push r14
    push r15
    mov [rdi], rsp
    mov rsp, rsi
    pop r15
    pop r14
    pop r13
    pop r12
    pop rbp
    pop rbx
    ret

; First run of a kernel thread: r12 = fn, r13 = arg.
global kthread_trampoline
kthread_trampoline:
    call sched_finish_switch         ; releases the scheduler lock, enables interrupts
    mov rdi, r13
    call r12
    mov edi, eax
    call sched_thread_exit_trampoline
    ud2

; First run of a user thread: an InterruptFrame sits right above us on the stack.
global uthread_trampoline
uthread_trampoline:
    call sched_finish_switch
    cli
    jmp isr_return

; SYSCALL entry. Builds an arch::InterruptFrame identical to the interrupt path,
; so syscalls can block, switch threads, and be returned from with iretq.
global syscall_entry
syscall_entry:
    swapgs
    mov [gs:16], rsp                 ; user rsp
    mov rsp, [gs:8]                  ; kernel stack top for current thread
    push qword 0x1B                  ; ss  (USER_DS)
    push qword [gs:16]               ; rsp
    push r11                         ; rflags
    push qword 0x23                  ; cs  (USER_CS)
    push rcx                         ; rip
    push qword 0                     ; error
    push qword 0x80                  ; vector (marks syscall)
    push rax
    push rbx
    push rcx
    push rdx
    push rsi
    push rdi
    push rbp
    push r8
    push r9
    push r10
    push r11
    push r12
    push r13
    push r14
    push r15
    cld
    mov rdi, rsp
    sti
    call syscall_dispatch
    cli
    jmp isr_return                   ; restores registers, swapgs, iretq

; void fx_save(void*), fx_restore(const void*)
global fx_save
fx_save:
    fxsave64 [rdi]
    ret
global fx_restore
fx_restore:
    fxrstor64 [rdi]
    ret
