OUTPUT_FORMAT("elf64-x86-64")
OUTPUT_ARCH(i386:x86-64)
ENTRY(efi_main)
SECTIONS
{
  . = 0;
  ImageBase = .;
  .hash : { *(.hash) }
  .gnu.hash : { *(.gnu.hash) }
  . = ALIGN(4096);
  .text : {
    *(.text)
    *(.text.*)
    *(.plt)
  }
  . = ALIGN(4096);
  .reloc : {
    KEEP(*(.reloc))
  }
  . = ALIGN(4096);
  .data : {
    *(.rodata*)
    *(.got.plt)
    *(.got)
    *(.data*)
    *(.sdata)
    *(.bss)
    *(COMMON)
  }
  . = ALIGN(4096);
  .dynamic : { *(.dynamic) }
  . = ALIGN(4096);
  .rela : {
    *(.rela.text*)
    *(.rela.data*)
    *(.rela.rodata*)
    *(.rela.got)
    *(.rela.dyn)
    *(.rela.plt)
    *(.rela.bss*)
  }
  . = ALIGN(4096);
  .dynsym : { *(.dynsym) }
  . = ALIGN(4096);
  .dynstr : { *(.dynstr) }
  /DISCARD/ : {
    *(.eh_frame*)
    *(.note*)
    *(.comment)
    *(.rela.reloc)
  }
}
