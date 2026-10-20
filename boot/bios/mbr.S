/* TweakBoot stage 1: the boot code of the protective MBR (440 bytes).
 *
 * The BIOS loads this sector at 0x7C00 and jumps here with the boot drive
 * in DL. It reads stage 2 (at most 64 sectors) from the BIOS boot
 * partition to 0x8000 with the INT 13h extensions and jumps to it, DL
 * intact. scripts/mkimage.py patches stage2_lba and stage2_sectors.
 */
    .code16
    .section .text
    .globl _start
_start:
    cli
    xor %ax, %ax
    mov %ax, %ds
    mov %ax, %es
    mov %ax, %ss
    mov $0x7C00, %sp
    ljmp $0, $1f
1:  sti
    mov %dl, boot_drive

    /* INT 13h extensions present? */
    mov $0x41, %ah
    mov $0x55AA, %bx
    int $0x13
    jc fail
    cmp $0xAA55, %bx
    jne fail

    mov stage2_sectors, %cx
    test %cx, %cx
    jz fail
    mov %cx, dap_count
    mov stage2_lba, %eax
    mov %eax, dap_lba
    mov stage2_lba + 4, %eax
    mov %eax, dap_lba + 4
    mov $dap, %si
    mov boot_drive, %dl
    mov $0x42, %ah
    int $0x13
    jc fail

    cmpl $0x324B5754, 0x8004       /* "TWK2" stage-2 magic */
    jne fail
    mov boot_drive, %dl
    ljmp $0, $0x8000

fail:
    mov $msg, %si
2:  lodsb
    test %al, %al
    jz 3f
    mov $0x0E, %ah
    mov $7, %bx
    int $0x10
    jmp 2b
3:  cli
    hlt
    jmp 3b

msg:
    .asciz "TweakBoot: cannot load stage 2"
boot_drive:
    .byte 0
    .balign 4
dap:
    .byte 0x10, 0
dap_count:
    .word 0
    .word 0x8000, 0x0000           /* buffer offset, segment */
dap_lba:
    .quad 0

    .org 0x1A8
stage2_lba:
    .quad 0
stage2_sectors:
    .word 0
    .org 440

    .section .note.GNU-stack, "", @progbits
