.text
.globl _start
_start:
    mov $1,%rax
    mov $1,%rdi
    lea message(%rip),%rsi
    mov $(message_end-message),%rdx
    syscall
    mov $60,%rax
    xor %rdi,%rdi
    syscall
.section .rodata
message:
    .ascii "hello from Linux on TweakKernel\n"
message_end:
.section .note.GNU-stack,"",@progbits
