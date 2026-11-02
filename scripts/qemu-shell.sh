#!/bin/sh
# Boot build/shell/disk.img (make shell): TweakShell straight on the
# framebuffer. Types a few commands through the QEMU monitor and saves
# screenshots (build/shell/screen-*.png when Python's PIL is present, else
# .ppm). Interactive use: QEMU_DISPLAY=gtk sh scripts/qemu-shell.sh
set -eu
ROOT=$(CDPATH= cd -- "$(dirname "$0")/.." && pwd)
BUILD="$ROOT/build/shell"
IMG="$BUILD/disk.img"
LOG="$BUILD/serial.log"
MON="$BUILD/qemu-monitor.sock"
TIMEOUT="${QEMU_TIMEOUT:-90}"
DISPLAY_MODE="${QEMU_DISPLAY:-none}"
QEMU_BIN="${QEMU:-$(command -v qemu-system-x86_64)}"
pick() { for f in "$@"; do [ -f "$f" ] && { echo "$f"; return 0; }; done; return 1; }
# TWEAK_FIRMWARE=bios: legacy BIOS (SeaBIOS) instead of OVMF.
if [ "${TWEAK_FIRMWARE:-uefi}" = bios ]; then
    FW_ARGS=""
    DISK_DEV="ide-hd,drive=disk,bootindex=0"
else
    CODE=${OVMF_CODE:-$(pick /usr/share/OVMF/OVMF_CODE_4M.fd /usr/share/ovmf/OVMF_CODE_4M.fd /usr/share/OVMF/OVMF_CODE.fd)}
    VARS_SRC=${OVMF_VARS:-$(pick /usr/share/OVMF/OVMF_VARS_4M.fd /usr/share/ovmf/OVMF_VARS_4M.fd /usr/share/OVMF/OVMF_VARS.fd)}
    cp "$VARS_SRC" "$BUILD/OVMF_VARS.fd"
    FW_ARGS="-drive if=pflash,format=raw,readonly=on,file=$CODE -drive if=pflash,format=raw,file=$BUILD/OVMF_VARS.fd -device qemu-xhci,id=xhci"
    DISK_DEV="usb-storage,drive=disk,bootindex=0"
fi
rm -f "$LOG" "$MON" "$BUILD"/screen-*.ppm "$BUILD"/screen-*.png

if [ "$DISPLAY_MODE" = none ]; then
    # Scripted run: wait for the first frame, type, take pictures.
    QEMU_MONITOR_TIMEOUT=$((TIMEOUT - 5)) python3 "$ROOT/scripts/qemu_monitor.py" "$MON" "$LOG" \
        "tweakshell: first frame on screen" "sleep:1.5" \
        "" "screendump:$BUILD/screen-1-start.ppm" \
        "" "keys:h,e,l,p,ret" \
        "" "sleep:1.5" \
        "" "keys:e,c,h,o,spc,shift-h,e,l,l,o,spc,f,r,o,m,spc,shift-t,w,e,a,k,shift-k,e,r,n,e,l,ret" \
        "" "keys:c,o,l,o,r,s,ret" \
        "" "keys:s,i,z,e,ret" \
        "" "keys:a,b,o,u,t,ret" \
        "" "sleep:2" \
        "" "screendump:$BUILD/screen-2-commands.ppm" \
        "" "keys:s,e,c,r,e,t,ret" \
        "" "sleep:1" \
        "" "keys:h,u,n,t,e,r,2,ret" \
        "" "keys:e,c,h,o,spc,i,n,t,e,r,r,u,p,t,e,d" \
        "" "keys:ctrl-c" \
        "" "sleep:1.5" \
        "" "screendump:$BUILD/screen-3-secret.ppm" \
        "" "keys:e,x,i,t,ret" \
        "" "sleep:4" \
        "" "screendump:$BUILD/screen-4-restarted.ppm" &
    MON_PID=$!
fi

set +e
timeout "$TIMEOUT" "$QEMU_BIN" \
    -machine q35 -m "${QEMU_MEM:-6G}" -smp 1 -cpu qemu64 -no-reboot -no-shutdown \
    -display "$DISPLAY_MODE" -vga std -nic none \
    -monitor unix:"$MON",server,nowait \
    $FW_ARGS \
    -drive id=disk,if=none,format=raw,file="$IMG" \
    -device "$DISK_DEV" \
    -serial file:"$LOG" &
QEMU_PID=$!
if [ "$DISPLAY_MODE" = none ]; then
    wait "$MON_PID" 2>/dev/null
    kill "$QEMU_PID" 2>/dev/null
fi
wait "$QEMU_PID" 2>/dev/null
set -e

for f in "$BUILD"/screen-*.ppm; do
    [ -f "$f" ] || continue
    python3 -c "from PIL import Image; import sys; Image.open(sys.argv[1]).save(sys.argv[2])" \
        "$f" "${f%.ppm}.png" 2>/dev/null && rm -f "$f"
done
grep -E "tweakshell|shell:|PANIC|panic" "$LOG" || true
ls "$BUILD"/screen-* 2>/dev/null || true
