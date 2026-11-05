/* Linux ELF64 test: openat -> read -> write -> lseek -> read -> write ->
 * close. Only Linux syscall numbers; no TweakKernel ABI calls here. */
.text
.globl _start
_start:
    mov $257,%rax                   # Linux openat
    mov $-100,%rdi                  # AT_FDCWD
    lea path(%rip),%rsi
    xor %rdx,%rdx                   # O_RDONLY
    xor %r10,%r10
    syscall
    test %rax,%rax
    js failed
    mov %rax,%r12                   # guest fd

    mov $0,%rax                     # Linux read
    mov %r12,%rdi
    lea buffer(%rip),%rsi
    mov $128,%rdx
    syscall
    test %rax,%rax
    jle failed
    mov %rax,%r13                   # bytes read

    mov $1,%rax                     # Linux write
    mov $1,%rdi
    lea buffer(%rip),%rsi
    mov %r13,%rdx
    syscall
    cmp %r13,%rax
    jne failed

    mov $8,%rax                     # Linux lseek(fd, 0, SEEK_SET)
    mov %r12,%rdi
    xor %rsi,%rsi
    xor %rdx,%rdx
    syscall
    test %rax,%rax
    jne failed

    mov $0,%rax                     # Linux read after rewind
    mov %r12,%rdi
    lea buffer(%rip),%rsi
    mov $128,%rdx
    syscall
    cmp %r13,%rax
    jne failed

    mov $1,%rax                     # repeat output to prove rewind
    mov $1,%rdi
    lea buffer(%rip),%rsi
    mov %r13,%rdx
    syscall
    cmp %r13,%rax
    jne failed

    mov $3,%rax                     # Linux close
    mov %r12,%rdi
    syscall
    test %rax,%rax
    jne failed

    mov $3,%rax                     # second close must return -EBADF
    mov %r12,%rdi
    syscall
    cmp $-9,%rax
    jne failed

    xor %rdi,%rdi
    jmp finish
failed:
    mov $1,%rdi
finish:
    mov $60,%rax                    # Linux exit
    syscall

.section .rodata
path:
    .asciz "/TweakOS/System/linux-io.txt"

.section .bss
    .balign 16
buffer:
    .skip 128

.section .note.GNU-stack,"",@progbits
