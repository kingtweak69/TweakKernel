#!/bin/sh
# Downloads the MediaTek MT7922 Wi-Fi firmware `net wifi` uses into
# build/firmware/mediatek/, checked against pinned SHA-256 sums.
#
#   sh scripts/fetch-mediatek-firmware.sh [OUT_DIR]
#
# Licence: MediaTek's (LICENCE.mediatek, downloaded alongside). It allows
# using and redistributing the files with devices that have MediaTek chips,
# outside GPL-covered works, so `make usb` puts them on the stick when this
# folder exists. Source: linux-firmware (mediatek/).
set -eu
here="$(cd "$(dirname "$0")/.." && pwd)"
out="${1:-$here/build/firmware/mediatek}"
base="https://gitlab.com/kernel-firmware/linux-firmware/-/raw/main"
mkdir -p "$out"
fetch() { # path-in-linux-firmware local-name sha256
    dest="$out/$2"
    if [ -f "$dest" ] && echo "$3  $dest" | sha256sum -c - >/dev/null 2>&1; then
        return 0
    fi
    curl -fsSL --retry 4 --retry-delay 10 -o "$dest.part" "$base/$1"
    if ! echo "$3  $dest.part" | sha256sum -c - >/dev/null 2>&1; then
        rm -f "$dest.part"
        echo "fetch-mediatek-firmware: $1 does not match its pinned SHA-256" >&2
        exit 1
    fi
    mv "$dest.part" "$dest"
}
fetch mediatek/WIFI_MT7922_patch_mcu_1_1_hdr.bin WIFI_MT7922_patch_mcu_1_1_hdr.bin \
    5356256c3a361ce6a06165f67cb01b55aecaac0e2f8d2d9cbde6312c4cf1a91c
fetch mediatek/WIFI_RAM_CODE_MT7922_1.bin WIFI_RAM_CODE_MT7922_1.bin \
    ae4dab06cc1849682e254fe97183ed093c51382baca9b3f8a00fd6809ab71884
fetch LICENSES/LICENCE.mediatek LICENCE.mediatek \
    a90d3f66704d85889945fec5525ea77622549da83aced1aac99828383f8f1805
echo "fetch-mediatek-firmware: $out"
