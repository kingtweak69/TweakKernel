.section .text
.global tweak_write
.global tweak_yield
.global tweak_exit
.global tweak_map
.global tweak_handle
.global tweak_ticks
.global tweak_call

tweak_write:
    movq $0, %rax
    syscall
    ret

tweak_yield:
    movq $1, %rax
    syscall
    ret

tweak_exit:
    movq $2, %rax
    syscall
    jmp tweak_exit

tweak_map:
    movq $3, %rax
    syscall
    ret

tweak_handle:
    movq $4, %rax
    syscall
    ret

tweak_ticks:
    movq $5, %rax
    syscall
    ret

/* rdi = syscall number. Used to prove an unknown number is rejected. */
tweak_call:
    movq %rdi, %rax
    xorq %rdi, %rdi
    syscall
    ret

.section .note.GNU-stack, "", @progbits
