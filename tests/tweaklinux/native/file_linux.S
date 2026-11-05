.text
.globl _start
.type _start,@function
_start:
    /* openat(AT_FDCWD, "/TweakOS/System/version.txt", O_RDONLY, 0) */
    mov $257,%rax
    mov $-100,%rdi
    lea filename(%rip),%rsi
    xor %rdx,%rdx
    xor %r10,%r10
    syscall
    test %rax,%rax
    js fail
    mov %rax,%r12           /* Linux guest fd, NOT a TweakKernel handle */

    sub $256,%rsp
    /* read(fd, stack, 96) */
    xor %rax,%rax
    mov %r12,%rdi
    mov %rsp,%rsi
    mov $96,%rdx
    syscall
    test %rax,%rax
    jle fail
    mov %rax,%r13
    movzbl (%rsp),%r14d

    /* lseek(fd, 0, SEEK_END) must report at least the bytes read. */
    mov $8,%rax
    mov %r12,%rdi
    xor %rsi,%rsi
    mov $2,%rdx
    syscall
    cmp %r13,%rax
    jl fail

    /* lseek(fd, 0, SEEK_SET) */
    mov $8,%rax
    mov %r12,%rdi
    xor %rsi,%rsi
    xor %rdx,%rdx
    syscall
    test %rax,%rax
    jne fail

    /* pread64(fd, stack+128, 1, 0) does not alter the file offset. */
    mov $17,%rax
    mov %r12,%rdi
    lea 128(%rsp),%rsi
    mov $1,%rdx
    xor %r10,%r10
    syscall
    cmp $1,%rax
    jne fail
    cmp %r14b,128(%rsp)
    jne fail

    /* read again: pread64 must not have changed the cursor. */
    xor %rax,%rax
    mov %r12,%rdi
    lea 129(%rsp),%rsi
    mov $1,%rdx
    syscall
    cmp $1,%rax
    jne fail
    cmp %r14b,129(%rsp)
    jne fail

    /* close(fd), then read(fd) must return -EBADF. */
    mov $3,%rax
    mov %r12,%rdi
    syscall
    test %rax,%rax
    jne fail

    xor %rax,%rax
    mov %r12,%rdi
    mov %rsp,%rsi
    mov $1,%rdx
    syscall
    cmp $-9,%rax
    jne fail

    /* Missing file must return Linux -ENOENT (-2), not a Tweak errno. */
    mov $257,%rax
    mov $-100,%rdi
    lea missing(%rip),%rsi
    xor %rdx,%rdx
    xor %r10,%r10
    syscall
    cmp $-2,%rax
    jne fail

    /* write(1, success, size) then exit(0). */
    mov $1,%rax
    mov $1,%rdi
    lea ok(%rip),%rsi
    mov $(ok_end-ok),%rdx
    syscall
    cmp $(ok_end-ok),%rax
    jne fail

    mov $60,%rax
    xor %rdi,%rdi
    syscall
fail:
    mov $1,%rax
    mov $2,%rdi
    lea bad(%rip),%rsi
    mov $(bad_end-bad),%rdx
    syscall
    mov $60,%rax
    mov $1,%rdi
    syscall
.section .rodata
filename: .asciz "/TweakOS/System/version.txt"
missing: .asciz "/TweakOS/System/tweaklinux-file-does-not-exist"
ok: .ascii "linux file I/O ok\n"
ok_end:
bad: .ascii "linux file I/O failed\n"
bad_end:
.section .note.GNU-stack,"",@progbits
