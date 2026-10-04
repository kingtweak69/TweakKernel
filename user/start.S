.section .text
.global _start
.extern main
.extern tweak_exit

_start:
    xorq %rbp, %rbp
    call main
    xorq %rdi, %rdi
    call tweak_exit
1:
    jmp 1b

.section .note.GNU-stack, "", @progbits
