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
  .text : { *(.text .text.*) } :text
  . = ALIGN(0x1000);
  /* Linux interpreter path is readable data, never executable code.
   * Place it in a distinct PT_LOAD to avoid scanning it as instructions. */
  .interp : { KEEP(*(.interp)) } :interp :ro
  .rodata : { *(.rodata .rodata.*) } :ro
  . = ALIGN(0x1000);
  .data : { *(.data .data.*) } :data
  .bss : { *(.bss .bss.* COMMON) } :data
  /DISCARD/ : { *(.comment) *(.note*) *(.eh_frame*) }
}
