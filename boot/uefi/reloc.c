/* One byte, not an 8-byte zero IMAGE_BASE_RELOCATION.
 * SizeOfBlock 0 makes OVMF reject the image with Load Error.
 * The loader is PIC; this anchor only keeps a non-empty reloc directory.
 */
__attribute__((used, section(".reloc"))) const unsigned char tweak_efi_reloc_anchor[1] = {0};
