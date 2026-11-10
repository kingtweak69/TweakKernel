/* TweakOS BIOS loader, stage 2 (loaded at 0x8000 by mbr.S, boot drive in
 * DL). In real mode, while the BIOS is still usable, it:
 *   - turns on A20;
 *   - reads the memory map (INT 15h E820);
 *   - reads the kernel ELF file from the disk (INT 13h extended reads)
 *     into a bounce buffer and copies it to KERNEL_FILE (32 MiB) through
 *     "unreal" mode (FS with a 4 GiB limit);
 *   - picks and sets a VESA graphics mode with a linear framebuffer (32 bits
 *     per pixel, at most 1280x1024).
 * Then it enters long mode with the first 4 GiB identity-mapped and calls
 * bios_main() (bios.c), which loads the kernel and hands over exactly as
 * the UEFI loader does.
 *
 * mkusb.py patches the header: where the kernel file is on the disk. */

#define KERNEL_FILE 0x2000000
#define BOUNCE_SEG 0x7000          /* 0x70000, 32 KiB */
#define CHUNK 64                   /* sectors per read */

    .code16
    .section .text16, "ax"
    .globl _start
_start:
    jmp real_start
    .org 8
    .ascii "TWKBIOS1"
    .globl stage2_kernel_lba, stage2_kernel_bytes
stage2_kernel_lba:   .quad 0
stage2_kernel_bytes: .quad 0

real_start:
    cli
    xorw %ax, %ax
    movw %ax, %ds
    movw %ax, %es
    movw %ax, %ss
    movw $0x7C00, %sp
    sti
    cld
    movb %dl, boot_drive

    /* A20: the fast gate, then the BIOS call (QEMU and most machines
     * have it on already). */
    inb $0x92, %al
    orb $2, %al
    andb $0xFE, %al
    outb %al, $0x92
    movw $0x2401, %ax
    int $0x15

    call read_e820
    call load_kernel
    call set_vbe

    /* Protected mode, then long mode. */
    cli
    lgdtl gdt_desc
    movl %cr0, %eax
    orl $1, %eax
    movl %eax, %cr0
    ljmpl $0x18, $pm32

/* ---- E820 ---- */
read_e820:
    xorl %ebx, %ebx
    movw $e820_buf, %di
1:
    movl $1, %es:20(%di)       /* ACPI 3 attributes: "valid" by default */
    movl $0xE820, %eax
    movl $24, %ecx
    movl $0x534D4150, %edx
    int $0x15
    jc 2f
    cmpl $0x534D4150, %eax
    jne 2f
    cmpl $20, %ecx
    jb 3f
    addw $24, %di
    incl e820_count
    cmpl $128, e820_count
    jae 2f
3:
    testl %ebx, %ebx
    jnz 1b
2:
    ret

/* ---- unreal mode: FS reaches all of the first 4 GiB ---- */
enter_unreal:
    cli
    pushw %ds
    lgdtl gdt_desc
    movl %cr0, %eax
    orb $1, %al
    movl %eax, %cr0
    jmp 1f
1:
    movw $0x10, %bx
    movw %bx, %fs
    andb $0xFE, %al
    movl %eax, %cr0
    jmp 2f
2:
    popw %ds
    sti
    ret

/* ---- the kernel file ---- */
load_kernel:
    movl stage2_kernel_bytes, %eax
    addl $511, %eax
    shrl $9, %eax
    movl %eax, remaining
    movl stage2_kernel_lba, %eax
    movl %eax, dap_lba
    movl stage2_kernel_lba + 4, %eax
    movl %eax, dap_lba + 4
    movl $KERNEL_FILE, %edi
1:
    movl remaining, %ecx
    testl %ecx, %ecx
    jz 3f
    cmpl $CHUNK, %ecx
    jbe 2f
    movl $CHUNK, %ecx
2:
    movw %cx, dap_count
    movw $0, dap_off
    movw $BOUNCE_SEG, dap_seg
    pushl %ecx
    pushl %edi
    movw $dap, %si
    movb boot_drive, %dl
    movb $0x42, %ah
    int $0x13
    popl %edi
    popl %ecx
    jc disk_error
    /* The BIOS may have run its own 32-bit code and reloaded FS with a
     * 64 KiB limit on the way back: unreal again before copying. */
    pushl %ecx
    call enter_unreal
    popl %ecx
    subl %ecx, remaining
    addl %ecx, dap_lba
    adcl $0, dap_lba + 4
    shll $7, %ecx              /* dwords */
    movl $(BOUNCE_SEG << 4), %esi
4:
    movl %fs:(%esi), %eax
    movl %eax, %fs:(%edi)
    addl $4, %esi
    addl $4, %edi
    decl %ecx
    jnz 4b
    jmp 1b
3:
    ret

disk_error:
    movw $msg_disk, %si
die:
    lodsb
    testb %al, %al
    jz 1f
    movb $0x0E, %ah
    movw $0x0007, %bx
    int $0x10
    jmp die
1:
    cli
    hlt
    jmp 1b

/* ---- VESA: the largest 32-bit linear mode up to 1280x1024 ---- */
set_vbe:
    movl $0x32454256, vbe_info  /* "VBE2" */
    movw $vbe_info, %di
    movw $0x4F00, %ax
    int $0x10
    cmpw $0x004F, %ax
    jne 9f
    movw vbe_info + 14, %si
    movw vbe_info + 16, %ax
    movw %ax, %gs
1:
    movw %gs:(%si), %cx
    cmpw $0xFFFF, %cx
    je 5f
    addw $2, %si
    pushw %si
    pushw %cx
    movw $vbe_mode_info, %di
    movw $0x4F01, %ax
    int $0x10
    popw %cx
    popw %si
    cmpw $0x004F, %ax
    jne 1b
    movw vbe_mode_info, %ax     /* attributes: graphics, linear framebuffer */
    andw $0x90, %ax
    cmpw $0x90, %ax
    jne 1b
    cmpb $32, vbe_mode_info + 25
    jne 1b
    cmpb $6, vbe_mode_info + 27 /* direct color */
    jne 1b
    movzwl vbe_mode_info + 18, %eax
    cmpl $1280, %eax
    ja 1b
    movzwl vbe_mode_info + 20, %edx
    cmpl $1024, %edx
    ja 1b
    imull %edx, %eax
    cmpl best_area, %eax
    jbe 1b
    movl %eax, best_area
    movw %cx, best_mode
    jmp 1b
5:
    movw best_mode, %cx
    testw %cx, %cx
    jz 9f
    movw $vbe_mode_info, %di
    movw $0x4F01, %ax
    int $0x10
    cmpw $0x004F, %ax
    jne 9f
    movw best_mode, %bx
    orw $0x4000, %bx            /* linear framebuffer */
    movw $0x4F02, %ax
    int $0x10
    cmpw $0x004F, %ax
    jne 9f
    movl $1, vbe_ok
9:
    ret

/* ---- 32-bit: page tables for the first 4 GiB, then long mode ---- */
    .code32
pm32:
    movw $0x10, %ax
    movw %ax, %ds
    movw %ax, %es
    movw %ax, %ss
    movw %ax, %fs
    movw %ax, %gs
    movl $stack_top, %esp
    /* Zero .bss (page tables, C globals, stack). */
    movl $__bss_start, %edi
    movl $__bss_end, %ecx
    subl %edi, %ecx
    xorl %eax, %eax
    rep stosb
    /* PML4[0] -> PDPT; PDPT[0..3] -> four PDs of 2 MiB pages. */
    movl $boot_pdpt, %eax
    orl $3, %eax
    movl %eax, boot_pml4
    xorl %ecx, %ecx
1:
    movl %ecx, %eax
    shll $12, %eax
    addl $boot_pd, %eax
    orl $3, %eax
    movl %eax, boot_pdpt(, %ecx, 8)
    incl %ecx
    cmpl $4, %ecx
    jb 1b
    xorl %ecx, %ecx            /* 2048 entries: 4 GiB */
2:
    movl %ecx, %eax
    shll $21, %eax
    orl $0x83, %eax            /* present, writable, 2 MiB */
    movl %eax, boot_pd(, %ecx, 8)
    movl %ecx, %eax
    shrl $11, %eax             /* bits 32+ of the address */
    movl %eax, boot_pd + 4(, %ecx, 8)
    incl %ecx
    cmpl $2048, %ecx
    jb 2b

    movl %cr4, %eax
    orl $(1 << 5), %eax        /* PAE */
    movl %eax, %cr4
    movl $boot_pml4, %eax
    movl %eax, %cr3
    /* EFER: long mode, and no-execute when the CPU has it. UEFI firmware
     * leaves NXE on, and the kernel's first mappings use the NX bit. */
    movl $0x80000001, %eax
    cpuid
    xorl %esi, %esi
    btl $20, %edx
    jnc 4f
    movl $(1 << 11), %esi
4:
    movl $0xC0000080, %ecx
    rdmsr
    orl $(1 << 8), %eax
    orl %esi, %eax
    wrmsr
    movl %cr0, %eax
    orl $((1 << 31) | (1 << 16)), %eax  /* paging, write-protect (as UEFI) */
    movl %eax, %cr0
    ljmp $0x08, $lm64

    .code64
lm64:
    movw $0x10, %ax
    movw %ax, %ds
    movw %ax, %es
    movw %ax, %ss
    movw %ax, %fs
    movw %ax, %gs
    movabsq $stack_top, %rsp
    call bios_main
3:
    cli
    hlt
    jmp 3b

/* ---- data the real-mode code reaches with 16-bit offsets ---- */
    .section .data16, "aw"
    .balign 8
gdt:
    .quad 0
    .quad 0x00AF9A000000FFFF   /* 0x08: 64-bit code */
    .quad 0x00CF92000000FFFF   /* 0x10: flat data, 4 GiB */
    .quad 0x00CF9A000000FFFF   /* 0x18: 32-bit code */
gdt_end:
gdt_desc:
    .word gdt_end - gdt - 1
    .long gdt

    .balign 4
dap:
    .byte 16, 0
dap_count: .word 0
dap_off:   .word 0
dap_seg:   .word 0
dap_lba:   .quad 0
remaining: .long 0
best_area: .long 0
best_mode: .word 0

msg_disk: .asciz "TweakOS: disk read error (kernel)"

    .globl boot_drive, e820_count, e820_buf, vbe_ok, vbe_info, vbe_mode_info
boot_drive: .long 0
e820_count: .long 0
vbe_ok:     .long 0
    .balign 16
e820_buf:      .skip 24 * 128
vbe_info:      .skip 512
vbe_mode_info: .skip 256

    .section .bss
    .balign 4096
boot_pml4: .skip 4096
boot_pdpt: .skip 4096
boot_pd:   .skip 4096 * 4
    .balign 16
    .skip 32768
stack_top:

    .section .note.GNU-stack, "", @progbits
