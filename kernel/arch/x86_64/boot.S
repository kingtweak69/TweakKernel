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

    /* 'K' on COM1 proves the kernel entry ran before C. Laptops usually
     * have no COM1, and an absent port can read "never ready": wait a
     * bounded time, and not at all when the line status reads all ones
     * (nothing there). */
    movw $0x3FD, %dx
    movl $100000, %ecx
1:
    inb %dx, %al
    cmpb $0xFF, %al
    je 3f
    testb $0x20, %al
    jnz 4f
    pause
    decl %ecx
    jnz 1b
    jmp 3f
4:
    movw $0x3F8, %dx
    movb $'K', %al
    outb %al, %dx
    movb $'\r', %al
    outb %al, %dx
    movb $'\n', %al
    outb %al, %dx
3:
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
