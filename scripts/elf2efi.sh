#!/bin/sh
# Convert the linked x86_64 EFI ELF image to a PE32+ EFI application.
# GNU binutils builds differ: some expose the convenient efi-app-x86_64
# BFD alias, while others expose only the underlying pei-x86-64 target.
set -eu

if [ "$#" -ne 3 ]; then
    echo "usage: elf2efi.sh OBJCOPY INPUT OUTPUT" >&2
    exit 2
fi

OBJCOPY=$1
INPUT=$2
OUTPUT=$3

SECTIONS="-j .text -j .sdata -j .data -j .dynamic -j .dynsym -j .rel -j .rela -j .reloc"

TARGETS=$("$OBJCOPY" --info 2>/dev/null || true)

case "$TARGETS" in
    *efi-app-x86_64*)
        # shellcheck disable=SC2086
        "$OBJCOPY" $SECTIONS --target=efi-app-x86_64 "$INPUT" "$OUTPUT"
        ;;
    *pei-x86-64*)
        # Debian binutils 2.47 no longer exposes efi-app-x86_64, but the
        # underlying PE target plus subsystem 10 produces the same EFI app.
        # shellcheck disable=SC2086
        "$OBJCOPY" $SECTIONS -O pei-x86-64 --subsystem=10 "$INPUT" "$OUTPUT"
        ;;
    *)
        echo "objcopy lacks both efi-app-x86_64 and pei-x86-64 targets" >&2
        exit 1
        ;;
esac

[ -s "$OUTPUT" ] || {
    echo "EFI conversion produced an empty output: $OUTPUT" >&2
    exit 1
}
