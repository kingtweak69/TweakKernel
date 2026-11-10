/* TweakOS BIOS boot sector: the first 440 bytes of the GPT's protective MBR.
 *
 * The BIOS loads it at 0x7C00 with the boot drive in DL. It reads the
 * second stage (stage2.S) from the disk with the BIOS's extended reads
 * (INT 13h AH=42h) to 0x8000, 64 sectors at a time, and jumps there with
 * DL unchanged. mkusb.py patches where stage 2 is: its LBA (u64) at
 * offset 0x1A0 and its sector count (u16) at 0x1A8. */

    .code16
    .section .text
    .globl _start
_start:
    cli
    xorw %ax, %ax
    movw %ax, %ds
    movw %ax, %es
    movw %ax, %ss
    movw $0x7C00, %sp
    sti
    cld
    movb %dl, boot_drive

    movb $0x41, %ah            /* extended reads available? */
    movw $0x55AA, %bx
    int $0x13
    jc no_ext
    cmpw $0xAA55, %bx
    jne no_ext

    movl stage2_lba, %eax
    movl %eax, dap_lba
    movl stage2_lba + 4, %eax
    movl %eax, dap_lba + 4
    movw stage2_sectors, %cx
    movw $0x0800, dap_seg      /* 0x0800:0000 = 0x8000 */
read_loop:
    testw %cx, %cx
    jz loaded
    movw $64, %ax
    cmpw %ax, %cx
    jae 1f
    movw %cx, %ax
1:
    movw %ax, dap_count
    pushw %cx
    pushw %ax
    movw $dap, %si
    movb boot_drive, %dl
    movb $0x42, %ah
    int $0x13
    popw %ax
    popw %cx
    jc disk_error
    subw %ax, %cx
    movzwl %ax, %eax
    addl %eax, dap_lba
    adcl $0, dap_lba + 4
    shlw $5, %ax               /* sectors * 512 / 16 */
    addw %ax, dap_seg
    jmp read_loop

loaded:
    movb boot_drive, %dl
    ljmp $0x0000, $0x8000

no_ext:
    movw $msg_ext, %si
    jmp die
disk_error:
    movw $msg_disk, %si
die:
    lodsb
    testb %al, %al
    jz halt
    movb $0x0E, %ah
    movw $0x0007, %bx
    int $0x10
    jmp die
halt:
    cli
    hlt
    jmp halt

msg_ext:  .asciz "TweakOS: this BIOS has no extended disk reads"
msg_disk: .asciz "TweakOS: disk read error"

boot_drive: .byte 0
    .balign 4
dap:
    .byte 16, 0
dap_count: .word 0
dap_off:   .word 0
dap_seg:   .word 0
dap_lba:   .quad 0

    .org 0x1A0
stage2_lba:     .quad 0
stage2_sectors: .word 0
    .org 0x1B8                 /* disk signature and partition table follow */

    .section .note.GNU-stack, "", @progbits
