/* Linux syscall ABI only: fstat + private-file mmap, anonymous mmap,
 * mprotect, full munmap and no-replace collision on native TweakKernel. */
.text
.globl _start
_start:
    mov $257,%rax                  # openat(AT_FDCWD, path, O_RDONLY, 0)
    mov $-100,%rdi
    lea path(%rip),%rsi
    xor %rdx,%rdx
    xor %r10,%r10
    syscall
    test %rax,%rax
    js failed
    mov %rax,%r12                  # guest fd

    mov $5,%rax                    # Linux fstat
    mov %r12,%rdi
    lea statbuf(%rip),%rsi
    syscall
    test %rax,%rax
    jne failed
    cmpq $30,statbuf+48(%rip)      # Linux x86_64 struct stat.st_size
    jne failed
    mov statbuf+24(%rip),%eax      # st_mode, S_IFREG
    and $0xf000,%eax
    cmp $0x8000,%eax
    jne failed

    mov $9,%rax                    # mmap(NULL, 4096, PROT_READ, MAP_PRIVATE, fd, 0)
    xor %rdi,%rdi
    mov $4096,%rsi
    mov $1,%rdx
    mov $2,%r10
    mov %r12,%r8
    xor %r9,%r9
    syscall
    test %rax,%rax
    js failed
    mov %rax,%r14                  # mapped address

    mov $3,%rax                    # close the file: mapping must remain valid
    mov %r12,%rdi
    syscall
    test %rax,%rax
    jne failed

    mov $1,%rax                    # print contents from mapped file memory
    mov $1,%rdi
    mov %r14,%rsi
    mov $30,%rdx
    syscall
    cmp $30,%rax
    jne failed

    mov $10,%rax                   # mprotect(filemap,4096,PROT_READ)
    mov %r14,%rdi
    mov $4096,%rsi
    mov $1,%rdx
    syscall
    test %rax,%rax
    jne failed

    mov $11,%rax                   # munmap full mapping
    mov %r14,%rdi
    mov $4096,%rsi
    syscall
    test %rax,%rax
    jne failed

    mov $9,%rax                    # mmap(NULL,4096,PROT_READ|WRITE,MAP_PRIVATE|ANON,-1,0)
    xor %rdi,%rdi
    mov $4096,%rsi
    mov $3,%rdx
    mov $0x22,%r10
    mov $-1,%r8
    xor %r9,%r9
    syscall
    test %rax,%rax
    js failed
    mov %rax,%r14
    movb $65,(%r14)                # anonymous page must be writable
    cmpb $65,(%r14)
    jne failed

    mov $10,%rax                   # mprotect(anon, 4096, PROT_READ)
    mov %r14,%rdi
    mov $4096,%rsi
    mov $1,%rdx
    syscall
    test %rax,%rax
    jne failed

    mov $11,%rax                   # munmap(anon,4096)
    mov %r14,%rdi
    mov $4096,%rsi
    syscall
    test %rax,%rax
    jne failed

    mov $9,%rax                    # MAP_FIXED_NOREPLACE collision against guest text
    mov $0x20000000,%rdi
    mov $4096,%rsi
    mov $1,%rdx
    mov $0x100022,%r10             # PRIVATE | ANONYMOUS | FIXED_NOREPLACE
    mov $-1,%r8
    xor %r9,%r9
    syscall
    cmp $-17,%rax                  # Linux -EEXIST
    jne failed

    mov $1,%rax
    mov $1,%rdi
    lea done(%rip),%rsi
    mov $(done_end-done),%rdx
    syscall
    cmp $(done_end-done),%rax
    jne failed
    xor %rdi,%rdi
    jmp finish
failed:
    mov $2,%rdi
finish:
    mov $60,%rax                   # Linux exit
    syscall
.section .rodata
path: .asciz "/TweakOS/System/linux-io.txt"
done: .ascii "Linux fstat mmap ABI2 ok\n"
done_end:
.section .bss
    .balign 16
statbuf: .skip 144
.section .note.GNU-stack,"",@progbits
