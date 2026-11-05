/* PT_INTERP Linux executable: this main ELF is entered by the interpreter.
 * All syscalls below are Linux ABI, not TweakKernel ABI 2. */
.section .interp,"a",@progbits
    .asciz "/TweakOS/System/ld-tweaklinux.so"

.text
.globl _start
.type _start,@function
_start:
    mov $1,%rax
    mov $1,%rdi
    lea message(%rip),%rsi
    mov $(message_end-message),%rdx
    syscall
    mov $60,%rax
    xor %rdi,%rdi
    syscall
.size _start,.-_start

.section .rodata
message:
    .ascii "Linux PT_INTERP main entry ok\n"
message_end:
.section .note.GNU-stack,"",@progbits
