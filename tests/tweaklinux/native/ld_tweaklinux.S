/* M4a minimal position-independent PT_INTERP guest interpreter.
 * Checks Linux AT_ENTRY from auxv, prints an entry marker, jumps to main.
 * It is a proof-of-handoff, NOT a musl/glibc loader or dynamic linker. */
.text
.globl _start
.type _start,@function
_start:
    mov %rsp,%r12                  # original Linux stack stays intact
    mov (%rsp),%rcx                # argc
    lea 16(%rsp,%rcx,8),%rsi       # first envp after argv[argc] NULL
1:
    mov (%rsi),%rax
    add $8,%rsi
    test %rax,%rax
    jne 1b                        # skip each envp string
2:
    mov (%rsi),%rax               # auxv a_type
    test %rax,%rax
    je 6f
    cmp $9,%rax                   # Linux AT_ENTRY
    je 3f
    add $16,%rsi
    jmp 2b
3:
    mov 8(%rsi),%r13              # original ELF entry
    test %r13,%r13
    je 6f

    mov $1,%rax                   # Linux SYS_write
    mov $1,%rdi
    lea marker(%rip),%rsi
    mov $(marker_end-marker),%rdx
    syscall
    cmp $(marker_end-marker),%rax
    jne 6f
    mov %r12,%rsp
    jmp *%r13                     # transfer control to Linux executable
6:
    mov $60,%rax                  # Linux SYS_exit
    mov $119,%rdi
    syscall
.size _start,.-_start

.section .rodata
marker:
    .ascii "Linux ET_DYN interpreter handoff ok\n"
marker_end:
.section .note.GNU-stack,"",@progbits
