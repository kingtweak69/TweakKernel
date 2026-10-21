#!/bin/sh
# Adds TweakKernel entries to this machine's GRUB menu.
#
#   make shell TWEAKSHELL_ELF=/path/to/tweakshell   -> "TweakKernel (TweakShell)"
#   sudo scripts/nvme-scratch.sh /mnt/unreal && make hw
#                                                   -> "TweakKernel (hardware acceptance)"
#   sudo scripts/install-boot-entry.sh
#
# Installs whichever of the two builds exist. Each gets its own folder on
# the EFI system partition (EFI/TWEAK, EFI/TWEAKHW) holding TWEAKBOOT.EFI
# and KERNEL.ELF; each entry tells the loader which KERNEL.ELF to read. One
# /etc/grub.d/42_tweakkernel chainloads them. The default entry is unchanged.
#
# The acceptance build is only installed when its M7 NVMe test is pinned to
# a scratch file: hw-nvme.conf must exist, the kernel must carry its drive
# serial and be newer than it, and the scratch pattern must still be on the
# raw device at NVME_BASE.
set -eu
root=$(CDPATH= cd -- "$(dirname "$0")/.." && pwd)
esp=${ESP:-/boot/efi}
die() { echo "install-boot-entry: $*" >&2; exit 1; }

[ "$(id -u)" = 0 ] || die "run with sudo"
mountpoint -q "$esp" || die "$esp is not a mounted EFI partition"
uuid=$(findmnt -no UUID "$esp")
[ -n "$uuid" ] || die "cannot read the UUID of $esp"

entries=""
menu() { # title folder
    entries="$entries
menuentry '$1' --class tweakos {
    insmod part_gpt
    insmod fat
    insmod chain
    search --no-floppy --fs-uuid --set=root $uuid
    chainloader /EFI/$2/TWEAKBOOT.EFI kernel=/EFI/$2/KERNEL.ELF
}"
}
put() { # build-dir folder
    install -d "$esp/EFI/$2"
    install -m 0644 "$1/BOOTX64.EFI" "$esp/EFI/$2/TWEAKBOOT.EFI"
    install -m 0644 "$1/kernel.elf" "$esp/EFI/$2/KERNEL.ELF"
}

shell="$root/build/shell"
if [ -f "$shell/BOOTX64.EFI" ] && [ -f "$shell/kernel.elf" ]; then
    grep -q "shell: TweakShell started" "$shell/kernel.elf" || die "$shell/kernel.elf is not a shell-mode build"
    put "$shell" TWEAK
    menu "TweakKernel (TweakShell)" TWEAK
    echo "shell:      $esp/EFI/TWEAK"
fi

hw="$root/build/hw"
conf="$root/hw-nvme.conf"
if [ -f "$hw/BOOTX64.EFI" ] && [ -f "$hw/kernel.elf" ]; then
    [ -f "$conf" ] || die "build/hw exists but hw-nvme.conf does not; run scripts/nvme-scratch.sh"
    serial=$(sed -n 's/^NVME_SERIAL := //p' "$conf")
    base=$(sed -n 's/^NVME_BASE := //p' "$conf")
    dev=$(sed -n 's/^# Written by scripts\/nvme-scratch.sh for \([^ ]*\) .*/\1/p' "$conf")
    [ -n "$serial" ] && [ -n "$base" ] && [ -n "$dev" ] || die "hw-nvme.conf is incomplete"
    [ "$hw/kernel.elf" -nt "$conf" ] || die "build/hw is older than hw-nvme.conf; run make hw"
    grep -q "$serial" "$hw/kernel.elf" || die "build/hw/kernel.elf is not pinned to drive $serial"
    [ "$(tr -d ' \n' < "/sys/block/$(basename "$dev")/device/serial")" = "$serial" ] || die "$dev is no longer drive $serial"
    head0=$(dd if="$dev" bs=512 skip="$base" count=1 status=none | head -c 15)
    [ "$head0" = "TWEAKNVME LBA0 " ] || die "block $base on $dev no longer holds the scratch pattern; rerun nvme-scratch.sh and make hw"
    put "$hw" TWEAKHW
    menu "TweakKernel (hardware acceptance)" TWEAKHW
    echo "acceptance: $esp/EFI/TWEAKHW (NVMe blocks $base.. on $dev only)"
fi

[ -n "$entries" ] || die "nothing to install: build make shell and/or make hw first"

{
    echo "#!/bin/sh"
    echo "# Written by TweakKernel scripts/install-boot-entry.sh"
    echo "cat <<'MENU'$entries"
    echo "MENU"
} > /etc/grub.d/42_tweakkernel
chmod 0755 /etc/grub.d/42_tweakkernel
update-grub
echo "Done. The TweakKernel entries are in the boot menu; TweakOS stays the default."
