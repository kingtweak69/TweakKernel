/* make shell: the TweakShell user image, linked in as bytes. TWEAKSHELL_ELF
 * is the absolute path of the ELF (crates/tweakshell-tweakkernel). */
    .section .rodata.tweak_shell, "a"
    .balign 4096
    .global tweak_shell_elf
    .global tweak_shell_elf_end
tweak_shell_elf:
    .incbin TWEAKSHELL_ELF
tweak_shell_elf_end:

    .section .note.GNU-stack, "", @progbits
