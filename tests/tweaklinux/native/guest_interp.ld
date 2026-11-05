/* Static ET_EXEC proof with a real Linux ELF PT_INTERP segment. */
OUTPUT_FORMAT(elf64-x86-64)
ENTRY(_start)
PHDRS {
  interp PT_INTERP FLAGS(4);
  text PT_LOAD FLAGS(5);
  ro PT_LOAD FLAGS(4);
  data PT_LOAD FLAGS(6);
}
SECTIONS {
  . = 0x20000000;
  .interp : { KEEP(*(.interp)) } :interp :text
  . = ALIGN(0x1000);
  .text : { *(.text .text.*) } :text
  . = ALIGN(0x1000);
  .rodata : { *(.rodata .rodata.*) } :ro
  . = ALIGN(0x1000);
  .data : { *(.data .data.*) } :data
  .bss : { *(.bss .bss.* COMMON) } :data
  /DISCARD/ : { *(.comment) *(.note*) *(.eh_frame*) }
}
