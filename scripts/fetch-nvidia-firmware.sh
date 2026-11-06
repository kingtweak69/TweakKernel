#!/bin/sh
# Downloads the NVIDIA GPU firmware the `gpu` driver uses on Blackwell
# laptop GPUs (GB20x: RTX 50 series) into build/firmware/nvidia/, checked
# against pinned SHA-256 sums.
#
#   sh scripts/fetch-nvidia-firmware.sh [OUT_DIR]
#
# Licence: NVIDIA's (LICENCE.nvidia, downloaded alongside). It lets you use
# the files on your own machines. Redistributing them is allowed only for
# operating systems distributed under an OSI-approved open-source licence,
# unmodified, with the licence included. TweakOS is not, so the files are
# never committed and must not go into published images: only into a stick
# image you build for yourself. Source: linux-firmware (nvidia/gb202 is
# what nvidia/gb203..gb207 link to).
set -eu
here="$(cd "$(dirname "$0")/.." && pwd)"
out="${1:-$here/build/firmware/nvidia}"
base="https://gitlab.com/kernel-firmware/linux-firmware/-/raw/main"
mkdir -p "$out"
fetch() { # path-in-linux-firmware local-path sha256
    dest="$out/$2"
    mkdir -p "$(dirname "$dest")"
    if [ -f "$dest" ] && echo "$3  $dest" | sha256sum -c - >/dev/null 2>&1; then
        return 0
    fi
    curl -fsSL -o "$dest.part" "$base/$1"
    if ! echo "$3  $dest.part" | sha256sum -c - >/dev/null 2>&1; then
        rm -f "$dest.part"
        echo "fetch-nvidia-firmware: $1 does not match its pinned SHA-256" >&2
        exit 1
    fi
    mv "$dest.part" "$dest"
}
fetch nvidia/gb202/gsp/fmc-570.144.bin gb202/gsp/fmc-570.144.bin \
    cb59a35c1d4bd1274d7267fd10243c29f843ff41c851b9cbd59f5af2ddd7fece
fetch nvidia/gb202/gsp/bootloader-570.144.bin gb202/gsp/bootloader-570.144.bin \
    d40b48e431d1707dc77af3605db358ed7a32ebfc2830eb74de2eddb4d3025071
fetch nvidia/ga102/gsp/gsp-570.144.bin ga102/gsp/gsp-570.144.bin \
    a8c3ebeed280323aedb51c061f321e73379cce7a9ae643a33dd03915df027f7f
fetch LICENSES/LICENCE.nvidia LICENCE.nvidia \
    bc5225a57f49c5249dcf238e4ae6437811677a2a8a7f579c3d839e058653ee44
echo "$out"
