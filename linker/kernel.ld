OUTPUT_FORMAT(elf64-x86-64)
OUTPUT_ARCH(i386:x86-64)
ENTRY(_start)

KERNEL_VMA = 0xFFFFFFFF80000000;
KERNEL_LMA = 0x200000;

PHDRS
{
  text PT_LOAD FLAGS(5);
  rodata PT_LOAD FLAGS(4);
  data PT_LOAD FLAGS(6);
}

SECTIONS
{
  . = KERNEL_VMA;

  .text ALIGN(4096) : AT(KERNEL_LMA)
  {
    KEEP(*(.text.boot))
    *(.text .text.*)
  } :text

  .rodata ALIGN(4096) : AT(ALIGN(LOADADDR(.text) + SIZEOF(.text), 4096))
  {
    *(.rodata .rodata.*)
  } :rodata

  .data ALIGN(4096) : AT(ALIGN(LOADADDR(.rodata) + SIZEOF(.rodata), 4096))
  {
    *(.data .data.*)
  } :data

  .bss ALIGN(4096) : AT(ALIGN(LOADADDR(.data) + SIZEOF(.data), 4096))
  {
    bss_start = .;
    *(COMMON)
    *(.bss .bss.*)
    bss_end = .;
  } :data

  /DISCARD/ : {
    *(.eh_frame*)
    *(.comment)
    *(.note.GNU-stack)
    *(.note.gnu.property)
  }

  kernel_vma_start = ADDR(.text);
  kernel_vma_end = .;
}

/* The boot loader asks the firmware for exactly this memory, and firmware
 * uses memory of its own from 8 MiB on (QEMU's does): a larger kernel does
 * not start. Large tables belong on the kernel heap. */
ASSERT(LOADADDR(.bss) + SIZEOF(.bss) <= 0x780000, "kernel image too large to load")
