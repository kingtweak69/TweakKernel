.section .text.boot
.global _start
.extern kmain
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

    /* 'K' on COM1 proves the kernel entry ran before C. */
    movw $0x3FD, %dx
1:
    inb %dx, %al
    testb $0x20, %al
    jz 1b
    movw $0x3F8, %dx
    movb $'K', %al
    outb %al, %dx
    movb $'\r', %al
    outb %al, %dx
    movb $'\n', %al
    outb %al, %dx
    movw $0xE9, %dx
    movb $'K', %al
    outb %al, %dx
    movb $'\n', %al
    outb %al, %dx

    lea stack_top(%rip), %rsp
    xorq %rbp, %rbp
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
