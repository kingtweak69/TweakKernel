/* Flat binaries for TweakBoot's BIOS stages, linked at their load address. */
ENTRY(_start)
SECTIONS
{
    . = ORIGIN_ADDR;
    .text : { *(.entry) *(.text*) }
    .rodata : { *(.rodata*) }
    .data : { *(.data*) }
    .bss : { *(.bss*) *(COMMON) }
    /DISCARD/ : { *(.note*) *(.comment*) *(.eh_frame*) }
}
