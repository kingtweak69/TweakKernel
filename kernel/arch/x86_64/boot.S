.section .text.boot
.global _start
.extern kmain
.extern early_mark
.extern bss_start
.extern bss_end

_start:
    cli
    cld
    /* Preserve the TweakHandoff pointer while BSS is cleared. */
    movq %rdi, %r12
    lea bss_start(%rip), %rdi
    lea bss_end(%rip), %rcx
    subq %rdi, %rcx
    xorq %rax, %rax
    rep stosb
    movq %r12, %rdi

    lea stack_top(%rip), %rsp
    xorq %rbp, %rbp

    /* Yellow square: the kernel entry ran (machines without serial). */
    pushq %rdi
    pushq %rdi
    movl $3, %esi
    call early_mark
    popq %rdi
    popq %rdi

    /* 'K' on COM1 proves the kernel entry ran before C. Bounded: a laptop's
     * chipset UART can sit at 0x3F8 switched off and never report ready. */
    movw $0x3FD, %dx
    movl $100000, %ecx
1:
    inb %dx, %al
    testb $0x20, %al
    jnz 3f
    pause
    decl %ecx
    jnz 1b
    jmp 4f
3:
    movw $0x3F8, %dx
    movb $'K', %al
    outb %al, %dx
    movb $'\r', %al
    outb %al, %dx
    movb $'\n', %al
    outb %al, %dx
4:
    movw $0xE9, %dx
    movb $'K', %al
    outb %al, %dx
    movb $'\n', %al
    outb %al, %dx

    call kmain

2:
    cli
    hlt
    jmp 2b

.section .bss
.align 16
stack_bottom:
    .skip 16384
stack_top:

.section .note.GNU-stack, "", @progbits
