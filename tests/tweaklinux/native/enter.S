.text
.globl tl_enter_guest
.type tl_enter_guest,@function
tl_enter_guest:
    movq %rsi, %rsp
    xorl %ebp, %ebp
    xorl %edx, %edx
    xorl %ecx, %ecx
    jmp *%rdi
.size tl_enter_guest,.-tl_enter_guest
.section .note.GNU-stack,"",@progbits
