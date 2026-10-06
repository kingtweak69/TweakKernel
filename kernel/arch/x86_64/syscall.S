.section .text
.global syscall_entry
.global arch_enter_user
.extern syscall_dispatch
.extern syscall_sysret_ok

/* SYSCALL entry. CPU has set RCX=user RIP, R11=user RFLAGS, CS/SS from STAR.
 * GS is swapped to the kernel base. The frame matches InterruptFrame.
 * Same-process return uses SYSRET only when user_resume_sysret_ok accepts
 * the RIP, CS, and RFLAGS. Anything else, including a different frame, uses
 * IRETQ while still in the kernel so a non-canonical RIP cannot #GP after
 * SYSRET has dropped privilege.
 */
syscall_entry:
    swapgs
    movq %rsp, %gs:16
    movq %gs:0, %rsp
    pushq $0x33
    pushq %gs:16
    pushq %r11
    pushq $0x3B
    pushq %rcx
    pushq $0
    pushq $0
    pushq %rax
    pushq %rcx
    pushq %rdx
    pushq %rbx
    pushq %rbp
    pushq %rsi
    pushq %rdi
    pushq %r8
    pushq %r9
    pushq %r10
    pushq %r11
    pushq %r12
    pushq %r13
    pushq %r14
    pushq %r15
    movq %rsp, %rdi
    movq %rsp, %rbx
    andq $-16, %rsp
    call syscall_dispatch
    movq %rax, %rsp
    cmpq %rax, %rbx
    jne syscall_iret_other
    movq 136(%rsp), %rdi
    movq 152(%rsp), %rsi
    movq 144(%rsp), %rdx
    movq %rsp, %rbx
    andq $-16, %rsp
    call syscall_sysret_ok
    movq %rbx, %rsp
    testl %eax, %eax
    jz syscall_iret_other
    popq %r15
    popq %r14
    popq %r13
    popq %r12
    popq %r11
    popq %r10
    popq %r9
    popq %r8
    popq %rdi
    popq %rsi
    popq %rbp
    popq %rbx
    popq %rdx
    popq %rcx
    popq %rax
    addq $16, %rsp
    popq %rcx
    addq $8, %rsp
    popq %r11
    popq %rsp
    swapgs
    sysretq

syscall_iret_other:
    swapgs
    /* NT, IOPL, VM, VIF, and VIP. IRET with NT set would task-switch. RF stays. */
    andq $~0x1A7000, 152(%rsp)
    popq %r15
    popq %r14
    popq %r13
    popq %r12
    popq %r11
    popq %r10
    popq %r9
    popq %r8
    popq %rdi
    popq %rsi
    popq %rbp
    popq %rbx
    popq %rdx
    popq %rcx
    popq %rax
    addq $16, %rsp
    iretq

/* rdi = InterruptFrame* built for the first entry. Kernel GS is active;
 * swap so the first thread runs with its own user GS base. */
arch_enter_user:
    movq %rdi, %rsp
    swapgs
    popq %r15
    popq %r14
    popq %r13
    popq %r12
    popq %r11
    popq %r10
    popq %r9
    popq %r8
    popq %rdi
    popq %rsi
    popq %rbp
    popq %rbx
    popq %rdx
    popq %rcx
    popq %rax
    addq $16, %rsp
    iretq

.section .note.GNU-stack, "", @progbits
