#!/bin/sh
# Prepares a real NVMe drive for TweakKernel's M7 user-space NVMe test.
#
#   sudo scripts/nvme-scratch.sh /mnt/unreal      (any ext4 mount on an NVMe)
#   make hw                                        (then boot build/hw)
#
# Creates DIR/.tweakkernel-nvme-scratch: 1 MiB in one contiguous extent,
# holding exactly the pattern of the QEMU test disk (scripts/qemu.sh), then
# makes it immutable so the filesystem never moves or rewrites it. The
# test reads and writes only blocks inside this file. Its first block is
# located on the raw device and checked byte for byte before anything is
# recorded. Writes hw-nvme.conf (NVME_SERIAL, NVME_BASE) for `make hw`.
set -eu
root=$(CDPATH= cd -- "$(dirname "$0")/.." && pwd)
dir=${1:-/mnt/unreal}
file="$dir/.tweakkernel-nvme-scratch"
die() { echo "nvme-scratch: $*" >&2; exit 1; }

[ "$(id -u)" = 0 ] || die "run with sudo"
[ -d "$dir" ] || die "$dir is not a directory"
src=$(findmnt -no SOURCE --target "$dir") || die "$dir is not on a mounted filesystem"
fstype=$(findmnt -no FSTYPE --target "$dir")
[ "$fstype" = ext4 ] || die "$dir is $fstype; only ext4 is supported (extents must stay put)"
case "$src" in
    /dev/nvme*n*p*) ;;
    *) die "$dir is on $src, not an NVMe partition" ;;
esac
part=$(basename "$src")
disk=$(basename "$(readlink -f "/sys/class/block/$part/..")")
ctrl=$(echo "$disk" | sed 's/n[0-9]*$//')
nsid=$(echo "$disk" | sed 's/^nvme[0-9]*n//')
[ "$nsid" = 1 ] || die "only namespace 1 is supported (got $disk)"
serial=$(tr -d ' \n' < "/sys/class/nvme/$ctrl/serial")
[ -n "$serial" ] || die "cannot read the serial of $ctrl"
lbsize=$(cat "/sys/block/$disk/queue/logical_block_size")
[ "$lbsize" = 512 ] || die "$disk uses $lbsize-byte blocks; the test expects 512"
start=$(cat "/sys/class/block/$part/start")

# Fresh file with the QEMU disk's pattern, every block written (no
# unwritten extents), flushed to the device.
if [ -e "$file" ]; then chattr -i "$file" 2>/dev/null || true; rm -f "$file"; fi
python3 - "$file" <<'PY'
import os, sys
data = bytearray(1 << 20)
sig = b"TWEAKNVME LBA0 " + bytes(range(256))
data[:len(sig)] = sig
data[512:512 + 12] = b"TWEAKNVME 1\0"
data[4096 * 100:4096 * 100 + 16] = b"TWEAKNVME LBA800"
fd = os.open(sys.argv[1], os.O_WRONLY | os.O_CREAT | os.O_EXCL, 0o600)
os.write(fd, data)
os.fsync(fd)
os.close(fd)
PY
sync

# Exactly one extent; its first physical block, in filesystem blocks.
report=$(filefrag -v "$file")
echo "$report" | grep -q ": 1 extent found" || { rm -f "$file"; die "the file is fragmented; free some space and retry"; }
phys=$(echo "$report" | awk '$1=="0:" { gsub(/\.\./, "", $4); print $4 }')
fsblock=$(stat -f -c %S "$dir")
[ -n "$phys" ] || die "cannot read the extent map"
base=$((start + phys * (fsblock / 512)))

# Confirm on the raw device: the pattern really is at BASE and BASE+800.
dev="/dev/$disk"
head0=$(dd if="$dev" bs=512 skip="$base" count=1 status=none | head -c 15)
head800=$(dd if="$dev" bs=512 skip="$((base + 800))" count=1 status=none | head -c 16)
[ "$head0" = "TWEAKNVME LBA0 " ] || die "block $base on $dev does not hold the pattern; not recording it"
[ "$head800" = "TWEAKNVME LBA800" ] || die "block $((base + 800)) on $dev does not hold the pattern"

chattr +i "$file"
cat > "$root/hw-nvme.conf" <<EOF
# Written by scripts/nvme-scratch.sh for $dev ($file)
NVME_SERIAL := $serial
NVME_BASE := $base
EOF
chown --reference="$root" "$root/hw-nvme.conf" 2>/dev/null || true
echo "scratch: $file"
echo "drive:   $dev serial $serial"
echo "blocks:  $base .. $((base + 2047)) (verified on the raw device)"
echo "next:    make hw"
