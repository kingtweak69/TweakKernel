.section .text
.global arch_switch
.global task_entry_asm
.extern task_exit

/* rdi = u64 *old_rsp, rsi = u64 *new_rsp
 * Stack image, low address to high:
 *   r15 r14 r13 r12 rbp rbx return
 */
arch_switch:
    pushq %rbx
    pushq %rbp
    pushq %r12
    pushq %r13
    pushq %r14
    pushq %r15
    movq %rsp, (%rdi)
    movq (%rsi), %rsp
    popq %r15
    popq %r14
    popq %r13
    popq %r12
    popq %rbp
    popq %rbx
    ret

task_entry_asm:
    sti
    andq $-16, %rsp
    call *%r12
    call task_exit
1:
    hlt
    jmp 1b

.section .note.GNU-stack, "", @progbits
