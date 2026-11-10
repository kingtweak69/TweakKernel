/* TweakOS BIOS loader stage 2: one flat binary loaded at 0x8000. The
 * real-mode parts come first so their data sits below 64 KiB. */
OUTPUT_FORMAT(elf64-x86-64)
ENTRY(_start)
SECTIONS
{
  . = 0x8000;
  .text16 : { *(.text16) }
  .data16 : { *(.data16) }
  __real_end = .;
  .text : { *(.text .text.*) }
  .rodata : { *(.rodata .rodata.*) }
  .data : { *(.data .data.*) }
  __image_end = .;
  .bss (NOLOAD) : ALIGN(4096) { __bss_start = .; *(.bss .bss.*) *(COMMON) . = ALIGN(16); __bss_end = .; }
  /DISCARD/ : { *(.eh_frame) *(.note*) *(.comment) }
}
ASSERT(__real_end <= 0x10000, "stage 2 real-mode data must stay below 64 KiB")
ASSERT(__bss_end <= 0x70000, "stage 2 overlaps the bounce buffer at 0x70000")
