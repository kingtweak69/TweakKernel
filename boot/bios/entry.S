/* TweakBoot stage 2, real-mode part. Loaded at 0x8000 by stage 1 with the
 * boot drive in DL.
 *
 *   1. COM1 at 38400 8N1 for the boot log (the same port the UEFI loader
 *      and the kernel use).
 *   2. A20 on (port 0x92 and INT 15h AX=2401).
 *   3. The E820 memory map.
 *   4. A VESA linear-framebuffer mode: the largest 32-bit direct-colour
 *      mode up to 1920x1200.
 *   5. The kernel ELF, from the BIOS boot partition, through a 32 KiB
 *      bounce buffer at 0x20000 to KSTAGE (16 MiB). Copies above 1 MiB use
 *      unreal mode, re-entered before every copy because BIOS calls may
 *      reload segment limits.
 *   6. 32-bit protected mode, then stage2_main() in C.
 *
 * enter_long (32-bit) turns on PAE, loads CR3, sets EFER.LME, enables
 * paging and jumps to the kernel in 64-bit mode with RDI = the handoff.
 */

#define KSTAGE 0x1000000
#define BOUNCE_SEG 0x2000
#define CHUNK 64

/* BiosInfo layout (must match stage2.c). */
#define BI_DRIVE 0
#define BI_E820_COUNT 4
#define BI_VBE_OK 8
#define BI_FB_BASE 12
#define BI_FB_PITCH 16
#define BI_FB_WIDTH 20
#define BI_FB_HEIGHT 24
#define BI_FB_BPP 28
#define BI_RED_POS 32
#define BI_GREEN_POS 33
#define BI_BLUE_POS 34
#define BI_KERNEL_BYTES 36
#define BI_E820 40
#define E820_MAX 128

    .code16
    .section .entry, "ax"
    .globl _start
_start:
    jmp real_start
    .org 4
    .globl hdr_magic, hdr_kernel_lba, hdr_kernel_bytes
hdr_magic:
    .ascii "TWK2"
hdr_kernel_lba:
    .quad 0
hdr_kernel_bytes:
    .long 0

real_start:
    cli
    xor %ax, %ax
    mov %ax, %ds
    mov %ax, %es
    mov %ax, %ss
    mov $0x7C00, %sp
    sti
    movzbl %dl, %eax
    mov %eax, bios_info + BI_DRIVE

    call serial_init
    mov $msg_hello, %si
    call puts

    call a20
    call e820
    call vbe
    call load_kernel

    mov $msg_pm, %si
    call puts
    cli
    lgdtl gdt_desc
    mov %cr0, %eax
    or $1, %eax
    mov %eax, %cr0
    ljmpl $0x08, $pm32

/* ---- serial ------------------------------------------------------------ */

serial_init:
    mov $0x3F9, %dx
    xor %al, %al
    out %al, %dx            /* no interrupts */
    mov $0x3FB, %dx
    mov $0x80, %al
    out %al, %dx            /* DLAB */
    mov $0x3F8, %dx
    mov $3, %al
    out %al, %dx            /* 38400 baud */
    mov $0x3F9, %dx
    xor %al, %al
    out %al, %dx
    mov $0x3FB, %dx
    mov $3, %al
    out %al, %dx            /* 8N1 */
    mov $0x3FA, %dx
    mov $0xC7, %al
    out %al, %dx            /* FIFO */
    ret

/* putc: AL */
putc:
    push %dx
    push %ax
    mov $0x3FD, %dx
1:  in %dx, %al
    test $0x20, %al
    jz 1b
    pop %ax
    mov $0x3F8, %dx
    out %al, %dx
    pop %dx
    ret

/* puts: DS:SI, NUL-terminated */
puts:
    push %ax
1:  lodsb
    test %al, %al
    jz 2f
    call putc
    jmp 1b
2:  pop %ax
    ret

/* ---- A20 ----------------------------------------------------------------- */

a20:
    mov $0x2401, %ax
    int $0x15
    in $0x92, %al
    test $2, %al
    jnz 1f
    or $2, %al
    and $0xFE, %al
    out %al, $0x92
1:  ret

/* ---- E820 ---------------------------------------------------------------- */

e820:
    xor %ebx, %ebx
    mov $bios_info + BI_E820, %di
    xor %bp, %bp
1:  movl $1, 20(%di)            /* ACPI 3.0 "valid" bit for 20-byte answers */
    mov $0xE820, %eax
    mov $0x534D4150, %edx
    mov $24, %ecx
    int $0x15
    jc 3f
    cmp $0x534D4150, %eax
    jne 3f
    mov 8(%di), %eax
    or 12(%di), %eax
    jz 2f                       /* empty entry */
    inc %bp
    add $24, %di
    cmp $E820_MAX, %bp
    jae 3f
2:  test %ebx, %ebx
    jnz 1b
3:  movzwl %bp, %eax
    mov %eax, bios_info + BI_E820_COUNT
    mov $msg_e820, %si
    call puts
    ret

/* ---- VESA ----------------------------------------------------------------- */

vbe:
    movl $0x32454256, vbe_ctrl      /* "VBE2": ask for VBE 2.0+ fields */
    mov $vbe_ctrl, %di
    mov $0x4F00, %ax
    int $0x10
    cmp $0x004F, %ax
    jne 9f
    mov vbe_ctrl + 14, %ax
    mov %ax, list_off
    mov vbe_ctrl + 16, %ax
    mov %ax, list_seg
    movw $0xFFFF, best_mode
    movl $0, best_score

1:  /* next mode number from the list (far pointer, re-read every time:
       BIOS calls may clobber FS) */
    mov list_seg, %ax
    mov %ax, %fs
    mov list_off, %si
    mov %fs:(%si), %cx
    cmp $0xFFFF, %cx
    je 5f
    addw $2, list_off
    mov %cx, cur_mode
    mov $vbe_mode, %di
    mov $0x4F01, %ax
    int $0x10
    cmp $0x004F, %ax
    jne 1b
    mov vbe_mode, %ax           /* attributes: supported, graphics, LFB */
    and $0x91, %ax
    cmp $0x91, %ax
    jne 1b
    cmpb $32, vbe_mode + 25     /* bits per pixel */
    jne 1b
    cmpb $6, vbe_mode + 27      /* direct colour */
    je 2f
    cmpb $4, vbe_mode + 27      /* some BIOSes say packed for 32 bpp */
    jne 1b
2:  movzwl vbe_mode + 18, %eax  /* width */
    cmp $1920, %eax
    ja 1b
    movzwl vbe_mode + 20, %edx  /* height */
    cmp $1200, %edx
    ja 1b
    imul %edx, %eax
    cmp best_score, %eax
    jbe 1b
    mov %eax, best_score
    mov cur_mode, %ax
    mov %ax, best_mode
    jmp 1b

5:  mov best_mode, %cx
    cmp $0xFFFF, %cx
    je 9f
    mov $vbe_mode, %di
    mov $0x4F01, %ax
    int $0x10
    cmp $0x004F, %ax
    jne 9f
    mov best_mode, %bx
    or $0x4000, %bx             /* linear framebuffer */
    mov $0x4F02, %ax
    int $0x10
    cmp $0x004F, %ax
    jne 9f

    mov vbe_mode + 40, %eax
    mov %eax, bios_info + BI_FB_BASE
    movzwl vbe_mode + 16, %eax  /* BytesPerScanLine */
    cmpw $0x0300, vbe_ctrl + 4  /* VBE 3: linear pitch is separate */
    jb 6f
    movzwl vbe_mode + 50, %edx
    test %edx, %edx
    jz 6f
    mov %edx, %eax
6:  mov %eax, bios_info + BI_FB_PITCH
    movzwl vbe_mode + 18, %eax
    mov %eax, bios_info + BI_FB_WIDTH
    movzwl vbe_mode + 20, %eax
    mov %eax, bios_info + BI_FB_HEIGHT
    movzbl vbe_mode + 25, %eax
    mov %eax, bios_info + BI_FB_BPP
    mov vbe_mode + 32, %al
    mov %al, bios_info + BI_RED_POS
    mov vbe_mode + 34, %al
    mov %al, bios_info + BI_GREEN_POS
    mov vbe_mode + 36, %al
    mov %al, bios_info + BI_BLUE_POS
    movl $1, bios_info + BI_VBE_OK
    mov $msg_vbe, %si
    call puts
    ret
9:  mov $msg_novbe, %si
    call puts
    ret

/* ---- kernel -------------------------------------------------------------- */

/* Unreal mode: DS and ES keep a 4 GiB limit with base 0. */
unreal:
    cli
    push %ds
    push %es
    lgdtl gdt_desc
    mov %cr0, %eax
    or $1, %al
    mov %eax, %cr0
    jmp 1f
1:  mov $0x10, %bx
    mov %bx, %ds
    mov %bx, %es
    and $0xFE, %al
    mov %eax, %cr0
    jmp 2f
2:  pop %es
    pop %ds
    sti
    ret

load_kernel:
    mov hdr_kernel_bytes, %eax
    mov %eax, bios_info + BI_KERNEL_BYTES
    add $511, %eax
    shr $9, %eax
    mov %eax, remaining
    test %eax, %eax
    jz 9f
    mov hdr_kernel_lba, %eax
    mov %eax, next_lba
    mov hdr_kernel_lba + 4, %eax
    mov %eax, next_lba + 4
    movl $KSTAGE, dest

1:  mov remaining, %eax
    test %eax, %eax
    jz 8f
    cmp $CHUNK, %eax
    jbe 2f
    mov $CHUNK, %eax
2:  mov %ax, kdap_count
    mov %eax, chunk
    mov next_lba, %eax
    mov %eax, kdap_lba
    mov next_lba + 4, %eax
    mov %eax, kdap_lba + 4
    mov $kdap, %si
    mov bios_info + BI_DRIVE, %dl
    mov $0x42, %ah
    int $0x13
    jc 9f

    call unreal
    xor %ax, %ax
    mov %ax, %ds
    mov %ax, %es
    mov $(BOUNCE_SEG << 4), %esi
    mov dest, %edi
    mov chunk, %ecx
    shl $7, %ecx                /* sectors * 512 / 4 */
    cld
    addr32 rep movsl
    mov %edi, dest

    mov chunk, %eax
    add %eax, next_lba
    adcl $0, next_lba + 4
    sub %eax, remaining
    mov $'.', %al
    call putc
    jmp 1b

8:  mov $msg_kernel, %si
    call puts
    ret
9:  mov $msg_diskerr, %si
    call puts
    cli
3:  hlt
    jmp 3b

/* ---- protected mode ------------------------------------------------------ */

    .code32
pm32:
    mov $0x10, %ax
    mov %ax, %ds
    mov %ax, %es
    mov %ax, %fs
    mov %ax, %gs
    mov %ax, %ss
    mov $0x7C00, %esp
    push $bios_info
    call stage2_main
4:  cli
    hlt
    jmp 4b

/* void enter_long(u32 pml4, u32 handoff, u32 entry_lo, u32 entry_hi) */
    .globl enter_long
enter_long:
    mov 4(%esp), %eax
    mov 8(%esp), %esi
    mov 12(%esp), %edi
    mov 16(%esp), %ebx
    mov %eax, %cr3
    mov %cr4, %eax
    or $(1 << 5), %eax          /* PAE */
    mov %eax, %cr4
    mov $0xC0000080, %ecx       /* EFER */
    rdmsr
    or $(1 << 8), %eax          /* LME */
    wrmsr
    mov %cr0, %eax
    or $0x80000001, %eax        /* PG, PE */
    mov %eax, %cr0
    ljmp $0x18, $long64

    .code64
long64:
    mov $0x20, %ax
    mov %ax, %ds
    mov %ax, %es
    mov %ax, %ss
    xor %ax, %ax
    mov %ax, %fs
    mov %ax, %gs
    mov %edi, %eax              /* entry = hi:lo */
    shl $32, %rbx
    or %rax, %rbx
    mov %esi, %edi              /* RDI = handoff (zero-extended) */
    mov $0x7000, %rsp           /* call leaves RSP 8 mod 16, as at any entry */
    call *%rbx
5:  cli
    hlt
    jmp 5b

/* ---- data ---------------------------------------------------------------- */

    .section .data
    .balign 8
gdt:
    .quad 0
    .quad 0x00CF9A000000FFFF    /* 0x08: code, 32-bit, 4 GiB */
    .quad 0x00CF92000000FFFF    /* 0x10: data, 4 GiB */
    .quad 0x00AF9A000000FFFF    /* 0x18: code, 64-bit */
    .quad 0x00CF92000000FFFF    /* 0x20: data */
gdt_end:
gdt_desc:
    .word gdt_end - gdt - 1
    .long gdt

    .balign 4
kdap:
    .byte 0x10, 0
kdap_count:
    .word 0
    .word 0, BOUNCE_SEG
kdap_lba:
    .quad 0

next_lba: .quad 0
remaining: .long 0
chunk: .long 0
dest: .long 0
list_off: .word 0
list_seg: .word 0
cur_mode: .word 0
best_mode: .word 0
best_score: .long 0

msg_hello: .asciz "tweakboot: TweakKernel BIOS loader\r\n"
msg_e820: .asciz "tweakboot: e820 map read\r\n"
msg_vbe: .asciz "tweakboot: VESA linear framebuffer set\r\n"
msg_novbe: .asciz "tweakboot: no VESA framebuffer (serial only)\r\n"
msg_kernel: .asciz "\r\ntweakboot: kernel image read\r\n"
msg_diskerr: .asciz "\r\ntweakboot: disk read failed\r\n"
msg_pm: .asciz "tweakboot: entering protected mode\r\n"

    .globl bios_info
    .balign 8
bios_info:
    .space BI_E820 + E820_MAX * 24

    .balign 16
vbe_ctrl:
    .space 512
vbe_mode:
    .space 256

    .section .note.GNU-stack, "", @progbits
