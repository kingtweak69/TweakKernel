.section .text
.global tweak_write
.global tweak_yield
.global tweak_exit
.global tweak_map
.global tweak_handle
.global tweak_ticks
.global tweak_call
.global tweak_sleep
.global tweak_spawn
.global tweak_wait
.global tweak_anon
.global tweak_unmap
.global tweak_port
.global tweak_send
.global tweak_recv
.global tweak_abi
.global tweak_inherit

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

tweak_sleep:
    movq $6, %rax
    syscall
    ret

tweak_spawn:
    movq $7, %rax
    syscall
    ret

tweak_wait:
    movq $8, %rax
    syscall
    ret

tweak_anon:
    movq $9, %rax
    syscall
    ret

tweak_unmap:
    movq $10, %rax
    syscall
    ret

tweak_port:
    movq $11, %rax
    syscall
    ret

tweak_send:
    movq $12, %rax
    syscall
    ret

tweak_recv:
    movq $13, %rax
    syscall
    ret

tweak_abi:
    movq $14, %rax
    syscall
    ret

tweak_inherit:
    movq $15, %rax
    syscall
    ret

.section .note.GNU-stack, "", @progbits

.section .text
.global tweak_close
.global tweak_protect
.global tweak_dup_port
tweak_close:
    movq $16, %rax
    syscall
    ret
tweak_protect:
    movq $17, %rax
    syscall
    ret
tweak_dup_port:
    movq $18, %rax
    syscall
    ret
